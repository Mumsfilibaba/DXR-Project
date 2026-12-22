#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"
#include "Core/Math/Vector3.h"

struct FRadianceImage
{
    int32 Width  = 0;
    int32 Height = 0;

    /** @brief The texels hold CIE XYZ rather than RGB, as FORMAT=32-bit_rle_xyze says */
    bool bXYZ = false;

    /** @brief PRIMARIES: red, green, blue and white as x and y, eight numbers; empty when the header names none, or none that make a triangle, such as the all-zero line Photoshop and Blender write */
    TArray<float> Primaries;

    /** @brief EXPOSURE, every line's multiplied together: how much the texels were scaled after they were computed */
    float Exposure = 1.0f;

    /** @brief COLORCORR, every line's multiplied together: how much each channel was scaled after the texels were computed */
    FVector3 ColorCorrection = FVector3(1.0f, 1.0f, 1.0f);

    /** @brief PIXASPECT, every line's multiplied together: a pixel's height over its width */
    float PixelAspect = 1.0f;

    /** @brief Each texel's four bytes, three mantissas and the exponent they share, row by row from the top and left to right whatever order the file stores them in */
    TArray64<uint32> Texels;
};

struct FORMATRADIANCE_API Radiance
{
    /** @return Returns true when the bytes start with a Radiance header's #? line */
    NODISCARD static bool IsRadiance(const uint8* Data, uint64 Size);

    /**
     * @brief Read a Radiance picture (.hdr, .pic): its header, then its scanlines run-length encoded either way or flat, in any of the eight
     * orders the resolution line can give. What it doesn't read is refused with the reason in OutError
     * @param bDecode Decode the texels; without it only the header and size are read
     */
    static bool Read(const uint8* Data, uint64 Size, bool bDecode, FRadianceImage& OutImage, FString& OutError);

    /**
     * @brief Convert a row of texels to Width RGBA floats: each mantissa times two to its exponent less 136, as Radiance's colr_color does
     * without its half-step rounding (stb_image's and OpenImageIO's reading), alpha 1. XYZ turns into RGB in Radiance's own primaries, and
     * RGB in other PRIMARIES than those or Rec. 709's into Rec. 709's; EXPOSURE and COLORCORR are kept, as every reader keeps them
     */
    static void GetRowColors(const FRadianceImage& Image, int32 Row, float* OutColors);
};
