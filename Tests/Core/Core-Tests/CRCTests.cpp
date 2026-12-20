#include "CRCTests.h"

#include <Core/Containers/Array.h>
#include <Core/Misc/CRC.h>

#include "TestCommon/TestMacros.h"

// Bytes that aren't a pattern a CRC could sum by accident
static TArray<uint8> MakeBytes(int64 Count)
{
    TArray<uint8> Bytes;
    Bytes.ResizeUninitialized(static_cast<int32>(Count));
    uint32 State = 0x12345678;
    for (int64 Index = 0; Index < Count; ++Index)
    {
        State = State * 1664525u + 1013904223u;
        Bytes[static_cast<int32>(Index)] = static_cast<uint8>(State >> 24);
    }

    return Bytes;
}

bool CRC_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Generate gives CRC-32's check value, and sums a stream a block at a time"));
    {
        const char* Check = "123456789";
        TEST_EXPECT(CRC32::Generate(Check, 9) == 0xCBF43926u);
        TEST_EXPECT(CRC32::Generate(Check + 4, 5, CRC32::Generate(Check, 4)) == 0xCBF43926u);
        TEST_EXPECT(CRC32::Generate(Check, 0) == 0u);
    }

    TEST_SECTION(TEXT("Combine gives the CRC of two blocks one after the other, wherever they're split"));
    {
        const TArray<uint8> Bytes = MakeBytes(4099);
        const uint32        Whole = CRC32::Generate(Bytes.Data(), 4099);
        bool                bAll  = true;
        for (int32 Split : { 0, 1, 7, 8, 9, 1000, 4095, 4098, 4099 })
        {
            const uint32 First  = CRC32::Generate(Bytes.Data(), Split);
            const uint32 Second = CRC32::Generate(Bytes.Data() + Split, 4099 - Split);
            bAll = bAll && CRC32::Combine(First, Second, 4099 - Split) == Whole;
        }

        TEST_EXPECT(bAll);

        // Three blocks, combined left to right
        const uint32 Three = CRC32::Combine(CRC32::Combine(CRC32::Generate(Bytes.Data(), 100), CRC32::Generate(Bytes.Data() + 100, 2000), 2000),
                                            CRC32::Generate(Bytes.Data() + 2100, 1999), 1999);
        TEST_EXPECT(Three == Whole);
    }

    TEST_SECTION(TEXT("GenerateParallel matches Generate below, at and around its block sizes"));
    {
        const TArray<uint8> Bytes = MakeBytes((int64(41) << 20) + 3);
        bool                bAll  = true;
        for (int64 Size : { int64(1000), (int64(16) << 20) - 1, int64(16) << 20, (int64(16) << 20) + 1, int64(20) << 20, (int64(41) << 20) + 3 })
        {
            bAll = bAll && CRC32::GenerateParallel(Bytes.Data(), static_cast<uint64>(Size)) == CRC32::Generate(Bytes.Data(), static_cast<uint64>(Size));
        }

        TEST_EXPECT(bAll);
    }

    TEST_END();
}
