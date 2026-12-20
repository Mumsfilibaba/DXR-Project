#pragma once
#include "Core/CoreDefines.h"
#include "Core/CoreTypes.h"

struct CORE_API CRC32
{
    /** @brief The CRC-32 of Source, or of Source following data whose CRC-32 is Previous, so a long stream can be summed a block at a time */
    static uint32 Generate(const void* Source, uint64 SourceSize, uint32 Previous = 0);

    /** @brief The CRC-32 of Source summed in blocks on the task graph's workers and combined, when it's large and the graph is running */
    static uint32 GenerateParallel(const void* Source, uint64 SourceSize);

    /** @brief The CRC-32 of two blocks one after the other, from each block's and the second's size, as zlib's crc32_combine works it out */
    static uint32 Combine(uint32 First, uint32 Second, uint64 SecondSize);
};
