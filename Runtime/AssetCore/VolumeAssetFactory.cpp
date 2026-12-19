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

// A grid as the volume asset records it: its class, value type and vector type, and its active voxels and their bounds counted from its
// tree, a grid that shares another's tree counting that one
static FVolumeGridDesc MakeGridDesc(const FOpenVDBGridInfo& Grid, const FOpenVDBTree& Tree)
{
    FVolumeGridDesc Desc;
    Desc.Name      = Grid.Name;
    Desc.GridClass = OpenVDB::GetString(OpenVDB::FindMetadata(Grid.Metadata, TEXT("class")), FString(TEXT("unknown")));
    Desc.ValueType = Tree.ValueType;
    Desc.VectorType = OpenVDB::GetString(OpenVDB::FindMetadata(Grid.Metadata, TEXT("vector_type")), FString(TEXT("invariant")));
    Desc.bHalf     = Grid.bSaveFloatAsHalf;
    OpenVDB::CountActiveVoxels(Tree, Desc.NumVoxels, Desc.BoundsMin, Desc.BoundsMax);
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

    // A grid that can't be read, such as one with a frustum transform, is left out with the reason; the rest are read whole
    const TArray<FOpenVDBGridInfo>& Grids = Source.GetGrids();
    TArray<FVolumeGridDesc>         Descs;
    for (int32 Index = 0; Index < Grids.Size(); ++Index)
    {
        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        if (!Source.ReadGrid(Index, Transform, Tree, Error))
        {
            Context.AddWarning(FString::Printf(TEXT("'%s' is left out: %s"), *GetDisplayName(Grids[Index].UniqueName), *Error));
            continue;
        }

        if (Transform.bFrustum)
        {
            Context.AddWarning(FString::Printf(TEXT("'%s' is left out: it has a frustum transform, which maps its voxels nonlinearly and which NanoVDB can't hold"),
                                               *GetDisplayName(Grids[Index].UniqueName)));
            continue;
        }

        FVolumeGridDesc& Desc = Descs.Add(MakeGridDesc(Grids[Index], Tree));
        Desc.SharedWith = Grids[Index].InstanceParent.IsEmpty() ? FString() : GetDisplayName(Grids[Index].InstanceParent);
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
