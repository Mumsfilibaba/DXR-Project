include "BuildTool.lua"

-- AssetCore Module

local AssetCoreModule = ModuleBuildRules("AssetCore")

AssetCoreModule.AddModules({
    "Core",
    "FormatAlembic",
    "FormatBMP",
    "FormatDDS",
    "FormatFBX",
    "FormatGIF",
    "FormatGLTF",
    "FormatJPEG",
    "FormatMaterialX",
    "FormatNanoVDB",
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
})
