#include "RHI/RHI.h"
#include "Renderer/Settings/RenderFeatureSettings.h"
#include "Renderer/Graph/SceneRenderGraphContext.h"
#include "Renderer/Graph/PassResources.h"
#include "Renderer/Passes/RayTracing/RayTracingPrimaryDebugPass.h"
#include "Renderer/Shaders/RayTracingShaders.h"
#include "RendererCore/RenderGraph/RenderGraphBuilder.h"

FRayTracingPrimaryDebugPass::FRayTracingPrimaryDebugPass(FSceneRenderer* InRenderer)
    : FRenderPass(InRenderer)
{
}

FRayTracingPrimaryDebugPass::~FRayTracingPrimaryDebugPass()
{
    Release();
}

bool FRayTracingPrimaryDebugPass::Initialize(FFrameResources& /*Resources*/)
{
    if (!RHI::bSupportsInlineRayTracing || !RHI::bSupportsBindless)
    {
        return true;
    }

    PrimaryRayDebugShader = FShaderCache::Get().GetShader<FPrimaryRayDebugCS>();
    if (PrimaryRayDebugShader)
    {
        FRHIComputePipelineStateDesc PSODesc;
        PSODesc.Shader = PrimaryRayDebugShader.Get();

        PrimaryRayDebugPipeline = RHI::CreateComputePipelineState(PSODesc);
        if (PrimaryRayDebugPipeline)
        {
            PrimaryRayDebugPipeline->SetDebugName(TEXT("RT Primary-Ray Debug PSO"));
        }
        else
        {
            PrimaryRayDebugShader.Reset();
        }
    }

    if (!PrimaryRayDebugPipeline)
    {
        LOG_WARNING("[RayTracingPrimaryDebug]: Primary-ray debug pipeline unavailable. The RT primary-ID debug view will be disabled");
    }

    OpacityMicromapDebugShader = FShaderCache::Get().GetShader<FOpacityMicromapDebugCS>();
    if (OpacityMicromapDebugShader)
    {
        FRHIComputePipelineStateDesc PSODesc;
        PSODesc.Shader = OpacityMicromapDebugShader.Get();

        OpacityMicromapDebugPipeline = RHI::CreateComputePipelineState(PSODesc);
        if (OpacityMicromapDebugPipeline)
        {
            OpacityMicromapDebugPipeline->SetDebugName(TEXT("RT Opacity Micromap Debug PSO"));
        }
        else
        {
            OpacityMicromapDebugShader.Reset();
        }
    }

    if (!OpacityMicromapDebugPipeline)
    {
        LOG_WARNING("[RayTracingPrimaryDebug]: Opacity micromap debug pipeline unavailable. The opacity micromap debug view will be disabled");
    }

    return true;
}

void FRayTracingPrimaryDebugPass::Release()
{
    PrimaryRayDebugPipeline.Reset();
    PrimaryRayDebugShader.Reset();
    OpacityMicromapDebugPipeline.Reset();
    OpacityMicromapDebugShader.Reset();
}

bool FRayTracingPrimaryDebugPass::IsEnabled(const FSceneRenderView& SceneRenderView) const
{
    return RenderSettings::IsRayTracingEnabled() && (
        (PrimaryRayDebugPipeline && SceneRenderView.DebugView == FSceneRenderView::EDebugView::RayTracingPrimaryID) ||
        (OpacityMicromapDebugPipeline && SceneRenderView.DebugView == FSceneRenderView::EDebugView::RayTracingOpacityMicromaps));
}

bool FRayTracingPrimaryDebugPass::IsOpacityMicromapViewEnabled(const FSceneRenderView& SceneRenderView) const
{
    return IsEnabled(SceneRenderView) && SceneRenderView.DebugView == FSceneRenderView::EDebugView::RayTracingOpacityMicromaps;
}

void FRayTracingPrimaryDebugPass::Record(FRHICommandList& CommandList, FFrameResources& Resources, FSceneRenderView::EDebugView DebugView)
{
    if (!Resources.RayTracingScene || !Resources.RayTracingOutput)
    {
        return;
    }

    const bool         bOpacityMicromaps = DebugView == FSceneRenderView::EDebugView::RayTracingOpacityMicromaps;
    FRHIComputeShader* Shader            = bOpacityMicromaps ? OpacityMicromapDebugShader.Get() : PrimaryRayDebugShader.Get();
    FRHITexture*       Output            = Resources.RayTracingOutput.Get();

    CommandList.SetComputePipelineState(bOpacityMicromaps ? OpacityMicromapDebugPipeline.Get() : PrimaryRayDebugPipeline.Get());
    CommandList.SetConstantBuffer(Shader, Resources.CameraBuffer.Get(), 0);
    CommandList.SetShaderResourceView(Shader, Resources.RayTracingScene->GetShaderResourceView(), 0);

    if (Resources.MaterialDataBufferSRV && !bOpacityMicromaps)
    {
        CommandList.SetShaderResourceView(Shader, Resources.MaterialDataBufferSRV.Get(), 8);
    }

    if (Resources.RayTracingGeometryTableSRV)
    {
        CommandList.SetShaderResourceView(Shader, Resources.RayTracingGeometryTableSRV.Get(), 9);
    }

    CommandList.SetUnorderedAccessView(Shader, Output->GetUnorderedAccessView(), 0);

    const uint32 Width  = Output->GetDesc().Extent.X;
    const uint32 Height = Output->GetDesc().Extent.Y;

    constexpr uint32 ThreadCount = 8;
    const uint32 DispatchWidth   = Math::DivideByMultiple<uint32>(Width, ThreadCount);
    const uint32 DispatchHeight  = Math::DivideByMultiple<uint32>(Height, ThreadCount);

    CommandList.Dispatch(DispatchWidth, DispatchHeight, 1);
}

void FRayTracingPrimaryDebugPass::AddRenderGraphPass(FRenderGraphBuilder& GraphBuilder, const FSceneRenderGraphContext& Context)
{
    const bool bEnablePass =
        Context.View &&
        IsEnabled(*Context.View) &&
        Context.RayTracingOutput;

    GraphBuilder.AddPass(TEXT("RayTracingPrimaryDebug"), ERenderGraphPassFlags::Compute, bEnablePass,
        [&Context](FRenderGraphPassBuilder& PassBuilder)
        {
            if (Context.RayTracingOutput)
            {
                PassBuilder.WriteTexture(Context.RayTracingOutput, ERHIResourceState::UnorderedAccess);
            }
        },
        [this, Context](FRHICommandList& PassCommandList, const FRenderGraphPassResources& PassResources)
        {
            FPassResources Resolved = Context.CreatePassResources(PassResources);
            PassResourceSync::SyncToFrameResources(Resolved, *Context.FrameResources);
            Record(PassCommandList, *Context.FrameResources, Context.View->DebugView);
        });
}
