#include "AssetExporterTests.h"

#include <AssetCore/AssetExporter.h>
#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/EnvironmentAsset.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/MeshAsset.h>
#include <AssetCore/MeshAssetExporter.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAsset.h>
#include <AssetCore/TextureAssetExporter.h>
#include <AssetCore/TextureAssetFactory.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Math/Float.h>
#include <Core/Math/Math.h>
#include <Core/Math/Random.h>
#include <Core/Memory/Memory.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatDDS/DDS.h>
#include <FormatOBJ/OBJ.h>
#include <FormatPNG/PNG.h>

#include "TestCommon/TestFile.h"
#include "TestCommon/TestMacros.h"

#include <cmath>
#include <limits>

// A project in a folder of its own, whose content holds the assets a test makes
class FExportProject : public FNonCopyable
{
public:
    explicit FExportProject(const CHAR_T* Name)
        : Root(File::MakeAbsolute(Name))
        , Mounts()
        , Registry()
    {
        File::DeleteDirectoryTree(Root);
        File::CreateDirectoryTree(Root + TEXT("/Content"));
        Mounts.Mount(FContentMounts::ProjectRoot, Root + TEXT("/Content"));
        Registry.SetMounts(Mounts);
    }

    ~FExportProject()
    {
        File::DeleteDirectoryTree(Root);
    }

    // Each adds an asset at a path under the content folder, given without its extension
    FAssetRef Add(const FString& Path, EAssetType Type, const TArray64<uint8>& Payload)
    {
        const FGuid      Guid = FGuid::Create();
        FAssetFileWriter Writer(Guid, Type);
        Writer.SetChunkView(AssetChunk::Data, Payload.Data(), static_cast<uint64>(Payload.Size()));

        FString       Error;
        const FString File = Root + TEXT("/Content/") + Path + FAssetFile::FileExtension;
        File::CreateDirectoryTree(File::GetDirectoryOf(File));
        bValid = Writer.SaveToFile(File, Error) && bValid;
        return FAssetRef(Guid, FString(TEXT("/Project/")) + Path + FAssetFile::FileExtension);
    }

    FAssetRef AddTexture(const FString& Path, const FTextureAssetData& Texture)
    {
        TArray64<uint8> Payload;
        TextureAssets::Write(Texture, Payload);
        return Add(Path, EAssetType::Texture, Payload);
    }

    FAssetRef AddMesh(const FString& Path, const FMeshAssetData& Mesh)
    {
        FString         Error;
        TArray64<uint8> Payload;
        bValid = MeshAssets::Write(Mesh, Payload, Error) && bValid;
        return Add(Path, EAssetType::Mesh, Payload);
    }

    FAssetRef AddMaterial(const FString& Path, FMaterialAssetData Material)
    {
        FString       Error;
        const FString File = Root + TEXT("/Content/") + Path + AssetTypes::MaterialExtension;
        Material.Guid = FGuid::Create();
        File::CreateDirectoryTree(File::GetDirectoryOf(File));
        bValid = MaterialAssets::SaveToFile(File, Material, Error) && bValid;
        return FAssetRef(Material.Guid, FString(TEXT("/Project/")) + Path + AssetTypes::MaterialExtension);
    }

    // Export to a file under the project's folder, with settings given as JSON
    FAssetExportResult Export(const FAssetRef& Asset, const CHAR_T* File, const CHAR_T* Settings = TEXT("{}"), bool bReplaceExisting = false)
    {
        Registry.Rescan();
        FAssetExporter Exporter(Registry);
        Exporter.RegisterExporter(MakeSharedPtr<FTextureAssetExporter>());
        Exporter.RegisterExporter(MakeSharedPtr<FMeshAssetExporter>());

        FAssetExportOptions Options;
        Options.bReplaceExisting = bReplaceExisting;
        bValid = Json::Parse(FStringView(Settings), Options.Settings) && bValid;
        return Exporter.Export(Asset.GetPath(), GetFile(File), Options);
    }

    FString GetFile(const CHAR_T* File) const
    {
        return Root + TEXT("/") + File;
    }

    const FContentMounts& GetMounts() const
    {
        return Mounts;
    }

    FAssetRegistry& GetRegistry()
    {
        return Registry;
    }

    // Whether every asset so far could be made
    bool IsValid() const
    {
        return bValid;
    }

private:
    FString        Root;
    FContentMounts Mounts;
    FAssetRegistry Registry;
    bool           bValid = true;
};

// An exporter of one type to one extension that does what a test gives it
class FTestExporter : public IAssetExporter
{
public:
    FTestExporter(EAssetType InType, const CHAR_T* InExtension, TFunction<bool(FAssetExportContext&, FString&)> InBody)
        : Type(InType)
        , Extension(InExtension)
        , Body(InBody)
    {
    }

    virtual const CHAR_T* GetName() const override
    {
        return TEXT("Test");
    }

    virtual TArray<FString> GetExtensions(EAssetType InType) const override
    {
        return InType == Type ? TArray<FString>{ Extension } : TArray<FString>();
    }

    virtual bool Export(FAssetExportContext& Context, FString& OutError) override
    {
        return Body(Context, OutError);
    }

private:
    EAssetType                                      Type;
    FString                                         Extension;
    TFunction<bool(FAssetExportContext&, FString&)> Body;
};

static bool WriteBytes(const FString& Filename, const ANSICHAR* Text)
{
    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
    return File::WriteFile(Filename, reinterpret_cast<const uint8*>(Text), TCString<ANSICHAR>::Strlen(Text));
}

static bool HasBytes(const FString& Filename, const ANSICHAR* Text)
{
    TArray64<uint8> Bytes;
    return TestFile::ReadBytes(Filename, Bytes) && Bytes.Size() == TCString<ANSICHAR>::Strlen(Text) && Memory::Memcmp(Bytes.Data(), Text, static_cast<uint64>(Bytes.Size())) == 0;
}

static bool ReadPNG(const FString& Filename, FPNGImage& OutImage)
{
    FString         Error;
    TArray64<uint8> Bytes;
    return TestFile::ReadBytes(Filename, Bytes) && PNG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, OutImage, Error);
}

static bool ReadDDS(const FString& Filename, FDDSFile& OutFile)
{
    FString         Error;
    TArray64<uint8> Bytes;
    return TestFile::ReadBytes(Filename, Bytes) && DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), OutFile, Error);
}

static bool ReadMTL(const FString& Filename, TArray<FOBJMaterial>& OutMaterials)
{
    FString         Error;
    TArray<FString> Warnings;
    TArray64<uint8> Bytes;
    return TestFile::ReadBytes(Filename, Bytes) && OBJ::ReadMaterials(reinterpret_cast<const ANSICHAR*>(Bytes.Data()), Bytes.Size(), OutMaterials, Warnings, Error) && Warnings.IsEmpty();
}

// The files under a directory, how many
static int32 CountFiles(const FString& Directory)
{
    int32 NumFiles = 0;
    File::IterateDirectoryTree(Directory, [&NumFiles](const FString&, bool bIsDirectory)
    {
        NumFiles += bIsDirectory ? 0 : 1;
        return true;
    });

    return NumFiles;
}

static bool HasWarning(const FAssetExportResult& Result, const CHAR_T* First, const CHAR_T* Second = TEXT(""))
{
    return Result.Warnings.ContainsWithPredicate([First, Second](const FString& Warning) { return Warning.Contains(First) && Warning.Contains(Second); });
}

static bool IsRefused(const FAssetExportResult& Result, EAssetExportError Error, const CHAR_T* Reason)
{
    if (Result.Error != Error || !Result.Message.Contains(Reason) || !Result.WrittenFiles.IsEmpty())
    {
        LOG_ERROR("Refused with %d and '%s', not %d and '%s'", static_cast<int32>(Result.Error), *Result.Message, static_cast<int32>(Error), Reason);
        return false;
    }

    return true;
}

static bool IsExported(const FAssetExportResult& Result, int32 NumFiles)
{
    if (Result.Error != EAssetExportError::None || Result.WrittenFiles.Size() != NumFiles)
    {
        LOG_ERROR("Wrote %d files, not %d: '%s'", Result.WrittenFiles.Size(), NumFiles, *Result.Message);
        return false;
    }

    return true;
}

// Random bytes, which a normalized format and a block-compressed one can hold any of
static FTextureAssetData MakeNoise(ETextureFormat Format, int32 Width, int32 Height, int32 NumMips, ETextureUsage Usage = ETextureUsage::Color, bool bSRGB = false)
{
    FRandom           Random(static_cast<uint32>(Width * 7919 + Height * 104729 + static_cast<int32>(Format)));
    FTextureAssetData Texture;
    Texture.Format = Format;
    Texture.Usage  = Usage;
    Texture.bSRGB  = bSRGB;
    for (int32 Index = 0; Index < NumMips; ++Index)
    {
        FTextureMip& Mip = Texture.Mips.Emplace();
        Mip.Width  = Math::Max(Width >> Index, 1);
        Mip.Height = Math::Max(Height >> Index, 1);
        Mip.Data.Resize(TextureAssets::GetMipSize(Format, Mip.Width, Mip.Height));
        for (uint8& Byte : Mip.Data)
        {
            Byte = static_cast<uint8>(Random.Rand() >> 32);
        }
    }

    return Texture;
}

// One mip of RGBA bytes, each pixel's given by GetPixel(X, Y)
template<typename GetPixelType>
static FTextureAssetData MakeImage(int32 Width, int32 Height, bool bSRGB, const GetPixelType& GetPixel)
{
    FTextureAssetData Texture;
    Texture.Format = ETextureFormat::R8G8B8A8_UNorm;
    Texture.Usage  = bSRGB ? ETextureUsage::Color : ETextureUsage::Mask;
    Texture.bSRGB  = bSRGB;

    FTextureMip& Mip = Texture.Mips.Emplace();
    Mip.Width  = Width;
    Mip.Height = Height;
    for (int32 Y = 0; Y < Height; ++Y)
    {
        for (int32 X = 0; X < Width; ++X)
        {
            const FColor Color = GetPixel(X, Y);
            Mip.Data.Append({ Color.R, Color.G, Color.B, Color.A });
        }
    }

    return Texture;
}

// One mip of RGBA halves
static FTextureAssetData MakeHalves(int32 Width, int32 Height, const TArray<float>& Values)
{
    FTextureAssetData Texture;
    Texture.Format = ETextureFormat::R16G16B16A16_Float;
    Texture.Usage  = ETextureUsage::HDR;

    FTextureMip& Mip = Texture.Mips.Emplace();
    Mip.Width  = Width;
    Mip.Height = Height;
    Mip.Data.Resize(TextureAssets::GetMipSize(Texture.Format, Width, Height));
    for (int32 Index = 0; Index < Values.Size(); ++Index)
    {
        const FFloat16 Half(Values[Index]);
        Memory::Memcpy(Mip.Data.Data() + Index * static_cast<int64>(sizeof(Half)), &Half, sizeof(Half));
    }

    return Texture;
}

static uint8 ToByte(float Value)
{
    return static_cast<uint8>(std::lround(Math::Clamp(Value, 0.0f, 1.0f) * 255.0f));
}

// Every pixel of a PNG is what GetPixel(X, Y) gives, within Tolerance
template<typename GetPixelType>
static bool IsImage(const FPNGImage& Image, int32 Width, int32 Height, EPNGColorType ColorType, bool bSRGB, const GetPixelType& GetPixel, int32 Tolerance = 0)
{
    if (Image.Width != Width || Image.Height != Height || Image.ColorType != ColorType || Image.BitDepth != 8 || Image.SRGBIntent.HasValue() != bSRGB || Image.Gamma.HasValue())
    {
        LOG_ERROR("The PNG is %dx%d, colour type %d, %d bits, %s", Image.Width, Image.Height, static_cast<int32>(Image.ColorType), Image.BitDepth, Image.SRGBIntent.HasValue() ? TEXT("sRGB") : TEXT("not sRGB"));
        return false;
    }

    for (int32 Y = 0; Y < Height; ++Y)
    {
        for (int32 X = 0; X < Width; ++X)
        {
            const uint8* Have     = &Image.Pixels[(static_cast<int64>(Y) * Width + X) * 4];
            const FColor Want     = GetPixel(X, Y);
            const uint8  Wanted[] = { Want.R, Want.G, Want.B, Want.A };
            for (int32 Channel = 0; Channel < 4; ++Channel)
            {
                if (Math::Abs(static_cast<int32>(Have[Channel]) - static_cast<int32>(Wanted[Channel])) > Tolerance)
                {
                    LOG_ERROR("Pixel %d, %d has %d %d %d %d, not %d %d %d %d", X, Y, Have[0], Have[1], Have[2], Have[3], Want.R, Want.G, Want.B, Want.A);
                    return false;
                }
            }
        }
    }

    return true;
}

bool AssetExporter_Test()
{
    TEST_BEGIN();

    FExportProject        Project(TEXT("AssetExporterTests.Scratch"));
    const TArray64<uint8> Payload = { 1, 2, 3, 4 };
    const FAssetRef       Texture = Project.Add(TEXT("Textures/Brick"), EAssetType::Texture, Payload);
    const FAssetRef       Mesh    = Project.Add(TEXT("Meshes/Wall"), EAssetType::Mesh, Payload);
    FAssetRegistry&       Registry = Project.GetRegistry();
    Registry.Rescan();
    TEST_EXPECT(Project.IsValid() && Registry.GetNumAssets() == 2);

    const auto Nothing = [](FAssetExportContext&, FString&) { return true; };

    TEST_SECTION(TEXT("An exporter is found by the asset's type and the extension, whatever its case, the last one registered first"));
    {
        FAssetExporter             Exporter(Registry);
        TSharedPtr<IAssetExporter> First  = MakeSharedPtr<FTestExporter>(EAssetType::Texture, TEXT(".one"), Nothing);
        TSharedPtr<IAssetExporter> Second = MakeSharedPtr<FTestExporter>(EAssetType::Texture, TEXT(".one"), Nothing);
        TSharedPtr<IAssetExporter> Third  = MakeSharedPtr<FTestExporter>(EAssetType::Texture, TEXT(".two"), Nothing);
        TEST_EXPECT(!Exporter.FindExporter(EAssetType::Texture, TEXT(".one")) && Exporter.GetExtensions(EAssetType::Texture).IsEmpty());
        Exporter.RegisterExporter(First);
        TEST_EXPECT(Exporter.FindExporter(EAssetType::Texture, TEXT(".ONE")) == First.Get());
        Exporter.RegisterExporter(Second);
        Exporter.RegisterExporter(Third);
        TEST_EXPECT(Exporter.FindExporter(EAssetType::Texture, TEXT(".one")) == Second.Get() && Exporter.FindExporter(EAssetType::Texture, TEXT(".two")) == Third.Get());
        TEST_EXPECT(!Exporter.FindExporter(EAssetType::Mesh, TEXT(".one")) && !Exporter.FindExporter(EAssetType::Texture, TEXT(".three")));

        const TArray<FString> Extensions = Exporter.GetExtensions(EAssetType::Texture);
        TEST_EXPECT(Extensions.Size() == 2 && Extensions[0] == TEXT(".one") && Extensions[1] == TEXT(".two") && Exporter.GetExtensions(EAssetType::Mesh).IsEmpty());
        Exporter.UnregisterExporter(Second);
        TEST_EXPECT(Exporter.FindExporter(EAssetType::Texture, TEXT(".one")) == First.Get());

        TEST_EXPECT(IsRefused(Exporter.Export(TEXT("/Project/Textures/Gone.dxrasset"), Project.GetFile(TEXT("a.one"))), EAssetExportError::AssetMissing, TEXT("no asset '/Project/Textures/Gone.dxrasset'")));
        TEST_EXPECT(IsRefused(Exporter.Export(Texture.GetPath(), Project.GetFile(TEXT("a.png"))), EAssetExportError::NoExporter, TEXT("of type Texture, which can be exported to '.one' and '.two', not to")));
        TEST_EXPECT(IsRefused(Exporter.Export(Mesh.GetPath(), Project.GetFile(TEXT("a.one"))), EAssetExportError::NoExporter, TEXT("of type Mesh, which can't be exported")));
    }

    TEST_SECTION(TEXT("Every file is put in place together, in the order named, in directories made for them, and one that exists only when it's to be replaced"));
    {
        TArray<FString> Staged;
        FAssetExporter  Exporter(Registry);
        Exporter.RegisterExporter(MakeSharedPtr<FTestExporter>(EAssetType::Texture, TEXT(".out"), [&](FAssetExportContext& Context, FString& OutError)
        {
            Staged.Clear();
            for (const FString& Name : { Context.GetFilename(), File::GetDirectoryOf(Context.GetFilename()) + TEXT("/Parts/part.bin") })
            {
                FString StagedFile;
                if (!Context.StageFile(Name, StagedFile, OutError) || FPlatformFile::IsFile(*StagedFile) || !WriteBytes(StagedFile, "new"))
                {
                    return false;
                }

                Staged.Add(StagedFile);
            }

            Context.AddWarning(TEXT("a warning"));
            Context.AddWarning(TEXT("a warning"));
            return !FPlatformFile::IsFile(*(File::GetDirectoryOf(Context.GetFilename()) + TEXT("/Parts/part.bin"))) || HasBytes(File::GetDirectoryOf(Context.GetFilename()) + TEXT("/Parts/part.bin"), "old");
        }));

        const FString            Main   = Project.GetFile(TEXT("Out/Deep/main.out"));
        const FString            Part   = Project.GetFile(TEXT("Out/Deep/Parts/part.bin"));
        const FAssetExportResult Result = Exporter.Export(Texture.GetPath(), Main);
        TEST_EXPECT(IsExported(Result, 2) && Result.WrittenFiles[0] == Main && Result.WrittenFiles[1] == Part && Result.Warnings.Size() == 1);
        TEST_EXPECT(HasBytes(Main, "new") && HasBytes(Part, "new") && CountFiles(Project.GetFile(TEXT("Out"))) == 2);

        // The second file exists, so neither is written
        TEST_EXPECT(FPlatformFile::DeleteFile(*Main) && WriteBytes(Part, "old"));
        TEST_EXPECT(IsRefused(Exporter.Export(Texture.GetPath(), Main), EAssetExportError::FileExists, TEXT("part.bin' exists already")));
        TEST_EXPECT(HasBytes(Part, "old") && CountFiles(Project.GetFile(TEXT("Out"))) == 1);

        FAssetExportOptions Replace;
        Replace.bReplaceExisting = true;
        TEST_EXPECT(IsExported(Exporter.Export(Texture.GetPath(), Main, Replace), 2) && HasBytes(Main, "new") && HasBytes(Part, "new") && CountFiles(Project.GetFile(TEXT("Out"))) == 2);

        // A directory by the file's name can't be replaced, nor a directory made where a file is
        TEST_EXPECT(File::CreateDirectoryTree(Project.GetFile(TEXT("Folder.out"))));
        TEST_EXPECT(IsRefused(Exporter.Export(Texture.GetPath(), Project.GetFile(TEXT("Folder.out")), Replace), EAssetExportError::FileExists, TEXT("Folder.out' exists already")));
        TEST_EXPECT(IsRefused(Exporter.Export(Texture.GetPath(), Main + TEXT("/under.out")), EAssetExportError::WriteFailed, TEXT("can't be made")));
        TEST_EXPECT(HasBytes(Main, "new"));
    }

    TEST_SECTION(TEXT("An export that fails leaves nothing behind: no file, no directory made for one, and what it would replace as it was"));
    {
        FAssetExporter Exporter(Registry);
        Exporter.RegisterExporter(MakeSharedPtr<FTestExporter>(EAssetType::Texture, TEXT(".out"), [](FAssetExportContext& Context, FString& OutError)
        {
            FString First;
            FString Second;
            if (Context.StageFile(Context.GetFilename(), First, OutError) && WriteBytes(First, "new") &&
                Context.StageFile(File::GetDirectoryOf(Context.GetFilename()) + TEXT("/More/second.bin"), Second, OutError) && WriteBytes(Second, "new"))
            {
                OutError = TEXT("it wouldn't");
            }

            return false;
        }));

        FAssetExportOptions Replace;
        Replace.bReplaceExisting = true;
        TEST_EXPECT(File::CreateDirectoryTree(Project.GetFile(TEXT("Kept"))) && WriteBytes(Project.GetFile(TEXT("Old/main.out")), "old"));
        TEST_EXPECT(IsRefused(Exporter.Export(Texture.GetPath(), Project.GetFile(TEXT("Kept/Made/Deeper/main.out"))), EAssetExportError::ExportFailed, TEXT("Brick.dxrasset' can't be exported: it wouldn't")));
        TEST_EXPECT(FPlatformFile::IsDirectory(*Project.GetFile(TEXT("Kept"))) && !FPlatformFile::IsDirectory(*Project.GetFile(TEXT("Kept/Made"))));
        TEST_EXPECT(IsRefused(Exporter.Export(Texture.GetPath(), Project.GetFile(TEXT("Old/main.out")), Replace), EAssetExportError::ExportFailed, TEXT("it wouldn't")));
        TEST_EXPECT(HasBytes(Project.GetFile(TEXT("Old/main.out")), "old") && CountFiles(Project.GetFile(TEXT("Old"))) == 1 && !FPlatformFile::IsDirectory(*Project.GetFile(TEXT("Old/More"))));
    }

    TEST_SECTION(TEXT("Files of an export whose last one can't be put in place: what the others replaced is put back, and one that replaced nothing is taken away"));
    {
        FAssetExporter Exporter(Registry);
        Exporter.RegisterExporter(MakeSharedPtr<FTestExporter>(EAssetType::Texture, TEXT(".out"), [](FAssetExportContext& Context, FString& OutError)
        {
            const FString Directory = File::GetDirectoryOf(Context.GetFilename());
            for (const FString& Name : { Context.GetFilename(), Directory + TEXT("/new.bin"), Directory + TEXT("/held.bin") })
            {
                FString StagedFile;
                if (!Context.StageFile(Name, StagedFile, OutError) || !WriteBytes(StagedFile, "new"))
                {
                    return false;
                }
            }

            return true;
        }));

        const FString       Main = Project.GetFile(TEXT("Held/main.out"));
        const FString       New  = Project.GetFile(TEXT("Held/new.bin"));
        const FString       Held = Project.GetFile(TEXT("Held/held.bin"));
        FAssetExportOptions Replace;
        Replace.bReplaceExisting = true;
        TEST_EXPECT(File::CreateDirectoryTree(Project.GetFile(TEXT("Held"))) && WriteBytes(Main, "old") && WriteBytes(Held, "old"));

        // Held open for reading, the last file can be copied but not replaced; held for writing, not even copied
        for (int32 Mode = 0; Mode < 2; ++Mode)
        {
            {
                TFileRef<IPlatformFile>  Hold   = Mode == 0 ? FPlatformFile::OpenForRead(Held) : FPlatformFile::OpenForWrite(Held, false);
                const FAssetExportResult Result = Exporter.Export(Texture.GetPath(), Main, Replace);
                TEST_EXPECT(Hold.IsValid() && IsRefused(Result, EAssetExportError::WriteFailed, TEXT("held.bin' can't be written")) && Result.WrittenFiles.IsEmpty());
            }

            TEST_EXPECT(HasBytes(Main, "old") && HasBytes(Held, "old") && !FPlatformFile::IsFile(*New) && CountFiles(Project.GetFile(TEXT("Held"))) == 2);
        }

        const FAssetExportResult Result = Exporter.Export(Texture.GetPath(), Main, Replace);
        TEST_EXPECT(IsExported(Result, 3) && HasBytes(Main, "new") && HasBytes(New, "new") && HasBytes(Held, "new") && CountFiles(Project.GetFile(TEXT("Held"))) == 3);
    }

    TEST_SECTION(TEXT("A file named and never written fails the export"));
    {
        FAssetExporter Exporter(Registry);
        Exporter.RegisterExporter(MakeSharedPtr<FTestExporter>(EAssetType::Texture, TEXT(".out"), [](FAssetExportContext& Context, FString& OutError)
        {
            FString StagedFile;
            return Context.StageFile(Context.GetFilename(), StagedFile, OutError);
        }));

        TEST_EXPECT(IsRefused(Exporter.Export(Texture.GetPath(), Project.GetFile(TEXT("Never/main.out"))), EAssetExportError::WriteFailed, TEXT("main.out' can't be written")));
        TEST_EXPECT(!FPlatformFile::IsDirectory(*Project.GetFile(TEXT("Never"))));
    }

    TEST_SECTION(TEXT("Settings are read by name, whole numbers in a range and names whatever their case, and one that isn't known is refused"));
    {
        static constexpr const CHAR_T* Known[]  = { TEXT("Mip"), TEXT("Side") };
        static constexpr const CHAR_T* Sides[]  = { TEXT("Left"), TEXT("Right"), TEXT("Both") };
        const FAssetData*              Asset    = Registry.FindByPath(Texture.GetPath());
        const auto                     ReadBoth = [&](const CHAR_T* Text, int32& OutMip, int32& OutSide, FString& OutError)
        {
            FJsonValue Settings;
            Json::Parse(FStringView(Text), Settings);
            FAssetExportContext Context(Registry, *Asset, Project.GetFile(TEXT("a.out")), Settings, false);
            OutMip  = 7;
            OutSide = 8;
            return Context.CheckSettings(TArrayView<const CHAR_T* const>(Known, ARRAY_COUNT(Known)), OutError) && Context.ReadSetting(TEXT("Mip"), 1, 5, OutMip, OutError) &&
                   Context.ReadSetting(TEXT("Side"), TArrayView<const CHAR_T* const>(Sides, ARRAY_COUNT(Sides)), OutSide, OutError);
        };

        int32   Mip  = 0;
        int32   Side = 0;
        FString Error;
        TEST_EXPECT(Asset && ReadBoth(TEXT("{}"), Mip, Side, Error) && Mip == 7 && Side == 8);
        TEST_EXPECT(ReadBoth(TEXT("null"), Mip, Side, Error) && Mip == 7 && Side == 8);
        TEST_EXPECT(ReadBoth(TEXT("{\"Mip\": 1, \"Side\": \"right\"}"), Mip, Side, Error) && Mip == 1 && Side == 1);
        TEST_EXPECT(ReadBoth(TEXT("{\"Mip\": 5, \"Side\": \"BOTH\"}"), Mip, Side, Error) && Mip == 5 && Side == 2);
        for (const CHAR_T* Text : { TEXT("{\"Mip\": 0}"), TEXT("{\"Mip\": 6}"), TEXT("{\"Mip\": 1.5}"), TEXT("{\"Mip\": \"two\"}") })
        {
            TEST_EXPECT(!ReadBoth(Text, Mip, Side, Error) && Error == TEXT("Mip isn't a whole number from 1 to 5"));
        }

        for (const CHAR_T* Text : { TEXT("{\"Side\": \"Up\"}"), TEXT("{\"Side\": 1}"), TEXT("{\"Side\": \"\"}") })
        {
            TEST_EXPECT(!ReadBoth(Text, Mip, Side, Error) && Error == TEXT("Side isn't 'Left', 'Right' or 'Both'"));
        }

        TEST_EXPECT(!ReadBoth(TEXT("{\"Mip\": 1, \"Sied\": \"Left\"}"), Mip, Side, Error) && Error == TEXT("there's no setting 'Sied', only 'Mip' and 'Side'"));

        FJsonValue Settings;
        TEST_EXPECT(Json::Parse(FStringView(TEXT("{\"Mip\": 1}")), Settings));
        FAssetExportContext Context(Registry, *Asset, Project.GetFile(TEXT("a.out")), Settings, false);
        TEST_EXPECT(!Context.CheckSettings(TArrayView<const CHAR_T* const>(), Error) && Error == TEXT("there's no setting 'Mip', as it takes none"));
    }

    TEST_END();
}

bool TextureExporter_Test()
{
    TEST_BEGIN();

    FExportProject Project(TEXT("TextureExporterTests.Scratch"));

    TEST_SECTION(TEXT("A texture's DDS holds its format and every mip as the asset does, byte for byte"));
    {
        struct FFormat
        {
            ETextureFormat Format;
            uint32         DXGI;
            uint32         DXGISRGB;
        };

        static constexpr FFormat Formats[] =
        {
            { ETextureFormat::R8_UNorm, 61, 0 },          { ETextureFormat::R8G8B8A8_UNorm, 28, 29 }, { ETextureFormat::R16G16B16A16_Float, 10, 0 }, { ETextureFormat::BC1_UNorm, 71, 72 },
            { ETextureFormat::BC2_UNorm, 74, 75 },        { ETextureFormat::BC3_UNorm, 77, 78 },      { ETextureFormat::BC4_UNorm, 80, 0 },          { ETextureFormat::BC5_UNorm, 83, 0 },
            { ETextureFormat::BC6H_UF16, 95, 0 },         { ETextureFormat::BC7_UNorm, 98, 99 },
        };

        for (const FFormat& Format : Formats)
        {
            for (int32 Variant = 0; Variant < (Format.DXGISRGB != 0 ? 2 : 1); ++Variant)
            {
                // Mips of 20x12, 10x6 and 5x3, not the whole chain
                const bool              bSRGB  = Variant == 1;
                const FTextureAssetData Noise  = MakeNoise(Format.Format, 20, 12, 3, ETextureUsage::Color, bSRGB);
                const FAssetRef         Asset  = Project.AddTexture(TEXT("Noise"), Noise);
                FDDSFile                File;
                TEST_EXPECT(IsExported(Project.Export(Asset, TEXT("noise.dds"), TEXT("{}"), true), 1) && ReadDDS(Project.GetFile(TEXT("noise.dds")), File));
                TEST_EXPECT(File.Width == 20 && File.Height == 12 && File.NumMips == 3 && File.ArraySize == 1 && !File.bCube && File.Surfaces.Size() == 3);

                // Linear RGBA bytes are in a legacy header, as every reader takes them, by their masks rather than a DXGI format
                const bool bMasks = Format.Format == ETextureFormat::R8G8B8A8_UNorm && !bSRGB && File.Masks.Kind == EDDSMaskKind::RGB && File.Masks.BitCount == 32 && File.Masks.Masks[0] == 0xFFu &&
                                    File.Masks.Masks[1] == 0xFF00u && File.Masks.Masks[2] == 0xFF0000u && File.Masks.Masks[3] == 0xFF000000u;
                TEST_EXPECT(File.Format == (bMasks ? 0u : bSRGB ? Format.DXGISRGB : Format.DXGI) && File.bSRGB == bSRGB && !File.bNormalMap);
                for (int32 Index = 0; Index < 3 && Index < File.Surfaces.Size(); ++Index)
                {
                    const FTextureMip& Mip     = Noise.Mips[Index];
                    const FDDSSurface& Surface = File.Surfaces[Index];
                    TEST_EXPECT(Surface.Width == Mip.Width && Surface.Height == Mip.Height && Surface.SlicePitch == Mip.Data.Size());
                    TEST_EXPECT(Surface.SlicePitch == Mip.Data.Size() && Memory::Memcmp(File.Data.Data() + Surface.Offset, Mip.Data.Data(), static_cast<uint64>(Mip.Data.Size())) == 0);
                }
            }
        }

        // Two channels of a normal map, marked as one
        FDDSFile        File;
        const FAssetRef Normal = Project.AddTexture(TEXT("Normal"), MakeNoise(ETextureFormat::BC5_UNorm, 16, 16, 5, ETextureUsage::Normal));
        TEST_EXPECT(IsExported(Project.Export(Normal, TEXT("normal.dds")), 1) && ReadDDS(Project.GetFile(TEXT("normal.dds")), File) && File.bNormalMap && File.NumMips == 5);
        TEST_EXPECT(IsRefused(Project.Export(Normal, TEXT("mip.dds"), TEXT("{\"Mip\": 1}")), EAssetExportError::ExportFailed, TEXT("there's no setting 'Mip', as it takes none")));
    }

    TEST_SECTION(TEXT("A mip that isn't half of the one before, which a DDS can't say, is refused"));
    {
        FTextureAssetData Odd = MakeNoise(ETextureFormat::R8_UNorm, 8, 8, 2);
        Odd.Mips[1] = MakeNoise(ETextureFormat::R8_UNorm, 8, 4, 1).Mips[0];
        const FAssetRef Asset = Project.AddTexture(TEXT("Odd"), Odd);
        TEST_EXPECT(IsRefused(Project.Export(Asset, TEXT("odd.dds")), EAssetExportError::ExportFailed, TEXT("not half of the one before")));
        TEST_EXPECT(!FPlatformFile::IsFile(*Project.GetFile(TEXT("odd.dds"))));
    }

    TEST_SECTION(TEXT("A PNG has the channels the texture has: grey, colour, or colour with alpha where any of it is clear, and says it's sRGB when it is"));
    {
        FPNGImage               Image;
        const FTextureAssetData Grey = MakeNoise(ETextureFormat::R8_UNorm, 7, 5, 1);
        TEST_EXPECT(IsExported(Project.Export(Project.AddTexture(TEXT("Grey"), Grey), TEXT("grey.png")), 1) && ReadPNG(Project.GetFile(TEXT("grey.png")), Image));
        TEST_EXPECT(IsImage(Image, 7, 5, EPNGColorType::Grey, false, [&](int32 X, int32 Y) { const uint8 Value = Grey.Mips[0].Data[Y * 7 + X]; return FColor(Value, Value, Value, 255); }));

        const FTextureAssetData Clear    = MakeNoise(ETextureFormat::R8G8B8A8_UNorm, 9, 6, 2, ETextureUsage::Color, true);
        const FAssetRef         ClearRef = Project.AddTexture(TEXT("Clear"), Clear);
        for (int32 Mip = 0; Mip < 2; ++Mip)
        {
            const int32 Width = Clear.Mips[Mip].Width;
            TEST_EXPECT(IsExported(Project.Export(ClearRef, TEXT("clear.png"), Mip == 0 ? TEXT("{}") : TEXT("{\"Mip\": 1}"), true), 1) && ReadPNG(Project.GetFile(TEXT("clear.png")), Image));
            TEST_EXPECT(IsImage(Image, Width, Clear.Mips[Mip].Height, EPNGColorType::RGBA, true, [&](int32 X, int32 Y)
            {
                const uint8* Pixel = &Clear.Mips[Mip].Data[(Y * Width + X) * 4];
                return FColor(Pixel[0], Pixel[1], Pixel[2], Pixel[3]);
            }));
        }

        TEST_EXPECT(IsRefused(Project.Export(ClearRef, TEXT("none.png"), TEXT("{\"Mip\": 2}")), EAssetExportError::ExportFailed, TEXT("Mip isn't a whole number from 0 to 1")));
        TEST_EXPECT(IsRefused(Project.Export(ClearRef, TEXT("none.png"), TEXT("{\"Face\": 1}")), EAssetExportError::ExportFailed, TEXT("there's no setting 'Face', only 'Mip'")));

        const auto GetOpaque = [](int32 X, int32 Y) { return FColor(static_cast<uint8>(X * 20), static_cast<uint8>(Y * 30), static_cast<uint8>(X * Y), 255); };
        TEST_EXPECT(IsExported(Project.Export(Project.AddTexture(TEXT("Opaque"), MakeImage(6, 4, false, GetOpaque)), TEXT("opaque.png")), 1) && ReadPNG(Project.GetFile(TEXT("opaque.png")), Image));
        TEST_EXPECT(IsImage(Image, 6, 4, EPNGColorType::RGB, false, GetOpaque));

        // Clear in the last pixel alone
        const auto GetNearlyOpaque = [&](int32 X, int32 Y) { const FColor Color = GetOpaque(X, Y); return FColor(Color.R, Color.G, Color.B, X == 5 && Y == 3 ? uint8(254) : uint8(255)); };
        TEST_EXPECT(IsExported(Project.Export(Project.AddTexture(TEXT("Nearly"), MakeImage(6, 4, false, GetNearlyOpaque)), TEXT("nearly.png")), 1) && ReadPNG(Project.GetFile(TEXT("nearly.png")), Image));
        TEST_EXPECT(IsImage(Image, 6, 4, EPNGColorType::RGBA, false, GetNearlyOpaque));
    }

    TEST_SECTION(TEXT("A PNG of a block-compressed texture has the pixels its blocks decode to, every row of one taller than is decoded at once"));
    {
        for (const ETextureFormat Format : { ETextureFormat::BC1_UNorm, ETextureFormat::BC3_UNorm, ETextureFormat::BC4_UNorm, ETextureFormat::BC5_UNorm, ETextureFormat::BC7_UNorm })
        {
            const ETextureUsage     Usage = Format == ETextureFormat::BC5_UNorm ? ETextureUsage::Mask : ETextureUsage::Color;
            const FTextureAssetData Noise = MakeNoise(Format, 14, 150, 1, Usage);

            FDDSFile File;
            FString  Error;
            File.Width  = 14;
            File.Height = 150;
            File.Format = TextureExport::GetDXGIFormat(Format, false);
            TEST_EXPECT(DDS::LayOutSurfaces(File, Error) && File.Data.Size() == Noise.Mips[0].Data.Size());
            File.Data = Noise.Mips[0].Data;

            TArray64<float> Colors;
            TEST_EXPECT(DDS::DecodeSurface(File, 0, Colors, Error));

            FPNGImage           Image;
            const EPNGColorType ColorType = Format == ETextureFormat::BC4_UNorm ? EPNGColorType::Grey : Format == ETextureFormat::BC5_UNorm ? EPNGColorType::RGB : EPNGColorType::RGBA;
            TEST_EXPECT(IsExported(Project.Export(Project.AddTexture(TEXT("Blocks"), Noise), TEXT("blocks.png"), TEXT("{}"), true), 1) && ReadPNG(Project.GetFile(TEXT("blocks.png")), Image));
            TEST_EXPECT(IsImage(Image, 14, 150, ColorType, false, [&](int32 X, int32 Y)
            {
                const float* Color = &Colors[(static_cast<int64>(Y) * 14 + X) * 4];
                return ColorType == EPNGColorType::Grey ? FColor(ToByte(Color[0]), ToByte(Color[0]), ToByte(Color[0]), 255) : FColor(ToByte(Color[0]), ToByte(Color[1]), ToByte(Color[2]), ToByte(Color[3]));
            }));
        }
    }

    TEST_SECTION(TEXT("A normal map of two channels gets its blue back, and one steeper than a unit vector none"));
    {
        // Each block a flat colour: the BC4 halves' first end, and indices of 0
        FTextureAssetData Normal = MakeNoise(ETextureFormat::BC5_UNorm, 8, 4, 1, ETextureUsage::Normal);
        Memory::Memzero(Normal.Mips[0].Data.Data(), static_cast<uint64>(Normal.Mips[0].Data.Size()));
        Normal.Mips[0].Data[0]  = 204;
        Normal.Mips[0].Data[8]  = 128;
        Normal.Mips[0].Data[16] = 255;
        Normal.Mips[0].Data[24] = 255;

        FPNGImage   Image;
        const float X    = 204.0f / 255.0f * 2.0f - 1.0f;
        const float Y    = 128.0f / 255.0f * 2.0f - 1.0f;
        const uint8 Blue = ToByte(std::sqrt(1.0f - X * X - Y * Y) * 0.5f + 0.5f);
        TEST_EXPECT(IsExported(Project.Export(Project.AddTexture(TEXT("Bent"), Normal), TEXT("bent.png")), 1) && ReadPNG(Project.GetFile(TEXT("bent.png")), Image));
        TEST_EXPECT(IsImage(Image, 8, 4, EPNGColorType::RGB, false, [&](int32 PixelX, int32) { return PixelX < 4 ? FColor(204, 128, Blue, 255) : FColor(255, 255, 128, 255); }));
    }

    TEST_SECTION(TEXT("High dynamic range colour is a 16-bit sRGB PNG clipped at white, with a warning that says how much is"));
    {
        const float         NaN    = std::numeric_limits<float>::quiet_NaN();
        const TArray<float> Values = { 0.0f, 0.5f, 1.0f, 1.0f, 0.001f, 0.25f, 2.0f, 0.0f, -1.0f, NaN, 0.75f, 1.0f, 100.0f, 0.125f, 1.5f, 1.0f };
        const FAssetRef     Asset  = Project.AddTexture(TEXT("Bright"), MakeHalves(2, 2, Values));

        FPNGImage                Image;
        const FAssetExportResult Result = Project.Export(Asset, TEXT("bright.png"));
        TEST_EXPECT(IsExported(Result, 1) && Result.Warnings.Size() == 1 && HasWarning(Result, TEXT("50.00% of the image is brighter than a PNG can hold")) && ReadPNG(Project.GetFile(TEXT("bright.png")), Image));
        TEST_EXPECT(Image.Width == 2 && Image.Height == 2 && Image.BitDepth == 16 && Image.ColorType == EPNGColorType::RGB && Image.SRGBIntent.HasValue() && Image.Samples.Size() == 16);
        for (int32 Index = 0; Index < 16 && Image.Samples.Size() == 16; ++Index)
        {
            const float Linear = FFloat16(Values[Index]).GetFloat();
            const int32 Want   = Index % 4 == 3 ? 65535 : Linear > 0.0f ? static_cast<int32>(std::lround(FSourceVertex::EncodeSRGB(Linear) * 65535.0f)) : 0;
            TEST_EXPECT(Math::Abs(static_cast<int32>(Image.Samples[Index]) - Want) <= 1);
        }

        const FAssetExportResult Dim = Project.Export(Project.AddTexture(TEXT("Dim"), MakeHalves(1, 1, { 1.0f, 0.5f, 0.0f, 1.0f })), TEXT("dim.png"));
        TEST_EXPECT(IsExported(Dim, 1) && Dim.Warnings.IsEmpty());
    }

    TEST_SECTION(TEXT("An environment exports one of its cube maps to a DDS, each face's mips in turn, or one face of a mip to a PNG"));
    {
        FEnvironmentAssetData Environment;
        FEnvironmentCube*     Cubes[] = { &Environment.Sky, &Environment.Specular, &Environment.Diffuse };
        for (int32 Cube = 0; Cube < 3; ++Cube)
        {
            Cubes[Cube]->Format = Cube == 0 ? ETextureFormat::BC6H_UF16 : ETextureFormat::R16G16B16A16_Float;
            for (int32 Mip = 0; Mip < 3 - Cube; ++Mip)
            {
                // Each face a value of its own from 0 to 1, so any two mixed up show
                FTextureMip& Added = Cubes[Cube]->Mips.Emplace();
                Added.Width  = 8 >> Mip;
                Added.Height = 8 >> Mip;
                for (int32 Face = 0; Face < EnvironmentAssets::NumCubeFaces; ++Face)
                {
                    TArray<float> Values;
                    Values.Reset(Added.Width * Added.Height * 4, 0.1f + 0.1f * static_cast<float>(Face) + 0.25f * static_cast<float>(Mip) + 0.03f * static_cast<float>(Cube));
                    const FTextureMip Pixels = Cube == 0 ? MakeNoise(ETextureFormat::BC6H_UF16, Added.Width, Added.Height, 1).Mips[0] : MakeHalves(Added.Width, Added.Height, Values).Mips[0];
                    Added.Data.Append(Pixels.Data);
                    Added.Data.Last() = Cube == 0 ? static_cast<uint8>(Face * 16 + Mip) : Added.Data.Last();
                }
            }
        }

        TArray64<uint8> Payload;
        EnvironmentAssets::Write(Environment, Payload);
        const FAssetRef Asset      = Project.Add(TEXT("Sky"), EAssetType::Environment, Payload);
        const CHAR_T*   Settings[] = { TEXT("{}"), TEXT("{\"Cube\": \"Specular\"}"), TEXT("{\"Cube\": \"diffuse\"}") };
        for (int32 Cube = 0; Cube < 3; ++Cube)
        {
            FDDSFile File;
            TEST_EXPECT(IsExported(Project.Export(Asset, TEXT("sky.dds"), Settings[Cube], true), 1) && ReadDDS(Project.GetFile(TEXT("sky.dds")), File));
            TEST_EXPECT(File.bCube && File.ArraySize == 1 && File.Width == 8 && File.NumMips == 3 - Cube && File.Format == (Cube == 0 ? 95u : 10u) && File.Surfaces.Size() == 6 * (3 - Cube));
            for (int32 Face = 0; Face < 6 && File.Surfaces.Size() == 6 * (3 - Cube); ++Face)
            {
                for (int32 Mip = 0; Mip < 3 - Cube; ++Mip)
                {
                    const FDDSSurface& Surface = File.Surfaces[DDS::GetSurfaceIndex(File, Face, Mip)];
                    const FTextureMip& Source  = Cubes[Cube]->Mips[Mip];
                    const int64        Size    = Source.Data.Size() / 6;
                    TEST_EXPECT(Surface.SlicePitch == Size && Memory::Memcmp(File.Data.Data() + Surface.Offset, Source.Data.Data() + Size * Face, static_cast<uint64>(Size)) == 0);
                }
            }
        }

        FPNGImage Image;
        TEST_EXPECT(IsExported(Project.Export(Asset, TEXT("face.png"), TEXT("{\"Cube\": \"Specular\", \"Face\": \"NegativeY\", \"Mip\": 1}")), 1) && ReadPNG(Project.GetFile(TEXT("face.png")), Image));
        const int32 Want = static_cast<int32>(std::lround(FSourceVertex::EncodeSRGB(FFloat16(0.1f + 0.3f + 0.25f + 0.03f).GetFloat()) * 65535.0f));
        TEST_EXPECT(Image.Width == 4 && Image.Height == 4 && Image.BitDepth == 16 && Image.Samples.Size() == 64 && Math::Abs(static_cast<int32>(Image.Samples[0]) - Want) <= 1 &&
                    Math::Abs(static_cast<int32>(Image.Samples[62]) - Want) <= 1);

        TEST_EXPECT(IsRefused(Project.Export(Asset, TEXT("no.png"), TEXT("{\"Mip\": 3}")), EAssetExportError::ExportFailed, TEXT("Mip isn't a whole number from 0 to 2")));
        TEST_EXPECT(IsRefused(Project.Export(Asset, TEXT("no.png"), TEXT("{\"Face\": \"Up\"}")), EAssetExportError::ExportFailed, TEXT("Face isn't 'PositiveX', 'NegativeX'")));
        TEST_EXPECT(IsRefused(Project.Export(Asset, TEXT("no.dds"), TEXT("{\"Face\": \"PositiveX\"}")), EAssetExportError::ExportFailed, TEXT("there's no setting 'Face', only 'Cube'")));

        // A mip a texel short of half fills as many blocks, so only its size tells
        Environment.Sky.Mips[1].Width = 3;
        EnvironmentAssets::Write(Environment, Payload);
        const FAssetRef Odd = Project.Add(TEXT("OddSky"), EAssetType::Environment, Payload);
        TEST_EXPECT(IsRefused(Project.Export(Odd, TEXT("odd.dds")), EAssetExportError::ExportFailed, TEXT("its mip 1 is 3x3, not half of the one before")));
    }

    TEST_SECTION(TEXT("An asset whose data can't be read is refused, and types without an exporter are"));
    {
        const TArray64<uint8> Garbage = { 1, 2, 3 };
        TEST_EXPECT(IsRefused(Project.Export(Project.Add(TEXT("Broken"), EAssetType::Texture, Garbage), TEXT("Broken/broken.png")), EAssetExportError::ExportFailed, TEXT("Broken.dxrasset' can't be exported: ")));
        TEST_EXPECT(IsRefused(Project.Export(Project.Add(TEXT("BrokenSky"), EAssetType::Environment, Garbage), TEXT("Broken/sky.dds")), EAssetExportError::ExportFailed, TEXT("BrokenSky.dxrasset' can't be exported: ")));
        TEST_EXPECT(IsRefused(Project.Export(Project.Add(TEXT("Cloud"), EAssetType::Volume, Garbage), TEXT("cloud.dds")), EAssetExportError::NoExporter, TEXT("can't be exported")));
        TEST_EXPECT(!FPlatformFile::IsDirectory(*Project.GetFile(TEXT("Broken"))));
    }

    TEST_EXPECT(Project.IsValid());
    TEST_END();
}

// A triangle as the round trip has to keep it: each corner's position, packed normal, coordinates and colour, bit for bit, the smallest
// corner first, and the name its material has
struct FTriangleKey
{
    static constexpr int32 WordsPerCorner = 8;

    bool operator<(const FTriangleKey& Other) const
    {
        for (int32 Index = 0; Index < ARRAY_COUNT(Words); ++Index)
        {
            if (Words[Index] != Other.Words[Index])
            {
                return Words[Index] < Other.Words[Index];
            }
        }

        return false;
    }

    bool operator==(const FTriangleKey& Other) const
    {
        return Memory::Memcmp(Words, Other.Words, sizeof(Words)) == 0;
    }

    uint32 Words[WordsPerCorner * 3 + 1];
};

static TArray<FTriangleKey> MakeTriangleKeys(const FMeshAssetData& Mesh, const TArray<FString>& SlotNames, const TArray<FString>& KnownNames)
{
    TArray<FSourceVertex> Vertices;
    Mesh.Mesh.UnpackVertexStreams(Vertices);

    TArray<FTriangleKey> Keys;
    for (const FSubMesh& SubMesh : Mesh.Mesh.SubMeshes)
    {
        for (uint32 First = SubMesh.StartIndex; First < SubMesh.StartIndex + SubMesh.IndexCount; First += 3)
        {
            uint32 Corners[3][FTriangleKey::WordsPerCorner];
            int32  Smallest = 0;
            for (int32 Corner = 0; Corner < 3; ++Corner)
            {
                const FSourceVertex& Vertex  = Vertices[Mesh.Mesh.Indices[First + Corner]];
                const FRGBA16Snorm   Normal  = FRGBA16Snorm(Vertex.Normal);
                const uint32         Words[] = { GetWeldBits(Vertex.Position.X), GetWeldBits(Vertex.Position.Y), GetWeldBits(Vertex.Position.Z),
                                                 static_cast<uint32>(static_cast<uint16>(Normal.R)) << 16 | static_cast<uint16>(Normal.G), static_cast<uint32>(static_cast<uint16>(Normal.B)),
                                                 GetWeldBits(Vertex.TexCoord.X), GetWeldBits(Vertex.TexCoord.Y), Vertex.Color.ToPackedRGBA() };
                Memory::Memcpy(Corners[Corner], Words, sizeof(Words));
                Smallest = Memory::Memcmp(Corners[Corner], Corners[Smallest], sizeof(Words)) < 0 ? Corner : Smallest;
            }

            FTriangleKey& Key = Keys.Emplace();
            for (int32 Corner = 0; Corner < 3; ++Corner)
            {
                Memory::Memcpy(Key.Words + Corner * FTriangleKey::WordsPerCorner, Corners[(Smallest + Corner) % 3], sizeof(Corners[0]));
            }

            Key.Words[FTriangleKey::WordsPerCorner * 3] = static_cast<uint32>(SubMesh.MaterialIndex < 0 ? -1 : KnownNames.Find(SlotNames[SubMesh.MaterialIndex]));
        }
    }

    Keys.Sort();
    return Keys;
}

// A mesh of a triangle for each material, in its slot, facing along z
static FMeshAssetData MakeSlots(const TArray<FMeshAssetSlot>& Slots)
{
    FMeshAssetData Mesh;
    Mesh.MaterialSlots         = Slots;
    Mesh.Mesh.VertexAttributes = EMeshVertexAttributes::Position | EMeshVertexAttributes::TangentBasis | EMeshVertexAttributes::TexCoord0;
    for (int32 Slot = 0; Slot < Slots.Size(); ++Slot)
    {
        const float    Offset     = static_cast<float>(Slot) * 2.0f;
        const FVector3 Normal     = FVector3(0.0f, 0.0f, -1.0f);
        const FVector3 Tangent    = FVector3(1.0f, 0.0f, 0.0f);
        const uint32   FirstIndex = static_cast<uint32>(Slot) * 3;
        Mesh.Mesh.Vertices.Emplace(FVector3(Offset, 0.0f, 0.0f), Normal, Tangent, FVector2(0.0f, 1.0f));
        Mesh.Mesh.Vertices.Emplace(FVector3(Offset, 1.0f, 0.0f), Normal, Tangent, FVector2(0.0f, 0.0f));
        Mesh.Mesh.Vertices.Emplace(FVector3(Offset + 1.0f, 0.0f, 0.0f), Normal, Tangent, FVector2(1.0f, 1.0f));
        Mesh.Mesh.Indices.Append({ FirstIndex, FirstIndex + 1, FirstIndex + 2 });

        FSubMesh& SubMesh = Mesh.Mesh.SubMeshes.Emplace();
        SubMesh.BaseVertex    = FirstIndex;
        SubMesh.VertexCount   = 3;
        SubMesh.StartIndex    = FirstIndex;
        SubMesh.IndexCount    = 3;
        SubMesh.MaterialIndex = Slot;
    }

    return Mesh;
}

static const FOBJMaterial* FindMaterial(const TArray<FOBJMaterial>& Materials, const CHAR_T* Name)
{
    for (const FOBJMaterial& Material : Materials)
    {
        if (Material.Name == Name)
        {
            return &Material;
        }
    }

    return nullptr;
}

static bool HasMap(const FOBJMaterial* Material, const CHAR_T* Statement, const CHAR_T* Path)
{
    const FOBJTextureMap* Map = Material ? Material->FindMap(Statement) : nullptr;
    if (!Map || Map->Path != Path)
    {
        LOG_ERROR("%s is '%s', not '%s'", Statement, Map ? *Map->Path : TEXT("missing"), Path);
        return false;
    }

    return true;
}

static bool IsNear(double Value, double Expected)
{
    return std::fabs(Value - Expected) < 1.0e-6;
}

static bool HasColor(const TOptional<FOBJColor>& Color, double Red, double Green, double Blue)
{
    return Color.HasValue() && IsNear(Color.GetValue().Red, Red) && IsNear(Color.GetValue().Green, Green) && IsNear(Color.GetValue().Blue, Blue);
}

bool MeshExporter_Test()
{
    TEST_BEGIN();

    FExportProject Project(TEXT("MeshExporterTests.Scratch"));

    TEST_SECTION(TEXT("Unpacked vertex streams pack to the same bytes, whichever attributes there are, and those left out have the defaults"));
    {
        FRandom Random(29);
        for (uint16 Bits = 1; Bits <= UnderlyingTypeValue(MESH_VERTEX_ATTRIBUTES_ALL); Bits += 2)
        {
            FMeshData Mesh;
            Mesh.VertexAttributes = static_cast<EMeshVertexAttributes>(Bits);
            for (int32 Index = 0; Index < 50; ++Index)
            {
                FSourceVertex& Vertex = Mesh.Vertices.Emplace();
                Vertex.Position    = FVector3(Random.RandFloat(-10.0f, 10.0f), Random.RandFloat(-10.0f, 10.0f), Random.RandFloat(-10.0f, 10.0f));
                Vertex.Normal      = FVector3(Random.RandFloat(-1.0f, 1.0f), Random.RandFloat(-1.0f, 1.0f), Random.RandFloat(-1.0f, 1.0f));
                Vertex.Tangent     = FVector3(Random.RandFloat(-1.0f, 1.0f), Random.RandFloat(-1.0f, 1.0f), Random.RandFloat(-1.0f, 1.0f));
                Vertex.TangentSign = Index % 2 == 0 ? 1.0f : -1.0f;
                Vertex.TexCoord    = FVector2(Random.RandFloat(-3.0f, 3.0f), Random.RandFloat(-3.0f, 3.0f));
                Vertex.Color       = FColor(static_cast<uint8>(Index), static_cast<uint8>(Index * 2), static_cast<uint8>(Index * 3), static_cast<uint8>(Index * 4));
            }

            FMeshData Again;
            Again.VertexAttributes = Mesh.VertexAttributes;
            Mesh.PackedVertexCount = Mesh.Vertices.Size();
            TEST_EXPECT(Mesh.PackVertexStreams(Mesh.PackedStreams));
            Mesh.UnpackVertexStreams(Again.Vertices);
            TEST_EXPECT(Again.Vertices.Size() == 50 && Again.PackVertexStreams(Again.PackedStreams));
            for (int32 Stream = 0; Stream < MESH_MAX_STREAMS; ++Stream)
            {
                TEST_EXPECT(Again.PackedStreams[Stream] == Mesh.PackedStreams[Stream]);
            }

            const FSourceVertex Default;
            const FSourceVertex& First = Again.Vertices[1];
            TEST_EXPECT(Mesh.HasVertexColors() || First.Color.ToPackedRGBA() == Default.Color.ToPackedRGBA());
            TEST_EXPECT(IsEnumFlagSet(Mesh.VertexAttributes, EMeshVertexAttributes::TexCoord0) || (First.TexCoord.X == 0.0f && First.TexCoord.Y == 0.0f));
            TEST_EXPECT(IsEnumFlagSet(Mesh.VertexAttributes, EMeshVertexAttributes::TangentBasis) || (First.TangentSign == 1.0f && First.Normal.GetLength() == 0.0f));
        }
    }

    TEST_SECTION(TEXT("A mesh exported to OBJ and imported again has the same triangles, bit for bit, in the same materials: positions, packed normals, coordinates and colours"));
    {
        FRandom        Random(328);
        FMeshAssetData Mesh;
        Mesh.Mesh.VertexAttributes = MESH_VERTEX_ATTRIBUTES_ALL;
        for (int32 Index = 0; Index < 90; ++Index)
        {
            // Every direction a normal can have, along the axes too, and coordinates of which 1 - v is exact
            FVector3 Normal = FVector3(Random.RandFloat(-1.0f, 1.0f), Random.RandFloat(-1.0f, 1.0f), Random.RandFloat(-1.0f, 1.0f));
            Normal = Index < 6 ? FVector3(Index / 2 == 0 ? 1.0f : 0.0f, Index / 2 == 1 ? 1.0f : 0.0f, Index / 2 == 2 ? 1.0f : 0.0f) * (Index % 2 == 0 ? 1.0f : -1.0f) : Normal;
            Normal.Normalize();

            FSourceVertex& Vertex = Mesh.Mesh.Vertices.Emplace();
            Vertex.Position = FVector3(Random.RandFloat(-1000.0f, 1000.0f), Random.RandFloat(-1.0f, 1.0f), Index % 7 == 0 ? 0.0f : Random.RandFloat(-0.001f, 0.001f));
            Vertex.Normal   = Normal;
            Vertex.Tangent  = FVector3(1.0f, 0.0f, 0.0f);
            Vertex.TexCoord = FVector2(Random.RandFloat(-4.0f, 4.0f), static_cast<float>(Random.RandInt(-(1 << 20), 1 << 21)) / static_cast<float>(1 << 20));
            Vertex.Color    = FColor(static_cast<uint8>(Random.RandInt(0, 255)), static_cast<uint8>(Random.RandInt(0, 255)), static_cast<uint8>(Random.RandInt(0, 255)), static_cast<uint8>(Random.RandInt(0, 255)));
        }

        // Four submeshes, the second in no slot, sharing vertices, and two slots by one name
        FMaterialAssetData Plain;
        Plain.Info.AmbientOcclusion = 1.0f;
        Mesh.MaterialSlots.Add(FMeshAssetSlot{ TEXT("Painted Wood"), Project.AddMaterial(TEXT("Wood"), Plain) });
        Mesh.MaterialSlots.Add(FMeshAssetSlot{ TEXT("Painted Wood"), Project.AddMaterial(TEXT("Wood2"), Plain) });
        Mesh.MaterialSlots.Add(FMeshAssetSlot{ FString(), Project.AddMaterial(TEXT("Nameless"), Plain) });
        const int32 SubMeshSlots[] = { 1, -1, 2, 0 };
        for (int32 Index = 0; Index < 4; ++Index)
        {
            FSubMesh& SubMesh = Mesh.Mesh.SubMeshes.Emplace();
            SubMesh.VertexCount   = 90;
            SubMesh.StartIndex    = static_cast<uint32>(Mesh.Mesh.Indices.Size());
            SubMesh.IndexCount    = 30;
            SubMesh.MaterialIndex = SubMeshSlots[Index];
            for (int32 Triangle = 0; Triangle < 10; ++Triangle)
            {
                const uint32 First = static_cast<uint32>(Random.RandInt(0, 29));
                Mesh.Mesh.Indices.Append({ First, First + 30 + static_cast<uint32>(Random.RandInt(0, 29)), 60 + static_cast<uint32>(Random.RandInt(0, 29)) });
            }
        }

        FAssetExportResult Result = Project.Export(Project.AddMesh(TEXT("Shapes"), Mesh), TEXT("My Exports/My Shapes.obj"));
        TEST_EXPECT(IsExported(Result, 2) && Result.Warnings.IsEmpty() && Result.WrittenFiles[1] == Project.GetFile(TEXT("My Exports/My_Shapes.mtl")));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter                   Importer(Project.GetMounts());
        Importer.RegisterFactory(TextureFactory);
        Importer.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(TextureFactory));
        const FAssetImportResult Imported = Importer.ImportFile(Project.GetFile(TEXT("My Exports/My Shapes.obj")), TEXT("/Project/Again"));
        TEST_EXPECT(Imported.Error == EAssetImportError::None && Imported.Warnings.IsEmpty());

        FString          Error;
        TArray64<uint8>  Payload;
        TArray64<uint8>  Written;
        FAssetFileReader Reader;
        FMeshAssetData   Source;
        FMeshAssetData   Again;
        TEST_EXPECT(MeshAssets::Write(Mesh, Written, Error) && MeshAssets::Read(Written, Source, Error));
        TEST_EXPECT(Reader.Open(Project.GetFile(TEXT("Content/Again/Meshes/Shapes.dxrasset")), Error) && Reader.ReadChunk(AssetChunk::Data, Payload, Error) && MeshAssets::Read(Payload, Again, Error));

        TArray<FString> Names;
        for (const FMeshAssetSlot& Slot : Again.MaterialSlots)
        {
            Names.Add(Slot.Name);
        }

        const TArray<FString>      Expected  = { FString(TEXT("Painted_Wood")), FString(TEXT("Painted_Wood_2")), FString(TEXT("Material_2")) };
        const TArray<FTriangleKey> Want      = MakeTriangleKeys(Source, Expected, Expected);
        const TArray<FTriangleKey> Have      = MakeTriangleKeys(Again, Names, Expected);
        int32                      Different = Have.Size() == Want.Size() ? 0 : -1;
        for (int32 Index = 0; Different >= 0 && Index < Want.Size(); ++Index)
        {
            Different += Have[Index] == Want[Index] ? 0 : 1;
        }

        TEST_EXPECT(Want.Size() == 40 && Again.Mesh.HasVertexColors());
        TEST_EXPECT_EQ(Different, 0);
    }

    TEST_SECTION(TEXT("Only what the mesh has is written: no normals, coordinates, colours or library without them, each once however many vertices share it"));
    {
        FMeshAssetData Mesh;
        Mesh.Mesh.VertexAttributes = EMeshVertexAttributes::Position;
        for (const FVector3& Position : { FVector3(0.0f, 0.0f, 0.0f), FVector3(1.0f, 0.0f, 2.0f), FVector3(0.0f, 1.0f, -3.0f), FVector3(0.0f, 0.0f, 0.0f) })
        {
            Mesh.Mesh.Vertices.Emplace().Position = Position;
        }

        Mesh.Mesh.Indices = { 0, 1, 2, 3, 2, 1 };
        TEST_EXPECT(IsExported(Project.Export(Project.AddMesh(TEXT("Bare"), Mesh), TEXT("bare.obj")), 1));
        TEST_EXPECT(HasBytes(Project.GetFile(TEXT("bare.obj")), "# DXR-Engine\nv 0 0 0\nv 1 0 -2\nv 0 1 3\no Bare\nf 1 3 2\nf 1 2 3\n"));
        TEST_EXPECT(IsRefused(Project.Export(Project.AddMesh(TEXT("Bare"), Mesh), TEXT("bare2.obj"), TEXT("{\"Mip\": 1}")), EAssetExportError::ExportFailed, TEXT("there's no setting 'Mip', as it takes none")));
    }

    // The textures the materials below share: colour with alpha, and masks whose channels all differ
    const auto GetBase = [](int32 X, int32 Y) { return FColor(static_cast<uint8>(X * 30 + 10), static_cast<uint8>(255 - Y * 40), static_cast<uint8>(X * 16 + Y), static_cast<uint8>(X * 17 + Y * 19)); };
    const auto GetMask = [](int32 X, int32 Y) { return FColor(static_cast<uint8>(X * 31), static_cast<uint8>(Y * 60 + X), static_cast<uint8>(200 - X * 20), static_cast<uint8>(X * Y * 5)); };
    const auto GetBump = [](int32 X, int32 Y) { return FColor(static_cast<uint8>(100 + X), static_cast<uint8>(90 + Y * 5), static_cast<uint8>(240 + X), 255); };
    const FAssetRef Base   = Project.AddTexture(TEXT("Textures/Base"), MakeImage(8, 4, true, GetBase));
    const FAssetRef Masks  = Project.AddTexture(TEXT("Textures/Masks"), MakeImage(8, 4, false, GetMask));
    const FAssetRef Bump   = Project.AddTexture(TEXT("Textures/Bump"), MakeImage(8, 4, false, GetBump));
    const FAssetRef Lights = Project.AddTexture(TEXT("Other/base"), MakeImage(8, 4, true, GetMask));

    // A value as the shader reads it from one of the masks' bytes, as the byte a PNG of it has
    const auto Route = [](uint8 Texel, bool bInvert, float Strength, float Factor)
    {
        const float Value = static_cast<float>(Texel) / 255.0f;
        return ToByte((1.0f + ((bInvert ? 1.0f - Value : Value) - 1.0f) * Strength) * Factor);
    };

    const auto GetGrey = [](uint8 Value, uint8 Alpha = 255) { return FColor(Value, Value, Value, Alpha); };

    TEST_SECTION(TEXT("A material's textures are PNGs of what it reads from them, each factor, inversion and tint in the pixels, as readers let a map replace its value"));
    {
        // No byte times one of these is halfway between two, which rounds either way with how a build orders its arithmetic
        FMaterialAssetData Textured;
        Textured.Info.Albedo                                = FFloatColor(0.5f, 1.0f, 0.25f, 1.0f);
        Textured.Info.MaterialFlags                         = EMaterialFlags::EnableAlpha | EMaterialFlags::EnableNormalMapping | EMaterialFlags::EnableHeight;
        Textured.Info.Roughness                             = 0.4f;
        Textured.Info.Metallic                              = 1.0f;
        Textured.Info.AmbientOcclusion                      = 0.75f;
        Textured.Info.Opacity                               = 0.6f;
        Textured.Info.Routes[EMaterialScalar::Roughness]    = FMaterialTextureRoute(EMaterialTextureSlot::MaskA, ETextureChannel::G, true);
        Textured.Info.Routes[EMaterialScalar::Metallic]     = FMaterialTextureRoute(EMaterialTextureSlot::MaskA, ETextureChannel::B);
        Textured.Info.Routes[EMaterialScalar::Occlusion]    = FMaterialTextureRoute(EMaterialTextureSlot::MaskB, ETextureChannel::A);
        Textured.Textures[EMaterialTextureSlot::BaseColor]  = Base;
        Textured.Textures[EMaterialTextureSlot::Normal]     = Bump;
        Textured.Textures[EMaterialTextureSlot::Height]     = Masks;
        Textured.Textures[EMaterialTextureSlot::MaskA]      = Masks;
        Textured.Textures[EMaterialTextureSlot::MaskB]      = Masks;
        Textured.EmissiveTexture                            = Lights;
        Textured.EmissiveColor                              = FFloatColor(0.5f, 0.25f, 0.125f, 1.0f);
        Textured.EmissiveIntensity                          = 6.0f;
        Textured.NormalScale                                = 0.75f;
        Textured.OcclusionStrength                          = 0.4f;
        Textured.WrapU                                      = EMaterialTextureWrap::Clamp;
        Textured.WrapV                                      = EMaterialTextureWrap::Clamp;

        // Blended by a mask of its own, its normal map green-up and shared with the other, its base colour as it is
        FMaterialAssetData Glass;
        Glass.Info.MaterialFlags                            = EMaterialFlags::Translucent | EMaterialFlags::EnableNormalMapping | EMaterialFlags::NormalMapPositiveY;
        Glass.Info.Opacity                                  = 0.8f;
        Glass.Info.IndexOfRefraction                        = 1.33f;
        Glass.Info.AmbientOcclusion                         = 1.0f;
        Glass.Info.Roughness                                = 1.0f;
        Glass.Info.Metallic                                 = 0.0f;
        Glass.Info.Routes[EMaterialScalar::Roughness]       = FMaterialTextureRoute(EMaterialTextureSlot::MaskD, ETextureChannel::R);
        Glass.Info.Routes[EMaterialScalar::Opacity]         = FMaterialTextureRoute(EMaterialTextureSlot::MaskC, ETextureChannel::R);
        Glass.Info.Routes[EMaterialScalar::Occlusion]       = FMaterialTextureRoute();
        Glass.Textures[EMaterialTextureSlot::BaseColor]     = Base;
        Glass.Textures[EMaterialTextureSlot::Normal]        = Bump;
        Glass.Textures[EMaterialTextureSlot::MaskC]         = Masks;
        Glass.Textures[EMaterialTextureSlot::MaskD]         = Masks;

        // Blended by its base colour's red, and with a texture more than are written at once
        FMaterialAssetData Red;
        Red.Info.MaterialFlags                              = EMaterialFlags::Translucent;
        Red.Info.AmbientOcclusion                           = 1.0f;
        Red.Info.Routes[EMaterialScalar::Opacity]           = FMaterialTextureRoute(EMaterialTextureSlot::BaseColor, ETextureChannel::R);
        Red.Textures[EMaterialTextureSlot::BaseColor]       = Project.AddTexture(TEXT("Textures/Fifth"), MakeImage(8, 4, true, GetBump));

        const FAssetRef          Mesh   = Project.AddMesh(TEXT("Pair"), MakeSlots({ FMeshAssetSlot{ TEXT("Textured"), Project.AddMaterial(TEXT("Textured"), Textured) },
                                                                                    FMeshAssetSlot{ TEXT("Glass"), Project.AddMaterial(TEXT("Glass"), Glass) },
                                                                                    FMeshAssetSlot{ TEXT("Red"), Project.AddMaterial(TEXT("Red"), Red) } }));
        const FAssetExportResult Result = Project.Export(Mesh, TEXT("Pair/pair.obj"));
        TEST_EXPECT(IsExported(Result, 14) && Result.Warnings.IsEmpty() && CountFiles(Project.GetFile(TEXT("Pair"))) == 14);

        TArray<FOBJMaterial> Materials;
        TEST_EXPECT(ReadMTL(Project.GetFile(TEXT("Pair/pair.mtl")), Materials) && Materials.Size() == 3);
        const FOBJMaterial* First  = FindMaterial(Materials, TEXT("Textured"));
        const FOBJMaterial* Second = FindMaterial(Materials, TEXT("Glass"));
        TEST_EXPECT(HasMap(First, TEXT("map_kd"), TEXT("pair_Textures/Base_BaseColor.png")) && HasMap(First, TEXT("map_d"), TEXT("pair_Textures/Base_BaseColor.png")));
        TEST_EXPECT(HasMap(First, TEXT("map_pr"), TEXT("pair_Textures/Masks_Roughness.png")) && HasMap(First, TEXT("map_pm"), TEXT("pair_Textures/Masks_Metallic.png")));
        TEST_EXPECT(HasMap(First, TEXT("map_ka"), TEXT("pair_Textures/Masks_Occlusion.png")) && HasMap(First, TEXT("disp"), TEXT("pair_Textures/Masks.png")));
        TEST_EXPECT(HasMap(First, TEXT("bump"), TEXT("pair_Textures/Bump.png")) && HasMap(First, TEXT("map_ke"), TEXT("pair_Textures/base.png")));
        TEST_EXPECT(First && HasColor(First->Diffuse, 1.0, 1.0, 1.0) && HasColor(First->Emissive, 3.0, 1.5, 0.75) && !First->Dissolve.HasValue() && !First->Roughness.HasValue() && !First->Metallic.HasValue());
        TEST_EXPECT(First && First->FindMap(TEXT("bump")) && First->FindMap(TEXT("bump"))->BumpMultiplier == 0.75);
        for (int32 Index = 0; First && Index < First->Maps.Size(); ++Index)
        {
            TEST_EXPECT(First->Maps[Index].Map.bClamp);
        }

        TEST_EXPECT(HasMap(Second, TEXT("map_kd"), TEXT("pair_Textures/Base_2.png")) && HasMap(Second, TEXT("map_d"), TEXT("pair_Textures/Masks_Opacity.png")));
        TEST_EXPECT(HasMap(Second, TEXT("bump"), TEXT("pair_Textures/Bump_2.png")) && HasMap(Second, TEXT("map_pr"), TEXT("pair_Textures/Masks.png")));
        TEST_EXPECT(Second && Second->Metallic.HasValue() && Second->Metallic.GetValue() == 0.0 && Second->IndexOfRefraction.HasValue() && IsNear(Second->IndexOfRefraction.GetValue(), 1.33) && !Second->Emissive.HasValue() &&
                    !Second->FindMap(TEXT("map_kd"))->bClamp);

        const FOBJMaterial* Third = FindMaterial(Materials, TEXT("Red"));
        TEST_EXPECT(HasMap(Third, TEXT("map_kd"), TEXT("pair_Textures/Fifth.png")) && HasMap(Third, TEXT("map_d"), TEXT("pair_Textures/Fifth_Opacity.png")));

        const auto Tint = [](uint8 Value, float Factor) { return ToByte(FSourceVertex::EncodeSRGB(FSourceVertex::DecodeSRGB(static_cast<float>(Value) / 255.0f) * Factor)); };
        const auto Is   = [&](const CHAR_T* File, EPNGColorType ColorType, bool bSRGB, const auto& GetPixel)
        {
            FPNGImage Image;
            return ReadPNG(Project.GetFile(TEXT("Pair/pair_Textures/")) + File, Image) && IsImage(Image, 8, 4, ColorType, bSRGB, GetPixel);
        };

        TEST_EXPECT(Is(TEXT("Base_BaseColor.png"), EPNGColorType::RGBA, true, [&](int32 X, int32 Y)
        {
            const FColor Color = GetBase(X, Y);
            return FColor(Tint(Color.R, 0.5f), Color.G, Tint(Color.B, 0.25f), Route(Color.A, false, 1.0f, 0.6f));
        }));
        TEST_EXPECT(Is(TEXT("Base_2.png"), EPNGColorType::RGB, true, [&](int32 X, int32 Y) { const FColor Color = GetBase(X, Y); return FColor(Color.R, Color.G, Color.B, 255); }));
        TEST_EXPECT(Is(TEXT("base.png"), EPNGColorType::RGB, true, [&](int32 X, int32 Y) { const FColor Color = GetMask(X, Y); return FColor(Color.R, Color.G, Color.B, 255); }));
        TEST_EXPECT(Is(TEXT("Masks_Roughness.png"), EPNGColorType::Grey, false, [&](int32 X, int32 Y) { return GetGrey(Route(GetMask(X, Y).G, true, 1.0f, 0.4f)); }));
        TEST_EXPECT(Is(TEXT("Masks_Metallic.png"), EPNGColorType::Grey, false, [&](int32 X, int32 Y) { return GetGrey(GetMask(X, Y).B); }));
        TEST_EXPECT(Is(TEXT("Masks_Occlusion.png"), EPNGColorType::Grey, false, [&](int32 X, int32 Y) { return GetGrey(Route(GetMask(X, Y).A, false, 0.4f, 0.75f)); }));

        // The first's heights and the second's roughness read the same channel as it is, so they share a file
        TEST_EXPECT(Is(TEXT("Masks.png"), EPNGColorType::Grey, false, [&](int32 X, int32 Y) { return GetGrey(GetMask(X, Y).R); }));
        TEST_EXPECT(Is(TEXT("Masks_Opacity.png"), EPNGColorType::GreyAlpha, false, [&](int32 X, int32 Y) { const uint8 Value = Route(GetMask(X, Y).R, false, 1.0f, 0.8f); return GetGrey(Value, Value); }));

        TEST_EXPECT(Is(TEXT("Fifth.png"), EPNGColorType::RGB, true, GetBump));
        TEST_EXPECT(Is(TEXT("Fifth_Opacity.png"), EPNGColorType::GreyAlpha, false, [&](int32 X, int32 Y) { return GetGrey(GetBump(X, Y).R, GetBump(X, Y).R); }));

        // The first's map is green-down in the asset and the second's green-up, and both are green-up in their files
        TEST_EXPECT(Is(TEXT("Bump.png"), EPNGColorType::RGB, false, [&](int32 X, int32 Y) { const FColor Color = GetBump(X, Y); return FColor(Color.R, static_cast<uint8>(255 - Color.G), Color.B, 255); }));
        TEST_EXPECT(Is(TEXT("Bump_2.png"), EPNGColorType::RGB, false, GetBump));

        // Imported again, each scalar is its own map read as it is
        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter                   Importer(Project.GetMounts());
        Importer.RegisterFactory(TextureFactory);
        Importer.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(TextureFactory));
        const FAssetImportResult Imported = Importer.ImportFile(Project.GetFile(TEXT("Pair/pair.obj")), TEXT("/Project/PairAgain"));
        TEST_EXPECT(Imported.Error == EAssetImportError::None);
        for (const FString& Warning : Imported.Warnings)
        {
            TEST_EXPECT(Warning.Contains(TEXT("there's no texture compressor here")));
        }

        FString            Error;
        FMaterialAssetData Again;
        const auto         Reads = [&Again](EMaterialScalar::Type Scalar, const CHAR_T* Texture, ETextureChannel Channel)
        {
            const FMaterialTextureRoute& Read = Again.Info.Routes[Scalar];
            return Read.IsRouted() && Read.Channel == Channel && !Read.bInvert && File::ExtractFilenameWithoutExtension(Again.Textures[Read.Slot].GetPath()) == Texture;
        };

        TEST_EXPECT(MaterialAssets::LoadFromFile(Project.GetFile(TEXT("Content/PairAgain/Materials/Textured.dxrmaterial")), Again, Error));
        TEST_EXPECT(Reads(EMaterialScalar::Roughness, TEXT("Masks_Roughness"), ETextureChannel::R) && Again.Info.Roughness == 1.0f);
        TEST_EXPECT(Reads(EMaterialScalar::Metallic, TEXT("Masks_Metallic"), ETextureChannel::R) && Again.Info.Metallic == 1.0f);
        TEST_EXPECT(Reads(EMaterialScalar::Occlusion, TEXT("Masks_Occlusion"), ETextureChannel::R) && Again.Info.AmbientOcclusion == 1.0f && Again.OcclusionStrength == 1.0f);
        TEST_EXPECT(Reads(EMaterialScalar::Opacity, TEXT("Base_BaseColor"), ETextureChannel::A) && Again.Info.Opacity == 1.0f);
        TEST_EXPECT(Again.Info.Albedo.R == 1.0f && Again.Info.Albedo.G == 1.0f && Again.Info.Albedo.B == 1.0f && Again.NormalScale == 0.75f && Again.WrapU == EMaterialTextureWrap::Clamp && Again.WrapV == EMaterialTextureWrap::Clamp);
        TEST_EXPECT(IsEnumFlagSet(Again.Info.MaterialFlags, EMaterialFlags::EnableNormalMapping) && IsEnumFlagSet(Again.Info.MaterialFlags, EMaterialFlags::NormalMapPositiveY) &&
                    IsEnumFlagSet(Again.Info.MaterialFlags, EMaterialFlags::EnableHeight));
        TEST_EXPECT(IsNear(Again.EmissiveColor.R * Again.EmissiveIntensity, 3.0) && IsNear(Again.EmissiveColor.G * Again.EmissiveIntensity, 1.5) && IsNear(Again.EmissiveColor.B * Again.EmissiveIntensity, 0.75));

        TEST_EXPECT(MaterialAssets::LoadFromFile(Project.GetFile(TEXT("Content/PairAgain/Materials/Glass.dxrmaterial")), Again, Error));
        TEST_EXPECT(Reads(EMaterialScalar::Opacity, TEXT("Masks_Opacity"), ETextureChannel::R) && Again.Info.Opacity == 1.0f && IsNear(Again.Info.IndexOfRefraction, 1.33f) && Again.NormalScale == 1.0f);
        TEST_EXPECT(IsEnumFlagSet(Again.Info.MaterialFlags, EMaterialFlags::Translucent) && Again.WrapU == EMaterialTextureWrap::Repeat);
    }

    TEST_SECTION(TEXT("Without textures a material is its values, opacity only where it counts, and says what an MTL can't"));
    {
        TArray<FMeshAssetSlot> Slots;
        const auto             AddSlot = [&](const CHAR_T* Name, const FMaterialAssetData& Material)
        {
            Slots.Add(FMeshAssetSlot{ Name, Project.AddMaterial(FString(TEXT("Values/")) + Name, Material) });
        };

        FMaterialAssetData Metal;
        Metal.Info.Albedo           = FFloatColor(0.25f, 0.5f, 0.75f, 1.0f);
        Metal.Info.Roughness        = 0.4f;
        Metal.Info.Metallic         = 0.9f;
        Metal.Info.AmbientOcclusion = 1.0f;
        Metal.Info.Opacity          = 0.5f;
        AddSlot(TEXT("Metal"), Metal);

        FMaterialAssetData Ghost = Metal;
        Ghost.Info.MaterialFlags = EMaterialFlags::Translucent;
        Ghost.Info.Opacity       = 0.3f;
        AddSlot(TEXT("Ghost"), Ghost);

        FMaterialAssetData Kept = Metal;
        Kept.Info.MaterialFlags = EMaterialFlags::EnableAlpha;
        AddSlot(TEXT("Kept"), Kept);
        Kept.Info.Opacity = 0.49f;
        AddSlot(TEXT("Cut"), Kept);

        // A normal map and heights that are turned off don't count, nor a texture whose factor is black
        FMaterialAssetData Off = Metal;
        Off.Textures[EMaterialTextureSlot::Normal] = Bump;
        Off.Textures[EMaterialTextureSlot::Height] = Masks;
        Off.Textures[EMaterialTextureSlot::MaskA]  = Masks;
        Off.EmissiveTexture                        = Lights;
        Off.Info.Metallic                          = 0.0f;
        Off.Info.Routes[EMaterialScalar::Roughness] = FMaterialTextureRoute();
        Off.Info.Routes[EMaterialScalar::Occlusion] = FMaterialTextureRoute();
        AddSlot(TEXT("Off"), Off);

        // Everything an MTL has no statement for
        FMaterialAssetData Rich = Metal;
        Rich.Info.MaterialFlags                         = EMaterialFlags::DoubleSided | EMaterialFlags::Translucent | EMaterialFlags::EnableRefraction | EMaterialFlags::EnableHeight;
        Rich.Info.AmbientOcclusion                      = 0.5f;
        Rich.Info.ParallaxHeightScale                   = 0.1f;
        Rich.Info.Routes[EMaterialScalar::Roughness]    = FMaterialTextureRoute();
        Rich.Info.Routes[EMaterialScalar::Metallic]     = FMaterialTextureRoute();
        Rich.Info.Routes[EMaterialScalar::Occlusion]    = FMaterialTextureRoute();
        Rich.Textures[EMaterialTextureSlot::Height]     = Masks;
        Rich.WrapU                                      = EMaterialTextureWrap::Clamp;
        Rich.Filter                                     = EMaterialTextureFilter::Nearest;
        Rich.TranslucencyTexture                        = Masks;
        Rich.Thickness                                  = 0.1f;
        Rich.bMultiplyVertexColor                       = true;
        Rich.UDIMTiles.Emplace().Slot                   = TEXT("BaseColor");
        Rich.UDIMTiles[0].Tile                          = 1002;
        Rich.UDIMTiles[0].Texture                       = Base;
        AddSlot(TEXT("Rich"), Rich);

        const FAssetExportResult Result = Project.Export(Project.AddMesh(TEXT("Values"), MakeSlots(Slots)), TEXT("Values/values.obj"));
        TEST_EXPECT(IsExported(Result, 3) && Result.Warnings.Size() == 1);
        TEST_EXPECT(!Result.Warnings.IsEmpty() && Result.Warnings[0] == TEXT("'Rich' has what an MTL can't say: that it's double-sided, that it refracts, how its textures wrap, that its textures aren't smoothed, "
                                                                            "its UDIM tiles but the first, its translucency, its thickness and attenuation, its occlusion, which no texture gives, its height map's scale, "
                                                                            "that vertex colours multiply its base colour"));

        TArray<FOBJMaterial> Materials;
        TEST_EXPECT(ReadMTL(Project.GetFile(TEXT("Values/values.mtl")), Materials) && Materials.Size() == 6);
        const FOBJMaterial* First = FindMaterial(Materials, TEXT("Metal"));
        TEST_EXPECT(First && HasColor(First->Diffuse, 0.25, 0.5, 0.75) && HasColor(First->Specular, 0.5, 0.5, 0.5) && First->Maps.IsEmpty() && !First->Dissolve.HasValue() && !First->Emissive.HasValue());
        TEST_EXPECT(First && First->Roughness.HasValue() && IsNear(First->Roughness.GetValue(), 0.4) && First->Metallic.HasValue() && IsNear(First->Metallic.GetValue(), 0.9) &&
                    First->SpecularExponent.HasValue() && std::fabs(First->SpecularExponent.GetValue() - 360.0) < 1.0e-3 && First->Illumination.HasValue() && First->Illumination.GetValue() == 2);

        const auto HasDissolve = [&Materials](const CHAR_T* Name, double Want)
        {
            const FOBJMaterial* Material = FindMaterial(Materials, Name);
            return Material && Material->Dissolve.HasValue() && IsNear(Material->Dissolve.GetValue(), Want);
        };

        TEST_EXPECT(HasDissolve(TEXT("Ghost"), 0.3) && HasDissolve(TEXT("Kept"), 1.0) && HasDissolve(TEXT("Cut"), 0.0));
        TEST_EXPECT(FindMaterial(Materials, TEXT("Off")) && FindMaterial(Materials, TEXT("Off"))->Maps.IsEmpty());
        TEST_EXPECT(FindMaterial(Materials, TEXT("Rich")) && FindMaterial(Materials, TEXT("Rich"))->Maps.Size() == 1 && HasMap(FindMaterial(Materials, TEXT("Rich")), TEXT("disp"), TEXT("values_Textures/Masks.png")) &&
                    !FindMaterial(Materials, TEXT("Rich"))->Maps[0].Map.bClamp);
    }

    TEST_SECTION(TEXT("What isn't there is warned of and left out, a scalar as the shader reads an empty slot, and what can't be read fails the export"));
    {
        FMaterialAssetData Broken;
        Broken.Info.AmbientOcclusion                      = 1.0f;
        Broken.Info.Roughness                             = 0.5f;
        Broken.Info.Metallic                              = 0.75f;
        Broken.Info.Albedo                                = FFloatColor(0.5f, 0.5f, 0.5f, 1.0f);
        Broken.Info.Routes[EMaterialScalar::Roughness]    = FMaterialTextureRoute(EMaterialTextureSlot::MaskA, ETextureChannel::G, true);
        Broken.Info.Routes[EMaterialScalar::Metallic]     = FMaterialTextureRoute(EMaterialTextureSlot::Normal, ETextureChannel::R);
        Broken.Info.Routes[EMaterialScalar::Occlusion]    = FMaterialTextureRoute();
        Broken.Info.MaterialFlags                         = EMaterialFlags::EnableNormalMapping;
        Broken.Textures[EMaterialTextureSlot::BaseColor]  = FAssetRef(FGuid::Create(), TEXT("/Project/Textures/Gone.dxrasset"));
        Broken.Textures[EMaterialTextureSlot::Normal]     = Project.AddMesh(TEXT("NoTexture"), MakeSlots({ FMeshAssetSlot() }));
        const FAssetRef Gone = FAssetRef(FGuid::Create(), TEXT("/Project/Materials/Gone.dxrmaterial"));
        const FAssetRef Mesh = Project.AddMesh(TEXT("Broken"), MakeSlots({ FMeshAssetSlot{ TEXT("Broken"), Project.AddMaterial(TEXT("Broken"), Broken) }, FMeshAssetSlot{ TEXT("Lost"), Gone }, FMeshAssetSlot{ TEXT("Empty"), FAssetRef() } }));

        const FAssetExportResult Result = Project.Export(Mesh, TEXT("Broken/broken.obj"));
        TEST_EXPECT(IsExported(Result, 2) && Result.Warnings.Size() == 4);
        TEST_EXPECT(HasWarning(Result, TEXT("'Broken' uses the texture '/Project/Textures/Gone.dxrasset'"), TEXT("isn't there, so it's left out")));
        TEST_EXPECT(HasWarning(Result, TEXT("'Broken' uses the texture '/Project/NoTexture.dxrasset'"), TEXT("isn't there, so it's left out")));
        TEST_EXPECT(HasWarning(Result, TEXT("'Lost' is the material '/Project/Materials/Gone.dxrmaterial'"), TEXT("isn't there, so only its name is written")));
        TEST_EXPECT(HasWarning(Result, TEXT("'Empty' is a slot without a material, so only its name is written")));

        TArray<FOBJMaterial> Materials;
        TEST_EXPECT(ReadMTL(Project.GetFile(TEXT("Broken/broken.mtl")), Materials) && Materials.Size() == 3);
        const FOBJMaterial* First = FindMaterial(Materials, TEXT("Broken"));
        TEST_EXPECT(First && HasColor(First->Diffuse, 0.5, 0.5, 0.5) && First->Maps.IsEmpty() && First->Roughness.HasValue() && First->Roughness.GetValue() == 0.0 && First->Metallic.HasValue() && First->Metallic.GetValue() == 0.375);
        TEST_EXPECT(FindMaterial(Materials, TEXT("Lost")) && !FindMaterial(Materials, TEXT("Lost"))->Diffuse.HasValue() && FindMaterial(Materials, TEXT("Empty")));

        // A texture and a material whose files aren't what they should be
        const TArray64<uint8> Garbage = { 1, 2, 3 };
        FMaterialAssetData    Bad;
        Bad.Textures[EMaterialTextureSlot::BaseColor] = Project.Add(TEXT("Textures/Bad"), EAssetType::Texture, Garbage);
        TEST_EXPECT(IsRefused(Project.Export(Project.AddMesh(TEXT("Bad"), MakeSlots({ FMeshAssetSlot{ TEXT("Bad"), Project.AddMaterial(TEXT("Bad"), Bad) } })), TEXT("Bad/bad.obj")), EAssetExportError::ExportFailed,
                              TEXT("the texture '/Project/Textures/Bad.dxrasset' can't be written: ")));
        TEST_EXPECT(!FPlatformFile::IsDirectory(*Project.GetFile(TEXT("Bad"))));

        const FGuid   Guid = FGuid::Create();
        const FString Text = FString::Printf(TEXT("{ \"Version\": 1, \"Guid\": \"%s\", \"Type\": \"Material\", \"Roughness\": \"rough\", \"Info\": 5 }"), *Guid.ToString());
        TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Project.GetFile(TEXT("Content/Worse.dxrmaterial")));
        TEST_EXPECT(FileHandle && File::WriteTextFile(FileHandle.Get(), Text));
        FileHandle.Close();
        TEST_EXPECT(IsRefused(Project.Export(Project.AddMesh(TEXT("Worse"), MakeSlots({ FMeshAssetSlot{ TEXT("Worse"), FAssetRef(Guid) } })), TEXT("Bad/worse.obj")), EAssetExportError::ExportFailed,
                              TEXT("the material '/Project/Worse.dxrmaterial' can't be read: ")));
        TEST_EXPECT(IsRefused(Project.Export(Project.Add(TEXT("Shapeless"), EAssetType::Mesh, Garbage), TEXT("Bad/shapeless.obj")), EAssetExportError::ExportFailed, TEXT("Shapeless.dxrasset' can't be exported: ")));
        TEST_EXPECT(!FPlatformFile::IsDirectory(*Project.GetFile(TEXT("Bad"))));
    }

    TEST_SECTION(TEXT("A linear base colour is written as sRGB, brighter than white clipped with a warning, and one image serves every material that reads it alike"));
    {
        FMaterialAssetData Linear;
        Linear.Info.AmbientOcclusion                     = 1.0f;
        Linear.Textures[EMaterialTextureSlot::BaseColor] = Project.AddTexture(TEXT("Textures/my colour"), MakeHalves(2, 1, { 0.25f, 0.5f, 1.0f, 1.0f, 3.0f, 0.0f, 0.1f, 1.0f }));
        FMaterialAssetData Same = Linear;
        Same.Info.Roughness = 0.5f;

        const FAssetRef          Mesh   = Project.AddMesh(TEXT("Linear"), MakeSlots({ FMeshAssetSlot{ TEXT("One"), Project.AddMaterial(TEXT("One"), Linear) }, FMeshAssetSlot{ TEXT("Two"), Project.AddMaterial(TEXT("Two"), Same) } }));
        const FAssetExportResult Result = Project.Export(Mesh, TEXT("Linear/linear.obj"));
        TEST_EXPECT(IsExported(Result, 3) && Result.Warnings.Size() == 1 && HasWarning(Result, TEXT("'/Project/Textures/my colour.dxrasset' has colours brighter than a PNG can hold")));

        TArray<FOBJMaterial> Materials;
        TEST_EXPECT(ReadMTL(Project.GetFile(TEXT("Linear/linear.mtl")), Materials) && Materials.Size() == 2);
        TEST_EXPECT(HasMap(FindMaterial(Materials, TEXT("One")), TEXT("map_kd"), TEXT("linear_Textures/my_colour.png")) && HasMap(FindMaterial(Materials, TEXT("Two")), TEXT("map_kd"), TEXT("linear_Textures/my_colour.png")));

        FPNGImage Image;
        TEST_EXPECT(ReadPNG(Project.GetFile(TEXT("Linear/linear_Textures/my_colour.png")), Image));
        TEST_EXPECT(IsImage(Image, 2, 1, EPNGColorType::RGB, true, [](int32 X, int32)
        {
            const auto Encode = [](float Value) { return ToByte(FSourceVertex::EncodeSRGB(Value)); };
            return X == 0 ? FColor(Encode(0.25f), Encode(0.5f), 255, 255) : FColor(255, 0, Encode(0.1f), 255);
        }, 1));
    }

    TEST_SECTION(TEXT("A PNG or the library in the way stops the export before anything is written, unless it's to be replaced"));
    {
        FMaterialAssetData Simple;
        Simple.Info.AmbientOcclusion                     = 1.0f;
        Simple.Textures[EMaterialTextureSlot::BaseColor] = Base;
        const FAssetRef Mesh = Project.AddMesh(TEXT("Simple"), MakeSlots({ FMeshAssetSlot{ TEXT("Simple"), Project.AddMaterial(TEXT("Simple"), Simple) } }));
        for (const CHAR_T* File : { TEXT("Way/way.mtl"), TEXT("Way/way_Textures/Base.png") })
        {
            File::DeleteDirectoryTree(Project.GetFile(TEXT("Way")));
            TEST_EXPECT(WriteBytes(Project.GetFile(File), "mine"));
            TEST_EXPECT(IsRefused(Project.Export(Mesh, TEXT("Way/way.obj")), EAssetExportError::FileExists, TEXT("exists already")));
            TEST_EXPECT(HasBytes(Project.GetFile(File), "mine") && CountFiles(Project.GetFile(TEXT("Way"))) == 1);
        }

        TEST_EXPECT(IsExported(Project.Export(Mesh, TEXT("Way/way.obj"), TEXT("{}"), true), 3) && CountFiles(Project.GetFile(TEXT("Way"))) == 3 && !HasBytes(Project.GetFile(TEXT("Way/way_Textures/Base.png")), "mine"));
    }

    TEST_EXPECT(Project.IsValid());
    TEST_END();
}
