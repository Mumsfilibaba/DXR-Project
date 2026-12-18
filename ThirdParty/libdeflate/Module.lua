include "BuildTool.lua"

-- ThirdParty libdeflate Module: the DEFLATE decompressor OpenFBX trimmed to one .c and .h, which every source format reader inflates with
local LibDeflateModule = ModuleBuildRules("libdeflate")
LibDeflateModule.bIsLibrary             = true
LibDeflateModule.bIsDynamic             = false
LibDeflateModule.bRuntimeLinking        = false
LibDeflateModule.bUsePrecompiledHeaders = false
LibDeflateModule.bEnableRuntimeTypeInfo = false
LibDeflateModule.bEnableEditAndContinue = false
LibDeflateModule.bEnableIntrinsics      = true
LibDeflateModule.bOptimizeDebugBuild    = true
LibDeflateModule.bSilenceWarnings       = true
LibDeflateModule.ExceptionHandling      = "Off"
LibDeflateModule.FloatingPoint          = "Fast"
LibDeflateModule.VectorExtensions       = "Default"
LibDeflateModule.Language               = "C++"
LibDeflateModule.CppVersion             = "C++20"
LibDeflateModule.SystemVersion          = "latest"
LibDeflateModule.CharacterSet           = "Ascii"

LibDeflateModule.AddFlags({
    "MultiProcessorCompile",
    "NoIncrementalLink",
})

LibDeflateModule.AddExternalIncludeDirs({
    CreateExternalThirdpartyPath("libdeflate"),
})

LibDeflateModule.SetFiles({
    CreateExternalThirdpartyPath("libdeflate/libdeflate.h"),
    CreateExternalThirdpartyPath("libdeflate/libdeflate.c"),
})
