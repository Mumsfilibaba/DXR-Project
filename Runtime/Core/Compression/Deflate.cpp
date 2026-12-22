#include "Core/Compression/Deflate.h"
#include "Core/Compression/Inflate.h"
#include "Core/Math/Math.h"
#include "Core/Misc/FrameProfiler.h"

// DEFLATE: a match is 3 to 258 bytes from at most 32 KiB back, its length and distance each a code and the extra bits past the code's base
static constexpr uint64 DeflateWindowSize    = 32768;
static constexpr int32  DeflateMinMatch      = 3;
static constexpr int32  DeflateMaxMatch      = 258;
static constexpr int32  DeflateLengthCodes   = 29;
static constexpr int32  DeflateDistanceCodes = 30;
static constexpr int32  DeflateEndOfBlock    = 256;
static constexpr int32  DeflateFirstLength   = 257;

static constexpr uint16 DeflateLengthBase[DeflateLengthCodes] =
{
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};

static constexpr uint8 DeflateLengthExtraBits[DeflateLengthCodes] =
{
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};

static constexpr uint16 DeflateDistanceBase[DeflateDistanceCodes] =
{
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};

static constexpr uint8 DeflateDistanceExtraBits[DeflateDistanceCodes] =
{
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

// The compressor's search: positions by a hash of the three bytes at them, and how many earlier ones a match is looked for at
static constexpr int32 DeflateHashBits       = 15;
static constexpr int32 DeflateMaxChainLength = 32;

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
        else if (Symbol < DeflateEndOfBlock)
        {
            WriteCode(0x190u + (Symbol - 144), 9);
        }
        else if (Symbol < 280)
        {
            WriteCode(static_cast<uint32>(Symbol - DeflateEndOfBlock), 7);
        }
        else
        {
            WriteCode(0xC0u + (Symbol - 280), 8);
        }
    }

    void WriteFixedMatch(int32 Length, int32 Distance)
    {
        int32 LengthCode = DeflateLengthCodes - 1;
        while (DeflateLengthBase[LengthCode] > Length)
        {
            --LengthCode;
        }

        int32 DistanceCode = DeflateDistanceCodes - 1;
        while (DeflateDistanceBase[DistanceCode] > Distance)
        {
            --DistanceCode;
        }

        WriteFixedSymbol(DeflateFirstLength + LengthCode);
        Write(static_cast<uint32>(Length - DeflateLengthBase[LengthCode]), DeflateLengthExtraBits[LengthCode]);
        WriteCode(static_cast<uint32>(DistanceCode), 5);
        Write(static_cast<uint32>(Distance - DeflateDistanceBase[DistanceCode]), DeflateDistanceExtraBits[DistanceCode]);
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
        Heads.Reset(1 << DeflateHashBits, NoPosition);
        Previous.Reset(static_cast<int32>(DeflateWindowSize), NoPosition);
    }

    void Insert(uint64 Position)
    {
        if (Position + DeflateMinMatch <= Size)
        {
            uint64& Head = Heads[GetHash(Position)];
            Previous[static_cast<int32>(Position % DeflateWindowSize)] = Head;
            Head = Position;
        }
    }

    // The longest match for the bytes at Position, not inserted yet, the nearest of equally long ones; 0 without one
    int32 Find(uint64 Position, int32& OutDistance) const
    {
        if (Position + DeflateMinMatch > Size)
        {
            return 0;
        }

        const int32 Limit     = static_cast<int32>(Math::Min<uint64>(DeflateMaxMatch, Size - Position));
        uint64      Candidate = Heads[GetHash(Position)];
        int32       Longest   = 0;
        for (int32 Step = 0; Step < DeflateMaxChainLength && Candidate != NoPosition && Position - Candidate <= DeflateWindowSize; ++Step)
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

            Candidate = Previous[static_cast<int32>(Candidate % DeflateWindowSize)];
        }

        return Longest >= DeflateMinMatch ? Longest : 0;
    }

private:
    static constexpr uint64 NoPosition = ~uint64(0);

    int32 GetHash(uint64 Position) const
    {
        const uint32 Bytes = (uint32(Input[Position]) << 16) | (uint32(Input[Position + 1]) << 8) | uint32(Input[Position + 2]);
        return static_cast<int32>((Bytes * 2654435761u) >> (32 - DeflateHashBits));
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

    Bits.WriteFixedSymbol(DeflateEndOfBlock);
    Bits.Flush();

    const uint32 Checksum = Inflate::Adler32(Input, InputSize);
    for (int32 Shift = 24; Shift >= 0; Shift -= 8)
    {
        Output.Add(static_cast<uint8>(Checksum >> Shift));
    }
}
