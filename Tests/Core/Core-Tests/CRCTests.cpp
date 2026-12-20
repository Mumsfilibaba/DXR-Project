#include "CRCTests.h"

#include <Core/Containers/Array.h>
#include <Core/Misc/CRC.h>

#include "TestCommon/TestMacros.h"

// CRC32::GenerateParallel needs the task graph, which these tests start and the container tests don't; Combine is tested there
bool CRCParallel_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("GenerateParallel matches Generate below, at and around its block sizes"));
    {
        TArray<uint8> Bytes;
        Bytes.ResizeUninitialized((41 << 20) + 3);
        uint32 State = 0x12345678u;
        for (uint8& Byte : Bytes)
        {
            State = State * 1664525u + 1013904223u;
            Byte  = static_cast<uint8>(State >> 24);
        }

        bool bAll = true;
        for (int64 Size : { int64(1000), (int64(16) << 20) - 1, int64(16) << 20, (int64(16) << 20) + 1, int64(20) << 20, (int64(41) << 20) + 3 })
        {
            bAll = bAll && CRC32::GenerateParallel(Bytes.Data(), static_cast<uint64>(Size)) == CRC32::Generate(Bytes.Data(), static_cast<uint64>(Size));
        }

        TEST_EXPECT(bAll);
    }

    TEST_END();
}
