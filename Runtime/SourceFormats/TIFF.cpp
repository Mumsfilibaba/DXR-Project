#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Templates/NumericLimits.h"
#include "SourceFormats/Compression.h"
#include "SourceFormats/TIFF.h"

// After the TIFF 6.0 specification (Adobe, 1992), and the BigTIFF and later compression and predictor extensions as libtiff reads them

static constexpr uint16 ClassicMagic = 42;
static constexpr uint16 BigTIFFMagic = 43;
static constexpr int32  MaxSide      = 65536;
static constexpr int32  MaxPages     = 4096;

static constexpr uint16 TagNewSubfileType      = 254;
static constexpr uint16 TagImageWidth          = 256;
static constexpr uint16 TagImageLength         = 257;
static constexpr uint16 TagBitsPerSample       = 258;
static constexpr uint16 TagCompression         = 259;
static constexpr uint16 TagPhotometric         = 262;
static constexpr uint16 TagStripOffsets        = 273;
static constexpr uint16 TagSamplesPerPixel     = 277;
static constexpr uint16 TagRowsPerStrip        = 278;
static constexpr uint16 TagStripByteCounts     = 279;
static constexpr uint16 TagPlanarConfiguration = 284;
static constexpr uint16 TagPredictor           = 317;
static constexpr uint16 TagTileWidth           = 322;
static constexpr uint16 TagExtraSamples        = 338;
static constexpr uint16 TagSampleFormat        = 339;

static constexpr uint32 CompressionNone        = 1;
static constexpr uint32 CompressionLZW         = 5;
static constexpr uint32 CompressionDeflate     = 8;
static constexpr uint32 CompressionPackBits    = 32773;
static constexpr uint32 CompressionOldDeflate  = 32946;

static constexpr uint32 PredictorNone       = 1;
static constexpr uint32 PredictorHorizontal = 2;

static constexpr uint32 LZWClear    = 256;
static constexpr uint32 LZWEnd      = 257;
static constexpr uint32 LZWFirst    = 258;
static constexpr uint32 LZWMaxCodes = 4096;

static constexpr uint32 PhotometricMinIsWhite = 0;
static constexpr uint32 PhotometricMinIsBlack = 1;
static constexpr uint32 PhotometricRGB        = 2;

static constexpr uint32 SampleFormatUInt      = 1;
static constexpr uint32 ExtraSampleAssociated = 1;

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

// What a page's fields say, with the defaults the specification gives
struct FTIFFPage
{
    int64          Width           = 0;
    int64          Height          = 0;
    uint32         SamplesPerPixel = 1;
    uint32         BitsPerSample   = 1;
    uint32         SampleFormat    = SampleFormatUInt;
    uint32         Compression     = CompressionNone;
    uint32         Photometric     = PhotometricMinIsBlack;
    uint32         Planar          = 1;
    uint32         Predictor       = 1;
    uint64         RowsPerStrip    = 0;
    bool           bTiled          = false;
    bool           bAssociatedAlpha = false;
    TArray<uint64> Offsets;
    TArray<uint64> ByteCounts;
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
    if (Offset + CountBytes > File.Size)
    {
        OutError = FString(TEXT("an image directory lies beyond the end of the file"));
        return false;
    }

    const uint64 NumEntries = ReadUnsigned(File, Offset, CountBytes);
    const uint64 Entries    = Offset + CountBytes;
    if (Entries + NumEntries * EntryBytes + ValueBytes > File.Size)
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
        if (GetTypeSize(Field.Type) != 0 && (Field.Count > File.Size || Field.Offset + Bytes > File.Size))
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

// The first full-resolution page: a reduced-resolution one, a thumbnail or preview, is passed over
static bool FindPage(const FTIFFFile& File, uint64 FirstOffset, TArray<FTIFFField>& OutFields, FString& OutError)
{
    uint64 Offset = FirstOffset;
    for (int32 Page = 0; Page < MaxPages && Offset != 0; ++Page)
    {
        uint64 Next = 0;
        if (!ReadDirectory(File, Offset, OutFields, Next, OutError))
        {
            return false;
        }

        uint64 SubfileType = 0;
        if (!ReadShared(File, OutFields, TagNewSubfileType, 0, SubfileType, OutError))
        {
            return false;
        }

        if ((SubfileType & 1) == 0)
        {
            return true;
        }

        Offset = Next;
    }

    OutError = FString(TEXT("it has no full-resolution image"));
    return false;
}

static bool ReadPage(const FTIFFFile& File, const TArray<FTIFFField>& Fields, FTIFFPage& OutPage, FString& OutError)
{
    uint64 Width = 0, Height = 0, Samples = 0, Bits = 0, Format = 0, Compression = 0, Photometric = 0, Planar = 0, Predictor = 0, RowsPerStrip = 0;
    if (!ReadShared(File, Fields, TagImageWidth, 0, Width, OutError) || !ReadShared(File, Fields, TagImageLength, 0, Height, OutError) ||
        !ReadShared(File, Fields, TagSamplesPerPixel, 1, Samples, OutError) || !ReadShared(File, Fields, TagBitsPerSample, 1, Bits, OutError) ||
        !ReadShared(File, Fields, TagSampleFormat, SampleFormatUInt, Format, OutError) || !ReadShared(File, Fields, TagCompression, CompressionNone, Compression, OutError) ||
        !ReadShared(File, Fields, TagPlanarConfiguration, 1, Planar, OutError) || !ReadShared(File, Fields, TagPredictor, 1, Predictor, OutError) ||
        !ReadShared(File, Fields, TagRowsPerStrip, 0xFFFFFFFFull, RowsPerStrip, OutError))
    {
        return false;
    }

    // Without a photometric field, few samples are grey and more are RGB
    if (!ReadShared(File, Fields, TagPhotometric, Samples >= 3 ? PhotometricRGB : PhotometricMinIsBlack, Photometric, OutError))
    {
        return false;
    }

    if (Width == 0 || Height == 0 || Width > MaxSide || Height > MaxSide || Samples == 0 || Samples > 64)
    {
        OutError = FString::Printf(TEXT("its size, %llu x %llu with %llu samples a pixel, isn't one that can be read"), Width, Height, Samples);
        return false;
    }

    OutPage.Width           = static_cast<int64>(Width);
    OutPage.Height          = static_cast<int64>(Height);
    OutPage.SamplesPerPixel = static_cast<uint32>(Samples);
    OutPage.BitsPerSample   = static_cast<uint32>(Bits);
    OutPage.SampleFormat    = static_cast<uint32>(Format == 4 ? SampleFormatUInt : Format);
    OutPage.Compression     = static_cast<uint32>(Compression);
    OutPage.Photometric     = static_cast<uint32>(Photometric);
    OutPage.Planar          = static_cast<uint32>(Planar);
    OutPage.Predictor       = static_cast<uint32>(Predictor);
    OutPage.RowsPerStrip    = Math::Clamp<uint64>(RowsPerStrip, 1, Height);
    OutPage.bTiled          = FindField(Fields, TagTileWidth) != nullptr;

    if (const FTIFFField* Extra = FindField(Fields, TagExtraSamples))
    {
        TArray<uint64> Kinds;
        OutPage.bAssociatedAlpha = ReadIntegers(File, *Extra, Kinds) && !Kinds.IsEmpty() && Kinds[0] == ExtraSampleAssociated;
    }

    const FTIFFField* Offsets = FindField(Fields, TagStripOffsets);
    const FTIFFField* Counts  = FindField(Fields, TagStripByteCounts);
    if (!OutPage.bTiled && (!Offsets || !Counts || !ReadIntegers(File, *Offsets, OutPage.Offsets) || !ReadIntegers(File, *Counts, OutPage.ByteCounts) ||
        OutPage.Offsets.Size() != OutPage.ByteCounts.Size()))
    {
        OutError = FString(TEXT("its strips aren't valid"));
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
            return LZWEnd;
        }

        uint32 Code = 0;
        for (uint32 Bit = 0; Bit < NumBits; ++Bit, ++Position)
        {
            const uint32 Value = bLowFirst ? (Data[Position / 8] >> (Position % 8)) & 1u : (Data[Position / 8] >> (7 - Position % 8)) & 1u;
            Code |= bLowFirst ? Value << Bit : Value << (NumBits - 1 - Bit);
        }

        return Code;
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

    uint16 Prefixes[LZWMaxCodes];
    uint8  Suffixes[LZWMaxCodes];
    uint8  Firsts[LZWMaxCodes];
    uint16 Lengths[LZWMaxCodes];
    for (uint32 Code = 0; Code < 256; ++Code)
    {
        Prefixes[Code] = 0;
        Suffixes[Code] = static_cast<uint8>(Code);
        Firsts[Code]   = static_cast<uint8>(Code);
        Lengths[Code]  = 1;
    }

    uint32 Next     = LZWFirst;
    uint32 Width    = 9;
    uint32 Previous = LZWMaxCodes;
    OutWritten = 0;
    while (OutWritten < Capacity)
    {
        const uint32 Code = Reader.Read(Width);
        if (Code == LZWEnd)
        {
            break;
        }

        if (Code == LZWClear)
        {
            Next     = LZWFirst;
            Width    = 9;
            Previous = LZWMaxCodes;
            continue;
        }

        // A code one past the table is the previous string and its own first byte
        if (Code > Next || Code >= LZWMaxCodes || (Code == Next && Previous == LZWMaxCodes) || (Code >= LZWFirst - 2 && Code < LZWFirst))
        {
            return false;
        }

        if (Previous != LZWMaxCodes && Next < LZWMaxCodes)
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
static bool DecompressBlock(uint32 Compression, const uint8* Data, uint64 Size, TArray<uint8>& InOutBlock, uint64 Needed)
{
    uint64 Written = 0;
    switch (Compression)
    {
        case CompressionNone:
            Written = Math::Min<uint64>(Size, uint64(InOutBlock.Size()));
            Memory::Memcpy(InOutBlock.Data(), Data, Written);
            break;

        case CompressionLZW:
            if (!DecodeLZW(Data, Size, InOutBlock.Data(), uint64(InOutBlock.Size()), Written))
            {
                return false;
            }

            break;

        case CompressionDeflate:
        case CompressionOldDeflate:
            if (!Inflate::DecompressZlib(Data, Size, InOutBlock.Data(), uint64(InOutBlock.Size()), &Written))
            {
                return false;
            }

            break;

        case CompressionPackBits:
            DecodePackBits(Data, Size, InOutBlock.Data(), uint64(InOutBlock.Size()), Written);
            break;

        default:
            return false;
    }

    return Written >= Needed;
}

// The horizontal predictor: each sample stored as the difference from the same channel of the pixel before it in the row
static void UndoHorizontalPredictor(const FTIFFPage& Page, uint8* Rows, int64 NumRows, int64 RowBytes)
{
    const int64 Stride = Page.SamplesPerPixel;
    for (int64 Row = 0; Row < NumRows; ++Row)
    {
        uint8* Samples = Rows + Row * RowBytes;
        for (int64 Index = Stride; Index < Page.Width * Stride; ++Index)
        {
            Samples[Index] = static_cast<uint8>(Samples[Index] + Samples[Index - Stride]);
        }
    }
}

// What this reader decodes so far: chunky strips of 8-bit unsigned samples, uncompressed or in LZW, Deflate or PackBits with or without the
// horizontal predictor, grey or RGB with an alpha among the extra samples
static bool CheckSupported(const FTIFFPage& Page, FString& OutError)
{
    const uint32 Compression = Page.Compression;
    if (Compression != CompressionNone && Compression != CompressionLZW && Compression != CompressionDeflate && Compression != CompressionOldDeflate &&
        Compression != CompressionPackBits)
    {
        const CHAR_T* Name = GetCompressionName(Page.Compression);
        OutError = Name ? FString::Printf(TEXT("it uses %s compression, which this reader doesn't read yet"), Name) :
                          FString::Printf(TEXT("it uses compression %u, which isn't one TIFF writers use"), Page.Compression);
        return false;
    }

    if (Page.bTiled || Page.Planar != 1)
    {
        OutError = FString(Page.bTiled ? TEXT("it's tiled, which this reader doesn't read yet") : TEXT("its samples are in separate planes, which this reader doesn't read yet"));
        return false;
    }

    if (Page.BitsPerSample != 8 || Page.SampleFormat != SampleFormatUInt)
    {
        OutError = FString::Printf(TEXT("its samples are %u-bit %s, which this reader doesn't read yet"), Page.BitsPerSample,
            Page.SampleFormat == 3 ? TEXT("floats") : (Page.SampleFormat == 2 ? TEXT("signed integers") : TEXT("integers")));
        return false;
    }

    if (Page.Predictor != PredictorNone && Page.Predictor != PredictorHorizontal)
    {
        OutError = Page.Predictor == 3 ? FString(TEXT("it uses the floating-point predictor, which this reader doesn't read yet")) :
                                         FString::Printf(TEXT("it uses predictor %u, which isn't one TIFF defines"), Page.Predictor);
        return false;
    }

    if (Page.Photometric != PhotometricMinIsWhite && Page.Photometric != PhotometricMinIsBlack && Page.Photometric != PhotometricRGB)
    {
        OutError = FString::Printf(TEXT("its photometric interpretation is %u, which this reader doesn't read yet"), Page.Photometric);
        return false;
    }

    const uint32 NumColor = Page.Photometric == PhotometricRGB ? 3 : 1;
    if (Page.SamplesPerPixel < NumColor)
    {
        OutError = FString::Printf(TEXT("it has %u samples a pixel, fewer than its colours need"), Page.SamplesPerPixel);
        return false;
    }

    return true;
}

// A row of chunky 8-bit samples as RGBA: grey repeated, MinIsWhite inverted, the first extra sample as alpha, unpremultiplied when it's
// associated
static void ConvertRow(const FTIFFPage& Page, const uint8* Row, uint8* OutPixels)
{
    const uint32 NumColor = Page.Photometric == PhotometricRGB ? 3 : 1;
    const bool   bAlpha   = Page.SamplesPerPixel > NumColor;
    for (int64 X = 0; X < Page.Width; ++X)
    {
        const uint8* Samples = Row + X * Page.SamplesPerPixel;
        uint8*       Pixel   = OutPixels + X * 4;
        for (uint32 Channel = 0; Channel < 3; ++Channel)
        {
            const uint8 Value = Samples[NumColor == 3 ? Channel : 0];
            Pixel[Channel] = Page.Photometric == PhotometricMinIsWhite ? static_cast<uint8>(255 - Value) : Value;
        }

        Pixel[3] = bAlpha ? Samples[NumColor] : 255;
        if (bAlpha && Page.bAssociatedAlpha)
        {
            for (uint32 Channel = 0; Channel < 3; ++Channel)
            {
                Pixel[Channel] = Pixel[3] == 0 ? 0 : static_cast<uint8>(Math::Min<uint32>(255, (uint32(Pixel[Channel]) * 255 + Pixel[3] / 2) / Pixel[3]));
            }
        }
    }
}

bool TIFF::IsTIFF(const uint8* Data, uint64 Size)
{
    if (Size < 4)
    {
        return false;
    }

    const bool bLittle = Data[0] == 'I' && Data[1] == 'I' && (Data[2] == ClassicMagic || Data[2] == BigTIFFMagic) && Data[3] == 0;
    const bool bBig    = Data[0] == 'M' && Data[1] == 'M' && Data[2] == 0 && (Data[3] == ClassicMagic || Data[3] == BigTIFFMagic);
    return bLittle || bBig;
}

bool TIFF::Read(const uint8* Data, uint64 Size, bool bDecode, FTIFFImage& OutImage, FString& OutError)
{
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
    if (ReadUnsigned(File, 2, 2) == BigTIFFMagic)
    {
        OutError = FString(TEXT("it's a BigTIFF, which this reader doesn't read yet"));
        return false;
    }

    TArray<FTIFFField> Fields;
    FTIFFPage          Page;
    if (!FindPage(File, ReadUnsigned(File, 4, 4), Fields, OutError) || !ReadPage(File, Fields, Page, OutError) || !CheckSupported(Page, OutError))
    {
        return false;
    }

    const uint32 NumColor = Page.Photometric == PhotometricRGB ? 3 : 1;
    OutImage.Width       = static_cast<int32>(Page.Width);
    OutImage.Height      = static_cast<int32>(Page.Height);
    OutImage.NumChannels = static_cast<int32>(NumColor + (Page.SamplesPerPixel > NumColor ? 1 : 0));
    if (!bDecode)
    {
        return true;
    }

    // Each strip holds RowsPerStrip rows, the last what's left
    const int64  RowBytes  = Page.Width * Page.SamplesPerPixel;
    const uint64 NumStrips = (uint64(Page.Height) + Page.RowsPerStrip - 1) / Page.RowsPerStrip;
    if (uint64(Page.Offsets.Size()) < NumStrips)
    {
        OutError = FString::Printf(TEXT("it has %d strips where its rows need %llu"), Page.Offsets.Size(), NumStrips);
        return false;
    }

    // Each strip decompressed into a buffer of all its rows, the last strip's rows past the image ignored
    TArray<uint8> Block;
    Block.Resize(static_cast<int32>(int64(Page.RowsPerStrip) * RowBytes));
    OutImage.Pixels.Resize(static_cast<int32>(Page.Width * Page.Height * 4));
    for (uint64 Strip = 0; Strip < NumStrips; ++Strip)
    {
        const int64  FirstRow = static_cast<int64>(Strip * Page.RowsPerStrip);
        const int64  NumRows  = Math::Min<int64>(static_cast<int64>(Page.RowsPerStrip), Page.Height - FirstRow);
        const uint64 Offset   = Page.Offsets[static_cast<int32>(Strip)];
        const uint64 Bytes    = Page.ByteCounts[static_cast<int32>(Strip)];
        if (Offset > Size || Bytes > Size - Offset || !DecompressBlock(Page.Compression, Data + Offset, Bytes, Block, uint64(NumRows * RowBytes)))
        {
            OutError = FString::Printf(TEXT("strip %llu's %llu bytes don't hold the %lld its %lld rows need"), Strip, Bytes, NumRows * RowBytes, NumRows);
            return false;
        }

        if (Page.Predictor == PredictorHorizontal)
        {
            UndoHorizontalPredictor(Page, Block.Data(), NumRows, RowBytes);
        }

        for (int64 Row = 0; Row < NumRows; ++Row)
        {
            ConvertRow(Page, Block.Data() + Row * RowBytes, OutImage.Pixels.Data() + (FirstRow + Row) * Page.Width * 4);
        }
    }

    return true;
}
