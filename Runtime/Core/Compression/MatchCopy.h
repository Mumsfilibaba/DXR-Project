#pragma once
#include "Core/Memory/Memory.h"

NODISCARD FORCEINLINE uint64 LoadWord(const uint8* Bytes)
{
    uint64 Word;
    Memory::Memcpy(&Word, Bytes, sizeof(Word));
    return Word;
}

FORCEINLINE void StoreWord(uint8* Bytes, uint64 Word)
{
    Memory::Memcpy(Bytes, &Word, sizeof(Word));
}

/** @brief Copy bytes that don't overlap sixteen at a time, which reads and writes up to 16 past their end */
FORCEINLINE void CopyBytesFast(uint8* Output, const uint8* Source, uint64 Size)
{
    const uint8* const End = Output + Size;
    do
    {
        Memory::Memcpy(Output, Source, 2 * sizeof(uint64));
        Output += 2 * sizeof(uint64);
        Source += 2 * sizeof(uint64);
    } while (Output < End);
}

/** @brief Copy a match, Length bytes from Distance before Output on, which repeat where it's longer than that. It writes up to 16 past its end */
FORCEINLINE void CopyMatchFast(uint8* Output, uint64 Distance, uint64 Length)
{
    const uint8* Source = Output - Distance;
    if (Distance >= 2 * sizeof(uint64))
    {
        CopyBytesFast(Output, Source, Length);
        return;
    }

    const uint8* const End = Output + Length;
    if (Distance == 1)
    {
        const uint64 Word = static_cast<uint64>(*Source) * 0x0101010101010101ull;
        do
        {
            StoreWord(Output, Word);
            StoreWord(Output + sizeof(uint64), Word);
            Output += 2 * sizeof(uint64);
        } while (Output < End);

        return;
    }

    // One closer than a word repeats, so what's copied is doubled until it's as long
    while (Distance < sizeof(uint64))
    {
        StoreWord(Output, LoadWord(Source));
        Output   += Distance;
        Distance *= 2;
    }

    while (Output < End)
    {
        StoreWord(Output, LoadWord(Source));
        Output += sizeof(uint64);
        Source += sizeof(uint64);
    }
}
