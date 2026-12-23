#include "VolumeAssetTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/AssetMetadata.h>
#include <AssetCore/PointCloudAsset.h>
#include <AssetCore/VolumeAsset.h>
#include <AssetCore/VolumeAssetFactory.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAssetFactory.h>
#include <Core/Containers/StringConversion.h>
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
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/OpenVDB/") + Name;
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

        // Text of as many bytes as the table's may take is read back, and a grid with a longer one isn't added
        FVolumeGridDesc Wordy = Density;
        Wordy.Name.Clear();
        for (uint32 Index = 0; Index < FAssetFile::MaxTextSize; ++Index)
        {
            Wordy.Name.Append(TEXT('g'));
        }

        FVolumeWriter WordyWriter;
        FVolumeReader WordyReader;
        TEST_EXPECT(WordyWriter.Begin(Root + TEXT("/wordy.dxvl"), Error) && WordyWriter.AddGrid(Wordy, Small.Data(), Small.Size(), Error));
        for (FString FVolumeGridDesc::* const Member : { &FVolumeGridDesc::Name, &FVolumeGridDesc::GridClass, &FVolumeGridDesc::VectorType, &FVolumeGridDesc::ValueType, &FVolumeGridDesc::SharedWith })
        {
            FVolumeGridDesc TooLong = Density;
            TooLong.*Member = Wordy.Name + TEXT("g");
            TEST_EXPECT(!WordyWriter.AddGrid(TooLong, Small.Data(), Small.Size(), Error) && Error.Contains(TEXT("65536")));
        }

        TEST_EXPECT(WordyWriter.End(Error) && WriteVolumeAsset(Root + TEXT("/wordy.dxvl"), Root + TEXT("/wordy.dxrasset"), EAssetType::Volume, Error) && WordyReader.OpenAsset(Root + TEXT("/wordy.dxrasset"), Error));
        TEST_EXPECT(WordyReader.GetGrids().Size() == 1 && WordyReader.GetGrids()[0].Name == Wordy.Name);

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
            // Grids of one name are numbered, and told apart in the fixture by their value type, as Blender's gives them different ones
            const FString     Plain = Grid.Name.StartsWith(TEXT("dup[")) ? FString(TEXT("dup")) : Grid.Name;
            const FJsonValue* Read  = nullptr;
            for (int32 Index = 0; Grids && Index < Grids->Num(); ++Index)
            {
                const FJsonValue& Candidate = (*Grids)[Index];
                if (Candidate.Find(TEXT("name"))->GetStringOr(TEXT("")) == Plain && Candidate.Find(TEXT("value_type"))->GetStringOr(TEXT("")) == Grid.ValueType)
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

        // A frame that can't be opened fails the sequence, and neither the other frames' files nor a folder for them stays
        TEST_EXPECT(ReadVolumeBytes(GetVolumeFixturePath(TEXT("fluid_none_32.vdb")), Bytes) && Bytes.Size() > 100);
        Bytes.Resize(100);
        TEST_EXPECT(WriteVolumeBytes(Sources + TEXT("/smoke.0003.vdb"), Bytes));
        const FAssetImportResult Cut = AssetImporter.ImportFile(Sources + TEXT("/smoke.0002.vdb"), TEXT("/Project/Cut/Deeper"));
        TEST_EXPECT(Cut.Error != EAssetImportError::None && Cut.Message.Contains(TEXT("smoke.0003.vdb")) && Cut.WrittenAssets.IsEmpty() && !FPlatformFile::IsDirectory(*(Content + TEXT("/Cut"))));
    }

    TEST_SECTION(TEXT("The grids the Grids setting names, by name or as name[1], a grid shared only with one taken, a name no grid has said of, the setting kept, and one that isn't a list of names refused (3.26e)"));
    {
        const FString Content = Root + TEXT("/Picked/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(MakeSharedPtr<FVolumeAssetFactory>());
        const auto Pick = [&AssetImporter](const TArray<FString>& Names, const CHAR_T* Folder)
        {
            FAssetImportOptions Options;
            FJsonValue          Grids = FJsonValue::MakeArray();
            for (const FString& Name : Names)
            {
                Grids.Add(FJsonValue(Name));
            }

            Options.Settings = FJsonValue::MakeObject();
            Options.Settings.AddMember(TEXT("Grids"), ::Move(Grids));
            return AssetImporter.ImportFile(GetVolumeFixturePath(TEXT("grids.vdb")), Folder, Options);
        };

        // grids.vdb's two grids named dup: by its name both, as dup[1] only the second
        const FAssetImportResult Picked = Pick({ FString(TEXT("density_instance")), FString(TEXT("dup[1]")), FString(TEXT("velocity")), FString(TEXT("smoke")) }, TEXT("/Project/Picked"));
        FVolumeReader            Reader;
        FString                  Error;
        TEST_EXPECT(Picked.Error == EAssetImportError::None && Reader.OpenAsset(Content + TEXT("/Picked/grids.dxrasset"), Error) && Reader.GetGrids().Size() == 3);
        TEST_EXPECT(Reader.GetGrids().ContainsWithPredicate([](const FVolumeGridDesc& Grid) { return Grid.Name == TEXT("density_instance") && Grid.SharedWith.IsEmpty(); }));
        TEST_EXPECT(Reader.GetGrids().ContainsWithPredicate([](const FVolumeGridDesc& Grid) { return Grid.Name == TEXT("dup[1]"); }) && !Reader.GetGrids().ContainsWithPredicate([](const FVolumeGridDesc& Grid) { return Grid.Name == TEXT("density"); }));
        TEST_EXPECT(Picked.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("no grid named 'smoke'")) && Warning.Contains(TEXT("'dup[1]'")); }));

        FAssetMetadata Metadata;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Picked/grids.dxrasset"), Metadata, Error) && Metadata.ImportSettings.Find(TEXT("Grids")) && Metadata.ImportSettings.Find(TEXT("Grids"))->Num() == 4);

        // A grid shares its tree with one taken too; dup by its name takes both
        FVolumeReader Shared;
        TEST_EXPECT(Pick({ FString(TEXT("density")), FString(TEXT("density_instance")), FString(TEXT("dup")) }, TEXT("/Project/Shared")).Error == EAssetImportError::None);
        TEST_EXPECT(Shared.OpenAsset(Content + TEXT("/Shared/grids.dxrasset"), Error) && Shared.GetGrids().Size() == 4);
        TEST_EXPECT(Shared.GetGrids().ContainsWithPredicate([](const FVolumeGridDesc& Grid) { return Grid.Name == TEXT("density_instance") && Grid.SharedWith == TEXT("density"); }));

        // Each NanoVDB grid is named as the asset lists it, its name 40 bytes in, so one found by either name is the same
        for (int32 Index = 0; Index < Shared.GetGrids().Size(); ++Index)
        {
            TArray64<uint8> Buffer;
            TEST_EXPECT(Shared.ReadGrid(Index, Buffer, Error) && Buffer.Size() > 40 + 256 && Shared.GetGrids()[Index].Name == StringCast<CHAR_T>(reinterpret_cast<const ANSICHAR*>(Buffer.Data() + 40)).ToString());
        }

        TEST_EXPECT(Shared.GetGrids().ContainsWithPredicate([](const FVolumeGridDesc& Grid) { return Grid.Name == TEXT("dup[0]"); }) && Shared.GetGrids().ContainsWithPredicate([](const FVolumeGridDesc& Grid) { return Grid.Name == TEXT("dup[1]"); }));

        // points_openvdb holds three point grids and the voxel grid density: a kind none taken of makes no asset, and naming nothing
        // leaves an empty volume, as a file of no grids does
        const auto PickMixed = [&AssetImporter](const CHAR_T* Name, const CHAR_T* Folder)
        {
            FAssetImportOptions Options;
            Options.Settings = FJsonValue::MakeObject();
            Options.Settings.AddMember(TEXT("Grids"), FJsonValue::MakeArray());
            Options.Settings.Find(TEXT("Grids"))->Add(FJsonValue(Name));
            return AssetImporter.ImportFile(Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/OpenVDB/points_openvdb.vdb"), Folder, Options);
        };

        const FAssetImportResult Paged   = PickMixed(TEXT("paged"), TEXT("/Project/Paged"));
        const FAssetImportResult Density = PickMixed(TEXT("density"), TEXT("/Project/Density"));
        const FAssetImportResult Nothing = PickMixed(TEXT("smoke"), TEXT("/Project/Nothing"));
        FPointCloudReader        Clouds;
        FVolumeReader            Voxels;
        FVolumeReader            Empty;
        TEST_EXPECT(Paged.Error == EAssetImportError::None && Paged.WrittenAssets.Size() == 1 && Clouds.OpenAsset(Content + TEXT("/Paged/points_openvdb.dxrasset"), Error) && Clouds.GetClouds().Size() == 1);
        TEST_EXPECT(Density.Error == EAssetImportError::None && Density.WrittenAssets.Size() == 1 && Voxels.OpenAsset(Content + TEXT("/Density/points_openvdb.dxrasset"), Error) && Voxels.GetGrids().Size() == 1);
        TEST_EXPECT(Nothing.Error == EAssetImportError::None && Nothing.WrittenAssets.Size() == 1 && Empty.OpenAsset(Content + TEXT("/Nothing/points_openvdb.dxrasset"), Error) && Empty.GetGrids().IsEmpty());

        FAssetImportOptions NotNames;
        NotNames.Settings = FJsonValue::MakeObject();
        NotNames.Settings.AddMember(TEXT("Grids"), FJsonValue(TEXT("density")));
        const FAssetImportResult Refused = AssetImporter.ImportFile(GetVolumeFixturePath(TEXT("grids.vdb")), TEXT("/Project/Refused"), NotNames);
        TEST_EXPECT(Refused.Error != EAssetImportError::None && Refused.Message.Contains(TEXT("Grids isn't a list of grid names")));
    }

    TEST_SECTION(TEXT("What NanoVDB or a volume's table can't hold said of in the import: infinite and missing values under a quantized precision, the end of a long name, and a grid whose vector type is too long left out"));
    {
        const FString Content = Root + TEXT("/Odd/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(MakeSharedPtr<FVolumeAssetFactory>());
        FAssetImportOptions Options;
        Options.Settings = FJsonValue::MakeObject();
        Options.Settings.AddMember(TEXT("Precision"), FJsonValue(TEXT("Fp8")));
        const FAssetImportResult Quantized = AssetImporter.ImportFile(GetVolumeFixturePath(TEXT("odd.vdb")), TEXT("/Project/Quantized"), Options);
        const FAssetImportResult Whole     = AssetImporter.ImportFile(GetVolumeFixturePath(TEXT("odd.vdb")), TEXT("/Project/Whole"));
        const auto               IsCut     = [](const FString& Warning) { return Warning.Contains(TEXT("name is cut to its first 255 bytes")); };
        TEST_EXPECT(Quantized.Error == EAssetImportError::None && Quantized.Warnings.Size() == 2 && Quantized.Warnings.ContainsWithPredicate(IsCut));
        TEST_EXPECT(Quantized.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("'hot' has 3 infinite or missing values")); }));
        TEST_EXPECT(Whole.Error == EAssetImportError::None && Whole.Warnings.Size() == 1 && Whole.Warnings.ContainsWithPredicate(IsCut));

        const FAssetImportResult Long = AssetImporter.ImportFile(GetVolumeFixturePath(TEXT("long.vdb")), TEXT("/Project/Long"));
        FVolumeReader            Reader;
        FString                  Error;
        TEST_EXPECT(Long.Error == EAssetImportError::None && Long.Warnings.Size() == 1 && Long.Warnings[0].Contains(TEXT("'long' is left out: its name, class or vector type takes more than 65536 bytes")));
        TEST_EXPECT(Reader.OpenAsset(Content + TEXT("/Long/long.dxrasset"), Error) && Reader.GetGrids().Size() == 1 && Reader.GetGrids()[0].Name == TEXT("kept"));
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

        // A field of a file with points alone has no volume to play, and the file's point cloud is kept; one of a grid whose name others have
        // plays the one it numbers, the first if it numbers none
        const char* Named =
            "#usda 1.0\n(\n    metersPerUnit = 1\n    upAxis = \"Y\"\n)\n\n"
            "def Volume \"Odd\"\n{\n    rel field:points = </Odd/Points>\n    rel field:first = </Odd/First>\n    rel field:second = </Odd/Second>\n    rel field:tenth = </Odd/Tenth>\n\n"
            "    def OpenVDBAsset \"Tenth\"\n    {\n        token fieldName = \"dup\"\n        int fieldIndex = 9\n        asset filePath.timeSamples = {\n            1: @./early.vdb@,\n            2: @./late.vdb@,\n        }\n    }\n\n"
            "    def OpenVDBAsset \"Points\"\n    {\n        token fieldName = \"points\"\n        asset filePath = @./spray.vdb@\n    }\n\n"
            "    def OpenVDBAsset \"First\"\n    {\n        token fieldName = \"dup\"\n        asset filePath.timeSamples = {\n            1: @./early.vdb@,\n            2: @./late.vdb@,\n        }\n    }\n\n"
            "    def OpenVDBAsset \"Second\"\n    {\n        token fieldName = \"dup\"\n        int fieldIndex = 1\n        asset filePath.timeSamples = {\n            1: @./early.vdb@,\n            2: @./late.vdb@,\n        }\n    }\n}\n";
        Usda.Clear();
        Usda.Append(reinterpret_cast<const uint8*>(Named), static_cast<int32>(std::strlen(Named)));
        TEST_EXPECT(WriteVolumeBytes(Stage + TEXT("/odd.usda"), Usda) && ReadVolumeBytes(GetVolumeFixturePath(TEXT("points.vdb")), Bytes) && WriteVolumeBytes(Stage + TEXT("/spray.vdb"), Bytes));
        TEST_EXPECT(ReadVolumeBytes(GetVolumeFixturePath(TEXT("grids.vdb")), Bytes) && WriteVolumeBytes(Stage + TEXT("/early.vdb"), Bytes) && WriteVolumeBytes(Stage + TEXT("/late.vdb"), Bytes));
        const FAssetImportResult Odd = AssetImporter.ImportFile(Stage + TEXT("/odd.usda"), TEXT("/Project/Odd"));
        FPointCloudReader        Spray;
        FVolumeReader            Early;
        TEST_EXPECT(Odd.Error == EAssetImportError::None && Odd.WrittenAssets.Size() == 6 && Odd.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("it has no voxel grids")); }));
        TEST_EXPECT(Odd.WrittenAssets.Contains(FString(TEXT("/Project/Odd/Volumes/spray.dxrasset"))) && Spray.OpenAsset(Content + TEXT("/Odd/Volumes/spray.dxrasset"), Error) && Spray.GetClouds().Size() == 3);
        TEST_EXPECT(Early.OpenAsset(Content + TEXT("/Odd/Volumes/early.dxrasset"), Error));
        for (int32 Index = 0; Index < 2; ++Index)
        {
            const FString Want     = Index == 0 ? TEXT("dup[0]") : TEXT("dup[1]");
            int32         NumNamed = 0;
            for (const FVolumeGridDesc& Grid : Early.GetGrids())
            {
                NumNamed += Grid.Name == Want ? 1 : 0;
            }

            TEST_EXPECT(Json::LoadFromFile(Content + (Index == 0 ? TEXT("/Odd/Volumes/Odd_first.dxrvolumeseq") : TEXT("/Odd/Volumes/Odd_second.dxrvolumeseq")), Document) && VolumeSequenceAssets::FromJson(Document, Sequence, Error));
            TEST_EXPECT(Sequence.Grid == Want && NumNamed == 1);
        }

        // One of a grid the files haven't plays none, rather than another of its name
        TEST_EXPECT(Json::LoadFromFile(Content + TEXT("/Odd/Volumes/Odd_tenth.dxrvolumeseq"), Document) && VolumeSequenceAssets::FromJson(Document, Sequence, Error) && Sequence.Grid == TEXT("dup[9]"));

        // A file whose points can't be written, a folder being where they'd go, is left out with the volume it had written by then
        const char* Unwritten =
            "#usda 1.0\n(\n    metersPerUnit = 1\n    upAxis = \"Y\"\n)\n\n"
            "def Volume \"Both\"\n{\n    rel field:density = </Both/Density>\n\n"
            "    def OpenVDBAsset \"Density\"\n    {\n        token fieldName = \"density\"\n        asset filePath = @./both.vdb@\n    }\n}\n";
        Usda.Clear();
        Usda.Append(reinterpret_cast<const uint8*>(Unwritten), static_cast<int32>(std::strlen(Unwritten)));
        TEST_EXPECT(WriteVolumeBytes(Stage + TEXT("/both.usda"), Usda) && ReadVolumeBytes(GetVolumeFixturePath(TEXT("points_openvdb.vdb")), Bytes) && WriteVolumeBytes(Stage + TEXT("/both.vdb"), Bytes));
        TEST_EXPECT(File::CreateDirectoryTree(Content + TEXT("/Both/Volumes/both_points.dxpc.tmp")));
        const FAssetImportResult Both = AssetImporter.ImportFile(Stage + TEXT("/both.usda"), TEXT("/Project/Both"));
        TEST_EXPECT(Both.Error == EAssetImportError::NothingToImport && Both.WrittenAssets.IsEmpty() && Both.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("point clouds can't be written")); }));

        int32 Leftovers = 0;
        File::IterateDirectoryTree(Content, [&Leftovers](const FString& Path, bool bIsDirectory)
        {
            Leftovers += !bIsDirectory && Path.EndsWith(TEXT(".tmp")) ? 1 : 0;
            return true;
        });

        TEST_EXPECT(Leftovers == 0);

        // Only the volumes of the nodes asked for, and only their files are the import's
        FAssetImportOptions Options;
        FJsonValue          Nodes = FJsonValue::MakeArray();
        Nodes.Add(FJsonValue(TEXT("Puff")));
        Options.Settings = FJsonValue::MakeObject();
        Options.Settings.AddMember(TEXT("Nodes"), ::Move(Nodes));
        const FAssetImportResult Puff = AssetImporter.ImportFile(Stage + TEXT("/volumes.usda"), TEXT("/Project/Puff"), Options);
        TEST_EXPECT(Puff.Error == EAssetImportError::None && Puff.WrittenAssets.Size() == 1 && Puff.WrittenAssets[0].EndsWith(TEXT("/Volumes/heat.dxrasset")));

        // The files the volumes read are the import's as well: copied with it, and one changed is found changed
        FAssetMetadata     Metadata;
        FAssetSourceStatus Status;
        TArray<FString>    Companions;
        const FString      Smoke = TEXT("/Project/Stage/Volumes/smoke_0001.dxrasset");
        ModelFactory->GetCompanionFiles(Stage + TEXT("/volumes.usda"), Companions);
        TEST_EXPECT(Companions.Size() == 3 && Companions.ContainsWithPredicate([](const FString& File) { return File.EndsWith(TEXT("smoke_0002.vdb")); }));
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Stage/Volumes/smoke_0001.dxrasset"), Metadata, Error) && Metadata.CompanionFiles.Size() == 3);
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Puff/Volumes/heat.dxrasset"), Metadata, Error) && Metadata.CompanionFiles.Size() == 1 && Metadata.CompanionFiles[0].File.EndsWith(TEXT("heat.vdb")));
        TEST_EXPECT(AssetImporter.CheckSource(Smoke, Status, Error) && Status.State == EAssetSourceState::Unchanged);
        TEST_EXPECT(WriteVolumeBytes(Stage + TEXT("/smoke_0002.vdb"), { 1, 2, 3 }));
        TEST_EXPECT(AssetImporter.CheckSource(Smoke, Status, Error) && Status.State != EAssetSourceState::Unchanged);

        // A file that can't be read is tried once however many samples and fields name it, and its samples are left out of the sequence
        const char* Broken =
            "#usda 1.0\n(\n    metersPerUnit = 1\n    upAxis = \"Y\"\n)\n\n"
            "def Volume \"Smoke\"\n{\n    rel field:density = </Smoke/Density>\n    rel field:heat = </Smoke/Heat>\n\n"
            "    def OpenVDBAsset \"Density\"\n    {\n        token fieldName = \"density\"\n        asset filePath.timeSamples = {\n            1: @./smoke_0001.vdb@,\n"
            "            2: @./smoke_0002.vdb@,\n            3: @./smoke_0002.vdb@,\n            4: @./heat.vdb@,\n        }\n    }\n\n"
            "    def OpenVDBAsset \"Heat\"\n    {\n        token fieldName = \"temperature\"\n        asset filePath = @./smoke_0002.vdb@\n    }\n}\n";
        Usda.Clear();
        Usda.Append(reinterpret_cast<const uint8*>(Broken), static_cast<int32>(std::strlen(Broken)));
        TEST_EXPECT(WriteVolumeBytes(Stage + TEXT("/broken.usda"), Usda));
        const FAssetImportResult Partial = AssetImporter.ImportFile(Stage + TEXT("/broken.usda"), TEXT("/Project/Broken"));
        int32                    NumSaid = 0;
        for (const FString& Warning : Partial.Warnings)
        {
            NumSaid += Warning.Contains(TEXT("smoke_0002.vdb")) ? 1 : 0;
        }

        TEST_EXPECT(Partial.Error == EAssetImportError::None && NumSaid == 1 && Partial.WrittenAssets.Contains(FString(TEXT("/Project/Broken/Volumes/smoke_0001.dxrasset"))));
        TEST_EXPECT(!Partial.WrittenAssets.ContainsWithPredicate([](const FString& Path) { return Path.Contains(TEXT("smoke_0002")); }));
        TEST_EXPECT(Json::LoadFromFile(Content + TEXT("/Broken/Volumes/Smoke_density.dxrvolumeseq"), Document) && VolumeSequenceAssets::FromJson(Document, Sequence, Error) && Sequence.Frames.Size() == 2);
        TEST_EXPECT(Sequence.Frames.Size() == 2 && Sequence.Frames[0].Volume.GetPath().EndsWith(TEXT("/smoke_0001.dxrasset")) && Sequence.Frames[1].Volume.GetPath().EndsWith(TEXT("/heat.dxrasset")));
        TEST_EXPECT(Sequence.Frames.Size() == 2 && std::fabs(Sequence.Frames[1].Time - 4.0 / 24.0) < 1.0e-12);
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
