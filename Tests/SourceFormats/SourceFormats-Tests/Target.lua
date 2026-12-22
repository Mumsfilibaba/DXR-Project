include "BuildTool.lua"

-- SourceFormats Tests
local SourceFormatsTests = TargetBuildRules("SourceFormats-Tests")
SourceFormatsTests.TargetType = ETargetType.Program
SourceFormatsTests.Kind       = "ConsoleApp"

SourceFormatsTests.AddModules({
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
