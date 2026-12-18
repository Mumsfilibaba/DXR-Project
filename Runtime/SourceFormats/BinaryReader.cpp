#include "Core/Containers/StringConversion.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "SourceFormats/BinaryReader.h"

// Values are assembled from their bytes, so the reads don't depend on the machine's own byte order
template<typename T>
static T AssembleLittle(const uint8* Bytes)
{
    T Value = 0;
    for (int32 Index = sizeof(T) - 1; Index >= 0; --Index)
    {
        Value = static_cast<T>((Value << 8) | Bytes[Index]);
    }

    return Value;
}

template<typename T>
static T AssembleBig(const uint8* Bytes)
{
    T Value = 0;
    for (int32 Index = 0; Index < int32(sizeof(T)); ++Index)
    {
        Value = static_cast<T>((Value << 8) | Bytes[Index]);
    }

    return Value;
}

FBinaryReader::FBinaryReader()
    : Data(nullptr)
    , Size(0)
    , Position(0)
    , bError(false)
{
}

FBinaryReader::FBinaryReader(const uint8* InData, uint64 InSize)
    : Data(InData)
    , Size(InData ? InSize : 0)
    , Position(0)
    , bError(false)
{
}

FString FBinaryReader::ReadString(uint64 Count)
{
    const uint8* Bytes = ReadView(Count);
    if (!Bytes)
    {
        return FString();
    }

    uint64 Length = 0;
    while (Length < Count && Bytes[Length] != 0)
    {
        ++Length;
    }

    return StringCast<CHAR_T>(reinterpret_cast<const ANSICHAR*>(Bytes), static_cast<int32>(Length)).ToString();
}

FString FBinaryReader::ReadNullTerminatedString(uint64 MaxCount)
{
    if (bError)
    {
        return FString();
    }

    const uint64 Limit = Math::Min(MaxCount, Size - Position);
    for (uint64 Length = 0; Length < Limit; ++Length)
    {
        if (Data[Position + Length] == 0)
        {
            const FString Result = StringCast<CHAR_T>(reinterpret_cast<const ANSICHAR*>(Data + Position), static_cast<int32>(Length)).ToString();
            Position += Length + 1;
            return Result;
        }
    }

    bError = true;
    return FString();
}

FString FBinaryReader::ReadLengthPrefixedString()
{
    const uint32 Length = ReadUInt32();
    return ReadString(Length);
}

bool FBinaryReader::ReadBytes(void* Destination, uint64 Count)
{
    const uint8* Bytes = ReadView(Count);
    if (!Bytes)
    {
        Memory::Memzero(Destination, Count);
        return false;
    }

    Memory::Memcpy(Destination, Bytes, Count);
    return true;
}

const uint8* FBinaryReader::ReadView(uint64 Count)
{
    if (!Require(Count))
    {
        return nullptr;
    }

    const uint8* Bytes = Data + Position;
    Position += Count;
    return Bytes;
}

FBinaryReader FBinaryReader::ReadSubReader(uint64 Count)
{
    const uint8* Bytes = ReadView(Count);
    if (!Bytes)
    {
        FBinaryReader Failed;
        Failed.Fail();
        return Failed;
    }

    return FBinaryReader(Bytes, Count);
}

bool FBinaryReader::Skip(uint64 Count)
{
    return ReadView(Count) != nullptr;
}

bool FBinaryReader::Seek(uint64 Offset)
{
    if (bError || Offset > Size)
    {
        bError = true;
        return false;
    }

    Position = Offset;
    return true;
}

uint8 FBinaryReader::ReadUInt8()
{
    const uint8* Bytes = ReadView(1);
    return Bytes ? Bytes[0] : 0;
}

uint16 FBinaryReader::ReadUInt16()
{
    const uint8* Bytes = ReadView(2);
    return Bytes ? AssembleLittle<uint16>(Bytes) : 0;
}

uint32 FBinaryReader::ReadUInt32()
{
    const uint8* Bytes = ReadView(4);
    return Bytes ? AssembleLittle<uint32>(Bytes) : 0;
}

uint64 FBinaryReader::ReadUInt64()
{
    const uint8* Bytes = ReadView(8);
    return Bytes ? AssembleLittle<uint64>(Bytes) : 0;
}

uint16 FBinaryReader::ReadUInt16BE()
{
    const uint8* Bytes = ReadView(2);
    return Bytes ? AssembleBig<uint16>(Bytes) : 0;
}

uint32 FBinaryReader::ReadUInt32BE()
{
    const uint8* Bytes = ReadView(4);
    return Bytes ? AssembleBig<uint32>(Bytes) : 0;
}

uint64 FBinaryReader::ReadUInt64BE()
{
    const uint8* Bytes = ReadView(8);
    return Bytes ? AssembleBig<uint64>(Bytes) : 0;
}

float FBinaryReader::ReadFloat()
{
    const uint32 Bits = ReadUInt32();

    float Value;
    Memory::Memcpy(&Value, &Bits, sizeof(Value));
    return Value;
}

double FBinaryReader::ReadDouble()
{
    const uint64 Bits = ReadUInt64();

    double Value;
    Memory::Memcpy(&Value, &Bits, sizeof(Value));
    return Value;
}

float FBinaryReader::ReadFloatBE()
{
    const uint32 Bits = ReadUInt32BE();

    float Value;
    Memory::Memcpy(&Value, &Bits, sizeof(Value));
    return Value;
}

double FBinaryReader::ReadDoubleBE()
{
    const uint64 Bits = ReadUInt64BE();

    double Value;
    Memory::Memcpy(&Value, &Bits, sizeof(Value));
    return Value;
}

bool FBinaryReader::Require(uint64 Count)
{
    if (bError || Count > Size - Position)
    {
        bError = true;
        return false;
    }

    return true;
}
