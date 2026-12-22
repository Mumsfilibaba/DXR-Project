#include "PointCloudAssetTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/AssetMetadata.h>
#include <AssetCore/PointCloudAsset.h>
#include <AssetCore/VolumeAsset.h>
#include <AssetCore/VolumeAssetFactory.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/TestMacros.h"

#include <cmath>
#include <cstring>

// Point cloud assets: payloads written here and read back, damaged copies refused, and OpenVDB point grids imported through the volume
// factory (write_points_fixture.py), every point's position and attributes against what the fixture encoded

static FString GetPointFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/OpenVDB/") + Name;
}

static bool ReadPointBytes(const FString& Filename, TArray<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
    return FileHandle && File::ReadFile(FileHandle.Get(), OutBytes);
}

static bool WritePointBytes(const FString& Filename, const TArray<uint8>& Bytes)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
    return FileHandle && FileHandle->Write(Bytes.Data(), static_cast<uint32>(Bytes.Size())) == Bytes.Size();
}

static bool WritePointAsset(const FString& Payload, const FString& Asset, EAssetType Type, FString& OutError)
{
    FGuid Guid;
    Guid.A = 3;
    FAssetFileWriter Writer(Guid, Type);
    Writer.SetChunkFile(AssetChunk::Data, Payload);
    return Writer.SaveToFile(Asset, OutError);
}

template<typename ValueType>
static TArray<uint8> MakePointBytes(std::initializer_list<ValueType> Values)
{
    TArray<uint8> Bytes;
    for (ValueType Value : Values)
    {
        const int32 Start = Bytes.Size();
        Bytes.Resize(Start + static_cast<int32>(sizeof(ValueType)));
        Memory::Memcpy(Bytes.Data() + Start, &Value, sizeof(ValueType));
    }

    return Bytes;
}

// A value's components as doubles
static TArray<double> GetCloudComponents(const FPointAttributeDesc& Desc, const TArray<uint8>& Values, int64 Point)
{
    TArray<double> Result;
    const int32    Size  = PointCloudAssets::GetTypeSize(Desc.Type);
    const int32    Count = Desc.Components * Desc.Stride;
    for (int32 Index = 0; Index < Count; ++Index)
    {
        const uint8* Component = Values.Data() + (Point * Count + Index) * Size;
        double       Number    = 0.0;
        switch (Desc.Type)
        {
            case EPointAttributeType::Bool:   Number = Component[0]; break;
            case EPointAttributeType::Int8:   Number = static_cast<int8>(Component[0]); break;
            case EPointAttributeType::Int16:  { int16 V; Memory::Memcpy(&V, Component, 2); Number = V; break; }
            case EPointAttributeType::Int32:  { int32 V; Memory::Memcpy(&V, Component, 4); Number = V; break; }
            case EPointAttributeType::String: { uint32 V; Memory::Memcpy(&V, Component, 4); Number = V; break; }
            case EPointAttributeType::Int64:  { int64 V; Memory::Memcpy(&V, Component, 8); Number = static_cast<double>(V); break; }
            case EPointAttributeType::Float:  { float V; Memory::Memcpy(&V, Component, 4); Number = V; break; }
            case EPointAttributeType::Double: { double V; Memory::Memcpy(&V, Component, 8); Number = V; break; }
            default: break;
        }

        Result.Add(Number);
    }

    return Result;
}

static bool CloseTo(double Value, double Expected)
{
    return std::fabs(Value - Expected) <= 1.0e-6 * (std::fabs(Expected) > 1.0 ? std::fabs(Expected) : 1.0);
}

// A cloud of an imported asset against the fixture's points of the grid it came from, in order: P in world space, each attribute the fixture
// encoded (one a point's leaf doesn't have reading 0), strings, and groups, listed or flagged
static bool MatchesCloud(FPointCloudReader& Reader, int32 Cloud, FString& OutDifference)
{
    FJsonValue Expected;
    FString    Error;
    if (!Json::LoadFromFile(GetPointFixturePath(TEXT("points.json")), Expected))
    {
        OutDifference = TEXT("points.json can't be read");
        return false;
    }

    const FPointCloudDesc& Desc   = Reader.GetClouds()[Cloud];
    const FJsonValue&      Points = *Expected.Find(TEXT("points"));
    TArray<int32>          Wanted;
    for (int32 Point = 0; Point < Points.Num(); ++Point)
    {
        if (Points[Point].Find(TEXT("grid"))->GetStringOr(TEXT("")) == Desc.Name)
        {
            Wanted.Add(Point);
        }
    }

    if (Wanted.Size() != Desc.NumPoints || Desc.Attributes.IsEmpty() || Desc.Attributes[0].Name != TEXT("P"))
    {
        OutDifference = FString::Printf(TEXT("cloud '%s' has %lld points where %d were encoded, or doesn't start with P"), *Desc.Name, Desc.NumPoints, Wanted.Size());
        return false;
    }

    for (int32 Attribute = 0; Attribute < Desc.Attributes.Size(); ++Attribute)
    {
        const FPointAttributeDesc& Attr = Desc.Attributes[Attribute];
        TArray<uint8>              Values;
        if (!Reader.ReadAttribute(Cloud, Attribute, Values, Error))
        {
            OutDifference = FString::Printf(TEXT("cloud '%s''s attribute '%s' can't be read: %s"), *Desc.Name, *Attr.Name, *Error);
            return false;
        }

        for (int32 Point = 0; Point < Wanted.Size(); ++Point)
        {
            const FJsonValue&    Want  = Points[Wanted[Point]];
            const TArray<double> Value = GetCloudComponents(Attr, Values, Point);
            bool                 bSame = true;
            if (Attr.bGroup)
            {
                bool bMember = false;
                if (const FJsonValue* Listed = Want.Find(TEXT("groups")))
                {
                    for (int32 Item = 0; Item < Listed->Num(); ++Item)
                    {
                        bMember = bMember || (*Listed)[Item].GetStringOr(TEXT("")) == Attr.Name;
                    }
                }
                else
                {
                    bMember = Want.Find(*Attr.Name) && Want.Find(*Attr.Name)->GetBoolOr(false);
                }

                bSame = (Value[0] != 0.0) == bMember;
            }
            else if (Attr.Type == EPointAttributeType::String)
            {
                const int32 Index = static_cast<int32>(Value[0]);
                bSame = Index >= 0 && Index < Attr.Strings.Size() && Attr.Strings[Index] == Want.Find(*Attr.Name)->GetStringOr(TEXT("?"));
            }
            else
            {
                const FJsonValue* Field = Want.Find(Attr.Name == TEXT("P") ? TEXT("world") : *Attr.Name);
                for (int32 Component = 0; Component < Value.Size(); ++Component)
                {
                    const double Number = !Field ? 0.0 : Field->IsArray() ? (*Field)[Component].GetDoubleOr(1.0e300) : Field->GetDoubleOr(1.0e300);
                    bSame = bSame && (Field || Value.Size() <= 3) && CloseTo(Value[Component], Number);
                }
            }

            if (!bSame)
            {
                OutDifference = FString::Printf(TEXT("cloud '%s''s attribute '%s' of point %d isn't what was encoded"), *Desc.Name, *Attr.Name, Point);
                return false;
            }
        }
    }

    return true;
}

bool PointCloudAsset_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("PointCloudAssetTests.Scratch"));
    File::DeleteDirectoryTree(Root);
    File::CreateDirectoryTree(Root);

    TEST_SECTION(TEXT("Clouds written and read back: their descriptions, attributes on 32 bytes checked against their CRCs, strings and groups, a cloud of no points, values of the wrong size refused, and damaged payloads refused"));
    {
        FPointCloudDesc Spray;
        Spray.Name      = TEXT("spray");
        Spray.NumPoints = 3;
        Spray.BoundsMin[0] = -1.0f;
        Spray.BoundsMax[2] = 4.5f;
        FPointAttributeDesc P;
        P.Name       = TEXT("P");
        P.Components = 3;
        P.SourceType = TEXT("vec3s fxpt16");
        FPointAttributeDesc Name;
        Name.Name    = TEXT("name");
        Name.Type    = EPointAttributeType::String;
        Name.Strings = { FString(), FString(TEXT("smoke")), FString(TEXT("fire")) };
        FPointAttributeDesc Weights;
        Weights.Name   = TEXT("weights");
        Weights.Type   = EPointAttributeType::Double;
        Weights.Stride = 2;
        FPointAttributeDesc Inside;
        Inside.Name   = TEXT("inside");
        Inside.Type   = EPointAttributeType::Bool;
        Inside.bGroup = true;
        FPointCloudDesc Empty;
        Empty.Name = TEXT("empty");

        const TArray<uint8> Positions = MakePointBytes<float>({ 1.0f, 2.0f, 3.0f, -1.0f, 0.5f, 4.5f, 0.0f, 0.0f, 0.0f });
        const TArray<uint8> Names     = MakePointBytes<uint32>({ 1, 0, 2 });
        const TArray<uint8> Doubles   = MakePointBytes<double>({ 0.5, 1.5, 2.5, 3.5, 4.5, 5.5 });
        const TArray<uint8> Groups    = { 1, 0, 1 };
        FPointCloudWriter   Writer;
        FString             Error;
        const FString       Payload = Root + TEXT("/clouds.dxpc");
        const FString       Asset   = Root + TEXT("/clouds.dxrasset");
        TEST_EXPECT(Writer.Begin(Payload, Error) && Writer.AddCloud(Spray, Error) && Writer.AddAttribute(P, Positions.Data(), Positions.Size(), Error));
        TEST_EXPECT(!Writer.AddAttribute(Weights, Doubles.Data(), Doubles.Size() - 8, Error) && Error.Contains(TEXT("weights")));
        TEST_EXPECT(Writer.AddAttribute(Name, Names.Data(), Names.Size(), Error) && Writer.AddAttribute(Weights, Doubles.Data(), Doubles.Size(), Error));
        TEST_EXPECT(Writer.AddAttribute(Inside, Groups.Data(), Groups.Size(), Error) && Writer.AddCloud(Empty, Error) && Writer.AddAttribute(P, nullptr, 0, Error));
        TEST_EXPECT(Writer.End(Error) && WritePointAsset(Payload, Asset, EAssetType::PointCloud, Error));

        const FJsonValue  Details = Writer.GetDetails();
        const FJsonValue* Clouds  = Details.Find(TEXT("Clouds"));
        TEST_EXPECT(Clouds && Clouds->Num() == 2 && (*Clouds)[0].Find(TEXT("Points"))->GetInt64Or(0) == 3 && (*Clouds)[0].Find(TEXT("Attributes"))->Num() == 4);
        TEST_EXPECT((*Clouds)[0].Find(TEXT("Attributes"))->operator[](1).Find(TEXT("Strings"))->GetInt64Or(0) == 3 && (*Clouds)[0].Find(TEXT("Attributes"))->operator[](3).Find(TEXT("Group"))->GetBoolOr(false));

        FPointCloudReader Reader;
        TArray<uint8>     Read;
        TEST_EXPECT(Reader.OpenAsset(Asset, Error) && Reader.GetClouds().Size() == 2);
        if (Reader.GetClouds().Size() == 2)
        {
            const FPointCloudDesc& First = Reader.GetClouds()[0];
            TEST_EXPECT(First.Name == TEXT("spray") && First.NumPoints == 3 && First.BoundsMin[0] == -1.0f && First.BoundsMax[2] == 4.5f && First.Attributes.Size() == 4);
            TEST_EXPECT(First.Attributes[0].Components == 3 && First.Attributes[0].SourceType == TEXT("vec3s fxpt16") && First.Attributes[1].Strings.Size() == 3 && First.Attributes[1].Strings[2] == TEXT("fire"));
            TEST_EXPECT(First.Attributes[2].Type == EPointAttributeType::Double && First.Attributes[2].Stride == 2 && First.Attributes[3].bGroup && !First.Attributes[2].bGroup);
            TEST_EXPECT(Reader.ReadAttribute(0, 0, Read, Error) && Read == Positions && Reader.ReadAttribute(0, 1, Read, Error) && Read == Names);
            TEST_EXPECT(Reader.ReadAttribute(0, 2, Read, Error) && Read == Doubles && Reader.ReadAttribute(0, 3, Read, Error) && Read == Groups);
            TEST_EXPECT(Reader.GetClouds()[1].NumPoints == 0 && Reader.ReadAttribute(1, 0, Read, Error) && Read.IsEmpty() && !Reader.ReadAttribute(1, 1, Read, Error));
        }

        // The positions after the 32-byte header, the names after their 36 bytes on the next multiple of 32
        TArray<uint8> Bytes;
        TEST_EXPECT(ReadPointBytes(Payload, Bytes) && Bytes.Size() > 128 && Bytes[32 + 3] == 0x3F && Bytes[96] == 1 && Bytes[100] == 0 && Bytes[104] == 2);

        // A changed value fails its CRC as it's read; a changed table byte fails the table's as the asset opens; another magic or type is refused
        TArray<uint8> Damaged = Bytes;
        Damaged[96] ^= 0xFF;
        FPointCloudReader DamagedReader;
        TEST_EXPECT(WritePointBytes(Root + TEXT("/value.dxpc"), Damaged) && WritePointAsset(Root + TEXT("/value.dxpc"), Root + TEXT("/value.dxrasset"), EAssetType::PointCloud, Error));
        TEST_EXPECT(DamagedReader.OpenAsset(Root + TEXT("/value.dxrasset"), Error) && !DamagedReader.ReadAttribute(0, 1, Read, Error) && Error.Contains(TEXT("CRC")));

        Damaged = Bytes;
        Damaged[Damaged.Size() - 3] ^= 0xFF;
        FPointCloudReader TableReader;
        TEST_EXPECT(WritePointBytes(Root + TEXT("/table.dxpc"), Damaged) && WritePointAsset(Root + TEXT("/table.dxpc"), Root + TEXT("/table.dxrasset"), EAssetType::PointCloud, Error));
        TEST_EXPECT(!TableReader.OpenAsset(Root + TEXT("/table.dxrasset"), Error) && Error.Contains(TEXT("CRC")));

        Damaged = Bytes;
        Damaged[0] = 'X';
        FPointCloudReader MagicReader;
        TEST_EXPECT(WritePointBytes(Root + TEXT("/magic.dxpc"), Damaged) && WritePointAsset(Root + TEXT("/magic.dxpc"), Root + TEXT("/magic.dxrasset"), EAssetType::PointCloud, Error));
        TEST_EXPECT(!MagicReader.OpenAsset(Root + TEXT("/magic.dxrasset"), Error) && Error.Contains(TEXT("DXPC")));

        // A point count no buffer holds: the bytes its values take don't wrap round to the few there are, written or read
        FPointAttributeDesc Wide = P;
        Wide.Components = 16;
        Wide.Type       = EPointAttributeType::Double;
        TEST_EXPECT(PointCloudAssets::GetValuesSize(P, 3) == 36 && PointCloudAssets::GetValuesSize(Wide, 1ll << 57) == ~0ull && PointCloudAssets::GetValuesSize(Wide, (1ll << 57) - 1) == ~0ull - 127);
        FPointCloudDesc Endless;
        Endless.Name      = TEXT("endless");
        Endless.NumPoints = 1ll << 62;
        FPointCloudWriter EndlessWriter;
        TEST_EXPECT(EndlessWriter.Begin(Root + TEXT("/endless.dxpc"), Error) && EndlessWriter.AddCloud(Endless, Error) && !EndlessWriter.AddAttribute(P, nullptr, 0, Error));

        FPointCloudWriter NoneWriter;
        FPointCloudReader NoneReader;
        TEST_EXPECT(NoneWriter.Begin(Root + TEXT("/none.dxpc"), Error) && NoneWriter.AddCloud(Empty, Error) && NoneWriter.AddAttribute(P, nullptr, 0, Error) && NoneWriter.End(Error));
        TEST_EXPECT(ReadPointBytes(Root + TEXT("/none.dxpc"), Damaged) && WritePointAsset(Root + TEXT("/none.dxpc"), Root + TEXT("/none.dxrasset"), EAssetType::PointCloud, Error) && NoneReader.OpenAsset(Root + TEXT("/none.dxrasset"), Error));

        // The table right after the header, the point count first in it, under the CRC of the header without one and the table
        TEST_EXPECT(Damaged.Size() > 72 && Damaged[16] == 32);
        Damaged[32 + 7] = 0x40;
        Memory::Memzero(Damaged.Data() + 12, 4);
        const uint32 CRC = CRC32::Generate(Damaged.Data(), static_cast<uint64>(Damaged.Size()));
        Memory::Memcpy(Damaged.Data() + 12, &CRC, sizeof(CRC));
        TEST_EXPECT(WritePointBytes(Root + TEXT("/none.dxpc"), Damaged) && WritePointAsset(Root + TEXT("/none.dxpc"), Root + TEXT("/points.dxrasset"), EAssetType::PointCloud, Error));
        TEST_EXPECT(!NoneReader.OpenAsset(Root + TEXT("/points.dxrasset"), Error) && Error.Contains(TEXT("of a type or size its points don't take")));

        FPointCloudReader TypeReader;
        TEST_EXPECT(WritePointAsset(Payload, Root + TEXT("/volume.dxrasset"), EAssetType::Volume, Error) && !TypeReader.OpenAsset(Root + TEXT("/volume.dxrasset"), Error) && Error.Contains(TEXT("isn't a point cloud asset")));
    }

    TEST_SECTION(TEXT("OpenVDB point grids through the volume factory: a file of point grids alone a point cloud asset of a cloud per grid, every point's world position and attributes as the fixture encoded them, strings gathered, groups as bools, and an attribute a leaf lacks read as 0"));
    {
        const FString Content = Root + TEXT("/Game/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(MakeSharedPtr<FVolumeAssetFactory>());

        const FAssetImportResult Result = AssetImporter.ImportFile(GetPointFixturePath(TEXT("points.vdb")), TEXT("/Project/Points"));
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.WrittenAssets.Size() == 1 && Result.WrittenAssets.Contains(FString(TEXT("/Project/Points/points.dxrasset"))));

        // The mixed grid's temperature, which some leaves lack and has no default, is said to be 0 there
        TEST_EXPECT(Result.Warnings.Size() == 1 && Result.Warnings[0] == TEXT("'mixed''s attribute 'temperature' is missing from some leaves, and has no default, so their points take 0"));

        FPointCloudReader Reader;
        FString           Error;
        TEST_EXPECT(Reader.OpenAsset(Content + TEXT("/Points/points.dxrasset"), Error) && Reader.GetClouds().Size() == 3);
        for (int32 Cloud = 0; Cloud < Reader.GetClouds().Size(); ++Cloud)
        {
            FString Difference;
            TEST_EXPECT(MatchesCloud(Reader, Cloud, Difference));
            if (!Difference.IsEmpty())
            {
                LOG_ERROR("%s", *Difference);
            }
        }

        // Each cloud's attributes in the order the leaves first have them, the groups last: the points grid's seven and two groups, the paged
        // grid's eight and ten groups, strided ones among them, and the mixed grid's temperature, which only its second leaf has
        if (Reader.GetClouds().Size() == 3)
        {
            const FPointCloudDesc& Points = Reader.GetClouds()[0];
            const FPointCloudDesc& Mixed  = Reader.GetClouds()[1];
            const FPointCloudDesc& Paged  = Reader.GetClouds()[2];
            TEST_EXPECT(Points.Name == TEXT("points") && Points.NumPoints == 7 && Points.Attributes.Size() == 9 && Points.Attributes[6].Name == TEXT("weights") && Points.Attributes[6].Stride == 3);
            TEST_EXPECT(Points.Attributes.Size() == 9 && Points.Attributes[5].Type == EPointAttributeType::String && Points.Attributes[5].Strings.Size() == 3 && Points.Attributes[7].bGroup && Points.Attributes[8].Name == TEXT("odd"));
            TEST_EXPECT(Mixed.NumPoints == 5 && Mixed.Attributes.Size() == 3 && Mixed.Attributes[2].Name == TEXT("temperature") && Mixed.Attributes[2].Type == EPointAttributeType::Double);
            TEST_EXPECT(Paged.NumPoints == 72 && Paged.Attributes.Size() == 18 && Paged.Attributes[4].Type == EPointAttributeType::Int64 && Paged.Attributes[1].SourceType == TEXT("vec3s ufxpt8"));
            TEST_EXPECT(Points.BoundsMin[0] < Points.BoundsMax[0] && Points.BoundsMin[0] >= 0.0f && Points.BoundsMax[0] <= 8.0f);
        }

        FAssetMetadata Metadata;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Points/points.dxrasset"), Metadata, Error) && Metadata.Details.Find(TEXT("Clouds"))->Num() == 3);
        TEST_EXPECT(Metadata.Details.Find(TEXT("FileVersion"))->GetInt64Or(0) == 225);
    }

    TEST_SECTION(TEXT("OpenVDB's own writing of the grids beside a float grid: a volume of the float grid and a point cloud named with _points whose every attribute is byte for byte the point cloud of the file built by the format"));
    {
        const FString Content = Root + TEXT("/Both/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(MakeSharedPtr<FVolumeAssetFactory>());

        const FAssetImportResult Built   = AssetImporter.ImportFile(GetPointFixturePath(TEXT("points.vdb")), TEXT("/Project/Built"));
        const FAssetImportResult Written = AssetImporter.ImportFile(GetPointFixturePath(TEXT("points_openvdb.vdb")), TEXT("/Project/Written"));
        TEST_EXPECT(Built.Error == EAssetImportError::None && Written.Error == EAssetImportError::None && Written.WrittenAssets.Size() == 2 && Written.Warnings == Built.Warnings);
        TEST_EXPECT(Written.WrittenAssets.Contains(FString(TEXT("/Project/Written/points_openvdb.dxrasset"))) && Written.WrittenAssets.Contains(FString(TEXT("/Project/Written/points_openvdb_points.dxrasset"))));

        FVolumeReader Volume;
        FString       Error;
        TEST_EXPECT(Volume.OpenAsset(Content + TEXT("/Written/points_openvdb.dxrasset"), Error) && Volume.GetGrids().Size() == 1 && Volume.GetGrids()[0].Name == TEXT("density") && Volume.GetGrids()[0].NumVoxels == 64);

        FPointCloudReader Expected;
        FPointCloudReader Reader;
        TEST_EXPECT(Expected.OpenAsset(Content + TEXT("/Built/points.dxrasset"), Error) && Reader.OpenAsset(Content + TEXT("/Written/points_openvdb_points.dxrasset"), Error) && Reader.GetClouds().Size() == 3);
        for (int32 Cloud = 0; Cloud < Reader.GetClouds().Size(); ++Cloud)
        {
            const FPointCloudDesc& Desc  = Reader.GetClouds()[Cloud];
            const int32            Match = Expected.GetClouds().FindWithPredicate([&Desc](const FPointCloudDesc& Other) { return Other.Name == Desc.Name; });
            TEST_EXPECT(Match >= 0 && Expected.GetClouds()[Match].Attributes.Size() == Desc.Attributes.Size() && Expected.GetClouds()[Match].NumPoints == Desc.NumPoints);
            for (int32 Attribute = 0; Match >= 0 && Attribute < Desc.Attributes.Size() && Attribute < Expected.GetClouds()[Match].Attributes.Size(); ++Attribute)
            {
                TArray<uint8> Values;
                TArray<uint8> Want;
                TEST_EXPECT(Reader.ReadAttribute(Cloud, Attribute, Values, Error) && Expected.ReadAttribute(Match, Attribute, Want, Error) && Values == Want);
                TEST_EXPECT(Desc.Attributes[Attribute].Name == Expected.GetClouds()[Match].Attributes[Attribute].Name && Desc.Attributes[Attribute].Strings == Expected.GetClouds()[Match].Attributes[Attribute].Strings);
            }
        }
    }

    TEST_SECTION(TEXT("Point grids in sequences: a numbered sequence of point files a point cloud per frame and a sequence whose frames name them; one whose files have voxels in some frames a volume and a point cloud every frame; version 1 sequences still read, and a frame of neither refused"));
    {
        const FString Sources = Root + TEXT("/Sources");
        TArray<uint8> Bytes;
        TEST_EXPECT(ReadPointBytes(GetPointFixturePath(TEXT("points.vdb")), Bytes) && File::CreateDirectoryTree(Sources));
        TEST_EXPECT(WritePointBytes(Sources + TEXT("/spray.0001.vdb"), Bytes) && WritePointBytes(Sources + TEXT("/spray.0002.vdb"), Bytes) && WritePointBytes(Sources + TEXT("/both_2.vdb"), Bytes));
        TEST_EXPECT(ReadPointBytes(GetPointFixturePath(TEXT("points_openvdb.vdb")), Bytes) && WritePointBytes(Sources + TEXT("/both_1.vdb"), Bytes));

        const FString Content = Root + TEXT("/Sequences/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(MakeSharedPtr<FVolumeAssetFactory>());

        const FAssetImportResult Spray = AssetImporter.ImportFile(Sources + TEXT("/spray.0001.vdb"), TEXT("/Project/Spray"));
        TEST_EXPECT(Spray.Error == EAssetImportError::None && Spray.WrittenAssets.Size() == 3 && Spray.WrittenAssets.Contains(FString(TEXT("/Project/Spray/spray/spray.0002.dxrasset"))));

        FJsonValue               Document;
        FVolumeSequenceAssetData Sequence;
        FString                  Error;
        FPointCloudReader        Frame;
        TEST_EXPECT(Json::LoadFromFile(Content + TEXT("/Spray/spray.dxrvolumeseq"), Document) && VolumeSequenceAssets::FromJson(Document, Sequence, Error));
        TEST_EXPECT(Sequence.Frames.Size() == 2 && !Sequence.Frames[0].Volume.IsSet() && Sequence.Frames[1].Points.GetPath() == TEXT("/Project/Spray/spray/spray.0002.dxrasset"));
        TEST_EXPECT(Document.Find(TEXT("Dependencies"))->Num() == 2 && Frame.OpenAsset(Content + TEXT("/Spray/spray/spray.0001.dxrasset"), Error) && Frame.GetClouds().Size() == 3);

        // both_1 has the float grid; both_2, of points alone, gets an empty volume so every frame has both
        const FAssetImportResult Both = AssetImporter.ImportFile(Sources + TEXT("/both_2.vdb"), TEXT("/Project/Both"));
        TEST_EXPECT(Both.Error == EAssetImportError::None && Both.WrittenAssets.Size() == 5 && Both.WrittenAssets.Contains(FString(TEXT("/Project/Both/both/both_2_points.dxrasset"))));
        TEST_EXPECT(Json::LoadFromFile(Content + TEXT("/Both/both.dxrvolumeseq"), Document) && VolumeSequenceAssets::FromJson(Document, Sequence, Error) && Sequence.Frames.Size() == 2);
        TEST_EXPECT(Sequence.Frames.Size() == 2 && Sequence.Frames[0].Volume.IsSet() && Sequence.Frames[1].Points.GetPath() == TEXT("/Project/Both/both/both_2_points.dxrasset") && Document.Find(TEXT("Dependencies"))->Num() == 4);
        FVolumeReader Empty;
        TEST_EXPECT(Empty.OpenAsset(Content + TEXT("/Both/both/both_2.dxrasset"), Error) && Empty.GetGrids().IsEmpty());

        // Version 1, before point clouds, lists a volume per frame; a frame naming neither is refused
        FJsonValue Old;
        TEST_EXPECT(Json::Parse(TEXT("{ \"Version\": 1, \"Guid\": \"00000001000000000000000000000000\", \"Type\": \"VolumeSequence\", \"FrameRate\": 24, \"Frames\": [ { \"Frame\": 1, \"Time\": 0.5, \"Volume\": { \"Guid\": \"00000002000000000000000000000000\", \"Path\": \"/Project/a.dxrasset\" } } ] }"), Old));
        TEST_EXPECT(VolumeSequenceAssets::FromJson(Old, Sequence, Error) && Sequence.Frames.Size() == 1 && Sequence.Frames[0].Volume.IsSet() && !Sequence.Frames[0].Points.IsSet());
        FJsonValue Neither;
        TEST_EXPECT(Json::Parse(TEXT("{ \"Version\": 2, \"Guid\": \"00000001000000000000000000000000\", \"Type\": \"VolumeSequence\", \"FrameRate\": 24, \"Frames\": [ { \"Frame\": 1, \"Time\": 0.5 } ] }"), Neither));
        TEST_EXPECT(!VolumeSequenceAssets::FromJson(Neither, Sequence, Error) && Error.Contains(TEXT("neither a volume nor a point cloud")));
    }

    TEST_SECTION(TEXT("A point grid that can't be read left out with its reason, the file's other grids imported"));
    {
        TArray<uint8> Bytes;
        TEST_EXPECT(ReadPointBytes(GetPointFixturePath(TEXT("points.vdb")), Bytes));
        for (int32 Index = 0; Index + 6 <= Bytes.Size(); ++Index)
        {
            if (std::memcmp(Bytes.Data() + Index, "fxpt16", 6) == 0)
            {
                Bytes[Index + 4] = '9';
                break;
            }
        }

        const FString Content = Root + TEXT("/Damaged/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content) && WritePointBytes(Root + TEXT("/codec.vdb"), Bytes));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(MakeSharedPtr<FVolumeAssetFactory>());
        const FAssetImportResult Result = AssetImporter.ImportFile(Root + TEXT("/codec.vdb"), TEXT("/Project/Codec"));
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("'points' is left out")) && Warning.Contains(TEXT("fxpt96")); }));

        FPointCloudReader Reader;
        FString           Error;
        TEST_EXPECT(Reader.OpenAsset(Content + TEXT("/Codec/codec.dxrasset"), Error) && Reader.GetClouds().Size() == 2 && Reader.GetClouds()[0].Name == TEXT("mixed"));
    }

    TEST_SECTION(TEXT("Damaged point grids: a P of no constant stride leaves its grid out, attributes of none, 2^30 or 2^31 values a point left out by themselves, and groups taking their own leaf's points alone, from an array it has"));
    {
        const FString Content = Root + TEXT("/Odd/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(MakeSharedPtr<FVolumeAssetFactory>());
        const FAssetImportResult Result = AssetImporter.ImportFile(GetPointFixturePath(TEXT("points_damaged.vdb")), TEXT("/Project/Odd"));
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.Warnings.Size() == 6);
        for (const CHAR_T* Expected : { TEXT("'loose' is left out: its P isn't one position a point"), TEXT("'wide''s attribute 'weight' is left out: it has 2147483648 values per point"),
                                        TEXT("'wide''s attribute 'none' is left out: it has 0 values per point"), TEXT("'wide''s attribute 'broad' is left out: its 17179869184 bytes are more"),
                                        TEXT("'wide''s group 'far' is in an array some leaves don't have") })
        {
            TEST_EXPECT(Result.Warnings.ContainsWithPredicate([Expected](const FString& Warning) { return Warning.Contains(Expected); }));
        }

        FPointCloudReader Reader;
        FString           Error;
        TEST_EXPECT(Reader.OpenAsset(Content + TEXT("/Odd/points_damaged.dxrasset"), Error) && Reader.GetClouds().Size() == 1);
        if (Reader.GetClouds().Size() == 1)
        {
            const FPointCloudDesc& Wide = Reader.GetClouds()[0];
            TArray<uint8>          Positions;
            TArray<uint8>          Near;
            TArray<uint8>          Far;
            TEST_EXPECT(Wide.Name == TEXT("wide") && Wide.NumPoints == 4 && Wide.Attributes.Size() == 3 && Wide.Attributes[1].Name == TEXT("near") && Wide.Attributes[2].Name == TEXT("far"));
            TEST_EXPECT(Reader.ReadAttribute(0, 0, Positions, Error) && Positions == MakePointBytes<float>({ 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 8.0f, 0.0f, 0.0f, 8.0f, 0.0f, 0.0f }));
            TEST_EXPECT(Reader.ReadAttribute(0, 1, Near, Error) && Near == TArray<uint8>({ 1, 0, 0, 0 }) && Reader.ReadAttribute(0, 2, Far, Error) && Far == TArray<uint8>({ 0, 0, 0, 0 }));
        }
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
