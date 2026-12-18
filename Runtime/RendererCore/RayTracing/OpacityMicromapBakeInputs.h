#pragma once
#include "Core/Containers/String.h"
#include "Core/Misc/Guid.h"
#include "RendererCore/RayTracing/OpacityMicromapBaker.h"

// What a bake of a sub-mesh reads from its material, filled from a loaded material by the renderer and from a material asset by the
// standalone baker, so both find a bake under the same key
struct FOpacityMicromapBakeMaskDesc
{
    /** True when the material's alpha test runs: alpha is enabled, the material isn't translucent and its opacity route reads a texture it has */
    bool bAlphaMask = false;

    /** The content hash of the opacity texture's asset, or zero when the texture didn't come from one */
    uint64 TextureContentHash = 0;

    /** The opacity route: the texture slot, the channel from 0 for red to 3 for alpha, and whether the channel is inverted */
    uint32 Slot    = 0;
    uint32 Channel = 0;
    bool   bInvert = false;

    float OpacityFactor = 1.0f;

    ESamplerMode   AddressU = ESamplerMode::Unknown;
    ESamplerMode   AddressV = ESamplerMode::Unknown;
    ESamplerFilter Filter   = ESamplerFilter::Unknown;

    /** The material's own finest level and texels per micro-triangle, or negative values for the settings' */
    int32 MaxSubdivisionLevel    = -1;
    float TexelsPerMicroTriangle = -1.0f;
};

struct RENDERERCORE_API OpacityMicromapBakeInputs
{
    /** @return Returns the settings Renderer.RayTracing.OpacityMicromaps.* ask for */
    NODISCARD static FOpacityMicromapBakeSettings GetSettings();

    /** @brief Combine into Hash everything of a material's mask that a bake of its sub-meshes reads */
    static void HashMask(uint64& Hash, const FOpacityMicromapBakeMaskDesc& Mask);

    /**
     * @return Returns the hash a sub-mesh's bake is cached under: everything the bake reads, or zero when the mesh or the mask texture has no
     * content hash to stand for it
     */
    NODISCARD static uint64 HashInputs(uint64 MeshContentHash, uint32 StartIndex, uint32 IndexCount, const FOpacityMicromapBakeMaskDesc& Mask, const FOpacityMicromapBakeSettings& Settings);

    /** @return Returns the start of the cache keys of a sub-mesh's bakes, which differ only in their inputs hash */
    NODISCARD static FString GetKeyPrefix(const FGuid& MeshGuid, int32 SubMeshIndex);

    /** @return Returns the cache key of a sub-mesh's bake from the inputs HashInputs gave */
    NODISCARD static FString CreateKey(const FGuid& MeshGuid, int32 SubMeshIndex, uint64 InputsHash);

    /** @brief Give a request the material's own level and density, leaving the settings' where the material has none */
    static void ApplyOverrides(const FOpacityMicromapBakeMaskDesc& Mask, TOptional<uint32>& OutMaxSubdivisionLevel, TOptional<float>& OutTexelsPerMicroTriangle);
};
