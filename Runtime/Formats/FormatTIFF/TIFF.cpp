#include "Core/Compression/Inflate.h"
#include "Core/Compression/Zstd.h"
#include "Core/Image/ImageMemory.h"
#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Platform/CriticalSection.h"
#include "Core/Tasks/ParallelFor.h"
#include "Core/Templates/NumericLimits.h"
#include "Core/Threading/ScopedLock.h"
#include "FormatJPEG/JPEG.h"
#include "FormatTIFF/TIFF.h"

// After the TIFF 6.0 specification (Adobe, 1992), and the BigTIFF and later compression and predictor extensions as libtiff reads them

static constexpr uint16 CLASSIC_MAGIC = 42;
static constexpr uint16 BIGTIFF_MAGIC = 43;
static constexpr int32  MAX_SIDE      = 65536;
static constexpr int32  MAX_PAGES     = 4096;

// The fewest pixels worth a task of their own
static constexpr int64 PIXELS_PER_JOB = 65536;

static constexpr uint16 TAG_NEW_SUBFILE_TYPE     = 254;
static constexpr uint16 TAG_IMAGE_WIDTH          = 256;
static constexpr uint16 TAG_IMAGE_LENGTH         = 257;
static constexpr uint16 TAG_BITS_PER_SAMPLE      = 258;
static constexpr uint16 TAG_COMPRESSION          = 259;
static constexpr uint16 TAG_PHOTOMETRIC          = 262;
static constexpr uint16 TAG_FILL_ORDER           = 266;
static constexpr uint16 TAG_ORIENTATION          = 274;
static constexpr uint16 TAG_STRIP_OFFSETS        = 273;
static constexpr uint16 TAG_SAMPLES_PER_PIXEL    = 277;
static constexpr uint16 TAG_ROWS_PER_STRIP       = 278;
static constexpr uint16 TAG_STRIP_BYTE_COUNTS    = 279;
static constexpr uint16 TAG_PLANAR_CONFIGURATION = 284;
static constexpr uint16 TAG_PREDICTOR            = 317;
static constexpr uint16 TAG_COLOR_MAP            = 320;
static constexpr uint16 TAG_TILE_WIDTH           = 322;
static constexpr uint16 TAG_TILE_LENGTH          = 323;
static constexpr uint16 TAG_TILE_OFFSETS         = 324;
static constexpr uint16 TAG_TILE_BYTE_COUNTS     = 325;
static constexpr uint16 TAG_INK_SET              = 332;
static constexpr uint16 TAG_EXTRA_SAMPLES        = 338;
static constexpr uint16 TAG_SAMPLE_FORMAT        = 339;
static constexpr uint16 TAG_JPEG_TABLES          = 347;
static constexpr uint16 TAG_ICC_PROFILE          = 34675;

static constexpr uint32 COMPRESSION_NONE        = 1;
static constexpr uint32 COMPRESSION_LZW         = 5;
static constexpr uint32 COMPRESSION_JPEG        = 7;
static constexpr uint32 COMPRESSION_DEFLATE     = 8;
static constexpr uint32 COMPRESSION_PACK_BITS   = 32773;
static constexpr uint32 COMPRESSION_OLD_DEFLATE = 32946;
static constexpr uint32 COMPRESSION_ZSTD        = 50000;

// NewSubfileType's bits for a reduced-resolution image and for a transparency mask of another image
static constexpr uint64 SUBFILE_REDUCED = 1;
static constexpr uint64 SUBFILE_MASK    = 4;

static constexpr uint32 PREDICTOR_NONE       = 1;
static constexpr uint32 PREDICTOR_HORIZONTAL = 2;
static constexpr uint32 PREDICTOR_FLOAT      = 3;

static constexpr uint32 PLANAR_SEPARATE = 2;

static constexpr uint32 LZW_CLEAR     = 256;
static constexpr uint32 LZW_END       = 257;
static constexpr uint32 LZW_FIRST     = 258;
static constexpr uint32 LZW_MAX_CODES = 4096;

static constexpr uint32 PHOTOMETRIC_MIN_IS_WHITE = 0;
static constexpr uint32 PHOTOMETRIC_MIN_IS_BLACK = 1;
static constexpr uint32 PHOTOMETRIC_RGB          = 2;
static constexpr uint32 PHOTOMETRIC_PALETTE      = 3;
static constexpr uint32 PHOTOMETRIC_SEPARATED    = 5;
static constexpr uint32 PHOTOMETRIC_YCBCR        = 6;

static constexpr uint32 INK_SET_CMYK = 1;

static constexpr uint32 SAMPLE_FORMAT_UINT      = 1;
static constexpr uint32 SAMPLE_FORMAT_INT       = 2;
static constexpr uint32 SAMPLE_FORMAT_FLOAT     = 3;
static constexpr uint32 EXTRA_SAMPLE_ASSOCIATED = 1;

// A field as the directory holds it: where its values start in the file
struct FTIFFField
{
    uint16 Tag    = 0;
    uint16 Type   = 0;
    uint64 Count  = 0;
    uint64 Offset = 0;
};

// The file's bytes in its byte order
struct FTIFFFile
{
    const uint8* Data       = nullptr;
    uint64       Size       = 0;
    bool         bBigEndian = false;
    bool         bBigTIFF   = false;
};

// How a page's colour samples become RGB
enum class ETIFFColor : uint8
{
    Grey,
    InvertedGrey,
    RGB,
    Palette,
    CMYK,
};

// What a page's fields say, with the defaults the specification gives
struct FTIFFPage
{
    int64          Width           = 0;
    int64          Height          = 0;
    uint32         SamplesPerPixel = 1;
    uint32         BitsPerSample   = 1;
    uint32         SampleFormat    = SAMPLE_FORMAT_UINT;
    uint32         Compression     = COMPRESSION_NONE;
    uint32         Photometric     = PHOTOMETRIC_MIN_IS_BLACK;
    uint32         Planar          = 1;
    uint32         Predictor       = 1;
    uint64         RowsPerStrip    = 0;
    bool           bTiled          = false;
    int64          TileWidth       = 0;
    int64          TileLength      = 0;
    bool           bAssociatedAlpha = false;
    uint32         FillOrder       = 1;
    uint32         Orientation     = 1;
    uint32         InkSet          = INK_SET_CMYK;
    TArray<uint64> ColorMap;
    uint64         TablesOffset    = 0;
    uint64         TablesSize      = 0;
    uint64         ICCOffset       = 0;
    uint64         ICCSize         = 0;
    TArray<uint64> Offsets;
    TArray<uint64> ByteCounts;

    /** @brief What CheckSupported makes of the photometric interpretation: the colour model and how many samples it takes */
    ETIFFColor     Color           = ETIFFColor::Grey;
    uint32         NumColor        = 1;
};

static uint32 GetTypeSize(uint16 Type)
{
    switch (Type)
    {
        case 1: case 2: case 6: case 7:              return 1;
        case 3: case 8:                              return 2;
        case 4: case 9: case 11: case 13:            return 4;
        case 5: case 10: case 12: case 16: case 17: case 18: return 8;
        default:                                     return 0;
    }
}

// The most bytes a byte of a compression's data can unpack to, or 0 for one without such a bound: PackBits' run of 128 from 2 bytes,
// DEFLATE's 1032, and LZW's longest string, 3838 bytes, from 12 bits
static uint64 GetLargestRatio(uint32 Compression)
{
    switch (Compression)
    {
        case COMPRESSION_NONE:        return 1;
        case COMPRESSION_PACK_BITS:   return 64;
        case COMPRESSION_LZW:         return 2560;
        case COMPRESSION_DEFLATE:
        case COMPRESSION_OLD_DEFLATE: return 1032;
        default:                      return 0;
    }
}

static uint64 ReadUnsigned(const FTIFFFile& File, uint64 Offset, uint32 Bytes)
{
    uint64 Value = 0;
    for (uint32 Byte = 0; Byte < Bytes; ++Byte)
    {
        const uint64 Part = File.Data[Offset + Byte];
        Value |= File.bBigEndian ? Part << (8 * (Bytes - 1 - Byte)) : Part << (8 * Byte);
    }

    return Value;
}

static const CHAR_T* GetCompressionName(uint32 Compression)
{
    switch (Compression)
    {
        case 2:     return TEXT("CCITT RLE");
        case 3:     return TEXT("CCITT fax 3");
        case 4:     return TEXT("CCITT fax 4");
        case 5:     return TEXT("LZW");
        case 6:     return TEXT("old-style JPEG");
        case 7:     return TEXT("JPEG");
        case 8:     return TEXT("Deflate");
        case 9:     return TEXT("JBIG");
        case 32773: return TEXT("PackBits");
        case 32809: return TEXT("ThunderScan");
        case 32909: return TEXT("PixarLog");
        case 32946: return TEXT("Deflate");
        case 34676: return TEXT("SGI LogLuv");
        case 34677: return TEXT("SGI Log24");
        case 34712: return TEXT("JPEG 2000");
        case 34887: return TEXT("LERC");
        case 34925: return TEXT("LZMA");
        case 50000: return TEXT("ZSTD");
        case 50001: return TEXT("WebP");
        default:    return nullptr;
    }
}

// A directory's fields, and where the next directory starts
static bool ReadDirectory(const FTIFFFile& File, uint64 Offset, TArray<FTIFFField>& OutFields, uint64& OutNext, FString& OutError)
{
    const uint32 CountBytes = File.bBigTIFF ? 8 : 2;
    const uint32 EntryBytes = File.bBigTIFF ? 20 : 12;
    const uint32 ValueBytes = File.bBigTIFF ? 8 : 4;
    if (Offset > File.Size || CountBytes > File.Size - Offset)
    {
        OutError = FString(TEXT("an image directory lies beyond the end of the file"));
        return false;
    }

    const uint64 NumEntries = ReadUnsigned(File, Offset, CountBytes);
    const uint64 Entries    = Offset + CountBytes;
    const uint64 Remaining  = File.Size - Entries;
    if (Remaining < ValueBytes || NumEntries > (Remaining - ValueBytes) / EntryBytes)
    {
        OutError = FString(TEXT("an image directory runs past the end of the file"));
        return false;
    }

    OutFields.Clear();
    for (uint64 Index = 0; Index < NumEntries; ++Index)
    {
        const uint64 Entry = Entries + Index * EntryBytes;
        FTIFFField&  Field = OutFields.Emplace();
        Field.Tag   = static_cast<uint16>(ReadUnsigned(File, Entry, 2));
        Field.Type  = static_cast<uint16>(ReadUnsigned(File, Entry + 2, 2));
        Field.Count = ReadUnsigned(File, Entry + 4, File.bBigTIFF ? 8 : 4);

        // Values that fit in the entry are held in it, others where it points
        const uint64 ValueAt = Entry + (File.bBigTIFF ? 12 : 8);
        const uint64 Bytes   = Field.Count * GetTypeSize(Field.Type);
        Field.Offset = Bytes <= ValueBytes ? ValueAt : ReadUnsigned(File, ValueAt, ValueBytes);
        if (GetTypeSize(Field.Type) != 0 && (Field.Count > File.Size || Bytes > File.Size || Field.Offset > File.Size - Bytes))
        {
            OutError = FString::Printf(TEXT("tag %u's values lie beyond the end of the file"), Field.Tag);
            return false;
        }
    }

    OutNext = ReadUnsigned(File, Entries + NumEntries * EntryBytes, ValueBytes);
    return true;
}

static const FTIFFField* FindField(const TArray<FTIFFField>& Fields, uint16 Tag)
{
    for (const FTIFFField& Field : Fields)
    {
        if (Field.Tag == Tag)
        {
            return &Field;
        }
    }

    return nullptr;
}

// A field's values as unsigned integers, for the integer types
static bool ReadIntegers(const FTIFFFile& File, const FTIFFField& Field, TArray<uint64>& OutValues)
{
    const uint32 TypeSize = GetTypeSize(Field.Type);
    const bool   bInteger = Field.Type == 1 || Field.Type == 3 || Field.Type == 4 || Field.Type == 13 || Field.Type == 16 || Field.Type == 18 || Field.Type == 7;
    if (!bInteger || Field.Count > uint64(TNumericLimits<int32>::Max()))
    {
        return false;
    }

    OutValues.Resize(static_cast<int32>(Field.Count));
    for (uint64 Index = 0; Index < Field.Count; ++Index)
    {
        OutValues[static_cast<int32>(Index)] = ReadUnsigned(File, Field.Offset + Index * TypeSize, TypeSize);
    }

    return true;
}

// One value of a field that every sample shares, its default when the field is missing
static bool ReadShared(const FTIFFFile& File, const TArray<FTIFFField>& Fields, uint16 Tag, uint64 Default, uint64& OutValue, FString& OutError)
{
    const FTIFFField* Field = FindField(Fields, Tag);
    OutValue = Default;
    if (!Field)
    {
        return true;
    }

    TArray<uint64> Values;
    if (!ReadIntegers(File, *Field, Values) || Values.IsEmpty())
    {
        OutError = FString::Printf(TEXT("tag %u isn't an integer"), Tag);
        return false;
    }

    for (const uint64 Value : Values)
    {
        if (Value != Values[0])
        {
            OutError = FString::Printf(TEXT("tag %u differs between samples, which this reader doesn't read"), Tag);
            return false;
        }
    }

    OutValue = Values[0];
    return true;
}

// A full-resolution page by its number among them, and how many there are: a reduced-resolution one, a thumbnail or preview, and a
// transparency mask of another are passed over
static bool FindPage(const FTIFFFile& File, uint64 FirstOffset, int32 Wanted, TArray<FTIFFField>& OutFields, int32& OutNumPages, FString& OutError)
{
    // Directories that lead back to one already read end there
    TArray<FTIFFField> Fields;
    TArray<uint64>     Visited;
    uint64             Offset = FirstOffset;
    OutNumPages = 0;
    for (int32 Page = 0; Page < MAX_PAGES && Offset != 0 && !Visited.Contains(Offset); ++Page)
    {
        Visited.Add(Offset);

        // A broken directory past the page read ends the count rather than the read
        uint64 Next        = 0;
        uint64 SubfileType = 0;
        if (!ReadDirectory(File, Offset, Fields, Next, OutError) || !ReadShared(File, Fields, TAG_NEW_SUBFILE_TYPE, 0, SubfileType, OutError))
        {
            if (OutNumPages > Wanted)
            {
                OutError.Clear();
                return true;
            }

            return false;
        }

        if ((SubfileType & (SUBFILE_REDUCED | SUBFILE_MASK)) == 0)
        {
            if (OutNumPages == Wanted)
            {
                OutFields = Fields;
            }

            ++OutNumPages;
        }

        Offset = Next;
    }

    if (OutNumPages <= Wanted)
    {
        OutError = OutNumPages == 0 ? FString(TEXT("it has no full-resolution image")) : FString::Printf(TEXT("it has %d full-resolution pages, so no page %d"), OutNumPages, Wanted);
        return false;
    }

    return true;
}

static bool ReadPage(const FTIFFFile& File, const TArray<FTIFFField>& Fields, FTIFFPage& OutPage, FString& OutError)
{
    uint64 Width = 0, Height = 0, Samples = 0, Bits = 0, Format = 0, Compression = 0, Photometric = 0, Planar = 0, Predictor = 0, RowsPerStrip = 0;
    if (!ReadShared(File, Fields, TAG_IMAGE_WIDTH, 0, Width, OutError) || !ReadShared(File, Fields, TAG_IMAGE_LENGTH, 0, Height, OutError) ||
        !ReadShared(File, Fields, TAG_SAMPLES_PER_PIXEL, 1, Samples, OutError) || !ReadShared(File, Fields, TAG_BITS_PER_SAMPLE, 1, Bits, OutError) ||
        !ReadShared(File, Fields, TAG_SAMPLE_FORMAT, SAMPLE_FORMAT_UINT, Format, OutError) || !ReadShared(File, Fields, TAG_COMPRESSION, COMPRESSION_NONE, Compression, OutError) ||
        !ReadShared(File, Fields, TAG_PLANAR_CONFIGURATION, 1, Planar, OutError) || !ReadShared(File, Fields, TAG_PREDICTOR, 1, Predictor, OutError) ||
        !ReadShared(File, Fields, TAG_ROWS_PER_STRIP, 0xFFFFFFFFull, RowsPerStrip, OutError))
    {
        return false;
    }

    // Without a photometric field, few samples are grey and more are RGB
    if (!ReadShared(File, Fields, TAG_PHOTOMETRIC, Samples >= 3 ? PHOTOMETRIC_RGB : PHOTOMETRIC_MIN_IS_BLACK, Photometric, OutError))
    {
        return false;
    }

    if (Width == 0 || Height == 0 || Width > MAX_SIDE || Height > MAX_SIDE || Samples == 0 || Samples > 64)
    {
        OutError = FString::Printf(TEXT("its size, %llu x %llu with %llu samples a pixel, isn't one that can be read"), Width, Height, Samples);
        return false;
    }

    OutPage.Width           = static_cast<int64>(Width);
    OutPage.Height          = static_cast<int64>(Height);
    OutPage.SamplesPerPixel = static_cast<uint32>(Samples);
    OutPage.BitsPerSample   = static_cast<uint32>(Bits);
    OutPage.SampleFormat    = static_cast<uint32>(Format == 4 ? SAMPLE_FORMAT_UINT : Format);
    OutPage.Compression     = static_cast<uint32>(Compression);
    OutPage.Photometric     = static_cast<uint32>(Photometric);
    OutPage.Planar          = static_cast<uint32>(Planar);
    OutPage.Predictor       = static_cast<uint32>(Predictor);
    OutPage.RowsPerStrip    = Math::Clamp<uint64>(RowsPerStrip, 1, Height);
    OutPage.bTiled          = FindField(Fields, TAG_TILE_WIDTH) != nullptr;

    uint64 FillOrder = 1, Orientation = 1, InkSet = INK_SET_CMYK;
    if (!ReadShared(File, Fields, TAG_FILL_ORDER, 1, FillOrder, OutError) || !ReadShared(File, Fields, TAG_ORIENTATION, 1, Orientation, OutError) ||
        !ReadShared(File, Fields, TAG_INK_SET, INK_SET_CMYK, InkSet, OutError))
    {
        return false;
    }

    OutPage.FillOrder   = static_cast<uint32>(FillOrder);
    OutPage.Orientation = Orientation >= 1 && Orientation <= 8 ? static_cast<uint32>(Orientation) : 1;
    OutPage.InkSet      = static_cast<uint32>(InkSet);
    if (const FTIFFField* ColorMap = FindField(Fields, TAG_COLOR_MAP))
    {
        ReadIntegers(File, *ColorMap, OutPage.ColorMap);

        // A palette with nothing above 255 holds 8-bit values, as libtiff takes the ones some writers leave
        bool bNarrow = true;
        for (const uint64 Entry : OutPage.ColorMap)
        {
            bNarrow = bNarrow && Entry <= 255;
        }

        for (uint64& Entry : OutPage.ColorMap)
        {
            Entry *= bNarrow ? 257 : 1;
        }
    }

    if (const FTIFFField* Tables = FindField(Fields, TAG_JPEG_TABLES); Tables && GetTypeSize(Tables->Type) == 1)
    {
        OutPage.TablesOffset = Tables->Offset;
        OutPage.TablesSize   = Tables->Count;
    }

    if (const FTIFFField* Profile = FindField(Fields, TAG_ICC_PROFILE); Profile && GetTypeSize(Profile->Type) == 1 && Profile->Count <= uint64(TNumericLimits<int32>::Max()))
    {
        OutPage.ICCOffset = Profile->Offset;
        OutPage.ICCSize   = Profile->Count;
    }

    if (const FTIFFField* Extra = FindField(Fields, TAG_EXTRA_SAMPLES))
    {
        TArray<uint64> Kinds;
        OutPage.bAssociatedAlpha = ReadIntegers(File, *Extra, Kinds) && !Kinds.IsEmpty() && Kinds[0] == EXTRA_SAMPLE_ASSOCIATED;
    }

    // Tiles have a size and their own offsets; a tile's width and length are multiples of 16
    if (OutPage.bTiled)
    {
        uint64 TileWidth = 0, TileLength = 0;
        if (!ReadShared(File, Fields, TAG_TILE_WIDTH, 0, TileWidth, OutError) || !ReadShared(File, Fields, TAG_TILE_LENGTH, 0, TileLength, OutError))
        {
            return false;
        }

        if (TileWidth == 0 || TileLength == 0 || TileWidth > MAX_SIDE || TileLength > MAX_SIDE)
        {
            OutError = FString::Printf(TEXT("its tiles, %llu x %llu, aren't a size that can be read"), TileWidth, TileLength);
            return false;
        }

        OutPage.TileWidth  = static_cast<int64>(TileWidth);
        OutPage.TileLength = static_cast<int64>(TileLength);
    }

    const FTIFFField* Offsets = FindField(Fields, OutPage.bTiled ? TAG_TILE_OFFSETS : TAG_STRIP_OFFSETS);
    const FTIFFField* Counts  = FindField(Fields, OutPage.bTiled ? TAG_TILE_BYTE_COUNTS : TAG_STRIP_BYTE_COUNTS);
    const bool        bOffsets = Offsets && ReadIntegers(File, *Offsets, OutPage.Offsets);

    // Without byte counts, a page's only strip or tile runs to the end of the file at most
    if (bOffsets && !Counts && OutPage.Offsets.Size() == 1 && OutPage.Offsets[0] <= File.Size)
    {
        OutPage.ByteCounts.Add(File.Size - OutPage.Offsets[0]);
    }
    else if (!bOffsets || !Counts || !ReadIntegers(File, *Counts, OutPage.ByteCounts) || OutPage.Offsets.Size() != OutPage.ByteCounts.Size())
    {
        OutError = FString(OutPage.bTiled ? TEXT("its tiles aren't valid") : TEXT("its strips aren't valid"));
        return false;
    }

    return true;
}

// Reads codes of a growing width, the highest bit first, or the lowest first for old-style LZW
class FLZWBitReader
{
public:
    FLZWBitReader(const uint8* InData, uint64 InSize, bool bInLowFirst)
        : Data(InData)
        , Size(InSize)
        , bLowFirst(bInLowFirst)
    {
    }

    // The next code, or End once the data runs out, as libtiff takes a missing end code
    uint32 Read(uint32 NumBits)
    {
        if (Position + NumBits > Size * 8)
        {
            return LZW_END;
        }

        // A code is 12 bits at most, so it's within three bytes wherever it starts
        const uint64 First = Position / 8;
        const uint32 Start = static_cast<uint32>(Position % 8);
        Position += NumBits;
        const uint32 Bytes[3] = { Data[First], First + 1 < Size ? Data[First + 1] : 0u, First + 2 < Size ? Data[First + 2] : 0u };
        const uint32 Code     = bLowFirst ? (Bytes[0] | (Bytes[1] << 8) | (Bytes[2] << 16)) >> Start : ((Bytes[0] << 16) | (Bytes[1] << 8) | Bytes[2]) >> (24 - Start - NumBits);
        return Code & ((1u << NumBits) - 1u);
    }

private:
    const uint8* Data;
    uint64       Size;
    bool         bLowFirst;
    uint64       Position = 0;
};

// TIFF's LZW, as libtiff's LZWDecode: codes from 9 bits to 12, the width growing one code early, and the old-style variant libtiff once
// wrote, its codes the lowest bit first and growing on time, told by its first two bytes. The table holds each string as its prefix code
// and last byte
static bool DecodeLZW(const uint8* Data, uint64 Size, uint8* Output, uint64 Capacity, uint64& OutWritten)
{
    const bool    bOldStyle = Size >= 2 && Data[0] == 0 && (Data[1] & 1) != 0;
    FLZWBitReader Reader(Data, Size, bOldStyle);

    uint16 Prefixes[LZW_MAX_CODES];
    uint8  Suffixes[LZW_MAX_CODES];
    uint8  Firsts[LZW_MAX_CODES];
    uint16 Lengths[LZW_MAX_CODES];
    for (uint32 Code = 0; Code < 256; ++Code)
    {
        Prefixes[Code] = 0;
        Suffixes[Code] = static_cast<uint8>(Code);
        Firsts[Code]   = static_cast<uint8>(Code);
        Lengths[Code]  = 1;
    }

    uint32 Next     = LZW_FIRST;
    uint32 Width    = 9;
    uint32 Previous = LZW_MAX_CODES;
    OutWritten = 0;
    while (OutWritten < Capacity)
    {
        const uint32 Code = Reader.Read(Width);
        if (Code == LZW_END)
        {
            break;
        }

        if (Code == LZW_CLEAR)
        {
            Next     = LZW_FIRST;
            Width    = 9;
            Previous = LZW_MAX_CODES;
            continue;
        }

        // A code one past the table is the previous string and its own first byte
        if (Code > Next || Code >= LZW_MAX_CODES || (Code == Next && Previous == LZW_MAX_CODES))
        {
            return false;
        }

        if (Previous != LZW_MAX_CODES && Next < LZW_MAX_CODES)
        {
            Prefixes[Next] = static_cast<uint16>(Previous);
            Suffixes[Next] = Code == Next ? Firsts[Previous] : Firsts[Code];
            Firsts[Next]   = Firsts[Previous];
            Lengths[Next]  = static_cast<uint16>(Lengths[Previous] + 1);
            ++Next;
        }

        // The string, written from its end back; one longer than what's left is cut
        const uint32 Length = Lengths[Code];
        uint32       Walk   = Code;
        for (uint32 Index = Length; Index > 0; --Index)
        {
            if (OutWritten + Index - 1 < Capacity)
            {
                Output[OutWritten + Index - 1] = Suffixes[Walk];
            }

            Walk = Prefixes[Walk];
        }

        OutWritten = Math::Min<uint64>(OutWritten + Length, Capacity);
        Previous   = Code;

        const uint32 Grow = bOldStyle ? Next : Next + 1;
        if (Width < 12 && Grow >= (1u << Width))
        {
            ++Width;
        }
    }

    return true;
}

// PackBits: a count n from 0 to 127 copies n + 1 bytes, from -1 to -127 repeats the next byte 1 - n times, and -128 does nothing
static void DecodePackBits(const uint8* Data, uint64 Size, uint8* Output, uint64 Capacity, uint64& OutWritten)
{
    uint64 Read = 0;
    OutWritten = 0;
    while (Read < Size && OutWritten < Capacity)
    {
        const int32 Count = static_cast<int8>(Data[Read++]);
        if (Count >= 0)
        {
            const uint64 Bytes = Math::Min<uint64>(Math::Min<uint64>(uint64(Count) + 1, Size - Read), Capacity - OutWritten);
            Memory::Memcpy(Output + OutWritten, Data + Read, Bytes);
            Read       += uint64(Count) + 1;
            OutWritten += Bytes;
        }
        else if (Count != -128 && Read < Size)
        {
            const uint64 Bytes = Math::Min<uint64>(uint64(1 - Count), Capacity - OutWritten);
            Memory::Memset(Output + OutWritten, Data[Read++], Bytes);
            OutWritten += Bytes;
        }
    }
}

// A strip or tile's bytes, uncompressed, into a buffer sized for the whole block: at least Needed bytes have to come out
static bool DecompressBlock(uint32 Compression, const uint8* Data, uint64 Size, TArray64<uint8>& InOutBlock, uint64 Needed)
{
    uint64 Written = 0;
    switch (Compression)
    {
        case COMPRESSION_NONE:
            Written = Math::Min<uint64>(Size, uint64(InOutBlock.Size()));
            Memory::Memcpy(InOutBlock.Data(), Data, Written);
            break;

        case COMPRESSION_LZW:
            if (!DecodeLZW(Data, Size, InOutBlock.Data(), uint64(InOutBlock.Size()), Written))
            {
                return false;
            }

            break;

        case COMPRESSION_DEFLATE:
        case COMPRESSION_OLD_DEFLATE:
            if (!Inflate::DecompressZlib(Data, Size, InOutBlock.Data(), uint64(InOutBlock.Size()), &Written))
            {
                return false;
            }

            break;

        case COMPRESSION_PACK_BITS:
            DecodePackBits(Data, Size, InOutBlock.Data(), uint64(InOutBlock.Size()), Written);
            break;

        case COMPRESSION_ZSTD:
        {
            FString Reason;
            if (!Zstd::Decompress(Data, Size, InOutBlock.Data(), uint64(InOutBlock.Size()), Written, Reason))
            {
                return false;
            }

            break;
        }

        default:
            return false;
    }

    return Written >= Needed;
}

// The photometric interpretations this reader can't make colour of, by what they are
static const CHAR_T* GetRefusedColorName(uint32 Photometric)
{
    switch (Photometric)
    {
        case 4:     return TEXT("a transparency mask");
        case 8:     return TEXT("CIELab");
        case 9:     return TEXT("ICC Lab");
        case 10:    return TEXT("ITU Lab");
        case 32803: return TEXT("a colour filter array (raw camera data)");
        case 32844: return TEXT("LogL");
        case 32845: return TEXT("LogLuv");
        case 34892: return TEXT("linear raw camera data");
        case 51177: return TEXT("depth data");
        default:    return nullptr;
    }
}

// What this reader decodes, filling in the page's colour model: strips or tiles, chunky or in planes, of 1, 2, 4, 8, 16 or 32-bit integers
// or 16, 32 or 64-bit floats, uncompressed or in LZW, Deflate, PackBits, ZSTD or JPEG, with the horizontal or floating-point predictor;
// grey, RGB, a palette or CMYK, and YCbCr through JPEG, with the first extra sample as alpha. The rest is refused by name
static bool CheckSupported(FTIFFPage& InOutPage, FString& OutError)
{
    const FTIFFPage& Page        = InOutPage;
    const uint32     Compression = Page.Compression;
    const bool       bJPEG       = Compression == COMPRESSION_JPEG;
    if (Compression != COMPRESSION_NONE && Compression != COMPRESSION_LZW && Compression != COMPRESSION_DEFLATE && Compression != COMPRESSION_OLD_DEFLATE &&
        Compression != COMPRESSION_PACK_BITS && Compression != COMPRESSION_ZSTD && !bJPEG)
    {
        const CHAR_T* Name = GetCompressionName(Compression);
        OutError = Name ? FString::Printf(TEXT("it uses %s compression, which this reader doesn't read"), Name) :
                          FString::Printf(TEXT("it uses compression %u, which isn't one TIFF writers use"), Compression);
        return false;
    }

    if ((Page.Planar != 1 && Page.Planar != PLANAR_SEPARATE) || (Page.FillOrder != 1 && Page.FillOrder != 2))
    {
        OutError = FString::Printf(TEXT("its planar configuration %u or fill order %u isn't one TIFF defines"), Page.Planar, Page.FillOrder);
        return false;
    }

    const uint32 Bits    = Page.BitsPerSample;
    const bool   bFloat  = Page.SampleFormat == SAMPLE_FORMAT_FLOAT;
    const bool   bSigned = Page.SampleFormat == SAMPLE_FORMAT_INT;
    const bool   bKnown  = Page.SampleFormat == SAMPLE_FORMAT_UINT || bSigned || bFloat;
    const bool   bDepths = bFloat ? (Bits == 16 || Bits == 32 || Bits == 64) : (Bits == 8 || Bits == 16 || Bits == 32 || (!bSigned && (Bits == 1 || Bits == 2 || Bits == 4)));
    if (!bKnown || !bDepths)
    {
        OutError = FString::Printf(TEXT("its samples are %u-bit %s, which this reader doesn't read"), Bits, bFloat ? TEXT("floats") : (bSigned ? TEXT("signed integers") : TEXT("integers")));
        return false;
    }

    // The predictor is part of these compressions; the field means nothing beside another, whose samples libtiff takes as they are
    if (Compression != COMPRESSION_LZW && Compression != COMPRESSION_DEFLATE && Compression != COMPRESSION_OLD_DEFLATE && Compression != COMPRESSION_ZSTD)
    {
        InOutPage.Predictor = PREDICTOR_NONE;
    }

    // The horizontal predictor differences integers of 8 bits or more, the floating-point one floats' bytes
    if ((Page.Predictor == PREDICTOR_HORIZONTAL && (bFloat || Bits < 8)) || (Page.Predictor == PREDICTOR_FLOAT && !bFloat) ||
        (Page.Predictor != PREDICTOR_NONE && Page.Predictor != PREDICTOR_HORIZONTAL && Page.Predictor != PREDICTOR_FLOAT))
    {
        OutError = FString::Printf(TEXT("it uses predictor %u on %u-bit %s samples, which TIFF doesn't define"), Page.Predictor, Bits, bFloat ? TEXT("float") : TEXT("integer"));
        return false;
    }

    // JPEG holds 8-bit grey or colour, every sample in each strip or tile
    if (bJPEG && (Bits != 8 || Page.SampleFormat != SAMPLE_FORMAT_UINT || Page.Planar != 1 || (Page.SamplesPerPixel != 1 && Page.SamplesPerPixel != 3)))
    {
        OutError = FString::Printf(TEXT("it holds %u %u-bit samples a pixel as JPEG, which this reader takes only as 8-bit grey or colour, all samples together"), Page.SamplesPerPixel, Bits);
        return false;
    }

    switch (Page.Photometric)
    {
        case PHOTOMETRIC_MIN_IS_WHITE: InOutPage.Color = ETIFFColor::InvertedGrey; InOutPage.NumColor = 1; break;
        case PHOTOMETRIC_MIN_IS_BLACK: InOutPage.Color = ETIFFColor::Grey;         InOutPage.NumColor = 1; break;
        case PHOTOMETRIC_RGB:          InOutPage.Color = ETIFFColor::RGB;          InOutPage.NumColor = 3; break;

        case PHOTOMETRIC_PALETTE:
            InOutPage.Color    = ETIFFColor::Palette;
            InOutPage.NumColor = 1;
            if (Bits > 8 || Page.SampleFormat != SAMPLE_FORMAT_UINT || uint64(Page.ColorMap.Size()) != (3ull << Bits))
            {
                OutError = FString::Printf(TEXT("its palette of %u-bit indices has %d entries where it needs %llu"), Bits, Page.ColorMap.Size(), 3ull << Math::Min<uint32>(Bits, 32));
                return false;
            }

            break;

        case PHOTOMETRIC_SEPARATED:
            InOutPage.Color    = ETIFFColor::CMYK;
            InOutPage.NumColor = 4;
            if (Page.InkSet != INK_SET_CMYK)
            {
                OutError = FString::Printf(TEXT("it's separated into inks other than CMYK (ink set %u), which this reader doesn't read"), Page.InkSet);
                return false;
            }

            break;

        // The JPEG decoder makes RGB of YCbCr
        case PHOTOMETRIC_YCBCR:
            InOutPage.Color    = ETIFFColor::RGB;
            InOutPage.NumColor = 3;
            if (!bJPEG)
            {
                OutError = FString(TEXT("its colours are YCbCr without JPEG compression, which this reader doesn't read"));
                return false;
            }

            break;

        default:
        {
            const CHAR_T* Name = GetRefusedColorName(Page.Photometric);
            OutError = Name ? FString::Printf(TEXT("its colours are %s, which this reader doesn't read"), Name) :
                              FString::Printf(TEXT("its photometric interpretation is %u, which TIFF doesn't define"), Page.Photometric);
            return false;
        }
    }

    if (Page.SamplesPerPixel < Page.NumColor)
    {
        OutError = FString::Printf(TEXT("it has %u samples a pixel, fewer than its colours need"), Page.SamplesPerPixel);
        return false;
    }

    return true;
}

// The page's samples as decoded, chunky whatever the file's layout: bytes for unsigned samples of 8 bits or fewer, floats for the rest
struct FTIFFSamples
{
    TArray64<uint8> Bytes;
    TArray64<float> Floats;
};

// Where a strip or tile goes: its size in pixels, its place in the image, and its plane, or -1 when it holds every sample
struct FTIFFBlock
{
    int64 Width  = 0;
    int64 Height = 0;
    int64 X      = 0;
    int64 Y      = 0;
    int32 Plane  = -1;

    /** @brief How many samples each pixel has in it, the bytes of a row, and the rows its data has to hold: a tile's all, a strip's in the image */
    int64 NumSamples = 0;
    int64 RowBytes   = 0;
    int64 NeededRows = 0;
};

// A strip or tile by its number: they run across and down, each plane's after the one before
static FTIFFBlock GetBlock(const FTIFFPage& Page, int64 Number)
{
    FTIFFBlock Block;
    Block.Width  = Page.bTiled ? Page.TileWidth : Page.Width;
    Block.Height = Page.bTiled ? Page.TileLength : static_cast<int64>(Page.RowsPerStrip);

    const int64 Across = (Page.Width + Block.Width - 1) / Block.Width;
    const int64 Down   = (Page.Height + Block.Height - 1) / Block.Height;
    const int64 Index  = Number % (Across * Down);
    Block.X          = (Index % Across) * Block.Width;
    Block.Y          = (Index / Across) * Block.Height;
    Block.Plane      = Page.Planar == PLANAR_SEPARATE ? static_cast<int32>(Number / (Across * Down)) : -1;
    Block.NumSamples = Block.Plane < 0 ? Page.SamplesPerPixel : 1;
    Block.RowBytes   = (Block.Width * Block.NumSamples * Page.BitsPerSample + 7) / 8;
    Block.NeededRows = Page.bTiled ? Block.Height : Math::Min(Block.Height, Page.Height - Block.Y);
    return Block;
}

// Whether a strip or tile's bytes are in the file and could unpack to what it needs
static bool CanHold(const FTIFFFile& File, const FTIFFPage& Page, const FTIFFBlock& Block, uint64 Offset, uint64 Bytes)
{
    const uint64 Ratio = GetLargestRatio(Page.Compression);
    return Offset <= File.Size && Bytes <= File.Size - Offset && (Ratio == 0 || uint64(Block.NeededRows * Block.RowBytes) / Ratio <= Bytes);
}

static bool IsByteSamples(const FTIFFPage& Page)
{
    return Page.SampleFormat == SAMPLE_FORMAT_UINT && Page.BitsPerSample <= 8;
}

// The floating-point predictor, as libtiff's fpAcc: a row's bytes summed with the bytes a pixel before, then regrouped from planes of each
// sample's bytes, its highest first, into samples whose bytes run from the highest
static void UndoFloatPredictor(uint8* Row, int64 RowBytes, int64 NumSamples, uint32 SampleBytes, int64 Stride, TArray64<uint8>& Scratch)
{
    for (int64 Index = Stride; Index < RowBytes; ++Index)
    {
        Row[Index] = static_cast<uint8>(Row[Index] + Row[Index - Stride]);
    }

    Scratch.Reset(Row, RowBytes);
    for (int64 Sample = 0; Sample < NumSamples; ++Sample)
    {
        for (uint32 Byte = 0; Byte < SampleBytes; ++Byte)
        {
            Row[Sample * SampleBytes + Byte] = Scratch[Byte * NumSamples + Sample];
        }
    }
}

// A sample's bits from a row, the highest bit first below a byte, whole bytes in the given order above
static uint64 ReadSampleBits(const uint8* Row, int64 Index, uint32 Bits, bool bBigEndian)
{
    if (Bits < 8)
    {
        const int64 Bit = Index * Bits;
        return (Row[Bit / 8] >> (8 - Bits - Bit % 8)) & ((1u << Bits) - 1u);
    }

    const uint32 Bytes = Bits / 8;
    const uint8* At    = Row + Index * Bytes;
    uint64       Value = 0;
    for (uint32 Byte = 0; Byte < Bytes; ++Byte)
    {
        Value |= uint64(At[Byte]) << (8 * (bBigEndian ? Bytes - 1 - Byte : Byte));
    }

    return Value;
}

// A deeper sample as a float: unsigned integers over their range, signed ones over their largest, floats as they are
static float ConvertSample(const FTIFFPage& Page, uint64 Value)
{
    const uint32 Bits = Page.BitsPerSample;
    if (Page.SampleFormat == SAMPLE_FORMAT_FLOAT)
    {
        if (Bits == 16)
        {
            FFloat16 Half;
            Half.Encoded = static_cast<uint16>(Value);
            return Half.GetFloat();
        }

        if (Bits == 32)
        {
            const uint32 Single = static_cast<uint32>(Value);
            float        Float  = 0.0f;
            Memory::Memcpy(&Float, &Single, sizeof(float));
            return Float;
        }

        double Double = 0.0;
        Memory::Memcpy(&Double, &Value, sizeof(double));
        return static_cast<float>(Double);
    }

    const uint64 Largest = Bits >= 64 ? ~0ull : (1ull << Bits) - 1ull;
    if (Page.SampleFormat == SAMPLE_FORMAT_INT)
    {
        const int64 Signed = static_cast<int64>(Value << (64 - Bits)) >> (64 - Bits);
        return Math::Max(static_cast<float>(double(Signed) / double(Largest >> 1)), -1.0f);
    }

    return static_cast<float>(double(Value) / double(Largest));
}

// A JPEG strip or tile: an abbreviated stream after the tables JPEGTables holds, or a whole one, decoded as 8-bit grey or RGB into the
// block's rows. As libtiff sets libjpeg up, YCbCr is made RGB and anything else is taken as the samples themselves
static bool DecodeJPEGBlock(const FTIFFFile& File, const FTIFFPage& Page, const uint8* Data, uint64 Size, int64 Samples, int64 NumColumns, int64 NeededRows, int64 RowBytes,
    TArray64<uint8>& OutBlock)
{
    FJPEGDecodeOptions Options;
    if (Page.TablesSize > 0)
    {
        Options.Tables     = File.Data + Page.TablesOffset;
        Options.TablesSize = Page.TablesSize;
    }

    Options.ColorSpace = Page.Photometric == PHOTOMETRIC_YCBCR ? EJPEGColorSpace::YCbCr : (Samples == 1 ? EJPEGColorSpace::Grey : EJPEGColorSpace::RGB);

    FJPEGImage Image;
    FString    Error;
    if (!JPEG::Read(Data, Size, true, Image, Error, Options) || Image.Precision != 8 || Image.NumComponents != Samples)
    {
        return false;
    }

    const bool bFits = Image.Width >= NumColumns && Image.Height >= NeededRows;
    for (int64 Row = 0; bFits && Row < Math::Min<int64>(Image.Height, OutBlock.Size() / RowBytes); ++Row)
    {
        const uint8* In  = Image.Pixels.Data() + Row * Image.Width * 4;
        uint8*       Out = OutBlock.Data() + Row * RowBytes;
        for (int64 Column = 0; Column < Math::Min<int64>(RowBytes / Samples, Image.Width); ++Column)
        {
            for (int64 Sample = 0; Sample < Samples; ++Sample)
            {
                Out[Column * Samples + Sample] = In[Column * 4 + Sample];
            }
        }
    }

    return bFits;
}

// A strip or tile, decompressed, its predictor undone and its samples put in their place in the page's; a tile is decompressed whole, the
// part of it past the image left out
static bool DecodeBlock(const FTIFFFile& File, const FTIFFPage& Page, const FTIFFBlock& Block, uint64 Offset, uint64 Bytes, TArray64<uint8>& Buffer, TArray64<uint8>& Scratch,
    FTIFFSamples& OutSamples)
{
    const int64  BlockSamples = Block.NumSamples;
    const uint32 Bits         = Page.BitsPerSample;
    const int64  RowSamples   = Block.Width * BlockSamples;
    const int64  RowBytes     = Block.RowBytes;
    const int64  NumRows      = Math::Min(Block.Height, Page.Height - Block.Y);
    const int64  NumColumns   = Math::Min(Block.Width, Page.Width - Block.X);
    const int64  NeededRows   = Block.NeededRows;
    if (!Buffer.TryResizeUninitialized(RowBytes * Block.Height))
    {
        return false;
    }

    // Bits filled from the lowest are put back highest first; a JPEG stream's are never filled so, as libtiff has it
    const uint8* Data = File.Data + Offset;
    if (Page.FillOrder == 2 && Page.Compression != COMPRESSION_JPEG)
    {
        Scratch.Reset(Data, static_cast<int64>(Bytes));
        for (uint8& Byte : Scratch)
        {
            Byte = static_cast<uint8>(((Byte * 0x0802u & 0x22110u) | (Byte * 0x8020u & 0x88440u)) * 0x10101u >> 16);
        }

        Data = Scratch.Data();
    }

    if (Page.Compression == COMPRESSION_JPEG ? !DecodeJPEGBlock(File, Page, Data, Bytes, BlockSamples, NumColumns, NeededRows, RowBytes, Buffer)
                                            : !DecompressBlock(Page.Compression, Data, Bytes, Buffer, uint64(NeededRows * RowBytes)))
    {
        return false;
    }

    // Floats with their predictor undone have their bytes from the highest whatever the file's order
    const bool  bFloatPredictor = Page.Predictor == PREDICTOR_FLOAT;
    const bool  bBigEndian      = File.bBigEndian || bFloatPredictor;
    const bool  bBytes          = IsByteSamples(Page);
    const int64 Mask            = Bits >= 64 ? -1 : int64((1ull << Bits) - 1ull);
    TArray<uint64> Previous;
    Previous.Resize(static_cast<int32>(BlockSamples));
    for (int64 Row = 0; Row < NumRows; ++Row)
    {
        uint8* RowData = Buffer.Data() + Row * RowBytes;
        if (bFloatPredictor)
        {
            UndoFloatPredictor(RowData, RowBytes, RowSamples, Bits / 8, BlockSamples, Scratch);
        }

        // The horizontal predictor's differences are summed along the row, each channel by itself, wrapping at the sample's size
        const int64 PixelBase = (Block.Y + Row) * Page.Width + Block.X;
        for (int64 Column = 0; Column < NumColumns; ++Column)
        {
            for (int64 Sample = 0; Sample < BlockSamples; ++Sample)
            {
                uint64 Value = ReadSampleBits(RowData, Column * BlockSamples + Sample, Bits, bBigEndian);
                if (Page.Predictor == PREDICTOR_HORIZONTAL && Column > 0)
                {
                    Value = (Value + Previous[static_cast<int32>(Sample)]) & uint64(Mask);
                }

                Previous[static_cast<int32>(Sample)] = Value;

                const int64 Channel = Block.Plane < 0 ? Sample : Block.Plane;
                const int64 Index   = (PixelBase + Column) * Page.SamplesPerPixel + Channel;
                if (bBytes)
                {
                    // Samples narrower than a byte widen to its range, palette indices aside
                    const bool bWiden = Bits < 8 && Page.Color != ETIFFColor::Palette;
                    OutSamples.Bytes[Index] = static_cast<uint8>(bWiden ? Value * 255 / uint64(Mask) : Value);
                }
                else
                {
                    OutSamples.Floats[Index] = ConvertSample(Page, Value);
                }
            }
        }
    }

    return true;
}

// A palette entry's 16-bit channel as 8 bits, rounded
static uint8 NarrowPaletteChannel(uint64 Value)
{
    return static_cast<uint8>((Math::Min<uint64>(Value, 65535) * 255 + 32767) / 65535);
}

// A row of the page's samples as RGBA: grey repeated, MinIsWhite inverted, palette indices looked up, CMYK as RGB without colour management,
// the first extra sample as alpha, unpremultiplied when it's associated; bytes for byte samples, floats otherwise
static void ConvertRow(const FTIFFPage& Page, const FTIFFSamples& Samples, int64 Row, FTIFFImage& OutImage)
{
    const bool   bAlpha  = Page.SamplesPerPixel > Page.NumColor;
    const uint64 Entries = Page.Color == ETIFFColor::Palette ? 1ull << Page.BitsPerSample : 0;
    for (int64 X = 0; X < Page.Width; ++X)
    {
        const int64 Source = (Row * Page.Width + X) * Page.SamplesPerPixel;
        const int64 Target = (Row * Page.Width + X) * 4;
        if (IsByteSamples(Page))
        {
            const uint8* In  = Samples.Bytes.Data() + Source;
            uint8*       Out = OutImage.Pixels.Data() + Target;
            switch (Page.Color)
            {
                case ETIFFColor::Grey:         Out[0] = Out[1] = Out[2] = In[0]; break;
                case ETIFFColor::InvertedGrey: Out[0] = Out[1] = Out[2] = static_cast<uint8>(255 - In[0]); break;
                case ETIFFColor::RGB:          Out[0] = In[0]; Out[1] = In[1]; Out[2] = In[2]; break;

                case ETIFFColor::Palette:
                    for (int32 Channel = 0; Channel < 3; ++Channel)
                    {
                        Out[Channel] = NarrowPaletteChannel(Page.ColorMap[static_cast<int32>(Channel * Entries + In[0])]);
                    }

                    break;

                case ETIFFColor::CMYK:
                    for (int32 Channel = 0; Channel < 3; ++Channel)
                    {
                        Out[Channel] = static_cast<uint8>(((255u - In[Channel]) * (255u - In[3]) + 127u) / 255u);
                    }

                    break;
            }

            Out[3] = bAlpha ? In[Page.NumColor] : 255;
            for (uint32 Channel = 0; bAlpha && Page.bAssociatedAlpha && Channel < 3; ++Channel)
            {
                Out[Channel] = Out[3] == 0 ? 0 : static_cast<uint8>(Math::Min<uint32>(255, (uint32(Out[Channel]) * 255 + Out[3] / 2) / Out[3]));
            }

            continue;
        }

        const float* In  = Samples.Floats.Data() + Source;
        float*       Out = OutImage.Colors.Data() + Target;
        for (int32 Channel = 0; Channel < 3; ++Channel)
        {
            switch (Page.Color)
            {
                case ETIFFColor::InvertedGrey: Out[Channel] = 1.0f - In[0]; break;
                case ETIFFColor::RGB:          Out[Channel] = In[Channel]; break;
                case ETIFFColor::CMYK:         Out[Channel] = (1.0f - In[Channel]) * (1.0f - In[3]); break;
                default:                       Out[Channel] = In[0]; break;
            }
        }

        Out[3] = bAlpha ? In[Page.NumColor] : 1.0f;
        for (uint32 Channel = 0; bAlpha && Page.bAssociatedAlpha && Channel < 3; ++Channel)
        {
            Out[Channel] = Out[3] == 0.0f ? 0.0f : Out[Channel] / Out[3];
        }
    }
}

// The image turned and mirrored as its orientation says it's stored, so its first row is the top and its first column the left: 2 to 4
// mirror it, and 5 to 8 swap its rows and columns too. False when there isn't memory for it
template<typename ArrayType>
static bool OrientPixels(uint32 Orientation, int64 Width, int64 Height, ArrayType& InOutPixels)
{
    if (Orientation <= 1 || InOutPixels.IsEmpty())
    {
        return true;
    }

    const bool  bSwap     = Orientation >= 5;
    const int64 NewWidth  = bSwap ? Height : Width;
    const int64 NewHeight = bSwap ? Width : Height;

    ArrayType Oriented;
    if (!Oriented.TryResizeUninitialized(InOutPixels.Size()))
    {
        return false;
    }

    for (int64 Y = 0; Y < NewHeight; ++Y)
    {
        for (int64 X = 0; X < NewWidth; ++X)
        {
            int64 StoredRow    = Y;
            int64 StoredColumn = X;
            switch (Orientation)
            {
                case 2: StoredRow = Y;              StoredColumn = Width - 1 - X; break;
                case 3: StoredRow = Height - 1 - Y; StoredColumn = Width - 1 - X; break;
                case 4: StoredRow = Height - 1 - Y; StoredColumn = X;             break;
                case 5: StoredRow = X;              StoredColumn = Y;             break;
                case 6: StoredRow = Height - 1 - X; StoredColumn = Y;             break;
                case 7: StoredRow = Height - 1 - X; StoredColumn = Width - 1 - Y; break;
                case 8: StoredRow = X;              StoredColumn = Width - 1 - Y; break;
            }

            Memory::Memcpy(Oriented.Data() + (Y * NewWidth + X) * 4, InOutPixels.Data() + (StoredRow * Width + StoredColumn) * 4, 4 * sizeof(typename ArrayType::ElementType));
        }
    }

    InOutPixels = ::Move(Oriented);
    return true;
}

bool TIFF::IsTIFF(const uint8* Data, uint64 Size)
{
    if (Size < 4)
    {
        return false;
    }

    const bool bLittle = Data[0] == 'I' && Data[1] == 'I' && (Data[2] == CLASSIC_MAGIC || Data[2] == BIGTIFF_MAGIC) && Data[3] == 0;
    const bool bBig    = Data[0] == 'M' && Data[1] == 'M' && Data[2] == 0 && (Data[3] == CLASSIC_MAGIC || Data[3] == BIGTIFF_MAGIC);
    return bLittle || bBig;
}

bool TIFF::Read(const uint8* Data, uint64 Size, bool bDecode, FTIFFImage& OutImage, FString& OutError, int32 PageIndex)
{
    TRACE_SCOPE(TEXT("TIFF: read"));
    OutImage = FTIFFImage();
    if (!IsTIFF(Data, Size) || Size < 8)
    {
        OutError = FString(TEXT("it doesn't start with a TIFF header"));
        return false;
    }

    FTIFFFile File;
    File.Data       = Data;
    File.Size       = Size;
    File.bBigEndian = Data[0] == 'M';
    File.bBigTIFF   = ReadUnsigned(File, 2, 2) == BIGTIFF_MAGIC;

    // A BigTIFF's header names 8-byte offsets and takes 16 bytes
    if (File.bBigTIFF && (Size < 16 || ReadUnsigned(File, 4, 2) != 8 || ReadUnsigned(File, 6, 2) != 0))
    {
        OutError = FString(TEXT("its BigTIFF header isn't valid"));
        return false;
    }

    TArray<FTIFFField> Fields;
    FTIFFPage          Page;
    const uint64       FirstPage = File.bBigTIFF ? ReadUnsigned(File, 8, 8) : ReadUnsigned(File, 4, 4);
    if (!FindPage(File, FirstPage, PageIndex, Fields, OutImage.NumPages, OutError) || !ReadPage(File, Fields, Page, OutError) || !CheckSupported(Page, OutError))
    {
        return false;
    }

    // Palettes and CMYK become RGB; an orientation that swaps rows and columns swaps the size
    const bool  bColor  = Page.Color == ETIFFColor::RGB || Page.Color == ETIFFColor::Palette || Page.Color == ETIFFColor::CMYK;
    const bool  bSwap   = Page.Orientation >= 5;
    OutImage.Width       = static_cast<int32>(bSwap ? Page.Height : Page.Width);
    OutImage.Height      = static_cast<int32>(bSwap ? Page.Width : Page.Height);
    OutImage.NumChannels = (bColor ? 3 : 1) + (Page.SamplesPerPixel > Page.NumColor ? 1 : 0);
    OutImage.bDeep       = !IsByteSamples(Page);
    OutImage.bHDR        = Page.SampleFormat == SAMPLE_FORMAT_FLOAT;
    OutImage.Warning     = Page.Color == ETIFFColor::CMYK ? FString(TEXT("its CMYK was converted to RGB without colour management")) : FString();
    OutImage.ICCProfile.Reset(File.Data + Page.ICCOffset, static_cast<int32>(Page.ICCSize));
    if (!bDecode)
    {
        return true;
    }

    // Strips of RowsPerStrip rows or tiles across and down, for every sample, or each plane's in turn
    const FTIFFBlock First     = GetBlock(Page, 0);
    const int64      Across    = (Page.Width + First.Width - 1) / First.Width;
    const int64      Down      = (Page.Height + First.Height - 1) / First.Height;
    const int64      NumPlanes = Page.Planar == PLANAR_SEPARATE ? Page.SamplesPerPixel : 1;
    if (int64(Page.Offsets.Size()) < Across * Down * NumPlanes)
    {
        OutError = FString::Printf(TEXT("it has %d %s where its image needs %lld"), Page.Offsets.Size(), Page.bTiled ? TEXT("tiles") : TEXT("strips"), Across * Down * NumPlanes);
        return false;
    }

    const auto SetFailed = [&](int32 Number)
    {
        OutError = FString::Printf(TEXT("%s %d's %llu bytes don't hold what it needs"), Page.bTiled ? TEXT("tile") : TEXT("strip"), Number, Page.ByteCounts[Number]);
        return false;
    };

    // What the file can't hold is refused before there's memory made for it
    const int32 NumBlocks = static_cast<int32>(Across * Down * NumPlanes);
    for (int32 Number = 0; Number < NumBlocks; ++Number)
    {
        if (!CanHold(File, Page, GetBlock(Page, Number), Page.Offsets[Number], Page.ByteCounts[Number]))
        {
            return SetFailed(Number);
        }
    }

    FTIFFSamples Samples;
    const int32  NumSamples = static_cast<int32>(Page.SamplesPerPixel);
    const bool   bMemory    = IsByteSamples(Page) ?
        ImageMemory::Allocate(Page.Width, Page.Height, NumSamples, Samples.Bytes, OutError) && ImageMemory::Allocate(Page.Width, Page.Height, 4, OutImage.Pixels, OutError) :
        ImageMemory::Allocate(Page.Width, Page.Height, NumSamples, Samples.Floats, OutError) && ImageMemory::Allocate(Page.Width, Page.Height, 4, OutImage.Colors, OutError);
    if (!bMemory)
    {
        return false;
    }

    // Several at once, as each has pixels or a plane of its own; of those that can't be decoded, the first is the one named
    FCriticalSection FailedCS;
    int32            Failed = NumBlocks;
    Tasks::ParallelForRange(NumBlocks, [&](int32 Begin, int32 End)
    {
        TArray64<uint8> Buffer;
        TArray64<uint8> Scratch;
        for (int32 Number = Begin; Number < End; ++Number)
        {
            if (!DecodeBlock(File, Page, GetBlock(Page, Number), Page.Offsets[Number], Page.ByteCounts[Number], Buffer, Scratch, Samples))
            {
                SCOPED_LOCK(FailedCS);
                Failed = Math::Min(Failed, Number);
                return;
            }
        }
    }, static_cast<int32>(Math::Clamp<int64>(PIXELS_PER_JOB / (First.Width * First.Height), 1, NumBlocks)));

    if (Failed < NumBlocks)
    {
        return SetFailed(Failed);
    }

    Tasks::ParallelFor(static_cast<int32>(Page.Height), [&](int32 Row)
    {
        ConvertRow(Page, Samples, Row, OutImage);
    }, static_cast<int32>(PIXELS_PER_JOB / Page.Width));

    if (!OrientPixels(Page.Orientation, Page.Width, Page.Height, OutImage.Pixels) || !OrientPixels(Page.Orientation, Page.Width, Page.Height, OutImage.Colors))
    {
        OutError = FString::Printf(TEXT("there isn't memory to turn its %lld x %lld pixels"), Page.Width, Page.Height);
        return false;
    }

    return true;
}
