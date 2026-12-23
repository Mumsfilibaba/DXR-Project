#include "MathTest.h"

#include <Core/Containers/Array.h>
#include <Core/Math/Float.h>
#include <Core/Memory/Memory.h>
#include <Core/Templates/NumericLimits.h>
#include <Core/Templates/Utility/BitCast.h>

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
    TEST_EXPECT(DecodeHalf(0x8000) == 0.0f && BitCast<uint32>(DecodeHalf(0x0000)) == 0 && BitCast<uint32>(DecodeHalf(0x8000)) == 0x80000000u);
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

    TEST_SECTION(TEXT("FFloat16::SetFloat (rounds to the nearest half, ties to the even one)"));
    TEST_EXPECT(FFloat16(1.0f + 0.75f / 1024.0f).Encoded == 0x3C01);
    TEST_EXPECT(FFloat16(1.0f + 0.5f / 1024.0f).Encoded == 0x3C00);
    TEST_EXPECT(FFloat16(1.0f + 1.5f / 1024.0f).Encoded == 0x3C02);
    TEST_EXPECT(FFloat16(-(1.0f + 0.75f / 1024.0f)).Encoded == 0xBC01);
    TEST_EXPECT(FFloat16(2047.5f / 1024.0f).Encoded == 0x4000);

    TEST_SECTION(TEXT("FFloat16::SetFloat (keeps values up to 65504, and rounds past it to infinity)"));
    TEST_EXPECT(FFloat16(40000.0f).GetFloat() == 40000.0f);
    TEST_EXPECT(FFloat16(65504.0f).Encoded == 0x7BFF);
    TEST_EXPECT(FFloat16(65519.0f).Encoded == 0x7BFF);
    TEST_EXPECT(FFloat16(65520.0f).Encoded == 0x7C00);
    TEST_EXPECT(FFloat16(-1.0e9f).Encoded == 0xFC00);

    TEST_SECTION(TEXT("FFloat16::SetFloat (subnormals round too, and NaN stays NaN)"));
    TEST_EXPECT(FFloat16(5.9604644775390625e-8f).Encoded == 0x0001);
    TEST_EXPECT(FFloat16(5.9604644775390625e-8f * 0.5f).Encoded == 0x0000);
    TEST_EXPECT(FFloat16(5.9604644775390625e-8f * 0.75f).Encoded == 0x0001);
    TEST_EXPECT(FFloat16(5.9604644775390625e-8f * 1023.5f).Encoded == 0x0400);
    TEST_EXPECT(FFloat16(1.0e-10f).Encoded == 0x0000);

    const FFloat16 NotANumber(TNumericLimits<float>::NaN());
    TEST_EXPECT((NotANumber.Encoded & 0x7C00) == 0x7C00 && (NotANumber.Encoded & 0x03FF) != 0);
    TEST_EXPECT(FFloat16(TNumericLimits<float>::Infinity()).Encoded == 0x7C00);

    TEST_SECTION(TEXT("FFloat16::ToFloats and FromFloats (every half, and floats around every rounding, as one at a time)"));
    {
        // Every half, from an odd start and to an odd end, so both the wide loop and what's left over are read
        TArray<uint16> Halves;
        for (int32 Bits = 0; Bits < 65536; ++Bits)
        {
            Halves.Add(static_cast<uint16>(Bits));
        }

        const int32   Count = Halves.Size() - 3;
        TArray<float> Floats;
        Floats.Resize(Count);
        FFloat16::ToFloats(Halves.Data() + 1, Floats.Data(), Count);

        // By their bits, as fast floating-point math takes a NaN for equal to itself; the quiet bit is all a NaN may differ in
        bool bWidened = true;
        for (int32 Index = 0; Index < Count; ++Index)
        {
            const float Expected     = DecodeHalf(Halves[Index + 1]);
            uint32      ExpectedBits = 0;
            uint32      Bits         = 0;
            Memory::Memcpy(&ExpectedBits, &Expected, sizeof(float));
            Memory::Memcpy(&Bits, &Floats[Index], sizeof(float));
            const uint32 QuietBit = (ExpectedBits & 0x7FFFFFFFu) > 0x7F800000u ? 0x00400000u : 0u;
            bWidened = bWidened && (Bits | QuietBit) == (ExpectedBits | QuietBit);
        }

        TEST_EXPECT(bWidened);

        // Each finite half, the point midway to the next and the floats either side of both, of either sign, with infinities, NaN and floats
        // past a half's range at both ends
        TArray<float> Sources = { TNumericLimits<float>::Infinity(), -TNumericLimits<float>::Infinity(), TNumericLimits<float>::NaN(), 65504.0f, 65519.996f, 65520.0f, 1.0e30f, 1.0e-30f, -0.0f };
        for (int32 Bits = 0; Bits < 0x7BFF; ++Bits)
        {
            const float Low    = DecodeHalf(static_cast<uint16>(Bits));
            const float Middle = Low + (DecodeHalf(static_cast<uint16>(Bits + 1)) - Low) * 0.5f;
            for (const float Value : { Low, Middle })
            {
                uint32 Encoded = 0;
                Memory::Memcpy(&Encoded, &Value, sizeof(float));
                for (int32 Step = Encoded > 0 ? -1 : 0; Step <= 1; ++Step)
                {
                    const uint32 Stepped = Encoded + static_cast<uint32>(Step);
                    float        Source  = 0.0f;
                    Memory::Memcpy(&Source, &Stepped, sizeof(float));
                    Sources.Add(Bits & 1 ? -Source : Source);
                }
            }
        }

        TArray<uint16> Narrowed;
        Narrowed.Resize(Sources.Size());
        FFloat16::FromFloats(Sources.Data(), Narrowed.Data(), Sources.Size());
        bool bNarrowed = Sources.Size() > 180000;
        for (int32 Index = 0; Index < Sources.Size(); ++Index)
        {
            bNarrowed = bNarrowed && Narrowed[Index] == FFloat16(Sources[Index]).Encoded;
        }

        TEST_EXPECT(bNarrowed);
    }

    TEST_END();
}
