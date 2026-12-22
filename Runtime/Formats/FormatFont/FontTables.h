#pragma once
#include "Core/Core.h"

NODISCARD constexpr uint32 MakeFontTag(char A, char B, char C, char D)
{
    return (uint32(uint8(A)) << 24) | (uint32(uint8(B)) << 16) | (uint32(uint8(C)) << 8) | uint32(uint8(D));
}

// A part of a font's bytes, big-endian as all of its numbers are. A read past its end gives 0, so a table cut short reads as if zeros followed it
class FFontSpan
{
public:
    FORCEINLINE FFontSpan() = default;

    FORCEINLINE FFontSpan(const uint8* InData, uint64 InSize)
        : Data(InData)
        , Size(InSize)
    {
    }

    NODISCARD FORCEINLINE const uint8* GetData() const { return Data; }
    NODISCARD FORCEINLINE uint64       GetSize() const { return Size; }

    NODISCARD FORCEINLINE uint8 GetUInt8(uint64 Offset) const
    {
        return Offset < Size ? Data[Offset] : uint8(0);
    }

    NODISCARD FORCEINLINE uint16 GetUInt16(uint64 Offset) const
    {
        return static_cast<uint16>((uint32(GetUInt8(Offset)) << 8) | uint32(GetUInt8(Offset + 1)));
    }

    NODISCARD FORCEINLINE uint32 GetUInt24(uint64 Offset) const
    {
        return (uint32(GetUInt16(Offset)) << 8) | uint32(GetUInt8(Offset + 2));
    }

    NODISCARD FORCEINLINE uint32 GetUInt32(uint64 Offset) const
    {
        return (uint32(GetUInt16(Offset)) << 16) | uint32(GetUInt16(Offset + 2));
    }

    NODISCARD FORCEINLINE int16 GetInt16(uint64 Offset) const
    {
        return static_cast<int16>(GetUInt16(Offset));
    }

    NODISCARD FORCEINLINE int32 GetInt32(uint64 Offset) const
    {
        return static_cast<int32>(GetUInt32(Offset));
    }

    /** @return Returns what's from an offset on, up to a number of bytes, less where the span ends first */
    NODISCARD FORCEINLINE FFontSpan GetPart(uint64 Offset, uint64 PartSize = ~0ull) const
    {
        const uint64 Start = Offset < Size ? Offset : Size;
        const uint64 Rest  = Size - Start;
        return FFontSpan(Data + Start, PartSize < Rest ? PartSize : Rest);
    }

private:
    const uint8* Data = nullptr;
    uint64       Size = 0;
};
