include "BuildTool.lua"

-- AssetCore Module

local AssetCoreModule = ModuleBuildRules("AssetCore")

AssetCoreModule.AddExternalIncludeDirs({
    CreateExternalThirdpartyPath("stb_image"),
    CreateExternalThirdpartyPath("cgltf"),
})

AssetCoreModule.AddModules({
    "Core",
    "OpenFBX",
    "SourceFormats",
    "tinyobjloader",
})
