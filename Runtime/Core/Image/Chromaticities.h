#pragma once
#include "Core/Math/Matrix3.h"

// A CIE xy chromaticity
struct FChromaticity
{
    float X = 0.0f;
    float Y = 0.0f;
};

// The chromaticities of an image's primaries and of the white R, G and B equal to each other make, Rec. 709's unless they're given
struct FChromaticities
{
    FChromaticity Red   = { 0.6400f, 0.3300f };
    FChromaticity Green = { 0.3000f, 0.6000f };
    FChromaticity Blue  = { 0.1500f, 0.0600f };
    FChromaticity White = { 0.3127f, 0.3290f };
};

struct CORE_API Chromaticities
{
    /** @return Returns the matrix that turns colours in these primaries, as row vectors, into CIE XYZ with Y 1 for their white */
    NODISCARD static FMatrix3 GetRGBToXYZ(const FChromaticities& Primaries);

    /**
     * @return Returns true when every element is a number, as those of a conversion are unless its primaries lie on one line or its white has
     * no luminance
     */
    NODISCARD static bool IsFinite(const FMatrix3& Matrix);
};
