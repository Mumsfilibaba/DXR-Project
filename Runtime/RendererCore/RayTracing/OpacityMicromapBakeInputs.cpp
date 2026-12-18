#include "Core/Math/Math.h"
#include "Core/Misc/ConsoleManager.h"
#include "Core/Templates/TypeHash.h"
#include "RendererCore/RayTracing/OpacityMicromapBakeInputs.h"

static int32 GRayTracingOpacityMicromapBakeMode = 0;
static FAutoConsoleVariableRef CVarRayTracingOpacityMicromapBakeMode(
    TEXT("Renderer.RayTracing.OpacityMicromaps.BakeMode"),
    TEXT("How the opacity micromap bake tests micro-triangles against the texel cells of their opacity mask: 0 in compute, a thread per "
    "micro-triangle walking its cells, 1 drawn with conservative rasterization, a pixel shader per cell. 1 falls back to 0 on devices "
    "without conservative rasterization or pixel shader UAVs."),
    GRayTracingOpacityMicromapBakeMode);

static int32 GRayTracingOpacityMicromapMaxSubdivisionLevel = 6;
static FAutoConsoleVariableRef CVarRayTracingOpacityMicromapMaxSubdivisionLevel(
    TEXT("Renderer.RayTracing.OpacityMicromaps.MaxSubdivisionLevel"),
    TEXT("The finest subdivision level opacity micromaps are baked at when a masked mesh is first ray traced: a triangle at level n is split "
    "into 4^n micro-triangles, from 0 to 6."),
    GRayTracingOpacityMicromapMaxSubdivisionLevel);

static float GRayTracingOpacityMicromapTexelsPerMicroTriangle = 2.0f;
static FAutoConsoleVariableRef CVarRayTracingOpacityMicromapTexelsPerMicroTriangle(
    TEXT("Renderer.RayTracing.OpacityMicromaps.TexelsPerMicroTriangle"),
    TEXT("Each triangle is baked at the level where one micro-triangle covers about this many texels of its opacity mask, up to the maximum "
    "level. 0 bakes every triangle at the maximum level."),
    GRayTracingOpacityMicromapTexelsPerMicroTriangle);

static int32 GRayTracingOpacityMicromapStates = 4;
static FAutoConsoleVariableRef CVarRayTracingOpacityMicromapStates(
    TEXT("Renderer.RayTracing.OpacityMicromaps.States"),
    TEXT("4 bakes opacity micromaps that leave micro-triangles crossing the mask's edge to the alpha test. 2 bakes micromaps without an "
    "unknown state, which never run the alpha test but only approximate it, as UnknownPromotion decides."),
    GRayTracingOpacityMicromapStates);

static int32 GRayTracingOpacityMicromapUnknownPromotion = 0;
static FAutoConsoleVariableRef CVarRayTracingOpacityMicromapUnknownPromotion(
    TEXT("Renderer.RayTracing.OpacityMicromaps.UnknownPromotion"),
    TEXT("What a micro-triangle crossing the mask's edge becomes in 2-state micromaps: 0 the side its centre is on, 1 opaque, 2 transparent."),
    GRayTracingOpacityMicromapUnknownPromotion);

static int32 GRayTracingOpacityMicromapMaxSizeKB = 512;
static FAutoConsoleVariableRef CVarRayTracingOpacityMicromapMaxSizeKB(
    TEXT("Renderer.RayTracing.OpacityMicromaps.MaxSizeKB"),
    TEXT("The most data in KB a sub-mesh's opacity micromap may hold. Past it, the sub-mesh's finest triangles are baked a level coarser until "
    "it fits. 0 for no limit."),
    GRayTracingOpacityMicromapMaxSizeKB);

FOpacityMicromapBakeSettings OpacityMicromapBakeInputs::GetSettings()
{
    FOpacityMicromapBakeSettings Settings;
    Settings.Format                 = GRayTracingOpacityMicromapStates == 2 ? EOpacityMicromapFormat::OC1_2State : EOpacityMicromapFormat::OC1_4State;
    Settings.Mode                   = GRayTracingOpacityMicromapBakeMode == 1 ? EOpacityMicromapBakeMode::Raster : EOpacityMicromapBakeMode::Compute;
    Settings.UnknownPromotion       = static_cast<EOpacityMicromapUnknownPromotion>(Math::Clamp(GRayTracingOpacityMicromapUnknownPromotion, 0, 2));
    Settings.MaxSubdivisionLevel    = static_cast<uint32>(Math::Clamp(GRayTracingOpacityMicromapMaxSubdivisionLevel, 0, 6));
    Settings.TexelsPerMicroTriangle = Math::Max(GRayTracingOpacityMicromapTexelsPerMicroTriangle, 0.0f);
    Settings.MaxDataSizeInBytes     = static_cast<uint64>(Math::Max(GRayTracingOpacityMicromapMaxSizeKB, 0)) * 1024ull;
    return Settings;
}

void OpacityMicromapBakeInputs::HashMask(uint64& Hash, const FOpacityMicromapBakeMaskDesc& Mask)
{
    HashCombine(Hash, Mask.bAlphaMask);
    if (!Mask.bAlphaMask)
    {
        return;
    }

    HashCombine(Hash, Mask.TextureContentHash);
    HashCombine(Hash, Mask.Slot);
    HashCombine(Hash, Mask.Channel);
    HashCombine(Hash, Mask.bInvert);
    HashCombine(Hash, Mask.OpacityFactor);
    HashCombine(Hash, Mask.AddressU);
    HashCombine(Hash, Mask.AddressV);
    HashCombine(Hash, Mask.Filter);
    HashCombine(Hash, Mask.MaxSubdivisionLevel);
    HashCombine(Hash, Mask.TexelsPerMicroTriangle);
}

uint64 OpacityMicromapBakeInputs::HashInputs(uint64 MeshContentHash, uint32 StartIndex, uint32 IndexCount, const FOpacityMicromapBakeMaskDesc& Mask, const FOpacityMicromapBakeSettings& Settings)
{
    if (MeshContentHash == 0 || Mask.TextureContentHash == 0)
    {
        return 0;
    }

    uint64 Hash = 0;
    HashCombine(Hash, FOpacityMicromapBaker::Version);
    HashCombine(Hash, MeshContentHash);
    HashCombine(Hash, StartIndex);
    HashCombine(Hash, IndexCount);
    HashMask(Hash, Mask);
    HashCombine(Hash, Settings.Format);
    HashCombine(Hash, Settings.UnknownPromotion);
    HashCombine(Hash, Settings.MaxSubdivisionLevel);
    HashCombine(Hash, Settings.TexelsPerMicroTriangle);
    HashCombine(Hash, Settings.MaxDataSizeInBytes);
    return Hash != 0 ? Hash : 1;
}

FString OpacityMicromapBakeInputs::GetKeyPrefix(const FGuid& MeshGuid, int32 SubMeshIndex)
{
    return MeshGuid.ToString() + FString::Printf(TEXT("-OMMBake%d-"), SubMeshIndex);
}

FString OpacityMicromapBakeInputs::CreateKey(const FGuid& MeshGuid, int32 SubMeshIndex, uint64 InputsHash)
{
    return GetKeyPrefix(MeshGuid, SubMeshIndex) + FString::Printf(TEXT("%016llx"), static_cast<unsigned long long>(InputsHash));
}

void OpacityMicromapBakeInputs::ApplyOverrides(const FOpacityMicromapBakeMaskDesc& Mask, TOptional<uint32>& OutMaxSubdivisionLevel, TOptional<float>& OutTexelsPerMicroTriangle)
{
    if (Mask.MaxSubdivisionLevel >= 0)
    {
        OutMaxSubdivisionLevel = static_cast<uint32>(Mask.MaxSubdivisionLevel);
    }

    if (Mask.TexelsPerMicroTriangle >= 0.0f)
    {
        OutTexelsPerMicroTriangle = Mask.TexelsPerMicroTriangle;
    }
}
