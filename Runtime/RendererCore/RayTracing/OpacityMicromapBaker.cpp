#include "Core/Containers/BitArray.h"
#include "Core/Containers/Map.h"
#include "Core/Misc/OutputDeviceManager.h"
#include "Core/Templates/TypeHash.h"
#include "RHI/RHI.h"
#include "RHI/RHICommandList.h"
#include "RendererCore/Shaders/ShaderCache.h"
#include "RendererCore/RayTracing/OpacityMicromapBaker.h"
#include "RendererCore/RayTracing/OpacityMicromapStates.h"

class FOpacityMicromapBakeComputeCS
{
    DECLARE_SHADER_TYPE(FOpacityMicromapBakeComputeCS, EShaderStage::Compute);

    using FPermutation = TShaderPermutation<>;
};

IMPLEMENT_SHADER_TYPE(FOpacityMicromapBakeComputeCS, TEXT("Shaders/OpacityMicromapBakeCompute.hlsl"), TEXT("Main"), EShaderModel::SM_6_2);

class FOpacityMicromapReadMaskCS
{
    DECLARE_SHADER_TYPE(FOpacityMicromapReadMaskCS, EShaderStage::Compute);

    using FPermutation = TShaderPermutation<>;
};

IMPLEMENT_SHADER_TYPE(FOpacityMicromapReadMaskCS, TEXT("Shaders/OpacityMicromapBakeCompute.hlsl"), TEXT("ReadMask"), EShaderModel::SM_6_2);

class FOpacityMicromapBakeRasterSetupCS
{
    DECLARE_SHADER_TYPE(FOpacityMicromapBakeRasterSetupCS, EShaderStage::Compute);

    using FPermutation = TShaderPermutation<>;
};

IMPLEMENT_SHADER_TYPE(FOpacityMicromapBakeRasterSetupCS, TEXT("Shaders/OpacityMicromapBakeRaster.hlsl"), TEXT("Setup"), EShaderModel::SM_6_2);

class FOpacityMicromapBakeRasterVS
{
    DECLARE_SHADER_TYPE(FOpacityMicromapBakeRasterVS, EShaderStage::Vertex);

    using FPermutation = TShaderPermutation<>;
};

IMPLEMENT_SHADER_TYPE(FOpacityMicromapBakeRasterVS, TEXT("Shaders/OpacityMicromapBakeRaster.hlsl"), TEXT("RasterVS"), EShaderModel::SM_6_2);

class FOpacityMicromapBakeRasterPS
{
    DECLARE_SHADER_TYPE(FOpacityMicromapBakeRasterPS, EShaderStage::Pixel);

    using FPermutation = TShaderPermutation<>;
};

IMPLEMENT_SHADER_TYPE(FOpacityMicromapBakeRasterPS, TEXT("Shaders/OpacityMicromapBakeRaster.hlsl"), TEXT("RasterPS"), EShaderModel::SM_6_2);

class FOpacityMicromapBakeRasterResolveCS
{
    DECLARE_SHADER_TYPE(FOpacityMicromapBakeRasterResolveCS, EShaderStage::Compute);

    using FPermutation = TShaderPermutation<>;
};

IMPLEMENT_SHADER_TYPE(FOpacityMicromapBakeRasterResolveCS, TEXT("Shaders/OpacityMicromapBakeRaster.hlsl"), TEXT("Resolve"), EShaderModel::SM_6_2);

struct FOpacityMicromapBakeConstants
{
    uint32 FirstIndex;
    uint32 NumTriangles;
    uint32 TriangleOffset;
    uint32 MaxSubdivisionLevel;
    uint32 TextureSize[2];
    uint32 WordsPerTriangle;
    float  OpacityFactor;
    float  Cutoff;
    float  TexelsPerMicroTriangle;
    uint32 Channel;
    uint32 bInvert;
    uint32 AddressModeU;
    uint32 AddressModeV;
    uint32 Level;
    uint32 LevelListOffset;
    float  ViewportSize;
    float  RasterWrapPeriod;
    float  Margin;
};

static constexpr float  ALPHA_CUTOFF                   = FOpacityMicromapBaker::Cutoff;
static constexpr uint32 MAX_SUBDIVISION_LEVEL          = FOpacityMicromapBaker::MaxSubdivisionLevel;
static constexpr uint32 MAX_THREAD_GROUPS_PER_DISPATCH = 65535;
static constexpr uint32 MAX_SIXTEEN_BIT_ENTRIES        = 0xFFFC;

// OPACITY_READ_MASK_GROUP_SIZE
static constexpr uint32 READ_MASK_GROUP_SIZE = 8;

// The raster bake's viewport, in texel cells, and the period micro-triangles are wrapped by to keep their place on the texel grid inside it
static constexpr uint32 RASTER_VIEWPORT_SIZE = 16384;
static constexpr uint32 RASTER_WRAP_PERIOD   = 8192;

static_assert(sizeof(FRHIDrawIndirectParameters) == 16 && OFFSETOF(FRHIDrawIndirectParameters, InstanceCount) == 4,
    "OpacityMicromapBakeRaster.hlsl's RASTER_DRAW_ARGUMENTS_* defines use this layout");

// A result's data stays well within what its arrays can hold, and a bake's output within the 2 GB D3D12 allows a buffer
static constexpr uint64 MAX_RESULT_DATA_SIZE   = 1ull << 30;
static constexpr uint64 MAX_OUTPUT_BUFFER_SIZE = 1ull << 31;

// How WriteResult lays out a result, which the caches keep across runs
struct FBakeResultHeader
{
    uint32 Magic;
    uint32 LayoutVersion;

    // HashBytes of everything after it
    uint64 ContentHash;

    uint32 Format;
    uint32 NumEntries;
    uint32 DataSize;
    uint32 NumIndices;
    uint64 NumMicroTriangles;
    uint64 NumUnknownMicroTriangles;
};

static_assert(sizeof(FBakeResultHeader) == 48, "FBakeResultHeader is stored in caches and must keep its layout");

// "OMMB"
static constexpr uint32 BAKE_RESULT_MAGIC          = 0x424D4D4F;
static constexpr uint32 BAKE_RESULT_LAYOUT_VERSION = 2;
static constexpr uint64 HASHED_OFFSET              = OFFSETOF(FBakeResultHeader, ContentHash) + sizeof(uint64);

template<typename ShaderType>
static bool CreateComputePipeline(FRHIComputeShaderRef& OutShader, FRHIComputePipelineStateRef& OutPipeline)
{
    const CHAR_T* ShaderName = ShaderType::GetStaticType().GetName();

    OutShader = FShaderCache::Get().GetShader<ShaderType>();
    if (!OutShader)
    {
        LOG_ERROR("[FOpacityMicromapBaker]: Failed to create compute shader %s", ShaderName);
        return false;
    }

    FRHIComputePipelineStateDesc PipelineDesc;
    PipelineDesc.Shader = OutShader.Get();

    OutPipeline = RHI::CreateComputePipelineState(PipelineDesc);
    if (!OutPipeline)
    {
        LOG_ERROR("[FOpacityMicromapBaker]: Failed to create the pipeline of %s", ShaderName);
        return false;
    }

    OutPipeline->SetDebugName(ShaderName);
    return true;
}

static_assert(static_cast<uint32>(ESamplerMode::Wrap) == 1 && static_cast<uint32>(ESamplerMode::Mirror) == 2 && static_cast<uint32>(ESamplerMode::Clamp) == 3,
    "OpacityMicromapBake.hlsli's OPACITY_ADDRESS_* defines use these ESamplerMode values");

// The address modes the bake shaders model, which they read by their ESamplerMode values
static bool IsAddressModeModelled(ESamplerMode SamplerMode)
{
    switch (SamplerMode)
    {
        case ESamplerMode::Wrap:
        case ESamplerMode::Mirror:
        case ESamplerMode::Clamp:
            return true;

        default:
            return false;
    }
}

// The alpha test samples the top mip, where these filters blend the four nearest texels as the bake does
static bool IsFilterModelled(ESamplerFilter SamplerFilter)
{
    switch (SamplerFilter)
    {
        case ESamplerFilter::MinMagLinear_MipPoint:
        case ESamplerFilter::MinMagMipLinear:
        case ESamplerFilter::Anistrotopic:
            return true;

        default:
            return false;
    }
}

static void DispatchPerTriangle(FRHICommandList& CommandList, FRHIComputeShader* Shader, FOpacityMicromapBakeConstants Constants)
{
    for (uint32 TriangleOffset = 0; TriangleOffset < Constants.NumTriangles; TriangleOffset += MAX_THREAD_GROUPS_PER_DISPATCH)
    {
        Constants.TriangleOffset = TriangleOffset;
        CommandList.SetShaderConstants(Shader, &Constants, sizeof(Constants) / sizeof(uint32));
        CommandList.Dispatch(Math::Min(Constants.NumTriangles - TriangleOffset, MAX_THREAD_GROUPS_PER_DISPATCH), 1, 1);
    }
}

static uint32 GetNumMicroTriangles(uint32 SubdivisionLevel)
{
    return 1u << (2 * SubdivisionLevel);
}

static uint32 GetBitsPerMicroTriangle(EOpacityMicromapFormat Format)
{
    return Format == EOpacityMicromapFormat::OC1_2State ? 1 : 2;
}

static uint32 GetBytesPerEntry(EOpacityMicromapFormat Format, uint32 SubdivisionLevel)
{
    return Math::Max<uint32>(GetNumMicroTriangles(SubdivisionLevel) * GetBitsPerMicroTriangle(Format) / 8, 1);
}

static bool IsOpaqueLike(uint8 State)
{
    return State == OpacityMicromapStates::Opaque || State == OpacityMicromapStates::UnknownOpaque;
}

static uint8 PromoteState(uint8 State, const FOpacityMicromapBakeSettings& Settings)
{
    if (Settings.Format != EOpacityMicromapFormat::OC1_2State || State <= OpacityMicromapStates::Opaque)
    {
        return State;
    }

    switch (Settings.UnknownPromotion)
    {
        case EOpacityMicromapUnknownPromotion::ForceOpaque:      return OpacityMicromapStates::Opaque;
        case EOpacityMicromapUnknownPromotion::ForceTransparent: return OpacityMicromapStates::Transparent;
        default:                                                 return State == OpacityMicromapStates::UnknownOpaque ? OpacityMicromapStates::Opaque : OpacityMicromapStates::Transparent;
    }
}

// A coarser micro-triangle covers its four children, so it keeps their state when they agree and is unknown, or promoted, otherwise
static uint8 MergeStates(const uint8* Children, const FOpacityMicromapBakeSettings& Settings)
{
    if (Children[0] == Children[1] && Children[0] == Children[2] && Children[0] == Children[3])
    {
        return Children[0];
    }

    const uint32 NumOpaqueLike = (IsOpaqueLike(Children[0]) ? 1 : 0) + (IsOpaqueLike(Children[1]) ? 1 : 0) + (IsOpaqueLike(Children[2]) ? 1 : 0) + (IsOpaqueLike(Children[3]) ? 1 : 0);
    return PromoteState(NumOpaqueLike >= 2 ? OpacityMicromapStates::UnknownOpaque : OpacityMicromapStates::UnknownTransparent, Settings);
}

static int32 GetSpecialIndex(uint8 State)
{
    switch (State)
    {
        case OpacityMicromapStates::Transparent:        return static_cast<int32>(EOpacityMicromapSpecialIndex::FullyTransparent);
        case OpacityMicromapStates::Opaque:             return static_cast<int32>(EOpacityMicromapSpecialIndex::FullyOpaque);
        case OpacityMicromapStates::UnknownTransparent: return static_cast<int32>(EOpacityMicromapSpecialIndex::FullyUnknownTransparent);
        default:                                        return static_cast<int32>(EOpacityMicromapSpecialIndex::FullyUnknownOpaque);
    }
}

static FRHIBufferRef CreateOutputBuffer(uint64 SizeInBytes, FRHIUnorderedAccessViewRef& OutUnorderedAccessView)
{
    const EBufferFlags Flags = EBufferFlags::Default | EBufferFlags::UnorderedAccessBuffer | EBufferFlags::CopySource;

    FRHIBufferRef Buffer = RHI::CreateBuffer(FRHIBufferDesc(Flags, sizeof(uint32), SizeInBytes), ERHIResourceState::UnorderedAccess, nullptr);
    if (Buffer)
    {
        const uint32 NumWords = static_cast<uint32>(SizeInBytes / sizeof(uint32));
        OutUnorderedAccessView = RHI::CreateUnorderedAccessView(Buffer.Get(), FRHIUnorderedAccessViewDesc::CreateBuffer(0, NumWords, EBufferViewType::ByteAddress));
    }

    return OutUnorderedAccessView ? Buffer : nullptr;
}

// The packing works on a byte, four 2-bit states, at a time, through tables built from PromoteState and MergeStates
struct FStateByteTables
{
    uint8 Promoted[256];
    uint8 Merged[256];
    uint8 EvenBits[256];
    uint8 NumUnknown[256];
};

static void BuildStateByteTables(const FOpacityMicromapBakeSettings& Settings, FStateByteTables& OutTables)
{
    for (uint32 Byte = 0; Byte < 256; ++Byte)
    {
        uint8 States[4];
        uint8 Promoted   = 0;
        uint8 EvenBits   = 0;
        uint8 NumUnknown = 0;

        for (uint32 Index = 0; Index < 4; ++Index)
        {
            States[Index] = static_cast<uint8>((Byte >> (Index * 2)) & 3u);
            Promoted     |= static_cast<uint8>(PromoteState(States[Index], Settings) << (Index * 2));
            EvenBits     |= static_cast<uint8>((States[Index] & 1u) << Index);
            NumUnknown   += States[Index] >= OpacityMicromapStates::UnknownTransparent ? 1 : 0;
        }

        OutTables.Promoted[Byte]   = Promoted;
        OutTables.Merged[Byte]     = MergeStates(States, Settings);
        OutTables.EvenBits[Byte]   = EvenBits;
        OutTables.NumUnknown[Byte] = NumUnknown;
    }
}

static uint32 GetNumStateBytes(uint32 SubdivisionLevel)
{
    return GetBytesPerEntry(EOpacityMicromapFormat::OC1_4State, SubdivisionLevel);
}

// The first state of a triangle's
static uint8 GetFirstState(const uint8* Bytes)
{
    return Bytes[0] & 3u;
}

static bool IsUniform(const uint8* Bytes, uint32 SubdivisionLevel)
{
    if (SubdivisionLevel == 0)
    {
        return true;
    }

    const uint8  Pattern       = static_cast<uint8>(GetFirstState(Bytes) * 0x55u);
    const uint32 NumStateBytes = GetNumStateBytes(SubdivisionLevel);

    for (uint32 Index = 0; Index < NumStateBytes; ++Index)
    {
        if (Bytes[Index] != Pattern)
        {
            return false;
        }
    }

    return true;
}

// The four children of a parent share a byte, since the order nests
static void LowerSubdivisionLevel(uint8* Bytes, uint32 SubdivisionLevel, const FStateByteTables& Tables)
{
    const uint32 NumParents = GetNumMicroTriangles(SubdivisionLevel - 1);

    if (NumParents == 1)
    {
        Bytes[0] = Tables.Merged[Bytes[0]];
        return;
    }

    for (uint32 Index = 0; Index < NumParents / 4; ++Index)
    {
        const uint8* Children = Bytes + Index * 4;
        Bytes[Index] = static_cast<uint8>(Tables.Merged[Children[0]] | (Tables.Merged[Children[1]] << 2) | (Tables.Merged[Children[2]] << 4) | (Tables.Merged[Children[3]] << 6));
    }
}

// The 2-state format keeps each promoted state's low bit
static void WriteEntryData(const uint8* Bytes, uint32 SubdivisionLevel, EOpacityMicromapFormat Format, const FStateByteTables& Tables, TArray<uint8>& OutPacked)
{
    const uint32 NumStateBytes = GetNumStateBytes(SubdivisionLevel);
    const uint32 BytesPerEntry = GetBytesPerEntry(Format, SubdivisionLevel);

    OutPacked.Resize(static_cast<int32>(BytesPerEntry));
    uint8* Packed = OutPacked.Data();

    if (Format == EOpacityMicromapFormat::OC1_4State)
    {
        Memory::Memcpy(Packed, Bytes, BytesPerEntry);
        return;
    }

    for (uint32 Index = 0; Index < BytesPerEntry; ++Index)
    {
        const uint8 Low  = Bytes[Index * 2];
        const uint8 High = Index * 2 + 1 < NumStateBytes ? Bytes[Index * 2 + 1] : 0;
        Packed[Index] = static_cast<uint8>(Tables.EvenBits[Low] | (Tables.EvenBits[High] << 4));
    }
}

bool FOpacityMicromapBaker::CanBake(ESamplerMode AddressU, ESamplerMode AddressV, ESamplerFilter Filter)
{
    return IsAddressModeModelled(AddressU) && IsAddressModeModelled(AddressV) && IsFilterModelled(Filter);
}

float FOpacityMicromapBaker::GetMargin(EFormat TextureFormat, float OpacityFactor)
{
    const float Scale = Math::Max(OpacityFactor, 1.0f);
    switch (TextureFormat)
    {
        case EFormat::BC1_Typeless:
        case EFormat::BC1_UNorm:
        case EFormat::BC1_UNorm_SRGB:
        case EFormat::BC2_Typeless:
        case EFormat::BC2_UNorm:
        case EFormat::BC2_UNorm_SRGB:
        case EFormat::BC3_Typeless:
        case EFormat::BC3_UNorm:
        case EFormat::BC3_UNorm_SRGB:
        case EFormat::BC4_Typeless:
        case EFormat::BC4_UNorm:
        case EFormat::BC4_SNorm:
        case EFormat::BC5_Typeless:
        case EFormat::BC5_UNorm:
        case EFormat::BC5_SNorm:
            return (FilterMargin + DecodeTolerance) * Scale;

        default:
            return FilterMargin * Scale;
    }
}

uint32 FOpacityMicromapBaker::GetWordsPerTriangle(uint32 FinestLevel)
{
    return Math::Max<uint32>(GetNumMicroTriangles(Math::Min(FinestLevel, MAX_SUBDIVISION_LEVEL)) / OpacityMicromapStates::MicroTrianglesPerWord, 1);
}

// Turns the classified micro-triangles of a sub-mesh into its entries, data and per-triangle indices
void FOpacityMicromapBaker::PackResult(const uint8* Data, const uint32* GPUStates, uint32 NumTriangles, uint32 WordsPerTriangle, const FOpacityMicromapBakeSettings& Settings, FOpacityMicromapBakeResult& OutResult)
{
    FStateByteTables Tables;
    BuildStateByteTables(Settings, Tables);

    TArray<uint32> Levels;
    TArray<int64>  Offsets;
    Levels.Reserve(static_cast<int32>(NumTriangles));
    Offsets.Reserve(static_cast<int32>(NumTriangles));

    int64 NumBytes = 0;
    for (uint32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
    {
        const uint32 Level = (GPUStates[Triangle] >> OpacityMicromapStates::LevelShift) & OpacityMicromapStates::LevelMask;
        Levels.Add(Level);
        Offsets.Add(NumBytes);
        NumBytes += GetNumStateBytes(Level);
    }

    // The bake shaders always write 4-state data, which stays 4-state while packing, its unknowns promoted in the 2-state format
    TArray64<uint8> States;
    States.Resize(NumBytes);

    for (uint32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
    {
        const uint8* TriangleData  = Data + uint64(Triangle) * WordsPerTriangle * sizeof(uint32);
        const uint32 NumStateBytes = GetNumStateBytes(Levels[Triangle]);
        uint8*       Bytes         = States.Data() + Offsets[Triangle];

        if (Settings.Format == EOpacityMicromapFormat::OC1_4State)
        {
            Memory::Memcpy(Bytes, TriangleData, NumStateBytes);
            continue;
        }

        for (uint32 Index = 0; Index < NumStateBytes; ++Index)
        {
            Bytes[Index] = Tables.Promoted[TriangleData[Index]];
        }
    }

    TBitArray<uint32> Uniform(static_cast<int32>(NumTriangles), false);
    uint32            NumNonUniform[MAX_SUBDIVISION_LEVEL + 1] = {};

    for (uint32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
    {
        if (IsUniform(States.Data() + Offsets[Triangle], Levels[Triangle]))
        {
            Uniform.AssignBit(static_cast<int32>(Triangle), true);
        }
        else
        {
            ++NumNonUniform[Levels[Triangle]];
        }
    }

    // Over the size limit, or what a result can hold, the finest triangles step down a level until it fits
    const uint64 MaxDataSize = Settings.MaxDataSizeInBytes > 0 ? Math::Min(Settings.MaxDataSizeInBytes, MAX_RESULT_DATA_SIZE) : MAX_RESULT_DATA_SIZE;
    while (true)
    {
        uint64 DataSize = 0;
        uint32 MaxLevel = 0;

        for (uint32 Level = 0; Level <= MAX_SUBDIVISION_LEVEL; ++Level)
        {
            if (NumNonUniform[Level] > 0)
            {
                DataSize += uint64(NumNonUniform[Level]) * GetBytesPerEntry(Settings.Format, Level);
                MaxLevel  = Level;
            }
        }

        if (DataSize <= MaxDataSize || MaxLevel == 0)
        {
            break;
        }

        for (uint32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
        {
            if (Levels[Triangle] != MaxLevel)
            {
                continue;
            }

            Levels[Triangle] = MaxLevel - 1;
            if (Uniform[static_cast<int32>(Triangle)])
            {
                continue;
            }

            uint8* Bytes = States.Data() + Offsets[Triangle];
            LowerSubdivisionLevel(Bytes, MaxLevel, Tables);
            --NumNonUniform[MaxLevel];

            if (IsUniform(Bytes, MaxLevel - 1))
            {
                Uniform.AssignBit(static_cast<int32>(Triangle), true);
            }
            else
            {
                ++NumNonUniform[MaxLevel - 1];
            }
        }
    }

    struct FUniqueEntry
    {
        uint32 Level      = 0;
        uint32 DataOffset = 0;
    };

    TArray<FUniqueEntry> UniqueEntries;
    TArray<uint8>        UniqueData;
    TMap<uint64, int32>  EntriesByHash;
    TArray<uint8>        Packed;

    OutResult.Format = Settings.Format;
    OutResult.Indices.Reserve(static_cast<int32>(NumTriangles));

    // Triangles whose micro-triangles came out the same share an entry, which covers triangles with the same UVs
    for (uint32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
    {
        const uint32 Level             = Levels[Triangle];
        const uint32 NumMicroTriangles = GetNumMicroTriangles(Level);
        const uint8* Bytes             = States.Data() + Offsets[Triangle];

        OutResult.NumMicroTriangles += NumMicroTriangles;

        if (Uniform[static_cast<int32>(Triangle)])
        {
            const uint8 State = GetFirstState(Bytes);
            OutResult.NumUnknownMicroTriangles += State >= OpacityMicromapStates::UnknownTransparent ? NumMicroTriangles : 0;
            OutResult.Indices.Add(GetSpecialIndex(State));
            continue;
        }

        const uint32 NumStateBytes = GetNumStateBytes(Level);
        for (uint32 Index = 0; Index < NumStateBytes; ++Index)
        {
            OutResult.NumUnknownMicroTriangles += Tables.NumUnknown[Bytes[Index]];
        }

        const uint32 BytesPerEntry = GetBytesPerEntry(Settings.Format, Level);
        WriteEntryData(Bytes, Level, Settings.Format, Tables, Packed);

        const uint64 Hash  = HashBytes(Packed.Data(), BytesPerEntry);
        const int32* Found = EntriesByHash.Find(Hash);

        if (Found && UniqueEntries[*Found].Level == Level &&
            Memory::Memcmp(UniqueData.Data() + UniqueEntries[*Found].DataOffset, Packed.Data(), BytesPerEntry) == 0)
        {
            OutResult.Indices.Add(*Found);
            continue;
        }

        const int32 Entry = UniqueEntries.Size();

        FUniqueEntry& UniqueEntry = UniqueEntries.Emplace();
        UniqueEntry.Level      = Level;
        UniqueEntry.DataOffset = static_cast<uint32>(UniqueData.Size());

        UniqueData.Append(Packed.Data(), static_cast<int32>(BytesPerEntry));
        OutResult.Indices.Add(Entry);

        if (!Found)
        {
            EntriesByHash.Add(Hash, Entry);
        }
    }

    // Entries go from the finest level down, so each one's data starts aligned to its own size
    TArray<int32> Remap(UniqueEntries.Size(), 0);
    for (uint32 Level = MAX_SUBDIVISION_LEVEL + 1; Level-- > 0;)
    {
        const uint32 BytesPerEntry = GetBytesPerEntry(Settings.Format, Level);
        for (int32 Entry = 0; Entry < UniqueEntries.Size(); ++Entry)
        {
            if (UniqueEntries[Entry].Level == Level)
            {
                Remap[Entry] = OutResult.Entries.Size();
                OutResult.Entries.Emplace(static_cast<uint32>(OutResult.Data.Size()), static_cast<uint16>(Level), Settings.Format);
                OutResult.Data.Append(UniqueData.Data() + UniqueEntries[Entry].DataOffset, static_cast<int32>(BytesPerEntry));
            }
        }
    }

    for (int32& Index : OutResult.Indices)
    {
        Index = Index >= 0 ? Remap[Index] : Index;
    }

    OutResult.bBaked = true;
}

void FOpacityMicromapBaker::PackIndices(const FOpacityMicromapBakeResult& Result, TArray<uint8>& OutBytes, EOpacityMicromapIndexFormat& OutIndexFormat)
{
    OutBytes.Clear();

    // Special indices are the last values of either width, so 16-bit indices hold all but the last four of their range
    if (static_cast<uint32>(Result.Entries.Size()) <= MAX_SIXTEEN_BIT_ENTRIES)
    {
        TArray<uint16> Indices;
        Indices.Reserve(Result.Indices.Size() + 1);
        for (const int32 Index : Result.Indices)
        {
            Indices.Add(static_cast<uint16>(static_cast<int16>(Index)));
        }

        // Buffers are sized in whole words
        if (Indices.Size() % 2 != 0)
        {
            Indices.Add(0);
        }

        OutIndexFormat = EOpacityMicromapIndexFormat::uint16;
        OutBytes.Append(reinterpret_cast<const uint8*>(Indices.Data()), Indices.Size() * static_cast<int32>(sizeof(uint16)));
    }
    else
    {
        OutIndexFormat = EOpacityMicromapIndexFormat::uint32;
        OutBytes.Append(reinterpret_cast<const uint8*>(Result.Indices.Data()), Result.Indices.Size() * static_cast<int32>(sizeof(int32)));
    }
}

FRHIBufferRef FOpacityMicromapBaker::CreateIndexBuffer(const TArray<uint8>& Bytes)
{
    // Shaders read the indices as words whatever their width, which PackIndices pads them to
    const EBufferFlags InputFlags = EBufferFlags::Default | EBufferFlags::RayTracingBuildInput | EBufferFlags::ShaderResourceBuffer;

    FRHIBufferRef IndexBuffer = RHI::CreateBuffer(FRHIBufferDesc(InputFlags, sizeof(uint32), static_cast<uint64>(Bytes.Size())), ERHIResourceState::Common, Bytes.Data());
    if (IndexBuffer)
    {
        IndexBuffer->SetDebugName(TEXT("RayTracing Opacity Micromap Indices"));
    }

    return IndexBuffer;
}

void FOpacityMicromapBaker::WriteResult(const FOpacityMicromapBakeResult& Result, TArray<uint8>& OutBytes)
{
    FBakeResultHeader Header;
    Header.Magic                    = BAKE_RESULT_MAGIC;
    Header.LayoutVersion            = BAKE_RESULT_LAYOUT_VERSION;
    Header.ContentHash              = 0;
    Header.Format                   = static_cast<uint32>(Result.Format);
    Header.NumEntries               = static_cast<uint32>(Result.Entries.Size());
    Header.DataSize                 = static_cast<uint32>(Result.Data.Size());
    Header.NumIndices               = static_cast<uint32>(Result.Indices.Size());
    Header.NumMicroTriangles        = Result.NumMicroTriangles;
    Header.NumUnknownMicroTriangles = Result.NumUnknownMicroTriangles;

    OutBytes.Clear();
    OutBytes.Append(reinterpret_cast<const uint8*>(&Header), static_cast<int32>(sizeof(Header)));
    OutBytes.Append(reinterpret_cast<const uint8*>(Result.Entries.Data()), Result.Entries.Size() * static_cast<int32>(sizeof(FRHIOpacityMicromapTriangleDesc)));
    OutBytes.Append(Result.Data.Data(), Result.Data.Size());
    OutBytes.Append(reinterpret_cast<const uint8*>(Result.Indices.Data()), Result.Indices.Size() * static_cast<int32>(sizeof(int32)));

    Header.ContentHash = HashBytes(OutBytes.Data() + HASHED_OFFSET, static_cast<uint64>(OutBytes.Size()) - HASHED_OFFSET);
    Memory::Memcpy(OutBytes.Data(), &Header, sizeof(Header));
}

bool FOpacityMicromapBaker::ReadResult(const uint8* Bytes, uint64 SizeInBytes, FOpacityMicromapBakeResult& OutResult)
{
    if (!Bytes || SizeInBytes < sizeof(FBakeResultHeader))
    {
        return false;
    }

    FBakeResultHeader Header;
    Memory::Memcpy(&Header, Bytes, sizeof(FBakeResultHeader));

    const uint64 EntriesSize = uint64(Header.NumEntries) * sizeof(FRHIOpacityMicromapTriangleDesc);
    const uint64 IndicesSize = uint64(Header.NumIndices) * sizeof(int32);
    if (Header.Magic != BAKE_RESULT_MAGIC || Header.LayoutVersion != BAKE_RESULT_LAYOUT_VERSION || SizeInBytes != sizeof(FBakeResultHeader) + EntriesSize + Header.DataSize + IndicesSize ||
        Header.ContentHash != HashBytes(Bytes + HASHED_OFFSET, SizeInBytes - HASHED_OFFSET))
    {
        return false;
    }

    const uint8* Entries = Bytes + sizeof(FBakeResultHeader);
    const uint8* Data    = Entries + EntriesSize;
    const uint8* Indices = Data + Header.DataSize;

    OutResult = FOpacityMicromapBakeResult();
    OutResult.bBaked                   = true;
    OutResult.Format                   = static_cast<EOpacityMicromapFormat>(Header.Format);
    OutResult.NumMicroTriangles        = Header.NumMicroTriangles;
    OutResult.NumUnknownMicroTriangles = Header.NumUnknownMicroTriangles;

    OutResult.Entries.Resize(static_cast<int32>(Header.NumEntries));
    OutResult.Data.Resize(static_cast<int32>(Header.DataSize));
    OutResult.Indices.Resize(static_cast<int32>(Header.NumIndices));

    if (EntriesSize > 0)
    {
        Memory::Memcpy(OutResult.Entries.Data(), Entries, EntriesSize);
        Memory::Memcpy(OutResult.Data.Data(), Data, Header.DataSize);
    }

    if (IndicesSize > 0)
    {
        Memory::Memcpy(OutResult.Indices.Data(), Indices, IndicesSize);
    }

    return true;
}

bool FOpacityMicromapBaker::CreateBuildBuffers(const FOpacityMicromapBakeResult& Result, FRHIBufferRef& OutEntryBuffer, FRHIBufferRef& OutDataBuffer)
{
    const EBufferFlags InputFlags = EBufferFlags::Default | EBufferFlags::RayTracingBuildInput | EBufferFlags::ShaderResourceBuffer;
    const uint32       NumEntries = static_cast<uint32>(Result.Entries.Size());

    // Buffers are sized in whole words, so the data is padded to one
    TArray<uint8> PaddedData(Result.Data.Data(), Result.Data.Size());
    PaddedData.Resize(static_cast<int32>(Math::AlignUp<uint32>(static_cast<uint32>(Result.Data.Size()), sizeof(uint32))));

    OutEntryBuffer = RHI::CreateBuffer(FRHIBufferDesc::CreateStructuredBuffer(sizeof(FRHIOpacityMicromapTriangleDesc), NumEntries, InputFlags), ERHIResourceState::Common, Result.Entries.Data());
    OutDataBuffer  = RHI::CreateBuffer(FRHIBufferDesc(InputFlags, sizeof(uint32), PaddedData.Size()), ERHIResourceState::Common, PaddedData.Data());
    return OutEntryBuffer && OutDataBuffer;
}

bool FOpacityMicromapBaker::CreateOpacityMicromap(
    const FOpacityMicromapBakeResult& Result,
    FRHIOpacityMicromapRef&           OutOpacityMicromap,
    FRHIBufferRef&                    OutIndexBuffer,
    EOpacityMicromapIndexFormat&      OutIndexFormat,
    FRHIBufferRef&                    OutEntryBuffer,
    FRHIBufferRef&                    OutDataBuffer)
{
    TArray<uint8> IndexBytes;
    PackIndices(Result, IndexBytes, OutIndexFormat);

    OutIndexBuffer = CreateIndexBuffer(IndexBytes);
    if (!OutIndexBuffer)
    {
        return false;
    }

    OutOpacityMicromap = nullptr;
    OutEntryBuffer     = nullptr;
    OutDataBuffer      = nullptr;
    if (Result.Entries.IsEmpty())
    {
        return true;
    }

    TArray<FRHIOpacityMicromapHistogramEntry> Histogram;
    for (const FRHIOpacityMicromapTriangleDesc& Entry : Result.Entries)
    {
        FRHIOpacityMicromapHistogramEntry* Existing = nullptr;
        for (FRHIOpacityMicromapHistogramEntry& HistogramEntry : Histogram)
        {
            Existing = HistogramEntry.SubdivisionLevel == Entry.SubdivisionLevel ? &HistogramEntry : Existing;
        }

        if (!Existing)
        {
            Existing = &Histogram.Emplace();
            Existing->SubdivisionLevel = Entry.SubdivisionLevel;
            Existing->Format           = Result.Format;
        }

        ++Existing->Count;
    }

    if (!CreateBuildBuffers(Result, OutEntryBuffer, OutDataBuffer))
    {
        return false;
    }

    FRHIOpacityMicromapBuildDesc BuildDesc;
    BuildDesc.OMMDescriptorBuffer            = OutEntryBuffer.Get();
    BuildDesc.OpacityMicroTriangleDataBuffer = OutDataBuffer.Get();
    BuildDesc.HistogramEntries               = Histogram;
    BuildDesc.NumOpacityMicromaps            = static_cast<uint32>(Result.Entries.Size());

    const uint32 FinestLevel = Result.Entries[0].SubdivisionLevel;

    OutOpacityMicromap = RHI::CreateOpacityMicromap(FRHIOpacityMicromapDesc(Result.Format, FinestLevel, BuildDesc, EAccelerationStructureBuildFlags::PreferFastTrace));
    if (!OutOpacityMicromap)
    {
        return false;
    }

    OutOpacityMicromap->SetDebugName(TEXT("RayTracing Opacity Micromap"));
    return true;
}

FOpacityMicromapBaker::FOpacityMicromapBaker()
    : ComputeShader()
    , ComputePipeline()
    , ReadMaskShader()
    , ReadMaskPipeline()
    , RasterSetupShader()
    , RasterSetupPipeline()
    , RasterResolveShader()
    , RasterResolvePipeline()
    , RasterVertexShader()
    , RasterPixelShader()
    , RasterRasterizerState()
    , RasterDepthStencilState()
    , RasterBlendState()
    , RasterPipeline()
{
}

FOpacityMicromapBaker::~FOpacityMicromapBaker()
{
    Release();
}

bool FOpacityMicromapBaker::Initialize()
{
    if (!CreateComputePipeline<FOpacityMicromapBakeComputeCS>(ComputeShader, ComputePipeline))
    {
        return false;
    }

    if (!CreateComputePipeline<FOpacityMicromapReadMaskCS>(ReadMaskShader, ReadMaskPipeline))
    {
        LOG_WARNING("[FOpacityMicromapBaker]: Failed to create the mask read-back, so masks can't be read as the GPU decodes them");
    }

    if (RHI::bSupportsConservativeRasterization && RHI::bSupportsPixelShaderUnorderedAccess && RHI::bSupportsDrawIndirect && !CreateRasterPipeline())
    {
        LOG_WARNING("[FOpacityMicromapBaker]: Failed to create the raster bake, so raster bakes run in compute");
    }

    return true;
}

void FOpacityMicromapBaker::Release()
{
    ComputePipeline.Reset();
    ComputeShader.Reset();
    ReadMaskPipeline.Reset();
    ReadMaskShader.Reset();
    RasterSetupPipeline.Reset();
    RasterSetupShader.Reset();
    RasterResolvePipeline.Reset();
    RasterResolveShader.Reset();
    RasterPipeline.Reset();
    RasterVertexShader.Reset();
    RasterPixelShader.Reset();
    RasterRasterizerState.Reset();
    RasterDepthStencilState.Reset();
    RasterBlendState.Reset();
}

bool FOpacityMicromapBaker::Bake(
    const FOpacityMicromapBakeGeometry&                  Geometry,
    const TArrayView<const FOpacityMicromapBakeRequest>& Requests,
    const FOpacityMicromapBakeSettings&                  Settings,
    TArray<FOpacityMicromapBakeResult>&                  OutResults)
{
    OutResults.Clear();

    if (!ComputePipeline || Requests.IsEmpty() || !Geometry.VertexAttributes || !Geometry.Indices)
    {
        return false;
    }

    FRHIShaderResourceViewRef AttributesView = RHI::CreateShaderResourceView(Geometry.VertexAttributes, FRHIShaderResourceViewDesc::CreateBuffer(0, Geometry.NumVertices));
    FRHIShaderResourceViewRef IndicesView    = RHI::CreateShaderResourceView(Geometry.Indices, FRHIShaderResourceViewDesc::CreateBuffer(0, Geometry.NumIndices, EBufferViewType::ByteAddress));

    if (!AttributesView || !IndicesView)
    {
        return false;
    }

    struct FPendingReadback
    {
        uint32         NumTriangles = 0;
        FRHIBufferRef  DataReadback;
        FRHIBufferRef  StatesReadback;
        FRasterBuffers RasterBuffers;
    };

    // Every request's output holds as many words per triangle as the finest level of any request needs
    uint32 FinestLevel = Settings.MaxSubdivisionLevel;
    for (const FOpacityMicromapBakeRequest& Request : Requests)
    {
        FinestLevel = Math::Max(FinestLevel, Request.MaxSubdivisionLevel.GetValueOrDefault(0u));
    }

    const uint32 WordsPerTriangle = GetWordsPerTriangle(FinestLevel);
    const bool   bRaster          = Settings.Mode == EOpacityMicromapBakeMode::Raster && RasterPipeline;

    FRHICommandList          CommandList;
    TArray<FPendingReadback> Readbacks;
    TArray<FRHIBufferRef>    Outputs;

    for (const FOpacityMicromapBakeRequest& Request : Requests)
    {
        FPendingReadback& Readback = Readbacks.Emplace();

        const FOpacityMicromapBakeMask& Mask         = Request.Mask;
        FRHIShaderResourceView*         TextureView  = Mask.Texture ? Mask.Texture->GetShaderResourceView() : nullptr;
        const uint32                    NumTriangles = Request.NumTriangles;

        const uint32 MaxLevel               = Math::Min(Request.MaxSubdivisionLevel.GetValueOrDefault(Settings.MaxSubdivisionLevel), MAX_SUBDIVISION_LEVEL);
        const float  TexelsPerMicroTriangle = Request.TexelsPerMicroTriangle.GetValueOrDefault(Settings.TexelsPerMicroTriangle);

        if (!TextureView || NumTriangles == 0 || !CanBake(Mask.AddressU, Mask.AddressV, Mask.Filter))
        {
            continue;
        }

        const uint64 DataSize   = uint64(NumTriangles) * WordsPerTriangle * sizeof(uint32);
        const uint64 StatesSize = uint64(NumTriangles) * sizeof(uint32);
        if (DataSize > MAX_OUTPUT_BUFFER_SIZE)
        {
            LOG_WARNING("[FOpacityMicromapBaker]: %u triangles at up to level %u take more than a buffer holds, so they aren't baked", NumTriangles, FinestLevel);
            continue;
        }

        FRHIUnorderedAccessViewRef DataView;
        FRHIUnorderedAccessViewRef StatesView;

        FRHIBufferRef DataBuffer     = CreateOutputBuffer(DataSize, DataView);
        FRHIBufferRef StatesBuffer   = CreateOutputBuffer(StatesSize, StatesView);
        FRHIBufferRef DataReadback   = RHI::CreateBuffer(FRHIBufferDesc::CreateReadbackBuffer(DataSize), ERHIResourceState::CopyDest, nullptr);
        FRHIBufferRef StatesReadback = RHI::CreateBuffer(FRHIBufferDesc::CreateReadbackBuffer(StatesSize), ERHIResourceState::CopyDest, nullptr);

        if (!DataBuffer || !StatesBuffer || !DataReadback || !StatesReadback)
        {
            return false;
        }

        FOpacityMicromapBakeConstants Constants = {};
        Constants.FirstIndex             = Request.FirstIndex;
        Constants.NumTriangles           = NumTriangles;
        Constants.MaxSubdivisionLevel    = MaxLevel;
        Constants.TextureSize[0]         = static_cast<uint32>(Mask.Texture->GetDesc().Extent.X);
        Constants.TextureSize[1]         = static_cast<uint32>(Mask.Texture->GetDesc().Extent.Y);
        Constants.WordsPerTriangle       = WordsPerTriangle;
        Constants.OpacityFactor          = Mask.OpacityFactor;
        Constants.Cutoff                 = ALPHA_CUTOFF;
        Constants.TexelsPerMicroTriangle = TexelsPerMicroTriangle;
        Constants.Channel                = Mask.Channel;
        Constants.bInvert                = Mask.bInvert ? 1 : 0;
        Constants.AddressModeU           = static_cast<uint32>(Mask.AddressU);
        Constants.AddressModeV           = static_cast<uint32>(Mask.AddressV);
        Constants.ViewportSize           = float(RASTER_VIEWPORT_SIZE);
        Constants.RasterWrapPeriod       = float(RASTER_WRAP_PERIOD);
        Constants.Margin                 = GetMargin(Mask.Texture->GetDesc().Format, Mask.OpacityFactor);

        if (bRaster)
        {
            if (!RecordRasterBake(CommandList, Constants, AttributesView.Get(), IndicesView.Get(), TextureView, DataView.Get(), StatesBuffer.Get(), StatesView.Get(), Readback.RasterBuffers))
            {
                return false;
            }
        }
        else
        {
            CommandList.SetComputePipelineState(ComputePipeline.Get());
            CommandList.SetShaderResourceView(ComputeShader.Get(), AttributesView.Get(), 0);
            CommandList.SetShaderResourceView(ComputeShader.Get(), IndicesView.Get(), 1);
            CommandList.SetShaderResourceView(ComputeShader.Get(), TextureView, 2);
            CommandList.SetUnorderedAccessView(ComputeShader.Get(), DataView.Get(), 0);
            CommandList.SetUnorderedAccessView(ComputeShader.Get(), StatesView.Get(), 1);
            DispatchPerTriangle(CommandList, ComputeShader.Get(), Constants);
        }

        const FRHITransitionBarrierDesc ToCopySource[] =
        {
            FRHITransitionBarrierDesc::CreateBuffer(DataBuffer.Get(), ERHIResourceState::UnorderedAccess, ERHIResourceState::CopySource),
            FRHITransitionBarrierDesc::CreateBuffer(StatesBuffer.Get(), ERHIResourceState::UnorderedAccess, ERHIResourceState::CopySource),
        };

        CommandList.TransitionBarrier(ToCopySource);
        CommandList.CopyBuffer(DataReadback.Get(), DataBuffer.Get(), FRHIBufferCopyDesc(0, 0, DataSize));
        CommandList.CopyBuffer(StatesReadback.Get(), StatesBuffer.Get(), FRHIBufferCopyDesc(0, 0, StatesSize));

        Readback.NumTriangles   = NumTriangles;
        Readback.DataReadback   = ::Move(DataReadback);
        Readback.StatesReadback = ::Move(StatesReadback);

        Outputs.Add(::Move(DataBuffer));
        Outputs.Add(::Move(StatesBuffer));
    }

    FRHIFenceRef Fence = RHI::CreateFence();
    if (!Fence)
    {
        return false;
    }

    CommandList.WriteFence(Fence.Get());

    FRHICommandListExecutor::Get().ExecuteCommandList(CommandList);
    FRHICommandListExecutor::Get().WaitForCommands();

    if (!Fence->Wait())
    {
        return false;
    }

    for (const FPendingReadback& Readback : Readbacks)
    {
        FOpacityMicromapBakeResult& Result = OutResults.Emplace();
        if (Readback.NumTriangles == 0)
        {
            continue;
        }

        const uint64  DataSize   = uint64(Readback.NumTriangles) * WordsPerTriangle * sizeof(uint32);
        const uint64  StatesSize = uint64(Readback.NumTriangles) * sizeof(uint32);
        const uint8*  Data       = static_cast<const uint8*>(Readback.DataReadback->Map(0, DataSize));
        const uint32* States     = static_cast<const uint32*>(Readback.StatesReadback->Map(0, StatesSize));

        if (Data && States)
        {
            PackResult(Data, States, Readback.NumTriangles, WordsPerTriangle, Settings, Result);
        }

        if (Data)
        {
            Readback.DataReadback->Unmap(0, DataSize);
        }

        if (States)
        {
            Readback.StatesReadback->Unmap(0, StatesSize);
        }
    }

    return true;
}

bool FOpacityMicromapBaker::ReadMask(FRHITexture* Texture, uint32 Channel, TArray<float>& OutValues)
{
    OutValues.Clear();

    FRHIShaderResourceView* TextureView = Texture ? Texture->GetShaderResourceView() : nullptr;
    if (!ReadMaskPipeline || !TextureView)
    {
        return false;
    }

    const uint32 Width  = static_cast<uint32>(Texture->GetDesc().Extent.X);
    const uint32 Height = static_cast<uint32>(Texture->GetDesc().Extent.Y);
    const uint64 Size   = uint64(Width) * Height * sizeof(float);

    FRHIUnorderedAccessViewRef ValuesView;
    FRHIBufferRef ValuesBuffer   = CreateOutputBuffer(Size, ValuesView);
    FRHIBufferRef ValuesReadback = RHI::CreateBuffer(FRHIBufferDesc::CreateReadbackBuffer(Size), ERHIResourceState::CopyDest, nullptr);
    FRHIFenceRef  Fence          = RHI::CreateFence();
    if (!ValuesBuffer || !ValuesReadback || !Fence)
    {
        return false;
    }

    FOpacityMicromapBakeConstants Constants = {};
    Constants.TextureSize[0] = Width;
    Constants.TextureSize[1] = Height;
    Constants.Channel        = Channel;

    FRHICommandList CommandList;
    CommandList.SetComputePipelineState(ReadMaskPipeline.Get());
    CommandList.SetShaderResourceView(ReadMaskShader.Get(), TextureView, 2);
    CommandList.SetUnorderedAccessView(ReadMaskShader.Get(), ValuesView.Get(), 0);
    CommandList.SetShaderConstants(ReadMaskShader.Get(), &Constants, sizeof(Constants) / sizeof(uint32));
    CommandList.Dispatch((Width + READ_MASK_GROUP_SIZE - 1) / READ_MASK_GROUP_SIZE, (Height + READ_MASK_GROUP_SIZE - 1) / READ_MASK_GROUP_SIZE, 1);

    const FRHITransitionBarrierDesc ToCopySource[] =
    {
        FRHITransitionBarrierDesc::CreateBuffer(ValuesBuffer.Get(), ERHIResourceState::UnorderedAccess, ERHIResourceState::CopySource),
    };

    CommandList.TransitionBarrier(ToCopySource);
    CommandList.CopyBuffer(ValuesReadback.Get(), ValuesBuffer.Get(), FRHIBufferCopyDesc(0, 0, Size));
    CommandList.WriteFence(Fence.Get());

    FRHICommandListExecutor::Get().ExecuteCommandList(CommandList);
    FRHICommandListExecutor::Get().WaitForCommands();

    const float* Values = Fence->Wait() ? static_cast<const float*>(ValuesReadback->Map(0, Size)) : nullptr;
    if (!Values)
    {
        return false;
    }

    OutValues.Resize(static_cast<int32>(uint64(Width) * Height));
    Memory::Memcpy(OutValues.Data(), Values, Size);
    ValuesReadback->Unmap(0, Size);
    return true;
}

bool FOpacityMicromapBaker::CreateRasterPipeline()
{
    if (!CreateComputePipeline<FOpacityMicromapBakeRasterSetupCS>(RasterSetupShader, RasterSetupPipeline) ||
        !CreateComputePipeline<FOpacityMicromapBakeRasterResolveCS>(RasterResolveShader, RasterResolvePipeline))
    {
        return false;
    }

    RasterVertexShader = FShaderCache::Get().GetShader<FOpacityMicromapBakeRasterVS>();
    RasterPixelShader  = FShaderCache::Get().GetShader<FOpacityMicromapBakeRasterPS>();
    if (!RasterVertexShader || !RasterPixelShader)
    {
        return false;
    }

    FRHIRasterizerStateDesc RasterizerDesc;
    RasterizerDesc.CullMode                  = ECullMode::None;
    RasterizerDesc.bDepthClipEnable          = false;
    RasterizerDesc.bEnableConservativeRaster = true;

    FRHIDepthStencilStateDesc DepthStencilDesc;
    DepthStencilDesc.DepthFunc         = EComparisonFunc::Always;
    DepthStencilDesc.bDepthEnable      = false;
    DepthStencilDesc.bDepthWriteEnable = false;

    RasterRasterizerState   = RHI::CreateRasterizerState(RasterizerDesc);
    RasterDepthStencilState = RHI::CreateDepthStencilState(DepthStencilDesc);
    RasterBlendState        = RHI::CreateBlendState(FRHIBlendStateDesc());
    if (!RasterRasterizerState || !RasterDepthStencilState || !RasterBlendState)
    {
        return false;
    }

    FRHIGraphicsPipelineStateDesc PipelineDesc;
    PipelineDesc.VertexShader      = RasterVertexShader.Get();
    PipelineDesc.PixelShader       = RasterPixelShader.Get();
    PipelineDesc.RasterizerState   = RasterRasterizerState.Get();
    PipelineDesc.DepthStencilState = RasterDepthStencilState.Get();
    PipelineDesc.BlendState        = RasterBlendState.Get();
    PipelineDesc.PrimitiveTopology = EPrimitiveTopology::TriangleList;

    RasterPipeline = RHI::CreateGraphicsPipelineState(PipelineDesc);
    if (!RasterPipeline)
    {
        return false;
    }

    RasterPipeline->SetDebugName(TEXT("FOpacityMicromapBakeRaster"));
    return true;
}

bool FOpacityMicromapBaker::RecordRasterBake(
    FRHICommandList&                     CommandList,
    const FOpacityMicromapBakeConstants& Constants,
    FRHIShaderResourceView*              AttributesView,
    FRHIShaderResourceView*              IndicesView,
    FRHIShaderResourceView*              TextureView,
    FRHIUnorderedAccessView*             DataView,
    FRHIBuffer*                          StatesBuffer,
    FRHIUnorderedAccessView*             StatesView,
    FRasterBuffers&                      OutBuffers)
{
    // A list of triangles per level, as long as the request in case every triangle lands on one level
    const uint32 NumLevelEntries = (Constants.MaxSubdivisionLevel + 1) * Constants.NumTriangles;
    const uint32 NumFlagWords    = Constants.NumTriangles * Constants.WordsPerTriangle;

    FRHIDrawIndirectParameters Arguments[MAX_SUBDIVISION_LEVEL + 1];
    for (uint32 Level = 0; Level <= MAX_SUBDIVISION_LEVEL; ++Level)
    {
        Arguments[Level].VertexCountPerInstance = 3 * GetNumMicroTriangles(Level);
    }

    const EBufferFlags ListFlags      = EBufferFlags::Default | EBufferFlags::UnorderedAccessBuffer | EBufferFlags::ShaderResourceBuffer;
    const EBufferFlags ArgumentsFlags = EBufferFlags::Default | EBufferFlags::UnorderedAccessBuffer | EBufferFlags::IndirectArguments | EBufferFlags::CopyDest;
    const EBufferFlags FlagsFlags     = EBufferFlags::Default | EBufferFlags::UnorderedAccessBuffer;

    OutBuffers.LevelLists        = RHI::CreateBuffer(FRHIBufferDesc(ListFlags, sizeof(uint32), uint64(NumLevelEntries) * sizeof(uint32)), ERHIResourceState::UnorderedAccess, nullptr);
    OutBuffers.IndirectArguments = RHI::CreateBuffer(FRHIBufferDesc(ArgumentsFlags, sizeof(uint32), sizeof(Arguments)), ERHIResourceState::CopyDest, nullptr);
    OutBuffers.Flags             = RHI::CreateBuffer(FRHIBufferDesc(FlagsFlags, sizeof(uint32), uint64(NumFlagWords) * sizeof(uint32)), ERHIResourceState::UnorderedAccess, nullptr);

    if (!OutBuffers.LevelLists || !OutBuffers.IndirectArguments || !OutBuffers.Flags)
    {
        return false;
    }

    OutBuffers.LevelListsSRV        = RHI::CreateShaderResourceView(OutBuffers.LevelLists.Get(), FRHIShaderResourceViewDesc::CreateBuffer(0, NumLevelEntries, EBufferViewType::ByteAddress));
    OutBuffers.LevelListsUAV        = RHI::CreateUnorderedAccessView(OutBuffers.LevelLists.Get(), FRHIUnorderedAccessViewDesc::CreateBuffer(0, NumLevelEntries, EBufferViewType::ByteAddress));
    OutBuffers.IndirectArgumentsUAV = RHI::CreateUnorderedAccessView(OutBuffers.IndirectArguments.Get(), FRHIUnorderedAccessViewDesc::CreateBuffer(0, sizeof(Arguments) / sizeof(uint32), EBufferViewType::ByteAddress));
    OutBuffers.FlagsUAV             = RHI::CreateUnorderedAccessView(OutBuffers.Flags.Get(), FRHIUnorderedAccessViewDesc::CreateBuffer(0, NumFlagWords, EBufferViewType::ByteAddress));

    if (!OutBuffers.LevelListsSRV || !OutBuffers.LevelListsUAV || !OutBuffers.IndirectArgumentsUAV || !OutBuffers.FlagsUAV)
    {
        return false;
    }

    // Each level's draw starts without instances, three vertices per micro-triangle; the setup adds an instance per triangle
    CommandList.UpdateBuffer(OutBuffers.IndirectArguments.Get(), FBufferRegion(0, sizeof(Arguments)), Arguments);
    CommandList.TransitionBarrier(FRHITransitionBarrierDesc::CreateBuffer(OutBuffers.IndirectArguments.Get(), ERHIResourceState::CopyDest, ERHIResourceState::UnorderedAccess));

    CommandList.SetComputePipelineState(RasterSetupPipeline.Get());
    CommandList.SetShaderResourceView(RasterSetupShader.Get(), AttributesView, 0);
    CommandList.SetShaderResourceView(RasterSetupShader.Get(), IndicesView, 1);
    CommandList.SetUnorderedAccessView(RasterSetupShader.Get(), StatesView, 1);
    CommandList.SetUnorderedAccessView(RasterSetupShader.Get(), OutBuffers.LevelListsUAV.Get(), 2);
    CommandList.SetUnorderedAccessView(RasterSetupShader.Get(), OutBuffers.IndirectArgumentsUAV.Get(), 3);
    CommandList.SetUnorderedAccessView(RasterSetupShader.Get(), OutBuffers.FlagsUAV.Get(), 4);
    DispatchPerTriangle(CommandList, RasterSetupShader.Get(), Constants);

    const FRHITransitionBarrierDesc AfterSetup[] =
    {
        FRHITransitionBarrierDesc::CreateBuffer(OutBuffers.IndirectArguments.Get(), ERHIResourceState::UnorderedAccess, ERHIResourceState::IndirectArgument),
        FRHITransitionBarrierDesc::CreateBuffer(OutBuffers.LevelLists.Get(), ERHIResourceState::UnorderedAccess, ERHIResourceState::NonPixelShaderResource),
    };

    CommandList.TransitionBarrier(AfterSetup);
    CommandList.UnorderedAccessBarrier(OutBuffers.Flags.Get());
    CommandList.UnorderedAccessBarrier(StatesBuffer);

    FRHIBeginRenderPassDesc RenderPassDesc;
    RenderPassDesc.RenderAreaWidth  = RASTER_VIEWPORT_SIZE;
    RenderPassDesc.RenderAreaHeight = RASTER_VIEWPORT_SIZE;

    CommandList.BeginRenderPass(RenderPassDesc);
    CommandList.SetViewport(FViewportRegion(float(RASTER_VIEWPORT_SIZE), float(RASTER_VIEWPORT_SIZE), 0.0f, 0.0f, 0.0f, 1.0f));
    CommandList.SetScissorRect(FScissorRegion(float(RASTER_VIEWPORT_SIZE), float(RASTER_VIEWPORT_SIZE), 0.0f, 0.0f));
    CommandList.SetGraphicsPipelineState(RasterPipeline.Get());
    CommandList.SetShaderResourceView(RasterVertexShader.Get(), AttributesView, 0);
    CommandList.SetShaderResourceView(RasterVertexShader.Get(), IndicesView, 1);
    CommandList.SetShaderResourceView(RasterVertexShader.Get(), OutBuffers.LevelListsSRV.Get(), 3);
    CommandList.SetShaderResourceView(RasterPixelShader.Get(), TextureView, 2);
    CommandList.SetUnorderedAccessView(RasterPixelShader.Get(), OutBuffers.FlagsUAV.Get(), 4);

    FOpacityMicromapBakeConstants DrawConstants = Constants;
    for (uint32 Level = 0; Level <= Constants.MaxSubdivisionLevel; ++Level)
    {
        DrawConstants.Level           = Level;
        DrawConstants.LevelListOffset = Level * Constants.NumTriangles;
        CommandList.SetShaderConstants(RasterVertexShader.Get(), &DrawConstants, sizeof(DrawConstants) / sizeof(uint32));
        CommandList.DrawIndirect(OutBuffers.IndirectArguments.Get(), uint64(Level) * sizeof(FRHIDrawIndirectParameters), 1);
    }

    CommandList.EndRenderPass();
    CommandList.UnorderedAccessBarrier(OutBuffers.Flags.Get());

    CommandList.SetComputePipelineState(RasterResolvePipeline.Get());
    CommandList.SetShaderResourceView(RasterResolveShader.Get(), AttributesView, 0);
    CommandList.SetShaderResourceView(RasterResolveShader.Get(), IndicesView, 1);
    CommandList.SetShaderResourceView(RasterResolveShader.Get(), TextureView, 2);
    CommandList.SetUnorderedAccessView(RasterResolveShader.Get(), DataView, 0);
    CommandList.SetUnorderedAccessView(RasterResolveShader.Get(), StatesView, 1);
    CommandList.SetUnorderedAccessView(RasterResolveShader.Get(), OutBuffers.FlagsUAV.Get(), 4);
    DispatchPerTriangle(CommandList, RasterResolveShader.Get(), Constants);
    return true;
}
