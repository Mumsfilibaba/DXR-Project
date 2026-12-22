#pragma once
#include "RHI/RHIShader.h"
#include "RHI/RHIResources.h"
#include "RHI/RHIBuffer.h"
#include "RHI/RHIResourceViews.h"

struct FTextureMipBlocks
{
    FRHITextureRef Texture;
    uint32         Level   = 0;
    uint32         BlocksX = 0;
    uint32         BlocksY = 0;
};

class RENDERERCORE_API FTextureCompressor
{
public:
    FTextureCompressor();
    ~FTextureCompressor();

    bool Initialize();

    bool CompressBC1(const FRHITextureRef& SrcTexture, FRHITextureRef& OutTexture);
    bool CompressBC1(FRHICommandList& CommandList, const FRHITextureRef& SrcTexture, FRHITextureRef& OutTexture);

    bool CompressBC2(const FRHITextureRef& SrcTexture, FRHITextureRef& OutTexture);
    bool CompressBC2(FRHICommandList& CommandList, const FRHITextureRef& SrcTexture, FRHITextureRef& OutTexture);

    bool CompressBC3(const FRHITextureRef& SrcTexture, FRHITextureRef& OutTexture);
    bool CompressBC3(FRHICommandList& CommandList, const FRHITextureRef& SrcTexture, FRHITextureRef& OutTexture);

    bool CompressBC4(const FRHITextureRef& SrcTexture, FRHITextureRef& OutTexture);
    bool CompressBC4(FRHICommandList& CommandList, const FRHITextureRef& SrcTexture, FRHITextureRef& OutTexture);

    bool CompressBC5(const FRHITextureRef& SrcTexture, FRHITextureRef& OutTexture);
    bool CompressBC5(FRHICommandList& CommandList, const FRHITextureRef& SrcTexture, FRHITextureRef& OutTexture);

    bool CompressBC6(const FRHITextureRef& SrcTexture, FRHITextureRef& OutTexture);
    bool CompressBC6(FRHICommandList& CommandList, const FRHITextureRef& SrcTexture, FRHITextureRef& OutTexture);

    bool CompressBC7(const FRHITextureRef& SrcTexture, FRHITextureRef& OutTexture);
    bool CompressBC7(FRHICommandList& CommandList, const FRHITextureRef& SrcTexture, FRHITextureRef& OutTexture);

    bool CompressCubeMapBC6(const FRHITextureRef& SrcCubeMap, FRHITextureRef& OutCubeMap);
    bool CompressCubeMapBC6(FRHICommandList& CommandList, const FRHITextureRef& SrcCubeMap, FRHITextureRef& OutCubeMap);

    /**
     * @brief Encode every mip of a texture, each into a level of a texture of blocks, left in the copy-source state
     * @param OutMips Receives where each mip's blocks are, from the top left corner of their level, which can be larger
     */
    bool EncodeBlocks(FRHICommandList& CommandList, EFormat Format, const FRHITextureRef& SrcTexture, TArray<FTextureMipBlocks>& OutMips);

private:

    // The mips encoded into the levels of one texture of blocks, and that texture's size
    struct FEncodeRange
    {
        uint32      FirstMip = 0;
        uint32      NumMips  = 0;
        FIntVector2 Extent;
    };

    bool InitializeBC1ToBC5();
    bool InitializeBC6H();
    bool InitializeBC7();

    bool Compress(FRHICommandList& CommandList, EFormat Format, const FRHITextureRef& SrcTexture, FRHITextureRef& OutTexture);
    bool Encode(FRHICommandList& CommandList, EFormat Format, const FRHITextureRef& SrcTexture, const FEncodeRange& Range, FRHITextureRef& OutBlocks);

    bool CreateBlockTexture(const FRHITextureRef& SrcTexture, const FEncodeRange& Range, EFormat BlockFormat, FRHITextureRef& OutBlocks, TArray<FRHIShaderResourceViewRef>& OutSourceSRVs, TArray<FRHIUnorderedAccessViewRef>& OutBlockUAVs);
    bool EncodeSinglePass(FRHICommandList& CommandList, const FRHITextureRef& SrcTexture, const FEncodeRange& Range, FRHIComputeShader* Shader, FRHIComputePipelineState* PSO, EFormat BlockFormat, FRHITextureRef& OutBlocks);
    bool EncodeBC7(FRHICommandList& CommandList, const FRHITextureRef& SrcTexture, const FEncodeRange& Range, FRHITextureRef& OutBlocks);

    // BC1-BC5 (single-pass)
    FRHIComputeShaderRef        BC1CompressionShader;
    FRHIComputePipelineStateRef BC1CompressionPSO;
    FRHIComputeShaderRef        BC2CompressionShader;
    FRHIComputePipelineStateRef BC2CompressionPSO;
    FRHIComputeShaderRef        BC3CompressionShader;
    FRHIComputePipelineStateRef BC3CompressionPSO;
    FRHIComputeShaderRef        BC4CompressionShader;
    FRHIComputePipelineStateRef BC4CompressionPSO;
    FRHIComputeShaderRef        BC5CompressionShader;
    FRHIComputePipelineStateRef BC5CompressionPSO;

    // BC6H
    FRHIComputeShaderRef        BC6HCompressionShader;
    FRHIComputePipelineStateRef BC6HCompressionPSO;
    FRHIComputeShaderRef        BC6HCompressionCubeShader;
    FRHIComputePipelineStateRef BC6HCompressionCubePSO;

    FRHIComputeShaderRef        BC7TryMode456Shader;
    FRHIComputePipelineStateRef BC7TryMode456PSO;
    FRHIComputeShaderRef        BC7TryMode137Shader;
    FRHIComputePipelineStateRef BC7TryMode137PSO;
    FRHIComputeShaderRef        BC7TryMode02Shader;
    FRHIComputePipelineStateRef BC7TryMode02PSO;
    FRHIComputeShaderRef        BC7EncodeBlockShader;
    FRHIComputePipelineStateRef BC7EncodeBlockPSO;

    FRHISamplerStateRef         PointSampler;
};
