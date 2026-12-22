include "BuildTool.lua"

local AssetExporter = TargetBuildRules("AssetExporter")
AssetExporter.TargetType = ETargetType.Program
AssetExporter.Kind       = IsPlatformMac() and "WindowedApp" or "ConsoleApp"

AssetExporter.AddModules(
{
    "Core",
    "CoreApplication",
    "LaunchProgram",
    "AssetCore",
})
