#include "Core/Memory/Memory.h"
#include "SourceFormats/Compression.h"

#include <libdeflate.h>

// The largest prime below 2^16, and the most bytes Adler-32 sums before its 32-bit sums could overflow
static constexpr uint32 AdlerModulus   = 65521;
static constexpr uint64 AdlerBlockSize = 5552;

// A zlib header names DEFLATE with method 8, and its two bytes as a big-endian number are a multiple of 31
static constexpr uint8 ZlibMethodDeflate = 8;
static constexpr uint8 ZlibPresetDictionaryBit = 0x20;

// LZ4: a match is at least 4 bytes, and a nibble of 15 continues its length in bytes of 255 until a smaller one
static constexpr uint64 LZ4MinMatch          = 4;
static constexpr uint64 LZ4NibbleContinues   = 15;
static constexpr uint8  LZ4ByteContinues     = 255;

static bool InflateWith(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize, uint64* OutConsumed, uint64* OutWritten)
{
    libdeflate_decompressor* Decompressor = libdeflate_alloc_decompressor();
    if (!Decompressor)
    {
        return false;
    }

    size_t Consumed = 0;
    size_t Written  = 0;
    const libdeflate_result Result = libdeflate_deflate_decompress_ex(Decompressor, Input, static_cast<size_t>(InputSize), Output, static_cast<size_t>(OutputSize),
        &Consumed, OutWritten ? &Written : nullptr);
    libdeflate_free_decompressor(Decompressor);

    if (Result != LIBDEFLATE_SUCCESS)
    {
        return false;
    }

    if (OutConsumed)
    {
        *OutConsumed = Consumed;
    }

    if (OutWritten)
    {
        *OutWritten = Written;
    }

    return true;
}

// Reads a length that continues in bytes of 255, adding them to Length
static bool ReadLZ4Length(const uint8* Input, uint64 InputSize, uint64& InOutPosition, uint64& InOutLength)
{
    uint8 Byte = LZ4ByteContinues;
    while (Byte == LZ4ByteContinues)
    {
        if (InOutPosition >= InputSize)
        {
            return false;
        }

        Byte         = Input[InOutPosition++];
        InOutLength += Byte;
    }

    return true;
}

bool Inflate::DecompressRaw(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize, uint64* OutWritten)
{
    return InflateWith(Input, InputSize, Output, OutputSize, nullptr, OutWritten);
}

bool Inflate::DecompressZlib(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize, uint64* OutWritten)
{
    if (InputSize < 6)
    {
        return false;
    }

    const uint8 MethodAndInfo = Input[0];
    const uint8 Flags         = Input[1];
    if ((MethodAndInfo & 0x0F) != ZlibMethodDeflate || (MethodAndInfo >> 4) > 7 || ((uint32(MethodAndInfo) << 8) | Flags) % 31 != 0 || (Flags & ZlibPresetDictionaryBit) != 0)
    {
        return false;
    }

    uint64 Consumed = 0;
    uint64 Written  = OutputSize;
    if (!InflateWith(Input + 2, InputSize - 2, Output, OutputSize, &Consumed, OutWritten ? &Written : nullptr))
    {
        return false;
    }

    const uint64 TrailerOffset = 2 + Consumed;
    if (InputSize - TrailerOffset < 4)
    {
        return false;
    }

    const uint8* Trailer  = Input + TrailerOffset;
    const uint32 Expected = (uint32(Trailer[0]) << 24) | (uint32(Trailer[1]) << 16) | (uint32(Trailer[2]) << 8) | uint32(Trailer[3]);
    if (Adler32(Output, Written) != Expected)
    {
        return false;
    }

    if (OutWritten)
    {
        *OutWritten = Written;
    }

    return true;
}

uint32 Inflate::Adler32(const uint8* Bytes, uint64 Size)
{
    uint32 A = 1;
    uint32 B = 0;
    while (Size > 0)
    {
        const uint64 Block = Size < AdlerBlockSize ? Size : AdlerBlockSize;
        for (uint64 Index = 0; Index < Block; ++Index)
        {
            A += Bytes[Index];
            B += A;
        }

        A     %= AdlerModulus;
        B     %= AdlerModulus;
        Bytes += Block;
        Size  -= Block;
    }

    return (B << 16) | A;
}

bool LZ4::DecompressBlock(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputCapacity, uint64& OutWritten)
{
    OutWritten = 0;

    uint64 In  = 0;
    uint64 Out = 0;
    while (true)
    {
        if (In >= InputSize)
        {
            return false;
        }

        const uint8 Token = Input[In++];

        uint64 LiteralLength = Token >> 4;
        if (LiteralLength == LZ4NibbleContinues && !ReadLZ4Length(Input, InputSize, In, LiteralLength))
        {
            return false;
        }

        if (LiteralLength > InputSize - In || LiteralLength > OutputCapacity - Out)
        {
            return false;
        }

        Memory::Memcpy(Output + Out, Input + In, LiteralLength);
        In  += LiteralLength;
        Out += LiteralLength;

        // The last sequence is literals alone
        if (In == InputSize)
        {
            break;
        }

        if (InputSize - In < 2)
        {
            return false;
        }

        const uint64 Offset = uint64(Input[In]) | (uint64(Input[In + 1]) << 8);
        In += 2;

        if (Offset == 0 || Offset > Out)
        {
            return false;
        }

        uint64 MatchLength = Token & 0x0F;
        if (MatchLength == LZ4NibbleContinues && !ReadLZ4Length(Input, InputSize, In, MatchLength))
        {
            return false;
        }

        MatchLength += LZ4MinMatch;
        if (MatchLength > OutputCapacity - Out)
        {
            return false;
        }

        // A match closer than its length repeats what it's copying, so it's copied a byte at a time
        const uint8* Source = Output + Out - Offset;
        if (Offset >= MatchLength)
        {
            Memory::Memcpy(Output + Out, Source, MatchLength);
        }
        else
        {
            for (uint64 Index = 0; Index < MatchLength; ++Index)
            {
                Output[Out + Index] = Source[Index];
            }
        }

        Out += MatchLength;
    }

    OutWritten = Out;
    return true;
}
