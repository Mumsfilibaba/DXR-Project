#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "SourceFormats/TGA.h"

// After Truevision's TGA File Format Specification, version 2.0 (1989)

static constexpr uint64 HeaderSize      = 18;
static constexpr uint64 FooterSize      = 26;
static constexpr uint64 ExtensionSize   = 495;
static constexpr uint64 AttributeOffset = 494;

static constexpr uint8 TypeColorMapped = 1;
static constexpr uint8 TypeTrueColor   = 2;
static constexpr uint8 TypeGrey        = 3;
static constexpr uint8 TypeRLE         = 8;

static constexpr uint8 DescriptorAlphaBits   = 0x0F;
static constexpr uint8 DescriptorRightToLeft = 0x10;
static constexpr uint8 DescriptorTopToBottom = 0x20;
static constexpr uint8 DescriptorInterleave  = 0xC0;

static constexpr uint8 RunPacket = 0x80;

static constexpr int32 AttributeNoAlpha       = 2;
static constexpr int32 AttributeAlpha         = 3;
static constexpr int32 AttributePremultiplied = 4;

static constexpr char FooterSignature[18] = "TRUEVISION-XFILE.";

struct FTGAHeader
{
    uint8  IDLength      = 0;
    uint8  ColorMapType  = 0;
    uint8  ImageType     = 0;
    uint16 MapFirst      = 0;
    uint16 MapLength     = 0;
    uint8  MapEntryDepth = 0;
    uint16 Width         = 0;
    uint16 Height        = 0;
    uint8  PixelDepth    = 0;
    uint8  Descriptor    = 0;
};

static uint16 ReadLittleEndian16(const uint8* Bytes)
{
    return static_cast<uint16>(uint32(Bytes[0]) | (uint32(Bytes[1]) << 8));
}

static uint32 ReadLittleEndian32(const uint8* Bytes)
{
    return uint32(Bytes[0]) | (uint32(Bytes[1]) << 8) | (uint32(Bytes[2]) << 16) | (uint32(Bytes[3]) << 24);
}

static FTGAHeader ReadHeader(const uint8* Data)
{
    FTGAHeader Header;
    Header.IDLength      = Data[0];
    Header.ColorMapType  = Data[1];
    Header.ImageType     = Data[2];
    Header.MapFirst      = ReadLittleEndian16(Data + 3);
    Header.MapLength     = ReadLittleEndian16(Data + 5);
    Header.MapEntryDepth = Data[7];
    Header.Width         = ReadLittleEndian16(Data + 12);
    Header.Height        = ReadLittleEndian16(Data + 14);
    Header.PixelDepth    = Data[16];
    Header.Descriptor    = Data[17];
    return Header;
}

static uint64 GetMapBytes(const FTGAHeader& Header)
{
    return Header.ColorMapType == 1 ? uint64(Header.MapLength) * ((Header.MapEntryDepth + 7) / 8) : 0;
}

// Why the header isn't one this reader takes, empty when it is
static FString CheckHeader(const FTGAHeader& Header)
{
    const uint8 Base = Header.ImageType & ~TypeRLE;
    if (Header.ImageType == 0)
    {
        return FString(TEXT("it holds no image data (image type 0)"));
    }

    if (Header.ImageType == 32 || Header.ImageType == 33)
    {
        return FString::Printf(TEXT("it's Huffman, delta and run-length coded (image type %u), which only 1980s Truevision software wrote"), Header.ImageType);
    }

    if (Base < TypeColorMapped || Base > TypeGrey || Header.ColorMapType > 1)
    {
        return FString::Printf(TEXT("its image type %u and colour map type %u aren't ones TGA has"), Header.ImageType, Header.ColorMapType);
    }

    if (Base == TypeColorMapped && Header.ColorMapType != 1)
    {
        return FString(TEXT("it's colour-mapped without a colour map"));
    }

    const uint8 Entry = Header.MapEntryDepth;
    if (Header.ColorMapType == 1 && Entry != 15 && Entry != 16 && Entry != 24 && Entry != 32)
    {
        return FString::Printf(TEXT("its colour map's entries are %u bits, not 15, 16, 24 or 32"), Entry);
    }

    const uint8 Depth  = Header.PixelDepth;
    const bool  bDepth = Base == TypeColorMapped ? (Depth == 8 || Depth == 16) : (Base == TypeGrey ? (Depth == 8 || Depth == 16) : (Depth == 15 || Depth == 16 || Depth == 24 || Depth == 32));
    if (!bDepth)
    {
        return FString::Printf(TEXT("its pixels are %u bits, which image type %u can't hold"), Depth, Header.ImageType);
    }

    if (Header.Width == 0 || Header.Height == 0)
    {
        return FString::Printf(TEXT("it's %u x %u, without pixels"), Header.Width, Header.Height);
    }

    if (Header.Descriptor & DescriptorInterleave)
    {
        return FString(TEXT("its rows are interleaved (image descriptor bits 6 and 7), a scheme TGA 2.0 dropped"));
    }

    return FString();
}

// A stored pixel or colour map entry as RGBA, alpha as stored: a 16-bit pixel's attribute bit as 0 or 255, opaque without alpha. A
// 5-bit channel is expanded by repeating its top bits
static FORCEINLINE void DecodePixel(const uint8* Bytes, int32 Depth, bool bGrey, uint8* OutRGBA)
{
    if (bGrey)
    {
        OutRGBA[0] = OutRGBA[1] = OutRGBA[2] = Bytes[0];
        OutRGBA[3] = Depth == 16 ? Bytes[1] : 255;
        return;
    }

    switch (Depth)
    {
        case 15:
        case 16:
        {
            const uint32 Value = ReadLittleEndian16(Bytes);
            const uint32 Red   = (Value >> 10) & 31;
            const uint32 Green = (Value >> 5) & 31;
            const uint32 Blue  = Value & 31;
            OutRGBA[0] = static_cast<uint8>((Red << 3) | (Red >> 2));
            OutRGBA[1] = static_cast<uint8>((Green << 3) | (Green >> 2));
            OutRGBA[2] = static_cast<uint8>((Blue << 3) | (Blue >> 2));
            OutRGBA[3] = Depth == 16 && (Value & 0x8000) ? 255 : 0;
            break;
        }

        case 24:
        case 32:
        {
            OutRGBA[0] = Bytes[2];
            OutRGBA[1] = Bytes[1];
            OutRGBA[2] = Bytes[0];
            OutRGBA[3] = Depth == 32 ? Bytes[3] : 255;
            break;
        }
    }
}

// TGA 2.0's extension area's attribute type, through the footer, or -1 without a valid one
static int32 ReadAttributeType(const uint8* Data, uint64 Size)
{
    if (Size < HeaderSize + FooterSize || Memory::Memcmp(Data + Size - 18, FooterSignature, 18) != 0)
    {
        return -1;
    }

    const uint64 Extension = ReadLittleEndian32(Data + Size - FooterSize);
    if (Extension < HeaderSize || Extension + ExtensionSize > Size - FooterSize || ReadLittleEndian16(Data + Extension) < ExtensionSize)
    {
        return -1;
    }

    const int32 Attribute = Data[Extension + AttributeOffset];
    return Attribute <= AttributePremultiplied ? Attribute : -1;
}

bool TGA::IsTGA(const uint8* Data, uint64 Size)
{
    if (Size < HeaderSize)
    {
        return false;
    }

    const FTGAHeader Header = ReadHeader(Data);
    return CheckHeader(Header).IsEmpty() && HeaderSize + Header.IDLength + GetMapBytes(Header) <= Size;
}

bool TGA::Read(const uint8* Data, uint64 Size, bool bDecode, FTGAImage& OutImage, FString& OutError)
{
    TRACE_SCOPE(TEXT("TGA: read"));

    OutImage = FTGAImage();
    if (Size < HeaderSize)
    {
        OutError = FString(TEXT("it's shorter than a TGA header"));
        return false;
    }

    const FTGAHeader Header = ReadHeader(Data);
    OutError = CheckHeader(Header);
    if (!OutError.IsEmpty())
    {
        return false;
    }

    const uint64 MapAt  = HeaderSize + Header.IDLength;
    const uint64 DataAt = MapAt + GetMapBytes(Header);
    if (DataAt > Size)
    {
        OutError = FString(TEXT("its colour map runs past the end of the file"));
        return false;
    }

    const uint8 Base       = Header.ImageType & ~TypeRLE;
    const bool  bGrey      = Base == TypeGrey;
    const bool  bMapped    = Base == TypeColorMapped;
    const int32 SampleBits = bMapped ? Header.MapEntryDepth : Header.PixelDepth;

    OutImage.Width         = Header.Width;
    OutImage.Height        = Header.Height;
    OutImage.ImageType     = Header.ImageType;
    OutImage.PixelDepth    = Header.PixelDepth;
    OutImage.MapEntryDepth = Header.ColorMapType == 1 ? Header.MapEntryDepth : 0;
    OutImage.AlphaBits     = Header.Descriptor & DescriptorAlphaBits;
    OutImage.AttributeType = ReadAttributeType(Data, Size);

    // Where alpha can come from: a 32-bit pixel or entry's fourth byte, a 16-bit one's attribute bit, a 16-bit grey pixel's second byte
    const int32 Attribute = OutImage.AttributeType;
    const bool  bHasByte  = SampleBits == 32 || (bGrey && Header.PixelDepth == 16);
    const bool  bHasBit   = !bGrey && SampleBits == 16;
    bool        bAlpha    = false;
    if (Attribute >= 0 && Attribute <= AttributeNoAlpha)
    {
        bAlpha = false;
    }
    else if (Attribute == AttributeAlpha || Attribute == AttributePremultiplied)
    {
        bAlpha = bHasByte || bHasBit;
    }
    else
    {
        bAlpha = bHasByte || (bHasBit && OutImage.AlphaBits == 1);
    }

    OutImage.NumChannels = bGrey ? (bAlpha ? 2 : 1) : (bAlpha ? 4 : 3);
    if (!bDecode)
    {
        return true;
    }

    // The colour map as RGBA, alpha as stored
    TArray<uint8> Map;
    if (bMapped)
    {
        const int32 EntryBytes = (Header.MapEntryDepth + 7) / 8;
        Map.Resize(int32(Header.MapLength) * 4);
        for (int32 Entry = 0; Entry < Header.MapLength; ++Entry)
        {
            DecodePixel(Data + MapAt + uint64(Entry) * EntryBytes, Header.MapEntryDepth, false, Map.Data() + Entry * 4);
        }
    }

    const int64 Width      = Header.Width;
    const int64 Height     = Header.Height;
    const int64 NumPixels  = Width * Height;
    const int32 PixelBytes = (Header.PixelDepth + 7) / 8;
    const bool  bRightLeft = (Header.Descriptor & DescriptorRightToLeft) != 0;
    const bool  bTopDown   = (Header.Descriptor & DescriptorTopToBottom) != 0;
    bool        bBadIndex  = false;

    OutImage.Pixels.Reset(NumPixels * 4, uint8(0));
    uint8* Out = OutImage.Pixels.Data();

    // A stored pixel into its place: rows come bottom first unless the descriptor says top first, columns left first unless it says right
    auto Store = [&](int64 Index, const uint8* Bytes)
    {
        const int64 StoredRow    = Index / Width;
        const int64 StoredColumn = Index % Width;
        const int64 Row          = bTopDown ? StoredRow : Height - 1 - StoredRow;
        const int64 Column       = bRightLeft ? Width - 1 - StoredColumn : StoredColumn;
        uint8*      Pixel        = Out + (Row * Width + Column) * 4;
        if (bMapped)
        {
            const int64 Entry = int64(Header.PixelDepth == 16 ? ReadLittleEndian16(Bytes) : Bytes[0]) - Header.MapFirst;
            if (Entry < 0 || Entry >= Header.MapLength)
            {
                Pixel[0] = Pixel[1] = Pixel[2] = 0;
                Pixel[3] = 255;
                bBadIndex = true;
                return;
            }

            Memory::Memcpy(Pixel, Map.Data() + Entry * 4, 4);
            return;
        }

        DecodePixel(Bytes, Header.PixelDepth, bGrey, Pixel);
    };

    uint64 Position = DataAt;
    int64  Index    = 0;
    if (Header.ImageType & TypeRLE)
    {
        // Packets may run on from one row into the next, as TGA 1.0 allowed
        while (Index < NumPixels && Position < Size)
        {
            const uint8 Packet = Data[Position++];
            const int64 Count  = Math::Min<int64>((Packet & 0x7F) + 1, NumPixels - Index);
            if (Packet & RunPacket)
            {
                if (Position + PixelBytes > Size)
                {
                    break;
                }

                for (int64 Repeat = 0; Repeat < Count; ++Repeat)
                {
                    Store(Index++, Data + Position);
                }

                Position += PixelBytes;
                continue;
            }

            for (int64 Literal = 0; Literal < Count && Position + PixelBytes <= Size; ++Literal)
            {
                Store(Index++, Data + Position);
                Position += PixelBytes;
            }
        }
    }
    else
    {
        for (; Index < NumPixels && Position + PixelBytes <= Size; ++Index)
        {
            Store(Index, Data + Position);
            Position += PixelBytes;
        }
    }

    if (Index < NumPixels)
    {
        OutImage.Warnings.Add(FString::Printf(TEXT("Its image data ends after %lld of its %lld pixels, so the rest are left black"), Index, NumPixels));
    }

    if (bBadIndex)
    {
        OutImage.Warnings.Add(FString(TEXT("Some of its colour map indices are past the map's end, and are read as black")));
    }

    // Alpha the header doesn't give bits for and that's zero everywhere was never written, and a 16-bit attribute bit that's never set
    // isn't alpha either, unless the extension area says it is
    if (bAlpha && Attribute < 0 && (OutImage.AlphaBits == 0 || bHasBit))
    {
        bool bAllZero = true;
        for (int64 Pixel = 0; bAllZero && Pixel < NumPixels; ++Pixel)
        {
            bAllZero = Out[Pixel * 4 + 3] == 0;
        }

        if (bAllZero)
        {
            bAlpha               = false;
            OutImage.NumChannels = bGrey ? 1 : 3;
        }
    }

    for (int64 Pixel = 0; Pixel < NumPixels; ++Pixel)
    {
        uint8* RGBA = Out + Pixel * 4;
        if (!bAlpha)
        {
            RGBA[3] = 255;
        }
        else if (Attribute == AttributePremultiplied)
        {
            const uint32 Alpha = RGBA[3];
            for (int32 Channel = 0; Channel < 3; ++Channel)
            {
                RGBA[Channel] = Alpha == 0 ? 0 : static_cast<uint8>(Math::Min<uint32>((uint32(RGBA[Channel]) * 255 + Alpha / 2) / Alpha, 255));
            }
        }
    }

    return true;
}
