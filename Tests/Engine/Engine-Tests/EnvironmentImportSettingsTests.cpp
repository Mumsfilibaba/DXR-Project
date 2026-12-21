#include "EnvironmentImportSettingsTests.h"

#include <Engine/Assets/EnvironmentAssetFactory.h>

#include "TestCommon/TestMacros.h"

static FJsonValue MakeSetting(const CHAR_T* Name, FJsonValue&& Value)
{
    FJsonValue Settings = FJsonValue::MakeObject();
    Settings.AddMember(Name, ::Move(Value));
    return Settings;
}

bool EnvironmentImportSettings_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("An environment's settings round-trip, the picture they pick written only when it isn't a file's first, and reach the panorama's texture settings (3.26e)"));
    {
        FEnvironmentImportSettings Picked;
        Picked.SkySize    = 512;
        Picked.bCompress  = false;
        Picked.Layer      = TEXT("sky");
        Picked.View       = TEXT("left");
        Picked.Page       = 3;
        Picked.ArrayLayer = 1;

        FEnvironmentImportSettings Read;
        FString                    Error;
        TEST_EXPECT(FEnvironmentAssetFactory::ReadSettings(FEnvironmentAssetFactory::WriteSettings(Picked), Read, Error));
        TEST_EXPECT(Read.SkySize == 512 && !Read.bCompress && Read.Layer == TEXT("sky") && Read.View == TEXT("left") && Read.Page == 3 && Read.ArrayLayer == 1);

        const FJsonValue Defaults = FEnvironmentAssetFactory::WriteSettings(FEnvironmentImportSettings());
        TEST_EXPECT(Defaults.Find(TEXT("SkySize")) && !Defaults.Find(TEXT("Layer")) && !Defaults.Find(TEXT("View")) && !Defaults.Find(TEXT("Page")) && !Defaults.Find(TEXT("ArrayLayer")));

        // The first cube asked for by number is kept apart from none asked for
        FEnvironmentImportSettings FirstCube;
        FirstCube.ArrayLayer = 0;
        TEST_EXPECT(FEnvironmentAssetFactory::ReadSettings(FEnvironmentAssetFactory::WriteSettings(FirstCube), Read, Error) && Read.ArrayLayer == 0);

        const FTextureImportSettings Panorama = FEnvironmentAssetFactory::MakePanoramaSettings(Picked);
        TEST_EXPECT(Panorama.Usage == ETextureUsage::HDR && !Panorama.bSRGB && !Panorama.bCompress && !Panorama.bGenerateMips);
        TEST_EXPECT(Panorama.Layer == TEXT("sky") && Panorama.View == TEXT("left") && Panorama.Page == 3 && Panorama.ArrayLayer == 1);

        // Settings that aren't valid name themselves
        TEST_EXPECT(!FEnvironmentAssetFactory::ReadSettings(MakeSetting(TEXT("Page"), FJsonValue(-1)), Read, Error) && Error.Contains(TEXT("Page")));
        TEST_EXPECT(!FEnvironmentAssetFactory::ReadSettings(MakeSetting(TEXT("ArrayLayer"), FJsonValue(-2)), Read, Error) && Error.Contains(TEXT("ArrayLayer")));
        TEST_EXPECT(!FEnvironmentAssetFactory::ReadSettings(MakeSetting(TEXT("Layer"), FJsonValue(5)), Read, Error) && Error.Contains(TEXT("Layer")));
        TEST_EXPECT(!FEnvironmentAssetFactory::ReadSettings(MakeSetting(TEXT("View"), FJsonValue(true)), Read, Error) && Error.Contains(TEXT("View")));
    }

    TEST_END();
}
