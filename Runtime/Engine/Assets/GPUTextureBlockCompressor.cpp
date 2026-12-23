#include "Core/Math/Math.h"
#include "Engine/Assets/GPUTextureBlockCompressor.h"
#include "Engine/Assets/TextureAssetLoader.h"
#include "RHI/RHI.h"
#include "RendererCore/TextureFactory.h"

// The offset D3D12 wants what's copied to a buffer aligned to
static constexpr uint64 READBACK_ALIGNMENT = 512;

// Vulkan packs the rows it copies tightly, and the others put them a multiple of this apart
static constexpr uint64 READBACK_ROW_PITCH = 256;

struct FMipReadback
{
    int32  Width;
    int32  Height;
    uint64 Offset;
    uint64 RowBytes;
    uint64 RowStride;
    uint32 NumRows;
};

// An encode the GPU has been given: the buffer its blocks are copied to, and the fence signalled after
class FGPUTextureBlockEncode final : public ITextureBlockEncode
{
public:
    FGPUTextureBlockEncode(TArray<FMipReadback>&& InReadbacks, const FRHIBufferRef& InReadbackBuffer, uint64 InReadbackSize, const FRHIFenceRef& InFence)
        : Readbacks(::Move(InReadbacks))
        , ReadbackBuffer(InReadbackBuffer)
        , ReadbackSize(InReadbackSize)
        , Fence(InFence)
    {
    }

    virtual bool Finish(TArray<FTextureMip>& OutMips, FString& OutError) override;

private:
    TArray<FMipReadback> Readbacks;
    FRHIBufferRef        ReadbackBuffer;
    uint64               ReadbackSize;
    FRHIFenceRef         Fence;
};

class FMipChainData final : public IRHITextureData
{
public:
    FMipChainData(ETextureFormat InFormat, const TArray<FTextureMip>& InMips)
        : Format(InFormat)
        , Mips(InMips)
    {
    }

    virtual void* GetMipData(uint32 MipLevel) const override
    {
        return const_cast<uint8*>(Mips[MipLevel].Data.Data());
    }

    virtual int64 GetMipRowPitch(uint32 MipLevel) const override
    {
        return TextureAssets::GetRowPitch(Format, Mips[MipLevel].Width);
    }

    virtual int64 GetMipSlicePitch(uint32 MipLevel) const override
    {
        return Mips[MipLevel].Data.Size();
    }

private:
    ETextureFormat             Format;
    const TArray<FTextureMip>& Mips;
};

TUniquePtr<ITextureBlockEncode> FGPUTextureBlockCompressor::Begin(ETextureFormat SourceFormat, const TArray<FTextureMip>& Mips, ETextureFormat Format, FString& OutError)
{
    const EFormat SourceRHIFormat = TextureAssetLoader::GetRHIFormat(SourceFormat, false);
    const EFormat RHIFormat       = TextureAssetLoader::GetRHIFormat(Format, false);

    if (Mips.IsEmpty() || SourceRHIFormat == EFormat::Unknown || !TextureAssets::IsBlockCompressed(Format))
    {
        OutError = FString::Printf(TEXT("%s can't be compressed to %s"), TextureAssets::GetFormatName(SourceFormat), TextureAssets::GetFormatName(Format));
        return nullptr;
    }

    for (int32 Index = 1; Index < Mips.Size(); ++Index)
    {
        if (Mips[Index].Width != Math::Max(Mips[0].Width >> Index, 1) || Mips[Index].Height != Math::Max(Mips[0].Height >> Index, 1))
        {
            OutError = FString::Printf(TEXT("mip %d is %dx%d, which isn't half the one before"), Index, Mips[Index].Width, Mips[Index].Height);
            return nullptr;
        }
    }

    // What's released here mustn't be handed over for deletion before the commands using it have run, as a frame's list still running would
    FRHICommandListExecutor::Get().WaitForCommands();

    // One upload for the chain and few textures of blocks, as each is a submission, and with many pending the RHI waits for the GPU
    const FMipChainData   SourceData(SourceFormat, Mips);
    const FRHITextureDesc SourceDesc = FRHITextureDesc::CreateTexture2D(SourceRHIFormat, Mips[0].Width, Mips[0].Height, Mips.Size(), 1, ETextureUsageFlags::ShaderResourceTexture);
    const FRHITextureRef  Source     = RHI::CreateTexture(SourceDesc, ERHIResourceState::ShaderResource, &SourceData);

    FRHICommandList           CommandList;
    TArray<FTextureMipBlocks> Blocks;
    if (!Source || !FTextureFactory::Get().GetTextureCompressor().EncodeBlocks(CommandList, RHIFormat, Source, Blocks))
    {
        OutError = FString::Printf(TEXT("its %d mips from %dx%d couldn't be encoded on the GPU"), Mips.Size(), Mips[0].Width, Mips[0].Height);
        return nullptr;
    }

    TArray<FMipReadback> Readbacks;
    uint64               ReadbackSize = 0;
    for (int32 Index = 0; Index < Mips.Size(); ++Index)
    {
        FMipReadback& Readback = Readbacks.Emplace();
        Readback.Width     = Mips[Index].Width;
        Readback.Height    = Mips[Index].Height;
        Readback.Offset    = ReadbackSize;
        Readback.RowBytes  = static_cast<uint64>(TextureAssets::GetRowPitch(Format, Mips[Index].Width));
        Readback.RowStride = Readback.RowBytes % READBACK_ROW_PITCH == 0 ? Readback.RowBytes : Math::AlignUp(Readback.RowBytes, READBACK_ALIGNMENT);
        Readback.NumRows   = Blocks[Index].BlocksY;

        ReadbackSize += Math::AlignUp(Readback.RowStride * Readback.NumRows, READBACK_ALIGNMENT);
    }

    const FRHIFenceRef  Fence          = RHI::CreateFence();
    const FRHIBufferRef ReadbackBuffer = RHI::CreateBuffer(FRHIBufferDesc::CreateReadbackBuffer(ReadbackSize), ERHIResourceState::CopyDest, nullptr);

    if (!Fence || !ReadbackBuffer)
    {
        OutError = FString::Printf(TEXT("a %llu byte readback buffer couldn't be created"), ReadbackSize);
        return nullptr;
    }

    for (int32 Index = 0; Index < Blocks.Size(); ++Index)
    {
        // Whole where every RHI lays its rows out alike, and otherwise a row at a time
        const FMipReadback&      Readback    = Readbacks[Index];
        const FTextureMipBlocks& Mip         = Blocks[Index];
        const uint32             RowsPerCopy = Readback.RowStride == Readback.RowBytes ? Readback.NumRows : 1;
        for (uint32 Row = 0; Row < Readback.NumRows; Row += RowsPerCopy)
        {
            CommandList.CopyTextureSubresourceToBuffer(ReadbackBuffer.Get(), Readback.Offset + Readback.RowStride * Row, Mip.Texture.Get(), FTextureRegion3D(Mip.BlocksX, RowsPerCopy, 1, 0, Row, 0), Mip.Level, 0);
        }
    }

    CommandList.WriteFence(Fence.Get());
    FRHICommandListExecutor::Get().ExecuteCommandList(CommandList);
    return MakeUniquePtr<FGPUTextureBlockEncode>(::Move(Readbacks), ReadbackBuffer, ReadbackSize, Fence);
}

bool FGPUTextureBlockEncode::Finish(TArray<FTextureMip>& OutMips, FString& OutError)
{
    // What the encodes so far released is handed over for deletion here, as otherwise only a frame does, and an import has none
    FRHICommandListExecutor::Get().WaitForCommands();
    FRHICommandListExecutor::Get().FlushDeletedResources();

    if (!Fence->Wait())
    {
        OutError = FString(TEXT("the GPU never finished"));
        return false;
    }

    const uint8* Mapped = reinterpret_cast<const uint8*>(ReadbackBuffer->Map(0, ReadbackSize));
    if (!Mapped)
    {
        OutError = FString(TEXT("the readback buffer couldn't be mapped"));
        return false;
    }

    OutMips.Clear();
    for (const FMipReadback& Readback : Readbacks)
    {
        FTextureMip& Mip = OutMips.Emplace();
        Mip.Width  = Readback.Width;
        Mip.Height = Readback.Height;
        Mip.Data.ResizeUninitialized(static_cast<int64>(Readback.RowBytes * Readback.NumRows));

        for (uint32 Row = 0; Row < Readback.NumRows; ++Row)
        {
            Memory::Memcpy(Mip.Data.Data() + Readback.RowBytes * Row, Mapped + Readback.Offset + Readback.RowStride * Row, Readback.RowBytes);
        }
    }

    ReadbackBuffer->Unmap(0, ReadbackSize);
    return true;
}
