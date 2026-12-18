#ifndef RAY_TRACING_BINDLESS_HLSLI
#define RAY_TRACING_BINDLESS_HLSLI

#define RT_MAX_POINT_LIGHTS 8

#define RT_GEOMETRY_FLAG_ALPHA_TESTED (1u)

// OpacityMicromapIndexFormat when the sub-mesh links the placeholder micromap, whose micro-triangles are all unknown
#define RT_OPACITY_MICROMAP_PLACEHOLDER (255u)

struct FRayTracingSceneConstants
{
    // 0-16
    uint FrameIndex;
    uint NumSkyLightMips;  // Mip count of the specular cube-map
    uint NumPointLights;   // Number of valid entries in the point-light arrays
    uint Padding0;
    // 16-32
    float3 SunDirection;
    float  SunPadding0;
    // 32-48
    float3 SunColor;
    float  SunPadding1;
    // 48-176
    float4 PointLightPositionRadius[RT_MAX_POINT_LIGHTS];
    // 176-304
    float4 PointLightColor[RT_MAX_POINT_LIGHTS];
    // 304-320
    float  ReflectionMaxRayDistance;
    float  ReflectionMirrorRoughnessThreshold;
    float  ReflectionRayBias;
    float  Padding1;

    // 320-336
    uint   ReflectionSampler;   // One of REFLECTION_SAMPLER_*
    uint   ReflectionNoiseSize; // Edge length of the blue noise mask; 0 when no mask is bound
    uint   Padding2;
    uint   Padding3;

    // 336-352
    float3 SkyLightColor;       // What the diffuse and specular cubes are scaled by
    float  SkyLightRotation;

    // 352-368
    float  SkyboxIntensity;
    float  SkyboxRotation;
    float2 Padding4;
};

struct FRayTracingGeometryIndices
{
    // 0-16
    uint  AttributesHandle;
    uint  IndicesHandle;
    uint  MaterialIndex;
    float DeterminantSign;
    // 16-32
    uint  FirstTriangle;
    uint  Flags;
    uint  OpacityMicromapIndicesHandle;
    uint  OpacityMicromapEntriesHandle;
    // 32-40
    uint  OpacityMicromapDataHandle;
    uint  OpacityMicromapIndexFormat;
};

#endif
