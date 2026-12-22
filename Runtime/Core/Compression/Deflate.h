#pragma once
#include "Core/Containers/Array.h"

struct CORE_API Deflate
{
    /**
     * @brief Compress bytes into a zlib stream (RFC 1950) appended to Output: one DEFLATE block (RFC 1951) of matches from the last 32 KiB and
     * the fixed codes, quick to make rather than the smallest
     */
    static void CompressZlib(const uint8* Input, uint64 InputSize, TArray64<uint8>& Output);
};
