#include "Core/Compression/Zstd.h"
#include "Core/Containers/Array.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/BinaryReader.h"
#include "FormatOpenEXR/OpenEXRCodecs.h"

// ZSTD, ported from OpenEXRCore's internal_zstd, internal_zstd_delta and internal_zstd_shuffle (BSD-3-Clause, Copyright Contributors to the
// OpenEXR Project, see LICENSE-OpenEXR.md), but for the Zstandard frame, which Zstd decodes. A chunk starts with "zstd-exr" as a 64-bit
// number, a format, flags and the size of the Zstandard frame that follows. The frame holds the chunk's rows sorted into every 2-byte
// channel's and then every 4-byte channel's, line by line, each group as a 64-bit size and its bytes shuffled into planes, every value's
// first byte first. Format 2 with its delta flag stores each row's values as differences from the one before

static constexpr uint64 ZSTD_MAGIC       = 8248453963162350458ull;
static constexpr uint64 ZSTD_HEADER_SIZE = 24;
static constexpr uint32 ZSTD_SORTED      = 1;
static constexpr uint32 ZSTD_DELTA       = 2;
static constexpr uint32 ZSTD_DELTA_FLAG  = 1;

// The frame holds the chunk's bytes and at most two 64-bit group sizes
static constexpr uint64 ZSTD_GROUP_SIZES = 16;

static void Unshuffle(const uint8* Planes, uint64 Size, uint64 ElementSize, uint8* Output)
{
    const uint64 NumElements = Size / ElementSize;
    for (uint64 Element = 0; Element < NumElements; ++Element)
    {
        for (uint64 Byte = 0; Byte < ElementSize; ++Byte)
        {
            Output[Element * ElementSize + Byte] = Planes[Byte * NumElements + Element];
        }
    }
}

// Each value after the first is stored as its difference from the one before, wrapping
template<typename ValueType>
static void UndoDelta(uint8* Row, uint64 NumValues)
{
    ValueType Previous = 0;
    for (uint64 Index = 0; Index < NumValues; ++Index)
    {
        ValueType Value;
        Memory::Memcpy(&Value, Row + Index * sizeof(ValueType), sizeof(ValueType));
        Previous = static_cast<ValueType>(Previous + Value);
        Memory::Memcpy(Row + Index * sizeof(ValueType), &Previous, sizeof(ValueType));
    }
}

bool EXRCodecs::DecompressZSTD(const FEXRChunkLines& Lines, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize)
{
    FBinaryReader Header(Packed, PackedSize);
    const uint64 Magic     = Header.ReadUInt64();
    const uint32 Format    = Header.ReadUInt32();
    const uint32 Flags     = Header.ReadUInt32();
    const uint64 FrameSize = Header.ReadUInt64();
    if (Header.HasError() || Magic != ZSTD_MAGIC || FrameSize != PackedSize - ZSTD_HEADER_SIZE ||
        !((Format == ZSTD_SORTED && Flags == 0) || (Format == ZSTD_DELTA && (Flags & ~ZSTD_DELTA_FLAG) == 0)))
    {
        return false;
    }

    const uint64 Capacity = OutputSize + ZSTD_GROUP_SIZES;

    TArray64<uint8> Groups;
    uint64          GroupsSize = 0;
    FString         Reason;
    if (!Groups.TryResizeUninitialized(static_cast<int64>(Capacity)) || !Zstd::Decompress(Packed + ZSTD_HEADER_SIZE, FrameSize, Groups.Data(), Capacity, GroupsSize, Reason))
    {
        return false;
    }

    // A line's row of a channel, as the chunk's lines hold them: every channel sampled on a line in turn, and deep samples the line's number of
    // them in every channel
    const auto GetRowSize = [&Lines](int32 Y, const FEXRChannel& Channel) -> uint64
    {
        if (!Lines.DeepLineSamples && PositiveModulo(Y, Channel.YSampling) != 0)
        {
            return 0;
        }

        const uint64 NumSamples = Lines.DeepLineSamples ? Lines.DeepLineSamples[Y - Lines.FirstY] : uint64(CountSamples(Channel.XSampling, Lines.MinX, Lines.MaxX));
        return NumSamples * GetPixelSize(Channel.Type);
    };

    uint64 NarrowSize = 0;
    uint64 TotalSize  = 0;
    for (int32 Y = Lines.FirstY; Y <= Lines.LastY; ++Y)
    {
        for (const FEXRChannel& Channel : *Lines.Channels)
        {
            const uint64 RowSize = GetRowSize(Y, Channel);
            NarrowSize += Channel.Type == EEXRPixelType::Half ? RowSize : 0;
            TotalSize  += RowSize;
        }
    }

    if (TotalSize != OutputSize)
    {
        return false;
    }

    // Two groups when the chunk has both sizes of value, otherwise one
    const uint64 WideSize        = TotalSize - NarrowSize;
    const bool   bBoth           = NarrowSize > 0 && WideSize > 0;
    const uint64 GroupSizes[2]   = { bBoth ? NarrowSize : TotalSize, WideSize };
    const uint64 ElementSizes[2] = { NarrowSize > 0 ? 2u : 4u, 4u };

    TArray64<uint8> Sorted;
    if (!Sorted.TryResizeUninitialized(static_cast<int64>(OutputSize)))
    {
        return false;
    }

    FBinaryReader Reader(Groups.Data(), GroupsSize);
    uint64        Offset = 0;
    for (int32 Group = 0; Group < (bBoth ? 2 : 1); ++Group)
    {
        const uint64 Size   = Reader.ReadUInt64();
        const uint8* Planes = Reader.ReadView(Size);
        if (!Planes || Size != GroupSizes[Group])
        {
            return false;
        }

        Unshuffle(Planes, Size, ElementSizes[Group], Sorted.Data() + Offset);
        Offset += Size;
    }

    if (Reader.GetRemaining() != 0)
    {
        return false;
    }

    // Sorted, the 2-byte channels' rows come first, line by line, then the 4-byte channels' the same way
    const bool bDelta  = Format == ZSTD_DELTA && (Flags & ZSTD_DELTA_FLAG) != 0;
    uint64     Narrow  = 0;
    uint64     Wide    = NarrowSize;
    uint64     Written = 0;
    for (int32 Y = Lines.FirstY; Y <= Lines.LastY; ++Y)
    {
        for (const FEXRChannel& Channel : *Lines.Channels)
        {
            const uint64 RowSize = GetRowSize(Y, Channel);
            const bool   bNarrow = Channel.Type == EEXRPixelType::Half;
            uint64&      Cursor  = bNarrow ? Narrow : Wide;
            uint8*       Values  = Sorted.Data() + Cursor;
            if (bDelta && bNarrow)
            {
                UndoDelta<uint16>(Values, RowSize / sizeof(uint16));
            }
            else if (bDelta)
            {
                UndoDelta<uint32>(Values, RowSize / sizeof(uint32));
            }

            Memory::Memcpy(Output + Written, Values, RowSize);
            Written += RowSize;
            Cursor  += RowSize;
        }
    }

    return Written == OutputSize;
}
