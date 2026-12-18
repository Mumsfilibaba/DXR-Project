include "BuildTool.lua"

local OpacityMicromapBakerModules =
{
    "Core",
    "CoreApplication",
    "LaunchProgram",
    "AssetCore",
    "RHI",
    "ShaderCore",
    "ShaderCompiler",
    "RendererCore",
    "NullRHI",
    "VulkanRHI",
}

-- The GPU bake (-GPU, -Verify) runs on any RHI the platform has
if IsPlatformMac() then
    table.insert(OpacityMicromapBakerModules, "MetalRHI")
elseif IsPlatformWindows() then
    table.insert(OpacityMicromapBakerModules, "D3D12RHI")
end

local OpacityMicromapBaker = TargetBuildRules("OpacityMicromapBaker")
OpacityMicromapBaker.TargetType = ETargetType.Program
OpacityMicromapBaker.Kind       = IsPlatformMac() and "WindowedApp" or "ConsoleApp"

OpacityMicromapBaker.AddModules(OpacityMicromapBakerModules)
