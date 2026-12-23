include "BuildTool.lua"

-- Formats Tests
local FormatsTests = TargetBuildRules("Formats-Tests")
FormatsTests.TargetType = ETargetType.Program
FormatsTests.Kind       = "ConsoleApp"

-- With fast floating point a NaN would pass the tests' comparisons
FormatsTests.FloatingPoint = "Default"

FormatsTests.AddModules({
    "Core",
    "FormatAlembic",
    "FormatBMP",
    "FormatDDS",
    "FormatFBX",
    "FormatFont",
    "FormatGIF",
    "FormatGLTF",
    "FormatJPEG",
    "FormatMaterialX",
    "FormatOBJ",
    "FormatOpenEXR",
    "FormatOpenVDB",
    "FormatPIC",
    "FormatPNG",
    "FormatPNM",
    "FormatPSD",
    "FormatRadiance",
    "FormatTGA",
    "FormatTIFF",
    "FormatUSD",
    "TestCommon",
})
