include "BuildTool.lua"

-- FormatOpenVDB Module: OpenVDB volumes, with the Blosc compression they use

local FormatOpenVDBModule = ModuleBuildRules("FormatOpenVDB")

FormatOpenVDBModule.AddModules({
    "Core",
})
