#include "Core/Compression/Inflate.h"
#include "Core/Compression/LZ4.h"
#include "Core/Compression/Zstd.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/ByteOrder.h"
#include "FormatOpenVDB/Blosc.h"

#include <limits>

// Blosc 1's chunk, following c-blosc 1.21's blosc.c (BSD-3-Clause, Copyright Francesc Alted and the Blosc Development Team, see
// LICENSE-Blosc.md): a 16-byte header of the format version (2), the codec's format version, flags, the type size, and the decoded, block
// and chunk sizes; then, unless the chunk is a plain copy, each block's start. A block holds a stream per byte of the type, each a 32-bit
// size and that many bytes, stored as they are when the size is the stream's whole length
static constexpr uint64 BLOSC_HEADER_SIZE      = 16;
static constexpr uint8  BLOSC_FORMAT_VERSION   = 2;
static constexpr uint8  BLOSC_SHUFFLE          = 0x1;
static constexpr uint8  BLOSC_COPIED           = 0x2;
static constexpr uint8  BLOSC_BIT_SHUFFLE      = 0x4;
static constexpr uint8  BLOSC_RESERVED         = 0x8;
static constexpr uint8  BLOSC_DONT_SPLIT       = 0x10;
static constexpr int32  BLOSC_MAX_SPLITS       = 16;
static constexpr int32  BLOSC_MIN_SPLIT_BUFFER = 128;

enum class EBloscCodec : uint8
{
    BloscLZ = 0,
    LZ4     = 1,
    Snappy  = 2,
    Zlib    = 3,
    Zstd    = 4,
};

// Byte unshuffle: the shuffled block holds every element's first byte, then every second byte and so on; bytes past whole elements are copied
static void UnshuffleBytes(int32 TypeSize, int32 BlockSize, const uint8* Source, uint8* Destination)
{
    const int32 NumElements = BlockSize / TypeSize;
    for (int32 Element = 0; Element < NumElements; ++Element)
    {
        for (int32 Byte = 0; Byte < TypeSize; ++Byte)
        {
            Destination[Element * TypeSize + Byte] = Source[Byte * NumElements + Element];
        }
    }

    const int32 Leftover = BlockSize % TypeSize;
    Memory::Memcpy(Destination + (BlockSize - Leftover), Source + (BlockSize - Leftover), static_cast<uint64>(Leftover));
}

// Bit unshuffle, following bitshuffle's scalar bshuf_untrans_bit_elem (MIT, Copyright Kiyoshi Masui, see LICENSE-bitshuffle.md): the block
// holds a row per bit of the type, each a bit per element; it's transposed back by bytes, then by bits within each eight elements. A block
// whose elements aren't a multiple of 8 isn't shuffled, and bytes past whole elements are copied
static void UnshuffleBits(int32 TypeSize, int32 BlockSize, const uint8* Source, uint8* Destination, uint8* Scratch)
{
    const int32 NumElements = BlockSize / TypeSize;
    if (NumElements % 8 != 0)
    {
        Memory::Memcpy(Destination, Source, static_cast<uint64>(BlockSize));
        return;
    }

    const int32 RowBytes = NumElements / 8;
    for (int32 Byte = 0; Byte < TypeSize; ++Byte)
    {
        for (int32 Row = 0; Row < RowBytes; ++Row)
        {
            for (int32 Bit = 0; Bit < 8; ++Bit)
            {
                Scratch[Row * 8 * TypeSize + Byte * 8 + Bit] = Source[(Byte * 8 + Bit) * RowBytes + Row];
            }
        }
    }

    const int32 Size = NumElements * TypeSize;
    for (int32 Group = 0; Group < 8 * TypeSize; Group += 8)
    {
        for (int32 Start = 0; Start + 8 * TypeSize - 1 < Size; Start += 8 * TypeSize)
        {
            uint64 Bits = 0;
            Memory::Memcpy(&Bits, Scratch + Start + Group, sizeof(Bits));
            uint64 Swap = (Bits ^ (Bits >> 7)) & 0x00AA00AA00AA00AAull;
            Bits = Bits ^ Swap ^ (Swap << 7);
            Swap = (Bits ^ (Bits >> 14)) & 0x0000CCCC0000CCCCull;
            Bits = Bits ^ Swap ^ (Swap << 14);
            Swap = (Bits ^ (Bits >> 28)) & 0x00000000F0F0F0F0ull;
            Bits = Bits ^ Swap ^ (Swap << 28);
            for (int32 Element = 0; Element < 8; ++Element)
            {
                Destination[Start + Group / 8 + Element * TypeSize] = static_cast<uint8>(Bits);
                Bits >>= 8;
            }
        }
    }

    const int32 Leftover = BlockSize - Size;
    Memory::Memcpy(Destination + Size, Source + Size, static_cast<uint64>(Leftover));
}

bool Blosc::GetDecompressedSize(const uint8* Input, uint64 InputSize, uint64& OutSize)
{
    if (InputSize < BLOSC_HEADER_SIZE)
    {
        return false;
    }

    OutSize = ByteOrder::ReadLittleEndian<uint32>(Input + 4);
    return true;
}

bool Blosc::Decompress(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize, FString& OutError)
{
    if (InputSize < BLOSC_HEADER_SIZE)
    {
        OutError = FString(TEXT("a Blosc chunk is too short for its header"));
        return false;
    }

    const uint8  Version    = Input[0];
    const uint8  Flags      = Input[2];
    const int32  TypeSize   = Input[3];
    const uint32 NumBytes   = ByteOrder::ReadLittleEndian<uint32>(Input + 4);
    const uint32 BlockSize  = ByteOrder::ReadLittleEndian<uint32>(Input + 8);
    const uint32 ChunkSize  = ByteOrder::ReadLittleEndian<uint32>(Input + 12);
    if (NumBytes != OutputSize || ChunkSize > InputSize || ChunkSize < BLOSC_HEADER_SIZE)
    {
        OutError = FString::Printf(TEXT("a Blosc chunk of %u bytes in %u holds other than the %llu bytes expected, or is of another size than its %llu"), NumBytes, ChunkSize, OutputSize, InputSize);
        return false;
    }

    if (NumBytes == 0)
    {
        return true;
    }

    if (Version != BLOSC_FORMAT_VERSION || (Flags & BLOSC_RESERVED) != 0 || BlockSize == 0 || BlockSize > static_cast<uint32>(std::numeric_limits<int32>::max()) || TypeSize == 0)
    {
        OutError = FString::Printf(TEXT("a Blosc chunk is of format version %u, flags 0x%02x, or a block or type size of 0, which c-blosc 1 doesn't write"), Version, Flags);
        return false;
    }

    const uint32 NumBlocks = NumBytes / BlockSize + (NumBytes % BlockSize != 0 ? 1 : 0);
    if ((Flags & BLOSC_COPIED) != 0)
    {
        if (static_cast<uint64>(NumBytes) + BLOSC_HEADER_SIZE != ChunkSize)
        {
            OutError = FString(TEXT("a copied Blosc chunk isn't its header and its bytes"));
            return false;
        }

        Memory::Memcpy(Output, Input + BLOSC_HEADER_SIZE, NumBytes);
        return true;
    }

    const EBloscCodec Codec = static_cast<EBloscCodec>(Flags >> 5);
    if (Codec != EBloscCodec::LZ4 && Codec != EBloscCodec::Zlib && Codec != EBloscCodec::Zstd)
    {
        OutError = FString::Printf(TEXT("a Blosc chunk is compressed with %s, which isn't read"), Codec == EBloscCodec::BloscLZ ? TEXT("BloscLZ") : Codec == EBloscCodec::Snappy ? TEXT("Snappy") : TEXT("an unknown codec"));
        return false;
    }

    // c-blosc makes a block no larger than its chunk's bytes, but for a copied chunk
    if (BlockSize > NumBytes)
    {
        OutError = FString::Printf(TEXT("a Blosc chunk of %u bytes has blocks of %u"), NumBytes, BlockSize);
        return false;
    }

    if (NumBlocks > (ChunkSize - BLOSC_HEADER_SIZE) / 4)
    {
        OutError = FString(TEXT("a Blosc chunk's block starts run past it"));
        return false;
    }

    TArray<uint8> Shuffled;
    TArray<uint8> Scratch;
    Shuffled.Resize(static_cast<int32>(BlockSize));
    Scratch.Resize(static_cast<int32>(BlockSize));
    for (uint32 Block = 0; Block < NumBlocks; ++Block)
    {
        const bool   bLeftover = Block == NumBlocks - 1 && NumBytes % BlockSize != 0;
        const int32  Size      = static_cast<int32>(bLeftover ? NumBytes % BlockSize : BlockSize);
        const bool   bShuffle  = (Flags & BLOSC_SHUFFLE) != 0 && TypeSize > 1;
        const bool   bBits     = (Flags & BLOSC_BIT_SHUFFLE) != 0 && Size >= TypeSize;
        const bool   bSplit    = (Flags & BLOSC_DONT_SPLIT) == 0 && TypeSize <= BLOSC_MAX_SPLITS && static_cast<int32>(BlockSize) / TypeSize >= BLOSC_MIN_SPLIT_BUFFER && !bLeftover;
        const int32  NumSplits = bSplit ? TypeSize : 1;
        const int32  SplitSize = Size / NumSplits;
        uint8* const Target    = bShuffle || bBits ? Shuffled.Data() : Output + static_cast<uint64>(Block) * BlockSize;
        uint64       Position  = ByteOrder::ReadLittleEndian<uint32>(Input + BLOSC_HEADER_SIZE + 4 * Block);
        for (int32 Split = 0; Split < NumSplits; ++Split)
        {
            if (Position + 4 > ChunkSize)
            {
                OutError = FString::Printf(TEXT("a Blosc chunk's block %u runs past it"), Block);
                return false;
            }

            const uint32 StreamSize = ByteOrder::ReadLittleEndian<uint32>(Input + Position);
            Position += 4;
            if (StreamSize > ChunkSize - Position)
            {
                OutError = FString::Printf(TEXT("a Blosc chunk's block %u runs past it"), Block);
                return false;
            }

            const uint8* Stream  = Input + Position;
            uint8* const Into    = Target + static_cast<uint64>(Split) * SplitSize;
            uint64       Written = 0;
            bool         bDecoded = true;
            FString      Reason;
            if (StreamSize == static_cast<uint32>(SplitSize))
            {
                Memory::Memcpy(Into, Stream, StreamSize);
                Written = StreamSize;
            }
            else if (Codec == EBloscCodec::LZ4)
            {
                bDecoded = LZ4::DecompressBlock(Stream, StreamSize, Into, static_cast<uint64>(SplitSize), Written);
            }
            else if (Codec == EBloscCodec::Zlib)
            {
                bDecoded = Inflate::DecompressZlib(Stream, StreamSize, Into, static_cast<uint64>(SplitSize), &Written);
            }
            else
            {
                bDecoded = Zstd::Decompress(Stream, StreamSize, Into, static_cast<uint64>(SplitSize), Written, Reason);
            }

            if (!bDecoded || Written != static_cast<uint64>(SplitSize))
            {
                OutError = FString::Printf(TEXT("a Blosc chunk's block %u doesn't decode to its %d bytes%s%s"), Block, SplitSize, Reason.IsEmpty() ? TEXT("") : TEXT(": "), *Reason);
                return false;
            }

            Position += StreamSize;
        }

        uint8* const Destination = Output + static_cast<uint64>(Block) * BlockSize;
        if (bShuffle)
        {
            UnshuffleBytes(TypeSize, Size, Shuffled.Data(), Destination);
        }
        else if (bBits)
        {
            UnshuffleBits(TypeSize, Size, Shuffled.Data(), Destination, Scratch.Data());
        }
    }

    return true;
}
