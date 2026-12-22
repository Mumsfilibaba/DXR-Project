#include "SourceFormatsTests.h"

#include <Core/Containers/String.h>
#include <Core/Math/Math.h>
#include <Core/Memory/Memory.h>
#include <SourceFormats/Compression.h>

#include "TestCommon/TestMacros.h"

// Made with Python's zlib 1.2.11 from 20 copies of "The quick brown fox jumps over the lazy dog. ": zlib.compress at level 9, the first 100
// bytes at level 0 (a stored block), and a raw DEFLATE stream (wbits -15) at level 9
static constexpr uint8 ZlibCompressed[] =
{
    0x78, 0xDA, 0x0B, 0xC9, 0x48, 0x55, 0x28, 0x2C, 0xCD, 0x4C, 0xCE, 0x56, 0x48, 0x2A, 0xCA, 0x2F,
    0xCF, 0x53, 0x48, 0xCB, 0xAF, 0x50, 0xC8, 0x2A, 0xCD, 0x2D, 0x28, 0x56, 0xC8, 0x2F, 0x4B, 0x2D,
    0x52, 0x28, 0x01, 0x4A, 0xE7, 0x24, 0x56, 0x55, 0x2A, 0xA4, 0xE4, 0xA7, 0xEB, 0x29, 0x84, 0x8C,
    0x2A, 0x1E, 0x55, 0x3C, 0xAA, 0x98, 0xDA, 0x8A, 0x01, 0x47, 0xA5, 0x43, 0x1C,
};

static constexpr uint8 ZlibStored[] =
{
    0x78, 0x01, 0x01, 0x64, 0x00, 0x9B, 0xFF, 0x54, 0x68, 0x65, 0x20, 0x71, 0x75, 0x69, 0x63, 0x6B,
    0x20, 0x62, 0x72, 0x6F, 0x77, 0x6E, 0x20, 0x66, 0x6F, 0x78, 0x20, 0x6A, 0x75, 0x6D, 0x70, 0x73,
    0x20, 0x6F, 0x76, 0x65, 0x72, 0x20, 0x74, 0x68, 0x65, 0x20, 0x6C, 0x61, 0x7A, 0x79, 0x20, 0x64,
    0x6F, 0x67, 0x2E, 0x20, 0x54, 0x68, 0x65, 0x20, 0x71, 0x75, 0x69, 0x63, 0x6B, 0x20, 0x62, 0x72,
    0x6F, 0x77, 0x6E, 0x20, 0x66, 0x6F, 0x78, 0x20, 0x6A, 0x75, 0x6D, 0x70, 0x73, 0x20, 0x6F, 0x76,
    0x65, 0x72, 0x20, 0x74, 0x68, 0x65, 0x20, 0x6C, 0x61, 0x7A, 0x79, 0x20, 0x64, 0x6F, 0x67, 0x2E,
    0x20, 0x54, 0x68, 0x65, 0x20, 0x71, 0x75, 0x69, 0x63, 0x6B, 0x20, 0x25, 0xFE, 0x23, 0xCD,
};

static constexpr uint8 RawDeflate[] =
{
    0x0B, 0xC9, 0x48, 0x55, 0x28, 0x2C, 0xCD, 0x4C, 0xCE, 0x56, 0x48, 0x2A, 0xCA, 0x2F, 0xCF, 0x53,
    0x48, 0xCB, 0xAF, 0x50, 0xC8, 0x2A, 0xCD, 0x2D, 0x28, 0x56, 0xC8, 0x2F, 0x4B, 0x2D, 0x52, 0x28,
    0x01, 0x4A, 0xE7, 0x24, 0x56, 0x55, 0x2A, 0xA4, 0xE4, 0xA7, 0xEB, 0x29, 0x84, 0x8C, 0x2A, 0x1E,
    0x55, 0x3C, 0xAA, 0x98, 0xDA, 0x8A, 0x01,
};

static constexpr const ANSICHAR* Sentence = "The quick brown fox jumps over the lazy dog. ";

static bool IsSentences(const uint8* Bytes, uint64 Count)
{
    for (uint64 Index = 0; Index < Count; ++Index)
    {
        if (Bytes[Index] != static_cast<uint8>(Sentence[Index % 45]))
        {
            return false;
        }
    }

    return true;
}

// An LZ4 block of literals alone: a token whose high nibble starts the length, the bytes continuing it, then the literals
static TArray<uint8> MakeLiteralLZ4(const uint8* Bytes, int32 Count)
{
    TArray<uint8> Block = { static_cast<uint8>(Math::Min(Count, 15) << 4) };
    for (int32 Rest = Count - 15; Rest >= 0; Rest -= 255)
    {
        Block.Add(static_cast<uint8>(Math::Min(Rest, 255)));
        if (Rest < 255)
        {
            break;
        }
    }

    Block.Append(Bytes, Count);
    return Block;
}

// A zlib stream of stored DEFLATE blocks, with its Adler-32
static TArray<uint8> MakeStoredZlib(const uint8* Bytes, int32 Count)
{
    TArray<uint8> Stream = { 0x78, 0x01 };
    int32 Offset = 0;
    do
    {
        const int32 Size = Math::Min(Count - Offset, 65535);
        Stream.Append({ static_cast<uint8>(Offset + Size == Count ? 1 : 0), static_cast<uint8>(Size), static_cast<uint8>(Size >> 8), static_cast<uint8>(~Size), static_cast<uint8>(~Size >> 8) });
        Stream.Append(Bytes + Offset, Size);
        Offset += Size;
    }
    while (Offset < Count);

    const uint32 Adler = Inflate::Adler32(Bytes, static_cast<uint64>(Count));
    Stream.Append({ static_cast<uint8>(Adler >> 24), static_cast<uint8>(Adler >> 16), static_cast<uint8>(Adler >> 8), static_cast<uint8>(Adler) });
    return Stream;
}

// A Zstandard frame of one raw block with its content size
static TArray<uint8> MakeRawZstd(const uint8* Bytes, int32 Count)
{
    TArray<uint8> Frame = { 0x28, 0xB5, 0x2F, 0xFD, 0xA0, static_cast<uint8>(Count), static_cast<uint8>(Count >> 8), static_cast<uint8>(Count >> 16), static_cast<uint8>(Count >> 24) };
    const uint32 Header = (static_cast<uint32>(Count) << 3) | 1u;
    Frame.Append({ static_cast<uint8>(Header), static_cast<uint8>(Header >> 8), static_cast<uint8>(Header >> 16) });
    Frame.Append(Bytes, Count);
    return Frame;
}

// Bitshuffle's forward transpose, ported from c-blosc's scalar bshuf_trans_bit_elem: bytes by element, bits within each eight bytes, then
// rows by eight
static void BitShuffle(const uint8* Source, uint8* Destination, int32 NumElements, int32 TypeSize)
{
    const int32   Size     = NumElements * TypeSize;
    const int32   BitRow   = Size / 8;
    TArray<uint8> Bytes;
    TArray<uint8> Bits;
    Bytes.Resize(Size);
    Bits.Resize(Size);
    for (int32 Element = 0; Element < NumElements; ++Element)
    {
        for (int32 Byte = 0; Byte < TypeSize; ++Byte)
        {
            Bytes[Byte * NumElements + Element] = Source[Element * TypeSize + Byte];
        }
    }

    for (int32 Row = 0; Row < BitRow; ++Row)
    {
        uint64 Value = 0;
        Memory::Memcpy(&Value, Bytes.Data() + Row * 8, sizeof(Value));
        uint64 Swap = (Value ^ (Value >> 7)) & 0x00AA00AA00AA00AAull;
        Value = Value ^ Swap ^ (Swap << 7);
        Swap = (Value ^ (Value >> 14)) & 0x0000CCCC0000CCCCull;
        Value = Value ^ Swap ^ (Swap << 14);
        Swap = (Value ^ (Value >> 28)) & 0x00000000F0F0F0F0ull;
        Value = Value ^ Swap ^ (Swap << 28);
        for (int32 Bit = 0; Bit < 8; ++Bit)
        {
            Bits[Bit * BitRow + Row] = static_cast<uint8>(Value >> (8 * Bit));
        }
    }

    const int32 RowBytes = NumElements / 8;
    for (int32 Bit = 0; Bit < 8; ++Bit)
    {
        for (int32 Byte = 0; Byte < TypeSize; ++Byte)
        {
            Memory::Memcpy(Destination + (Byte * 8 + Bit) * RowBytes, Bits.Data() + (Bit * TypeSize + Byte) * RowBytes, static_cast<uint64>(RowBytes));
        }
    }
}

// A Blosc 1 chunk built as c-blosc 1.21 lays one out: each block shuffled by bytes or bits, split by the bytes of its type where c-blosc
// splits, each stream coded with LZ4 literals, stored zlib or raw Zstandard, or stored as it is where bStoreSome picks every other stream
static TArray<uint8> MakeBlosc(const TArray<uint8>& Data, int32 TypeSize, int32 BlockSize, uint8 Flags, uint8 Codec, bool bStoreSome)
{
    const int32 NumBlocks = (Data.Size() + BlockSize - 1) / BlockSize;
    TArray<uint8> Chunk = { 2, 1, static_cast<uint8>(Flags | (Codec << 5)), static_cast<uint8>(TypeSize) };
    for (uint32 Value : { static_cast<uint32>(Data.Size()), static_cast<uint32>(BlockSize), 0u })
    {
        Chunk.Append({ static_cast<uint8>(Value), static_cast<uint8>(Value >> 8), static_cast<uint8>(Value >> 16), static_cast<uint8>(Value >> 24) });
    }

    Chunk.Resize(16 + NumBlocks * 4);
    int32 Streams = 0;
    for (int32 Block = 0; Block < NumBlocks; ++Block)
    {
        const uint32 Start = static_cast<uint32>(Chunk.Size());
        Memory::Memcpy(Chunk.Data() + 16 + Block * 4, &Start, sizeof(Start));
        const bool  bLeftover = Block == NumBlocks - 1 && Data.Size() % BlockSize != 0;
        const int32 Size      = bLeftover ? Data.Size() % BlockSize : BlockSize;
        const uint8* Source   = Data.Data() + Block * BlockSize;
        TArray<uint8> Shuffled(Source, Size);
        if ((Flags & 0x1) != 0 && TypeSize > 1)
        {
            for (int32 Element = 0; Element < Size / TypeSize; ++Element)
            {
                for (int32 Byte = 0; Byte < TypeSize; ++Byte)
                {
                    Shuffled[Byte * (Size / TypeSize) + Element] = Source[Element * TypeSize + Byte];
                }
            }
        }
        else if ((Flags & 0x4) != 0 && (Size / TypeSize) % 8 == 0)
        {
            BitShuffle(Source, Shuffled.Data(), Size / TypeSize, TypeSize);
        }

        const int32 NumSplits = (Flags & 0x10) == 0 && TypeSize <= 16 && BlockSize / TypeSize >= 128 && !bLeftover ? TypeSize : 1;
        for (int32 Split = 0; Split < NumSplits; ++Split)
        {
            const uint8*  Bytes = Shuffled.Data() + Split * (Size / NumSplits);
            const int32   Count = Size / NumSplits;
            TArray<uint8> Coded = bStoreSome && (Streams++ % 2) == 0 ? TArray<uint8>(Bytes, Count) : Codec == 1 ? MakeLiteralLZ4(Bytes, Count) : Codec == 3 ? MakeStoredZlib(Bytes, Count) : MakeRawZstd(Bytes, Count);
            const uint32  CodedSize = static_cast<uint32>(Coded.Size());
            Chunk.Append({ static_cast<uint8>(CodedSize), static_cast<uint8>(CodedSize >> 8), static_cast<uint8>(CodedSize >> 16), static_cast<uint8>(CodedSize >> 24) });
            Chunk.Append(Coded);
        }
    }

    const uint32 ChunkSize = static_cast<uint32>(Chunk.Size());
    Memory::Memcpy(Chunk.Data() + 12, &ChunkSize, sizeof(ChunkSize));
    return Chunk;
}

bool Compression_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("zlib streams and raw DEFLATE inflate to what was compressed, with the Adler-32 checked"));
    {
        uint8 Output[900] = {};
        TEST_EXPECT(Inflate::DecompressZlib(ZlibCompressed, sizeof(ZlibCompressed), Output, sizeof(Output)) && IsSentences(Output, 900));
        TEST_EXPECT(Inflate::Adler32(Output, sizeof(Output)) == 0x47A5431Cu);

        Memory::Memzero(Output, sizeof(Output));
        TEST_EXPECT(Inflate::DecompressRaw(RawDeflate, sizeof(RawDeflate), Output, sizeof(Output)) && IsSentences(Output, 900));

        uint8  Stored[128] = {};
        uint64 Written     = 0;
        TEST_EXPECT(Inflate::DecompressZlib(ZlibStored, sizeof(ZlibStored), Stored, sizeof(Stored), &Written) && Written == 100 && IsSentences(Stored, 100));
    }

    TEST_SECTION(TEXT("Damaged streams, a wrong size and a checksum that doesn't match are refused"));
    {
        uint8 Output[900] = {};
        TEST_EXPECT(!Inflate::DecompressZlib(ZlibCompressed, sizeof(ZlibCompressed) - 1, Output, sizeof(Output)));
        TEST_EXPECT(!Inflate::DecompressZlib(ZlibCompressed, sizeof(ZlibCompressed), Output, sizeof(Output) - 1));
        TEST_EXPECT(!Inflate::DecompressRaw(RawDeflate, sizeof(RawDeflate), Output, 899));
        TEST_EXPECT(!Inflate::DecompressRaw(RawDeflate, 20, Output, sizeof(Output)));

        uint8 BadChecksum[sizeof(ZlibCompressed)];
        Memory::Memcpy(BadChecksum, ZlibCompressed, sizeof(BadChecksum));
        BadChecksum[sizeof(BadChecksum) - 1] ^= 0x01;
        TEST_EXPECT(!Inflate::DecompressZlib(BadChecksum, sizeof(BadChecksum), Output, sizeof(Output)));

        uint8 BadHeader[sizeof(ZlibCompressed)];
        Memory::Memcpy(BadHeader, ZlibCompressed, sizeof(BadHeader));
        BadHeader[1] ^= 0x01;
        TEST_EXPECT(!Inflate::DecompressZlib(BadHeader, sizeof(BadHeader), Output, sizeof(Output)));

        TEST_EXPECT(Inflate::Adler32(nullptr, 0) == 1);
    }

    TEST_SECTION(TEXT("What's compressed inflates back: nothing, too few bytes for a match, runs longer than one, repeats at the window's edge and past it, and noise"));
    {
        const auto RoundTrips = [](const TArray<uint8>& Bytes, int64& OutSize)
        {
            TArray64<uint8> Stream = { 1, 2, 3 };
            Deflate::CompressZlib(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Stream);
            OutSize = Stream.Size() - 3;
            TArray<uint8> Inflated;
            Inflated.Resize(Bytes.Size() + 1);
            uint64 Written = 0;
            return Stream[0] == 1 && Stream[2] == 3 && Inflate::DecompressZlib(Stream.Data() + 3, static_cast<uint64>(OutSize), Inflated.Data(), static_cast<uint64>(Inflated.Size()), &Written) &&
                Written == static_cast<uint64>(Bytes.Size()) && Memory::Memcmp(Inflated.Data(), Bytes.Data(), Written) == 0;
        };

        int64 Size = 0;
        for (int32 Count = 0; Count < 6; ++Count)
        {
            TArray<uint8> Few;
            Few.Reset(Count, uint8(200));
            TEST_EXPECT(RoundTrips(Few, Size));
        }

        // The lengths around the longest match, each as one literal and matches of the byte before
        for (const int32 Count : { 4, 11, 131, 257, 258, 259, 260, 262, 517, 100000 })
        {
            TArray<uint8> Run;
            Run.Reset(Count, uint8(7));
            TEST_EXPECT(RoundTrips(Run, Size) && Size < 20 + Count / 100);
        }

        // Noise, then its first bytes again at every distance about the window's: found up to 32 KiB back and not past it
        TArray<uint8> Noise;
        uint32        Seed = 99;
        for (int32 Index = 0; Index < 40000; ++Index)
        {
            Seed = Seed * 1664525u + 1013904223u;
            Noise.Add(static_cast<uint8>(Seed >> 24));
        }

        int64 Sizes[3] = {};
        for (int32 Index = 0; Index < 3; ++Index)
        {
            const int32   Distance = 32767 + Index;
            TArray<uint8> Repeated(Noise.Data(), Distance);
            Repeated.Append(Noise.Data(), 200);
            TEST_EXPECT(RoundTrips(Repeated, Sizes[Index]));
        }

        TEST_EXPECT(RoundTrips(Noise, Size));
        TEST_EXPECT(Math::Abs(Sizes[1] - Sizes[0]) < 10 && Sizes[2] > Sizes[1] + 150);

        // Text repeated far past the window
        TArray<uint8> Sentences;
        for (int32 Index = 0; Index < 200; ++Index)
        {
            Sentences.Append(Noise.Data() + Index, 1);
            Sentences.Append(ZlibStored, static_cast<int32>(sizeof(ZlibStored)));
            Sentences.Append(Noise.Data(), 900);
        }

        TEST_EXPECT(RoundTrips(Sentences, Size) && Size < Sentences.Size() / 20);
    }

    TEST_SECTION(TEXT("LZ4 blocks, assembled from the block format's specification, decode"));
    {
        uint8  Output[512] = {};
        uint64 Written     = 0;

        // One sequence of 5 literals and no match: token 0x50
        const uint8 Literals[] = { 0x50, 'h', 'e', 'l', 'l', 'o' };
        TEST_EXPECT(LZ4::DecompressBlock(Literals, sizeof(Literals), Output, sizeof(Output), Written) && Written == 5 && Memory::Memcmp(Output, "hello", 5) == 0);

        // 3 literals then a match 3 back of 4 + 11 bytes, which overlaps what it copies, then 5 final literals
        const uint8 Overlapping[] = { 0x3B, 'a', 'b', 'c', 0x03, 0x00, 0x50, 'D', 'O', 'N', 'E', '!' };
        TEST_EXPECT(LZ4::DecompressBlock(Overlapping, sizeof(Overlapping), Output, sizeof(Output), Written) && Written == 23);
        TEST_EXPECT(Memory::Memcmp(Output, "abcabcabcabcabcabcDONE!", 23) == 0);

        // 300 literals: the nibble 15, then 255 and 30 continue the length
        TArray<uint8> Long = { 0xF0, 0xFF, 0x1E };
        for (int32 Index = 0; Index < 300; ++Index)
        {
            Long.Add(static_cast<uint8>('0' + Index % 10));
        }

        TEST_EXPECT(LZ4::DecompressBlock(Long.Data(), Long.Size(), Output, sizeof(Output), Written) && Written == 300 && Output[299] == '9' && Output[150] == '0');

        // 1 literal, a match 1 back of 4 + 15 + 255 + 26 = 300 bytes, then 5 final literals
        const uint8 Run[] = { 0x1F, 'z', 0x01, 0x00, 0xFF, 0x1A, 0x50, '!', '!', '!', '!', '!' };
        TEST_EXPECT(LZ4::DecompressBlock(Run, sizeof(Run), Output, sizeof(Output), Written) && Written == 306);
        TEST_EXPECT(Output[0] == 'z' && Output[300] == 'z' && Output[301] == '!' && Output[305] == '!');
    }

    TEST_SECTION(TEXT("Blosc 1 chunks built as c-blosc lays them out: copied, LZ4 streams split by type and byte shuffled with a leftover block, bit shuffled without splits, stored zlib and raw Zstandard"));
    {
        TArray<uint8> Data;
        for (int32 Index = 0; Index < 2148; ++Index)
        {
            Data.Add(static_cast<uint8>((Index * 37) ^ (Index >> 3)));
        }

        TArray<uint8> Output;
        Output.Resize(Data.Size());
        FString Error;
        TArray<uint8> Copied = { 2, 1, 0x2, 4 };
        for (uint32 Value : { static_cast<uint32>(Data.Size()), 4096u, static_cast<uint32>(Data.Size() + 16) })
        {
            Copied.Append({ static_cast<uint8>(Value), static_cast<uint8>(Value >> 8), static_cast<uint8>(Value >> 16), static_cast<uint8>(Value >> 24) });
        }

        Copied.Append(Data);
        TEST_EXPECT(Blosc::Decompress(Copied.Data(), Copied.Size(), Output.Data(), Output.Size(), Error) && Output == Data);

        // Two 1024-byte blocks split into 4 streams each, some stored as they are, and a 100-byte leftover block that isn't split
        const TArray<uint8> Split = MakeBlosc(Data, 4, 1024, 0x1, 1, true);
        TEST_EXPECT(Blosc::Decompress(Split.Data(), Split.Size(), Output.Data(), Output.Size(), Error) && Output == Data);

        const TArray<uint8> Bits = MakeBlosc(Data, 4, 1024, 0x4 | 0x10, 1, false);
        TEST_EXPECT(Blosc::Decompress(Bits.Data(), Bits.Size(), Output.Data(), Output.Size(), Error) && Output == Data);

        const TArray<uint8> Zlib = MakeBlosc(Data, 4, 1024, 0x1, 3, false);
        const TArray<uint8> Zstd = MakeBlosc(Data, 8, 2048, 0x1, 4, false);
        TEST_EXPECT(Blosc::Decompress(Zlib.Data(), Zlib.Size(), Output.Data(), Output.Size(), Error) && Output == Data);
        TEST_EXPECT(Blosc::Decompress(Zstd.Data(), Zstd.Size(), Output.Data(), Output.Size(), Error) && Output == Data);

        uint64 Size = 0;
        TEST_EXPECT(Blosc::GetDecompressedSize(Split.Data(), Split.Size(), Size) && Size == 2148);

        // Bitshuffle's rows: a byte per bit of the type, each holding that bit of eight elements, element 0 in its lowest bit
        const TArray<uint8> Eight = { 0x01, 0, 0, 0, 0, 0, 0, 0x80 };
        TArray<uint8>       Shuffled;
        Shuffled.Resize(8);
        BitShuffle(Eight.Data(), Shuffled.Data(), 8, 1);
        TEST_EXPECT(Shuffled == TArray<uint8>({ 0x01, 0, 0, 0, 0, 0, 0, 0x80 }));
        const TArray<uint8> Spread = { 0xFF, 0, 0, 0, 0, 0, 0, 0 };
        BitShuffle(Spread.Data(), Shuffled.Data(), 8, 1);
        TEST_EXPECT(Shuffled == TArray<uint8>({ 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01 }));
    }

    TEST_SECTION(TEXT("Blosc chunks refused: BloscLZ and Snappy by name, another format version, the reserved flag, another size than expected, block starts past the chunk, and a stream of the wrong size"));
    {
        TArray<uint8> Data;
        for (int32 Index = 0; Index < 512; ++Index)
        {
            Data.Add(static_cast<uint8>(Index));
        }

        TArray<uint8> Output;
        Output.Resize(Data.Size());
        FString Error;
        const TArray<uint8> Good = MakeBlosc(Data, 4, 512, 0x1, 1, false);
        const auto Refuses = [&](TArray<uint8> Chunk, uint64 OutputSize, const CHAR_T* Reason)
        {
            const bool bRefused = !Blosc::Decompress(Chunk.Data(), Chunk.Size(), Output.Data(), OutputSize, Error) && Error.Contains(Reason);
            if (!bRefused)
            {
                LOG_ERROR("Expected a refusal naming '%s', got '%s'", Reason, *Error);
            }

            return bRefused;
        };

        TArray<uint8> Chunk = Good;
        Chunk[2] = static_cast<uint8>((Chunk[2] & 0x1F) | (0 << 5));
        TEST_EXPECT(Refuses(Chunk, Data.Size(), TEXT("BloscLZ")));
        Chunk[2] = static_cast<uint8>((Chunk[2] & 0x1F) | (2 << 5));
        TEST_EXPECT(Refuses(Chunk, Data.Size(), TEXT("Snappy")));
        Chunk = Good;
        Chunk[0] = 3;
        TEST_EXPECT(Refuses(Chunk, Data.Size(), TEXT("format version 3")));
        Chunk = Good;
        Chunk[2] |= 0x8;
        TEST_EXPECT(Refuses(Chunk, Data.Size(), TEXT("flags")));
        TEST_EXPECT(Refuses(Good, Data.Size() - 1, TEXT("other than the 511 bytes")));
        Chunk = Good;
        Chunk[16] = 0xF0;
        TEST_EXPECT(Refuses(Chunk, Data.Size(), TEXT("runs past it")));
        Chunk = Good;
        Chunk[24] = static_cast<uint8>(Chunk[24] - 1);
        TEST_EXPECT(Refuses(Chunk, Data.Size(), TEXT("doesn't decode")));
        TEST_EXPECT(Refuses({ 2, 1 }, Data.Size(), TEXT("too short")));
    }

    TEST_SECTION(TEXT("LZ4 blocks that point outside what's decoded, run past either buffer or end on a match are refused"));
    {
        uint8  Output[64] = {};
        uint64 Written    = 0;

        const uint8 ZeroOffset[]    = { 0x14, 'a', 0x00, 0x00, 0x50, 'a', 'b', 'c', 'd', 'e' };
        const uint8 FarOffset[]     = { 0x14, 'a', 0x02, 0x00, 0x50, 'a', 'b', 'c', 'd', 'e' };
        const uint8 ShortLiterals[] = { 0x50, 'a', 'b' };
        const uint8 EndsOnMatch[]   = { 0x14, 'a', 0x01, 0x00 };
        const uint8 Unfinished[]    = { 0xF0, 0xFF };

        TEST_EXPECT(!LZ4::DecompressBlock(ZeroOffset, sizeof(ZeroOffset), Output, sizeof(Output), Written) && Written == 0);
        TEST_EXPECT(!LZ4::DecompressBlock(FarOffset, sizeof(FarOffset), Output, sizeof(Output), Written));
        TEST_EXPECT(!LZ4::DecompressBlock(ShortLiterals, sizeof(ShortLiterals), Output, sizeof(Output), Written));
        TEST_EXPECT(!LZ4::DecompressBlock(EndsOnMatch, sizeof(EndsOnMatch), Output, sizeof(Output), Written));
        TEST_EXPECT(!LZ4::DecompressBlock(Unfinished, sizeof(Unfinished), Output, sizeof(Output), Written));
        TEST_EXPECT(!LZ4::DecompressBlock(nullptr, 0, Output, sizeof(Output), Written));

        const uint8 Run[] = { 0x1F, 'z', 0x01, 0x00, 0xFF, 0x1A, 0x50, '!', '!', '!', '!', '!' };
        TEST_EXPECT(!LZ4::DecompressBlock(Run, sizeof(Run), Output, sizeof(Output), Written));
    }

    TEST_END();
}
