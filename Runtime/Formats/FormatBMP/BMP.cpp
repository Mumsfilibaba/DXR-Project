#include "Core/Image/ImageMemory.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/ByteOrder.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Templates/NumericLimits.h"
#include "FormatBMP/BMP.h"
#include "FormatJPEG/JPEG.h"
#include "FormatPNG/PNG.h"

// After Microsoft's BITMAPINFOHEADER to BITMAPV5HEADER documentation and IBM's OS/2 Presentation Manager bitmap headers

static constexpr uint64 FILE_HEADER_SIZE = 14;

static constexpr uint32 HEADER_OS2_V1 = 12;
static constexpr uint32 HEADER_INFO   = 40;
static constexpr uint32 HEADER_V2     = 52;
static constexpr uint32 HEADER_V3     = 56;
static constexpr uint32 HEADER_V4     = 108;
static constexpr uint32 HEADER_V5     = 124;
static constexpr uint32 HEADER_OS2_V2 = 64;

static constexpr uint32 COMPRESSION_RGB             = 0;
static constexpr uint32 COMPRESSION_RLE8            = 1;
static constexpr uint32 COMPRESSION_RLE4            = 2;
static constexpr uint32 COMPRESSION_BITFIELDS       = 3;
static constexpr uint32 COMPRESSION_JPEG            = 4;
static constexpr uint32 COMPRESSION_PNG             = 5;
static constexpr uint32 COMPRESSION_ALPHA_BITFIELDS = 6;
static constexpr uint32 COMPRESSION_CMYK            = 11;
static constexpr uint32 COMPRESSION_CMYK_RLE4       = 13;

// OS/2 2.x gives 3 and 4 other meanings
static constexpr uint32 COMPRESSION_OS2_HUFFMAN = 3;
static constexpr uint32 COMPRESSION_OS2_RLE24   = 4;

static constexpr uint32 EMBEDDED_PROFILE = 0x4D424544;

static bool GetHeaderKind(uint32 HeaderSize, EBMPHeader& OutHeader)
{
    switch (HeaderSize)
    {
        case HEADER_OS2_V1: OutHeader = EBMPHeader::OS2V1; return true;
        case HEADER_INFO:   OutHeader = EBMPHeader::Info;  return true;
        case HEADER_V2:     OutHeader = EBMPHeader::V2;    return true;
        case HEADER_V3:     OutHeader = EBMPHeader::V3;    return true;
        case HEADER_V4:     OutHeader = EBMPHeader::V4;    return true;
        case HEADER_V5:     OutHeader = EBMPHeader::V5;    return true;
    }

    // OS/2 2.x's header may be cut short after any of its fields from the 16th byte on
    if (HeaderSize >= 16 && HeaderSize <= HEADER_OS2_V2)
    {
        OutHeader = EBMPHeader::OS2V2;
        return true;
    }

    return false;
}

// A bitfield's channel: where it starts, how wide it is, and its values expanded to 8 bits by repeating their bits, or cut to the top 8
class FBitfield
{
public:
    void Initialize(uint32 InMask)
    {
        Mask  = InMask;
        Shift = 0;
        Width = 0;
        if (Mask == 0)
        {
            return;
        }

        while (((Mask >> Shift) & 1) == 0)
        {
            ++Shift;
        }

        // Up to its highest bit, so a mask with gaps, which none should have, reads them as zeros
        Width = 32 - Shift;
        while (((Mask >> (Shift + Width - 1)) & 1) == 0)
        {
            --Width;
        }

        if (Width >= 8)
        {
            return;
        }

        for (uint32 Value = 0; Value < (1u << Width); ++Value)
        {
            uint32 Repeated = 0;
            int32  Bits     = 0;
            while (Bits < 8)
            {
                Repeated = (Repeated << Width) | Value;
                Bits    += Width;
            }

            Expanded[Value] = static_cast<uint8>(Repeated >> (Bits - 8));
        }
    }

    bool IsPresent() const
    {
        return Mask != 0;
    }

    FORCEINLINE uint8 Extract(uint32 Pixel) const
    {
        const uint32 Value = (Pixel & Mask) >> Shift;
        return Width >= 8 ? static_cast<uint8>((Value >> (Width - 8)) & 0xFF) : Expanded[Value & 0xFF];
    }

private:
    uint32 Mask  = 0;
    int32  Shift = 0;
    int32  Width = 0;
    uint8  Expanded[256] = {};
};

// An embedded PNG or JPEG read by its own reader, and decoded into the bitmap's RGBA bytes: 16-bit PNG samples to their top 8 bits as the
// texture factory takes them, deeper JPEG samples rounded
static bool DecodeEmbedded(const uint8* Data, uint64 Size, bool bPNG, bool bDecode, FBMPImage& OutImage, FString& OutError)
{
    if (bPNG)
    {
        FPNGImage Image;
        if (!PNG::Read(Data, Size, bDecode, Image, OutError))
        {
            OutError = FString::Printf(TEXT("its embedded PNG can't be read: %s"), *OutError);
            return false;
        }

        OutImage.Width       = Image.Width;
        OutImage.Height      = Image.Height;
        OutImage.NumChannels = Image.NumChannels;
        OutImage.Orientation = Image.Orientation;
        OutImage.Warnings    = ::Move(Image.Warnings);
        if (OutImage.ICCProfile.IsEmpty())
        {
            OutImage.ICCProfile = ::Move(Image.ICCProfile);
        }

        if (!bDecode)
        {
            return true;
        }

        if (Image.Samples.IsEmpty())
        {
            OutImage.Pixels = ::Move(Image.Pixels);
            return true;
        }

        OutImage.Pixels.ResizeUninitialized(Image.Samples.Size());
        for (int64 Index = 0; Index < Image.Samples.Size(); ++Index)
        {
            OutImage.Pixels[Index] = static_cast<uint8>(Image.Samples[Index] >> 8);
        }

        return true;
    }

    FJPEGImage Image;
    if (!JPEG::Read(Data, Size, bDecode, Image, OutError))
    {
        OutError = FString::Printf(TEXT("its embedded JPEG can't be read: %s"), *OutError);
        return false;
    }

    OutImage.Width       = Image.Width;
    OutImage.Height      = Image.Height;
    OutImage.NumChannels = Image.NumChannels;
    OutImage.Orientation = Image.Orientation;
    OutImage.Warnings    = ::Move(Image.Warnings);
    if (OutImage.ICCProfile.IsEmpty())
    {
        OutImage.ICCProfile = ::Move(Image.ICCProfile);
    }

    if (!bDecode)
    {
        return true;
    }

    if (Image.Samples.IsEmpty())
    {
        OutImage.Pixels = ::Move(Image.Pixels);
        return true;
    }

    const uint32 MaxSample = (1u << Image.Precision) - 1;
    OutImage.Pixels.ResizeUninitialized(Image.Samples.Size());
    for (int64 Index = 0; Index < Image.Samples.Size(); ++Index)
    {
        OutImage.Pixels[Index] = static_cast<uint8>((uint32(Image.Samples[Index]) * 255u + MaxSample / 2) / MaxSample);
    }

    return true;
}

bool BMP::IsBMP(const uint8* Data, uint64 Size)
{
    EBMPHeader Header;
    return Size >= FILE_HEADER_SIZE + 4 && Data[0] == 'B' && Data[1] == 'M' && GetHeaderKind(ByteOrder::ReadLittleEndian<uint32>(Data + FILE_HEADER_SIZE), Header);
}

bool BMP::Read(const uint8* Data, uint64 Size, bool bDecode, FBMPImage& OutImage, FString& OutError)
{
    TRACE_SCOPE(TEXT("BMP: read"));

    OutImage = FBMPImage();
    if (Size >= 2 && Data[0] == 'B' && Data[1] == 'A')
    {
        OutError = FString(TEXT("it's an OS/2 bitmap array, a set of bitmaps for different displays, rather than a bitmap"));
        return false;
    }

    if (Size >= 2 && ((Data[0] == 'C' && (Data[1] == 'I' || Data[1] == 'P')) || (Data[0] == 'I' && Data[1] == 'C') || (Data[0] == 'P' && Data[1] == 'T')))
    {
        OutError = FString(TEXT("it's an OS/2 icon or pointer rather than a bitmap"));
        return false;
    }

    if (Size < FILE_HEADER_SIZE + 4 || Data[0] != 'B' || Data[1] != 'M')
    {
        OutError = FString(TEXT("it doesn't start with BMP's \"BM\""));
        return false;
    }

    const uint64 PixelOffset = ByteOrder::ReadLittleEndian<uint32>(Data + 10);
    const uint32 HeaderSize  = ByteOrder::ReadLittleEndian<uint32>(Data + FILE_HEADER_SIZE);
    if (!GetHeaderKind(HeaderSize, OutImage.Header))
    {
        OutError = FString::Printf(TEXT("its header is %u bytes, which isn't a size any BMP header has"), HeaderSize);
        return false;
    }

    if (FILE_HEADER_SIZE + HeaderSize > Size)
    {
        OutError = FString(TEXT("its header runs past the end of the file"));
        return false;
    }

    const uint8* Info   = Data + FILE_HEADER_SIZE;
    const bool   bOS2V1 = OutImage.Header == EBMPHeader::OS2V1;
    const bool   bOS2V2 = OutImage.Header == EBMPHeader::OS2V2;
    int64        Height = 0;
    uint32       ColorsUsed = 0;
    if (bOS2V1)
    {
        OutImage.Width        = ByteOrder::ReadLittleEndian<uint16>(Info + 4);
        Height                = ByteOrder::ReadLittleEndian<uint16>(Info + 6);
        OutImage.BitsPerPixel = ByteOrder::ReadLittleEndian<uint16>(Info + 10);
    }
    else
    {
        OutImage.Width        = static_cast<int32>(ByteOrder::ReadLittleEndian<uint32>(Info + 4));
        Height                = static_cast<int32>(ByteOrder::ReadLittleEndian<uint32>(Info + 8));
        OutImage.BitsPerPixel = ByteOrder::ReadLittleEndian<uint16>(Info + 14);
        OutImage.Compression  = HeaderSize >= 20 ? ByteOrder::ReadLittleEndian<uint32>(Info + 16) : COMPRESSION_RGB;
        ColorsUsed            = HeaderSize >= 36 ? ByteOrder::ReadLittleEndian<uint32>(Info + 32) : 0;
    }

    OutImage.bTopDown = Height < 0;
    OutImage.Height   = static_cast<int32>(Math::Min<int64>(Math::Abs(Height), TNumericLimits<int32>::Max()));
    if (OutImage.Width <= 0 || OutImage.Height <= 0)
    {
        OutError = FString::Printf(TEXT("it's %d x %d, without pixels"), OutImage.Width, OutImage.Height);
        return false;
    }

    // Which compression it is, OS/2 2.x's own meanings for 3 and 4 told apart
    const uint32 Compression = OutImage.Compression;
    const int32  Bits        = OutImage.BitsPerPixel;
    const bool   bRLE24      = bOS2V2 && Compression == COMPRESSION_OS2_RLE24;
    if (bOS2V2 && Compression == COMPRESSION_OS2_HUFFMAN)
    {
        OutError = FString(TEXT("it's OS/2's 1-bit Huffman-coded fax bitmap, which no current writer produces"));
        return false;
    }

    if (Compression >= COMPRESSION_CMYK && Compression <= COMPRESSION_CMYK_RLE4)
    {
        OutError = FString::Printf(TEXT("it's a CMYK bitmap (compression %u), which only printer drivers write"), Compression);
        return false;
    }

    const bool bEmbedded  = !bRLE24 && (Compression == COMPRESSION_JPEG || Compression == COMPRESSION_PNG);
    const bool bBitfields = Compression == COMPRESSION_BITFIELDS || Compression == COMPRESSION_ALPHA_BITFIELDS;
    const bool bValid     = bEmbedded
        || (Compression == COMPRESSION_RGB && (Bits == 1 || Bits == 2 || Bits == 4 || Bits == 8 || Bits == 16 || Bits == 24 || Bits == 32))
        || (Compression == COMPRESSION_RLE8 && Bits == 8) || (Compression == COMPRESSION_RLE4 && Bits == 4) || (bRLE24 && Bits == 24)
        || (bBitfields && (Bits == 16 || Bits == 32));
    if (!bValid)
    {
        OutError = Bits == 64 ? FString(TEXT("its pixels are 64-bit scRGB, which only Windows' imaging component writes"))
                              : FString::Printf(TEXT("it has %d bits a pixel with compression %u, which BMP doesn't have"), Bits, Compression);
        return false;
    }

    // Bitfields: from a V2 header on they're in it; after a BITMAPINFOHEADER they follow it, three or four of them
    FBitfield Fields[4];
    uint64    PaletteAt = FILE_HEADER_SIZE + HeaderSize;
    if (bBitfields)
    {
        const uint8* Masks    = Info + HEADER_INFO;
        const int32  NumMasks = HeaderSize >= HEADER_V3 ? 4 : (HeaderSize >= HEADER_V2 ? 3 : (Compression == COMPRESSION_ALPHA_BITFIELDS ? 4 : 3));
        if (HeaderSize == HEADER_INFO)
        {
            PaletteAt += uint64(NumMasks) * 4;
        }

        if (FILE_HEADER_SIZE + HEADER_INFO + uint64(NumMasks) * 4 > Size)
        {
            OutError = FString(TEXT("its bitfields run past the end of the file"));
            return false;
        }

        for (int32 Index = 0; Index < NumMasks; ++Index)
        {
            Fields[Index].Initialize(ByteOrder::ReadLittleEndian<uint32>(Masks + Index * 4));
        }
    }
    else if (Compression == COMPRESSION_RGB && Bits == 16)
    {
        Fields[0].Initialize(0x7C00);
        Fields[1].Initialize(0x03E0);
        Fields[2].Initialize(0x001F);
    }

    // A 32-bit pixel without bitfields is BGR and a byte the format leaves unused, which writers fill with alpha or zeros
    const bool bUnusedByte = Compression == COMPRESSION_RGB && Bits == 32;
    OutImage.NumChannels   = Fields[3].IsPresent() || bUnusedByte ? 4 : 3;

    if (OutImage.Header == EBMPHeader::V5 && ByteOrder::ReadLittleEndian<uint32>(Info + 56) == EMBEDDED_PROFILE)
    {
        const uint64 ProfileAt   = FILE_HEADER_SIZE + ByteOrder::ReadLittleEndian<uint32>(Info + 112);
        const uint64 ProfileSize = ByteOrder::ReadLittleEndian<uint32>(Info + 116);
        if (ProfileAt + ProfileSize <= Size)
        {
            OutImage.ICCProfile.Reset(Data + ProfileAt, static_cast<int32>(ProfileSize));
        }
    }

    if (bEmbedded)
    {
        if (PixelOffset >= Size)
        {
            OutError = FString(TEXT("its embedded image is past the end of the file"));
            return false;
        }

        return DecodeEmbedded(Data + PixelOffset, Size - PixelOffset, Compression == COMPRESSION_PNG, bDecode, OutImage, OutError);
    }

    // The palette: 4-byte BGRx entries, 3-byte BGR for OS/2 1.x, as many as it says it uses up to the pixels' start
    TArray<uint8> Palette;
    int32         NumEntries = 0;
    if (Bits <= 8)
    {
        const int32  EntryBytes = bOS2V1 ? 3 : 4;
        const uint64 Room       = PixelOffset > PaletteAt ? (PixelOffset - PaletteAt) / EntryBytes : 0;
        NumEntries = static_cast<int32>(Math::Min<uint64>(ColorsUsed != 0 ? ColorsUsed : (1u << Bits), Math::Min<uint64>(Room, 256)));
        if (PaletteAt + uint64(NumEntries) * EntryBytes > Size)
        {
            OutError = FString(TEXT("its palette runs past the end of the file"));
            return false;
        }

        Palette.Resize(256 * 4);
        Memory::Memzero(Palette.Data(), Palette.Size());
        for (int32 Entry = 0; Entry < NumEntries; ++Entry)
        {
            const uint8* Source = Data + PaletteAt + uint64(Entry) * EntryBytes;
            Palette[Entry * 4]     = Source[2];
            Palette[Entry * 4 + 1] = Source[1];
            Palette[Entry * 4 + 2] = Source[0];
            Palette[Entry * 4 + 3] = 255;
        }
    }

    if (!bDecode)
    {
        return true;
    }

    const int64 Width     = OutImage.Width;
    const int64 Rows      = OutImage.Height;
    const int64 NumPixels = Width * Rows;
    if (!ImageMemory::AllocateFilled(Width, Rows, 4, uint8(0), OutImage.Pixels, OutError))
    {
        return false;
    }

    uint8* Out = OutImage.Pixels.Data();

    // Rows go into the image from the bottom unless the height is negative
    auto RowStart = [&](int64 StoredRow)
    {
        return Out + (OutImage.bTopDown ? StoredRow : Rows - 1 - StoredRow) * Width * 4;
    };

    int64 NumStoredRows = Rows;
    bool  bBadIndex     = false;
    auto StoreIndex = [&](uint8* Pixel, uint32 Index)
    {
        if (int32(Index) >= NumEntries)
        {
            bBadIndex = true;
            Pixel[3]  = 255;
            return;
        }

        Memory::Memcpy(Pixel, Palette.Data() + Index * 4, 4);
    };

    if (Compression == COMPRESSION_RLE8 || Compression == COMPRESSION_RLE4 || bRLE24)
    {
        // Every pixel starts as palette entry 0, or black, which is what deltas and early ends of line leave behind
        for (int64 Pixel = 0; Pixel < NumPixels; ++Pixel)
        {
            if (bRLE24)
            {
                Out[Pixel * 4 + 3] = 255;
            }
            else
            {
                StoreIndex(Out + Pixel * 4, 0);
            }
        }

        const int32 PixelBytes = bRLE24 ? 3 : 1;
        uint64      Position   = PixelOffset;
        int64       X          = 0;
        int64       Y          = 0;
        bool        bEnded     = false;
        auto Put = [&](uint32 Value, const uint8* BGR)
        {
            if (X < Width && Y < Rows)
            {
                uint8* Pixel = RowStart(Y) + X * 4;
                if (bRLE24)
                {
                    Pixel[0] = BGR[2];
                    Pixel[1] = BGR[1];
                    Pixel[2] = BGR[0];
                    Pixel[3] = 255;
                }
                else
                {
                    StoreIndex(Pixel, Value);
                }
            }

            ++X;
        };

        while (Y < Rows && Position + 2 <= Size)
        {
            const uint8 Count = Data[Position];
            const uint8 Code  = Data[Position + 1];
            if (Count > 0)
            {
                // A run: one index, two alternating nibbles, or one BGR repeated
                if (bRLE24 && Position + 4 > Size)
                {
                    break;
                }

                for (int32 Repeat = 0; Repeat < Count; ++Repeat)
                {
                    const uint32 Value = Compression == COMPRESSION_RLE4 ? ((Repeat & 1) ? (Code & 15) : (Code >> 4)) : Code;
                    Put(Value, Data + Position + 1);
                }

                Position += bRLE24 ? 4 : 2;
                continue;
            }

            Position += 2;
            if (Code == 0)
            {
                X = 0;
                ++Y;
            }
            else if (Code == 1)
            {
                bEnded = true;
                break;
            }
            else if (Code == 2)
            {
                if (Position + 2 > Size)
                {
                    break;
                }

                X += Data[Position];
                Y += Data[Position + 1];
                Position += 2;
            }
            else
            {
                // Absolute mode: Code pixels as they are, padded to a 16-bit boundary
                const uint64 Bytes = Compression == COMPRESSION_RLE4 ? (uint64(Code) + 1) / 2 : uint64(Code) * PixelBytes;
                if (Position + Bytes > Size)
                {
                    break;
                }

                for (int32 Index = 0; Index < Code; ++Index)
                {
                    const uint8* At    = Data + Position + (Compression == COMPRESSION_RLE4 ? Index / 2 : Index * PixelBytes);
                    const uint32 Value = Compression == COMPRESSION_RLE4 ? ((Index & 1) ? (At[0] & 15) : (At[0] >> 4)) : At[0];
                    Put(Value, At);
                }

                Position += (Bytes + 1) & ~uint64(1);
            }
        }

        if (!bEnded && Y < Rows)
        {
            OutImage.Warnings.Add(FString(TEXT("Its run-length data ends without an end-of-bitmap code, so the rest is left as palette entry 0")));
        }
    }
    else
    {
        const int64 RowBytes = ((Width * Bits + 31) / 32) * 4;
        int64       StoredRow = 0;
        for (; StoredRow < Rows; ++StoredRow)
        {
            const uint64 At = PixelOffset + uint64(StoredRow) * uint64(RowBytes);
            if (At + uint64(RowBytes) > Size)
            {
                break;
            }

            const uint8* In  = Data + At;
            uint8*       Row = RowStart(StoredRow);
            for (int64 X = 0; X < Width; ++X)
            {
                uint8* Pixel = Row + X * 4;
                switch (Bits)
                {
                    case 1:
                    case 2:
                    case 4:
                    case 8:
                    {
                        const int64  Bit   = X * Bits;
                        const uint32 Index = (In[Bit / 8] >> (8 - Bits - Bit % 8)) & ((1u << Bits) - 1);
                        StoreIndex(Pixel, Index);
                        break;
                    }

                    case 24:
                    {
                        Pixel[0] = In[X * 3 + 2];
                        Pixel[1] = In[X * 3 + 1];
                        Pixel[2] = In[X * 3];
                        Pixel[3] = 255;
                        break;
                    }

                    case 16:
                    case 32:
                    {
                        if (bUnusedByte)
                        {
                            Pixel[0] = In[X * 4 + 2];
                            Pixel[1] = In[X * 4 + 1];
                            Pixel[2] = In[X * 4];
                            Pixel[3] = In[X * 4 + 3];
                            break;
                        }

                        const uint32 Value = Bits == 16 ? ByteOrder::ReadLittleEndian<uint16>(In + X * 2) : ByteOrder::ReadLittleEndian<uint32>(In + X * 4);
                        Pixel[0] = Fields[0].Extract(Value);
                        Pixel[1] = Fields[1].Extract(Value);
                        Pixel[2] = Fields[2].Extract(Value);
                        Pixel[3] = Fields[3].IsPresent() ? Fields[3].Extract(Value) : 255;
                        break;
                    }
                }
            }
        }

        if (StoredRow < Rows)
        {
            NumStoredRows = StoredRow;
            OutImage.Warnings.Add(FString::Printf(TEXT("Its pixel data ends after %lld of its %lld rows, so the rest are left black"), StoredRow, Rows));
            for (int64 Row = StoredRow; Row < Rows; ++Row)
            {
                uint8* Missing = RowStart(Row);
                for (int64 X = 0; X < Width; ++X)
                {
                    Missing[X * 4 + 3] = 255;
                }
            }
        }
    }

    if (bBadIndex)
    {
        OutImage.Warnings.Add(FString(TEXT("Some of its palette indices are past the palette's end, and are read as black")));
    }

    // The unused byte of a 32-bit pixel is taken as alpha unless it's zero in every row stored, as writers that don't use it leave it
    if (bUnusedByte)
    {
        bool bAllZero = true;
        for (int64 Row = 0; bAllZero && Row < NumStoredRows; ++Row)
        {
            const uint8* Stored = RowStart(Row);
            for (int64 X = 0; bAllZero && X < Width; ++X)
            {
                bAllZero = Stored[X * 4 + 3] == 0;
            }
        }

        if (bAllZero)
        {
            for (int64 Pixel = 0; Pixel < NumPixels; ++Pixel)
            {
                Out[Pixel * 4 + 3] = 255;
            }

            OutImage.NumChannels = 3;
        }
    }

    return true;
}
