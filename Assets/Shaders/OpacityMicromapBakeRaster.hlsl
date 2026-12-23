#include "OpacityMicromapBake.hlsli"

// The texel grid is the screen, a pixel per texel cell, and each micro-triangle is drawn on it with conservative rasterization, so its
// pixel shader runs once for every cell the micro-triangle touches

#define RASTER_FLAG_NOT_OPAQUE      (1u)
#define RASTER_FLAG_NOT_TRANSPARENT (2u)

// Micro-triangles are drawn at least this many cells short of the viewport's far sides, so conservative rasterization reaches every cell they
// touch. On its near sides one can start at the edge, as no micro-triangle touches a cell before its first
#define RASTER_VIEWPORT_BORDER (1.0f)

// FRHIDrawIndirectParameters, one for each level: vertices per instance, instances, first vertex and first instance
#define RASTER_DRAW_ARGUMENTS_SIZE            (16u)
#define RASTER_DRAW_ARGUMENTS_INSTANCE_OFFSET (4u)

ByteAddressBuffer   LevelLists      : register(t3);
RWByteAddressBuffer OutLevelLists   : register(u2);
RWByteAddressBuffer OutIndirectArgs : register(u3);
RWByteAddressBuffer Flags           : register(u4);

// One group per triangle: clears its flags, picks its level and queues it for that level's draw
[numthreads(OPACITY_BAKE_THREAD_COUNT, 1, 1)]
void Setup(uint3 GroupID : SV_GroupID, uint GroupIndex : SV_GroupIndex)
{
    const uint Triangle = Constants.TriangleOffset + GroupID.x;
    if (Triangle >= Constants.NumTriangles)
    {
        return;
    }

    for (uint Word = GroupIndex; Word < Constants.WordsPerTriangle; Word += OPACITY_BAKE_THREAD_COUNT)
    {
        Flags.Store(GetTriangleWordAddress(Triangle, Word), 0);
    }

    if (GroupIndex != 0)
    {
        return;
    }

    float2 Position0;
    float2 Position1;
    float2 Position2;
    LoadTrianglePositions(Triangle, Position0, Position1, Position2);

    const uint SubdivisionLevel = GetSubdivisionLevel(Position1 - Position0, Position2 - Position0);
    OutStates.Store(Triangle * OPACITY_UINT_SIZE, SubdivisionLevel << OPACITY_LEVEL_SHIFT);

    // Micro-triangles that can't fit the viewport with a border on both sides are left undrawn, for the resolve to classify in compute; the
    // vertex shader places them up to a cell past the border
    const float2 Extent = (max(max(Position0, Position1), Position2) - min(min(Position0, Position1), Position2)) / float(1u << SubdivisionLevel);
    if (max(Extent.x, Extent.y) + 2.0f * RASTER_VIEWPORT_BORDER + 1.0f >= Constants.ViewportSize)
    {
        return;
    }

    uint Slot;
    OutIndirectArgs.InterlockedAdd(SubdivisionLevel * RASTER_DRAW_ARGUMENTS_SIZE + RASTER_DRAW_ARGUMENTS_INSTANCE_OFFSET, 1, Slot);
    OutLevelLists.Store((SubdivisionLevel * Constants.NumTriangles + Slot) * OPACITY_UINT_SIZE, Triangle);
}

struct FRasterVaryings
{
    float4                 Position      : SV_Position;
    nointerpolation uint2  MicroTriangle : MICRO_TRIANGLE;
    nointerpolation int2   CellOffset    : CELL_OFFSET;
    nointerpolation float4 Corners01     : CORNERS_A;
    nointerpolation float2 Corner2       : CORNERS_B;
};

// One instance per triangle of the draw's level, three vertices per micro-triangle
FRasterVaryings RasterVS(uint VertexID : SV_VertexID, uint InstanceID : SV_InstanceID)
{
    const uint Triangle      = LevelLists.Load((Constants.LevelListOffset + InstanceID) * OPACITY_UINT_SIZE);
    const uint MicroTriangle = VertexID / 3;
    const uint Corner        = VertexID % 3;

    float2 Position0;
    float2 Position1;
    float2 Position2;
    LoadTrianglePositions(Triangle, Position0, Position1, Position2);

    float2 Corner0;
    float2 Corner1;
    float2 Corner2;
    GetMicroTriangleCorners(Position0, Position1 - Position0, Position2 - Position0, MicroTriangle, Constants.Level, Corner0, Corner1, Corner2);

    // Micro-triangles keep their place on the texel grid, wrapped by the period, unless that pushes them past the viewport; the pixel
    // shader adds the offset back to find its cell
    const float2 MinCorner = min(min(Corner0, Corner1), Corner2);
    const float2 MaxCorner = max(max(Corner0, Corner1), Corner2);

    float2 Offset = floor(MinCorner / Constants.RasterWrapPeriod) * Constants.RasterWrapPeriod;
    if (any(MaxCorner - Offset + RASTER_VIEWPORT_BORDER >= Constants.ViewportSize))
    {
        Offset = floor(MinCorner) - RASTER_VIEWPORT_BORDER;
    }

    float2 Screen = (Corner == 0 ? Corner0 : (Corner == 1 ? Corner1 : Corner2)) - Offset;

    // One that still doesn't fit, or whose cells aren't walked in compute either, is collapsed off the viewport, so it sets no flags and the
    // resolve classifies it in compute
    if (any(MaxCorner - Offset + RASTER_VIEWPORT_BORDER >= Constants.ViewportSize) || !CanWalkCells(Corner0, Corner1, Corner2))
    {
        Screen = -Constants.ViewportSize;
    }

    FRasterVaryings Output;
    Output.Position      = float4(Screen.x / Constants.ViewportSize * 2.0f - 1.0f, 1.0f - Screen.y / Constants.ViewportSize * 2.0f, 0.5f, 1.0f);
    Output.MicroTriangle = uint2(Triangle, MicroTriangle);
    Output.CellOffset    = int2(Offset);
    Output.Corners01     = float4(Corner0, Corner1);
    Output.Corner2       = Corner2;
    return Output;
}

// Marks the micro-triangle as reaching below or above the cutoff in this cell
void RasterPS(FRasterVaryings Input)
{
    const int2 Cell = int2(floor(Input.Position.xy)) + Input.CellOffset;

    float2 Bounds = OPACITY_EMPTY_BOUNDS;
    if (!AccumulateCellBounds(Input.Corners01.xy, Input.Corners01.zw, Input.Corner2, Cell, Bounds))
    {
        return;
    }

    uint Bits = 0;
    if (Bounds.x < Constants.Cutoff + Constants.Margin)
    {
        Bits |= RASTER_FLAG_NOT_OPAQUE;
    }

    if (Bounds.y >= Constants.Cutoff - Constants.Margin)
    {
        Bits |= RASTER_FLAG_NOT_TRANSPARENT;
    }

    const uint MicroTriangle = Input.MicroTriangle.y;
    const uint Address       = GetTriangleWordAddress(Input.MicroTriangle.x, GetMicroTriangleWord(MicroTriangle));
    Flags.InterlockedOr(Address, Bits << GetMicroTriangleShift(MicroTriangle));
}

// One group per triangle: turns the flags its cells set into states, classifying in compute the micro-triangles that weren't drawn
[numthreads(OPACITY_BAKE_THREAD_COUNT, 1, 1)]
void Resolve(uint3 GroupID : SV_GroupID, uint GroupIndex : SV_GroupIndex)
{
    const uint Triangle = Constants.TriangleOffset + GroupID.x;
    if (Triangle >= Constants.NumTriangles)
    {
        return;
    }

    ClearGroupStates(GroupIndex);
    GroupMemoryBarrierWithGroupSync();

    float2 Position0;
    float2 Position1;
    float2 Position2;
    LoadTrianglePositions(Triangle, Position0, Position1, Position2);

    const float2 Edge1 = Position1 - Position0;
    const float2 Edge2 = Position2 - Position0;

    const uint SubdivisionLevel  = (OutStates.Load(Triangle * OPACITY_UINT_SIZE) >> OPACITY_LEVEL_SHIFT) & OPACITY_LEVEL_MASK;
    const uint NumMicroTriangles = GetNumMicroTriangles(SubdivisionLevel);

    for (uint MicroTriangle = GroupIndex; MicroTriangle < NumMicroTriangles; MicroTriangle += OPACITY_BAKE_THREAD_COUNT)
    {
        const uint Address = GetTriangleWordAddress(Triangle, GetMicroTriangleWord(MicroTriangle));
        const uint Bits    = (Flags.Load(Address) >> GetMicroTriangleShift(MicroTriangle)) & OPACITY_MICRO_TRIANGLE_MASK;

        float2 Corner0;
        float2 Corner1;
        float2 Corner2;
        GetMicroTriangleCorners(Position0, Edge1, Edge2, MicroTriangle, SubdivisionLevel, Corner0, Corner1, Corner2);

        uint State;
        if (Bits == RASTER_FLAG_NOT_TRANSPARENT)
        {
            State = OPACITY_STATE_OPAQUE;
        }
        else if (Bits == RASTER_FLAG_NOT_OPAQUE)
        {
            State = OPACITY_STATE_TRANSPARENT;
        }
        else if (Bits != 0)
        {
            State = GetUnknownState(Corner0, Corner1, Corner2);
        }
        else
        {
            State = ClassifyMicroTriangle(Corner0, Corner1, Corner2);
        }

        StoreGroupState(MicroTriangle, State);
    }

    GroupMemoryBarrierWithGroupSync();
    WriteGroupStates(GroupIndex, Triangle, SubdivisionLevel);
}
