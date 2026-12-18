#pragma once
#include "Core/Containers/Set.h"
#include "RHI/RHICommandList.h"
#include "RendererCore/RayTracing/AccelerationStructureCompactionHelper.h"
#include "RendererCore/RayTracing/AccelerationStructureSerializationHelper.h"
#include "RendererCore/RayTracing/OpacityMicromapBaker.h"
#include "Renderer/Passes/RenderPass.h"
#include "Renderer/Passes/RayTracing/RayTracingStructureCache.h"
#include "Renderer/Graph/FrameResources.h"

class FMesh;
class FScene;
struct FSceneStaticMesh;

class FRayTracingSceneBuilder : public FRenderPass
{
public:
    FRayTracingSceneBuilder(FSceneRenderer* InRenderer);
    ~FRayTracingSceneBuilder();

    bool Initialize();
    void Release();

    void BuildSceneAccelerationData(FRHICommandList& CommandList, FFrameResources& Resources, FScene* Scene, bool bNeedBindlessData, bool bRayQueryInUse);
    void ReleaseRayTracingResources(FScene* Scene);

private:
    struct FBakedOpacityMicromaps
    {
        uint32 NumSubMeshes             = 0;
        uint32 NumEntries               = 0;
        uint64 DataSizeInBytes          = 0;
        uint64 NumMicroTriangles        = 0;
        uint64 NumUnknownMicroTriangles = 0;
    };

    /** The mask state of the materials a mesh's micromaps were linked for, and its share of the scene's counts */
    struct FMeshOpacityMicromaps
    {
        uint64                 MaterialsHash = 0;
        FBakedOpacityMicromaps Totals;
    };

    struct FPendingCacheWrite
    {
        FRHIRayTracingAccelerationStructure*                         Structure = nullptr;
        FAccelerationStructureCache*                                 Cache     = nullptr;
        FString                                                      Key;
        FAccelerationStructureSerializationHelper::FCreateAttachment CreateAttachment;
    };

    void RequestCompactionAndCacheWrite(FRHICommandList& CommandList, const FMesh& Mesh, FRHIGeometryAccelerationStructure* Geometry);
    void TickCompactionAndCacheWrites(FRHICommandList& CommandList);

    bool        CreatePlaceholderOpacityMicromap();
    FRHIBuffer* GetPlaceholderOpacityMicromapIndices(uint32 NumTriangles);
    void        LinkOpacityMicromaps(FRHICommandList& CommandList, FMesh& Mesh, const FSceneStaticMesh& StaticMesh);
    bool        LinkCachedOpacityMicromap(FRHICommandList& CommandList, FMesh& Mesh, int32 SubMeshIndex, uint64 InputsHash, FMeshOpacityMicromaps& State);
    bool        LinkBakedOpacityMicromap(FRHICommandList& CommandList, FMesh& Mesh, int32 SubMeshIndex, uint64 InputsHash, const FOpacityMicromapBakeResult& Result, FMeshOpacityMicromaps& State, FBakedOpacityMicromaps& Counts);
    void        LinkOpacityMicromap(FMesh& Mesh, int32 SubMeshIndex, const FLinkedOpacityMicromap& Linked, FMeshOpacityMicromaps& State, FBakedOpacityMicromaps& Counts);
    void        RelinkChangedOpacityMicromaps();

    uint32                                     GeometryTableCapacity;
    FRayTracingStructureCache                  StructureCache;
    FAccelerationStructureCompactionHelper     CompactionHelper;
    FAccelerationStructureSerializationHelper  SerializationHelper;
    TSet<FRHIRayTracingAccelerationStructure*> HandledStructures;
    TArray<FPendingCacheWrite>                 AwaitingCompaction;
    FRHIOpacityMicromapRef                     PlaceholderOpacityMicromap;
    FPendingCacheWrite                         PlaceholderOpacityMicromapCacheWrite;
    FRHIBufferRef                              PlaceholderOpacityMicromapDescriptors;
    FRHIBufferRef                              PlaceholderOpacityMicromapData;
    FRHIBufferRef                              PlaceholderOpacityMicromapIndices;
    uint32                                     PlaceholderOpacityMicromapIndexCapacity;
    FOpacityMicromapBaker                      OpacityMicromapBaker;
    bool                                       bOpacityMicromapBakerReady;
    FBakedOpacityMicromaps                     BakedThisFrame;
    FBakedOpacityMicromaps                     LoadedThisFrame;
    FBakedOpacityMicromaps                     BakedInScene;
    TMap<FMesh*, FMeshOpacityMicromaps>        MeshOpacityMicromaps;
    TArray<TSharedPtr<FMesh>>                  MeshesToRelink;
};
