#include "Core/Containers/Array.h"
#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/BinaryReader.h"
#include "Core/Templates/NumericLimits.h"
#include "FormatOpenEXR/HTJ2K.h"
#include "FormatOpenEXR/OpenEXRCodecs.h"

#include <cmath>

// HTJ2K256, HTJ2K32 and LJ2K, after OpenEXRCore's internal_ht and internal_ht_common (BSD-3-Clause, Copyright Contributors to the OpenEXR
// Project, see LICENSE-OpenEXR.md). A chunk starts with a big-endian header, its magic, the length of what follows it, and for each JPEG 2000
// component the OpenEXR channel it holds; the codestream follows, a component a channel, each sample a half's or a 32-bit value's bits as an
// integer. LJ2K codes the RGB channels with the irreversible wavelet, through a lookup table nonlinearity back to those bits; its files from
// OpenEXR 3.5.0 and 3.5.1, with HTJ2K's magic, hold the lossy samples in a transfer function of their own instead

static constexpr uint16 HTJ2K_MAGIC = ('H' << 8) | 'T';
static constexpr uint16 LJ2K_MAGIC  = ('H' << 8) | 'L';

// OpenEXR's HT_NUM_DECOMPS: the most decomposition levels a padded codestream may have
static constexpr int32 MAX_PADDED_LEVELS = 5;

// The legacy transfer function's scales, OpenEXR's LEGACY_INT16_HALF_FACTOR and LEGACY_INT32_FLOAT_FACTOR
static constexpr double LEGACY_HALF_SCALE  = 5424.23808866629;
static constexpr double LEGACY_FLOAT_SCALE = 51961246.180338;

// OpenEXR's ht_padded_length: the smallest length from Length up that's 1 modulo 2^NumLevels, where every fold of the wavelet's symmetric
// extension falls on a low-pass sample; -1 for more levels than a padded codestream may have
static int64 GetPaddedLength(int64 Length, int32 NumLevels)
{
    if (Length < 0 || NumLevels < 0 || NumLevels > MAX_PADDED_LEVELS)
    {
        return -1;
    }

    const int64 Period = int64(1) << NumLevels;
    const int64 Padded = Length + (((1 - Length) % Period) + Period) % Period;
    return Padded > int64(TNumericLimits<int32>::Max()) ? -1 : Padded;
}

// OpenEXR's tf_to_linear, its float constants widened to double as it widens them
static double LegacyToLinear(double Value)
{
    const double Sign      = Value < 0.0 ? -1.0 : 1.0;
    const double Magnitude = std::fabs(Value);
    if (Magnitude <= 1.0)
    {
        return Sign * std::pow(Magnitude, double(2.2f));
    }

    return Sign * std::exp(double(2.2f) * (Magnitude - 1.0));
}

// OpenEXR's legacy_int16_to_half and legacy_int32_to_float, as the bits of the half or float
static uint32 LegacyToBits(int64 Sample, bool bHalf)
{
    const int32 Value = static_cast<int32>(Sample);
    if (bHalf)
    {
        const float Linear = static_cast<float>(LegacyToLinear(double(Math::Clamp(Value, -32767, 32767)) / LEGACY_HALF_SCALE));
        return FFloat16(Linear).Encoded;
    }

    const double Highest = double(TNumericLimits<float>::Max());
    const float  Float   = static_cast<float>(Math::Clamp(LegacyToLinear(double(Value) / LEGACY_FLOAT_SCALE), -Highest, Highest));
    uint32       Bits    = 0;
    Memory::Memcpy(&Bits, &Float, sizeof(uint32));
    return Bits;
}

bool EXRCodecs::DecompressHTJ2K(const FEXRChunkLines& Lines, bool bLJ2K, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize)
{
    const TArray<FEXRChannel>& Channels = *Lines.Channels;

    // HTJ2K's magic always, LJ2K's for LJ2K only
    FBinaryReader Header(Packed, PackedSize);
    const uint16  Magic           = Header.ReadUInt16BE();
    const uint32  PayloadLength   = Header.ReadUInt32BE();
    const uint64  CodestreamStart = Header.Tell() + PayloadLength;
    const uint16  NumComponents   = Header.ReadUInt16BE();
    if (Header.HasError() || (Magic != HTJ2K_MAGIC && !(bLJ2K && Magic == LJ2K_MAGIC)) || CodestreamStart >= PackedSize || NumComponents != Channels.Size())
    {
        return false;
    }

    // Each component's channel, every channel named once
    TArray<int32> ChannelOf;
    TArray<int32> ComponentOf;
    ComponentOf.Reset(Channels.Size(), -1);
    for (int32 Component = 0; Component < NumComponents; ++Component)
    {
        const uint16 Channel = Header.ReadUInt16BE();
        if (Header.HasError() || Channel >= Channels.Size() || ComponentOf[Channel] >= 0)
        {
            return false;
        }

        ChannelOf.Add(Channel);
        ComponentOf[Channel] = Component;
    }

    // The codestream is the chunk, or for lossy coding the chunk padded by repeating its last row and column to where the wavelet's folds
    // fall on low-pass samples, the padding dropped again below; only a chunk without subsampled channels is padded
    const int32 ChunkWidth  = Lines.MaxX - Lines.MinX + 1;
    const int32 ChunkHeight = Lines.LastY - Lines.FirstY + 1;

    FHTJ2KLimits Limits;
    Limits.NumComponents = NumComponents;
    Limits.MaxWidth      = int64(ChunkWidth) + (1 << MAX_PADDED_LEVELS) - 1;
    Limits.MaxHeight     = int64(ChunkHeight) + (1 << MAX_PADDED_LEVELS) - 1;

    FHTJ2KImage Image;
    FString     Error;
    if (!HTJ2K::Decode(Packed + CodestreamStart, PackedSize - CodestreamStart, Limits, Image, Error))
    {
        return false;
    }

    const bool bPadded = Image.Width != ChunkWidth || Image.Height != ChunkHeight;
    if (bPadded && (Image.bReversible || Image.Width != GetPaddedLength(ChunkWidth, Image.NumLevels) || Image.Height != GetPaddedLength(ChunkHeight, Image.NumLevels)))
    {
        return false;
    }

    for (int32 Component = 0; Component < NumComponents; ++Component)
    {
        const FHTJ2KComponent& Coded   = Image.Components[Component];
        const FEXRChannel&     Channel = Channels[ChannelOf[Component]];
        const int32            Width   = CountSamples(Channel.XSampling, Lines.MinX, Lines.MaxX);
        const int32            Height  = CountSamples(Channel.YSampling, Lines.FirstY, Lines.LastY);
        if (bPadded)
        {
            if (Coded.XSampling != 1 || Coded.YSampling != 1 || Width != ChunkWidth || Height != ChunkHeight || Coded.Width != Image.Width || Coded.Height != Image.Height)
            {
                return false;
            }
        }
        else if (Coded.Width != Width || Coded.Height != Height || Width != Image.Width / Coded.XSampling || Height != Image.Height / Coded.YSampling)
        {
            return false;
        }
    }

    // Each line holds every channel sampled on it in turn, a padded component's first rows and columns being the chunk's
    const bool    bLegacy = bLJ2K && Magic == HTJ2K_MAGIC;
    TArray<int32> NextRow;
    NextRow.Reset(NumComponents, 0);

    uint64 Written = 0;
    for (int32 Y = Lines.FirstY; Y <= Lines.LastY; ++Y)
    {
        for (int32 Index = 0; Index < Channels.Size(); ++Index)
        {
            const FEXRChannel& Channel = Channels[Index];
            if (PositiveModulo(Y, Channel.YSampling) != 0)
            {
                continue;
            }

            const FHTJ2KComponent& Component = Image.Components[ComponentOf[Index]];
            const int64*           Samples   = Component.Samples.Data() + int64(NextRow[ComponentOf[Index]]++) * Component.Width;
            const int32            Width     = CountSamples(Channel.XSampling, Lines.MinX, Lines.MaxX);
            const bool             bHalf     = Channel.Type == EEXRPixelType::Half;
            const bool             bLossy    = bLegacy && !Component.bReversible;
            const uint64           PixelSize = GetPixelSize(Channel.Type);
            if (Written + uint64(Width) * PixelSize > OutputSize)
            {
                return false;
            }

            for (int32 X = 0; X < Width; ++X, Written += PixelSize)
            {
                const uint32 Bits = bLossy ? LegacyToBits(Samples[X], bHalf) : static_cast<uint32>(Samples[X]);
                if (bHalf)
                {
                    const uint16 Half = static_cast<uint16>(Bits);
                    Memory::Memcpy(Output + Written, &Half, sizeof(uint16));
                }
                else
                {
                    Memory::Memcpy(Output + Written, &Bits, sizeof(uint32));
                }
            }
        }
    }

    return Written == OutputSize;
}
