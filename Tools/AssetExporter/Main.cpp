#include "AssetExporterTool.h"
#include <LaunchProgram/ProgramEntry.h>
#include <Core/Misc/OutputDeviceManager.h>
#include <Core/Misc/Paths.h>
#include <Core/Tasks/TaskGraph.h>
#include <Core/Threading/ThreadManager.h>

#include <Core/Memory/NewOperators.h>
IMPLEMENT_NEW_AND_DELETE_OPERATORS();

static int32 AssetExporterMain()
{
    FAssetExporterToolOptions Options;
    FString                   Error;
    if (!AssetExporterTool::ParseOptions(Options, Error))
    {
        LOG_ERROR("[AssetExporter] %s", *Error);
        AssetExporterTool::PrintUsage();
        return static_cast<int32>(EAssetExporterExitCode::InvalidUsage);
    }

    if (Options.bShowHelp)
    {
        AssetExporterTool::PrintUsage();
        return static_cast<int32>(EAssetExporterExitCode::Success);
    }

    if (!Paths::Initialize(Error) || !Paths::InitializeProject(Error))
    {
        LOG_ERROR("[AssetExporter] %s", *Error);
        return static_cast<int32>(EAssetExporterExitCode::InvalidUsage);
    }

    EAssetExporterExitCode Result = EAssetExporterExitCode::Failed;
    if (!FThreadManager::Initialize() || !FTaskGraph::Initialize())
    {
        LOG_ERROR("[AssetExporter] Failed to initialize the task graph");
    }
    else
    {
        Result = AssetExporterTool::Run(Options);
    }

    FTaskGraph::Release();
    FThreadManager::Release();
    return static_cast<int32>(Result);
}

IMPLEMENT_PROGRAM_MAIN(TEXT("AssetExporter"), &AssetExporterMain);
