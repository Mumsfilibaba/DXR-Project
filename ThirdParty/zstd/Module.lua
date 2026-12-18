include "BuildTool.lua"

-- ThirdParty zstd Module: Zstandard 1.6.0's single-file decoder (zstddeclib.c, made by its build/single_file_libs/combine.py) and its
-- public headers, under its BSD license, which the source format readers decompress ZSTD data with
local ZstdModule = ModuleBuildRules("zstd")
ZstdModule.bIsLibrary             = true
ZstdModule.bIsDynamic             = false
ZstdModule.bRuntimeLinking        = false
ZstdModule.bUsePrecompiledHeaders = false
ZstdModule.bEnableRuntimeTypeInfo = false
ZstdModule.bEnableEditAndContinue = false
ZstdModule.bEnableIntrinsics      = true
ZstdModule.bOptimizeDebugBuild    = true
ZstdModule.bSilenceWarnings       = true
ZstdModule.ExceptionHandling      = "Off"
ZstdModule.FloatingPoint          = "Fast"
ZstdModule.VectorExtensions       = "Default"
ZstdModule.Language               = "C++"
ZstdModule.CppVersion             = "C++20"
ZstdModule.SystemVersion          = "latest"
ZstdModule.CharacterSet           = "Ascii"

ZstdModule.AddFlags({
    "MultiProcessorCompile",
    "NoIncrementalLink",
})

ZstdModule.AddExternalIncludeDirs({
    CreateExternalThirdpartyPath("zstd"),
})

ZstdModule.SetFiles({
    CreateExternalThirdpartyPath("zstd/zstd.h"),
    CreateExternalThirdpartyPath("zstd/zstd_errors.h"),
    CreateExternalThirdpartyPath("zstd/zstddeclib.c"),
})
