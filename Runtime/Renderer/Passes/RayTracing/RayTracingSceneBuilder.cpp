#include "Core/Misc/FrameProfiler.h"
#include "Core/Misc/ConsoleManager.h"
#include "RHI/RHI.h"
#include "Engine/Resources/Material.h"
#include "Engine/Resources/Model.h"
#include "Renderer/Shaders/MaterialBindless.h"
#include "Renderer/Shaders/RayTracingBindless.h"
#include "Renderer/Shaders/RayTracingShaders.h"
#include "Renderer/RendererStats.h"
#include "Renderer/Passes/RayTracing/RayTracingSceneBuilder.h"
#include "Renderer/Scene/Scene.h"
#include "Renderer/Scene/SceneStaticMesh.h"

static bool GRayTracingCompaction = false;
static FAutoConsoleVariableRef CVarRayTracingCompaction(
    TEXT("Renderer.RayTracing.Compaction"),
    TEXT("When true, each BLAS is compacted once after build (multi-frame read-back + in-place swap). Requires AllowCompaction on the BLAS. "
    "UNVALIDATED on hardware."),
    GRayTracingCompaction);

static bool GRayTracingASCache = false;
static FAutoConsoleVariableRef CVarRayTracingASCache(
    TEXT("Renderer.RayTracing.ASCache"),
    TEXT("When true, the BLAS of a mesh asset is loaded from the acceleration structure cache under the engine's or the project's Cache folder "
    "instead of built, and written there once built and compacted."),
    GRayTracingASCache);

static bool GRayTracingOpacityMicromaps = true;
static FAutoConsoleVariableRef CVarRayTracingOpacityMicromaps(
    TEXT("Renderer.RayTracing.OpacityMicromaps"),
    TEXT("When true, masked meshes trace with opacity micromaps where the device supports them and every RayQuery pass in use can opt in to "
    "them. When false, they fall back to the any-hit alpha test."),
    GRayTracingOpacityMicromaps);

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

static constexpr const CHAR_T* PlaceholderOpacityMicromapName = TEXT("PlaceholderOpacityMicromap");

static FMaterial* GetSubMeshMaterial(const FSceneStaticMesh& StaticMesh, int32 SubMeshIndex)
{
    TSharedPtr<FMaterial> Material = StaticMesh.GetMaterial(SubMeshIndex);
    return Material ? Material.Get() : StaticMesh.GetMaterial().Get();
}

// The opacity the material's alpha test samples, which the micromap bake classifies against
static FOpacityMicromapBakeMask GetOpacityMicromapBakeMask(const FMaterial& Material)
{
    const FMaterialTextureRoute& Route = Material.GetRoute(EMaterialScalar::Opacity);

    FOpacityMicromapBakeMask Mask;
    if (Route.IsRouted())
    {
        Mask.Texture = Material.GetTexture(Route.Slot);
    }

    Mask.Channel       = static_cast<uint32>(Route.Channel);
    Mask.bInvert       = Route.bInvert;
    Mask.OpacityFactor = Material.GetMaterialInfo().Opacity;

    if (const FRHISamplerState* Sampler = Material.GetMaterialSampler())
    {
        Mask.AddressU = Sampler->GetDesc().AddressU;
        Mask.AddressV = Sampler->GetDesc().AddressV;
        Mask.Filter   = Sampler->GetDesc().Filter;
    }

    return Mask;
}

FRayTracingSceneBuilder::FRayTracingSceneBuilder(FSceneRenderer* InRenderer)
    : FRenderPass(InRenderer)
    , GeometryTableCapacity(0)
    , PlaceholderOpacityMicromapIndexCapacity(0)
    , OpacityMicromapBaker()
    , bOpacityMicromapBakerReady(false)
    , BakedThisFrame()
    , BakedInScene()
{
}

FRayTracingSceneBuilder::~FRayTracingSceneBuilder()
{
    Release();
}

bool FRayTracingSceneBuilder::Initialize()
{
    StructureCache.Initialize();

    if (RHI::bSupportsOpacityMicromap && !CreatePlaceholderOpacityMicromap())
    {
        LOG_WARNING("[FRayTracingSceneBuilder]: Failed to create the placeholder opacity micromap, so masked meshes use the any-hit alpha test alone");
    }

    bOpacityMicromapBakerReady = RHI::bSupportsOpacityMicromap && OpacityMicromapBaker.Initialize();
    if (RHI::bSupportsOpacityMicromap && !bOpacityMicromapBakerReady)
    {
        LOG_WARNING("[FRayTracingSceneBuilder]: Failed to create the opacity micromap baker, so masked meshes use the placeholder micromap");
    }

    return true;
}

void FRayTracingSceneBuilder::Release()
{
    CompactionHelper.ReleaseAll();
    SerializationHelper.ReleaseAll();
    HandledStructures.Clear();
    AwaitingCompaction.Clear();
    StructureCache.Release();

    GeometryTableCapacity = 0;

    PlaceholderOpacityMicromap.Reset();
    PlaceholderOpacityMicromapCacheWrite = FPendingCacheWrite();
    PlaceholderOpacityMicromapDescriptors.Reset();
    PlaceholderOpacityMicromapData.Reset();
    PlaceholderOpacityMicromapIndices.Reset();
    PlaceholderOpacityMicromapIndexCapacity = 0;

    OpacityMicromapBaker.Release();
    bOpacityMicromapBakerReady = false;
}

bool FRayTracingSceneBuilder::CreatePlaceholderOpacityMicromap()
{
    PlaceholderOpacityMicromap = GRayTracingASCache ? StructureCache.TryLoadSharedOpacityMicromap(PlaceholderOpacityMicromapName) : nullptr;
    if (PlaceholderOpacityMicromap)
    {
        return true;
    }

    const FRHIOpacityMicromapTriangleDesc Triangle(0, 0, EOpacityMicromapFormat::OC1_4State);
    const uint32                          UnknownOpaqueState = 3;

    const EBufferFlags InputFlags = 
        EBufferFlags::Default | 
        EBufferFlags::RayTracingBuildInput;

    PlaceholderOpacityMicromapDescriptors = RHI::CreateBuffer(FRHIBufferDesc::CreateStructuredBuffer(sizeof(Triangle), 1, InputFlags), ERHIResourceState::Common, &Triangle);
    PlaceholderOpacityMicromapData        = RHI::CreateBuffer(FRHIBufferDesc(InputFlags, sizeof(uint32), sizeof(uint32)), ERHIResourceState::Common, &UnknownOpaqueState);

    if (!PlaceholderOpacityMicromapDescriptors || !PlaceholderOpacityMicromapData)
    {
        return false;
    }

    FRHIOpacityMicromapBuildDesc BuildDesc;
    BuildDesc.OMMDescriptorBuffer            = PlaceholderOpacityMicromapDescriptors.Get();
    BuildDesc.OpacityMicroTriangleDataBuffer = PlaceholderOpacityMicromapData.Get();
    BuildDesc.NumOpacityMicromaps            = 1;

    PlaceholderOpacityMicromap = RHI::CreateOpacityMicromap(FRHIOpacityMicromapDesc(EOpacityMicromapFormat::OC1_4State, 0, BuildDesc, EAccelerationStructureBuildFlags::PreferFastTrace));
    if (!PlaceholderOpacityMicromap)
    {
        return false;
    }

    FPendingCacheWrite& CacheWrite = PlaceholderOpacityMicromapCacheWrite;
    CacheWrite.Structure = PlaceholderOpacityMicromap.Get();
    CacheWrite.Cache     = StructureCache.RegisterSharedOpacityMicromap(PlaceholderOpacityMicromapName, PlaceholderOpacityMicromap.Get(), CacheWrite.Key, CacheWrite.CreateAttachment);
    return true;
}

FRHIBuffer* FRayTracingSceneBuilder::GetPlaceholderOpacityMicromapIndices(uint32 NumTriangles)
{
    if (NumTriangles > PlaceholderOpacityMicromapIndexCapacity)
    {
        const uint32 Capacity = Math::Max<uint32>(Math::NextPowerOfTwo(NumTriangles), 4096);

        const TArray<uint32> Indices(static_cast<int32>(Capacity), 0u);

        const FRHIBufferDesc IndicesDesc(EBufferFlags::Default | EBufferFlags::RayTracingBuildInput, sizeof(uint32), uint64(Capacity) * sizeof(uint32));
        PlaceholderOpacityMicromapIndices = RHI::CreateBuffer(IndicesDesc, ERHIResourceState::Common, Indices.Data());
        if (!PlaceholderOpacityMicromapIndices)
        {
            PlaceholderOpacityMicromapIndexCapacity = 0;
            return nullptr;
        }

        PlaceholderOpacityMicromapIndices->SetDebugName(TEXT("RayTracing Placeholder Micromap Indices"));
        PlaceholderOpacityMicromapIndexCapacity = Capacity;
    }

    return PlaceholderOpacityMicromapIndices.Get();
}

void FRayTracingSceneBuilder::LinkOpacityMicromaps(FMesh& Mesh, const FSceneStaticMesh& StaticMesh)
{
    if (!RHI::bSupportsOpacityMicromap)
    {
        return;
    }

    TArray<FOpacityMicromapBakeRequest> Requests;
    TArray<int32>                       RequestSubMeshes;
    for (int32 SubMeshIndex = 0; SubMeshIndex < Mesh.GetNumSubMeshes(); ++SubMeshIndex)
    {
        FMaterial* Material = GetSubMeshMaterial(StaticMesh, SubMeshIndex);
        if (Material->HasAlphaMask())
        {
            const FSubMesh& SubMesh = Mesh.GetSubMesh(SubMeshIndex);

            FOpacityMicromapBakeRequest& Request = Requests.Emplace();
            Request.FirstIndex   = SubMesh.StartIndex;
            Request.NumTriangles = SubMesh.IndexCount / 3;
            Request.Mask         = GetOpacityMicromapBakeMask(*Material);
            RequestSubMeshes.Add(SubMeshIndex);
        }
    }

    if (Requests.IsEmpty())
    {
        return;
    }

    FOpacityMicromapBakeSettings Settings;
    Settings.Format                 = GRayTracingOpacityMicromapStates == 2 ? EOpacityMicromapFormat::OC1_2State : EOpacityMicromapFormat::OC1_4State;
    Settings.Mode                   = GRayTracingOpacityMicromapBakeMode == 1 ? EOpacityMicromapBakeMode::Raster : EOpacityMicromapBakeMode::Compute;
    Settings.UnknownPromotion       = static_cast<EOpacityMicromapUnknownPromotion>(Math::Clamp(GRayTracingOpacityMicromapUnknownPromotion, 0, 2));
    Settings.MaxSubdivisionLevel    = static_cast<uint32>(Math::Clamp(GRayTracingOpacityMicromapMaxSubdivisionLevel, 0, 6));
    Settings.TexelsPerMicroTriangle = Math::Max(GRayTracingOpacityMicromapTexelsPerMicroTriangle, 0.0f);
    Settings.MaxDataSizeInBytes     = static_cast<uint64>(Math::Max(GRayTracingOpacityMicromapMaxSizeKB, 0)) * 1024ull;

    FOpacityMicromapBakeGeometry Geometry;
    Geometry.VertexAttributes = Mesh.GetAttributeBuffer();
    Geometry.NumVertices      = static_cast<uint32>(Mesh.GetVertexCount());
    Geometry.Indices          = Mesh.GetIndexBuffer();
    Geometry.NumIndices       = static_cast<uint32>(Mesh.GetIndexCount());

    TArray<FOpacityMicromapBakeResult> Results;

    const bool bBaked = bOpacityMicromapBakerReady && Mesh.IsRayTracingReady() && OpacityMicromapBaker.Bake(Geometry, Requests, Settings, Results);
    for (int32 RequestIndex = 0; RequestIndex < Requests.Size(); ++RequestIndex)
    {
        const int32 SubMeshIndex = RequestSubMeshes[RequestIndex];

        FRHIOpacityMicromapRef      OpacityMicromap;
        FRHIBufferRef               Indices;
        EOpacityMicromapIndexFormat IndexFormat = EOpacityMicromapIndexFormat::uint32;

        if (bBaked && Results[RequestIndex].bBaked && FOpacityMicromapBaker::CreateOpacityMicromap(Results[RequestIndex], OpacityMicromap, Indices, IndexFormat))
        {
            Mesh.SetRayTracingOpacityMicromap(SubMeshIndex, OpacityMicromap.Get(), Indices.Get(), IndexFormat);

            for (FBakedOpacityMicromaps* Baked : { &BakedThisFrame, &BakedInScene })
            {
                ++Baked->NumSubMeshes;
                Baked->NumEntries               += static_cast<uint32>(Results[RequestIndex].Entries.Size());
                Baked->DataSizeInBytes          += static_cast<uint64>(Results[RequestIndex].Data.Size());
                Baked->NumMicroTriangles        += Results[RequestIndex].NumMicroTriangles;
                Baked->NumUnknownMicroTriangles += Results[RequestIndex].NumUnknownMicroTriangles;
            }
        }
        else if (FRHIBuffer* PlaceholderIndices = PlaceholderOpacityMicromap ? GetPlaceholderOpacityMicromapIndices(Mesh.GetSubMesh(SubMeshIndex).IndexCount / 3) : nullptr)
        {
            Mesh.SetRayTracingOpacityMicromap(SubMeshIndex, PlaceholderOpacityMicromap.Get(), PlaceholderIndices, EOpacityMicromapIndexFormat::uint32);
        }
    }
}

void FRayTracingSceneBuilder::ReleaseRayTracingResources(FScene* Scene)
{
    if (Scene)
    {
        for (const FSceneStaticMesh* StaticMesh : Scene->GetStaticMeshes())
        {
            if (StaticMesh && StaticMesh->Mesh)
            {
                StaticMesh->Mesh->ReleaseRayTracingResources();
            }
        }
    }

    HandledStructures.Clear();
    BakedInScene = FBakedOpacityMicromaps();
}

void FRayTracingSceneBuilder::BuildSceneAccelerationData(FRHICommandList& CommandList, FFrameResources& Resources, FScene* Scene, bool bNeedBindlessData, bool bRayQueryInUse)
{
    TRACE_SCOPE(TEXT("Gather Instances"));

    Resources.RayTracingGeometryInstances.Clear();
    Resources.RayTracingHitGroupBindings.Clear();
    Resources.RayTracingHitGroupShaderIndices.Clear();
    Resources.RayTracingMeshToHitGroupIndex.Clear();
    Resources.RayTracingGeometryTableData.Clear();

    const bool bOpacityMicromapsActive = GRayTracingOpacityMicromaps && RHI::bSupportsOpacityMicromap && (!bRayQueryInUse || RHI::bSupportsRayQueryOpacityMicromaps);

    uint32 OpacityMicromapInstances = 0;
    uint32 LazyBLASBuildsThisFrame  = 0;
    uint32 CacheLoadsThisFrame      = 0;
    uint32 CacheMissesThisFrame     = 0;
    uint32 SkippedNullGeometry      = 0;

    if (PlaceholderOpacityMicromapCacheWrite.Cache && GRayTracingASCache)
    {
        const FPendingCacheWrite& CacheWrite = PlaceholderOpacityMicromapCacheWrite;
        SerializationHelper.RequestSerialize(CommandList, CacheWrite.Structure, *CacheWrite.Cache, CacheWrite.Key, CacheWrite.CreateAttachment);
        PlaceholderOpacityMicromapCacheWrite = FPendingCacheWrite();
    }

    TSet<FRHIRayTracingAccelerationStructure*> StructuresInScene;
    for (const FSceneStaticMesh* StaticMesh : Scene->GetStaticMeshes())
    {
        FMesh& Mesh = *StaticMesh->Mesh;

        const bool bHadGeometry = Mesh.GetRayTracingGeometry() != nullptr;
        if (!bHadGeometry)
        {
            LinkOpacityMicromaps(Mesh, *StaticMesh);
        }

        const bool bLoadedFromCache = !bHadGeometry && GRayTracingASCache && StructureCache.TryLoad(Mesh);
        Mesh.EnsureRayTracingResources();

        FRHIGeometryAccelerationStructure* Geometry = Mesh.GetRayTracingGeometry();
        if (!Geometry)
        {
            ++SkippedNullGeometry;
            continue;
        }

        if (bLoadedFromCache)
        {
            ++CacheLoadsThisFrame;
        }
        else if (!bHadGeometry)
        {
            ++LazyBLASBuildsThisFrame;
            if (GRayTracingASCache && Mesh.IsAsset())
            {
                ++CacheMissesThisFrame;
            }
        }

        StructuresInScene.Add(Geometry);

        if ((GRayTracingCompaction || GRayTracingASCache) && !HandledStructures.Contains(Geometry))
        {
            HandledStructures.Add(Geometry);
            if (!bLoadedFromCache)
            {
                RequestCompactionAndCacheWrite(CommandList, Mesh, Geometry);
            }
        }

        FRHIShaderResourceView* AttributeBufferSRV = StaticMesh->Mesh->GetAttributeBufferSRV();
        FRHIShaderResourceView* IndexBufferSRV     = StaticMesh->Mesh->GetIndexBufferSRV();

        const FMatrix3x4 InstanceTransform = StaticMesh->PerObjectBuffer.Transform;

        FRayTracingHitGroupKey HitGroupKey;
        HitGroupKey.Mesh = &Mesh;

        bool bAnyAlphaTested          = false;
        bool bAnyDoubleSided          = false;
        bool bLinksEveryMaskedSubMesh = true;

        for (int32 SubMeshIndex = 0; SubMeshIndex < Mesh.GetNumSubMeshes(); ++SubMeshIndex)
        {
            FMaterial* Material = GetSubMeshMaterial(*StaticMesh, SubMeshIndex);
            HitGroupKey.Materials.Add(Material);

            bAnyAlphaTested          |= Material->HasAlphaMask();
            bAnyDoubleSided          |= Material->IsDoubleSided();
            bLinksEveryMaskedSubMesh &= !Material->HasAlphaMask() || Mesh.HasRayTracingOpacityMicromap(SubMeshIndex);
        }

        const bool bMeshLinksMicromaps  = Mesh.HasRayTracingOpacityMicromaps();
        const bool bUseOpacityMicromaps = bOpacityMicromapsActive && bMeshLinksMicromaps && bLinksEveryMaskedSubMesh;

        uint32 HitGroupIndex = 0;
        if (uint32* ExistingIndex = Resources.RayTracingMeshToHitGroupIndex.Find(HitGroupKey))
        {
            HitGroupIndex = *ExistingIndex;
        }
        else
        {
            HitGroupIndex = Resources.RayTracingHitGroupBindings.Size();
            Resources.RayTracingMeshToHitGroupIndex[HitGroupKey] = HitGroupIndex;

            for (FMaterial* Material : HitGroupKey.Materials)
            {
                Resources.RayTracingHitGroupShaderIndices.Add(Material->HasAlphaMask() ? RAY_TRACING_HIT_GROUP_ALPHA_TESTED : RAY_TRACING_HIT_GROUP_OPAQUE);

                TArray<FRHIHitGroupLocalShaderBinding>& Record = Resources.RayTracingHitGroupBindings.Emplace();
                if (!bNeedBindlessData)
                {
                    if (AttributeBufferSRV)
                    {
                        Record.Add(FRHIHitGroupLocalShaderBinding::CreateShaderResourceView(AttributeBufferSRV, 0));
                    }

                    if (IndexBufferSRV)
                    {
                        Record.Add(FRHIHitGroupLocalShaderBinding::CreateShaderResourceView(IndexBufferSRV, 1));
                    }

                    for (uint32 Slot = 0; Slot < EMaterialTextureSlot::Count; ++Slot)
                    {
                        FRHITexture* SlotTexture = ResolveMaterialSlotTexture(*Material, EMaterialTextureSlot::Type(Slot));
                        Record.Add(FRHIHitGroupLocalShaderBinding::CreateShaderResourceView(SafeGetDefaultSRV(SlotTexture), RAY_TRACING_MATERIAL_SLOT_REGISTER + Slot));
                    }

                    Record.Add(FRHIHitGroupLocalShaderBinding::CreateSamplerState(Material->GetMaterialSampler(), 0));
                }
            }
        }

        const uint32 FirstGeometryRow = Resources.RayTracingGeometryTableData.Size();
        for (int32 SubMeshIndex = 0; SubMeshIndex < Mesh.GetNumSubMeshes(); ++SubMeshIndex)
        {
            const FMaterial* Material = HitGroupKey.Materials[SubMeshIndex];

            FRayTracingGeometryIndicesHLSL& GeometryTableRow = Resources.RayTracingGeometryTableData.Emplace();
            if (AttributeBufferSRV)
            {
                GeometryTableRow.AttributesHandle = AttributeBufferSRV->GetBindlessHandle();
            }

            if (IndexBufferSRV)
            {
                GeometryTableRow.IndicesHandle = IndexBufferSRV->GetBindlessHandle();
            }

            GeometryTableRow.MaterialIndex   = Material->GetBufferIndex();
            GeometryTableRow.DeterminantSign = StaticMesh->PerObjectBuffer.DeterminantSign;
            GeometryTableRow.FirstTriangle   = Mesh.GetSubMesh(SubMeshIndex).StartIndex / 3;
            GeometryTableRow.Flags           = Material->HasAlphaMask() ? RT_GEOMETRY_FLAG_ALPHA_TESTED : 0;
        }

        FRHIGeometryAccelerationStructureInstance Instance;
        Instance.Geometry      = Geometry;
        Instance.Flags         = bAnyDoubleSided ? ERayTracingInstanceFlags::CullDisable : ERayTracingInstanceFlags::None;

        if (bAnyAlphaTested && !bUseOpacityMicromaps)
        {
            Instance.Flags |= ERayTracingInstanceFlags::ForceNonOpaque;
        }

        if (bMeshLinksMicromaps && !bUseOpacityMicromaps)
        {
            Instance.Flags |= ERayTracingInstanceFlags::DisableOpacityMicromaps;
        }

        if (bUseOpacityMicromaps)
        {
            ++OpacityMicromapInstances;
        }

        Instance.HitGroupIndex = HitGroupIndex;
        Instance.InstanceIndex = FirstGeometryRow;
        Instance.Transform     = InstanceTransform;
        Resources.RayTracingGeometryInstances.Emplace(Instance);
    }

    STAT_SET(STAT_RT_Active,                  1);
    STAT_SET(STAT_RT_InstanceCount,           Resources.RayTracingGeometryInstances.Size());
    STAT_SET(STAT_RT_HitGroupCount,           Resources.RayTracingHitGroupBindings.Size());
    STAT_SET(STAT_RT_GeometryTableRows,       Resources.RayTracingGeometryTableData.Size());
    STAT_SET(STAT_RT_LazyBLASBuildsThisFrame, LazyBLASBuildsThisFrame);
    STAT_SET(STAT_RT_BLASCacheLoadsThisFrame, CacheLoadsThisFrame);
    STAT_SET(STAT_RT_SkippedNullGeometry,     SkippedNullGeometry);
    STAT_SET(STAT_RT_OpacityMicromapInstances, OpacityMicromapInstances);

    if (!Resources.RayTracingScene)
    {
        FRHISceneAccelerationStructureDesc SceneDesc(MakeArrayView(Resources.RayTracingGeometryInstances), EAccelerationStructureBuildFlags::None);
        Resources.RayTracingScene = RHI::CreateSceneAccelerationStructure(SceneDesc);

        if (Resources.RayTracingScene)
        {
            Resources.RayTracingScene->SetDebugName(TEXT("RayTracing Scene (TLAS)"));
        }
    }
    else
    {
        FRHISceneAccelerationStructureBuildDesc BuildSceneDesc;
        BuildSceneDesc.Instances    = Resources.RayTracingGeometryInstances.Data();
        BuildSceneDesc.NumInstances = Resources.RayTracingGeometryInstances.Size();
        BuildSceneDesc.bUpdate      = false;

        CommandList.BuildSceneAccelerationStructure(Resources.RayTracingScene.Get(), BuildSceneDesc);
        CommandList.UnorderedAccessBarrier(Resources.RayTracingScene.Get());
    }

    {
        TSet<FRHIRayTracingAccelerationStructure*> StillInScene;
        for (FRHIRayTracingAccelerationStructure* Structure : HandledStructures)
        {
            if (StructuresInScene.Contains(Structure))
            {
                StillInScene.Add(Structure);
            }
        }

        HandledStructures = ::Move(StillInScene);
    }

    TickCompactionAndCacheWrites(CommandList);

    STAT_SET(STAT_RT_OpacityMicromapEntries, BakedInScene.NumEntries);
    STAT_SET(STAT_RT_OpacityMicromapData,    BakedInScene.DataSizeInBytes);
    STAT_SET(STAT_RT_OpacityMicroTriangles,  BakedInScene.NumMicroTriangles);
    STAT_SET(STAT_RT_UnknownMicroTriangles,  BakedInScene.NumUnknownMicroTriangles);

    if (BakedThisFrame.NumSubMeshes > 0)
    {
        LOG_INFO("[FRayTracingSceneBuilder]: Baked opacity micromaps for %u sub-meshes with %u entries (%.2f MB), %.2f%% of their %llu micro-triangles unknown",
            BakedThisFrame.NumSubMeshes, BakedThisFrame.NumEntries, double(BakedThisFrame.DataSizeInBytes) / (1024.0 * 1024.0),
            100.0 * double(BakedThisFrame.NumUnknownMicroTriangles) / double(Math::Max<uint64>(BakedThisFrame.NumMicroTriangles, 1)),
            static_cast<unsigned long long>(BakedThisFrame.NumMicroTriangles));

        BakedThisFrame = FBakedOpacityMicromaps();
    }

    if (CacheLoadsThisFrame > 0 || CacheMissesThisFrame > 0)
    {
        LOG_INFO("[FRayTracingSceneBuilder]: Loaded %u mesh asset structures from the cache and built %u", CacheLoadsThisFrame, CacheMissesThisFrame);
    }

    if (!Resources.RayTracingGeometryTableData.IsEmpty())
    {
        const uint32 RequiredCount = uint32(Resources.RayTracingGeometryTableData.Size());
        if (!Resources.RayTracingGeometryTableBuffer || RequiredCount > GeometryTableCapacity)
        {
            GeometryTableCapacity = RequiredCount;

            const FRHIBufferDesc TableDesc = FRHIBufferDesc::CreateStructuredBuffer(sizeof(FRayTracingGeometryIndicesHLSL), GeometryTableCapacity, EBufferFlags::Dynamic);
            Resources.RayTracingGeometryTableBuffer = RHI::CreateBuffer(TableDesc, ERHIResourceState::GenericRead, nullptr);
            Resources.RayTracingGeometryTableSRV    = nullptr;

            if (Resources.RayTracingGeometryTableBuffer)
            {
                Resources.RayTracingGeometryTableBuffer->SetDebugName(TEXT("RayTracing Geometry Table"));

                FRHIShaderResourceViewDesc SRVDesc = FRHIShaderResourceViewDesc::CreateBuffer(0, GeometryTableCapacity);
                Resources.RayTracingGeometryTableSRV = RHI::CreateShaderResourceView(Resources.RayTracingGeometryTableBuffer.Get(), SRVDesc);
            }
        }

        if (Resources.RayTracingGeometryTableBuffer)
        {
            CommandList.UpdateBuffer(Resources.RayTracingGeometryTableBuffer.Get(), FBufferRegion(0, sizeof(FRayTracingGeometryIndicesHLSL) * RequiredCount), Resources.RayTracingGeometryTableData.Data());
        }
    }
}

void FRayTracingSceneBuilder::RequestCompactionAndCacheWrite(FRHICommandList& CommandList, const FMesh& Mesh, FRHIGeometryAccelerationStructure* Geometry)
{
    FString                      Key;
    FAccelerationStructureCache* Cache = GRayTracingASCache ? StructureCache.FindCache(Mesh, Key) : nullptr;

    if (GRayTracingCompaction && CompactionHelper.RequestCompaction(CommandList, Geometry))
    {
        if (Cache)
        {
            FPendingCacheWrite& Pending = AwaitingCompaction.Emplace();
            Pending.Structure        = Geometry;
            Pending.Cache            = Cache;
            Pending.Key              = ::Move(Key);
            Pending.CreateAttachment = StructureCache.CreateAttachment(Mesh, Geometry);
        }
    }
    else if (Cache)
    {
        SerializationHelper.RequestSerialize(CommandList, Geometry, *Cache, Key, StructureCache.CreateAttachment(Mesh, Geometry));
    }
}

void FRayTracingSceneBuilder::TickCompactionAndCacheWrites(FRHICommandList& CommandList)
{
    if (CompactionHelper.HasPendingWork())
    {
        TArray<FRHIRayTracingAccelerationStructureRef> Compacted;
        CompactionHelper.Tick(CommandList, Compacted);

        for (const FRHIRayTracingAccelerationStructureRef& Structure : Compacted)
        {
            for (int32 Index = 0; Index < AwaitingCompaction.Size(); ++Index)
            {
                FPendingCacheWrite& Pending = AwaitingCompaction[Index];
                if (Pending.Structure == Structure.Get())
                {
                    SerializationHelper.RequestSerialize(CommandList, Structure.Get(), *Pending.Cache, Pending.Key, Pending.CreateAttachment);
                    AwaitingCompaction.RemoveAt(Index);
                    break;
                }
            }
        }
    }

    if (SerializationHelper.HasPendingWork())
    {
        SerializationHelper.Tick(CommandList);
    }
}
