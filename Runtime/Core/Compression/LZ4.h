#pragma once
#include "Core/Core.h"

struct CORE_API LZ4
{
    /**
     * @brief Decode one LZ4 block (the block format, without a frame) into Output, checking every length and offset against both buffers
     * @param OutWritten Receives how many bytes the block held
     */
    static bool DecompressBlock(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputCapacity, uint64& OutWritten);
};
