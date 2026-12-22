#include <Core/CoreTypes.h>
#include <Core/CoreDefines.h>
#include <Core/CoreGlobals.h>
#include <Core/Memory/Malloc.h>
#include <Core/Tasks/TaskGraph.h>
#include <Core/Threading/ThreadManager.h>

#include "TestCommon/TestHarness.h"
#include "TestCommon/TestMacros.h"
#include "LaunchProgram/ProgramEntry.h"

#include "SourceFormatsTests.h"

#include <Core/Memory/NewOperators.h>
IMPLEMENT_NEW_AND_DELETE_OPERATORS();

static int32 RunSourceFormatsTests()
{
    TestHarness::Initialize(TEXT("TestResults_SourceFormats.log"));
    LOG_INFO("=== SourceFormats Tests ===");

    // The readers decode several chunks and strips at once where there are workers
    FThreadManager::Initialize();
    if (!FTaskGraph::Initialize())
    {
        LOG_ERROR("Failed to initialize the task graph");
        FThreadManager::Release();
        TestHarness::Shutdown();
        return -1;
    }

    RUN_TEST(TEXT("BinaryReader"), BinaryReader_Test());
    RUN_TEST(TEXT("FileBlockReader"), FileBlockReader_Test());
    RUN_TEST(TEXT("Compression"), Compression_Test());
    RUN_TEST(TEXT("OpenEXR"), OpenEXR_Test());
    RUN_TEST(TEXT("BlockDecoding"), BlockDecoding_Test());
    RUN_TEST(TEXT("DDS"), DDS_Test());
    RUN_TEST(TEXT("TIFF"), TIFF_Test());
    RUN_TEST(TEXT("Radiance"), Radiance_Test());
    RUN_TEST(TEXT("PNG"), PNG_Test());
    RUN_TEST(TEXT("JPEG"), JPEG_Test());
    RUN_TEST(TEXT("TGA"), TGA_Test());
    RUN_TEST(TEXT("BMP"), BMP_Test());
    RUN_TEST(TEXT("GIF"), GIF_Test());
    RUN_TEST(TEXT("PSD"), PSD_Test());
    RUN_TEST(TEXT("PNM"), PNM_Test());
    RUN_TEST(TEXT("PIC"), PIC_Test());
    RUN_TEST(TEXT("OBJ"), OBJ_Test());
    RUN_TEST(TEXT("GLTF"), GLTF_Test());
    RUN_TEST(TEXT("USD"), USD_Test());
    RUN_TEST(TEXT("NURBS"), NURBS_Test());
    RUN_TEST(TEXT("XML"), XML_Test());
    RUN_TEST(TEXT("MaterialX"), MaterialX_Test());
    RUN_TEST(TEXT("Subdivision"), Subdivision_Test());
    RUN_TEST(TEXT("USDSkel"), USDSkel_Test());
    RUN_TEST(TEXT("FBX"), FBX_Test());
    RUN_TEST(TEXT("Alembic"), Alembic_Test());
    RUN_TEST(TEXT("AlembicArchive"), AlembicArchive_Test());
    RUN_TEST(TEXT("AlembicSamples"), AlembicSamples_Test());
    RUN_TEST(TEXT("AlembicSchemas"), AlembicSchemas_Test());
    RUN_TEST(TEXT("AlembicSurfaces"), AlembicSurfaces_Test());
    RUN_TEST(TEXT("AlembicMaterials"), AlembicMaterials_Test());
    RUN_TEST(TEXT("OpenVDB"), OpenVDB_Test());
    RUN_TEST(TEXT("ColorMetadata"), ColorMetadata_Test());
    RUN_TEST(TEXT("Font"), Font_Test());

    FTaskGraph::Release();
    FThreadManager::Release();

    const int32 ExitCode = TestHarness::Report();
    TestHarness::Shutdown();
    return ExitCode;
}

IMPLEMENT_PROGRAM_MAIN(TEXT("SourceFormats-Tests"), RunSourceFormatsTests);
