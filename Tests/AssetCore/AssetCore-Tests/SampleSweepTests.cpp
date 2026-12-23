#include "SampleSweepTests.h"

#include <Core/Containers/BitArray.h>
#include <Core/Containers/Map.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Math/Float.h>
#include <Core/Math/Math.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/CommandLine.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/FrameProfiler.h>
#include <Core/Misc/ProfilerReport.h>
#include <Core/Platform/PlatformFile.h>
#include <Core/Platform/PlatformMisc.h>
#include <Core/Platform/PlatformProcess.h>
#include <Core/Platform/PlatformThread.h>
#include <Core/Platform/PlatformThreadMisc.h>
#include <Core/Platform/PlatformTime.h>
#include <Core/Threading/Atomic/AtomicBool.h>
#include <Core/Threading/Runnable.h>
#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetMetadata.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/GeometryCacheAsset.h>
#include <AssetCore/ImportScene.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/ModelImporters/USDImporter.h>
#include <AssetCore/TextureAsset.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/VolumeAssetFactory.h>
#include <FormatOpenVDB/OpenVDB.h>

#include "TestCommon/TestFile.h"
#include "TestCommon/TestMacros.h"
#include "TestCommon/TestMath.h"

#include <cmath>

#if PLATFORM_WINDOWS
    #include <Core/Windows/Windows.h>
    #include <psapi.h>
#endif

// The opt-in sweep over the sample scenes and packages (3.17c): it runs only when DXR_SAMPLE_ROOTS names folders, separated by ';', and
// imports every file of them a factory takes through the texture, model and volume factories, reporting each file's result, warnings, time
// and peak memory to DXR_SAMPLE_REPORT (SampleSweep.md by default); a file another import took as a companion, such as a sublayer, a
// texture or a sequence's next frame, isn't imported again. Each import runs in a process of its own (3.27e), this program started with
// -SampleImport, so its peak counts no heap an earlier import kept, and one that crashes fails alone. It's a frame of the profiler (3.17d):
// the report adds the scope open at its peak, its top scopes, its bytes, its refinements and cache frames, a Chrome trace for an import
// over 30 s or 4 GB, and every asset's payload CRC in a JSON file beside it; DXR_SAMPLE_FILTER keeps only the paths holding one of its
// parts. Then the checks earlier steps promised once the packages were here: the JungleRuins TIFFs and DWA OpenEXRs against the references
// write_sample_references.py makes with Blender (DXR_SAMPLE_REFERENCES), the JungleRuins instance count, and the explosion's first frame,
// sequences, quantized size and read time

// What an import's process leaves in its folder, beside the assets it wrote
static constexpr const CHAR_T* RECORD_NAME = TEXT("/Record.json");

static FString GetSweepVariable(const CHAR_T* Name)
{
    FString Value;
    return FPlatformMisc::GetEnvironmentVariable(Name, Value) ? Value : FString();
}

static double GetSweepSeconds()
{
    return static_cast<double>(FPlatformTime::QueryPerformanceCounter()) / static_cast<double>(FPlatformTime::QueryPerformanceFrequency());
}

static uint64 GetPrivateBytes()
{
#if PLATFORM_WINDOWS
    PROCESS_MEMORY_COUNTERS_EX Counters = {};
    return ::K32GetProcessMemoryInfo(::GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&Counters), sizeof(Counters)) ? Counters.PrivateUsage : 0;
#else
    return 0;
#endif
}

// The process's private bytes sampled every few milliseconds on a thread of its own while an import runs, each reading kept with its time
// stamp, so the peak can be placed among the import's trace scopes
class FMemorySampler final : public FRunnable
{
public:
    void Begin()
    {
        Samples.Clear();
        Samples.Add(TPair<uint64, uint64>(FPlatformTime::QueryPerformanceCounter(), GetPrivateBytes()));
        bRunning.Store(true);
        Thread = FPlatformThread::Create(this, TEXT("SampleSweepMemory"));
        if (Thread && !Thread->Start())
        {
            delete Thread;
            Thread = nullptr;
        }
    }

    void End()
    {
        bRunning.Store(false);
        if (Thread)
        {
            Thread->WaitForCompletion();
            delete Thread;
            Thread = nullptr;
        }

        Samples.Add(TPair<uint64, uint64>(FPlatformTime::QueryPerformanceCounter(), GetPrivateBytes()));
    }

    virtual int32 Run() override
    {
        while (bRunning.Load())
        {
            Samples.Add(TPair<uint64, uint64>(FPlatformTime::QueryPerformanceCounter(), GetPrivateBytes()));
            FPlatformThreadMisc::Sleep(FTimespan::Milliseconds(5));
        }

        return 0;
    }

    /** @return Returns the highest reading, with its time stamp; the readings are only touched by the sampler while it runs */
    NODISCARD TPair<uint64, uint64> GetPeak() const
    {
        TPair<uint64, uint64> Peak(0, 0);
        for (const TPair<uint64, uint64>& Sample : Samples)
        {
            Peak = Sample.Second > Peak.Second ? Sample : Peak;
        }

        return Peak;
    }

    NODISCARD FORCEINLINE const TArray<TPair<uint64, uint64>>& GetSamples() const
    {
        return Samples;
    }

private:
    IPlatformThread*              Thread = nullptr;
    FAtomicBool                   bRunning;
    TArray<TPair<uint64, uint64>> Samples;
};

// An asset an import wrote: its path, type and whether it's a text asset, its file's bytes, and its payload's bytes and CRC. StableCRC is
// the CRC with the GUIDs of the assets the import wrote put in place of their paths, by which a change can be checked to write the same
struct FSweepAsset
{
    FString    Path;
    EAssetType Type      = EAssetType::Unknown;
    bool       bText     = false;
    int64      Bytes     = 0;
    int64      DataBytes = 0;
    uint32     DataCRC   = 0;
    uint32     StableCRC = 0;
};

// The GUIDs of the assets one import wrote with their paths, and a filter on each GUID's first three bytes that a payload's bytes are
// checked against before the GUIDs themselves
struct FSweepGuids
{
    TArray<FGuid>     Guids;
    TArray<FString>   Paths;
    TBitArray<uint64> Filter;
};

static uint32 GetGuidFilterKey(const uint8* Bytes)
{
    return uint32(Bytes[0]) | (uint32(Bytes[1]) << 8) | (uint32(Bytes[2]) << 16);
}

// A binary payload's CRC with each GUID the import wrote, wherever the payload holds it, put in place of its path's CRC, as new assets'
// GUIDs are new every run
static uint32 GetStableBinaryCRC(TArray<uint8>& InOutBytes, const FSweepGuids& Known)
{
    for (int32 Offset = 0; Offset + static_cast<int32>(sizeof(FGuid)) <= InOutBytes.Size(); ++Offset)
    {
        if (!Known.Filter[static_cast<int32>(GetGuidFilterKey(&InOutBytes[Offset]))])
        {
            continue;
        }

        for (int32 Index = 0; Index < Known.Guids.Size(); ++Index)
        {
            if (Memory::Memcmp(&InOutBytes[Offset], &Known.Guids[Index], sizeof(FGuid)) == 0)
            {
                const uint32 PathCRC = CRC32::Generate(*Known.Paths[Index], static_cast<uint64>(Known.Paths[Index].Length()) * sizeof(CHAR_T));
                Memory::Memzero(&InOutBytes[Offset], sizeof(FGuid));
                Memory::Memcpy(&InOutBytes[Offset], &PathCRC, sizeof(PathCRC));
                Offset += static_cast<int32>(sizeof(FGuid)) - 1;
                break;
            }
        }
    }

    return CRC32::Generate(InOutBytes.Data(), static_cast<uint64>(InOutBytes.Size()));
}

// A text asset's GUIDs of assets the import wrote, its own among them, put in place of their paths
static void ReplaceGuidText(FJsonValue& InOutValue, const FSweepGuids& Known)
{
    FGuid Guid;
    if (InOutValue.IsString() && FGuid::Parse(InOutValue.GetStringOr(TEXT("")), Guid))
    {
        const int32 Index = Known.Guids.Find(Guid);
        InOutValue = Index >= 0 ? FJsonValue(Known.Paths[Index]) : InOutValue;
    }

    for (int32 Index = 0; InOutValue.IsArray() && Index < InOutValue.Num(); ++Index)
    {
        ReplaceGuidText(InOutValue[Index], Known);
    }

    for (int32 Index = 0; InOutValue.IsObject() && Index < InOutValue.NumMembers(); ++Index)
    {
        ReplaceGuidText(InOutValue.GetMemberValue(Index), Known);
    }
}

// One file's import: its factory, its result and message, its warnings and assets; its time, its peak private bytes and the innermost trace
// scope open then, and its peak outside a model's texture build, whose memory 3.20a bounds; its ten scopes of most self time; the bytes it read and wrote; a geometry cache's vertices and corners per frame; and how often it
// refined a subdivision surface
struct FSweepRecord
{
    FString                        File;
    FString                        Factory;
    bool                           bFailed = false;
    bool                           bNothingToImport = false;
    FString                        Message;
    TArray<FString>                Warnings;
    TArray<FSweepAsset>            Assets;
    double                         Seconds   = 0.0;
    uint64                         PeakBytes = 0;
    FString                        PeakScope;
    uint64                         PeakOutsideTextures = 0;
    TArray<FProfilerScopeAggregate> TopScopes;
    int64                          SourceBytes  = 0;
    int64                          WrittenBytes = 0;
    TArray<TPair<uint32, uint32>>  CacheFrames;
    int64                          Refinements  = 0;
};

static int64 GetSweepFileBytes(const FString& Path)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Path);
    return Handle ? Handle->Size() : 0;
}

// Every named scope of the import's frame summed over its threads, most self time first
static TArray<FProfilerScopeAggregate> CollectScopes()
{
    TArray<FProfilerThreadAggregate> Threads;
    FProfilerReport::CollectThreadAggregates(Threads);
    TArray<FProfilerScopeAggregate> Scopes;
    for (const FProfilerThreadAggregate& Thread : Threads)
    {
        for (const FProfilerScopeAggregate& Scope : Thread.Scopes)
        {
            const int32 Found = Scopes.FindWithPredicate([&Scope](const FProfilerScopeAggregate& Other) { return Other.Name == Scope.Name; });
            FProfilerScopeAggregate& Sum = Found >= 0 ? Scopes[Found] : Scopes.Emplace();
            Sum.Name                  = Scope.Name;
            Sum.Calls                += Scope.Calls;
            Sum.InclusiveNanoseconds += Scope.InclusiveNanoseconds;
            Sum.ExclusiveNanoseconds += Scope.ExclusiveNanoseconds;
        }
    }

    Scopes.SortWithPredicate([](const FProfilerScopeAggregate& Left, const FProfilerScopeAggregate& Right) { return Left.ExclusiveNanoseconds > Right.ExclusiveNanoseconds; });
    return Scopes;
}

// The deepest scope open at a time stamp on any thread of the import's frame
static FString FindOpenScope(uint64 TimeStamp)
{
    const FProfilerFrame* Frame = FFrameProfiler::Get().GetLatestFrame();
    FString               Name  = TEXT("(none)");
    int32                 Depth = -1;
    for (int32 Thread = 0; Frame && Thread < Frame->Threads.Size(); ++Thread)
    {
        for (const FProfilerInterval& Interval : Frame->Threads[Thread].Intervals)
        {
            if (!Interval.bInstant && Interval.Name && Interval.StartTimeStamp <= TimeStamp && TimeStamp <= Interval.EndTimeStamp && Interval.Depth > Depth)
            {
                Depth = Interval.Depth;
                Name  = Interval.Name;
            }
        }
    }

    return Name;
}

// The highest reading of private bytes taken while no model's texture build was running
static uint64 GetPeakOutsideTextureBuild(const FMemorySampler& Sampler)
{
    const FProfilerFrame*         Frame = FFrameProfiler::Get().GetLatestFrame();
    TArray<TPair<uint64, uint64>> Builds;
    for (int32 Thread = 0; Frame && Thread < Frame->Threads.Size(); ++Thread)
    {
        for (const FProfilerInterval& Interval : Frame->Threads[Thread].Intervals)
        {
            if (!Interval.bInstant && Interval.Name && FString(Interval.Name) == TEXT("Model: textures"))
            {
                Builds.Add(TPair<uint64, uint64>(Interval.StartTimeStamp, Interval.EndTimeStamp));
            }
        }
    }

    uint64 Peak = 0;
    for (const TPair<uint64, uint64>& Sample : Sampler.GetSamples())
    {
        const bool bInBuild = Builds.ContainsWithPredicate([&Sample](const TPair<uint64, uint64>& Build) { return Build.First <= Sample.First && Sample.First <= Build.Second; });
        Peak = bInBuild ? Peak : Math::Max(Peak, Sample.Second);
    }

    return Peak;
}

// The import's trace with private bytes as a counter track beside its scopes, at most a few thousand readings of it
static bool WriteSweepTrace(const FString& Filename, const FMemorySampler& Sampler)
{
    const uint64 Base      = FProfilerReport::GetChromeBaseTimeStamp();
    const double Frequency = static_cast<double>(FFrameProfiler::Get().GetFrequency());
    const TArray<TPair<uint64, uint64>>& Samples = Sampler.GetSamples();
    const int32  Step = Samples.Size() / 4000 + 1;
    FString      Counters;
    for (int32 Index = 0; Index < Samples.Size(); Index += Step)
    {
        const double Microseconds = Samples[Index].First >= Base ? static_cast<double>(Samples[Index].First - Base) * 1.0e6 / Frequency : 0.0;
        FProfilerReport::AppendChromeCounterEvent(Counters, TEXT("Private bytes"), Microseconds, 0, TEXT("MB"), static_cast<double>(Samples[Index].Second) / (1024.0 * 1024.0));
    }

    return FProfilerReport::WriteFile(Filename, FProfilerReport::MergeChromeJson(FProfilerReport::BuildChromeCpuJson(), Counters));
}

static FString NormalizeSweepPath(const FString& Path)
{
    FString Normal = File::NormalizePath(Path);
    for (int32 Index = 0; Index < Normal.Length(); ++Index)
    {
        Normal[Index] = Normal[Index] == TEXT('\\') ? TEXT('/') : (Normal[Index] >= TEXT('A') && Normal[Index] <= TEXT('Z') ? static_cast<CHAR_T>(Normal[Index] - TEXT('A') + TEXT('a')) : Normal[Index]);
    }

    return Normal;
}

static TArray<FString> SplitSweepList(const FString& List)
{
    TArray<FString> Items;
    for (int32 Start = 0, Index = 0; Index <= List.Length(); ++Index)
    {
        if (Index == List.Length() || List[Index] == TEXT(';'))
        {
            const FString Item = List.SubString(Start, Index - Start);
            if (!Item.IsEmpty())
            {
                Items.Add(Item);
            }

            Start = Index + 1;
        }
    }

    return Items;
}

// Whether DXR_SAMPLE_FILTER is empty or one of its parts is in the path, so one case can be timed alone
static bool IsSampleSelected(const FString& Path)
{
    const FString         Normal  = NormalizeSweepPath(Path);
    const TArray<FString> Filters = SplitSweepList(NormalizeSweepPath(GetSweepVariable(TEXT("DXR_SAMPLE_FILTER"))));
    return Filters.IsEmpty() || Filters.ContainsWithPredicate([&Normal](const FString& Filter) { return Normal.Contains(Filter); });
}

static int32 GetFactoryOrder(const FString& Factory)
{
    return Factory == TEXT("Model") ? 0 : Factory == TEXT("Volume") ? 1 : 2;
}

static int32 GetPathDepth(const FString& Path)
{
    int32 Depth = 0;
    for (int32 Index = 0; Index < Path.Length(); ++Index)
    {
        Depth += Path[Index] == TEXT('/') || Path[Index] == TEXT('\\') ? 1 : 0;
    }

    return Depth;
}

// A texture built as data, uncompressed and without mips, so mip 0 is the source's decode: as HDR halves or RGBA8
static bool BuildSweepTexture(const FTextureAssetFactory& Factory, const FString& Path, bool bHDR, FTextureAssetData& OutTexture, FString& OutError)
{
    FJsonValue Settings = FJsonValue::MakeObject();
    Settings.AddMember(TEXT("Usage"), FJsonValue(FString(bHDR ? TEXT("HDR") : TEXT("Mask"))));
    Settings.AddMember(TEXT("SRGB"), FJsonValue(false));
    Settings.AddMember(TEXT("Compress"), FJsonValue(false));
    Settings.AddMember(TEXT("GenerateMips"), FJsonValue(false));
    TArray<FTextureBuildJob> Jobs;
    Jobs.Emplace().SourcePath = Path;
    Jobs[0].Settings          = Settings;
    if (!Factory.BuildTextures(Jobs) || !TextureAssets::Read(Jobs[0].Data, OutTexture, OutError) || OutTexture.Mips.IsEmpty())
    {
        OutError = Jobs[0].Error.IsEmpty() ? OutError : Jobs[0].Error;
        return false;
    }

    return true;
}

static FJsonValue WriteSweepRecord(const FSweepRecord& Record)
{
    FJsonValue Entry  = FJsonValue::MakeObject();
    FJsonValue Assets = FJsonValue::MakeArray();
    for (const FSweepAsset& Asset : Record.Assets)
    {
        FJsonValue Item = FJsonValue::MakeObject();
        Item.AddMember(TEXT("Path"), FJsonValue(Asset.Path));
        Item.AddMember(TEXT("Bytes"), FJsonValue(Asset.Bytes));
        Item.AddMember(TEXT("DataBytes"), FJsonValue(Asset.DataBytes));
        Item.AddMember(TEXT("DataCRC"), FJsonValue(static_cast<int64>(Asset.DataCRC)));
        Item.AddMember(TEXT("StableCRC"), FJsonValue(static_cast<int64>(Asset.StableCRC)));
        Assets.Add(::Move(Item));
    }

    FJsonValue Frames = FJsonValue::MakeArray();
    for (const TPair<uint32, uint32>& Frame : Record.CacheFrames)
    {
        FJsonValue Pair = FJsonValue::MakeArray();
        Pair.Add(FJsonValue(static_cast<int64>(Frame.First)));
        Pair.Add(FJsonValue(static_cast<int64>(Frame.Second)));
        Frames.Add(::Move(Pair));
    }

    FJsonValue Warnings = FJsonValue::MakeArray();
    for (const FString& Warning : Record.Warnings)
    {
        Warnings.Add(FJsonValue(Warning));
    }

    FJsonValue Scopes = FJsonValue::MakeArray();
    for (const FProfilerScopeAggregate& Scope : Record.TopScopes)
    {
        FJsonValue Item = FJsonValue::MakeObject();
        Item.AddMember(TEXT("Name"), FJsonValue(Scope.Name));
        Item.AddMember(TEXT("Calls"), FJsonValue(Scope.Calls));
        Item.AddMember(TEXT("InclusiveNanoseconds"), FJsonValue(static_cast<int64>(Scope.InclusiveNanoseconds)));
        Item.AddMember(TEXT("ExclusiveNanoseconds"), FJsonValue(static_cast<int64>(Scope.ExclusiveNanoseconds)));
        Scopes.Add(::Move(Item));
    }

    Entry.AddMember(TEXT("File"), FJsonValue(Record.File));
    Entry.AddMember(TEXT("Failed"), FJsonValue(Record.bFailed));
    Entry.AddMember(TEXT("NothingToImport"), FJsonValue(Record.bNothingToImport));
    Entry.AddMember(TEXT("Message"), FJsonValue(Record.Message));
    Entry.AddMember(TEXT("Warnings"), ::Move(Warnings));
    Entry.AddMember(TEXT("Seconds"), FJsonValue(Record.Seconds));
    Entry.AddMember(TEXT("PeakBytes"), FJsonValue(static_cast<int64>(Record.PeakBytes)));
    Entry.AddMember(TEXT("PeakOutsideTexturesBytes"), FJsonValue(static_cast<int64>(Record.PeakOutsideTextures)));
    Entry.AddMember(TEXT("PeakScope"), FJsonValue(Record.PeakScope));
    Entry.AddMember(TEXT("SourceBytes"), FJsonValue(Record.SourceBytes));
    Entry.AddMember(TEXT("WrittenBytes"), FJsonValue(Record.WrittenBytes));
    Entry.AddMember(TEXT("Assets"), ::Move(Assets));
    Entry.AddMember(TEXT("CacheFrames"), ::Move(Frames));
    Entry.AddMember(TEXT("TopScopes"), ::Move(Scopes));
    Entry.AddMember(TEXT("Refinements"), FJsonValue(Record.Refinements));
    return Entry;
}

static int64 GetRecordInteger(const FJsonValue& Entry, const CHAR_T* Name)
{
    const FJsonValue* Member = Entry.Find(Name);
    return Member ? Member->GetInt64Or(0) : 0;
}

static FString GetRecordString(const FJsonValue& Entry, const CHAR_T* Name)
{
    const FJsonValue* Member = Entry.Find(Name);
    return Member ? Member->GetStringOr(TEXT("")) : FString();
}

// What an import's process knows of it; its file, factory and source's bytes are the sweep's own
static bool ReadSweepRecord(const FJsonValue& Entry, FSweepRecord& OutRecord)
{
    const FJsonValue* Seconds     = Entry.Find(TEXT("Seconds"));
    const FJsonValue* Failed      = Entry.Find(TEXT("Failed"));
    const FJsonValue* Nothing     = Entry.Find(TEXT("NothingToImport"));
    const FJsonValue* Warnings    = Entry.Find(TEXT("Warnings"));
    const FJsonValue* Assets      = Entry.Find(TEXT("Assets"));
    const FJsonValue* CacheFrames = Entry.Find(TEXT("CacheFrames"));
    const FJsonValue* TopScopes   = Entry.Find(TEXT("TopScopes"));
    if (!Seconds || !Failed || !Nothing || !Warnings || !Assets || !CacheFrames || !TopScopes)
    {
        return false;
    }

    OutRecord.Seconds             = Seconds->GetDoubleOr(0.0);
    OutRecord.bFailed             = Failed->GetBoolOr(true);
    OutRecord.bNothingToImport    = Nothing->GetBoolOr(false);
    OutRecord.Message             = GetRecordString(Entry, TEXT("Message"));
    OutRecord.PeakBytes           = static_cast<uint64>(GetRecordInteger(Entry, TEXT("PeakBytes")));
    OutRecord.PeakOutsideTextures = static_cast<uint64>(GetRecordInteger(Entry, TEXT("PeakOutsideTexturesBytes")));
    OutRecord.PeakScope           = GetRecordString(Entry, TEXT("PeakScope"));
    OutRecord.WrittenBytes        = GetRecordInteger(Entry, TEXT("WrittenBytes"));
    OutRecord.Refinements         = GetRecordInteger(Entry, TEXT("Refinements"));
    for (int32 Index = 0; Index < Warnings->Num(); ++Index)
    {
        OutRecord.Warnings.Add((*Warnings)[Index].GetStringOr(TEXT("")));
    }

    for (int32 Index = 0; Index < Assets->Num(); ++Index)
    {
        const FJsonValue& Item  = (*Assets)[Index];
        FSweepAsset&      Asset = OutRecord.Assets.Emplace();
        Asset.Path      = GetRecordString(Item, TEXT("Path"));
        Asset.Bytes     = GetRecordInteger(Item, TEXT("Bytes"));
        Asset.DataBytes = GetRecordInteger(Item, TEXT("DataBytes"));
        Asset.DataCRC   = static_cast<uint32>(GetRecordInteger(Item, TEXT("DataCRC")));
        Asset.StableCRC = static_cast<uint32>(GetRecordInteger(Item, TEXT("StableCRC")));
    }

    for (int32 Index = 0; Index < CacheFrames->Num(); ++Index)
    {
        const FJsonValue& Frame = (*CacheFrames)[Index];
        OutRecord.CacheFrames.Add(TPair<uint32, uint32>(static_cast<uint32>(Frame[0].GetInt64Or(0)), static_cast<uint32>(Frame[1].GetInt64Or(0))));
    }

    for (int32 Index = 0; Index < TopScopes->Num(); ++Index)
    {
        const FJsonValue&        Item  = (*TopScopes)[Index];
        FProfilerScopeAggregate& Scope = OutRecord.TopScopes.Emplace();
        Scope.Name                 = GetRecordString(Item, TEXT("Name"));
        Scope.Calls                = static_cast<int32>(GetRecordInteger(Item, TEXT("Calls")));
        Scope.InclusiveNanoseconds = static_cast<uint64>(GetRecordInteger(Item, TEXT("InclusiveNanoseconds")));
        Scope.ExclusiveNanoseconds = static_cast<uint64>(GetRecordInteger(Item, TEXT("ExclusiveNanoseconds")));
    }

    return true;
}

// The factories AssetCore registers; returns the texture factory, which some checks build textures with themselves
static TSharedPtr<FTextureAssetFactory> RegisterSweepFactories(FAssetImporter& AssetImporter)
{
    TSharedPtr<FTextureAssetFactory> Textures = MakeSharedPtr<FTextureAssetFactory>();
    TSharedPtr<FModelAssetFactory>   Models   = MakeSharedPtr<FModelAssetFactory>(Textures);
    TSharedPtr<FVolumeAssetFactory>  Volumes  = MakeSharedPtr<FVolumeAssetFactory>();
    Models->SetVolumeFactory(Volumes);
    AssetImporter.RegisterFactory(Textures);
    AssetImporter.RegisterFactory(Models);
    AssetImporter.RegisterFactory(Volumes);
    return Textures;
}

// This program again, to import one file; returns whether it ended well, and what it printed
static bool RunSampleImport(const FString& SourcePath, const FString& Folder, const FString& TracePath, FString& OutOutput)
{
    FProcessDesc Desc;
    Desc.Executable     = FPlatformFile::GetExecutablePath();
    Desc.bCaptureOutput = true;
    Desc.Arguments.Add(TEXT("-SampleImport=") + SourcePath);
    Desc.Arguments.Add(TEXT("-SampleFolder=") + Folder);
    Desc.Arguments.Add(TEXT("-SampleTrace=") + TracePath);

    TUniquePtr<IPlatformProcessHandle> Process = FPlatformProcess::LaunchProcess(Desc);
    while (Process && Process->ReadOutput(OutOutput))
    {
        FPlatformThreadMisc::Sleep(FTimespan::Milliseconds(5));
    }

    int32 ExitCode = -1;
    return Process && Process->GetExitCode(ExitCode) && ExitCode == 0;
}

bool SampleImport_Run()
{
    FStringView SourcePath;
    FStringView Folder;
    FStringView TracePath;
    CommandLine::FindOption(TEXT("SampleImport"), SourcePath);
    CommandLine::FindOption(TEXT("SampleFolder"), Folder);
    CommandLine::FindOption(TEXT("SampleTrace"), TracePath);

    const FString  Content = FString(Folder) + TEXT("/Content");
    FContentMounts Mounts;
    if (SourcePath.IsEmpty() || Folder.IsEmpty() || !File::CreateDirectoryTree(Content) || !Mounts.Mount(FContentMounts::ProjectRoot, Content))
    {
        LOG_ERROR("[SampleSweep] -SampleImport needs a file, and -SampleFolder a folder to import it to");
        return false;
    }

    FAssetImporter AssetImporter(Mounts);
    RegisterSweepFactories(AssetImporter);

    // The whole import is one frame of the profiler
    FSweepRecord    Record;
    FMemorySampler  Sampler;
    FFrameProfiler& Profiler = FFrameProfiler::Get();
    Profiler.SetRetainAllFrames(true);
    Profiler.Enable();
    Profiler.Reset();
    Sampler.Begin();
    const double             Start  = GetSweepSeconds();
    const FAssetImportResult Result = AssetImporter.ImportFile(FString(SourcePath), TEXT("/Project/Sweep"));
    Record.Seconds = GetSweepSeconds() - Start;
    Sampler.End();
    Profiler.Tick();
    const TPair<uint64, uint64> Peak = Sampler.GetPeak();
    Record.PeakBytes = Peak.Second;
    Record.PeakOutsideTextures = GetPeakOutsideTextureBuild(Sampler);
    Record.PeakScope = FindOpenScope(Peak.First);
    Record.TopScopes = CollectScopes();
    const int32 Refining = Record.TopScopes.FindWithPredicate([](const FProfilerScopeAggregate& Scope) { return Scope.Name == TEXT("Subdivision: refine"); });
    Record.Refinements = Refining >= 0 ? Record.TopScopes[Refining].Calls : 0;
    while (Record.TopScopes.Size() > 10)
    {
        Record.TopScopes.Pop();
    }

    Record.bNothingToImport = Result.Error == EAssetImportError::NothingToImport;
    Record.bFailed   = Result.Error != EAssetImportError::None && !Record.bNothingToImport;
    Record.Message   = Result.Message;
    Record.Warnings  = Result.Warnings;

    // Each asset's bytes and its payload's CRC, and a geometry cache's frames
    FSweepGuids Known;
    for (const FString& Written : Result.WrittenAssets)
    {
        FSweepAsset& Asset = Record.Assets.Emplace();
        const FString Disk = Content + Written.SubString(8, Written.Length() - 8);
        Asset.Path  = Written;
        Asset.bText = !Written.EndsWith(FAssetFile::FileExtension);
        Asset.Bytes = GetSweepFileBytes(Disk);
        Record.WrittenBytes += Asset.Bytes;
        FAssetFileReader Reader;
        FString          Error;
        FJsonValue       Document;
        FGuid            TextGuid;
        if (Asset.bText && Json::LoadFromFile(Disk, Document) && Document.IsObject() && Document.Find(TEXT("Guid")) &&
            FGuid::Parse(Document.Find(TEXT("Guid"))->GetStringOr(TEXT("")), TextGuid))
        {
            Known.Guids.Add(TextGuid);
            Known.Paths.Add(Written);
        }

        if (!Asset.bText && Reader.Open(Disk, Error))
        {
            Asset.Type = Reader.GetType();
            Known.Guids.Add(Reader.GetGuid());
            Known.Paths.Add(Written);
            if (const FAssetChunkEntry* Data = Reader.FindChunk(AssetChunk::Data))
            {
                Asset.DataBytes = static_cast<int64>(Data->Size);
                Asset.DataCRC   = Data->CRC;
            }

            FGeometryCacheReader Cache;
            if (Reader.GetType() == EAssetType::GeometryCache && Cache.OpenAsset(Disk, Error))
            {
                for (int32 Frame = 0; Frame < Cache.GetNumFrames(); ++Frame)
                {
                    Record.CacheFrames.Add(TPair<uint32, uint32>(Cache.GetNumVertices(Frame), Cache.GetNumIndices(Frame)));
                }
            }
        }
    }

    // Then each payload's stable CRC: a text asset's JSON, and the binary payloads that reference other assets by GUID
    Known.Filter = TBitArray<uint64>(1 << 24, false);
    for (const FGuid& Guid : Known.Guids)
    {
        Known.Filter.AssignBit(static_cast<int32>(GetGuidFilterKey(reinterpret_cast<const uint8*>(&Guid))), true);
    }

    for (FSweepAsset& Asset : Record.Assets)
    {
        const FString Disk = Content + Asset.Path.SubString(8, Asset.Path.Length() - 8);
        FJsonValue    Document;
        Asset.StableCRC = Asset.DataCRC;
        if (Asset.bText && Json::LoadFromFile(Disk, Document))
        {
            Document.RemoveMember(FAssetImporter::ImportHashMember);
            Document.RemoveMember(AssetMetadata::TextMember);
            ReplaceGuidText(Document, Known);
            const FString Text = Json::ToString(Document);
            Asset.StableCRC = CRC32::Generate(*Text, static_cast<uint64>(Text.Length()) * sizeof(CHAR_T));
        }

        const bool bReferences = Asset.Type == EAssetType::Mesh || Asset.Type == EAssetType::InstanceList || Asset.Type == EAssetType::Model || Asset.Type == EAssetType::Scene;
        FAssetFileReader Reader;
        TArray<uint8>    Bytes;
        FString          Error;
        if (bReferences && Asset.DataBytes > 0 && Asset.DataBytes < (int64(1) << 30) && Reader.Open(Disk, Error) && Reader.ReadChunk(AssetChunk::Data, Bytes, Error))
        {
            Asset.StableCRC = GetStableBinaryCRC(Bytes, Known);
        }
    }

    // A long or large import also gets its trace, which chrome://tracing and Perfetto open, and every one does when DXR_SAMPLE_TRACE is set
    bool bSaved = true;
    if (Record.Seconds > 30.0 || Record.PeakBytes > (4ull << 30) || !GetSweepVariable(TEXT("DXR_SAMPLE_TRACE")).IsEmpty())
    {
        bSaved = WriteSweepTrace(FString(TracePath), Sampler);
    }

    return Json::SaveToFile(FString(Folder) + RECORD_NAME, WriteSweepRecord(Record)) && bSaved;
}

bool SampleSweep_Test()
{
    TEST_BEGIN();

    const TArray<FString> Roots = SplitSweepList(GetSweepVariable(TEXT("DXR_SAMPLE_ROOTS")));
    if (Roots.IsEmpty())
    {
        LOG_INFO("[SampleSweep] Skipped: DXR_SAMPLE_ROOTS names no folders");
        TEST_END();
    }

    const FString Scratch = File::MakeAbsolute(TEXT("SampleSweep.Scratch"));
    const FString Content = Scratch + TEXT("/Content");
    File::DeleteDirectoryTree(Scratch);
    TEST_EXPECT(File::CreateDirectoryTree(Content));
    FContentMounts Mounts;
    TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
    FAssetImporter                         AssetImporter(Mounts);
    const TSharedPtr<FTextureAssetFactory> Textures = RegisterSweepFactories(AssetImporter);

    TArray<FSweepRecord> Records;
    TEST_SECTION(TEXT("Every file of the sample roots a factory takes imports, each with its warnings, time and peak memory reported, files another import took as companions skipped"));
    {
        // Models first, shallowest first, so a stage comes before its sublayers and a model before its textures; then volumes, then
        // textures
        TArray<FString> Files;
        for (const FString& Root : Roots)
        {
            TEST_EXPECT(FPlatformFile::IsDirectory(*Root));
            if (!FPlatformFile::IsDirectory(*Root))
            {
                LOG_ERROR("[SampleSweep] '%s' of DXR_SAMPLE_ROOTS isn't a folder", *Root);
                continue;
            }

            File::IterateDirectoryTree(Root, [&Files, &AssetImporter](const FString& Path, bool bIsDirectory)
            {
                if (!bIsDirectory && AssetImporter.FindFactory(Path) && IsSampleSelected(Path))
                {
                    Files.Add(Path);
                }

                return true;
            });
        }

        Files.SortWithPredicate([&AssetImporter](const FString& Left, const FString& Right)
        {
            const int32 LeftOrder  = GetFactoryOrder(AssetImporter.FindFactory(Left)->GetName());
            const int32 RightOrder = GetFactoryOrder(AssetImporter.FindFactory(Right)->GetName());
            if (LeftOrder != RightOrder)
            {
                return LeftOrder < RightOrder;
            }

            return GetPathDepth(Left) != GetPathDepth(Right) ? GetPathDepth(Left) < GetPathDepth(Right) : NormalizeSweepPath(Left) < NormalizeSweepPath(Right);
        });

        const FString ReportPath = GetSweepVariable(TEXT("DXR_SAMPLE_REPORT")).IsEmpty() ? File::MakeAbsolute(TEXT("SampleSweep.md")) : GetSweepVariable(TEXT("DXR_SAMPLE_REPORT"));
        const FString ImportFolder = Scratch + TEXT("/Import");
        TMap<FString, bool> Handled;
        for (const FString& Path : Files)
        {
            if (Handled.Find(NormalizeSweepPath(Path)))
            {
                continue;
            }

            IAssetFactory*  Factory = AssetImporter.FindFactory(Path);
            TArray<FString> Companions;
            Factory->GetCompanionFiles(Path, Companions);
            FSweepRecord& Record = Records.Emplace();
            Record.File        = Path;
            Record.Factory     = Factory->GetName();
            Record.SourceBytes = GetSweepFileBytes(Path);
            for (const FString& Companion : Companions)
            {
                Handled.Add(NormalizeSweepPath(Companion), true);
                Record.SourceBytes += GetSweepFileBytes(Companion);
            }

            // The import's own process tells what it did in a record; it crashed or was never started when there's none, or when it didn't end well
            const FString Trace = File::GetDirectoryOf(ReportPath) + FString::Printf(TEXT("/Traces/%03d_%s.json"), Records.Size(), *File::ExtractFilenameWithoutExtension(Path));
            FJsonValue    Entry;
            FString       Output;
            File::DeleteDirectoryTree(ImportFolder);
            if (!RunSampleImport(Path, ImportFolder, Trace, Output) || !Json::LoadFromFile(ImportFolder + RECORD_NAME, Entry) || !ReadSweepRecord(Entry, Record))
            {
                Record.bFailed = true;
                Record.Message = TEXT("its process crashed, or ended without a record");
                LOG_ERROR("[SampleSweep] the import's process said:\n%s", *Output);
            }

            const CHAR_T* Outcome = Record.bFailed ? TEXT("FAILED") : Record.bNothingToImport ? TEXT("nothing to import") : TEXT("ok");
            LOG_INFO("[SampleSweep] %s %s: %s, %d assets, %d warnings, %.1f s, %.0f MB", *Record.Factory, *Path, Outcome,
                     Record.Assets.Size(), Record.Warnings.Size(), Record.Seconds, static_cast<double>(Record.PeakBytes) / (1024.0 * 1024.0));
            if (Record.bFailed)
            {
                LOG_ERROR("[SampleSweep] %s failed: %s", *Path, *Record.Message);
            }

            // Each import's assets go before the next, so the sweep needs the disk of one import at a time
            File::DeleteDirectoryTree(ImportFolder);
        }

        // The report: a line per import; for each over 10 s or 2 GB its peak's scope, top scopes, refinements and cache frames; then each
        // warning with the number of imports that gave it. Beside it, every asset's bytes and payload CRC as JSON, the baseline a change
        // is checked against
        const double MB = 1024.0 * 1024.0;
        FString Report = TEXT("# Sample sweep\n\n| File | Factory | Result | Seconds | Peak MB | Source MB | Written MB | Assets | Warnings | Peak MB outside textures |\n|---|---|---|---|---|---|---|---|---|---|\n");
        FString Details;
        FJsonValue Baseline = FJsonValue::MakeArray();
        TMap<FString, int32> WarningCounts;
        int32 Failed = 0;
        for (const FSweepRecord& Record : Records)
        {
            Report += FString::Printf(TEXT("| %s | %s | %s | %.1f | %.0f | %.1f | %.1f | %d | %d | %.0f |\n"), *Record.File, *Record.Factory, Record.bFailed ? *(TEXT("**failed:** ") + Record.Message) : Record.bNothingToImport ? TEXT("nothing to import") : TEXT("ok"),
                                      Record.Seconds, static_cast<double>(Record.PeakBytes) / MB, static_cast<double>(Record.SourceBytes) / MB, static_cast<double>(Record.WrittenBytes) / MB,
                                      Record.Assets.Size(), Record.Warnings.Size(), static_cast<double>(Record.PeakOutsideTextures) / MB);
            Failed += Record.bFailed ? 1 : 0;
            for (const FString& Warning : Record.Warnings)
            {
                WarningCounts.FindOrAdd(Warning, 0) += 1;
            }

            if (Record.Seconds > 10.0 || Record.PeakBytes > (2ull << 30))
            {
                Details += FString::Printf(TEXT("\n### %s\n\n%.1f s, peak %.0f MB in `%s`, %.1f MB read and %.1f MB written.\n\n| Scope | Calls | Self s | Inclusive s |\n|---|---|---|---|\n"),
                                           *Record.File, Record.Seconds, static_cast<double>(Record.PeakBytes) / MB, *Record.PeakScope, static_cast<double>(Record.SourceBytes) / MB,
                                           static_cast<double>(Record.WrittenBytes) / MB);
                for (const FProfilerScopeAggregate& Scope : Record.TopScopes)
                {
                    Details += FString::Printf(TEXT("| %s | %d | %.2f | %.2f |\n"), *Scope.Name, Scope.Calls, static_cast<double>(Scope.ExclusiveNanoseconds) * 1.0e-9, static_cast<double>(Scope.InclusiveNanoseconds) * 1.0e-9);
                }

                if (Record.Refinements > 0)
                {
                    Details += FString::Printf(TEXT("\n%lld refinements.\n"), Record.Refinements);
                }

                if (!Record.CacheFrames.IsEmpty())
                {
                    uint64 Vertices = 0;
                    uint64 Corners  = 0;
                    uint32 Most     = 0;
                    for (const TPair<uint32, uint32>& Frame : Record.CacheFrames)
                    {
                        Vertices += Frame.First;
                        Corners  += Frame.Second;
                        Most      = Frame.First > Most ? Frame.First : Most;
                    }

                    Details += FString::Printf(TEXT("\n%d cache frames: %llu vertices and %llu corners in all, at most %u vertices in one.\n"), Record.CacheFrames.Size(), Vertices, Corners, Most);
                }
            }

            Baseline.Add(WriteSweepRecord(Record));
        }

        Report += TEXT("\n## Imports over 10 s or 2 GB\n") + Details + TEXT("\n## Warnings\n\n");
        for (const TPair<const FString&, int32&>& Pair : WarningCounts)
        {
            Report += FString::Printf(TEXT("- (%d) %s\n"), Pair.Second, *Pair.First);
        }

        TEST_EXPECT(TestFile::WriteText(ReportPath, Report) && Json::SaveToFile(File::GetDirectoryOf(ReportPath) + TEXT("/") + File::ExtractFilenameWithoutExtension(ReportPath) + TEXT(".json"), Baseline));
        LOG_INFO("[SampleSweep] %d imports, %d failed; report at %s", Records.Size(), Failed, *ReportPath);
        TEST_EXPECT(!Records.IsEmpty() && Failed == 0);
    }

    TEST_SECTION(TEXT("The references write_sample_references.py made with Blender: every TIFF as libtiff decodes it, by the CRC of its RGBA8, and every DWA OpenEXR as OpenEXR decodes it, at most 1% of samples differing by at most 0.4%"));
    {
        const FString References = GetSweepVariable(TEXT("DXR_SAMPLE_REFERENCES"));
        FJsonValue    Index;
        if (References.IsEmpty())
        {
            LOG_INFO("[SampleSweep] No references: DXR_SAMPLE_REFERENCES names no folder");
        }
        else
        {
            TEST_CHECK(Json::LoadFromFile(References + TEXT("/references.json"), Index) && Index.Find(TEXT("references")));
            const FJsonValue& List = *Index.Find(TEXT("references"));
            for (int32 Entry = 0; Entry < List.Num(); ++Entry)
            {
                const FString File   = List[Entry].Find(TEXT("file"))->GetStringOr(TEXT(""));
                const FString Kind   = List[Entry].Find(TEXT("kind"))->GetStringOr(TEXT(""));
                const int32   Width  = static_cast<int32>(List[Entry].Find(TEXT("width"))->GetInt64Or(0));
                const int32   Height = static_cast<int32>(List[Entry].Find(TEXT("height"))->GetInt64Or(0));
                if (!IsSampleSelected(File))
                {
                    continue;
                }

                FTextureAssetData Texture;
                FString           Error;
                const bool        bBuilt = BuildSweepTexture(*Textures, File, Kind == TEXT("dwa"), Texture, Error);
                TEST_EXPECT(bBuilt && Texture.Mips[0].Width == Width && Texture.Mips[0].Height == Height);
                if (!bBuilt || Texture.Mips[0].Width != Width || Texture.Mips[0].Height != Height)
                {
                    LOG_ERROR("[SampleSweep] %s doesn't build at %dx%d: %s", *File, Width, Height, *Error);
                    continue;
                }

                const TArray64<uint8>& Pixels = Texture.Mips[0].Data;
                if (Kind == TEXT("tiff"))
                {
                    const bool bSame = CRC32::Generate(Pixels.Data(), static_cast<uint64>(Pixels.Size())) == static_cast<uint32>(List[Entry].Find(TEXT("crc"))->GetInt64Or(0));
                    TEST_EXPECT(bSame);
                    LOG_INFO("[SampleSweep] TIFF %s: %s", *File, bSame ? TEXT("matches libtiff") : TEXT("DIFFERS from libtiff"));
                    continue;
                }

                // The DWA decode as halves against OpenEXR's floats
                TArray<uint8> Reference;
                TFileRef<IPlatformFile> Raw = FPlatformFile::OpenForRead(References + TEXT("/") + List[Entry].Find(TEXT("raw"))->GetStringOr(TEXT("")));
                TEST_EXPECT(Raw && File::ReadFile(Raw.Get(), Reference) && Reference.Size() == Width * Height * 16 && Pixels.Size() == Width * Height * 8);
                if (Reference.Size() != Width * Height * 16 || Pixels.Size() != Width * Height * 8)
                {
                    continue;
                }

                int64  Differing = 0;
                double Largest   = 0.0;
                for (int64 Sample = 0; Sample < static_cast<int64>(Width) * Height * 4; ++Sample)
                {
                    FFloat16 Half;
                    float    Want = 0.0f;
                    Memory::Memcpy(&Half.Encoded, Pixels.Data() + Sample * 2, sizeof(uint16));
                    Memory::Memcpy(&Want, Reference.Data() + Sample * 4, sizeof(float));
                    const double Difference = TestMath::GetDifference(Half.GetFloat(), Want) / (std::fabs(Want) > 1.0e-3 ? std::fabs(Want) : 1.0e-3);
                    Differing += Difference > 0.0 ? 1 : 0;
                    Largest    = Difference > Largest ? Difference : Largest;
                }

                const double Share = static_cast<double>(Differing) / (static_cast<double>(Width) * Height * 4);
                TEST_EXPECT(Share <= 0.01 && Largest <= 0.004);
                LOG_INFO("[SampleSweep] DWA %s: %.4f%% of samples differ from OpenEXR's, by %.3f%% at most", *File, Share * 100.0, Largest * 100.0);
            }
        }
    }

    TEST_SECTION(TEXT("JungleRuins' PointInstancers as OpenUSD counts them, 8,674,676 instances, and the explosion: the first frame's 580,752 density voxels in (8, 12, 7) to (195, 175, 180), two sequences of 100 frames, FpN smaller than floats, and its read time"));
    {
        bool bJungleRuins = false;
        bool bExplosion   = false;
        for (const FString& Root : Roots)
        {
            File::IterateDirectoryTree(Root, [&](const FString& Path, bool bIsDirectory)
            {
                const FString Name = !bIsDirectory && IsSampleSelected(Path) ? File::ExtractFilename(Path) : FString();
                if (Name == TEXT("JungleRuins_Karma.usda"))
                {
                    bJungleRuins = true;
                    FUSDImporter Importer;
                    FImportScene Scene;
                    FString      Error;
                    const double Start = GetSweepSeconds();
                    TEST_EXPECT(Importer.ImportFromFile(FStringView(Path), EMeshImportFlags::Default, Scene, Error));
                    int64 Instances = 0;
                    for (const FImportInstancer& Instancer : Scene.Instancers)
                    {
                        Instances += Instancer.ProtoIndices.Size();
                    }

                    TEST_EXPECT(Instances == 8674676 && Scene.Instancers.Size() == 778);
                    LOG_INFO("[SampleSweep] JungleRuins: %d instancers, %lld instances, %d meshes, %d materials, %d textures in %.1f s", Scene.Instancers.Size(), Instances, Scene.Meshes.Size(),
                             Scene.Materials.Size(), Scene.Textures.Size(), GetSweepSeconds() - Start);
                }

                if (Name == TEXT("explosion_v0007.0001.vdb"))
                {
                    bExplosion = true;
                    // The first frame's density grid, counted from its tree, and every grid read whole, timed
                    FOpenVDBFile Source;
                    FString      Error;
                    TEST_EXPECT(Source.Open(Path, Error));
                    const double Start   = GetSweepSeconds();
                    int64        Density = -1;
                    int32        Min[3]  = {};
                    int32        Max[3]  = {};
                    for (int32 Grid = 0; Grid < Source.GetGrids().Size(); ++Grid)
                    {
                        FOpenVDBTransform Transform;
                        FOpenVDBTree      Tree;
                        TEST_EXPECT(Source.ReadGrid(Grid, Transform, Tree, Error) && Source.ReadValues(Grid, Tree, Error));
                        if (Source.GetGrids()[Grid].Name == TEXT("density"))
                        {
                            OpenVDB::CountActiveVoxels(Tree, Density, Min, Max);
                        }
                    }

                    TEST_EXPECT(Density == 580752 && Min[0] == 8 && Min[1] == 12 && Min[2] == 7 && Max[0] == 195 && Max[1] == 175 && Max[2] == 180);
                    LOG_INFO("[SampleSweep] Explosion frame 1: %lld density voxels in (%d, %d, %d) to (%d, %d, %d), every grid read in %.2f s", Density, Min[0], Min[1], Min[2], Max[0], Max[1], Max[2],
                             GetSweepSeconds() - Start);

                    // Its volume as floats and as FpN, by the payload's size
                    int64 Sizes[2] = {};
                    for (int32 Precision = 0; Precision < 2; ++Precision)
                    {
                        FAssetImportOptions Options;
                        Options.Settings = FJsonValue::MakeObject();
                        Options.Settings.AddMember(TEXT("Sequence"), FJsonValue(false));
                        Options.Settings.AddMember(TEXT("Precision"), FJsonValue(FString(Precision == 0 ? TEXT("Float") : TEXT("FpN"))));
                        const FAssetImportResult Result = AssetImporter.ImportFile(Path, FString::Printf(TEXT("/Project/Precision%d"), Precision), Options);
                        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.WrittenAssets.Size() == 1);
                        TFileRef<IPlatformFile> Asset = FPlatformFile::OpenForRead(Content + FString::Printf(TEXT("/Precision%d/"), Precision) + File::ExtractFilenameWithoutExtension(Path) + TEXT(".dxrasset"));
                        Sizes[Precision] = Asset ? static_cast<int64>(Asset->Size()) : 0;
                    }

                    TEST_EXPECT(Sizes[0] > 0 && Sizes[1] > 0 && Sizes[1] < Sizes[0]);
                    LOG_INFO("[SampleSweep] Explosion frame 1 as floats %lld bytes, as FpN %lld (%.0f%%)", Sizes[0], Sizes[1], Sizes[0] > 0 ? 100.0 * static_cast<double>(Sizes[1]) / static_cast<double>(Sizes[0]) : 0.0);
                    File::DeleteDirectoryTree(Content);
                    File::CreateDirectoryTree(Content);
                }

                return true;
            });
        }

        LOG_INFO("[SampleSweep] JungleRuins %s, and the explosion %s", bJungleRuins ? TEXT("checked") : TEXT("NOT CHECKED, as it isn't under the roots"), bExplosion ? TEXT("checked") : TEXT("NOT CHECKED, as it isn't under the roots"));

        // The explosion and its trails, each a numbered sequence the sweep imported as 100 volumes and a sequence
        for (const CHAR_T* Sequence : { TEXT("explosion_v0007"), TEXT("trails_v0004") })
        {
            const int32 Found = Records.FindWithPredicate([Sequence](const FSweepRecord& Record) { return Record.Factory == TEXT("Volume") && File::ExtractFilename(Record.File).StartsWith(Sequence); });
            if (Found < 0)
            {
                LOG_INFO("[SampleSweep] %s NOT CHECKED, as it isn't under the roots", Sequence);
                continue;
            }

            int32 Frames    = 0;
            int32 Sequences = 0;
            for (const FSweepAsset& Asset : Records[Found].Assets)
            {
                Frames    += Asset.Path.EndsWith(TEXT(".dxrasset")) ? 1 : 0;
                Sequences += Asset.Path.EndsWith(TEXT(".dxrvolumeseq")) ? 1 : 0;
            }

            TEST_EXPECT(Frames == 100 && Sequences == 1);
            LOG_INFO("[SampleSweep] %s: %d frames and %d sequence", Sequence, Frames, Sequences);
        }
    }

    File::DeleteDirectoryTree(Scratch);
    TEST_END();
}

// The opt-in foliage check (3.23c): DXR_FOLIAGE_SCENES names the shared Scenes folder, and Bistro, Sun Temple and Emerald Square import from
// it as models. Sandbox flags the materials named ".DoubleSided" as alpha-tested by hand; the import has to find each from its base
// colour's alpha instead, masked double-sided, or translucent where its alpha is soft as the Auto blend mode reads it. The materials it
// masks besides are listed, for a look at each
bool FoliageMasks_Test()
{
    TEST_BEGIN();

    const FString Scenes = GetSweepVariable(TEXT("DXR_FOLIAGE_SCENES"));
    if (Scenes.IsEmpty())
    {
        LOG_INFO("[FoliageMasks] Skipped: DXR_FOLIAGE_SCENES names no folder");
        TEST_END();
    }

    const FString Scratch = File::MakeAbsolute(TEXT("FoliageMasks.Scratch"));
    const FString Content = Scratch + TEXT("/Content");
    File::DeleteDirectoryTree(Scratch);
    TEST_EXPECT(File::CreateDirectoryTree(Content));
    FContentMounts Mounts;
    TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
    TSharedPtr<FTextureAssetFactory> Textures = MakeSharedPtr<FTextureAssetFactory>();
    FAssetImporter AssetImporter(Mounts);
    AssetImporter.RegisterFactory(Textures);
    AssetImporter.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(Textures));

    TEST_SECTION(TEXT("Bistro, Sun Temple and Emerald Square import with every .DoubleSided material's alpha taken from its base colour, masked double-sided or, soft, translucent"));
    {
        static constexpr const CHAR_T* Files[] =
        {
            TEXT("Bistro/BistroExterior.fbx"), TEXT("Bistro/BistroInterior.fbx"), TEXT("SunTemple/SunTemple.fbx"), TEXT("EmeraldSquare/EmeraldSquare_Day.fbx"),
        };

        for (const CHAR_T* File : Files)
        {
            const FString            Folder = FString(TEXT("/Project/")) + File::ExtractFilenameWithoutExtension(FString(File));
            const FAssetImportResult Result = AssetImporter.ImportFile(Scenes + TEXT("/") + File, Folder);
            TEST_EXPECT(Result.Error == EAssetImportError::None);

            int32 Named  = 0;
            int32 Masked = 0;
            for (const FString& Written : Result.WrittenAssets)
            {
                if (!Written.EndsWith(TEXT(".dxrmaterial")))
                {
                    continue;
                }

                FMaterialAssetData Material;
                FString            Error;
                const FString      DiskPath = Content + Written.SubString(8, Written.Length() - 8);
                TEST_EXPECT(MaterialAssets::LoadFromFile(DiskPath, Material, Error));
                const FString Name    = File::ExtractFilenameWithoutExtension(Written);
                const bool    bNamed  = Name.Contains(TEXT("DoubleSided"));
                const bool    bMasked = IsEnumFlagSet(Material.Info.MaterialFlags, EMaterialFlags::EnableAlpha);
                Named  += bNamed ? 1 : 0;
                Masked += bMasked ? 1 : 0;
                if (bNamed != bMasked)
                {
                    LOG_INFO("[FoliageMasks] %s: '%s' is %s%s", File, *Name, bMasked ? TEXT("masked, not named .DoubleSided") : TEXT("named .DoubleSided, not masked"), IsEnumFlagSet(Material.Info.MaterialFlags, EMaterialFlags::Translucent) ? TEXT(", translucent") : TEXT(""));
                }

                TEST_EXPECT(!bMasked || IsEnumFlagSet(Material.Info.MaterialFlags, EMaterialFlags::DoubleSided));
                TEST_EXPECT(!bNamed || bMasked || IsEnumFlagSet(Material.Info.MaterialFlags, EMaterialFlags::Translucent));
            }

            TEST_EXPECT(Named > 0);
            LOG_INFO("[FoliageMasks] %s: %d materials named .DoubleSided, %d masked", File, Named, Masked);
        }
    }

    File::DeleteDirectoryTree(Scratch);
    TEST_END();
}
