#include "MathTest.h"

#include <Core/Math/Float.h>

static float DecodeHalf(uint16 Bits)
{
    FFloat16 Half;
    Half.Encoded = Bits;
    return Half.GetFloat();
}

bool TestFloat16()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("FFloat16::GetFloat (normal values)"));
    TEST_EXPECT(DecodeHalf(0x3C00) == 1.0f);
    TEST_EXPECT(DecodeHalf(0x3800) == 0.5f);
    TEST_EXPECT(DecodeHalf(0xC000) == -2.0f);
    TEST_EXPECT(DecodeHalf(0x7BFF) == 65504.0f);
    TEST_EXPECT(DecodeHalf(0x0400) == 6.103515625e-5f);

    TEST_SECTION(TEXT("FFloat16::GetFloat (zero and infinity)"));
    TEST_EXPECT(DecodeHalf(0x0000) == 0.0f);
    TEST_EXPECT(DecodeHalf(0x8000) == 0.0f);
    TEST_EXPECT(DecodeHalf(0x7C00) == TNumericLimits<float>::Infinity());

    TEST_SECTION(TEXT("FFloat16::GetFloat (subnormals count steps of 2^-24)"));
    TEST_EXPECT(DecodeHalf(0x0001) == 5.9604644775390625e-8f);
    TEST_EXPECT(DecodeHalf(0x0200) == 3.0517578125e-5f);
    TEST_EXPECT(DecodeHalf(0x03FF) == 6.0975551605224609375e-5f);
    TEST_EXPECT(DecodeHalf(0x8001) == -5.9604644775390625e-8f);

    TEST_SECTION(TEXT("FFloat16::SetFloat (normal values)"));
    TEST_EXPECT(FFloat16(1.0f).Encoded == 0x3C00);
    TEST_EXPECT(FFloat16(-2.0f).Encoded == 0xC000);
    TEST_EXPECT(FFloat16(0.5f).Encoded == 0x3800);

    TEST_END();
}
