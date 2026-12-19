#include "Core/Filesystem/File.h"
#include "AssetCore/VolumeAsset.h"
#include "AssetCore/VolumeAssetFactory.h"
#include "SourceFormats/OpenVDB.h"

// A grid's unique name as OpenVDB shows it, a second grid of a name as "name[1]"
static FString GetDisplayName(const FString& UniqueName)
{
    const int32 Separator = UniqueName.IsEmpty() ? -1 : UniqueName.FindChar(OpenVDB::UniqueNameSeparator);
    if (Separator < 0)
    {
        return UniqueName;
    }

    return UniqueName.SubString(0, Separator) + TEXT("[") + UniqueName.SubString(Separator + 1, UniqueName.Length() - Separator - 1) + TEXT("]");
}

// A grid as the volume asset records it: its class and value type, and the voxel count and bounds OpenVDB's stats metadata gives; a grid
// whose file has no stats has no count, and its bounds are inverted
static FVolumeGridDesc MakeGridDesc(const FOpenVDBGridInfo& Grid)
{
    FVolumeGridDesc Desc;
    TArray<int32>   Log2Dims;
    Desc.Name      = Grid.Name;
    Desc.GridClass = OpenVDB::GetString(OpenVDB::FindMetadata(Grid.Metadata, TEXT("class")), FString(TEXT("unknown")));
    Desc.bHalf     = Grid.bSaveFloatAsHalf;
    Desc.NumVoxels = OpenVDB::GetInteger(OpenVDB::FindMetadata(Grid.Metadata, TEXT("file_voxel_count")), -1);
    OpenVDB::ParseGridType(Grid.GridType, Desc.ValueType, Log2Dims);
    Desc.ValueType = Desc.ValueType.IsEmpty() ? Grid.GridType : Desc.ValueType;

    TArray<double> Min;
    TArray<double> Max;
    const FOpenVDBMetadata* MinValue = OpenVDB::FindMetadata(Grid.Metadata, TEXT("file_bbox_min"));
    const FOpenVDBMetadata* MaxValue = OpenVDB::FindMetadata(Grid.Metadata, TEXT("file_bbox_max"));
    if (MinValue && MaxValue && OpenVDB::GetNumbers(*MinValue, Min) && OpenVDB::GetNumbers(*MaxValue, Max) && Min.Size() == 3 && Max.Size() == 3)
    {
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Desc.BoundsMin[Axis] = static_cast<int32>(Min[Axis]);
            Desc.BoundsMax[Axis] = static_cast<int32>(Max[Axis]);
        }
    }

    return Desc;
}

const CHAR_T* FVolumeAssetFactory::GetName() const
{
    return TEXT("Volume");
}

TArray<FString> FVolumeAssetFactory::GetExtensions() const
{
    return { TEXT(".vdb") };
}

TArray<EAssetType> FVolumeAssetFactory::GetAssetTypes() const
{
    return { EAssetType::Volume };
}

bool FVolumeAssetFactory::Import(FAssetImportContext& Context, TArray<FImportedAsset>& OutAssets, FJsonValue& OutSettings, FString& OutError)
{
    FOpenVDBFile Source;
    FString      Error;
    if (!Source.Open(Context.GetSourcePath(), Error))
    {
        OutError = FString::Printf(TEXT("'%s' can't be imported: %s"), *Context.GetSourcePath(), *Error);
        return false;
    }

    // A grid that shares another's tree shares its voxels, so it takes its count and bounds
    const TArray<FOpenVDBGridInfo>& Grids = Source.GetGrids();
    TArray<FVolumeGridDesc>         Descs;
    for (const FOpenVDBGridInfo& Grid : Grids)
    {
        FVolumeGridDesc& Desc = Descs.Add(MakeGridDesc(Grid));
        for (int32 Parent = 0; Parent < Grids.Size() && !Grid.InstanceParent.IsEmpty(); ++Parent)
        {
            if (Grids[Parent].UniqueName == Grid.InstanceParent)
            {
                const FVolumeGridDesc Shared = MakeGridDesc(Grids[Parent]);
                Desc.SharedWith = GetDisplayName(Grids[Parent].UniqueName);
                Desc.NumVoxels  = Shared.NumVoxels;
                for (int32 Axis = 0; Axis < 3; ++Axis)
                {
                    Desc.BoundsMin[Axis] = Shared.BoundsMin[Axis];
                    Desc.BoundsMax[Axis] = Shared.BoundsMax[Axis];
                }
            }
        }
    }

    FImportedAsset& Asset = OutAssets.Emplace();
    Asset.Name     = Context.GetImportName();
    Asset.Type     = EAssetType::Volume;
    Asset.Guid     = Context.GetGuid(Asset.Name, Asset.Type);
    Asset.DataFile = File::CombinePath(Context.GetDestinationDirectory(), Asset.Name + TEXT(".dxvl.tmp"));
    File::CreateDirectoryTree(File::GetDirectoryOf(Asset.DataFile));

    FVolumeWriter Writer;
    bool          bWritten = Writer.Begin(Asset.DataFile, Error);
    for (int32 Index = 0; bWritten && Index < Descs.Size(); ++Index)
    {
        bWritten = Writer.AddGrid(Descs[Index], nullptr, 0, Error);
    }

    if (!bWritten || !Writer.End(Error))
    {
        OutError = FString::Printf(TEXT("'%s''s volume can't be written: %s"), *Context.GetSourcePath(), *Error);
        return false;
    }

    Asset.Details = Writer.GetDetails();
    Asset.Details.AddMember(TEXT("FileVersion"), FJsonValue(static_cast<int64>(Source.GetFileVersion())));
    Asset.Details.AddMember(TEXT("Library"), FJsonValue(FString::Printf(TEXT("%u.%u"), Source.GetLibraryMajorVersion(), Source.GetLibraryMinorVersion())));
    OutSettings = FJsonValue::MakeObject();
    return true;
}
