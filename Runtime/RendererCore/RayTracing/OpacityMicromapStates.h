#pragma once
#include "Core/CoreTypes.h"

// What the micromap bakes share with OpacityMicromapBake.hlsli
struct OpacityMicromapStates
{
    /** OPACITY_STATE_*, the values the 4-state format gives them */
    static constexpr uint8 Transparent        = 0;
    static constexpr uint8 Opaque             = 1;
    static constexpr uint8 UnknownTransparent = 2;
    static constexpr uint8 UnknownOpaque      = 3;

    /** The bakes' packing: 2-bit states, 16 to a word, and each triangle's level above the bits of the states it holds */
    static constexpr uint32 MicroTrianglesPerWord = 16;
    static constexpr uint32 LevelShift            = 8;
    static constexpr uint32 LevelMask             = 0xF;
};
