include "BuildTool.lua"

-- FormatNanoVDB Module: NanoVDB grids, written from OpenVDB's

local FormatNanoVDBModule = ModuleBuildRules("FormatNanoVDB")

FormatNanoVDBModule.AddModules({
    "Core",
    "FormatOpenVDB",
})
