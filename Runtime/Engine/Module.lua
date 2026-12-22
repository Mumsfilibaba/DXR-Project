include "BuildTool.lua"

-- Engine Module

local EngineModule = ModuleBuildRules("Engine")
EngineModule.bUsePrecompiledHeaders = true

EngineModule.AddModules({
    "Core",
    "AssetCore",
    "FormatDDS",
    "CoreApplication",
    "Application",
    "RHI",
    "RendererCore",
    "ShaderCompiler",
    "ImGui",
    "ImGuiPlugin",
    "RemoteConsole",
})
