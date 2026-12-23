#include "Core/Compression/Inflate.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Image/ImageMemory.h"
#include "Core/Image/SRGB.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/ByteOrder.h"
#include "Core/Misc/FrameProfiler.h"
#include "FormatPSD/PSD.h"

#include <cmath>

// After Adobe's Photoshop File Formats Specification (2016), its PSB sections and the additional layer information blocks 16 and 32-bit
// documents keep their layers in

static constexpr uint64 HEADER_SIZE   = 26;
static constexpr int32  MAX_PSD_SIDE  = 30000;
static constexpr int32  MAX_PSB_SIDE  = 300000;
static constexpr int32  MAX_CHANNELS  = 56;
static constexpr uint64 PALETTE_BYTES = 768;

static constexpr uint16 RESOURCE_ICC_PROFILE       = 1039;
static constexpr uint16 RESOURCE_TRANSPARENT_INDEX = 1047;
static constexpr uint16 RESOURCE_VERSION_INFO      = 1057;

static constexpr uint16 COMPRESSION_RAW     = 0;
static constexpr uint16 COMPRESSION_RLE     = 1;
static constexpr uint16 COMPRESSION_ZIP     = 2;
static constexpr uint16 COMPRESSION_PREDICT = 3;

// The most bytes one holds in each: 2 of PackBits are 128 at most, and DEFLATE's longest match is 258 of 2 bits
static constexpr uint64 MAX_PACKING[] = { 1, 64, 1032, 1032 };

static constexpr uint32 MakeKey(char A, char B, char C, char D)
{
    return (uint32(uint8(A)) << 24) | (uint32(uint8(B)) << 16) | (uint32(uint8(C)) << 8) | uint32(uint8(D));
}

static constexpr uint32 KEY_UNICODE_NAME = MakeKey('l', 'u', 'n', 'i');
static constexpr uint32 KEY_SECTION      = MakeKey('l', 's', 'c', 't');
static constexpr uint32 KEY_SECTION_OLD  = MakeKey('l', 's', 'd', 'k');

// A section divider's types: an open or a closed group's start, then the bounding divider that ends one
static constexpr uint32 SECTION_OPEN_FOLDER = 1;
static constexpr uint32 SECTION_DIVIDER     = 3;

static constexpr int16 CHANNEL_TRANSPARENCY = -1;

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

// A block of additional information, a layer's or the document's
struct FInfoBlock
{
    uint32 Key  = 0;
    uint64 At   = 0;
    uint64 Size = 0;
};

// The block that starts at At, its size cut off at End, or false where none does. The document's blocks are padded to 4 bytes without their
// sizes saying so, so up to 3 bytes are passed over
static bool ReadInfoBlock(const uint8* Data, uint64 At, uint64 End, bool bLarge, FInfoBlock& OutBlock)
{
    for (int32 Padding = 0; Padding < 4 && End - At >= 12; ++Padding, ++At)
    {
        const uint32 Signature = ByteOrder::ReadBigEndian<uint32>(Data + At);
        if (Signature != MakeKey('8', 'B', 'I', 'M') && Signature != MakeKey('8', 'B', '6', '4'))
        {
            continue;
        }

        OutBlock.Key = ByteOrder::ReadBigEndian<uint32>(Data + At + 4);
        const bool   bLong       = bLarge && HasLongLength(OutBlock.Key);
        const uint64 BlockHeader = bLong ? 16 : 12;
        if (End - At < BlockHeader)
        {
            return false;
        }

        OutBlock.At   = At + BlockHeader;
        OutBlock.Size = Math::Min(bLong ? ByteOrder::ReadBigEndian<uint64>(Data + At + 8) : uint64(ByteOrder::ReadBigEndian<uint32>(Data + At + 8)), End - OutBlock.At);
        return true;
    }

    return false;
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
        uint16 Previous = ByteOrder::ReadBigEndian<uint16>(Row);
        for (int64 Index = 1; Index < Width; ++Index)
        {
            const uint16 Value = static_cast<uint16>(ByteOrder::ReadBigEndian<uint16>(Row + Index * 2) + Previous);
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
        OutRGB[Channel] = SRGB::Encode(Math::Clamp(Linear[Channel], 0.0, 1.0));
    }
}

// Where a layer channel's data starts: its compression, then its rows
struct FLayerChannel
{
    int16  Id     = 0;
    uint64 At     = 0;
    uint64 Length = 0;
};

// Planes of samples, a channel's rows after another's, and how their colour is read
struct FPlanes
{
    const uint8*  Data             = nullptr;
    int64         Width            = 0;
    int64         Height           = 0;
    int64         RowBytes         = 0;
    int64         PlaneBytes       = 0;
    int32         Depth            = 8;
    EPSDColorMode ColorMode        = EPSDColorMode::RGB;
    int32         ColorChannels    = 1;
    const uint8*  Palette          = nullptr;
    int32         TransparentIndex = -1;

    /** @brief The plane after the colour ones is transparency */
    bool bAlphaChannel = false;

    /** @brief The colour is matted against white, as a composite's is and a layer's isn't */
    bool bMatted = false;
};

// UTF-16 code units, or a record's bytes taken as Latin-1, as a string
static FString MakeName(const TArray<char16_t>& Units)
{
    FString Name;
    for (int32 Index = 0; Index < Units.Size();)
    {
        int32        NumUnits  = 1;
        const uint32 CodePoint = FStringConversion::DecodeCodePoint(Units.Data() + Index, Units.Size() - Index, NumUnits);
        FStringConversion::AppendCodePoint(Name, CodePoint);
        Index += Math::Max(NumUnits, 1);
    }

    return Name;
}

// The layer records of layer info from At, its count first, to End, and where each channel's data starts after them
static bool ReadLayerRecords(const uint8* Data, uint64 At, uint64 End, bool bLarge, TArray<FPSDLayer>& OutLayers, TArray<TArray<FLayerChannel>>& OutChannels, FString& OutError)
{
    static const CHAR_T* const CutShort = TEXT("its layer records run past the end of their section");
    if (At + 2 > End)
    {
        OutError = FString(CutShort);
        return false;
    }

    const int32  Count      = Math::Abs(static_cast<int32>(static_cast<int16>(ByteOrder::ReadBigEndian<uint16>(Data + At))));
    const uint64 EntryBytes = bLarge ? 10 : 6;
    At += 2;
    for (int32 Index = 0; Index < Count; ++Index)
    {
        if (At + 18 > End)
        {
            OutError = FString(CutShort);
            return false;
        }

        FPSDLayer& Layer = OutLayers.Emplace();
        Layer.Top    = static_cast<int32>(ByteOrder::ReadBigEndian<uint32>(Data + At));
        Layer.Left   = static_cast<int32>(ByteOrder::ReadBigEndian<uint32>(Data + At + 4));
        Layer.Bottom = static_cast<int32>(ByteOrder::ReadBigEndian<uint32>(Data + At + 8));
        Layer.Right  = static_cast<int32>(ByteOrder::ReadBigEndian<uint32>(Data + At + 12));
        const uint16 NumChannels = ByteOrder::ReadBigEndian<uint16>(Data + At + 16);
        At += 18;
        if (NumChannels > MAX_CHANNELS || At + NumChannels * EntryBytes + 16 > End)
        {
            OutError = FString(CutShort);
            return false;
        }

        TArray<FLayerChannel>& Channels = OutChannels.Emplace();
        for (uint16 Channel = 0; Channel < NumChannels; ++Channel)
        {
            FLayerChannel& Entry = Channels.Emplace();
            Entry.Id     = static_cast<int16>(ByteOrder::ReadBigEndian<uint16>(Data + At));
            Entry.Length = bLarge ? ByteOrder::ReadBigEndian<uint64>(Data + At + 2) : ByteOrder::ReadBigEndian<uint32>(Data + At + 2);
            Layer.bTransparent = Layer.bTransparent || Entry.Id == CHANNEL_TRANSPARENCY;
            At += EntryBytes;
        }

        // The blend mode's signature and key, the opacity, clipping, flags (bit 1 hides it) and a filler, then the extra data's size
        Layer.Opacity  = Data[At + 8];
        Layer.bVisible = (Data[At + 10] & 0x02) == 0;
        const uint64 ExtraAt  = At + 16;
        const uint64 ExtraEnd = ExtraAt + ByteOrder::ReadBigEndian<uint32>(Data + At + 12);
        if (ExtraEnd > End)
        {
            OutError = FString(CutShort);
            return false;
        }

        // The mask and blending ranges, the name padded to 4 bytes, then additional information: a Unicode name, a group's start or end
        uint64 Field = ExtraAt;
        for (int32 Skipped = 0; Skipped < 2 && Field + 4 <= ExtraEnd; ++Skipped)
        {
            Field += 4 + ByteOrder::ReadBigEndian<uint32>(Data + Field);
        }

        if (Field >= ExtraEnd || Data[Field] > ExtraEnd - Field - 1)
        {
            OutError = FString(CutShort);
            return false;
        }

        TArray<char16_t> Units;
        for (uint64 Unit = 0; Unit < Data[Field]; ++Unit)
        {
            Units.Add(static_cast<char16_t>(Data[Field + 1 + Unit]));
        }

        Layer.Name = MakeName(Units);
        Field = Math::Min(Field + ((uint64(Data[Field]) + 4) & ~uint64(3)), ExtraEnd);
        for (FInfoBlock Block; ReadInfoBlock(Data, Field, ExtraEnd, bLarge, Block); Field = Block.At + Block.Size)
        {
            const uint64 NumUnits = Block.Size >= 4 ? ByteOrder::ReadBigEndian<uint32>(Data + Block.At) : 0;
            if (Block.Key == KEY_UNICODE_NAME && Block.Size >= 4 && NumUnits <= (Block.Size - 4) / 2)
            {
                Units.Reset();
                for (uint64 Unit = 0; Unit < NumUnits; ++Unit)
                {
                    Units.Add(static_cast<char16_t>(ByteOrder::ReadBigEndian<uint16>(Data + Block.At + 4 + Unit * 2)));
                }

                // Some writers end it with a null
                while (!Units.IsEmpty() && Units.Last() == 0)
                {
                    Units.Pop();
                }

                Layer.Name = MakeName(Units);
            }
            else if ((Block.Key == KEY_SECTION || Block.Key == KEY_SECTION_OLD) && Block.Size >= 4)
            {
                const uint32 Type = ByteOrder::ReadBigEndian<uint32>(Data + Block.At);
                Layer.bGroup = Type >= SECTION_OPEN_FOLDER && Type <= SECTION_DIVIDER;
            }
        }

        At = ExtraEnd;
    }

    // Each layer's channels' data, in the order its record lists them
    for (TArray<FLayerChannel>& Channels : OutChannels)
    {
        for (FLayerChannel& Channel : Channels)
        {
            if (Channel.Length > End - At)
            {
                OutError = FString(TEXT("its layers' channel data runs past the end of their section"));
                return false;
            }

            Channel.At = At;
            At += Channel.Length;
        }
    }

    return true;
}

// A layer channel's rows of Width samples: raw, PackBits row by row, or ZIP with or without prediction, what's missing left zero and said
// in bOutComplete. Only the rows its bytes have room for are given, as its size is the file's word. False with the reason in OutError when
// PSD doesn't have its compression or there isn't memory for it
static bool DecodeLayerChannel(const uint8* Data, const FLayerChannel& Channel, int64 Width, int64 Height, int32 Depth, bool bLarge, TArray64<uint8>& OutRows, bool& bOutComplete, FString& OutError)
{
    OutRows.Clear();
    bOutComplete = Width == 0 || Height == 0;
    if (Channel.Length < 2)
    {
        return true;
    }

    const uint16 Compression = ByteOrder::ReadBigEndian<uint16>(Data + Channel.At);
    const uint8* Input       = Data + Channel.At + 2;
    const uint64 InputSize   = Channel.Length - 2;
    if (Compression > COMPRESSION_PREDICT)
    {
        OutError = FString::Printf(TEXT("a channel is compressed as %u, which PSD doesn't have"), Compression);
        return false;
    }

    const int64  RowBytes = Width * (Depth / 8);
    const uint64 Room     = InputSize * MAX_PACKING[Compression];
    const int64  NumRows  = RowBytes > 0 ? static_cast<int64>(Math::Min(Room / uint64(RowBytes) + (Room % uint64(RowBytes) != 0 ? 1 : 0), uint64(Height))) : 0;
    if (NumRows == 0)
    {
        return true;
    }

    if (!ImageMemory::AllocateFilled(Width, NumRows, Depth / 8, uint8(0), OutRows, OutError))
    {
        return false;
    }

    const uint64 Wanted = uint64(RowBytes) * uint64(NumRows);

    if (Compression == COMPRESSION_RAW)
    {
        Memory::Memcpy(OutRows.Data(), Input, Math::Min(InputSize, Wanted));
        bOutComplete = InputSize >= Wanted;
    }
    else if (Compression == COMPRESSION_RLE)
    {
        const uint64 CountBytes = bLarge ? 4 : 2;
        uint64       RowAt      = uint64(Height) * CountBytes;
        const bool   bCounts    = RowAt <= InputSize;
        bOutComplete = bCounts;
        for (int64 Row = 0; bCounts && Row < NumRows; ++Row)
        {
            const uint8* CountAt = Input + Row * CountBytes;
            const uint64 Bytes   = bLarge ? ByteOrder::ReadBigEndian<uint32>(CountAt) : ByteOrder::ReadBigEndian<uint16>(CountAt);
            const uint64 Have    = RowAt < InputSize ? Math::Min(Bytes, InputSize - RowAt) : 0;
            bOutComplete = UnpackBits(Input + RowAt, Have, OutRows.Data() + Row * RowBytes, uint64(RowBytes)) && bOutComplete;
            RowAt += Bytes;
        }
    }
    else
    {
        uint64 Written = 0;
        bOutComplete = Inflate::DecompressZlib(Input, InputSize, OutRows.Data(), Wanted, &Written) && Written >= Wanted;
        if (Compression == COMPRESSION_PREDICT)
        {
            TArray64<uint8> Scratch;
            for (int64 Row = 0; Row < NumRows; ++Row)
            {
                UndoPrediction(OutRows.Data() + Row * RowBytes, Width, Depth, Scratch);
            }
        }
    }

    bOutComplete = bOutComplete && NumRows == Height;
    return true;
}

// The planes as RGBA at the document's depth: bytes for 1 and 8 bits, 16-bit samples, or floats, which a 32-bit document keeps linear;
// matted colour is unmatted, CMYK is inverted ink, Lab goes from D50 to sRGB and an indexed image looks up its palette. False with the
// reason in OutError when there isn't memory for it
static bool ConvertPlanes(const FPlanes& Planes, FPSDImage& OutImage, FString& OutError)
{
    const int64 NumPixels = Planes.Width * Planes.Height;
    if (Planes.Depth == 32)
    {
        // Linear floats: a transparent composite matted against white is (stored - (1 - a)) / a
        if (!ImageMemory::Allocate(Planes.Width, Planes.Height, 4, OutImage.Colors, OutError))
        {
            return false;
        }

        for (int64 Pixel = 0; Pixel < NumPixels; ++Pixel)
        {
            float Channel[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            for (int32 Index = 0; Index < Planes.ColorChannels + (Planes.bAlphaChannel ? 1 : 0); ++Index)
            {
                Channel[Index == Planes.ColorChannels ? 3 : Index] = ByteOrder::ReadBigEndian<float>(Planes.Data + Index * Planes.PlaneBytes + Pixel * 4);
            }

            if (Planes.bAlphaChannel && Planes.bMatted)
            {
                const float Alpha = Channel[3];
                for (int32 Index = 0; Index < Planes.ColorChannels; ++Index)
                {
                    Channel[Index] = Alpha > 0.0f ? (Channel[Index] - (1.0f - Alpha)) / Alpha : 0.0f;
                }
            }

            float* Out = OutImage.Colors.Data() + Pixel * 4;
            Out[0] = Channel[0];
            Out[1] = Planes.ColorChannels == 1 ? Channel[0] : Channel[1];
            Out[2] = Planes.ColorChannels == 1 ? Channel[0] : Channel[2];
            Out[3] = Channel[3];
        }

        return true;
    }

    // Integer samples, 0 to Max, into RGBA at the document's depth: 8-bit (and 1-bit) as bytes, 16-bit as samples
    const int32  Depth = Planes.Depth;
    const uint32 Max   = Depth == 16 ? 65535u : 255u;
    if (Depth == 16 ? !ImageMemory::Allocate(Planes.Width, Planes.Height, 4, OutImage.Samples, OutError) : !ImageMemory::Allocate(Planes.Width, Planes.Height, 4, OutImage.Pixels, OutError))
    {
        return false;
    }

    auto GetSample = [&](int32 Index, int64 X, int64 Y) -> uint32
    {
        const uint8* Row = Planes.Data + Index * Planes.PlaneBytes + Y * Planes.RowBytes;
        switch (Depth)
        {
            case 1:  return (Row[X / 8] >> (7 - X % 8)) & 1 ? 0u : 255u;
            case 16: return ByteOrder::ReadBigEndian<uint16>(Row + X * 2);
            default: return Row[X];
        }
    };

    const EPSDColorMode ColorMode     = Planes.ColorMode;
    const int32         ColorChannels = Planes.ColorChannels;
    for (int64 Y = 0; Y < Planes.Height; ++Y)
    {
        for (int64 X = 0; X < Planes.Width; ++X)
        {
            uint32 Channel[4] = { 0, 0, 0, 0 };
            for (int32 Index = 0; Index < ColorChannels; ++Index)
            {
                Channel[Index] = GetSample(Index, X, Y);
            }

            uint32 Alpha = Max;
            if (Planes.bAlphaChannel)
            {
                Alpha = GetSample(ColorChannels, X, Y);
            }

            // Photoshop mattes the composite against white, Lab's a and b against neutral: (stored - white (1 - a)) / a
            for (int32 Index = 0; Index < ColorChannels && Planes.bAlphaChannel && Planes.bMatted; ++Index)
            {
                const int64 Background = ColorMode == EPSDColorMode::Lab && Index > 0 ? int64(Max + 1) / 2 : int64(Max);
                const int64 Numerator  = int64(Channel[Index]) * Max - Background * (int64(Max) - Alpha);
                Channel[Index] = Alpha == 0 || Numerator <= 0 ? 0u : static_cast<uint32>(Math::Min<int64>((Numerator + Alpha / 2) / Alpha, Max));
            }

            uint32 RGB[3] = { 0, 0, 0 };
            switch (ColorMode)
            {
                case EPSDColorMode::Indexed:
                {
                    const uint32 Index = Channel[0];
                    RGB[0] = Planes.Palette[Index];
                    RGB[1] = Planes.Palette[256 + Index];
                    RGB[2] = Planes.Palette[512 + Index];
                    Alpha  = int32(Index) == Planes.TransparentIndex ? 0u : Max;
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
                    // Neutral a and b are 128 of 8 bits and 32768 of 16
                    const double Scale   = double(Max);
                    const double PerUnit = Depth == 16 ? 256.0 : 1.0;
                    double       Color[3];
                    ConvertLab(Channel[0] * 100.0 / Scale, Channel[1] / PerUnit - 128.0, Channel[2] / PerUnit - 128.0, Color);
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

            const int64 At = (Y * Planes.Width + X) * 4;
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

// A layer on the document's canvas, its colour and transparency where it reaches and transparent black elsewhere; its opacity, masks and
// blending aren't applied
static bool ReadLayer(const uint8* Data, bool bDecode, int32 LayerIndex, const TArray<TArray<FLayerChannel>>& LayerChannels, FPSDImage& OutImage, FString& OutError)
{
    const EPSDColorMode ColorMode = OutImage.ColorMode;
    if (ColorMode == EPSDColorMode::Bitmap || ColorMode == EPSDColorMode::Indexed || ColorMode == EPSDColorMode::Multichannel)
    {
        OutError = FString::Printf(TEXT("it's a %s document, which Photoshop keeps no layers in"), GetModeName(ColorMode));
        return false;
    }

    if (LayerIndex >= OutImage.Layers.Size() || LayerIndex >= LayerChannels.Size())
    {
        OutError = FString::Printf(TEXT("it has %d layers, so no layer %d"), OutImage.Layers.Size(), LayerIndex);
        return false;
    }

    const FPSDLayer& Layer       = OutImage.Layers[LayerIndex];
    const int64      LayerWidth  = int64(Layer.Right) - Layer.Left;
    const int64      LayerHeight = int64(Layer.Bottom) - Layer.Top;
    const int32      MaxSide     = OutImage.bLargeDocument ? MAX_PSB_SIDE : MAX_PSD_SIDE;
    if (Layer.bGroup)
    {
        OutError = FString::Printf(TEXT("its layer '%s' is a group's start or end, which has no pixels of its own"), *Layer.Name);
        return false;
    }

    if (LayerWidth < 0 || LayerHeight < 0 || LayerWidth > MaxSide || LayerHeight > MaxSide)
    {
        OutError = FString::Printf(TEXT("its layer '%s' is %lld x %lld, outside the 0 to %d a layer can be"), *Layer.Name, LayerWidth, LayerHeight, MaxSide);
        return false;
    }

    // Where the layer reaches the canvas
    const int64 Width   = OutImage.Width;
    const int64 Height  = OutImage.Height;
    const int64 Left    = Math::Clamp<int64>(Layer.Left, 0, Width);
    const int64 Right   = Math::Clamp<int64>(Layer.Right, 0, Width);
    const int64 Top     = Math::Clamp<int64>(Layer.Top, 0, Height);
    const int64 Bottom  = Math::Clamp<int64>(Layer.Bottom, 0, Height);
    const bool  bCovers = Left == 0 && Top == 0 && Right == Width && Bottom == Height;
    const bool  bGrey   = ColorMode == EPSDColorMode::Grey || ColorMode == EPSDColorMode::Duotone;
    OutImage.bTransparent = Layer.bTransparent || !bCovers;
    OutImage.NumChannels  = (bGrey ? 1 : 3) + (OutImage.bTransparent ? 1 : 0);
    if (!bDecode)
    {
        return true;
    }

    // Its colour channels and transparency onto planes the canvas's size; masks and channels past the colour ones are left out
    const int32  Depth         = OutImage.Depth;
    const int64  SampleBytes   = Depth / 8;
    const int32  ColorChannels = GetColorChannels(ColorMode, 0);
    const int64  RowBytes      = Width * SampleBytes;
    const int64  PlaneBytes    = RowBytes * Height;
    TArray64<uint8> Planes;
    if (!ImageMemory::AllocateFilled(Width, Height, (ColorChannels + 1) * static_cast<int32>(SampleBytes), uint8(0), Planes, OutError))
    {
        return false;
    }

    TArray64<uint8> Rows;
    bool            bComplete = true;
    for (const FLayerChannel& Channel : LayerChannels[LayerIndex])
    {
        if (Channel.Id < CHANNEL_TRANSPARENCY || Channel.Id >= ColorChannels)
        {
            continue;
        }

        bool    bChannelComplete = true;
        FString Reason;
        if (!DecodeLayerChannel(Data, Channel, LayerWidth, LayerHeight, Depth, OutImage.bLargeDocument, Rows, bChannelComplete, Reason))
        {
            OutError = FString::Printf(TEXT("its layer '%s' can't be read: %s"), *Layer.Name, *Reason);
            return false;
        }

        bComplete = bComplete && bChannelComplete;
        const int64 Plane   = Channel.Id == CHANNEL_TRANSPARENCY ? ColorChannels : Channel.Id;
        const int64 RowsEnd = Right > Left ? Math::Min(Bottom, Layer.Top + Rows.Size() / (LayerWidth * SampleBytes)) : Top;
        for (int64 Y = Top; Y < RowsEnd; ++Y)
        {
            const uint8* Source = Rows.Data() + ((Y - Layer.Top) * LayerWidth + (Left - Layer.Left)) * SampleBytes;
            Memory::Memcpy(Planes.Data() + Plane * PlaneBytes + Y * RowBytes + Left * SampleBytes, Source, (Right - Left) * SampleBytes);
        }
    }

    // A layer without a transparency channel, a background, is solid where it reaches
    static constexpr uint8 Solid[4] = { 0x3F, 0x80, 0x00, 0x00 };
    for (int64 Y = Top; Y < Bottom && !Layer.bTransparent; ++Y)
    {
        for (int64 X = Left; X < Right; ++X)
        {
            uint8* Sample = Planes.Data() + ColorChannels * PlaneBytes + Y * RowBytes + X * SampleBytes;
            for (int64 Byte = 0; Byte < SampleBytes; ++Byte)
            {
                Sample[Byte] = Depth == 32 ? Solid[Byte] : 0xFF;
            }
        }
    }

    if (!bComplete)
    {
        OutImage.Warnings.Add(FString::Printf(TEXT("Its layer '%s' is cut short or damaged, so what's missing is left black"), *Layer.Name));
    }

    FPlanes Layout;
    Layout.Data          = Planes.Data();
    Layout.Width         = Width;
    Layout.Height        = Height;
    Layout.RowBytes      = RowBytes;
    Layout.PlaneBytes    = PlaneBytes;
    Layout.Depth         = Depth;
    Layout.ColorMode     = ColorMode;
    Layout.ColorChannels = ColorChannels;
    Layout.bAlphaChannel = true;
    if (!ConvertPlanes(Layout, OutImage, OutError))
    {
        return false;
    }

    // Transparent black where it doesn't reach, whatever colour no samples make
    for (int64 Y = 0; Y < Height; ++Y)
    {
        for (int64 X = 0; X < Width; ++X)
        {
            const int64 At = (Y * Width + X) * 4;
            if (Y >= Top && Y < Bottom && X >= Left && X < Right)
            {
                continue;
            }

            for (int64 Index = At; Index < At + 4; ++Index)
            {
                if (Depth == 32)
                {
                    OutImage.Colors[Index] = 0.0f;
                }
                else if (Depth == 16)
                {
                    OutImage.Samples[Index] = 0;
                }
                else
                {
                    OutImage.Pixels[Index] = 0;
                }
            }
        }
    }

    return true;
}

bool PSD::IsPSD(const uint8* Data, uint64 Size)
{
    return Size >= 6 && Memory::Memcmp(Data, "8BPS", 4) == 0 && Data[4] == 0 && (Data[5] == 1 || Data[5] == 2);
}

// The topmost layer of the name that isn't a group's start or end, a warning added when others have it too; -1 with the reason when none has
static int32 FindNamedLayer(FPSDImage& Image, const FString& Name, FString& OutError)
{
    int32   Found    = -1;
    int32   NumNamed = 0;
    FString Names;
    for (int32 Index = 0; Index < Image.Layers.Size(); ++Index)
    {
        const FPSDLayer& Layer = Image.Layers[Index];
        if (!Layer.bGroup)
        {
            Names    += (Names.IsEmpty() ? TEXT("'") : TEXT(", '")) + Layer.Name + TEXT("'");
            Found     = Layer.Name == Name ? Index : Found;
            NumNamed += Layer.Name == Name ? 1 : 0;
        }
    }

    if (Found < 0)
    {
        OutError = Names.IsEmpty() ? FString::Printf(TEXT("it has no layers, so none named '%s'"), *Name) : FString::Printf(TEXT("it has no layer named '%s', only %s"), *Name, *Names);
    }
    else if (NumNamed > 1)
    {
        Image.Warnings.Add(FString::Printf(TEXT("It has %d layers named '%s', of which the topmost is read"), NumNamed, *Name));
    }

    return Found;
}

static bool ReadDocument(const uint8* Data, uint64 Size, bool bDecode, FPSDImage& OutImage, FString& OutError, int32 LayerIndex, const FString& LayerName)
{
    TRACE_SCOPE(TEXT("PSD: read"));

    OutImage = FPSDImage();
    if (!PSD::IsPSD(Data, Size))
    {
        OutError = FString(TEXT("it doesn't start with \"8BPS\" and version 1 or 2"));
        return false;
    }

    if (Size < HEADER_SIZE + 4)
    {
        OutError = FString(TEXT("its header is cut short"));
        return false;
    }

    const bool bLarge = Data[5] == 2;
    OutImage.bLargeDocument    = bLarge;
    OutImage.NumStoredChannels = ByteOrder::ReadBigEndian<uint16>(Data + 12);
    OutImage.Height            = static_cast<int32>(ByteOrder::ReadBigEndian<uint32>(Data + 14));
    OutImage.Width             = static_cast<int32>(ByteOrder::ReadBigEndian<uint32>(Data + 18));
    OutImage.Depth             = ByteOrder::ReadBigEndian<uint16>(Data + 22);
    const uint16 Mode          = ByteOrder::ReadBigEndian<uint16>(Data + 24);
    OutImage.ColorMode         = static_cast<EPSDColorMode>(Mode);

    const int32 MaxSide = bLarge ? MAX_PSB_SIDE : MAX_PSD_SIDE;
    if (OutImage.Width < 1 || OutImage.Height < 1 || OutImage.Width > MaxSide || OutImage.Height > MaxSide)
    {
        OutError = FString::Printf(TEXT("it's %d x %d, outside the 1 to %d a %s can be"), OutImage.Width, OutImage.Height, MaxSide, bLarge ? TEXT("PSB") : TEXT("PSD"));
        return false;
    }

    if (OutImage.NumStoredChannels < 1 || OutImage.NumStoredChannels > MAX_CHANNELS)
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
    uint64       Position     = HEADER_SIZE;
    const uint64 ModeDataSize = ByteOrder::ReadBigEndian<uint32>(Data + Position);
    const uint8* Palette      = Data + Position + 4;
    Position += 4 + ModeDataSize;
    if (Position + 4 > Size || (OutImage.ColorMode == EPSDColorMode::Indexed && ModeDataSize < PALETTE_BYTES))
    {
        OutError = FString(TEXT("its colour mode data runs past the end of the file, or an indexed document's palette is missing"));
        return false;
    }

    // The image resources: whether there's a real composite, the transparent index, the ICC profile
    const uint64 ResourcesEnd = Position + 4 + ByteOrder::ReadBigEndian<uint32>(Data + Position);
    bool  bComposite       = true;
    int32 TransparentIndex = -1;
    Position += 4;
    while (Position + 12 <= Math::Min(ResourcesEnd, Size))
    {
        const uint16 Id        = ByteOrder::ReadBigEndian<uint16>(Data + Position + 4);
        const uint64 NameBytes = (uint64(Data[Position + 6]) + 2) & ~uint64(1);
        const uint64 SizeAt    = Position + 6 + NameBytes;
        if (SizeAt + 4 > Size)
        {
            break;
        }

        const uint64 Bytes  = ByteOrder::ReadBigEndian<uint32>(Data + SizeAt);
        const uint8* Field  = Data + SizeAt + 4;
        if (SizeAt + 4 + Bytes > Size)
        {
            break;
        }

        if (Id == RESOURCE_VERSION_INFO && Bytes >= 5)
        {
            bComposite = Field[4] != 0;
        }
        else if (Id == RESOURCE_TRANSPARENT_INDEX && Bytes >= 2)
        {
            TransparentIndex = ByteOrder::ReadBigEndian<uint16>(Field);
        }
        else if (Id == RESOURCE_ICC_PROFILE && Bytes <= uint64(TNumericLimits<int32>::Max()))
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

    // The layer records and their count, from the layer section, or a 16 or 32-bit document's Lr16 or Lr32 block after it
    uint64       RecordsAt   = 0;
    uint64       RecordsEnd  = 0;
    const uint64 SectionSize = bLarge ? ByteOrder::ReadBigEndian<uint64>(Data + Position) : ByteOrder::ReadBigEndian<uint32>(Data + Position);
    const uint64 SizeBytes   = bLarge ? 8 : 4;
    const uint64 SectionAt   = Position + SizeBytes;
    if (SectionSize > Size - SectionAt)
    {
        OutError = FString(TEXT("its layer and mask section runs past the end of the file"));
        return false;
    }

    const uint64 SectionEnd = SectionAt + SectionSize;
    if (SectionSize >= SizeBytes)
    {
        const uint64 InfoAt     = SectionAt + SizeBytes;
        const uint64 StoredSize = bLarge ? ByteOrder::ReadBigEndian<uint64>(Data + SectionAt) : ByteOrder::ReadBigEndian<uint32>(Data + SectionAt);
        const uint64 InfoSize   = Math::Min(StoredSize, SectionEnd - InfoAt);
        if (InfoSize >= 2)
        {
            OutImage.LayerCount = static_cast<int16>(ByteOrder::ReadBigEndian<uint16>(Data + InfoAt));
            RecordsAt           = InfoAt;
            RecordsEnd          = InfoAt + InfoSize;
        }

        uint64 At = InfoAt + InfoSize;
        if (SectionEnd - At >= 4)
        {
            At = Math::Min(At + 4 + ByteOrder::ReadBigEndian<uint32>(Data + At), SectionEnd);
        }

        for (FInfoBlock Block; ReadInfoBlock(Data, At, SectionEnd, bLarge, Block); At = Block.At + Block.Size)
        {
            const bool bLayers = Block.Key == MakeKey('L', 'r', '1', '6') || Block.Key == MakeKey('L', 'r', '3', '2') || Block.Key == MakeKey('L', 'a', 'y', 'r');
            if (bLayers && OutImage.LayerCount == 0 && Block.Size >= 2)
            {
                OutImage.LayerCount = static_cast<int16>(ByteOrder::ReadBigEndian<uint16>(Data + Block.At));
                RecordsAt           = Block.At;
                RecordsEnd          = Block.At + Block.Size;
            }
        }
    }

    // Damaged records only matter to a layer asked for; the composite is read without them
    TArray<TArray<FLayerChannel>> LayerChannels;
    FString                       LayersError;
    const bool bLayers = RecordsEnd <= RecordsAt || ReadLayerRecords(Data, RecordsAt, RecordsEnd, bLarge, OutImage.Layers, LayerChannels, LayersError);
    if (LayerIndex >= 0 || !LayerName.IsEmpty())
    {
        if (!bLayers)
        {
            OutError = ::Move(LayersError);
            return false;
        }

        const int32 Picked = LayerName.IsEmpty() ? LayerIndex : FindNamedLayer(OutImage, LayerName, OutError);
        return Picked >= 0 && ReadLayer(Data, bDecode, Picked, LayerChannels, OutImage, OutError);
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

    OutImage.Compression = ByteOrder::ReadBigEndian<uint16>(Data + Position);
    Position += 2;
    if (OutImage.Compression > COMPRESSION_PREDICT)
    {
        OutError = FString::Printf(TEXT("its image data is compressed as %u, which PSD doesn't have"), OutImage.Compression);
        return false;
    }

    if (OutImage.Compression == COMPRESSION_PREDICT && OutImage.Depth == 1)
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
    const uint64 Wanted     = uint64(PlaneBytes) * Needed;
    const bool   bZIP       = OutImage.Compression >= COMPRESSION_ZIP;
    TArray64<uint8> Planes;
    if (!ImageMemory::AllocateFilled(Width, Height, (bZIP ? Stored : Needed) * Math::Max(Depth / 8, 1), uint8(0), Planes, OutError))
    {
        return false;
    }

    bool bComplete = true;
    if (OutImage.Compression == COMPRESSION_RAW)
    {
        const uint64 Available = Size - Position;
        Memory::Memcpy(Planes.Data(), Data + Position, Math::Min(Available, Wanted));
        bComplete = Available >= Wanted;
    }
    else if (OutImage.Compression == COMPRESSION_RLE)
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
            const uint64 Bytes   = bLarge ? ByteOrder::ReadBigEndian<uint32>(CountAt) : ByteOrder::ReadBigEndian<uint16>(CountAt);
            const uint64 Have    = RowAt < Size ? Math::Min(Bytes, Size - RowAt) : 0;
            bComplete = UnpackBits(Data + RowAt, Have, Planes.Data() + Row * RowBytes, uint64(RowBytes)) && bComplete;
            RowAt += Bytes;
        }
    }
    else
    {
        // What a damaged stream held before the damage is kept
        uint64 Written = 0;
        bComplete = Inflate::DecompressZlib(Data + Position, Size - Position, Planes.Data(), static_cast<uint64>(Planes.Size()), &Written) && Written >= Wanted;
        if (OutImage.Compression == COMPRESSION_PREDICT)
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

    FPlanes Layout;
    Layout.Data             = Planes.Data();
    Layout.Width            = Width;
    Layout.Height           = Height;
    Layout.RowBytes         = RowBytes;
    Layout.PlaneBytes       = PlaneBytes;
    Layout.Depth            = Depth;
    Layout.ColorMode        = ColorMode;
    Layout.ColorChannels    = ColorChannels;
    Layout.Palette          = Palette;
    Layout.TransparentIndex = TransparentIndex;
    Layout.bAlphaChannel    = bAlphaChannel;
    Layout.bMatted          = true;
    return ConvertPlanes(Layout, OutImage, OutError);
}

bool PSD::Read(const uint8* Data, uint64 Size, bool bDecode, FPSDImage& OutImage, FString& OutError, int32 LayerIndex)
{
    return ReadDocument(Data, Size, bDecode, OutImage, OutError, LayerIndex, FString());
}

bool PSD::Read(const uint8* Data, uint64 Size, bool bDecode, FPSDImage& OutImage, FString& OutError, const FString& LayerName)
{
    return ReadDocument(Data, Size, bDecode, OutImage, OutError, -1, LayerName);
}
