#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "SourceFormats/Compression.h"
#include "SourceFormats/PSD.h"

#include <cmath>

// After Adobe's Photoshop File Formats Specification (2016), its PSB sections and the additional layer information blocks 16 and 32-bit
// documents keep their layers in

static constexpr uint64 HeaderSize   = 26;
static constexpr int32  MaxPSDSide   = 30000;
static constexpr int32  MaxPSBSide   = 300000;
static constexpr int32  MaxChannels  = 56;
static constexpr uint64 PaletteBytes = 768;

static constexpr uint16 ResourceICCProfile       = 1039;
static constexpr uint16 ResourceTransparentIndex = 1047;
static constexpr uint16 ResourceVersionInfo      = 1057;

static constexpr uint16 CompressionRaw     = 0;
static constexpr uint16 CompressionRLE     = 1;
static constexpr uint16 CompressionZIP     = 2;
static constexpr uint16 CompressionPredict = 3;

static uint16 ReadBigEndian16(const uint8* Bytes)
{
    return static_cast<uint16>((uint32(Bytes[0]) << 8) | uint32(Bytes[1]));
}

static uint32 ReadBigEndian32(const uint8* Bytes)
{
    return (uint32(Bytes[0]) << 24) | (uint32(Bytes[1]) << 16) | (uint32(Bytes[2]) << 8) | uint32(Bytes[3]);
}

static uint64 ReadBigEndian64(const uint8* Bytes)
{
    return (uint64(ReadBigEndian32(Bytes)) << 32) | ReadBigEndian32(Bytes + 4);
}

static float ReadBigEndianFloat(const uint8* Bytes)
{
    const uint32 Bits  = ReadBigEndian32(Bytes);
    float        Value = 0.0f;
    Memory::Memcpy(&Value, &Bits, sizeof(Value));
    return Value;
}

static constexpr uint32 MakeKey(char A, char B, char C, char D)
{
    return (uint32(uint8(A)) << 24) | (uint32(uint8(B)) << 16) | (uint32(uint8(C)) << 8) | uint32(uint8(D));
}

// The additional layer information keys whose length a PSB stores in 8 bytes
static bool HasLongLength(uint32 Key)
{
    switch (Key)
    {
        case MakeKey('L', 'M', 's', 'k'):
        case MakeKey('L', 'r', '1', '6'):
        case MakeKey('L', 'r', '3', '2'):
        case MakeKey('L', 'a', 'y', 'r'):
        case MakeKey('M', 't', '1', '6'):
        case MakeKey('M', 't', '3', '2'):
        case MakeKey('M', 't', 'r', 'n'):
        case MakeKey('A', 'l', 'p', 'h'):
        case MakeKey('F', 'M', 's', 'k'):
        case MakeKey('l', 'n', 'k', '2'):
        case MakeKey('F', 'E', 'i', 'd'):
        case MakeKey('F', 'X', 'i', 'd'):
        case MakeKey('P', 'x', 'S', 'D'):
            return true;
    }

    return false;
}

static const CHAR_T* GetModeName(EPSDColorMode Mode)
{
    switch (Mode)
    {
        case EPSDColorMode::Bitmap:       return TEXT("bitmap");
        case EPSDColorMode::Grey:         return TEXT("greyscale");
        case EPSDColorMode::Indexed:      return TEXT("indexed");
        case EPSDColorMode::RGB:          return TEXT("RGB");
        case EPSDColorMode::CMYK:         return TEXT("CMYK");
        case EPSDColorMode::Multichannel: return TEXT("multichannel");
        case EPSDColorMode::Duotone:      return TEXT("duotone");
        case EPSDColorMode::Lab:          return TEXT("Lab");
    }

    return TEXT("unknown");
}

// The depths Photoshop gives each colour mode
static bool IsValidDepth(EPSDColorMode Mode, int32 Depth)
{
    switch (Mode)
    {
        case EPSDColorMode::Bitmap:  return Depth == 1;
        case EPSDColorMode::Indexed: return Depth == 8;
        case EPSDColorMode::Grey:
        case EPSDColorMode::RGB:     return Depth == 8 || Depth == 16 || Depth == 32;
        default:                     return Depth == 8 || Depth == 16;
    }
}

// The channels that hold colour in each mode; the first after them can be transparency
static int32 GetColorChannels(EPSDColorMode Mode, int32 Stored)
{
    switch (Mode)
    {
        case EPSDColorMode::RGB:
        case EPSDColorMode::Lab:          return 3;
        case EPSDColorMode::CMYK:         return 4;
        case EPSDColorMode::Multichannel: return Stored >= 3 ? 3 : 1;
        default:                          return 1;
    }
}

// PackBits as Photoshop writes it: a header byte n of 0 to 127 is n + 1 literal bytes, -1 to -127 the next byte 1 - n times, -128 nothing
static bool UnpackBits(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize)
{
    uint64 In  = 0;
    uint64 Out = 0;
    while (Out < OutputSize && In < InputSize)
    {
        const int8 Header = static_cast<int8>(Input[In++]);
        if (Header >= 0)
        {
            const uint64 Count = Math::Min<uint64>(uint64(Header) + 1, Math::Min(OutputSize - Out, InputSize - In));
            Memory::Memcpy(Output + Out, Input + In, Count);
            In  += uint64(Header) + 1;
            Out += Count;
        }
        else if (Header != -128 && In < InputSize)
        {
            const uint64 Count = Math::Min<uint64>(uint64(1 - Header), OutputSize - Out);
            Memory::Memset(Output + Out, Input[In++], Count);
            Out += Count;
        }
    }

    return Out == OutputSize;
}

// ZIP with prediction undone on one row: bytes and 16-bit samples each the sum of the ones before; a 32-bit row is its floats' bytes as
// four planes, highest first, summed across the whole row and then put back into floats
static void UndoPrediction(uint8* Row, int64 Width, int32 Depth, TArray64<uint8>& Scratch)
{
    if (Depth == 8)
    {
        for (int64 Index = 1; Index < Width; ++Index)
        {
            Row[Index] = static_cast<uint8>(Row[Index] + Row[Index - 1]);
        }
    }
    else if (Depth == 16)
    {
        uint16 Previous = ReadBigEndian16(Row);
        for (int64 Index = 1; Index < Width; ++Index)
        {
            const uint16 Value = static_cast<uint16>(ReadBigEndian16(Row + Index * 2) + Previous);
            Row[Index * 2]     = static_cast<uint8>(Value >> 8);
            Row[Index * 2 + 1] = static_cast<uint8>(Value);
            Previous = Value;
        }
    }
    else if (Depth == 32)
    {
        const int64 Bytes = Width * 4;
        for (int64 Index = 1; Index < Bytes; ++Index)
        {
            Row[Index] = static_cast<uint8>(Row[Index] + Row[Index - 1]);
        }

        Scratch.Reset(Row, Bytes);
        for (int64 Index = 0; Index < Width; ++Index)
        {
            for (int32 Plane = 0; Plane < 4; ++Plane)
            {
                Row[Index * 4 + Plane] = Scratch[Plane * Width + Index];
            }
        }
    }
}

// Lab on Photoshop's D50 white to sRGB: CIE's Lab to XYZ, then Bradford's adaptation to D65 and sRGB's primaries in one matrix, then
// sRGB's curve
static void ConvertLab(double L, double A, double B, double* OutRGB)
{
    auto Inverse = [](double Value)
    {
        static constexpr double Delta = 6.0 / 29.0;
        return Value > Delta ? Value * Value * Value : 3.0 * Delta * Delta * (Value - 4.0 / 29.0);
    };

    const double FY = (L + 16.0) / 116.0;
    const double X  = 0.96422 * Inverse(FY + A / 500.0);
    const double Y  = Inverse(FY);
    const double Z  = 0.82521 * Inverse(FY - B / 200.0);
    const double Linear[3] =
    {
        3.1338561 * X - 1.6168667 * Y - 0.4906146 * Z,
        -0.9787684 * X + 1.9161415 * Y + 0.0334540 * Z,
        0.0719453 * X - 0.2289914 * Y + 1.4052427 * Z,
    };

    for (int32 Channel = 0; Channel < 3; ++Channel)
    {
        const double Value = Math::Clamp(Linear[Channel], 0.0, 1.0);
        OutRGB[Channel] = Value <= 0.0031308 ? Value * 12.92 : 1.055 * std::pow(Value, 1.0 / 2.4) - 0.055;
    }
}

bool PSD::IsPSD(const uint8* Data, uint64 Size)
{
    return Size >= 6 && Memory::Memcmp(Data, "8BPS", 4) == 0 && Data[4] == 0 && (Data[5] == 1 || Data[5] == 2);
}

bool PSD::Read(const uint8* Data, uint64 Size, bool bDecode, FPSDImage& OutImage, FString& OutError)
{
    TRACE_SCOPE(TEXT("PSD: read"));

    OutImage = FPSDImage();
    if (!IsPSD(Data, Size))
    {
        OutError = FString(TEXT("it doesn't start with \"8BPS\" and version 1 or 2"));
        return false;
    }

    if (Size < HeaderSize + 4)
    {
        OutError = FString(TEXT("its header is cut short"));
        return false;
    }

    const bool bLarge = Data[5] == 2;
    OutImage.bLargeDocument    = bLarge;
    OutImage.NumStoredChannels = ReadBigEndian16(Data + 12);
    OutImage.Height            = static_cast<int32>(ReadBigEndian32(Data + 14));
    OutImage.Width             = static_cast<int32>(ReadBigEndian32(Data + 18));
    OutImage.Depth             = ReadBigEndian16(Data + 22);
    const uint16 Mode          = ReadBigEndian16(Data + 24);
    OutImage.ColorMode         = static_cast<EPSDColorMode>(Mode);

    const int32 MaxSide = bLarge ? MaxPSBSide : MaxPSDSide;
    if (OutImage.Width < 1 || OutImage.Height < 1 || OutImage.Width > MaxSide || OutImage.Height > MaxSide)
    {
        OutError = FString::Printf(TEXT("it's %d x %d, outside the 1 to %d a %s can be"), OutImage.Width, OutImage.Height, MaxSide, bLarge ? TEXT("PSB") : TEXT("PSD"));
        return false;
    }

    if (OutImage.NumStoredChannels < 1 || OutImage.NumStoredChannels > MaxChannels)
    {
        OutError = FString::Printf(TEXT("it has %d channels, outside the 1 to 56 a document can have"), OutImage.NumStoredChannels);
        return false;
    }

    const bool bKnownMode = Mode <= 4 || Mode == 7 || Mode == 8 || Mode == 9;
    if (!bKnownMode)
    {
        OutError = FString::Printf(TEXT("its colour mode is %u, which Photoshop doesn't have"), Mode);
        return false;
    }

    if (!IsValidDepth(OutImage.ColorMode, OutImage.Depth))
    {
        OutError = FString::Printf(TEXT("it's a %d-bit %s document, a depth Photoshop doesn't give that mode"), OutImage.Depth, GetModeName(OutImage.ColorMode));
        return false;
    }

    // The colour mode data: an indexed document's palette, as 256 reds, 256 greens and 256 blues
    uint64       Position     = HeaderSize;
    const uint64 ModeDataSize = ReadBigEndian32(Data + Position);
    const uint8* Palette      = Data + Position + 4;
    Position += 4 + ModeDataSize;
    if (Position + 4 > Size || (OutImage.ColorMode == EPSDColorMode::Indexed && ModeDataSize < PaletteBytes))
    {
        OutError = FString(TEXT("its colour mode data runs past the end of the file, or an indexed document's palette is missing"));
        return false;
    }

    // The image resources: whether there's a real composite, the transparent index, the ICC profile
    const uint64 ResourcesEnd = Position + 4 + ReadBigEndian32(Data + Position);
    bool  bComposite       = true;
    int32 TransparentIndex = -1;
    Position += 4;
    while (Position + 12 <= Math::Min(ResourcesEnd, Size))
    {
        const uint16 Id        = ReadBigEndian16(Data + Position + 4);
        const uint64 NameBytes = (uint64(Data[Position + 6]) + 2) & ~uint64(1);
        const uint64 SizeAt    = Position + 6 + NameBytes;
        if (SizeAt + 4 > Size)
        {
            break;
        }

        const uint64 Bytes  = ReadBigEndian32(Data + SizeAt);
        const uint8* Field  = Data + SizeAt + 4;
        if (SizeAt + 4 + Bytes > Size)
        {
            break;
        }

        if (Id == ResourceVersionInfo && Bytes >= 5)
        {
            bComposite = Field[4] != 0;
        }
        else if (Id == ResourceTransparentIndex && Bytes >= 2)
        {
            TransparentIndex = ReadBigEndian16(Field);
        }
        else if (Id == ResourceICCProfile)
        {
            OutImage.ICCProfile.Reset(Field, static_cast<int32>(Bytes));
        }

        Position = SizeAt + 4 + ((Bytes + 1) & ~uint64(1));
    }

    Position = ResourcesEnd;
    if (Position + (bLarge ? 8 : 4) > Size)
    {
        OutError = FString(TEXT("its layer and mask section runs past the end of the file"));
        return false;
    }

    // The layer count, from the layer section, or a 16 or 32-bit document's Lr16 or Lr32 block after it
    const uint64 SectionSize = bLarge ? ReadBigEndian64(Data + Position) : ReadBigEndian32(Data + Position);
    const uint64 SectionAt   = Position + (bLarge ? 8 : 4);
    const uint64 SectionEnd  = SectionAt + SectionSize;
    if (SectionEnd > Size)
    {
        OutError = FString(TEXT("its layer and mask section runs past the end of the file"));
        return false;
    }

    if (SectionSize > 0)
    {
        const uint64 InfoSize = bLarge ? ReadBigEndian64(Data + SectionAt) : ReadBigEndian32(Data + SectionAt);
        const uint64 InfoAt   = SectionAt + (bLarge ? 8 : 4);
        if (InfoSize >= 2 && InfoAt + 2 <= SectionEnd)
        {
            OutImage.LayerCount = static_cast<int16>(ReadBigEndian16(Data + InfoAt));
        }

        uint64 At = InfoAt + InfoSize;
        if (At + 4 <= SectionEnd)
        {
            At += 4 + ReadBigEndian32(Data + At);
        }

        while (At + 12 <= SectionEnd)
        {
            const uint32 Signature = ReadBigEndian32(Data + At);
            const uint32 Key       = ReadBigEndian32(Data + At + 4);
            if (Signature != MakeKey('8', 'B', 'I', 'M') && Signature != MakeKey('8', 'B', '6', '4'))
            {
                break;
            }

            const bool   bLong     = bLarge && HasLongLength(Key);
            const uint64 BlockSize = bLong ? ReadBigEndian64(Data + At + 8) : ReadBigEndian32(Data + At + 8);
            const uint64 BlockAt   = At + 8 + (bLong ? 8 : 4);
            const bool   bLayers   = Key == MakeKey('L', 'r', '1', '6') || Key == MakeKey('L', 'r', '3', '2') || Key == MakeKey('L', 'a', 'y', 'r');
            if (bLayers && OutImage.LayerCount == 0 && BlockSize >= 2 && BlockAt + 2 <= SectionEnd)
            {
                OutImage.LayerCount = static_cast<int16>(ReadBigEndian16(Data + BlockAt));
            }

            At = BlockAt + BlockSize;
        }
    }

    Position = SectionEnd;
    if (!bComposite)
    {
        OutError = FString(TEXT("it was saved without a composite image; save it again from Photoshop with \"Maximize Compatibility\" on"));
        return false;
    }

    if (Position + 2 > Size)
    {
        OutError = FString(TEXT("it ends before its image data"));
        return false;
    }

    OutImage.Compression = ReadBigEndian16(Data + Position);
    Position += 2;
    if (OutImage.Compression > CompressionPredict)
    {
        OutError = FString::Printf(TEXT("its image data is compressed as %u, which PSD doesn't have"), OutImage.Compression);
        return false;
    }

    if (OutImage.Compression == CompressionPredict && OutImage.Depth == 1)
    {
        OutError = FString(TEXT("its 1-bit image data is ZIP with prediction, which Photoshop doesn't write"));
        return false;
    }

    // Transparency: the channel after the colour ones when the layer count is negative, or an indexed document's transparent index
    const EPSDColorMode ColorMode     = OutImage.ColorMode;
    const int32         ColorChannels = GetColorChannels(ColorMode, OutImage.NumStoredChannels);
    const bool          bAlphaChannel = ColorMode != EPSDColorMode::Multichannel && ColorMode != EPSDColorMode::Bitmap && ColorMode != EPSDColorMode::Indexed
        && OutImage.LayerCount < 0 && OutImage.NumStoredChannels > ColorChannels;
    const bool bGreyOutput        = ColorMode == EPSDColorMode::Grey || ColorMode == EPSDColorMode::Duotone || ColorMode == EPSDColorMode::Bitmap
        || (ColorMode == EPSDColorMode::Multichannel && ColorChannels == 1);
    OutImage.bTransparent = bAlphaChannel || (ColorMode == EPSDColorMode::Indexed && TransparentIndex >= 0);
    OutImage.NumChannels  = (bGreyOutput ? 1 : 3) + (OutImage.bTransparent ? 1 : 0);
    if (OutImage.NumStoredChannels < ColorChannels)
    {
        OutError = FString::Printf(TEXT("it's a %s document with %d channels, fewer than its colour needs"), GetModeName(ColorMode), OutImage.NumStoredChannels);
        return false;
    }

    if (!bDecode)
    {
        return true;
    }

    // Every channel the composite needs, planar, a row after the other: raw, PackBits row by row, or one ZIP stream for them all
    const int64  Width      = OutImage.Width;
    const int64  Height     = OutImage.Height;
    const int32  Depth      = OutImage.Depth;
    const int64  RowBytes   = (Width * Depth + 7) / 8;
    const int32  Needed     = ColorChannels + (bAlphaChannel ? 1 : 0);
    const int32  Stored     = OutImage.NumStoredChannels;
    const int64  PlaneBytes = RowBytes * Height;
    TArray64<uint8> Planes;
    Planes.Reset(PlaneBytes * Needed, uint8(0));
    bool bComplete = true;

    if (OutImage.Compression == CompressionRaw)
    {
        const uint64 Available = Size - Position;
        const uint64 Wanted    = uint64(PlaneBytes) * Needed;
        Memory::Memcpy(Planes.Data(), Data + Position, Math::Min(Available, Wanted));
        bComplete = Available >= Wanted;
    }
    else if (OutImage.Compression == CompressionRLE)
    {
        const int32  CountBytes = bLarge ? 4 : 2;
        const uint64 NumRows    = uint64(Height) * Stored;
        uint64       RowAt      = Position + NumRows * CountBytes;
        if (RowAt > Size)
        {
            OutError = FString(TEXT("its PackBits row lengths run past the end of the file"));
            return false;
        }

        for (uint64 Row = 0; Row < uint64(Height) * Needed; ++Row)
        {
            const uint8* CountAt = Data + Position + Row * CountBytes;
            const uint64 Bytes   = bLarge ? ReadBigEndian32(CountAt) : ReadBigEndian16(CountAt);
            const uint64 Have    = RowAt < Size ? Math::Min(Bytes, Size - RowAt) : 0;
            bComplete = UnpackBits(Data + RowAt, Have, Planes.Data() + Row * RowBytes, uint64(RowBytes)) && bComplete;
            RowAt += Bytes;
        }
    }
    else
    {
        TArray64<uint8> Inflated;
        Inflated.ResizeUninitialized(PlaneBytes * Stored);
        uint64 Written = 0;
        bComplete = Inflate::DecompressZlib(Data + Position, Size - Position, Inflated.Data(), static_cast<uint64>(Inflated.Size()), &Written);
        Memory::Memcpy(Planes.Data(), Inflated.Data(), Math::Min<uint64>(Written, uint64(Planes.Size())));
        bComplete = bComplete && Written >= uint64(Planes.Size());
        if (OutImage.Compression == CompressionPredict)
        {
            TArray64<uint8> Scratch;
            for (int64 Row = 0; Row < Height * Needed; ++Row)
            {
                UndoPrediction(Planes.Data() + Row * RowBytes, Width, Depth, Scratch);
            }
        }
    }

    if (!bComplete)
    {
        OutImage.Warnings.Add(FString(TEXT("Its image data is cut short or damaged, so what's missing is left black")));
    }

    const int64 NumPixels = Width * Height;
    if (Depth == 32)
    {
        // Linear floats: a transparent composite matted against white is (stored - (1 - a)) / a
        OutImage.Colors.ResizeUninitialized(NumPixels * 4);
        for (int64 Pixel = 0; Pixel < NumPixels; ++Pixel)
        {
            float Channel[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            for (int32 Index = 0; Index < Needed; ++Index)
            {
                Channel[Index == ColorChannels ? 3 : Index] = ReadBigEndianFloat(Planes.Data() + Index * PlaneBytes + Pixel * 4);
            }

            if (bAlphaChannel)
            {
                const float Alpha = Channel[3];
                for (int32 Index = 0; Index < ColorChannels; ++Index)
                {
                    Channel[Index] = Alpha > 0.0f ? (Channel[Index] - (1.0f - Alpha)) / Alpha : 0.0f;
                }
            }

            float* Out = OutImage.Colors.Data() + Pixel * 4;
            Out[0] = Channel[0];
            Out[1] = ColorChannels == 1 ? Channel[0] : Channel[1];
            Out[2] = ColorChannels == 1 ? Channel[0] : Channel[2];
            Out[3] = Channel[3];
        }

        return true;
    }

    // Integer samples, 0 to Max, into RGBA at the document's depth: 8-bit (and 1-bit) as bytes, 16-bit as samples
    const uint32 Max = Depth == 16 ? 65535u : 255u;
    if (Depth == 16)
    {
        OutImage.Samples.ResizeUninitialized(NumPixels * 4);
    }
    else
    {
        OutImage.Pixels.ResizeUninitialized(NumPixels * 4);
    }

    auto GetSample = [&](int32 Index, int64 X, int64 Y) -> uint32
    {
        const uint8* Row = Planes.Data() + Index * PlaneBytes + Y * RowBytes;
        switch (Depth)
        {
            case 1:  return (Row[X / 8] >> (7 - X % 8)) & 1 ? 0u : 255u;
            case 16: return ReadBigEndian16(Row + X * 2);
            default: return Row[X];
        }
    };

    for (int64 Y = 0; Y < Height; ++Y)
    {
        for (int64 X = 0; X < Width; ++X)
        {
            uint32 Channel[4] = { 0, 0, 0, 0 };
            for (int32 Index = 0; Index < ColorChannels; ++Index)
            {
                Channel[Index] = GetSample(Index, X, Y);
            }

            uint32 Alpha = Max;
            if (bAlphaChannel)
            {
                // Photoshop mattes the composite against white, Lab's a and b against neutral: (stored - white (1 - a)) / a
                Alpha = GetSample(ColorChannels, X, Y);
                for (int32 Index = 0; Index < ColorChannels; ++Index)
                {
                    const int64 Background = ColorMode == EPSDColorMode::Lab && Index > 0 ? int64(Max + 1) / 2 : int64(Max);
                    const int64 Numerator  = int64(Channel[Index]) * Max - Background * (int64(Max) - Alpha);
                    Channel[Index] = Alpha == 0 || Numerator <= 0 ? 0u : static_cast<uint32>(Math::Min<int64>((Numerator + Alpha / 2) / Alpha, Max));
                }
            }

            uint32 RGB[3] = { 0, 0, 0 };
            switch (ColorMode)
            {
                case EPSDColorMode::Indexed:
                {
                    const uint32 Index = Channel[0];
                    RGB[0] = Palette[Index];
                    RGB[1] = Palette[256 + Index];
                    RGB[2] = Palette[512 + Index];
                    Alpha  = int32(Index) == TransparentIndex ? 0u : Max;
                    break;
                }

                case EPSDColorMode::CMYK:
                {
                    // Inverted ink, as Photoshop stores it: each colour the product of its ink and K
                    for (int32 Index = 0; Index < 3; ++Index)
                    {
                        RGB[Index] = static_cast<uint32>((uint64(Channel[Index]) * Channel[3] + Max / 2) / Max);
                    }

                    break;
                }

                case EPSDColorMode::Lab:
                {
                    const double Scale = double(Max);
                    double       Color[3];
                    ConvertLab(Channel[0] * 100.0 / Scale, Channel[1] * 255.0 / Scale - 128.0, Channel[2] * 255.0 / Scale - 128.0, Color);
                    for (int32 Index = 0; Index < 3; ++Index)
                    {
                        RGB[Index] = static_cast<uint32>(std::floor(Color[Index] * Scale + 0.5));
                    }

                    break;
                }

                default:
                {
                    RGB[0] = Channel[0];
                    RGB[1] = ColorChannels == 1 ? Channel[0] : Channel[1];
                    RGB[2] = ColorChannels == 1 ? Channel[0] : Channel[2];
                    break;
                }
            }

            const int64 At = (Y * Width + X) * 4;
            if (Depth == 16)
            {
                uint16* Out = OutImage.Samples.Data() + At;
                Out[0] = static_cast<uint16>(RGB[0]);
                Out[1] = static_cast<uint16>(RGB[1]);
                Out[2] = static_cast<uint16>(RGB[2]);
                Out[3] = static_cast<uint16>(Alpha);
            }
            else
            {
                uint8* Out = OutImage.Pixels.Data() + At;
                Out[0] = static_cast<uint8>(RGB[0]);
                Out[1] = static_cast<uint8>(RGB[1]);
                Out[2] = static_cast<uint8>(RGB[2]);
                Out[3] = static_cast<uint8>(Alpha);
            }
        }
    }

    return true;
}
