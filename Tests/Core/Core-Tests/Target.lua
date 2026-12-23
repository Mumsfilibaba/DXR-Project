include "BuildTool.lua"

-- Core Tests
local CoreTests = TargetBuildRules("Core-Tests")
CoreTests.TargetType = ETargetType.Program
CoreTests.Kind       = "ConsoleApp"

-- With fast floating point a NaN would pass the tests' comparisons
CoreTests.FloatingPoint = "Default"

CoreTests.AddModules({
    "Core",
    "TestCommon",
})
