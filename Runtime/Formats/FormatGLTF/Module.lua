include "BuildTool.lua"

-- FormatGLTF Module: glTF scenes, with the meshopt compression they can use

local FormatGLTFModule = ModuleBuildRules("FormatGLTF")

FormatGLTFModule.AddModules({
    "Core",
})
