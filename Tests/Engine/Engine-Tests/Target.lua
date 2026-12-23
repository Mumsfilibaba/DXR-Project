include "BuildTool.lua"

-- Engine Tests
local EngineTests = TargetBuildRules("Engine-Tests")
EngineTests.TargetType = ETargetType.Program
EngineTests.Kind       = "ConsoleApp"

-- With fast floating point a NaN would pass the tests' comparisons
EngineTests.FloatingPoint = "Default"

EngineTests.AddModules({
    "Core",
    "AssetCore",
    "Engine",
    "RendererCore",
    "TestCommon",
})
