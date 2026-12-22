#include "SourceFormatsTests.h"

#include <Core/Containers/String.h>
#include <Core/Filesystem/File.h>
#include <Core/Math/Math.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <SourceFormats/BinaryReader.h>
#include <SourceFormats/Compression.h>
#include <SourceFormats/Zstd.h>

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

enum class EStreamKind : uint8
{
    Zlib = 0,
    Raw,
    Gzip,
    Zstd,
    ZstdRefused,
};

// A stream of write_compression_fixtures.py's, with the size and CRC-32 of what it holds
struct FStreamFixture
{
    EStreamKind   Kind = EStreamKind::Zlib;
    FString       Name;
    uint32        Size = 0;
    uint32        CRC  = 0;
    TArray<uint8> Stream;
};

static bool ReadStreamFixtures(const CHAR_T* File, TArray<FStreamFixture>& OutFixtures)
{
    TArray64<uint8>         Bytes;
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/Compression/") + File);
    if (!Handle || !File::ReadFile(Handle.Get(), Bytes))
    {
        return false;
    }

    FBinaryReader Reader(Bytes.Data(), static_cast<uint64>(Bytes.Size()));
    OutFixtures.Resize(Reader.ReadInt32());
    for (FStreamFixture& Fixture : OutFixtures)
    {
        Fixture.Kind = static_cast<EStreamKind>(Reader.ReadUInt8());
        Fixture.Name = Reader.ReadString(Reader.ReadUInt8());
        Fixture.Size = Reader.ReadUInt32();
        Fixture.CRC  = Reader.ReadUInt32();

        const int32  Size  = Reader.ReadInt32();
        const uint8* Start = Reader.ReadView(static_cast<uint64>(Size));
        if (!Start)
        {
            return false;
        }

        Fixture.Stream = TArray<uint8>(Start, Size);
    }

    return !Reader.HasError() && Reader.IsAtEnd();
}

// How many streams have written past the room they were given, which none may, refused or not
static int32 NumOverruns = 0;

static bool DecodeStream(EStreamKind Kind, const uint8* Stream, uint64 StreamSize, uint64 Room, TArray64<uint8>& OutBytes, uint64& OutWritten, FString& OutError)
{
    static constexpr int32 GuardSize = 64;
    static constexpr uint8 Guard     = 0xC7;

    // From the heap at its own size, so that a reader checking memory sees what's read past it
    const TArray<uint8> Exact(Stream, static_cast<int32>(StreamSize));
    OutBytes.Reset(static_cast<int64>(Room) + GuardSize, Guard);
    OutWritten = 0;

    bool bDecoded = false;
    switch (Kind)
    {
        case EStreamKind::Zlib: bDecoded = Inflate::DecompressZlib(Exact.Data(), StreamSize, OutBytes.Data(), Room, &OutWritten); break;
        case EStreamKind::Raw:  bDecoded = Inflate::DecompressRaw(Exact.Data(), StreamSize, OutBytes.Data(), Room, &OutWritten);  break;
        case EStreamKind::Gzip: bDecoded = Inflate::DecompressGzip(Exact.Data(), StreamSize, OutBytes.Data(), Room, &OutWritten); break;
        default:                bDecoded = Zstd::Decompress(Exact.Data(), StreamSize, OutBytes.Data(), Room, OutWritten, OutError); break;
    }

    for (int64 Index = static_cast<int64>(Room); Index < OutBytes.Size(); ++Index)
    {
        if (OutBytes[Index] != Guard)
        {
            LOG_ERROR("Byte %lld after the room for what's decoded was written", Index - static_cast<int64>(Room));
            ++NumOverruns;
            return false;
        }
    }

    OutBytes.Resize(static_cast<int64>(OutWritten));
    return bDecoded;
}

static bool DecodesTo(const FStreamFixture& Fixture, uint64 Room)
{
    TArray64<uint8> Bytes;
    uint64          Written = 0;
    FString         Error;
    if (!DecodeStream(Fixture.Kind, Fixture.Stream.Data(), static_cast<uint64>(Fixture.Stream.Size()), Room, Bytes, Written, Error) || Written != Fixture.Size || CRC32::Generate(Bytes.Data(), Written) != Fixture.CRC)
    {
        LOG_ERROR("'%s' in room for %llu bytes gives %llu of its %u, or others: %s", *Fixture.Name, Room, Written, Fixture.Size, *Error);
        return false;
    }

    return true;
}

// Whether a damaged stream is refused, or gives less than it held, or, where bMayDiffer, something else
static bool SurvivesDamage(const FStreamFixture& Fixture, const TArray<uint8>& Damaged, int32 Size, bool bMayDiffer)
{
    TArray64<uint8> Bytes;
    uint64          Written = 0;
    FString         Error;
    return !DecodeStream(Fixture.Kind, Damaged.Data(), static_cast<uint64>(Size), Fixture.Size, Bytes, Written, Error) || bMayDiffer || Written < Fixture.Size ||
        CRC32::Generate(Bytes.Data(), Written) == Fixture.CRC;
}

// Writes DEFLATE by hand: numbers from their lowest bit on, and codes from their highest
class FDeflateWriter
{
public:
    void Write(uint32 Value, int32 NumBits)
    {
        for (int32 Bit = 0; Bit < NumBits; ++Bit)
        {
            if (Position % 8 == 0)
            {
                Bytes.Add(uint8(0));
            }

            Bytes.Last() |= static_cast<uint8>(((Value >> Bit) & 1) << (Position++ % 8));
        }
    }

    void WriteCode(uint32 Code, int32 NumBits)
    {
        for (int32 Bit = NumBits - 1; Bit >= 0; --Bit)
        {
            Write(Code >> Bit, 1);
        }
    }

    // A literal or length symbol in the code a block of type 1 has
    void WriteFixed(uint32 Symbol)
    {
        const bool bNine = Symbol >= 144 && Symbol < 256;
        const bool bLow  = Symbol >= 256 && Symbol < 280;
        WriteCode(Symbol < 144 ? 0x30 + Symbol : bNine ? 0x190 + Symbol - 144 : bLow ? Symbol - 256 : 0xC0 + Symbol - 280, bNine ? 9 : bLow ? 7 : 8);
    }

    // The start of a last block of type 2, its lengths in a code of 4 bits for those up to 12 and 5 for the others and the repeats
    void WriteDynamicHeader(uint32 NumLiterals, uint32 NumDistances)
    {
        Write(5, 3);
        Write(NumLiterals - 257, 5);
        Write(NumDistances - 1, 5);
        Write(15, 4);
        for (const uint32 Length : { 5, 5, 5, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 5, 4, 5, 4, 5 })
        {
            Write(Length, 3);
        }
    }

    void WriteLength(uint32 Symbol, uint32 Repeats = 0)
    {
        WriteCode(Symbol < 13 ? Symbol : 26 + Symbol - 13, Symbol < 13 ? 4 : 5);
        if (Symbol >= 16)
        {
            Write(Repeats - (Symbol == 18 ? 11 : 3), Symbol == 16 ? 2 : Symbol == 17 ? 3 : 7);
        }
    }

    TArray<uint8> Bytes;
    int32         Position = 0;
};

// What raw DEFLATE data holds, as text, or "refused"
static FString InflateText(const TArray<uint8>& Stream, uint64 Room = 64, EStreamKind Kind = EStreamKind::Raw)
{
    TArray64<uint8> Bytes;
    uint64          Written = 0;
    FString         Error;
    return DecodeStream(Kind, Stream.Data(), static_cast<uint64>(Stream.Size()), Room, Bytes, Written, Error) ? FBinaryReader(Bytes.Data(), Written).ReadString(Written) : FString(TEXT("refused"));
}

struct FZstdBlock
{
    uint32        Type = 0;
    TArray<uint8> Bytes;

    // How large the block says it is, or -1 for as large as it is
    int32         Size = -1;
};

// What a Zstandard frame of these blocks holds, as text, or "refused". Header is what comes after the magic
static FString DecodeZstdText(const TArray<uint8>& Header, const TArray<FZstdBlock>& Blocks, FString& OutError, uint64 Room = 2048)
{
    TArray<uint8> Frame = { 0x28, 0xB5, 0x2F, 0xFD };
    Frame.Append(Header);
    for (int32 Index = 0; Index < Blocks.Size(); ++Index)
    {
        const uint32 Size  = static_cast<uint32>(Blocks[Index].Size < 0 ? Blocks[Index].Bytes.Size() : Blocks[Index].Size);
        const uint32 Value = (Size << 3) | (Blocks[Index].Type << 1) | (Index == Blocks.Size() - 1 ? 1u : 0u);
        Frame.Append({ static_cast<uint8>(Value), static_cast<uint8>(Value >> 8), static_cast<uint8>(Value >> 16) });
        Frame.Append(Blocks[Index].Bytes);
    }

    TArray64<uint8> Bytes;
    uint64          Written = 0;
    OutError.Clear();
    return DecodeStream(EStreamKind::Zstd, Frame.Data(), static_cast<uint64>(Frame.Size()), Room, Bytes, Written, OutError) ? FBinaryReader(Bytes.Data(), Written).ReadString(Written) : FString(TEXT("refused"));
}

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

    TArray<FStreamFixture> DeflateFixtures;
    TArray<FStreamFixture> ZstdFixtures;
    TEST_SECTION(TEXT("Every stream zlib and Zstandard's library wrote decodes to what it held, in room for just that and for more"));
    {
        TEST_EXPECT(ReadStreamFixtures(TEXT("deflate.streams"), DeflateFixtures) && DeflateFixtures.Size() > 50);
        TEST_EXPECT(ReadStreamFixtures(TEXT("zstd.streams"), ZstdFixtures) && ZstdFixtures.Size() > 130);
        for (const TArray<FStreamFixture>* Fixtures : { &DeflateFixtures, &ZstdFixtures })
        {
            for (const FStreamFixture& Fixture : *Fixtures)
            {
                if (Fixture.Kind == EStreamKind::ZstdRefused)
                {
                    continue;
                }

                TEST_EXPECT(DecodesTo(Fixture, Fixture.Size));
                TEST_EXPECT(DecodesTo(Fixture, Fixture.Size + 1));
                TEST_EXPECT(DecodesTo(Fixture, Fixture.Size + 1000));
            }
        }

        // Without a count to give, what a stream holds has to be as much as there's room for
        for (const FStreamFixture& Fixture : DeflateFixtures)
        {
            TArray64<uint8> Bytes;
            Bytes.Resize(static_cast<int64>(Fixture.Size) + 1);
            const auto Fills = [&](uint64 Room)
            {
                const uint8* Stream = Fixture.Stream.Data();
                const uint64 Size   = static_cast<uint64>(Fixture.Stream.Size());
                return Fixture.Kind == EStreamKind::Zlib ? Inflate::DecompressZlib(Stream, Size, Bytes.Data(), Room) :
                    Fixture.Kind == EStreamKind::Raw ? Inflate::DecompressRaw(Stream, Size, Bytes.Data(), Room) : Inflate::DecompressGzip(Stream, Size, Bytes.Data(), Room);
            };

            TEST_EXPECT(Fills(Fixture.Size) && CRC32::Generate(Bytes.Data(), Fixture.Size) == Fixture.CRC && !Fills(Fixture.Size + 1));
        }
    }

    TEST_SECTION(TEXT("Streams cut short anywhere, given a byte less room than they need, or with a bit flipped are refused, or give less or what they held, and nothing is written past the room"));
    {
        for (const TArray<FStreamFixture>* Fixtures : { &DeflateFixtures, &ZstdFixtures })
        {
            uint32 Seed = 7;
            for (const FStreamFixture& Fixture : *Fixtures)
            {
                if (Fixture.Size == 0 || Fixture.Kind == EStreamKind::ZstdRefused)
                {
                    continue;
                }

                TArray64<uint8> Bytes;
                uint64          Written = 0;
                FString         Error;
                TEST_EXPECT(!DecodeStream(Fixture.Kind, Fixture.Stream.Data(), static_cast<uint64>(Fixture.Stream.Size()), Fixture.Size - 1, Bytes, Written, Error));

                // What's after the last frame or member is padding in two of them, whose end can go
                const bool  bPadded = Fixture.Name.Contains(TEXT("padded")) || Fixture.Name.Contains(TEXT("skippable"));
                const int32 Step    = Math::Max(Fixture.Stream.Size() / 200, 1);
                bool        bCuts   = true;
                for (int32 Size = 0; Size < Fixture.Stream.Size(); Size += Step)
                {
                    bCuts &= DecodeStream(Fixture.Kind, Fixture.Stream.Data(), static_cast<uint64>(Size), Fixture.Size, Bytes, Written, Error) ? Written < Fixture.Size || bPadded : true;
                }

                // A flipped bit is caught by a checksum where the stream has one, which most of the Zstandard ones don't
                const bool bUnchecked = Fixture.Kind == EStreamKind::Raw || (Fixture.Kind == EStreamKind::Zstd && (Fixture.Stream[4] & 4) == 0);
                bool       bFlips     = true;
                for (int32 Index = 0; Index < 200; ++Index)
                {
                    Seed = Seed * 1664525u + 1013904223u;
                    const int32   Bit     = static_cast<int32>((Seed >> 4) % static_cast<uint32>(Fixture.Stream.Size() * 8));
                    TArray<uint8> Flipped = Fixture.Stream;
                    Flipped[Bit / 8] ^= static_cast<uint8>(1 << (Bit % 8));
                    bFlips &= SurvivesDamage(Fixture, Flipped, Flipped.Size(), bUnchecked);
                }

                if (!bCuts || !bFlips)
                {
                    LOG_ERROR("'%s' %s", *Fixture.Name, bCuts ? TEXT("decodes with a bit flipped") : TEXT("decodes cut short"));
                }

                TEST_EXPECT(bCuts && bFlips);
            }
        }
    }

    TEST_SECTION(TEXT("DEFLATE blocks made by hand: codes that don't fill up or overflow, symbols nothing has, matches from before the start and lengths that repeat nothing or run past the end are refused"));
    {
        const auto MakeFixed = [](uint32 LengthSymbol, uint32 DistanceSymbol, int32 NumAfter = 0)
        {
            FDeflateWriter Writer;
            Writer.Write(3, 3);
            Writer.WriteFixed('a');
            Writer.WriteFixed('c');
            Writer.WriteFixed('b');
            Writer.WriteFixed(LengthSymbol);
            Writer.WriteCode(DistanceSymbol, 5);
            for (int32 Index = 0; Index < NumAfter; ++Index)
            {
                Writer.WriteFixed('d');
            }

            Writer.WriteFixed(256);
            return Writer.Bytes;
        };

        TEST_EXPECT(InflateText(MakeFixed(257, 2)) == TEXT("acbacb") && InflateText(MakeFixed(258, 0)) == TEXT("acbbbbb"));
        TEST_EXPECT(InflateText(MakeFixed(257, 3)) == TEXT("refused") && InflateText(MakeFixed(286, 0)) == TEXT("refused") && InflateText(MakeFixed(287, 0)) == TEXT("refused"));
        TEST_EXPECT(InflateText(MakeFixed(257, 30)) == TEXT("refused") && InflateText(MakeFixed(257, 31)) == TEXT("refused"));

        // The same far from the ends of the input and the room, where they're decoded many bits at a time
        TEST_EXPECT(InflateText(MakeFixed(257, 2, 40), 1024).StartsWith(TEXT("acbacbdddd")) && InflateText(MakeFixed(257, 2, 40), 1024).Length() == 46);
        for (const uint32 LengthSymbol : { 257, 286, 287 })
        {
            for (const uint32 DistanceSymbol : { 2, 3, 29, 30, 31 })
            {
                TEST_EXPECT((InflateText(MakeFixed(LengthSymbol, DistanceSymbol, 40), 1024) == TEXT("refused")) == (LengthSymbol != 257 || DistanceSymbol != 2));
            }
        }

        TEST_EXPECT(InflateText({ 0x07, 0x00, 0x00 }) == TEXT("refused"));
        TEST_EXPECT(InflateText({ 0x01, 0x02, 0x00, 0xFD, 0xFF, 'a', 'b' }, 2) == TEXT("ab") && InflateText({ 0x01, 0x02, 0x00, 0xFD, 0xFF, 'a', 'b' }, 1) == TEXT("refused"));
        TEST_EXPECT(InflateText({ 0x01, 0x01, 0x00, 0xFE, 0xFF, 'a' }) == TEXT("a") && InflateText({ 0x01, 0x01, 0x00, 0xFF, 0xFF, 'a' }) == TEXT("refused"));
        TEST_EXPECT(InflateText({ 0x01, 0x02, 0x00, 0xFD, 0xFF, 'a' }) == TEXT("refused"));

        // Literals 'a' and 'b' of a and b bits, the end of the block of c, a match of three of d, and distances of a list of lengths; then
        // 'a', 'b', what bits are given and the end
        const auto MakeDynamic = [](uint32 LengthA, uint32 LengthB, uint32 LengthEnd, uint32 LengthMatch, const TArray<uint32>& Distances, const TArray<uint32>& Bits)
        {
            FDeflateWriter Writer;
            Writer.WriteDynamicHeader(258, static_cast<uint32>(Distances.Size()));
            Writer.WriteLength(18, 97);
            Writer.WriteLength(LengthA);
            Writer.WriteLength(LengthB);
            Writer.WriteLength(18, 138);
            Writer.WriteLength(18, 19);
            Writer.WriteLength(LengthEnd);
            Writer.WriteLength(LengthMatch);
            for (const uint32 Distance : Distances)
            {
                Writer.WriteLength(Distance);
            }

            for (const uint32 Bit : Bits)
            {
                Writer.Write(Bit, 1);
            }

            return Writer.Bytes;
        };

        // The codes are 00, 01, 10 and 11, and a distance alone has 0
        TArray<uint8> Block = MakeDynamic(2, 2, 2, 2, { 1 }, { 0, 0, 0, 1, 1, 1, 0, 1, 0 });
        TEST_EXPECT(InflateText(Block) == TEXT("abbbb"));

        // As a block of type 3, which there's none of
        Block[0] |= 2;
        TEST_EXPECT(InflateText(Block) == TEXT("refused"));
        TEST_EXPECT(InflateText(MakeDynamic(2, 2, 2, 2, { 1 }, { 0, 0, 0, 1, 1, 1, 1, 1, 0 })) == TEXT("refused"));
        TEST_EXPECT(InflateText(MakeDynamic(2, 2, 2, 2, { 1, 1 }, { 0, 0, 0, 1, 1, 1, 1, 1, 0 })) == TEXT("ababa"));
        TEST_EXPECT(InflateText(MakeDynamic(2, 2, 2, 2, { 2, 2 }, { 0, 0, 0, 1, 1, 0 })) == TEXT("refused"));
        TEST_EXPECT(InflateText(MakeDynamic(2, 2, 2, 2, { 2 }, { 0, 0, 0, 1, 1, 0 })) == TEXT("refused"));
        TEST_EXPECT(InflateText(MakeDynamic(2, 2, 2, 2, { 0 }, { 0, 0, 0, 1, 1, 0 })) == TEXT("ab"));
        TEST_EXPECT(InflateText(MakeDynamic(2, 2, 2, 2, { 0 }, { 0, 0, 0, 1, 1, 1, 0, 1, 0 })) == TEXT("refused"));
        TEST_EXPECT(InflateText(MakeDynamic(2, 2, 2, 2, { 1, 1, 1 }, { 0, 0, 0, 1, 1, 0 })) == TEXT("refused"));
        TEST_EXPECT(InflateText(MakeDynamic(2, 2, 2, 0, { 1 }, { 0, 0, 0, 1, 1, 0 })) == TEXT("refused"));
        TEST_EXPECT(InflateText(MakeDynamic(1, 2, 2, 2, { 1 }, { 0, 1, 0, 1, 1 })) == TEXT("refused"));
        TEST_EXPECT(InflateText(MakeDynamic(0, 0, 1, 0, { 1 }, { 0 })).IsEmpty());

        FDeflateWriter Many;
        FDeflateWriter Far;
        for (FDeflateWriter* Writer : { &Many, &Far })
        {
            // Codes for the block's end and a distance alone, and more zeros than there can be symbols
            Writer->WriteDynamicHeader(Writer == &Many ? 287 : 257, Writer == &Many ? 1 : 31);
            Writer->WriteLength(18, 138);
            Writer->WriteLength(18, 118);
            Writer->WriteLength(1);
            Writer->WriteLength(18, 30);
            Writer->WriteLength(1);
            Writer->Write(0, 8);
            TEST_EXPECT(InflateText(Writer->Bytes) == TEXT("refused"));
        }

        const auto MakeLengths = [](uint32 First, uint32 Repeats, uint32 Last)
        {
            FDeflateWriter Writer;
            Writer.WriteDynamicHeader(257, 1);
            Writer.WriteLength(First, Repeats);
            Writer.WriteLength(18, 138);
            Writer.WriteLength(18, 115);
            Writer.WriteLength(1);
            Writer.WriteLength(Last, 3);
            Writer.Write(0, 8);
            return Writer.Bytes;
        };

        // 257 lengths and a distance's: three zeros, 253, a one for the block's end and a zero
        TEST_EXPECT(InflateText(MakeLengths(17, 3, 0)).IsEmpty() && InflateText(MakeLengths(16, 3, 0)) == TEXT("refused") && InflateText(MakeLengths(17, 3, 17)) == TEXT("refused"));
    }

    TEST_SECTION(TEXT("A gzip member made by hand: its header's checksum, its content's and its content's size are each checked"));
    {
        const auto InflateGzip = [](int32 HeaderError, int32 ContentError, int32 SizeError)
        {
            TArray<uint8> Stream = { 0x1F, 0x8B, 0x08, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF };
            const uint32  HeaderCRC  = CRC32::Generate(Stream.Data(), static_cast<uint64>(Stream.Size())) ^ static_cast<uint32>(HeaderError);
            const uint32  ContentCRC = CRC32::Generate("ab", 2) ^ static_cast<uint32>(ContentError);
            const uint32  Size       = 2u ^ static_cast<uint32>(SizeError);
            Stream.Append({ static_cast<uint8>(HeaderCRC), static_cast<uint8>(HeaderCRC >> 8), 0x01, 0x02, 0x00, 0xFD, 0xFF, 'a', 'b' });
            for (const uint32 Value : { ContentCRC, Size })
            {
                Stream.Append({ static_cast<uint8>(Value), static_cast<uint8>(Value >> 8), static_cast<uint8>(Value >> 16), static_cast<uint8>(Value >> 24) });
            }

            return InflateText(Stream, 64, EStreamKind::Gzip);
        };

        TEST_EXPECT(InflateGzip(0, 0, 0) == TEXT("ab"));
        TEST_EXPECT(InflateGzip(1, 0, 0) == TEXT("refused") && InflateGzip(0x8000, 0, 0) == TEXT("refused"));
        TEST_EXPECT(InflateGzip(0, 1, 0) == TEXT("refused") && InflateGzip(0, 0, 1) == TEXT("refused") && InflateGzip(0, 0, 1 << 24) == TEXT("refused"));
    }

    TEST_SECTION(TEXT("Zstandard frames made by hand: each kind of block, literals and header, and what's reserved, too large, missing or repeats nothing refused, a dictionary by its number"));
    {
        FString Error;
        const FZstdBlock Hello = { 0, { 'h', 'e', 'l', 'l', 'o' } };
        TEST_EXPECT(DecodeZstdText({ 0x20, 5 }, { Hello }, Error) == TEXT("hello") && DecodeZstdText({ 0x30, 5 }, { Hello }, Error) == TEXT("hello"));
        TEST_EXPECT(DecodeZstdText({ 0x00, 0x00 }, { Hello }, Error) == TEXT("hello") && DecodeZstdText({ 0x02, 0x00, 0, 0 }, { Hello }, Error) == TEXT("hello"));
        TEST_EXPECT(DecodeZstdText({ 0x28, 5 }, { Hello }, Error) == TEXT("refused") && Error.Contains(TEXT("reserved")));
        TEST_EXPECT(DecodeZstdText({ 0x22, 0x67, 0x12, 5 }, { Hello }, Error) == TEXT("refused") && Error.Contains(TEXT("dictionary 4711")));
        TEST_EXPECT(DecodeZstdText({ 0x23, 0x67, 0x12, 0, 1, 5 }, { Hello }, Error) == TEXT("refused") && Error.Contains(TEXT("dictionary 16781927")));
        TEST_EXPECT(DecodeZstdText({ 0x23, 0, 0, 0, 0, 5 }, { Hello }, Error) == TEXT("hello"));
        TEST_EXPECT(DecodeZstdText({ 0x20, 6 }, { Hello }, Error) == TEXT("refused") && Error.Contains(TEXT("not the 6")));
        TEST_EXPECT(DecodeZstdText({ 0x00, 0x00 }, { FZstdBlock{ 0, Hello.Bytes, 6 } }, Error) == TEXT("refused") && DecodeZstdText({ 0x00, 0x00 }, { Hello }, Error, 4) == TEXT("refused"));
        TEST_EXPECT(DecodeZstdText({ 0x00, 0x00 }, { FZstdBlock{ 1, { 'a' }, 5 } }, Error, 5) == TEXT("aaaaa") && DecodeZstdText({ 0x00, 0x00 }, { FZstdBlock{ 1, { 'a' }, 5 } }, Error, 4) == TEXT("refused"));
        TEST_EXPECT(DecodeZstdText({ 0x20, 4 }, { Hello }, Error) == TEXT("refused") && Error.Contains(TEXT("block 0")));
        TEST_EXPECT(DecodeZstdText({ 0x20, 5 }, { Hello }, Error, 4) == TEXT("refused") && Error.Contains(TEXT("room")));
        TEST_EXPECT(DecodeZstdText({ 0x00, 0x00 }, { Hello, FZstdBlock{ 3, { 0x10, 'h', 'i', 0 } } }, Error) == TEXT("refused") && Error.Contains(TEXT("block 1")));
        TEST_EXPECT(DecodeZstdText({ 0x00, 0x00 }, { Hello, FZstdBlock{ 1, { 'a' }, 3 }, FZstdBlock{ 0, {} } }, Error) == TEXT("helloaaa"));

        // A window of 1 KiB, and one of nine eighths of it
        TEST_EXPECT(DecodeZstdText({ 0x00, 0x00 }, { FZstdBlock{ 1, { 'a' }, 1024 } }, Error).Length() == 1024 && DecodeZstdText({ 0x00, 0x00 }, { FZstdBlock{ 1, { 'a' }, 1025 } }, Error) == TEXT("refused"));
        TEST_EXPECT(DecodeZstdText({ 0x00, 0x01 }, { FZstdBlock{ 1, { 'a' }, 1152 } }, Error).Length() == 1152 && DecodeZstdText({ 0x00, 0x01 }, { FZstdBlock{ 1, { 'a' }, 1153 } }, Error) == TEXT("refused"));

        // Literals alone, as they are and one repeated, each with a header of one, two and three bytes, and no sequences
        const auto DecodeBlock = [&Error](const TArray<uint8>& Bytes, const TArray<uint8>& Before = {}) { return DecodeZstdText({ 0x00, 0x00 }, { FZstdBlock{ 0, Before }, FZstdBlock{ 2, Bytes } }, Error); };
        TEST_EXPECT(DecodeBlock({ 0x10, 'h', 'i', 0 }) == TEXT("hi") && DecodeBlock({ 0x24, 0x00, 'h', 'i', 0 }) == TEXT("hi") && DecodeBlock({ 0x2C, 0x00, 0x00, 'h', 'i', 0 }) == TEXT("hi"));
        TEST_EXPECT(DecodeBlock({ 0x19, 'h', 0 }) == TEXT("hhh") && DecodeBlock({ 0x35, 0x00, 'h', 0 }) == TEXT("hhh") && DecodeBlock({ 0x3D, 0x00, 0x00, 'h', 0 }) == TEXT("hhh"));
        TEST_EXPECT(DecodeBlock({ 0x10, 'h', 'i', 0, 0 }) == TEXT("refused") && DecodeBlock({ 0x10, 'h', 'i' }) == TEXT("refused") && DecodeBlock({ 0x18, 'h', 'i' }) == TEXT("refused") && DecodeBlock({}) == TEXT("refused"));

        // A compressed block can't be more than the window either, even one that holds no more
        TArray<uint8> Kilobyte = { 0x0C, 0x40, 0x00 };
        for (int32 Index = 0; Index < 1024; ++Index)
        {
            Kilobyte.Add(uint8('k'));
        }

        Kilobyte.Add(uint8(0));
        TEST_EXPECT(DecodeBlock(Kilobyte) == TEXT("refused") && DecodeZstdText({ 0x00, 0x01 }, { FZstdBlock{ 2, Kilobyte } }, Error).Length() == 1024);

        // More literals than there's room for
        TEST_EXPECT(DecodeBlock({ 0xFD, 0xFF, 0xFF, 'h', 0 }) == TEXT("refused") && Error.Contains(TEXT("literals")));

        // Codes of the block before without one, even for no literals, and tables of it, or one of them, though the others are there
        TEST_EXPECT(DecodeBlock({ 0x13, 0x40, 0x00, 0x01, 0 }) == TEXT("refused") && Error.Contains(TEXT("literals")));
        TEST_EXPECT(DecodeBlock({ 0x03, 0x40, 0x00, 0x01, 0 }) == TEXT("refused") && Error.Contains(TEXT("literals")));
        TEST_EXPECT(DecodeBlock({ 0x08, 'a', 1, 0xFC, 0x01 }) == TEXT("refused") && Error.Contains(TEXT("sequences")));
        for (const uint8 Types : { uint8(0xD4), uint8(0x74), uint8(0x5C) })
        {
            TEST_EXPECT(DecodeBlock({ 0x08, 'a', 1, Types, 0, 0, 0x01 }, { 'a', 'b', 'c', 'd' }) == TEXT("refused") && Error.Contains(TEXT("sequences")));
        }

        // Literals coded in the weights of 'a' on, two to a byte with the first's higher, and the last one's left out: with 1, 1 and 2 left,
        // 'a' is 00, 'b' is 01 and 'c' is 1. A stream's bits follow the highest one set
        const auto MakeCoded = [](uint32 Format, uint32 Size, uint32 NumWeights, const TArray<uint8>& Weights, const TArray<uint8>& Streams)
        {
            TArray<uint8> Bytes = { static_cast<uint8>(127 + 96 + 1 + NumWeights) };
            for (int32 Index = 0; Index < 48; ++Index)
            {
                Bytes.Add(uint8(0));
            }

            Bytes.Append(Weights);
            Bytes.Append(Streams);

            const uint32  Header = 2 | (Format << 2) | (Size << 4) | (static_cast<uint32>(Bytes.Size()) << 14);
            TArray<uint8> Block  = { static_cast<uint8>(Header), static_cast<uint8>(Header >> 8), static_cast<uint8>(Header >> 16) };
            Block.Append(Bytes);
            Block.Add(uint8(0));
            return Block;
        };

        TEST_EXPECT(DecodeBlock(MakeCoded(0, 3, 2, { 0x01, 0x10 }, { 0x23 })) == TEXT("abc"));
        TEST_EXPECT(DecodeBlock(MakeCoded(0, 2, 2, { 0x01, 0x10 }, { 0x23 })) == TEXT("refused") && DecodeBlock(MakeCoded(0, 4, 2, { 0x01, 0x10 }, { 0x23 })) == TEXT("refused"));
        TEST_EXPECT(DecodeBlock(MakeCoded(0, 1, 2, { 0x00, 0x00 }, { 0x04 })) == TEXT("refused"));

        // Many of a bit each, in room for them and in less, and codes that go on past the block
        TArray<uint8> Ones;
        Ones.Reset(100, uint8(0xFF));
        Ones.Last() = 1;
        const TArray<uint8> Many = MakeCoded(0, 792, 2, { 0x01, 0x10 }, Ones);
        TEST_EXPECT(DecodeBlock(Many).Length() == 792 && DecodeZstdText({ 0x00, 0x00 }, { FZstdBlock{ 2, Many } }, Error, 16) == TEXT("refused") && Error.Contains(TEXT("literals")));
        TArray<uint8> PastBlock = MakeCoded(0, 3, 2, { 0x01, 0x10 }, { 0x23 });
        PastBlock[2] = 0xFF;
        TEST_EXPECT(DecodeBlock(PastBlock) == TEXT("refused") && Error.Contains(TEXT("literals")));

        // Weights that leave three of eight, which no last one fills, and ones whose longest codes would be none
        TEST_EXPECT(DecodeBlock(MakeCoded(0, 1, 4, { 0x01, 0x11, 0x20 }, { 0x08 })) == TEXT("refused") && DecodeBlock(MakeCoded(0, 1, 2, { 0x02, 0x20 }, { 0x04 })) == TEXT("refused"));

        // Four streams, of two, two, two and none, which fewer than six can't have
        TEST_EXPECT(DecodeBlock(MakeCoded(1, 6, 2, { 0x01, 0x10 }, { 1, 0, 1, 0, 1, 0, 0x11, 0x14, 0x11, 0x01 })) == TEXT("abbaab"));
        TEST_EXPECT(DecodeBlock(MakeCoded(1, 5, 2, { 0x01, 0x10 }, { 1, 0, 1, 0, 1, 0, 0x11, 0x14, 0x11, 0x01 })) == TEXT("refused"));
        TEST_EXPECT(DecodeBlock(MakeCoded(1, 6, 2, { 0x01, 0x10 }, { 1, 0, 1, 0, 9, 0, 0x11, 0x14, 0x11, 0x01 })) == TEXT("refused"));

        // One sequence of a table of one symbol each: a literal, an offset's code and a match of three
        const auto MakeSequence = [](uint8 LiteralLength, uint8 Offset, uint8 Bits, uint8 Types = 0x54)
        {
            return TArray<uint8>{ 0x08, 'x', 1, Types, LiteralLength, Offset, 0, Bits };
        };

        TEST_EXPECT(DecodeBlock(MakeSequence(1, 0, 0x01)) == TEXT("xxxx") && DecodeBlock(MakeSequence(1, 0, 0x01, 0x55)) == TEXT("refused"));
        TEST_EXPECT(DecodeBlock(MakeSequence(1, 0, 0x02)) == TEXT("refused") && DecodeBlock(MakeSequence(1, 0, 0x00)) == TEXT("refused") && DecodeBlock(MakeSequence(36, 0, 0x01)) == TEXT("refused"));
        TEST_EXPECT(DecodeBlock(MakeSequence(1, 32, 0x01)) == TEXT("refused") && DecodeBlock(MakeSequence(1, 2, 0x05), { 'a', 'b' }) == TEXT("abxbxb"));
        TEST_EXPECT(DecodeBlock(MakeSequence(1, 2, 0x05)) == TEXT("refused"));

        // The literals left after it, in room for them and in less
        const TArray<uint8> Left = { 0x10, 'x', 'y', 1, 0x54, 1, 0, 0, 0x01 };
        TEST_EXPECT(DecodeZstdText({ 0x00, 0x00 }, { FZstdBlock{ 2, Left } }, Error, 5) == TEXT("xxxxy") && DecodeZstdText({ 0x00, 0x00 }, { FZstdBlock{ 2, Left } }, Error, 4) == TEXT("refused"));

        // The longest code of literals, 65536 and 16 bits more, of which there are 65541, and a match of three
        TArray<uint8> Longest = { 0x5C, 0x00, 0x10 };
        for (int32 Index = 0; Index < 65541; ++Index)
        {
            Longest.Add(static_cast<uint8>('a' + Index % 23));
        }

        Longest.Append({ 1, 0x54, 35, 0, 0, 0x05, 0x00, 0x01 });
        const FString Text  = DecodeZstdText({ 0x00, 0x38 }, { FZstdBlock{ 2, Longest } }, Error, 70000);
        const CHAR_T  Final = static_cast<CHAR_T>('a' + 65540 % 23);
        TEST_EXPECT(Text.Length() == 65544 && Text[65539] == Final - 1 && Text[65540] == Final && Text[65541] == Final && Text[65543] == Final);

        // Offsets of 1 to 3 after a literal are the last ones, 1, 4 and 8 to start with, and without one the second, the third and the first less one
        const TArray<uint8> Letters = { 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h' };
        TEST_EXPECT(DecodeBlock(MakeSequence(1, 1, 0x02), Letters) == TEXT("abcdefghxfgh") && DecodeBlock(MakeSequence(1, 1, 0x03), Letters) == TEXT("abcdefghxbcd"));
        const auto MakeMatch = [](uint8 Offset, uint8 Bits) { return TArray<uint8>{ 0x00, 1, 0x54, 0, Offset, 0, Bits }; };
        TEST_EXPECT(DecodeBlock(MakeMatch(0, 0x01), Letters) == TEXT("abcdefghefg") && DecodeBlock(MakeMatch(1, 0x02), Letters) == TEXT("abcdefghabc") && DecodeBlock(MakeMatch(1, 0x03), Letters) == TEXT("refused"));

        // As many sequences as take three bytes to count: matches of three from 4 and 1 back in turns
        TArray<uint8> Turns = Letters;
        for (int32 Index = 0; Index < 0x7F05 * 3; ++Index)
        {
            Turns.Add(uint8(Turns[Turns.Size() - ((Index / 3) % 2 == 0 ? 4 : 1)]));
        }

        const FString Turned = DecodeZstdText({ 0x00, 0x38 }, { FZstdBlock{ 0, Letters }, FZstdBlock{ 2, { 0x00, 0xFF, 5, 0, 0x54, 0, 0, 0, 0x01 } } }, Error, 100000);
        TEST_EXPECT(Turned == FBinaryReader(Turns.Data(), static_cast<uint64>(Turns.Size())).ReadString(static_cast<uint64>(Turns.Size())));

        // Which are kept from block to block: 5, then the one before it, 1, then that less one of 4, and the tables again
        const FZstdBlock First = { 2, MakeMatch(3, 0x08) };
        TEST_EXPECT(DecodeZstdText({ 0x00, 0x00 }, { FZstdBlock{ 0, Letters }, First }, Error) == TEXT("abcdefghdef"));
        TEST_EXPECT(DecodeZstdText({ 0x00, 0x00 }, { FZstdBlock{ 0, Letters }, First, FZstdBlock{ 2, MakeMatch(0, 0x01) } }, Error) == TEXT("abcdefghdeffff"));
        TEST_EXPECT(DecodeZstdText({ 0x00, 0x00 }, { FZstdBlock{ 0, Letters }, First, FZstdBlock{ 2, MakeMatch(1, 0x02) } }, Error) == TEXT("abcdefghdefhde"));
        TEST_EXPECT(DecodeZstdText({ 0x00, 0x00 }, { FZstdBlock{ 0, Letters }, First, FZstdBlock{ 2, MakeMatch(1, 0x03) } }, Error) == TEXT("abcdefghdefhde"));
        TEST_EXPECT(DecodeZstdText({ 0x00, 0x00 }, { FZstdBlock{ 0, Letters }, First, FZstdBlock{ 2, { 0x00, 1, 0xFC, 0x08 } } }, Error) == TEXT("abcdefghdefghd"));

        // Frames to skip, whose size mustn't pass the data
        const auto Skips = [&Error](const TArray<uint8>& Stream)
        {
            TArray64<uint8> Bytes;
            uint64          Written = 1;
            return DecodeStream(EStreamKind::Zstd, Stream.Data(), static_cast<uint64>(Stream.Size()), 16, Bytes, Written, Error) && Written == 0;
        };

        TEST_EXPECT(Skips({ 0x50, 0x2A, 0x4D, 0x18, 4, 0, 0, 0, 1, 2, 3, 4 }) && Skips({ 0x5F, 0x2A, 0x4D, 0x18, 0, 0, 0, 0 }));
        TEST_EXPECT(!Skips({ 0x50, 0x2A, 0x4D, 0x18, 5, 0, 0, 0, 1, 2, 3, 4 }) && !Skips({ 0x50, 0x2A, 0x4D, 0x18, 4, 0, 0 }) && !Skips({ 0x60, 0x2A, 0x4D, 0x18, 0, 0, 0, 0 }));

        // A dictionary's frame of the library's own
        TEST_EXPECT(!ZstdFixtures.IsEmpty() && ZstdFixtures.Last().Kind == EStreamKind::ZstdRefused);
        if (!ZstdFixtures.IsEmpty())
        {
            const TArray<uint8>& Stream = ZstdFixtures.Last().Stream;
            TArray64<uint8>      Bytes;
            uint64               Written = 0;
            TEST_EXPECT(!DecodeStream(EStreamKind::Zstd, Stream.Data(), static_cast<uint64>(Stream.Size()), 1000, Bytes, Written, Error) && Error.Contains(TEXT("dictionary 4711")));
        }
    }

    TEST_SECTION(TEXT("None of these streams, refused or not, was written past the room it was given"));
    {
        TEST_EXPECT(NumOverruns == 0);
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

        // The same bytes again and again, from two on to more than are copied at once, with noise after them so that they aren't at the end
        for (int32 Period = 2; Period < 40; ++Period)
        {
            TArray<uint8> Periodic;
            for (int32 Index = 0; Index < 1000; ++Index)
            {
                Periodic.Add(Noise[Index % Period]);
            }

            Periodic.Append(Noise.Data() + 100, 600);
            TEST_EXPECT(RoundTrips(Periodic, Size) && Size < 720);
        }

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
