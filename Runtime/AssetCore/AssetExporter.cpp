#include "AssetCore/AssetExporter.h"
#include "AssetCore/AssetFile.h"
#include "Core/Filesystem/File.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Platform/PlatformFile.h"

#include <cmath>

// Names in a list for a message, such as "'.dds' and '.png'"
static FString MakeList(TArrayView<const FString> Names, const CHAR_T* LastSeparator)
{
    FString List;
    for (int32 Index = 0; Index < Names.Size(); ++Index)
    {
        List += FString::Printf(TEXT("%s'%s'"), Index == 0 ? TEXT("") : Index + 1 == Names.Size() ? LastSeparator : TEXT(", "), *Names[Index]);
    }

    return List;
}

static TArray<FString> ToStrings(TArrayView<const CHAR_T* const> Names)
{
    TArray<FString> Strings;
    for (const CHAR_T* Name : Names)
    {
        Strings.Emplace(Name);
    }

    return Strings;
}

FAssetExportContext::FAssetExportContext(const FAssetRegistry& InRegistry, const FAssetData& InAsset, const FString& InFilename, const FJsonValue& InSettings, bool bInReplaceExisting)
    : Registry(InRegistry)
    , Asset(InAsset)
    , Filename(InFilename)
    , Settings(InSettings)
    , bReplaceExisting(bInReplaceExisting)
    , StageError(EAssetExportError::None)
    , StagedFiles()
    , MadeDirectories()
    , Warnings()
{
}

FAssetExportContext::~FAssetExportContext()
{
    for (const FStagedFile& File : StagedFiles)
    {
        FPlatformFile::DeleteFile(*File.StagedFile);
    }

    // The deepest first; one that holds a file stays
    for (int32 Index = MadeDirectories.Size() - 1; Index >= 0; --Index)
    {
        TArray<FDirectoryEntry> Entries;
        if (FPlatformFile::IterateDirectory(*MadeDirectories[Index], Entries) && Entries.IsEmpty())
        {
            FPlatformFile::RemoveDirectory(*MadeDirectories[Index]);
        }
    }
}

bool FAssetExportContext::CheckSettings(TArrayView<const CHAR_T* const> Names, FString& OutError) const
{
    const TArray<FString> Known = ToStrings(Names);
    for (int32 Index = 0; Settings.IsObject() && Index < Settings.NumMembers(); ++Index)
    {
        if (!Known.Contains(Settings.GetMemberName(Index)))
        {
            OutError = Known.IsEmpty() ? FString::Printf(TEXT("there's no setting '%s', as it takes none"), *Settings.GetMemberName(Index))
                                       : FString::Printf(TEXT("there's no setting '%s', only %s"), *Settings.GetMemberName(Index), *MakeList(Known, TEXT(" and ")));
            return false;
        }
    }

    return true;
}

bool FAssetExportContext::ReadSetting(const CHAR_T* Name, int32 Minimum, int32 Maximum, int32& InOutValue, FString& OutError) const
{
    const FJsonValue* Value = Settings.IsObject() ? Settings.Find(Name) : nullptr;
    if (!Value)
    {
        return true;
    }

    double Number = 0.0;
    if (!Value->TryGetDouble(Number) || Number != std::floor(Number) || Number < Minimum || Number > Maximum)
    {
        OutError = FString::Printf(TEXT("%s isn't a whole number from %d to %d"), Name, Minimum, Maximum);
        return false;
    }

    InOutValue = static_cast<int32>(Number);
    return true;
}

bool FAssetExportContext::ReadSetting(const CHAR_T* Name, TArrayView<const CHAR_T* const> Names, int32& InOutIndex, FString& OutError) const
{
    const FJsonValue* Value = Settings.IsObject() ? Settings.Find(Name) : nullptr;
    if (!Value)
    {
        return true;
    }

    FString Text;
    for (int32 Index = 0; Value->TryGetString(Text) && Index < Names.Size(); ++Index)
    {
        if (Text.Equals(Names[Index], EStringCaseType::NoCase))
        {
            InOutIndex = Index;
            return true;
        }
    }

    OutError = FString::Printf(TEXT("%s isn't %s"), Name, *MakeList(ToStrings(Names), TEXT(" or ")));
    return false;
}

const FAssetData* FAssetExportContext::FindAsset(const FAssetRef& Ref) const
{
    return Ref.Resolve(Registry);
}

bool FAssetExportContext::GetAssetFile(const FAssetData& InAsset, FString& OutFilename, FString& OutError) const
{
    if (!Registry.GetMounts().ToDiskPath(InAsset.Path, OutFilename))
    {
        OutError = FString::Printf(TEXT("'%s' isn't under a mount"), *InAsset.Path);
        return false;
    }

    return true;
}

bool FAssetExportContext::ReadPayload(const FAssetData& InAsset, TArray64<uint8>& OutPayload, FString& OutError) const
{
    FString          AssetFile;
    FAssetFileReader Reader;
    return GetAssetFile(InAsset, AssetFile, OutError) && Reader.Open(AssetFile, OutError) && Reader.ReadChunk(AssetChunk::Data, OutPayload, OutError);
}

bool FAssetExportContext::StageFile(const FString& InFilename, FString& OutStagedFile, FString& OutError)
{
    if (FPlatformFile::IsDirectory(*InFilename) || (!bReplaceExisting && FPlatformFile::IsFile(*InFilename)))
    {
        StageError = EAssetExportError::FileExists;
        OutError   = FString::Printf(TEXT("'%s' exists already"), *InFilename);
        return false;
    }

    // Each directory that isn't there yet, the outermost first, so the ones made can be taken away again
    TArray<FString> Missing;
    for (FString Directory = File::GetDirectoryOf(InFilename); !Directory.IsEmpty() && !FPlatformFile::IsDirectory(*Directory); Directory = File::GetDirectoryOf(Directory))
    {
        Missing.Insert(0, Directory);
    }

    for (const FString& Directory : Missing)
    {
        // Making one where a file is can say it's there already
        if (!FPlatformFile::CreateDirectory(*Directory) || !FPlatformFile::IsDirectory(*Directory))
        {
            StageError = EAssetExportError::WriteFailed;
            OutError   = FString::Printf(TEXT("the directory '%s' can't be made"), *Directory);
            return false;
        }

        MadeDirectories.Add(Directory);
    }

    FStagedFile& Staged = StagedFiles.Emplace();
    Staged.Filename   = InFilename;
    Staged.StagedFile = InFilename + TEXT(".staged");
    OutStagedFile     = Staged.StagedFile;
    return true;
}

bool FAssetExportContext::PlaceFiles(TArray<FString>& OutFiles, FString& OutError)
{
    // A lone file is replaced in one move. Of several, what each replaces is copied beside it, to be put back when a later one can't be placed
    int32 NumPlaced = 0;
    for (; NumPlaced < StagedFiles.Size(); ++NumPlaced)
    {
        FStagedFile& Staged = StagedFiles[NumPlaced];
        if (StagedFiles.Size() > 1 && FPlatformFile::IsFile(*Staged.Filename))
        {
            Staged.ReplacedFile = Staged.Filename + TEXT(".replaced");
        }

        if ((!Staged.ReplacedFile.IsEmpty() && !FPlatformFile::CopyFile(*Staged.Filename, *Staged.ReplacedFile, true)) || !FPlatformFile::MoveFile(*Staged.StagedFile, *Staged.Filename))
        {
            OutError = FString::Printf(TEXT("'%s' can't be written"), *Staged.Filename);
            break;
        }
    }

    const bool bPlaced = NumPlaced == StagedFiles.Size();
    for (int32 Index = 0; Index < StagedFiles.Size(); ++Index)
    {
        const FStagedFile& Staged = StagedFiles[Index];
        if (bPlaced)
        {
            OutFiles.Add(Staged.Filename);
        }
        else if (Index < NumPlaced && Staged.ReplacedFile.IsEmpty())
        {
            FPlatformFile::DeleteFile(*Staged.Filename);
        }
        else if (Index < NumPlaced && !FPlatformFile::MoveFile(*Staged.ReplacedFile, *Staged.Filename))
        {
            OutError += FString::Printf(TEXT(", and what '%s' held is in '%s'"), *Staged.Filename, *Staged.ReplacedFile);
            continue;
        }

        if (!Staged.ReplacedFile.IsEmpty())
        {
            FPlatformFile::DeleteFile(*Staged.ReplacedFile);
        }
    }

    if (bPlaced)
    {
        StagedFiles.Clear();
    }

    return bPlaced;
}

void FAssetExportContext::AddWarning(const FString& Warning)
{
    Warnings.AddUnique(Warning);
}

FAssetExporter::FAssetExporter(const FAssetRegistry& InRegistry)
    : Registry(InRegistry)
    , Exporters()
{
}

FAssetExporter::~FAssetExporter() = default;

void FAssetExporter::RegisterExporter(const TSharedPtr<IAssetExporter>& Exporter)
{
    Exporters.Add(Exporter);
}

void FAssetExporter::UnregisterExporter(const TSharedPtr<IAssetExporter>& Exporter)
{
    Exporters.Remove(Exporter);
}

FAssetExportResult FAssetExporter::Export(const FString& AssetPath, const FString& Filename, const FAssetExportOptions& Options)
{
    TRACE_SCOPE(TEXT("Export"));
    FAssetExportResult Result;

    const FAssetData* Asset = Registry.FindByPath(AssetPath);
    if (!Asset)
    {
        Result.Error   = EAssetExportError::AssetMissing;
        Result.Message = FString::Printf(TEXT("There's no asset '%s'"), *AssetPath);
        return Result;
    }

    const FString   Extension = File::ExtractExtension(Filename);
    IAssetExporter* Exporter  = FindExporter(Asset->Type, Extension);
    if (!Exporter)
    {
        const TArray<FString> Extensions = GetExtensions(Asset->Type);
        Result.Error   = EAssetExportError::NoExporter;
        Result.Message = Extensions.IsEmpty() ? FString::Printf(TEXT("'%s' is of type %s, which can't be exported"), *AssetPath, AssetTypes::GetName(Asset->Type))
                                              : FString::Printf(TEXT("'%s' is of type %s, which can be exported to %s, not to '%s'"), *AssetPath, AssetTypes::GetName(Asset->Type),
                                                                *MakeList(Extensions, TEXT(" and ")), *Filename);
        return Result;
    }

    FAssetExportContext Context(Registry, *Asset, File::NormalizePath(File::MakeAbsolute(Filename)), Options.Settings, Options.bReplaceExisting);
    FString             Error;
    if (!Exporter->Export(Context, Error))
    {
        Result.Error   = Context.GetStageError() != EAssetExportError::None ? Context.GetStageError() : EAssetExportError::ExportFailed;
        Result.Message = FString::Printf(TEXT("'%s' can't be exported: %s"), *AssetPath, *Error);
    }
    else if (!Context.PlaceFiles(Result.WrittenFiles, Error))
    {
        Result.Error   = EAssetExportError::WriteFailed;
        Result.Message = FString::Printf(TEXT("'%s' can't be exported: %s"), *AssetPath, *Error);
    }

    Result.Warnings = Context.GetWarnings();
    return Result;
}

TArray<FString> FAssetExporter::GetExtensions(EAssetType Type) const
{
    TArray<FString> Extensions;
    for (const TSharedPtr<IAssetExporter>& Exporter : Exporters)
    {
        for (const FString& Extension : Exporter->GetExtensions(Type))
        {
            Extensions.AddUnique(Extension);
        }
    }

    return Extensions;
}

IAssetExporter* FAssetExporter::FindExporter(EAssetType Type, const FString& Extension) const
{
    for (int32 Index = Exporters.Size() - 1; Index >= 0; --Index)
    {
        for (const FString& Known : Exporters[Index]->GetExtensions(Type))
        {
            if (Known.Equals(Extension, EStringCaseType::NoCase))
            {
                return Exporters[Index].Get();
            }
        }
    }

    return nullptr;
}
