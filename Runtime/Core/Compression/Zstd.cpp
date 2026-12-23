#include "Core/Compression/MatchCopy.h"
#include "Core/Compression/Zstd.h"
#include "Core/Containers/Array.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"

#include <bit>

// Written from RFC 8878. A frame is blocks of up to 128 KiB, and a compressed one its literals, Huffman-coded as a rule, then sequences: how
// many literals to take, and a match of what came before. A sequence's three numbers are codes with extra bits, the codes coded by FSE,
// whose states each give a symbol and the bits that lead to the next
static constexpr uint32 FRAME_MAGIC           = 0xFD2FB528;
static constexpr uint32 SKIPPABLE_MAGIC       = 0x184D2A50;
static constexpr uint32 SKIPPABLE_MAGIC_MASK  = 0xFFFFFFF0;
static constexpr uint64 MAX_BLOCK_SIZE        = 128 * 1024;
static constexpr uint64 MIN_FOUR_STREAMS_SIZE = 6;
static constexpr uint64 COPY_SLACK            = 32;

static constexpr int32  MAX_HUFFMAN_BITS     = 11;
static constexpr int32  MAX_HUFFMAN_WEIGHTS  = 255;
static constexpr int32  MAX_WEIGHT_LOG       = 6;
static constexpr int32  MAX_STATE_LOG        = 9;
static constexpr int32  MAX_SEQUENCE_SYMBOLS = 53;

enum class EZstdBlock : uint32
{
    Raw = 0,
    RLE,
    Compressed,
    Reserved,
};

enum class EZstdLiterals : uint32
{
    Raw = 0,
    RLE,
    Compressed,

    // Compressed with the Huffman code of the block before
    Treeless,
};

enum class EZstdTable : uint32
{
    Predefined = 0,
    RLE,
    Compressed,
    Repeat,
};

// Lengths' codes past the first ones, which are the lengths themselves, have extra bits that are added to a base
static constexpr uint32 LITERAL_LENGTH_BASE[36] =
{
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 18, 20, 22, 24, 28, 32, 40, 48, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536
};

static constexpr uint8 LITERAL_LENGTH_BITS[36] =
{
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16
};

static constexpr uint32 MATCH_LENGTH_BASE[53] =
{
    3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 37, 39, 41, 43, 47, 51, 59, 67, 83, 99,
    131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539
};

static constexpr uint8 MATCH_LENGTH_BITS[53] =
{
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16
};

// An offset's code is how many bits follow the highest one it has
static constexpr uint32 OFFSET_BASE[32] =
{
    1u << 0,  1u << 1,  1u << 2,  1u << 3,  1u << 4,  1u << 5,  1u << 6,  1u << 7,  1u << 8,  1u << 9,  1u << 10, 1u << 11, 1u << 12, 1u << 13, 1u << 14, 1u << 15,
    1u << 16, 1u << 17, 1u << 18, 1u << 19, 1u << 20, 1u << 21, 1u << 22, 1u << 23, 1u << 24, 1u << 25, 1u << 26, 1u << 27, 1u << 28, 1u << 29, 1u << 30, 1u << 31
};

static constexpr uint8 OFFSET_BITS[32] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31 };

// The states each symbol has in the predefined tables, -1 being one it gets only when all others have theirs
static constexpr int16 PREDEFINED_LITERAL_LENGTHS[36] =
{
    4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1
};

static constexpr int16 PREDEFINED_MATCH_LENGTHS[53] =
{
    1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1
};

static constexpr int16 PREDEFINED_OFFSETS[29] = { 1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1 };

// What one of a sequence's three numbers is coded with
struct FZstdAlphabet
{
    const uint32* Bases;
    const uint8*  ExtraBits;
    int32         NumSymbols;
    int32         MaxLog;
    const int16*  Predefined;
    int32         NumPredefined;
    int32         PredefinedLog;
};

static constexpr FZstdAlphabet LITERAL_LENGTH_ALPHABET = { LITERAL_LENGTH_BASE, LITERAL_LENGTH_BITS, 36, 9, PREDEFINED_LITERAL_LENGTHS, 36, 6 };
static constexpr FZstdAlphabet OFFSET_ALPHABET         = { OFFSET_BASE,        OFFSET_BITS,        32, 8, PREDEFINED_OFFSETS,        29, 5 };
static constexpr FZstdAlphabet MATCH_LENGTH_ALPHABET   = { MATCH_LENGTH_BASE,   MATCH_LENGTH_BITS,   53, 9, PREDEFINED_MATCH_LENGTHS,   53, 6 };

// A state: its symbol's base and extra bits, and the bits added to Next for the state after it
struct FZstdState
{
    uint32 Base;
    uint16 Next;
    uint8  NextBits;
    uint8  ExtraBits;
};

struct FZstdStates
{
    FZstdState States[1 << MAX_STATE_LOG];

    // -1 until a block has made it, which one that repeats it needs
    int32      Log = -1;
};

struct FZstdHuffmanEntry
{
    uint8 Symbol;
    uint8 NumBits;
};

// What a frame's blocks leave for those after them
struct FZstdFrame
{
    FZstdHuffmanEntry Huffman[1 << MAX_HUFFMAN_BITS];
    int32             HuffmanLog = 0;
    FZstdStates       LiteralLengths;
    FZstdStates       Offsets;
    FZstdStates       MatchLengths;
    uint64            LastOffsets[3] = { 1, 4, 8 };
};

struct FZstdLiterals
{
    // Can be read COPY_SLACK past Size
    const uint8* Bytes = nullptr;
    uint64       Size  = 0;
};

// Bits read from their end: they start below the last byte's highest set bit, and each number's highest bit comes first. What's read past
// their start means nothing, and IsOverrun tells
class FZstdBackwardBits
{
public:
    FZstdBackwardBits()
        : Start(nullptr)
        , Next(nullptr)
        , Word(0)
        , Used(0)
    {
    }

    bool Initialize(const uint8* Bytes, uint64 Size)
    {
        if (Size == 0 || Bytes[Size - 1] == 0)
        {
            return false;
        }

        Start = Bytes;
        Used  = 9 - static_cast<uint32>(std::bit_width(static_cast<uint32>(Bytes[Size - 1])));
        if (Size >= sizeof(uint64))
        {
            Next = Bytes + Size - sizeof(uint64);
            Word = LoadWord(Next);
            return true;
        }

        Next  = Bytes;
        Word  = 0;
        Used += static_cast<uint32>(sizeof(uint64) - Size) * 8;
        for (uint64 Index = 0; Index < Size; ++Index)
        {
            Word |= static_cast<uint64>(Bytes[Index]) << (8 * Index);
        }

        return true;
    }

    // Makes 57 bits available, or what's left where that's less
    FORCEINLINE void Fill()
    {
        if (HasWord())
        {
            FillWhole();
        }
        else if (Next > Start)
        {
            const uint32 NumBytes = Math::Min(Used / 8, static_cast<uint32>(Next - Start));
            Next -= NumBytes;
            Used -= NumBytes * 8;
            Word  = LoadWord(Next);
        }
    }

    // Fill where HasWord says there's as much
    FORCEINLINE void FillWhole()
    {
        Next -= Used / 8;
        Used %= 8;
        Word  = LoadWord(Next);
    }

    FORCEINLINE bool HasWord() const
    {
        return Next - Start >= static_cast<int64>(sizeof(uint64));
    }

    FORCEINLINE uint64 Look(uint32 NumBits) const
    {
        return ((Word << (Used & 63)) >> 1) >> (63 - NumBits);
    }

    FORCEINLINE uint32 Read(uint32 NumBits)
    {
        const uint64 Value = Look(NumBits);
        Used += NumBits;
        return static_cast<uint32>(Value);
    }

    FORCEINLINE void Skip(uint32 NumBits)
    {
        Used += NumBits;
    }

    bool IsAtStart() const
    {
        return Next == Start && Used == 64;
    }

    bool IsOverrun() const
    {
        return Used > 64;
    }

private:

    // The word at Next, of whose bits Used have been read from the highest on
    const uint8* Start;
    const uint8* Next;
    uint64       Word;
    uint32       Used;
};

static FORCEINLINE uint64 ReadLittleEndian(const uint8* Bytes, uint64 NumBytes)
{
    uint64 Value = 0;
    for (uint64 Index = 0; Index < NumBytes; ++Index)
    {
        Value |= static_cast<uint64>(Bytes[Index]) << (8 * Index);
    }

    return Value;
}

// XXH64 of a frame's content with the seed 0, whose lower half ends the frame
static uint64 HashContent(const uint8* Bytes, uint64 Size)
{
    constexpr uint64 Prime1 = 0x9E3779B185EBCA87ull;
    constexpr uint64 Prime2 = 0xC2B2AE3D27D4EB4Full;
    constexpr uint64 Prime3 = 0x165667B19E3779F9ull;
    constexpr uint64 Prime4 = 0x85EBCA77C2B2AE63ull;
    constexpr uint64 Prime5 = 0x27D4EB2F165667C5ull;

    const auto Mix = [](uint64 Lane, uint64 Word)
    {
        return std::rotl(Lane + Word * Prime2, 31) * Prime1;
    };

    const uint8* const End  = Bytes + Size;
    uint64             Hash = Prime5;
    if (Size >= 32)
    {
        uint64 Lanes[4] = { Prime1 + Prime2, Prime2, 0, 0ull - Prime1 };
        for (; End - Bytes >= 32; Bytes += 32)
        {
            Lanes[0] = Mix(Lanes[0], LoadWord(Bytes));
            Lanes[1] = Mix(Lanes[1], LoadWord(Bytes + 8));
            Lanes[2] = Mix(Lanes[2], LoadWord(Bytes + 16));
            Lanes[3] = Mix(Lanes[3], LoadWord(Bytes + 24));
        }

        Hash = std::rotl(Lanes[0], 1) + std::rotl(Lanes[1], 7) + std::rotl(Lanes[2], 12) + std::rotl(Lanes[3], 18);
        for (const uint64 Lane : Lanes)
        {
            Hash = (Hash ^ Mix(0, Lane)) * Prime1 + Prime4;
        }
    }

    Hash += Size;
    for (; End - Bytes >= 8; Bytes += 8)
    {
        Hash = std::rotl(Hash ^ Mix(0, LoadWord(Bytes)), 27) * Prime1 + Prime4;
    }

    if (End - Bytes >= 4)
    {
        Hash   = std::rotl(Hash ^ (static_cast<uint64>(ReadLittleEndian(Bytes, 4)) * Prime1), 23) * Prime2 + Prime3;
        Bytes += 4;
    }

    for (; Bytes < End; ++Bytes)
    {
        Hash = std::rotl(Hash ^ (*Bytes * Prime5), 11) * Prime1;
    }

    Hash = (Hash ^ (Hash >> 33)) * Prime2;
    Hash = (Hash ^ (Hash >> 29)) * Prime3;
    return Hash ^ (Hash >> 32);
}

/**
 * Reads how many of an FSE table's 2^OutLog states each symbol has, -1 for one that has a state only once all others have theirs. A count
 * takes as many bits as what's left of the states needs, and a 0 is followed by how many more there are
 */
static bool ReadStateCounts(const uint8* Input, uint64 InputSize, int32 MaxLog, int32 MaxSymbols, int16* OutCounts, int32& OutNumSymbols, int32& OutLog, uint64& OutSize)
{
    uint64     Position = 0;
    const auto Look     = [&](uint32 NumBits)
    {
        uint32 Bits = 0;
        for (uint64 Index = 0; Index < 3 && Position / 8 + Index < InputSize; ++Index)
        {
            Bits |= static_cast<uint32>(Input[Position / 8 + Index]) << (8 * Index);
        }

        return static_cast<int32>((Bits >> (Position % 8)) & ((1u << NumBits) - 1));
    };

    OutLog    = Look(4) + 5;
    Position += 4;
    if (OutLog > MaxLog)
    {
        return false;
    }

    int32 Left       = 1 << OutLog;
    int32 NumSymbols = 0;
    while (Left > 0)
    {
        if (NumSymbols == MaxSymbols)
        {
            return false;
        }

        // Of the 2^NumBits values only Left + 2 are needed, so the lowest take a bit less
        const uint32 NumBits  = static_cast<uint32>(std::bit_width(static_cast<uint32>(Left + 1)));
        const int32  NumShort = (1 << NumBits) - 2 - Left;
        const int32  LowMask  = (1 << (NumBits - 1)) - 1;
        int32        Value    = Look(NumBits);
        if ((Value & LowMask) < NumShort)
        {
            Value    &= LowMask;
            Position += NumBits - 1;
        }
        else
        {
            Value    -= Value > LowMask ? NumShort : 0;
            Position += NumBits;
        }

        const int32 Count = Value - 1;
        Left                   -= Count < 0 ? 1 : Count;
        OutCounts[NumSymbols++] = static_cast<int16>(Count);
        if (Count == 0)
        {
            int32 NumZeros = 3;
            while (NumZeros == 3)
            {
                NumZeros  = Look(2);
                Position += 2;
                if (NumZeros > MaxSymbols - NumSymbols)
                {
                    return false;
                }

                for (int32 Index = 0; Index < NumZeros; ++Index)
                {
                    OutCounts[NumSymbols++] = 0;
                }
            }
        }
    }

    OutNumSymbols = NumSymbols;
    OutSize       = (Position + 7) / 8;
    return OutSize <= InputSize;
}

// Makes the states of a table from how many each symbol has. Bases and ExtraBits are the symbols', which without them are their own bases
static void MakeStates(const int16* Counts, int32 NumSymbols, int32 Log, const uint32* Bases, const uint8* ExtraBits, FZstdState* OutStates)
{
    const int32 NumStates = 1 << Log;
    uint8       Symbols[1 << MAX_STATE_LOG];
    uint16      Nexts[MAX_SEQUENCE_SYMBOLS];
    int32       Last = NumStates - 1;
    for (int32 Symbol = 0; Symbol < NumSymbols; ++Symbol)
    {
        Nexts[Symbol] = static_cast<uint16>(Counts[Symbol]);
        if (Counts[Symbol] < 0)
        {
            Nexts[Symbol]   = 1;
            Symbols[Last--] = static_cast<uint8>(Symbol);
        }
    }

    // The others' states are spread over the rest
    const int32 Step     = (NumStates >> 1) + (NumStates >> 3) + 3;
    int32       Position = 0;
    for (int32 Symbol = 0; Symbol < NumSymbols; ++Symbol)
    {
        for (int32 Index = 0; Index < Counts[Symbol]; ++Index)
        {
            Symbols[Position] = static_cast<uint8>(Symbol);
            do
            {
                Position = (Position + Step) & (NumStates - 1);
            } while (Position > Last);
        }
    }

    // A symbol's states share out all states to come after, those of the lower half of what they'd be numbered with a bit more
    for (int32 Index = 0; Index < NumStates; ++Index)
    {
        const uint8  Symbol   = Symbols[Index];
        const uint32 Number   = Nexts[Symbol]++;
        const uint32 NextBits = static_cast<uint32>(Log + 1 - std::bit_width(Number));

        FZstdState& State = OutStates[Index];
        State.Base      = Bases ? Bases[Symbol] : Symbol;
        State.Next      = static_cast<uint16>((Number << NextBits) - static_cast<uint32>(NumStates));
        State.NextBits  = static_cast<uint8>(NextBits);
        State.ExtraBits = ExtraBits ? ExtraBits[Symbol] : uint8(0);
    }
}

// The weights of a Huffman code's symbols, coded with FSE: two states take turns until the bits run out, and the other's symbol is the last
static bool ReadWeights(const uint8* Input, uint64 InputSize, uint8* OutWeights, int32& OutNumWeights)
{
    int16  Counts[MAX_HUFFMAN_BITS + 1];
    int32  NumSymbols = 0;
    int32  Log        = 0;
    uint64 Size       = 0;
    if (!ReadStateCounts(Input, InputSize, MAX_WEIGHT_LOG, MAX_HUFFMAN_BITS + 1, Counts, NumSymbols, Log, Size))
    {
        return false;
    }

    FZstdState States[1 << MAX_WEIGHT_LOG];
    MakeStates(Counts, NumSymbols, Log, nullptr, nullptr, States);

    FZstdBackwardBits Bits;
    if (!Bits.Initialize(Input + Size, InputSize - Size))
    {
        return false;
    }

    const FZstdState* Current = States + Bits.Read(static_cast<uint32>(Log));
    const FZstdState* Other   = States + Bits.Read(static_cast<uint32>(Log));
    Bits.Fill();

    int32 NumWeights = 0;
    while (!Bits.IsOverrun())
    {
        if (NumWeights + 2 > MAX_HUFFMAN_WEIGHTS)
        {
            return false;
        }

        OutWeights[NumWeights++] = static_cast<uint8>(Current->Base);

        const FZstdState* const After = States + Current->Next + Bits.Read(Current->NextBits);
        Bits.Fill();
        Current = Other;
        Other   = After;
    }

    // An overrun in the two states themselves leaves none
    if (NumWeights == 0)
    {
        return false;
    }

    OutWeights[NumWeights++] = static_cast<uint8>(Current->Base);
    OutNumWeights            = NumWeights;
    return true;
}

// Reads a Huffman code: each symbol's weight, 0 for those it leaves out, but the last one's, which is what fills the code up. A weight more
// is a bit less, and 1 the longest codes', which are the first
static bool ReadHuffmanTable(const uint8* Input, uint64 InputSize, FZstdFrame& Frame, uint64& OutSize)
{
    if (InputSize == 0)
    {
        return false;
    }

    // A byte below 128 is the size the weights take, and one from there on 127 more than how many there are, four bits each
    uint8       Weights[MAX_HUFFMAN_WEIGHTS + 1];
    int32       NumWeights = 0;
    const int32 Header     = Input[0];
    if (Header < 128)
    {
        OutSize = 1 + static_cast<uint64>(Header);
        if (OutSize > InputSize || !ReadWeights(Input + 1, static_cast<uint64>(Header), Weights, NumWeights))
        {
            return false;
        }
    }
    else
    {
        NumWeights = Header - 127;
        OutSize    = 1 + static_cast<uint64>(NumWeights + 1) / 2;
        if (OutSize > InputSize)
        {
            return false;
        }

        for (int32 Index = 0; Index < NumWeights; ++Index)
        {
            const uint8 Pair = Input[1 + Index / 2];
            Weights[Index] = Index % 2 == 0 ? Pair >> 4 : Pair & 0xF;
        }
    }

    int32 WeightCounts[MAX_HUFFMAN_BITS + 1] = {};
    int32 Sum                                = 0;
    for (int32 Index = 0; Index < NumWeights; ++Index)
    {
        if (Weights[Index] > MAX_HUFFMAN_BITS)
        {
            return false;
        }

        WeightCounts[Weights[Index]]++;
        Sum += (1 << Weights[Index]) >> 1;
    }

    const int32 Log  = std::bit_width(static_cast<uint32>(Sum));
    const int32 Rest = (1 << Log) - Sum;
    if (Log > MAX_HUFFMAN_BITS || !std::has_single_bit(static_cast<uint32>(Rest)))
    {
        return false;
    }

    const int32 LastWeight = std::bit_width(static_cast<uint32>(Rest));
    Weights[NumWeights++]  = static_cast<uint8>(LastWeight);
    WeightCounts[LastWeight]++;

    // Two codes at least are the longest, which a code without symbols doesn't have either
    if (WeightCounts[1] < 2)
    {
        return false;
    }

    int32 Starts[MAX_HUFFMAN_BITS + 1];
    int32 Start = 0;
    for (int32 Weight = 1; Weight <= Log; ++Weight)
    {
        Starts[Weight] = Start;
        Start         += WeightCounts[Weight] << (Weight - 1);
    }

    for (int32 Symbol = 0; Symbol < NumWeights; ++Symbol)
    {
        const int32 Weight = Weights[Symbol];
        if (Weight == 0)
        {
            continue;
        }

        const FZstdHuffmanEntry Entry = { static_cast<uint8>(Symbol), static_cast<uint8>(Log + 1 - Weight) };
        const int32             End   = Starts[Weight] + (1 << (Weight - 1));
        for (int32& Index = Starts[Weight]; Index < End; ++Index)
        {
            Frame.Huffman[Index] = Entry;
        }
    }

    Frame.HuffmanLog = Log;
    return true;
}

static FORCEINLINE uint8 DecodeHuffman(FZstdBackwardBits& Bits, const FZstdHuffmanEntry* Table, uint32 Log)
{
    const FZstdHuffmanEntry Entry = Table[Bits.Look(Log)];
    Bits.Skip(Entry.NumBits);
    return Entry.Symbol;
}

// Decodes the rest of a stream, which has to end where its output does
static bool FinishHuffmanStream(FZstdBackwardBits& Bits, const FZstdHuffmanEntry* Table, uint32 Log, uint8* Output, const uint8* OutputEnd)
{
    for (; Bits.HasWord() && OutputEnd - Output >= 5; Output += 5)
    {
        Bits.FillWhole();
        Output[0] = DecodeHuffman(Bits, Table, Log);
        Output[1] = DecodeHuffman(Bits, Table, Log);
        Output[2] = DecodeHuffman(Bits, Table, Log);
        Output[3] = DecodeHuffman(Bits, Table, Log);
        Output[4] = DecodeHuffman(Bits, Table, Log);
    }

    for (; Output < OutputEnd; ++Output)
    {
        Bits.Fill();
        *Output = DecodeHuffman(Bits, Table, Log);
        if (Bits.IsOverrun())
        {
            return false;
        }
    }

    return Bits.IsAtStart();
}

static bool DecodeOneStream(const FZstdFrame& Frame, const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize)
{
    FZstdBackwardBits Bits;
    return Bits.Initialize(Input, InputSize) && FinishHuffmanStream(Bits, Frame.Huffman, static_cast<uint32>(Frame.HuffmanLog), Output, Output + OutputSize);
}

// Four streams of a quarter of the literals each, the last what's left, after the sizes of the first three
static bool DecodeFourStreams(const FZstdFrame& Frame, const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize)
{
    if (InputSize < 6 || OutputSize < MIN_FOUR_STREAMS_SIZE)
    {
        return false;
    }

    const uint64 SegmentSize = (OutputSize + 3) / 4;
    uint64       Position    = 6;

    FZstdBackwardBits Streams[4];
    uint8*            Outputs[4];
    for (uint64 Index = 0; Index < 4; ++Index)
    {
        const uint64 Size = Index < 3 ? ReadLittleEndian(Input + Index * 2, 2) : InputSize - Position;
        if (Size > InputSize - Position || !Streams[Index].Initialize(Input + Position, Size))
        {
            return false;
        }

        Position      += Size;
        Outputs[Index] = Output + Index * SegmentSize;
    }

    // Five codes of 11 bits at most from each for one fill. As the last has the least, none of the others ends before it
    const FZstdHuffmanEntry* const Table     = Frame.Huffman;
    const uint32                   Log       = static_cast<uint32>(Frame.HuffmanLog);
    const uint8* const             OutputEnd = Output + OutputSize;
    while (Streams[0].HasWord() && Streams[1].HasWord() && Streams[2].HasWord() && Streams[3].HasWord() && OutputEnd - Outputs[3] >= 5)
    {
        for (int32 Index = 0; Index < 4; ++Index)
        {
            Streams[Index].FillWhole();
        }

        for (int32 Code = 0; Code < 5; ++Code)
        {
            *Outputs[0]++ = DecodeHuffman(Streams[0], Table, Log);
            *Outputs[1]++ = DecodeHuffman(Streams[1], Table, Log);
            *Outputs[2]++ = DecodeHuffman(Streams[2], Table, Log);
            *Outputs[3]++ = DecodeHuffman(Streams[3], Table, Log);
        }
    }

    for (uint64 Index = 0; Index < 4; ++Index)
    {
        if (!FinishHuffmanStream(Streams[Index], Table, Log, Outputs[Index], Index < 3 ? Output + (Index + 1) * SegmentSize : OutputEnd))
        {
            return false;
        }
    }

    return true;
}

// Reads a block's literals, which may be Buffer's or Input's own, and gives the bytes they take. MaxSize bounds how many there are
static bool ReadLiterals(FZstdFrame& Frame, const uint8* Input, uint64 InputSize, const uint8* ReadableEnd, uint64 MaxSize, uint8* Buffer, FZstdLiterals& OutLiterals, uint64& OutSize)
{
    if (InputSize == 0)
    {
        return false;
    }

    const EZstdLiterals Type   = static_cast<EZstdLiterals>(Input[0] & 3);
    const uint32        Format = (Input[0] >> 2) & 3;
    if (Type == EZstdLiterals::Raw || Type == EZstdLiterals::RLE)
    {
        const uint64 HeaderSize = Format == 1 ? 2 : Format == 3 ? 3 : 1;
        if (HeaderSize > InputSize)
        {
            return false;
        }

        const uint64 Size   = ReadLittleEndian(Input, HeaderSize) >> (HeaderSize == 1 ? 3 : 4);
        const uint64 Stored = Type == EZstdLiterals::Raw ? Size : 1;
        if (Size > MaxSize || Stored > InputSize - HeaderSize)
        {
            return false;
        }

        const uint8* Bytes = Input + HeaderSize;
        if (Type == EZstdLiterals::RLE)
        {
            Memory::Memset(Buffer, *Bytes, Size);
            Bytes = Buffer;
        }
        else if (static_cast<uint64>(ReadableEnd - Bytes) < Size + COPY_SLACK)
        {
            Memory::Memcpy(Buffer, Bytes, Size);
            Bytes = Buffer;
        }

        OutLiterals = FZstdLiterals{ Bytes, Size };
        OutSize     = HeaderSize + Stored;
        return true;
    }

    // The sizes before and after they're decoded, 10, 14 or 18 bits each
    const uint64 HeaderSize = Format < 2 ? 3 : Format + 2;
    const uint32 SizeBits   = Format < 2 ? 10 : Format * 4 + 6;
    if (HeaderSize > InputSize)
    {
        return false;
    }

    const uint64 Header   = ReadLittleEndian(Input, HeaderSize) >> 4;
    const uint64 Size     = Header & ((1ull << SizeBits) - 1);
    uint64       CodeSize = Header >> SizeBits;
    if (Size > MaxSize || CodeSize > InputSize - HeaderSize)
    {
        return false;
    }

    OutLiterals = FZstdLiterals{ Buffer, Size };
    OutSize     = HeaderSize + CodeSize;

    const uint8* Codes = Input + HeaderSize;
    if (Type == EZstdLiterals::Compressed)
    {
        uint64 TableSize = 0;
        if (!ReadHuffmanTable(Codes, CodeSize, Frame, TableSize))
        {
            return false;
        }

        Codes    += TableSize;
        CodeSize -= TableSize;
    }
    else if (Frame.HuffmanLog == 0)
    {
        return false;
    }

    return Format == 0 ? DecodeOneStream(Frame, Codes, CodeSize, Buffer, Size) : DecodeFourStreams(Frame, Codes, CodeSize, Buffer, Size);
}

static bool ReadSequenceStates(EZstdTable Type, const FZstdAlphabet& Alphabet, const uint8* Input, uint64 InputSize, uint64& InOutPosition, FZstdStates& InOutStates)
{
    if (Type == EZstdTable::Repeat)
    {
        return InOutStates.Log >= 0;
    }

    if (Type == EZstdTable::Predefined)
    {
        MakeStates(Alphabet.Predefined, Alphabet.NumPredefined, Alphabet.PredefinedLog, Alphabet.Bases, Alphabet.ExtraBits, InOutStates.States);
        InOutStates.Log = Alphabet.PredefinedLog;
        return true;
    }

    if (Type == EZstdTable::RLE)
    {
        if (InOutPosition == InputSize || Input[InOutPosition] >= Alphabet.NumSymbols)
        {
            return false;
        }

        const uint8 Symbol = Input[InOutPosition++];
        InOutStates.States[0] = FZstdState{ Alphabet.Bases[Symbol], 0, 0, Alphabet.ExtraBits[Symbol] };
        InOutStates.Log       = 0;
        return true;
    }

    int16  Counts[MAX_SEQUENCE_SYMBOLS];
    int32  NumSymbols = 0;
    int32  Log        = 0;
    uint64 Size       = 0;
    if (!ReadStateCounts(Input + InOutPosition, InputSize - InOutPosition, Alphabet.MaxLog, Alphabet.NumSymbols, Counts, NumSymbols, Log, Size))
    {
        return false;
    }

    MakeStates(Counts, NumSymbols, Log, Alphabet.Bases, Alphabet.ExtraBits, InOutStates.States);
    InOutStates.Log = Log;
    InOutPosition  += Size;
    return true;
}

/**
 * Decodes a compressed block's sequences, copying the literals and matches they're of, and the literals left after them. Matches are of what
 * the frame has decoded from FrameStart on. The block mustn't pass BlockEnd, and what's before OutputEnd can be written past it
 */
static bool DecodeSequences(FZstdFrame& Frame, const uint8* Input, uint64 InputSize, const FZstdLiterals& Literals, const uint8* FrameStart, uint8*& InOutOutput, const uint8* BlockEnd, const uint8* OutputEnd)
{
    if (InputSize == 0)
    {
        return false;
    }

    // One byte below 128, two with the first of 128 or more, or three where that's 255
    uint64 Position     = 1;
    uint64 NumSequences = Input[0];
    if (NumSequences >= 128)
    {
        Position = NumSequences == 255 ? 3 : 2;
        if (Position > InputSize)
        {
            return false;
        }

        NumSequences = NumSequences == 255 ? ReadLittleEndian(Input + 1, 2) + 0x7F00 : ((NumSequences - 128) << 8) + Input[1];
    }

    uint8*             Output      = InOutOutput;
    const uint8*       Literal     = Literals.Bytes;
    const uint8* const LiteralsEnd = Literals.Bytes + Literals.Size;
    if (NumSequences > 0)
    {
        if (Position == InputSize)
        {
            return false;
        }

        const uint8 Types = Input[Position++];
        if ((Types & 3) != 0 ||
            !ReadSequenceStates(static_cast<EZstdTable>(Types >> 6), LITERAL_LENGTH_ALPHABET, Input, InputSize, Position, Frame.LiteralLengths) ||
            !ReadSequenceStates(static_cast<EZstdTable>((Types >> 4) & 3), OFFSET_ALPHABET, Input, InputSize, Position, Frame.Offsets) ||
            !ReadSequenceStates(static_cast<EZstdTable>((Types >> 2) & 3), MATCH_LENGTH_ALPHABET, Input, InputSize, Position, Frame.MatchLengths))
        {
            return false;
        }

        FZstdBackwardBits Bits;
        if (!Bits.Initialize(Input + Position, InputSize - Position))
        {
            return false;
        }

        const FZstdState* LengthState = Frame.LiteralLengths.States + Bits.Read(static_cast<uint32>(Frame.LiteralLengths.Log));
        const FZstdState* OffsetState = Frame.Offsets.States + Bits.Read(static_cast<uint32>(Frame.Offsets.Log));
        const FZstdState* MatchState  = Frame.MatchLengths.States + Bits.Read(static_cast<uint32>(Frame.MatchLengths.Log));

        uint64* const LastOffsets = Frame.LastOffsets;
        while (true)
        {
            // A fill has all a sequence takes, unless its extra bits are more than 31, as the next states take 26 at most
            Bits.Fill();
            const bool   bManyBits     = LengthState->ExtraBits + OffsetState->ExtraBits + MatchState->ExtraBits > 31;
            const uint64 OffsetValue   = static_cast<uint64>(OffsetState->Base) + Bits.Read(OffsetState->ExtraBits);
            if (bManyBits)
            {
                Bits.Fill();
            }

            const uint64 MatchLength   = static_cast<uint64>(MatchState->Base) + Bits.Read(MatchState->ExtraBits);
            const uint64 LiteralLength = static_cast<uint64>(LengthState->Base) + Bits.Read(LengthState->ExtraBits);
            if (Bits.IsOverrun())
            {
                return false;
            }

            // Offsets of 1 to 3 are the last ones again, or without literals before them the second, the third and the last less one
            uint64 Offset = OffsetValue - 3;
            if (OffsetValue > 3)
            {
                LastOffsets[2] = LastOffsets[1];
                LastOffsets[1] = LastOffsets[0];
                LastOffsets[0] = Offset;
            }
            else
            {
                const uint64 Which = OffsetValue - (LiteralLength == 0 ? 0 : 1);
                Offset = Which == 3 ? LastOffsets[0] - 1 : LastOffsets[Which];
                if (Which > 0)
                {
                    LastOffsets[2] = Which == 1 ? LastOffsets[2] : LastOffsets[1];
                    LastOffsets[1] = LastOffsets[0];
                    LastOffsets[0] = Offset;
                }
            }

            if (LiteralLength > static_cast<uint64>(LiteralsEnd - Literal) || LiteralLength + MatchLength > static_cast<uint64>(BlockEnd - Output) ||
                Offset == 0 || Offset > static_cast<uint64>(Output - FrameStart) + LiteralLength)
            {
                return false;
            }

            if (static_cast<uint64>(OutputEnd - Output) >= LiteralLength + MatchLength + COPY_SLACK)
            {
                CopyBytesFast(Output, Literal, LiteralLength);
                Output += LiteralLength;
                CopyMatchFast(Output, Offset, MatchLength);
                Output += MatchLength;
            }
            else
            {
                Memory::Memcpy(Output, Literal, LiteralLength);
                Output += LiteralLength;
                for (const uint8* const MatchEnd = Output + MatchLength; Output < MatchEnd; ++Output)
                {
                    *Output = *(Output - Offset);
                }
            }

            Literal += LiteralLength;
            if (--NumSequences == 0)
            {
                break;
            }

            if (bManyBits)
            {
                Bits.Fill();
            }

            LengthState = Frame.LiteralLengths.States + LengthState->Next + Bits.Read(LengthState->NextBits);
            MatchState  = Frame.MatchLengths.States + MatchState->Next + Bits.Read(MatchState->NextBits);
            OffsetState = Frame.Offsets.States + OffsetState->Next + Bits.Read(OffsetState->NextBits);
        }

        if (!Bits.IsAtStart())
        {
            return false;
        }
    }
    else if (Position != InputSize)
    {
        return false;
    }

    const uint64 NumLeft = static_cast<uint64>(LiteralsEnd - Literal);
    if (NumLeft > static_cast<uint64>(BlockEnd - Output))
    {
        return false;
    }

    Memory::Memcpy(Output, Literal, NumLeft);
    InOutOutput = Output + NumLeft;
    return true;
}

// Decodes the frame at InOutPosition, whose content goes from InOutWritten on, and leaves both after it
static bool DecodeFrame(FZstdFrame& Frame, const uint8* Input, uint64 InputSize, uint64& InOutPosition, uint8* Output, uint64 OutputCapacity, uint64& InOutWritten, uint8* LiteralsBuffer, FString& OutError)
{
    uint64 Position = InOutPosition + 4;
    if (Position == InputSize)
    {
        OutError = TEXT("a Zstandard frame ends in its header");
        return false;
    }

    const uint8  Descriptor        = Input[Position++];
    const uint32 SizeFlag          = Descriptor >> 6;
    const bool   bSingleSegment    = (Descriptor & 0x20) != 0;
    const bool   bChecksum         = (Descriptor & 0x04) != 0;
    const uint32 DictionaryFlag    = Descriptor & 3;
    const uint64 WindowSizeBytes   = bSingleSegment ? 0 : 1;
    const uint64 DictionaryBytes   = DictionaryFlag == 3 ? 4 : DictionaryFlag;
    const uint64 ContentSizeBytes  = SizeFlag != 0 ? 1ull << SizeFlag : bSingleSegment ? 1 : 0;
    if ((Descriptor & 0x08) != 0)
    {
        OutError = TEXT("a Zstandard frame's header has its reserved bit set");
        return false;
    }

    if (WindowSizeBytes + DictionaryBytes + ContentSizeBytes > InputSize - Position)
    {
        OutError = TEXT("a Zstandard frame ends in its header");
        return false;
    }

    // Everything decoded stays in Output, so of the window only that it bounds a block counts
    uint64 WindowSize = 0;
    if (!bSingleSegment)
    {
        const uint64 Base = 1ull << (10 + (Input[Position] >> 3));
        WindowSize = Base + Base / 8 * (Input[Position] & 7);
        Position++;
    }

    const uint64 Dictionary = ReadLittleEndian(Input + Position, DictionaryBytes);
    Position += DictionaryBytes;
    if (Dictionary != 0)
    {
        OutError = FString::Printf(TEXT("a Zstandard frame needs the dictionary %u, and none are supported"), static_cast<uint32>(Dictionary));
        return false;
    }

    // A size of two bytes is 256 more than they say
    const uint64 ContentSize = ReadLittleEndian(Input + Position, ContentSizeBytes) + (ContentSizeBytes == 2 ? 256 : 0);
    Position  += ContentSizeBytes;
    WindowSize = bSingleSegment ? ContentSize : WindowSize;
    if (ContentSizeBytes > 0 && ContentSize > OutputCapacity - InOutWritten)
    {
        OutError = FString::Printf(TEXT("a Zstandard frame holds %llu bytes, more than there's room for"), ContentSize);
        return false;
    }

    const uint64       BlockSizeLimit = Math::Min(WindowSize, MAX_BLOCK_SIZE);
    uint8* const       FrameStart     = Output + InOutWritten;
    const uint8* const OutputEnd      = Output + OutputCapacity;
    uint8*             Next           = FrameStart;
    bool               bLast          = false;
    for (int32 Block = 0; !bLast; ++Block)
    {
        if (InputSize - Position < 3)
        {
            OutError = FString::Printf(TEXT("a Zstandard frame ends before its block %d"), Block);
            return false;
        }

        const uint64     Header = ReadLittleEndian(Input + Position, 3);
        const EZstdBlock Type   = static_cast<EZstdBlock>((Header >> 1) & 3);
        const uint64     Size   = Header >> 3;
        const uint64     Stored = Type == EZstdBlock::RLE ? 1 : Size;
        const uint64     Room   = Math::Min(static_cast<uint64>(OutputEnd - Next), BlockSizeLimit);
        bLast     = (Header & 1) != 0;
        Position += 3;
        if (Type == EZstdBlock::Reserved || Size > BlockSizeLimit || Stored > InputSize - Position || (Type != EZstdBlock::Compressed && Size > Room))
        {
            OutError = FString::Printf(TEXT("a Zstandard frame's block %d is of an unknown type, or larger than it can be"), Block);
            return false;
        }

        const uint8* const Bytes = Input + Position;
        if (Type == EZstdBlock::Raw)
        {
            Memory::Memcpy(Next, Bytes, Size);
            Next += Size;
        }
        else if (Type == EZstdBlock::RLE)
        {
            Memory::Memset(Next, *Bytes, Size);
            Next += Size;
        }
        else
        {
            FZstdLiterals Literals;
            uint64        LiteralsSize = 0;
            if (!ReadLiterals(Frame, Bytes, Size, Input + InputSize, Room, LiteralsBuffer, Literals, LiteralsSize))
            {
                OutError = FString::Printf(TEXT("the literals of a Zstandard frame's block %d don't decode"), Block);
                return false;
            }

            if (!DecodeSequences(Frame, Bytes + LiteralsSize, Size - LiteralsSize, Literals, FrameStart, Next, Next + Room, OutputEnd))
            {
                OutError = FString::Printf(TEXT("the sequences of a Zstandard frame's block %d don't decode"), Block);
                return false;
            }
        }

        Position += Stored;
    }

    const uint64 Written = static_cast<uint64>(Next - FrameStart);
    if (ContentSizeBytes > 0 && Written != ContentSize)
    {
        OutError = FString::Printf(TEXT("a Zstandard frame holds %llu bytes, not the %llu its header has"), Written, ContentSize);
        return false;
    }

    if (bChecksum)
    {
        if (InputSize - Position < 4 || ReadLittleEndian(Input + Position, 4) != (HashContent(FrameStart, Written) & 0xFFFFFFFFull))
        {
            OutError = TEXT("a Zstandard frame's checksum doesn't match its content");
            return false;
        }

        Position += 4;
    }

    InOutPosition = Position;
    InOutWritten += Written;
    return true;
}

bool Zstd::Decompress(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputCapacity, uint64& OutWritten, FString& OutError)
{
    // What a block's literals are decoded into, which are no more than it holds
    TArray64<uint8> LiteralsBuffer;
    uint64          Position = 0;
    uint64          Written  = 0;
    while (Position < InputSize)
    {
        const uint64 Left  = InputSize - Position;
        const uint32 Magic = Left < 4 ? 0 : static_cast<uint32>(ReadLittleEndian(Input + Position, 4));
        if ((Magic & SKIPPABLE_MAGIC_MASK) == SKIPPABLE_MAGIC)
        {
            const uint64 Size = Left < 8 ? Left : ReadLittleEndian(Input + Position + 4, 4);
            if (Size > Left - Math::Min<uint64>(Left, 8))
            {
                OutError = TEXT("a skippable Zstandard frame runs past the data");
                return false;
            }

            Position += 8 + Size;
            continue;
        }

        if (Magic != FRAME_MAGIC)
        {
            OutError = TEXT("the data isn't a Zstandard frame");
            return false;
        }

        if (LiteralsBuffer.IsEmpty())
        {
            LiteralsBuffer.Resize(static_cast<int64>(Math::Min(OutputCapacity, MAX_BLOCK_SIZE) + COPY_SLACK));
        }

        FZstdFrame Frame;
        if (!DecodeFrame(Frame, Input, InputSize, Position, Output, OutputCapacity, Written, LiteralsBuffer.Data(), OutError))
        {
            return false;
        }
    }

    OutWritten = Written;
    return true;
}
