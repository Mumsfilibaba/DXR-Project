#include "VolumeAssetTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/AssetMetadata.h>
#include <AssetCore/VolumeAsset.h>
#include <AssetCore/VolumeAssetFactory.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAssetFactory.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/TestMacros.h"

#include <cmath>
#include <cstring>

// Volume assets: payloads written here and read back, damaged copies refused, and Blender's OpenVDB file imported through the factory, its
// grids against what OpenVDB reads of them (write_openvdb_fixtures.py)

static FString GetVolumeFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/OpenVDB/") + Name;
}

static bool ReadVolumeBytes(const FString& Filename, TArray<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
    return FileHandle && File::ReadFile(FileHandle.Get(), OutBytes);
}

static bool WriteVolumeBytes(const FString& Filename, const TArray<uint8>& Bytes)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
    return FileHandle && FileHandle->Write(Bytes.Data(), static_cast<uint32>(Bytes.Size())) == Bytes.Size();
}

// A payload file in a volume asset, or another type's
static bool WriteVolumeAsset(const FString& Payload, const FString& Asset, EAssetType Type, FString& OutError)
{
    FGuid Guid;
    Guid.A = 2;
    FAssetFileWriter Writer(Guid, Type);
    Writer.SetChunkFile(AssetChunk::Data, Payload);
    return Writer.SaveToFile(Asset, OutError);
}

bool VolumeAsset_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("VolumeAssetTests.Scratch"));
    File::DeleteDirectoryTree(Root);
    File::CreateDirectoryTree(Root);

    TEST_SECTION(TEXT("Grids written and read back: their descriptions, buffers on 32 bytes checked against their CRCs, an empty buffer, and damaged payloads refused"));
    {
        TArray<uint8> Small;
        TArray<uint8> Large;
        for (int32 Index = 0; Index < 100; ++Index)
        {
            Small.Add(static_cast<uint8>(Index));
        }

        for (int32 Index = 0; Index < 5000; ++Index)
        {
            Large.Add(static_cast<uint8>(Index * 7));
        }

        FVolumeGridDesc Density;
        Density.Name      = TEXT("density");
        Density.GridClass = TEXT("fog volume");
        Density.ValueType = TEXT("float");
        Density.NumVoxels = 580752;
        Density.BoundsMin[0] = 8;
        Density.BoundsMin[1] = 12;
        Density.BoundsMin[2] = 7;
        Density.BoundsMax[0] = 195;
        Density.BoundsMax[1] = 175;
        Density.BoundsMax[2] = 180;
        Density.bHalf = true;
        FVolumeGridDesc Velocity = Density;
        Velocity.Name      = TEXT("velocity");
        Velocity.ValueType  = TEXT("vec3s");
        Velocity.VectorType = TEXT("contravariant relative");
        Velocity.bHalf      = false;
        FVolumeGridDesc Copy = Density;
        Copy.Name       = TEXT("copy");
        Copy.SharedWith = TEXT("density");

        FVolumeWriter Writer;
        FString       Error;
        const FString Payload = Root + TEXT("/grids.dxvl");
        const FString Asset   = Root + TEXT("/grids.dxrasset");
        TEST_EXPECT(Writer.Begin(Payload, Error) && Writer.AddGrid(Density, Small.Data(), Small.Size(), Error) && Writer.AddGrid(Velocity, Large.Data(), Large.Size(), Error));
        TEST_EXPECT(Writer.AddGrid(Copy, nullptr, 0, Error) && Writer.End(Error) && WriteVolumeAsset(Payload, Asset, EAssetType::Volume, Error));

        const FJsonValue Details = Writer.GetDetails();
        const FJsonValue* Grids  = Details.Find(TEXT("Grids"));
        TEST_EXPECT(Grids && Grids->Num() == 3 && (*Grids)[1].Find(TEXT("Bytes"))->GetInt64Or(0) == 5000 && (*Grids)[2].Find(TEXT("SharedWith"))->GetStringOr(TEXT("")) == TEXT("density"));
        TEST_EXPECT((*Grids)[0].Find(TEXT("Voxels"))->GetInt64Or(0) == 580752 && (*Grids)[0].Find(TEXT("BoundsMax"))->Num() == 3 && (*Grids)[0].Find(TEXT("Half"))->GetBoolOr(false));

        FVolumeReader Reader;
        TArray64<uint8> Read;
        TEST_EXPECT(Reader.OpenAsset(Asset, Error) && Reader.GetGrids().Size() == 3);
        if (Reader.GetGrids().Size() == 3)
        {
            const FVolumeGridDesc& First = Reader.GetGrids()[0];
            TEST_EXPECT(First.Name == TEXT("density") && First.GridClass == TEXT("fog volume") && First.ValueType == TEXT("float") && First.NumVoxels == 580752 && First.bHalf);
            TEST_EXPECT(First.BoundsMin[0] == 8 && First.BoundsMin[2] == 7 && First.BoundsMax[1] == 175 && First.BoundsMax[2] == 180 && First.SharedWith.IsEmpty());
            TEST_EXPECT(Reader.GetGrids()[1].ValueType == TEXT("vec3s") && Reader.GetGrids()[1].VectorType == TEXT("contravariant relative") && !Reader.GetGrids()[1].bHalf);
            TEST_EXPECT(Reader.GetGrids()[2].SharedWith == TEXT("density"));
            TEST_EXPECT(Reader.ReadGrid(0, Read, Error) && Read == Small && Reader.ReadGrid(1, Read, Error) && Read == Large);
            TEST_EXPECT(Reader.ReadGrid(2, Read, Error) && Read.IsEmpty() && Reader.GetBufferSize(1) == 5000 && !Reader.ReadGrid(3, Read, Error));
        }

        // The buffers start on 32 bytes: the first after the 32-byte header, the second after the first's 100 bytes rounded up
        TArray<uint8> Bytes;
        TEST_EXPECT(ReadVolumeBytes(Payload, Bytes) && Bytes.Size() > 160 && Bytes[32] == 0 && Bytes[33] == 1 && Bytes[160] == 0 && Bytes[161] == 7);

        // A changed buffer byte fails its CRC as it's read; a changed table byte fails the table's as the asset opens
        TArray<uint8> Damaged = Bytes;
        Damaged[40] ^= 0xFF;
        TEST_EXPECT(WriteVolumeBytes(Root + TEXT("/buffer.dxvl"), Damaged) && WriteVolumeAsset(Root + TEXT("/buffer.dxvl"), Root + TEXT("/buffer.dxrasset"), EAssetType::Volume, Error));
        FVolumeReader DamagedReader;
        TEST_EXPECT(DamagedReader.OpenAsset(Root + TEXT("/buffer.dxrasset"), Error) && !DamagedReader.ReadGrid(0, Read, Error) && Error.Contains(TEXT("CRC")));

        Damaged = Bytes;
        Damaged[Damaged.Size() - 2] ^= 0xFF;
        TEST_EXPECT(WriteVolumeBytes(Root + TEXT("/table.dxvl"), Damaged) && WriteVolumeAsset(Root + TEXT("/table.dxvl"), Root + TEXT("/table.dxrasset"), EAssetType::Volume, Error));
        FVolumeReader TableReader;
        TEST_EXPECT(!TableReader.OpenAsset(Root + TEXT("/table.dxrasset"), Error) && Error.Contains(TEXT("CRC")));

        Damaged = Bytes;
        Damaged[0] = 'X';
        TEST_EXPECT(WriteVolumeBytes(Root + TEXT("/magic.dxvl"), Damaged) && WriteVolumeAsset(Root + TEXT("/magic.dxvl"), Root + TEXT("/magic.dxrasset"), EAssetType::Volume, Error));
        FVolumeReader MagicReader;
        TEST_EXPECT(!MagicReader.OpenAsset(Root + TEXT("/magic.dxrasset"), Error) && Error.Contains(TEXT("DXVL")));

        TEST_EXPECT(WriteVolumeAsset(Payload, Root + TEXT("/mesh.dxrasset"), EAssetType::Mesh, Error));
        FVolumeReader TypeReader;
        TEST_EXPECT(!TypeReader.OpenAsset(Root + TEXT("/mesh.dxrasset"), Error) && Error.Contains(TEXT("isn't a volume asset")));
    }

    TEST_SECTION(TEXT("Blender's OpenVDB files through the factory: a volume asset listing every grid with its class, value type, and voxels and bounds counted from its tree as OpenVDB counts them, a frustum grid left out, and a file that isn't OpenVDB's refused"));
    {
        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(GetVolumeFixturePath(TEXT("grids.json")), Expected) && Expected.Find(TEXT("openvdb")));
        const FJsonValue* Grids = Expected.Find(TEXT("openvdb")) ? Expected.Find(TEXT("openvdb"))->Find(TEXT("grids")) : nullptr;

        const FString Content = Root + TEXT("/Game/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(MakeSharedPtr<FVolumeAssetFactory>());

        const FAssetImportResult Result = AssetImporter.ImportFile(GetVolumeFixturePath(TEXT("grids.vdb")), TEXT("/Project/Volumes"));
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.WrittenAssets.Size() == 1 && Result.WrittenAssets.Contains(FString(TEXT("/Project/Volumes/grids.dxrasset"))));

        FVolumeReader Reader;
        FString       Error;
        TEST_EXPECT(Reader.OpenAsset(Content + TEXT("/Volumes/grids.dxrasset"), Error) && Reader.GetGrids().Size() == 14);
        for (const FVolumeGridDesc& Grid : Reader.GetGrids())
        {
            // Grids of one name are told apart by their value type, as Blender's fixture gives them different ones
            const FJsonValue* Read = nullptr;
            for (int32 Index = 0; Grids && Index < Grids->Num(); ++Index)
            {
                const FJsonValue& Candidate = (*Grids)[Index];
                if (Candidate.Find(TEXT("name"))->GetStringOr(TEXT("")) == Grid.Name && Candidate.Find(TEXT("value_type"))->GetStringOr(TEXT("")) == Grid.ValueType)
                {
                    Read = &Candidate;
                }
            }

            TEST_EXPECT(Read && Grid.NumVoxels == Read->Find(TEXT("active_voxels"))->GetInt64Or(-2) && Grid.bHalf == Read->Find(TEXT("half"))->GetBoolOr(false));
            if (!Read)
            {
                continue;
            }

            const FString Class = Read->Find(TEXT("class"))->GetStringOr(TEXT(""));
            const FJsonValue& Bounds = *Read->Find(TEXT("bbox"));
            TEST_EXPECT(Grid.GridClass == Class);
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                TEST_EXPECT(Grid.BoundsMin[Axis] == Bounds[0][Axis].GetInt64Or(0) && Grid.BoundsMax[Axis] == Bounds[1][Axis].GetInt64Or(0));
            }

            TEST_EXPECT(Grid.Name != TEXT("density_instance") || Grid.SharedWith == TEXT("density"));
            TEST_EXPECT(Grid.VectorType == (Grid.Name == TEXT("velocity") ? TEXT("contravariant relative") : TEXT("invariant")));
        }

        FAssetMetadata Metadata;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Volumes/grids.dxrasset"), Metadata, Error) && Metadata.Details.Find(TEXT("Grids"))->Num() == 14);
        TEST_EXPECT(Metadata.Details.Find(TEXT("FileVersion"))->GetInt64Or(0) == 225 && Metadata.Details.Find(TEXT("Library"))->GetStringOr(TEXT("")) == TEXT("13.0"));

        int32 Leftovers = 0;
        File::IterateDirectoryTree(Content, [&Leftovers](const FString& Path, bool bIsDirectory)
        {
            Leftovers += !bIsDirectory && Path.EndsWith(TEXT(".tmp")) ? 1 : 0;
            return true;
        });

        TEST_EXPECT(Leftovers == 0);

        // The grids' voxels are counted from their trees, a root tile's 4096 cubed among them; the frustum grid is left out with its reason
        const FAssetImportResult Trees = AssetImporter.ImportFile(GetVolumeFixturePath(TEXT("trees.vdb")), TEXT("/Project/Volumes"));
        FVolumeReader TreesReader;
        TEST_EXPECT(Trees.Error == EAssetImportError::None && TreesReader.OpenAsset(Content + TEXT("/Volumes/trees.dxrasset"), Error) && TreesReader.GetGrids().Size() == 8);
        TEST_EXPECT(Trees.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("'frustum' is left out")) && Warning.Contains(TEXT("frustum transform")) && Warning.Contains(TEXT("NanoVDB")); }));
        const int32 Tiles = TreesReader.GetGrids().FindWithPredicate([](const FVolumeGridDesc& Grid) { return Grid.Name == TEXT("tiles"); });
        TEST_EXPECT(Tiles >= 0 && TreesReader.GetGrids()[Tiles].NumVoxels == 68721612018ll && TreesReader.GetGrids()[Tiles].BoundsMax[0] == 8191);
        const int32 Sphere = TreesReader.GetGrids().FindWithPredicate([](const FVolumeGridDesc& Grid) { return Grid.Name == TEXT("sphere"); });
        TEST_EXPECT(Sphere >= 0 && TreesReader.GetGrids()[Sphere].NumVoxels == 30254 && TreesReader.GetGrids()[Sphere].GridClass == TEXT("level set"));

        TEST_EXPECT(WriteVolumeBytes(Root + TEXT("/not.vdb"), { 'n', 'o', 't', ' ', 'a', ' ', 'v', 'o', 'l', 'u', 'm', 'e' }));
        const FAssetImportResult Refused = AssetImporter.ImportFile(Root + TEXT("/not.vdb"), TEXT("/Project/Volumes"));
        TEST_EXPECT(Refused.Error != EAssetImportError::None && Refused.Message.Contains(TEXT("too short for an OpenVDB header")));
    }

    TEST_SECTION(TEXT("Numbered files as sequences: name.0001.vdb's frames imported at once into a volume each and a sequence listing them at its frame rate, name_7.vdb's too, the frames copied with the source, and a sequence turned off or a lone numbered file kept as one volume"));
    {
        // Blender's smoke caches as numbered frames, in the order their numbers give rather than their names'
        const FString Sources = Root + TEXT("/Sources");
        TArray<uint8> Bytes;
        struct FCopy
        {
            const CHAR_T* From;
            const CHAR_T* To;
        };

        const FCopy Copies[] = {
            { TEXT("fluid_zip_16.vdb"), TEXT("smoke.0010.vdb") }, { TEXT("fluid_blosc_32.vdb"), TEXT("smoke.0002.vdb") }, { TEXT("fluid_none_32.vdb"), TEXT("smoke.0003.vdb") },
            { TEXT("grids.vdb"), TEXT("puff_7.vdb") }, { TEXT("trees.vdb"), TEXT("puff_10.vdb") }, { TEXT("grids.vdb"), TEXT("solo.0005.vdb") }, { TEXT("grids.vdb"), TEXT("smoke.0004.txt") },
        };

        for (const FCopy& Copy : Copies)
        {
            TEST_EXPECT(ReadVolumeBytes(GetVolumeFixturePath(Copy.From), Bytes) && File::CreateDirectoryTree(Sources) && WriteVolumeBytes(Sources + TEXT("/") + Copy.To, Bytes));
        }

        FVolumeAssetFactory Factory;
        TArray<FString>     Companions;
        Factory.GetCompanionFiles(Sources + TEXT("/smoke.0002.vdb"), Companions);
        TEST_EXPECT(Companions.Size() == 2 && Companions.ContainsWithPredicate([](const FString& Path) { return Path.EndsWith(TEXT("smoke.0010.vdb")); }));

        const FString Content = Root + TEXT("/Sequences/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(MakeSharedPtr<FVolumeAssetFactory>());

        FAssetImportOptions Options;
        Options.Settings = FJsonValue::MakeObject();
        Options.Settings.AddMember(TEXT("FrameRate"), FJsonValue(30.0));
        const FAssetImportResult Smoke = AssetImporter.ImportFile(Sources + TEXT("/smoke.0002.vdb"), TEXT("/Project/Smoke"), Options);
        TEST_EXPECT(Smoke.Error == EAssetImportError::None && Smoke.WrittenAssets.Size() == 4 && Smoke.WrittenAssets.Contains(FString(TEXT("/Project/Smoke/smoke.dxrvolumeseq"))));
        TEST_EXPECT(Smoke.WrittenAssets.Contains(FString(TEXT("/Project/Smoke/smoke/smoke.0010.dxrasset"))) && Smoke.WrittenAssets.Contains(FString(TEXT("/Project/Smoke/smoke/smoke.0002.dxrasset"))));

        // Each frame's asset records the sequence's other files, so a frame changed on disk makes every one stale
        FAssetMetadata FrameMetadata;
        FString        FrameError;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Smoke/smoke/smoke.0002.dxrasset"), FrameMetadata, FrameError) && FrameMetadata.CompanionFiles.Size() == 2);
        TEST_EXPECT(FrameMetadata.CompanionFiles.Size() == 2 && FrameMetadata.CompanionFiles[0].File.EndsWith(TEXT("smoke.0003.vdb")) && FrameMetadata.CompanionFiles[1].File.EndsWith(TEXT("smoke.0010.vdb")));

        FJsonValue               Document;
        FVolumeSequenceAssetData Sequence;
        FString                  Error;
        TEST_EXPECT(Json::LoadFromFile(Content + TEXT("/Smoke/smoke.dxrvolumeseq"), Document) && VolumeSequenceAssets::FromJson(Document, Sequence, Error));
        TEST_EXPECT(Sequence.FrameRate == 30.0 && Sequence.Frames.Size() == 3 && Sequence.Guid.IsValid() && Document.Find(TEXT("Dependencies"))->Num() == 3);
        const int32 Numbers[3] = { 2, 3, 10 };
        for (int32 Index = 0; Index < Sequence.Frames.Size() && Index < 3; ++Index)
        {
            FVolumeReader Frame;
            TEST_EXPECT(Sequence.Frames[Index].Frame == Numbers[Index] && Sequence.Frames[Index].Volume.GetGuid().IsValid());
            TEST_EXPECT(Frame.OpenAsset(Content + TEXT("/Smoke/smoke/") + FString::Printf(TEXT("smoke.%04d.dxrasset"), Numbers[Index]), Error) && Frame.GetGrids().Size() == 5);
            TEST_EXPECT(Sequence.Frames[Index].Volume.GetPath() == FString::Printf(TEXT("/Project/Smoke/smoke/smoke.%04d.dxrasset"), Numbers[Index]));
        }

        // An underscore numbers frames too, but with sequences turned off only the file chosen imports; a lone numbered file is one volume
        Options.Settings.AddMember(TEXT("Sequence"), FJsonValue(false));
        const FAssetImportResult Puff = AssetImporter.ImportFile(Sources + TEXT("/puff_7.vdb"), TEXT("/Project/Puff"), Options);
        TEST_EXPECT(Puff.Error == EAssetImportError::None && Puff.WrittenAssets.Size() == 1 && Puff.WrittenAssets.Contains(FString(TEXT("/Project/Puff/puff_7.dxrasset"))));
        // puff_10 sorts before puff_7 by name, after it by number
        const FAssetImportResult Both = AssetImporter.ImportFile(Sources + TEXT("/puff_10.vdb"), TEXT("/Project/Both"));
        TEST_EXPECT(Both.Error == EAssetImportError::None && Both.WrittenAssets.Size() == 3 && Both.WrittenAssets.Contains(FString(TEXT("/Project/Both/puff.dxrvolumeseq"))));
        TEST_EXPECT(Both.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.StartsWith(TEXT("puff_10.vdb: 'frustum' is left out")); }));
        TEST_EXPECT(Json::LoadFromFile(Content + TEXT("/Both/puff.dxrvolumeseq"), Document) && VolumeSequenceAssets::FromJson(Document, Sequence, Error));
        TEST_EXPECT(Sequence.Frames.Size() == 2 && Sequence.Frames[0].Frame == 7 && Sequence.Frames[1].Frame == 10 && Sequence.FrameRate == 24.0);
        const FAssetImportResult Solo = AssetImporter.ImportFile(Sources + TEXT("/solo.0005.vdb"), TEXT("/Project/Solo"));
        TEST_EXPECT(Solo.Error == EAssetImportError::None && Solo.WrittenAssets.Size() == 1);

        FAssetImportOptions Stopped;
        Stopped.Settings = FJsonValue::MakeObject();
        Stopped.Settings.AddMember(TEXT("FrameRate"), FJsonValue(0.0));
        const FAssetImportResult Refused = AssetImporter.ImportFile(Sources + TEXT("/smoke.0003.vdb"), TEXT("/Project/Stopped"), Stopped);
        TEST_EXPECT(Refused.Error != EAssetImportError::None && Refused.Message.Contains(TEXT("isn't above 0")));
    }

    TEST_SECTION(TEXT("Volumes a USD scene places: each file its fields read imported once as a volume asset beside the model's, and a field with a file per time sample a sequence at the scene's times playing its grid"));
    {
        const FString Stage = Root + TEXT("/Stage");
        TArray<uint8> Bytes;
        TEST_EXPECT(ReadVolumeBytes(GetVolumeFixturePath(TEXT("fluid_zip_16.vdb")), Bytes) && File::CreateDirectoryTree(Stage) && WriteVolumeBytes(Stage + TEXT("/smoke_0001.vdb"), Bytes));
        TEST_EXPECT(ReadVolumeBytes(GetVolumeFixturePath(TEXT("fluid_blosc_32.vdb")), Bytes) && WriteVolumeBytes(Stage + TEXT("/smoke_0002.vdb"), Bytes));
        TEST_EXPECT(ReadVolumeBytes(GetVolumeFixturePath(TEXT("fluid_none_32.vdb")), Bytes) && WriteVolumeBytes(Stage + TEXT("/heat.vdb"), Bytes));
        const char* Text =
            "#usda 1.0\n(\n    metersPerUnit = 1\n    upAxis = \"Y\"\n)\n\n"
            "def Volume \"Smoke\"\n{\n    rel field:density = </Smoke/Density>\n    rel field:temperature = </Smoke/Heat>\n\n"
            "    def OpenVDBAsset \"Density\"\n    {\n        token fieldName = \"density\"\n        asset filePath.timeSamples = {\n            1: @./smoke_0001.vdb@,\n            2: @./smoke_0002.vdb@,\n        }\n    }\n\n"
            "    def OpenVDBAsset \"Heat\"\n    {\n        token fieldName = \"temperature\"\n        asset filePath = @./smoke_0001.vdb@\n    }\n}\n\n"
            "def Volume \"Puff\"\n{\n    rel field:density = </Puff/Density>\n\n"
            "    def OpenVDBAsset \"Density\"\n    {\n        token fieldName = \"density\"\n        asset filePath = @./heat.vdb@\n    }\n}\n";
        TArray<uint8> Usda;
        Usda.Append(reinterpret_cast<const uint8*>(Text), static_cast<int32>(std::strlen(Text)));
        TEST_EXPECT(WriteVolumeBytes(Stage + TEXT("/volumes.usda"), Usda));

        const FString Content = Root + TEXT("/StageGame/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);
        TSharedPtr<FVolumeAssetFactory>  VolumeFactory  = MakeSharedPtr<FVolumeAssetFactory>();
        ModelFactory->SetVolumeFactory(VolumeFactory);
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(ModelFactory);
        AssetImporter.RegisterFactory(VolumeFactory);

        // smoke_0001.vdb, read by two fields, imports once, and its number doesn't pull smoke_0002 into a sequence of its own
        const FAssetImportResult Result = AssetImporter.ImportFile(Stage + TEXT("/volumes.usda"), TEXT("/Project/Stage"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);
        if (Result.Error != EAssetImportError::None)
        {
            LOG_ERROR("The stage's import failed: %s", *Result.Message);
        }
        for (const CHAR_T* Asset : { TEXT("/Project/Stage/Volumes/smoke_0001.dxrasset"), TEXT("/Project/Stage/Volumes/smoke_0002.dxrasset"), TEXT("/Project/Stage/Volumes/heat.dxrasset"),
                                    TEXT("/Project/Stage/Volumes/Smoke_density.dxrvolumeseq") })
        {
            TEST_EXPECT(Result.WrittenAssets.Contains(FString(Asset)));
        }

        TEST_EXPECT(!Result.WrittenAssets.ContainsWithPredicate([](const FString& Path) { return Path.Contains(TEXT("Smoke_temperature")) || Path.Contains(TEXT("Puff_density")); }));
        TEST_EXPECT(Result.WrittenAssets.FindWithPredicate([](const FString& Path) { return Path.Contains(TEXT("smoke_0001_")) || Path.Contains(TEXT("/smoke/")); }) < 0);
        TEST_EXPECT(!Result.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("left out")); }));

        FJsonValue               Document;
        FVolumeSequenceAssetData Sequence;
        FString                  Error;
        TEST_EXPECT(Json::LoadFromFile(Content + TEXT("/Stage/Volumes/Smoke_density.dxrvolumeseq"), Document) && VolumeSequenceAssets::FromJson(Document, Sequence, Error));
        TEST_EXPECT(Sequence.Frames.Size() == 2 && Sequence.FrameRate == 0.0 && Sequence.Grid == TEXT("density"));
        TEST_EXPECT(Sequence.Frames.Size() == 2 && std::fabs(Sequence.Frames[0].Time - 1.0 / 24.0) < 1.0e-12 && std::fabs(Sequence.Frames[1].Time - 2.0 / 24.0) < 1.0e-12);
        TEST_EXPECT(Sequence.Frames.Size() == 2 && Sequence.Frames[0].Volume.GetPath() == TEXT("/Project/Stage/Volumes/smoke_0001.dxrasset") && Sequence.Frames[1].Volume.GetPath() == TEXT("/Project/Stage/Volumes/smoke_0002.dxrasset"));

        FVolumeReader Reader;
        TEST_EXPECT(Reader.OpenAsset(Content + TEXT("/Stage/Volumes/heat.dxrasset"), Error) && Reader.GetGrids().Size() == 5);
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
