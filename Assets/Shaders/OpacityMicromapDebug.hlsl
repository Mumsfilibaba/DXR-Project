#include "Structs.hlsli"
#include "Constants.hlsli"
#include "DepthHelpers.hlsli"
#include "RayTracingHelpers.hlsli"
#include "RayTracingBindless.hlsli"
#include "BindlessHelpers.hlsli"

// The states of the API's micromap data; a special index -1 to -4 stands for a whole triangle in the state -Index - 1
#define OPACITY_STATE_TRANSPARENT         (0u)
#define OPACITY_STATE_OPAQUE              (1u)
#define OPACITY_STATE_UNKNOWN_TRANSPARENT (2u)
#define OPACITY_STATE_UNKNOWN_OPAQUE      (3u)

// EOpacityMicromapIndexFormat::uint16 and EOpacityMicromapFormat::OC1_4State
#define OPACITY_INDEX_FORMAT_UINT16 (2u)
#define OPACITY_FORMAT_4_STATE      (2u)

// FRHIOpacityMicromapTriangleDesc: the byte offset of its data, then its level and its format, 16 bits each
#define OPACITY_ENTRY_SIZE (8u)

#define DEBUG_GROUP_SIZE (8)
#define DEBUG_NO_HIT     (0xFFFFFFFFu)

ConstantBuffer<FCamera> CameraBuffer : register(b0);

RaytracingAccelerationStructure              Scene         : register(t0);
StructuredBuffer<FRayTracingGeometryIndices> GeometryTable : register(t9);
TEXTURE_FORMAT_UNKNOWN RWTexture2D<float4>   OutTexture    : register(u0);

groupshared uint   GroupRows[DEBUG_GROUP_SIZE * DEBUG_GROUP_SIZE];
groupshared uint   GroupPrimitives[DEBUG_GROUP_SIZE * DEBUG_GROUP_SIZE];
groupshared float2 GroupBarycentrics[DEBUG_GROUP_SIZE * DEBUG_GROUP_SIZE];

// The micro-triangle holding a point, in the order the Vulkan specification defines for micromap data: at each level the point is in the
// child at the vertex it weighs half or more toward, or else in the middle child, and its weights carry over to that child's vertices in
// the child's order (vertex 0 and the midpoints of edges 01 and 02; the midpoints of 02, 12 and 01; the midpoint of 01, vertex 1 and the
// midpoint of 12; the midpoints of 12 and 02 and vertex 2)
uint GetMicroTriangleIndex(float2 Barycentrics, uint SubdivisionLevel)
{
    float3 Weights = float3(1.0f - Barycentrics.x - Barycentrics.y, Barycentrics.x, Barycentrics.y);

    uint Index = 0;
    for (uint Level = 0; Level < SubdivisionLevel; ++Level)
    {
        uint Child;
        if (Weights.x >= 0.5f)
        {
            Child   = 0;
            Weights = float3(Weights.x - Weights.y - Weights.z, 2.0f * Weights.y, 2.0f * Weights.z);
        }
        else if (Weights.y >= 0.5f)
        {
            Child   = 2;
            Weights = float3(2.0f * Weights.x, Weights.y - Weights.x - Weights.z, 2.0f * Weights.z);
        }
        else if (Weights.z >= 0.5f)
        {
            Child   = 3;
            Weights = float3(2.0f * Weights.y, 2.0f * Weights.x, Weights.z - Weights.x - Weights.y);
        }
        else
        {
            Child   = 1;
            Weights = float3(Weights.x - Weights.y + Weights.z, Weights.y + Weights.z - Weights.x, Weights.x + Weights.y - Weights.z);
        }

        Index = Index * 4 + Child;
    }

    return Index;
}

// The state the baked data gives the micro-triangle at the hit, and the level of the triangle it is in
uint GetOpacityMicromapState(FRayTracingGeometryIndices Geometry, uint PrimitiveIndex, float2 Barycentrics, out uint OutSubdivisionLevel)
{
    OutSubdivisionLevel = 0;
    if (Geometry.OpacityMicromapIndexFormat == RT_OPACITY_MICROMAP_PLACEHOLDER)
    {
        return OPACITY_STATE_UNKNOWN_OPAQUE;
    }

    ByteAddressBuffer Indices = GetResourceFromPackedDescriptorIndexNonUniform(Geometry.OpacityMicromapIndicesHandle);

    // The special indices are the last four values of either width
    int Index;
    if (Geometry.OpacityMicromapIndexFormat == OPACITY_INDEX_FORMAT_UINT16)
    {
        const uint Word  = Indices.Load((PrimitiveIndex / 2) * 4);
        const uint Value = (PrimitiveIndex & 1) != 0 ? (Word >> 16) : (Word & 0xFFFFu);
        Index = Value >= 0xFFFCu ? int(Value) - 0x10000 : int(Value);
    }
    else
    {
        Index = asint(Indices.Load(PrimitiveIndex * 4));
    }

    if (Index < 0)
    {
        return uint(-Index - 1);
    }

    ByteAddressBuffer Entries = GetResourceFromPackedDescriptorIndexNonUniform(Geometry.OpacityMicromapEntriesHandle);
    ByteAddressBuffer Data    = GetResourceFromPackedDescriptorIndexNonUniform(Geometry.OpacityMicromapDataHandle);

    const uint2 Entry = Entries.Load2(uint(Index) * OPACITY_ENTRY_SIZE);
    OutSubdivisionLevel = Entry.y & 0xFFFFu;

    const uint BitsPerState = (Entry.y >> 16) == OPACITY_FORMAT_4_STATE ? 2 : 1;
    const uint Bit          = Entry.x * 8 + GetMicroTriangleIndex(Barycentrics, OutSubdivisionLevel) * BitsPerState;
    return (Data.Load((Bit / 32) * 4) >> (Bit % 32)) & ((1u << BitsPerState) - 1u);
}

float3 GetStateColor(uint State)
{
    switch (State)
    {
        case OPACITY_STATE_TRANSPARENT:         return float3(0.80f, 0.18f, 0.16f);
        case OPACITY_STATE_OPAQUE:              return float3(0.22f, 0.70f, 0.28f);
        case OPACITY_STATE_UNKNOWN_TRANSPARENT: return float3(0.95f, 0.55f, 0.12f);
        default:                                return float3(0.95f, 0.85f, 0.20f);
    }
}

// How much of a pixel the lines where any of the weights is a whole number cover, from how far the weights change across a pixel
float GetEdgeCoverage(float3 Weights, float3 Footprint)
{
    const float3 Distance = abs(frac(Weights + 0.5f) - 0.5f);
    const float3 Coverage = saturate(1.0f - Distance / max(Footprint * 0.75f, 1.0e-6f));
    return max(max(Coverage.x, Coverage.y), Coverage.z);
}

[numthreads(DEBUG_GROUP_SIZE, DEBUG_GROUP_SIZE, 1)]
void Main(uint3 DispatchThreadID : SV_DispatchThreadID, uint GroupIndex : SV_GroupIndex)
{
    uint OutputWidth;
    uint OutputHeight;
    OutTexture.GetDimensions(OutputWidth, OutputHeight);

    const uint2 Pixel   = DispatchThreadID.xy;
    const bool  bInside = Pixel.x < OutputWidth && Pixel.y < OutputHeight;

    uint   GeometryRow    = DEBUG_NO_HIT;
    uint   PrimitiveIndex = 0;
    float2 Barycentrics   = float2(0.0f, 0.0f);

    if (bInside)
    {
        const float2 TexCoord = (float2(Pixel) + 0.5f) / float2(OutputWidth, OutputHeight);
        const float3 NearWS   = PositionFromDepth(0.0f, TexCoord, CameraBuffer.ViewProjectionInv);
        const float3 FarWS    = PositionFromDepth(1.0f, TexCoord, CameraBuffer.ViewProjectionInv);

        RayDesc Ray;
        Ray.Origin    = NearWS;
        Ray.Direction = normalize(FarWS - NearWS);
        Ray.TMin      = 0.0f;
        Ray.TMax      = 100000.0f;

        // Forced opaque, with the scene's micromaps off, so the ray stops at the nearest triangle whatever its micro-triangles' states
        RayQuery<RAY_FLAG_FORCE_OPAQUE> Query;
        Query.TraceRayInline(Scene, RAY_FLAG_FORCE_OPAQUE, RAY_TRACING_INSTANCE_MASK_ALL, Ray);
        Query.Proceed();

        if (Query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
        {
            GeometryRow    = Query.CommittedInstanceID() + Query.CommittedGeometryIndex();
            PrimitiveIndex = Query.CommittedPrimitiveIndex();
            Barycentrics   = Query.CommittedTriangleBarycentrics();
        }
    }

    // Neighbouring pixels share their hits, so how far the barycentrics change across a pixel sizes the lines
    GroupRows[GroupIndex]         = GeometryRow;
    GroupPrimitives[GroupIndex]   = PrimitiveIndex;
    GroupBarycentrics[GroupIndex] = Barycentrics;
    GroupMemoryBarrierWithGroupSync();

    if (!bInside)
    {
        return;
    }

    if (GeometryRow == DEBUG_NO_HIT)
    {
        OutTexture[Pixel] = float4(0.0f, 0.0f, 0.0f, 1.0f);
        return;
    }

    const uint NeighbourX = GroupIndex ^ 1;
    const uint NeighbourY = GroupIndex ^ DEBUG_GROUP_SIZE;

    const float2 DeltaX = GroupRows[NeighbourX] == GeometryRow && GroupPrimitives[NeighbourX] == PrimitiveIndex ? GroupBarycentrics[NeighbourX] - Barycentrics : float2(0.0f, 0.0f);
    const float2 DeltaY = GroupRows[NeighbourY] == GeometryRow && GroupPrimitives[NeighbourY] == PrimitiveIndex ? GroupBarycentrics[NeighbourY] - Barycentrics : float2(0.0f, 0.0f);

    float3 Footprint = float3(abs(DeltaX.x + DeltaX.y) + abs(DeltaY.x + DeltaY.y), abs(DeltaX.x) + abs(DeltaY.x), abs(DeltaX.y) + abs(DeltaY.y));
    if (max(max(Footprint.x, Footprint.y), Footprint.z) <= 0.0f)
    {
        Footprint = 0.01f;
    }

    const FRayTracingGeometryIndices Geometry = GeometryTable[GeometryRow];
    const float3                     Weights  = float3(1.0f - Barycentrics.x - Barycentrics.y, Barycentrics.x, Barycentrics.y);

    float3 Color            = float3(0.45f, 0.45f, 0.45f);
    uint   SubdivisionLevel = 0;
    bool   bHasMicromap     = false;

    if ((Geometry.Flags & RT_GEOMETRY_FLAG_ALPHA_TESTED) != 0)
    {
        if (Geometry.OpacityMicromapIndexFormat != 0)
        {
            Color        = GetStateColor(GetOpacityMicromapState(Geometry, PrimitiveIndex, Barycentrics, SubdivisionLevel));
            bHasMicromap = true;
        }
        else
        {
            // Masked, but traced with the alpha test alone
            Color = float3(0.45f, 0.35f, 0.62f);
        }
    }

    // The triangle's edges always, and the micro-triangles' while they are a few pixels across
    float Edge = GetEdgeCoverage(Weights, Footprint);
    if (bHasMicromap && SubdivisionLevel > 0)
    {
        const float Scale = float(1u << SubdivisionLevel);
        if (max(max(Footprint.x, Footprint.y), Footprint.z) * Scale < 0.25f)
        {
            Edge = max(Edge, 0.6f * GetEdgeCoverage(Weights * Scale, Footprint * Scale));
        }
    }

    OutTexture[Pixel] = float4(Color * (1.0f - 0.7f * Edge), 1.0f);
}
