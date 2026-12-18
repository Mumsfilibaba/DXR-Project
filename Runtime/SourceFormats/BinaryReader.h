#pragma once
#include "Core/Containers/String.h"

// Reads a span of bytes front to back. A read past the end, or a Fail from the format's own checks, sets an error that sticks: every read after
// it returns zero or empty, so a reader can read a whole structure and check HasError once
class SOURCEFORMATS_API FBinaryReader
{
public:
    FBinaryReader();
    FBinaryReader(const uint8* InData, uint64 InSize);
    ~FBinaryReader() = default;

    /** @brief Read Count bytes as text, stopping at the first zero byte if there is one */
    FString ReadString(uint64 Count);

    /** @brief Read text up to and past a zero byte, which must come within MaxCount bytes */
    FString ReadNullTerminatedString(uint64 MaxCount = ~0ull);

    /** @brief Read a little-endian 32-bit length and then that many bytes of text */
    FString ReadLengthPrefixedString();

    /** @brief Copy Count bytes to Destination, which is zeroed instead when they aren't all there */
    bool ReadBytes(void* Destination, uint64 Count);

    /** @return Returns the next Count bytes in place, or nullptr when they aren't all there */
    const uint8* ReadView(uint64 Count);

    /** @return Returns a reader of the next Count bytes, which this one moves past, or an empty one with an error when they aren't all there */
    FBinaryReader ReadSubReader(uint64 Count);

    bool Skip(uint64 Count);
    bool Seek(uint64 Offset);

    uint8  ReadUInt8();
    uint16 ReadUInt16();
    uint32 ReadUInt32();
    uint64 ReadUInt64();
    uint16 ReadUInt16BE();
    uint32 ReadUInt32BE();
    uint64 ReadUInt64BE();

    float  ReadFloat();
    double ReadDouble();
    float  ReadFloatBE();
    double ReadDoubleBE();

    FORCEINLINE int8   ReadInt8()    { return static_cast<int8>(ReadUInt8()); }
    FORCEINLINE int16  ReadInt16()   { return static_cast<int16>(ReadUInt16()); }
    FORCEINLINE int32  ReadInt32()   { return static_cast<int32>(ReadUInt32()); }
    FORCEINLINE int64  ReadInt64()   { return static_cast<int64>(ReadUInt64()); }
    FORCEINLINE int16  ReadInt16BE() { return static_cast<int16>(ReadUInt16BE()); }
    FORCEINLINE int32  ReadInt32BE() { return static_cast<int32>(ReadUInt32BE()); }
    FORCEINLINE int64  ReadInt64BE() { return static_cast<int64>(ReadUInt64BE()); }

    /** @brief Mark the data as not valid, from a check the format makes, so every read after it fails too */
    FORCEINLINE void Fail() { bError = true; }

    FORCEINLINE bool HasError() const { return bError; }

    FORCEINLINE const uint8* GetData() const { return Data; }
    FORCEINLINE uint64 GetSize() const { return Size; }
    FORCEINLINE uint64 Tell() const { return Position; }
    FORCEINLINE uint64 GetRemaining() const { return bError ? 0 : Size - Position; }
    FORCEINLINE bool IsAtEnd() const { return bError || Position == Size; }

private:
    // True when the next Count bytes are there, setting the error otherwise
    bool Require(uint64 Count);

    const uint8* Data;
    uint64       Size;
    uint64       Position;
    bool         bError;
};
