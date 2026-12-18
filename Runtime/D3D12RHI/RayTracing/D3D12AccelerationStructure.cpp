#include "D3D12RHI/D3D12Device.h"
#include "D3D12RHI/D3D12CommandList.h"
#include "D3D12RHI/D3D12Descriptors.h"
#include "D3D12RHI/D3D12RHI.h"
#include "D3D12RHI/RayTracing/D3D12AccelerationStructure.h"
#include "RHI/RHIStats.h"

FD3D12AccelerationStructure::FD3D12AccelerationStructure(FD3D12Device* InDevice)
    : FD3D12DeviceChild(InDevice)
    , ResultResourceStorage(InDevice)
    , ScratchResourceStorage(InDevice)
    , TrackedAccelerationStructureMemory(0)
    , UncompactedSize(0)
{
}

FD3D12AccelerationStructure::~FD3D12AccelerationStructure()
{
    STAT_SUBTRACT(STAT_RHI_AccelerationStructureCompactionSavings, GetCompactionSavings());

    if (TrackedAccelerationStructureMemory > 0)
    {
        STAT_SUBTRACT(STAT_RHI_AccelerationStructureMemory, TrackedAccelerationStructureMemory);
        TrackedAccelerationStructureMemory = 0;
    }
}

void FD3D12AccelerationStructure::UpdateAccelerationStructureMemoryStat()
{
    const uint64 NewSize = ResultResourceStorage.GetSize() + ScratchResourceStorage.GetSize();
    if (NewSize > TrackedAccelerationStructureMemory)
    {
        STAT_ADD(STAT_RHI_AccelerationStructureMemory, NewSize - TrackedAccelerationStructureMemory);
    }
    else if (NewSize < TrackedAccelerationStructureMemory)
    {
        STAT_SUBTRACT(STAT_RHI_AccelerationStructureMemory, TrackedAccelerationStructureMemory - NewSize);
    }

    TrackedAccelerationStructureMemory = NewSize;
}

bool FD3D12AccelerationStructure::AllocateResultStorage(uint64 Size, FD3D12ResourceStorage& OutStorage)
{
    FD3D12BufferAllocator* Allocator = GetDevice()->GetBufferAllocator();
    if (!Allocator)
    {
        return false;
    }

    D3D12_RESOURCE_DESC ResourceDesc = {};
    ResourceDesc.Dimension          = D3D12_RESOURCE_DIMENSION_BUFFER;
    ResourceDesc.Flags              = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ResourceDesc.Format             = DXGI_FORMAT_UNKNOWN;
    ResourceDesc.Layout             = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ResourceDesc.Width              = Size;
    ResourceDesc.Height             = 1;
    ResourceDesc.DepthOrArraySize   = 1;
    ResourceDesc.MipLevels          = 1;
    ResourceDesc.Alignment          = 0;
    ResourceDesc.SampleDesc.Count   = 1;
    ResourceDesc.SampleDesc.Quality = 0;

    const bool bAllocated = Allocator->TryAllocate(
        D3D12_HEAP_TYPE_DEFAULT,
        ResourceDesc,
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
        ED3D12ResourceStateMode::MultipleStates,
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT,
        OutStorage);

    return bAllocated && OutStorage.GetResource() != nullptr;
}

bool FD3D12AccelerationStructure::CompactInPlace(FD3D12CommandContext& CmdContext, uint64 CompactedSize)
{
#if D3D12_USE_ID3D12COMMANDLIST_4
    if (CompactedSize == 0 || !ResultResourceStorage.GetResource())
    {
        return false;
    }

    FD3D12ResourceStorage CompactedStorage(GetDevice());
    if (!AllocateResultStorage(CompactedSize, CompactedStorage))
    {
        return false;
    }

    CmdContext.GetBarrierBatcher().FlushBarriers(CmdContext.GetCommandList());

    FD3D12CommandList& CommandList = CmdContext.GetCommandList();
    CommandList.UpdateResidency(CompactedStorage.GetResource()->GetResidencyHandle());
    CommandList.UpdateResidency(ResultResourceStorage.GetResource()->GetResidencyHandle());

    CommandList.GetGraphicsCommandList4()->CopyRaytracingAccelerationStructure(
        CompactedStorage.GetGPUVirtualAddress(),
        ResultResourceStorage.GetGPUVirtualAddress(),
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
    STAT_ADD_FRAME(STAT_D3D12_AccelerationStructureCompactions, 1);

    STAT_SUBTRACT(STAT_RHI_AccelerationStructureCompactionSavings, GetCompactionSavings());
    ResultResourceStorage.Swap(CompactedStorage);
    UpdateAccelerationStructureMemoryStat();

    STAT_ADD(STAT_RHI_AccelerationStructureCompactionSavings, GetCompactionSavings());
    return true;
#else
    UNREFERENCED_VARIABLE(CmdContext);
    UNREFERENCED_VARIABLE(CompactedSize);
    return false;
#endif
}

#if D3D12_ENABLE_OPACITY_MICROMAPS

FD3D12OpacityMicromapRHI::FD3D12OpacityMicromapRHI(FD3D12Device* InDevice, const FRHIOpacityMicromapDesc& InDesc)
    : FRHIOpacityMicromap(InDesc)
    , FD3D12AccelerationStructure(InDevice)
    , Format(InDesc.Format)
    , SubdivisionLevel(InDesc.SubdivisionLevel)
    , TrackedMicromapMemory(0)
{
    STAT_ADD(STAT_RHI_OpacityMicromapCount, 1);
}

FD3D12OpacityMicromapRHI::~FD3D12OpacityMicromapRHI()
{
    STAT_SUBTRACT(STAT_RHI_OpacityMicromapCount, 1);
    STAT_SUBTRACT(STAT_RHI_OpacityMicromapMemory, TrackedMicromapMemory);
}

void FD3D12OpacityMicromapRHI::UpdateMicromapMemoryStats()
{
    UpdateAccelerationStructureMemoryStat();

    STAT_ADD(STAT_RHI_OpacityMicromapMemory, static_cast<int64>(TrackedAccelerationStructureMemory) - static_cast<int64>(TrackedMicromapMemory));
    TrackedMicromapMemory = TrackedAccelerationStructureMemory;
}

void* FD3D12OpacityMicromapRHI::GetRHINativeResource() const
{
    FD3D12Resource* Resource = GetResource();
    return Resource ? reinterpret_cast<void*>(Resource->GetD3D12Resource()) : nullptr;
}

void FD3D12OpacityMicromapRHI::SetDebugName(const FString& InName)
{
    if (FD3D12Resource* D3D12Resource = GetResource())
    {
        D3D12Resource->SetDebugName(InName);
    }
}

void FD3D12OpacityMicromapRHI::GetDebugName(FString& OutDebugName) const
{
    if (FD3D12Resource* D3D12Resource = GetResource())
    {
        D3D12Resource->GetDebugName(OutDebugName);
    }
    else
    {
        OutDebugName.Clear();
    }
}

bool FD3D12OpacityMicromapRHI::BuildSerialized(FD3D12CommandContext& CmdContext, const void* SerializedData, uint64 SerializedSizeInBytes)
{
    D3D12_SERIALIZED_RAYTRACING_ACCELERATION_STRUCTURE_HEADER SerializedHeader;
    if (!SerializedData || SerializedSizeInBytes < sizeof(SerializedHeader))
    {
        return false;
    }

    Memory::Memcpy(&SerializedHeader, SerializedData, sizeof(SerializedHeader));
    if (SerializedHeader.DeserializedSizeInBytes == 0 || !AllocateResultStorage(SerializedHeader.DeserializedSizeInBytes, ResultResourceStorage))
    {
        return false;
    }

    UncompactedSize = ResultResourceStorage.GetSize();
    UpdateAccelerationStructureMemoryStat();

    const FRHIBufferDesc UploadDesc(EBufferFlags::Default | EBufferFlags::CopySource | EBufferFlags::AccelerationStructure, 0, SerializedSizeInBytes);
    FRHIBufferRef Upload = FD3D12DeviceRHI::Get()->CreateBuffer(UploadDesc, ERHIResourceState::CopySource, SerializedData);
    if (!Upload)
    {
        return false;
    }

    CmdContext.DeserializeAccelerationStructure(this, Upload.Get(), 0);
    return true;
}

bool FD3D12OpacityMicromapRHI::Build(FD3D12CommandContext& CmdContext, const FRHIOpacityMicromapBuildDesc& BuildDesc)
{
#if D3D12_USE_ID3D12DEVICE_5 && D3D12_USE_ID3D12COMMANDLIST_4
    FD3D12BufferRHI* DescBuffer = FD3D12DeviceRHI::ResourceCast(BuildDesc.OMMDescriptorBuffer);
    FD3D12BufferRHI* DataBuffer = BuildDesc.OpacityMicroTriangleDataBuffer 
        ? FD3D12DeviceRHI::ResourceCast(BuildDesc.OpacityMicroTriangleDataBuffer) 
        : DescBuffer;

    if (!DescBuffer || !DataBuffer || BuildDesc.NumOpacityMicromaps == 0)
    {
        return false;
    }

    TArray<D3D12_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY> HistogramEntries;
    if (BuildDesc.HistogramEntries.IsEmpty())
    {
        D3D12_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY& HistogramEntry = HistogramEntries.Emplace();
        HistogramEntry.Count            = BuildDesc.NumOpacityMicromaps;
        HistogramEntry.SubdivisionLevel = SubdivisionLevel;
        HistogramEntry.Format           = D3D12RHI::ConvertOpacityMicromapFormat(Format);
    }
    else
    {
        HistogramEntries.Reserve(BuildDesc.HistogramEntries.Size());

        for (const FRHIOpacityMicromapHistogramEntry& Entry : BuildDesc.HistogramEntries)
        {
            D3D12_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY& HistogramEntry = HistogramEntries.Emplace();
            HistogramEntry.Count            = Entry.Count;
            HistogramEntry.SubdivisionLevel = Entry.SubdivisionLevel;
            HistogramEntry.Format           = D3D12RHI::ConvertOpacityMicromapFormat(Entry.Format);
        }
    }

    const D3D12_GPU_VIRTUAL_ADDRESS DescAddress = DescBuffer->GetGPUVirtualAddress() + BuildDesc.OMMDescriptorBufferOffset;
    const D3D12_GPU_VIRTUAL_ADDRESS DataAddress = DataBuffer->GetGPUVirtualAddress() + BuildDesc.OpacityMicroTriangleDataBufferOffset;
    const uint32 DescStride = (BuildDesc.OMMDescriptorStrideInBytes != 0) 
        ? BuildDesc.OMMDescriptorStrideInBytes 
        : sizeof(D3D12_RAYTRACING_OPACITY_MICROMAP_DESC);

    D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_DESC OMMArrayDesc = {};
    OMMArrayDesc.NumOmmHistogramEntries    = static_cast<uint32>(HistogramEntries.Size());
    OMMArrayDesc.pOmmHistogram             = HistogramEntries.Data();
    OMMArrayDesc.InputBuffer               = DataAddress;
    OMMArrayDesc.PerOmmDescs.StartAddress  = DescAddress;
    OMMArrayDesc.PerOmmDescs.StrideInBytes = DescStride;

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS Inputs = {};
    Inputs.Type                      = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_OPACITY_MICROMAP_ARRAY;
    Inputs.Flags                     = D3D12RHI::ConvertAccelerationStructureBuildFlags(GetFlags());
    Inputs.NumDescs                  = 1;
    Inputs.DescsLayout               = D3D12_ELEMENTS_LAYOUT_ARRAY;
    Inputs.pOpacityMicromapArrayDesc = &OMMArrayDesc;

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO PreBuildInfo = {};
    GetDevice()->GetD3D12Device5()->GetRaytracingAccelerationStructurePrebuildInfo(&Inputs, &PreBuildInfo);

    FD3D12BufferAllocator* Allocator = GetDevice()->GetBufferAllocator();
    if (!Allocator || PreBuildInfo.ResultDataMaxSizeInBytes == 0)
    {
        return false;
    }

    const auto AllocateBuffer = [&](uint64 Size, D3D12_RESOURCE_STATES InitialState, FD3D12ResourceStorage& Storage) -> bool
    {
        D3D12_RESOURCE_DESC ResourceDesc = {};
        ResourceDesc.Dimension          = D3D12_RESOURCE_DIMENSION_BUFFER;
        ResourceDesc.Flags              = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ResourceDesc.Format             = DXGI_FORMAT_UNKNOWN;
        ResourceDesc.Layout             = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ResourceDesc.Width              = Size;
        ResourceDesc.Height             = 1;
        ResourceDesc.DepthOrArraySize   = 1;
        ResourceDesc.MipLevels          = 1;
        ResourceDesc.SampleDesc.Count   = 1;

        FD3D12ResourceStorage NewStorage(GetDevice());
        const bool bAllocated = Allocator->TryAllocate(
            D3D12_HEAP_TYPE_DEFAULT, 
            ResourceDesc, 
            InitialState, 
            ED3D12ResourceStateMode::MultipleStates,
            D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_BYTE_ALIGNMENT, 
            NewStorage);
        
        if (!bAllocated || NewStorage.GetResource() == nullptr)
        {
            return false;
        }

        Storage.Swap(NewStorage);
        return true;
    };

    if (!AllocateBuffer(PreBuildInfo.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, ResultResourceStorage))
    {
        return false;
    }

    if (!AllocateBuffer(Math::Max(PreBuildInfo.ScratchDataSizeInBytes, uint64(1)), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, ScratchResourceStorage))
    {
        return false;
    }

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC BuildAccelerationStructure = {};
    BuildAccelerationStructure.Inputs                           = Inputs;
    BuildAccelerationStructure.DestAccelerationStructureData    = ResultResourceStorage.GetGPUVirtualAddress();
    BuildAccelerationStructure.ScratchAccelerationStructureData = ScratchResourceStorage.GetGPUVirtualAddress();

    CmdContext.TransitionTrackedResourceState(DescBuffer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    CmdContext.TransitionTrackedResourceState(DataBuffer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    CmdContext.TransitionTrackedResourceState(ScratchResourceStorage.GetResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    CmdContext.GetBarrierBatcher().FlushBarriers(CmdContext.GetCommandList());
    CmdContext.GetCommandList().GetGraphicsCommandList4()->BuildRaytracingAccelerationStructure(&BuildAccelerationStructure, 0, nullptr);
    STAT_ADD_FRAME(STAT_D3D12_OpacityMicromapBuilds, 1);
    UpdateMicromapMemoryStats();

    CmdContext.GetBarrierBatcher().AddUnorderedAccessBarrier(ResultResourceStorage.GetResource());
    return true;
#else
    UNREFERENCED_VARIABLE(CmdContext);
    UNREFERENCED_VARIABLE(BuildDesc);
    return false;
#endif
}
#endif // D3D12_ENABLE_OPACITY_MICROMAPS

FD3D12GeometryAccelerationStructureRHI::FD3D12GeometryAccelerationStructureRHI(FD3D12Device* InDevice, const FRHIGeometryAccelerationStructureDesc& InGeometryDesc)
    : FRHIGeometryAccelerationStructure(InGeometryDesc)
    , FD3D12AccelerationStructure(InDevice)
    , VertexBuffer(nullptr)
    , IndexBuffer(nullptr)
    , AABBBuffer(nullptr)
{
    STAT_ADD(STAT_RHI_BLASCount, 1);
}

FD3D12GeometryAccelerationStructureRHI::~FD3D12GeometryAccelerationStructureRHI()
{
    STAT_SUBTRACT(STAT_RHI_BLASCount, 1);
}

void* FD3D12GeometryAccelerationStructureRHI::GetRHINativeResource() const
{
    FD3D12Resource* Resource = GetResource();
    return Resource ? reinterpret_cast<void*>(Resource->GetD3D12Resource()) : nullptr;
}

bool FD3D12GeometryAccelerationStructureRHI::Build(FD3D12CommandContext& CmdContext, const FRHIGeometryAccelerationStructureBuildDesc& BuildDesc)
{
    const bool bIsProceduralGeometry = (GetGeometryType() == ERayTracingGeometryType::ProceduralAABBs);

    TArray<D3D12_RAYTRACING_GEOMETRY_DESC>             GeometryDescs;
#if D3D12_ENABLE_OPACITY_MICROMAPS
    TArray<D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC>   OmmTriangles;
    TArray<D3D12_RAYTRACING_GEOMETRY_OMM_LINKAGE_DESC> OmmLinkages;
#endif

    if (bIsProceduralGeometry)
    {
        AABBBuffer = MakeSharedRef<FD3D12BufferRHI>(BuildDesc.AABBBuffer);
        if (!AABBBuffer)
        {
            D3D12_ERROR_CRITICAL("[D3D12RayTracingGeometry]: Procedural geometry requires an AABB buffer");
            return false;
        }

        D3D12_RAYTRACING_GEOMETRY_DESC& GeometryDesc = GeometryDescs.Emplace();
        GeometryDesc.Flags                     = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        GeometryDesc.Type                      = D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS;
        GeometryDesc.AABBs.AABBCount           = BuildDesc.NumAABBs;
        GeometryDesc.AABBs.AABBs.StartAddress  = AABBBuffer->GetGPUVirtualAddress();
        GeometryDesc.AABBs.AABBs.StrideInBytes = BuildDesc.AABBStride;
    }
    else
    {
        VertexBuffer = MakeSharedRef<FD3D12BufferRHI>(BuildDesc.VertexBuffer);
        IndexBuffer  = MakeSharedRef<FD3D12BufferRHI>(BuildDesc.IndexBuffer);

    #if D3D12_ENABLE_OPACITY_MICROMAPS
        OpacityMicromaps.Clear();
        OpacityMicromapIndexBuffers.Clear();
        OmmTriangles.Reserve(BuildDesc.GetNumGeometries());
        OmmLinkages.Reserve(BuildDesc.GetNumGeometries());
    #endif

        const uint32 IndexStride = GetStrideFromIndexFormat(BuildDesc.IndexFormat);
        for (uint32 GeometryIndex = 0; GeometryIndex < BuildDesc.GetNumGeometries(); ++GeometryIndex)
        {
            const FRHIRayTracingGeometrySegment Segment = BuildDesc.GetSegment(GeometryIndex);

            D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC Triangles = {};
            Triangles.VertexBuffer.StartAddress  = VertexBuffer->GetGPUVirtualAddress();
            Triangles.VertexBuffer.StrideInBytes = VertexBuffer->GetDesc().Stride;
            Triangles.VertexFormat               = DXGI_FORMAT_R32G32B32_FLOAT;
            Triangles.VertexCount                = BuildDesc.NumVertices;

            if (IndexBuffer)
            {
                Triangles.IndexFormat = D3D12RHI::ConvertIndexFormat(BuildDesc.IndexFormat);
                Triangles.IndexBuffer = IndexBuffer->GetGPUVirtualAddress() + uint64(Segment.FirstIndex) * IndexStride;
                Triangles.IndexCount  = Segment.NumIndices;
            }

            D3D12_RAYTRACING_GEOMETRY_DESC& GeometryDesc = GeometryDescs.Emplace();
            GeometryDesc.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;

        #if D3D12_ENABLE_OPACITY_MICROMAPS
            if (Segment.HasOpacityMicromap())
            {
                FD3D12BufferRHI* MicromapIndices = Segment.OpacityMicromapIndexBuffer 
                    ? FD3D12DeviceRHI::ResourceCast(Segment.OpacityMicromapIndexBuffer) 
                    : nullptr;

                FD3D12OpacityMicromapRHI* Micromap = Segment.OpacityMicromap 
                    ? FD3D12DeviceRHI::ResourceCast(Segment.OpacityMicromap) 
                    : nullptr;

                const uint32 MicromapIndexStride = GetStrideFromOpacityMicromapIndexFormat(Segment.OpacityMicromapIndexFormat);

                D3D12_RAYTRACING_GEOMETRY_OMM_LINKAGE_DESC& Linkage = OmmLinkages.Emplace();
                Linkage.OpacityMicromapIndexFormat  = D3D12RHI::ConvertOpacityMicromapIndexFormat(Segment.OpacityMicromapIndexFormat);
                Linkage.OpacityMicromapBaseLocation = Segment.OpacityMicromapBaseLocation;
                Linkage.OpacityMicromapArray        = Micromap ? Micromap->GetGPUVirtualAddress() : 0;

                if (MicromapIndices)
                {
                    Linkage.OpacityMicromapIndexBuffer.StartAddress  = MicromapIndices->GetGPUVirtualAddress() + Segment.OpacityMicromapIndexOffset;
                    Linkage.OpacityMicromapIndexBuffer.StrideInBytes = MicromapIndexStride;
                    OpacityMicromapIndexBuffers.Add(MakeSharedRef<FD3D12BufferRHI>(MicromapIndices));
                }

                if (Micromap)
                {
                    OpacityMicromaps.Add(MakeSharedRef<FD3D12OpacityMicromapRHI>(Micromap));
                }

                OmmTriangles.Add(Triangles);

                GeometryDesc.Type                     = D3D12_RAYTRACING_GEOMETRY_TYPE_OMM_TRIANGLES;
                GeometryDesc.OmmTriangles.pTriangles  = &OmmTriangles.Last();
                GeometryDesc.OmmTriangles.pOmmLinkage = &Linkage;
                continue;
            }
        #endif

            GeometryDesc.Type      = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            GeometryDesc.Triangles = Triangles;
        }
    }

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS Inputs = {};
    Inputs.DescsLayout    = D3D12_ELEMENTS_LAYOUT_ARRAY;
    Inputs.NumDescs       = GeometryDescs.Size();
    Inputs.pGeometryDescs = GeometryDescs.Data();
    Inputs.Type           = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    Inputs.Flags          = D3D12RHI::ConvertAccelerationStructureBuildFlags(GetFlags());

    if (BuildDesc.bUpdate)
    {
        Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
    }

#if D3D12_USE_ID3D12DEVICE_5
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO PreBuildInfo = {};
    GetDevice()->GetD3D12Device5()->GetRaytracingAccelerationStructurePrebuildInfo(&Inputs, &PreBuildInfo);

    bool bReallocated = false;

    uint64 CurrentSize = ResultResourceStorage.GetSize();
    if (CurrentSize < PreBuildInfo.ResultDataMaxSizeInBytes)
    {
        FD3D12ResourceStorage NewStorage(GetDevice());
        if (!AllocateResultStorage(PreBuildInfo.ResultDataMaxSizeInBytes, NewStorage))
        {
            return false;
        }

        STAT_SUBTRACT(STAT_RHI_AccelerationStructureCompactionSavings, GetCompactionSavings());
        ResultResourceStorage.Swap(NewStorage);
        UncompactedSize = ResultResourceStorage.GetSize();
        bReallocated = true;
    }

    if (bReallocated)
    {
        Inputs.Flags &= ~D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
    }

    const uint64 RequiredSize = Math::Max(PreBuildInfo.ScratchDataSizeInBytes, PreBuildInfo.UpdateScratchDataSizeInBytes);
    CurrentSize = ScratchResourceStorage.GetSize();
    
    if (CurrentSize < RequiredSize)
    {
        FD3D12BufferAllocator* Allocator = GetDevice()->GetBufferAllocator();
        if (!Allocator)
        {
            return false;
        }

        D3D12_RESOURCE_DESC ResourceDesc = {};
        ResourceDesc.Dimension          = D3D12_RESOURCE_DIMENSION_BUFFER;
        ResourceDesc.Flags              = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ResourceDesc.Format             = DXGI_FORMAT_UNKNOWN;
        ResourceDesc.Layout             = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ResourceDesc.Width              = RequiredSize;
        ResourceDesc.Height             = 1;
        ResourceDesc.DepthOrArraySize   = 1;
        ResourceDesc.MipLevels          = 1;
        ResourceDesc.Alignment          = 0;
        ResourceDesc.SampleDesc.Count   = 1;
        ResourceDesc.SampleDesc.Quality = 0;

        FD3D12ResourceStorage NewStorage(GetDevice());
        bool bScratchResult = Allocator->TryAllocate(
            D3D12_HEAP_TYPE_DEFAULT, 
            ResourceDesc, 
            D3D12_RESOURCE_STATE_COMMON, 
            ED3D12ResourceStateMode::MultipleStates, 
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT, 
            NewStorage);

        if (!bScratchResult || NewStorage.GetResource() == nullptr)
        {
            return false;
        }

        ScratchResourceStorage.Swap(NewStorage);
    }

    UpdateAccelerationStructureMemoryStat();

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC AccelerationStructureDesc = {};
    AccelerationStructureDesc.Inputs                           = Inputs;
    AccelerationStructureDesc.DestAccelerationStructureData    = ResultResourceStorage.GetGPUVirtualAddress();
    AccelerationStructureDesc.ScratchAccelerationStructureData = ScratchResourceStorage.GetGPUVirtualAddress();

    if ((Inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE) != 0)
    {
        AccelerationStructureDesc.SourceAccelerationStructureData = ResultResourceStorage.GetGPUVirtualAddress();
    }

    if (bIsProceduralGeometry)
    {
        CmdContext.TransitionTrackedResourceState(AABBBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    else
    {
        CmdContext.TransitionTrackedResourceState(VertexBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        CmdContext.TransitionTrackedResourceState(IndexBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    #if D3D12_ENABLE_OPACITY_MICROMAPS
        for (const FD3D12BufferRHIRef& MicromapIndices : OpacityMicromapIndexBuffers)
        {
            CmdContext.TransitionTrackedResourceState(MicromapIndices.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
    #endif
    }

    CmdContext.TransitionTrackedResourceState(ScratchResourceStorage.GetResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    CmdContext.GetBarrierBatcher().AddUnorderedAccessBarrier(ScratchResourceStorage.GetResource());
    CmdContext.GetBarrierBatcher().FlushBarriers(CmdContext.GetCommandList());

    FD3D12CommandList& CommandList = CmdContext.GetCommandList();
    CommandList.UpdateResidency(ResultResourceStorage.GetResource()->GetResidencyHandle());
    CommandList.UpdateResidency(ScratchResourceStorage.GetResource()->GetResidencyHandle());

    if (VertexBuffer)
    {
        CommandList.UpdateResidency(VertexBuffer->GetResource()->GetResidencyHandle());
    }

    if (IndexBuffer)
    {
        CommandList.UpdateResidency(IndexBuffer->GetResource()->GetResidencyHandle());
    }

    if (AABBBuffer)
    {
        CommandList.UpdateResidency(AABBBuffer->GetResource()->GetResidencyHandle());
    }

#if D3D12_USE_ID3D12COMMANDLIST_4
    CommandList.GetGraphicsCommandList4()->BuildRaytracingAccelerationStructure(&AccelerationStructureDesc, 0, nullptr);
    STAT_ADD(STAT_RHI_AccelerationStructureBuilds, 1);

    if ((AccelerationStructureDesc.Inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE) != 0)
    {
        STAT_ADD_FRAME(STAT_D3D12_BLASUpdates, 1);
    }
    else
    {
        STAT_ADD_FRAME(STAT_D3D12_BLASBuilds, 1);
    }
#endif

    if (!IsEnumFlagSet(GetFlags(), EAccelerationStructureBuildFlags::AllowUpdate))
    {
        ScratchResourceStorage.ReleaseResource();
        UpdateAccelerationStructureMemoryStat();
    }

    return true;
#else
    D3D12_ERROR_CRITICAL("[D3D12RayTracingGeometry]: ID3D12Device5 is required for ray tracing");
    return false;
#endif
}

static uint64 GetOpacityMicromapAddress(FRHIOpacityMicromap* OpacityMicromap)
{
#if D3D12_ENABLE_OPACITY_MICROMAPS
    return FD3D12DeviceRHI::ResourceCast(OpacityMicromap)->GetGPUVirtualAddress();
#else
    UNREFERENCED_VARIABLE(OpacityMicromap);
    return 0;
#endif
}

bool FD3D12GeometryAccelerationStructureRHI::BuildSerialized(FD3D12CommandContext& CmdContext, const void* SerializedData, uint64 SerializedSizeInBytes, const TArrayView<FRHIOpacityMicromap* const>& InOpacityMicromaps)
{
    D3D12_SERIALIZED_RAYTRACING_ACCELERATION_STRUCTURE_HEADER SerializedHeader;
    if (!SerializedData || SerializedSizeInBytes < sizeof(SerializedHeader))
    {
        return false;
    }

    TArray<uint8> LinkedData;
    if (!LinkSerializedOpacityMicromaps(SerializedData, SerializedSizeInBytes, InOpacityMicromaps, GetOpacityMicromapAddress, LinkedData))
    {
        return false;
    }

#if D3D12_ENABLE_OPACITY_MICROMAPS
    OpacityMicromaps.Clear();
    
    for (FRHIOpacityMicromap* OpacityMicromap : InOpacityMicromaps)
    {
        if (OpacityMicromap)
        {
            OpacityMicromaps.Add(MakeSharedRef<FD3D12OpacityMicromapRHI>(FD3D12DeviceRHI::ResourceCast(OpacityMicromap)));
        }
    }
#endif

    Memory::Memcpy(&SerializedHeader, SerializedData, sizeof(SerializedHeader));
    
    if (SerializedHeader.DeserializedSizeInBytes == 0 || 
        !AllocateResultStorage(SerializedHeader.DeserializedSizeInBytes, ResultResourceStorage))
    {
        return false;
    }

    UncompactedSize = ResultResourceStorage.GetSize();
    UpdateAccelerationStructureMemoryStat();

    constexpr EBufferFlags BufferFlags = 
        EBufferFlags::Default | 
        EBufferFlags::CopySource | 
        EBufferFlags::AccelerationStructure;

    const FRHIBufferDesc UploadDesc(BufferFlags, 0, SerializedSizeInBytes);
    FRHIBufferRef Upload = FD3D12DeviceRHI::Get()->CreateBuffer(UploadDesc, ERHIResourceState::CopySource, LinkedData.Data());

    if (!Upload)
    {
        return false;
    }

    CmdContext.DeserializeAccelerationStructure(this, Upload.Get(), 0);
    return true;
}

#if D3D12_ENABLE_OPACITY_MICROMAPS
bool FD3D12GeometryAccelerationStructureRHI::GetSerializedOpacityMicromaps(const void* SerializedData, uint64 SerializedSizeInBytes, TArray<FRHIOpacityMicromap*>& OutOpacityMicromaps) const
{
    TArray<FRHIOpacityMicromap*> LinkedMicromaps;
    for (const FD3D12OpacityMicromapRHIRef& OpacityMicromap : OpacityMicromaps)
    {
        LinkedMicromaps.Add(OpacityMicromap.Get());
    }

    const TArrayView<FRHIOpacityMicromap* const> LinkedMicromapsView(LinkedMicromaps.Data(), LinkedMicromaps.Size());
    return FindSerializedOpacityMicromaps(SerializedData, SerializedSizeInBytes, LinkedMicromapsView, GetOpacityMicromapAddress, OutOpacityMicromaps);
}
#endif

void FD3D12GeometryAccelerationStructureRHI::SetDebugName(const FString& InName)
{
    FD3D12Resource* D3D12Resource = GetResource();
    if (D3D12Resource)
    {
        D3D12Resource->SetDebugName(InName);
    }
}

void FD3D12GeometryAccelerationStructureRHI::GetDebugName(FString& OutDebugName) const
{
    if (FD3D12Resource* D3D12Resource = GetResource())
    {
        D3D12Resource->GetDebugName(OutDebugName);
    }
    else
    {
        OutDebugName.Clear();
    }
}

FD3D12SceneAccelerationStructureRHI::FD3D12SceneAccelerationStructureRHI(FD3D12Device* InDevice, const FRHISceneAccelerationStructureDesc& InSceneDesc)
    : FRHISceneAccelerationStructure(InSceneDesc)
    , FD3D12AccelerationStructure(InDevice)
    , Instances()
    , View(nullptr)
    , InstanceBuffer(nullptr)
{
    STAT_ADD(STAT_RHI_TLASCount, 1);
}

FD3D12SceneAccelerationStructureRHI::~FD3D12SceneAccelerationStructureRHI()
{
    STAT_SUBTRACT(STAT_RHI_TLASCount, 1);
}

void* FD3D12SceneAccelerationStructureRHI::GetRHINativeResource() const
{
    FD3D12Resource* Resource = GetResource();
    return Resource ? reinterpret_cast<void*>(Resource->GetD3D12Resource()) : nullptr;
}

FRHIShaderResourceView* FD3D12SceneAccelerationStructureRHI::GetShaderResourceView() const
{
    return View.Get();
}

FRHIDescriptorHandle FD3D12SceneAccelerationStructureRHI::GetBindlessHandle() const
{
    return View ? View->GetBindlessHandle() : FRHIDescriptorHandle();
}

bool FD3D12SceneAccelerationStructureRHI::Build(FD3D12CommandContext& CmdContext, const FRHISceneAccelerationStructureBuildDesc& BuildDesc)
{
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS Inputs = {};
    Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    Inputs.NumDescs    = BuildDesc.NumInstances;
    Inputs.Type        = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    Inputs.Flags       = D3D12RHI::ConvertAccelerationStructureBuildFlags(GetFlags());
    
    if (BuildDesc.bUpdate)
    {
        CHECK((GetFlags() & EAccelerationStructureBuildFlags::AllowUpdate) != EAccelerationStructureBuildFlags::None);
        Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
    }

#if D3D12_USE_ID3D12DEVICE_5
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO PreBuildInfo = {};
    GetDevice()->GetD3D12Device5()->GetRaytracingAccelerationStructurePrebuildInfo(&Inputs, &PreBuildInfo);

    bool bReallocated = false;

    uint64 CurrentSize = ResultResourceStorage.GetSize();
    if (CurrentSize < PreBuildInfo.ResultDataMaxSizeInBytes)
    {
        FD3D12BufferAllocator* Allocator = GetDevice()->GetBufferAllocator();
        if (!Allocator)
        {
            return false;
        }

        D3D12_RESOURCE_DESC ResourceDesc = {};
        ResourceDesc.Dimension          = D3D12_RESOURCE_DIMENSION_BUFFER;
        ResourceDesc.Flags              = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ResourceDesc.Format             = DXGI_FORMAT_UNKNOWN;
        ResourceDesc.Layout             = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ResourceDesc.Width              = PreBuildInfo.ResultDataMaxSizeInBytes;
        ResourceDesc.Height             = 1;
        ResourceDesc.DepthOrArraySize   = 1;
        ResourceDesc.MipLevels          = 1;
        ResourceDesc.Alignment          = 0;
        ResourceDesc.SampleDesc.Count   = 1;
        ResourceDesc.SampleDesc.Quality = 0;

        FD3D12ResourceStorage NewStorage(GetDevice());
        bool bResult = Allocator->TryAllocate(
            D3D12_HEAP_TYPE_DEFAULT, 
            ResourceDesc, 
            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, 
            ED3D12ResourceStateMode::MultipleStates, 
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT, 
            NewStorage);

        if (!bResult || NewStorage.GetResource() == nullptr)
        {
            return false;
        }

        ResultResourceStorage.Swap(NewStorage);
        bReallocated = true;

        D3D12_SHADER_RESOURCE_VIEW_DESC SrvDesc = {};
        SrvDesc.ViewDimension                            = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
        SrvDesc.Shader4ComponentMapping                  = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        SrvDesc.RaytracingAccelerationStructure.Location = ResultResourceStorage.GetGPUVirtualAddress();

        View = new FD3D12ShaderResourceViewRHI(GetDevice(), GetDevice()->GetResourceOfflineDescriptorHeap(), this, FRHIShaderResourceViewDesc::CreateAccelerationStructure());
        if (!View->Initialize(nullptr, SrvDesc))
        {
            return false;
        }
    }

    const uint64 RequiredSize = Math::Max(PreBuildInfo.ScratchDataSizeInBytes, PreBuildInfo.UpdateScratchDataSizeInBytes);
    CurrentSize = ScratchResourceStorage.GetSize();

    if (CurrentSize < RequiredSize)
    {
        FD3D12BufferAllocator* Allocator = GetDevice()->GetBufferAllocator();
        if (!Allocator)
        {
            return false;
        }

        D3D12_RESOURCE_DESC ResourceDesc = {};
        ResourceDesc.Dimension          = D3D12_RESOURCE_DIMENSION_BUFFER;
        ResourceDesc.Flags              = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ResourceDesc.Format             = DXGI_FORMAT_UNKNOWN;
        ResourceDesc.Layout             = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ResourceDesc.Width              = RequiredSize;
        ResourceDesc.Height             = 1;
        ResourceDesc.DepthOrArraySize   = 1;
        ResourceDesc.MipLevels          = 1;
        ResourceDesc.Alignment          = 0;
        ResourceDesc.SampleDesc.Count   = 1;
        ResourceDesc.SampleDesc.Quality = 0;

        FD3D12ResourceStorage NewStorage(GetDevice());
        bool bResult = Allocator->TryAllocate(
            D3D12_HEAP_TYPE_DEFAULT,
            ResourceDesc, 
            D3D12_RESOURCE_STATE_COMMON, 
            ED3D12ResourceStateMode::MultipleStates, 
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT, 
            NewStorage);

        if (!bResult || NewStorage.GetResource() == nullptr)
        {
            return false;
        }

        ScratchResourceStorage.Swap(NewStorage);
    }

    TArray<D3D12_RAYTRACING_INSTANCE_DESC> InstanceDescs;
    InstanceDescs.Reserve(BuildDesc.NumInstances);

    for (uint32 Instance = 0; Instance < BuildDesc.NumInstances; Instance++)
    {
        FD3D12GeometryAccelerationStructureRHI* D3D12Geometry = FD3D12DeviceRHI::ResourceCast(BuildDesc.Instances[Instance].Geometry);
        if (!D3D12Geometry)
        {
            D3D12_WARNING("TLAS build skipping instance %u with null geometry (no BLAS)", Instance);
            continue;
        }

        D3D12_RAYTRACING_INSTANCE_DESC& Desc = InstanceDescs.Emplace();
        Memory::Memcpy(&Desc.Transform, &BuildDesc.Instances[Instance].Transform, sizeof(FMatrix3x4));

        Desc.AccelerationStructure               = D3D12Geometry->GetGPUVirtualAddress();
        Desc.InstanceID                          = BuildDesc.Instances[Instance].InstanceIndex;
        Desc.Flags                               = D3D12RHI::ConvertRayTracingInstanceFlags(BuildDesc.Instances[Instance].Flags);
        Desc.InstanceMask                        = BuildDesc.Instances[Instance].Mask;
        Desc.InstanceContributionToHitGroupIndex = BuildDesc.Instances[Instance].HitGroupIndex;
    }

    CurrentSize = InstanceBuffer ? InstanceBuffer->GetWidth() : 0;
    if (CurrentSize < InstanceDescs.SizeInBytes())
    {
        D3D12_RESOURCE_DESC Desc = {};
        Desc.Dimension          = D3D12_RESOURCE_DIMENSION_BUFFER;
        Desc.Flags              = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        Desc.Format             = DXGI_FORMAT_UNKNOWN;
        Desc.Layout             = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Desc.Width              = InstanceDescs.SizeInBytes();
        Desc.Height             = 1;
        Desc.DepthOrArraySize   = 1;
        Desc.MipLevels          = 1;
        Desc.Alignment          = 0;
        Desc.SampleDesc.Count   = 1;
        Desc.SampleDesc.Quality = 0;

        FD3D12ResourceRef Buffer;
        if (!GetDevice()->CreateCommittedResource(Desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, nullptr, Buffer))
        {
            DEBUG_BREAK();
            return false;
        }
        else
        {
            if (InstanceBuffer && InstanceBuffer->ShouldDeferredRelease())
            {
                InstanceBuffer->DeferredRelease();
            }

            InstanceBuffer = Buffer;
        }
    }

    // UpdateBuffer takes the instance buffer to COPY_DEST itself, the build then reads it as a shader resource.
    CmdContext.UpdateBuffer(InstanceBuffer.Get(), FBufferRegion(0, InstanceDescs.SizeInBytes()), InstanceDescs.Data());
    CmdContext.TransitionTrackedResourceState(InstanceBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    UpdateAccelerationStructureMemoryStat();

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC AccelerationStructureDesc = {};
    AccelerationStructureDesc.Inputs                           = Inputs;
    AccelerationStructureDesc.Inputs.NumDescs                  = uint32(InstanceDescs.Size());
    AccelerationStructureDesc.Inputs.InstanceDescs             = InstanceBuffer->GetGPUVirtualAddress();
    AccelerationStructureDesc.DestAccelerationStructureData    = ResultResourceStorage.GetGPUVirtualAddress();
    AccelerationStructureDesc.ScratchAccelerationStructureData = ScratchResourceStorage.GetGPUVirtualAddress();

    if (bReallocated)
    {
        AccelerationStructureDesc.Inputs.Flags &= ~D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
    }
    else if (BuildDesc.bUpdate)
    {
        AccelerationStructureDesc.SourceAccelerationStructureData = ResultResourceStorage.GetGPUVirtualAddress();
    }

    CmdContext.GetBarrierBatcher().AddUnorderedAccessBarrier(ScratchResourceStorage.GetResource());
    CmdContext.GetBarrierBatcher().FlushBarriers(CmdContext.GetCommandList());

    FD3D12CommandList& CommandList = CmdContext.GetCommandList();
    CommandList.UpdateResidency(ResultResourceStorage.GetResource()->GetResidencyHandle());
    CommandList.UpdateResidency(ScratchResourceStorage.GetResource()->GetResidencyHandle());
    CommandList.UpdateResidency(InstanceBuffer->GetResidencyHandle());

#if D3D12_USE_ID3D12COMMANDLIST_4
    CommandList.GetGraphicsCommandList4()->BuildRaytracingAccelerationStructure(&AccelerationStructureDesc, 0, nullptr);
    STAT_ADD(STAT_RHI_AccelerationStructureBuilds, 1);

    if ((AccelerationStructureDesc.Inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE) != 0)
    {
        STAT_ADD_FRAME(STAT_D3D12_TLASUpdates, 1);
    }
    else
    {
        STAT_ADD_FRAME(STAT_D3D12_TLASBuilds, 1);
    }
#endif

    Instances.Reset(BuildDesc.Instances, BuildDesc.NumInstances);
    return true;
#else
    D3D12_ERROR_CRITICAL("[D3D12RayTracingScene]: ID3D12Device5 is required for ray tracing");
    return false;
#endif
}

void FD3D12SceneAccelerationStructureRHI::SetDebugName(const FString& InName)
{
    FD3D12Resource* D3D12Resource = GetResource();
    if (D3D12Resource)
    {
        D3D12Resource->SetDebugName(InName);
    }
}

void FD3D12SceneAccelerationStructureRHI::GetDebugName(FString& OutDebugName) const
{
    if (FD3D12Resource* D3D12Resource = GetResource())
    {
        D3D12Resource->GetDebugName(OutDebugName);
    }
    else
    {
        OutDebugName.Clear();
    }
}
