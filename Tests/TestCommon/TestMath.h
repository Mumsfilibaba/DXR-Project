#pragma once
#include <Core/CoreTypes.h>
#include <Core/Templates/Utility/BitCast.h>

#include <cmath>
#include <limits>

// Comparisons of measured numbers that one that isn't a number, or an infinity, never passes. They look at the bits, so that holds in a program
// built with fast floating point too, where the compiler may take it that there are none and a NaN passes most comparisons
struct TestMath
{
    /** @return Returns false for a NaN or an infinity */
    static FORCEINLINE bool IsFinite(double Value)
    {
        return (BitCast<uint64>(Value) & 0x7FF0000000000000ull) != 0x7FF0000000000000ull;
    }

    /** @return Returns how far apart two numbers are, infinity when either isn't finite, so the largest of several differences keeps it */
    static FORCEINLINE double GetDifference(double Value, double Expected)
    {
        return IsFinite(Value) && IsFinite(Expected) ? std::fabs(Value - Expected) : std::numeric_limits<double>::infinity();
    }

    /** @return Returns whether two numbers are finite and at most Tolerance apart */
    static FORCEINLINE bool IsNear(double Value, double Expected, double Tolerance)
    {
        return IsFinite(Value) && IsFinite(Expected) && std::fabs(Value - Expected) <= Tolerance;
    }

    /** @return Returns whether two numbers are finite and at most Tolerance times the expected one's size, or times 1 for a smaller one, apart */
    static FORCEINLINE bool IsNearRelative(double Value, double Expected, double Tolerance)
    {
        return IsNear(Value, Expected, Tolerance * std::fmax(1.0, std::fabs(Expected)));
    }
};
