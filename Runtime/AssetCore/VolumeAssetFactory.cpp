#include "Core/Filesystem/File.h"
#include "AssetCore/NanoVDBWriter.h"
#include "AssetCore/VolumeAsset.h"
#include "AssetCore/VolumeAssetFactory.h"
#include "SourceFormats/OpenVDB.h"

static constexpr const CHAR_T* PrecisionNames[] = { TEXT("Float"), TEXT("Fp4"), TEXT("Fp8"), TEXT("Fp16"), TEXT("FpN") };

// The import's settings: how floats are stored, as floats or quantized, and FpN's tolerance, below 0 for NanoVDB's default by grid class
static bool ReadSettings(const FJsonValue& Settings, FNanoVDBOptions& OutOptions, FString& OutError)
{
    OutOptions = FNanoVDBOptions();
    const FJsonValue* Precision = Settings.IsObject() ? Settings.Find(TEXT("Precision")) : nullptr;
    const FJsonValue* Tolerance = Settings.IsObject() ? Settings.Find(TEXT("Tolerance")) : nullptr;
    if (Precision)
    {
        const FString Name  = Precision->GetStringOr(TEXT(""));
        int32         Found = -1;
        for (int32 Index = 0; Index < static_cast<int32>(sizeof(PrecisionNames) / sizeof(PrecisionNames[0])); ++Index)
        {
            Found = Name == PrecisionNames[Index] ? Index : Found;
        }

        if (Found < 0)
        {
            OutError = FString::Printf(TEXT("the precision '%s' isn't one of Float, Fp4, Fp8, Fp16 and FpN"), *Name);
            return false;
        }

        OutOptions.Precision = static_cast<ENanoVDBPrecision>(Found);
    }

    OutOptions.Tolerance = Tolerance ? static_cast<float>(Tolerance->GetDoubleOr(-1.0)) : -1.0f;
    return true;
}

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
    FOpenVDBFile    Source;
    FNanoVDBOptions Options;
    FString         Error;
    if (!ReadSettings(Context.GetSettings(), Options, Error))
    {
        OutError = FString::Printf(TEXT("'%s' can't be imported: %s"), *Context.GetSourcePath(), *Error);
        return false;
    }

    if (!Source.Open(Context.GetSourcePath(), Error))
    {
        OutError = FString::Printf(TEXT("'%s' can't be imported: %s"), *Context.GetSourcePath(), *Error);
        return false;
    }

    FImportedAsset& Asset = OutAssets.Emplace();
    Asset.Name     = Context.GetImportName();
    Asset.Type     = EAssetType::Volume;
    Asset.Guid     = Context.GetGuid(Asset.Name, Asset.Type);
    Asset.DataFile = File::CombinePath(Context.GetDestinationDirectory(), Asset.Name + TEXT(".dxvl.tmp"));
    File::CreateDirectoryTree(File::GetDirectoryOf(Asset.DataFile));

    // Each grid read whole and written as a NanoVDB grid, one at a time, so only one grid's values are held. A grid that can't be read, or
    // that NanoVDB can't hold, such as one with a frustum transform, is left out with the reason
    const TArray<FOpenVDBGridInfo>& Grids = Source.GetGrids();
    FVolumeWriter Writer;
    bool          bWritten = Writer.Begin(Asset.DataFile, Error);
    for (int32 Index = 0; bWritten && Index < Grids.Size(); ++Index)
    {
        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        TArray<uint8>     Buffer;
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

        FVolumeGridDesc Desc = MakeGridDesc(Grids[Index], Tree);
        Desc.SharedWith = Grids[Index].InstanceParent.IsEmpty() ? FString() : GetDisplayName(Grids[Index].InstanceParent);
        if (!Source.ReadValues(Index, Tree, Error) || !NanoVDB::WriteGrid(Grids[Index].Name, Desc.GridClass, Transform, Tree, Options, Buffer, Error))
        {
            Context.AddWarning(FString::Printf(TEXT("'%s' is left out: %s"), *GetDisplayName(Grids[Index].UniqueName), *Error));
            continue;
        }

        bWritten = Writer.AddGrid(Desc, Buffer.Data(), static_cast<uint64>(Buffer.Size()), Error);
    }

    if (!bWritten || !Writer.End(Error))
    {
        OutError = FString::Printf(TEXT("'%s''s volume can't be written: %s"), *Context.GetSourcePath(), *Error);
        return false;
    }

    Asset.Details = Writer.GetDetails();
    Asset.Details.AddMember(TEXT("FileVersion"), FJsonValue(static_cast<int64>(Source.GetFileVersion())));
    Asset.Details.AddMember(TEXT("Library"), FJsonValue(FString::Printf(TEXT("%u.%u"), Source.GetLibraryMajorVersion(), Source.GetLibraryMinorVersion())));
    Asset.Details.AddMember(TEXT("NanoVDB"), FJsonValue(FString::Printf(TEXT("%u.%u.%u"), NanoVDB::MajorVersion, NanoVDB::MinorVersion, NanoVDB::PatchVersion)));
    OutSettings = FJsonValue::MakeObject();
    OutSettings.AddMember(TEXT("Precision"), FJsonValue(FString(PrecisionNames[static_cast<int32>(Options.Precision)])));
    OutSettings.AddMember(TEXT("Tolerance"), FJsonValue(static_cast<double>(Options.Tolerance)));
    return true;
}
