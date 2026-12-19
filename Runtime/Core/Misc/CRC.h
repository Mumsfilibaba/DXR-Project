#pragma once
#include "Core/CoreDefines.h"
#include "Core/CoreTypes.h"

struct CORE_API CRC32
{
    /** @brief The CRC-32 of Source, or of Source following data whose CRC-32 is Previous, so a long stream can be summed a block at a time */
    static uint32 Generate(const void* Source, uint64 SourceSize, uint32 Previous = 0);
};
