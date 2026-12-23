#include "OpacityMicromapBakerTool.h"
#include <LaunchProgram/ProgramEntry.h>
#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetRegistry.h>
#include <AssetCore/ContentMounts.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/MeshAsset.h>
#include <AssetCore/TextureAsset.h>
#include <AssetCore/TextureDecoding.h>
#include <Core/Containers/BitArray.h>
#include <Core/Containers/Map.h>
#include <Core/Containers/UniquePtr.h>
#include <Core/Filesystem/File.h>
#include <Core/Misc/ConsoleManager.h>
#include <Core/Misc/OutputDeviceManager.h>
#include <Core/Misc/Paths.h>
#include <Core/Time/ElapsedTime.h>
#include <RHI/RHI.h>
#include <RendererCore/MaterialSampler.h>
#include <RendererCore/TextureResourceData.h>
#include <RendererCore/RayTracing/AccelerationStructureCacheBackend.h>
#include <RendererCore/RayTracing/OpacityMicromapBakeInputs.h>
#include <RendererCore/RayTracing/OpacityMicromapCPUBaker.h>

// The folder FRayTracingStructureCache keeps its entries in, under the engine's and the project's Cache folders
static constexpr const CHAR_T* CACHE_FOLDER_NAME = TEXT("/RayTracing");

struct FSettingOption
{
    const CHAR_T* Name;
    const CHAR_T* Variable;
};

static constexpr FSettingOption SETTING_OPTIONS[] =
{
    { TEXT("MaxSubdivisionLevel"),    TEXT("Renderer.RayTracing.OpacityMicromaps.MaxSubdivisionLevel") },
    { TEXT("TexelsPerMicroTriangle"), TEXT("Renderer.RayTracing.OpacityMicromaps.TexelsPerMicroTriangle") },
    { TEXT("MaxSizeKB"),              TEXT("Renderer.RayTracing.OpacityMicromaps.MaxSizeKB") },
    { TEXT("States"),                 TEXT("Renderer.RayTracing.OpacityMicromaps.States") },
    { TEXT("UnknownPromotion"),       TEXT("Renderer.RayTracing.OpacityMicromaps.UnknownPromotion") },
    { TEXT("BakeMode"),               TEXT("Renderer.RayTracing.OpacityMicromaps.BakeMode") },
};

// The top mip of a texture masks read, read and decoded once however many of a mesh's sub-meshes use it
struct FMaskTexture
{
    FString           Path;
    FTextureAssetData Data;
    uint64            ContentHash = 0;
    EFormat           Format      = EFormat::Unknown;
    bool              bUsed       = false;
    TArray<float>     Channels[4];
    FRHITextureRef    GPUTexture;
};

// A masked sub-mesh to bake
struct FSubMeshBake
{
    int32                        SubMeshIndex = 0;
    uint64                       InputsHash   = 0;
    FOpacityMicromapBakeMaskDesc Mask;
    FMaskTexture*                Texture = nullptr;
};

struct FBakeTotals
{
    int32  NumMeshes         = 0;
    int32  NumSubMeshes      = 0;
    int32  NumSkipped        = 0;
    int32  NumFailed         = 0;
    int32  NumEntries        = 0;
    uint64 DataSizeInBytes   = 0;
    uint64 NumMicroTriangles = 0;
    uint64 NumUnknown        = 0;
    int32  NumVerifyFailed   = 0;
};

// As TextureAssetLoader::GetRHIFormat, the format the engine creates the texture in, which sets the bake's margin
static EFormat GetRHIFormat(ETextureFormat Format, bool bSRGB)
{
    switch (Format)
    {
        case ETextureFormat::R8_UNorm:           return EFormat::R8_Unorm;
        case ETextureFormat::R8G8B8A8_UNorm:     return bSRGB ? EFormat::R8G8B8A8_Unorm_SRGB : EFormat::R8G8B8A8_Unorm;
        case ETextureFormat::R16G16B16A16_Float: return EFormat::R16G16B16A16_Float;
        case ETextureFormat::BC4_UNorm:          return EFormat::BC4_UNorm;
        case ETextureFormat::BC5_UNorm:          return EFormat::BC5_UNorm;
        case ETextureFormat::BC6H_UF16:          return EFormat::BC6H_UF16;
        case ETextureFormat::BC7_UNorm:          return bSRGB ? EFormat::BC7_UNorm_SRGB : EFormat::BC7_UNorm;
        case ETextureFormat::BC1_UNorm:          return bSRGB ? EFormat::BC1_UNorm_SRGB : EFormat::BC1_UNorm;
        case ETextureFormat::BC2_UNorm:          return bSRGB ? EFormat::BC2_UNorm_SRGB : EFormat::BC2_UNorm;
        case ETextureFormat::BC3_UNorm:          return bSRGB ? EFormat::BC3_UNorm_SRGB : EFormat::BC3_UNorm;
        default:                                 return EFormat::Unknown;
    }
}

static bool ReadAssetData(const FAssetRegistry& Registry, const FAssetData& Asset, TArray64<uint8>& OutPayload, uint64& OutContentHash, FString& OutError)
{
    FString DiskPath;
    if (!Registry.GetMounts().ToDiskPath(Asset.Path, DiskPath))
    {
        OutError = FString::Printf(TEXT("'%s' isn't under a mounted folder"), *Asset.Path);
        return false;
    }

    FAssetFileReader Reader;
    if (!Reader.Open(DiskPath, OutError) || !Reader.ReadChunk(AssetChunk::Data, OutPayload, OutError))
    {
        return false;
    }

    OutContentHash = FAssetFile::GetContentHash(*Reader.FindChunk(AssetChunk::Data));
    return true;
}

static FMaskTexture* FindOrReadTexture(const FAssetRegistry& Registry, const FAssetRef& Ref, TMap<FGuid, TUniquePtr<FMaskTexture>>& Textures)
{
    if (TUniquePtr<FMaskTexture>* Existing = Textures.Find(Ref.GetGuid()))
    {
        if (*Existing)
        {
            (*Existing)->bUsed = true;
        }

        return Existing->Get();
    }

    TUniquePtr<FMaskTexture> Texture = MakeUniquePtr<FMaskTexture>();

    FString           Error;
    TArray64<uint8>   Payload;
    const FAssetData* Asset = Ref.Resolve(Registry, &Error);
    if (!Asset || Asset->Type != EAssetType::Texture || !ReadAssetData(Registry, *Asset, Payload, Texture->ContentHash, Error) || !TextureAssets::Read(Payload, Texture->Data, Error) ||
        Texture->Data.Mips.IsEmpty())
    {
        LOG_WARNING("[OpacityMicromapBaker] The texture %s can't be read, so its materials aren't masked: %s", *Ref.GetPath(), *Error);
        Texture.Reset();
    }
    else
    {
        Texture->Path   = Asset->Path;
        Texture->Format = GetRHIFormat(Texture->Data.Format, Texture->Data.bSRGB);
        Texture->bUsed  = true;
        Texture->Data.Mips.Resize(1);
    }

    FMaskTexture* Result = Texture.Get();
    Textures.Add(Ref.GetGuid(), ::Move(Texture));
    return Result;
}

// Frees the textures the last mesh baked didn't use, so a project's masks aren't all in memory at once
static void ReleaseUnusedTextures(TMap<FGuid, TUniquePtr<FMaskTexture>>& Textures)
{
    bool          bAnyUsed = false;
    TArray<FGuid> Unused;
    Textures.Foreach([&](const FGuid& Guid, TUniquePtr<FMaskTexture>& Texture)
    {
        if (Texture && !Texture->bUsed)
        {
            Unused.Add(Guid);
        }
        else if (Texture)
        {
            bAnyUsed       = true;
            Texture->bUsed = false;
        }
    });

    // A mesh without masks leaves the textures for the next
    if (!bAnyUsed)
    {
        return;
    }

    for (const FGuid& Guid : Unused)
    {
        Textures.Remove(Guid);
    }
}

// The mask of a material as the renderer sees it once MaterialAssetLoader has loaded it, its alpha test as FMaterial::HasAlphaMask decides
static bool GetMaskDesc(const FMaterialAssetData& Material, FMaskTexture* Texture, FOpacityMicromapBakeMaskDesc& OutMask)
{
    const FMaterialInfo&         Info  = Material.Info;
    const FMaterialTextureRoute& Route = Info.Routes[EMaterialScalar::Opacity];

    const bool bTranslucent = IsEnumFlagSet(Info.MaterialFlags, EMaterialFlags::Translucent);
    const bool bAlphaTest   = IsEnumFlagSet(Info.MaterialFlags, EMaterialFlags::EnableAlpha);

    // A missing base colour is the engine's white texture, which has no content hash
    const bool bRouteFed = Route.IsRouted() && (Texture || Route.Slot == EMaterialTextureSlot::BaseColor);

    const FRHISamplerStateDesc Sampler = MaterialSampler::GetDesc();

    OutMask = FOpacityMicromapBakeMaskDesc();
    OutMask.bAlphaMask             = bAlphaTest && bRouteFed && !bTranslucent;
    OutMask.TextureContentHash     = Texture ? Texture->ContentHash : 0;
    OutMask.Slot                   = static_cast<uint32>(Route.Slot);
    OutMask.Channel                = static_cast<uint32>(Route.Channel);
    OutMask.bInvert                = Route.bInvert;
    OutMask.OpacityFactor          = Info.Opacity;
    OutMask.AddressU               = Sampler.AddressU;
    OutMask.AddressV               = Sampler.AddressV;
    OutMask.Filter                 = Sampler.Filter;
    OutMask.MaxSubdivisionLevel    = Info.OpacityMicromapMaxSubdivisionLevel;
    OutMask.TexelsPerMicroTriangle = Info.OpacityMicromapTexelsPerMicroTriangle;
    return OutMask.bAlphaMask;
}

static const TArray<float>* GetChannel(FMaskTexture& Texture, uint32 Channel)
{
    TArray<float>& Values = Texture.Channels[Channel & 3u];
    if (Values.IsEmpty() && !TextureDecoding::DecodeChannel(Texture.Data, 0, Channel, Values))
    {
        LOG_WARNING("[OpacityMicromapBaker] The top mip of %s can't be decoded", *Texture.Path);
        return nullptr;
    }

    return &Values;
}

static const FRHITextureRef& GetGPUTexture(FMaskTexture& Texture)
{
    if (!Texture.GPUTexture && Texture.Format != EFormat::Unknown)
    {
        const FTextureMip& Mip = Texture.Data.Mips[0];

        FTextureResourceData InitialData;
        InitialData.InitMipData(Mip.Data.Data(), TextureAssets::GetRowPitch(Texture.Data.Format, Mip.Width), Mip.Data.Size(), 0);

        const FRHITextureDesc Desc = FRHITextureDesc::CreateTexture2D(Texture.Format, Mip.Width, Mip.Height, 1, 1, ETextureUsageFlags::ShaderResourceTexture);
        Texture.GPUTexture = RHI::CreateTexture(Desc, ERHIResourceState::ShaderResource, &InitialData);
    }

    return Texture.GPUTexture;
}

// The state of one micro-triangle of a result, or of its whole triangle when the triangle has a special index
static uint8 GetMicroTriangleState(const FOpacityMicromapBakeResult& Result, int32 Triangle, uint32 MicroTriangle)
{
    const int32 Index = Result.Indices[Triangle];
    if (Index < 0)
    {
        return static_cast<uint8>(-Index - 1);
    }

    const FRHIOpacityMicromapTriangleDesc& Entry = Result.Entries[Index];
    if (static_cast<EOpacityMicromapFormat>(Entry.Format) == EOpacityMicromapFormat::OC1_2State)
    {
        return static_cast<uint8>((Result.Data[Entry.DataOffset + MicroTriangle / 8] >> (MicroTriangle % 8)) & 1u);
    }

    return static_cast<uint8>((Result.Data[Entry.DataOffset + MicroTriangle / 4] >> ((MicroTriangle % 4) * 2)) & 3u);
}

static bool AreIdentical(const FOpacityMicromapBakeResult& First, const FOpacityMicromapBakeResult& Second)
{
    return First.bBaked == Second.bBaked && First.Format == Second.Format && First.NumMicroTriangles == Second.NumMicroTriangles &&
        First.NumUnknownMicroTriangles == Second.NumUnknownMicroTriangles && First.Entries.Size() == Second.Entries.Size() &&
        First.Data.Size() == Second.Data.Size() && First.Indices.Size() == Second.Indices.Size() &&
        (First.Entries.IsEmpty() || Memory::Memcmp(First.Entries.Data(), Second.Entries.Data(), First.Entries.SizeInBytes()) == 0) &&
        (First.Data.IsEmpty() || Memory::Memcmp(First.Data.Data(), Second.Data.Data(), First.Data.Size()) == 0) &&
        (First.Indices.IsEmpty() || Memory::Memcmp(First.Indices.Data(), Second.Indices.Data(), First.Indices.SizeInBytes()) == 0);
}

// Micro-triangles Baked calls opaque or transparent where Truth doesn't agree, comparing triangles both bake at one level
static uint64 CountContradictions(const FOpacityMicromapBakeResult& Baked, const FOpacityMicromapBakeResult& Truth, uint64& OutNumKnown, int32& OutNumNotCompared)
{
    uint64 NumContradictions = 0;
    for (int32 Triangle = 0; Triangle < Baked.Indices.Size(); ++Triangle)
    {
        const int32 BakedIndex = Baked.Indices[Triangle];
        const int32 TruthIndex = Truth.Indices[Triangle];

        const int32 BakedLevel = BakedIndex >= 0 ? int32(Baked.Entries[BakedIndex].SubdivisionLevel) : -1;
        const int32 TruthLevel = TruthIndex >= 0 ? int32(Truth.Entries[TruthIndex].SubdivisionLevel) : -1;
        if (BakedLevel >= 0 && TruthLevel >= 0 && BakedLevel != TruthLevel)
        {
            ++OutNumNotCompared;
            continue;
        }

        const uint32 Level = uint32(Math::Max(Math::Max(BakedLevel, TruthLevel), 0));
        for (uint32 MicroTriangle = 0; MicroTriangle < (1u << (2 * Level)); ++MicroTriangle)
        {
            const uint8 BakedState = GetMicroTriangleState(Baked, Triangle, MicroTriangle);
            const uint8 TruthState = GetMicroTriangleState(Truth, Triangle, MicroTriangle);

            // Opaque and transparent are 1 and 0 in both formats
            const bool bKnown = BakedState < 2;
            OutNumKnown       += bKnown ? 1 : 0;
            NumContradictions += bKnown && TruthState != BakedState ? 1 : 0;
        }
    }

    return NumContradictions;
}

static FDiskAccelerationStructureCacheBackend* GetCache(const FString& MeshPath, TMap<FString, TUniquePtr<FDiskAccelerationStructureCacheBackend>>& Caches)
{
    const FString EngineCacheDir  = File::NormalizePath(Paths::GetEngineCacheDir() + CACHE_FOLDER_NAME);
    const FString ProjectCacheDir = File::NormalizePath(Paths::GetProjectCacheDir() + CACHE_FOLDER_NAME);

    const FString& Directory = MeshPath.StartsWith(FContentMounts::EngineRoot) ? EngineCacheDir : ProjectCacheDir;
    if (TUniquePtr<FDiskAccelerationStructureCacheBackend>* Existing = Caches.Find(Directory))
    {
        return Existing->Get();
    }

    // No size limit: the engine evicts down to its own limit when it opens the folder, and the tool keeps what it was asked to bake
    return Caches.Add(Directory, MakeUniquePtr<FDiskAccelerationStructureCacheBackend>(Directory, 0)).Get();
}

static void BakeMesh(const FAssetRegistry& Registry, const FAssetData& MeshAsset, const FOpacityMicromapBakerOptions& Options, const FOpacityMicromapBakeSettings& Settings,
    FOpacityMicromapBaker* GPUBaker, TMap<FGuid, TUniquePtr<FMaskTexture>>& Textures, TMap<FString, TUniquePtr<FDiskAccelerationStructureCacheBackend>>& Caches, FBakeTotals& Totals)
{
    FString         Error;
    TArray64<uint8> Payload;
    uint64          MeshContentHash = 0;
    FMeshAssetData  Mesh;
    if (!ReadAssetData(Registry, MeshAsset, Payload, MeshContentHash, Error) || !MeshAssets::Read(Payload, Mesh, Error))
    {
        LOG_ERROR("[OpacityMicromapBaker] %s can't be read: %s", *MeshAsset.Path, *Error);
        ++Totals.NumFailed;
        return;
    }

    // Masked sub-meshes, with what their bake reads
    TArray<FSubMeshBake> Bakes;
    for (int32 SubMeshIndex = 0; SubMeshIndex < Mesh.Mesh.SubMeshes.Size(); ++SubMeshIndex)
    {
        const int32 SlotIndex = Mesh.Mesh.SubMeshes[SubMeshIndex].MaterialIndex;
        if (!Mesh.MaterialSlots.IsValidIndex(SlotIndex) || !Mesh.MaterialSlots[SlotIndex].Material.IsSet())
        {
            continue;
        }

        FString            MaterialDiskPath;
        FMaterialAssetData Material;
        const FAssetData*  MaterialAsset = Mesh.MaterialSlots[SlotIndex].Material.Resolve(Registry, &Error);
        if (!MaterialAsset || !Registry.GetMounts().ToDiskPath(MaterialAsset->Path, MaterialDiskPath) || !MaterialAssets::LoadFromFile(MaterialDiskPath, Material, Error))
        {
            LOG_WARNING("[OpacityMicromapBaker] The material of %s's sub-mesh %d can't be read: %s", *MeshAsset.Path, SubMeshIndex, *Error);
            continue;
        }

        if (!IsEnumFlagSet(Material.Info.MaterialFlags, EMaterialFlags::EnableAlpha))
        {
            continue;
        }

        const FMaterialTextureRoute& Route   = Material.Info.Routes[EMaterialScalar::Opacity];
        FMaskTexture*                Texture = Route.IsRouted() && Material.Textures[Route.Slot].IsSet() ? FindOrReadTexture(Registry, Material.Textures[Route.Slot], Textures) : nullptr;

        FSubMeshBake Bake;
        Bake.SubMeshIndex = SubMeshIndex;
        Bake.Texture      = Texture;
        if (!GetMaskDesc(Material, Texture, Bake.Mask))
        {
            continue;
        }

        const FSubMesh& SubMesh = Mesh.Mesh.SubMeshes[SubMeshIndex];
        Bake.InputsHash = OpacityMicromapBakeInputs::HashInputs(MeshContentHash, SubMesh.StartIndex, SubMesh.IndexCount, Bake.Mask, Settings);

        if (!Texture || Bake.InputsHash == 0)
        {
            LOG_WARNING("[OpacityMicromapBaker] %s's sub-mesh %d is masked by a texture that isn't an asset, which the engine can't cache a bake of", *MeshAsset.Path, SubMeshIndex);
            ++Totals.NumSkipped;
            continue;
        }

        if (!FOpacityMicromapBaker::CanBake(Bake.Mask.AddressU, Bake.Mask.AddressV, Bake.Mask.Filter) || Texture->Format == EFormat::Unknown)
        {
            LOG_WARNING("[OpacityMicromapBaker] %s's sub-mesh %d samples its mask in a way or from a format the bake doesn't model", *MeshAsset.Path, SubMeshIndex);
            ++Totals.NumSkipped;
            continue;
        }

        Bakes.Add(Bake);
    }

    if (Bakes.IsEmpty())
    {
        return;
    }

    // The texture coordinates the GPU bake reads from the vertex attributes
    const FMeshStreamElement* TexCoords = nullptr;
    for (const FMeshStreamElement& Element : Mesh.Mesh.GetStreamLayout().GetElements())
    {
        TexCoords = Element.Element == EMeshVertexElement::TexCoord0 && Element.Encoding == EMeshElementEncoding::Float2 ? &Element : TexCoords;
    }

    if (!TexCoords)
    {
        LOG_WARNING("[OpacityMicromapBaker] %s has masked sub-meshes but no texture coordinates", *MeshAsset.Path);
        Totals.NumSkipped += Bakes.Size();
        return;
    }

    const uint16           Stride = Mesh.Mesh.GetStreamLayout().GetStreamStride(TexCoords->StreamIndex);
    const TArray64<uint8>& Stream = Mesh.Mesh.PackedStreams[TexCoords->StreamIndex];

    TArray<FVector2> VertexTexCoords;
    VertexTexCoords.Resize(Stride > 0 ? static_cast<int32>(Stream.Size() / Stride) : 0);
    for (int32 Vertex = 0; Vertex < VertexTexCoords.Size(); ++Vertex)
    {
        Memory::Memcpy(&VertexTexCoords[Vertex], Stream.Data() + int64(Vertex) * Stride + TexCoords->ByteOffset, sizeof(FVector2));
    }

    FOpacityMicromapCPUBakeGeometry Geometry;
    Geometry.TexCoords = TArrayView<const FVector2>(VertexTexCoords.Data(), VertexTexCoords.Size());
    Geometry.Indices   = TArrayView<const uint32>(Mesh.Mesh.Indices.Data(), Mesh.Mesh.Indices.Size());

    TArray<FOpacityMicromapCPUBakeRequest> CPURequests;
    for (const FSubMeshBake& Bake : Bakes)
    {
        const FSubMesh&      SubMesh = Mesh.Mesh.SubMeshes[Bake.SubMeshIndex];
        const TArray<float>* Values  = GetChannel(*Bake.Texture, Bake.Mask.Channel);

        FOpacityMicromapCPUBakeRequest& Request = CPURequests.Emplace();
        Request.FirstIndex         = SubMesh.StartIndex;
        Request.NumTriangles       = SubMesh.IndexCount / 3;
        Request.Mask.Values        = Values ? TArrayView<const float>(Values->Data(), Values->Size()) : TArrayView<const float>();
        Request.Mask.Width         = static_cast<uint32>(Bake.Texture->Data.Mips[0].Width);
        Request.Mask.Height        = static_cast<uint32>(Bake.Texture->Data.Mips[0].Height);
        Request.Mask.Format        = Bake.Texture->Format;
        Request.Mask.bInvert       = Bake.Mask.bInvert;
        Request.Mask.OpacityFactor = Bake.Mask.OpacityFactor;
        Request.Mask.AddressU      = Bake.Mask.AddressU;
        Request.Mask.AddressV      = Bake.Mask.AddressV;
        Request.Mask.Filter        = Bake.Mask.Filter;
        OpacityMicromapBakeInputs::ApplyOverrides(Bake.Mask, Request.MaxSubdivisionLevel, Request.TexelsPerMicroTriangle);
    }

    TArray<FOpacityMicromapBakeResult> CPUResults;
    if ((!Options.bGPU || Options.bVerify) && !OpacityMicromapCPUBaker::Bake(Geometry, TArrayView<const FOpacityMicromapCPUBakeRequest>(CPURequests.Data(), CPURequests.Size()), Settings, CPUResults))
    {
        LOG_ERROR("[OpacityMicromapBaker] The CPU bake of %s failed", *MeshAsset.Path);
        Totals.NumFailed += Bakes.Size();
        return;
    }

    TArray<FOpacityMicromapBakeResult> GPUResults;
    if (GPUBaker)
    {
        // The vertex attributes as FVertexAttributes, of which the bake reads only the texture coordinates
        struct FVertexAttributes
        {
            uint32   PackedNormal[2];
            uint32   PackedTangent[2];
            FVector2 TexCoord;
        };

        static_assert(sizeof(FVertexAttributes) == 24, "FVertexAttributes in Structs.hlsli is 24 bytes");

        TArray<FVertexAttributes> Attributes;
        Attributes.Resize(VertexTexCoords.Size());
        for (int32 Vertex = 0; Vertex < Attributes.Size(); ++Vertex)
        {
            Attributes[Vertex] = FVertexAttributes{ { 0, 0 }, { 0, 0 }, VertexTexCoords[Vertex] };
        }

        FRHIBufferRef AttributeBuffer = RHI::CreateBuffer(FRHIBufferDesc::CreateStructuredBuffer(sizeof(FVertexAttributes), uint64(Attributes.Size())), ERHIResourceState::ShaderResource, Attributes.Data());
        FRHIBufferRef IndexBuffer     = RHI::CreateBuffer(FRHIBufferDesc::CreateStructuredBuffer(sizeof(uint32), uint64(Mesh.Mesh.Indices.Size())), ERHIResourceState::ShaderResource, Mesh.Mesh.Indices.Data());

        TArray<FOpacityMicromapBakeRequest> GPURequests;
        for (int32 RequestIndex = 0; RequestIndex < Bakes.Size(); ++RequestIndex)
        {
            const FOpacityMicromapCPUBakeRequest& CPURequest = CPURequests[RequestIndex];

            FOpacityMicromapBakeRequest& Request = GPURequests.Emplace();
            Request.FirstIndex             = CPURequest.FirstIndex;
            Request.NumTriangles           = CPURequest.NumTriangles;
            Request.Mask.Texture           = GetGPUTexture(*Bakes[RequestIndex].Texture);
            Request.Mask.Channel           = Bakes[RequestIndex].Mask.Channel;
            Request.Mask.bInvert           = CPURequest.Mask.bInvert;
            Request.Mask.OpacityFactor     = CPURequest.Mask.OpacityFactor;
            Request.Mask.AddressU          = CPURequest.Mask.AddressU;
            Request.Mask.AddressV          = CPURequest.Mask.AddressV;
            Request.Mask.Filter            = CPURequest.Mask.Filter;
            Request.MaxSubdivisionLevel    = CPURequest.MaxSubdivisionLevel;
            Request.TexelsPerMicroTriangle = CPURequest.TexelsPerMicroTriangle;
        }

        FOpacityMicromapBakeGeometry GPUGeometry;
        GPUGeometry.VertexAttributes = AttributeBuffer.Get();
        GPUGeometry.NumVertices      = static_cast<uint32>(Attributes.Size());
        GPUGeometry.Indices          = IndexBuffer.Get();
        GPUGeometry.NumIndices       = static_cast<uint32>(Mesh.Mesh.Indices.Size());

        if (!AttributeBuffer || !IndexBuffer || !GPUBaker->Bake(GPUGeometry, TArrayView<const FOpacityMicromapBakeRequest>(GPURequests.Data(), GPURequests.Size()), Settings, GPUResults))
        {
            LOG_ERROR("[OpacityMicromapBaker] The GPU bake of %s failed", *MeshAsset.Path);
            Totals.NumFailed += Bakes.Size();
            return;
        }
    }

    TBitArray<> VerifyFailed(Bakes.Size(), false);
    if (Options.bVerify)
    {
        // Given the texels this GPU decodes, the CPU bake must match the GPU's exactly. From its own decoding, with the margin widened for the
        // GPU's, it must not call a micro-triangle opaque or transparent where this GPU's texels, with only the filter's margin, disagree. That
        // is compared in 4 states, as the 2-state format promotes what a bake doesn't know to a state that looks known
        FOpacityMicromapBakeSettings FourStateSettings = Settings;
        FourStateSettings.Format = EOpacityMicromapFormat::OC1_4State;

        TArray<TArray<float>>                  GPUTexels;
        TArray<FOpacityMicromapCPUBakeRequest> SameTexelRequests = CPURequests;
        TArray<FOpacityMicromapCPUBakeRequest> TruthRequests     = CPURequests;
        GPUTexels.Resize(Bakes.Size());

        for (int32 RequestIndex = 0; RequestIndex < Bakes.Size(); ++RequestIndex)
        {
            if (!GPUBaker->ReadMask(GetGPUTexture(*Bakes[RequestIndex].Texture).Get(), Bakes[RequestIndex].Mask.Channel, GPUTexels[RequestIndex]))
            {
                LOG_ERROR("[OpacityMicromapBaker] The mask of %s's sub-mesh %d can't be read back", *MeshAsset.Path, Bakes[RequestIndex].SubMeshIndex);
            }

            SameTexelRequests[RequestIndex].Mask.Values = TArrayView<const float>(GPUTexels[RequestIndex].Data(), GPUTexels[RequestIndex].Size());
            TruthRequests[RequestIndex].Mask.Values     = SameTexelRequests[RequestIndex].Mask.Values;
            TruthRequests[RequestIndex].Mask.Format     = EFormat::Unknown;
        }

        TArray<FOpacityMicromapBakeResult> SameTexelResults;
        TArray<FOpacityMicromapBakeResult> TruthResults;
        TArray<FOpacityMicromapBakeResult> FourStateResults;
        OpacityMicromapCPUBaker::Bake(Geometry, TArrayView<const FOpacityMicromapCPUBakeRequest>(SameTexelRequests.Data(), SameTexelRequests.Size()), Settings, SameTexelResults);
        OpacityMicromapCPUBaker::Bake(Geometry, TArrayView<const FOpacityMicromapCPUBakeRequest>(TruthRequests.Data(), TruthRequests.Size()), FourStateSettings, TruthResults);
        if (Settings.Format != FourStateSettings.Format)
        {
            OpacityMicromapCPUBaker::Bake(Geometry, TArrayView<const FOpacityMicromapCPUBakeRequest>(CPURequests.Data(), CPURequests.Size()), FourStateSettings, FourStateResults);
        }

        const TArray<FOpacityMicromapBakeResult>& ComparedResults = Settings.Format != FourStateSettings.Format ? FourStateResults : CPUResults;

        for (int32 RequestIndex = 0; RequestIndex < Bakes.Size(); ++RequestIndex)
        {
            const bool bIdentical = SameTexelResults.IsValidIndex(RequestIndex) && AreIdentical(SameTexelResults[RequestIndex], GPUResults[RequestIndex]);

            uint64 NumKnown          = 0;
            int32  NumNotCompared    = 0;
            uint64 NumContradictions = TruthResults.IsValidIndex(RequestIndex) && ComparedResults[RequestIndex].bBaked && TruthResults[RequestIndex].bBaked
                ? CountContradictions(ComparedResults[RequestIndex], TruthResults[RequestIndex], NumKnown, NumNotCompared) : 0;

            if (!bIdentical || NumContradictions > 0)
            {
                ++Totals.NumVerifyFailed;
                VerifyFailed.AssignBit(RequestIndex, true);
                LOG_ERROR("[OpacityMicromapBaker] %s's sub-mesh %d fails: the CPU bake from the GPU's texels %s the GPU bake; the CPU bake contradicts the GPU's texels in %llu of %llu known micro-triangles",
                    *MeshAsset.Path, Bakes[RequestIndex].SubMeshIndex, bIdentical ? TEXT("matches") : TEXT("differs from"),
                    static_cast<unsigned long long>(NumContradictions), static_cast<unsigned long long>(NumKnown));
            }

            if (NumNotCompared > 0)
            {
                LOG_WARNING("[OpacityMicromapBaker] %s's sub-mesh %d: %d triangles took different levels in the two bakes and weren't compared", *MeshAsset.Path, Bakes[RequestIndex].SubMeshIndex, NumNotCompared);
            }
        }
    }

    // What is kept: the GPU bake when asked for, otherwise the CPU's
    const TArray<FOpacityMicromapBakeResult>& Results = Options.bGPU ? GPUResults : CPUResults;

    int32  NumEntries        = 0;
    uint64 DataSizeInBytes   = 0;
    uint64 NumMicroTriangles = 0;
    uint64 NumUnknown        = 0;
    int32  NumBaked          = 0;

    FDiskAccelerationStructureCacheBackend* Cache = GetCache(MeshAsset.Path, Caches);
    for (int32 RequestIndex = 0; RequestIndex < Bakes.Size(); ++RequestIndex)
    {
        const FString Key    = OpacityMicromapBakeInputs::CreateKey(MeshAsset.Guid, Bakes[RequestIndex].SubMeshIndex, Bakes[RequestIndex].InputsHash);
        const FString Prefix = OpacityMicromapBakeInputs::GetKeyPrefix(MeshAsset.Guid, Bakes[RequestIndex].SubMeshIndex);

        // A bake that can't be trusted is left to the engine, with nothing an earlier run stored in its way
        if (VerifyFailed[RequestIndex])
        {
            Cache->RemoveEntries([&Prefix](const FString& EntryKey)
            {
                return EntryKey.StartsWith(*Prefix);
            });

            continue;
        }

        const FOpacityMicromapBakeResult& Result = Results[RequestIndex];
        if (!Result.bBaked)
        {
            LOG_ERROR("[OpacityMicromapBaker] %s's sub-mesh %d wasn't baked", *MeshAsset.Path, Bakes[RequestIndex].SubMeshIndex);
            ++Totals.NumFailed;
            continue;
        }

        TArray<uint8> Bytes;
        FOpacityMicromapBaker::WriteResult(Result, Bytes);
        Cache->RemoveEntries([&Prefix, &Key](const FString& EntryKey)
        {
            return EntryKey.StartsWith(*Prefix) && !EntryKey.Equals(Key);
        });

        Cache->Store(FStringView(Key), Bytes);

        ++NumBaked;
        NumEntries        += Result.Entries.Size();
        DataSizeInBytes   += uint64(Result.Data.Size());
        NumMicroTriangles += Result.NumMicroTriangles;
        NumUnknown        += Result.NumUnknownMicroTriangles;
    }

    LOG_INFO("[OpacityMicromapBaker] %s: %d sub-meshes, %d entries, %.1f KB, %.2f%% of %llu micro-triangles unknown", *MeshAsset.Path, NumBaked, NumEntries,
        double(DataSizeInBytes) / 1024.0, NumMicroTriangles > 0 ? 100.0 * double(NumUnknown) / double(NumMicroTriangles) : 0.0, static_cast<unsigned long long>(NumMicroTriangles));

    ++Totals.NumMeshes;
    Totals.NumSubMeshes      += NumBaked;
    Totals.NumEntries        += NumEntries;
    Totals.DataSizeInBytes   += DataSizeInBytes;
    Totals.NumMicroTriangles += NumMicroTriangles;
    Totals.NumUnknown        += NumUnknown;
}

bool OpacityMicromapBakerTool::ParseOptions(FOpacityMicromapBakerOptions& OutOptions, FString& OutError)
{
    for (const FString& Argument : GProgramArgs)
    {
        int32 NameStart = 0;
        while (NameStart < Argument.Length() && Argument[NameStart] == '-')
        {
            ++NameStart;
        }

        if (NameStart == 0)
        {
            OutError = FString::Printf(TEXT("Unexpected argument '%s'"), *Argument);
            return false;
        }

        int32 NameEnd = NameStart;
        while (NameEnd < Argument.Length() && Argument[NameEnd] != '=')
        {
            ++NameEnd;
        }

        const FString Name(Argument.Data() + NameStart, NameEnd - NameStart);
        const bool    bHasValue = NameEnd < Argument.Length();
        const FString Value     = bHasValue ? FString(Argument.Data() + NameEnd + 1, Argument.Length() - NameEnd - 1) : FString();

        const FSettingOption* Setting = nullptr;
        for (const FSettingOption& Option : SETTING_OPTIONS)
        {
            Setting = Name.Equals(Option.Name, EStringCaseType::NoCase) ? &Option : Setting;
        }

        if (Name.Equals(TEXT("help"), EStringCaseType::NoCase) || Name.Equals(TEXT("?")))
        {
            OutOptions.bShowHelp = true;
        }
        else if (Name.Equals(TEXT("GPU"), EStringCaseType::NoCase) && !bHasValue)
        {
            OutOptions.bGPU = true;
        }
        else if (Name.Equals(TEXT("Verify"), EStringCaseType::NoCase) && !bHasValue)
        {
            OutOptions.bVerify = true;
        }
        else if (Name.Equals(TEXT("Mesh"), EStringCaseType::NoCase) && !Value.IsEmpty())
        {
            OutOptions.Meshes.Add(Value);
        }
        else if (Setting && !Value.IsEmpty())
        {
            OutOptions.Settings.Add(FOpacityMicromapBakerSetting{ FString(Setting->Variable), Value });
        }
        else if (!Name.Equals(TEXT("project"), EStringCaseType::NoCase) && !Name.Equals(TEXT("engine"), EStringCaseType::NoCase) &&
            !FConsoleManager::Get().FindConsoleVariable(*Name))
        {
            OutError = FString::Printf(TEXT("Unknown option '%s'"), *Argument);
            return false;
        }
    }

    return true;
}

void OpacityMicromapBakerTool::PrintUsage()
{
    LOG_INFO("Usage: OpacityMicromapBaker -project=<.dxrproject file or its folder> [-Mesh=<virtual path>]... [-GPU] [-Verify] [settings]");
    LOG_INFO("  Bakes the opacity micromaps of the project's masked mesh assets into its Cache/RayTracing folder, where the engine loads them");
    LOG_INFO("  instead of baking them when the meshes are first ray traced.");
    LOG_INFO("  -Mesh=<path>   Bake only this mesh asset, such as /Project/Sponza/Meshes/sponza_00.dxrasset; can be given more than once");
    LOG_INFO("  -GPU           Bake on the GPU of the RHI -RHI.Type= names instead of on the CPU");
    LOG_INFO("  -Verify        Bake on both, and fail unless the CPU bake from the GPU's texels matches the GPU bake and the CPU bake");
    LOG_INFO("                 from its own decoding never contradicts the GPU's texels in an opaque or transparent micro-triangle");
    LOG_INFO("  Settings default to the config's Renderer.RayTracing.OpacityMicromaps.* and can be given per run:");
    LOG_INFO("  -MaxSubdivisionLevel=<0-6> -TexelsPerMicroTriangle=<texels> -MaxSizeKB=<KB> -States=<2|4> -UnknownPromotion=<0-2> -BakeMode=<0|1>");
}

void OpacityMicromapBakerTool::ApplySettings(const FOpacityMicromapBakerOptions& Options)
{
    for (const FOpacityMicromapBakerSetting& Setting : Options.Settings)
    {
        if (IConsoleVariable* Variable = FConsoleManager::Get().FindConsoleVariable(*Setting.Variable))
        {
            Variable->SetString(Setting.Value, EConsoleVariableFlags::SetByCommandLine);
        }
    }
}

EOpacityMicromapBakerExitCode OpacityMicromapBakerTool::Run(const FOpacityMicromapBakerOptions& Options)
{
    FElapsedTime Timer;
    Timer.Tick();

    FAssetRegistry Registry;
    Registry.SetMounts(FContentMounts::CreateDefault());
    Registry.Rescan();

    TArray<FAssetData> Meshes;
    for (const FString& Path : Options.Meshes)
    {
        const FAssetData* Asset = Registry.FindByPath(Path);
        if (!Asset || Asset->Type != EAssetType::Mesh)
        {
            LOG_ERROR("[OpacityMicromapBaker] %s isn't a mesh asset of the project", *Path);
            return EOpacityMicromapBakerExitCode::InvalidUsage;
        }

        Meshes.Add(*Asset);
    }

    if (Options.Meshes.IsEmpty())
    {
        for (const FAssetData& Asset : Registry.GetAssets())
        {
            if (Asset.Type == EAssetType::Mesh)
            {
                Meshes.Add(Asset);
            }
        }
    }

    TUniquePtr<FOpacityMicromapBaker> GPUBaker;
    if (Options.bGPU || Options.bVerify)
    {
        GPUBaker = MakeUniquePtr<FOpacityMicromapBaker>();
        if (!GPUBaker->Initialize())
        {
            LOG_ERROR("[OpacityMicromapBaker] The GPU bake can't run on the %s RHI", ToString(RHI::Device->GetRHIType()));
            return EOpacityMicromapBakerExitCode::Failed;
        }
    }

    const FOpacityMicromapBakeSettings Settings = OpacityMicromapBakeInputs::GetSettings();
    const FString                      Baker    = Options.bGPU ? FString::Printf(TEXT("%s GPU"), ToString(RHI::Device->GetRHIType())) : FString(TEXT("CPU"));
    LOG_INFO("[OpacityMicromapBaker] Baking %d mesh assets of %s on the %s: %s, finest level %u, %.2f texels per micro-triangle, at most %llu KB", Meshes.Size(),
        *Paths::GetProjectName(), *Baker, Settings.Format == EOpacityMicromapFormat::OC1_2State ? TEXT("2-state") : TEXT("4-state"),
        Settings.MaxSubdivisionLevel, Settings.TexelsPerMicroTriangle, static_cast<unsigned long long>(Settings.MaxDataSizeInBytes / 1024));

    TMap<FGuid, TUniquePtr<FMaskTexture>>                             Textures;
    TMap<FString, TUniquePtr<FDiskAccelerationStructureCacheBackend>> Caches;
    FBakeTotals                                                       Totals;

    for (const FAssetData& Mesh : Meshes)
    {
        BakeMesh(Registry, Mesh, Options, Settings, GPUBaker.Get(), Textures, Caches, Totals);
        ReleaseUnusedTextures(Textures);
    }

    Textures.Clear();
    if (GPUBaker)
    {
        GPUBaker->Release();
    }

    Timer.Tick();
    LOG_INFO("[OpacityMicromapBaker] Baked %d sub-meshes of %d meshes in %.2f s: %d entries, %.2f MB, %.2f%% of %llu micro-triangles unknown; %d skipped, %d failed",
        Totals.NumSubMeshes, Totals.NumMeshes, Timer.GetDeltaTime().AsSeconds(), Totals.NumEntries, double(Totals.DataSizeInBytes) / (1024.0 * 1024.0),
        Totals.NumMicroTriangles > 0 ? 100.0 * double(Totals.NumUnknown) / double(Totals.NumMicroTriangles) : 0.0, static_cast<unsigned long long>(Totals.NumMicroTriangles), Totals.NumSkipped, Totals.NumFailed);

    if (Options.bVerify)
    {
        if (Totals.NumVerifyFailed > 0)
        {
            LOG_ERROR("[OpacityMicromapBaker] Verify failed for %d sub-meshes", Totals.NumVerifyFailed);
            return EOpacityMicromapBakerExitCode::VerifyFailed;
        }

        LOG_INFO("[OpacityMicromapBaker] Verified: every CPU bake from the GPU's texels matches the GPU bake, and no CPU bake contradicts the GPU's texels");
    }

    return Totals.NumFailed > 0 ? EOpacityMicromapBakerExitCode::Failed : EOpacityMicromapBakerExitCode::Success;
}
