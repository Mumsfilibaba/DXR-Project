include "BuildTool.lua"

local BlueNoiseGen = TargetBuildRules("BlueNoiseGen")
BlueNoiseGen.TargetType = ETargetType.Program
BlueNoiseGen.Kind       = IsPlatformMac() and "WindowedApp" or "ConsoleApp"

BlueNoiseGen.AddModules({
    "Core",
    "CoreApplication",
    "LaunchProgram",
    "SourceFormats",
})
