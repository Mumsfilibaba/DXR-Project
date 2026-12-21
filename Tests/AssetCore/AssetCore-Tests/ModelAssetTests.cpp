#include "ModelAssetTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/AssetMetadata.h>
#include <AssetCore/TextureAssetFactory.h>
#include <Core/Filesystem/File.h>
#include <Core/Image/PngWriter.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/MeshAsset.h>
#include <AssetCore/ModelAssetFactory.h>

#include "TestCommon/TestMacros.h"

// An import's warnings other than its textures being stored uncompressed, as the tests have no compressor
static TArray<FString> GetWarningsBesidesCompression(const TArray<FString>& Warnings)
{
    TArray<FString> Others;
    for (const FString& Warning : Warnings)
    {
        if (!Warning.Contains(TEXT("stored uncompressed")))
        {
            Others.Add(Warning);
        }
    }

    return Others;
}

static bool WriteText(const FString& Filename, const FString& Text)
{
    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
    return FileHandle && File::WriteTextFile(FileHandle.Get(), Text);
}

static bool WriteBytes(const FString& Filename, const TArray<uint8>& Bytes)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
    return FileHandle && FileHandle->Write(Bytes.Data(), static_cast<uint32>(Bytes.Size())) == Bytes.Size();
}

static bool WritePng(const FString& Filename)
{
    TArray<uint8> Pixels;
    for (int32 Index = 0; Index < 8 * 8; ++Index)
    {
        Pixels.Append({ static_cast<uint8>(Index * 4), 128, static_cast<uint8>(255 - Index * 4), 255 });
    }

    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));

    FPngWriter Writer;
    return Writer.WriteToFile(Filename, FImageView(Pixels.Data(), 8, 8));
}

// A Radiance header of non-square pixels and no pixels after it, which warns as it's measured and then can't be decoded
static TArray<uint8> MakeHeaderOnlyHdr()
{
    const FString Header = TEXT("#?RADIANCE\nFORMAT=32-bit_rle_rgbe\nPIXASPECT=2\n\n-Y 1 +X 1\n");
    TArray<uint8> Bytes;
    for (int32 Index = 0; Index < Header.Length(); ++Index)
    {
        Bytes.Add(static_cast<uint8>(Header[Index]));
    }

    return Bytes;
}

static bool ReadPayload(const FString& DiskPath, TArray64<uint8>& OutData, FGuid& OutGuid)
{
    FAssetFileReader Reader;
    FString          Error;
    if (!Reader.Open(DiskPath, Error) || !Reader.ReadChunk(AssetChunk::Data, OutData, Error))
    {
        return false;
    }

    OutGuid = Reader.GetGuid();
    return true;
}

static bool ReadTexture(const FString& DiskPath, FTextureAssetData& OutTexture, FGuid& OutGuid)
{
    TArray64<uint8> Data;
    FString       Error;
    return ReadPayload(DiskPath, Data, OutGuid) && TextureAssets::Read(Data, OutTexture, Error);
}

static bool ReadMesh(const FString& DiskPath, FMeshAssetData& OutMesh, FGuid& OutGuid)
{
    TArray64<uint8> Data;
    FString       Error;
    return ReadPayload(DiskPath, Data, OutGuid) && MeshAssets::Read(Data, OutMesh, Error);
}

static FJsonValue MakeSettings(const CHAR_T* Name, FJsonValue&& Value)
{
    FJsonValue Settings = FJsonValue::MakeObject();
    Settings.AddMember(Name, ::Move(Value));
    return Settings;
}

bool ModelAsset_Test()
{
    TEST_BEGIN();

    const FString Root       = File::MakeAbsolute(TEXT("ModelAssetTests.Scratch"));
    const FString ProjectDir = Root + TEXT("/Game");
    const FString Sources    = ProjectDir + TEXT("/Sources");
    const FString Content    = ProjectDir + TEXT("/Content");
    File::DeleteDirectoryTree(Root);

    FContentMounts Mounts;
    TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
    TEST_EXPECT(File::CreateDirectoryTree(Content));

    TEST_EXPECT(WritePng(Sources + TEXT("/Textures/wood.png")));
    TEST_EXPECT(WritePng(Sources + TEXT("/Textures/metal.png")));
    TEST_EXPECT(WritePng(Sources + TEXT("/Textures/metal_n.png")));
    TEST_EXPECT(WriteText(Sources + TEXT("/Crate.mtl"),
        TEXT("newmtl Wood\nKd 0.5 0.4 0.3\nmap_Kd Textures/wood.png\nmap_Ns Textures/missing.png\n\n")
        TEXT("newmtl Metal\nPm 1\nmap_Kd Textures/wood.png\nmap_Pm Textures/metal.png\nmap_bump Textures/metal_n.png\n")));
    TEST_EXPECT(WriteText(Sources + TEXT("/Crate.obj"),
        TEXT("mtllib Crate.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nv 1 1 0\nvt 0 0\nvt 1 0\nvt 0 1\nvt 1 1\n")
        TEXT("o Crate\nusemtl Wood\nf 1/1 2/2 3/3\nusemtl Metal\nf 2/2 4/4 3/3\n")
        TEXT("o Lid\nusemtl Wood\nf 1/1 2/2 4/4\n")));

    TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
    TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);

    FAssetImporter Importer(Mounts);
    Importer.RegisterFactory(TextureFactory);
    Importer.RegisterFactory(ModelFactory);

    TEST_SECTION(TEXT("Names become file names, and an OBJ's companions are its .mtl and the textures that exist"));
    {
        TEST_EXPECT(FModelAssetFactory::MakeFileName(TEXT("street_light:lamp_1")).Equals(TEXT("street_light_lamp_1")));
        TEST_EXPECT(FModelAssetFactory::MakeFileName(TEXT("Door <left>. ")).Equals(TEXT("Door _left_")));
        TEST_EXPECT(FModelAssetFactory::MakeFileName(TEXT("")).Equals(TEXT("Unnamed")));

        TArray<FString> Companions;
        ModelFactory->GetCompanionFiles(Sources + TEXT("/Crate.obj"), Companions);
        TEST_EXPECT(Companions.Size() == 4);
        TEST_EXPECT(Companions.Contains(File::CombinePath(Sources, TEXT("Crate.mtl"))));
        TEST_EXPECT(Companions.Contains(Sources + TEXT("/Textures/metal_n.png")) && !Companions.Contains(Sources + TEXT("/Textures/missing.png")));
    }

    TEST_SECTION(TEXT("What building a model's texture warns of is the import's"));
    {
        TEST_EXPECT(FPlatformFile::CopyFile(*(Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/JPEG/truncated.jpg")), *(Sources + TEXT("/Textures/truncated.jpg")), true));
        TEST_EXPECT(WriteText(Sources + TEXT("/Damaged.mtl"), TEXT("newmtl Damaged\nmap_Kd Textures/truncated.jpg\n")));
        TEST_EXPECT(WriteText(Sources + TEXT("/Damaged.obj"), TEXT("mtllib Damaged.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 0 1\nusemtl Damaged\nf 1/1 2/2 3/3\n")));
        const FAssetImportResult Result = Importer.ImportFile(Sources + TEXT("/Damaged.obj"), TEXT("/Project/Damaged"));
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.WrittenAssets.Contains(FString(TEXT("/Project/Damaged/Textures/truncated.dxrasset"))));
        TEST_EXPECT(Result.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("truncated.jpg")) && Warning.Contains(TEXT("ends early")); }));

        // One that warns and then fails is left out, its warning kept: a Radiance header of tall pixels without them
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Textures/cut.hdr"), MakeHeaderOnlyHdr()));
        TEST_EXPECT(WriteText(Sources + TEXT("/Cut.mtl"), TEXT("newmtl Cut\nmap_Kd Textures/cut.hdr\n")));
        TEST_EXPECT(WriteText(Sources + TEXT("/Cut.obj"), TEXT("mtllib Cut.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 0 1\nusemtl Cut\nf 1/1 2/2 3/3\n")));
        const FAssetImportResult CutResult = Importer.ImportFile(Sources + TEXT("/Cut.obj"), TEXT("/Project/Cut"));
        TEST_EXPECT(CutResult.Error == EAssetImportError::None);
        TEST_EXPECT(CutResult.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("A texture is left out")); }));
        TEST_EXPECT(CutResult.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("says its pixels are 2 times as tall")); }));
    }

    TEST_SECTION(TEXT("What an OBJ import leaves out is said: MTL content it doesn't read, a second material of a name, a bump map it can't inspect, a texture nothing reads and one read two ways"));
    {
        // Tf of white and sharpness of 60 change nothing, so they go unsaid, and so does a map given again with the same file, as Sponza
        // gives map_bump and bump, where one given again with another file is said
        TEST_EXPECT(WriteText(Sources + TEXT("/Textures/opaque.tif"), TEXT("not an image")));
        TEST_EXPECT(WriteText(Sources + TEXT("/Said.mtl"),
            TEXT("newmtl Shiny\nKd 1 1 1\nTf 1 1 1\nsharpness 60\nPs 0.5\nillum 7\nmap_Kd -mm 0 2 Textures/wood.png\nmap_Ks Textures/metal.png\nmap_Ps Textures/metal_n.png\nbump Textures/opaque.tif\nmap_bump Textures/opaque.tif\nmap_Ke Textures/wood.png\nmap_Ke Textures/metal.png\n\n")
            TEXT("newmtl Plain\nPm 1\nmap_Pm Textures/wood.png\n\n")
            TEXT("newmtl Shiny\nKd 0 0 0\n")));
        TEST_EXPECT(WriteText(Sources + TEXT("/Said.obj"),
            TEXT("mtllib Said.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nv 1 1 0\nvt 0 0\nvt 1 0\nvt 0 1\nvt 1 1\nusemtl Shiny\nf 1/1 2/2 3/3\nusemtl Plain\nf 2/2 4/4 3/3\n")));
        const FAssetImportResult Result = Importer.ImportFile(Sources + TEXT("/Said.obj"), TEXT("/Project/Said"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);
        const auto Said = [&Result](const CHAR_T* Part, const CHAR_T* Other)
        {
            return Result.Warnings.ContainsWithPredicate([Part, Other](const FString& Warning) { return Warning.Contains(Part) && Warning.Contains(Other); });
        };

        TEST_EXPECT(Said(TEXT("'Shiny' sets Ps, illum 7, -mm, map_ps, map_ke"), TEXT("which the import doesn't read")) && !Said(TEXT("Tf"), TEXT("doesn't read")) && !Said(TEXT("sharpness"), TEXT("doesn't read")));
        TEST_EXPECT(!Said(TEXT("bump,"), TEXT("doesn't read")) && !Said(TEXT(", bump"), TEXT("doesn't read")));
        TEST_EXPECT(Said(TEXT("'Shiny' is defined more than once"), TEXT("usemtl takes the first")));
        TEST_EXPECT(Said(TEXT("the bump map"), TEXT("opaque.tif' can't be inspected here")));
        TEST_EXPECT(Said(TEXT("'Shiny''s specular texture"), TEXT("metal.png' feeds nothing the material reads")));
        TEST_EXPECT(Said(TEXT("wood.png' is read as Color and as Single"), TEXT("so it's built as Color")));

        // The texture nothing reads isn't built, so it isn't a file the import read
        FAssetMetadata Metadata;
        FString        MetadataError;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Said/Textures/wood.dxrasset"), Metadata, MetadataError) && !Metadata.CompanionFiles.IsEmpty());
        TEST_EXPECT(!Metadata.CompanionFiles.ContainsWithPredicate([](const FAssetSourceFile& File) { return File.File.EndsWith(TEXT("metal.png")); }));
    }

    TEST_SECTION(TEXT("A model imports into meshes with material slots, materials and textures with the usage the materials give them"));
    {
        const FAssetImportResult Result = Importer.ImportFile(Sources + TEXT("/Crate.obj"), TEXT("/Project/Crate"));
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.WrittenAssets.Size() == 7);
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Crate/Textures/wood.dxrasset"))));
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Crate/Materials/Metal.dxrmaterial"))));
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Crate/Meshes/Lid.dxrasset"))));
        const TArray<FString> Warnings = GetWarningsBesidesCompression(Result.Warnings);
        TEST_EXPECT(Warnings.Size() == 1 && Warnings[0].Contains(TEXT("missing.png")));

        // Every asset of the import records the library and the textures it read with their hashes, so changing one makes them stale
        FAssetMetadata Metadata;
        FString        MetadataError;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Crate/Meshes/Lid.dxrasset"), Metadata, MetadataError) && Metadata.CompanionFiles.Size() == 4);
        for (const CHAR_T* Companion : { TEXT("Project:Sources/Crate.mtl"), TEXT("Project:Sources/Textures/wood.png"), TEXT("Project:Sources/Textures/metal.png"), TEXT("Project:Sources/Textures/metal_n.png") })
        {
            FString Hash;
            TEST_EXPECT(FAssetImporter::ComputeSourceHash(ProjectDir + TEXT("/") + FString(Companion + 8), Hash));
            TEST_EXPECT(Metadata.CompanionFiles.ContainsWithPredicate([Companion, &Hash](const FAssetSourceFile& File) { return File.File.Equals(Companion) && File.Hash.Equals(Hash); }));
        }

        FAssetSourceStatus Status;
        TEST_EXPECT(Importer.CheckSource(TEXT("/Project/Crate/Textures/metal.dxrasset"), Status, MetadataError) && Status.State == EAssetSourceState::Unchanged);

        FTextureAssetData Wood;
        FTextureAssetData Metal;
        FTextureAssetData MetalNormal;
        FGuid             WoodGuid;
        FGuid             MetalGuid;
        FGuid             MetalNormalGuid;
        TEST_EXPECT(ReadTexture(Content + TEXT("/Crate/Textures/wood.dxrasset"), Wood, WoodGuid));
        TEST_EXPECT(ReadTexture(Content + TEXT("/Crate/Textures/metal.dxrasset"), Metal, MetalGuid));
        TEST_EXPECT(ReadTexture(Content + TEXT("/Crate/Textures/metal_n.dxrasset"), MetalNormal, MetalNormalGuid));
        TEST_EXPECT(Wood.Usage == ETextureUsage::Color && Wood.bSRGB);
        TEST_EXPECT(Metal.Usage == ETextureUsage::Single && Metal.Format == ETextureFormat::R8_UNorm);
        TEST_EXPECT(MetalNormal.Usage == ETextureUsage::Normal);

        FMaterialAssetData WoodMaterial;
        FMaterialAssetData MetalMaterial;
        FString            Error;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Crate/Materials/Wood.dxrmaterial"), WoodMaterial, Error));
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Crate/Materials/Metal.dxrmaterial"), MetalMaterial, Error));

        TEST_EXPECT(WoodMaterial.Textures[EMaterialTextureSlot::BaseColor].GetGuid() == WoodGuid);
        TEST_EXPECT(WoodMaterial.Textures[EMaterialTextureSlot::BaseColor].GetPath().Equals(TEXT("/Project/Crate/Textures/wood.dxrasset")));
        TEST_EXPECT(!WoodMaterial.Textures[EMaterialTextureSlot::MaskA].IsSet() && !WoodMaterial.Info.Routes[EMaterialScalar::Roughness].IsRouted());
        TEST_EXPECT(WoodMaterial.Info.Albedo == FFloatColor(1.0f, 1.0f, 1.0f, 1.0f));
        // OBJ says nothing of these, so they keep the defaults that change nothing
        TEST_EXPECT(WoodMaterial.NormalScale == 1.0f && WoodMaterial.OcclusionStrength == 1.0f && WoodMaterial.Thickness == 0.0f && WoodMaterial.AttenuationDistance == 0.0f);
        TEST_EXPECT(WoodMaterial.AttenuationColor == FFloatColor(1.0f, 1.0f, 1.0f, 1.0f) && WoodMaterial.Filter == EMaterialTextureFilter::Linear);

        TEST_EXPECT(MetalMaterial.Textures[EMaterialTextureSlot::BaseColor].GetGuid() == WoodGuid);
        TEST_EXPECT(MetalMaterial.Textures[EMaterialTextureSlot::Normal].GetGuid() == MetalNormalGuid);
        TEST_EXPECT(MetalMaterial.Textures[EMaterialTextureSlot::MaskA].GetGuid() == MetalGuid);
        TEST_EXPECT(MetalMaterial.Info.Routes[EMaterialScalar::Metallic] == FMaterialTextureRoute(EMaterialTextureSlot::MaskA, ETextureChannel::R));
        TEST_EXPECT(IsEnumFlagSet(MetalMaterial.Info.MaterialFlags, EMaterialFlags::EnableNormalMapping) && MetalMaterial.Info.Metallic == 1.0f);

        FMeshAssetData Crate;
        FMeshAssetData Lid;
        FGuid          CrateGuid;
        FGuid          LidGuid;
        TEST_EXPECT(ReadMesh(Content + TEXT("/Crate/Meshes/Crate.dxrasset"), Crate, CrateGuid));
        TEST_EXPECT(ReadMesh(Content + TEXT("/Crate/Meshes/Lid.dxrasset"), Lid, LidGuid));
        TEST_EXPECT(Crate.MaterialSlots.Size() == 2 && Crate.Mesh.SubMeshes.Size() == 2);
        TEST_EXPECT(Crate.MaterialSlots.Size() == 2 && Crate.MaterialSlots[0].Name.Equals(TEXT("Wood")) && Crate.MaterialSlots[0].Material.GetGuid() == WoodMaterial.Guid);
        TEST_EXPECT(Crate.MaterialSlots.Size() == 2 && Crate.MaterialSlots[1].Material.GetPath().Equals(TEXT("/Project/Crate/Materials/Metal.dxrmaterial")));
        TEST_EXPECT(Lid.MaterialSlots.Size() == 1 && Lid.MaterialSlots[0].Material.GetGuid() == WoodMaterial.Guid);

        const FString WoodFile = Content + TEXT("/Crate/Materials/Wood.dxrmaterial");
        WoodMaterial.Info.Roughness = 0.25f;
        TEST_EXPECT(MaterialAssets::SaveToFile(WoodFile, WoodMaterial, Error));

        const FAssetImportResult Reimported = Importer.Reimport(TEXT("/Project/Crate/Meshes/Lid.dxrasset"));
        TEST_EXPECT(Reimported.Error == EAssetImportError::None && Reimported.WrittenAssets.Size() == 6);
        TEST_EXPECT(Reimported.KeptAssets.Size() == 1 && Reimported.KeptAssets[0].Equals(TEXT("/Project/Crate/Materials/Wood.dxrmaterial")));

        FMaterialAssetData Kept;
        FGuid              ReimportedGuid;
        TEST_EXPECT(MaterialAssets::LoadFromFile(WoodFile, Kept, Error) && Kept.Info.Roughness == 0.25f);
        TEST_EXPECT(ReadMesh(Content + TEXT("/Crate/Meshes/Crate.dxrasset"), Crate, ReimportedGuid) && ReimportedGuid == CrateGuid);
        TEST_EXPECT(ReadTexture(Content + TEXT("/Crate/Textures/wood.dxrasset"), Wood, ReimportedGuid) && ReimportedGuid == WoodGuid);
        TEST_EXPECT(Crate.MaterialSlots.Size() == 2 && Crate.MaterialSlots[0].Material.GetGuid() == WoodMaterial.Guid);

        TEST_EXPECT(Importer.Reimport(TEXT("/Project/Crate/Meshes/Lid.dxrasset"), FString(), true).KeptAssets.IsEmpty());
        TEST_EXPECT(MaterialAssets::LoadFromFile(WoodFile, Kept, Error) && Kept.Info.Roughness == 1.0f && Kept.Guid == WoodMaterial.Guid);
    }

    TEST_SECTION(TEXT("A texture's own settings, by its name in the model's settings, replace the ones the import gives it and survive the model's reimport"));
    {
        FAssetImportOptions Options;
        Options.Settings = FJsonValue::MakeObject();
        FJsonValue Textures = FJsonValue::MakeObject();
        FJsonValue Wood     = FJsonValue::MakeObject();
        Wood.AddMember(TEXT("MaxResolution"), FJsonValue(4));
        Wood.AddMember(TEXT("GenerateMips"), FJsonValue(false));
        Textures.AddMember(TEXT("Textures/wood"), ::Move(Wood));
        Textures.AddMember(TEXT("Textures/gone"), FJsonValue::MakeObject());
        Options.Settings.AddMember(TEXT("TextureSettings"), ::Move(Textures));

        const FAssetImportResult Result = Importer.ImportFile(Sources + TEXT("/Crate.obj"), TEXT("/Project/Tuned"), Options);
        TEST_EXPECT(Result.Error == EAssetImportError::None);
        TEST_EXPECT(Result.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("TextureSettings names 'Textures/gone', which the import doesn't write")); }));

        // Wood keeps four texels and no mips, as its settings say; metal, given none, keeps its eight and their chain
        const auto CheckSizes = [&]()
        {
            FTextureAssetData Wood;
            FTextureAssetData Metal;
            FGuid             Guid;
            return ReadTexture(Content + TEXT("/Tuned/Textures/wood.dxrasset"), Wood, Guid) && ReadTexture(Content + TEXT("/Tuned/Textures/metal.dxrasset"), Metal, Guid) &&
                   Wood.Mips.Size() == 1 && Wood.Mips[0].Width == 4 && Metal.Mips.Size() == 4 && Metal.Mips[0].Width == 8;
        };

        TEST_EXPECT(CheckSizes());

        // The model's reimport reads its settings from META, texture settings and all
        FAssetMetadata Metadata;
        FString        Error;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Tuned/Meshes/Lid.dxrasset"), Metadata, Error) && Metadata.ImportSettings.Find(TEXT("TextureSettings")));
        TEST_EXPECT(Metadata.ImportSettings.Find(TEXT("TextureSettings")) && Metadata.ImportSettings.Find(TEXT("TextureSettings"))->Find(TEXT("Textures/wood")));
        TEST_EXPECT(Importer.Reimport(TEXT("/Project/Tuned/Textures/metal.dxrasset")).Error == EAssetImportError::None && CheckSizes());

        // A texture's settings that aren't an object are refused
        FAssetImportOptions Broken;
        Broken.Settings = FJsonValue::MakeObject();
        FJsonValue BrokenTextures = FJsonValue::MakeObject();
        BrokenTextures.AddMember(TEXT("Textures/wood"), FJsonValue(5));
        Broken.Settings.AddMember(TEXT("TextureSettings"), ::Move(BrokenTextures));
        const FAssetImportResult Refused = Importer.ImportFile(Sources + TEXT("/Crate.obj"), TEXT("/Project/Untuned"), Broken);
        TEST_EXPECT(Refused.Error == EAssetImportError::ImportFailed && Refused.Message.Contains(TEXT("TextureSettings.Textures/wood isn't an object")));
    }

    TEST_SECTION(TEXT("A model and its textures in a folder past MAX_PATH import into assets past it, reimport and are found unchanged"));
    {
        FString LongSources = Sources;
        FString Folder      = TEXT("/Project");
        while (LongSources.Length() <= 280)
        {
            LongSources += TEXT("/A source folder of a long name");
        }

        while ((Content + Folder).Length() <= 280)
        {
            Folder += TEXT("/A content folder of a long name");
        }

        TEST_EXPECT(File::CreateDirectoryTree(LongSources + TEXT("/Textures")));
        for (const CHAR_T* Name : { TEXT("/Crate.obj"), TEXT("/Crate.mtl"), TEXT("/Textures/wood.png"), TEXT("/Textures/metal.png"), TEXT("/Textures/metal_n.png") })
        {
            TEST_EXPECT(FPlatformFile::CopyFile(*(Sources + Name), *(LongSources + Name), true));
        }

        const FAssetImportResult Result = Importer.ImportFile(LongSources + TEXT("/Crate.obj"), Folder);
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.WrittenAssets.Contains(Folder + TEXT("/Textures/wood.dxrasset")));

        FTextureAssetData Wood;
        FGuid             Guid;
        TEST_EXPECT(ReadTexture(Content + Folder.SubString(8, Folder.Length() - 8) + TEXT("/Textures/wood.dxrasset"), Wood, Guid) && Wood.Mips.Size() == 4);

        FAssetSourceStatus Status;
        FString            Error;
        TEST_EXPECT(Importer.Reimport(Folder + TEXT("/Meshes/Lid.dxrasset")).Error == EAssetImportError::None);
        TEST_EXPECT(Importer.CheckSource(Folder + TEXT("/Meshes/Lid.dxrasset"), Status, Error) && Status.State == EAssetSourceState::Unchanged);
    }

    TEST_SECTION(TEXT("Only the selected nodes are imported, with the materials and textures they use"));
    {
        FAssetImportOptions Options;
        Options.Settings = FJsonValue::MakeObject();

        FJsonValue Nodes = FJsonValue::MakeArray();
        Nodes.Add(FJsonValue(TEXT("Lid")));
        Options.Settings.AddMember(TEXT("Nodes"), ::Move(Nodes));

        const FAssetImportResult Result = Importer.ImportFile(Sources + TEXT("/Crate.obj"), TEXT("/Project/LidOnly"), Options);
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.WrittenAssets.Size() == 3);
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/LidOnly/Meshes/Lid.dxrasset"))) && !FPlatformFile::IsFile(*(Content + TEXT("/LidOnly/Meshes/Crate.dxrasset"))));
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/LidOnly/Materials/Wood.dxrmaterial"))));

        FJsonValue Unknown = FJsonValue::MakeArray();
        Unknown.Add(FJsonValue(TEXT("Crate/Handle")));
        Options.Settings = MakeSettings(TEXT("Nodes"), ::Move(Unknown));

        const FAssetImportResult Refused = Importer.ImportFile(Sources + TEXT("/Crate.obj"), TEXT("/Project/Handle"), Options);
        TEST_EXPECT(Refused.Error == EAssetImportError::ImportFailed && Refused.Message.Contains(TEXT("Crate/Handle")));
    }

    TEST_SECTION(TEXT("Combining bakes the selected nodes into one mesh, a submesh for each part and a slot for each material"));
    {
        FAssetImportOptions Options;
        Options.Settings = MakeSettings(TEXT("Mode"), FJsonValue(TEXT("Combine")));

        const FAssetImportResult Result = Importer.ImportFile(Sources + TEXT("/Crate.obj"), TEXT("/Project/Combined"), Options);
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.WrittenAssets.Size() == 6);

        FMeshAssetData Combined;
        FGuid          CombinedGuid;
        TEST_EXPECT(ReadMesh(Content + TEXT("/Combined/Meshes/Crate.dxrasset"), Combined, CombinedGuid));
        FMeshAssetData Crate;
        FMeshAssetData Lid;
        FGuid          PartGuid;
        TEST_EXPECT(ReadMesh(Content + TEXT("/Crate/Meshes/Crate.dxrasset"), Crate, PartGuid) && ReadMesh(Content + TEXT("/Crate/Meshes/Lid.dxrasset"), Lid, PartGuid));
        TEST_EXPECT(Combined.Mesh.PackedVertexCount == Crate.Mesh.PackedVertexCount + Lid.Mesh.PackedVertexCount && Combined.Mesh.Indices.Size() == 9);
        TEST_EXPECT(Combined.Mesh.SubMeshes.Size() == 3 && Combined.MaterialSlots.Size() == 2);
        TEST_EXPECT(Combined.Mesh.SubMeshes.Size() == 3 && Combined.Mesh.SubMeshes[0].MaterialIndex == 0 && Combined.Mesh.SubMeshes[1].MaterialIndex == 1 && Combined.Mesh.SubMeshes[2].MaterialIndex == 0);
        TEST_EXPECT(Combined.Mesh.SubMeshes.Size() == 3 && Combined.Mesh.SubMeshes[2].StartIndex == 6 && Combined.Mesh.Indices[6] >= uint32(Crate.Mesh.PackedVertexCount));
        TEST_EXPECT(Combined.MaterialSlots.Size() == 2 && Combined.MaterialSlots[0].Name.Equals(TEXT("Wood")) && Combined.MaterialSlots[1].Name.Equals(TEXT("Metal")));
    }

    TEST_SECTION(TEXT("An instancer's prototype bakes its nodes' meshes in the scene's order, a nested node's before a later sibling's"));
    {
        TEST_EXPECT(WriteText(Sources + TEXT("/Grove.usda"), TEXT(R"(#usda 1.0
(
    metersPerUnit = 1
    upAxis = "Y"
)

def PointInstancer "Scatter"
{
    rel prototypes = [</Scatter/Prototypes/Tree>]
    int[] protoIndices = [0, 0]
    point3f[] positions = [(0, 0, 0), (5, 0, 0)]

    def Scope "Prototypes"
    {
        def Xform "Tree"
        {
            def Xform "Branch"
            {
                def Mesh "Leaf"
                {
                    int[] faceVertexCounts = [3]
                    int[] faceVertexIndices = [0, 1, 2]
                    point3f[] points = [(0, 2, 0), (1, 2, 0), (0, 3, 0)]
                    uniform token subdivisionScheme = "none"
                }
            }

            def Mesh "Trunk"
            {
                int[] faceVertexCounts = [4]
                int[] faceVertexIndices = [0, 1, 2, 3]
                point3f[] points = [(0, 0, 0), (1, 0, 0), (1, 2, 0), (0, 2, 0)]
                uniform token subdivisionScheme = "none"
            }
        }
    }
}
)")));

        const FAssetImportResult Result = Importer.ImportFile(Sources + TEXT("/Grove.usda"), TEXT("/Project/Grove"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);

        FMeshAssetData Tree;
        FGuid          TreeGuid;
        TEST_EXPECT(ReadMesh(Content + TEXT("/Grove/Meshes/Scatter_Tree.dxrasset"), Tree, TreeGuid));
        TEST_EXPECT(Tree.Mesh.SubMeshes.Size() == 2 && Tree.Mesh.SubMeshes[0].IndexCount == 3 && Tree.Mesh.SubMeshes[1].IndexCount == 6);
    }

    File::DeleteDirectoryTree(Root);

    TEST_END();
}

bool MeshLarge_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A glTF grid of 49 million vertices imports as one mesh whose payload passes 2 GB, and without its normals as 294 million, each written and read back (3.20f)"));
    {
        const FString Root    = File::MakeAbsolute(TEXT("MeshLargeTests.Scratch"));
        const FString Sources = Root + TEXT("/Sources");
        const FString Content = Root + TEXT("/Content");
        File::DeleteDirectoryTree(Root);
        File::CreateDirectoryTree(Sources);
        File::CreateDirectoryTree(Content);

        // Positions, normals, then indices, two triangles a grid square, written a row at a time; with normals each grid point is one vertex
        static constexpr int32 Side          = 7000;
        const int64            NumVertices   = int64(Side) * Side;
        const int64            NumIndices    = int64(Side - 1) * (Side - 1) * 6;
        const int64            PositionBytes = NumVertices * 12;
        const int64            IndexBytes    = NumIndices * 4;
        {
            TFileRef<IPlatformFile> Bin = FPlatformFile::OpenForWrite(Sources + TEXT("/Grid.bin"));
            bool          bWritten = Bin.IsValid();
            TArray<float> Row;
            for (int32 Y = 0; bWritten && Y < Side; ++Y)
            {
                Row.Clear();
                for (int32 X = 0; X < Side; ++X)
                {
                    Row.Append({ static_cast<float>(X), static_cast<float>(Y), 0.0f });
                }

                bWritten = Bin->Write(reinterpret_cast<const uint8*>(Row.Data()), static_cast<uint32>(Row.Size() * 4)) == Row.Size() * 4;
            }

            Row.Clear();
            for (int32 X = 0; X < Side; ++X)
            {
                Row.Append({ 0.0f, 0.0f, 1.0f });
            }

            for (int32 Y = 0; bWritten && Y < Side; ++Y)
            {
                bWritten = Bin->Write(reinterpret_cast<const uint8*>(Row.Data()), static_cast<uint32>(Row.Size() * 4)) == Row.Size() * 4;
            }

            TArray<uint32> Indices;
            for (int32 Y = 0; bWritten && Y + 1 < Side; ++Y)
            {
                Indices.Clear();
                for (int32 X = 0; X + 1 < Side; ++X)
                {
                    const uint32 Corner = static_cast<uint32>(Y * Side + X);
                    Indices.Append({ Corner, Corner + 1, Corner + Side, Corner + 1, Corner + Side + 1, Corner + Side });
                }

                bWritten = Bin->Write(reinterpret_cast<const uint8*>(Indices.Data()), static_cast<uint32>(Indices.Size() * 4)) == Indices.Size() * 4;
            }

            TEST_EXPECT(bWritten);
        }

        // The same grid without its normals: glTF's flat normals give each triangle corner a vertex of its own, 294 million, so even one
        // stream passes 2 GB
        const auto MakeJson = [&](const CHAR_T* Name, const CHAR_T* Normal)
        {
            return FString::Printf(TEXT("{\"asset\":{\"version\":\"2.0\"},\"scene\":0,\"scenes\":[{\"nodes\":[0]}],\"nodes\":[{\"mesh\":0,\"name\":\"%s\"}],")
            TEXT("\"meshes\":[{\"name\":\"%s\",\"primitives\":[{\"attributes\":{\"POSITION\":0%s},\"indices\":2}]}],")
            TEXT("\"buffers\":[{\"uri\":\"Grid.bin\",\"byteLength\":%lld}],")
            TEXT("\"bufferViews\":[{\"buffer\":0,\"byteOffset\":0,\"byteLength\":%lld},{\"buffer\":0,\"byteOffset\":%lld,\"byteLength\":%lld},")
            TEXT("{\"buffer\":0,\"byteOffset\":%lld,\"byteLength\":%lld}],")
            TEXT("\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":%lld,\"type\":\"VEC3\",\"min\":[0,0,0],\"max\":[%d,%d,0]},")
            TEXT("{\"bufferView\":1,\"componentType\":5126,\"count\":%lld,\"type\":\"VEC3\"},")
            TEXT("{\"bufferView\":2,\"componentType\":5125,\"count\":%lld,\"type\":\"SCALAR\"}]}"),
            Name, Name, Normal, PositionBytes * 2 + IndexBytes, PositionBytes, PositionBytes, PositionBytes, PositionBytes * 2, IndexBytes, NumVertices, Side - 1, Side - 1, NumVertices, NumIndices);
        };

        TEST_EXPECT(WriteText(Sources + TEXT("/Grid.gltf"), MakeJson(TEXT("Grid"), TEXT(",\"NORMAL\":1"))));
        TEST_EXPECT(WriteText(Sources + TEXT("/Flat.gltf"), MakeJson(TEXT("Flat"), TEXT(""))));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter                   Importer(Mounts);
        Importer.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(TextureFactory));
        const FAssetImportResult Result = Importer.ImportFile(Sources + TEXT("/Grid.gltf"), TEXT("/Project/Grid"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);

        TArray64<uint8> Payload;
        FGuid           Guid;
        FMeshAssetData  Mesh;
        FString         Error;
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Grid/Meshes/Grid.dxrasset"))) && ReadPayload(Content + TEXT("/Grid/Meshes/Grid.dxrasset"), Payload, Guid));
        TEST_EXPECT(Payload.Size() > (int64(1) << 31) && MeshAssets::Read(Payload, Mesh, Error));
        TEST_EXPECT(Mesh.Mesh.PackedVertexCount == NumVertices && Mesh.Mesh.Indices.Size() == NumIndices);
        Payload.Clear(true);

        const FAssetImportResult FlatResult = Importer.ImportFile(Sources + TEXT("/Flat.gltf"), TEXT("/Project/Flat"));
        FMeshAssetData           FlatMesh;
        TEST_EXPECT(FlatResult.Error == EAssetImportError::None && ReadPayload(Content + TEXT("/Flat/Meshes/Flat.dxrasset"), Payload, Guid));
        TEST_EXPECT(Payload.Size() > (int64(5) << 31) && MeshAssets::Read(Payload, FlatMesh, Error));
        TEST_EXPECT(FlatMesh.Mesh.PackedVertexCount == NumIndices && FlatMesh.Mesh.Indices.Size() == NumIndices);
        File::DeleteDirectoryTree(Root);
    }

    TEST_END();
}
