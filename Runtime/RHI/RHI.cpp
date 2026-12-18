#include "Core/Misc/ConsoleManager.h"
#include "RHI/RHI.h"
#include "RHI/RHICommandList.h"
#include "RHI/RHIValidation.h"
#include "Core/Modules/ModuleImplementation.h"

IMPLEMENT_ENGINE_MODULE(FRHIModule, RHI);

static TAutoConsoleVariable<bool> CVarEnableDebugLayer(
    TEXT("RHI.EnableDebugLayer"),
    TEXT("Enables the DebugLayer for the RHI"),
    false);

static TAutoConsoleVariable<bool> CVarEnableValidation(
    TEXT("RHI.EnableValidation"),
    TEXT("Enables the custom RHI-validation"),
    false);

static TAutoConsoleVariable<FString> CVarType(
    TEXT("RHI.Type"), 
    TEXT("Selects the RHI Layer to use"),
    TEXT("Unknown"));

static FRHIModule* LoadNullRHI()
{
    return FModuleManager::Get().LoadModule<FRHIModule>(TEXT("NullRHI"));
}

static ERHIType GetRHITypeFromConfig()
{
    const FString RHITypeString = CVarType->GetString();
    if (RHITypeString.Equals(TEXT("D3D12"), EStringCaseType::NoCase))
    {
        return ERHIType::D3D12;
    }
    else if (RHITypeString.Equals(TEXT("D3D11"), EStringCaseType::NoCase))
    {
        return ERHIType::D3D11;
    }
    else if (RHITypeString.Equals(TEXT("Vulkan"), EStringCaseType::NoCase))
    {
        return ERHIType::Vulkan;
    }
    else if (RHITypeString.Equals(TEXT("Metal"), EStringCaseType::NoCase))
    {
        return ERHIType::Metal;
    }
    else if (RHITypeString.Equals(TEXT("Null"), EStringCaseType::NoCase))
    {
        return ERHIType::Null;
    }

    return ERHIType::Unknown;
}

static ERHIType GetPlatformDefaultRHI()
{
#if PLATFORM_WINDOWS
    return ERHIType::D3D12;
#elif PLATFORM_MACOS
    return ERHIType::Vulkan;
#else
    return ERHIType::Null;
#endif
}

bool RHI::IsRHISupportedByPlatform(ERHIType RHIType)
{
    switch(RHIType)
    {
        case ERHIType::D3D12:
        case ERHIType::D3D11:
        {
        #if PLATFORM_WINDOWS
            return true;
        #else 
            return false;
        #endif
        }

        case ERHIType::Metal:
        {
        #if PLATFORM_MACOS
            return true;
        #else 
            return false;
        #endif
        }

        case ERHIType::Vulkan:
        case ERHIType::Null:
        {
            // Vulkan and NullRHI are valid on all platforms
            return true;
        }

        default:
        {
            // Invalid RHI type
            return false;
        }
    }
}

EShaderOutputLanguage RHI::GetShaderOutputLanguage(ERHIType RHIType)
{
    switch (RHIType)
    {
        case ERHIType::Metal:
            return EShaderOutputLanguage::MSL;
        
        case ERHIType::Vulkan:
            return EShaderOutputLanguage::SPIRV;
        
        case ERHIType::D3D11:
            return EShaderOutputLanguage::DXBC;
        
        case ERHIType::D3D12:
        case ERHIType::Null:
        default:
            return EShaderOutputLanguage::DXIL;
    }
}

EShaderOutputLanguage RHI::GetShaderOutputLanguage()
{
    return RHI::IsInitialized() 
        ? GetShaderOutputLanguage(RHI::Device->GetRHIType()) 
        : EShaderOutputLanguage::DXIL;
}

static ERHIType GetRHIType()
{
    ERHIType RHIType = GetRHITypeFromConfig();

    const bool bIsRHISupported = RHI::IsRHISupportedByPlatform(RHIType);
    if (RHIType == ERHIType::Unknown || !bIsRHISupported)
    {
        switch(RHIType)
        {
            case ERHIType::D3D12:
            {
                LOG_ERROR("D3D12RHI Is not supported on this platform, falling back to default RHI for the platform");
                break;
            }

            case ERHIType::D3D11:
            {
                LOG_ERROR("D3D11RHI Is not supported on this platform, falling back to default RHI for the platform");
                break;
            }

            case ERHIType::Metal:
            {
                LOG_ERROR("MetalRHI Is not supported on this platform, falling back to default RHI for the platform");
                break;
            }

            case ERHIType::Vulkan:
            {
                LOG_ERROR("VulkanRHI Is not supported on this platform, falling back to default RHI for the platform");
                break;
            }

            case ERHIType::Null:
            {
                LOG_ERROR("NullRHI Is not supported on this platform, falling back to default RHI for the platform");
                break;
            }

            default:
            {
                LOG_ERROR("Trying to load unknown RHI-module, falling back to default RHI for the platform");
                break;
            }
        }

        return GetPlatformDefaultRHI();
    }

    return RHIType;
}


RHI_API void RHI::DumpCapabilities()
{
    const auto YesNo = [](bool bBoolean) -> const CHAR_T*
    {
        return bBoolean ? TEXT("Yes") : TEXT("No");
    };

    LOG_INFO("[RHI] ---------------------------------- Device Feature Support ----------------------------------");

    // -------------------------------------------------------------------------------------------
    // Shader / Pipeline Features
    // -------------------------------------------------------------------------------------------

    LOG_INFO("[RHI] Max Shader Model                          : %s", ToString(RHI::MaxShaderModel));
    LOG_INFO("[RHI] Geometry Shaders                          : %s", YesNo(RHI::bSupportsGeometryShaders));
    LOG_INFO("[RHI] Tessellation                              : %s", YesNo(RHI::bSupportsTessellation));
    LOG_INFO("[RHI]   Max Patch Control Points                : %u", RHI::MaxPatchControlPoints);
    LOG_INFO("[RHI] SV_RenderTargetArrayIndex from VS         : %s", YesNo(RHI::bSupportRenderTargetArrayIndexFromVertexShader));
    LOG_INFO("[RHI] Conservative Rasterization                : %s", YesNo(RHI::bSupportsConservativeRasterization));
    LOG_INFO("[RHI] Pixel Shader UAVs                         : %s", YesNo(RHI::bSupportsPixelShaderUnorderedAccess));
    LOG_INFO("[RHI] Bindless                                  : %s", YesNo(RHI::bSupportsBindless));

    // -------------------------------------------------------------------------------------------
    // View Instancing
    // -------------------------------------------------------------------------------------------

    LOG_INFO("[RHI] View Instancing                           : %s", YesNo(RHI::bSupportsViewInstancing));
    LOG_INFO("[RHI]   Max View Instances                      : %u", RHI::MaxViewInstanceCount);

    // -------------------------------------------------------------------------------------------
    // Ray Tracing
    // -------------------------------------------------------------------------------------------
    LOG_INFO("[RHI] Ray Tracing                               : %s", YesNo(RHI::bSupportsRayTracing));
    LOG_INFO("[RHI]   Ray Tracing Pipeline                    : %s", YesNo(RHI::bSupportsRayTracingPipeline));
    LOG_INFO("[RHI]   Tier                                    : %s", ToString(RHI::RayTracingTier));
    LOG_INFO("[RHI]   Max Recursion Depth                     : %u", RHI::RayTracingMaxRecursionDepth);
    
    RHI::DumpRayTracingCapabilities();
    
    // -------------------------------------------------------------------------------------------
    // Transparent Surfaces
    // -------------------------------------------------------------------------------------------

    LOG_INFO("[RHI] Transparent SwapChain                     : %s", YesNo(RHI::bSupportsTransparentSwapChain));

    // -------------------------------------------------------------------------------------------
    // Variable Rate Shading (VRS)
    // -------------------------------------------------------------------------------------------

    LOG_INFO("[RHI] Variable Rate Shading                     : %s", YesNo(RHI::bSupportsVRS));
    LOG_INFO("[RHI]   Tier                                    : %s", ToString(RHI::ShadingRateTier));
    LOG_INFO("[RHI]   Shading Rate Image Tile Size            : %u", RHI::ShadingRateImageTileSize);

    // -------------------------------------------------------------------------------------------
    // Sampler Feedback
    // -------------------------------------------------------------------------------------------

    LOG_INFO("[RHI] Sampler Feedback                          : %s", YesNo(RHI::bSupportsSamplerFeedback));
    LOG_INFO("[RHI]   Tier                                    : %s", ToString(RHI::SamplerFeedbackTier));

    // -------------------------------------------------------------------------------------------
    // Programmable Sample Positions
    // -------------------------------------------------------------------------------------------

    LOG_INFO("[RHI] Programmable Sample Positions             : %s", YesNo(RHI::bSupportsProgrammableSamplePositions));
    LOG_INFO("[RHI]   Tier                                    : %s", ToString(RHI::SamplePositionsTier));
    LOG_INFO("[RHI]   Max Grid Size                           : %ux%u", RHI::MaxSamplePositionGridWidth, RHI::MaxSamplePositionGridHeight);
    LOG_INFO("[RHI]   Supported Sample Counts (mask)          : 0x%X", RHI::SupportedSamplePositionSampleCounts);

    // -------------------------------------------------------------------------------------------
    // Depth Bounds Test
    // -------------------------------------------------------------------------------------------

    LOG_INFO("[RHI] Depth Bounds Test                         : %s", YesNo(RHI::bSupportsDepthBoundsTest));

    // -------------------------------------------------------------------------------------------
    // Draw Indirect
    // -------------------------------------------------------------------------------------------

    LOG_INFO("[RHI] DrawIndirect                              : %s", YesNo(RHI::bSupportsDrawIndirect));
    LOG_INFO("[RHI]   DrawIndirectCount                       : %s", YesNo(RHI::bSupportsDrawIndirectCount));
    LOG_INFO("[RHI]   DispatchIndirect                        : %s", YesNo(RHI::bSupportsDispatchIndirect));
    LOG_INFO("[RHI]   DispatchMeshIndirect                    : %s", YesNo(RHI::bSupportsDispatchMeshIndirect));
    LOG_INFO("[RHI]   DispatchMeshIndirectCount               : %s", YesNo(RHI::bSupportsDispatchMeshIndirectCount));
    LOG_INFO("[RHI]   Max Draw Commands Per Indirect Call     : %u", RHI::MaxDrawIndirectCommandCount);
    LOG_INFO("[RHI]   Max Mesh Commands Per Indirect Call     : %u", RHI::MaxDispatchMeshIndirectCommandCount);

    // -------------------------------------------------------------------------------------------
    // Texture / Image Limits
    // -------------------------------------------------------------------------------------------

    LOG_INFO("[RHI] Texture / Image Limits:");
    LOG_INFO("[RHI]   Texture1D:  MaxWidth                    : %u", RHI::MaxTexture1DSize);
    LOG_INFO("[RHI]               MaxArrayLayers              : %u", RHI::MaxTexture1DArrayLayers);
    LOG_INFO("[RHI]   Texture2D:  MaxSize (W/H)               : %u", RHI::MaxTexture2DSize);
    LOG_INFO("[RHI]               MaxArrayLayers              : %u", RHI::MaxTexture2DArrayLayers);
    LOG_INFO("[RHI]   Texture3D:  MaxWidth                    : %u", RHI::MaxTexture3DWidth);
    LOG_INFO("[RHI]               MaxHeight                   : %u", RHI::MaxTexture3DHeight);
    LOG_INFO("[RHI]               MaxDepth                    : %u", RHI::MaxTexture3DDepth);
    LOG_INFO("[RHI]   CubeTexure: MaxFaceResolution           : %u", RHI::MaxCubeTextureSize);
    LOG_INFO("[RHI]               MaxCubeArrayCount           : %u", RHI::MaxCubeArrayCount);

    // -------------------------------------------------------------------------------------------
    // Buffer / Memory Limits
    // -------------------------------------------------------------------------------------------

    LOG_INFO("[RHI] Buffer / Memory Limits:");
    LOG_INFO("[RHI]   MaxBufferSize                           : %llu", static_cast<uint64>(RHI::MaxBufferSize)); 
    LOG_INFO("[RHI]   ConstantBuffer:   MaxSize               : %u", RHI::MaxConstantBufferSize); 
    LOG_INFO("[RHI]   StorageBuffer:    MaxSize               : %llu", static_cast<uint64>(RHI::MaxStorageBufferSize));
    LOG_INFO("[RHI]   StructuredBuffer: MinStride             : %u", RHI::StructuredBufferMinStride);
    LOG_INFO("[RHI]                     MaxStride             : %u", RHI::StructuredBufferMaxStride);
    LOG_INFO("[RHI]   RawBuffer:        RequiredAlignment     : %u", RHI::RawBufferRequiredAlignment);
    LOG_INFO("[RHI] --------------------------------------------------------------------------------------------");
}


RHI_API FRHIDevice* RHI::Device = nullptr;

bool RHI::Initialize()
{
    // Select RHI
    ERHIType RHIType = GetRHIType();

    // Load Selected RHI
    FRHIModule* RHIModule = nullptr;
    if (RHIType == ERHIType::D3D12)
    {
        RHIModule = FModuleManager::Get().LoadModule<FRHIModule>(TEXT("D3D12RHI"));
    }
    else if (RHIType == ERHIType::D3D11)
    {
        RHIModule = FModuleManager::Get().LoadModule<FRHIModule>(TEXT("D3D11RHI"));
    }
    else if (RHIType == ERHIType::Vulkan)
    {
        RHIModule = FModuleManager::Get().LoadModule<FRHIModule>(TEXT("VulkanRHI"));
    }
    else if (RHIType == ERHIType::Metal)
    {
        RHIModule = FModuleManager::Get().LoadModule<FRHIModule>(TEXT("MetalRHI"));
    }
    else if (RHIType == ERHIType::Null)
    {
        RHIModule = LoadNullRHI();
    }

    if (!RHIModule)
    {
        LOG_WARNING("[RHIInitialize] Failed to load RHI, trying to load NullRHI");

        RHIModule = LoadNullRHI();
        if (!RHIModule)
        {
            LOG_ERROR("[RHIInitialize] Failed to load RHI and fallback, the application has to terminate");
            return false;
        }
    }

    FRHIDevice* LocalRHI = RHIModule->CreateDevice();
    if (!LocalRHI)
    {
        LOG_ERROR("[RHIInitialize] Failed to create RHIInterface, the application has to terminate");
        return false;
    }

    // Create the validation interface if chosen
    if (CVarEnableValidation.GetValue())
    {
        FRHIValidationDevice* ValidationDevice = new FRHIValidationDevice(LocalRHI);
        LocalRHI = ValidationDevice;
    }

    Device = LocalRHI;

    // The cache lives and dies with the device, so no call site can observe a half-initialized cache
    if (!FRHIPipelineStateCache::Initialize())
    {
        return false;
    }

    // Initialize the CommandListExecutor
    if (!FRHICommandListExecutor::Initialize())
    {
        return false;
    }

    CHECK(RHI::bSupportsRayTracing == (RHI::bSupportsRayTracingPipeline || RHI::bSupportsInlineRayTracing));

    // Log features of the loaded device and RHI
    DumpCapabilities();
    return true;
}

void RHI::Release()
{
    // Released before the flush below, so the objects it holds are among those the executor drains
    FRHIPipelineStateCache::Release();

    // The RHI-implementation might need the executor in the destructor so we flush before we delete it
    if (FRHICommandListExecutor::IsInitialized())
    {
        FRHICommandListExecutor::Get().FlushDeletedResources();
    }

    SAFE_DELETE(Device);

    FRHICommandListExecutor::Release();
}
