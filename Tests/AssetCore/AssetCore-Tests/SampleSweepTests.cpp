#include "SampleSweepTests.h"

#include <AssetCore/AssetImporter.h>
#include <AssetCore/ImportScene.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/ModelImporters/USDImporter.h>
#include <AssetCore/TextureAsset.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/VolumeAssetFactory.h>
#include <Core/Containers/Map.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Math/Float.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/CRC.h>
#include <Core/Platform/PlatformFile.h>
#include <Core/Platform/PlatformMisc.h>
#include <Core/Platform/PlatformThread.h>
#include <Core/Platform/PlatformThreadMisc.h>
#include <Core/Platform/PlatformTime.h>
#include <Core/Threading/Atomic/AtomicBool.h>
#include <Core/Threading/Runnable.h>
#include <SourceFormats/OpenVDB.h>

#include "TestCommon/TestMacros.h"

#include <cmath>

#if PLATFORM_WINDOWS
    #include <Core/Windows/Windows.h>
    #include <psapi.h>
#endif

// The opt-in sweep over the sample scenes and packages (3.17c): it runs only when DXR_SAMPLE_ROOTS names folders, separated by ';', and
// imports every file of them a factory takes through the texture, model and volume factories, reporting each file's result, warnings, time
// and peak memory to DXR_SAMPLE_REPORT (SampleSweep.md by default); a file another import took as a companion, such as a sublayer, a
// texture or a sequence's next frame, isn't imported again. Then the checks earlier steps promised once the packages were here: the
// JungleRuins TIFFs and DWA OpenEXRs against the references write_sample_references.py makes with Blender (DXR_SAMPLE_REFERENCES), the
// JungleRuins instance count, and the explosion's first frame, sequences, quantized size and read time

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

// The process's private bytes sampled every few milliseconds on a thread of its own while an import runs, keeping the highest
class FMemorySampler final : public FRunnable
{
public:
    void Begin()
    {
        Peak = GetPrivateBytes();
        bRunning.Store(true);
        Thread = FPlatformThread::Create(this, TEXT("SampleSweepMemory"));
        if (Thread && !Thread->Start())
        {
            delete Thread;
            Thread = nullptr;
        }
    }

    uint64 End()
    {
        bRunning.Store(false);
        if (Thread)
        {
            Thread->WaitForCompletion();
            delete Thread;
            Thread = nullptr;
        }

        const uint64 Now = GetPrivateBytes();
        return Now > Peak ? Now : Peak;
    }

    virtual int32 Run() override
    {
        while (bRunning.Load())
        {
            const uint64 Now = GetPrivateBytes();
            Peak = Now > Peak ? Now : Peak;
            FPlatformThreadMisc::Sleep(FTimespan::Milliseconds(5));
        }

        return 0;
    }

private:
    IPlatformThread* Thread = nullptr;
    FAtomicBool      bRunning;
    uint64           Peak = 0;
};

// One file's import: its factory, its result and message, its warnings, the assets it wrote, and its time and peak private bytes
struct FSweepRecord
{
    FString         File;
    FString         Factory;
    bool            bFailed = false;
    FString         Message;
    TArray<FString> Warnings;
    TArray<FString> Assets;
    double          Seconds   = 0.0;
    uint64          PeakBytes = 0;
};

static FString NormalizeSweepPath(const FString& Path)
{
    FString Normal = File::NormalizePath(Path);
    for (int32 Index = 0; Index < Normal.Length(); ++Index)
    {
        Normal[Index] = Normal[Index] == TEXT('\\') ? TEXT('/') : (Normal[Index] >= TEXT('A') && Normal[Index] <= TEXT('Z') ? static_cast<CHAR_T>(Normal[Index] - TEXT('A') + TEXT('a')) : Normal[Index]);
    }

    return Normal;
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

static bool WriteSweepText(const FString& Filename, const FString& Text)
{
    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Filename);
    return Handle && File::WriteTextFile(Handle.Get(), Text);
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

bool SampleSweep_Test()
{
    TEST_BEGIN();

    const FString RootList = GetSweepVariable(TEXT("DXR_SAMPLE_ROOTS"));
    TArray<FString> Roots;
    for (int32 Start = 0, Index = 0; Index <= RootList.Length(); ++Index)
    {
        if (Index == RootList.Length() || RootList[Index] == TEXT(';'))
        {
            const FString Root = RootList.SubString(Start, Index - Start);
            if (!Root.IsEmpty())
            {
                Roots.Add(Root);
            }

            Start = Index + 1;
        }
    }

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
    TSharedPtr<FTextureAssetFactory> Textures = MakeSharedPtr<FTextureAssetFactory>();
    TSharedPtr<FModelAssetFactory>   Models   = MakeSharedPtr<FModelAssetFactory>(Textures);
    TSharedPtr<FVolumeAssetFactory>  Volumes  = MakeSharedPtr<FVolumeAssetFactory>();
    Models->SetVolumeFactory(Volumes);
    FAssetImporter AssetImporter(Mounts);
    AssetImporter.RegisterFactory(Textures);
    AssetImporter.RegisterFactory(Models);
    AssetImporter.RegisterFactory(Volumes);

    TArray<FSweepRecord> Records;
    TEST_SECTION(TEXT("Every file of the sample roots a factory takes imports, each with its warnings, time and peak memory reported, files another import took as companions skipped"));
    {
        // Models first, shallowest first, so a stage comes before its sublayers and a model before its textures; then volumes, then textures
        TArray<FString> Files;
        for (const FString& Root : Roots)
        {
            File::IterateDirectoryTree(Root, [&Files, &AssetImporter](const FString& Path, bool bIsDirectory)
            {
                if (!bIsDirectory && AssetImporter.FindFactory(Path))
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

        TMap<FString, bool> Handled;
        FMemorySampler      Sampler;
        for (const FString& Path : Files)
        {
            if (Handled.Find(NormalizeSweepPath(Path)))
            {
                continue;
            }

            IAssetFactory*  Factory = AssetImporter.FindFactory(Path);
            TArray<FString> Companions;
            Factory->GetCompanionFiles(Path, Companions);
            for (const FString& Companion : Companions)
            {
                Handled.Add(NormalizeSweepPath(Companion), true);
            }

            FSweepRecord& Record = Records.Emplace();
            Record.File    = Path;
            Record.Factory = Factory->GetName();
            Sampler.Begin();
            const double             Start  = GetSweepSeconds();
            const FAssetImportResult Result = AssetImporter.ImportFile(Path, TEXT("/Project/Sweep"));
            Record.Seconds   = GetSweepSeconds() - Start;
            Record.PeakBytes = Sampler.End();
            Record.bFailed   = Result.Error != EAssetImportError::None;
            Record.Message   = Result.Message;
            Record.Warnings  = Result.Warnings;
            Record.Assets    = Result.WrittenAssets;
            LOG_INFO("[SampleSweep] %s %s: %s, %d assets, %d warnings, %.1f s, %.0f MB", *Record.Factory, *Path, Record.bFailed ? TEXT("FAILED") : TEXT("ok"),
                     Record.Assets.Size(), Record.Warnings.Size(), Record.Seconds, static_cast<double>(Record.PeakBytes) / (1024.0 * 1024.0));
            if (Record.bFailed)
            {
                LOG_ERROR("[SampleSweep] %s failed: %s", *Path, *Record.Message);
            }

            // Each import's assets go before the next, so the sweep needs the disk of one import at a time
            File::DeleteDirectoryTree(Content);
            File::CreateDirectoryTree(Content);
        }

        // The report: a line per import, then each warning text with the number of imports that gave it
        FString Report = TEXT("# Sample sweep\n\n| File | Factory | Result | Seconds | Peak MB | Assets | Warnings |\n|---|---|---|---|---|---|---|\n");
        TMap<FString, int32> WarningCounts;
        int32 Failed = 0;
        for (const FSweepRecord& Record : Records)
        {
            Report += FString::Printf(TEXT("| %s | %s | %s | %.1f | %.0f | %d | %d |\n"), *Record.File, *Record.Factory, Record.bFailed ? *(TEXT("**failed:** ") + Record.Message) : TEXT("ok"),
                                      Record.Seconds, static_cast<double>(Record.PeakBytes) / (1024.0 * 1024.0), Record.Assets.Size(), Record.Warnings.Size());
            Failed += Record.bFailed ? 1 : 0;
            for (const FString& Warning : Record.Warnings)
            {
                WarningCounts.FindOrAdd(Warning, 0) += 1;
            }
        }

        Report += TEXT("\n## Warnings\n\n");
        for (const TPair<const FString&, int32&>& Pair : WarningCounts)
        {
            Report += FString::Printf(TEXT("- (%d) %s\n"), Pair.Second, *Pair.First);
        }

        const FString ReportPath = GetSweepVariable(TEXT("DXR_SAMPLE_REPORT")).IsEmpty() ? File::MakeAbsolute(TEXT("SampleSweep.md")) : GetSweepVariable(TEXT("DXR_SAMPLE_REPORT"));
        TEST_EXPECT(WriteSweepText(ReportPath, Report));
        LOG_INFO("[SampleSweep] %d imports, %d failed; report at %s", Records.Size(), Failed, *ReportPath);
        TEST_EXPECT(!Records.IsEmpty() && Failed == 0);
    }

    TEST_SECTION(TEXT("The references write_sample_references.py made with Blender: every TIFF as libtiff decodes it, by the CRC of its RGBA8, and every DWA OpenEXR as OpenEXR decodes it, at most 1% of samples differing by at most 0.4%"));
    {
        const FString References = GetSweepVariable(TEXT("DXR_SAMPLE_REFERENCES"));
        FJsonValue    Index;
        if (References.IsEmpty() || !Json::LoadFromFile(References + TEXT("/references.json"), Index) || !Index.Find(TEXT("references")))
        {
            LOG_INFO("[SampleSweep] No references: DXR_SAMPLE_REFERENCES names no folder with references.json");
        }
        else
        {
            const FJsonValue& List = *Index.Find(TEXT("references"));
            for (int32 Entry = 0; Entry < List.Num(); ++Entry)
            {
                const FString File   = List[Entry].Find(TEXT("file"))->GetStringOr(TEXT(""));
                const FString Kind   = List[Entry].Find(TEXT("kind"))->GetStringOr(TEXT(""));
                const int32   Width  = static_cast<int32>(List[Entry].Find(TEXT("width"))->GetInt64Or(0));
                const int32   Height = static_cast<int32>(List[Entry].Find(TEXT("height"))->GetInt64Or(0));
                FTextureAssetData Texture;
                FString           Error;
                const bool        bBuilt = BuildSweepTexture(*Textures, File, Kind == TEXT("dwa"), Texture, Error);
                TEST_EXPECT(bBuilt && Texture.Mips[0].Width == Width && Texture.Mips[0].Height == Height);
                if (!bBuilt || Texture.Mips[0].Width != Width || Texture.Mips[0].Height != Height)
                {
                    LOG_ERROR("[SampleSweep] %s doesn't build at %dx%d: %s", *File, Width, Height, *Error);
                    continue;
                }

                const TArray<uint8>& Pixels = Texture.Mips[0].Data;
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
                    const double Difference = std::fabs(static_cast<double>(Half.GetFloat()) - Want) / (std::fabs(Want) > 1.0e-3 ? std::fabs(Want) : 1.0e-3);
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
        for (const FString& Root : Roots)
        {
            File::IterateDirectoryTree(Root, [&](const FString& Path, bool bIsDirectory)
            {
                const FString Name = File::ExtractFilename(Path);
                if (!bIsDirectory && Name == TEXT("JungleRuins_Karma.usda"))
                {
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

                if (!bIsDirectory && Name == TEXT("explosion_v0007.0001.vdb"))
                {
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

        // The explosion and its trails, each a numbered sequence the sweep imported as 100 volumes and a sequence
        for (const CHAR_T* Sequence : { TEXT("explosion_v0007"), TEXT("trails_v0004") })
        {
            const int32 Found = Records.FindWithPredicate([Sequence](const FSweepRecord& Record) { return Record.Factory == TEXT("Volume") && File::ExtractFilename(Record.File).StartsWith(Sequence); });
            if (Found < 0)
            {
                continue;
            }

            int32 Frames    = 0;
            int32 Sequences = 0;
            for (const FString& Asset : Records[Found].Assets)
            {
                Frames    += Asset.EndsWith(TEXT(".dxrasset")) ? 1 : 0;
                Sequences += Asset.EndsWith(TEXT(".dxrvolumeseq")) ? 1 : 0;
            }

            TEST_EXPECT(Frames == 100 && Sequences == 1);
            LOG_INFO("[SampleSweep] %s: %d frames and %d sequence", Sequence, Frames, Sequences);
        }
    }

    File::DeleteDirectoryTree(Scratch);
    TEST_END();
}
