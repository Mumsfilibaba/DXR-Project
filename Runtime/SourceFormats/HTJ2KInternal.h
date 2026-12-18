#pragma once
#include "Core/Core.h"

// Internal to the HTJ2K decoder: the HT block decoder, which HTJ2K.cpp calls for each code block

struct HTJ2KBlock
{
    /**
     * @brief Decode an HT code block's cleanup segment and, with more than one pass, its SigProp and MagRef segment after it, into Width x Height
     * values Stride apart: each the sign in bit 63 and the magnitude below, its most significant bit at 62 - MissingMSBs, with half a bin
     * added. The block buffer must hold CleanupLength + RefinementLength bytes
     */
    static bool Decode(const uint8* Block, uint32 MissingMSBs, uint32 NumPasses, uint32 CleanupLength, uint32 RefinementLength, uint32 Width, uint32 Height,
        uint32 Stride, bool bStripeCausal, uint64* Output);
};
