include "BuildTool.lua"

-- FormatOpenEXR Module: OpenEXR images, with the JPEG 2000 codec their HTJ2K compression uses

local FormatOpenEXRModule = ModuleBuildRules("FormatOpenEXR")

FormatOpenEXRModule.AddModules({
    "Core",
})
