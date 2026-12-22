#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

// One component of a decoded JPEG 2000 image, its samples as integers after every inverse transform
struct FHTJ2KComponent
{
    int32 Width     = 0;
    int32 Height    = 0;
    int32 XSampling = 1;
    int32 YSampling = 1;
    int32 BitDepth  = 0;
    bool  bSigned   = false;

    /** @brief Whether the component, by its own COC or the COD, uses the reversible 5/3 wavelet rather than the irreversible 9/7 */
    bool bReversible = true;

    /** @brief Row by row */
    TArray<int64> Samples;
};

struct FHTJ2KImage
{
    /** @brief The image area, from its offset to its extent */
    int32 Width  = 0;
    int32 Height = 0;

    /** @brief The main header's COD: whether its wavelet is the reversible one, and its decomposition levels */
    bool  bReversible = true;
    int32 NumLevels   = 0;

    TArray<FHTJ2KComponent> Components;
};

// What a codestream has to be, so one that lies about its size is refused before there's memory made for it
struct FHTJ2KLimits
{
    int32 NumComponents = 0;

    /** @brief The largest image area */
    int64 MaxWidth  = 0;
    int64 MaxHeight = 0;
};

struct FORMATOPENEXR_API HTJ2K
{
    /**
     * @brief Decode a JPEG 2000 codestream whose code blocks are HT (ITU-T T.814) into its image and components: one quality layer, any number of tiles,
     * any progression order and precinct partition, the reversible 5/3 and irreversible 9/7 wavelets with their colour transforms, and the
     * binary complement and lookup table nonlinearities. Irreversible samples are rounded to integers as OpenJPH on x86 rounds them. What it doesn't
     * read, and what isn't within Limits, is refused with what it is named in OutError
     */
    static bool Decode(const uint8* Data, uint64 Size, const FHTJ2KLimits& Limits, FHTJ2KImage& OutImage, FString& OutError);
};
