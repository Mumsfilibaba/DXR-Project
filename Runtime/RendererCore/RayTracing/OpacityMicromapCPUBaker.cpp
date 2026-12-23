#include "Core/Math/IntVector2.h"
#include "Core/Math/Math.h"
#include "Core/Tasks/ParallelFor.h"
#include "RendererCore/RayTracing/OpacityMicromapCPUBaker.h"
#include "RendererCore/RayTracing/OpacityMicromapStates.h"

// The classification of OpacityMicromapBake.hlsli, line for line, so the CPU and GPU bakes agree; a change to one belongs in both. The engine
// builds with fast math, which lets the compiler fuse, reorder and approximate, so this file rounds every operation as the shaders mark precise
DISABLE_FAST_FLOAT_MATH

// OPACITY_MAX_TEXEL_POSITION, OPACITY_MAX_CELLS, OPACITY_MAX_POLYGON_VERTICES and OPACITY_EMPTY_BOUNDS
static constexpr float MAX_TEXEL_POSITION   = 8388608.0f;
static constexpr float MAX_CELLS            = 257.0f * 257.0f;
static constexpr int32 MAX_POLYGON_VERTICES = 8;
static constexpr float EMPTY_BOUNDS_MIN     = 1.0e30f;
static constexpr float EMPTY_BOUNDS_MAX     = -1.0e30f;

struct FPoint
{
    float X;
    float Y;
};

struct FBounds
{
    float Min = EMPTY_BOUNDS_MIN;
    float Max = EMPTY_BOUNDS_MAX;
};

// What one request's classification reads: the mask and the values the shaders take from their constants
struct FClassifyContext
{
    const float*   Opacity;
    int32          Width;
    int32          Height;
    ESamplerMode   AddressU;
    ESamplerMode   AddressV;
    bool           bInvert;
    float          OpacityFactor;
    float          Cutoff;
    float          Margin;
    uint32         MaxSubdivisionLevel;
    float          TexelsPerMicroTriangle;
};

static float Lerp(float From, float To, float Amount)
{
    return From + Amount * (To - From);
}

static void GetMicroTriangleBarycentrics(uint32 MicroTriangle, uint32 SubdivisionLevel, FPoint (&OutBarycentrics)[3])
{
    const int32 Size = 1 << SubdivisionLevel;

    FIntVector2 Vertex0(0, 0);
    FIntVector2 Vertex1(Size, 0);
    FIntVector2 Vertex2(0, Size);

    for (uint32 Level = SubdivisionLevel; Level > 0; --Level)
    {
        const uint32      Child    = (MicroTriangle >> (2 * (Level - 1))) & 3u;
        const FIntVector2 Middle01 = (Vertex0 + Vertex1) / 2;
        const FIntVector2 Middle02 = (Vertex0 + Vertex2) / 2;
        const FIntVector2 Middle12 = (Vertex1 + Vertex2) / 2;

        if (Child == 0)
        {
            Vertex1 = Middle01;
            Vertex2 = Middle02;
        }
        else if (Child == 1)
        {
            Vertex0 = Middle02;
            Vertex1 = Middle12;
            Vertex2 = Middle01;
        }
        else if (Child == 2)
        {
            Vertex0 = Middle01;
            Vertex2 = Middle12;
        }
        else
        {
            Vertex0 = Middle12;
            Vertex1 = Middle02;
        }
    }

    const float Scale = 1.0f / static_cast<float>(Size);
    OutBarycentrics[0] = FPoint{ static_cast<float>(Vertex0.X) * Scale, static_cast<float>(Vertex0.Y) * Scale };
    OutBarycentrics[1] = FPoint{ static_cast<float>(Vertex1.X) * Scale, static_cast<float>(Vertex1.Y) * Scale };
    OutBarycentrics[2] = FPoint{ static_cast<float>(Vertex2.X) * Scale, static_cast<float>(Vertex2.Y) * Scale };
}

static uint32 GetSubdivisionLevel(const FClassifyContext& Context, const FPoint& Edge1, const FPoint& Edge2)
{
    if (Context.TexelsPerMicroTriangle <= 0.0f)
    {
        return Context.MaxSubdivisionLevel;
    }

    const float TexelArea = 0.5f * Math::Abs(Edge1.X * Edge2.Y - Edge1.Y * Edge2.X);

    uint32 Level = 0;
    while (Level < Context.MaxSubdivisionLevel && TexelArea >= Context.TexelsPerMicroTriangle * static_cast<float>(2u << (2 * Level)))
    {
        ++Level;
    }

    return Level;
}

static int32 ResolveTexel(int32 Texel, int32 Size, ESamplerMode AddressMode)
{
    if (AddressMode == ESamplerMode::Clamp)
    {
        return Math::Clamp(Texel, 0, Size - 1);
    }

    if (AddressMode == ESamplerMode::Mirror)
    {
        const int32 Period  = Size * 2;
        const int32 Wrapped = ((Texel % Period) + Period) % Period;
        return Wrapped < Size ? Wrapped : Period - 1 - Wrapped;
    }

    return ((Texel % Size) + Size) % Size;
}

static float LoadOpacity(const FClassifyContext& Context, int32 TexelX, int32 TexelY)
{
    const int32 X = ResolveTexel(TexelX, Context.Width, Context.AddressU);
    const int32 Y = ResolveTexel(TexelY, Context.Height, Context.AddressV);

    float Opacity = Context.Opacity[Y * Context.Width + X];
    if (Context.bInvert)
    {
        Opacity = 1.0f - Opacity;
    }

    return Opacity * Context.OpacityFactor;
}

static float EvaluateBilinear(const float (&Corners)[4], const FPoint& Position)
{
    return Lerp(Lerp(Corners[0], Corners[1], Position.X), Lerp(Corners[2], Corners[3], Position.X), Position.Y);
}

static void ClipPolygon(FPoint (&Vertices)[MAX_POLYGON_VERTICES], int32& NumVertices, int32 Axis, float Bound, bool bKeepAbove)
{
    FPoint Clipped[MAX_POLYGON_VERTICES];
    int32  NumClipped = 0;

    for (int32 Index = 0; Index < NumVertices; ++Index)
    {
        const FPoint& Current = Vertices[Index];
        const FPoint& Next    = Vertices[(Index + 1) % NumVertices];

        const float CurrentCoordinate = Axis == 0 ? Current.X : Current.Y;
        const float NextCoordinate    = Axis == 0 ? Next.X : Next.Y;
        const float CurrentDistance   = bKeepAbove ? CurrentCoordinate - Bound : Bound - CurrentCoordinate;
        const float NextDistance      = bKeepAbove ? NextCoordinate - Bound : Bound - NextCoordinate;

        if (CurrentDistance >= 0.0f && NumClipped < MAX_POLYGON_VERTICES)
        {
            Clipped[NumClipped++] = Current;
        }

        if ((CurrentDistance >= 0.0f) != (NextDistance >= 0.0f) && NumClipped < MAX_POLYGON_VERTICES)
        {
            const float Fraction = CurrentDistance / (CurrentDistance - NextDistance);
            Clipped[NumClipped++] = FPoint{ Lerp(Current.X, Next.X, Fraction), Lerp(Current.Y, Next.Y, Fraction) };
        }
    }

    for (int32 Index = 0; Index < NumClipped; ++Index)
    {
        Vertices[Index] = Clipped[Index];
    }

    NumVertices = NumClipped;
}

static bool AccumulateCellBounds(const FClassifyContext& Context, const FPoint (&Corners)[3], int32 CellX, int32 CellY, FBounds& Bounds)
{
    const float OriginX = static_cast<float>(CellX);
    const float OriginY = static_cast<float>(CellY);

    FPoint Polygon[MAX_POLYGON_VERTICES];
    for (int32 Index = 0; Index < 3; ++Index)
    {
        Polygon[Index] = FPoint{ Corners[Index].X - OriginX, Corners[Index].Y - OriginY };
    }

    int32 NumVertices = 3;
    ClipPolygon(Polygon, NumVertices, 0, 0.0f, true);
    ClipPolygon(Polygon, NumVertices, 0, 1.0f, false);
    ClipPolygon(Polygon, NumVertices, 1, 0.0f, true);
    ClipPolygon(Polygon, NumVertices, 1, 1.0f, false);

    if (NumVertices == 0)
    {
        return false;
    }

    const float CellCorners[4] =
    {
        LoadOpacity(Context, CellX, CellY),
        LoadOpacity(Context, CellX + 1, CellY),
        LoadOpacity(Context, CellX, CellY + 1),
        LoadOpacity(Context, CellX + 1, CellY + 1),
    };

    const float CornerMin = Math::Min(Math::Min(CellCorners[0], CellCorners[1]), Math::Min(CellCorners[2], CellCorners[3]));
    const float CornerMax = Math::Max(Math::Max(CellCorners[0], CellCorners[1]), Math::Max(CellCorners[2], CellCorners[3]));

    if (CornerMin >= Context.Cutoff + Context.Margin || CornerMax < Context.Cutoff - Context.Margin)
    {
        Bounds.Min = Math::Min(Bounds.Min, CornerMin);
        Bounds.Max = Math::Max(Bounds.Max, CornerMax);
        return true;
    }

    const float Bilinear = CellCorners[0] - CellCorners[1] - CellCorners[2] + CellCorners[3];
    for (int32 Index = 0; Index < NumVertices; ++Index)
    {
        const FPoint& Start = Polygon[Index];
        const FPoint& End   = Polygon[(Index + 1) % NumVertices];
        const FPoint  Delta = FPoint{ End.X - Start.X, End.Y - Start.Y };

        const float StartValue = EvaluateBilinear(CellCorners, Start);
        Bounds.Min = Math::Min(Bounds.Min, StartValue);
        Bounds.Max = Math::Max(Bounds.Max, StartValue);

        const float Quadratic = Bilinear * Delta.X * Delta.Y;
        const float Linear    = (CellCorners[1] - CellCorners[0]) * Delta.X + (CellCorners[2] - CellCorners[0]) * Delta.Y + Bilinear * (Start.X * Delta.Y + Start.Y * Delta.X);

        if (Math::Abs(Quadratic) > 1e-12f)
        {
            const float Extreme = -Linear / (2.0f * Quadratic);
            if (Extreme > 0.0f && Extreme < 1.0f)
            {
                const float ExtremeValue = EvaluateBilinear(CellCorners, FPoint{ Start.X + Delta.X * Extreme, Start.Y + Delta.Y * Extreme });
                Bounds.Min = Math::Min(Bounds.Min, ExtremeValue);
                Bounds.Max = Math::Max(Bounds.Max, ExtremeValue);
            }
        }
    }

    return true;
}

static bool IsUnknown(const FClassifyContext& Context, const FBounds& Bounds)
{
    return Bounds.Min < Context.Cutoff + Context.Margin && Bounds.Max >= Context.Cutoff - Context.Margin;
}

static void AddVertexToRowSpan(const FPoint& Vertex, float RowMin, float RowMax, FBounds& Span)
{
    if (Vertex.Y >= RowMin && Vertex.Y <= RowMax)
    {
        Span.Min = Math::Min(Span.Min, Vertex.X);
        Span.Max = Math::Max(Span.Max, Vertex.X);
    }
}

static void AddEdgeToRowSpan(const FPoint& Start, const FPoint& End, float RowY, FBounds& Span)
{
    if ((Start.Y - RowY) * (End.Y - RowY) <= 0.0f && Start.Y != End.Y)
    {
        const float X = Start.X + (End.X - Start.X) * ((RowY - Start.Y) / (End.Y - Start.Y));
        Span.Min = Math::Min(Span.Min, X);
        Span.Max = Math::Max(Span.Max, X);
    }
}

static FBounds GetRowSpan(const FPoint (&Corners)[3], float RowMin, float RowMax)
{
    FBounds Span;
    AddVertexToRowSpan(Corners[0], RowMin, RowMax, Span);
    AddVertexToRowSpan(Corners[1], RowMin, RowMax, Span);
    AddVertexToRowSpan(Corners[2], RowMin, RowMax, Span);
    AddEdgeToRowSpan(Corners[0], Corners[1], RowMin, Span);
    AddEdgeToRowSpan(Corners[1], Corners[2], RowMin, Span);
    AddEdgeToRowSpan(Corners[2], Corners[0], RowMin, Span);
    AddEdgeToRowSpan(Corners[0], Corners[1], RowMax, Span);
    AddEdgeToRowSpan(Corners[1], Corners[2], RowMax, Span);
    AddEdgeToRowSpan(Corners[2], Corners[0], RowMax, Span);
    return Span;
}

static FBounds GetOpacityBounds(const FClassifyContext& Context, const FPoint (&Corners)[3])
{
    FBounds Bounds;

    const int32 FirstCellX = static_cast<int32>(Math::Floor(Math::Min(Math::Min(Corners[0].X, Corners[1].X), Corners[2].X)));
    const int32 FirstCellY = static_cast<int32>(Math::Floor(Math::Min(Math::Min(Corners[0].Y, Corners[1].Y), Corners[2].Y)));
    const int32 LastCellX  = static_cast<int32>(Math::Floor(Math::Max(Math::Max(Corners[0].X, Corners[1].X), Corners[2].X)));
    const int32 LastCellY  = static_cast<int32>(Math::Floor(Math::Max(Math::Max(Corners[0].Y, Corners[1].Y), Corners[2].Y)));

    for (int32 CellY = FirstCellY; CellY <= LastCellY; ++CellY)
    {
        const FBounds Span   = GetRowSpan(Corners, static_cast<float>(CellY), static_cast<float>(CellY + 1));
        const int32   FirstX = Math::Max(FirstCellX, static_cast<int32>(Math::Floor(Span.Min - 1.0e-3f)));
        const int32   LastX  = Math::Min(LastCellX, static_cast<int32>(Math::Floor(Span.Max + 1.0e-3f)));

        for (int32 CellX = FirstX; CellX <= LastX; ++CellX)
        {
            if (AccumulateCellBounds(Context, Corners, CellX, CellY, Bounds) && IsUnknown(Context, Bounds))
            {
                return Bounds;
            }
        }
    }

    return Bounds;
}

static float SampleBilinearOpacity(const FClassifyContext& Context, const FPoint& Position)
{
    const float OriginX = Math::Floor(Position.X);
    const float OriginY = Math::Floor(Position.Y);
    const int32 CellX   = static_cast<int32>(OriginX);
    const int32 CellY   = static_cast<int32>(OriginY);

    const float Corners[4] =
    {
        LoadOpacity(Context, CellX, CellY),
        LoadOpacity(Context, CellX + 1, CellY),
        LoadOpacity(Context, CellX, CellY + 1),
        LoadOpacity(Context, CellX + 1, CellY + 1),
    };

    return EvaluateBilinear(Corners, FPoint{ Position.X - OriginX, Position.Y - OriginY });
}

static bool AreCornersOnTexelGrid(const FPoint (&Corners)[3])
{
    for (const FPoint& Corner : Corners)
    {
        if (!(Math::Abs(Corner.X) < MAX_TEXEL_POSITION && Math::Abs(Corner.Y) < MAX_TEXEL_POSITION))
        {
            return false;
        }
    }

    return true;
}

static bool CanWalkCells(const FPoint (&Corners)[3])
{
    const float ExtentX  = Math::Max(Math::Max(Corners[0].X, Corners[1].X), Corners[2].X) - Math::Min(Math::Min(Corners[0].X, Corners[1].X), Corners[2].X);
    const float ExtentY  = Math::Max(Math::Max(Corners[0].Y, Corners[1].Y), Corners[2].Y) - Math::Min(Math::Min(Corners[0].Y, Corners[1].Y), Corners[2].Y);
    const float NumCells = (ExtentX + 1.0f) * (ExtentY + 1.0f);
    return AreCornersOnTexelGrid(Corners) && NumCells <= MAX_CELLS;
}

static uint8 GetUnknownState(const FClassifyContext& Context, const FPoint (&Corners)[3])
{
    if (!AreCornersOnTexelGrid(Corners))
    {
        return OpacityMicromapStates::UnknownOpaque;
    }

    const FPoint Centre = FPoint{ (Corners[0].X + Corners[1].X + Corners[2].X) * (1.0f / 3.0f), (Corners[0].Y + Corners[1].Y + Corners[2].Y) * (1.0f / 3.0f) };
    return SampleBilinearOpacity(Context, Centre) >= Context.Cutoff ? OpacityMicromapStates::UnknownOpaque : OpacityMicromapStates::UnknownTransparent;
}

static uint8 ClassifyMicroTriangle(const FClassifyContext& Context, const FPoint (&Corners)[3])
{
    if (!CanWalkCells(Corners))
    {
        return GetUnknownState(Context, Corners);
    }

    const FBounds Bounds = GetOpacityBounds(Context, Corners);
    if (Bounds.Min >= Context.Cutoff + Context.Margin)
    {
        return OpacityMicromapStates::Opaque;
    }

    if (Bounds.Max < Context.Cutoff - Context.Margin)
    {
        return OpacityMicromapStates::Transparent;
    }

    return GetUnknownState(Context, Corners);
}

bool OpacityMicromapCPUBaker::Bake(const FOpacityMicromapCPUBakeGeometry& Geometry, const TArrayView<const FOpacityMicromapCPUBakeRequest>& Requests, const FOpacityMicromapBakeSettings& Settings, TArray<FOpacityMicromapBakeResult>& OutResults)
{
    OutResults.Clear();
    if (Geometry.TexCoords.IsEmpty() || Geometry.Indices.IsEmpty())
    {
        return false;
    }

    // Every request's words per triangle come from the finest level any request takes, as on the GPU
    uint32 FinestLevel = Settings.MaxSubdivisionLevel;
    for (const FOpacityMicromapCPUBakeRequest& Request : Requests)
    {
        FinestLevel = Math::Max(FinestLevel, Request.MaxSubdivisionLevel.GetValueOrDefault(0u));
    }

    const uint32 WordsPerTriangle = FOpacityMicromapBaker::GetWordsPerTriangle(FinestLevel);

    OutResults.Resize(Requests.Size());
    for (int32 RequestIndex = 0; RequestIndex < Requests.Size(); ++RequestIndex)
    {
        const FOpacityMicromapCPUBakeRequest& Request = Requests[RequestIndex];
        const FOpacityMicromapCPUBakeMask&    Mask    = Request.Mask;

        const bool bInRange = uint64(Request.FirstIndex) + uint64(Request.NumTriangles) * 3 <= uint64(Geometry.Indices.Size());
        if (Request.NumTriangles == 0 || !bInRange || Mask.Width == 0 || Mask.Height == 0 || uint64(Mask.Values.Size()) < uint64(Mask.Width) * Mask.Height ||
            !FOpacityMicromapBaker::CanBake(Mask.AddressU, Mask.AddressV, Mask.Filter))
        {
            continue;
        }

        FClassifyContext Context;
        Context.Opacity                = Mask.Values.Data();
        Context.Width                  = static_cast<int32>(Mask.Width);
        Context.Height                 = static_cast<int32>(Mask.Height);
        Context.AddressU               = Mask.AddressU;
        Context.AddressV               = Mask.AddressV;
        Context.bInvert                = Mask.bInvert;
        Context.OpacityFactor          = Mask.OpacityFactor;
        Context.Cutoff                 = FOpacityMicromapBaker::Cutoff;
        Context.Margin                 = FOpacityMicromapBaker::GetMargin(Mask.Format, Mask.OpacityFactor);
        Context.MaxSubdivisionLevel    = Math::Min(Request.MaxSubdivisionLevel.GetValueOrDefault(Settings.MaxSubdivisionLevel), FOpacityMicromapBaker::MaxSubdivisionLevel);
        Context.TexelsPerMicroTriangle = Request.TexelsPerMicroTriangle.GetValueOrDefault(Settings.TexelsPerMicroTriangle);

        for (uint32 Index = 0; Index < Request.NumTriangles * 3; ++Index)
        {
            if (Geometry.Indices[Request.FirstIndex + Index] >= uint32(Geometry.TexCoords.Size()))
            {
                OutResults.Clear();
                return false;
            }
        }

        TArray64<uint32> Data(int64(Request.NumTriangles) * WordsPerTriangle, 0u);
        TArray<uint32>   States(static_cast<int32>(Request.NumTriangles), 0u);

        Tasks::ParallelForRange(static_cast<int32>(Request.NumTriangles), [&](int32 Begin, int32 End)
        {
            for (int32 Triangle = Begin; Triangle < End; ++Triangle)
            {
                // Positions are in texels, where texel centres are whole numbers, as the bilinear filter sees them
                FPoint Positions[3];
                for (int32 Vertex = 0; Vertex < 3; ++Vertex)
                {
                    const FVector2& TexCoord = Geometry.TexCoords[Geometry.Indices[Request.FirstIndex + Triangle * 3 + Vertex]];
                    Positions[Vertex] = FPoint{ TexCoord.X * static_cast<float>(Mask.Width) - 0.5f, TexCoord.Y * static_cast<float>(Mask.Height) - 0.5f };
                }

                const FPoint Edge1 = FPoint{ Positions[1].X - Positions[0].X, Positions[1].Y - Positions[0].Y };
                const FPoint Edge2 = FPoint{ Positions[2].X - Positions[0].X, Positions[2].Y - Positions[0].Y };

                const uint32 SubdivisionLevel  = GetSubdivisionLevel(Context, Edge1, Edge2);
                const uint32 NumMicroTriangles = 1u << (2 * SubdivisionLevel);

                uint32* Words      = Data.Data() + int64(Triangle) * WordsPerTriangle;
                uint32  StatesMask = 0;

                for (uint32 MicroTriangle = 0; MicroTriangle < NumMicroTriangles; ++MicroTriangle)
                {
                    FPoint Barycentrics[3];
                    GetMicroTriangleBarycentrics(MicroTriangle, SubdivisionLevel, Barycentrics);

                    FPoint Corners[3];
                    for (int32 Vertex = 0; Vertex < 3; ++Vertex)
                    {
                        Corners[Vertex].X = Positions[0].X + Edge1.X * Barycentrics[Vertex].X + Edge2.X * Barycentrics[Vertex].Y;
                        Corners[Vertex].Y = Positions[0].Y + Edge1.Y * Barycentrics[Vertex].X + Edge2.Y * Barycentrics[Vertex].Y;
                    }

                    const uint8 State = ClassifyMicroTriangle(Context, Corners);
                    Words[MicroTriangle / OpacityMicromapStates::MicroTrianglesPerWord] |= static_cast<uint32>(State) << ((MicroTriangle % OpacityMicromapStates::MicroTrianglesPerWord) * 2);
                    StatesMask |= 1u << State;
                }

                States[Triangle] = StatesMask | (SubdivisionLevel << OpacityMicromapStates::LevelShift);
            }
        }, 16);

        FOpacityMicromapBaker::PackResult(reinterpret_cast<const uint8*>(Data.Data()), States.Data(), Request.NumTriangles, WordsPerTriangle, Settings, OutResults[RequestIndex]);
    }

    return true;
}

ENABLE_FAST_FLOAT_MATH
