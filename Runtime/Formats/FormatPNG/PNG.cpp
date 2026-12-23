#include "Core/Compression/Deflate.h"
#include "Core/Compression/Inflate.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Filesystem/File.h"
#include "Core/Image/Exif.h"
#include "Core/Image/ImageMemory.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/ByteOrder.h"
#include "Core/Misc/CRC.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Templates/NumericLimits.h"
#include "FormatPNG/PNG.h"

static constexpr uint8 SIGNATURE[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };

static constexpr uint32 MakeChunkType(char A, char B, char C, char D)
{
    return (uint32(uint8(A)) << 24) | (uint32(uint8(B)) << 16) | (uint32(uint8(C)) << 8) | uint32(uint8(D));
}

static constexpr uint32 CHUNK_IHDR = MakeChunkType('I', 'H', 'D', 'R');
static constexpr uint32 CHUNK_PLTE = MakeChunkType('P', 'L', 'T', 'E');
static constexpr uint32 CHUNK_IDAT = MakeChunkType('I', 'D', 'A', 'T');
static constexpr uint32 CHUNK_IEND = MakeChunkType('I', 'E', 'N', 'D');
static constexpr uint32 CHUNK_TRNS = MakeChunkType('t', 'R', 'N', 'S');
static constexpr uint32 CHUNK_GAMA = MakeChunkType('g', 'A', 'M', 'A');
static constexpr uint32 CHUNK_CHRM = MakeChunkType('c', 'H', 'R', 'M');
static constexpr uint32 CHUNK_SRGB = MakeChunkType('s', 'R', 'G', 'B');
static constexpr uint32 CHUNK_ICCP = MakeChunkType('i', 'C', 'C', 'P');
static constexpr uint32 CHUNK_EXIF = MakeChunkType('e', 'X', 'I', 'f');
static constexpr uint32 CHUNK_CICP = MakeChunkType('c', 'I', 'C', 'P');
static constexpr uint32 CHUNK_ACTL = MakeChunkType('a', 'c', 'T', 'L');
static constexpr uint32 CHUNK_CGBI = MakeChunkType('C', 'g', 'B', 'I');

// The most an iCCP profile is inflated to; a larger one is left out rather than read
static constexpr uint64 MAX_PROFILE_SIZE = uint64(64) << 20;

// Room past the image data's size for a stream that holds a little more, which libpng only warns of
static constexpr uint64 EXTRA_DATA_ROOM = uint64(64) << 10;

// The most of the image data one IDAT chunk takes when writing; a chunk's length can't pass 2^31 - 1
static constexpr int64 MAX_WRITTEN_CHUNK = int64(1) << 30;

// Where each of Adam7's passes starts and how far apart its pixels are
struct FAdam7Pass
{
    int32 X;
    int32 Y;
    int32 StepX;
    int32 StepY;
};

static constexpr FAdam7Pass ADAM7_PASSES[7] = { { 0, 0, 8, 8 }, { 4, 0, 8, 8 }, { 0, 4, 4, 8 }, { 2, 0, 4, 4 }, { 0, 2, 2, 4 }, { 1, 0, 2, 2 }, { 0, 1, 1, 2 } };

// What the chunks before the image data say about how to read it
struct FPNGHeader
{
    int32         Width       = 0;
    int32         Height      = 0;
    int32         BitDepth    = 0;
    EPNGColorType ColorType   = EPNGColorType::Grey;
    bool          bInterlaced = false;
    uint8         Palette[256 * 4];
    int32         NumPaletteEntries = 0;
    bool          bTransparency     = false;
    uint16        Key[3]            = { 0, 0, 0 };
};

static FString GetChunkName(uint32 Type)
{
    const ANSICHAR Name[5] = { ANSICHAR(Type >> 24), ANSICHAR(Type >> 16), ANSICHAR(Type >> 8), ANSICHAR(Type), 0 };
    return StringCast<CHAR_T>(Name).ToString();
}

// The samples a stored pixel holds: a palette image stores its indices
static int32 GetStoredChannels(EPNGColorType Type)
{
    switch (Type)
    {
        case EPNGColorType::RGB:       return 3;
        case EPNGColorType::GreyAlpha: return 2;
        case EPNGColorType::RGBA:      return 4;
        default:                       return 1;
    }
}

static bool IsValidDepth(EPNGColorType Type, int32 Depth)
{
    switch (Type)
    {
        case EPNGColorType::Grey:    return Depth == 1 || Depth == 2 || Depth == 4 || Depth == 8 || Depth == 16;
        case EPNGColorType::Palette: return Depth == 1 || Depth == 2 || Depth == 4 || Depth == 8;
        case EPNGColorType::RGB:
        case EPNGColorType::GreyAlpha:
        case EPNGColorType::RGBA:    return Depth == 8 || Depth == 16;
    }

    return false;
}

static uint8 PaethPredict(int32 Left, int32 Up, int32 UpLeft)
{
    const int32 Estimate       = Left + Up - UpLeft;
    const int32 LeftDistance   = Math::Abs(Estimate - Left);
    const int32 UpDistance     = Math::Abs(Estimate - Up);
    const int32 UpLeftDistance = Math::Abs(Estimate - UpLeft);
    if (LeftDistance <= UpDistance && LeftDistance <= UpLeftDistance)
    {
        return static_cast<uint8>(Left);
    }

    return static_cast<uint8>(UpDistance <= UpLeftDistance ? Up : UpLeft);
}

// A row's filter undone in place, from the row above it, all zeros for a pass's first
static bool Unfilter(uint8 Filter, uint8* Row, const uint8* Above, int64 RowBytes, int32 PixelBytes)
{
    switch (Filter)
    {
        case 0:
        {
            return true;
        }

        case 1:
        {
            for (int64 Index = PixelBytes; Index < RowBytes; ++Index)
            {
                Row[Index] = static_cast<uint8>(Row[Index] + Row[Index - PixelBytes]);
            }

            return true;
        }

        case 2:
        {
            for (int64 Index = 0; Index < RowBytes; ++Index)
            {
                Row[Index] = static_cast<uint8>(Row[Index] + Above[Index]);
            }

            return true;
        }

        case 3:
        {
            for (int64 Index = 0; Index < RowBytes; ++Index)
            {
                const int32 Left = Index >= PixelBytes ? Row[Index - PixelBytes] : 0;
                Row[Index] = static_cast<uint8>(Row[Index] + ((Left + Above[Index]) >> 1));
            }

            return true;
        }

        case 4:
        {
            for (int64 Index = 0; Index < RowBytes; ++Index)
            {
                const int32 Left   = Index >= PixelBytes ? Row[Index - PixelBytes] : 0;
                const int32 UpLeft = Index >= PixelBytes ? Above[Index - PixelBytes] : 0;
                Row[Index] = static_cast<uint8>(Row[Index] + PaethPredict(Left, Above[Index], UpLeft));
            }

            return true;
        }
    }

    return false;
}

// A sample of a row as stored: big-endian at 16 bits, a byte at 8, packed from the high bits at fewer
static uint32 GetSample(const uint8* Row, int64 Sample, int32 Depth)
{
    switch (Depth)
    {
        case 16: return ByteOrder::ReadBigEndian<uint16>(Row + Sample * 2);
        case 8:  return Row[Sample];
    }

    const int64 Bit   = Sample * Depth;
    const int32 Shift = 8 - Depth - static_cast<int32>(Bit & 7);
    return (uint32(Row[Bit >> 3]) >> Shift) & ((1u << Depth) - 1);
}

// One stored pixel as RGBA at the image's depth: a palette looked up, grey of fewer than 8 bits scaled to 8 as libpng and stb_image do,
// alpha from tRNS where there's no alpha channel
static void ExpandPixel(const FPNGHeader& Header, const uint8* Row, int64 X, uint32* OutRGBA)
{
    const int32  Depth   = Header.BitDepth;
    const uint32 Maximum = Depth == 16 ? 65535u : 255u;
    switch (Header.ColorType)
    {
        case EPNGColorType::Grey:
        {
            const uint32 Grey = GetSample(Row, X, Depth);
            const uint32 Scale = Depth < 8 ? 255u / ((1u << Depth) - 1u) : 1u;
            OutRGBA[0] = OutRGBA[1] = OutRGBA[2] = Grey * Scale;
            OutRGBA[3] = Header.bTransparency && Grey == Header.Key[0] ? 0u : Maximum;
            break;
        }

        case EPNGColorType::RGB:
        {
            OutRGBA[0] = GetSample(Row, X * 3, Depth);
            OutRGBA[1] = GetSample(Row, X * 3 + 1, Depth);
            OutRGBA[2] = GetSample(Row, X * 3 + 2, Depth);
            const bool bKey = Header.bTransparency && OutRGBA[0] == Header.Key[0] && OutRGBA[1] == Header.Key[1] && OutRGBA[2] == Header.Key[2];
            OutRGBA[3] = bKey ? 0u : Maximum;
            break;
        }

        case EPNGColorType::Palette:
        {
            // An index past the palette, which the file shouldn't have, reads as opaque black
            const uint32 Index = GetSample(Row, X, Depth);
            if (Index < static_cast<uint32>(Header.NumPaletteEntries))
            {
                OutRGBA[0] = Header.Palette[Index * 4];
                OutRGBA[1] = Header.Palette[Index * 4 + 1];
                OutRGBA[2] = Header.Palette[Index * 4 + 2];
                OutRGBA[3] = Header.Palette[Index * 4 + 3];
            }
            else
            {
                OutRGBA[0] = OutRGBA[1] = OutRGBA[2] = 0;
                OutRGBA[3] = 255;
            }

            break;
        }

        case EPNGColorType::GreyAlpha:
        {
            OutRGBA[0] = OutRGBA[1] = OutRGBA[2] = GetSample(Row, X * 2, Depth);
            OutRGBA[3] = GetSample(Row, X * 2 + 1, Depth);
            break;
        }

        case EPNGColorType::RGBA:
        {
            for (int32 Channel = 0; Channel < 4; ++Channel)
            {
                OutRGBA[Channel] = GetSample(Row, X * 4 + Channel, Depth);
            }

            break;
        }
    }
}

// A whole row of 8-bit samples without a key colour as RGBA bytes, the layouts most files have; false for the others, which go a pixel
// at a time
static bool ExpandRow8(const FPNGHeader& Header, const uint8* Row, int64 Width, uint8* OutRGBA)
{
    if (Header.BitDepth != 8 || (Header.bTransparency && Header.ColorType != EPNGColorType::Palette))
    {
        return false;
    }

    switch (Header.ColorType)
    {
        case EPNGColorType::RGBA:
        {
            Memory::Memcpy(OutRGBA, Row, static_cast<uint64>(Width) * 4);
            return true;
        }

        case EPNGColorType::RGB:
        {
            for (int64 X = 0; X < Width; ++X, Row += 3, OutRGBA += 4)
            {
                OutRGBA[0] = Row[0];
                OutRGBA[1] = Row[1];
                OutRGBA[2] = Row[2];
                OutRGBA[3] = 255;
            }

            return true;
        }

        case EPNGColorType::Grey:
        {
            for (int64 X = 0; X < Width; ++X, ++Row, OutRGBA += 4)
            {
                OutRGBA[0] = OutRGBA[1] = OutRGBA[2] = Row[0];
                OutRGBA[3] = 255;
            }

            return true;
        }

        case EPNGColorType::GreyAlpha:
        {
            for (int64 X = 0; X < Width; ++X, Row += 2, OutRGBA += 4)
            {
                OutRGBA[0] = OutRGBA[1] = OutRGBA[2] = Row[0];
                OutRGBA[3] = Row[1];
            }

            return true;
        }

        default:
        {
            return false;
        }
    }
}

// The bytes a row of Width stored pixels takes, without its filter byte
static int64 GetRowBytes(const FPNGHeader& Header, int64 Width)
{
    return (Width * GetStoredChannels(Header.ColorType) * Header.BitDepth + 7) / 8;
}

// An iCCP profile inflated, its size unknown until it is, in buffers that grow until it fits or passes MAX_PROFILE_SIZE
static bool InflateProfile(const uint8* Data, uint64 Size, TArray<uint8>& OutProfile)
{
    for (uint64 Capacity = uint64(64) << 10; Capacity <= MAX_PROFILE_SIZE; Capacity *= 4)
    {
        OutProfile.ResizeUninitialized(static_cast<int32>(Capacity));
        uint64 Written = 0;
        if (Inflate::DecompressZlib(Data, Size, OutProfile.Data(), Capacity, &Written))
        {
            OutProfile.Resize(static_cast<int32>(Written));
            return true;
        }
    }

    OutProfile.Clear();
    return false;
}

static bool DecodeImage(const FPNGHeader& Header, const TArray64<uint8>& Compressed, FPNGImage& OutImage, FString& OutError)
{
    TRACE_SCOPE(TEXT("PNG: decode"));
    if (!ImageMemory::CheckSize(Header.Width, Header.Height, OutError))
    {
        return false;
    }

    const int32 PixelBytes = Math::Max((GetStoredChannels(Header.ColorType) * Header.BitDepth) / 8, 1);
    const int32 NumPasses  = Header.bInterlaced ? 7 : 1;

    // The filtered rows of every pass, each a filter byte and its row
    uint64 RawSize = 0;
    for (int32 Pass = 0; Pass < NumPasses; ++Pass)
    {
        const FAdam7Pass& Layout = Header.bInterlaced ? ADAM7_PASSES[Pass] : FAdam7Pass{ 0, 0, 1, 1 };
        const int64       Width  = (int64(Header.Width) - Layout.X + Layout.StepX - 1) / Layout.StepX;
        const int64       Height = (int64(Header.Height) - Layout.Y + Layout.StepY - 1) / Layout.StepY;
        if (Width > 0 && Height > 0)
        {
            RawSize += static_cast<uint64>(Height) * static_cast<uint64>(1 + GetRowBytes(Header, Width));
        }
    }

    // DEFLATE makes at most 1032 bytes of each one, so a size past that is a lie the rows needn't be made room for
    TArray64<uint8> Raw;
    if (RawSize / 1032 > static_cast<uint64>(Compressed.Size()))
    {
        OutError = FString::Printf(TEXT("its image data doesn't inflate to the %llu bytes its header says it takes"), RawSize);
        return false;
    }

    if (!Raw.TryResizeUninitialized(static_cast<int64>(RawSize + EXTRA_DATA_ROOM)))
    {
        OutError = FString::Printf(TEXT("there isn't memory for its %llu bytes of image data"), RawSize);
        return false;
    }

    uint64 Written = 0;
    {
        TRACE_SCOPE(TEXT("PNG: inflate"));
        if (!Inflate::DecompressZlib(Compressed.Data(), static_cast<uint64>(Compressed.Size()), Raw.Data(), static_cast<uint64>(Raw.Size()), &Written) || Written < RawSize)
        {
            OutError = FString::Printf(TEXT("its image data doesn't inflate to the %llu bytes its header says it takes"), RawSize);
            return false;
        }
    }

    const bool bDeep = Header.BitDepth == 16;
    if (!(bDeep ? ImageMemory::Allocate(Header.Width, Header.Height, 4, OutImage.Samples, OutError) : ImageMemory::Allocate(Header.Width, Header.Height, 4, OutImage.Pixels, OutError)))
    {
        return false;
    }

    TArray64<uint8> ZeroRow;
    uint8*          Cursor = Raw.Data();
    for (int32 Pass = 0; Pass < NumPasses; ++Pass)
    {
        const FAdam7Pass& Layout   = Header.bInterlaced ? ADAM7_PASSES[Pass] : FAdam7Pass{ 0, 0, 1, 1 };
        const int64       Width    = (int64(Header.Width) - Layout.X + Layout.StepX - 1) / Layout.StepX;
        const int64       Height   = (int64(Header.Height) - Layout.Y + Layout.StepY - 1) / Layout.StepY;
        const int64       RowBytes = GetRowBytes(Header, Width);
        if (Width <= 0 || Height <= 0)
        {
            continue;
        }

        ZeroRow.Reset(RowBytes, 0);
        const uint8* Above = ZeroRow.Data();
        for (int64 PassY = 0; PassY < Height; ++PassY)
        {
            const uint8 Filter = Cursor[0];
            uint8*      Row    = Cursor + 1;
            if (!Unfilter(Filter, Row, Above, RowBytes, PixelBytes))
            {
                OutError = FString::Printf(TEXT("row %lld has filter %u, which isn't one of PNG's five"), PassY, uint32(Filter));
                return false;
            }

            const int64 Y = Layout.Y + PassY * Layout.StepY;
            if (bDeep || Layout.StepX != 1 || !ExpandRow8(Header, Row, Width, OutImage.Pixels.Data() + Y * Header.Width * 4))
            {
                for (int64 PassX = 0; PassX < Width; ++PassX)
                {
                    uint32      RGBA[4];
                    const int64 Texel = Y * Header.Width + Layout.X + PassX * Layout.StepX;
                    ExpandPixel(Header, Row, PassX, RGBA);
                    for (int32 Channel = 0; Channel < 4; ++Channel)
                    {
                        if (bDeep)
                        {
                            OutImage.Samples[Texel * 4 + Channel] = static_cast<uint16>(RGBA[Channel]);
                        }
                        else
                        {
                            OutImage.Pixels[Texel * 4 + Channel] = static_cast<uint8>(RGBA[Channel]);
                        }
                    }
                }
            }

            Above   = Row;
            Cursor += 1 + RowBytes;
        }
    }

    return true;
}

bool PNG::IsPNG(const uint8* Data, uint64 Size)
{
    return Size >= sizeof(SIGNATURE) && Memory::Memcmp(Data, SIGNATURE, sizeof(SIGNATURE)) == 0;
}

bool PNG::Read(const uint8* Data, uint64 Size, bool bDecode, FPNGImage& OutImage, FString& OutError)
{
    TRACE_SCOPE(TEXT("PNG: read"));
    OutImage = FPNGImage();
    if (!IsPNG(Data, Size))
    {
        OutError = FString(TEXT("it doesn't start with the PNG signature"));
        return false;
    }

    FPNGHeader      Header;
    TArray64<uint8> Compressed;
    bool            bHeader   = false;
    bool            bImage    = false;
    bool            bImageEnd = false;
    bool            bEnd      = false;
    uint64          Offset    = sizeof(SIGNATURE);
    while (!bEnd && Offset < Size)
    {
        if (Size - Offset < 12)
        {
            OutError = FString(TEXT("it ends inside a chunk"));
            return false;
        }

        const uint32 Length = ByteOrder::ReadBigEndian<uint32>(Data + Offset);
        const uint32 Type   = ByteOrder::ReadBigEndian<uint32>(Data + Offset + 4);
        if (Length > 0x7FFFFFFFu || Size - Offset - 12 < Length)
        {
            OutError = FString::Printf(TEXT("its %s chunk runs past the end of the file"), *GetChunkName(Type));
            return false;
        }

        const uint8* Chunk = Data + Offset + 8;
        if (CRC32::Generate(Data + Offset + 4, uint64(Length) + 4) != ByteOrder::ReadBigEndian<uint32>(Chunk + Length))
        {
            OutError = FString::Printf(TEXT("its %s chunk fails its CRC"), *GetChunkName(Type));
            return false;
        }

        Offset += uint64(Length) + 12;
        if (Type == CHUNK_CGBI)
        {
            OutError = FString(TEXT("it's an Apple CgBI image, made for iOS apps rather than as a PNG others read"));
            return false;
        }

        if (!bHeader && Type != CHUNK_IHDR)
        {
            OutError = FString::Printf(TEXT("its first chunk is %s rather than IHDR"), *GetChunkName(Type));
            return false;
        }

        // Image data comes in consecutive chunks, after which the image is whole
        if (bImage && Type != CHUNK_IDAT)
        {
            bImageEnd = true;
        }

        switch (Type)
        {
            case CHUNK_IHDR:
            {
                if (bHeader || Length != 13)
                {
                    OutError = FString(TEXT("its IHDR chunk isn't the one 13-byte header"));
                    return false;
                }

                const uint32 Width  = ByteOrder::ReadBigEndian<uint32>(Chunk);
                const uint32 Height = ByteOrder::ReadBigEndian<uint32>(Chunk + 4);
                Header.BitDepth  = Chunk[8];
                Header.ColorType = static_cast<EPNGColorType>(Chunk[9]);
                if (Width == 0 || Height == 0 || Width > 0x7FFFFFFFu || Height > 0x7FFFFFFFu)
                {
                    OutError = FString::Printf(TEXT("it's %ux%u, which isn't a size a PNG can be"), Width, Height);
                    return false;
                }

                const uint8 Color = Chunk[9];
                if ((Color != 0 && Color != 2 && Color != 3 && Color != 4 && Color != 6) || !IsValidDepth(Header.ColorType, Header.BitDepth))
                {
                    OutError = FString::Printf(TEXT("its colour type %u at %d bits isn't one PNG has"), uint32(Color), Header.BitDepth);
                    return false;
                }

                if (Chunk[10] != 0 || Chunk[11] != 0 || Chunk[12] > 1)
                {
                    OutError = FString::Printf(TEXT("its compression %u, filter method %u or interlacing %u isn't one PNG has"), uint32(Chunk[10]), uint32(Chunk[11]), uint32(Chunk[12]));
                    return false;
                }

                Header.Width       = static_cast<int32>(Width);
                Header.Height      = static_cast<int32>(Height);
                Header.bInterlaced = Chunk[12] == 1;
                bHeader            = true;
                break;
            }

            case CHUNK_PLTE:
            {
                // A grey image can't have one, and an RGB image's only suggests colours: both are left as they are
                if (Header.ColorType != EPNGColorType::Palette)
                {
                    break;
                }

                if (Length == 0 || Length % 3 != 0 || Length / 3 > (1u << Header.BitDepth) || bImage)
                {
                    OutError = FString::Printf(TEXT("its PLTE chunk of %u bytes isn't a palette its %d-bit indices take"), Length, Header.BitDepth);
                    return false;
                }

                Header.NumPaletteEntries = static_cast<int32>(Length / 3);
                for (int32 Entry = 0; Entry < Header.NumPaletteEntries; ++Entry)
                {
                    Header.Palette[Entry * 4]     = Chunk[Entry * 3];
                    Header.Palette[Entry * 4 + 1] = Chunk[Entry * 3 + 1];
                    Header.Palette[Entry * 4 + 2] = Chunk[Entry * 3 + 2];
                    Header.Palette[Entry * 4 + 3] = 255;
                }

                break;
            }

            case CHUNK_TRNS:
            {
                // An alpha for each palette entry up to its length, or the one grey or RGB colour that's transparent, in the low bits of 16;
                // the colour types with alpha can't have one, which libpng ignores
                const uint32 KeyMask = (1u << Header.BitDepth) - 1;
                if (Header.ColorType == EPNGColorType::Palette && Header.NumPaletteEntries > 0 && Length <= static_cast<uint32>(Header.NumPaletteEntries))
                {
                    for (uint32 Entry = 0; Entry < Length; ++Entry)
                    {
                        Header.Palette[Entry * 4 + 3] = Chunk[Entry];
                    }

                    Header.bTransparency = true;
                }
                else if (Header.ColorType == EPNGColorType::Grey && Length == 2)
                {
                    Header.Key[0]        = ByteOrder::ReadBigEndian<uint16>(Chunk) & KeyMask;
                    Header.bTransparency = true;
                }
                else if (Header.ColorType == EPNGColorType::RGB && Length == 6)
                {
                    Header.Key[0]        = ByteOrder::ReadBigEndian<uint16>(Chunk) & KeyMask;
                    Header.Key[1]        = ByteOrder::ReadBigEndian<uint16>(Chunk + 2) & KeyMask;
                    Header.Key[2]        = ByteOrder::ReadBigEndian<uint16>(Chunk + 4) & KeyMask;
                    Header.bTransparency = true;
                }

                break;
            }

            case CHUNK_IDAT:
            {
                if (bImageEnd)
                {
                    OutError = FString(TEXT("its IDAT chunks aren't one after another"));
                    return false;
                }

                if (Header.ColorType == EPNGColorType::Palette && Header.NumPaletteEntries == 0)
                {
                    OutError = FString(TEXT("its palette image has no PLTE chunk before its image data"));
                    return false;
                }

                bImage = true;
                if (!bDecode)
                {
                    bEnd = true;
                    break;
                }

                Compressed.Append(Chunk, static_cast<int64>(Length));
                break;
            }

            case CHUNK_IEND:
            {
                bEnd = true;
                break;
            }

            case CHUNK_GAMA:
            {
                if (Length == 4 && ByteOrder::ReadBigEndian<uint32>(Chunk) > 0)
                {
                    OutImage.Gamma = static_cast<float>(ByteOrder::ReadBigEndian<uint32>(Chunk)) / 100000.0f;
                }

                break;
            }

            case CHUNK_CHRM:
            {
                if (Length == 32)
                {
                    float Values[8];
                    for (int32 Index = 0; Index < 8; ++Index)
                    {
                        Values[Index] = static_cast<float>(ByteOrder::ReadBigEndian<uint32>(Chunk + Index * 4)) / 100000.0f;
                    }

                    FChromaticities Chromaticities;
                    Chromaticities.White    = { Values[0], Values[1] };
                    Chromaticities.Red      = { Values[2], Values[3] };
                    Chromaticities.Green    = { Values[4], Values[5] };
                    Chromaticities.Blue     = { Values[6], Values[7] };
                    OutImage.Chromaticities = Chromaticities;
                }

                break;
            }

            case CHUNK_SRGB:
            {
                if (Length == 1)
                {
                    OutImage.SRGBIntent = Chunk[0];
                }

                break;
            }

            case CHUNK_ICCP:
            {
                // Its name, a zero, the compression method 0, then the profile deflated
                uint32 NameLength = 0;
                while (NameLength < Length && NameLength < 80 && Chunk[NameLength] != 0)
                {
                    ++NameLength;
                }

                if (NameLength + 2 <= Length && Chunk[NameLength] == 0 && Chunk[NameLength + 1] == 0)
                {
                    OutImage.ICCProfileName = StringCast<CHAR_T>(reinterpret_cast<const ANSICHAR*>(Chunk), static_cast<int32>(NameLength)).ToString();
                    if (!InflateProfile(Chunk + NameLength + 2, Length - NameLength - 2, OutImage.ICCProfile))
                    {
                        OutImage.Warnings.Add(FString(TEXT("Its ICC profile doesn't inflate, so it's left out")));
                    }
                }

                break;
            }

            case CHUNK_CICP:
            {
                if (Length == 4)
                {
                    OutImage.CodingPoints = FPNGCodingPoints{ Chunk[0], Chunk[1], Chunk[2], Chunk[3] != 0 };
                }

                break;
            }

            case CHUNK_EXIF:
            {
                OutImage.Exif.Reset(Chunk, static_cast<int32>(Length));
                OutImage.Orientation = Exif::ReadOrientation(Chunk, Length);
                break;
            }

            case CHUNK_ACTL:
            {
                OutImage.bAnimated = true;
                break;
            }

            default:
            {
                // A critical chunk, its first letter capital, has to be understood; an ancillary one can be passed over
                if ((Type >> 24) >= 'A' && (Type >> 24) <= 'Z')
                {
                    OutError = FString::Printf(TEXT("it has a critical %s chunk, which isn't one PNG defines"), *GetChunkName(Type));
                    return false;
                }

                break;
            }
        }
    }

    if (!bImage)
    {
        OutError = FString(TEXT("it has no image data"));
        return false;
    }

    OutImage.Width       = Header.Width;
    OutImage.Height      = Header.Height;
    OutImage.ColorType   = Header.ColorType;
    OutImage.BitDepth    = Header.BitDepth;
    OutImage.bInterlaced = Header.bInterlaced;
    switch (Header.ColorType)
    {
        case EPNGColorType::Palette:   OutImage.NumChannels = Header.bTransparency ? 4 : 3; break;
        case EPNGColorType::RGB:       OutImage.NumChannels = 3; break;
        case EPNGColorType::GreyAlpha: OutImage.NumChannels = 2; break;
        case EPNGColorType::RGBA:      OutImage.NumChannels = 4; break;
        default:                       OutImage.NumChannels = 1; break;
    }

    return !bDecode || DecodeImage(Header, Compressed, OutImage, OutError);
}

static void AppendBigEndian32(TArray64<uint8>& Bytes, uint32 Value)
{
    for (int32 Shift = 24; Shift >= 0; Shift -= 8)
    {
        Bytes.Add(static_cast<uint8>(Value >> Shift));
    }
}

static void AppendChunk(TArray64<uint8>& Bytes, uint32 Type, const uint8* Data, int64 Size)
{
    AppendBigEndian32(Bytes, static_cast<uint32>(Size));
    const int64 Start = Bytes.Size();
    AppendBigEndian32(Bytes, Type);
    Bytes.Append(Data, Size);

    // The CRC covers the type and the data, but not the length before them
    AppendBigEndian32(Bytes, CRC32::Generate(Bytes.Data() + Start, static_cast<uint64>(Size) + 4));
}

// A row as PNG stores it: red first, and 16-bit samples big-endian
static void StoreRow(const FImageView& Image, int32 Y, uint8* OutRow)
{
    const uint8* Source   = Image.GetRow(Y);
    const int64  RowBytes = Image.GetRowBytes();
    if (Image.Format == EImageFormat::B8G8R8A8)
    {
        for (int64 Index = 0; Index < RowBytes; Index += 4)
        {
            OutRow[Index]     = Source[Index + 2];
            OutRow[Index + 1] = Source[Index + 1];
            OutRow[Index + 2] = Source[Index];
            OutRow[Index + 3] = Source[Index + 3];
        }
    }
    else if (Image.GetBytesPerChannel() == 2)
    {
        for (int64 Index = 0; Index < RowBytes; Index += 2)
        {
            uint16 Sample = 0;
            Memory::Memcpy(&Sample, Source + Index, sizeof(Sample));
            OutRow[Index]     = static_cast<uint8>(Sample >> 8);
            OutRow[Index + 1] = static_cast<uint8>(Sample);
        }
    }
    else
    {
        Memory::Memcpy(OutRow, Source, static_cast<uint64>(RowBytes));
    }
}

// Every row after its filter byte. Each takes the one of the filters None, Sub and Up that leaves the smallest sum of bytes, which is what
// tends to compress best
static void FilterRows(const FImageView& Image, TArray64<uint8>& OutFiltered)
{
    TRACE_SCOPE(TEXT("PNG: filter"));
    const int64 RowBytes   = Image.GetRowBytes();
    const int64 PixelBytes = Image.GetBytesPerPixel();
    OutFiltered.ResizeUninitialized((RowBytes + 1) * Image.Height);

    TArray64<uint8> Row;
    TArray64<uint8> Above;
    Row.ResizeUninitialized(RowBytes);
    Above.Reset(RowBytes, 0);
    uint8* Output = OutFiltered.Data();
    for (int32 Y = 0; Y < Image.Height; ++Y)
    {
        StoreRow(Image, Y, Row.Data());

        uint64 NoneSum = 0;
        uint64 SubSum  = 0;
        uint64 UpSum   = 0;
        for (int64 Index = 0; Index < RowBytes; ++Index)
        {
            const uint8 Left = Index >= PixelBytes ? Row[Index - PixelBytes] : uint8(0);
            NoneSum += Row[Index];
            SubSum  += static_cast<uint8>(Row[Index] - Left);
            UpSum   += static_cast<uint8>(Row[Index] - Above[Index]);
        }

        const uint8 Filter = SubSum < NoneSum && SubSum <= UpSum ? uint8(1) : UpSum < NoneSum ? uint8(2) : uint8(0);
        *Output++ = Filter;
        for (int64 Index = 0; Index < RowBytes; ++Index)
        {
            const uint8 Left      = Index >= PixelBytes ? Row[Index - PixelBytes] : uint8(0);
            const uint8 Predicted = Filter == 1 ? Left : Filter == 2 ? Above[Index] : uint8(0);
            *Output++ = static_cast<uint8>(Row[Index] - Predicted);
        }

        ::Swap(Row, Above);
    }
}

static bool IsProfileName(const FString& Name)
{
    if (Name.IsEmpty() || Name.Length() > 79)
    {
        return false;
    }

    for (int32 Index = 0; Index < Name.Length(); ++Index)
    {
        if (Name[Index] < 32 || Name[Index] > 126)
        {
            return false;
        }
    }

    return true;
}

bool PNG::Write(const FImageView& Image, TArray64<uint8>& OutBytes, FString& OutError, const FPNGWriteOptions& Options)
{
    TRACE_SCOPE(TEXT("PNG: write"));
    OutBytes.Clear();
    if (!Image.IsValid())
    {
        OutError = FString::Printf(TEXT("a %dx%d image with rows of %lld bytes isn't one that can be written"), Image.Width, Image.Height, Image.RowPitch);
        return false;
    }

    if (Options.SRGBIntent && (*Options.SRGBIntent > 3 || !Options.ICCProfile.IsEmpty()))
    {
        OutError = FString(TEXT("sRGB's intent is 0 to 3, and it can't be written beside an ICC profile"));
        return false;
    }

    if (!Options.ICCProfile.IsEmpty() && !IsProfileName(Options.ICCProfileName))
    {
        OutError = FString(TEXT("an ICC profile's name is 1 to 79 printable ASCII characters"));
        return false;
    }

    static constexpr EPNGColorType ColorTypes[4] = { EPNGColorType::Grey, EPNGColorType::GreyAlpha, EPNGColorType::RGB, EPNGColorType::RGBA };
    TArray64<uint8> Header;
    AppendBigEndian32(Header, static_cast<uint32>(Image.Width));
    AppendBigEndian32(Header, static_cast<uint32>(Image.Height));
    Header.Add(static_cast<uint8>(Image.GetBytesPerChannel() * 8));
    Header.Add(static_cast<uint8>(ColorTypes[Image.GetNumChannels() - 1]));

    // Deflate, the five filters, and not interlaced
    Header.Add(0);
    Header.Add(0);
    Header.Add(0);

    OutBytes.Append(SIGNATURE, sizeof(SIGNATURE));
    AppendChunk(OutBytes, CHUNK_IHDR, Header.Data(), Header.Size());
    if (Options.Gamma)
    {
        TArray64<uint8> Gamma;
        AppendBigEndian32(Gamma, static_cast<uint32>(*Options.Gamma * 100000.0f + 0.5f));
        AppendChunk(OutBytes, CHUNK_GAMA, Gamma.Data(), Gamma.Size());
    }

    if (Options.SRGBIntent)
    {
        AppendChunk(OutBytes, CHUNK_SRGB, &*Options.SRGBIntent, 1);
    }

    if (!Options.ICCProfile.IsEmpty())
    {
        // Its name, a zero, the compression method 0, then the profile deflated
        TArray64<uint8> Profile;
        for (int32 Index = 0; Index < Options.ICCProfileName.Length(); ++Index)
        {
            Profile.Add(static_cast<uint8>(Options.ICCProfileName[Index]));
        }

        Profile.Add(0);
        Profile.Add(0);
        Deflate::CompressZlib(Options.ICCProfile.Data(), static_cast<uint64>(Options.ICCProfile.Size()), Profile);
        AppendChunk(OutBytes, CHUNK_ICCP, Profile.Data(), Profile.Size());
    }

    TArray64<uint8> Compressed;
    {
        TArray64<uint8> Filtered;
        FilterRows(Image, Filtered);
        Deflate::CompressZlib(Filtered.Data(), static_cast<uint64>(Filtered.Size()), Compressed);
    }

    for (int64 Offset = 0; Offset < Compressed.Size(); Offset += MAX_WRITTEN_CHUNK)
    {
        AppendChunk(OutBytes, CHUNK_IDAT, Compressed.Data() + Offset, Math::Min(MAX_WRITTEN_CHUNK, Compressed.Size() - Offset));
    }

    AppendChunk(OutBytes, CHUNK_IEND, nullptr, 0);
    return true;
}

bool PNG::WriteFile(const FString& Filename, const FImageView& Image, FString& OutError, const FPNGWriteOptions& Options)
{
    TArray64<uint8> Bytes;
    if (!Write(Image, Bytes, OutError, Options))
    {
        return false;
    }

    if (!File::WriteFile(Filename, Bytes.Data(), Bytes.Size()))
    {
        OutError = FString(TEXT("the file couldn't be written"));
        return false;
    }

    return true;
}
