#include "AssetCore/AssetImporter.h"
#include "AssetCore/AssetFile.h"
#include "AssetCore/AssetMetadata.h"
#include "Core/Containers/Set.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Filesystem/File.h"
#include "Core/Json/Json.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Tasks/ParallelFor.h"
#include "Core/Tasks/TaskGraph.h"
#include "Core/Tasks/Tasks.h"
#include "Core/Templates/Utility/NonCopyable.h"

static constexpr uint64 FnvOffsetBasis = 0xcbf29ce484222325ull;
static constexpr uint64 FnvPrime       = 0x100000001b3ull;
static constexpr uint32 HashBlockSize  = 1024 * 1024;

// How much of the payloads of assets written ahead may wait for the writer at once
static constexpr int64 PENDING_WRITE_BUDGET = int64(1) << 30;

// An asset written ahead on a worker: everything its file is made from, where it goes, and why it couldn't be written
struct FStagedWrite
{
    FGuid         Guid;
    EAssetType    Type = EAssetType::Unknown;
    FJsonValue    Metadata;
    TArray64<uint8> Data;
    FString       DataFile;
    TArray<uint8> Thumbnail;
    FString       AssetFile;
    FString       StagedFile;
    FString       Error;
};

// Write an asset under its temporary name, its payload from memory or from its file, which is deleted after
static void WriteStaged(FStagedWrite& Write)
{
    TRACE_SCOPE(TEXT("Import: write asset"));
    FAssetFileWriter Writer(Write.Guid, Write.Type);
    Writer.SetMetadata(Write.Metadata);
    if (Write.DataFile.IsEmpty())
    {
        Writer.SetChunk(AssetChunk::Data, ::Move(Write.Data));
    }
    else
    {
        Writer.SetChunkFile(AssetChunk::Data, Write.DataFile);
    }

    if (!Write.Thumbnail.IsEmpty())
    {
        Writer.SetChunk(AssetChunk::Thumbnail, ::Move(Write.Thumbnail));
    }

    FString WriteError;
    if (!File::CreateDirectoryTree(File::GetDirectoryOf(Write.AssetFile)) || !Writer.SaveToFile(Write.StagedFile, WriteError))
    {
        Write.Error = WriteError.IsEmpty() ? FString::Printf(TEXT("Could not write '%s'"), *Write.StagedFile) : WriteError;
    }

    if (!Write.DataFile.IsEmpty())
    {
        FPlatformFile::DeleteFile(*Write.DataFile);
    }
}

// The assets being written ahead, oldest first, each on a worker of its own while the factory makes the next; at most the budget of their
// payloads waits at once. Each goes to its staged name, so the order they finish in doesn't matter. Every write is waited for when it goes away
class FStagedWrites : public FNonCopyable
{
public:
    FStagedWrites() = default;

    ~FStagedWrites()
    {
        for (FPending& Pending : Pendings)
        {
            Pending.Task.Wait();
        }
    }

    void Add(const TSharedPtr<FStagedWrite>& Write, int64 Bytes)
    {
        while (!Pendings.IsEmpty() && PendingBytes + Bytes > PENDING_WRITE_BUDGET)
        {
            FinishOldest();
        }

        // Without the task graph, as in a tool that doesn't start it, the asset is written here
        if (!FTaskGraph::IsInitialized())
        {
            WriteStaged(*Write);
            Error = Error.IsEmpty() ? Write->Error : Error;
            return;
        }

        FPending& Pending = Pendings.Emplace();
        Pending.Write  = Write;
        Pending.Bytes  = Bytes;
        PendingBytes  += Bytes;
        Pending.Task   = Tasks::Launch(TEXT("Import: write ahead"), [Write]() { WriteStaged(*Write); });
    }

    // Wait for every write, giving the first that failed's reason, or nothing
    FString FinishAll()
    {
        while (!Pendings.IsEmpty())
        {
            FinishOldest();
        }

        return Error;
    }

private:
    struct FPending
    {
        TSharedPtr<FStagedWrite> Write;
        int64                    Bytes = 0;
        FTaskHandle              Task;
    };

    void FinishOldest()
    {
        FPending& Oldest = Pendings[0];
        Oldest.Task.Wait();
        PendingBytes -= Oldest.Bytes;
        Error         = Error.IsEmpty() ? Oldest.Write->Error : Error;
        Pendings.RemoveAt(0);
    }

    TArray<FPending> Pendings;
    int64            PendingBytes = 0;
    FString          Error;
};

static FAssetImportResult MakeError(EAssetImportError Error, const FString& Message)
{
    FAssetImportResult Result;
    Result.Error   = Error;
    Result.Message = Message;
    return Result;
}

static FString GetMountName(const FContentMount& Mount)
{
    return Mount.Root.SubString(1, Mount.Root.Length() - 2);
}

static FString GetMountRootDirectory(const FContentMount& Mount)
{
    return File::GetDirectoryOf(Mount.Directory);
}

static bool IsValidAssetName(const FString& Name)
{
    if (Name.IsEmpty() || Name.StartsWith(TEXT("/")) || Name.EndsWith(TEXT("/")) || Name.Contains(TEXT("//")))
    {
        return false;
    }

    for (const CHAR_T Char : { '\\', ':', '*', '?', '"', '<', '>', '|' })
    {
        if (Name.Contains(Char))
        {
            return false;
        }
    }

    const FString Wrapped = FString(TEXT("/")) + Name + TEXT("/");
    return !Wrapped.Contains(TEXT("/./")) && !Wrapped.Contains(TEXT("/../"));
}

// Each file's hash, read on the task graph's workers when it runs, as a model's textures can add up to gigabytes; Readable says which could be
static void ComputeSourceHashes(const TArray<FString>& Files, TArray<FString>& OutHashes, TArray<bool>& OutReadable)
{
    OutHashes.Reset(Files.Size(), FString());
    OutReadable.Reset(Files.Size(), false);
    Tasks::ParallelFor(Files.Size(), [&Files, &OutHashes, &OutReadable](int32 Index)
    {
        OutReadable[Index] = FAssetImporter::ComputeSourceHash(Files[Index], OutHashes[Index]);
    });
}

// An asset an import built from a file on its own, as its META records it, the file resolved to the disk
struct FBuiltAssetEntry
{
    EAssetType Type = EAssetType::Unknown;
    FString    File;
    FString    Hash;
    FJsonValue Settings;
    FJsonValue Measured;
    FAssetRef  Asset;
};

// The folders under a directory that hold no file, and the directory itself if it doesn't either, taken away
static void RemoveEmptyDirectories(const FString& Directory)
{
    TArray<FDirectoryEntry> Entries;
    FPlatformFile::IterateDirectory(*Directory, Entries);
    for (const FDirectoryEntry& Entry : Entries)
    {
        if (Entry.bIsDirectory)
        {
            RemoveEmptyDirectories(File::CombinePath(Directory, Entry.Name));
        }
    }

    TArray<FDirectoryEntry> Left;
    if (FPlatformFile::IterateDirectory(*Directory, Left) && Left.IsEmpty())
    {
        FPlatformFile::RemoveDirectory(*Directory);
    }
}

// The folders an import makes for its assets, taken away again when it fails unless they came to hold something
class FImportDirectories : public FNonCopyable
{
public:
    explicit FImportDirectories(const FString& InDestination);
    ~FImportDirectories();

    void Keep() { bKeep = true; }

private:
    // The destination, or the outermost folder above it that wasn't there, and the folders the destination held
    FString         Outermost;
    FString         Destination;
    TArray<FString> Existing;
    bool            bKeep;
};

FImportDirectories::FImportDirectories(const FString& InDestination)
    : Outermost()
    , Destination(InDestination)
    , Existing()
    , bKeep(false)
{
    for (FString Directory = Destination; !Directory.IsEmpty() && !FPlatformFile::IsDirectory(*Directory); Directory = File::GetDirectoryOf(Directory))
    {
        Outermost = Directory;
    }

    TArray<FDirectoryEntry> Entries;
    if (Outermost.IsEmpty() && FPlatformFile::IterateDirectory(*Destination, Entries))
    {
        for (const FDirectoryEntry& Entry : Entries)
        {
            if (Entry.bIsDirectory)
            {
                Existing.Add(Entry.Name);
            }
        }
    }
}

FImportDirectories::~FImportDirectories()
{
    if (bKeep)
    {
        return;
    }

    if (!Outermost.IsEmpty())
    {
        RemoveEmptyDirectories(Outermost);
        return;
    }

    TArray<FDirectoryEntry> Entries;
    FPlatformFile::IterateDirectory(*Destination, Entries);
    for (const FDirectoryEntry& Entry : Entries)
    {
        if (Entry.bIsDirectory && !Existing.Contains(Entry.Name))
        {
            RemoveEmptyDirectories(File::CombinePath(Destination, Entry.Name));
        }
    }
}

// Every asset under the mounts that an import built from a file on its own, but this import's own, which it writes again: those of its source,
// or the one it replaces when that moved, and name in its destination, as the same source imported into another folder is another import
static void IndexBuiltAssets(const FAssetImporter& Importer, const FContentMounts& Mounts, const FString& OwnSource, const FString& ReplacedSource, const FString& ImportName,
                             const FString& DestinationDirectory, TArray<FBuiltAssetEntry>& OutEntries)
{
    TRACE_SCOPE(TEXT("Import: index built assets"));
    for (const FContentMount& Mount : Mounts.GetMounts())
    {
        File::IterateDirectoryTree(Mount.Directory, [&](const FString& Path, bool bIsDirectory)
        {
            FAssetFileReader Reader;
            FJsonValue       Value;
            FAssetMetadata   Metadata;
            FString          Error;
            if (bIsDirectory || !Path.EndsWith(FAssetFile::FileExtension, EStringCaseType::NoCase) || !Reader.Open(Path, Error) || !Reader.ReadMetadata(Value, Error) ||
                !AssetMetadata::FromJson(Value, Metadata, Error) || !Metadata.BuiltFrom.IsObject())
            {
                return true;
            }

            FString VirtualPath;
            const FJsonValue* BuiltFile = Metadata.BuiltFrom.Find(TEXT("File"));
            const FJsonValue* Hash      = Metadata.BuiltFrom.Find(TEXT("Hash"));
            const FJsonValue* Settings  = Metadata.BuiltFrom.Find(TEXT("Settings"));
            const FJsonValue* Measured  = Metadata.BuiltFrom.Find(TEXT("Measured"));
            const bool        bSource   = Metadata.SourceFile.Equals(OwnSource) || (!ReplacedSource.IsEmpty() && Metadata.SourceFile.Equals(ReplacedSource));
            const bool        bOwn      = bSource && Metadata.ImportName.Equals(ImportName) && File::IsUnderDirectory(Path, DestinationDirectory);
            if (bOwn || !BuiltFile || !Hash || !Settings || !Mounts.ToVirtualPath(Path, VirtualPath))
            {
                return true;
            }

            FBuiltAssetEntry& Entry = OutEntries.Emplace();
            Entry.Type     = Reader.GetType();
            Entry.File     = Importer.ResolveSourcePath(BuiltFile->GetStringOr(TEXT("")));
            Entry.Hash     = Hash->GetStringOr(TEXT(""));
            Entry.Settings = *Settings;
            Entry.Measured = Measured ? *Measured : FJsonValue::MakeObject();
            Entry.Asset    = FAssetRef(Reader.GetGuid(), VirtualPath);
            return true;
        });
    }
}

static const CHAR_T* GetFileExtension(EAssetType Type)
{
    const CHAR_T* TextExtension = AssetTypes::GetTextExtension(Type);
    return TextExtension ? TextExtension : FAssetFile::FileExtension;
}

bool FAssetImporter::ComputeSourceHash(const FString& DiskPath, FString& OutHash)
{
    TFileRef<IPlatformFile> SourceFile = FPlatformFile::OpenForRead(DiskPath);
    if (!SourceFile.IsValid())
    {
        return false;
    }

    TArray<uint8> Block;
    Block.Resize(HashBlockSize);

    uint64 Hash      = FnvOffsetBasis;
    int64  Remaining = SourceFile->Size();

    while (Remaining > 0)
    {
        const uint32 BytesToRead = static_cast<uint32>(Remaining < HashBlockSize ? Remaining : HashBlockSize);
        if (SourceFile->Read(Block.Data(), BytesToRead) != static_cast<int32>(BytesToRead))
        {
            return false;
        }

        for (uint32 Index = 0; Index < BytesToRead; ++Index)
        {
            Hash = (Hash ^ Block[Index]) * FnvPrime;
        }

        Remaining -= BytesToRead;
    }

    OutHash = FString::Printf(TEXT("%016llx"), Hash);
    return true;
}

FString FAssetImporter::ComputeImportHash(const FJsonValue& Document)
{
    FJsonValue Hashed = Document;
    if (Hashed.IsObject())
    {
        Hashed.RemoveMember(ImportHashMember);
    }

    const FString                             Text = Json::ToString(Hashed);
    const TStringConversion<ANSICHAR, CHAR_T> Utf8 = StringCast<ANSICHAR>(Text);

    uint64 Hash = FnvOffsetBasis;
    for (int32 Index = 0; Index < Utf8.Length(); ++Index)
    {
        Hash = (Hash ^ static_cast<uint8>(Utf8.Get()[Index])) * FnvPrime;
    }

    return FString::Printf(TEXT("%016llx"), Hash);
}

bool FAssetImporter::IsEditedTextAsset(const FString& DiskPath)
{
    FJsonValue Document;
    FString    RecordedHash;

    const FJsonValue* HashValue = Json::LoadFromFile(DiskPath, Document) && Document.IsObject() ? Document.Find(ImportHashMember) : nullptr;
    if (!HashValue || !HashValue->TryGetString(RecordedHash))
    {
        return true;
    }

    return !RecordedHash.Equals(ComputeImportHash(Document));
}

FAssetImporter::FAssetImporter(const FContentMounts& InMounts)
    : Mounts(InMounts)
    , Factories()
{
}

FAssetImporter::~FAssetImporter() = default;

void FAssetImporter::RegisterFactory(const TSharedPtr<IAssetFactory>& Factory)
{
    if (Factory && !Factories.Contains(Factory))
    {
        Factories.Insert(0, Factory);
    }
}

void FAssetImporter::UnregisterFactory(const TSharedPtr<IAssetFactory>& Factory)
{
    Factories.Remove(Factory);
}

IAssetFactory* FAssetImporter::FindFactory(const FString& SourcePath, const FString& FactoryName) const
{
    const FString Extension = File::ExtractExtension(SourcePath);
    for (const TSharedPtr<IAssetFactory>& Factory : Factories)
    {
        if (!FactoryName.IsEmpty() && !FactoryName.Equals(Factory->GetName()))
        {
            continue;
        }

        for (const FString& FactoryExtension : Factory->GetExtensions())
        {
            if (Extension.Equals(FactoryExtension, EStringCaseType::NoCase))
            {
                return Factory.Get();
            }
        }
    }

    return nullptr;
}

FString FAssetImporter::MakeSourcePath(const FString& DiskPath) const
{
    const FString AbsolutePath = File::MakeAbsolute(DiskPath);

    const FContentMount* Deepest = nullptr;
    for (const FContentMount& Mount : Mounts.GetMounts())
    {
        const FString Root = GetMountRootDirectory(Mount);
        if (File::IsUnderDirectory(AbsolutePath, Root) && (!Deepest || Root.Length() > GetMountRootDirectory(*Deepest).Length()))
        {
            Deepest = &Mount;
        }
    }

    if (!Deepest)
    {
        return AbsolutePath;
    }

    return GetMountName(*Deepest) + TEXT(":") + File::MakeRelative(AbsolutePath, GetMountRootDirectory(*Deepest));
}

FString FAssetImporter::ResolveSourcePath(const FString& SourcePath) const
{
    const int32 Colon = SourcePath.FindChar(':');
    if (Colon != FString::InvalidIndex && Colon > 0)
    {
        const FString Name = SourcePath.SubString(0, Colon);
        for (const FContentMount& Mount : Mounts.GetMounts())
        {
            if (GetMountName(Mount).Equals(Name))
            {
                return File::NormalizePath(File::CombinePath(GetMountRootDirectory(Mount), SourcePath.SubString(Colon + 1, SourcePath.Length() - Colon - 1)));
            }
        }
    }

    // Not one of the roots, so it was recorded absolute, which may start with a drive such as "C:"
    return File::NormalizePath(SourcePath);
}

bool FAssetImporter::CheckSource(const FString& AssetPath, FAssetSourceStatus& OutStatus, FString& OutError) const
{
    FString AssetFile;
    if (!Mounts.ToDiskPath(AssetPath, AssetFile))
    {
        OutError = FString::Printf(TEXT("'%s' isn't under /Engine/, /Project/ or another mount"), *AssetPath);
        return false;
    }

    FAssetMetadata Metadata;
    if (!AssetMetadata::ReadFromFile(AssetFile, Metadata, OutError))
    {
        return false;
    }

    if (Metadata.SourceFile.IsEmpty())
    {
        OutError = FString::Printf(TEXT("'%s' records no source, so it wasn't imported"), *AssetPath);
        return false;
    }

    TArray<FString> Recorded;
    TArray<FString> RecordedHashes;
    Recorded.Add(Metadata.SourceFile);
    RecordedHashes.Add(Metadata.SourceHash);
    for (const FAssetSourceFile& Companion : Metadata.CompanionFiles)
    {
        Recorded.Add(Companion.File);
        RecordedHashes.Add(Companion.Hash);
    }

    TArray<FString> DiskPaths;
    for (const FString& Path : Recorded)
    {
        DiskPaths.Add(ResolveSourcePath(Path));
    }

    TArray<FString> Hashes;
    TArray<bool>    Readable;
    ComputeSourceHashes(DiskPaths, Hashes, Readable);

    // A file that's there but can't be read is counted changed, as it can't be shown to be the same
    OutStatus = FAssetSourceStatus();
    for (int32 Index = 0; Index < Recorded.Size(); ++Index)
    {
        if (!Readable[Index] && !FPlatformFile::IsFile(*DiskPaths[Index]))
        {
            OutStatus.MissingFiles.Add(Recorded[Index]);
        }
        else if (!Readable[Index] || !Hashes[Index].Equals(RecordedHashes[Index]))
        {
            OutStatus.ChangedFiles.Add(Recorded[Index]);
        }
    }

    OutStatus.State = !OutStatus.MissingFiles.IsEmpty() ? EAssetSourceState::Missing : !OutStatus.ChangedFiles.IsEmpty() ? EAssetSourceState::Changed : EAssetSourceState::Unchanged;
    return true;
}

FJsonValue FAssetImporter::RecordBuiltFrom(const FJsonValue& BuiltFrom, const FAssetMetadata& Metadata) const
{
    const FJsonValue* BuiltFile = BuiltFrom.IsObject() ? BuiltFrom.Find(TEXT("File")) : nullptr;
    FString           Path;
    if (!BuiltFile || !BuiltFile->TryGetString(Path))
    {
        return FJsonValue();
    }

    // The file is the source or one of its companions, whose hash the import has read already; one that's neither isn't recorded
    const FString RecordedFile = MakeSourcePath(Path);
    FString       Hash         = RecordedFile.Equals(Metadata.SourceFile) ? Metadata.SourceHash : FString();
    for (const FAssetSourceFile& Companion : Metadata.CompanionFiles)
    {
        Hash = Hash.IsEmpty() && Companion.File.Equals(RecordedFile) ? Companion.Hash : Hash;
    }

    if (Hash.IsEmpty())
    {
        return FJsonValue();
    }

    FJsonValue Recorded = BuiltFrom;
    Recorded.AddMember(TEXT("File"), FJsonValue(RecordedFile));
    Recorded.AddMember(TEXT("Hash"), FJsonValue(Hash));
    return Recorded;
}

bool FAssetImporter::RecordCompanionFiles(const TArray<FString>& Files, TArray<FAssetSourceFile>& OutFiles, FString& OutError) const
{
    TArray<FString> Hashes;
    TArray<bool>    Readable;
    ComputeSourceHashes(Files, Hashes, Readable);

    OutFiles.Clear();
    for (int32 Index = 0; Index < Files.Size(); ++Index)
    {
        if (!Readable[Index])
        {
            OutError = FString::Printf(TEXT("Could not read '%s'"), *Files[Index]);
            return false;
        }

        FAssetSourceFile& Companion = OutFiles.Emplace();
        Companion.File = MakeSourcePath(Files[Index]);
        Companion.Hash = Hashes[Index];
    }

    return true;
}

FAssetImportResult FAssetImporter::ImportFile(const FString& SourcePath, const FString& DestinationFolder, const FAssetImportOptions& Options)
{
    const FString AbsoluteSource = File::MakeAbsolute(SourcePath);
    if (!FPlatformFile::IsFile(*AbsoluteSource))
    {
        return MakeError(EAssetImportError::SourceMissing, FString::Printf(TEXT("'%s' doesn't exist"), *AbsoluteSource));
    }

    IAssetFactory* Factory = FindFactory(AbsoluteSource, Options.Factory);
    if (!Factory)
    {
        return MakeError(EAssetImportError::NoFactory, Options.Factory.IsEmpty()
            ? FString::Printf(TEXT("Nothing imports '%s' files, such as '%s'"), *File::ExtractExtension(AbsoluteSource), *AbsoluteSource)
            : FString::Printf(TEXT("No factory named '%s' imports '%s' files, such as '%s'"), *Options.Factory, *File::ExtractExtension(AbsoluteSource), *AbsoluteSource));
    }

    FString DestinationDirectory;
    if (!Mounts.ToDiskPath(DestinationFolder, DestinationDirectory))
    {
        return MakeError(EAssetImportError::InvalidDestination, FString::Printf(TEXT("'%s' isn't a folder under /Engine/, /Project/ or another mount"), *DestinationFolder));
    }

    FString ImportSource = AbsoluteSource;
    if (Options.bCopyToContentSources)
    {
        FAssetImportResult CopyResult = CopyToContentSources(*Factory, AbsoluteSource, DestinationFolder, ImportSource);
        if (CopyResult.Error != EAssetImportError::None)
        {
            return CopyResult;
        }
    }

    const FJsonValue Settings = Options.Settings.IsObject() ? Options.Settings : FJsonValue::MakeObject();
    return RunImport(*Factory, ImportSource, DestinationFolder, Settings, File::ExtractFilenameWithoutExtension(AbsoluteSource), Options.bReplaceExisting, Options.bOverwriteEditedAssets, Options.Guids, FString());
}

FAssetImportResult FAssetImporter::Reimport(const FString& AssetPath, const FString& LocatedSourcePath, bool bOverwriteEditedAssets)
{
    FString AssetFile;
    if (!Mounts.ToDiskPath(AssetPath, AssetFile))
    {
        return MakeError(EAssetImportError::InvalidDestination, FString::Printf(TEXT("'%s' isn't under /Engine/, /Project/ or another mount"), *AssetPath));
    }

    FAssetMetadata Metadata;
    FString        Error;

    if (!AssetMetadata::ReadFromFile(AssetFile, Metadata, Error))
    {
        return MakeError(EAssetImportError::WriteFailed, FString::Printf(TEXT("'%s' can't be reimported: %s"), *AssetPath, *Error));
    }

    const FString SourcePath = LocatedSourcePath.IsEmpty() ? ResolveSourcePath(Metadata.SourceFile) : File::MakeAbsolute(LocatedSourcePath);
    if (!FPlatformFile::IsFile(*SourcePath))
    {
        return MakeError(EAssetImportError::SourceMissing, LocatedSourcePath.IsEmpty() 
            ? FString::Printf(TEXT("'%s' was imported from '%s' (%s), which doesn't exist anymore. Locate the source to reimport it."), 
                *AssetPath, *Metadata.SourceFile, *SourcePath) 
            : FString::Printf(TEXT("'%s' doesn't exist"), *SourcePath));
    }

    IAssetFactory* Factory = FindFactory(SourcePath, Metadata.Factory);
    if (!Factory)
    {
        return MakeError(EAssetImportError::NoFactory, FString::Printf(TEXT("No factory named '%s' imports '%s' files, such as '%s'"), *Metadata.Factory, *File::ExtractExtension(SourcePath), *SourcePath));
    }

    // The asset's name can hold folders under the import's destination, such as "Textures/Brick"; a text asset has its type's extension
    const FString NamedPath = FString(TEXT("/")) + Metadata.Name + File::ExtractExtension(AssetPath);
    if (Metadata.Name.IsEmpty() || !AssetPath.EndsWith(NamedPath, EStringCaseType::NoCase))
    {
        return MakeError(EAssetImportError::InvalidDestination, FString::Printf(TEXT("'%s' records the name '%s', which isn't where it is"), *AssetPath, *Metadata.Name));
    }

    const FString DestinationFolder = AssetPath.SubString(0, AssetPath.Length() - NamedPath.Length());
    const FString ImportName        = Metadata.ImportName.IsEmpty() ? Metadata.Name : Metadata.ImportName;
    return RunImport(*Factory, SourcePath, DestinationFolder, Metadata.ImportSettings, ImportName, true, bOverwriteEditedAssets, TMap<FString, FGuid>(), Metadata.SourceFile);
}

FAssetImportResult FAssetImporter::CopyToContentSources(IAssetFactory& Factory, const FString& SourcePath, const FString& DestinationFolder, FString& OutCopiedSource) const
{
    const FContentMount* Mount = Mounts.FindMount(DestinationFolder);
    if (!Mount)
    {
        return MakeError(EAssetImportError::InvalidDestination, FString::Printf(TEXT("'%s' isn't under a mount"), *DestinationFolder));
    }

    FString DestinationDirectory;
    Mounts.ToDiskPath(DestinationFolder, DestinationDirectory);

    // <Root>/ContentSources/ mirrors the folders under <Root>/Content/
    const FString FolderInMount = File::MakeRelative(DestinationDirectory, Mount->Directory);
    const FString CopyDirectory = File::NormalizePath(File::CombinePath(File::CombinePath(GetMountRootDirectory(*Mount), ContentSourcesFolder), FolderInMount));
    const FString SourceDirectory = File::GetDirectoryOf(SourcePath);

    TArray<FString> Files;
    Files.Add(SourcePath);

    Factory.GetCompanionFiles(SourcePath, Files);

    struct FCopy
    {
        FString From;
        FString To;
        bool    bExists;
    };

    // The folder every file lies under, the source's own unless a companion is elsewhere, as one in ../Textures is, so each copy keeps its
    // place relative to the source's; a bare drive is its root, and files on different drives share none
    FString CommonRoot = SourceDirectory;
    for (const FString& FilePath : Files)
    {
        const FString AbsolutePath = File::MakeAbsolute(FilePath);
        if (!FPlatformFile::IsFile(*AbsolutePath))
        {
            return MakeError(EAssetImportError::SourceMissing, FString::Printf(TEXT("'%s', which '%s' uses, doesn't exist"), *AbsolutePath, *SourcePath));
        }

        while (!File::IsUnderDirectory(AbsolutePath, CommonRoot))
        {
            FString Parent = File::GetDirectoryOf(CommonRoot);
            Parent = Parent.EndsWith(TEXT(":")) ? Parent + TEXT("/") : Parent;
            if (Parent.IsEmpty() || Parent.Length() >= CommonRoot.Length())
            {
                return MakeError(EAssetImportError::CopyConflict, FString::Printf(TEXT("'%s', which '%s' uses, shares no folder with it, so they can't be copied together to %s"),
                                                                                  *AbsolutePath, *SourcePath, ContentSourcesFolder));
            }

            CommonRoot = Parent;
        }
    }

    // Everything is checked before anything is copied, so a conflict leaves no partial copy behind
    TArray<FCopy> Copies;
    for (const FString& FilePath : Files)
    {
        const FString AbsolutePath = File::MakeAbsolute(FilePath);
        FCopy& Copy = Copies.Emplace();
        Copy.From    = AbsolutePath;
        Copy.To      = File::CombinePath(CopyDirectory, File::MakeRelative(AbsolutePath, CommonRoot));
        Copy.bExists = FPlatformFile::IsFile(*Copy.To);

        FString FromHash;
        FString ToHash;

        if (Copy.bExists && (!ComputeSourceHash(Copy.From, FromHash) || !ComputeSourceHash(Copy.To, ToHash) || !FromHash.Equals(ToHash)))
        {
            return MakeError(EAssetImportError::CopyConflict, FString::Printf(TEXT("'%s' exists already with other content, and isn't overwritten"), *Copy.To));
        }
    }

    for (const FCopy& Copy : Copies)
    {
        if (Copy.bExists)
        {
            continue;
        }

        if (!File::CreateDirectoryTree(File::GetDirectoryOf(Copy.To)) || !FPlatformFile::CopyFile(*Copy.From, *Copy.To, false))
        {
            return MakeError(EAssetImportError::WriteFailed, FString::Printf(TEXT("Could not copy '%s' to '%s'"), *Copy.From, *Copy.To));
        }
    }

    OutCopiedSource = Copies[0].To;
    return FAssetImportResult();
}

FAssetImportResult FAssetImporter::RunImport(IAssetFactory& Factory, const FString& SourcePath, const FString& DestinationFolder, const FJsonValue& Settings, const FString& ImportName, bool bReplaceExisting, bool bOverwriteEditedAssets, const TMap<FString, FGuid>& RequestedGuids, const FString& ReplacedSource) const
{
    TRACE_SCOPE(TEXT("Import"));
    FString DestinationDirectory;
    if (!Mounts.ToDiskPath(DestinationFolder, DestinationDirectory))
    {
        return MakeError(EAssetImportError::InvalidDestination, FString::Printf(TEXT("'%s' isn't a folder under a mount"), *DestinationFolder));
    }

    FAssetImportContext Context(SourcePath, DestinationFolder, DestinationDirectory, Settings, ImportName);
    for (const TPair<const FString&, const FGuid&>& Requested : RequestedGuids)
    {
        Context.RequestGuid(Requested.First, Requested.Second);
    }

    FImportDirectories     Directories(DestinationDirectory);
    TArray<FImportedAsset> Assets;
    FJsonValue             UsedSettings;
    FString                Error;

    // Payload files a factory wrote, and assets written ahead under temporary names, are deleted however the import ends unless they're
    // written into place
    struct FDataFileCleanup
    {
        TArray<FImportedAsset>& Assets;

        ~FDataFileCleanup()
        {
            for (const FImportedAsset& Asset : Assets)
            {
                if (!Asset.DataFile.IsEmpty())
                {
                    FPlatformFile::DeleteFile(*Asset.DataFile);
                }

                if (!Asset.StagedFile.IsEmpty())
                {
                    FPlatformFile::DeleteFile(*Asset.StagedFile);
                }
            }
        }
    } DataFileCleanup{ Assets };

    // A binary asset the factory finishes once it has declared its settings is written ahead, as it would be below, under a temporary name
    // beside its destination, so its payload doesn't wait in memory for the rest. Only one that passes the checks below is; any other is
    // left for them to refuse
    const TArray<EAssetType> AllowedTypes = Factory.GetAssetTypes();
    FAssetMetadata           StagedMetadata;
    TSet<FString>            StagedNames;
    FStagedWrites            StagedWrites;
    bool                     bStagingHashed = false;
    bool                     bStagingHashRead = false;
    int32                    NumStagedCompanions = 0;
    Context.SetAssetStager([&](FImportedAsset& Asset, const FJsonValue& DeclaredSettings)
    {
        const FString FileName  = Asset.Name + GetFileExtension(Asset.Type);
        const FString AssetFile = File::CombinePath(DestinationDirectory, FileName);
        const bool    bStageable = Asset.StagedFile.IsEmpty() && !AssetTypes::GetTextExtension(Asset.Type) && IsValidAssetName(Asset.Name) &&
                                   AllowedTypes.Contains(Asset.Type) && (bReplaceExisting || !FPlatformFile::IsFile(*AssetFile)) &&
                                   !StagedNames.Contains(FileName.ToLower());
        if (!bStageable)
        {
            return;
        }

        if (!bStagingHashed)
        {
            FString Unread;
            bStagingHashed            = true;
            bStagingHashRead          = ComputeSourceHash(SourcePath, StagedMetadata.SourceHash) && RecordCompanionFiles(Context.GetCompanionFiles(), StagedMetadata.CompanionFiles, Unread);
            NumStagedCompanions       = Context.GetCompanionFiles().Size();
            StagedMetadata.ImportName = ImportName;
            StagedMetadata.SourceFile = MakeSourcePath(SourcePath);
            StagedMetadata.Factory    = Factory.GetName();
        }

        if (!bStagingHashRead)
        {
            return;
        }

        if (!Asset.Guid.IsValid())
        {
            Asset.Guid = Context.GetGuid(Asset.Name, Asset.Type);
        }

        FAssetMetadata Metadata = StagedMetadata;
        Metadata.ImportSettings = DeclaredSettings;
        Metadata.Name           = Asset.Name;
        Metadata.Dependencies   = Asset.Dependencies;
        Metadata.Details        = Asset.Details;
        Metadata.BuiltFrom      = RecordBuiltFrom(Asset.BuiltFrom, Metadata);

        // The payload, and a payload file, are the write's now, so an asset that can't be written ahead fails the import
        TSharedPtr<FStagedWrite> Write = MakeSharedPtr<FStagedWrite>();
        Write->Guid       = Asset.Guid;
        Write->Type       = Asset.Type;
        Write->Metadata   = AssetMetadata::ToJson(Metadata);
        Write->Data       = ::Move(Asset.Data);
        Write->DataFile   = Asset.DataFile;
        Write->Thumbnail  = ::Move(Asset.Thumbnail);
        Write->AssetFile  = AssetFile;
        Write->StagedFile = AssetFile + TEXT(".staged");
        StagedWrites.Add(Write, static_cast<int64>(Write->Data.Size()) + Write->Thumbnail.Size());

        Asset.Data.Clear(true);
        Asset.Thumbnail.Clear(true);
        Asset.DataFile   = FString();
        Asset.StagedFile = Write->StagedFile;
        StagedNames.Add(FileName.ToLower());
    });

    // Assets other imports built from a file on their own, which a factory can use rather than build again, indexed from the mounts the
    // first time it asks
    TArray<FBuiltAssetEntry> BuiltAssets;
    bool                     bBuiltAssetsIndexed = false;
    const FString            OwnSource = MakeSourcePath(SourcePath);
    Context.SetBuiltAssetFinder([&](EAssetType Type, const FString& BuiltFile, const FJsonValue& Settings, FAssetRef& OutAsset, FJsonValue& OutMeasured)
    {
        if (!bBuiltAssetsIndexed)
        {
            bBuiltAssetsIndexed = true;
            IndexBuiltAssets(*this, Mounts, OwnSource, ReplacedSource, ImportName, DestinationDirectory, BuiltAssets);
        }

        // The file is hashed only once an asset built from it with the settings is found, to tell whether it changed since
        const FString Normalized = File::NormalizePath(File::MakeAbsolute(BuiltFile));
        FString       Hash;
        for (const FBuiltAssetEntry& Entry : BuiltAssets)
        {
            if (Entry.Type == Type && Entry.File.Equals(Normalized, EStringCaseType::NoCase) && Entry.Settings.Equals(Settings) &&
                (!Hash.IsEmpty() || ComputeSourceHash(Normalized, Hash)) && Entry.Hash.Equals(Hash))
            {
                OutAsset    = Entry.Asset;
                OutMeasured = Entry.Measured;
                return true;
            }
        }

        return false;
    });

    bool bImported = false;
    {
        TRACE_SCOPE(TEXT("Import: factory"));
        bImported = Factory.Import(Context, Assets, UsedSettings, Error);
    }

    // A failure from here keeps what the factory warned of before it
    const auto FailWithWarnings = [&Context](EAssetImportError Code, const FString& Message)
    {
        FAssetImportResult Result = MakeError(Code, Message);
        Result.Warnings = Context.GetWarnings();
        return Result;
    };

    const FString StagingError = StagedWrites.FinishAll();
    if (!StagingError.IsEmpty())
    {
        return FailWithWarnings(EAssetImportError::WriteFailed, StagingError);
    }

    if (!bImported)
    {
        return FailWithWarnings(EAssetImportError::ImportFailed, FString::Printf(TEXT("The %s factory could not import '%s': %s"), Factory.GetName(), *SourcePath, *Error));
    }

    if (!StagedNames.IsEmpty() && !UsedSettings.Equals(Context.GetUsedSettings()))
    {
        return FailWithWarnings(EAssetImportError::ImportFailed, FString::Printf(TEXT("The %s factory returned other settings than it declared, which its assets were written with"), Factory.GetName()));
    }

    if (!StagedNames.IsEmpty() && Context.GetCompanionFiles().Size() != NumStagedCompanions)
    {
        return FailWithWarnings(EAssetImportError::ImportFailed, FString::Printf(TEXT("The %s factory named files it read after writing assets ahead, whose metadata doesn't list them"), Factory.GetName()));
    }

    if (Assets.IsEmpty())
    {
        return FailWithWarnings(EAssetImportError::NothingToImport, FString::Printf(TEXT("The %s factory found nothing to import in '%s'"), Factory.GetName(), *SourcePath));
    }

    // Everything is checked before anything is written into place
    TArray<FJsonValue> TextDocuments;
    TSet<FString>      FileNames;
    TextDocuments.Resize(Assets.Size());

    for (int32 Index = 0; Index < Assets.Size(); ++Index)
    {
        FImportedAsset& Asset    = Assets[Index];
        const FString   FileName = Asset.Name + GetFileExtension(Asset.Type);

        if (!IsValidAssetName(Asset.Name) || !AllowedTypes.Contains(Asset.Type))
        {
            return FailWithWarnings(EAssetImportError::ImportFailed, FString::Printf(TEXT("The %s factory returned an asset named '%s' of type %s, which it can't produce"), Factory.GetName(), *Asset.Name, AssetTypes::GetName(Asset.Type)));
        }

        if (FileNames.Contains(FileName.ToLower()))
        {
            return FailWithWarnings(EAssetImportError::ImportFailed, FString::Printf(TEXT("The %s factory returned two assets named '%s'"), Factory.GetName(), *FileName));
        }

        FileNames.Add(FileName.ToLower());
        if (!bReplaceExisting && FPlatformFile::IsFile(*File::CombinePath(DestinationDirectory, FileName)))
        {
            return FailWithWarnings(EAssetImportError::DestinationExists, FString::Printf(TEXT("'%s' exists already; reimport it, or replace it"), *File::CombinePath(DestinationFolder, FileName)));
        }

        if (!Asset.Guid.IsValid())
        {
            Asset.Guid = Context.GetGuid(Asset.Name, Asset.Type);
        }

        if (AssetTypes::GetTextExtension(Asset.Type))
        {
            const FString Text = StringCast<CHAR_T>(reinterpret_cast<const ANSICHAR*>(Asset.Data.Data()), static_cast<int32>(Asset.Data.Size())).ToString();
            if (!Json::Parse(FStringView(Text), TextDocuments[Index]) || !TextDocuments[Index].IsObject())
            {
                return FailWithWarnings(EAssetImportError::ImportFailed, FString::Printf(TEXT("The %s factory returned '%s', which isn't a JSON object"), Factory.GetName(), *FileName));
            }

        }
    }

    FAssetMetadata Metadata;
    Metadata.ImportName     = ImportName;
    Metadata.SourceFile     = MakeSourcePath(SourcePath);
    Metadata.Factory        = Factory.GetName();
    Metadata.ImportSettings = UsedSettings.IsObject() ? UsedSettings : Settings;
    Metadata.SourceHash     = StagedMetadata.SourceHash;
    Metadata.CompanionFiles = StagedMetadata.CompanionFiles;

    if (!bStagingHashRead && !ComputeSourceHash(SourcePath, Metadata.SourceHash))
    {
        return FailWithWarnings(EAssetImportError::WriteFailed, FString::Printf(TEXT("Could not read '%s'"), *SourcePath));
    }

    if (!bStagingHashRead && !RecordCompanionFiles(Context.GetCompanionFiles(), Metadata.CompanionFiles, Error))
    {
        return FailWithWarnings(EAssetImportError::WriteFailed, Error);
    }

    FAssetImportResult Result;
    Result.Warnings = Context.GetWarnings();

    for (int32 Index = 0; Index < Assets.Size(); ++Index)
    {
        FImportedAsset& Asset       = Assets[Index];
        const FString   FileName    = Asset.Name + GetFileExtension(Asset.Type);
        const FString   AssetFile   = File::CombinePath(DestinationDirectory, FileName);
        const FString   VirtualPath = File::CombinePath(DestinationFolder, FileName);

        if (!Asset.StagedFile.IsEmpty())
        {
            if (!FPlatformFile::MoveFile(*Asset.StagedFile, *AssetFile))
            {
                return FailWithWarnings(EAssetImportError::WriteFailed, FString::Printf(TEXT("Could not write '%s'"), *AssetFile));
            }

            Asset.StagedFile = FString();
            Result.WrittenAssets.Add(VirtualPath);
            continue;
        }

        if (AssetTypes::GetTextExtension(Asset.Type))
        {
            if (!bOverwriteEditedAssets && FPlatformFile::IsFile(*AssetFile) && IsEditedTextAsset(AssetFile))
            {
                Result.KeptAssets.Add(VirtualPath);
                continue;
            }

            // It records its import as a .dxrasset's META does, so an import of text assets alone is reimported from any of them; its own
            // Dependencies field lists what it references
            Metadata.Name         = Asset.Name;
            Metadata.Dependencies = TArray<FGuid>();
            Metadata.Details      = FJsonValue();
            Metadata.BuiltFrom    = FJsonValue();
            TextDocuments[Index].RemoveMember(AssetMetadata::TextMember);
            TextDocuments[Index].RemoveMember(ImportHashMember);
            TextDocuments[Index].AddMember(AssetMetadata::TextMember, AssetMetadata::ToJson(Metadata));
            TextDocuments[Index].AddMember(ImportHashMember, FJsonValue(ComputeImportHash(TextDocuments[Index])));

            if (!File::CreateDirectoryTree(File::GetDirectoryOf(AssetFile)) || !Json::SaveToFile(AssetFile, TextDocuments[Index]))
            {
                return FailWithWarnings(EAssetImportError::WriteFailed, FString::Printf(TEXT("Could not write '%s'"), *AssetFile));
            }

            Result.WrittenAssets.Add(VirtualPath);
            continue;
        }

        Metadata.Name         = Asset.Name;
        Metadata.Dependencies = Asset.Dependencies;
        Metadata.Details      = Asset.Details;
        Metadata.BuiltFrom    = RecordBuiltFrom(Asset.BuiltFrom, Metadata);

        TRACE_SCOPE(TEXT("Import: write asset"));
        FAssetFileWriter Writer(Asset.Guid, Asset.Type);
        Writer.SetMetadata(AssetMetadata::ToJson(Metadata));
        if (Asset.DataFile.IsEmpty())
        {
            Writer.SetChunk(AssetChunk::Data, ::Move(Asset.Data));
        }
        else
        {
            Writer.SetChunkFile(AssetChunk::Data, Asset.DataFile);
        }
    
        if (!Asset.Thumbnail.IsEmpty())
        {
            Writer.SetChunk(AssetChunk::Thumbnail, ::Move(Asset.Thumbnail));
        }

        const bool bSaved = File::CreateDirectoryTree(File::GetDirectoryOf(AssetFile)) && Writer.SaveToFile(AssetFile, Error);
        if (!Asset.DataFile.IsEmpty())
        {
            FPlatformFile::DeleteFile(*Asset.DataFile);
            Asset.DataFile = FString();
        }

        if (!bSaved)
        {
            return FailWithWarnings(EAssetImportError::WriteFailed, Error.IsEmpty() ? FString::Printf(TEXT("Could not write '%s'"), *AssetFile) : Error);
        }

        Result.WrittenAssets.Add(VirtualPath);
    }

    Directories.Keep();
    return Result;
}
