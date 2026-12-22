#include "MathTest.h"

#include <Core/Math/Math.h>

bool TestMipCounts()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Math::MaxMipLevelsFromExtent counts the halvings of the largest side down to 1"));
    {
        const auto CountHalvings = [](uint32 Size)
        {
            uint32 Count = 0;
            for (; Size > 0; Size >>= 1)
            {
                ++Count;
            }

            return Count;
        };

        int32 NumWrong = 0;
        for (uint32 Size = 1; Size <= 65536; ++Size)
        {
            const uint32 Expected = CountHalvings(Size);
            NumWrong += Math::MaxMipLevelsFromExtent(Size, 1, 1) != Expected || Math::MaxMipLevelsFromExtent(1, Size, 0) != Expected || Math::MaxMipLevelsFromExtent(1, 1, Size) != Expected;
        }

        for (uint32 Bit = 17; Bit < 32; ++Bit)
        {
            const uint32 Size = 1u << Bit;
            NumWrong += Math::MaxMipLevelsFromExtent(Size - 1, 1, 1) != Bit || Math::MaxMipLevelsFromExtent(Size, 1, 1) != Bit + 1 || Math::MaxMipLevelsFromExtent(Size + 1, 1, 1) != Bit + 1;
        }

        TEST_EXPECT(NumWrong == 0);
        TEST_EXPECT(Math::MaxMipLevelsFromExtent(0xFFFFFFFF, 1, 1) == 32);
        TEST_EXPECT(Math::MaxMipLevelsFromExtent(0, 0, 0) == 1 && Math::MipCountFromDimension(0) == 0);
    }

    TEST_END();
}
