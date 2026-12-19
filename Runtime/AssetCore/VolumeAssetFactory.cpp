#include "Core/Containers/Pair.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Filesystem/File.h"
#include "Core/Json/Json.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Tasks/ParallelFor.h"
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

// A volume file written as a volume asset's payload to DataFile: each grid read whole and written as a NanoVDB grid, one at a time, so only
// one grid's values are held. A grid that can't be read, or that NanoVDB can't hold, such as one with a frustum transform, is left out with
// the reason in OutWarnings. It touches nothing shared, so frames of a sequence import at once
static bool ImportVolume(const FString& SourcePath, const FString& DataFile, const FNanoVDBOptions& Options, FJsonValue& OutDetails, TArray<FString>& OutWarnings, FString& OutError)
{
    FOpenVDBFile Source;
    FString      Error;
    if (!Source.Open(SourcePath, Error))
    {
        OutError = FString::Printf(TEXT("'%s' can't be imported: %s"), *SourcePath, *Error);
        return false;
    }

    const TArray<FOpenVDBGridInfo>& Grids = Source.GetGrids();
    FVolumeWriter Writer;
    bool          bWritten = File::CreateDirectoryTree(File::GetDirectoryOf(DataFile)) && Writer.Begin(DataFile, Error);
    for (int32 Index = 0; bWritten && Index < Grids.Size(); ++Index)
    {
        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        TArray<uint8>     Buffer;
        if (!Source.ReadGrid(Index, Transform, Tree, Error))
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s' is left out: %s"), *GetDisplayName(Grids[Index].UniqueName), *Error));
            continue;
        }

        if (Transform.bFrustum)
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s' is left out: it has a frustum transform, which maps its voxels nonlinearly and which NanoVDB can't hold"),
                                            *GetDisplayName(Grids[Index].UniqueName)));
            continue;
        }

        FVolumeGridDesc Desc = MakeGridDesc(Grids[Index], Tree);
        Desc.SharedWith = Grids[Index].InstanceParent.IsEmpty() ? FString() : GetDisplayName(Grids[Index].InstanceParent);
        if (!Source.ReadValues(Index, Tree, Error) || !NanoVDB::WriteGrid(Grids[Index].Name, Desc.GridClass, Transform, Tree, Options, Buffer, Error))
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s' is left out: %s"), *GetDisplayName(Grids[Index].UniqueName), *Error));
            continue;
        }

        bWritten = Writer.AddGrid(Desc, Buffer.Data(), static_cast<uint64>(Buffer.Size()), Error);
    }

    if (!bWritten || !Writer.End(Error))
    {
        OutError = FString::Printf(TEXT("'%s''s volume can't be written: %s"), *SourcePath, *Error);
        return false;
    }

    OutDetails = Writer.GetDetails();
    OutDetails.AddMember(TEXT("FileVersion"), FJsonValue(static_cast<int64>(Source.GetFileVersion())));
    OutDetails.AddMember(TEXT("Library"), FJsonValue(FString::Printf(TEXT("%u.%u"), Source.GetLibraryMajorVersion(), Source.GetLibraryMinorVersion())));
    OutDetails.AddMember(TEXT("NanoVDB"), FJsonValue(FString::Printf(TEXT("%u.%u.%u"), NanoVDB::MajorVersion, NanoVDB::MinorVersion, NanoVDB::PatchVersion)));
    return true;
}

// A numbered file's sequence: its name up to the number, the separator before the number (a dot or an underscore), and every file of its
// folder with that name, a number after the same separator and the same extension, in the numbers' order. False for a file without a
// number, or the only one with its name
static bool FindSequence(const FString& SourcePath, FString& OutPrefix, TArray<FString>& OutFiles, TArray<int32>& OutFrames)
{
    OutFiles.Clear();
    OutFrames.Clear();
    const FString Directory = File::GetDirectoryOf(SourcePath);
    const FString Extension = File::ExtractExtension(SourcePath);
    const FString Stem      = File::ExtractFilenameWithoutExtension(SourcePath);
    const auto    Split     = [](const FString& Name, FString& OutName, int32& OutFrame)
    {
        int32 Start = Name.Length();
        while (Start > 0 && Name[Start - 1] >= TEXT('0') && Name[Start - 1] <= TEXT('9'))
        {
            --Start;
        }

        if (Start == Name.Length() || Start < 2 || (Name[Start - 1] != TEXT('.') && Name[Start - 1] != TEXT('_')) || Name.Length() - Start > 9)
        {
            return false;
        }

        OutName  = Name.SubString(0, Start);
        OutFrame = 0;
        for (int32 Index = Start; Index < Name.Length(); ++Index)
        {
            OutFrame = OutFrame * 10 + (Name[Index] - TEXT('0'));
        }

        return true;
    };

    int32 Frame = 0;
    if (!Split(Stem, OutPrefix, Frame))
    {
        return false;
    }

    TArray<FDirectoryEntry> Entries;
    if (!FPlatformFile::IterateDirectory(*Directory, Entries))
    {
        return false;
    }

    TArray<TPair<int32, FString>> Found;
    for (const FDirectoryEntry& Entry : Entries)
    {
        FString Name;
        if (!Entry.bIsDirectory && File::ExtractExtension(Entry.Name).Equals(Extension, EStringCaseType::NoCase) &&
            Split(File::ExtractFilenameWithoutExtension(Entry.Name), Name, Frame) && Name == OutPrefix)
        {
            Found.Add(TPair<int32, FString>(Frame, File::CombinePath(Directory, Entry.Name)));
        }
    }

    Found.SortWithPredicate([](const TPair<int32, FString>& Left, const TPair<int32, FString>& Right) { return Left.First < Right.First; });
    for (const TPair<int32, FString>& Entry : Found)
    {
        OutFrames.Add(Entry.First);
        OutFiles.Add(Entry.Second);
    }

    OutPrefix = OutPrefix.SubString(0, OutPrefix.Length() - 1);
    return OutFiles.Size() > 1;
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
    return { EAssetType::Volume, EAssetType::VolumeSequence };
}

void FVolumeAssetFactory::GetCompanionFiles(const FString& SourcePath, TArray<FString>& OutFiles) const
{
    FString        Prefix;
    TArray<FString> Files;
    TArray<int32>  Frames;
    if (FindSequence(SourcePath, Prefix, Files, Frames))
    {
        for (const FString& Frame : Files)
        {
            if (!File::NormalizePath(Frame).Equals(File::NormalizePath(SourcePath), EStringCaseType::NoCase))
            {
                OutFiles.Add(Frame);
            }
        }
    }
}

bool FVolumeAssetFactory::Import(FAssetImportContext& Context, TArray<FImportedAsset>& OutAssets, FJsonValue& OutSettings, FString& OutError)
{
    FNanoVDBOptions Options;
    FString         Error;
    if (!ReadSettings(Context.GetSettings(), Options, Error))
    {
        OutError = FString::Printf(TEXT("'%s' can't be imported: %s"), *Context.GetSourcePath(), *Error);
        return false;
    }

    // Settings for a numbered file: whether its sequence imports with it, and the rate its frames play at, which OpenVDB doesn't record
    const FJsonValue& Settings  = Context.GetSettings();
    const FJsonValue* Sequence  = Settings.IsObject() ? Settings.Find(TEXT("Sequence")) : nullptr;
    const FJsonValue* Rate      = Settings.IsObject() ? Settings.Find(TEXT("FrameRate")) : nullptr;
    const bool        bSequence = Sequence ? Sequence->GetBoolOr(true) : true;
    const double      FrameRate = Rate ? Rate->GetDoubleOr(24.0) : 24.0;
    if (!(FrameRate > 0.0))
    {
        OutError = FString::Printf(TEXT("'%s' can't be imported: the frame rate %g isn't above 0"), *Context.GetSourcePath(), FrameRate);
        return false;
    }

    OutSettings = FJsonValue::MakeObject();
    OutSettings.AddMember(TEXT("Precision"), FJsonValue(FString(PrecisionNames[static_cast<int32>(Options.Precision)])));
    OutSettings.AddMember(TEXT("Tolerance"), FJsonValue(static_cast<double>(Options.Tolerance)));
    OutSettings.AddMember(TEXT("Sequence"), FJsonValue(bSequence));
    OutSettings.AddMember(TEXT("FrameRate"), FJsonValue(FrameRate));

    FString         Prefix;
    TArray<FString> Files;
    TArray<int32>   Frames;
    if (!bSequence || !FindSequence(Context.GetSourcePath(), Prefix, Files, Frames))
    {
        FImportedAsset& Asset = OutAssets.Emplace();
        Asset.Name     = Context.GetImportName();
        Asset.Type     = EAssetType::Volume;
        Asset.Guid     = Context.GetGuid(Asset.Name, Asset.Type);
        Asset.DataFile = File::CombinePath(Context.GetDestinationDirectory(), Asset.Name + TEXT(".dxvl.tmp"));
        TArray<FString> Warnings;
        const bool      bImported = ImportVolume(Context.GetSourcePath(), Asset.DataFile, Options, Asset.Details, Warnings, OutError);
        for (const FString& Warning : Warnings)
        {
            Context.AddWarning(Warning);
        }

        return bImported;
    }

    // A sequence: each frame a volume asset in a folder named after it, imported at once, then the sequence listing them in order. The
    // names and GUIDs come first, as the context isn't shared between threads
    FVolumeSequenceAssetData SequenceData;
    SequenceData.FrameRate = FrameRate;
    const int32 First = OutAssets.Size();
    for (int32 Index = 0; Index < Files.Size(); ++Index)
    {
        FImportedAsset& Asset = OutAssets.Emplace();
        Asset.Name     = Prefix + TEXT("/") + File::ExtractFilenameWithoutExtension(Files[Index]);
        Asset.Type     = EAssetType::Volume;
        Asset.Guid     = Context.GetGuid(Asset.Name, Asset.Type);
        Asset.DataFile = File::CombinePath(Context.GetDestinationDirectory(), Asset.Name + TEXT(".dxvl.tmp"));
        FVolumeSequenceFrame& Frame = SequenceData.Frames.Emplace();
        Frame.Frame  = Frames[Index];
        Frame.Time   = Frames[Index] / FrameRate;
        Frame.Volume = FAssetRef(Asset.Guid, Context.GetAssetPath(Asset.Name, Asset.Type));
    }

    TArray<TArray<FString>> Warnings;
    TArray<FString>         Errors;
    Warnings.Resize(Files.Size());
    Errors.Resize(Files.Size());
    Tasks::ParallelFor(Files.Size(), [&](int32 Index)
    {
        FImportedAsset& Asset = OutAssets[First + Index];
        ImportVolume(Files[Index], Asset.DataFile, Options, Asset.Details, Warnings[Index], Errors[Index]);
    });

    for (int32 Index = 0; Index < Files.Size(); ++Index)
    {
        for (const FString& Warning : Warnings[Index])
        {
            Context.AddWarning(FString::Printf(TEXT("%s: %s"), *File::ExtractFilename(Files[Index]), *Warning));
        }

        if (!Errors[Index].IsEmpty())
        {
            OutError = Errors[Index];
            return false;
        }
    }

    FImportedAsset& Asset = OutAssets.Emplace();
    Asset.Name = Prefix;
    Asset.Type = EAssetType::VolumeSequence;
    Asset.Guid = Context.GetGuid(Asset.Name, Asset.Type);
    SequenceData.Guid = Asset.Guid;
    const FString                             Text = Json::ToString(VolumeSequenceAssets::ToJson(SequenceData));
    const TStringConversion<ANSICHAR, CHAR_T> Utf8 = StringCast<ANSICHAR>(Text);
    Asset.Data.Append(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length());
    for (const FVolumeSequenceFrame& Frame : SequenceData.Frames)
    {
        Asset.Dependencies.Add(Frame.Volume.GetGuid());
    }

    return true;
}
