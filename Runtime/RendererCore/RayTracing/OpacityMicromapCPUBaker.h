#pragma once
#include "Core/Containers/ArrayView.h"
#include "Core/Containers/Optional.h"
#include "Core/Math/Vector2.h"
#include "RendererCore/RayTracing/OpacityMicromapBaker.h"

struct FOpacityMicromapCPUBakeGeometry
{
    /** The texture coordinates of every vertex, as the vertex attributes the GPU bake reads hold them */
    TArrayView<const FVector2> TexCoords;

    /** 32-bit indices */
    TArrayView<const uint32> Indices;
};

struct FOpacityMicromapCPUBakeMask
{
    /** The routed channel of the opacity texture's top mip, a value per texel row by row, as a shader's Load reads it */
    TArrayView<const float> Values;
    uint32                  Width  = 0;
    uint32                  Height = 0;

    /** The texture's format, which sets how far a GPU's own decoding of it may stray from Values */
    EFormat Format = EFormat::Unknown;

    bool  bInvert       = false;
    float OpacityFactor = 1.0f;

    /** The sampler's address modes and filter; a request using one the bake doesn't model isn't baked */
    ESamplerMode   AddressU = ESamplerMode::Unknown;
    ESamplerMode   AddressV = ESamplerMode::Unknown;
    ESamplerFilter Filter   = ESamplerFilter::Unknown;
};

struct FOpacityMicromapCPUBakeRequest
{
    uint32                      FirstIndex   = 0;
    uint32                      NumTriangles = 0;
    FOpacityMicromapCPUBakeMask Mask;

    /** Values for this request in place of the settings', such as a material's own */
    TOptional<uint32> MaxSubdivisionLevel;
    TOptional<float>  TexelsPerMicroTriangle;
};

struct RENDERERCORE_API OpacityMicromapCPUBaker
{
    /**
     * @brief Bake on the CPU what FOpacityMicromapBaker bakes on the GPU: the same classification of every micro-triangle against the
     * filtered opacity, packed by the same FOpacityMicromapBaker::PackResult, so the two agree entry for entry
     * @return Returns false when the geometry can't be read; otherwise OutResults holds one result per request
     */
    static bool Bake(const FOpacityMicromapCPUBakeGeometry& Geometry, const TArrayView<const FOpacityMicromapCPUBakeRequest>& Requests, const FOpacityMicromapBakeSettings& Settings, TArray<FOpacityMicromapBakeResult>& OutResults);
};
