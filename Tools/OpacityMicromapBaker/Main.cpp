#include "OpacityMicromapBakerTool.h"
#include <LaunchProgram/ProgramEntry.h>
#include <Core/Misc/Config.h>
#include <Core/Misc/ConsoleManager.h>
#include <Core/Misc/OutputDeviceManager.h>
#include <Core/Misc/Paths.h>
#include <Core/Tasks/TaskGraph.h>
#include <Core/Threading/ThreadManager.h>
#include <RHI/RHI.h>
#include <RHI/RHICommandList.h>
#include <RendererCore/Shaders/ShaderCache.h>
#include <ShaderCompiler/ShaderBytecodeCache.h>
#include <ShaderCompiler/ShaderCompiler.h>

#include <Core/Memory/NewOperators.h>
IMPLEMENT_NEW_AND_DELETE_OPERATORS();

static int32 ToExitCode(EOpacityMicromapBakerExitCode Code)
{
    return static_cast<int32>(Code);
}

static bool InitializeGPU()
{
    if (!FShaderCompiler::Initialize(Paths::GetAssetDir()))
    {
        LOG_ERROR("[OpacityMicromapBaker] Failed to initialize the shader compiler");
        return false;
    }

    if (!RHI::Initialize())
    {
        LOG_ERROR("[OpacityMicromapBaker] Failed to initialize the RHI");
        return false;
    }

    if (!FShaderCache::Initialize())
    {
        LOG_ERROR("[OpacityMicromapBaker] Failed to initialize the shader cache");
        return false;
    }

    FShaderBytecodeCache::Initialize();
    return true;
}

static void ReleaseGPU()
{
    if (FRHICommandListExecutor::IsInitialized())
    {
        FRHICommandListExecutor::Get().WaitForGPU();
    }

    FShaderCache::Release();
    FShaderBytecodeCache::Release();
    RHI::Release();
    FShaderCompiler::Destroy();
}

static int32 OpacityMicromapBakerMain()
{
    FOpacityMicromapBakerOptions Options;
    FString                      Error;
    if (!OpacityMicromapBakerTool::ParseOptions(Options, Error))
    {
        LOG_ERROR("[OpacityMicromapBaker] %s", *Error);
        OpacityMicromapBakerTool::PrintUsage();
        return ToExitCode(EOpacityMicromapBakerExitCode::InvalidUsage);
    }

    if (Options.bShowHelp)
    {
        OpacityMicromapBakerTool::PrintUsage();
        return ToExitCode(EOpacityMicromapBakerExitCode::Success);
    }

    if (!Paths::Initialize(Error) || !Paths::InitializeProject(Error))
    {
        LOG_ERROR("[OpacityMicromapBaker] %s", *Error);
        return ToExitCode(EOpacityMicromapBakerExitCode::InvalidUsage);
    }

    if (Paths::GetProjectFile().IsEmpty())
    {
        LOG_ERROR("[OpacityMicromapBaker] Pass -project=<.dxrproject file or its folder> to name the project to bake");
        OpacityMicromapBakerTool::PrintUsage();
        return ToExitCode(EOpacityMicromapBakerExitCode::InvalidUsage);
    }

    if (!FConfig::Initialize())
    {
        LOG_WARNING("[OpacityMicromapBaker] Failed to read the config, using the CVar defaults");
    }
    else
    {
        GConfig->LoadConsoleVariables();
    }

    FConsoleManager::Get().LoadFromCommandLine();
    OpacityMicromapBakerTool::ApplySettings(Options);

    const bool bUseGPU = Options.bGPU || Options.bVerify;
    if (IConsoleVariable* RHIThreadVariable = FConsoleManager::Get().FindConsoleVariable(TEXT("TaskGraph.EnableRHIThread")))
    {
        RHIThreadVariable->SetAsBool(false, EConsoleVariableFlags::SetByCode);
    }

    EOpacityMicromapBakerExitCode Result = EOpacityMicromapBakerExitCode::Failed;
    if (!FThreadManager::Initialize() || !FTaskGraph::Initialize())
    {
        LOG_ERROR("[OpacityMicromapBaker] Failed to initialize the task graph");
    }
    else if (!bUseGPU || InitializeGPU())
    {
        Result = OpacityMicromapBakerTool::Run(Options);
    }

    if (bUseGPU)
    {
        ReleaseGPU();
    }

    FTaskGraph::Release();
    FThreadManager::Release();
    FConfig::Release();
    return ToExitCode(Result);
}

IMPLEMENT_PROGRAM_MAIN(TEXT("OpacityMicromapBaker"), &OpacityMicromapBakerMain);
