include "BuildTool.lua"

-- AssetCore Module

local AssetCoreModule = ModuleBuildRules("AssetCore")

AssetCoreModule.AddExternalIncludeDirs({
    CreateExternalThirdpartyPath("cgltf"),
})

AssetCoreModule.AddModules({
    "Core",
    "SourceFormats",
    "tinyobjloader",
})
