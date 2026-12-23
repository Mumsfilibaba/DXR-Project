#include "ModelAssetTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/AssetMetadata.h>
#include <AssetCore/TextureAssetFactory.h>
#include <Core/Filesystem/File.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/MeshAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <FormatPNG/PNG.h>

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

// An 8x8 gradient, its green Shade, so images of different shades differ, every texel half clear where bHalfClear
static bool WritePng(const FString& Filename, uint8 Shade = 128, bool bHalfClear = false)
{
    TArray<uint8> Pixels;
    for (int32 Index = 0; Index < 8 * 8; ++Index)
    {
        Pixels.Append({ static_cast<uint8>(Index * 4), Shade, static_cast<uint8>(255 - Index * 4), static_cast<uint8>(bHalfClear ? 128 : 255) });
    }

    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));

    FString Error;
    return PNG::WriteFile(Filename, FImageView(Pixels.Data(), 8, 8), Error);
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

// A DXT1 DDS of 8x8 with its whole mip chain, seven blocks of eight bytes counting up, which no build makes of anything else
static TArray<uint8> MakeBlockDDS(TArray<uint8>& OutBlocks)
{
    TArray<uint8> Bytes;
    Bytes.Reset(128, 0);
    const auto Write = [&Bytes](int32 Offset, uint32 Value)
    {
        Memory::Memcpy(&Bytes[Offset], &Value, 4);
    };

    Write(0, 0x20534444);
    Write(4, 124);
    Write(8, 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000);
    Write(12, 8);
    Write(16, 8);
    Write(28, 4);
    Write(76, 32);
    Write(80, 0x4);
    Write(84, 0x31545844);
    Write(108, 0x1000 | 0x400008);
    for (int32 Byte = 0; Byte < 7 * 8; ++Byte)
    {
        OutBlocks.Add(static_cast<uint8>(Byte + 1));
    }

    Bytes.Append(OutBlocks);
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
        TEST_EXPECT(FModelAssetFactory::MakeFileName(TEXT("T\xC3\xBCr\t<1>")).Equals(TEXT("T\xC3\xBCr__1_")));

        TArray<FString> Companions;
        ModelFactory->GetCompanionFiles(Sources + TEXT("/Crate.obj"), Companions);
        TEST_EXPECT(Companions.Size() == 4);
        TEST_EXPECT(Companions.Contains(File::CombinePath(Sources, TEXT("Crate.mtl"))));
        TEST_EXPECT(Companions.Contains(Sources + TEXT("/Textures/metal_n.png")) && !Companions.Contains(Sources + TEXT("/Textures/missing.png")));
    }

    TEST_SECTION(TEXT("What building a model's texture warns of is the import's"));
    {
        TEST_EXPECT(FPlatformFile::CopyFile(*(Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/JPEG/truncated.jpg")), *(Sources + TEXT("/Textures/truncated.jpg")), true));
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
        // gives map_bump and bump, where one given again with another file is said. Copies of the crate's textures, so the crate builds its own
        TEST_EXPECT(WriteText(Sources + TEXT("/Textures/opaque.tif"), TEXT("not an image")));
        TEST_EXPECT(FPlatformFile::CopyFile(*(Sources + TEXT("/Textures/wood.png")), *(Sources + TEXT("/Textures/grain.png")), true));
        TEST_EXPECT(FPlatformFile::CopyFile(*(Sources + TEXT("/Textures/metal.png")), *(Sources + TEXT("/Textures/steel.png")), true));
        TEST_EXPECT(WriteText(Sources + TEXT("/Said.mtl"),
            TEXT("newmtl Shiny\nKd 1 1 1\nTf 1 1 1\nsharpness 60\nPs 0.5\nillum 7\nmap_Kd -mm 0 2 Textures/grain.png\nmap_Ks Textures/steel.png\nmap_Ps Textures/metal_n.png\nbump Textures/opaque.tif\nmap_bump Textures/opaque.tif\nmap_Ke Textures/grain.png\nmap_Ke Textures/steel.png\n\n")
            TEXT("newmtl Plain\nPm 1\nmap_Pm Textures/grain.png\n\n")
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
        TEST_EXPECT(Said(TEXT("'Shiny''s specular texture"), TEXT("steel.png' feeds nothing the material reads")));
        TEST_EXPECT(Said(TEXT("grain.png' is read as Color and as Single"), TEXT("so it's built as Color")));

        // The texture nothing reads isn't built, so it isn't a file the import read
        FAssetMetadata Metadata;
        FString        MetadataError;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Said/Textures/grain.dxrasset"), Metadata, MetadataError) && !Metadata.CompanionFiles.IsEmpty());
        TEST_EXPECT(!Metadata.CompanionFiles.ContainsWithPredicate([](const FAssetSourceFile& File) { return File.File.EndsWith(TEXT("steel.png")); }));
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

    TEST_SECTION(TEXT("A texture another import built from the same file with the same settings is used rather than built again; other settings, a changed file or another alpha measured build their own"));
    {
        // A model of one material reading Map, imported into Folder with Settings
        const auto ImportOne = [&](const CHAR_T* Name, const FString& Material, const FString& Folder, const FJsonValue& Settings)
        {
            WriteText(Sources + TEXT("/") + Name + TEXT(".mtl"), FString(TEXT("newmtl One\n")) + Material);
            WriteText(Sources + TEXT("/") + Name + TEXT(".obj"), FString(TEXT("mtllib ")) + Name + TEXT(".mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 0 1\nusemtl One\nf 1/1 2/2 3/3\n"));
            FAssetImportOptions Options;
            Options.Settings = Settings;
            return Importer.ImportFile(Sources + TEXT("/") + Name + TEXT(".obj"), Folder, Options);
        };

        const auto BaseColorOf = [&](const FString& Folder)
        {
            FMaterialAssetData Material;
            FString            Error;
            return MaterialAssets::LoadFromFile(Content + Folder.SubString(8, Folder.Length() - 8) + TEXT("/Materials/One.dxrmaterial"), Material, Error) ?
                   Material.Textures[EMaterialTextureSlot::BaseColor].GetPath() : FString();
        };

        // The crate's wood, built the same way, is used, and its META says what it was built from
        const FAssetImportResult Barrel = ImportOne(TEXT("Barrel"), TEXT("map_Kd Textures/wood.png\n"), TEXT("/Project/Barrel"), FJsonValue());
        TEST_EXPECT(Barrel.Error == EAssetImportError::None && Barrel.WrittenAssets.Size() == 2 && BaseColorOf(TEXT("/Project/Barrel")).Equals(TEXT("/Project/Crate/Textures/wood.dxrasset")));

        FAssetMetadata Metadata;
        FString        Error;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Crate/Textures/wood.dxrasset"), Metadata, Error) && Metadata.BuiltFrom.IsObject());
        TEST_EXPECT(Metadata.BuiltFrom.IsObject() && Metadata.BuiltFrom.Find(TEXT("File"))->GetStringOr(TEXT("")).Equals(TEXT("Project:Sources/Textures/wood.png")));
        TEST_EXPECT(Metadata.BuiltFrom.IsObject() && Metadata.BuiltFrom.Find(TEXT("Hash"))->GetStringOr(TEXT("")).Length() == 16 && Metadata.BuiltFrom.Find(TEXT("Settings"))->IsObject());

        // Other settings build their own
        const FAssetImportResult Small = ImportOne(TEXT("Small"), TEXT("map_Kd Textures/wood.png\n"), TEXT("/Project/Small"), MakeSettings(TEXT("MaxTextureResolution"), FJsonValue(4)));
        TEST_EXPECT(Small.Error == EAssetImportError::None && BaseColorOf(TEXT("/Project/Small")).Equals(TEXT("/Project/Small/Textures/wood.dxrasset")));

        // A file changed since builds its own
        TEST_EXPECT(FPlatformFile::CopyFile(*(Sources + TEXT("/Textures/wood.png")), *(Sources + TEXT("/Textures/oak.png")), true));
        TEST_EXPECT(ImportOne(TEXT("First"), TEXT("map_Kd Textures/oak.png\n"), TEXT("/Project/First"), FJsonValue()).Error == EAssetImportError::None);
        TEST_EXPECT(WritePng(Sources + TEXT("/Textures/oak.png"), 40));
        TEST_EXPECT(ImportOne(TEXT("Second"), TEXT("map_Kd Textures/oak.png\n"), TEXT("/Project/Second"), FJsonValue()).Error == EAssetImportError::None);
        TEST_EXPECT(BaseColorOf(TEXT("/Project/Second")).Equals(TEXT("/Project/Second/Textures/oak.dxrasset")));

        // A blended material measures its base colour's alpha, so its texture is another build, which the next such import uses with the alpha
        // it measured, blending as the first does
        const FAssetImportResult Glass  = ImportOne(TEXT("Glass"), TEXT("d 0.5\nmap_Kd Textures/wood.png\n"), TEXT("/Project/Glass"), FJsonValue());
        const FAssetImportResult Glass2 = ImportOne(TEXT("Glass2"), TEXT("d 0.5\nmap_Kd Textures/wood.png\n"), TEXT("/Project/Glass2"), FJsonValue());
        TEST_EXPECT(Glass.Error == EAssetImportError::None && BaseColorOf(TEXT("/Project/Glass")).Equals(TEXT("/Project/Glass/Textures/wood.dxrasset")));
        TEST_EXPECT(Glass2.Error == EAssetImportError::None && BaseColorOf(TEXT("/Project/Glass2")).Equals(TEXT("/Project/Glass/Textures/wood.dxrasset")));
        FMaterialAssetData GlassMaterial;
        FMaterialAssetData Glass2Material;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Glass/Materials/One.dxrmaterial"), GlassMaterial, Error) && MaterialAssets::LoadFromFile(Content + TEXT("/Glass2/Materials/One.dxrmaterial"), Glass2Material, Error));
        TEST_EXPECT(GlassMaterial.Info.MaterialFlags == Glass2Material.Info.MaterialFlags && GlassMaterial.Info.Opacity == Glass2Material.Info.Opacity);

        // An opacity of half-clear alpha blends under the Auto blend mode, as its build measures, where one not measured would be a mask; the
        // next import uses the texture and the alpha it measured, and blends alike
        TEST_EXPECT(WritePng(Sources + TEXT("/Textures/leaf.png"), 128, true));
        const FAssetImportResult Leaf  = ImportOne(TEXT("Leaf"), TEXT("map_Kd Textures/leaf.png\nmap_d -imfchan m Textures/leaf.png\n"), TEXT("/Project/Leaf"), FJsonValue());
        const FAssetImportResult Leaf2 = ImportOne(TEXT("Leaf2"), TEXT("map_Kd Textures/leaf.png\nmap_d -imfchan m Textures/leaf.png\n"), TEXT("/Project/Leaf2"), FJsonValue());
        TEST_EXPECT(Leaf2.Error == EAssetImportError::None && BaseColorOf(TEXT("/Project/Leaf2")).Equals(TEXT("/Project/Leaf/Textures/leaf.dxrasset")));
        FMaterialAssetData LeafMaterial;
        FMaterialAssetData Leaf2Material;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Leaf/Materials/One.dxrmaterial"), LeafMaterial, Error) && MaterialAssets::LoadFromFile(Content + TEXT("/Leaf2/Materials/One.dxrmaterial"), Leaf2Material, Error));
        TEST_EXPECT(IsEnumFlagSet(LeafMaterial.Info.MaterialFlags, EMaterialFlags::Translucent) && !IsEnumFlagSet(LeafMaterial.Info.MaterialFlags, EMaterialFlags::EnableAlpha));
        TEST_EXPECT(LeafMaterial.Info.MaterialFlags == Leaf2Material.Info.MaterialFlags);

        // Settings are compared as the texture factory reads them, so a usage spelt in lower case is the crate's
        FJsonValue Spelled = FJsonValue::MakeObject();
        FJsonValue Usage   = FJsonValue::MakeObject();
        Usage.AddMember(TEXT("Usage"), FJsonValue(TEXT("color")));
        Spelled.AddMember(TEXT("Textures/wood"), ::Move(Usage));
        TEST_EXPECT(ImportOne(TEXT("Spelled"), TEXT("map_Kd Textures/wood.png\n"), TEXT("/Project/Spelled"), MakeSettings(TEXT("TextureSettings"), ::Move(Spelled))).Error == EAssetImportError::None);
        TEST_EXPECT(BaseColorOf(TEXT("/Project/Spelled")).Equals(TEXT("/Project/Crate/Textures/wood.dxrasset")));

        // A texture imported on its own is used by a model that would build it alike
        TEST_EXPECT(FPlatformFile::CopyFile(*(Sources + TEXT("/Textures/wood.png")), *(Sources + TEXT("/Textures/loose.png")), true));
        TEST_EXPECT(Importer.ImportFile(Sources + TEXT("/Textures/loose.png"), TEXT("/Project/Loose")).Error == EAssetImportError::None);
        TEST_EXPECT(ImportOne(TEXT("Tied"), TEXT("map_Kd Textures/loose.png\n"), TEXT("/Project/Tied"), FJsonValue()).Error == EAssetImportError::None);
        TEST_EXPECT(BaseColorOf(TEXT("/Project/Tied")).Equals(TEXT("/Project/Loose/loose.dxrasset")));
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

        // Wood keeps four texels and no mips, as its settings say; metal, given none, is the crate's, built as this import would build it
        const auto CheckSizes = [&]()
        {
            FTextureAssetData Wood;
            FTextureAssetData Metal;
            FGuid             Guid;
            return ReadTexture(Content + TEXT("/Tuned/Textures/wood.dxrasset"), Wood, Guid) && ReadTexture(Content + TEXT("/Crate/Textures/metal.dxrasset"), Metal, Guid) &&
                   Wood.Mips.Size() == 1 && Wood.Mips[0].Width == 4 && Metal.Mips.Size() == 4 && Metal.Mips[0].Width == 8 &&
                   !FPlatformFile::IsFile(*(Content + TEXT("/Tuned/Textures/metal.dxrasset")));
        };

        TEST_EXPECT(CheckSizes());

        // The model's reimport reads its settings from META, texture settings and all
        FAssetMetadata Metadata;
        FString        Error;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Tuned/Meshes/Lid.dxrasset"), Metadata, Error) && Metadata.ImportSettings.Find(TEXT("TextureSettings")));
        TEST_EXPECT(Metadata.ImportSettings.Find(TEXT("TextureSettings")) && Metadata.ImportSettings.Find(TEXT("TextureSettings"))->Find(TEXT("Textures/wood")));
        TEST_EXPECT(Importer.Reimport(TEXT("/Project/Tuned/Textures/wood.dxrasset")).Error == EAssetImportError::None && CheckSizes());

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

    TEST_SECTION(TEXT("A model's DDS texture keeps its blocks and mips as it does imported on its own, and is the texture imported on its own where there is one"));
    {
        TArray<uint8> Blocks;
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Textures/bark.dds"), MakeBlockDDS(Blocks)));
        TEST_EXPECT(WriteText(Sources + TEXT("/Stump.mtl"), TEXT("newmtl Bark\nmap_Kd Textures/bark.dds\n")));
        TEST_EXPECT(WriteText(Sources + TEXT("/Stump.obj"), TEXT("mtllib Stump.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 0 1\no Stump\nusemtl Bark\nf 1/1 2/2 3/3\n")));

        FTextureAssetData Bark;
        FGuid             BarkGuid;
        TEST_EXPECT(Importer.ImportFile(Sources + TEXT("/Stump.obj"), TEXT("/Project/Stump")).Error == EAssetImportError::None);
        TEST_EXPECT(ReadTexture(Content + TEXT("/Stump/Textures/bark.dxrasset"), Bark, BarkGuid) && Bark.Format == ETextureFormat::BC1_UNorm && Bark.Mips.Size() == 4);
        int32 Offset = 0;
        for (const FTextureMip& Mip : Bark.Mips)
        {
            TEST_EXPECT(Offset + Mip.Data.Size() <= Blocks.Size() && Memory::Memcmp(Mip.Data.Data(), Blocks.Data() + Offset, Mip.Data.Size()) == 0);
            Offset += static_cast<int32>(Mip.Data.Size());
        }

        // One inside a glTF's buffer, after a triangle's positions and texture coordinates, keeps them the same
        const float   Triangle[15] = { 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f };
        TArray<uint8> Unused;
        TArray<uint8> Buffer;
        Buffer.Append(reinterpret_cast<const uint8*>(Triangle), static_cast<int32>(sizeof(Triangle)));
        Buffer.Append(MakeBlockDDS(Unused));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Twig.bin"), Buffer));
        TEST_EXPECT(WriteText(Sources + TEXT("/Twig.gltf"),
            TEXT("{ \"asset\": { \"version\": \"2.0\" }, \"scene\": 0, \"scenes\": [ { \"nodes\": [ 0 ] } ], \"nodes\": [ { \"mesh\": 0, \"name\": \"Twig\" } ],\n")
            TEXT("\"meshes\": [ { \"name\": \"Twig\", \"primitives\": [ { \"attributes\": { \"POSITION\": 0, \"TEXCOORD_0\": 1 }, \"material\": 0 } ] } ],\n")
            TEXT("\"materials\": [ { \"name\": \"Bark\", \"pbrMetallicRoughness\": { \"baseColorTexture\": { \"index\": 0 } } } ], \"textures\": [ { \"source\": 0 } ],\n")
            TEXT("\"images\": [ { \"name\": \"rind\", \"bufferView\": 2, \"mimeType\": \"image/vnd-ms.dds\" } ],\n")
            TEXT("\"accessors\": [ { \"bufferView\": 0, \"componentType\": 5126, \"count\": 3, \"type\": \"VEC3\", \"min\": [ 0, 0, 0 ], \"max\": [ 1, 1, 0 ] },\n")
            TEXT("{ \"bufferView\": 1, \"componentType\": 5126, \"count\": 3, \"type\": \"VEC2\" } ],\n")
            TEXT("\"bufferViews\": [ { \"buffer\": 0, \"byteLength\": 36 }, { \"buffer\": 0, \"byteOffset\": 36, \"byteLength\": 24 }, { \"buffer\": 0, \"byteOffset\": 60, \"byteLength\": 184 } ],\n")
            TEXT("\"buffers\": [ { \"uri\": \"Twig.bin\", \"byteLength\": 244 } ] }\n")));
        TEST_EXPECT(Buffer.Size() == 244 && Importer.ImportFile(Sources + TEXT("/Twig.gltf"), TEXT("/Project/Twig")).Error == EAssetImportError::None);
        FTextureAssetData Rind;
        TEST_EXPECT(ReadTexture(Content + TEXT("/Twig/Textures/rind.dxrasset"), Rind, BarkGuid) && Rind.Format == ETextureFormat::BC1_UNorm && Rind.Mips.Size() == 4);
        TEST_EXPECT(Rind.Mips.Size() == 4 && Rind.Mips[3].Data.Size() == 8 && Memory::Memcmp(Rind.Mips[3].Data.Data(), Blocks.Data() + 48, 8) == 0);

        // Imported on its own first, a model takes that one
        TEST_EXPECT(FPlatformFile::CopyFile(*(Sources + TEXT("/Textures/bark.dds")), *(Sources + TEXT("/Textures/lone.dds")), true));
        TEST_EXPECT(WriteText(Sources + TEXT("/Log.mtl"), TEXT("newmtl Bark\nmap_Kd Textures/lone.dds\n")));
        TEST_EXPECT(WriteText(Sources + TEXT("/Log.obj"), TEXT("mtllib Log.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 0 1\no Log\nusemtl Bark\nf 1/1 2/2 3/3\n")));
        TEST_EXPECT(Importer.ImportFile(Sources + TEXT("/Textures/lone.dds"), TEXT("/Project/Lone")).Error == EAssetImportError::None);
        const FAssetImportResult Result = Importer.ImportFile(Sources + TEXT("/Log.obj"), TEXT("/Project/Log"));
        FMaterialAssetData       Material;
        FString                  Error;
        TEST_EXPECT(Result.Error == EAssetImportError::None && !Result.WrittenAssets.Contains(FString(TEXT("/Project/Log/Textures/lone.dxrasset"))));
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Log/Materials/Bark.dxrmaterial"), Material, Error) && Material.Textures[EMaterialTextureSlot::BaseColor].GetPath().Equals(TEXT("/Project/Lone/lone.dxrasset")));
    }

    TEST_SECTION(TEXT("Meshes of one name are numbered on from the last, past a name another has, and a scale a float or its inverse can't hold is refused"));
    {
        // Three triangles' meshes named alike but for case, around one named like the second's number would be
        const FString Names[] = { TEXT("Rock"), TEXT("Rock_2"), TEXT("rock"), TEXT("Rock"), TEXT("Rock_2"), TEXT("Rock") };
        FString       Nodes;
        FString       NodeList;
        FString       Meshes;
        for (int32 Index = 0; Index < 6; ++Index)
        {
            const CHAR_T* Comma = Index == 0 ? TEXT("") : TEXT(",");
            NodeList += FString::Printf(TEXT("%s%d"), Comma, Index);
            Nodes    += FString::Printf(TEXT("%s{\"mesh\":%d,\"name\":\"%s\"}"), Comma, Index, *Names[Index]);
            Meshes   += FString::Printf(TEXT("%s{\"name\":\"%s\",\"primitives\":[{\"attributes\":{\"POSITION\":0}}]}"), Comma, *Names[Index]);
        }

        TEST_EXPECT(WriteText(Sources + TEXT("/Rocks.gltf"), FString(TEXT("{\"asset\":{\"version\":\"2.0\"},\"scenes\":[{\"nodes\":[")) + NodeList + TEXT("]}],\"nodes\":[") + Nodes + TEXT("],\"meshes\":[") + Meshes +
            TEXT("],\"buffers\":[{\"uri\":\"data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA\",\"byteLength\":36}],\"bufferViews\":[{\"buffer\":0,\"byteLength\":36}],")
            TEXT("\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\",\"min\":[0,0,0],\"max\":[1,1,0]}]}")));
        const FAssetImportResult Result = Importer.ImportFile(Sources + TEXT("/Rocks.gltf"), TEXT("/Project/Rocks"));
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.WrittenAssets.Size() == 6);
        for (const CHAR_T* Name : { TEXT("Rock"), TEXT("Rock_2"), TEXT("rock_3"), TEXT("Rock_4"), TEXT("Rock_2_2"), TEXT("Rock_5") })
        {
            TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Rocks/Meshes/")) + Name + TEXT(".dxrasset")));
        }

        FAssetImportOptions Options;
        for (const double Scale : { 0.0, -1.0, 1.0e39, 1.0e-50 })
        {
            Options.Settings = MakeSettings(TEXT("Scale"), FJsonValue(Scale));
            const FAssetImportResult Refused = Importer.ImportFile(Sources + TEXT("/Crate.obj"), TEXT("/Project/Scaled"), Options);
            TEST_EXPECT(Refused.Error == EAssetImportError::ImportFailed && Refused.Message.Contains(TEXT("Scale isn't")));
        }

        Options.Settings = MakeSettings(TEXT("Scale"), FJsonValue(0.001));
        TEST_EXPECT(Importer.ImportFile(Sources + TEXT("/Crate.obj"), TEXT("/Project/Scaled"), Options).Error == EAssetImportError::None);
    }

    TEST_SECTION(TEXT("A model reimported from where it was moved to writes the textures its import made again rather than taking them for another's"));
    {
        const FString First = ProjectDir + TEXT("/Moving/First");
        const FString Next  = ProjectDir + TEXT("/Moving/Next");
        TEST_EXPECT(WritePng(ProjectDir + TEXT("/Moving/Shared/tile.png"), 33));
        TEST_EXPECT(WriteText(First + TEXT("/Floor.mtl"), TEXT("newmtl Tile\nmap_Kd ../Shared/tile.png\n")));
        TEST_EXPECT(WriteText(First + TEXT("/Floor.obj"), TEXT("mtllib Floor.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 0 1\no Floor\nusemtl Tile\nf 1/1 2/2 3/3\n")));
        TEST_EXPECT(Importer.ImportFile(First + TEXT("/Floor.obj"), TEXT("/Project/Floor")).Error == EAssetImportError::None);
        TEST_EXPECT(File::CreateDirectoryTree(Next));
        for (const CHAR_T* Name : { TEXT("/Floor.obj"), TEXT("/Floor.mtl") })
        {
            TEST_EXPECT(FPlatformFile::MoveFile(*(First + Name), *(Next + Name)));
        }

        const FString            Tile   = TEXT("/Project/Floor/Textures/tile.dxrasset");
        const FAssetImportResult Result = Importer.Reimport(TEXT("/Project/Floor/Meshes/Floor.dxrasset"), Next + TEXT("/Floor.obj"));
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.WrittenAssets.Contains(Tile));

        FAssetMetadata Metadata;
        FString        Error;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Floor/Textures/tile.dxrasset"), Metadata, Error) && Metadata.SourceFile.EndsWith(TEXT("Moving/Next/Floor.obj")));
        FAssetSourceStatus Status;
        TEST_EXPECT(Importer.CheckSource(Tile, Status, Error) && Status.State == EAssetSourceState::Unchanged);
    }

    TEST_SECTION(TEXT("Only the selected nodes are imported, with the materials they use, the textures those read being the crate's, built as they'd be built here"));
    {
        FAssetImportOptions Options;
        Options.Settings = FJsonValue::MakeObject();

        FJsonValue Nodes = FJsonValue::MakeArray();
        Nodes.Add(FJsonValue(TEXT("Lid")));
        Options.Settings.AddMember(TEXT("Nodes"), ::Move(Nodes));

        const FAssetImportResult Result = Importer.ImportFile(Sources + TEXT("/Crate.obj"), TEXT("/Project/LidOnly"), Options);
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.WrittenAssets.Size() == 2);
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/LidOnly/Meshes/Lid.dxrasset"))) && !FPlatformFile::IsFile(*(Content + TEXT("/LidOnly/Meshes/Crate.dxrasset"))));
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/LidOnly/Materials/Wood.dxrmaterial"))));

        FMaterialAssetData LidWood;
        FString            LidError;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/LidOnly/Materials/Wood.dxrmaterial"), LidWood, LidError));
        TEST_EXPECT(LidWood.Textures[EMaterialTextureSlot::BaseColor].GetPath().Equals(TEXT("/Project/Crate/Textures/wood.dxrasset")));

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
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.WrittenAssets.Size() == 3);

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
