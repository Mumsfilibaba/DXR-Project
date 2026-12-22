include "BuildTool.lua"

-- SourceFormats Module: readers and writers of source file formats, bytes on one side and the format's own data on the other, knowing nothing of assets

local SourceFormatsModule = ModuleBuildRules("SourceFormats")

SourceFormatsModule.AddModules({
    "Core",
    "FormatBMP",
    "FormatDDS",
    "FormatGIF",
    "FormatJPEG",
    "FormatOpenEXR",
    "FormatPIC",
    "FormatPNG",
    "FormatPNM",
    "FormatPSD",
    "FormatRadiance",
    "FormatTGA",
    "FormatTIFF",
})
