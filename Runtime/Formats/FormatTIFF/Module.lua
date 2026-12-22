include "BuildTool.lua"

-- FormatTIFF Module: TIFF images, which can hold JPEG strips and tiles

local FormatTIFFModule = ModuleBuildRules("FormatTIFF")

FormatTIFFModule.AddModules({
    "Core",
    "FormatJPEG",
})
