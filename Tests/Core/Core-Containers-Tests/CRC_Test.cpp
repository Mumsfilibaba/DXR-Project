#include "CRC_Test.h"

#if RUN_CRC_TEST
#include "TestUtils.h"

#include <Core/Misc/CRC.h>
#include <Core/Templates/CString.h>

static uint32 CRCOf(const ANSICHAR* Text)
{
    return CRC32::Generate(Text, static_cast<uint64>(TCString<ANSICHAR>::Strlen(Text)));
}

// CRC-32 a bit at a time, as its definition gives it
static uint32 ReferenceCRC(const uint8* Bytes, uint64 Size, uint32 Previous)
{
    uint32 Result = ~Previous;
    for (uint64 Index = 0; Index < Size; ++Index)
    {
        Result ^= Bytes[Index];
        for (int32 Bit = 0; Bit < 8; ++Bit)
        {
            Result = (Result >> 1) ^ ((Result & 1) * 0xEDB88320u);
        }
    }

    return ~Result;
}

bool CRC_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("CRC32 known-answer vectors (IEEE / zlib)"));
    {
        TEST_EXPECT_EQ(CRC32::Generate("", 0), 0x00000000u);
        TEST_EXPECT_EQ(CRCOf("a"), 0xE8B7BE43u);
        TEST_EXPECT_EQ(CRCOf("abc"), 0x352441C2u);
        TEST_EXPECT_EQ(CRCOf("123456789"), 0xCBF43926u);
        TEST_EXPECT_EQ(CRCOf("The quick brown fox jumps over the lazy dog"), 0x414FA339u);
    }

    TEST_SECTION(TEXT("CRC32 over every length to 300 at every alignment, and continued from an earlier sum, as a bit at a time gives it"));
    {
        uint8  Bytes[320];
        uint32 State = 12345u;
        for (uint8& Byte : Bytes)
        {
            State = State * 1103515245u + 12345u;
            Byte  = static_cast<uint8>(State >> 16);
        }

        bool bMatches = true;
        for (uint64 Offset = 0; Offset < 8; ++Offset)
        {
            for (uint64 Size = 0; Size <= 300; ++Size)
            {
                bMatches = bMatches && CRC32::Generate(Bytes + Offset, Size) == ReferenceCRC(Bytes + Offset, Size, 0);
                bMatches = bMatches && CRC32::Generate(Bytes + Offset, Size, 0x9E3779B9u) == ReferenceCRC(Bytes + Offset, Size, 0x9E3779B9u);
            }
        }

        TEST_EXPECT(bMatches);
        TEST_EXPECT_EQ(CRC32::Generate(Bytes + 100, 200, CRC32::Generate(Bytes, 100)), CRC32::Generate(Bytes, 300));
    }

    TEST_SECTION(TEXT("CRC32::Combine gives the CRC of two blocks one after the other, wherever they're split, and of three left to right"));
    {
        uint8  Bytes[4099];
        uint32 State = 0x12345678u;
        for (uint8& Byte : Bytes)
        {
            State = State * 1664525u + 1013904223u;
            Byte  = static_cast<uint8>(State >> 24);
        }

        const uint32 Whole = ReferenceCRC(Bytes, 4099, 0);
        bool         bAll  = true;
        for (uint64 Split : { 0, 1, 7, 8, 9, 1000, 4095, 4098, 4099 })
        {
            bAll = bAll && CRC32::Combine(CRC32::Generate(Bytes, Split), CRC32::Generate(Bytes + Split, 4099 - Split), 4099 - Split) == Whole;
        }

        TEST_EXPECT(bAll);

        const uint32 Three = CRC32::Combine(CRC32::Combine(CRC32::Generate(Bytes, 100), CRC32::Generate(Bytes + 100, 2000), 2000), CRC32::Generate(Bytes + 2100, 1999), 1999);
        TEST_EXPECT_EQ(Three, Whole);
    }

    TEST_SECTION(TEXT("CRC32 determinism / distinctness"));
    {
        TEST_EXPECT_EQ(CRCOf("abc"), CRCOf("abc"));
        TEST_EXPECT(CRCOf("abc") != CRCOf("abd"));
    }

    TEST_END();
}
#endif
