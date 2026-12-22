include "BuildTool.lua"

-- FormatUSD Module: USD stages, whose materials can be MaterialX

local FormatUSDModule = ModuleBuildRules("FormatUSD")

FormatUSDModule.AddModules({
    "Core",
    "FormatMaterialX",
})
