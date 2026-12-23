#pragma once
#include "Core/Math/Math.h"

// sRGB's transfer curve, worked out in the precision of the value given, which is neither clamped nor checked to be positive
struct SRGB
{
    /** @return Returns the linear light an encoded value stands for */
    template<typename T>
    NODISCARD static FORCEINLINE T Decode(T Encoded) requires(TIsFloatingPoint<T>::Value)
    {
        return Encoded <= static_cast<T>(0.04045) ? Encoded / static_cast<T>(12.92) : Math::Pow((Encoded + static_cast<T>(0.055)) / static_cast<T>(1.055), static_cast<T>(2.4));
    }

    /** @return Returns linear light as sRGB encodes it */
    template<typename T>
    NODISCARD static FORCEINLINE T Encode(T Linear) requires(TIsFloatingPoint<T>::Value)
    {
        return Linear <= static_cast<T>(0.0031308) ? Linear * static_cast<T>(12.92) : static_cast<T>(1.055) * Math::Pow(Linear, static_cast<T>(1.0) / static_cast<T>(2.4)) - static_cast<T>(0.055);
    }
};
