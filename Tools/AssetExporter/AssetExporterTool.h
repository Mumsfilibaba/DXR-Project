#pragma once
#include <Core/Containers/String.h>
#include <Core/Json/JsonValue.h>

enum class EAssetExporterExitCode : int32
{
    Success      = 0,
    InvalidUsage = 1,
    Failed       = 2,
};

struct FAssetExporterToolOptions
{
    /** The virtual path of the asset to export */
    FString Asset;

    /** The file to export it to, whose extension names the format */
    FString File;

    /** The exporter's settings, one for each -Set */
    FJsonValue Settings = FJsonValue::MakeObject();

    bool bReplace  = false;
    bool bShowHelp = false;
};

struct AssetExporterTool
{
    static bool ParseOptions(FAssetExporterToolOptions& OutOptions, FString& OutError);
    static void PrintUsage();

    /** @brief Export the asset the options name from the project's or the engine's content */
    static EAssetExporterExitCode Run(const FAssetExporterToolOptions& Options);
};
