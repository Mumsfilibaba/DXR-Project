#include "ImportSettingsRoundTripTests.h"

#include <AssetCore/AssetImporter.h>
#include <AssetCore/AssetMetadata.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/VolumeAssetFactory.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/TestMacros.h"

enum class ERoundTripFactory : uint8
{
    Texture,
    Model,
    Volume,
};

// A source of every extension the factories import: a fixture, copied under another name where none has the extension, and whether the
// setting the test changes changes what it imports
struct FRoundTripSource
{
    const CHAR_T*     Path;
    const CHAR_T*     CopyAs;
    ERoundTripFactory Factory;
    bool              bChanges;
};

static bool ReadBytes(const FString& Filename, TArray<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
    return FileHandle && File::ReadFile(FileHandle.Get(), OutBytes);
}

static bool WriteBytes(const FString& Filename, const TArray<uint8>& Bytes)
{
    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
    return FileHandle && FileHandle->Write(Bytes.Data(), static_cast<uint32>(Bytes.Size())) == Bytes.Size();
}

static void AppendUInt32(TArray<uint8>& Bytes, uint32 Value)
{
    for (int32 Shift = 0; Shift < 32; Shift += 8)
    {
        Bytes.Add(static_cast<uint8>(Value >> Shift));
    }
}

// A 4 x 4 DXT1 DDS of one block, as no fixture is a DDS
static TArray<uint8> MakeDXT1()
{
    TArray<uint8> Bytes = { 'D', 'D', 'S', ' ' };
    const uint32  Header[31] = { 124, 0x1007, 4, 4, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32, 0x4, 0x31545844, 0, 0, 0, 0, 0, 0x1000, 0, 0, 0, 0 };
    for (const uint32 Field : Header)
    {
        AppendUInt32(Bytes, Field);
    }

    Bytes.Append({ 0x00, 0xF8, 0x1F, 0x00, 0x1B, 0xE4, 0x1B, 0xE4 });
    return Bytes;
}

// Every asset an import wrote, path and the CRC-32 of its file, in the paths' order, so two imports compare as one string
static FString HashAssets(const FString& Content, const TArray<FString>& Assets)
{
    TArray<FString> Sorted = Assets;
    Sorted.Sort();

    FString Hashes;
    for (const FString& Asset : Sorted)
    {
        TArray<uint8> Bytes;
        const bool    bRead = ReadBytes(Content + Asset.SubString(8, Asset.Length() - 8), Bytes);
        Hashes += FString::Printf(TEXT("%s:%08x;"), *Asset, bRead ? CRC32::Generate(Bytes.Data(), static_cast<uint64>(Bytes.Size())) : 0u);
    }

    return Hashes;
}

// The settings an asset's META records
static FJsonValue ReadImportSettings(const FString& Content, const FString& Asset)
{
    FAssetMetadata Metadata;
    FString        Error;
    return AssetMetadata::ReadFromFile(Content + Asset.SubString(8, Asset.Length() - 8), Metadata, Error) ? Metadata.ImportSettings : FJsonValue();
}

// The settings in the factory's own form: read and written again by its static functions, the volume factory having none, they must be
// what they were, every one present with its guess filled in
static bool IsNormalForm(ERoundTripFactory Factory, const FJsonValue& Settings)
{
    FString Error;
    if (Factory == ERoundTripFactory::Texture)
    {
        FTextureImportSettings Read;
        return Settings.Find(TEXT("Usage")) && Settings.Find(TEXT("SRGB")) && FTextureAssetFactory::ReadSettings(Settings, ETextureUsage::Color, true, Read, Error)
            && FTextureAssetFactory::WriteSettings(Read).Equals(Settings);
    }

    if (Factory == ERoundTripFactory::Model)
    {
        FModelImportSettings Read;
        return FModelAssetFactory::ReadSettings(Settings, Read, Error) && FModelAssetFactory::WriteSettings(Read).Equals(Settings);
    }

    return Settings.Find(TEXT("Precision")) && Settings.Find(TEXT("Tolerance")) && Settings.Find(TEXT("Sequence")) && Settings.Find(TEXT("FrameRate"));
}

bool ImportSettingsRoundTrip_Test()
{
    TEST_BEGIN();

    const FString Root    = File::MakeAbsolute(TEXT("ImportSettingsRoundTripTests.Scratch"));
    const FString Content = Root + TEXT("/Game/Content");
    const FString Sources = Root + TEXT("/Sources");
    const FString Corpus  = Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/Corpus/");
    const FString Formats = Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/");
    File::DeleteDirectoryTree(Root);

    TEST_SECTION(TEXT("Every format's settings recorded in META with their guesses filled in, an import given them making the same assets, a reimport reading them back, and a setting changed kept by the next reimport (3.26f)"));
    {
        TEST_EXPECT(File::CreateDirectoryTree(Content) && WriteBytes(Sources + TEXT("/dxt1.dds"), MakeDXT1()));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);
        TSharedPtr<FVolumeAssetFactory>  VolumeFactory  = MakeSharedPtr<FVolumeAssetFactory>();
        FAssetImporter                   Importer(Mounts);
        Importer.RegisterFactory(TextureFactory);
        Importer.RegisterFactory(ModelFactory);
        Importer.RegisterFactory(VolumeFactory);

        // Corpus paths start with Images or Models, the formats' fixtures with their folder; the DDS is the one written above
        const FRoundTripSource RoundTripSources[] =
        {
            { TEXT("Images/blender_grey.png"), nullptr, ERoundTripFactory::Texture, true },
            { TEXT("Images/blender_rgb.jpg"), nullptr, ERoundTripFactory::Texture, true },
            { TEXT("Images/blender_rgb.jpg"), TEXT("blender_rgb.jpeg"), ERoundTripFactory::Texture, true },
            { TEXT("Images/blender_rle.tga"), nullptr, ERoundTripFactory::Texture, true },
            { TEXT("Images/blender_rgb.bmp"), nullptr, ERoundTripFactory::Texture, true },
            { TEXT("Images/psd_rgba_rle.psd"), nullptr, ERoundTripFactory::Texture, true },
            { TEXT("Images/gif_palette.gif"), nullptr, ERoundTripFactory::Texture, true },
            { TEXT("Images/blender.hdr"), nullptr, ERoundTripFactory::Texture, true },
            { TEXT("EXR/rgba_float_none.exr"), nullptr, ERoundTripFactory::Texture, true },
            { nullptr, nullptr, ERoundTripFactory::Texture, true },
            { TEXT("TIFF/rgba8.tif"), nullptr, ERoundTripFactory::Texture, true },
            { TEXT("TIFF/rgba8.tif"), TEXT("rgba8.tiff"), ERoundTripFactory::Texture, true },
            { TEXT("PNM/rgba_mixed_long_runs.pic"), nullptr, ERoundTripFactory::Texture, true },
            { TEXT("PNM/plain_max7.ppm"), nullptr, ERoundTripFactory::Texture, true },
            { TEXT("PNM/plain_max7.ppm"), TEXT("plain_max7.pnm"), ERoundTripFactory::Texture, true },
            { TEXT("PNM/plain_max15.pgm"), nullptr, ERoundTripFactory::Texture, true },
            { TEXT("PNM/raw.pbm"), nullptr, ERoundTripFactory::Texture, true },
            { TEXT("PNM/black_and_white.pam"), nullptr, ERoundTripFactory::Texture, true },
            { TEXT("PNM/colour_little.pfm"), nullptr, ERoundTripFactory::Texture, true },
            { TEXT("OBJ/blender_materials.obj"), nullptr, ERoundTripFactory::Model, true },
            { TEXT("FBX/blender_scene.fbx"), nullptr, ERoundTripFactory::Model, true },
            { TEXT("Models/Blender/blender_scene.gltf"), nullptr, ERoundTripFactory::Model, true },
            { TEXT("GLTF/meshopt_plain.glb"), nullptr, ERoundTripFactory::Model, true },
            { TEXT("USD/blender_scene.usda"), nullptr, ERoundTripFactory::Model, true },
            { TEXT("USD/blender_scene.usdc"), nullptr, ERoundTripFactory::Model, true },
            { TEXT("USD/blender_scene.usdc"), TEXT("blender_scene.usd"), ERoundTripFactory::Model, true },
            { TEXT("USD/package.usdz"), nullptr, ERoundTripFactory::Model, true },
            { TEXT("Alembic/blender_changing.abc"), nullptr, ERoundTripFactory::Model, true },
            { TEXT("MaterialX/materials.mtlx"), nullptr, ERoundTripFactory::Model, false },
            { TEXT("OpenVDB/fluid_blosc_32.vdb"), nullptr, ERoundTripFactory::Volume, true },
        };

        TArray<FString> Extensions;
        for (int32 Index = 0; Index < static_cast<int32>(sizeof(RoundTripSources) / sizeof(RoundTripSources[0])); ++Index)
        {
            const FRoundTripSource& Source   = RoundTripSources[Index];
            const FString           Relative = Source.Path ? FString(Source.Path) : FString();
            const bool              bCorpus  = Relative.StartsWith(TEXT("Images/")) || Relative.StartsWith(TEXT("Models/"));
            FString                 Path     = Relative.IsEmpty() ? Sources + TEXT("/dxt1.dds") : (bCorpus ? Corpus : Formats) + Relative;

            if (Source.CopyAs)
            {
                TArray<uint8> Bytes;
                TEST_EXPECT(ReadBytes(Path, Bytes) && WriteBytes(Sources + TEXT("/") + Source.CopyAs, Bytes));
                Path = Sources + TEXT("/") + Source.CopyAs;
            }

            Extensions.Add(File::ExtractExtension(Path));
            const FString Folder = FString::Printf(TEXT("/Project/RoundTrip%d"), Index);

            // Defaults: the settings recorded are complete and in the factory's own form
            const FAssetImportResult Defaults = Importer.ImportFile(Path, Folder);
            const bool               bImported = Defaults.Error == EAssetImportError::None && !Defaults.WrittenAssets.IsEmpty();
            const FString            Main      = bImported ? Defaults.WrittenAssets.Last() : FString();
            const FJsonValue         Recorded  = bImported ? ReadImportSettings(Content, Main) : FJsonValue();
            const FString            Assets    = bImported ? HashAssets(Content, Defaults.WrittenAssets) : FString();
            bool bMatches = bImported && Recorded.IsObject() && IsNormalForm(Source.Factory, Recorded);

            // Every asset it writes records them, a text asset as a .dxrasset does, so any of them reimports the import
            for (int32 Asset = 0; bMatches && Asset < Defaults.WrittenAssets.Size(); ++Asset)
            {
                bMatches = ReadImportSettings(Content, Defaults.WrittenAssets[Asset]).Equals(Recorded);
            }

            // An import given the recorded settings, as a headless one is, and a reimport, which reads them back, make the same assets
            FAssetImportOptions Given;
            Given.Settings         = Recorded;
            Given.bReplaceExisting = true;
            const FAssetImportResult Headless = bMatches ? Importer.ImportFile(Path, Folder, Given) : FAssetImportResult();
            bMatches = bMatches && Headless.Error == EAssetImportError::None && HashAssets(Content, Headless.WrittenAssets) == Assets;
            const FAssetImportResult Reimported = bMatches ? Importer.Reimport(Main) : FAssetImportResult();
            bMatches = bMatches && Reimported.Error == EAssetImportError::None && HashAssets(Content, Reimported.WrittenAssets) == Assets && ReadImportSettings(Content, Main).Equals(Recorded);

            // A setting changed is recorded, changes what's imported, and the next reimport keeps it
            FAssetImportOptions Changed;
            Changed.Settings         = Recorded.IsObject() ? Recorded : FJsonValue::MakeObject();
            Changed.bReplaceExisting = true;
            switch (Source.Factory)
            {
                case ERoundTripFactory::Texture: Changed.Settings.AddMember(TEXT("MaxResolution"), FJsonValue(1)); break;
                case ERoundTripFactory::Model:   Changed.Settings.AddMember(TEXT("Scale"), FJsonValue(2.0)); break;
                case ERoundTripFactory::Volume:  Changed.Settings.AddMember(TEXT("Precision"), FJsonValue(TEXT("Fp16"))); break;
            }

            const FAssetImportResult Edited      = bMatches ? Importer.ImportFile(Path, Folder, Changed) : FAssetImportResult();
            const FString            EditedHash  = Edited.Error == EAssetImportError::None ? HashAssets(Content, Edited.WrittenAssets) : FString();
            const FJsonValue         EditedSet   = bMatches ? ReadImportSettings(Content, Main) : FJsonValue();
            const bool               bRecorded   = EditedSet.IsObject() && !EditedSet.Equals(Recorded) && IsNormalForm(Source.Factory, EditedSet);
            bMatches = bMatches && Edited.Error == EAssetImportError::None && bRecorded && (!Source.bChanges || EditedHash != Assets);
            const FAssetImportResult Again = bMatches ? Importer.Reimport(Main) : FAssetImportResult();
            bMatches = bMatches && Again.Error == EAssetImportError::None && HashAssets(Content, Again.WrittenAssets) == EditedHash && ReadImportSettings(Content, Main).Equals(EditedSet);
            if (!bMatches)
            {
                LOG_ERROR("'%s' doesn't round-trip its settings: imported %d, normal %d, headless %d, reimported %d, edited %d, recorded %d, again %d: %s %s", *Path, bImported,
                          Recorded.IsObject() && IsNormalForm(Source.Factory, Recorded), Headless.Error == EAssetImportError::None, Reimported.Error == EAssetImportError::None,
                          Edited.Error == EAssetImportError::None, bRecorded, Again.Error == EAssetImportError::None, *Defaults.Message, *Edited.Message);
            }

            TEST_EXPECT(bMatches);
        }

        // Every extension the three factories import is among them
        const IAssetFactory* const Factories[] = { TextureFactory.Get(), ModelFactory.Get(), VolumeFactory.Get() };
        for (const IAssetFactory* Factory : Factories)
        {
            for (const FString& Extension : Factory->GetExtensions())
            {
                const bool bCovered = Extensions.ContainsWithPredicate([&Extension](const FString& Other) { return Other.Equals(Extension, EStringCaseType::NoCase); });
                if (!bCovered)
                {
                    LOG_ERROR("No source of '%s' is round-tripped", *Extension);
                }

                TEST_EXPECT(bCovered);
            }
        }
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
