#ifndef OPACITY_MICROMAP_BAKE_HLSLI
#define OPACITY_MICROMAP_BAKE_HLSLI

#include "Structs.hlsli"

#define OPACITY_MICROMAP_MAX_SUBDIVISION_LEVEL (6)

// The size of the 32-bit indices, words and entries the byte address buffers hold
#define OPACITY_UINT_SIZE (4u)

// Micro-triangles are packed into 32-bit words two bits each, as states and as the raster bake's flags
#define OPACITY_BITS_PER_MICRO_TRIANGLE  (2u)
#define OPACITY_MICRO_TRIANGLES_PER_WORD (32u / OPACITY_BITS_PER_MICRO_TRIANGLE)
#define OPACITY_MICRO_TRIANGLE_MASK      ((1u << OPACITY_BITS_PER_MICRO_TRIANGLE) - 1u)
#define OPACITY_MICROMAP_MAX_WORDS       ((1u << (2 * OPACITY_MICROMAP_MAX_SUBDIVISION_LEVEL)) / OPACITY_MICRO_TRIANGLES_PER_WORD)

// Each triangle's word in OutStates holds a bit for each state its micro-triangles have, with its level above them
#define OPACITY_LEVEL_SHIFT (8u)
#define OPACITY_LEVEL_MASK  (0xFu)

#define OPACITY_STATE_TRANSPARENT         (0u)
#define OPACITY_STATE_OPAQUE              (1u)
#define OPACITY_STATE_UNKNOWN_TRANSPARENT (2u)
#define OPACITY_STATE_UNKNOWN_OPAQUE      (3u)

#define OPACITY_BAKE_THREAD_COUNT (64)

#define OPACITY_READ_MASK_GROUP_SIZE (8)

// ESamplerMode's values, which the baker passes through from the material's sampler
#define OPACITY_ADDRESS_WRAP   (1)
#define OPACITY_ADDRESS_MIRROR (2)
#define OPACITY_ADDRESS_CLAMP  (3)

// From here on, a float texel position holds no part of a texel
#define OPACITY_MAX_TEXEL_POSITION (8388608.0f)

// The most texel cells a micro-triangle's bounds may span for its cells to be walked: at the finest level, those of a triangle that spans a
// 16384x16384 mask once
#define OPACITY_MAX_CELLS (257.0f * 257.0f)

#define OPACITY_MAX_POLYGON_VERTICES (8)
#define OPACITY_EMPTY_BOUNDS         float2(1.0e30f, -1.0e30f)

SHADER_CONSTANT_BLOCK_BEGIN
    // 0-16
    uint FirstIndex;
    uint NumTriangles;
    uint TriangleOffset;
    uint MaxSubdivisionLevel;
    // 16-32
    uint2 TextureSize;
    uint  WordsPerTriangle;
    float OpacityFactor;
    // 32-48
    float Cutoff;
    float TexelsPerMicroTriangle;
    uint  Channel;
    uint  bInvert;
    // 48-64
    uint AddressModeU;
    uint AddressModeV;
    uint Level;
    uint LevelListOffset;
    // 64-76
    float ViewportSize;
    float RasterWrapPeriod;
    // FOpacityMicromapBaker::GetMargin of the texture's format
    float Margin;
SHADER_CONSTANT_BLOCK_END

StructuredBuffer<FVertexAttributes> Attributes    : register(t0);
ByteAddressBuffer                   Indices       : register(t1);
Texture2D<float4>                   SourceTexture : register(t2);

RWByteAddressBuffer OutData   : register(u0);
RWByteAddressBuffer OutStates : register(u1);

groupshared uint GroupWords[OPACITY_MICROMAP_MAX_WORDS];
groupshared uint GroupStates;

// The order the Vulkan specification defines for micromap data: a triangle is split at its edge midpoints and visited child by child,
// the one at vertex 0, the middle one, the one at vertex 1 and the one at vertex 2, the middle and last with their vertex order flipped.
// Corners are counted in steps of 1 / 2^level, which keeps every midpoint exact
void GetMicroTriangleBarycentrics(uint MicroTriangle, uint SubdivisionLevel, out float2 OutBarycentrics0, out float2 OutBarycentrics1, out float2 OutBarycentrics2)
{
    const uint Size = 1u << SubdivisionLevel;

    uint2 Vertex0 = uint2(0, 0);
    uint2 Vertex1 = uint2(Size, 0);
    uint2 Vertex2 = uint2(0, Size);

    for (uint Level = SubdivisionLevel; Level > 0; --Level)
    {
        const uint  Child    = (MicroTriangle >> (2 * (Level - 1))) & 3u;
        const uint2 Middle01 = (Vertex0 + Vertex1) / 2;
        const uint2 Middle02 = (Vertex0 + Vertex2) / 2;
        const uint2 Middle12 = (Vertex1 + Vertex2) / 2;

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

    const float Scale = 1.0f / float(Size);
    OutBarycentrics0 = float2(Vertex0) * Scale;
    OutBarycentrics1 = float2(Vertex1) * Scale;
    OutBarycentrics2 = float2(Vertex2) * Scale;
}

// The float math the classification depends on is precise, so no compiler fuses or reorders it and the CPU bake, which rounds every operation
// as written, classifies every micro-triangle the same

// Positions are in texels, where texel centres are whole numbers, as the bilinear filter sees them
void LoadTrianglePositions(uint Triangle, out float2 OutPosition0, out float2 OutPosition1, out float2 OutPosition2)
{
    const uint3  VertexIndices = Indices.Load3((Constants.FirstIndex + Triangle * 3) * OPACITY_UINT_SIZE);
    const float2 TextureSize   = float2(Constants.TextureSize);

    precise const float2 Position0 = Attributes[VertexIndices.x].TexCoord * TextureSize - 0.5f;
    precise const float2 Position1 = Attributes[VertexIndices.y].TexCoord * TextureSize - 0.5f;
    precise const float2 Position2 = Attributes[VertexIndices.z].TexCoord * TextureSize - 0.5f;
    OutPosition0 = Position0;
    OutPosition1 = Position1;
    OutPosition2 = Position2;
}

void GetMicroTriangleCorners(float2 Position0, float2 Edge1, float2 Edge2, uint MicroTriangle, uint SubdivisionLevel, out float2 OutCorner0, out float2 OutCorner1, out float2 OutCorner2)
{
    float2 Barycentrics0;
    float2 Barycentrics1;
    float2 Barycentrics2;
    GetMicroTriangleBarycentrics(MicroTriangle, SubdivisionLevel, Barycentrics0, Barycentrics1, Barycentrics2);

    precise const float2 Corner0 = Position0 + Edge1 * Barycentrics0.x + Edge2 * Barycentrics0.y;
    precise const float2 Corner1 = Position0 + Edge1 * Barycentrics1.x + Edge2 * Barycentrics1.y;
    precise const float2 Corner2 = Position0 + Edge1 * Barycentrics2.x + Edge2 * Barycentrics2.y;
    OutCorner0 = Corner0;
    OutCorner1 = Corner1;
    OutCorner2 = Corner2;
}

// The level at which a micro-triangle covers about TexelsPerMicroTriangle texels, or the maximum level when that is zero: each level
// quarters the area, so the level is half the log2 of the area over TexelsPerMicroTriangle, rounded, which steps up where the area reaches
// TexelsPerMicroTriangle times 2^(2 Level + 1). Comparing with those powers needs no division or log2, so the CPU bake finds the same level
uint GetSubdivisionLevel(float2 TexelEdge1, float2 TexelEdge2)
{
    if (Constants.TexelsPerMicroTriangle <= 0.0f)
    {
        return Constants.MaxSubdivisionLevel;
    }

    precise const float TexelArea = 0.5f * abs(TexelEdge1.x * TexelEdge2.y - TexelEdge1.y * TexelEdge2.x);

    uint Level = 0;
    while (Level < Constants.MaxSubdivisionLevel && TexelArea >= Constants.TexelsPerMicroTriangle * float(2u << (2 * Level)))
    {
        ++Level;
    }

    return Level;
}

uint ResolveTexel(int Texel, uint Size, uint AddressMode)
{
    const int SignedSize = int(Size);
    if (AddressMode == OPACITY_ADDRESS_CLAMP)
    {
        return uint(clamp(Texel, 0, SignedSize - 1));
    }

    if (AddressMode == OPACITY_ADDRESS_MIRROR)
    {
        const int Period  = SignedSize * 2;
        const int Wrapped = ((Texel % Period) + Period) % Period;
        return uint(Wrapped < SignedSize ? Wrapped : Period - 1 - Wrapped);
    }

    return uint(((Texel % SignedSize) + SignedSize) % SignedSize);
}

// The routed channel of a texel of the top mip, as the GPU decodes it
float LoadChannel(uint2 Texel)
{
    const float4 ChannelMask = float4(Constants.Channel == 0, Constants.Channel == 1, Constants.Channel == 2, Constants.Channel == 3);
    return dot(SourceTexture.Load(int3(Texel, 0)), ChannelMask);
}

float LoadOpacity(int2 Texel)
{
    const uint2 Resolved = uint2(ResolveTexel(Texel.x, Constants.TextureSize.x, Constants.AddressModeU), ResolveTexel(Texel.y, Constants.TextureSize.y, Constants.AddressModeV));

    float Opacity = LoadChannel(Resolved);
    if (Constants.bInvert != 0)
    {
        Opacity = 1.0f - Opacity;
    }

    return Opacity * Constants.OpacityFactor;
}

float EvaluateBilinear(float4 Corners, float2 Position)
{
    precise const float Value = lerp(lerp(Corners.x, Corners.y, Position.x), lerp(Corners.z, Corners.w, Position.x), Position.y);
    return Value;
}

// Keeps the part of a polygon on one side of an axis-aligned line
void ClipPolygon(inout float2 Vertices[OPACITY_MAX_POLYGON_VERTICES], inout uint NumVertices, uint Axis, float Bound, bool bKeepAbove)
{
    float2 Clipped[OPACITY_MAX_POLYGON_VERTICES];
    uint   NumClipped = 0;

    for (uint Index = 0; Index < NumVertices; ++Index)
    {
        const float2 Current = Vertices[Index];
        const float2 Next    = Vertices[(Index + 1) % NumVertices];

        const float CurrentDistance = bKeepAbove ? Current[Axis] - Bound : Bound - Current[Axis];
        const float NextDistance    = bKeepAbove ? Next[Axis] - Bound : Bound - Next[Axis];

        if (CurrentDistance >= 0.0f && NumClipped < OPACITY_MAX_POLYGON_VERTICES)
        {
            Clipped[NumClipped++] = Current;
        }

        if ((CurrentDistance >= 0.0f) != (NextDistance >= 0.0f) && NumClipped < OPACITY_MAX_POLYGON_VERTICES)
        {
            precise const float  Fraction = CurrentDistance / (CurrentDistance - NextDistance);
            precise const float2 Point    = lerp(Current, Next, Fraction);
            Clipped[NumClipped++] = Point;
        }
    }

    Vertices    = Clipped;
    NumVertices = NumClipped;
}

// Grows the bounds by the filtered opacity over the part of the micro-triangle inside one texel cell, returning false when it misses the
// cell: a bilinear function has no extremes inside a region, only at its corners and along its edges, where it is quadratic
bool AccumulateCellBounds(float2 Corner0, float2 Corner1, float2 Corner2, int2 Cell, inout float2 Bounds)
{
    const float2 CellOrigin = float2(Cell);

    float2 Polygon[OPACITY_MAX_POLYGON_VERTICES];
    Polygon[0] = Corner0 - CellOrigin;
    Polygon[1] = Corner1 - CellOrigin;
    Polygon[2] = Corner2 - CellOrigin;
    uint NumVertices = 3;

    ClipPolygon(Polygon, NumVertices, 0, 0.0f, true);
    ClipPolygon(Polygon, NumVertices, 0, 1.0f, false);
    ClipPolygon(Polygon, NumVertices, 1, 0.0f, true);
    ClipPolygon(Polygon, NumVertices, 1, 1.0f, false);

    if (NumVertices == 0)
    {
        return false;
    }

    const float4 Corners = float4(
        LoadOpacity(Cell),
        LoadOpacity(Cell + int2(1, 0)),
        LoadOpacity(Cell + int2(0, 1)),
        LoadOpacity(Cell + int2(1, 1)));

    const float CornerMin = min(min(Corners.x, Corners.y), min(Corners.z, Corners.w));
    const float CornerMax = max(max(Corners.x, Corners.y), max(Corners.z, Corners.w));

    if (CornerMin >= Constants.Cutoff + Constants.Margin || CornerMax < Constants.Cutoff - Constants.Margin)
    {
        Bounds = float2(min(Bounds.x, CornerMin), max(Bounds.y, CornerMax));
        return true;
    }

    precise const float Bilinear = Corners.x - Corners.y - Corners.z + Corners.w;
    for (uint Index = 0; Index < NumVertices; ++Index)
    {
        const float2 Start = Polygon[Index];
        const float2 Delta = Polygon[(Index + 1) % NumVertices] - Start;

        const float StartValue = EvaluateBilinear(Corners, Start);
        Bounds = float2(min(Bounds.x, StartValue), max(Bounds.y, StartValue));

        // Along the edge the opacity is StartValue + Linear t + Quadratic t^2
        precise const float Quadratic = Bilinear * Delta.x * Delta.y;
        precise const float Linear    = (Corners.y - Corners.x) * Delta.x + (Corners.z - Corners.x) * Delta.y + Bilinear * (Start.x * Delta.y + Start.y * Delta.x);

        if (abs(Quadratic) > 1e-12f)
        {
            precise const float Extreme = -Linear / (2.0f * Quadratic);
            if (Extreme > 0.0f && Extreme < 1.0f)
            {
                precise const float2 ExtremePosition = Start + Delta * Extreme;
                const float ExtremeValue = EvaluateBilinear(Corners, ExtremePosition);
                Bounds = float2(min(Bounds.x, ExtremeValue), max(Bounds.y, ExtremeValue));
            }
        }
    }

    return true;
}

// Neither opaque nor transparent, which more cells can't change, as they only widen the bounds
bool IsUnknown(float2 Bounds)
{
    return Bounds.x < Constants.Cutoff + Constants.Margin && Bounds.y >= Constants.Cutoff - Constants.Margin;
}

void AddVertexToRowSpan(float2 Vertex, float RowMin, float RowMax, inout float2 Span)
{
    if (Vertex.y >= RowMin && Vertex.y <= RowMax)
    {
        Span = float2(min(Span.x, Vertex.x), max(Span.y, Vertex.x));
    }
}

void AddEdgeToRowSpan(float2 Start, float2 End, float RowY, inout float2 Span)
{
    if ((Start.y - RowY) * (End.y - RowY) <= 0.0f && Start.y != End.y)
    {
        precise const float X = Start.x + (End.x - Start.x) * ((RowY - Start.y) / (End.y - Start.y));
        Span = float2(min(Span.x, X), max(Span.y, X));
    }
}

// The x-range the micro-triangle covers between RowMin and RowMax: its corners inside the row and where its edges cross the row's bounds
float2 GetRowSpan(float2 Corner0, float2 Corner1, float2 Corner2, float RowMin, float RowMax)
{
    float2 Span = OPACITY_EMPTY_BOUNDS;
    AddVertexToRowSpan(Corner0, RowMin, RowMax, Span);
    AddVertexToRowSpan(Corner1, RowMin, RowMax, Span);
    AddVertexToRowSpan(Corner2, RowMin, RowMax, Span);
    AddEdgeToRowSpan(Corner0, Corner1, RowMin, Span);
    AddEdgeToRowSpan(Corner1, Corner2, RowMin, Span);
    AddEdgeToRowSpan(Corner2, Corner0, RowMin, Span);
    AddEdgeToRowSpan(Corner0, Corner1, RowMax, Span);
    AddEdgeToRowSpan(Corner1, Corner2, RowMax, Span);
    AddEdgeToRowSpan(Corner2, Corner0, RowMax, Span);
    return Span;
}

// The filtered opacity over the micro-triangle, from every texel cell it touches, stopping once it can only be unknown
float2 GetOpacityBounds(float2 Corner0, float2 Corner1, float2 Corner2)
{
    float2 Bounds = OPACITY_EMPTY_BOUNDS;

    const int2 FirstCell = int2(floor(min(min(Corner0, Corner1), Corner2)));
    const int2 LastCell  = int2(floor(max(max(Corner0, Corner1), Corner2)));

    for (int CellY = FirstCell.y; CellY <= LastCell.y; ++CellY)
    {
        // Widened a little, so cells the clip only just touches are still visited
        const float2 Span   = GetRowSpan(Corner0, Corner1, Corner2, float(CellY), float(CellY + 1));
        const int    FirstX = max(FirstCell.x, int(floor(Span.x - 1.0e-3f)));
        const int    LastX  = min(LastCell.x, int(floor(Span.y + 1.0e-3f)));

        for (int CellX = FirstX; CellX <= LastX; ++CellX)
        {
            if (AccumulateCellBounds(Corner0, Corner1, Corner2, int2(CellX, CellY), Bounds) && IsUnknown(Bounds))
            {
                return Bounds;
            }
        }
    }

    return Bounds;
}

float SampleBilinearOpacity(float2 Position)
{
    const float2 CellOrigin = floor(Position);
    const int2   Cell       = int2(CellOrigin);

    const float4 Corners = float4(
        LoadOpacity(Cell),
        LoadOpacity(Cell + int2(1, 0)),
        LoadOpacity(Cell + int2(0, 1)),
        LoadOpacity(Cell + int2(1, 1)));

    return EvaluateBilinear(Corners, Position - CellOrigin);
}

// False when a corner isn't finite, or lies too far out for its place in a texel to be known. The bits are compared, since the compiler may
// take it that floats are never NaN
bool AreCornersOnTexelGrid(float2 Corner0, float2 Corner1, float2 Corner2)
{
    const uint AbsoluteMask = 0x7FFFFFFFu;
    const uint MaxPosition  = asuint(OPACITY_MAX_TEXEL_POSITION);
    return all((asuint(Corner0) & AbsoluteMask) < MaxPosition) && all((asuint(Corner1) & AbsoluteMask) < MaxPosition) && all((asuint(Corner2) & AbsoluteMask) < MaxPosition);
}

// Tiled or damaged texture coordinates can spread a micro-triangle over more cells than a GPU walks before its driver gives up on it, which
// leaves it unknown
bool CanWalkCells(float2 Corner0, float2 Corner1, float2 Corner2)
{
    precise const float2 Extent   = max(max(Corner0, Corner1), Corner2) - min(min(Corner0, Corner1), Corner2);
    precise const float  NumCells = (Extent.x + 1.0f) * (Extent.y + 1.0f);
    return AreCornersOnTexelGrid(Corner0, Corner1, Corner2) && NumCells <= OPACITY_MAX_CELLS;
}

// An unknown micro-triangle leans to the side its centre is on
uint GetUnknownState(float2 Corner0, float2 Corner1, float2 Corner2)
{
    if (!AreCornersOnTexelGrid(Corner0, Corner1, Corner2))
    {
        return OPACITY_STATE_UNKNOWN_OPAQUE;
    }

    // Multiplied rather than divided, since a GPU's division isn't rounded exactly and the CPU bake must pick the same side
    precise const float2 Centre = (Corner0 + Corner1 + Corner2) * (1.0f / 3.0f);
    return SampleBilinearOpacity(Centre) >= Constants.Cutoff ? OPACITY_STATE_UNKNOWN_OPAQUE : OPACITY_STATE_UNKNOWN_TRANSPARENT;
}

uint ClassifyMicroTriangle(float2 Corner0, float2 Corner1, float2 Corner2)
{
    [branch]
    if (!CanWalkCells(Corner0, Corner1, Corner2))
    {
        return GetUnknownState(Corner0, Corner1, Corner2);
    }

    const float2 Bounds = GetOpacityBounds(Corner0, Corner1, Corner2);
    if (Bounds.x >= Constants.Cutoff + Constants.Margin)
    {
        return OPACITY_STATE_OPAQUE;
    }

    if (Bounds.y < Constants.Cutoff - Constants.Margin)
    {
        return OPACITY_STATE_TRANSPARENT;
    }

    return GetUnknownState(Corner0, Corner1, Corner2);
}

uint GetNumMicroTriangles(uint SubdivisionLevel)
{
    return 1u << (2 * SubdivisionLevel);
}

uint GetMicroTriangleWord(uint MicroTriangle)
{
    return MicroTriangle / OPACITY_MICRO_TRIANGLES_PER_WORD;
}

uint GetMicroTriangleShift(uint MicroTriangle)
{
    return (MicroTriangle % OPACITY_MICRO_TRIANGLES_PER_WORD) * OPACITY_BITS_PER_MICRO_TRIANGLE;
}

// The byte address of one of a triangle's words, in the buffers that hold WordsPerTriangle words for each triangle
uint GetTriangleWordAddress(uint Triangle, uint Word)
{
    return (Triangle * Constants.WordsPerTriangle + Word) * OPACITY_UINT_SIZE;
}

void ClearGroupStates(uint GroupIndex)
{
    for (uint Word = GroupIndex; Word < Constants.WordsPerTriangle; Word += OPACITY_BAKE_THREAD_COUNT)
    {
        GroupWords[Word] = 0;
    }

    if (GroupIndex == 0)
    {
        GroupStates = 0;
    }
}

void StoreGroupState(uint MicroTriangle, uint State)
{
    InterlockedOr(GroupWords[GetMicroTriangleWord(MicroTriangle)], State << GetMicroTriangleShift(MicroTriangle));
    InterlockedOr(GroupStates, 1u << State);
}

// Each triangle's micro-triangles as 2-bit states, and which states it holds alongside its level
void WriteGroupStates(uint GroupIndex, uint Triangle, uint SubdivisionLevel)
{
    for (uint Word = GroupIndex; Word < Constants.WordsPerTriangle; Word += OPACITY_BAKE_THREAD_COUNT)
    {
        OutData.Store(GetTriangleWordAddress(Triangle, Word), GroupWords[Word]);
    }

    if (GroupIndex == 0)
    {
        OutStates.Store(Triangle * OPACITY_UINT_SIZE, GroupStates | (SubdivisionLevel << OPACITY_LEVEL_SHIFT));
    }
}

#endif
