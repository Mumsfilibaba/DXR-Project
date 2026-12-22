include "BuildTool.lua"

-- FormatDDS Module: DirectDraw surfaces, read and written, and the block compressed texels they hold

local FormatDDSModule = ModuleBuildRules("FormatDDS")

FormatDDSModule.AddModules({
    "Core",
})
