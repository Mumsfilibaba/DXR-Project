#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Templates/Utility/NonCopyable.h"
#include "SourceFormats/Compression.h"

#include <libdeflate.h>
#include <zstd.h>

#include <limits>

// The largest prime below 2^16, and the most bytes Adler-32 sums before its 32-bit sums could overflow
static constexpr uint32 AdlerModulus   = 65521;
static constexpr uint64 AdlerBlockSize = 5552;

// A zlib header names DEFLATE with method 8, and its two bytes as a big-endian number are a multiple of 31
static constexpr uint8 ZlibMethodDeflate = 8;
static constexpr uint8 ZlibPresetDictionaryBit = 0x20;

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

// LZ4: a match is at least 4 bytes, and a nibble of 15 continues its length in bytes of 255 until a smaller one
static constexpr uint64 LZ4MinMatch          = 4;
static constexpr uint64 LZ4NibbleContinues   = 15;
static constexpr uint8  LZ4ByteContinues     = 255;

// A thread's decompressor, made on its first inflate and kept, as one is reusable and each costs a few tens of kilobytes to make
class FThreadDecompressor : public FNonCopyable
{
public:
    FThreadDecompressor()
        : Handle(libdeflate_alloc_decompressor())
    {
    }

    ~FThreadDecompressor()
    {
        if (Handle)
        {
            libdeflate_free_decompressor(Handle);
        }
    }

    libdeflate_decompressor* Get() const
    {
        return Handle;
    }

private:
    libdeflate_decompressor* Handle;
};

static bool InflateWith(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize, uint64* OutConsumed, uint64* OutWritten)
{
    static thread_local FThreadDecompressor Decompressor;
    if (!Decompressor.Get())
    {
        return false;
    }

    size_t Consumed = 0;
    size_t Written  = 0;
    const libdeflate_result Result = libdeflate_deflate_decompress_ex(Decompressor.Get(), Input, static_cast<size_t>(InputSize), Output, static_cast<size_t>(OutputSize),
        &Consumed, OutWritten ? &Written : nullptr);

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

// Blosc 1's chunk, following c-blosc 1.21's blosc.c: a 16-byte header of the format version (2), the codec's format version, flags, the
// type size, and the decoded, block and chunk sizes; then, unless the chunk is a plain copy, each block's start. A block holds a stream per
// byte of the type, each a 32-bit size and that many bytes, stored as they are when the size is the stream's whole length
static constexpr uint64 BloscHeaderSize      = 16;
static constexpr uint8  BloscFormatVersion   = 2;
static constexpr uint8  BloscShuffle         = 0x1;
static constexpr uint8  BloscCopied          = 0x2;
static constexpr uint8  BloscBitShuffle      = 0x4;
static constexpr uint8  BloscReserved        = 0x8;
static constexpr uint8  BloscDontSplit       = 0x10;
static constexpr int32  BloscMaxSplits       = 16;
static constexpr int32  BloscMinSplitBuffer  = 128;

enum class EBloscCodec : uint8
{
    BloscLZ = 0,
    LZ4     = 1,
    Snappy  = 2,
    Zlib    = 3,
    Zstd    = 4,
};

static uint32 ReadBloscUInt32(const uint8* Bytes)
{
    uint32 Value = 0;
    Memory::Memcpy(&Value, Bytes, sizeof(Value));
    return Value;
}

// Byte unshuffle: the shuffled block holds every element's first byte, then every second byte and so on; bytes past whole elements are copied
static void UnshuffleBytes(int32 TypeSize, int32 BlockSize, const uint8* Source, uint8* Destination)
{
    const int32 NumElements = BlockSize / TypeSize;
    for (int32 Element = 0; Element < NumElements; ++Element)
    {
        for (int32 Byte = 0; Byte < TypeSize; ++Byte)
        {
            Destination[Element * TypeSize + Byte] = Source[Byte * NumElements + Element];
        }
    }

    const int32 Leftover = BlockSize % TypeSize;
    Memory::Memcpy(Destination + (BlockSize - Leftover), Source + (BlockSize - Leftover), static_cast<uint64>(Leftover));
}

// Bit unshuffle, following bitshuffle's scalar bshuf_untrans_bit_elem: the block holds a row per bit of the type, each a bit per element;
// it's transposed back by bytes, then by bits within each eight elements. A block whose elements aren't a multiple of 8 isn't shuffled,
// and bytes past whole elements are copied
static void UnshuffleBits(int32 TypeSize, int32 BlockSize, const uint8* Source, uint8* Destination, uint8* Scratch)
{
    const int32 NumElements = BlockSize / TypeSize;
    if (NumElements % 8 != 0)
    {
        Memory::Memcpy(Destination, Source, static_cast<uint64>(BlockSize));
        return;
    }

    const int32 RowBytes = NumElements / 8;
    for (int32 Byte = 0; Byte < TypeSize; ++Byte)
    {
        for (int32 Row = 0; Row < RowBytes; ++Row)
        {
            for (int32 Bit = 0; Bit < 8; ++Bit)
            {
                Scratch[Row * 8 * TypeSize + Byte * 8 + Bit] = Source[(Byte * 8 + Bit) * RowBytes + Row];
            }
        }
    }

    const int32 Size = NumElements * TypeSize;
    for (int32 Group = 0; Group < 8 * TypeSize; Group += 8)
    {
        for (int32 Start = 0; Start + 8 * TypeSize - 1 < Size; Start += 8 * TypeSize)
        {
            uint64 Bits = 0;
            Memory::Memcpy(&Bits, Scratch + Start + Group, sizeof(Bits));
            uint64 Swap = (Bits ^ (Bits >> 7)) & 0x00AA00AA00AA00AAull;
            Bits = Bits ^ Swap ^ (Swap << 7);
            Swap = (Bits ^ (Bits >> 14)) & 0x0000CCCC0000CCCCull;
            Bits = Bits ^ Swap ^ (Swap << 14);
            Swap = (Bits ^ (Bits >> 28)) & 0x00000000F0F0F0F0ull;
            Bits = Bits ^ Swap ^ (Swap << 28);
            for (int32 Element = 0; Element < 8; ++Element)
            {
                Destination[Start + Group / 8 + Element * TypeSize] = static_cast<uint8>(Bits);
                Bits >>= 8;
            }
        }
    }

    const int32 Leftover = BlockSize - Size;
    Memory::Memcpy(Destination + Size, Source + Size, static_cast<uint64>(Leftover));
}

bool Blosc::GetDecompressedSize(const uint8* Input, uint64 InputSize, uint64& OutSize)
{
    if (InputSize < BloscHeaderSize)
    {
        return false;
    }

    OutSize = ReadBloscUInt32(Input + 4);
    return true;
}

bool Blosc::Decompress(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize, FString& OutError)
{
    if (InputSize < BloscHeaderSize)
    {
        OutError = FString(TEXT("a Blosc chunk is too short for its header"));
        return false;
    }

    const uint8  Version    = Input[0];
    const uint8  Flags      = Input[2];
    const int32  TypeSize   = Input[3];
    const uint32 NumBytes   = ReadBloscUInt32(Input + 4);
    const uint32 BlockSize  = ReadBloscUInt32(Input + 8);
    const uint32 ChunkSize  = ReadBloscUInt32(Input + 12);
    if (NumBytes != OutputSize || ChunkSize > InputSize)
    {
        OutError = FString::Printf(TEXT("a Blosc chunk of %u bytes in %u holds other than the %llu bytes expected, or runs past its %llu"), NumBytes, ChunkSize, OutputSize, InputSize);
        return false;
    }

    if (NumBytes == 0)
    {
        return true;
    }

    if (Version != BloscFormatVersion || (Flags & BloscReserved) != 0 || BlockSize == 0 || BlockSize > static_cast<uint32>(std::numeric_limits<int32>::max()) || TypeSize == 0)
    {
        OutError = FString::Printf(TEXT("a Blosc chunk is of format version %u, flags 0x%02x, or a block or type size of 0, which c-blosc 1 doesn't write"), Version, Flags);
        return false;
    }

    const uint32 NumBlocks = NumBytes / BlockSize + (NumBytes % BlockSize != 0 ? 1 : 0);
    if ((Flags & BloscCopied) != 0)
    {
        if (static_cast<uint64>(NumBytes) + BloscHeaderSize != ChunkSize)
        {
            OutError = FString(TEXT("a copied Blosc chunk isn't its header and its bytes"));
            return false;
        }

        Memory::Memcpy(Output, Input + BloscHeaderSize, NumBytes);
        return true;
    }

    const EBloscCodec Codec = static_cast<EBloscCodec>(Flags >> 5);
    if (Codec != EBloscCodec::LZ4 && Codec != EBloscCodec::Zlib && Codec != EBloscCodec::Zstd)
    {
        OutError = FString::Printf(TEXT("a Blosc chunk is compressed with %s, which isn't read"), Codec == EBloscCodec::BloscLZ ? TEXT("BloscLZ") : Codec == EBloscCodec::Snappy ? TEXT("Snappy") : TEXT("an unknown codec"));
        return false;
    }

    if (NumBlocks > (ChunkSize - BloscHeaderSize) / 4)
    {
        OutError = FString(TEXT("a Blosc chunk's block starts run past it"));
        return false;
    }

    TArray<uint8> Shuffled;
    TArray<uint8> Scratch;
    Shuffled.Resize(static_cast<int32>(BlockSize));
    Scratch.Resize(static_cast<int32>(BlockSize));
    for (uint32 Block = 0; Block < NumBlocks; ++Block)
    {
        const bool   bLeftover = Block == NumBlocks - 1 && NumBytes % BlockSize != 0;
        const int32  Size      = static_cast<int32>(bLeftover ? NumBytes % BlockSize : BlockSize);
        const bool   bShuffle  = (Flags & BloscShuffle) != 0 && TypeSize > 1;
        const bool   bBits     = (Flags & BloscBitShuffle) != 0 && Size >= TypeSize;
        const bool   bSplit    = (Flags & BloscDontSplit) == 0 && TypeSize <= BloscMaxSplits && static_cast<int32>(BlockSize) / TypeSize >= BloscMinSplitBuffer && !bLeftover;
        const int32  NumSplits = bSplit ? TypeSize : 1;
        const int32  SplitSize = Size / NumSplits;
        uint8* const Target    = bShuffle || bBits ? Shuffled.Data() : Output + static_cast<uint64>(Block) * BlockSize;
        uint64       Position  = ReadBloscUInt32(Input + BloscHeaderSize + 4 * Block);
        for (int32 Split = 0; Split < NumSplits; ++Split)
        {
            if (Position + 4 > ChunkSize)
            {
                OutError = FString::Printf(TEXT("a Blosc chunk's block %u runs past it"), Block);
                return false;
            }

            const uint32 StreamSize = ReadBloscUInt32(Input + Position);
            Position += 4;
            if (StreamSize > ChunkSize - Position)
            {
                OutError = FString::Printf(TEXT("a Blosc chunk's block %u runs past it"), Block);
                return false;
            }

            const uint8* Stream  = Input + Position;
            uint8* const Into    = Target + static_cast<uint64>(Split) * SplitSize;
            uint64       Written = 0;
            bool         bDecoded = true;
            if (StreamSize == static_cast<uint32>(SplitSize))
            {
                Memory::Memcpy(Into, Stream, StreamSize);
                Written = StreamSize;
            }
            else if (Codec == EBloscCodec::LZ4)
            {
                bDecoded = LZ4::DecompressBlock(Stream, StreamSize, Into, static_cast<uint64>(SplitSize), Written);
            }
            else if (Codec == EBloscCodec::Zlib)
            {
                bDecoded = Inflate::DecompressZlib(Stream, StreamSize, Into, static_cast<uint64>(SplitSize), &Written);
            }
            else
            {
                const size_t Result = ZSTD_decompress(Into, static_cast<size_t>(SplitSize), Stream, StreamSize);
                bDecoded = !ZSTD_isError(Result);
                Written  = bDecoded ? Result : 0;
            }

            if (!bDecoded || Written != static_cast<uint64>(SplitSize))
            {
                OutError = FString::Printf(TEXT("a Blosc chunk's block %u doesn't decode to its %d bytes"), Block, SplitSize);
                return false;
            }

            Position += StreamSize;
        }

        uint8* const Destination = Output + static_cast<uint64>(Block) * BlockSize;
        if (bShuffle)
        {
            UnshuffleBytes(TypeSize, Size, Shuffled.Data(), Destination);
        }
        else if (bBits)
        {
            UnshuffleBits(TypeSize, Size, Shuffled.Data(), Destination, Scratch.Data());
        }
    }

    return true;
}
