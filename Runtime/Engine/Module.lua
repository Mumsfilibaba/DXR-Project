include "BuildTool.lua"

-- Engine Module

local EngineModule = ModuleBuildRules("Engine")
EngineModule.bUsePrecompiledHeaders = true

EngineModule.AddModules({
    "Core",
    "AssetCore",
    "SourceFormats",
    "CoreApplication",
    "Application",
    "RHI",
    "RendererCore",
    "ShaderCompiler",
    "ImGui",
    "ImGuiPlugin",
    "RemoteConsole",
})
