#pragma once
#include <Core/Containers/Array.h>
#include <Core/Containers/String.h>

enum class EOpacityMicromapBakerExitCode : int32
{
    Success      = 0,
    InvalidUsage = 1,
    Failed       = 2,
    VerifyFailed = 3,
};

struct FOpacityMicromapBakerSetting
{
    FString Variable;
    FString Value;
};

struct FOpacityMicromapBakerOptions
{
    /** The virtual paths of the meshes to bake, or every mesh asset of the project when empty */
    TArray<FString> Meshes;

    /** Console variables the short setting options set, applied over the config's */
    TArray<FOpacityMicromapBakerSetting> Settings;

    bool bGPU      = false;
    bool bVerify   = false;
    bool bShowHelp = false;
};

struct OpacityMicromapBakerTool
{
    static bool ParseOptions(FOpacityMicromapBakerOptions& OutOptions, FString& OutError);
    static void PrintUsage();

    /** @brief Apply the short setting options over what the config and the command line set */
    static void ApplySettings(const FOpacityMicromapBakerOptions& Options);

    /** @brief Bake the masked sub-meshes of the project's mesh assets into its cache, with the RHI initialized when Options ask for the GPU */
    static EOpacityMicromapBakerExitCode Run(const FOpacityMicromapBakerOptions& Options);
};
