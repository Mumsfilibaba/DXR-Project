include "BuildTool.lua"

-- SourceFormats Module: readers of source file formats, bytes in and the format's own data out, knowing nothing of assets

local SourceFormatsModule = ModuleBuildRules("SourceFormats")

SourceFormatsModule.AddExternalIncludeDirs({
    CreateExternalThirdpartyPath("stb_image"),
})

SourceFormatsModule.AddModules({
    "Core",
    "libdeflate",
    "zstd",
})
