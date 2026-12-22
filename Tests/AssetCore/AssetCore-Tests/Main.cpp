#include <Core/CoreTypes.h>
#include <Core/CoreDefines.h>
#include <Core/CoreGlobals.h>
#include <Core/Memory/Malloc.h>
#include <Core/Misc/CommandLine.h>
#include <Core/Tasks/TaskGraph.h>
#include <Core/Threading/ThreadManager.h>

#include "TestCommon/TestHarness.h"
#include "TestCommon/TestMacros.h"
#include "LaunchProgram/ProgramEntry.h"

#include "AssetFileTests.h"
#include "ContentMountsTests.h"
#include "AssetRegistryTests.h"
#include "AssetRefTests.h"
#include "AssetLoaderTests.h"
#include "AssetImporterTests.h"
#include "AssetExporterTests.h"
#include "TextureAssetTests.h"
#include "TextureDecodingTests.h"
#include "EnvironmentAssetTests.h"
#include "GeometryCacheAssetTests.h"
#include "VolumeAssetTests.h"
#include "NanoVDBTests.h"
#include "PointCloudAssetTests.h"
#include "CorpusTests.h"
#include "SampleSweepTests.h"
#include "MaterialAssetTests.h"
#include "MeshAssetTests.h"
#include "ImportSceneTests.h"
#include "VertexWelderTests.h"
#include "VertexColorTests.h"
#include "ModelImportSettingsTests.h"
#include "ImportSettingsRoundTripTests.h"
#include "EmissiveTests.h"
#include "BlendingTests.h"
#include "HeightTests.h"
#include "NormalMapTests.h"
#include "WrappingTests.h"
#include "RoundTripTests.h"
#include "ModelAssetTests.h"
#include "GLTFImporterTests.h"
#include "FBXImporterTests.h"
#include "OBJImporterTests.h"
#include "USDImporterTests.h"
#include "AlembicImporterTests.h"
#include "MaterialXMaterialsTests.h"

#define ENABLE_CUSTOM_MEMORY (1)

#if ENABLE_CUSTOM_MEMORY
#include <Core/Memory/NewOperators.h>
IMPLEMENT_NEW_AND_DELETE_OPERATORS();
#endif

static int32 RunAssetCoreTests()
{
    const bool bSampleImport = CommandLine::FindOption(TEXT("SampleImport"));
    TestHarness::Initialize(bSampleImport ? TEXT("TestResults_SampleImport.log") : TEXT("TestResults_AssetCore.log"));
    LOG_INFO("=== AssetCore Tests ===");

    FThreadManager::Initialize();

    if (!FTaskGraph::Initialize())
    {
        LOG_ERROR("Failed to initialize the task graph");
        FThreadManager::Release();
        TestHarness::Shutdown();
        return -1;
    }

    if (bSampleImport)
    {
        const bool bImported = SampleImport_Run();
        FTaskGraph::Release();
        FThreadManager::Release();
        TestHarness::Shutdown();
        return bImported ? 0 : 1;
    }

    RUN_TEST(TEXT("AssetFile"), AssetFile_Test());
    RUN_TEST(TEXT("ContentMounts"), ContentMounts_Test());
    RUN_TEST(TEXT("AssetRegistry"), AssetRegistry_Test());
    RUN_TEST(TEXT("AssetRef"), AssetRef_Test());
    RUN_TEST(TEXT("AssetLoader"), AssetLoader_Test());
    RUN_TEST(TEXT("AssetImporter"), AssetImporter_Test());
    RUN_TEST(TEXT("TextureAsset"), TextureAsset_Test());
    RUN_TEST(TEXT("TextureDecoding"), TextureDecoding_Test());
    RUN_TEST(TEXT("EnvironmentAsset"), EnvironmentAsset_Test());
    RUN_TEST(TEXT("GeometryCacheAsset"), GeometryCacheAsset_Test());
    RUN_TEST(TEXT("VolumeAsset"), VolumeAsset_Test());
    RUN_TEST(TEXT("NanoVDB"), NanoVDB_Test());
    RUN_TEST(TEXT("PointCloudAsset"), PointCloudAsset_Test());
    RUN_TEST(TEXT("Corpus"), Corpus_Test());
    RUN_TEST(TEXT("SampleSweep"), SampleSweep_Test());
    RUN_TEST(TEXT("FoliageMasks"), FoliageMasks_Test());
    RUN_TEST(TEXT("MaterialAsset"), MaterialAsset_Test());
    RUN_TEST(TEXT("MeshAsset"), MeshAsset_Test());
    RUN_TEST(TEXT("ImportScene"), ImportScene_Test());
    RUN_TEST(TEXT("VertexWelder"), VertexWelder_Test());
    RUN_TEST(TEXT("VertexColor"), VertexColor_Test());
    RUN_TEST(TEXT("Emissive"), Emissive_Test());
    RUN_TEST(TEXT("ModelImportSettings"), ModelImportSettings_Test());
    RUN_TEST(TEXT("ImportSettingsRoundTrip"), ImportSettingsRoundTrip_Test());
    RUN_TEST(TEXT("Blending"), Blending_Test());
    RUN_TEST(TEXT("Height"), Height_Test());
    RUN_TEST(TEXT("NormalMap"), NormalMap_Test());
    RUN_TEST(TEXT("Wrapping"), Wrapping_Test());
    RUN_TEST(TEXT("RoundTrip"), RoundTrip_Test());
    RUN_TEST(TEXT("ModelAsset"), ModelAsset_Test());
    RUN_TEST(TEXT("GLTFImporter"), GLTFImporter_Test());
    RUN_TEST(TEXT("FBXImporter"), FBXImporter_Test());
    RUN_TEST(TEXT("OBJImporter"), OBJImporter_Test());
    RUN_TEST(TEXT("USDImporter"), USDImporter_Test());
    RUN_TEST(TEXT("USDInstancing"), USDInstancing_Test());
    RUN_TEST(TEXT("USDOddValues"), USDOddValues_Test());
    RUN_TEST(TEXT("AlembicImporter"), AlembicImporter_Test());
    RUN_TEST(TEXT("MaterialXMaterials"), MaterialXMaterials_Test());
    RUN_TEST(TEXT("AssetExporter"), AssetExporter_Test());
    RUN_TEST(TEXT("TextureExporter"), TextureExporter_Test());
    RUN_TEST(TEXT("MeshExporter"), MeshExporter_Test());

    if (CommandLine::FindOption(TEXT("LargeFiles")))
    {
        RUN_TEST(TEXT("AssetFileLarge"), AssetFileLarge_Test());
        RUN_TEST(TEXT("PanoramaLarge"), PanoramaLarge_Test());
        RUN_TEST(TEXT("TextureLarge"), TextureLarge_Test());
        RUN_TEST(TEXT("FBXLarge"), FBXLarge_Test());
        RUN_TEST(TEXT("MeshLarge"), MeshLarge_Test());
        RUN_TEST(TEXT("USDInstancingLarge"), USDInstancingLarge_Test());
    }

    FTaskGraph::Release();
    FThreadManager::Release();

    const int32 ExitCode = TestHarness::Report();
    TestHarness::Shutdown();
    return ExitCode;
}

IMPLEMENT_PROGRAM_MAIN(TEXT("AssetCore-Tests"), RunAssetCoreTests);
