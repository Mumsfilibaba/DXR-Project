include "BuildTool.lua"

-- SourceFormats Tests
local SourceFormatsTests = TargetBuildRules("SourceFormats-Tests")
SourceFormatsTests.TargetType = ETargetType.Program
SourceFormatsTests.Kind       = "ConsoleApp"

SourceFormatsTests.AddModules({
    "Core",
    "SourceFormats",
    "TestCommon",
})
