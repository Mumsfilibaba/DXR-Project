include "BuildTool.lua"

-- AssetCore Module

local AssetCoreModule = ModuleBuildRules("AssetCore")

AssetCoreModule.AddModules({
    "Core",
    "SourceFormats",
})
