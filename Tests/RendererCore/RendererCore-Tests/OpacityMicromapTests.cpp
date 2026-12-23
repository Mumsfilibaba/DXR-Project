#include "OpacityMicromapTests.h"

#include <Core/Containers/Array.h>
#include <Core/Math/Math.h>
#include <Core/Math/Random.h>
#include <Core/Time/ElapsedTime.h>
#include <RendererCore/RayTracing/OpacityMicromapBakeInputs.h>
#include <RendererCore/RayTracing/OpacityMicromapCPUBaker.h>
#include <RendererCore/RayTracing/OpacityMicromapStates.h>

#include "TestCommon/TestMacros.h"

#include <cmath>
#include <limits>

static constexpr double CUTOFF_VALUE      = FOpacityMicromapBaker::Cutoff;
static constexpr int32  INDEX_TRANSPARENT = static_cast<int32>(EOpacityMicromapSpecialIndex::FullyTransparent);
static constexpr int32  INDEX_OPAQUE      = static_cast<int32>(EOpacityMicromapSpecialIndex::FullyOpaque);
static constexpr int32  INDEX_UNKNOWN     = static_cast<int32>(EOpacityMicromapSpecialIndex::FullyUnknownOpaque);

struct FTestMask
{
    TArray<float> Values;
    int32         Width  = 0;
    int32         Height = 0;
};

static FOpacityMicromapCPUBakeRequest MakeRequest(const FTestMask& Mask, uint32 NumTriangles, ESamplerMode AddressU = ESamplerMode::Wrap, ESamplerMode AddressV = ESamplerMode::Wrap)
{
    FOpacityMicromapCPUBakeRequest Request;
    Request.NumTriangles  = NumTriangles;
    Request.Mask.Values   = TArrayView<const float>(Mask.Values.Data(), Mask.Values.Size());
    Request.Mask.Width    = static_cast<uint32>(Mask.Width);
    Request.Mask.Height   = static_cast<uint32>(Mask.Height);
    Request.Mask.Format   = EFormat::R32_Float;
    Request.Mask.AddressU = AddressU;
    Request.Mask.AddressV = AddressV;
    Request.Mask.Filter   = ESamplerFilter::MinMagMipLinear;
    return Request;
}

static bool BakeTriangles(const TArray<FVector2>& TexCoords, const FOpacityMicromapCPUBakeRequest& Request, const FOpacityMicromapBakeSettings& Settings, FOpacityMicromapBakeResult& OutResult)
{
    TArray<uint32> Indices;
    for (int32 Index = 0; Index < TexCoords.Size(); ++Index)
    {
        Indices.Add(static_cast<uint32>(Index));
    }

    FOpacityMicromapCPUBakeGeometry Geometry;
    Geometry.TexCoords = TArrayView<const FVector2>(TexCoords.Data(), TexCoords.Size());
    Geometry.Indices   = TArrayView<const uint32>(Indices.Data(), Indices.Size());

    TArray<FOpacityMicromapBakeResult> Results;
    if (!OpacityMicromapCPUBaker::Bake(Geometry, TArrayView<const FOpacityMicromapCPUBakeRequest>(&Request, 1), Settings, Results) || Results.Size() != 1)
    {
        return false;
    }

    OutResult = Results[0];
    return OutResult.bBaked;
}

// Which micro-triangle of a triangle at Level holds a point, found from the point: each level's child is the corner whose weight is over a half,
// or the middle one, whose vertices run the other way round
static uint32 FindMicroTriangle(double U, double V, uint32 Level)
{
    double Weight0 = 1.0 - U - V;
    double Weight1 = U;
    double Weight2 = V;
    uint32 Index   = 0;

    for (uint32 Step = 0; Step < Level; ++Step)
    {
        const double Old0 = Weight0;
        const double Old1 = Weight1;
        const double Old2 = Weight2;

        if (Old0 >= 0.5)
        {
            Index   = Index * 4;
            Weight0 = 2.0 * Old0 - 1.0;
            Weight1 = 2.0 * Old1;
            Weight2 = 2.0 * Old2;
        }
        else if (Old1 >= 0.5)
        {
            Index   = Index * 4 + 2;
            Weight0 = 2.0 * Old0;
            Weight1 = 2.0 * Old1 - 1.0;
            Weight2 = 2.0 * Old2;
        }
        else if (Old2 >= 0.5)
        {
            Index   = Index * 4 + 3;
            Weight0 = 2.0 * Old1;
            Weight1 = 2.0 * Old0;
            Weight2 = 2.0 * Old2 - 1.0;
        }
        else
        {
            Index   = Index * 4 + 1;
            Weight0 = 1.0 - 2.0 * Old1;
            Weight1 = 1.0 - 2.0 * Old0;
            Weight2 = 1.0 - 2.0 * Old2;
        }
    }

    return Index;
}

static int64 WrapTexel(int64 Texel, int64 Size, ESamplerMode Address)
{
    if (Address == ESamplerMode::Clamp)
    {
        return Texel < 0 ? 0 : (Texel >= Size ? Size - 1 : Texel);
    }

    // Mirrored, every other copy runs backwards
    const int64 Copy  = Texel >= 0 ? Texel / Size : -((-Texel + Size - 1) / Size);
    const int64 Local = Texel - Copy * Size;
    return Address == ESamplerMode::Mirror && Copy % 2 != 0 ? Size - 1 - Local : Local;
}

// The opacity the alpha test filters at a texture coordinate, in double precision
static double SampleOpacity(const FOpacityMicromapCPUBakeMask& Mask, double U, double V)
{
    const double X      = U * Mask.Width - 0.5;
    const double Y      = V * Mask.Height - 0.5;
    const double FloorX = std::floor(X);
    const double FloorY = std::floor(Y);

    double Corners[4];
    for (int32 Corner = 0; Corner < 4; ++Corner)
    {
        const int64 TexelX = WrapTexel(static_cast<int64>(FloorX) + (Corner & 1), Mask.Width, Mask.AddressU);
        const int64 TexelY = WrapTexel(static_cast<int64>(FloorY) + (Corner >> 1), Mask.Height, Mask.AddressV);
        const double Value = Mask.Values[static_cast<int32>(TexelY * Mask.Width + TexelX)];
        Corners[Corner] = (Mask.bInvert ? 1.0 - Value : Value) * Mask.OpacityFactor;
    }

    const double Top    = Corners[0] + (Corners[1] - Corners[0]) * (X - FloorX);
    const double Bottom = Corners[2] + (Corners[3] - Corners[2]) * (X - FloorX);
    return Top + (Bottom - Top) * (Y - FloorY);
}

// The level a triangle was baked at, or -1 when it takes a special index
static int32 GetLevel(const FOpacityMicromapBakeResult& Result, int32 Triangle)
{
    const int32 Index = Result.Indices[Triangle];
    return Index >= 0 ? static_cast<int32>(Result.Entries[Index].SubdivisionLevel) : -1;
}

static uint8 GetState(const FOpacityMicromapBakeResult& Result, int32 Triangle, uint32 MicroTriangle)
{
    const int32 Index = Result.Indices[Triangle];
    if (Index < 0)
    {
        return static_cast<uint8>(-1 - Index);
    }

    const uint8* Data = Result.Data.Data() + Result.Entries[Index].DataOffset;
    return static_cast<uint8>((Data[MicroTriangle / 4] >> ((MicroTriangle % 4) * 2)) & 3u);
}

struct FBakeCheck
{
    int32 NumWrong     = 0;
    int32 NumLoose     = 0;
    int32 NumTight     = 0;
    int32 NumOpaque    = 0;
    int32 NumClear     = 0;
    int32 NumUnknown   = 0;
    int32 NumUnsampled = 0;
};

// The most the opacity changes from one texel to the next
static double GetSteepestStep(const FOpacityMicromapCPUBakeMask& Mask)
{
    double Steepest = 0.0;
    for (uint32 Y = 0; Y < Mask.Height; ++Y)
    {
        for (uint32 X = 0; X < Mask.Width; ++X)
        {
            const double Value = Mask.Values[static_cast<int32>(Y * Mask.Width + X)];
            const double Right = Mask.Values[static_cast<int32>(Y * Mask.Width + (X + 1) % Mask.Width)];
            const double Below = Mask.Values[static_cast<int32>(((Y + 1) % Mask.Height) * Mask.Width + X)];
            Steepest = std::fmax(Steepest, std::fmax(std::fabs(Value - Right), std::fabs(Value - Below)));
        }
    }

    return Steepest * Mask.OpacityFactor;
}

// Holds a 4-state bake of one triangle to the opacity sampled on a fine grid over it: no opaque or transparent micro-triangle may have a sample on
// the other side of the cutoff, and an unknown one's samples must come as near the band around the cutoff that makes it so as the grid is fine
static void CheckTriangle(const FOpacityMicromapBakeResult& Result, int32 Triangle, const FVector2 (&TexCoords)[3], const FOpacityMicromapCPUBakeMask& Mask, FBakeCheck& Check)
{
    static constexpr int32 SamplesPerEdge = 16;

    const int32  Level = Math::Max(GetLevel(Result, Triangle), 0);
    const int32  Steps = SamplesPerEdge << Level;
    const double Band  = FOpacityMicromapBaker::GetMargin(Mask.Format, Mask.OpacityFactor);

    // What the opacity can change by between a point of the triangle and the grid's nearest
    const double TexelsU = std::fabs(double(TexCoords[1].X) - TexCoords[0].X) + std::fabs(double(TexCoords[2].X) - TexCoords[0].X);
    const double TexelsV = std::fabs(double(TexCoords[1].Y) - TexCoords[0].Y) + std::fabs(double(TexCoords[2].Y) - TexCoords[0].Y);
    const double Slack   = GetSteepestStep(Mask) * (TexelsU * Mask.Width + TexelsV * Mask.Height) / Steps;

    TArray<double> Lowest(1 << (2 * Level), 1.0e30);
    TArray<double> Highest(1 << (2 * Level), -1.0e30);

    for (int32 StepV = 0; StepV < Steps; ++StepV)
    {
        for (int32 StepU = 0; StepU + StepV < Steps; ++StepU)
        {
            const double U = (StepU + 0.31) / Steps;
            const double V = (StepV + 0.27) / Steps;

            const double TexU = TexCoords[0].X + (double(TexCoords[1].X) - TexCoords[0].X) * U + (double(TexCoords[2].X) - TexCoords[0].X) * V;
            const double TexV = TexCoords[0].Y + (double(TexCoords[1].Y) - TexCoords[0].Y) * U + (double(TexCoords[2].Y) - TexCoords[0].Y) * V;

            const int32  MicroTriangle = static_cast<int32>(FindMicroTriangle(U, V, static_cast<uint32>(Level)));
            const double Opacity       = SampleOpacity(Mask, TexU, TexV);
            Lowest[MicroTriangle]  = Opacity < Lowest[MicroTriangle] ? Opacity : Lowest[MicroTriangle];
            Highest[MicroTriangle] = Opacity > Highest[MicroTriangle] ? Opacity : Highest[MicroTriangle];
        }
    }

    for (int32 MicroTriangle = 0; MicroTriangle < Lowest.Size(); ++MicroTriangle)
    {
        const double Low  = Lowest[MicroTriangle];
        const double High = Highest[MicroTriangle];
        if (Low > High)
        {
            ++Check.NumUnsampled;
            continue;
        }

        const uint8 State = GetState(Result, Triangle, static_cast<uint32>(MicroTriangle));
        if (State == OpacityMicromapStates::Opaque)
        {
            ++Check.NumOpaque;
            Check.NumWrong += Low < CUTOFF_VALUE ? 1 : 0;
        }
        else if (State == OpacityMicromapStates::Transparent)
        {
            ++Check.NumClear;
            Check.NumWrong += High >= CUTOFF_VALUE ? 1 : 0;
        }
        else
        {
            ++Check.NumUnknown;
            Check.NumTight += Slack < 0.05 ? 1 : 0;
            Check.NumLoose += Low > CUTOFF_VALUE + Band + Slack || High < CUTOFF_VALUE - Band - Slack ? 1 : 0;
        }
    }
}

static FTestMask MakeNoise(int32 Width, int32 Height, FRandom& Random)
{
    FTestMask Mask;
    Mask.Width  = Width;
    Mask.Height = Height;
    for (int32 Texel = 0; Texel < Width * Height; ++Texel)
    {
        Mask.Values.Add(Random.RandFloat(0.0f, 1.0f));
    }

    return Mask;
}

// Waves that cross the cutoff without a step from texel to texel anywhere, across the wrap either
static FTestMask MakeWaves(int32 Width, int32 Height)
{
    FTestMask Mask;
    Mask.Width  = Width;
    Mask.Height = Height;
    for (int32 Y = 0; Y < Height; ++Y)
    {
        for (int32 X = 0; X < Width; ++X)
        {
            const double Phase = 6.283185307179586;
            Mask.Values.Add(static_cast<float>(0.5 + 0.25 * std::sin(Phase * 2.0 * X / Width + 0.4) + 0.24 * std::cos(Phase * 3.0 * Y / Height + 1.1)));
        }
    }

    return Mask;
}

bool OpacityMicromapCPUBake_Test()
{
    TEST_BEGIN();

    FRandom Random(20261222u);

    FOpacityMicromapBakeSettings Settings;
    static constexpr ESamplerMode AddressModes[] = { ESamplerMode::Wrap, ESamplerMode::Mirror, ESamplerMode::Clamp };

    TEST_SECTION(TEXT("What a bake calls opaque or transparent is so wherever the alpha test samples it, whatever the addressing, and unknowns are at the cutoff"));
    {
        static constexpr int32 Sizes[][2] = { { 64, 64 }, { 61, 24 }, { 1, 16 }, { 16, 1 }, { 1, 1 } };

        FBakeCheck Noise;
        FBakeCheck Waves;
        for (const int32 (&Size)[2] : Sizes)
        {
            const FTestMask NoiseMask = MakeNoise(Size[0], Size[1], Random);
            const FTestMask WaveMask  = MakeWaves(Size[0], Size[1]);

            for (int32 Case = 0; Case < 27; ++Case)
            {
                const bool   bWaves   = Case % 3 != 0 && Size[0] > 16 && Size[1] > 16;
                const float  Reach    = Case % 2 == 0 ? 0.4f : 1.7f;
                const FVector2 Corner(Random.RandFloat(-2.5f, 2.5f), Random.RandFloat(-2.5f, 2.5f));

                FVector2 TexCoords[3];
                for (FVector2& TexCoord : TexCoords)
                {
                    TexCoord = FVector2(Corner.X + Random.RandFloat(-Reach, Reach), Corner.Y + Random.RandFloat(-Reach, Reach));
                }

                FOpacityMicromapCPUBakeRequest Request = MakeRequest(bWaves ? WaveMask : NoiseMask, 1, AddressModes[Case % 3], AddressModes[(Case / 3) % 3]);
                Request.Mask.bInvert           = Case % 5 == 0;
                Request.Mask.OpacityFactor     = Case % 7 == 0 ? 1.6f : (Case % 7 == 1 ? 0.8f : 1.0f);
                Request.MaxSubdivisionLevel    = static_cast<uint32>(Case % 7);
                Request.TexelsPerMicroTriangle = Case % 4 == 0 ? 0.0f : 2.0f;

                TArray<FVector2> Corners;
                Corners.Append(TexCoords, 3);

                FOpacityMicromapBakeResult Result;
                TEST_EXPECT(BakeTriangles(Corners, Request, Settings, Result));
                if (Result.bBaked)
                {
                    CheckTriangle(Result, 0, TexCoords, Request.Mask, bWaves ? Waves : Noise);
                }
            }
        }

        TEST_EXPECT(Noise.NumWrong == 0 && Waves.NumWrong == 0);
        TEST_EXPECT(Noise.NumLoose == 0 && Waves.NumLoose == 0);
        TEST_EXPECT(Noise.NumUnsampled == 0 && Waves.NumUnsampled == 0);

        // All three came up, so none of the above held only for want of any
        TEST_EXPECT(Noise.NumOpaque > 100 && Noise.NumClear > 100 && Noise.NumUnknown > 100);
        TEST_EXPECT(Waves.NumOpaque > 100 && Waves.NumClear > 100 && Waves.NumUnknown > 100 && Waves.NumTight > 100);
    }

    TEST_SECTION(TEXT("Micro-triangles too wide to walk, or whose texture coordinates aren't usable, are left unknown at once"));
    {
        FTestMask Solid;
        Solid.Width  = 4096;
        Solid.Height = 4096;
        Solid.Values.Resize(Solid.Width * Solid.Height);
        for (float& Value : Solid.Values)
        {
            Value = 1.0f;
        }

        const float NaN      = std::numeric_limits<float>::quiet_NaN();
        const float Infinity = std::numeric_limits<float>::infinity();
        const TArray<FVector2> Cases[] =
        {
            { FVector2(0.0f, 0.0f), FVector2(100.0f, 0.0f), FVector2(0.0f, 100.0f) },
            { FVector2(0.0f, 0.0f), FVector2(1.0e10f, 0.0f), FVector2(0.0f, 1.0e10f) },
            { FVector2(1.0e10f, 1.0e10f), FVector2(1.0e10f, 1.0e10f), FVector2(1.0e10f, 1.0e10f) },
            { FVector2(4096.0f, 0.0f), FVector2(4096.0f, 0.0f), FVector2(4096.0f, 0.0f) },
            { FVector2(0.0f, 0.0f), FVector2(NaN, 0.0f), FVector2(0.0f, 0.1f) },
            { FVector2(0.0f, NaN), FVector2(0.1f, 0.0f), FVector2(0.0f, 0.1f) },
            { FVector2(0.0f, 0.0f), FVector2(0.1f, 0.0f), FVector2(0.0f, Infinity) },
            { FVector2(-Infinity, 0.0f), FVector2(0.1f, 0.0f), FVector2(0.0f, 0.1f) },
        };

        FElapsedTime Elapsed;
        Elapsed.Tick();
        for (const TArray<FVector2>& Case : Cases)
        {
            for (const ESamplerMode Address : AddressModes)
            {
                FOpacityMicromapBakeResult Result;
                TEST_EXPECT(BakeTriangles(Case, MakeRequest(Solid, 1, Address, Address), Settings, Result));
                TEST_EXPECT(Result.Indices.Size() == 1 && Result.Indices[0] == INDEX_UNKNOWN && Result.NumUnknownMicroTriangles == Result.NumMicroTriangles);
            }
        }

        Elapsed.Tick();
        TEST_EXPECT(Elapsed.GetDeltaTime().AsSeconds() < 5.0);

        // The widest that is walked: 256 texels each way
        const TArray<FVector2> Widest = { FVector2(0.5f / 4096.0f, 0.5f / 4096.0f), FVector2(256.5f / 4096.0f, 0.5f / 4096.0f), FVector2(0.5f / 4096.0f, 256.5f / 4096.0f) };
        const TArray<FVector2> Wider  = { FVector2(0.5f / 4096.0f, 0.5f / 4096.0f), FVector2(258.5f / 4096.0f, 0.5f / 4096.0f), FVector2(0.5f / 4096.0f, 258.5f / 4096.0f) };

        FOpacityMicromapCPUBakeRequest Request = MakeRequest(Solid, 1);
        Request.MaxSubdivisionLevel = 0u;

        FOpacityMicromapBakeResult Result;
        TEST_EXPECT(BakeTriangles(Widest, Request, Settings, Result) && Result.Indices[0] == INDEX_OPAQUE && Result.NumUnknownMicroTriangles == 0);
        TEST_EXPECT(BakeTriangles(Wider, Request, Settings, Result) && Result.Indices[0] == INDEX_UNKNOWN);
    }

    TEST_SECTION(TEXT("A triangle's level is the first at which a micro-triangle covers about the texels asked for, up to the finest allowed"));
    {
        // A step across the diagonal, so no triangle is all one state
        FTestMask Mask;
        Mask.Width  = 64;
        Mask.Height = 64;
        for (int32 Texel = 0; Texel < 64 * 64; ++Texel)
        {
            Mask.Values.Add((Texel % 64) % 8 < 4 ? 1.0f : 0.0f);
        }

        // 32 by 32 texels, 512 in area: 2 to a micro-triangle at level 4
        const TArray<FVector2> TexCoords = { FVector2(0.0f, 0.0f), FVector2(0.5f, 0.0f), FVector2(0.0f, 0.5f) };

        FOpacityMicromapBakeResult Result;
        TEST_EXPECT(BakeTriangles(TexCoords, MakeRequest(Mask, 1), Settings, Result) && GetLevel(Result, 0) == 4 && Result.NumMicroTriangles == 256);

        // A level starts at half as many texels to a micro-triangle as asked for: level 4 at 256, so 392 is at it and 242 a level below
        for (const float Side : { 28.0f, 22.0f })
        {
            const TArray<FVector2> Smaller = { FVector2(0.0f, 0.0f), FVector2(Side / 64.0f, 0.0f), FVector2(0.0f, Side / 64.0f) };
            TEST_EXPECT(BakeTriangles(Smaller, MakeRequest(Mask, 1), Settings, Result) && GetLevel(Result, 0) == (Side > 24.0f ? 4 : 3));
        }

        FOpacityMicromapCPUBakeRequest Request = MakeRequest(Mask, 1);
        Request.TexelsPerMicroTriangle = 8.0f;
        TEST_EXPECT(BakeTriangles(TexCoords, Request, Settings, Result) && GetLevel(Result, 0) == 3);

        Request.TexelsPerMicroTriangle = 0.0f;
        TEST_EXPECT(BakeTriangles(TexCoords, Request, Settings, Result) && GetLevel(Result, 0) == 6);

        Request.MaxSubdivisionLevel = 2u;
        TEST_EXPECT(BakeTriangles(TexCoords, Request, Settings, Result) && GetLevel(Result, 0) == 2);

        // Past the finest level there is
        Request.MaxSubdivisionLevel = 9u;
        TEST_EXPECT(BakeTriangles(TexCoords, Request, Settings, Result) && GetLevel(Result, 0) == 6);

        FOpacityMicromapBakeSettings Coarse;
        Coarse.MaxSubdivisionLevel = 1;
        TEST_EXPECT(BakeTriangles(TexCoords, MakeRequest(Mask, 1), Coarse, Result) && GetLevel(Result, 0) == 1);

        // A request finer than the settings
        Request.MaxSubdivisionLevel = 5u;
        TEST_EXPECT(BakeTriangles(TexCoords, Request, Coarse, Result) && GetLevel(Result, 0) == 5 && Result.NumMicroTriangles == 1024);
    }

    TEST_SECTION(TEXT("The margin around the cutoff covers how far GPUs decode a format apart, magnified by the opacity factor"));
    {
        const float Filter = FOpacityMicromapBaker::FilterMargin;
        const float Decode = FOpacityMicromapBaker::DecodeTolerance;
        TEST_EXPECT(FOpacityMicromapBaker::GetMargin(EFormat::R8G8B8A8_Unorm, 1.0f) == Filter && FOpacityMicromapBaker::GetMargin(EFormat::BC7_UNorm, 1.0f) == Filter);
        TEST_EXPECT(FOpacityMicromapBaker::GetMargin(EFormat::BC1_UNorm_SRGB, 1.0f) == Filter + Decode && FOpacityMicromapBaker::GetMargin(EFormat::BC5_UNorm, 1.0f) == Filter + Decode);
        TEST_EXPECT(FOpacityMicromapBaker::GetMargin(EFormat::BC4_UNorm, 4.0f) == (Filter + Decode) * 4.0f && FOpacityMicromapBaker::GetMargin(EFormat::BC4_UNorm, 0.25f) == Filter + Decode);

        FTestMask Mask;
        Mask.Width  = 1;
        Mask.Height = 1;
        Mask.Values = { 0.105f };

        // 0.525 after the factor, which another GPU's BC3 decoder may put below the cutoff, and an uncompressed texture's can't
        const TArray<FVector2> TexCoords = { FVector2(0.0f, 0.0f), FVector2(1.0f, 0.0f), FVector2(0.0f, 1.0f) };

        FOpacityMicromapCPUBakeRequest Request = MakeRequest(Mask, 1);
        Request.Mask.Format        = EFormat::BC3_UNorm;
        Request.Mask.OpacityFactor = 5.0f;

        FOpacityMicromapBakeResult Result;
        TEST_EXPECT(BakeTriangles(TexCoords, Request, Settings, Result) && Result.Indices[0] == INDEX_UNKNOWN);

        Mask.Values[0] = 0.13f;
        TEST_EXPECT(BakeTriangles(TexCoords, Request, Settings, Result) && Result.Indices[0] == INDEX_OPAQUE);

        Mask.Values[0] = 0.07f;
        TEST_EXPECT(BakeTriangles(TexCoords, Request, Settings, Result) && Result.Indices[0] == INDEX_TRANSPARENT);
    }

    TEST_SECTION(TEXT("Requests that can't be baked are left out while the others are, and an index past the vertices fails the bake"));
    {
        FTestMask Solid;
        Solid.Width  = 4;
        Solid.Height = 4;
        Solid.Values = TArray<float>(16, 1.0f);

        const TArray<FVector2> TexCoords = { FVector2(0.0f, 0.0f), FVector2(1.0f, 0.0f), FVector2(0.0f, 1.0f) };
        TArray<uint32> Indices = { 0, 1, 2 };

        TArray<FOpacityMicromapCPUBakeRequest> Requests;
        for (int32 Case = 0; Case < 8; ++Case)
        {
            Requests.Add(MakeRequest(Solid, 1));
        }

        Requests[0].NumTriangles  = 0;
        Requests[1].NumTriangles  = 2;
        Requests[2].FirstIndex    = 1;
        Requests[3].Mask.Width    = 5;
        Requests[4].Mask.Height   = 0;
        Requests[5].Mask.AddressV = ESamplerMode::Border;
        Requests[6].Mask.Filter   = ESamplerFilter::MinMagMipPoint;

        FOpacityMicromapCPUBakeGeometry Geometry;
        Geometry.TexCoords = TArrayView<const FVector2>(TexCoords.Data(), TexCoords.Size());
        Geometry.Indices   = TArrayView<const uint32>(Indices.Data(), Indices.Size());

        TArray<FOpacityMicromapBakeResult> Results;
        TEST_EXPECT(OpacityMicromapCPUBaker::Bake(Geometry, TArrayView<const FOpacityMicromapCPUBakeRequest>(Requests.Data(), Requests.Size()), Settings, Results) && Results.Size() == 8);
        for (int32 Case = 0; Case < Results.Size(); ++Case)
        {
            TEST_EXPECT(Results[Case].bBaked == (Case == 7) && Results[Case].Indices.Size() == (Case == 7 ? 1 : 0));
        }

        Indices[2] = 3;
        TEST_EXPECT(!OpacityMicromapCPUBaker::Bake(Geometry, TArrayView<const FOpacityMicromapCPUBakeRequest>(Requests.Data(), Requests.Size()), Settings, Results) && Results.IsEmpty());
    }

    TEST_END();
}

// The states and level PackResult reads for a triangle, a state per micro-triangle in States
struct FPackInput
{
    TArray<uint32> Data;
    TArray<uint32> Levels;
    uint32         WordsPerTriangle = FOpacityMicromapBaker::GetWordsPerTriangle(2);

    void Add(uint32 Level, const TArray<uint8>& States)
    {
        const int32 First = Data.Size();
        for (uint32 Word = 0; Word < WordsPerTriangle; ++Word)
        {
            Data.Add(0);
        }

        uint32 Held = 0;
        for (int32 Index = 0; Index < States.Size(); ++Index)
        {
            Data[First + Index / 16] |= uint32(States[Index]) << ((Index % 16) * 2);
            Held |= 1u << States[Index];
        }

        Levels.Add(Held | (Level << OpacityMicromapStates::LevelShift));
    }

    FOpacityMicromapBakeResult Pack(const FOpacityMicromapBakeSettings& Settings) const
    {
        FOpacityMicromapBakeResult Result;
        FOpacityMicromapBaker::PackResult(reinterpret_cast<const uint8*>(Data.Data()), Levels.Data(), static_cast<uint32>(Levels.Size()), WordsPerTriangle, Settings, Result);
        return Result;
    }
};

bool OpacityMicromapPacking_Test()
{
    TEST_BEGIN();

    FOpacityMicromapBakeSettings FourState;
    FOpacityMicromapBakeSettings TwoState;
    TwoState.Format = EOpacityMicromapFormat::OC1_2State;

    TEST_SECTION(TEXT("Uniform triangles take special indices, the same states share an entry, and entries go from the finest level down"));
    {
        FPackInput Input;
        Input.Add(1, { 0, 1, 2, 3 });
        Input.Add(2, { 0, 0, 0, 0, 1, 1, 1, 1, 0, 1, 3, 2, 2, 2, 2, 2 });
        Input.Add(1, { 1, 1, 1, 1 });
        Input.Add(1, { 0, 1, 2, 3 });
        Input.Add(0, { 2 });
        Input.Add(1, { 3, 3, 3, 3 });
        Input.Add(0, { 0 });
        Input.Add(1, { 1, 0, 2, 3 });

        const FOpacityMicromapBakeResult Result = Input.Pack(FourState);
        TEST_EXPECT(Result.bBaked && Result.Format == EOpacityMicromapFormat::OC1_4State);
        TEST_EXPECT(Result.Indices == TArray<int32>({ 1, 0, -2, 1, -3, -4, -1, 2 }));
        TEST_EXPECT(Result.Data == TArray<uint8>({ 0x00, 0x55, 0xB4, 0xAA, 0xE4, 0xE1 }));
        TEST_EXPECT(Result.Entries.Size() == 3);
        if (Result.Entries.Size() == 3)
        {
            TEST_EXPECT(Result.Entries[0].DataOffset == 0 && Result.Entries[0].SubdivisionLevel == 2);
            TEST_EXPECT(Result.Entries[1].DataOffset == 4 && Result.Entries[1].SubdivisionLevel == 1);
            TEST_EXPECT(Result.Entries[2].DataOffset == 5 && Result.Entries[2].SubdivisionLevel == 1);
        }

        // 16 + 5 * 4 + 2 micro-triangles, of which 6 + 2 * 3 + 1 + 4 are unknown
        TEST_EXPECT(Result.NumMicroTriangles == 38 && Result.NumUnknownMicroTriangles == 17);
    }

    TEST_SECTION(TEXT("The 2-state format has unknowns promoted as asked: to the side they lean to, opaque or transparent"));
    {
        FPackInput Input;
        Input.Add(1, { 0, 1, 2, 3 });
        Input.Add(2, { 0, 0, 0, 0, 1, 1, 1, 1, 0, 1, 3, 2, 2, 2, 2, 2 });
        Input.Add(1, { 2, 0, 2, 0 });

        FOpacityMicromapBakeResult Result = Input.Pack(TwoState);
        TEST_EXPECT(Result.Data == TArray<uint8>({ 0xF0, 0x06, 0x0A }) && Result.Indices == TArray<int32>({ 1, 0, -1 }) && Result.NumUnknownMicroTriangles == 0);

        TwoState.UnknownPromotion = EOpacityMicromapUnknownPromotion::ForceOpaque;
        Result = Input.Pack(TwoState);
        TEST_EXPECT(Result.Data == TArray<uint8>({ 0xF0, 0xFE, 0x0E, 0x05 }) && Result.Indices == TArray<int32>({ 1, 0, 2 }));

        TwoState.UnknownPromotion = EOpacityMicromapUnknownPromotion::ForceTransparent;
        Result = Input.Pack(TwoState);
        TEST_EXPECT(Result.Data == TArray<uint8>({ 0xF0, 0x02, 0x02 }) && Result.Indices == TArray<int32>({ 1, 0, -1 }));
        TwoState.UnknownPromotion = EOpacityMicromapUnknownPromotion::Nearest;
    }

    TEST_SECTION(TEXT("Past the size limit the finest triangles step down a level, four that agree keeping their state and others becoming unknown"));
    {
        FPackInput Input;
        Input.Add(2, { 0, 0, 0, 0, 1, 1, 1, 1, 0, 1, 3, 2, 2, 2, 2, 2 });
        Input.Add(1, { 1, 0, 2, 3 });
        Input.Add(2, { 1, 1, 1, 0, 1, 1, 0, 1, 1, 3, 1, 1, 0, 1, 1, 1 });

        FourState.MaxDataSizeInBytes = 9;
        FOpacityMicromapBakeResult Result = Input.Pack(FourState);
        TEST_EXPECT(Result.Data.Size() == 9 && Result.Indices == TArray<int32>({ 0, 2, 1 }));

        // The last triangle comes out all unknown, leaning opaque
        FourState.MaxDataSizeInBytes = 8;
        Result = Input.Pack(FourState);
        TEST_EXPECT(Result.Data == TArray<uint8>({ 0xB4, 0xE1 }) && Result.Indices == TArray<int32>({ 0, 1, -4 }) && Result.NumMicroTriangles == 12);

        // Level 0 holds one state and takes no data
        FourState.MaxDataSizeInBytes = 1;
        Result = Input.Pack(FourState);
        TEST_EXPECT(Result.Data.IsEmpty() && Result.Entries.IsEmpty() && Result.Indices == TArray<int32>({ -4, -4, -4 }) && Result.NumMicroTriangles == 3);

        // A 2-state merge is promoted as its children were
        TwoState.MaxDataSizeInBytes = 4;
        TwoState.UnknownPromotion   = EOpacityMicromapUnknownPromotion::ForceTransparent;
        Result = Input.Pack(TwoState);
        TEST_EXPECT(Result.Data == TArray<uint8>({ 0x02, 0x01 }) && Result.Indices == TArray<int32>({ 0, 1, -1 }));
        FourState.MaxDataSizeInBytes = 0;
    }

    TEST_SECTION(TEXT("As many triangles at the finest level as take over 2^31 bits of states"));
    {
        static constexpr uint32 NumTriangles = 262145;
        static constexpr uint32 Finest       = FOpacityMicromapBaker::MaxSubdivisionLevel;

        const uint32     WordsPerTriangle = FOpacityMicromapBaker::GetWordsPerTriangle(Finest);
        TArray64<uint32> Data(int64(NumTriangles) * WordsPerTriangle, 0x55555555u);
        TArray<uint32>   Levels(static_cast<int32>(NumTriangles), (1u << OpacityMicromapStates::Opaque) | (Finest << OpacityMicromapStates::LevelShift));

        // The last triangle alone isn't all opaque
        const int64 Last = int64(NumTriangles - 1) * WordsPerTriangle;
        Data[Last + 7] = 0;

        FOpacityMicromapBakeResult Result;
        FOpacityMicromapBaker::PackResult(reinterpret_cast<const uint8*>(Data.Data()), Levels.Data(), NumTriangles, WordsPerTriangle, FourState, Result);
        TEST_EXPECT(Result.bBaked && Result.Indices.Size() == static_cast<int32>(NumTriangles) && Result.NumMicroTriangles == uint64(NumTriangles) * 4096);
        TEST_EXPECT(Result.Entries.Size() == 1 && Result.Data.Size() == 1024);
        if (Result.Data.Size() == 1024)
        {
            TEST_EXPECT(Result.Indices[0] == INDEX_OPAQUE && Result.Indices[NumTriangles - 2] == INDEX_OPAQUE && Result.Indices[NumTriangles - 1] == 0);
            TEST_EXPECT(Memory::Memcmp(Result.Data.Data(), Data.Data() + Last, 1024) == 0);
        }
    }

    TEST_END();
}

static bool AreResultsEqual(const FOpacityMicromapBakeResult& Left, const FOpacityMicromapBakeResult& Right)
{
    if (Left.bBaked != Right.bBaked || Left.Format != Right.Format || Left.Data != Right.Data || Left.Indices != Right.Indices || Left.Entries.Size() != Right.Entries.Size() ||
        Left.NumMicroTriangles != Right.NumMicroTriangles || Left.NumUnknownMicroTriangles != Right.NumUnknownMicroTriangles)
    {
        return false;
    }

    return Memory::Memcmp(Left.Entries.Data(), Right.Entries.Data(), static_cast<uint64>(Left.Entries.Size()) * sizeof(FRHIOpacityMicromapTriangleDesc)) == 0;
}

bool OpacityMicromapResults_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A result reads back as it was written, and not with a byte missing, added or changed anywhere"));
    {
        FPackInput Input;
        Input.Add(1, { 0, 1, 2, 3 });
        Input.Add(2, { 0, 0, 0, 0, 1, 1, 1, 1, 0, 1, 3, 2, 2, 2, 2, 2 });
        Input.Add(1, { 1, 1, 1, 1 });

        const FOpacityMicromapBakeResult Written = Input.Pack(FOpacityMicromapBakeSettings());
        TArray<uint8> Bytes;
        FOpacityMicromapBaker::WriteResult(Written, Bytes);

        FOpacityMicromapBakeResult Read;
        TEST_EXPECT(FOpacityMicromapBaker::ReadResult(Bytes.Data(), Bytes.Size(), Read) && AreResultsEqual(Written, Read));

        int32 NumTaken = 0;
        for (int32 Size = 0; Size < Bytes.Size(); ++Size)
        {
            NumTaken += FOpacityMicromapBaker::ReadResult(Bytes.Data(), Size, Read) ? 1 : 0;
        }

        for (int32 Index = 0; Index < Bytes.Size(); ++Index)
        {
            for (int32 Bit = 0; Bit < 8; ++Bit)
            {
                Bytes[Index] ^= static_cast<uint8>(1 << Bit);
                NumTaken += FOpacityMicromapBaker::ReadResult(Bytes.Data(), Bytes.Size(), Read) ? 1 : 0;
                Bytes[Index] ^= static_cast<uint8>(1 << Bit);
            }
        }

        Bytes.Add(0);
        NumTaken += FOpacityMicromapBaker::ReadResult(Bytes.Data(), Bytes.Size(), Read) ? 1 : 0;
        NumTaken += FOpacityMicromapBaker::ReadResult(nullptr, 0, Read) ? 1 : 0;
        TEST_EXPECT(NumTaken == 0);

        // One of special indices alone has no entries or data
        FPackInput Uniform;
        Uniform.Add(1, { 1, 1, 1, 1 });
        const FOpacityMicromapBakeResult Empty = Uniform.Pack(FOpacityMicromapBakeSettings());
        FOpacityMicromapBaker::WriteResult(Empty, Bytes);
        TEST_EXPECT(FOpacityMicromapBaker::ReadResult(Bytes.Data(), Bytes.Size(), Read) && AreResultsEqual(Empty, Read) && Read.Indices.Size() == 1);
    }

    TEST_SECTION(TEXT("Indices take 16 bits while the entries and the special ones fit, padded to whole words"));
    {
        FOpacityMicromapBakeResult Result;
        Result.Indices = { 0, -1, 65531, -4, 2 };
        Result.Entries.Resize(65532);

        TArray<uint8>               Bytes;
        EOpacityMicromapIndexFormat Format = EOpacityMicromapIndexFormat::uint32;
        FOpacityMicromapBaker::PackIndices(Result, Bytes, Format);
        TEST_EXPECT(Format == EOpacityMicromapIndexFormat::uint16 && Bytes == TArray<uint8>({ 0x00, 0x00, 0xFF, 0xFF, 0xFB, 0xFF, 0xFC, 0xFF, 0x02, 0x00, 0x00, 0x00 }));

        // One more entry and its index would be the first special one
        Result.Entries.Resize(65533);
        Result.Indices = { 65532, -4 };
        FOpacityMicromapBaker::PackIndices(Result, Bytes, Format);
        TEST_EXPECT(Format == EOpacityMicromapIndexFormat::uint32 && Bytes == TArray<uint8>({ 0xFC, 0xFF, 0x00, 0x00, 0xFC, 0xFF, 0xFF, 0xFF }));
    }

    TEST_SECTION(TEXT("Everything a bake reads changes the hash it is cached under, and how it is run doesn't"));
    {
        FOpacityMicromapBakeMaskDesc Mask;
        Mask.bAlphaMask         = true;
        Mask.TextureContentHash = 7;
        Mask.AddressU           = ESamplerMode::Wrap;
        Mask.AddressV           = ESamplerMode::Wrap;
        Mask.Filter             = ESamplerFilter::MinMagMipLinear;

        const FOpacityMicromapBakeSettings Settings;
        TArray<uint64> Hashes;
        Hashes.Add(OpacityMicromapBakeInputs::HashInputs(5, 0, 3, Mask, Settings));
        Hashes.Add(OpacityMicromapBakeInputs::HashInputs(6, 0, 3, Mask, Settings));
        Hashes.Add(OpacityMicromapBakeInputs::HashInputs(5, 3, 3, Mask, Settings));
        Hashes.Add(OpacityMicromapBakeInputs::HashInputs(5, 0, 6, Mask, Settings));

        const auto AddMask = [&](void (*Change)(FOpacityMicromapBakeMaskDesc&))
        {
            FOpacityMicromapBakeMaskDesc Changed = Mask;
            Change(Changed);
            Hashes.Add(OpacityMicromapBakeInputs::HashInputs(5, 0, 3, Changed, Settings));
        };

        const auto AddSettings = [&](void (*Change)(FOpacityMicromapBakeSettings&))
        {
            FOpacityMicromapBakeSettings Changed = Settings;
            Change(Changed);
            Hashes.Add(OpacityMicromapBakeInputs::HashInputs(5, 0, 3, Mask, Changed));
        };

        AddMask([](FOpacityMicromapBakeMaskDesc& Changed) { Changed.TextureContentHash = 8; });
        AddMask([](FOpacityMicromapBakeMaskDesc& Changed) { Changed.Slot = 1; });
        AddMask([](FOpacityMicromapBakeMaskDesc& Changed) { Changed.Channel = 1; });
        AddMask([](FOpacityMicromapBakeMaskDesc& Changed) { Changed.bInvert = true; });
        AddMask([](FOpacityMicromapBakeMaskDesc& Changed) { Changed.OpacityFactor = 0.5f; });
        AddMask([](FOpacityMicromapBakeMaskDesc& Changed) { Changed.AddressU = ESamplerMode::Clamp; });
        AddMask([](FOpacityMicromapBakeMaskDesc& Changed) { Changed.AddressV = ESamplerMode::Clamp; });
        AddMask([](FOpacityMicromapBakeMaskDesc& Changed) { Changed.Filter = ESamplerFilter::Anistrotopic; });
        AddMask([](FOpacityMicromapBakeMaskDesc& Changed) { Changed.MaxSubdivisionLevel = 3; });
        AddMask([](FOpacityMicromapBakeMaskDesc& Changed) { Changed.TexelsPerMicroTriangle = 4.0f; });
        AddSettings([](FOpacityMicromapBakeSettings& Changed) { Changed.Format = EOpacityMicromapFormat::OC1_2State; });
        AddSettings([](FOpacityMicromapBakeSettings& Changed) { Changed.UnknownPromotion = EOpacityMicromapUnknownPromotion::ForceOpaque; });
        AddSettings([](FOpacityMicromapBakeSettings& Changed) { Changed.MaxSubdivisionLevel = 5; });
        AddSettings([](FOpacityMicromapBakeSettings& Changed) { Changed.TexelsPerMicroTriangle = 1.0f; });
        AddSettings([](FOpacityMicromapBakeSettings& Changed) { Changed.MaxDataSizeInBytes = 1024; });

        int32 NumSame = 0;
        for (int32 First = 0; First < Hashes.Size(); ++First)
        {
            for (int32 Second = First + 1; Second < Hashes.Size(); ++Second)
            {
                NumSame += Hashes[First] == Hashes[Second] ? 1 : 0;
            }
        }
        TEST_EXPECT(NumSame == 0 && !Hashes.Contains(0ull));

        FOpacityMicromapBakeSettings Raster = Settings;
        Raster.Mode = EOpacityMicromapBakeMode::Raster;
        TEST_EXPECT(OpacityMicromapBakeInputs::HashInputs(5, 0, 3, Mask, Raster) == Hashes[0]);

        // Without a content hash there is nothing to cache under
        TEST_EXPECT(OpacityMicromapBakeInputs::HashInputs(0, 0, 3, Mask, Settings) == 0);
        Mask.TextureContentHash = 0;
        TEST_EXPECT(OpacityMicromapBakeInputs::HashInputs(5, 0, 3, Mask, Settings) == 0);
    }

    TEST_END();
}
