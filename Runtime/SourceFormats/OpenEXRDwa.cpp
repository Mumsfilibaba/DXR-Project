#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "SourceFormats/BinaryReader.h"
#include "SourceFormats/Compression.h"
#include "SourceFormats/OpenEXRCodecs.h"

// DWAA and DWAB, ported from OpenEXRCore's internal_dwa_compressor, internal_dwa_decoder, internal_dwa_classifier, internal_dwa_simd and
// internal_dwa_table_init (BSD-3-Clause, Copyright Contributors to the OpenEXR Project and DreamWorks Animation LLC, see LICENSE-OpenEXR.md).
// Each chunk holds the channels a rule classifies as lossy as 8x8 DCT blocks of nonlinear halves, RGB triplets as Y'CbCr, and the others
// zlib-compressed or run-length coded

enum class EDwaScheme : uint8
{
    Unknown  = 0,
    LossyDct = 1,
    Rle      = 2,
};

// The sizes a chunk starts with, as little-endian 64-bit numbers
enum EDwaCounter
{
    DwaVersion = 0,
    DwaUnknownUncompressedSize,
    DwaUnknownCompressedSize,
    DwaAcCompressedSize,
    DwaDcCompressedSize,
    DwaRleCompressedSize,
    DwaRleUncompressedSize,
    DwaRleRawSize,
    DwaAcUncompressedCount,
    DwaDcUncompressedCount,
    DwaAcCompression,
    DwaNumCounters,
};

static constexpr uint64 DwaStaticHuffman = 0;
static constexpr uint64 DwaDeflate       = 1;

// A run of zero AC coefficients is 0xFF00 plus its length, 0xFF00 itself ending the block
static constexpr uint16 DwaRunMask = 0xFF00;

static constexpr int32 DwaBlockSize   = 8;
static constexpr int32 DwaBlockValues = 64;
static constexpr int32 DwaMaxSuffix   = 128;

// Which channels a chunk compresses how, by the name after the last '.' and the pixel type, with the slot of an RGB triplet
struct FDwaRule
{
    FString       Suffix;
    EDwaScheme    Scheme          = EDwaScheme::Unknown;
    EEXRPixelType Type            = EEXRPixelType::Half;
    int32         CscIndex        = -1;
    bool          bCaseInsensitive = false;
};

struct FDwaStaticRule
{
    const CHAR_T* Suffix;
    EDwaScheme    Scheme;
    EEXRPixelType Type;
    int32         CscIndex;
};

// The rules of version 0 and 1 chunks, matched ignoring case; version 2 chunks carry their own
static constexpr FDwaStaticRule DwaLegacyRules[] =
{
    { TEXT("r"),     EDwaScheme::LossyDct, EEXRPixelType::Half,   0 },
    { TEXT("r"),     EDwaScheme::LossyDct, EEXRPixelType::Float,  0 },
    { TEXT("red"),   EDwaScheme::LossyDct, EEXRPixelType::Half,   0 },
    { TEXT("red"),   EDwaScheme::LossyDct, EEXRPixelType::Float,  0 },
    { TEXT("g"),     EDwaScheme::LossyDct, EEXRPixelType::Half,   1 },
    { TEXT("g"),     EDwaScheme::LossyDct, EEXRPixelType::Float,  1 },
    { TEXT("grn"),   EDwaScheme::LossyDct, EEXRPixelType::Half,   1 },
    { TEXT("grn"),   EDwaScheme::LossyDct, EEXRPixelType::Float,  1 },
    { TEXT("green"), EDwaScheme::LossyDct, EEXRPixelType::Half,   1 },
    { TEXT("green"), EDwaScheme::LossyDct, EEXRPixelType::Float,  1 },
    { TEXT("b"),     EDwaScheme::LossyDct, EEXRPixelType::Half,   2 },
    { TEXT("b"),     EDwaScheme::LossyDct, EEXRPixelType::Float,  2 },
    { TEXT("blu"),   EDwaScheme::LossyDct, EEXRPixelType::Half,   2 },
    { TEXT("blu"),   EDwaScheme::LossyDct, EEXRPixelType::Float,  2 },
    { TEXT("blue"),  EDwaScheme::LossyDct, EEXRPixelType::Half,   2 },
    { TEXT("blue"),  EDwaScheme::LossyDct, EEXRPixelType::Float,  2 },
    { TEXT("y"),     EDwaScheme::LossyDct, EEXRPixelType::Half,  -1 },
    { TEXT("y"),     EDwaScheme::LossyDct, EEXRPixelType::Float, -1 },
    { TEXT("by"),    EDwaScheme::LossyDct, EEXRPixelType::Half,  -1 },
    { TEXT("by"),    EDwaScheme::LossyDct, EEXRPixelType::Float, -1 },
    { TEXT("ry"),    EDwaScheme::LossyDct, EEXRPixelType::Half,  -1 },
    { TEXT("ry"),    EDwaScheme::LossyDct, EEXRPixelType::Float, -1 },
    { TEXT("a"),     EDwaScheme::Rle,      EEXRPixelType::UInt,  -1 },
    { TEXT("a"),     EDwaScheme::Rle,      EEXRPixelType::Half,  -1 },
    { TEXT("a"),     EDwaScheme::Rle,      EEXRPixelType::Float, -1 },
};

// The zig-zag position of each coefficient in row-major order
static constexpr uint8 DwaZigZag[DwaBlockValues] =
{
     0,  1,  5,  6, 14, 15, 27, 28,
     2,  4,  7, 13, 16, 26, 29, 42,
     3,  8, 12, 17, 25, 30, 41, 43,
     9, 11, 18, 24, 31, 40, 44, 53,
    10, 19, 23, 32, 39, 45, 52, 54,
    20, 22, 33, 38, 46, 51, 55, 60,
    21, 34, 37, 47, 50, 56, 59, 61,
    35, 36, 48, 49, 57, 58, 62, 63,
};

// A channel of the chunk: its samples' size, how the rules compress it, and where each of its lines goes in the output
struct FDwaChannel
{
    const FEXRChannel* Source = nullptr;
    int32              Width  = 0;
    int32              Height = 0;
    int32              PixelSize = 2;
    EDwaScheme         Scheme = EDwaScheme::Unknown;
    TArray<uint8*>     Rows;
    bool               bDone  = false;
};

static float WidenHalf(uint16 Bits)
{
    FFloat16 Half;
    Half.Encoded = Bits;
    return Half.GetFloat();
}

static uint16 NarrowFloat(float Value)
{
    return FFloat16(Value).Encoded;
}

// The nonlinear halves DWA stores back to linear: x^2.2 up to 1 and e^(2.2 (x - 1)) above, with infinities and NaNs becoming 0
static const uint16* GetToLinearTable()
{
    static const TArray<uint16> Table = []()
    {
        TArray<uint16> Values;
        Values.Resize(1 << 16);
        for (int32 Bits = 0; Bits < (1 << 16); ++Bits)
        {
            if (Bits == 0 || (Bits & 0x7C00) == 0x7C00)
            {
                Values[Bits] = 0;
                continue;
            }

            const float Value    = WidenHalf(static_cast<uint16>(Bits));
            const float Sign     = Value < 0.0f ? -1.0f : 1.0f;
            const float Absolute = Math::Abs(Value);
            const float Linear   = Absolute <= 1.0f ? Math::Pow(Absolute, 2.2f) : Math::Pow(9.02501329156f, Absolute - 1.0f);
            Values[Bits] = NarrowFloat(Sign * Linear);
        }

        return Values;
    }();

    return Table.Data();
}

// OpenEXR's float 8x8 inverse DCT, rows then columns, with its constants
static void InverseDct8x8(float* Data)
{
    const float A = 0.5f * Math::Cos(3.14159f / 4.0f);
    const float B = 0.5f * Math::Cos(3.14159f / 16.0f);
    const float C = 0.5f * Math::Cos(3.14159f / 8.0f);
    const float D = 0.5f * Math::Cos(3.0f * 3.14159f / 16.0f);
    const float E = 0.5f * Math::Cos(5.0f * 3.14159f / 16.0f);
    const float F = 0.5f * Math::Cos(3.0f * 3.14159f / 8.0f);
    const float G = 0.5f * Math::Cos(7.0f * 3.14159f / 16.0f);

    const auto Transform = [&](float* Values, int32 Stride)
    {
        float Alpha[4];
        float Beta[4];
        float Theta[4];
        float Gamma[4];

        Alpha[0] = C * Values[2 * Stride];
        Alpha[1] = F * Values[2 * Stride];
        Alpha[2] = C * Values[6 * Stride];
        Alpha[3] = F * Values[6 * Stride];

        Beta[0] = B * Values[1 * Stride] + D * Values[3 * Stride] + E * Values[5 * Stride] + G * Values[7 * Stride];
        Beta[1] = D * Values[1 * Stride] - G * Values[3 * Stride] - B * Values[5 * Stride] - E * Values[7 * Stride];
        Beta[2] = E * Values[1 * Stride] - B * Values[3 * Stride] + G * Values[5 * Stride] + D * Values[7 * Stride];
        Beta[3] = G * Values[1 * Stride] - E * Values[3 * Stride] + D * Values[5 * Stride] - B * Values[7 * Stride];

        Theta[0] = A * (Values[0] + Values[4 * Stride]);
        Theta[3] = A * (Values[0] - Values[4 * Stride]);
        Theta[1] = Alpha[0] + Alpha[3];
        Theta[2] = Alpha[1] - Alpha[2];

        Gamma[0] = Theta[0] + Theta[1];
        Gamma[1] = Theta[3] + Theta[2];
        Gamma[2] = Theta[3] - Theta[2];
        Gamma[3] = Theta[0] - Theta[1];

        Values[0 * Stride] = Gamma[0] + Beta[0];
        Values[1 * Stride] = Gamma[1] + Beta[1];
        Values[2 * Stride] = Gamma[2] + Beta[2];
        Values[3 * Stride] = Gamma[3] + Beta[3];
        Values[4 * Stride] = Gamma[3] - Beta[3];
        Values[5 * Stride] = Gamma[2] - Beta[2];
        Values[6 * Stride] = Gamma[1] - Beta[1];
        Values[7 * Stride] = Gamma[0] - Beta[0];
    };

    for (int32 Row = 0; Row < DwaBlockSize; ++Row)
    {
        Transform(Data + Row * DwaBlockSize, 1);
    }

    for (int32 Column = 0; Column < DwaBlockSize; ++Column)
    {
        Transform(Data + Column, DwaBlockSize);
    }
}

static bool MatchesRule(const FDwaRule& Rule, const FEXRChannel& Channel)
{
    if (Rule.Type != Channel.Type)
    {
        return false;
    }

    const int32   Dot    = Channel.Name.FindLastChar('.');
    const FString Suffix = Dot == FString::InvalidIndex ? Channel.Name : Channel.Name.SubString(Dot + 1, Channel.Name.Length() - Dot - 1);
    return Suffix.Equals(Rule.Suffix, Rule.bCaseInsensitive ? EStringCaseType::NoCase : EStringCaseType::CaseSensitive);
}

static FString GetPrefix(const FEXRChannel& Channel)
{
    const int32 Dot = Channel.Name.FindLastChar('.');
    return Dot == FString::InvalidIndex ? FString() : Channel.Name.SubString(0, Dot + 1);
}

static void AddStaticRules(const FDwaStaticRule* Rules, int32 NumRules, bool bCaseInsensitive, TArray<FDwaRule>& OutRules)
{
    for (int32 Index = 0; Index < NumRules; ++Index)
    {
        FDwaRule& Rule = OutRules.Emplace();
        Rule.Suffix           = FString(Rules[Index].Suffix);
        Rule.Scheme           = Rules[Index].Scheme;
        Rule.Type             = Rules[Index].Type;
        Rule.CscIndex         = Rules[Index].CscIndex;
        Rule.bCaseInsensitive = bCaseInsensitive;
    }
}

static bool ReadRules(FBinaryReader& Reader, TArray<FDwaRule>& OutRules)
{
    const uint16 RuleSize = Reader.ReadUInt16();
    if (RuleSize < 2)
    {
        return false;
    }

    FBinaryReader Rules = Reader.ReadSubReader(RuleSize - 2);
    while (!Rules.HasError() && Rules.GetRemaining() > 0)
    {
        FDwaRule& Rule = OutRules.Emplace();
        Rule.Suffix = Rules.ReadNullTerminatedString(DwaMaxSuffix + 1);

        const uint8 Value = Rules.ReadUInt8();
        const uint8 Type  = Rules.ReadUInt8();

        Rule.CscIndex         = int32(Value >> 4) - 1;
        Rule.Scheme           = static_cast<EDwaScheme>((Value >> 2) & 3);
        Rule.bCaseInsensitive = (Value & 1) != 0;
        Rule.Type             = static_cast<EEXRPixelType>(Type);

        if (Rule.CscIndex < -1 || Rule.CscIndex >= 3 || uint8(Rule.Scheme) > uint8(EDwaScheme::Rle) || Type > uint8(EEXRPixelType::Float))
        {
            return false;
        }
    }

    return !Rules.HasError() && !Reader.HasError();
}

// Decodes the lossy channels, one or an RGB triplet, block by block: the DC and run-coded AC coefficients, the inverse DCT, Y'CbCr to RGB for
// a triplet, then each half back to linear when ToLinear is given
static bool DecodeLossyDct(FDwaChannel* const* Channels, int32 NumChannels, const uint16*& InOutAc, const uint16* AcEnd, const uint16*& InOutDc, uint64& InOutDcRemaining,
    const uint16* ToLinear)
{
    const int32 Width       = Channels[0]->Width;
    const int32 Height      = Channels[0]->Height;
    const int32 NumBlocksX  = (Width + DwaBlockSize - 1) / DwaBlockSize;
    const int32 NumBlocksY  = (Height + DwaBlockSize - 1) / DwaBlockSize;
    const int32 PlaneBlocks = NumBlocksX * NumBlocksY;
    if (InOutDcRemaining < uint64(NumChannels) * PlaneBlocks)
    {
        return false;
    }

    // Each channel's DC values are one plane, so the planes follow one another
    const uint16* Dc[3] = {};
    for (int32 Channel = 0; Channel < NumChannels; ++Channel)
    {
        Dc[Channel] = InOutDc + int64(Channel) * PlaneBlocks;
    }

    TArray<uint16> RowBlocks[3];
    for (int32 Channel = 0; Channel < NumChannels; ++Channel)
    {
        RowBlocks[Channel].Resize(NumBlocksX * DwaBlockValues);
    }

    float Block[3][DwaBlockValues];
    for (int32 BlockY = 0; BlockY < NumBlocksY; ++BlockY)
    {
        for (int32 BlockX = 0; BlockX < NumBlocksX; ++BlockX)
        {
            for (int32 Channel = 0; Channel < NumChannels; ++Channel)
            {
                uint16 Zigzag[DwaBlockValues] = {};
                Zigzag[0] = *Dc[Channel]++;

                int32 LastNonZero = 0;
                int32 Component   = 1;
                while (Component < DwaBlockValues)
                {
                    if (InOutAc >= AcEnd)
                    {
                        return false;
                    }

                    const uint16 Value = *InOutAc++;
                    if ((Value & DwaRunMask) == DwaRunMask)
                    {
                        const int32 Run = Value & 0xFF;
                        Component += Run == 0 ? DwaBlockValues : Run;
                    }
                    else
                    {
                        LastNonZero       = Component;
                        Zigzag[Component] = Value;
                        ++Component;
                    }
                }

                float* Values = Block[Channel];
                if (LastNonZero == 0)
                {
                    const float Constant = WidenHalf(Zigzag[0]) * 3.535536e-01f * 3.535536e-01f;
                    for (float& Value : Block[Channel])
                    {
                        Value = Constant;
                    }
                }
                else
                {
                    for (int32 Index = 0; Index < DwaBlockValues; ++Index)
                    {
                        Values[Index] = WidenHalf(Zigzag[DwaZigZag[Index]]);
                    }

                    InverseDct8x8(Values);
                }
            }

            if (NumChannels == 3)
            {
                for (int32 Index = 0; Index < DwaBlockValues; ++Index)
                {
                    const float Y  = Block[0][Index];
                    const float Cb = Block[1][Index];
                    const float Cr = Block[2][Index];
                    Block[0][Index] = Y + 1.5747f * Cr;
                    Block[1][Index] = Y - 0.1873f * Cb - 0.4682f * Cr;
                    Block[2][Index] = Y + 1.8556f * Cb;
                }
            }

            for (int32 Channel = 0; Channel < NumChannels; ++Channel)
            {
                uint16* Destination = RowBlocks[Channel].Data() + int64(BlockX) * DwaBlockValues;
                for (int32 Index = 0; Index < DwaBlockValues; ++Index)
                {
                    Destination[Index] = NarrowFloat(Block[Channel][Index]);
                }
            }
        }

        // The blocks' halves into the channel's lines, back to linear
        const int32 LastY = Math::Min((BlockY + 1) * DwaBlockSize, Height);
        for (int32 Channel = 0; Channel < NumChannels; ++Channel)
        {
            for (int32 Y = BlockY * DwaBlockSize; Y < LastY; ++Y)
            {
                uint8* Row = Channels[Channel]->Rows[Y];
                for (int32 X = 0; X < Width; ++X)
                {
                    const uint16 Half = RowBlocks[Channel][(X / DwaBlockSize) * DwaBlockValues + (Y % DwaBlockSize) * DwaBlockSize + X % DwaBlockSize];
                    const uint16 Out  = ToLinear ? ToLinear[Half] : Half;
                    Row[X * 2]     = static_cast<uint8>(Out & 0xFF);
                    Row[X * 2 + 1] = static_cast<uint8>(Out >> 8);
                }
            }
        }
    }

    // A float channel was decoded as halves, widened in place from the end of each line
    for (int32 Channel = 0; Channel < NumChannels; ++Channel)
    {
        if (Channels[Channel]->Source->Type != EEXRPixelType::Float)
        {
            continue;
        }

        for (uint8* Row : Channels[Channel]->Rows)
        {
            for (int32 X = Width - 1; X >= 0; --X)
            {
                const float Value = WidenHalf(static_cast<uint16>(Row[X * 2] | (Row[X * 2 + 1] << 8)));
                Memory::Memcpy(Row + X * 4, &Value, sizeof(float));
            }
        }
    }

    InOutDc          += int64(NumChannels) * PlaneBlocks;
    InOutDcRemaining -= uint64(NumChannels) * PlaneBlocks;
    return true;
}

// The ZIP predictor and byte split undone, as DWA's DC values are stored
static void UndoZipPredictor(uint8* Bytes, uint64 Size, uint8* Output)
{
    for (uint64 Index = 1; Index < Size; ++Index)
    {
        Bytes[Index] = static_cast<uint8>(Bytes[Index - 1] + Bytes[Index] - 128);
    }

    const uint8* First  = Bytes;
    const uint8* Second = Bytes + (Size + 1) / 2;
    for (uint64 Index = 0; Index < Size; ++Index)
    {
        Output[Index] = (Index % 2 == 0) ? *First++ : *Second++;
    }
}

// OpenEXR's run-length coding: a negative count is that many literal bytes, any other count repeats the next byte count + 1 times
static bool DecodeRunLengths(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize)
{
    uint64 In  = 0;
    uint64 Out = 0;
    while (In < InputSize)
    {
        const int32 Count = static_cast<int8>(Input[In++]);
        if (Count < 0)
        {
            const uint64 Literals = static_cast<uint64>(-Count);
            if (Literals > InputSize - In || Literals > OutputSize - Out)
            {
                return false;
            }

            Memory::Memcpy(Output + Out, Input + In, Literals);
            In  += Literals;
            Out += Literals;
        }
        else
        {
            const uint64 Run = static_cast<uint64>(Count) + 1;
            if (In >= InputSize || Run > OutputSize - Out)
            {
                return false;
            }

            Memory::Memset(Output + Out, Input[In++], Run);
            Out += Run;
        }
    }

    return Out == OutputSize;
}

static bool InflateExactly(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize)
{
    uint64 Written = 0;
    return Inflate::DecompressZlib(Input, InputSize, Output, OutputSize, &Written) && Written == OutputSize;
}

bool EXRCodecs::DecompressDWA(const FEXRChunkLines& Lines, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize)
{
    FBinaryReader Reader(Packed, PackedSize);

    uint64 Counters[DwaNumCounters];
    for (uint64& Counter : Counters)
    {
        Counter = Reader.ReadUInt64();
    }

    const uint64 Version = Counters[DwaVersion];
    if (Reader.HasError() || Version > 2)
    {
        return false;
    }

    for (uint64 Counter : Counters)
    {
        if (int64(Counter) < 0)
        {
            return false;
        }
    }

    TArray<FDwaRule> Rules;
    if (Version < 2)
    {
        AddStaticRules(DwaLegacyRules, ARRAY_COUNT(DwaLegacyRules), true, Rules);
    }
    else if (!ReadRules(Reader, Rules))
    {
        return false;
    }

    // The sections follow the rules: lossless leftovers, AC, DC, then run-length coded channels
    const uint8* Unknown = Reader.ReadView(Counters[DwaUnknownCompressedSize]);
    const uint8* Ac      = Reader.ReadView(Counters[DwaAcCompressedSize]);
    const uint8* Dc      = Reader.ReadView(Counters[DwaDcCompressedSize]);
    const uint8* Rle     = Reader.ReadView(Counters[DwaRleCompressedSize]);
    if (Reader.HasError())
    {
        return false;
    }

    // Each channel takes the scheme of the last rule it matches; channels sharing a prefix and matching the three slots are a triplet
    TArray<FDwaChannel> Channels;
    TArray<FString>     Prefixes;
    TArray<int32>       Triplets;
    for (const FEXRChannel& Source : *Lines.Channels)
    {
        FDwaChannel& Channel = Channels.Emplace();
        Channel.Source    = &Source;
        Channel.Width     = CountSamples(Source.XSampling, Lines.MinX, Lines.MaxX);
        Channel.Height    = CountSamples(Source.YSampling, Lines.FirstY, Lines.LastY);
        Channel.PixelSize = Source.Type == EEXRPixelType::Half ? 2 : 4;

        const FString Prefix = GetPrefix(Source);
        int32 PrefixIndex = Prefixes.Find(Prefix);
        if (PrefixIndex < 0)
        {
            PrefixIndex = Prefixes.Size();
            Prefixes.Add(Prefix);
            Triplets.Append({ -1, -1, -1 });
        }

        for (const FDwaRule& Rule : Rules)
        {
            if (MatchesRule(Rule, Source))
            {
                Channel.Scheme = Rule.Scheme;
                if (Rule.CscIndex >= 0)
                {
                    Triplets[PrefixIndex * 3 + Rule.CscIndex] = Channels.Size() - 1;
                }
            }
        }
    }

    // Where each channel's lines go: every line holds the channels sampled on it in turn
    uint64 RowOffset = 0;
    for (int32 Y = Lines.FirstY; Y <= Lines.LastY; ++Y)
    {
        for (FDwaChannel& Channel : Channels)
        {
            if (PositiveModulo(Y, Channel.Source->YSampling) != 0)
            {
                continue;
            }

            const uint64 RowSize = uint64(Channel.Width) * Channel.PixelSize;
            if (RowOffset + RowSize > OutputSize)
            {
                return false;
            }

            Channel.Rows.Add(Output + RowOffset);
            RowOffset += RowSize;
        }
    }

    uint64 UnknownSize = 0;
    uint64 RleSize     = 0;
    uint64 LossyBlocks = 0;
    for (const FDwaChannel& Channel : Channels)
    {
        const uint64 Size = uint64(Channel.Width) * Channel.Height * Channel.PixelSize;
        UnknownSize += Channel.Scheme == EDwaScheme::Unknown ? Size : 0;
        RleSize     += Channel.Scheme == EDwaScheme::Rle ? Size : 0;
        LossyBlocks += Channel.Scheme == EDwaScheme::LossyDct ? uint64((Channel.Width + 7) / 8) * ((Channel.Height + 7) / 8) : 0;
    }

    // Every size is checked against what the channels can hold before anything is allocated
    const uint64 UnknownStored = Counters[DwaUnknownUncompressedSize];
    const uint64 RleStored     = Counters[DwaRleRawSize];
    if (RowOffset != OutputSize || UnknownStored < UnknownSize || RleStored < RleSize || UnknownStored + RleStored > OutputSize ||
        (UnknownSize == 0) != (UnknownStored == 0 && Counters[DwaUnknownCompressedSize] == 0) || (RleSize == 0) != (RleStored == 0 && Counters[DwaRleCompressedSize] == 0) ||
        Counters[DwaRleUncompressedSize] > 2 * RleStored + 2 || Counters[DwaAcUncompressedCount] > LossyBlocks * (DwaBlockValues - 1) ||
        Counters[DwaDcUncompressedCount] > LossyBlocks)
    {
        return false;
    }

    TArray<uint8> UnknownData;
    UnknownData.Resize(static_cast<int32>(UnknownStored));
    if (UnknownStored > 0 && !InflateExactly(Unknown, Counters[DwaUnknownCompressedSize], UnknownData.Data(), UnknownStored))
    {
        return false;
    }

    TArray<uint16> AcData;
    AcData.Resize(static_cast<int32>(Counters[DwaAcUncompressedCount]));
    if (Counters[DwaAcCompressedSize] > 0)
    {
        const bool bAcRead = Counters[DwaAcCompression] == DwaStaticHuffman
            ? DecodeHuffman(Ac, Counters[DwaAcCompressedSize], AcData.Data(), Counters[DwaAcUncompressedCount])
            : Counters[DwaAcCompression] == DwaDeflate && InflateExactly(Ac, Counters[DwaAcCompressedSize], reinterpret_cast<uint8*>(AcData.Data()), Counters[DwaAcUncompressedCount] * 2);
        if (!bAcRead)
        {
            return false;
        }
    }

    TArray<uint16> DcData;
    DcData.Resize(static_cast<int32>(Counters[DwaDcUncompressedCount]));
    if (Counters[DwaDcCompressedSize] > 0)
    {
        TArray<uint8> Predicted;
        Predicted.Resize(static_cast<int32>(Counters[DwaDcUncompressedCount] * 2));
        if (!InflateExactly(Dc, Counters[DwaDcCompressedSize], Predicted.Data(), Counters[DwaDcUncompressedCount] * 2))
        {
            return false;
        }

        UndoZipPredictor(Predicted.Data(), uint64(Predicted.Size()), reinterpret_cast<uint8*>(DcData.Data()));
    }
    else if (Counters[DwaDcUncompressedCount] != 0)
    {
        return false;
    }

    TArray<uint8> RleData;
    RleData.Resize(static_cast<int32>(RleStored));
    if (RleStored > 0)
    {
        TArray<uint8> RunLengths;
        RunLengths.Resize(static_cast<int32>(Counters[DwaRleUncompressedSize]));
        if (!InflateExactly(Rle, Counters[DwaRleCompressedSize], RunLengths.Data(), Counters[DwaRleUncompressedSize]) ||
            !DecodeRunLengths(RunLengths.Data(), uint64(RunLengths.Size()), RleData.Data(), RleStored))
        {
            return false;
        }
    }

    const uint16* AcCursor    = AcData.Data();
    const uint16* AcEnd       = AcData.Data() + AcData.Size();
    const uint16* DcCursor    = DcData.Data();
    uint64        DcRemaining = uint64(DcData.Size());

    // Triplets first, in the order their prefixes appear, when the three share their sampling
    for (int32 Prefix = 0; Prefix < Prefixes.Size(); ++Prefix)
    {
        const int32* Triplet = &Triplets[Prefix * 3];
        if (Triplet[0] < 0 || Triplet[1] < 0 || Triplet[2] < 0)
        {
            continue;
        }

        FDwaChannel* Members[3] = { &Channels[Triplet[0]], &Channels[Triplet[1]], &Channels[Triplet[2]] };
        if (Members[0]->Source->XSampling != Members[1]->Source->XSampling || Members[0]->Source->XSampling != Members[2]->Source->XSampling ||
            Members[0]->Source->YSampling != Members[1]->Source->YSampling || Members[0]->Source->YSampling != Members[2]->Source->YSampling)
        {
            continue;
        }

        if (Members[0]->Scheme != EDwaScheme::LossyDct || Members[1]->Scheme != EDwaScheme::LossyDct || Members[2]->Scheme != EDwaScheme::LossyDct ||
            !DecodeLossyDct(Members, 3, AcCursor, AcEnd, DcCursor, DcRemaining, GetToLinearTable()))
        {
            return false;
        }

        Members[0]->bDone = Members[1]->bDone = Members[2]->bDone = true;
    }

    const uint8* UnknownCursor = UnknownData.Data();
    uint8*       RleCursor     = RleData.Data();
    for (FDwaChannel& Channel : Channels)
    {
        if (Channel.bDone || Channel.Width == 0 || Channel.Height == 0)
        {
            continue;
        }

        if (Channel.Scheme == EDwaScheme::LossyDct)
        {
            FDwaChannel* Single[1] = { &Channel };
            if (!DecodeLossyDct(Single, 1, AcCursor, AcEnd, DcCursor, DcRemaining, Channel.Source->bLinear ? nullptr : GetToLinearTable()))
            {
                return false;
            }
        }
        else if (Channel.Scheme == EDwaScheme::Rle)
        {
            // The channel's bytes are planes, each byte of every sample together
            const uint64 PlaneSize = uint64(Channel.Width) * Channel.Height;
            uint64       Sample    = 0;
            for (uint8* Row : Channel.Rows)
            {
                for (int32 X = 0; X < Channel.Width; ++X, ++Sample)
                {
                    for (int32 Byte = 0; Byte < Channel.PixelSize; ++Byte)
                    {
                        Row[X * Channel.PixelSize + Byte] = RleCursor[Byte * PlaneSize + Sample];
                    }
                }
            }

            RleCursor += PlaneSize * Channel.PixelSize;
        }
        else
        {
            const uint64 RowSize = uint64(Channel.Width) * Channel.PixelSize;
            for (uint8* Row : Channel.Rows)
            {
                Memory::Memcpy(Row, UnknownCursor, RowSize);
                UnknownCursor += RowSize;
            }
        }
    }

    return true;
}
