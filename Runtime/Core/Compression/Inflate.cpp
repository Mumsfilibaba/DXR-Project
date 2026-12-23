#include "Core/Compression/Inflate.h"
#include "Core/Compression/DeflateTables.h"
#include "Core/Compression/MatchCopy.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/ByteOrder.h"
#include "Core/Misc/CRC.h"

#include <initializer_list>

// The largest prime below 2^16, and the most bytes Adler-32 sums before its 32-bit sums could overflow
static constexpr uint32 ADLER_MODULUS    = 65521;
static constexpr uint64 ADLER_BLOCK_SIZE = 5552;

// A zlib header names DEFLATE with method 8, and its two bytes as a big-endian number are a multiple of 31
static constexpr uint8 ZLIB_METHOD_DEFLATE        = 8;
static constexpr uint8 ZLIB_PRESET_DICTIONARY_BIT = 0x20;

// A gzip member's header: its magic, method and flags, whose extra field, name, comment and checksum follow the fixed part when they're set
static constexpr uint64 GZIP_HEADER_SIZE   = 10;
static constexpr uint64 GZIP_TRAILER_SIZE  = 8;
static constexpr uint8  GZIP_FLAG_CHECKSUM = 0x02;
static constexpr uint8  GZIP_FLAG_EXTRA    = 0x04;
static constexpr uint8  GZIP_FLAG_NAME     = 0x08;
static constexpr uint8  GZIP_FLAG_COMMENT  = 0x10;
static constexpr uint8  GZIP_FLAG_RESERVED = 0xE0;

// DEFLATE's alphabets: literals, the end of a block and match lengths in one, distances, and the code lengths both are sent as
static constexpr int32 MAX_CODE_LENGTH      = 15;
static constexpr int32 NUM_LITERAL_SYMBOLS  = 288;
static constexpr int32 NUM_DISTANCE_SYMBOLS = 32;
static constexpr int32 NUM_LENGTH_SYMBOLS   = 19;
static constexpr int32 MAX_LITERALS_SENT    = DEFLATE_FIRST_LENGTH + DEFLATE_LENGTH_CODES;
static constexpr int32 REPEAT_PREVIOUS      = 16;
static constexpr int32 REPEAT_ZERO          = 17;

// The code is our own, but how large the tables are, what an entry holds and how the fast loop fills its buffer follow libdeflate's design (Eric
// Biggers, MIT). A code is looked up by its first bits, and a longer one by the rest in a table of its own, which its entry there leads to. Each of those
// tables is full, so one of 2^n entries takes n + 1 codes at the least, which bounds what all of them take
static constexpr int32 LITERAL_TABLE_BITS  = 11;
static constexpr int32 DISTANCE_TABLE_BITS = 8;
static constexpr int32 LENGTH_TABLE_BITS   = 7;
static constexpr int32 LITERAL_TABLE_SIZE  = (1 << LITERAL_TABLE_BITS) + 1024;
static constexpr int32 DISTANCE_TABLE_SIZE = (1 << DISTANCE_TABLE_BITS) + 512;
static constexpr int32 LENGTH_TABLE_SIZE   = 1 << LENGTH_TABLE_BITS;

// A table's entry: the bits its code takes with the extra bits after it, the bits of the code alone, what it is, and its value: the
// literal, the base its extra bits are added to, or where the longer codes' table starts, whose index bits are then where the code's are
static constexpr uint32 ENTRY_TOTAL_MASK  = 0x3F;
static constexpr uint32 ENTRY_CODE_SHIFT  = 8;
static constexpr uint32 ENTRY_CODE_MASK   = 0x1F;
static constexpr uint32 ENTRY_SPECIAL     = 1u << 13;
static constexpr uint32 ENTRY_LITERAL     = 1u << 14;
static constexpr uint32 ENTRY_STOP        = 1u << 15;
static constexpr uint32 ENTRY_VALUE_SHIFT = 16;

// A code nothing has, which only a corrupt stream uses: unlike an end of a block it has no value
static constexpr uint32 INVALID_ENTRY = ENTRY_SPECIAL | ENTRY_STOP;

// The order a dynamic block sends the lengths of the code lengths' own code in
static constexpr uint8 LENGTH_ORDER[NUM_LENGTH_SYMBOLS] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };

// While this much input and output is left, a literal run or a match is decoded without looking whether it is: two refills read a word
// from up to a word on, and three literals and the longest match write as much, with a copy's last word past its end
static constexpr int64 FAST_INPUT_SIZE  = 16;
static constexpr int64 FAST_OUTPUT_SIZE = 3 + DEFLATE_MAX_MATCH + 32;

// The stream's bits, the first in each byte's lowest. Bits past Count in the buffer are either zero or already the ones that come next
class FInflateBits
{
public:
    FInflateBits(const uint8* Input, uint64 InputSize)
        : Next(Input)
        , End(Input + InputSize)
        , Buffer(0)
        , Count(0)
    {
    }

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

    // Go to the next whole byte, giving back the ones the buffer holds
    FORCEINLINE void AlignToByte()
    {
        Next  -= Count / 8;
        Buffer = 0;
        Count  = 0;
    }

    // Go past bytes the input has, once it's at a whole one
    FORCEINLINE void SkipBytes(uint64 NumBytes)
    {
        Next += NumBytes;
    }

    // Go on from where a loop that kept these itself got to
    FORCEINLINE void Resume(const uint8* InNext, uint64 InBuffer, uint32 InCount)
    {
        Next   = InNext;
        Buffer = InBuffer;
        Count  = InCount;
    }

    // The input from the first byte that isn't in the buffer on, and how much of it there is
    FORCEINLINE const uint8* GetNext() const
    {
        return Next;
    }

    FORCEINLINE int64 GetNumBytesLeft() const
    {
        return End - Next;
    }

    FORCEINLINE uint64 GetBuffer() const
    {
        return Buffer;
    }

    FORCEINLINE uint32 GetCount() const
    {
        return Count;
    }

private:
    const uint8* Next;
    const uint8* End;
    uint64       Buffer;
    uint32       Count;
};

struct FInflateTables
{
    uint32 Literals[LITERAL_TABLE_SIZE];
    uint32 Distances[DISTANCE_TABLE_SIZE];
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
    int32 LengthCounts[MAX_CODE_LENGTH + 1] = {};
    for (int32 Symbol = 0; Symbol < NumSymbols; ++Symbol)
    {
        LengthCounts[Lengths[Symbol]]++;
    }

    int32 Offsets[MAX_CODE_LENGTH + 2];
    int32 Left = 1;
    Offsets[1] = 0;
    for (int32 Length = 1; Length <= MAX_CODE_LENGTH; ++Length)
    {
        Offsets[Length + 1] = Offsets[Length] + LengthCounts[Length];
        Left = Left * 2 - LengthCounts[Length];
        if (Left < 0)
        {
            return false;
        }
    }

    const int32 NumUsed = Offsets[MAX_CODE_LENGTH + 1];
    if (Left > 0)
    {
        if (!bMayBeEmpty || NumUsed > 1 || LengthCounts[1] != NumUsed)
        {
            return false;
        }

        for (int32 Index = 0; Index < (1 << TableBits); ++Index)
        {
            Table[Index] = INVALID_ENTRY;
        }
    }

    // The symbols in the order their codes are assigned: by length, then as they're numbered
    uint16 Sorted[NUM_LITERAL_SYMBOLS];
    for (int32 Symbol = 0; Symbol < NumSymbols; ++Symbol)
    {
        if (Lengths[Symbol] != 0)
        {
            Sorted[Offsets[Lengths[Symbol]]++] = static_cast<uint16>(Symbol);
        }
    }

    const auto MakeEntry = [Symbols](int32 Symbol, int32 Length)
    {
        return Symbols[Symbol] + (static_cast<uint32>(Length) | (static_cast<uint32>(Length) << ENTRY_CODE_SHIFT));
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
    for (int32 Length = TableBits + 1; Length <= MAX_CODE_LENGTH; ++Length)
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
                Table[Prefix] = ENTRY_SPECIAL | (static_cast<uint32>(Bits) << ENTRY_CODE_SHIFT) | (static_cast<uint32>(Start) << ENTRY_VALUE_SHIFT);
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
    uint32 Literals[NUM_LITERAL_SYMBOLS];
    uint32 Distances[NUM_DISTANCE_SYMBOLS];
};

static constexpr FInflateSymbols MakeInflateSymbols()
{
    FInflateSymbols Symbols = {};
    for (int32 Symbol = 0; Symbol < NUM_LITERAL_SYMBOLS; ++Symbol)
    {
        const int32 Length = Symbol - DEFLATE_FIRST_LENGTH;
        Symbols.Literals[Symbol] = Symbol < DEFLATE_END_OF_BLOCK  ? ENTRY_LITERAL | (static_cast<uint32>(Symbol) << ENTRY_VALUE_SHIFT)
                                 : Symbol == DEFLATE_END_OF_BLOCK ? INVALID_ENTRY | (1u << ENTRY_VALUE_SHIFT)
                                 : Symbol < MAX_LITERALS_SENT     ? DEFLATE_LENGTH_EXTRA_BITS[Length] |
                                                                    (static_cast<uint32>(DEFLATE_LENGTH_BASE[Length]) << ENTRY_VALUE_SHIFT)
                                                                  : INVALID_ENTRY;
    }

    for (int32 Symbol = 0; Symbol < NUM_DISTANCE_SYMBOLS; ++Symbol)
    {
        Symbols.Distances[Symbol] = Symbol < DEFLATE_DISTANCE_CODES ? DEFLATE_DISTANCE_EXTRA_BITS[Symbol] | (static_cast<uint32>(DEFLATE_DISTANCE_BASE[Symbol]) << ENTRY_VALUE_SHIFT) : INVALID_ENTRY;
    }

    return Symbols;
}

static constexpr FInflateSymbols INFLATE_SYMBOLS = MakeInflateSymbols();

// The codes of a block of type 1, which are always the same
static FInflateTables MakeFixedTables()
{
    uint8 Lengths[NUM_LITERAL_SYMBOLS];
    for (int32 Symbol = 0; Symbol < NUM_LITERAL_SYMBOLS; ++Symbol)
    {
        Lengths[Symbol] = Symbol < 144 ? uint8(8) : Symbol < 256 ? uint8(9) : Symbol < 280 ? uint8(7) : uint8(8);
    }

    uint8 DistanceLengths[NUM_DISTANCE_SYMBOLS];
    Memory::Memset(DistanceLengths, 5, sizeof(DistanceLengths));

    FInflateTables Tables;
    MakeTable(Lengths, NUM_LITERAL_SYMBOLS, INFLATE_SYMBOLS.Literals, LITERAL_TABLE_BITS, Tables.Literals, false);
    MakeTable(DistanceLengths, NUM_DISTANCE_SYMBOLS, INFLATE_SYMBOLS.Distances, DISTANCE_TABLE_BITS, Tables.Distances, false);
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
    // RFC 1951 lets the lengths of distances 30 and 31 be sent, though no block may use them. zlib refuses that, and nothing writes it
    if (NumLiterals > MAX_LITERALS_SENT || NumDistances > DEFLATE_DISTANCE_CODES)
    {
        return false;
    }

    uint8 LengthLengths[NUM_LENGTH_SYMBOLS] = {};
    for (int32 Index = 0; Index < NumLengths; ++Index)
    {
        uint32 Length = 0;
        if (!Bits.Read(3, Length))
        {
            return false;
        }

        LengthLengths[LENGTH_ORDER[Index]] = static_cast<uint8>(Length);
    }

    uint32 LengthSymbols[NUM_LENGTH_SYMBOLS];
    for (int32 Symbol = 0; Symbol < NUM_LENGTH_SYMBOLS; ++Symbol)
    {
        LengthSymbols[Symbol] = static_cast<uint32>(Symbol) << ENTRY_VALUE_SHIFT;
    }

    uint32 LengthTable[LENGTH_TABLE_SIZE];
    if (!MakeTable(LengthLengths, NUM_LENGTH_SYMBOLS, LengthSymbols, LENGTH_TABLE_BITS, LengthTable, false))
    {
        return false;
    }

    // Both alphabets' lengths are one list, whose runs may cross from the first into the second
    uint8       Lengths[MAX_LITERALS_SENT + DEFLATE_DISTANCE_CODES];
    const int32 NumSent = NumLiterals + NumDistances;
    for (int32 Index = 0; Index < NumSent;)
    {
        Bits.Refill();
        const uint32 Entry = LengthTable[Bits.GetBuffer() & (LENGTH_TABLE_SIZE - 1)];
        const uint32 Used  = Entry & ENTRY_TOTAL_MASK;
        if (Used > Bits.GetCount())
        {
            return false;
        }

        Bits.Drop(Used);

        const int32 Symbol = static_cast<int32>(Entry >> ENTRY_VALUE_SHIFT);
        if (Symbol < REPEAT_PREVIOUS)
        {
            Lengths[Index++] = static_cast<uint8>(Symbol);
            continue;
        }

        uint32 Extra = 0;
        if ((Symbol == REPEAT_PREVIOUS && Index == 0) || !Bits.Read(Symbol == REPEAT_PREVIOUS ? 2 : Symbol == REPEAT_ZERO ? 3 : 7, Extra))
        {
            return false;
        }

        const int32 Count = static_cast<int32>(Extra) + (Symbol <= REPEAT_ZERO ? 3 : 11);
        if (Count > NumSent - Index)
        {
            return false;
        }

        Memory::Memset(Lengths + Index, Symbol == REPEAT_PREVIOUS ? Lengths[Index - 1] : 0, static_cast<uint64>(Count));
        Index += Count;
    }

    return MakeTable(Lengths, NumLiterals, INFLATE_SYMBOLS.Literals, LITERAL_TABLE_BITS, OutTables.Literals, true) &&
           MakeTable(Lengths + NumLiterals, NumDistances, INFLATE_SYMBOLS.Distances, DISTANCE_TABLE_BITS, OutTables.Distances, true);
}

// Decodes a block's literals and matches to its end, each match from what Output holds from OutputStart on
static bool InflateBlock(FInflateBits& Bits, const FInflateTables& Tables, const uint8* OutputStart, uint8*& InOutOutput, uint8* OutputEnd)
{
    uint8* Output = InOutOutput;
    if (Bits.GetNumBytesLeft() >= FAST_INPUT_SIZE && OutputEnd - Output >= FAST_OUTPUT_SIZE)
    {
        const uint32* const Literals   = Tables.Literals;
        const uint32* const Distances  = Tables.Distances;
        const uint8* const  InputLast  = Bits.GetNext() + Bits.GetNumBytesLeft() - FAST_INPUT_SIZE;
        const uint8* const  OutputLast = OutputEnd - FAST_OUTPUT_SIZE;
        const uint8*        Input      = Bits.GetNext();
        uint64              Buffer     = Bits.GetBuffer();
        uint32              Count      = Bits.GetCount();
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
            Buffer >>= Entry & ENTRY_TOTAL_MASK;
            Count   -= Entry & ENTRY_TOTAL_MASK;
        };

        do
        {
            Refill();
            uint32 Entry = Literals[Buffer & ((1u << LITERAL_TABLE_BITS) - 1)];
            if (Entry & ENTRY_LITERAL)
            {
                // Three literals of the first table take 33 bits at most, and two and a match's length 42
                Drop(Entry);
                *Output++ = static_cast<uint8>(Entry >> ENTRY_VALUE_SHIFT);
                Entry     = Literals[Buffer & ((1u << LITERAL_TABLE_BITS) - 1)];
                if (Entry & ENTRY_LITERAL)
                {
                    Drop(Entry);
                    *Output++ = static_cast<uint8>(Entry >> ENTRY_VALUE_SHIFT);
                    Entry     = Literals[Buffer & ((1u << LITERAL_TABLE_BITS) - 1)];
                    if (Entry & ENTRY_LITERAL)
                    {
                        Drop(Entry);
                        *Output++ = static_cast<uint8>(Entry >> ENTRY_VALUE_SHIFT);
                        continue;
                    }
                }
            }

            if (Entry & ENTRY_SPECIAL)
            {
                if (!(Entry & ENTRY_STOP))
                {
                    const uint32 IndexBits = (Entry >> ENTRY_CODE_SHIFT) & ENTRY_CODE_MASK;
                    Entry = Literals[(Entry >> ENTRY_VALUE_SHIFT) + ((Buffer >> LITERAL_TABLE_BITS) & ((1u << IndexBits) - 1))];
                    if (Entry & ENTRY_LITERAL)
                    {
                        Drop(Entry);
                        *Output++ = static_cast<uint8>(Entry >> ENTRY_VALUE_SHIFT);
                        continue;
                    }
                }

                if (Entry & ENTRY_STOP)
                {
                    if ((Entry >> ENTRY_VALUE_SHIFT) == 0)
                    {
                        return false;
                    }

                    Drop(Entry);
                    bEnded = true;
                    break;
                }
            }

            const uint32 Length = (Entry >> ENTRY_VALUE_SHIFT) + static_cast<uint32>((Buffer & ((uint64(1) << (Entry & ENTRY_TOTAL_MASK)) - 1)) >> ((Entry >> ENTRY_CODE_SHIFT) & ENTRY_CODE_MASK));
            Drop(Entry);
            Refill();

            Entry = Distances[Buffer & ((1u << DISTANCE_TABLE_BITS) - 1)];
            if (Entry & ENTRY_SPECIAL)
            {
                if (!(Entry & ENTRY_STOP))
                {
                    const uint32 IndexBits = (Entry >> ENTRY_CODE_SHIFT) & ENTRY_CODE_MASK;
                    Entry = Distances[(Entry >> ENTRY_VALUE_SHIFT) + ((Buffer >> DISTANCE_TABLE_BITS) & ((1u << IndexBits) - 1))];
                }

                if (Entry & ENTRY_STOP)
                {
                    return false;
                }
            }

            const uint64 Distance = (Entry >> ENTRY_VALUE_SHIFT) + ((Buffer & ((uint64(1) << (Entry & ENTRY_TOTAL_MASK)) - 1)) >> ((Entry >> ENTRY_CODE_SHIFT) & ENTRY_CODE_MASK));
            Drop(Entry);
            if (Distance > static_cast<uint64>(Output - OutputStart))
            {
                return false;
            }

            CopyMatchFast(Output, Distance, Length);
            Output += Length;
        } while (Input <= InputLast && Output <= OutputLast);

        Bits.Resume(Input, Buffer, Count);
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
        uint32 Entry = Table[Bits.GetBuffer() & ((1u << TableBits) - 1)];
        if ((Entry & (ENTRY_SPECIAL | ENTRY_STOP)) == ENTRY_SPECIAL)
        {
            const uint32 IndexBits = (Entry >> ENTRY_CODE_SHIFT) & ENTRY_CODE_MASK;
            Entry = Table[(Entry >> ENTRY_VALUE_SHIFT) + ((Bits.GetBuffer() >> TableBits) & ((1u << IndexBits) - 1))];
        }

        const uint32 Total = Entry & ENTRY_TOTAL_MASK;
        if (Total > Bits.GetCount() || ((Entry & ENTRY_STOP) && (Entry >> ENTRY_VALUE_SHIFT) == 0))
        {
            return false;
        }

        OutEntry = Entry;
        OutValue = (Entry >> ENTRY_VALUE_SHIFT) + static_cast<uint32>((Bits.GetBuffer() & ((uint64(1) << Total) - 1)) >> ((Entry >> ENTRY_CODE_SHIFT) & ENTRY_CODE_MASK));
        Bits.Drop(Total);
        return true;
    };

    for (;;)
    {
        uint32 Entry = 0;
        uint32 Value = 0;
        if (!Decode(Tables.Literals, LITERAL_TABLE_BITS, Entry, Value))
        {
            return false;
        }

        if (Entry & ENTRY_STOP)
        {
            InOutOutput = Output;
            return true;
        }

        if (Entry & ENTRY_LITERAL)
        {
            if (Output == OutputEnd)
            {
                return false;
            }

            *Output++ = static_cast<uint8>(Value);
            continue;
        }

        const uint32 Length = Value;
        if (!Decode(Tables.Distances, DISTANCE_TABLE_BITS, Entry, Value) || Value > static_cast<uint64>(Output - OutputStart) || Length > static_cast<uint64>(OutputEnd - Output))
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

    FInflateBits Bits(Input, InputSize);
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
            // The rest of the byte is unused
            Bits.AlignToByte();
            if (Bits.GetNumBytesLeft() < 4)
            {
                return false;
            }

            const uint8* const Header     = Bits.GetNext();
            const uint32       Size       = ByteOrder::ReadLittleEndian<uint16>(Header);
            const uint32       Complement = ByteOrder::ReadLittleEndian<uint16>(Header + 2);
            Bits.SkipBytes(4);
            if (Size != (Complement ^ 0xFFFFu) || Size > static_cast<uint64>(Bits.GetNumBytesLeft()) || Size > static_cast<uint64>(End - Next))
            {
                return false;
            }

            if (Size > 0)
            {
                Memory::Memcpy(Next, Bits.GetNext(), Size);
            }

            Bits.SkipBytes(Size);
            Next += Size;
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

    OutConsumed = static_cast<uint64>(Bits.GetNext() - Input) - Bits.GetCount() / 8;
    if (OutWritten)
    {
        *OutWritten = Written;
    }

    return true;
}

// A gzip member's header, whose size it gives, or false for one that isn't
static bool ReadGzipHeader(const uint8* Input, uint64 InputSize, uint64& OutSize)
{
    if (InputSize < GZIP_HEADER_SIZE || Input[0] != 0x1F || Input[1] != 0x8B || Input[2] != ZLIB_METHOD_DEFLATE || (Input[3] & GZIP_FLAG_RESERVED) != 0)
    {
        return false;
    }

    const uint8 Flags    = Input[3];
    uint64      Position = GZIP_HEADER_SIZE;
    if (Flags & GZIP_FLAG_EXTRA)
    {
        if (InputSize - Position < 2)
        {
            return false;
        }

        const uint64 ExtraSize = ByteOrder::ReadLittleEndian<uint16>(Input + Position);
        Position += 2;
        if (ExtraSize > InputSize - Position)
        {
            return false;
        }

        Position += ExtraSize;
    }

    // Each ends with a zero
    for (const uint8 Flag : { GZIP_FLAG_NAME, GZIP_FLAG_COMMENT })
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

    if (Flags & GZIP_FLAG_CHECKSUM)
    {
        if (InputSize - Position < 2 || (CRC32::Generate(Input, Position) & 0xFFFFu) != ByteOrder::ReadLittleEndian<uint16>(Input + Position))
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
    if ((MethodAndInfo & 0x0F) != ZLIB_METHOD_DEFLATE || (MethodAndInfo >> 4) > 7 || ((uint32(MethodAndInfo) << 8) | Flags) % 31 != 0 || (Flags & ZLIB_PRESET_DICTIONARY_BIT) != 0)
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

    if (Adler32(Output, Written) != ByteOrder::ReadBigEndian<uint32>(Input + TrailerOffset))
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
        if (InputSize - Position < GZIP_TRAILER_SIZE || ByteOrder::ReadLittleEndian<uint32>(Input + Position) != CRC32::Generate(Output + Total, Written) ||
            ByteOrder::ReadLittleEndian<uint32>(Input + Position + 4) != static_cast<uint32>(Written))
        {
            return false;
        }

        Position += GZIP_TRAILER_SIZE;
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
        const uint64 Block = Size < ADLER_BLOCK_SIZE ? Size : ADLER_BLOCK_SIZE;
        for (uint64 Index = 0; Index < Block; ++Index)
        {
            A += Bytes[Index];
            B += A;
        }

        A     %= ADLER_MODULUS;
        B     %= ADLER_MODULUS;
        Bytes += Block;
        Size  -= Block;
    }

    return (B << 16) | A;
}
