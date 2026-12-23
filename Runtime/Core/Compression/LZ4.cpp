#include "Core/Compression/LZ4.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/ByteOrder.h"

// LZ4: a match is at least 4 bytes, and a nibble of 15 continues its length in bytes of 255 until a smaller one
static constexpr uint64 LZ4_MIN_MATCH        = 4;
static constexpr uint64 LZ4_NIBBLE_CONTINUES = 15;
static constexpr uint8  LZ4_BYTE_CONTINUES   = 255;

// Reads a length that continues in bytes of 255, adding them to Length
static bool ReadLZ4Length(const uint8* Input, uint64 InputSize, uint64& InOutPosition, uint64& InOutLength)
{
    uint8 Byte = LZ4_BYTE_CONTINUES;
    while (Byte == LZ4_BYTE_CONTINUES)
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
        if (LiteralLength == LZ4_NIBBLE_CONTINUES && !ReadLZ4Length(Input, InputSize, In, LiteralLength))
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

        const uint64 Offset = ByteOrder::ReadLittleEndian<uint16>(Input + In);
        In += 2;

        if (Offset == 0 || Offset > Out)
        {
            return false;
        }

        uint64 MatchLength = Token & 0x0F;
        if (MatchLength == LZ4_NIBBLE_CONTINUES && !ReadLZ4Length(Input, InputSize, In, MatchLength))
        {
            return false;
        }

        MatchLength += LZ4_MIN_MATCH;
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
