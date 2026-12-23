#include "Core/Containers/Array.h"
#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "FormatOpenEXR/OpenEXRCodecs.h"

#include <cmath>

// B44 and B44A, ported from OpenEXRCore's internal_b44 and internal_b44_table_init (BSD-3-Clause, Copyright Contributors to the OpenEXR
// Project and DreamWorks Animation LLC, see LICENSE-OpenEXR.md). Each half channel is stored as 4x4 blocks covering all its samples in the
// chunk: 14 bytes holding the first value and the differences down and across, 6 bits each scaled by a shared shift, or 3 bytes for a
// block of one value. Values are kept in an order that sorts like their numbers, and channels marked linear were stored through a log
// curve. Every other channel is stored as it is

static constexpr int32 B44_BLOCK_SIZE = 14;
static constexpr int32 B44_FLAT_SIZE  = 3;

// A third byte of 13 << 2 or more, a shift no 14-byte block uses, marks a flat block
static constexpr uint8 B44_FLAT_MARKER = 13 << 2;

// Back from the order that sorts like the numbers: negative values have every bit flipped, the others only the sign
static uint16 FromSortable(uint16 Value)
{
    return (Value & 0x8000) ? static_cast<uint16>(Value & 0x7FFF) : static_cast<uint16>(~Value);
}

static void UnpackFlat(const uint8* Bytes, uint16 OutValues[16])
{
    const uint16 Value = FromSortable(static_cast<uint16>((Bytes[0] << 8) | Bytes[1]));
    for (int32 Index = 0; Index < 16; ++Index)
    {
        OutValues[Index] = Value;
    }
}

// The first value, then the rest of the first column each from the value above it and every other value from the one to its left, as
// differences of 6 bits from bit 22 of the block on, in this order of values
static void UnpackBlock(const uint8* Bytes, uint16 OutValues[16])
{
    static constexpr int32 Order[15]    = { 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15 };
    static constexpr int32 Previous[16] = { 0, 0, 1, 2, 0, 4, 5, 6, 4, 8, 9, 10, 8, 12, 13, 14 };

    const uint32 Shift = Bytes[2] >> 2;
    const uint32 Bias  = 0x20u << Shift;

    uint32 Values[16];
    Values[0] = (uint32(Bytes[0]) << 8) | Bytes[1];

    for (int32 Index = 0; Index < 15; ++Index)
    {
        const int32  FirstBit   = 22 + Index * 6;
        const uint32 Pair       = (uint32(Bytes[FirstBit / 8]) << 8) | (FirstBit / 8 + 1 < B44_BLOCK_SIZE ? Bytes[FirstBit / 8 + 1] : 0);
        const uint32 Difference = (Pair >> (16 - FirstBit % 8 - 6)) & 0x3Fu;

        const int32 Target = Order[Index];
        Values[Target]     = (Values[Previous[Target]] + (Difference << Shift) - Bias) & 0xFFFFu;
    }

    for (int32 Index = 0; Index < 16; ++Index)
    {
        OutValues[Index] = FromSortable(static_cast<uint16>(Values[Index]));
    }
}

// A linear channel's values were stored as exp(value / 8), so they come back through 8 * log(value); infinities, NaNs and negatives become 0
static uint16 ToLinear(uint16 Value)
{
    if ((Value & 0x7C00) == 0x7C00 || Value > 0x8000)
    {
        return 0;
    }

    FFloat16 Half;
    Half.Encoded = Value;
    return FFloat16(8.0f * std::log(Half.GetFloat())).Encoded;
}

bool EXRCodecs::DecompressB44(const FEXRChunkLines& Lines, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize)
{
    // Each channel's samples for the whole chunk, one channel after the other
    TArray<uint8> Planar;
    if (!Planar.TryResizeUninitialized(static_cast<int32>(OutputSize)))
    {
        return false;
    }

    const uint8* In        = Packed;
    const uint8* End       = Packed + PackedSize;
    uint64       PlaneSize = 0;
    for (const FEXRChannel& Channel : *Lines.Channels)
    {
        const int32  Width     = CountSamples(Channel.XSampling, Lines.MinX, Lines.MaxX);
        const int32  Height    = CountSamples(Channel.YSampling, Lines.FirstY, Lines.LastY);
        const uint64 PixelSize = GetPixelSize(Channel.Type);
        const uint64 Size      = uint64(Width) * uint64(Height) * PixelSize;
        if (PlaneSize + Size > OutputSize)
        {
            return false;
        }

        uint8* Plane = Planar.Data() + PlaneSize;
        PlaneSize   += Size;

        if (Channel.Type != EEXRPixelType::Half)
        {
            if (uint64(End - In) < Size)
            {
                return false;
            }

            Memory::Memcpy(Plane, In, Size);
            In += Size;
            continue;
        }

        for (int32 Y = 0; Y < Height; Y += 4)
        {
            for (int32 X = 0; X < Width; X += 4)
            {
                uint16 Values[16];
                if (End - In >= B44_FLAT_SIZE && In[2] >= B44_FLAT_MARKER)
                {
                    UnpackFlat(In, Values);
                    In += B44_FLAT_SIZE;
                }
                else if (End - In >= B44_BLOCK_SIZE)
                {
                    UnpackBlock(In, Values);
                    In += B44_BLOCK_SIZE;
                }
                else
                {
                    return false;
                }

                for (int32 Index = 0; Channel.bLinear && Index < 16; ++Index)
                {
                    Values[Index] = ToLinear(Values[Index]);
                }

                const uint64 RowSize = uint64(Math::Min(4, Width - X)) * sizeof(uint16);
                for (int32 Row = 0; Row < 4 && Y + Row < Height; ++Row)
                {
                    Memory::Memcpy(Plane + (uint64(Y + Row) * Width + X) * sizeof(uint16), &Values[Row * 4], RowSize);
                }
            }
        }
    }

    // Back into lines, each holding every channel sampled on it in turn
    uint64 Written = 0;
    for (int32 Y = Lines.FirstY; Y <= Lines.LastY; ++Y)
    {
        const uint8* Plane = Planar.Data();
        for (const FEXRChannel& Channel : *Lines.Channels)
        {
            const int32  Width   = CountSamples(Channel.XSampling, Lines.MinX, Lines.MaxX);
            const int32  Height  = CountSamples(Channel.YSampling, Lines.FirstY, Lines.LastY);
            const uint64 RowSize = uint64(Width) * GetPixelSize(Channel.Type);
            if (PositiveModulo(Y, Channel.YSampling) == 0)
            {
                if (Written + RowSize > OutputSize)
                {
                    return false;
                }

                Memory::Memcpy(Output + Written, Plane + uint64((Y - Lines.FirstY) / Channel.YSampling) * RowSize, RowSize);
                Written += RowSize;
            }

            Plane += uint64(Height) * RowSize;
        }
    }

    return Written == OutputSize;
}
