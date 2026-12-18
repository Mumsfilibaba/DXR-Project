#include "SourceFormatsTests.h"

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
