#include "Core/Compression/Deflate.h"
#include "Core/Compression/DeflateTables.h"
#include "Core/Compression/Inflate.h"
#include "Core/Math/Math.h"
#include "Core/Misc/FrameProfiler.h"

// The compressor's search: how far back it goes, positions by a hash of the three bytes at them, and how many earlier ones a match is looked
// for at
static constexpr uint64 DEFLATE_WINDOW_SIZE      = 32768;
static constexpr int32  DEFLATE_HASH_BITS        = 15;
static constexpr int32  DEFLATE_MAX_CHAIN_LENGTH = 32;

// DEFLATE's bits, the first in each byte's lowest
class FDeflateBits
{
public:
    explicit FDeflateBits(TArray64<uint8>& InOutput)
        : Output(InOutput)
        , Bits(0)
        , NumBits(0)
    {
    }

    void Write(uint32 Value, int32 Count)
    {
        Bits    |= static_cast<uint64>(Value) << NumBits;
        NumBits += Count;
        while (NumBits >= 8)
        {
            Output.Add(static_cast<uint8>(Bits));
            Bits   >>= 8;
            NumBits -= 8;
        }
    }

    // A code goes out from its highest bit
    void WriteCode(uint32 Code, int32 Count)
    {
        uint32 Reversed = 0;
        for (int32 Bit = 0; Bit < Count; ++Bit)
        {
            Reversed |= ((Code >> Bit) & 1u) << (Count - 1 - Bit);
        }

        Write(Reversed, Count);
    }

    // RFC 1951's fixed codes: 8 bits for 0 to 143 and 280 to 287, 9 for 144 to 255, 7 for 256 to 279
    void WriteFixedSymbol(int32 Symbol)
    {
        if (Symbol < 144)
        {
            WriteCode(0x30u + Symbol, 8);
        }
        else if (Symbol < DEFLATE_END_OF_BLOCK)
        {
            WriteCode(0x190u + (Symbol - 144), 9);
        }
        else if (Symbol < 280)
        {
            WriteCode(static_cast<uint32>(Symbol - DEFLATE_END_OF_BLOCK), 7);
        }
        else
        {
            WriteCode(0xC0u + (Symbol - 280), 8);
        }
    }

    void WriteFixedMatch(int32 Length, int32 Distance)
    {
        int32 LengthCode = DEFLATE_LENGTH_CODES - 1;
        while (DEFLATE_LENGTH_BASE[LengthCode] > Length)
        {
            --LengthCode;
        }

        int32 DistanceCode = DEFLATE_DISTANCE_CODES - 1;
        while (DEFLATE_DISTANCE_BASE[DistanceCode] > Distance)
        {
            --DistanceCode;
        }

        WriteFixedSymbol(DEFLATE_FIRST_LENGTH + LengthCode);
        Write(static_cast<uint32>(Length - DEFLATE_LENGTH_BASE[LengthCode]), DEFLATE_LENGTH_EXTRA_BITS[LengthCode]);
        WriteCode(static_cast<uint32>(DistanceCode), 5);
        Write(static_cast<uint32>(Distance - DEFLATE_DISTANCE_BASE[DistanceCode]), DEFLATE_DISTANCE_EXTRA_BITS[DistanceCode]);
    }

    void Flush()
    {
        if (NumBits > 0)
        {
            Write(0, 8 - NumBits);
        }
    }

private:
    TArray64<uint8>& Output;
    uint64           Bits;
    int32            NumBits;
};

// Earlier positions with the same three bytes, the latest first. Each position links to the one before it, for as many as the window holds
class FDeflateMatcher
{
public:
    FDeflateMatcher(const uint8* InInput, uint64 InSize)
        : Input(InInput)
        , Size(InSize)
    {
        Heads.Reset(1 << DEFLATE_HASH_BITS, NoPosition);
        Previous.Reset(static_cast<int32>(DEFLATE_WINDOW_SIZE), NoPosition);
    }

    void Insert(uint64 Position)
    {
        if (Position + DEFLATE_MIN_MATCH <= Size)
        {
            uint64& Head = Heads[GetHash(Position)];
            Previous[static_cast<int32>(Position % DEFLATE_WINDOW_SIZE)] = Head;
            Head = Position;
        }
    }

    // The longest match for the bytes at Position, not inserted yet, the nearest of equally long ones; 0 without one
    int32 Find(uint64 Position, int32& OutDistance) const
    {
        if (Position + DEFLATE_MIN_MATCH > Size)
        {
            return 0;
        }

        const int32 Limit     = static_cast<int32>(Math::Min<uint64>(DEFLATE_MAX_MATCH, Size - Position));
        uint64      Candidate = Heads[GetHash(Position)];
        int32       Longest   = 0;
        for (int32 Step = 0; Step < DEFLATE_MAX_CHAIN_LENGTH && Candidate != NoPosition && Position - Candidate <= DEFLATE_WINDOW_SIZE; ++Step)
        {
            // Only one that also matches where the longest ended can be longer
            if (Input[Candidate + Longest] == Input[Position + Longest])
            {
                int32 Length = 0;
                while (Length < Limit && Input[Candidate + Length] == Input[Position + Length])
                {
                    ++Length;
                }

                if (Length > Longest)
                {
                    Longest     = Length;
                    OutDistance = static_cast<int32>(Position - Candidate);
                    if (Longest >= Limit)
                    {
                        break;
                    }
                }
            }

            Candidate = Previous[static_cast<int32>(Candidate % DEFLATE_WINDOW_SIZE)];
        }

        return Longest >= DEFLATE_MIN_MATCH ? Longest : 0;
    }

private:
    static constexpr uint64 NoPosition = ~uint64(0);

    int32 GetHash(uint64 Position) const
    {
        const uint32 Bytes = (uint32(Input[Position]) << 16) | (uint32(Input[Position + 1]) << 8) | uint32(Input[Position + 2]);
        return static_cast<int32>((Bytes * 2654435761u) >> (32 - DEFLATE_HASH_BITS));
    }

    const uint8*   Input;
    uint64         Size;
    TArray<uint64> Heads;
    TArray<uint64> Previous;
};

void Deflate::CompressZlib(const uint8* Input, uint64 InputSize, TArray64<uint8>& Output)
{
    TRACE_SCOPE(TEXT("Deflate: compress"));

    // DEFLATE with a 32 KiB window, at the fastest level, without a preset dictionary
    Output.Add(0x78);
    Output.Add(0x01);

    FDeflateBits    Bits(Output);
    FDeflateMatcher Matcher(Input, InputSize);

    // The one block: the last, with the fixed codes
    Bits.Write(1, 1);
    Bits.Write(1, 2);
    for (uint64 Position = 0; Position < InputSize;)
    {
        int32       Distance = 0;
        const int32 Length   = Matcher.Find(Position, Distance);
        if (Length > 0)
        {
            Bits.WriteFixedMatch(Length, Distance);
        }
        else
        {
            Bits.WriteFixedSymbol(Input[Position]);
        }

        for (const uint64 End = Position + Math::Max(Length, 1); Position < End; ++Position)
        {
            Matcher.Insert(Position);
        }
    }

    Bits.WriteFixedSymbol(DEFLATE_END_OF_BLOCK);
    Bits.Flush();

    const uint32 Checksum = Inflate::Adler32(Input, InputSize);
    for (int32 Shift = 24; Shift >= 0; Shift -= 8)
    {
        Output.Add(static_cast<uint8>(Checksum >> Shift));
    }
}
