#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

// One component of a decoded JPEG 2000 image, its samples as integers after every inverse transform
struct FHTJ2KComponent
{
    int32 Width    = 0;
    int32 Height   = 0;
    int32 BitDepth = 0;
    bool  bSigned  = false;

    /** @brief Row by row */
    TArray<int64> Samples;
};

struct SOURCEFORMATS_API HTJ2K
{
    /**
     * @brief Decode a JPEG 2000 codestream whose code blocks are HT (ITU-T T.814) into its components: one quality layer, any number of tiles,
     * any progression order and precinct partition, the reversible 5/3 wavelet, the reversible colour transform, and no nonlinearity or the
     * binary complement one. What it doesn't read is refused with what it is named in OutError
     */
    static bool Decode(const uint8* Data, uint64 Size, TArray<FHTJ2KComponent>& OutComponents, FString& OutError);
};
