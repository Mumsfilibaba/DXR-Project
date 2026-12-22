#pragma once
#include "Core/Core.h"
#include "Core/Containers/String.h"

struct SOURCEFORMATS_API Zstd
{
    /**
     * @brief Decode Zstandard frames (RFC 8878), one after another and without what's in skippable ones, into Output. A frame's content size
     * and checksum are checked where it has them, and one that needs a dictionary is refused
     * @param OutWritten Receives how many bytes the frames held
     */
    static bool Decompress(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputCapacity, uint64& OutWritten, FString& OutError);
};
