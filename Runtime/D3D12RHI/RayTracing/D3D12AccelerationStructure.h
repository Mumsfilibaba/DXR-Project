#pragma once
#include "Core/Containers/Array.h"
#include "RHI/RHIRayTracing.h"
#include "D3D12RHI/D3D12DeviceChild.h"
#include "D3D12RHI/D3D12Allocators.h"
#include "D3D12RHI/D3D12Buffer.h"
#include "D3D12RHI/D3D12ResourceViews.h"
#include "D3D12RHI/D3D12PipelineState.h"
#include "D3D12RHI/D3D12RootSignature.h"
#include "D3D12RHI/RayTracing/D3D12ShaderBindingTable.h"

class FD3D12CommandList;
class FD3D12CommandContext;
class FD3D12OnlineDescriptorHeap;

typedef TSharedRef<class FD3D12OpacityMicromapRHI>               FD3D12OpacityMicromapRHIRef;
typedef TSharedRef<class FD3D12GeometryAccelerationStructureRHI> FD3D12GeometryAccelerationStructureRHIRef;
typedef TSharedRef<class FD3D12SceneAccelerationStructureRHI>    FD3D12SceneAccelerationStructureRHIRef;

class FD3D12AccelerationStructure : public FD3D12DeviceChild
{
public:
    FD3D12AccelerationStructure(FD3D12Device* InDevice);
    virtual ~FD3D12AccelerationStructure();
    
    bool CompactInPlace(FD3D12CommandContext& CmdContext, uint64 CompactedSize);

    D3D12_GPU_VIRTUAL_ADDRESS GetGPUVirtualAddress() const
    {
        return ResultResourceStorage.GetGPUVirtualAddress();
    }

    FD3D12Resource* GetResource() const
    {
        return ResultResourceStorage.GetResource();
    }

    FD3D12Resource* GetScratchBuffer() const
    {
        return ScratchResourceStorage.GetResource();
    }

protected:
    bool AllocateResultStorage(uint64 Size, FD3D12ResourceStorage& OutStorage);
    void UpdateAccelerationStructureMemoryStat();

    FORCEINLINE int64 GetCompactionSavings() const
    {
        return UncompactedSize > ResultResourceStorage.GetSize() 
            ? static_cast<int64>(UncompactedSize - ResultResourceStorage.GetSize()) 
            : 0;
    }

    FD3D12ResourceStorage ResultResourceStorage;
    FD3D12ResourceStorage ScratchResourceStorage;
    uint64                TrackedAccelerationStructureMemory;
    uint64                UncompactedSize;
};

class FD3D12GeometryAccelerationStructureRHI : public FRHIGeometryAccelerationStructure, public FD3D12AccelerationStructure
{
public:
    FD3D12GeometryAccelerationStructureRHI(FD3D12Device* InDevice, const FRHIGeometryAccelerationStructureDesc& InGeometryDesc);
    virtual ~FD3D12GeometryAccelerationStructureRHI();
    
    // FRHIGeometryAccelerationStructure Interface
    virtual void* GetRHINativeResource() const override final;

    virtual void SetDebugName(const FString& InName)       override final;
    virtual void GetDebugName(FString& OutDebugName) const override final;

#if D3D12_ENABLE_OPACITY_MICROMAPS
    virtual bool GetSerializedOpacityMicromaps(const void* SerializedData, uint64 SerializedSizeInBytes, TArray<FRHIOpacityMicromap*>& OutOpacityMicromaps) const override final;
#endif

    bool Build(FD3D12CommandContext& CmdContext, const FRHIGeometryAccelerationStructureBuildDesc& BuildDesc);
    bool BuildSerialized(FD3D12CommandContext& CmdContext, const void* SerializedData, uint64 SerializedSizeInBytes, const TArrayView<FRHIOpacityMicromap* const>& InOpacityMicromaps);
    
    FD3D12BufferRHI* GetVertexBuffer() const
    { 
        return VertexBuffer.Get();
    }

    FD3D12BufferRHI* GetIndexBuffer() const
    {
        return IndexBuffer.Get();
    }

    FD3D12BufferRHI* GetAABBBuffer() const
    {
        return AABBBuffer.Get();
    }

private:
    FD3D12BufferRHIRef                  VertexBuffer;
    FD3D12BufferRHIRef                  IndexBuffer;
    FD3D12BufferRHIRef                  AABBBuffer;
#if D3D12_ENABLE_OPACITY_MICROMAPS
    TArray<FD3D12OpacityMicromapRHIRef> OpacityMicromaps;
    TArray<FD3D12BufferRHIRef>          OpacityMicromapIndexBuffers;
#endif
};

#if D3D12_ENABLE_OPACITY_MICROMAPS
class FD3D12OpacityMicromapRHI : public FRHIOpacityMicromap, public FD3D12AccelerationStructure
{
public:
    FD3D12OpacityMicromapRHI(FD3D12Device* InDevice, const FRHIOpacityMicromapDesc& InDesc);
    virtual ~FD3D12OpacityMicromapRHI();

    // FRHIOpacityMicromap Interface
    virtual void* GetRHINativeResource() const override final;

    virtual void SetDebugName(const FString& InName)       override final;
    virtual void GetDebugName(FString& OutDebugName) const override final;

    bool Build(FD3D12CommandContext& CmdContext, const FRHIOpacityMicromapBuildDesc& BuildDesc);
    bool BuildSerialized(FD3D12CommandContext& CmdContext, const void* SerializedData, uint64 SerializedSizeInBytes);

private:
    void UpdateMicromapMemoryStats();

    EOpacityMicromapFormat Format;
    uint32                 SubdivisionLevel;
    uint64                 TrackedMicromapMemory;
};
#endif

class FD3D12SceneAccelerationStructureRHI : public FRHISceneAccelerationStructure , public FD3D12AccelerationStructure
{
public:
    FD3D12SceneAccelerationStructureRHI(FD3D12Device* InDevice, const FRHISceneAccelerationStructureDesc& InSceneDesc);
    virtual ~FD3D12SceneAccelerationStructureRHI();
    
    // FRHISceneAccelerationStructure Interface
    virtual void* GetRHINativeResource() const override final;

    virtual FRHIShaderResourceView* GetShaderResourceView() const override final;
    virtual FRHIDescriptorHandle    GetBindlessHandle()     const override final;

    virtual void SetDebugName(const FString& InName)       override final;
    virtual void GetDebugName(FString& OutDebugName) const override final;

    bool Build(FD3D12CommandContext& CmdContext, const FRHISceneAccelerationStructureBuildDesc& BuildDesc);

    FD3D12Resource* GetInstanceBuffer() const
    {
        return InstanceBuffer.Get();
    }

private:
    FD3D12ShaderResourceViewRHIRef                    View;
    FD3D12ResourceRef                                 InstanceBuffer;
    TArray<FRHIGeometryAccelerationStructureInstance> Instances;
};
