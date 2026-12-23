#include "Core/Memory/Memory.h"
#include "Core/Misc/CRC.h"
#include "Core/Tasks/ParallelFor.h"

static constexpr uint32 POLYNOMIAL = 0xEDB88320;

// A source smaller than this is summed on the calling thread, and a larger one in blocks of PARALLEL_BLOCK_SIZE
static constexpr uint64 MIN_PARALLEL_SIZE   = uint64(16) << 20;
static constexpr uint64 PARALLEL_BLOCK_SIZE = uint64(4) << 20;

// Polynomials modulo CRC-32's, bit-reflected as its sums are: A times B
static constexpr uint32 MultiplyModulo(uint32 A, uint32 B)
{
    uint32 Mask    = 1u << 31;
    uint32 Product = 0;
    for (;;)
    {
        if (A & Mask)
        {
            Product ^= B;
            if ((A & (Mask - 1)) == 0)
            {
                break;
            }
        }

        Mask >>= 1;
        B = (B & 1) ? (B >> 1) ^ POLYNOMIAL : B >> 1;
    }

    return Product;
}

// x to the power of 2^N modulo the polynomial, for every N a shift can need
struct FCRC32PowerTable
{
    constexpr FCRC32PowerTable()
    {
        uint32 Power = 1u << 30;
        Powers[0] = Power;
        for (int32 Index = 1; Index < 32; ++Index)
        {
            Power         = MultiplyModulo(Power, Power);
            Powers[Index] = Power;
        }
    }

    uint32 Powers[32] = {};
};

struct FCRC32Table
{
    constexpr FCRC32Table()
    {
        for (uint32 Index = 0; Index < 256; Index++)
        {
            uint32 CRC = Index;
            for (uint32 Bit = 0; Bit < 8; Bit++)
            {
                CRC = (CRC >> 1) ^ ((CRC & 1) * POLYNOMIAL);
            }
            
            Table[0][Index] = CRC;
        }
        
        // Each further table carries a byte one more byte along, so eight bytes are summed with one lookup each
        for (int32 Index = 0; Index < 256; Index++)
        {
            for (int32 Slice = 1; Slice < 8; Slice++)
            {
                Table[Slice][Index] = (Table[Slice - 1][Index] >> 8) ^ Table[0][Table[Slice - 1][Index] & 0xFF];
            }
        }
    }
    
    uint32 Table[8][256];
};

uint32 CRC32::Generate(const void* Source, uint64 SourceSize, uint32 Previous)
{
    static constexpr FCRC32Table CRCTable;
    
    uint32 Result = ~Previous;

    // Eight bytes at a time, read as two little-endian words
    const uint8* Data = reinterpret_cast<const uint8*>(Source);
    for (; SourceSize >= 8; SourceSize -= 8, Data += 8)
    {
        uint32 Low  = 0;
        uint32 High = 0;
        Memory::Memcpy(&Low, Data, sizeof(Low));
        Memory::Memcpy(&High, Data + 4, sizeof(High));
        Low   ^= Result;
        Result = CRCTable.Table[7][Low & 0xFF] ^ CRCTable.Table[6][(Low >> 8) & 0xFF] ^ CRCTable.Table[5][(Low >> 16) & 0xFF] ^ CRCTable.Table[4][Low >> 24] ^
                 CRCTable.Table[3][High & 0xFF] ^ CRCTable.Table[2][(High >> 8) & 0xFF] ^ CRCTable.Table[1][(High >> 16) & 0xFF] ^ CRCTable.Table[0][High >> 24];
    }

    for (; SourceSize > 0; SourceSize--) 
    {
        Result = (Result >> 8) ^ CRCTable.Table[0][(Result & 0xFF) ^ *Data++];
    }

    return ~Result;
}

uint32 CRC32::GenerateParallel(const void* Source, uint64 SourceSize)
{
    if (SourceSize < MIN_PARALLEL_SIZE || !FTaskGraph::IsInitialized())
    {
        return Generate(Source, SourceSize);
    }

    const uint8*  Data      = reinterpret_cast<const uint8*>(Source);
    const int32   NumBlocks = static_cast<int32>((SourceSize + PARALLEL_BLOCK_SIZE - 1) / PARALLEL_BLOCK_SIZE);
    TArray<uint32> Blocks;
    Blocks.ResizeUninitialized(NumBlocks);
    Tasks::ParallelFor(NumBlocks, [&Blocks, Data, SourceSize](int32 Index)
    {
        const uint64 Offset = uint64(Index) * PARALLEL_BLOCK_SIZE;
        Blocks[Index] = Generate(Data + Offset, Math::Min(PARALLEL_BLOCK_SIZE, SourceSize - Offset));
    });

    uint32 Result = Blocks[0];
    for (int32 Index = 1; Index < NumBlocks; ++Index)
    {
        const uint64 Offset = uint64(Index) * PARALLEL_BLOCK_SIZE;
        Result = Combine(Result, Blocks[Index], Math::Min(PARALLEL_BLOCK_SIZE, SourceSize - Offset));
    }

    return Result;
}

uint32 CRC32::Combine(uint32 First, uint32 Second, uint64 SecondSize)
{
    static constexpr FCRC32PowerTable PowerTable;

    // First shifted past the second block's bits: x^(8 * SecondSize) taken a power of two at a time
    uint32 Shift = 1u << 31;
    for (int32 Bit = 3; SecondSize != 0; SecondSize >>= 1, ++Bit)
    {
        if (SecondSize & 1)
        {
            Shift = MultiplyModulo(PowerTable.Powers[Bit & 31], Shift);
        }
    }

    return MultiplyModulo(Shift, First) ^ Second;
}
