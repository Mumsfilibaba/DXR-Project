#include "Core/Containers/StringConversion.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/CRC.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Templates/NumericLimits.h"
#include "SourceFormats/Compression.h"
#include "SourceFormats/Exif.h"
#include "SourceFormats/PNG.h"

static constexpr uint8 Signature[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };

static constexpr uint32 MakeChunkType(char A, char B, char C, char D)
{
    return (uint32(uint8(A)) << 24) | (uint32(uint8(B)) << 16) | (uint32(uint8(C)) << 8) | uint32(uint8(D));
}

static constexpr uint32 ChunkIHDR = MakeChunkType('I', 'H', 'D', 'R');
static constexpr uint32 ChunkPLTE = MakeChunkType('P', 'L', 'T', 'E');
static constexpr uint32 ChunkIDAT = MakeChunkType('I', 'D', 'A', 'T');
static constexpr uint32 ChunkIEND = MakeChunkType('I', 'E', 'N', 'D');
static constexpr uint32 ChunkTRNS = MakeChunkType('t', 'R', 'N', 'S');
static constexpr uint32 ChunkGAMA = MakeChunkType('g', 'A', 'M', 'A');
static constexpr uint32 ChunkCHRM = MakeChunkType('c', 'H', 'R', 'M');
static constexpr uint32 ChunkSRGB = MakeChunkType('s', 'R', 'G', 'B');
static constexpr uint32 ChunkICCP = MakeChunkType('i', 'C', 'C', 'P');
static constexpr uint32 ChunkEXIF = MakeChunkType('e', 'X', 'I', 'f');
static constexpr uint32 ChunkACTL = MakeChunkType('a', 'c', 'T', 'L');
static constexpr uint32 ChunkCGBI = MakeChunkType('C', 'g', 'B', 'I');

// The most an iCCP profile is inflated to; a larger one is left out rather than read
static constexpr uint64 MaxProfileSize = uint64(64) << 20;

// Room past the image data's size for a stream that holds a little more, which libpng only warns of
static constexpr uint64 ExtraDataRoom = uint64(64) << 10;

// Where each of Adam7's passes starts and how far apart its pixels are
struct FAdam7Pass
{
    int32 X;
    int32 Y;
    int32 StepX;
    int32 StepY;
};

static constexpr FAdam7Pass Adam7Passes[7] = { { 0, 0, 8, 8 }, { 4, 0, 8, 8 }, { 0, 4, 4, 8 }, { 2, 0, 4, 4 }, { 0, 2, 2, 4 }, { 1, 0, 2, 2 }, { 0, 1, 1, 2 } };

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

static uint32 ReadBigEndian32(const uint8* Bytes)
{
    return (uint32(Bytes[0]) << 24) | (uint32(Bytes[1]) << 16) | (uint32(Bytes[2]) << 8) | uint32(Bytes[3]);
}

static uint16 ReadBigEndian16(const uint8* Bytes)
{
    return static_cast<uint16>((uint32(Bytes[0]) << 8) | uint32(Bytes[1]));
}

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
        case 16: return ReadBigEndian16(Row + Sample * 2);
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

// An iCCP profile inflated, its size unknown until it is, in buffers that grow until it fits or passes MaxProfileSize
static bool InflateProfile(const uint8* Data, uint64 Size, TArray<uint8>& OutProfile)
{
    for (uint64 Capacity = uint64(64) << 10; Capacity <= MaxProfileSize; Capacity *= 4)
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
    const int32 PixelBytes = Math::Max((GetStoredChannels(Header.ColorType) * Header.BitDepth) / 8, 1);
    const int32 NumPasses  = Header.bInterlaced ? 7 : 1;

    // The filtered rows of every pass, each a filter byte and its row
    uint64 RawSize = 0;
    for (int32 Pass = 0; Pass < NumPasses; ++Pass)
    {
        const FAdam7Pass& Layout = Header.bInterlaced ? Adam7Passes[Pass] : FAdam7Pass{ 0, 0, 1, 1 };
        const int64       Width  = (int64(Header.Width) - Layout.X + Layout.StepX - 1) / Layout.StepX;
        const int64       Height = (int64(Header.Height) - Layout.Y + Layout.StepY - 1) / Layout.StepY;
        if (Width > 0 && Height > 0)
        {
            RawSize += static_cast<uint64>(Height) * static_cast<uint64>(1 + GetRowBytes(Header, Width));
        }
    }

    TArray64<uint8> Raw;
    Raw.ResizeUninitialized(static_cast<int64>(RawSize + ExtraDataRoom));
    uint64 Written = 0;
    {
        TRACE_SCOPE(TEXT("PNG: inflate"));
        if (!Inflate::DecompressZlib(Compressed.Data(), static_cast<uint64>(Compressed.Size()), Raw.Data(), static_cast<uint64>(Raw.Size()), &Written) || Written < RawSize)
        {
            OutError = FString::Printf(TEXT("its image data doesn't inflate to the %llu bytes its header says it takes"), RawSize);
            return false;
        }
    }

    const int64 NumTexels = int64(Header.Width) * Header.Height;
    const bool  bDeep     = Header.BitDepth == 16;
    if (bDeep)
    {
        OutImage.Samples.ResizeUninitialized(NumTexels * 4);
    }
    else
    {
        OutImage.Pixels.ResizeUninitialized(NumTexels * 4);
    }

    TArray64<uint8> ZeroRow;
    uint8*          Cursor = Raw.Data();
    for (int32 Pass = 0; Pass < NumPasses; ++Pass)
    {
        const FAdam7Pass& Layout   = Header.bInterlaced ? Adam7Passes[Pass] : FAdam7Pass{ 0, 0, 1, 1 };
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
    return Size >= sizeof(Signature) && Memory::Memcmp(Data, Signature, sizeof(Signature)) == 0;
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
    uint64          Offset    = sizeof(Signature);
    while (!bEnd && Offset < Size)
    {
        if (Size - Offset < 12)
        {
            OutError = FString(TEXT("it ends inside a chunk"));
            return false;
        }

        const uint32 Length = ReadBigEndian32(Data + Offset);
        const uint32 Type   = ReadBigEndian32(Data + Offset + 4);
        if (Length > 0x7FFFFFFFu || Size - Offset - 12 < Length)
        {
            OutError = FString::Printf(TEXT("its %s chunk runs past the end of the file"), *GetChunkName(Type));
            return false;
        }

        const uint8* Chunk = Data + Offset + 8;
        if (CRC32::Generate(Data + Offset + 4, uint64(Length) + 4) != ReadBigEndian32(Chunk + Length))
        {
            OutError = FString::Printf(TEXT("its %s chunk fails its CRC"), *GetChunkName(Type));
            return false;
        }

        Offset += uint64(Length) + 12;
        if (Type == ChunkCGBI)
        {
            OutError = FString(TEXT("it's an Apple CgBI image, made for iOS apps rather than as a PNG others read"));
            return false;
        }

        if (!bHeader && Type != ChunkIHDR)
        {
            OutError = FString::Printf(TEXT("its first chunk is %s rather than IHDR"), *GetChunkName(Type));
            return false;
        }

        // Image data comes in consecutive chunks, after which the image is whole
        if (bImage && Type != ChunkIDAT)
        {
            bImageEnd = true;
        }

        switch (Type)
        {
            case ChunkIHDR:
            {
                if (bHeader || Length != 13)
                {
                    OutError = FString(TEXT("its IHDR chunk isn't the one 13-byte header"));
                    return false;
                }

                const uint32 Width  = ReadBigEndian32(Chunk);
                const uint32 Height = ReadBigEndian32(Chunk + 4);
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

            case ChunkPLTE:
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

            case ChunkTRNS:
            {
                // An alpha for each palette entry up to its length, or the one grey or RGB colour that's transparent; the colour types with
                // alpha can't have one, which libpng ignores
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
                    Header.Key[0]        = ReadBigEndian16(Chunk);
                    Header.bTransparency = true;
                }
                else if (Header.ColorType == EPNGColorType::RGB && Length == 6)
                {
                    Header.Key[0]        = ReadBigEndian16(Chunk);
                    Header.Key[1]        = ReadBigEndian16(Chunk + 2);
                    Header.Key[2]        = ReadBigEndian16(Chunk + 4);
                    Header.bTransparency = true;
                }

                break;
            }

            case ChunkIDAT:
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

            case ChunkIEND:
            {
                bEnd = true;
                break;
            }

            case ChunkGAMA:
            {
                if (Length == 4 && ReadBigEndian32(Chunk) > 0)
                {
                    OutImage.Gamma = static_cast<float>(ReadBigEndian32(Chunk)) / 100000.0f;
                }

                break;
            }

            case ChunkCHRM:
            {
                if (Length == 32)
                {
                    float Values[8];
                    for (int32 Index = 0; Index < 8; ++Index)
                    {
                        Values[Index] = static_cast<float>(ReadBigEndian32(Chunk + Index * 4)) / 100000.0f;
                    }

                    OutImage.Chromaticities = FPNGChromaticities{ Values[0], Values[1], Values[2], Values[3], Values[4], Values[5], Values[6], Values[7] };
                }

                break;
            }

            case ChunkSRGB:
            {
                if (Length == 1)
                {
                    OutImage.SRGBIntent = Chunk[0];
                }

                break;
            }

            case ChunkICCP:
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
                    InflateProfile(Chunk + NameLength + 2, Length - NameLength - 2, OutImage.ICCProfile);
                }

                break;
            }

            case ChunkEXIF:
            {
                OutImage.Exif.Reset(Chunk, static_cast<int32>(Length));
                OutImage.Orientation = Exif::ReadOrientation(Chunk, Length);
                break;
            }

            case ChunkACTL:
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
