#pragma once
#include "Core/Memory/Memory.h"

#include <bit>

// Integers and floating-point numbers read from bytes at any alignment, stored with the least or the most significant byte first
struct ByteOrder
{
    static_assert(std::endian::native == std::endian::little, "Every platform's own byte order is taken to be little-endian");

    template<typename T>
    NODISCARD static FORCEINLINE T ReadLittleEndian(const uint8* Bytes)
    {
        T Value;
        Memory::Memcpy(&Value, Bytes, sizeof(Value));
        return Value;
    }

    template<typename T>
    NODISCARD static FORCEINLINE T ReadBigEndian(const uint8* Bytes)
    {
        static_assert(sizeof(T) <= sizeof(uint64), "The value is put together in 64 bits");

        // Shifted together, as MSVC 19.52 loses the sign of a negative value whose bytes are copied in reverse
        uint64 Value = 0;
        for (uint64 Index = 0; Index < sizeof(T); ++Index)
        {
            Value = (Value << 8) | Bytes[Index];
        }

        return ReadLittleEndian<T>(reinterpret_cast<const uint8*>(&Value));
    }
};
