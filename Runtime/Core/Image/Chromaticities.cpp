#include "Core/Image/Chromaticities.h"
#include "Core/Memory/Memory.h"

// A float's exponent, all ones in an infinity or a NaN, which fast floating-point math takes no float for
static constexpr uint32 FLOAT_EXPONENT_MASK = 0x7F800000;

// Each step rounds as OpenEXR's do, so the order of its float operations is kept
DISABLE_FAST_FLOAT_MATH

// As the RGBtoXYZ of OpenEXR's ImfChromaticities works it out (BSD-3-Clause, Copyright Contributors to the OpenEXR Project, see
// LICENSE-OpenEXR.md), with Y 1 for white
FMatrix3 Chromaticities::GetRGBToXYZ(const FChromaticities& Primaries)
{
    const FChromaticity& Red   = Primaries.Red;
    const FChromaticity& Green = Primaries.Green;
    const FChromaticity& Blue  = Primaries.Blue;
    const FChromaticity& White = Primaries.White;

    const float X = White.X / White.Y;
    const float Y = 1.0f;
    const float Z = (1.0f - White.X - White.Y) / White.Y;

    const float Denominator = Red.X * (Blue.Y - Green.Y) + Blue.X * (Green.Y - Red.Y) + Green.X * (Red.Y - Blue.Y);
    const float RedScale    = (X * (Blue.Y - Green.Y) - Green.X * (Y * (Blue.Y - 1.0f) + Blue.Y * (X + Z)) + Blue.X * (Y * (Green.Y - 1.0f) + Green.Y * (X + Z))) / Denominator;
    const float GreenScale  = (X * (Red.Y - Blue.Y) + Red.X * (Y * (Blue.Y - 1.0f) + Blue.Y * (X + Z)) - Blue.X * (Y * (Red.Y - 1.0f) + Red.Y * (X + Z))) / Denominator;
    const float BlueScale   = (X * (Green.Y - Red.Y) - Red.X * (Y * (Green.Y - 1.0f) + Green.Y * (X + Z)) + Green.X * (Y * (Red.Y - 1.0f) + Red.Y * (X + Z))) / Denominator;

    return FMatrix3(
        RedScale * Red.X, RedScale * Red.Y, RedScale * (1.0f - Red.X - Red.Y),
        GreenScale * Green.X, GreenScale * Green.Y, GreenScale * (1.0f - Green.X - Green.Y),
        BlueScale * Blue.X, BlueScale * Blue.Y, BlueScale * (1.0f - Blue.X - Blue.Y));
}

ENABLE_FAST_FLOAT_MATH

bool Chromaticities::IsFinite(const FMatrix3& Matrix)
{
    for (int32 Row = 0; Row < 3; ++Row)
    {
        for (int32 Column = 0; Column < 3; ++Column)
        {
            uint32 Bits = 0;
            Memory::Memcpy(&Bits, &Matrix.M[Row][Column], sizeof(uint32));
            if ((Bits & FLOAT_EXPONENT_MASK) == FLOAT_EXPONENT_MASK)
            {
                return false;
            }
        }
    }

    return true;
}
