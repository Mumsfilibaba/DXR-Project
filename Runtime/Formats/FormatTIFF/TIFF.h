#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

struct FTIFFImage
{
    int32 Width  = 0;
    int32 Height = 0;

    /**
     * @brief The full-resolution pages the file has, of which one is read; reduced-resolution ones, thumbnails and previews, and transparency
     * masks of others aren't counted
     */
    int32 NumPages = 0;

    /** @brief The colour channels it holds: 1 grey, 2 grey and alpha, 3 RGB, 4 RGBA */
    int32 NumChannels = 0;

    /** @brief Samples deeper than 8 bits, decoded to Colors rather than Pixels */
    bool bDeep = false;

    /** @brief Floating-point samples, which can be outside [0, 1] */
    bool bHDR = false;

    /** @brief RGBA bytes, row by row from the top, for samples of 8 bits or fewer */
    TArray64<uint8> Pixels;

    /** @brief RGBA floats, row by row from the top, for deeper samples: integers over their range, floats as they are */
    TArray64<float> Colors;

    /** @brief What was converted in a way the file may not mean, such as CMYK without colour management; empty when nothing was */
    FString Warning;

    /** @brief The ICC profile its InterColorProfile tag holds, empty without one */
    TArray<uint8> ICCProfile;
};

struct FORMATTIFF_API TIFF
{
    /** @return Returns true when the bytes start with a TIFF header, little- or big-endian */
    NODISCARD static bool IsTIFF(const uint8* Data, uint64 Size);

    /**
     * @brief Read one of a TIFF's full-resolution pages into RGBA, oriented as its Orientation says. What it doesn't read is refused with the
     * feature named in OutError
     * @param bDecode Decode the pixels; without it only the size, channels and sample kind are read
     * @param PageIndex The full-resolution page to read, the first 0, passing over reduced-resolution ones and transparency masks
     */
    static bool Read(const uint8* Data, uint64 Size, bool bDecode, FTIFFImage& OutImage, FString& OutError, int32 PageIndex = 0);
};
