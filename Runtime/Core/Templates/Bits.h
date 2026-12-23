#pragma once
#include "Core/Templates/TypeTraits.h"

struct Bits
{
    template<typename IndexType, typename MaskType>
    static constexpr IndexType LeastSignificant(MaskType Mask) noexcept
    {
        IndexType Result = 0;
        while (Mask)
        {
            if ((Mask & 1) == 1)
            {
                break;
            }

            ++Result;
            Mask >>= 1;
        }

        return Result;
    }

    template<typename IndexType, typename MaskType>
    static constexpr IndexType MostSignificant(MaskType Mask) noexcept
    {
        IndexType Result = 0;
        while (Mask >>= 1)
        {
            ++(Result);
        }

        return Result;
    }

    template<typename T>
    static constexpr typename TEnableIf<TIsUnsigned<T>::Value, T>::Type ReverseBits(T Bits) noexcept
    {
        constexpr T NumBits = sizeof(T) * 8;

        T BitCount = NumBits - 1;
        T NewBits  = Bits;
        Bits >>= 1;

        while (Bits)
        {
            NewBits <<= 1;
            NewBits |= Bits & 1;
            Bits >>= 1;
            BitCount--;
        }

        NewBits <<= BitCount;
        return NewBits;
    }

    // TODO: Check if intrinsics are viable
    template<typename T>
    static constexpr T CountAssignedBits(T Element)
    {
        // Each step clears the lowest set bit
        T NumBits = 0;
        while (Element)
        {
            Element = static_cast<T>(Element & (Element - 1));
            NumBits++;
        }

        return NumBits;
    }

    /** @return Returns the lowest NumBits of Value, 1 to 32, as a two's complement number */
    static constexpr int32 SignExtend(uint32 Value, uint32 NumBits)
    {
        return static_cast<int32>(Value << (32 - NumBits)) >> (32 - NumBits);
    }
};
