#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/ArrayView.h"
#include "Core/Containers/Optional.h"
#include "Core/Templates/Utility/NonCopyable.h"
#include "RHI/RHIResources.h"
#include "RHI/RHISamplerState.h"
#include "RHI/RHIShader.h"
#include "RHI/RayTracing/RHIOpacityMicromap.h"

class FRHICommandList;
struct FOpacityMicromapBakeConstants;

enum class EOpacityMicromapUnknownPromotion : uint8
{
    Nearest          = 0,
    ForceOpaque      = 1,
    ForceTransparent = 2,
};

enum class EOpacityMicromapBakeMode : uint8
{
    /** A thread per micro-triangle walks the texel cells it touches */
    Compute = 0,

    /** Micro-triangles are drawn over the texel grid with conservative rasterization, a pixel shader per cell they touch */
    Raster = 1,
};

struct FOpacityMicromapBakeSettings
{
    EOpacityMicromapFormat Format = EOpacityMicromapFormat::OC1_4State;

    /** Raster falls back to compute on devices without conservative rasterization or pixel shader UAVs */
    EOpacityMicromapBakeMode Mode = EOpacityMicromapBakeMode::Compute;

    /** What a micro-triangle the bake couldn't decide becomes in the 2-state format, which has no unknown state */
    EOpacityMicromapUnknownPromotion UnknownPromotion = EOpacityMicromapUnknownPromotion::Nearest;

    uint32 MaxSubdivisionLevel = 6;

    /** Each triangle takes the level at which a micro-triangle covers about this many texels, or the maximum level when zero */
    float TexelsPerMicroTriangle = 2.0f;

    /** The most data a sub-mesh's micromap may hold, reached by lowering its finest triangles a level at a time, or zero for no limit */
    uint64 MaxDataSizeInBytes = 0;
};

struct FOpacityMicromapBakeGeometry
{
    /** The vertices as the shaders' FVertexAttributes, of which the bake reads the texture coordinates */
    FRHIBuffer* VertexAttributes = nullptr;
    uint32      NumVertices      = 0;

    /** 32-bit indices */
    FRHIBuffer* Indices    = nullptr;
    uint32      NumIndices = 0;
};

struct FOpacityMicromapBakeMask
{
    /** The texture the alpha test samples the opacity from; a request without one isn't baked */
    FRHITextureRef Texture;

    /** The channel holding the opacity, from 0 for red to 3 for alpha */
    uint32 Channel = 0;

    bool  bInvert       = false;
    float OpacityFactor = 1.0f;

    /** The sampler's address modes; a request using one the bake doesn't model isn't baked */
    ESamplerMode AddressU = ESamplerMode::Unknown;
    ESamplerMode AddressV = ESamplerMode::Unknown;

    /** The sampler's filter; the bake models bilinear filtering of the top mip, so a request whose sampler filters otherwise isn't baked */
    ESamplerFilter Filter = ESamplerFilter::Unknown;
};

struct FOpacityMicromapBakeRequest
{
    uint32                   FirstIndex   = 0;
    uint32                   NumTriangles = 0;
    FOpacityMicromapBakeMask Mask;

    /** Values for this request in place of the settings', such as a material's own */
    TOptional<uint32> MaxSubdivisionLevel;
    TOptional<float>  TexelsPerMicroTriangle;
};

struct FOpacityMicromapBakeResult
{
    /** False when the request couldn't be baked, such as for a sampler address mode the bake doesn't model */
    bool bBaked = false;

    EOpacityMicromapFormat                  Format = EOpacityMicromapFormat::OC1_4State;
    TArray<FRHIOpacityMicromapTriangleDesc> Entries;
    TArray<uint8>                           Data;

    /** One per triangle of the sub-mesh: the entry it uses, or an EOpacityMicromapSpecialIndex */
    TArray<int32> Indices;

    uint64 NumMicroTriangles        = 0;
    uint64 NumUnknownMicroTriangles = 0;
};

class RENDERERCORE_API FOpacityMicromapBaker : public FNonCopyable
{
public:

    /** Raised whenever a bake gives a different result from the same inputs, such as after a change to the bake shaders, the packing or the cutoff */
    static constexpr uint32 Version = 3;

    /** RAY_TRACING_ALPHA_CUTOFF, the cutoff of the alpha test the micromaps stand in for */
    static constexpr float Cutoff = 0.5f;

    static constexpr uint32 MaxSubdivisionLevel = 6;

    /**
     * How far the filtered opacity must stay from the cutoff for a micro-triangle to be opaque or transparent, covering the 8 bits of sub-texel
     * position and weight precision the texture filter is required to have
     */
    static constexpr float FilterMargin = 1.0f / 128.0f;

    /**
     * How far a GPU's own decoding may stray from the specification's in the formats the APIs only define within a tolerance (BC1 to BC5).
     * An RTX 5080 decodes BC4 up to 0.0111 away from it
     */
    static constexpr float DecodeTolerance = 1.0f / 64.0f;

    /** @return Returns false for a sampler the bake doesn't model, whose requests aren't baked */
    NODISCARD static bool CanBake(ESamplerMode AddressU, ESamplerMode AddressV, ESamplerFilter Filter);

    /**
     * @return Returns the margin around the cutoff for a mask in TextureFormat: FilterMargin, widened by DecodeTolerance where GPUs may decode the
     * format differently, so a bake holds for the alpha test on any GPU and not only for the decoder it read the mask through. An opacity factor
     * above 1 magnifies both, as the alpha test multiplies what it samples by it
     */
    NODISCARD static float GetMargin(EFormat TextureFormat, float OpacityFactor);

    /** @return Returns the 32-bit words of 2-bit states a bake writes for each triangle, given the finest level any triangle takes */
    NODISCARD static uint32 GetWordsPerTriangle(uint32 FinestLevel);

    /**
     * @brief Pack what a bake writes into its result: each triangle's micro-triangles as 2-bit states in WordsPerTriangle words of Data,
     * and in States a bit for each state the triangle holds with its level above them. Triangles are lowered a level at a time to fit the
     * size limit, uniform ones take special indices, and triangles with the same data share an entry.
     */
    static void PackResult(const uint8* Data, const uint32* States, uint32 NumTriangles, uint32 WordsPerTriangle, const FOpacityMicromapBakeSettings& Settings, FOpacityMicromapBakeResult& OutResult);

    /** @brief Pack a bake's per-triangle indices as its index buffer holds them, 16-bit where they fit */
    static void PackIndices(const FOpacityMicromapBakeResult& Result, TArray<uint8>& OutBytes, EOpacityMicromapIndexFormat& OutIndexFormat);

    /** @brief Create a per-triangle index buffer from indices PackIndices packed */
    NODISCARD static FRHIBufferRef CreateIndexBuffer(const TArray<uint8>& Bytes);

    /** @brief Write a bake's result to bytes that ReadResult reads back on any device */
    static void WriteResult(const FOpacityMicromapBakeResult& Result, TArray<uint8>& OutBytes);

    /** @return Returns false when the bytes don't hold a result written by WriteResult in this layout, whole and undamaged */
    NODISCARD static bool ReadResult(const uint8* Bytes, uint64 SizeInBytes, FOpacityMicromapBakeResult& OutResult);

    /** @brief Create the buffers a bake's micromap is built from, its entries and its data padded to whole words, which shaders can also read */
    static bool CreateBuildBuffers(const FOpacityMicromapBakeResult& Result, FRHIBufferRef& OutEntryBuffer, FRHIBufferRef& OutDataBuffer);

    /**
     * @brief Create the micromap and the per-triangle index buffer a sub-mesh links for a bake, with 16-bit indices where they fit
     * @param OutOpacityMicromap Stays nullptr when every triangle uses a special index, as do OutEntryBuffer and OutDataBuffer
     * @param OutEntryBuffer The buffers the micromap was built from, which shaders can read to look states up
     */
    static bool CreateOpacityMicromap(
        const FOpacityMicromapBakeResult& Result,
        FRHIOpacityMicromapRef&           OutOpacityMicromap,
        FRHIBufferRef&                    OutIndexBuffer,
        EOpacityMicromapIndexFormat&      OutIndexFormat,
        FRHIBufferRef&                    OutEntryBuffer,
        FRHIBufferRef&                    OutDataBuffer);

public:
    FOpacityMicromapBaker();
    ~FOpacityMicromapBaker();

    bool Initialize();
    void Release();

    /**
     * @brief Bake a micromap for each request's triangles against its opacity mask, the opacity the alpha test uses, waiting for the GPU
     * @return Returns false when the bake couldn't run, leaving OutResults empty; otherwise OutResults holds one result per request
     */
    bool Bake(
        const FOpacityMicromapBakeGeometry&                 Geometry,
        const TArrayView<const FOpacityMicromapBakeRequest>& Requests,
        const FOpacityMicromapBakeSettings&                 Settings,
        TArray<FOpacityMicromapBakeResult>&                 OutResults);

    /**
     * @brief Read a channel of Texture's top mip as the bake loads it, a value per texel row by row, waiting for the GPU. A CPU bake given these
     * values classifies every micro-triangle as this GPU's bake does, which the GPU's own decoding of compressed formats would otherwise keep it from
     * @return Returns false when the read-back couldn't run, leaving OutValues empty
     */
    bool ReadMask(FRHITexture* Texture, uint32 Channel, TArray<float>& OutValues);

private:
    struct FRasterBuffers
    {
        FRHIBufferRef              LevelLists;
        FRHIShaderResourceViewRef  LevelListsSRV;
        FRHIUnorderedAccessViewRef LevelListsUAV;
        FRHIBufferRef              IndirectArguments;
        FRHIUnorderedAccessViewRef IndirectArgumentsUAV;
        FRHIBufferRef              Flags;
        FRHIUnorderedAccessViewRef FlagsUAV;
    };

    bool CreateRasterPipeline();

    /**
     * @brief Record the raster bake of one request: a setup dispatch, an indirect draw per level, then the resolve into its data and states
     * @param OutBuffers The bake's transient buffers, which the caller keeps until the command list has run
     */
    bool RecordRasterBake(
        FRHICommandList&                     CommandList,
        const FOpacityMicromapBakeConstants& Constants,
        FRHIShaderResourceView*              AttributesView,
        FRHIShaderResourceView*              IndicesView,
        FRHIShaderResourceView*              TextureView,
        FRHIUnorderedAccessView*             DataView,
        FRHIBuffer*                          StatesBuffer,
        FRHIUnorderedAccessView*             StatesView,
        FRasterBuffers&                      OutBuffers);

    FRHIComputeShaderRef         ComputeShader;
    FRHIComputePipelineStateRef  ComputePipeline;
    FRHIComputeShaderRef         ReadMaskShader;
    FRHIComputePipelineStateRef  ReadMaskPipeline;
    FRHIComputeShaderRef         RasterSetupShader;
    FRHIComputePipelineStateRef  RasterSetupPipeline;
    FRHIComputeShaderRef         RasterResolveShader;
    FRHIComputePipelineStateRef  RasterResolvePipeline;
    FRHIVertexShaderRef          RasterVertexShader;
    FRHIPixelShaderRef           RasterPixelShader;
    FRHIRasterizerStateRef       RasterRasterizerState;
    FRHIDepthStencilStateRef     RasterDepthStencilState;
    FRHIBlendStateRef            RasterBlendState;
    FRHIGraphicsPipelineStateRef RasterPipeline;
};
