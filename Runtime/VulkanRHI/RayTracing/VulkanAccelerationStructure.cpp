#include "VulkanRHI/RayTracing/VulkanAccelerationStructure.h"
#include "VulkanRHI/VulkanDeviceDebug.h"
#include "VulkanRHI/VulkanCommandContext.h"
#include "VulkanRHI/VulkanCommandBuffer.h"
#include "VulkanRHI/VulkanBuffer.h"
#include "VulkanRHI/VulkanRHI.h"
#include "RHI/RHIStats.h"

static void VulkanUpdateAccelerationStructureMemoryStat(uint64& Tracked, uint64 NewSize)
{
    if (NewSize > Tracked)
    {
        STAT_ADD(STAT_RHI_AccelerationStructureMemory, NewSize - Tracked);
    }
    else if (NewSize < Tracked)
    {
        STAT_SUBTRACT(STAT_RHI_AccelerationStructureMemory, Tracked - NewSize);
    }

    Tracked = NewSize;
}

static void VulkanUpdateOpacityMicromapMemoryStat(uint64& Tracked, uint64 NewSize)
{
    STAT_ADD(STAT_RHI_OpacityMicromapMemory, static_cast<int64>(NewSize) - static_cast<int64>(Tracked));
    VulkanUpdateAccelerationStructureMemoryStat(Tracked, NewSize);
}

#if VK_KHR_opacity_micromap
static VkOpacityMicromapFormatKHR ConvertOpacityMicromapFormat(EOpacityMicromapFormat Format)
{
    return (Format == EOpacityMicromapFormat::OC1_4State)
        ? VK_OPACITY_MICROMAP_FORMAT_4_STATE_KHR
        : VK_OPACITY_MICROMAP_FORMAT_2_STATE_KHR;
}
#endif

FVulkanAccelerationStructure::FVulkanAccelerationStructure(FVulkanDevice* InDevice)
    : FVulkanDeviceChild(InDevice)
    , AccelerationStructure(VK_NULL_HANDLE)
    , DeviceAddress(0)
{
}

FVulkanAccelerationStructure::~FVulkanAccelerationStructure() = default;

FVulkanGeometryAccelerationStructureRHI::FVulkanGeometryAccelerationStructureRHI(FVulkanDevice* InDevice, const FRHIGeometryAccelerationStructureDesc& InGeometryDesc)
    : FRHIGeometryAccelerationStructure(InGeometryDesc)
    , FVulkanAccelerationStructure(InDevice)
    , GeometryLocation(InDevice)
    , ScratchLocation(InDevice)
    , VertexBuffer(nullptr)
    , IndexBuffer(nullptr)
    , AABBBuffer(nullptr)
    , TrackedAccelerationStructureMemory(0)
    , UncompactedSize(0)
#if VULKAN_STORE_DEBUG_NAMES
    , DebugName()
#endif
{
    STAT_ADD(STAT_RHI_BLASCount, 1);
}

FVulkanGeometryAccelerationStructureRHI::~FVulkanGeometryAccelerationStructureRHI()
{
    if (VULKAN_CHECK_HANDLE(AccelerationStructure))
    {
        vkDestroyAccelerationStructureKHR(GetDevice()->GetVkDevice(), AccelerationStructure, nullptr);
        AccelerationStructure = VK_NULL_HANDLE;
    }

    VulkanUpdateAccelerationStructureMemoryStat(TrackedAccelerationStructureMemory, 0);
    STAT_SUBTRACT(STAT_RHI_AccelerationStructureCompactionSavings, GetCompactionSavings());
    STAT_SUBTRACT(STAT_RHI_BLASCount, 1);
}

void* FVulkanGeometryAccelerationStructureRHI::GetRHINativeResource() const
{
    return reinterpret_cast<void*>(AccelerationStructure);
}

void FVulkanGeometryAccelerationStructureRHI::SetDebugName(const FString& InName)
{
    if (VULKAN_CHECK_HANDLE(AccelerationStructure))
    {
        VulkanSetObjectName(GetDevice()->GetVkDevice(), InName.Data(), AccelerationStructure, VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR);
    }

#if VULKAN_STORE_DEBUG_NAMES
    DebugName = InName;
#endif
}

void FVulkanGeometryAccelerationStructureRHI::GetDebugName(FString& OutDebugName) const
{
#if VULKAN_STORE_DEBUG_NAMES
    OutDebugName = DebugName;
#else
    OutDebugName.Clear();
#endif
}

bool FVulkanGeometryAccelerationStructureRHI::Build(FVulkanCommandContext& CmdContext, const FRHIGeometryAccelerationStructureBuildDesc& BuildDesc)
{
    const bool bIsProceduralGeometry = (GetGeometryType() == ERayTracingGeometryType::ProceduralAABBs);

    VkAccelerationStructureGeometryKHR AccelerationStructureGeometry = {};
    AccelerationStructureGeometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    AccelerationStructureGeometry.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;

    TArray<VkAccelerationStructureGeometryKHR>                 Geometries;
    TArray<VkAccelerationStructureBuildRangeInfoKHR>           BuildRanges;
#if VK_KHR_opacity_micromap
    TArray<VkAccelerationStructureTrianglesOpacityMicromapKHR> MicromapLinks;
#endif

    if (bIsProceduralGeometry)
    {
        AABBBuffer = MakeSharedRef<FVulkanBufferRHI>(BuildDesc.AABBBuffer);
        if (!AABBBuffer)
        {
            VULKAN_ERROR_CRITICAL("Procedural geometry requires an AABB buffer");
            return false;
        }

        VkDeviceOrHostAddressConstKHR AABBData = {};
        AABBData.deviceAddress = AABBBuffer->GetDeviceAddress();

        AccelerationStructureGeometry.geometryType          = VK_GEOMETRY_TYPE_AABBS_KHR;
        AccelerationStructureGeometry.geometry.aabbs.sType  = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
        AccelerationStructureGeometry.geometry.aabbs.data   = AABBData;
        AccelerationStructureGeometry.geometry.aabbs.stride = BuildDesc.AABBStride;

        Geometries.Add(AccelerationStructureGeometry);
        BuildRanges.Emplace().primitiveCount = BuildDesc.NumAABBs;
    }
    else
    {
        VertexBuffer = MakeSharedRef<FVulkanBufferRHI>(BuildDesc.VertexBuffer);
        IndexBuffer  = MakeSharedRef<FVulkanBufferRHI>(BuildDesc.IndexBuffer);

        VkDeviceOrHostAddressConstKHR VertexData = {};
        VertexData.deviceAddress = VertexBuffer->GetDeviceAddress();

        AccelerationStructureGeometry.geometryType                    = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        AccelerationStructureGeometry.geometry.triangles.sType        = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
        AccelerationStructureGeometry.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        AccelerationStructureGeometry.geometry.triangles.maxVertex    = Math::Max<uint32>(BuildDesc.NumVertices - 1, 1);
        AccelerationStructureGeometry.geometry.triangles.vertexStride = VertexBuffer->GetDesc().Stride;
        AccelerationStructureGeometry.geometry.triangles.vertexData   = VertexData;

        if (IndexBuffer)
        {
            VkDeviceOrHostAddressConstKHR IndexData = {};
            IndexData.deviceAddress = IndexBuffer->GetDeviceAddress();

            AccelerationStructureGeometry.geometry.triangles.indexType = VulkanRHI::ConvertIndexFormat(BuildDesc.IndexFormat);
            AccelerationStructureGeometry.geometry.triangles.indexData = IndexData;

            OpacityMicromaps.Clear();
            OpacityMicromapIndexBuffers.Clear();

        #if VK_KHR_opacity_micromap
            MicromapLinks.Reserve(BuildDesc.GetNumGeometries());
        #endif

            const uint32 IndexStride = GetStrideFromIndexFormat(BuildDesc.IndexFormat);
            for (uint32 GeometryIndex = 0; GeometryIndex < BuildDesc.GetNumGeometries(); ++GeometryIndex)
            {
                const FRHIRayTracingGeometrySegment Segment = BuildDesc.GetSegment(GeometryIndex);
                if ((Segment.NumIndices % 3) != 0)
                {
                    VULKAN_WARNING("Creating acceleration structure with an indexcount that is not a multiple of 3");
                }

                VkAccelerationStructureGeometryKHR& Geometry = Geometries.Emplace(AccelerationStructureGeometry);

            #if VK_KHR_opacity_micromap
                if (Segment.HasOpacityMicromap())
                {
                    FVulkanOpacityMicromapRHI* Micromap = Segment.OpacityMicromap 
                        ? FVulkanDeviceRHI::ResourceCast(Segment.OpacityMicromap) 
                        : nullptr;

                    FVulkanBufferRHI* MicromapIndices = Segment.OpacityMicromapIndexBuffer 
                        ? FVulkanDeviceRHI::ResourceCast(Segment.OpacityMicromapIndexBuffer)
                        : nullptr;

                    VkAccelerationStructureTrianglesOpacityMicromapKHR& Link = MicromapLinks.Emplace();
                    Link.sType        = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_TRIANGLES_OPACITY_MICROMAP_KHR;
                    Link.indexType    = VulkanRHI::ConvertOpacityMicromapIndexFormat(Segment.OpacityMicromapIndexFormat);
                    Link.indexStride  = GetStrideFromOpacityMicromapIndexFormat(Segment.OpacityMicromapIndexFormat);
                    Link.baseTriangle = Segment.OpacityMicromapBaseLocation;
                    Link.micromap     = Micromap ? Micromap->GetVkMicromap() : VK_NULL_HANDLE;

                    if (MicromapIndices)
                    {
                        Link.indexBuffer = MicromapIndices->GetDeviceAddress() + Segment.OpacityMicromapIndexOffset;
                        OpacityMicromapIndexBuffers.Add(MakeSharedRef<FVulkanBufferRHI>(MicromapIndices));
                    }

                    if (Micromap)
                    {
                        OpacityMicromaps.Add(MakeSharedRef<FVulkanOpacityMicromapRHI>(Micromap));
                    }

                    Geometry.geometry.triangles.pNext = &Link;
                }
            #endif

                VkAccelerationStructureBuildRangeInfoKHR& BuildRange = BuildRanges.Emplace();
                BuildRange.primitiveCount  = Segment.NumIndices / 3;
                BuildRange.primitiveOffset = Segment.FirstIndex * IndexStride;
            }
        }
        else
        {
            AccelerationStructureGeometry.geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;

            if ((BuildDesc.NumVertices % 3) != 0)
            {
                VULKAN_WARNING("Creating acceleration structure with a vertexcount that is not a multiple of 3");
            }

            Geometries.Add(AccelerationStructureGeometry);
            BuildRanges.Emplace().primitiveCount = BuildDesc.NumVertices / 3;
        }
    }

    TArray<uint32> PrimitiveCounts;
    for (const VkAccelerationStructureBuildRangeInfoKHR& BuildRange : BuildRanges)
    {
        PrimitiveCounts.Add(BuildRange.primitiveCount);
    }

    VkAccelerationStructureBuildGeometryInfoKHR AccelerationStructureBuildGeometryInfo = {};
    AccelerationStructureBuildGeometryInfo.sType         = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    AccelerationStructureBuildGeometryInfo.type          = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    AccelerationStructureBuildGeometryInfo.flags         = VulkanRHI::ConvertAccelerationStructureBuildFlags(GetFlags());
    AccelerationStructureBuildGeometryInfo.mode          = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    AccelerationStructureBuildGeometryInfo.geometryCount = static_cast<uint32>(Geometries.Size());
    AccelerationStructureBuildGeometryInfo.pGeometries   = Geometries.Data();

    VkAccelerationStructureBuildSizesInfoKHR AccelerationStructureBuildSizesInfo = {};
    AccelerationStructureBuildSizesInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;

    vkGetAccelerationStructureBuildSizesKHR(
        GetDevice()->GetVkDevice(), 
        VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, 
        &AccelerationStructureBuildGeometryInfo, 
        PrimitiveCounts.Data(), 
        &AccelerationStructureBuildSizesInfo);

    const VkMemoryAllocateFlags AllocateFlags    = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    const VkMemoryPropertyFlags MemoryProperties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const VkBufferUsageFlags    GeometryUsage    = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    const VkBufferUsageFlags    ScratchUsage     = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

    if (VULKAN_CHECK_HANDLE(AccelerationStructure))
    {
        FVulkanDeviceRHI::DeferDeletion(AccelerationStructure);
        AccelerationStructure = VK_NULL_HANDLE;
    }

    STAT_SUBTRACT(STAT_RHI_AccelerationStructureCompactionSavings, GetCompactionSavings());
    UncompactedSize = 0;

    GeometryLocation.ReleaseMemory();
    ScratchLocation.ReleaseMemory();

    FVulkanMemoryManager& MemoryManager = GetDevice()->GetMemoryManager();
    if (!MemoryManager.AllocateBufferMemory(MemoryProperties, GeometryUsage, AllocateFlags,
        AccelerationStructureBuildSizesInfo.accelerationStructureSize, 256, GeometryLocation))
    {
        VULKAN_ERROR_CRITICAL("Failed to allocate geometry buffer memory");
        return false;
    }

    VkAccelerationStructureCreateInfoKHR AccelerationStructureCreateInfo = {};
    AccelerationStructureCreateInfo.sType         = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    AccelerationStructureCreateInfo.createFlags   = 0;
    AccelerationStructureCreateInfo.buffer        = GeometryLocation.GetBackingBuffer();
    AccelerationStructureCreateInfo.offset        = GeometryLocation.GetBufferOffset();
    AccelerationStructureCreateInfo.size          = AccelerationStructureBuildSizesInfo.accelerationStructureSize;
    AccelerationStructureCreateInfo.type          = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    AccelerationStructureCreateInfo.deviceAddress = 0;

    VkResult Result = vkCreateAccelerationStructureKHR(GetDevice()->GetVkDevice(), &AccelerationStructureCreateInfo, nullptr, &AccelerationStructure);
    if (VULKAN_FAILED(Result))
    {
        VULKAN_ERROR_CRITICAL("Failed to create AccelerationStructure");
        return false;
    }

    if (!MemoryManager.AllocateBufferMemory(MemoryProperties, ScratchUsage, AllocateFlags, 
        AccelerationStructureBuildSizesInfo.buildScratchSize, 256, ScratchLocation))
    {
        VULKAN_ERROR_CRITICAL("Failed to allocate scratch-buffer memory");
        return false;
    }

    UncompactedSize = GeometryLocation.GetSize();
    VulkanUpdateAccelerationStructureMemoryStat(TrackedAccelerationStructureMemory, GeometryLocation.GetSize() + ScratchLocation.GetSize());

    AccelerationStructureBuildGeometryInfo.dstAccelerationStructure  = AccelerationStructure;
    AccelerationStructureBuildGeometryInfo.scratchData.deviceAddress = ScratchLocation.GetDeviceAddress();

    VkAccelerationStructureBuildRangeInfoKHR* BuildRangeInfos[] = { BuildRanges.Data() };

    const ERHIResourceState BuildInputAccess = ERHIResourceState::NonPixelShaderResource | ERHIResourceState::RayTracingAccelerationStructure;

    if (bIsProceduralGeometry)
    {
        CmdContext.RequireBufferState(AABBBuffer.Get(), BuildInputAccess);
    }
    else
    {
        CmdContext.RequireBufferState(VertexBuffer.Get(), BuildInputAccess);
        if (IndexBuffer)
        {
            CmdContext.RequireBufferState(IndexBuffer.Get(), BuildInputAccess);
        }

        for (const FVulkanBufferRHIRef& MicromapIndices : OpacityMicromapIndexBuffers)
        {
            CmdContext.RequireBufferState(MicromapIndices.Get(), BuildInputAccess);
        }
    }

    CmdContext.AddAccelerationStructureBuildInputBarrier();
    CmdContext.GetBarrierBatcher().FlushBarriers(CmdContext.GetCommandBuffer());

    CmdContext.GetCommandBuffer()->BuildAccelerationStructures(1, &AccelerationStructureBuildGeometryInfo, BuildRangeInfos);

    STAT_ADD(STAT_RHI_AccelerationStructureBuilds, 1);

    if (AccelerationStructureBuildGeometryInfo.mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR)
    {
        STAT_ADD_FRAME(STAT_Vulkan_BLASUpdates, 1);
    }
    else
    {
        STAT_ADD_FRAME(STAT_Vulkan_BLASBuilds, 1);
    }

    VkAccelerationStructureDeviceAddressInfoKHR AccelerationDeviceAddressInfo = {};
    AccelerationDeviceAddressInfo.sType                 = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
    AccelerationDeviceAddressInfo.accelerationStructure = AccelerationStructure;

    DeviceAddress = vkGetAccelerationStructureDeviceAddressKHR(GetDevice()->GetVkDevice(), &AccelerationDeviceAddressInfo);
    if (DeviceAddress == 0)
    {
        VULKAN_ERROR_CRITICAL("GetAccelerationStructureDeviceAddress returned an invalid DeviceAddress");
        return false;
    }

    if (!IsEnumFlagSet(GetFlags(), EAccelerationStructureBuildFlags::AllowUpdate))
    {
        ScratchLocation.ReleaseMemory();
        VulkanUpdateAccelerationStructureMemoryStat(TrackedAccelerationStructureMemory, GeometryLocation.GetSize());
    }

    return true;
}

static uint64 GetOpacityMicromapAddress(FRHIOpacityMicromap* OpacityMicromap)
{
    return FVulkanDeviceRHI::ResourceCast(OpacityMicromap)->GetDeviceAddress();
}

bool FVulkanGeometryAccelerationStructureRHI::BuildSerialized(FVulkanCommandContext& CmdContext, const void* SerializedData, uint64 SerializedSizeInBytes, const TArrayView<FRHIOpacityMicromap* const>& InOpacityMicromaps)
{
    static constexpr uint64 DeserializedSizeOffset = 2 * VK_UUID_SIZE + sizeof(uint64);

    if (!SerializedData || SerializedSizeInBytes < DeserializedSizeOffset + sizeof(uint64))
    {
        return false;
    }

    TArray<uint8> LinkedData;
    if (!LinkSerializedOpacityMicromaps(SerializedData, SerializedSizeInBytes, InOpacityMicromaps, GetOpacityMicromapAddress, LinkedData))
    {
        return false;
    }

    OpacityMicromaps.Clear();
    for (FRHIOpacityMicromap* OpacityMicromap : InOpacityMicromaps)
    {
        if (OpacityMicromap)
        {
            OpacityMicromaps.Add(MakeSharedRef<FVulkanOpacityMicromapRHI>(FVulkanDeviceRHI::ResourceCast(OpacityMicromap)));
        }
    }

    uint64 DeserializedSize = 0;
    Memory::Memcpy(&DeserializedSize, static_cast<const uint8*>(SerializedData) + DeserializedSizeOffset, sizeof(uint64));
    
    if (!AllocateResultStorage(DeserializedSize, GeometryLocation, AccelerationStructure, DeviceAddress))
    {
        return false;
    }

    UncompactedSize = GeometryLocation.GetSize();
    VulkanUpdateAccelerationStructureMemoryStat(TrackedAccelerationStructureMemory, GeometryLocation.GetSize());

    constexpr EBufferFlags BufferFlags = 
        EBufferFlags::Default | 
        EBufferFlags::CopySource | 
        EBufferFlags::AccelerationStructure;

    const FRHIBufferDesc UploadDesc(BufferFlags, 0, SerializedSizeInBytes);
    FRHIBufferRef Upload = FVulkanDeviceRHI::Get()->CreateBuffer(UploadDesc, ERHIResourceState::CopySource, LinkedData.Data());

    if (!Upload)
    {
        return false;
    }

    CmdContext.DeserializeAccelerationStructure(this, Upload.Get(), 0);
    return true;
}

bool FVulkanGeometryAccelerationStructureRHI::GetSerializedOpacityMicromaps(const void* SerializedData, uint64 SerializedSizeInBytes, TArray<FRHIOpacityMicromap*>& OutOpacityMicromaps) const
{
    TArray<FRHIOpacityMicromap*> LinkedMicromaps;
    for (const FVulkanOpacityMicromapRHIRef& OpacityMicromap : OpacityMicromaps)
    {
        LinkedMicromaps.Add(OpacityMicromap.Get());
    }

    const TArrayView<FRHIOpacityMicromap* const> LinkedMicromapsView(LinkedMicromaps.Data(), LinkedMicromaps.Size());
    return FindSerializedOpacityMicromaps(SerializedData, SerializedSizeInBytes, LinkedMicromapsView, GetOpacityMicromapAddress, OutOpacityMicromaps);
}

bool FVulkanGeometryAccelerationStructureRHI::AllocateResultStorage(uint64 Size, FVulkanMemoryLocation& OutLocation, VkAccelerationStructureKHR& OutAccelerationStructure, VkDeviceAddress& OutDeviceAddress)
{
    if (Size == 0)
    {
        return false;
    }

    const VkMemoryAllocateFlags AllocateFlags    = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    const VkMemoryPropertyFlags MemoryProperties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const VkBufferUsageFlags    GeometryUsage    = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

    if (!GetDevice()->GetMemoryManager().AllocateBufferMemory(MemoryProperties, GeometryUsage, AllocateFlags, Size, 256, OutLocation))
    {
        VULKAN_WARNING("AllocateResultStorage: failed to allocate the geometry buffer");
        return false;
    }

    VkAccelerationStructureCreateInfoKHR CreateInfo = {};
    CreateInfo.sType         = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    CreateInfo.buffer        = OutLocation.GetBackingBuffer();
    CreateInfo.offset        = OutLocation.GetBufferOffset();
    CreateInfo.size          = Size;
    CreateInfo.type          = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    CreateInfo.deviceAddress = 0;

    VkAccelerationStructureKHR NewAccelerationStructure = VK_NULL_HANDLE;
    if (VULKAN_FAILED(vkCreateAccelerationStructureKHR(GetDevice()->GetVkDevice(), &CreateInfo, nullptr, &NewAccelerationStructure)))
    {
        OutLocation.ReleaseMemory();
        VULKAN_WARNING("AllocateResultStorage: failed to create the acceleration structure");
        return false;
    }

    VkAccelerationStructureDeviceAddressInfoKHR AddressInfo = {};
    AddressInfo.sType                 = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
    AddressInfo.accelerationStructure = NewAccelerationStructure;

    OutAccelerationStructure = NewAccelerationStructure;
    OutDeviceAddress         = vkGetAccelerationStructureDeviceAddressKHR(GetDevice()->GetVkDevice(), &AddressInfo);
    return true;
}

bool FVulkanGeometryAccelerationStructureRHI::CompactInPlace(FVulkanCommandContext& CmdContext, uint64 CompactedSize)
{
    if (CompactedSize == 0 || !VULKAN_CHECK_HANDLE(AccelerationStructure) || !vkCmdCopyAccelerationStructureKHR)
    {
        return false;
    }

    FVulkanMemoryLocation      CompactedLocation(GetDevice());
    VkAccelerationStructureKHR CompactedGeometry = VK_NULL_HANDLE;
    VkDeviceAddress            CompactedAddress  = 0;

    if (!AllocateResultStorage(CompactedSize, CompactedLocation, CompactedGeometry, CompactedAddress))
    {
        return false;
    }

    VkCopyAccelerationStructureInfoKHR CopyInfo = {};
    CopyInfo.sType = VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR;
    CopyInfo.src   = AccelerationStructure;
    CopyInfo.dst   = CompactedGeometry;
    CopyInfo.mode  = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;

    CmdContext.GetBarrierBatcher().FlushBarriers(CmdContext.GetCommandBuffer());

    CmdContext.GetCommandBuffer()->CopyAccelerationStructure(&CopyInfo);
    STAT_ADD_FRAME(STAT_Vulkan_AccelerationStructureCompactions, 1);

    STAT_SUBTRACT(STAT_RHI_AccelerationStructureCompactionSavings, GetCompactionSavings());
    FVulkanDeviceRHI::DeferDeletion(AccelerationStructure);
    GeometryLocation.ReleaseMemory();

    AccelerationStructure = CompactedGeometry;
    GeometryLocation.Swap(CompactedLocation);
    DeviceAddress = CompactedAddress;

    VulkanUpdateAccelerationStructureMemoryStat(TrackedAccelerationStructureMemory, GeometryLocation.GetSize() + ScratchLocation.GetSize());
    STAT_ADD(STAT_RHI_AccelerationStructureCompactionSavings, GetCompactionSavings());
    return true;
}

FVulkanSceneAccelerationStructureRHI::FVulkanSceneAccelerationStructureRHI(FVulkanDevice* InDevice, const FRHISceneAccelerationStructureDesc& InSceneDesc)
    : FRHISceneAccelerationStructure(InSceneDesc)
    , FVulkanAccelerationStructure(InDevice)
    , SceneLocation(InDevice)
    , ScratchLocation(InDevice)
    , InstanceLocation(InDevice)
    , InstanceCapacity(0)
    , View(nullptr)
    , Instances()
    , TrackedAccelerationStructureMemory(0)
#if VULKAN_STORE_DEBUG_NAMES
    , DebugName()
#endif
{
    STAT_ADD(STAT_RHI_TLASCount, 1);
}

FVulkanSceneAccelerationStructureRHI::~FVulkanSceneAccelerationStructureRHI()
{
    if (VULKAN_CHECK_HANDLE(AccelerationStructure))
    {
        vkDestroyAccelerationStructureKHR(GetDevice()->GetVkDevice(), AccelerationStructure, nullptr);
        AccelerationStructure = VK_NULL_HANDLE;
    }

    VulkanUpdateAccelerationStructureMemoryStat(TrackedAccelerationStructureMemory, 0);
    STAT_SUBTRACT(STAT_RHI_TLASCount, 1);
}

void* FVulkanSceneAccelerationStructureRHI::GetRHINativeResource() const
{
    return reinterpret_cast<void*>(AccelerationStructure);
}

FRHIShaderResourceView* FVulkanSceneAccelerationStructureRHI::GetShaderResourceView() const
{
    return View.Get();
}

FRHIDescriptorHandle FVulkanSceneAccelerationStructureRHI::GetBindlessHandle() const
{
    return View ? View->GetBindlessHandle() : FRHIDescriptorHandle();
}

void FVulkanSceneAccelerationStructureRHI::SetDebugName(const FString& InName)
{
    if (VULKAN_CHECK_HANDLE(AccelerationStructure))
    {
        VulkanSetObjectName(GetDevice()->GetVkDevice(), InName.Data(), AccelerationStructure, VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR);
    }

#if VULKAN_STORE_DEBUG_NAMES
    DebugName = InName;
#endif
}

void FVulkanSceneAccelerationStructureRHI::GetDebugName(FString& OutDebugName) const
{
#if VULKAN_STORE_DEBUG_NAMES
    OutDebugName = DebugName;
#else
    OutDebugName.Clear();
#endif
}

bool FVulkanSceneAccelerationStructureRHI::Build(FVulkanCommandContext& CmdContext, const FRHISceneAccelerationStructureBuildDesc& BuildDesc)
{
    const uint32 NumInstances = BuildDesc.NumInstances;

    const VkDeviceSize          InstanceBufferSize = Math::Max<VkDeviceSize>(uint64(NumInstances) * sizeof(VkAccelerationStructureInstanceKHR), sizeof(VkAccelerationStructureInstanceKHR));
    const VkMemoryAllocateFlags AllocateFlags      = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    
    FVulkanMemoryManager& MemoryManager = GetDevice()->GetMemoryManager();
    if (InstanceCapacity < NumInstances || !InstanceLocation.IsValid())
    {
        InstanceLocation.ReleaseMemory();

        const VkMemoryPropertyFlags InstanceMemoryProperties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

        const VkBufferUsageFlags InstanceUsage = 
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | 
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT;

        if (!MemoryManager.AllocateBufferMemory(InstanceMemoryProperties, InstanceUsage, AllocateFlags, InstanceBufferSize, 16, InstanceLocation))
        {
            VULKAN_ERROR_CRITICAL("Failed to allocate instance-buffer memory");
            return false;
        }

        InstanceCapacity = NumInstances;
    }

    FVulkanMemoryLocation UploadLocation(GetDevice());
    uint32 OutCount = 0;
    if (uint8* MappedInstances = reinterpret_cast<uint8*>(MemoryManager.AllocateUploadMemory(InstanceBufferSize, 16, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, UploadLocation)))
    {
        VkAccelerationStructureInstanceKHR* InstanceData = reinterpret_cast<VkAccelerationStructureInstanceKHR*>(MappedInstances);
        for (uint32 Index = 0; Index < NumInstances; ++Index)
        {
            const FRHIGeometryAccelerationStructureInstance& Instance = BuildDesc.Instances[Index];
            
            FVulkanGeometryAccelerationStructureRHI* VulkanGeometry = FVulkanDeviceRHI::ResourceCast(Instance.Geometry);
            if (!VulkanGeometry)
            {
                VULKAN_WARNING("TLAS build skipping instance %u with null geometry (no BLAS)", Index);
                continue;
            }

            VkAccelerationStructureInstanceKHR& OutInstance = InstanceData[OutCount++];
            Memory::Memzero(&OutInstance, sizeof(VkAccelerationStructureInstanceKHR));

            Memory::Memcpy(&OutInstance.transform, &Instance.Transform, sizeof(VkTransformMatrixKHR));
            OutInstance.instanceCustomIndex                    = Instance.InstanceIndex & 0xFFFFFF;
            OutInstance.mask                                   = Instance.Mask & 0xFF;
            OutInstance.instanceShaderBindingTableRecordOffset = Instance.HitGroupIndex & 0xFFFFFF;
            OutInstance.flags                                  = VulkanRHI::ConvertRayTracingInstanceFlags(Instance.Flags) & 0xFF;
            OutInstance.accelerationStructureReference         = VulkanGeometry->GetDeviceAddress();
        }
    }
    else
    {
        VULKAN_ERROR_CRITICAL("Failed to allocate upload memory for the instance-buffer");
        return false;
    }

    FVulkanBarrierBatcher& BarrierBatcher = CmdContext.GetBarrierBatcher();
    if (OutCount > 0)
    {
        VkMemoryBarrier2KHR BuildToCopyBarrier = {};
        BuildToCopyBarrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2_KHR;
        BuildToCopyBarrier.srcStageMask  = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        BuildToCopyBarrier.srcAccessMask = VK_ACCESS_2_NONE_KHR;
        BuildToCopyBarrier.dstStageMask  = VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR;
        BuildToCopyBarrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;

        BarrierBatcher.AddMemoryBarrier(0, BuildToCopyBarrier);
        BarrierBatcher.FlushBarriers(CmdContext.GetCommandBuffer());

        VkBufferCopy BufferCopy = {};
        BufferCopy.srcOffset = UploadLocation.GetBufferOffset();
        BufferCopy.dstOffset = InstanceLocation.GetBufferOffset();
        BufferCopy.size      = uint64(OutCount) * sizeof(VkAccelerationStructureInstanceKHR);

        CmdContext.GetCommandBuffer()->CopyBuffer(UploadLocation.GetBackingBuffer(), InstanceLocation.GetBackingBuffer(), 1, &BufferCopy);
    }

    VkAccelerationStructureGeometryKHR AccelerationStructureGeometry = {};
    AccelerationStructureGeometry.sType                                 = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    AccelerationStructureGeometry.geometryType                          = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    AccelerationStructureGeometry.flags                                 = VK_GEOMETRY_OPAQUE_BIT_KHR;
    AccelerationStructureGeometry.geometry.instances.sType              = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    AccelerationStructureGeometry.geometry.instances.arrayOfPointers    = VK_FALSE;
    AccelerationStructureGeometry.geometry.instances.data.deviceAddress = InstanceLocation.GetDeviceAddress();

    VkBuildAccelerationStructureModeKHR BuildMode = (BuildDesc.bUpdate && VULKAN_CHECK_HANDLE(AccelerationStructure))
        ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR
        : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;

    VkAccelerationStructureBuildGeometryInfoKHR BuildGeometryInfo = {};
    BuildGeometryInfo.sType         = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    BuildGeometryInfo.type          = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    BuildGeometryInfo.flags         = VulkanRHI::ConvertAccelerationStructureBuildFlags(GetFlags());
    BuildGeometryInfo.mode          = BuildMode;
    BuildGeometryInfo.geometryCount = 1;
    BuildGeometryInfo.pGeometries   = &AccelerationStructureGeometry;

    VkAccelerationStructureBuildSizesInfoKHR BuildSizesInfo = {};
    BuildSizesInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;

    vkGetAccelerationStructureBuildSizesKHR(
        GetDevice()->GetVkDevice(), 
        VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, 
        &BuildGeometryInfo, 
        &OutCount, 
        &BuildSizesInfo);

    const VkMemoryPropertyFlags DeviceMemoryProperties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const VkBufferUsageFlags    SceneUsage             = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    const VkBufferUsageFlags    ScratchUsage           = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

    const bool bRecreated = !VULKAN_CHECK_HANDLE(AccelerationStructure) || SceneLocation.GetSize() < BuildSizesInfo.accelerationStructureSize;
    if (bRecreated)
    {
        if (VULKAN_CHECK_HANDLE(AccelerationStructure))
        {
            VULKAN_INFO("Re-creating scene AccelerationStructure (%llu -> %llu bytes, %u instances)",
                static_cast<unsigned long long>(SceneLocation.GetSize()), static_cast<unsigned long long>(BuildSizesInfo.accelerationStructureSize), OutCount);

            // Frames that are still in flight may trace against the old structure
            FVulkanDeviceRHI::DeferDeletion(AccelerationStructure);
            AccelerationStructure = VK_NULL_HANDLE;
            SceneLocation.ReleaseMemory();
        }

        if (!MemoryManager.AllocateBufferMemory(DeviceMemoryProperties, SceneUsage, AllocateFlags, BuildSizesInfo.accelerationStructureSize, 256, SceneLocation))
        {
            VULKAN_ERROR_CRITICAL("Failed to allocate scene buffer memory");
            return false;
        }

        VkAccelerationStructureCreateInfoKHR CreateInfo = {};
        CreateInfo.sType  = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
        CreateInfo.buffer = SceneLocation.GetBackingBuffer();
        CreateInfo.offset = SceneLocation.GetBufferOffset();
        CreateInfo.size   = BuildSizesInfo.accelerationStructureSize;
        CreateInfo.type   = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;

        VkResult Result = vkCreateAccelerationStructureKHR(GetDevice()->GetVkDevice(), &CreateInfo, nullptr, &AccelerationStructure);
        if (VULKAN_FAILED(Result))
        {
            VULKAN_ERROR_CRITICAL("Failed to create scene AccelerationStructure");
            return false;
        }

        BuildMode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        BuildGeometryInfo.mode = BuildMode;
    }

    const VkDeviceSize RequiredScratchSize = Math::Max<VkDeviceSize>(BuildSizesInfo.buildScratchSize, BuildSizesInfo.updateScratchSize);
    if (ScratchLocation.GetSize() < RequiredScratchSize || !ScratchLocation.IsValid())
    {
        ScratchLocation.ReleaseMemory();
        if (!MemoryManager.AllocateBufferMemory(DeviceMemoryProperties, ScratchUsage, AllocateFlags, RequiredScratchSize, 256, ScratchLocation))
        {
            VULKAN_ERROR_CRITICAL("Failed to allocate scene scratch-buffer memory");
            return false;
        }
    }

    VulkanUpdateAccelerationStructureMemoryStat(TrackedAccelerationStructureMemory, SceneLocation.GetSize() + ScratchLocation.GetSize() + InstanceLocation.GetSize());

    BuildGeometryInfo.dstAccelerationStructure  = AccelerationStructure;
    BuildGeometryInfo.scratchData.deviceAddress = ScratchLocation.GetDeviceAddress();

    if (BuildMode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR)
    {
        BuildGeometryInfo.srcAccelerationStructure = AccelerationStructure;
    }

    VkAccelerationStructureBuildRangeInfoKHR BuildRangeInfo = {};
    BuildRangeInfo.primitiveCount  = OutCount;
    BuildRangeInfo.primitiveOffset = 0;
    BuildRangeInfo.firstVertex     = 0;
    BuildRangeInfo.transformOffset = 0;

    VkAccelerationStructureBuildRangeInfoKHR* BuildRangeInfos[] = { &BuildRangeInfo };

    CmdContext.AddAccelerationStructureBuildInputBarrier();
    CmdContext.GetBarrierBatcher().FlushBarriers(CmdContext.GetCommandBuffer());

    CmdContext.GetCommandBuffer()->BuildAccelerationStructures(1, &BuildGeometryInfo, BuildRangeInfos);

    STAT_ADD(STAT_RHI_AccelerationStructureBuilds, 1);

    if (BuildMode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR)
    {
        STAT_ADD_FRAME(STAT_Vulkan_TLASUpdates, 1);
    }
    else
    {
        STAT_ADD_FRAME(STAT_Vulkan_TLASBuilds, 1);
    }

    VkAccelerationStructureDeviceAddressInfoKHR AddressInfo = {};
    AddressInfo.sType                 = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
    AddressInfo.accelerationStructure = AccelerationStructure;

    DeviceAddress = vkGetAccelerationStructureDeviceAddressKHR(GetDevice()->GetVkDevice(), &AddressInfo);

    if (!View)
    {
        View = new FVulkanShaderResourceViewRHI(GetDevice(), this, FRHIShaderResourceViewDesc::CreateAccelerationStructure());
        if (!View->Initialize(this, FRHIShaderResourceViewDesc::CreateAccelerationStructure()))
        {
            VULKAN_ERROR_CRITICAL("Failed to create scene acceleration-structure view");
            return false;
        }
    }
    else if (bRecreated)
    {
        if (!View->InitializeAccelerationStructureView(AccelerationStructure))
        {
            VULKAN_ERROR_CRITICAL("Failed to update scene acceleration-structure view");
            return false;
        }
    }

    Instances.Reset(BuildDesc.Instances, NumInstances);
    return true;
}

FVulkanOpacityMicromapRHI::FVulkanOpacityMicromapRHI(FVulkanDevice* InDevice, const FRHIOpacityMicromapDesc& InDesc)
    : FRHIOpacityMicromap(InDesc)
    , FVulkanAccelerationStructure(InDevice)
    , MicromapDesc(InDesc)
    , MicromapLocation(InDevice)
    , ScratchLocation(InDevice)
    , TrackedMicromapMemory(0)
#if VULKAN_STORE_DEBUG_NAMES
    , DebugName()
#endif
{
    STAT_ADD(STAT_RHI_OpacityMicromapCount, 1);
}

FVulkanOpacityMicromapRHI::~FVulkanOpacityMicromapRHI()
{
    if (VULKAN_CHECK_HANDLE(AccelerationStructure))
    {
        vkDestroyAccelerationStructureKHR(GetDevice()->GetVkDevice(), AccelerationStructure, nullptr);
        AccelerationStructure = VK_NULL_HANDLE;
    }

    STAT_SUBTRACT(STAT_RHI_OpacityMicromapCount, 1);
    VulkanUpdateOpacityMicromapMemoryStat(TrackedMicromapMemory, 0);
}

void* FVulkanOpacityMicromapRHI::GetRHINativeResource() const
{
    return reinterpret_cast<void*>(AccelerationStructure);
}

void FVulkanOpacityMicromapRHI::SetDebugName(const FString& InName)
{
    if (VULKAN_CHECK_HANDLE(AccelerationStructure))
    {
        VulkanSetObjectName(GetDevice()->GetVkDevice(), InName.Data(), AccelerationStructure, VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR);
    }

#if VULKAN_STORE_DEBUG_NAMES
    DebugName = InName;
#endif
}

void FVulkanOpacityMicromapRHI::GetDebugName(FString& OutDebugName) const
{
#if VULKAN_STORE_DEBUG_NAMES
    OutDebugName = DebugName;
#else
    OutDebugName.Clear();
#endif
}

bool FVulkanOpacityMicromapRHI::AllocateMicromapStorage(uint64 Size)
{
#if VK_KHR_opacity_micromap && VK_KHR_device_address_commands
    if (!vkCreateAccelerationStructure2KHR || Size == 0)
    {
        VULKAN_ERROR_CRITICAL("vkCreateAccelerationStructure2KHR is unavailable, so no opacity micromap can be created");
        return false;
    }

    if (VULKAN_CHECK_HANDLE(AccelerationStructure))
    {
        FVulkanDeviceRHI::DeferDeletion(AccelerationStructure);
        AccelerationStructure = VK_NULL_HANDLE;
        DeviceAddress         = 0;
    }

    MicromapLocation.ReleaseMemory();

    const VkMemoryAllocateFlags AllocateFlags    = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    const VkMemoryPropertyFlags MemoryProperties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const VkBufferUsageFlags    MicromapUsage    = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

    if (!GetDevice()->GetMemoryManager().AllocateBufferMemory(MemoryProperties, MicromapUsage, AllocateFlags, Size, 256, MicromapLocation))
    {
        VULKAN_ERROR_CRITICAL("Failed to allocate opacity micromap memory");
        return false;
    }

    VkAccelerationStructureCreateInfo2KHR CreateInfo = {};
    CreateInfo.sType                = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_2_KHR;
    CreateInfo.addressRange.address = MicromapLocation.GetDeviceAddress();
    CreateInfo.addressRange.size    = Size;
    CreateInfo.type                 = VK_ACCELERATION_STRUCTURE_TYPE_OPACITY_MICROMAP_KHR;

    if (VULKAN_FAILED(vkCreateAccelerationStructure2KHR(GetDevice()->GetVkDevice(), &CreateInfo, nullptr, &AccelerationStructure)))
    {
        VULKAN_ERROR_CRITICAL("Failed to create opacity micromap");
        return false;
    }

    DeviceAddress = MicromapLocation.GetDeviceAddress();
    VulkanUpdateOpacityMicromapMemoryStat(TrackedMicromapMemory, MicromapLocation.GetSize());
    return true;
#else
    UNREFERENCED_VARIABLE(Size);
    return false;
#endif
}

bool FVulkanOpacityMicromapRHI::Build(FVulkanCommandContext& CmdContext, const FRHIOpacityMicromapBuildDesc& BuildDesc)
{
#if VK_KHR_opacity_micromap && VK_KHR_device_address_commands
    FVulkanBufferRHI* DescriptorBuffer = FVulkanDeviceRHI::ResourceCast(BuildDesc.OMMDescriptorBuffer);
    FVulkanBufferRHI* DataBuffer       = BuildDesc.OpacityMicroTriangleDataBuffer ? FVulkanDeviceRHI::ResourceCast(BuildDesc.OpacityMicroTriangleDataBuffer) : DescriptorBuffer;
    if (!DescriptorBuffer || !DataBuffer || BuildDesc.NumOpacityMicromaps == 0)
    {
        VULKAN_ERROR("An opacity micromap build needs its descriptor and data buffers and at least one micromap");
        return false;
    }

    TArray<VkMicromapUsageKHR> UsageCounts;
    if (BuildDesc.HistogramEntries.IsEmpty())
    {
        VkMicromapUsageKHR& Usage = UsageCounts.Emplace();
        Usage.count            = BuildDesc.NumOpacityMicromaps;
        Usage.subdivisionLevel = MicromapDesc.SubdivisionLevel;
        Usage.format           = ConvertOpacityMicromapFormat(MicromapDesc.Format);
    }
    else
    {
        for (const FRHIOpacityMicromapHistogramEntry& Entry : BuildDesc.HistogramEntries)
        {
            VkMicromapUsageKHR& Usage = UsageCounts.Emplace();
            Usage.count            = Entry.Count;
            Usage.subdivisionLevel = Entry.SubdivisionLevel;
            Usage.format           = ConvertOpacityMicromapFormat(Entry.Format);
        }
    }

    VkAccelerationStructureGeometryMicromapDataKHR MicromapData = {};
    MicromapData.sType               = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_MICROMAP_DATA_KHR;
    MicromapData.usageCountsCount    = static_cast<uint32>(UsageCounts.Size());
    MicromapData.pUsageCounts        = UsageCounts.Data();
    MicromapData.data                = DataBuffer->GetDeviceAddress() + BuildDesc.OpacityMicroTriangleDataBufferOffset;
    MicromapData.triangleArray       = DescriptorBuffer->GetDeviceAddress() + BuildDesc.OMMDescriptorBufferOffset;
    MicromapData.triangleArrayStride = BuildDesc.OMMDescriptorStrideInBytes != 0 ? BuildDesc.OMMDescriptorStrideInBytes : sizeof(VkMicromapTriangleKHR);

    VkAccelerationStructureGeometryKHR Geometry = {};
    Geometry.sType        = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    Geometry.pNext        = &MicromapData;
    Geometry.geometryType = VK_GEOMETRY_TYPE_MICROMAP_KHR;

    const VkBuildAccelerationStructureFlagsKHR AllowedFlags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;

    VkAccelerationStructureBuildGeometryInfoKHR BuildInfo = {};
    BuildInfo.sType         = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    BuildInfo.type          = VK_ACCELERATION_STRUCTURE_TYPE_OPACITY_MICROMAP_KHR;
    BuildInfo.flags         = VulkanRHI::ConvertAccelerationStructureBuildFlags(GetFlags()) & AllowedFlags;
    BuildInfo.mode          = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    BuildInfo.geometryCount = 1;
    BuildInfo.pGeometries   = &Geometry;

    VkAccelerationStructureBuildSizesInfoKHR SizesInfo = {};
    SizesInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;

    vkGetAccelerationStructureBuildSizesKHR(GetDevice()->GetVkDevice(), VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &BuildInfo, nullptr, &SizesInfo);

    ScratchLocation.ReleaseMemory();
    if (!AllocateMicromapStorage(SizesInfo.accelerationStructureSize))
    {
        return false;
    }

    const VkMemoryAllocateFlags AllocateFlags    = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    const VkMemoryPropertyFlags MemoryProperties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const VkBufferUsageFlags    ScratchUsage     = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

    if (!GetDevice()->GetMemoryManager().AllocateBufferMemory(MemoryProperties, ScratchUsage, AllocateFlags, SizesInfo.buildScratchSize, 256, ScratchLocation))
    {
        VULKAN_ERROR_CRITICAL("Failed to allocate opacity micromap scratch memory");
        return false;
    }

    BuildInfo.dstAccelerationStructure  = AccelerationStructure;
    BuildInfo.scratchData.deviceAddress = ScratchLocation.GetDeviceAddress();

    const VkAccelerationStructureBuildRangeInfoKHR* BuildRangeInfos[] = { nullptr };

    const ERHIResourceState BuildInputAccess = ERHIResourceState::NonPixelShaderResource | ERHIResourceState::RayTracingAccelerationStructure;
    CmdContext.RequireBufferState(DescriptorBuffer, BuildInputAccess);
    if (DataBuffer != DescriptorBuffer)
    {
        CmdContext.RequireBufferState(DataBuffer, BuildInputAccess);
    }

    CmdContext.AddAccelerationStructureBuildInputBarrier();
    CmdContext.GetBarrierBatcher().FlushBarriers(CmdContext.GetCommandBuffer());

    CmdContext.GetCommandBuffer()->BuildAccelerationStructures(1, &BuildInfo, BuildRangeInfos);
    STAT_ADD_FRAME(STAT_Vulkan_OpacityMicromapBuilds, 1);

    CmdContext.AddAccelerationStructureBarrier();

    ScratchLocation.ReleaseMemory();
    return true;
#else
    UNREFERENCED_VARIABLE(CmdContext);
    UNREFERENCED_VARIABLE(BuildDesc);
    return false;
#endif
}

bool FVulkanOpacityMicromapRHI::BuildSerialized(FVulkanCommandContext& CmdContext, const void* SerializedData, uint64 SerializedSizeInBytes)
{
    static constexpr uint64 DeserializedSizeOffset = 2 * VK_UUID_SIZE + sizeof(uint64);

    if (!SerializedData || SerializedSizeInBytes < DeserializedSizeOffset + sizeof(uint64))
    {
        return false;
    }

    uint64 DeserializedSize = 0;
    Memory::Memcpy(&DeserializedSize, static_cast<const uint8*>(SerializedData) + DeserializedSizeOffset, sizeof(uint64));

    if (!AllocateMicromapStorage(DeserializedSize))
    {
        return false;
    }

    const FRHIBufferDesc UploadDesc(EBufferFlags::Default | EBufferFlags::CopySource | EBufferFlags::AccelerationStructure, 0, SerializedSizeInBytes);
    FRHIBufferRef Upload = FVulkanDeviceRHI::Get()->CreateBuffer(UploadDesc, ERHIResourceState::CopySource, SerializedData);
    if (!Upload)
    {
        return false;
    }

    CmdContext.DeserializeAccelerationStructure(this, Upload.Get(), 0);
    return true;
}

FVulkanClusterAccelerationStructureRHI::FVulkanClusterAccelerationStructureRHI(FVulkanDevice* InDevice, const FRHIClusterAccelerationStructureDesc& InDesc)
    : FRHIClusterAccelerationStructure(InDesc)
    , FVulkanAccelerationStructure(InDevice)
    , ClusterDesc(InDesc)
    , ResultLocation(InDevice)
{
}

FVulkanClusterAccelerationStructureRHI::~FVulkanClusterAccelerationStructureRHI()
{
    ResultLocation.ReleaseMemory();
}

void* FVulkanClusterAccelerationStructureRHI::GetRHINativeResource() const
{
    return reinterpret_cast<void*>(ResultLocation.GetBackingBuffer());
}

void FVulkanClusterAccelerationStructureRHI::SetDebugName(const FString& InName)
{
#if VULKAN_STORE_DEBUG_NAMES
    DebugName = InName;
#else
    UNREFERENCED_VARIABLE(InName);
#endif
}

void FVulkanClusterAccelerationStructureRHI::GetDebugName(FString& OutDebugName) const
{
#if VULKAN_STORE_DEBUG_NAMES
    OutDebugName = DebugName;
#else
    OutDebugName.Clear();
#endif
}

bool FVulkanClusterAccelerationStructureRHI::Initialize()
{
#if VK_NV_cluster_acceleration_structure
    if (!vkGetClusterAccelerationStructureBuildSizesNV)
    {
        VULKAN_ERROR_CRITICAL("Cluster acceleration-structure extension functions are not available");
        return false;
    }

    FVulkanClusterInputScratch Scratch = {};
    Scratch.TriangleClusters.sType                         = VK_STRUCTURE_TYPE_CLUSTER_ACCELERATION_STRUCTURE_TRIANGLE_CLUSTER_INPUT_NV;
    Scratch.TriangleClusters.vertexFormat                  = VK_FORMAT_R32G32B32_SFLOAT;
    Scratch.TriangleClusters.maxGeometryIndexValue         = ClusterDesc.ClusterLimits.MaxGeometryIndex;
    Scratch.TriangleClusters.maxClusterUniqueGeometryCount = 1;
    Scratch.TriangleClusters.maxClusterTriangleCount       = ClusterDesc.ClusterLimits.MaxTrianglesPerCluster;
    Scratch.TriangleClusters.maxClusterVertexCount         = ClusterDesc.ClusterLimits.MaxVerticesPerCluster;
    Scratch.TriangleClusters.maxTotalTriangleCount         = ClusterDesc.ClusterLimits.MaxTrianglesPerCluster * ClusterDesc.ClusterLimits.MaxClusterCount;
    Scratch.TriangleClusters.maxTotalVertexCount           = ClusterDesc.ClusterLimits.MaxVerticesPerCluster * ClusterDesc.ClusterLimits.MaxClusterCount;
    Scratch.TriangleClusters.minPositionTruncateBitCount   = 0;

    VkClusterAccelerationStructureInputInfoNV InputInfo = {};
    InputInfo.sType                         = VK_STRUCTURE_TYPE_CLUSTER_ACCELERATION_STRUCTURE_INPUT_INFO_NV;
    InputInfo.maxAccelerationStructureCount = Math::Max<uint32>(ClusterDesc.ClusterLimits.MaxClusterCount, 1u);
    InputInfo.flags                         = VulkanRHI::ConvertAccelerationStructureBuildFlags(ClusterDesc.Flags);
    InputInfo.opType                        = VK_CLUSTER_ACCELERATION_STRUCTURE_OP_TYPE_BUILD_TRIANGLE_CLUSTER_NV;
    InputInfo.opInput.pTriangleClusters     = &Scratch.TriangleClusters;

    VkAccelerationStructureBuildSizesInfoKHR SizesInfo = {};
    SizesInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;

    vkGetClusterAccelerationStructureBuildSizesNV(GetDevice()->GetVkDevice(), &InputInfo, &SizesInfo);

    const VkDeviceSize          ResultSize       = Math::Max<VkDeviceSize>(SizesInfo.accelerationStructureSize, 1);
    const VkMemoryAllocateFlags AllocateFlags    = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    const VkMemoryPropertyFlags MemoryProperties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const VkBufferUsageFlags    Usage            = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

    if (!GetDevice()->GetMemoryManager().AllocateBufferMemory(MemoryProperties, Usage, AllocateFlags, ResultSize, 256, ResultLocation))
    {
        VULKAN_ERROR_CRITICAL("Failed to allocate cluster acceleration-structure memory");
        return false;
    }

    DeviceAddress = ResultLocation.GetDeviceAddress();
    return true;
#else
    return false;
#endif
}

FVulkanClusterTemplateRHI::FVulkanClusterTemplateRHI(FVulkanDevice* InDevice, const FRHIClusterTemplateDesc& InDesc)
    : FRHIClusterTemplate(InDesc)
    , FVulkanDeviceChild(InDevice)
    , ClusterTemplateDesc(InDesc)
    , ResultLocation(InDevice)
{
}

FVulkanClusterTemplateRHI::~FVulkanClusterTemplateRHI()
{
    ResultLocation.ReleaseMemory();
}

void* FVulkanClusterTemplateRHI::GetRHINativeResource() const
{
    return reinterpret_cast<void*>(ResultLocation.GetBackingBuffer());
}

bool FVulkanClusterTemplateRHI::Initialize()
{
#if VK_NV_cluster_acceleration_structure
    if (!vkGetClusterAccelerationStructureBuildSizesNV)
    {
        VULKAN_ERROR_CRITICAL("Cluster acceleration-structure extension functions are not available");
        return false;
    }

    FVulkanClusterInputScratch Scratch = {};
    Scratch.TriangleClusters.sType                         = VK_STRUCTURE_TYPE_CLUSTER_ACCELERATION_STRUCTURE_TRIANGLE_CLUSTER_INPUT_NV;
    Scratch.TriangleClusters.vertexFormat                  = VK_FORMAT_R32G32B32_SFLOAT;
    Scratch.TriangleClusters.maxGeometryIndexValue         = ClusterTemplateDesc.ClusterLimits.MaxGeometryIndex;
    Scratch.TriangleClusters.maxClusterUniqueGeometryCount = 1;
    Scratch.TriangleClusters.maxClusterTriangleCount       = ClusterTemplateDesc.ClusterLimits.MaxTrianglesPerCluster;
    Scratch.TriangleClusters.maxClusterVertexCount         = ClusterTemplateDesc.ClusterLimits.MaxVerticesPerCluster;
    Scratch.TriangleClusters.maxTotalTriangleCount         = ClusterTemplateDesc.ClusterLimits.MaxTrianglesPerCluster * ClusterTemplateDesc.ClusterLimits.MaxClusterCount;
    Scratch.TriangleClusters.maxTotalVertexCount           = ClusterTemplateDesc.ClusterLimits.MaxVerticesPerCluster * ClusterTemplateDesc.ClusterLimits.MaxClusterCount;
    Scratch.TriangleClusters.minPositionTruncateBitCount   = 0;

    VkClusterAccelerationStructureInputInfoNV InputInfo = {};
    InputInfo.sType                         = VK_STRUCTURE_TYPE_CLUSTER_ACCELERATION_STRUCTURE_INPUT_INFO_NV;
    InputInfo.maxAccelerationStructureCount = Math::Max<uint32>(ClusterTemplateDesc.ClusterLimits.MaxClusterCount, 1u);
    InputInfo.flags                         = VulkanRHI::ConvertAccelerationStructureBuildFlags(ClusterTemplateDesc.Flags);
    InputInfo.opType                        = VK_CLUSTER_ACCELERATION_STRUCTURE_OP_TYPE_BUILD_TRIANGLE_CLUSTER_TEMPLATE_NV;
    InputInfo.opInput.pTriangleClusters     = &Scratch.TriangleClusters;

    VkAccelerationStructureBuildSizesInfoKHR SizesInfo = {};
    SizesInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;

    vkGetClusterAccelerationStructureBuildSizesNV(GetDevice()->GetVkDevice(), &InputInfo, &SizesInfo);

    const VkDeviceSize          ResultSize       = Math::Max<VkDeviceSize>(SizesInfo.accelerationStructureSize, 1);
    const VkMemoryAllocateFlags AllocateFlags    = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    const VkMemoryPropertyFlags MemoryProperties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const VkBufferUsageFlags    Usage            = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

    if (!GetDevice()->GetMemoryManager().AllocateBufferMemory(MemoryProperties, Usage, AllocateFlags, ResultSize, 256, ResultLocation))
    {
        VULKAN_ERROR_CRITICAL("Failed to allocate cluster-template memory");
        return false;
    }

    return true;
#else
    return false;
#endif
}

FVulkanPartitionedSceneAccelerationStructureRHI::FVulkanPartitionedSceneAccelerationStructureRHI(FVulkanDevice* InDevice, const FRHIRayTracingAccelerationStructurePartitionedSceneInputs& InInputs)
    : FRHIPartitionedSceneAccelerationStructure(InInputs.Flags)
    , FVulkanAccelerationStructure(InDevice)
    , SceneInputs(InInputs)
    , ResultLocation(InDevice)
    , View(nullptr)
{
}

FVulkanPartitionedSceneAccelerationStructureRHI::~FVulkanPartitionedSceneAccelerationStructureRHI()
{
    ResultLocation.ReleaseMemory();
}

void* FVulkanPartitionedSceneAccelerationStructureRHI::GetRHINativeResource() const
{
    return reinterpret_cast<void*>(ResultLocation.GetBackingBuffer());
}

FRHIShaderResourceView* FVulkanPartitionedSceneAccelerationStructureRHI::GetShaderResourceView() const
{
    return View.Get();
}

FRHIDescriptorHandle FVulkanPartitionedSceneAccelerationStructureRHI::GetBindlessHandle() const
{
    return View ? View->GetBindlessHandle() : FRHIDescriptorHandle();
}

void FVulkanPartitionedSceneAccelerationStructureRHI::SetDebugName(const FString& InName)
{
#if VULKAN_STORE_DEBUG_NAMES
    DebugName = InName;
#else
    UNREFERENCED_VARIABLE(InName);
#endif
}

void FVulkanPartitionedSceneAccelerationStructureRHI::GetDebugName(FString& OutDebugName) const
{
#if VULKAN_STORE_DEBUG_NAMES
    OutDebugName = DebugName;
#else
    OutDebugName.Clear();
#endif
}

bool FVulkanPartitionedSceneAccelerationStructureRHI::Initialize()
{
#if VK_NV_partitioned_acceleration_structure
    if (!vkGetPartitionedAccelerationStructuresBuildSizesNV)
    {
        VULKAN_ERROR_CRITICAL("Partitioned acceleration-structure extension functions are not available");
        return false;
    }

    VkPartitionedAccelerationStructureInstancesInputNV InstancesInput = {};
    InstancesInput.sType                             = VK_STRUCTURE_TYPE_PARTITIONED_ACCELERATION_STRUCTURE_INSTANCES_INPUT_NV;
    InstancesInput.flags                             = VulkanRHI::ConvertAccelerationStructureBuildFlags(SceneInputs.Flags);
    InstancesInput.instanceCount                     = SceneInputs.MaxInstanceCount;
    InstancesInput.maxInstancePerPartitionCount      = SceneInputs.MaxInstanceCount;
    InstancesInput.partitionCount                    = SceneInputs.MaxPartitionCount;
    InstancesInput.maxInstanceInGlobalPartitionCount = SceneInputs.MaxInstanceCount;

    VkAccelerationStructureBuildSizesInfoKHR SizesInfo = {};
    SizesInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    
    vkGetPartitionedAccelerationStructuresBuildSizesNV(GetDevice()->GetVkDevice(), &InstancesInput, &SizesInfo);

    const VkDeviceSize          ResultSize       = Math::Max<VkDeviceSize>(SizesInfo.accelerationStructureSize, 1);
    const VkMemoryAllocateFlags AllocateFlags    = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    const VkMemoryPropertyFlags MemoryProperties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const VkBufferUsageFlags    Usage            = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

    if (!GetDevice()->GetMemoryManager().AllocateBufferMemory(MemoryProperties, Usage, AllocateFlags, ResultSize, 256, ResultLocation))
    {
        VULKAN_ERROR_CRITICAL("Failed to allocate partitioned scene acceleration-structure memory");
        return false;
    }

    DeviceAddress = ResultLocation.GetDeviceAddress();
    return true;
#else
    return false;
#endif
}
