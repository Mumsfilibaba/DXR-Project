#include "Core/Math/Float.h"

#if PLATFORM_WINDOWS && PLATFORM_ARCHITECTURE_X86_64
    #define HALF_INSTRUCTIONS (1)
    #include <intrin.h>
#else
    #define HALF_INSTRUCTIONS (0)
#endif

#if HALF_INSTRUCTIONS
// Whether the processor converts halves itself (F16C) and Windows keeps the AVX registers that takes
static bool HasHalfInstructions()
{
    int32 Registers[4] = {};
    __cpuid(Registers, 1);

    static constexpr int32 Needed = (1 << 27) | (1 << 28) | (1 << 29);
    return (Registers[2] & Needed) == Needed && (_xgetbv(0) & 6) == 6;
}

static const bool bHalfInstructions = HasHalfInstructions();
#endif

void FFloat16::FromFloats(const float* Source, uint16* Destination, int64 Count)
{
    int64 Index = 0;

#if HALF_INSTRUCTIONS
    if (bHalfInstructions)
    {
        for (; Index + 8 <= Count; Index += 8)
        {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(Destination + Index), _mm256_cvtps_ph(_mm256_loadu_ps(Source + Index), _MM_FROUND_TO_NEAREST_INT));
        }

        _mm256_zeroupper();
    }
#endif

    for (; Index < Count; ++Index)
    {
        Destination[Index] = FFloat16(Source[Index]).Encoded;
    }
}

void FFloat16::ToFloats(const uint16* Source, float* Destination, int64 Count)
{
    int64 Index = 0;

#if HALF_INSTRUCTIONS
    if (bHalfInstructions)
    {
        for (; Index + 8 <= Count; Index += 8)
        {
            _mm256_storeu_ps(Destination + Index, _mm256_cvtph_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(Source + Index))));
        }

        _mm256_zeroupper();
    }
#endif

    for (; Index < Count; ++Index)
    {
        FFloat16 Half;
        Half.Encoded       = Source[Index];
        Destination[Index] = Half.GetFloat();
    }
}
