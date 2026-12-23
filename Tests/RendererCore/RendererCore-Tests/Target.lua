include "BuildTool.lua"

-- RendererCore Tests
local RendererCoreTests = TargetBuildRules("RendererCore-Tests")
RendererCoreTests.TargetType = ETargetType.Program
RendererCoreTests.Kind       = "ConsoleApp"

-- With fast floating point a NaN would pass the tests' comparisons
RendererCoreTests.FloatingPoint = "Default"

-- NullRHI is linked rather than loaded at runtime, since these tests bring up a real device
RendererCoreTests.AddModules({
    "Core",
    "RHI",
    "RendererCore",
    "NullRHI",
    "TestCommon",
})
