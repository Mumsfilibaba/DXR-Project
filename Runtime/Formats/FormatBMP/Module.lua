include "BuildTool.lua"

-- FormatBMP Module: Windows and OS/2 bitmaps, which can hold a JPEG or a PNG

local FormatBMPModule = ModuleBuildRules("FormatBMP")

FormatBMPModule.AddModules({
    "Core",
    "FormatJPEG",
    "FormatPNG",
})
