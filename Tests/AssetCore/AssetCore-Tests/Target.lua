include "BuildTool.lua"

-- AssetCore Tests
local AssetCoreTests = TargetBuildRules("AssetCore-Tests")
AssetCoreTests.TargetType = ETargetType.Program
AssetCoreTests.Kind       = "ConsoleApp"

-- With fast floating point a NaN would pass the tests' comparisons
AssetCoreTests.FloatingPoint = "Default"

AssetCoreTests.AddModules({
    "Core",
    "AssetCore",
    "TestCommon",
})

-- PNanoVDB, NanoVDB's own reader, reads the volume assets' NanoVDB grids back
AssetCoreTests.AddExternalIncludeDirs({
    CreateExternalThirdpartyPath("nanovdb"),
})
