#include "OpacityMicromapBake.hlsli"

// One group per triangle and one thread per micro-triangle, which walks the texel cells it touches
[numthreads(OPACITY_BAKE_THREAD_COUNT, 1, 1)]
void Main(uint3 GroupID : SV_GroupID, uint GroupIndex : SV_GroupIndex)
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

    const uint SubdivisionLevel  = GetSubdivisionLevel(Edge1, Edge2);
    const uint NumMicroTriangles = GetNumMicroTriangles(SubdivisionLevel);

    for (uint MicroTriangle = GroupIndex; MicroTriangle < NumMicroTriangles; MicroTriangle += OPACITY_BAKE_THREAD_COUNT)
    {
        float2 Corner0;
        float2 Corner1;
        float2 Corner2;
        GetMicroTriangleCorners(Position0, Edge1, Edge2, MicroTriangle, SubdivisionLevel, Corner0, Corner1, Corner2);

        StoreGroupState(MicroTriangle, ClassifyMicroTriangle(Corner0, Corner1, Corner2));
    }

    GroupMemoryBarrierWithGroupSync();
    WriteGroupStates(GroupIndex, Triangle, SubdivisionLevel);
}
