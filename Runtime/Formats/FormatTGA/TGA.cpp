#include "Core/Image/ImageMemory.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/ByteOrder.h"
#include "Core/Misc/FrameProfiler.h"
#include "FormatTGA/TGA.h"

// After Truevision's TGA File Format Specification, version 2.0 (1989)

static constexpr uint64 HEADER_SIZE      = 18;
static constexpr uint64 FOOTER_SIZE      = 26;
static constexpr uint64 EXTENSION_SIZE   = 495;
static constexpr uint64 ATTRIBUTE_OFFSET = 494;

static constexpr uint8 TYPE_COLOR_MAPPED = 1;
static constexpr uint8 TYPE_TRUE_COLOR   = 2;
static constexpr uint8 TYPE_GREY         = 3;
static constexpr uint8 TYPE_RLE          = 8;

static constexpr uint8 DESCRIPTOR_ALPHA_BITS    = 0x0F;
static constexpr uint8 DESCRIPTOR_RIGHT_TO_LEFT = 0x10;
static constexpr uint8 DESCRIPTOR_TOP_TO_BOTTOM = 0x20;
static constexpr uint8 DESCRIPTOR_INTERLEAVE    = 0xC0;

static constexpr uint8 RUN_PACKET = 0x80;

static constexpr int32 ATTRIBUTE_NO_ALPHA      = 2;
static constexpr int32 ATTRIBUTE_ALPHA         = 3;
static constexpr int32 ATTRIBUTE_PREMULTIPLIED = 4;

static constexpr char FOOTER_SIGNATURE[18] = "TRUEVISION-XFILE.";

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

static FTGAHeader ReadHeader(const uint8* Data)
{
    FTGAHeader Header;
    Header.IDLength      = Data[0];
    Header.ColorMapType  = Data[1];
    Header.ImageType     = Data[2];
    Header.MapFirst      = ByteOrder::ReadLittleEndian<uint16>(Data + 3);
    Header.MapLength     = ByteOrder::ReadLittleEndian<uint16>(Data + 5);
    Header.MapEntryDepth = Data[7];
    Header.Width         = ByteOrder::ReadLittleEndian<uint16>(Data + 12);
    Header.Height        = ByteOrder::ReadLittleEndian<uint16>(Data + 14);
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
    const uint8 Base = Header.ImageType & ~TYPE_RLE;
    if (Header.ImageType == 0)
    {
        return FString(TEXT("it holds no image data (image type 0)"));
    }

    if (Header.ImageType == 32 || Header.ImageType == 33)
    {
        return FString::Printf(TEXT("it's Huffman, delta and run-length coded (image type %u), which only 1980s Truevision software wrote"), Header.ImageType);
    }

    if (Base < TYPE_COLOR_MAPPED || Base > TYPE_GREY || Header.ColorMapType > 1)
    {
        return FString::Printf(TEXT("its image type %u and colour map type %u aren't ones TGA has"), Header.ImageType, Header.ColorMapType);
    }

    if (Base == TYPE_COLOR_MAPPED && Header.ColorMapType != 1)
    {
        return FString(TEXT("it's colour-mapped without a colour map"));
    }

    const uint8 Entry = Header.MapEntryDepth;
    if (Header.ColorMapType == 1 && Entry != 15 && Entry != 16 && Entry != 24 && Entry != 32)
    {
        return FString::Printf(TEXT("its colour map's entries are %u bits, not 15, 16, 24 or 32"), Entry);
    }

    const uint8 Depth  = Header.PixelDepth;
    const bool  bDepth = Base == TYPE_COLOR_MAPPED ? (Depth == 8 || Depth == 16) : (Base == TYPE_GREY ? (Depth == 8 || Depth == 16) : (Depth == 15 || Depth == 16 || Depth == 24 || Depth == 32));
    if (!bDepth)
    {
        return FString::Printf(TEXT("its pixels are %u bits, which image type %u can't hold"), Depth, Header.ImageType);
    }

    if (Header.Width == 0 || Header.Height == 0)
    {
        return FString::Printf(TEXT("it's %u x %u, without pixels"), Header.Width, Header.Height);
    }

    if (Header.Descriptor & DESCRIPTOR_INTERLEAVE)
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
            const uint32 Value = ByteOrder::ReadLittleEndian<uint16>(Bytes);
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
    if (Size < HEADER_SIZE + FOOTER_SIZE || Memory::Memcmp(Data + Size - 18, FOOTER_SIGNATURE, 18) != 0)
    {
        return -1;
    }

    const uint64 Extension = ByteOrder::ReadLittleEndian<uint32>(Data + Size - FOOTER_SIZE);
    if (Extension < HEADER_SIZE || Extension + EXTENSION_SIZE > Size - FOOTER_SIZE || ByteOrder::ReadLittleEndian<uint16>(Data + Extension) < EXTENSION_SIZE)
    {
        return -1;
    }

    const int32 Attribute = Data[Extension + ATTRIBUTE_OFFSET];
    return Attribute <= ATTRIBUTE_PREMULTIPLIED ? Attribute : -1;
}

bool TGA::IsTGA(const uint8* Data, uint64 Size)
{
    if (Size < HEADER_SIZE)
    {
        return false;
    }

    const FTGAHeader Header = ReadHeader(Data);
    return CheckHeader(Header).IsEmpty() && HEADER_SIZE + Header.IDLength + GetMapBytes(Header) <= Size;
}

bool TGA::Read(const uint8* Data, uint64 Size, bool bDecode, FTGAImage& OutImage, FString& OutError)
{
    TRACE_SCOPE(TEXT("TGA: read"));

    OutImage = FTGAImage();
    if (Size < HEADER_SIZE)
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

    const uint64 MapAt  = HEADER_SIZE + Header.IDLength;
    const uint64 DataAt = MapAt + GetMapBytes(Header);
    if (DataAt > Size)
    {
        OutError = FString(TEXT("its colour map runs past the end of the file"));
        return false;
    }

    const uint8 Base       = Header.ImageType & ~TYPE_RLE;
    const bool  bGrey      = Base == TYPE_GREY;
    const bool  bMapped    = Base == TYPE_COLOR_MAPPED;
    const int32 SampleBits = bMapped ? Header.MapEntryDepth : Header.PixelDepth;

    OutImage.Width         = Header.Width;
    OutImage.Height        = Header.Height;
    OutImage.ImageType     = Header.ImageType;
    OutImage.PixelDepth    = Header.PixelDepth;
    OutImage.MapEntryDepth = Header.ColorMapType == 1 ? Header.MapEntryDepth : 0;
    OutImage.AlphaBits     = Header.Descriptor & DESCRIPTOR_ALPHA_BITS;
    OutImage.AttributeType = ReadAttributeType(Data, Size);

    // Where alpha can come from: a 32-bit pixel or entry's fourth byte, a 16-bit one's attribute bit, a 16-bit grey pixel's second byte
    const int32 Attribute = OutImage.AttributeType;
    const bool  bHasByte  = SampleBits == 32 || (bGrey && Header.PixelDepth == 16);
    const bool  bHasBit   = !bGrey && SampleBits == 16;
    bool        bAlpha    = false;
    if (Attribute >= 0 && Attribute <= ATTRIBUTE_NO_ALPHA)
    {
        bAlpha = false;
    }
    else if (Attribute == ATTRIBUTE_ALPHA || Attribute == ATTRIBUTE_PREMULTIPLIED)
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
    const bool  bRightLeft = (Header.Descriptor & DESCRIPTOR_RIGHT_TO_LEFT) != 0;
    const bool  bTopDown   = (Header.Descriptor & DESCRIPTOR_TOP_TO_BOTTOM) != 0;
    bool        bBadIndex  = false;
    bool        bAllZero   = true;

    if (!ImageMemory::AllocateFilled(Width, Height, 4, uint8(0), OutImage.Pixels, OutError))
    {
        return false;
    }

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
            const int64 Entry = int64(Header.PixelDepth == 16 ? ByteOrder::ReadLittleEndian<uint16>(Bytes) : Bytes[0]) - Header.MapFirst;
            if (Entry < 0 || Entry >= Header.MapLength)
            {
                Pixel[0] = Pixel[1] = Pixel[2] = 0;
                Pixel[3] = 255;
                bBadIndex = true;
                return;
            }

            Memory::Memcpy(Pixel, Map.Data() + Entry * 4, 4);
        }
        else
        {
            DecodePixel(Bytes, Header.PixelDepth, bGrey, Pixel);
        }

        bAllZero = bAllZero && Pixel[3] == 0;
    };

    uint64 Position = DataAt;
    int64  Index    = 0;
    if (Header.ImageType & TYPE_RLE)
    {
        // Packets may run on from one row into the next, as TGA 1.0 allowed
        while (Index < NumPixels && Position < Size)
        {
            const uint8 Packet = Data[Position++];
            const int64 Count  = Math::Min<int64>((Packet & 0x7F) + 1, NumPixels - Index);
            if (Packet & RUN_PACKET)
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
    if (bAlpha && bAllZero && Attribute < 0 && (OutImage.AlphaBits == 0 || bHasBit))
    {
        bAlpha               = false;
        OutImage.NumChannels = bGrey ? 1 : 3;
    }

    for (int64 Pixel = 0; Pixel < NumPixels; ++Pixel)
    {
        uint8* RGBA = Out + Pixel * 4;
        if (!bAlpha)
        {
            RGBA[3] = 255;
        }
        else if (Attribute == ATTRIBUTE_PREMULTIPLIED)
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
