#pragma once
#include "Core/Containers/Map.h"
#include "Core/Containers/UniquePtr.h"
#include "Core/Misc/Guid.h"
#include "Core/Templates/Utility/NonCopyable.h"
#include "RendererCore/RayTracing/AccelerationStructureCache.h"
#include "RendererCore/RayTracing/AccelerationStructureCacheBackend.h"
#include "RendererCore/RayTracing/AccelerationStructureSerializationHelper.h"
#include "RendererCore/RayTracing/OpacityMicromapBaker.h"

class FMesh;

/** A sub-mesh's micromap and per-triangle indices as it links them, with the bake's counts */
struct FLinkedOpacityMicromap
{
    /** Null when every triangle uses a special index */
    FRHIOpacityMicromapRef      Micromap;
    FRHIBufferRef               Indices;
    EOpacityMicromapIndexFormat IndexFormat              = EOpacityMicromapIndexFormat::uint32;

    /** The buffers the micromap was built from, which shaders read to look states up */
    FRHIBufferRef               Entries;
    FRHIBufferRef               Data;

    uint32                      NumEntries               = 0;
    uint64                      DataSizeInBytes          = 0;
    uint64                      NumMicroTriangles        = 0;
    uint64                      NumUnknownMicroTriangles = 0;
};

class FRayTracingStructureCache : public FNonCopyable
{
public:
    FRayTracingStructureCache();
    ~FRayTracingStructureCache();

    /** @brief Open the engine's and the project's caches, under their Cache folders */
    void Initialize();
    void Release();

    /**
     * @return Returns the key of the mesh's structure: its asset's GUID, the RHI and the adapter, whose structures the others can't load, and a hash of
     * its data, build settings, driver and the micromaps it links. Returns an empty string for a mesh that isn't an asset or links a micromap that isn't
     * registered.
     */
    NODISCARD FString CreateKey(const FMesh& Mesh) const;

    /**
     * @brief Give the mesh its geometry, deserialized from the structure cached for it and linked to the micromaps the mesh links now
     * @return Returns false when nothing usable is cached, after removing what was cached for the mesh's earlier data
     */
    bool TryLoad(FMesh& Mesh);

    /** @return Returns the cache the mesh's structure belongs in and its key there, or nullptr for a mesh that isn't an asset */
    FAccelerationStructureCache* FindCache(const FMesh& Mesh, FString& OutKey);

    /** @return Returns what the mesh's structure Geometry is stored with so a load can link it again, or an empty function when it links no micromaps */
    NODISCARD FAccelerationStructureSerializationHelper::FCreateAttachment CreateAttachment(const FMesh& Mesh, FRHIGeometryAccelerationStructure* Geometry) const;

    /**
     * @brief Deserialize the micromap shared between meshes that was cached under Name for this adapter and driver, and register it
     * @return Returns nullptr when nothing usable is cached, after removing what was cached under Name before
     */
    FRHIOpacityMicromapRef TryLoadSharedOpacityMicromap(const CHAR_T* Name);

    /**
     * @brief Register a micromap shared between meshes that was built this run, so structures that link it can be cached
     * @return Returns the cache the micromap belongs in, with its key and what it's stored with, or nullptr when there's no cache
     */
    FAccelerationStructureCache* RegisterSharedOpacityMicromap(const CHAR_T* Name, FRHIOpacityMicromap* Micromap, FString& OutKey, FAccelerationStructureSerializationHelper::FCreateAttachment& OutCreateAttachment);

    /**
     * @brief Load the bake cached for a sub-mesh under InputsHash, a hash of everything its bake reads, which any device can use
     * @return Returns false when nothing usable is cached, after removing what was cached for the sub-mesh's earlier inputs
     */
    bool TryLoadOpacityMicromapBake(const FMesh& Mesh, int32 SubMeshIndex, uint64 InputsHash, FOpacityMicromapBakeResult& OutResult);

    /** @brief Cache a sub-mesh's bake under InputsHash */
    void StoreOpacityMicromapBake(const FMesh& Mesh, int32 SubMeshIndex, uint64 InputsHash, const FOpacityMicromapBakeResult& Result);

    /**
     * @brief Deserialize the micromap built for a sub-mesh's bake on this adapter and driver, create its indices, and register both
     * @return Returns false when nothing usable is cached, after removing what was cached for the sub-mesh's earlier inputs
     */
    bool TryLoadOpacityMicromap(const FMesh& Mesh, int32 SubMeshIndex, uint64 InputsHash, FLinkedOpacityMicromap& OutLinked);

    /**
     * @brief Register what a sub-mesh links from a bake built this run, so the structure that links it can be cached
     * @return Returns the cache the micromap belongs in, with its key and what it's stored with, or nullptr when it has no micromap or there's no cache
     */
    FAccelerationStructureCache* RegisterOpacityMicromap(const FMesh& Mesh, int32 SubMeshIndex, uint64 InputsHash, const FOpacityMicromapBakeResult& Result, const FLinkedOpacityMicromap& Linked, FString& OutKey, FAccelerationStructureSerializationHelper::FCreateAttachment& OutCreateAttachment);

    /** @brief Forget the registrations of what the mesh links, except shared micromaps, before it's released */
    void UnregisterOpacityMicromaps(const FMesh& Mesh);

    /** @brief Forget every registration except shared micromaps */
    void UnregisterOpacityMicromaps();

private:
    struct FCacheDirectory
    {
        TUniquePtr<FDiskAccelerationStructureCacheBackend> Backend;
        FAccelerationStructureCache                        Cache;
        bool                                               bPruned = false;
    };

    /** The identity a structure's key takes for a micromap, kept alive by the reference so a new micromap can't take its address */
    struct FRegisteredOpacityMicromap
    {
        FRHIOpacityMicromapRef Micromap;
        FGuid                  Generation;
        bool                   bShared = false;
    };

    /** The identity of the indices of a sub-mesh linking no micromap, whose bake is all they depend on */
    struct FRegisteredOpacityMicromapIndices
    {
        FRHIBufferRef Indices;
        uint64        InputsHash = 0;
    };

    FString GetKeyPrefix(const FMesh& Mesh) const;
    FString GetSharedKeyPrefix(const CHAR_T* Name) const;
    FString CreateSharedKey(const CHAR_T* Name) const;
    FString GetBakeKeyPrefix(const FMesh& Mesh, int32 SubMeshIndex) const;
    FString CreateBakeKey(const FMesh& Mesh, int32 SubMeshIndex, uint64 InputsHash) const;
    FString GetOpacityMicromapKeyPrefix(const FMesh& Mesh, int32 SubMeshIndex) const;
    FString CreateOpacityMicromapKey(const FMesh& Mesh, int32 SubMeshIndex, uint64 InputsHash) const;

    FCacheDirectory* FindDirectory(const FMesh& Mesh);
    FCacheDirectory* FindPrunedDirectory(const FMesh& Mesh);
    void PruneUnregisteredEntries(FCacheDirectory& Directory);
    void RemoveOtherEntries(FCacheDirectory& Directory, const FString& KeyPrefix, const FString& Key);

    FCacheDirectory                                               EngineDirectory;
    FCacheDirectory                                               ProjectDirectory;
    FRHIAdapterDesc                                               AdapterDesc;
    TMap<FRHIOpacityMicromap*, FRegisteredOpacityMicromap>        OpacityMicromaps;
    TMap<FRHIBuffer*, FRegisteredOpacityMicromapIndices>          OpacityMicromapIndices;
};
