#include "Core/Compression/Inflate.h"
#include "Core/Compression/MatchCopy.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/CRC.h"

// The largest prime below 2^16, and the most bytes Adler-32 sums before its 32-bit sums could overflow
static constexpr uint32 AdlerModulus   = 65521;
static constexpr uint64 AdlerBlockSize = 5552;

// A zlib header names DEFLATE with method 8, and its two bytes as a big-endian number are a multiple of 31
static constexpr uint8 ZlibMethodDeflate       = 8;
static constexpr uint8 ZlibPresetDictionaryBit = 0x20;

// A gzip member's header: its magic, method and flags, whose extra field, name, comment and checksum follow the fixed part when they're set
static constexpr uint64 GzipHeaderSize   = 10;
static constexpr uint64 GzipTrailerSize  = 8;
static constexpr uint8  GzipFlagChecksum = 0x02;
static constexpr uint8  GzipFlagExtra    = 0x04;
static constexpr uint8  GzipFlagName     = 0x08;
static constexpr uint8  GzipFlagComment  = 0x10;
static constexpr uint8  GzipFlagReserved = 0xE0;

// DEFLATE's alphabets: literals, the end of a block and match lengths in one, distances, and the code lengths both are sent as
static constexpr int32 MaxCodeLength       = 15;
static constexpr int32 NumLiteralSymbols   = 288;
static constexpr int32 NumDistanceSymbols  = 32;
static constexpr int32 NumLengthSymbols    = 19;
static constexpr int32 MaxLiteralsSent     = 286;
static constexpr int32 MaxDistancesSent    = 30;
static constexpr int32 EndOfBlock          = 256;
static constexpr int32 FirstMatchLength    = 257;
static constexpr int32 MaxMatchLength      = 258;
static constexpr int32 RepeatPrevious      = 16;
static constexpr int32 RepeatZero          = 17;

// A code is looked up by its first bits, and a longer one by the rest in a table of its own, which its entry there leads to. Each of those
// tables is full, so one of 2^n entries takes n + 1 codes at the least, which bounds what all of them take
static constexpr int32 LiteralTableBits    = 11;
static constexpr int32 DistanceTableBits   = 8;
static constexpr int32 LengthTableBits     = 7;
static constexpr int32 LiteralTableSize    = (1 << LiteralTableBits) + 1024;
static constexpr int32 DistanceTableSize   = (1 << DistanceTableBits) + 512;
static constexpr int32 LengthTableSize     = 1 << LengthTableBits;

// A table's entry: the bits its code takes with the extra bits after it, the bits of the code alone, what it is, and its value: the
// literal, the base its extra bits are added to, or where the longer codes' table starts, whose index bits are then where the code's are
static constexpr uint32 EntryTotalMask  = 0x3F;
static constexpr uint32 EntryCodeShift  = 8;
static constexpr uint32 EntryCodeMask   = 0x1F;
static constexpr uint32 EntrySpecial    = 1u << 13;
static constexpr uint32 EntryLiteral    = 1u << 14;
static constexpr uint32 EntryStop       = 1u << 15;
static constexpr uint32 EntryValueShift = 16;

// A code nothing has, which only a corrupt stream uses: unlike an end of a block it has no value
static constexpr uint32 InvalidEntry    = EntrySpecial | EntryStop;

static constexpr uint16 LengthBase[MaxLiteralsSent - FirstMatchLength] =
{
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};

static constexpr uint8 LengthExtraBits[MaxLiteralsSent - FirstMatchLength] =
{
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};

static constexpr uint16 DistanceBase[MaxDistancesSent] =
{
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};

static constexpr uint8 DistanceExtraBits[MaxDistancesSent] =
{
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

// The order a dynamic block sends the lengths of the code lengths' own code in
static constexpr uint8 LengthOrder[NumLengthSymbols] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };

// While this much input and output is left, a literal run or a match is decoded without looking whether it is: two refills read a word
// from up to a word on, and three literals and the longest match write as much, with a copy's last word past its end
static constexpr int64 FastInputSize  = 16;
static constexpr int64 FastOutputSize = 3 + MaxMatchLength + 32;

// The stream's bits, the first in each byte's lowest. Bits past Count in the buffer are either zero or already the ones that come next
struct FInflateBits
{
    // Fill the buffer from what input is left, to 57 bits or more unless it ends first
    FORCEINLINE void Refill()
    {
        while (Count <= 56 && Next < End)
        {
            Buffer |= static_cast<uint64>(*Next++) << Count;
            Count  += 8;
        }
    }

    FORCEINLINE void Drop(uint32 NumBits)
    {
        Buffer >>= NumBits;
        Count   -= NumBits;
    }

    // Take up to 32 bits, or fail where the input ends first
    FORCEINLINE bool Read(uint32 NumBits, uint32& OutValue)
    {
        Refill();
        if (Count < NumBits)
        {
            return false;
        }

        OutValue = static_cast<uint32>(Buffer & ((uint64(1) << NumBits) - 1));
        Drop(NumBits);
        return true;
    }

    const uint8* Next   = nullptr;
    const uint8* End    = nullptr;
    uint64       Buffer = 0;
    uint32       Count  = 0;
};

struct FInflateTables
{
    uint32 Literals[LiteralTableSize];
    uint32 Distances[DistanceTableSize];
};

// The next code of a length in the order codes are assigned, one added from the last bit up, as codes are read from their first bit
static FORCEINLINE uint32 NextCode(uint32 Code, int32 Length)
{
    uint32 Bit = 1u << (Length - 1);
    while (Code & Bit)
    {
        Bit >>= 1;
    }

    return Bit == 0 ? 0 : (Code & (Bit - 1)) | Bit;
}

/**
 * Make the table of a canonical Huffman code from its symbols' lengths, 0 for those it leaves out. Symbols[S] is S's entry without the
 * code's bits, which are added to the extra bits it has. A code has to be complete, but for one of a single symbol of one bit, and, where
 * bMayBeEmpty, one of no symbol, as a block without matches may send for its distances; the codes such a one leaves unused are invalid
 */
static bool MakeTable(const uint8* Lengths, int32 NumSymbols, const uint32* Symbols, int32 TableBits, uint32* Table, bool bMayBeEmpty)
{
    int32 LengthCounts[MaxCodeLength + 1] = {};
    for (int32 Symbol = 0; Symbol < NumSymbols; ++Symbol)
    {
        LengthCounts[Lengths[Symbol]]++;
    }

    int32 Offsets[MaxCodeLength + 2];
    int32 Left = 1;
    Offsets[1] = 0;
    for (int32 Length = 1; Length <= MaxCodeLength; ++Length)
    {
        Offsets[Length + 1] = Offsets[Length] + LengthCounts[Length];
        Left = Left * 2 - LengthCounts[Length];
        if (Left < 0)
        {
            return false;
        }
    }

    const int32 NumUsed = Offsets[MaxCodeLength + 1];
    if (Left > 0)
    {
        if (!bMayBeEmpty || NumUsed > 1 || LengthCounts[1] != NumUsed)
        {
            return false;
        }

        for (int32 Index = 0; Index < (1 << TableBits); ++Index)
        {
            Table[Index] = InvalidEntry;
        }
    }

    // The symbols in the order their codes are assigned: by length, then as they're numbered
    uint16 Sorted[NumLiteralSymbols];
    for (int32 Symbol = 0; Symbol < NumSymbols; ++Symbol)
    {
        if (Lengths[Symbol] != 0)
        {
            Sorted[Offsets[Lengths[Symbol]]++] = static_cast<uint16>(Symbol);
        }
    }

    const auto MakeEntry = [Symbols](int32 Symbol, int32 Length)
    {
        return Symbols[Symbol] + (static_cast<uint32>(Length) | (static_cast<uint32>(Length) << EntryCodeShift));
    };

    if (Left > 0)
    {
        for (int32 Index = 0; NumUsed == 1 && Index < (1 << TableBits); Index += 2)
        {
            Table[Index] = MakeEntry(Sorted[0], 1);
        }

        return true;
    }

    // The codes the table holds whole: a table for codes of one length is that of the one before twice over, with the new codes in it
    int32  Next = 0;
    uint32 Code = 0;
    for (int32 Length = 1; Length <= TableBits; ++Length)
    {
        const int32 HalfSize = 1 << (Length - 1);
        if (Length > 1)
        {
            Memory::Memcpy(Table + HalfSize, Table, static_cast<uint64>(HalfSize) * sizeof(uint32));
        }

        for (int32 Count = LengthCounts[Length]; Count > 0; --Count)
        {
            Table[Code] = MakeEntry(Sorted[Next++], Length);
            Code        = NextCode(Code, Length);
        }
    }

    // The longer ones, each table as large as the codes that share its first bits fill
    const uint32 PrefixMask = (1u << TableBits) - 1;
    uint32       Prefix     = ~0u;
    int32        Start      = 0;
    int32        Size       = 0;
    int32        End        = 1 << TableBits;
    for (int32 Length = TableBits + 1; Length <= MaxCodeLength; ++Length)
    {
        for (int32 Count = LengthCounts[Length]; Count > 0; --Count)
        {
            if ((Code & PrefixMask) != Prefix)
            {
                int32 Bits = Length - TableBits;
                int32 Room = (1 << Bits) - Count;
                while (Room > 0)
                {
                    ++Bits;
                    Room = Room * 2 - LengthCounts[TableBits + Bits];
                }

                Prefix        = Code & PrefixMask;
                Start         = End;
                Size          = 1 << Bits;
                End          += Size;
                Table[Prefix] = EntrySpecial | (static_cast<uint32>(Bits) << EntryCodeShift) | (static_cast<uint32>(Start) << EntryValueShift);
            }

            const uint32 Entry = MakeEntry(Sorted[Next++], Length);
            for (int32 Index = static_cast<int32>(Code >> TableBits); Index < Size; Index += 1 << (Length - TableBits))
            {
                Table[Start + Index] = Entry;
            }

            Code = NextCode(Code, Length);
        }
    }

    return true;
}

// The entries of the literal and length symbols and of the distances, without their codes' bits
struct FInflateSymbols
{
    constexpr FInflateSymbols()
        : Literals()
        , Distances()
    {
        for (int32 Symbol = 0; Symbol < NumLiteralSymbols; ++Symbol)
        {
            const int32 Length = Symbol - FirstMatchLength;
            Literals[Symbol] = Symbol < EndOfBlock      ? EntryLiteral | (static_cast<uint32>(Symbol) << EntryValueShift)
                             : Symbol == EndOfBlock     ? InvalidEntry | (1u << EntryValueShift)
                             : Symbol < MaxLiteralsSent ? LengthExtraBits[Length] | (static_cast<uint32>(LengthBase[Length]) << EntryValueShift)
                                                        : InvalidEntry;
        }

        for (int32 Symbol = 0; Symbol < NumDistanceSymbols; ++Symbol)
        {
            Distances[Symbol] = Symbol < MaxDistancesSent ? DistanceExtraBits[Symbol] | (static_cast<uint32>(DistanceBase[Symbol]) << EntryValueShift) : InvalidEntry;
        }
    }

    uint32 Literals[NumLiteralSymbols];
    uint32 Distances[NumDistanceSymbols];
};

static constexpr FInflateSymbols InflateSymbols;

// The codes of a block of type 1, which are always the same
static FInflateTables MakeFixedTables()
{
    uint8 Lengths[NumLiteralSymbols];
    for (int32 Symbol = 0; Symbol < NumLiteralSymbols; ++Symbol)
    {
        Lengths[Symbol] = Symbol < 144 ? uint8(8) : Symbol < 256 ? uint8(9) : Symbol < 280 ? uint8(7) : uint8(8);
    }

    uint8 DistanceLengths[NumDistanceSymbols];
    Memory::Memset(DistanceLengths, 5, sizeof(DistanceLengths));

    FInflateTables Tables;
    MakeTable(Lengths, NumLiteralSymbols, InflateSymbols.Literals, LiteralTableBits, Tables.Literals, false);
    MakeTable(DistanceLengths, NumDistanceSymbols, InflateSymbols.Distances, DistanceTableBits, Tables.Distances, false);
    return Tables;
}

// The codes a block of type 2 sends: how many there are, the code their lengths are in, and the lengths, runs of them shortened
static bool ReadDynamicTables(FInflateBits& Bits, FInflateTables& OutTables)
{
    uint32 Header = 0;
    if (!Bits.Read(14, Header))
    {
        return false;
    }

    const int32 NumLiterals  = static_cast<int32>(Header & 0x1F) + 257;
    const int32 NumDistances = static_cast<int32>((Header >> 5) & 0x1F) + 1;
    const int32 NumLengths   = static_cast<int32>(Header >> 10) + 4;
    if (NumLiterals > MaxLiteralsSent || NumDistances > MaxDistancesSent)
    {
        return false;
    }

    uint8 LengthLengths[NumLengthSymbols] = {};
    for (int32 Index = 0; Index < NumLengths; ++Index)
    {
        uint32 Length = 0;
        if (!Bits.Read(3, Length))
        {
            return false;
        }

        LengthLengths[LengthOrder[Index]] = static_cast<uint8>(Length);
    }

    uint32 LengthSymbols[NumLengthSymbols];
    for (int32 Symbol = 0; Symbol < NumLengthSymbols; ++Symbol)
    {
        LengthSymbols[Symbol] = static_cast<uint32>(Symbol) << EntryValueShift;
    }

    uint32 LengthTable[LengthTableSize];
    if (!MakeTable(LengthLengths, NumLengthSymbols, LengthSymbols, LengthTableBits, LengthTable, false))
    {
        return false;
    }

    // Both alphabets' lengths are one list, whose runs may cross from the first into the second
    uint8       Lengths[MaxLiteralsSent + MaxDistancesSent];
    const int32 NumSent = NumLiterals + NumDistances;
    for (int32 Index = 0; Index < NumSent;)
    {
        Bits.Refill();
        const uint32 Entry = LengthTable[Bits.Buffer & (LengthTableSize - 1)];
        const uint32 Used  = Entry & EntryTotalMask;
        if (Used > Bits.Count)
        {
            return false;
        }

        Bits.Drop(Used);

        const int32 Symbol = static_cast<int32>(Entry >> EntryValueShift);
        if (Symbol < RepeatPrevious)
        {
            Lengths[Index++] = static_cast<uint8>(Symbol);
            continue;
        }

        uint32 Extra = 0;
        if ((Symbol == RepeatPrevious && Index == 0) || !Bits.Read(Symbol == RepeatPrevious ? 2 : Symbol == RepeatZero ? 3 : 7, Extra))
        {
            return false;
        }

        const int32 Count = static_cast<int32>(Extra) + (Symbol <= RepeatZero ? 3 : 11);
        if (Count > NumSent - Index)
        {
            return false;
        }

        Memory::Memset(Lengths + Index, Symbol == RepeatPrevious ? Lengths[Index - 1] : 0, static_cast<uint64>(Count));
        Index += Count;
    }

    return MakeTable(Lengths, NumLiterals, InflateSymbols.Literals, LiteralTableBits, OutTables.Literals, true) &&
           MakeTable(Lengths + NumLiterals, NumDistances, InflateSymbols.Distances, DistanceTableBits, OutTables.Distances, true);
}

// Decodes a block's literals and matches to its end, each match from what Output holds from OutputStart on
static bool InflateBlock(FInflateBits& Bits, const FInflateTables& Tables, const uint8* OutputStart, uint8*& InOutOutput, uint8* OutputEnd)
{
    uint8* Output = InOutOutput;
    if (Bits.End - Bits.Next >= FastInputSize && OutputEnd - Output >= FastOutputSize)
    {
        const uint32* const Literals   = Tables.Literals;
        const uint32* const Distances  = Tables.Distances;
        const uint8* const  InputLast  = Bits.End - FastInputSize;
        const uint8* const  OutputLast = OutputEnd - FastOutputSize;
        const uint8*        Input      = Bits.Next;
        uint64              Buffer     = Bits.Buffer;
        uint32              Count      = Bits.Count;
        bool                bEnded     = false;

        // Whole bytes are taken to fill the buffer to 56 bits or more, by one load that leaves what's past them to be loaded again
        const auto Refill = [&]()
        {
            Buffer |= LoadWord(Input) << Count;
            Input  += (63 - Count) >> 3;
            Count  |= 56;
        };

        const auto Drop = [&](uint32 Entry)
        {
            Buffer >>= Entry & EntryTotalMask;
            Count   -= Entry & EntryTotalMask;
        };

        do
        {
            Refill();
            uint32 Entry = Literals[Buffer & ((1u << LiteralTableBits) - 1)];
            if (Entry & EntryLiteral)
            {
                // Three literals of the first table take 33 bits at most, and two and a match's length 42
                Drop(Entry);
                *Output++ = static_cast<uint8>(Entry >> EntryValueShift);
                Entry     = Literals[Buffer & ((1u << LiteralTableBits) - 1)];
                if (Entry & EntryLiteral)
                {
                    Drop(Entry);
                    *Output++ = static_cast<uint8>(Entry >> EntryValueShift);
                    Entry     = Literals[Buffer & ((1u << LiteralTableBits) - 1)];
                    if (Entry & EntryLiteral)
                    {
                        Drop(Entry);
                        *Output++ = static_cast<uint8>(Entry >> EntryValueShift);
                        continue;
                    }
                }
            }

            if (Entry & EntrySpecial)
            {
                if (!(Entry & EntryStop))
                {
                    const uint32 IndexBits = (Entry >> EntryCodeShift) & EntryCodeMask;
                    Entry = Literals[(Entry >> EntryValueShift) + ((Buffer >> LiteralTableBits) & ((1u << IndexBits) - 1))];
                    if (Entry & EntryLiteral)
                    {
                        Drop(Entry);
                        *Output++ = static_cast<uint8>(Entry >> EntryValueShift);
                        continue;
                    }
                }

                if (Entry & EntryStop)
                {
                    if ((Entry >> EntryValueShift) == 0)
                    {
                        return false;
                    }

                    Drop(Entry);
                    bEnded = true;
                    break;
                }
            }

            const uint32 Length = (Entry >> EntryValueShift) + static_cast<uint32>((Buffer & ((uint64(1) << (Entry & EntryTotalMask)) - 1)) >> ((Entry >> EntryCodeShift) & EntryCodeMask));
            Drop(Entry);
            Refill();

            Entry = Distances[Buffer & ((1u << DistanceTableBits) - 1)];
            if (Entry & EntrySpecial)
            {
                if (!(Entry & EntryStop))
                {
                    const uint32 IndexBits = (Entry >> EntryCodeShift) & EntryCodeMask;
                    Entry = Distances[(Entry >> EntryValueShift) + ((Buffer >> DistanceTableBits) & ((1u << IndexBits) - 1))];
                }

                if (Entry & EntryStop)
                {
                    return false;
                }
            }

            const uint64 Distance = (Entry >> EntryValueShift) + ((Buffer & ((uint64(1) << (Entry & EntryTotalMask)) - 1)) >> ((Entry >> EntryCodeShift) & EntryCodeMask));
            Drop(Entry);
            if (Distance > static_cast<uint64>(Output - OutputStart))
            {
                return false;
            }

            CopyMatchFast(Output, Distance, Length);
            Output += Length;
        } while (Input <= InputLast && Output <= OutputLast);

        Bits.Next   = Input;
        Bits.Buffer = Buffer;
        Bits.Count  = Count;
        if (bEnded)
        {
            InOutOutput = Output;
            return true;
        }
    }

    // The rest a symbol at a time, each looked at for whether the input has its bits and the output room for it
    const auto Decode = [&Bits](const uint32* Table, uint32 TableBits, uint32& OutEntry, uint32& OutValue)
    {
        Bits.Refill();
        uint32 Entry = Table[Bits.Buffer & ((1u << TableBits) - 1)];
        if ((Entry & (EntrySpecial | EntryStop)) == EntrySpecial)
        {
            const uint32 IndexBits = (Entry >> EntryCodeShift) & EntryCodeMask;
            Entry = Table[(Entry >> EntryValueShift) + ((Bits.Buffer >> TableBits) & ((1u << IndexBits) - 1))];
        }

        const uint32 Total = Entry & EntryTotalMask;
        if (Total > Bits.Count || ((Entry & EntryStop) && (Entry >> EntryValueShift) == 0))
        {
            return false;
        }

        OutEntry = Entry;
        OutValue = (Entry >> EntryValueShift) + static_cast<uint32>((Bits.Buffer & ((uint64(1) << Total) - 1)) >> ((Entry >> EntryCodeShift) & EntryCodeMask));
        Bits.Drop(Total);
        return true;
    };

    for (;;)
    {
        uint32 Entry = 0;
        uint32 Value = 0;
        if (!Decode(Tables.Literals, LiteralTableBits, Entry, Value))
        {
            return false;
        }

        if (Entry & EntryStop)
        {
            InOutOutput = Output;
            return true;
        }

        if (Entry & EntryLiteral)
        {
            if (Output == OutputEnd)
            {
                return false;
            }

            *Output++ = static_cast<uint8>(Value);
            continue;
        }

        const uint32 Length = Value;
        if (!Decode(Tables.Distances, DistanceTableBits, Entry, Value) || Value > static_cast<uint64>(Output - OutputStart) || Length > static_cast<uint64>(OutputEnd - Output))
        {
            return false;
        }

        for (const uint8* const MatchEnd = Output + Length; Output < MatchEnd; ++Output)
        {
            *Output = *(Output - Value);
        }
    }
}

// Inflates raw DEFLATE data, giving the bytes it took and, where asked, the bytes it held, which otherwise have to fill the output
static bool InflateStream(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize, uint64& OutConsumed, uint64* OutWritten)
{
    // Large enough to be left as they are until a block needs them
    FInflateTables DynamicTables;

    FInflateBits Bits;
    Bits.Next = Input;
    Bits.End  = Input + InputSize;

    uint8*       Next  = Output;
    uint8* const End   = Output + OutputSize;
    uint32       Final = 0;
    while (Final == 0)
    {
        // Read apart, as MSVC 19.52 miscompiles a type shifted out of one read of both: it tests the bits after the header instead
        uint32 Type = 0;
        if (!Bits.Read(1, Final) || !Bits.Read(2, Type))
        {
            return false;
        }

        if (Type == 0)
        {
            // The rest of the byte is unused, and the bytes the buffer holds past it are given back
            Bits.Next  -= Bits.Count / 8;
            Bits.Buffer = 0;
            Bits.Count  = 0;
            if (Bits.End - Bits.Next < 4)
            {
                return false;
            }

            const uint32 Size       = static_cast<uint32>(Bits.Next[0]) | (static_cast<uint32>(Bits.Next[1]) << 8);
            const uint32 Complement = static_cast<uint32>(Bits.Next[2]) | (static_cast<uint32>(Bits.Next[3]) << 8);
            Bits.Next += 4;
            if (Size != (Complement ^ 0xFFFFu) || Size > static_cast<uint64>(Bits.End - Bits.Next) || Size > static_cast<uint64>(End - Next))
            {
                return false;
            }

            if (Size > 0)
            {
                Memory::Memcpy(Next, Bits.Next, Size);
            }

            Bits.Next += Size;
            Next      += Size;
            continue;
        }

        if (Type == 1)
        {
            static const FInflateTables FixedTables = MakeFixedTables();
            if (!InflateBlock(Bits, FixedTables, Output, Next, End))
            {
                return false;
            }
        }
        else if (Type != 2 || !ReadDynamicTables(Bits, DynamicTables) || !InflateBlock(Bits, DynamicTables, Output, Next, End))
        {
            return false;
        }
    }

    const uint64 Written = static_cast<uint64>(Next - Output);
    if (!OutWritten && Written != OutputSize)
    {
        return false;
    }

    OutConsumed = static_cast<uint64>(Bits.Next - Input) - Bits.Count / 8;
    if (OutWritten)
    {
        *OutWritten = Written;
    }

    return true;
}

static FORCEINLINE uint32 ReadLittleEndian32(const uint8* Bytes)
{
    return static_cast<uint32>(Bytes[0]) | (static_cast<uint32>(Bytes[1]) << 8) | (static_cast<uint32>(Bytes[2]) << 16) | (static_cast<uint32>(Bytes[3]) << 24);
}

// A gzip member's header, whose size it gives, or false for one that isn't
static bool ReadGzipHeader(const uint8* Input, uint64 InputSize, uint64& OutSize)
{
    if (InputSize < GzipHeaderSize || Input[0] != 0x1F || Input[1] != 0x8B || Input[2] != ZlibMethodDeflate || (Input[3] & GzipFlagReserved) != 0)
    {
        return false;
    }

    const uint8 Flags    = Input[3];
    uint64      Position = GzipHeaderSize;
    if (Flags & GzipFlagExtra)
    {
        if (InputSize - Position < 2)
        {
            return false;
        }

        const uint64 ExtraSize = static_cast<uint64>(Input[Position]) | (static_cast<uint64>(Input[Position + 1]) << 8);
        Position += 2;
        if (ExtraSize > InputSize - Position)
        {
            return false;
        }

        Position += ExtraSize;
    }

    // Each ends with a zero
    for (const uint8 Flag : { GzipFlagName, GzipFlagComment })
    {
        if (Flags & Flag)
        {
            while (Position < InputSize && Input[Position] != 0)
            {
                ++Position;
            }

            if (Position++ >= InputSize)
            {
                return false;
            }
        }
    }

    if (Flags & GzipFlagChecksum)
    {
        if (InputSize - Position < 2 || (CRC32::Generate(Input, Position) & 0xFFFFu) != (static_cast<uint32>(Input[Position]) | (static_cast<uint32>(Input[Position + 1]) << 8)))
        {
            return false;
        }

        Position += 2;
    }

    OutSize = Position;
    return true;
}

bool Inflate::DecompressRaw(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize, uint64* OutWritten)
{
    uint64 Consumed = 0;
    return InflateStream(Input, InputSize, Output, OutputSize, Consumed, OutWritten);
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
    if (!InflateStream(Input + 2, InputSize - 2, Output, OutputSize, Consumed, OutWritten ? &Written : nullptr))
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

bool Inflate::DecompressGzip(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize, uint64* OutWritten)
{
    uint64 Position = 0;
    uint64 Total    = 0;
    do
    {
        uint64 HeaderSize = 0;
        uint64 Consumed   = 0;
        uint64 Written    = 0;
        if (!ReadGzipHeader(Input + Position, InputSize - Position, HeaderSize) ||
            !InflateStream(Input + Position + HeaderSize, InputSize - Position - HeaderSize, Output + Total, OutputSize - Total, Consumed, &Written))
        {
            return false;
        }

        // The checksum and the size of what the member held, the size without what's past 32 bits
        Position += HeaderSize + Consumed;
        if (InputSize - Position < GzipTrailerSize || ReadLittleEndian32(Input + Position) != CRC32::Generate(Output + Total, Written) || ReadLittleEndian32(Input + Position + 4) != static_cast<uint32>(Written))
        {
            return false;
        }

        Position += GzipTrailerSize;
        Total    += Written;

        // Some writers fill their last block with zeros
        while (Position < InputSize && Input[Position] == 0)
        {
            ++Position;
        }
    } while (Position < InputSize);

    if (OutWritten)
    {
        *OutWritten = Total;
    }

    return OutWritten || Total == OutputSize;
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
