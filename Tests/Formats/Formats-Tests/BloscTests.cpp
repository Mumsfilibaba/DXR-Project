#include "FormatsTests.h"

#include <Core/Compression/Inflate.h>
#include <Core/Math/Math.h>
#include <Core/Memory/Memory.h>
#include <FormatOpenVDB/Blosc.h>

#include "TestCommon/TestMacros.h"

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

bool Blosc_Test()
{
    TEST_BEGIN();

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

        // A type of four bytes has 32 rows: bits 0, 9, 18 and 31 of elements 0, 1, 2 and 7, and bit 8 of all of them
        const uint32 Wide[8] = { 0x00000101, 0x00000300, 0x00040100, 0x00000100, 0x00000100, 0x00000100, 0x00000100, 0x80000100 };
        TArray<uint8> Rows;
        TArray<uint8> Wanted;
        Rows.Resize(32);
        Wanted.Reset(32, 0);
        Wanted[0]  = 0x01;
        Wanted[8]  = 0xFF;
        Wanted[9]  = 0x02;
        Wanted[18] = 0x04;
        Wanted[31] = 0x80;
        BitShuffle(reinterpret_cast<const uint8*>(Wide), Rows.Data(), 8, 4);
        TEST_EXPECT(Rows == Wanted);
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

        // A chunk said to be smaller than its own header, and one whose blocks are far larger than what it holds
        for (int32 ChunkSize : { 0, 15 })
        {
            Chunk = Good;
            Memory::Memzero(Chunk.Data() + 12, 4);
            Chunk[12] = static_cast<uint8>(ChunkSize);
            TEST_EXPECT(Refuses(Chunk, Data.Size(), TEXT("is of another size")));
        }

        Chunk = Good;
        Chunk[11] = 0x7F;
        TEST_EXPECT(Refuses(Chunk, Data.Size(), TEXT("has blocks of 2130706944")));
    }

    TEST_END();
}
