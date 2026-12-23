#include "ModelImportSettingsTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/AssetMetadata.h>
#include <AssetCore/ContentMounts.h>
#include <AssetCore/GeometryCacheAsset.h>
#include <AssetCore/InstanceListAsset.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/MeshAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/VolumeAssetFactory.h>
#include <AssetCore/ModelImporters/AlembicImporter.h>
#include <AssetCore/ModelImporters/FBXImporter.h>
#include <AssetCore/ModelImporters/GLTFImporter.h>
#include <AssetCore/ModelImporters/OBJImporter.h>
#include <AssetCore/ModelImporters/USDImporter.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/Paths.h>
#include <Core/Math/Quaternion.h>
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/TestFile.h"
#include "TestCommon/TestMacros.h"

// The model import's settings. Its include checkboxes over write_include_fixtures.py's scene in every format Blender writes it in, and over a
// stage and a glTF of what Blender doesn't write: a PointInstancer, native instances, a dome light, a volume and GPU instances. Each source
// imports with everything, then with each kind left out: what's left out is gone with its warnings, and every other asset is as it was byte
// for byte, a mesh's material references aside when materials are left out and a textured material's textures when textures are. Then each
// format's own includes, and how a model imports: its scale, up axis and normals

static FString GetIncludeFixture(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/Includes/") + Name;
}

// A dome light's sky, recorded without reading it, as only the editor has the environment factory
class FSkyFactory final : public IAssetFactory
{
public:
    virtual const CHAR_T* GetName() const override final
    {
        return TEXT("Sky");
    }

    virtual TArray<FString> GetExtensions() const override final
    {
        return { FString(TEXT(".hdr")) };
    }

    virtual TArray<EAssetType> GetAssetTypes() const override final
    {
        return { EAssetType::Environment };
    }

    virtual bool Import(FAssetImportContext& Context, TArray<FImportedAsset>& OutAssets, FJsonValue& /*OutSettings*/, FString& /*OutError*/) override final
    {
        FImportedAsset& Asset = OutAssets.Emplace();
        Asset.Name = Context.GetImportName();
        Asset.Type = EAssetType::Environment;
        Asset.Guid = Context.GetGuid(Asset.Name, Asset.Type);
        Asset.Data.Append({ 1, 2, 3, 4 });
        return true;
    }
};

// An asset an import wrote, by its path under the import's folder: its type, a binary asset's payload and a text asset's JSON without the
// hash that tells whether it was edited
struct FIncludedAsset
{
    EAssetType      Type = EAssetType::Unknown;
    TArray64<uint8> Payload;
    FString         Text;
};

struct FIncludedImport
{
    FAssetImportResult            Result;
    TMap<FString, FIncludedAsset> Assets;
};

static FContentMounts MountProject(const FString& Content)
{
    FContentMounts Mounts;
    File::CreateDirectoryTree(Content);
    Mounts.Mount(FContentMounts::ProjectRoot, Content);
    return Mounts;
}

// A project of its own for each source, so no import uses textures another source's built
class FIncludeProject
{
public:
    explicit FIncludeProject(const FString& InContent)
        : Content(InContent)
        , Mounts(MountProject(InContent))
        , Importer(Mounts)
    {
        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);
        TSharedPtr<FVolumeAssetFactory>  VolumeFactory  = MakeSharedPtr<FVolumeAssetFactory>();
        ModelFactory->SetVolumeFactory(VolumeFactory);
        ModelFactory->SetEnvironmentFactory(MakeSharedPtr<FSkyFactory>());
        Importer.RegisterFactory(TextureFactory);
        Importer.RegisterFactory(ModelFactory);
        Importer.RegisterFactory(VolumeFactory);
    }

    const FString& GetContent() const
    {
        return Content;
    }

    // Into the same folder each time, replacing what's there, so the assets keep their GUIDs and their payloads compare
    bool Import(const FString& Source, const FJsonValue& Settings, FIncludedImport& OutImport)
    {
        FAssetImportOptions Options;
        Options.Settings         = Settings;
        Options.bReplaceExisting = true;
        OutImport = FIncludedImport();
        OutImport.Result = Importer.ImportFile(Source, TEXT("/Project/Model"), Options);
        if (OutImport.Result.Error != EAssetImportError::None)
        {
            LOG_INFO("Importing '%s' gave no assets: %s", *Source, *OutImport.Result.Message);
            return false;
        }

        for (const FString& Written : OutImport.Result.WrittenAssets)
        {
            const FString  Disk = Content + Written.SubString(8, Written.Length() - 8);
            FIncludedAsset Asset;
            FString        Error;
            if (Written.EndsWith(FAssetFile::FileExtension))
            {
                FAssetFileReader Reader;
                if (!Reader.Open(Disk, Error) || (Reader.FindChunk(AssetChunk::Data) && !Reader.ReadChunk(AssetChunk::Data, Asset.Payload, Error)))
                {
                    LOG_ERROR("'%s' can't be read: %s", *Disk, *Error);
                    return false;
                }

                Asset.Type = Reader.GetType();
            }
            else
            {
                FJsonValue Document;
                if (!Json::LoadFromFile(Disk, Document))
                {
                    return false;
                }

                // Compared as a binary asset's payload is, without the record of its import
                Document.RemoveMember(FAssetImporter::ImportHashMember);
                Document.RemoveMember(AssetMetadata::TextMember);
                Asset.Text = Json::ToString(Document);
                for (uint32 Type = 1; Type <= static_cast<uint32>(EAssetType::PointCloud); ++Type)
                {
                    const CHAR_T* Extension = AssetTypes::GetTextExtension(static_cast<EAssetType>(Type));
                    Asset.Type = Extension && Written.EndsWith(Extension) ? static_cast<EAssetType>(Type) : Asset.Type;
                }
            }

            OutImport.Assets.Add(Written.SubString(15, Written.Length() - 15), ::Move(Asset));
        }

        return true;
    }

private:
    FString        Content;
    FContentMounts Mounts;
    FAssetImporter Importer;
};

static FJsonValue MakeIncludes(std::initializer_list<const CHAR_T*> LeftOut)
{
    FJsonValue Settings = FJsonValue::MakeObject();
    for (const CHAR_T* Setting : LeftOut)
    {
        Settings.AddMember(Setting, FJsonValue(false));
    }

    return Settings;
}

// The meshes an import wrote, by name
static TArray<FString> GetMeshNames(const FIncludedImport& Import)
{
    TArray<FString> Names;
    for (const TPair<const FString&, const FIncludedAsset&>& Pair : Import.Assets)
    {
        if (Pair.Second.Type == EAssetType::Mesh)
        {
            Names.Add(File::ExtractFilenameWithoutExtension(Pair.First));
        }
    }

    Names.SortWithPredicate([](const FString& Left, const FString& Right) { return Left.Compare(Right) < 0; });
    return Names;
}

// A mesh asset's positions, three floats a vertex from its position stream
static TArray<float> GetPositions(const FIncludedAsset& Asset)
{
    FMeshAssetData Mesh;
    FString        Error;
    TArray<float>  Positions;
    if (MeshAssets::Read(Asset.Payload, Mesh, Error) && Mesh.Mesh.GetStreamLayout().GetStreamStride(EMeshStream::Position) == 3 * sizeof(float))
    {
        const TArray64<uint8>& Stream = Mesh.Mesh.PackedStreams[EMeshStream::Position];
        Positions.Resize(static_cast<int32>(Stream.Size() / sizeof(float)));
        Memory::Memcpy(Positions.Data(), Stream.Data(), static_cast<uint64>(Stream.Size()));
    }

    return Positions;
}

static int32 GetVertexCount(const FIncludedAsset& Asset)
{
    return GetPositions(Asset).Size() / 3;
}

// A vertex's position turned and scaled: each of its axes from one of the old, negated or not, times the scale
static FVector3 TurnPosition(const float* Position, const int32 (&Axes)[3], const float (&Signs)[3], float Scale)
{
    return FVector3(Position[Axes[0]] * Signs[0] * Scale, Position[Axes[1]] * Signs[1] * Scale, Position[Axes[2]] * Signs[2] * Scale);
}

static FString GetAssetName(const FString& Path)
{
    return File::ExtractFilenameWithoutExtension(Path);
}

static bool HasWarning(const FAssetImportResult& Result, const CHAR_T* Text)
{
    return Result.Warnings.ContainsWithPredicate([Text](const FString& Warning) { return Warning.Contains(Text); });
}

// A mesh as an import without materials writes it: its slots keep their names, without the materials
static bool IsMeshWithoutMaterials(const FIncludedAsset& Before, const FIncludedAsset& After)
{
    FMeshAssetData Mesh;
    FString        Error;
    TArray64<uint8> Expected;
    if (!MeshAssets::Read(Before.Payload, Mesh, Error))
    {
        return false;
    }

    for (FMeshAssetSlot& Slot : Mesh.MaterialSlots)
    {
        Slot.Material = FAssetRef();
    }

    return MeshAssets::Write(Mesh, Expected, Error) && Expected == After.Payload;
}

// The flags a material has for its textures' sake
static constexpr EMaterialFlags TEXTURE_FLAGS = EMaterialFlags::EnableNormalMapping | EMaterialFlags::EnableHeight | EMaterialFlags::EnableAlpha;

// A material without its textures: no texture, tile or route, emission a texture gave gone with it, and the rest as it was
static bool IsMaterialWithoutTextures(const FIncludedAsset& Before, const FIncludedAsset& After, FString& OutDifference)
{
    FJsonValue         BeforeDocument;
    FJsonValue         AfterDocument;
    FMaterialAssetData Textured;
    FMaterialAssetData Plain;
    FString            Error;
    if (!Json::Parse(FStringView(Before.Text), BeforeDocument) || !Json::Parse(FStringView(After.Text), AfterDocument) || !MaterialAssets::FromJson(BeforeDocument, Textured, Error) ||
        !MaterialAssets::FromJson(AfterDocument, Plain, Error))
    {
        OutDifference = FString::Printf(TEXT("it can't be read: %s"), *Error);
        return false;
    }

    for (int32 Slot = 0; Slot < EMaterialTextureSlot::Count; ++Slot)
    {
        if (Plain.Textures[Slot].IsSet())
        {
            OutDifference = FString::Printf(TEXT("its %s texture is kept"), MaterialAssets::GetTextureSlotName(EMaterialTextureSlot::Type(Slot)));
            return false;
        }
    }

    for (int32 Scalar = 0; Scalar < EMaterialScalar::Count; ++Scalar)
    {
        if (Plain.Info.Routes[Scalar].IsRouted())
        {
            OutDifference = FString::Printf(TEXT("its scalar %d is routed"), Scalar);
            return false;
        }
    }

    const bool bEmissiveTexture = Textured.EmissiveTexture.IsSet();
    const bool bEmission        = Plain.EmissiveColor.R != 0.0f || Plain.EmissiveColor.G != 0.0f || Plain.EmissiveColor.B != 0.0f;
    if (Plain.EmissiveTexture.IsSet() || Plain.TranslucencyTexture.IsSet() || !Plain.UDIMTiles.IsEmpty() || (bEmissiveTexture && bEmission))
    {
        OutDifference = FString(TEXT("its emissive or translucency texture, a tile or the emission its texture gave is kept"));
        return false;
    }

    // Everything else is the textured material's with what its textures gave taken off
    FMaterialAssetData Expected = Textured;
    for (int32 Slot = 0; Slot < EMaterialTextureSlot::Count; ++Slot)
    {
        Expected.Textures[Slot] = FAssetRef();
    }

    for (int32 Scalar = 0; Scalar < EMaterialScalar::Count; ++Scalar)
    {
        Expected.Info.Routes[Scalar] = Plain.Info.Routes[Scalar];
    }

    Expected.EmissiveTexture     = FAssetRef();
    Expected.TranslucencyTexture = FAssetRef();
    Expected.UDIMTiles.Clear();
    Expected.Info.MaterialFlags &= ~TEXTURE_FLAGS;
    Expected.EmissiveColor     = bEmissiveTexture ? Plain.EmissiveColor : Textured.EmissiveColor;
    Expected.EmissiveIntensity = bEmissiveTexture ? Plain.EmissiveIntensity : Textured.EmissiveIntensity;
    const FString Wanted = Json::ToString(MaterialAssets::ToJson(Expected));
    const FString Have   = Json::ToString(MaterialAssets::ToJson(Plain));
    if (Wanted != Have)
    {
        OutDifference = FString::Printf(TEXT("it's %s where the textured one without its textures is %s"), *Have, *Wanted);
        return false;
    }

    return true;
}

// The assets of an import with a kind left out against the import with everything: those IsLeftOut names gone, the rest as they were
template<typename LeftOutType>
static bool MatchesBaseline(const FIncludedImport& Baseline, const FIncludedImport& Import, const FString& Source, const CHAR_T* Setting, LeftOutType IsLeftOut, int32& OutNumLeftOut)
{
    const FString Name = File::ExtractFilename(Source);
    bool bMatches = true;
    OutNumLeftOut = 0;
    for (const TPair<const FString&, const FIncludedAsset&>& Pair : Baseline.Assets)
    {
        const FIncludedAsset* After = Import.Assets.Find(Pair.First);
        if (IsLeftOut(Pair.First, Pair.Second.Type))
        {
            ++OutNumLeftOut;
            if (After)
            {
                LOG_ERROR("%s without %s: '%s' is still written", *Name, Setting, *Pair.First);
                bMatches = false;
            }

            continue;
        }

        FString Difference;
        if (!After)
        {
            Difference = FString(TEXT("it isn't written"));
        }
        else if (CString::Strcmp(Setting, TEXT("ImportMaterials")) == 0 && Pair.Second.Type == EAssetType::Mesh)
        {
            Difference = IsMeshWithoutMaterials(Pair.Second, *After) ? FString() : FString(TEXT("it isn't the mesh without its materials"));
        }
        else if (CString::Strcmp(Setting, TEXT("ImportTextures")) == 0 && Pair.Second.Type == EAssetType::Material && Pair.Second.Text != After->Text)
        {
            IsMaterialWithoutTextures(Pair.Second, *After, Difference);
        }
        else if (Pair.Second.Payload != After->Payload || Pair.Second.Text != After->Text || Pair.Second.Type != After->Type)
        {
            Difference = FString(TEXT("it differs"));
        }

        if (!Difference.IsEmpty())
        {
            LOG_ERROR("%s without %s: '%s' isn't as it was: %s", *Name, Setting, *Pair.First, *Difference);
            bMatches = false;
        }
    }

    for (const TPair<const FString&, const FIncludedAsset&>& Pair : Import.Assets)
    {
        if (!Baseline.Assets.Find(Pair.First))
        {
            LOG_ERROR("%s without %s: '%s' is written, which the import with everything doesn't write", *Name, Setting, *Pair.First);
            bMatches = false;
        }
    }

    return bMatches;
}

bool ModelImportSettings_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("ModelImportSettingsTests.Scratch"));
    File::DeleteDirectoryTree(Root);

    // What Blender doesn't write: a stage of a ground, two native instances, a PointInstancer, a dome light and a volume, and a glTF of a ground
    // and a crowd of GPU instances
    const FString Extras = Root + TEXT("/Extras");
    TEST_EXPECT(File::CreateDirectoryTree(Extras));
    TEST_EXPECT(FPlatformFile::CopyFile(*(Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/OpenVDB/fluid_zip_16.vdb")), *(Extras + TEXT("/smoke.vdb")), true));
    TEST_EXPECT(TestFile::WriteText(Extras + TEXT("/sky.hdr"), TEXT("#?RADIANCE\n")));
    TEST_EXPECT(TestFile::WriteText(Extras + TEXT("/yard.usda"), TEXT(R"(#usda 1.0
(
    metersPerUnit = 1
    upAxis = "Y"
)

class Xform "StatueSource"
{
    def Mesh "Body"
    {
        int[] faceVertexCounts = [3]
        int[] faceVertexIndices = [0, 1, 2]
        point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
        uniform token subdivisionScheme = "none"
    }
}

def Xform "Yard"
{
    def Mesh "Ground"
    {
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-5, 0, -5), (5, 0, -5), (5, 0, 5), (-5, 0, 5)]
        uniform token subdivisionScheme = "none"
    }

    def Xform "StatueA" (
        instanceable = true
        references = </StatueSource>
    )
    {
        double3 xformOp:translate = (1, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }

    def Xform "StatueB" (
        instanceable = true
        references = </StatueSource>
    )
    {
        double3 xformOp:translate = (3, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }

    def PointInstancer "Scatter"
    {
        rel prototypes = [</Yard/Scatter/Prototypes/Pebble>]
        int[] protoIndices = [0, 0]
        point3f[] positions = [(0, 0, 0), (2, 0, 0)]

        def Scope "Prototypes"
        {
            def Mesh "Pebble"
            {
                int[] faceVertexCounts = [3]
                int[] faceVertexIndices = [0, 1, 2]
                point3f[] points = [(0, 0, 0), (0.2, 0, 0), (0, 0.2, 0)]
                uniform token subdivisionScheme = "none"
            }
        }
    }

    def DomeLight "Sky"
    {
        asset inputs:texture:file = @./sky.hdr@
    }

    def PortalLight "Window"
    {
    }

    def Volume "Smoke"
    {
        rel field:density = </Yard/Smoke/Density>

        def OpenVDBAsset "Density"
        {
            token fieldName = "density"
            asset filePath = @./smoke.vdb@
        }
    }
}
)")));

    // Two triangles, the ground's at the origin and the crowd's, and the crowd's two translations. The ground's material reads an image it has
    // no coordinates for, and one that has neither a URI nor a buffer view
    const char Buffer[] = "AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAAAAAACgQAAAAAAAAAAA";
    TEST_EXPECT(TestFile::WriteText(Extras + TEXT("/crowd.gltf"), FString(TEXT(R"({
        "asset": { "version": "2.0" },
        "extensionsUsed": [ "EXT_mesh_gpu_instancing" ],
        "scenes": [ { "nodes": [ 0, 1 ] } ],
        "nodes": [ { "name": "Ground", "mesh": 0 },
                   { "name": "Crowd", "mesh": 1, "extensions": { "EXT_mesh_gpu_instancing": { "attributes": { "TRANSLATION": 1 } } } } ],
        "meshes": [ { "name": "Ground", "primitives": [ { "attributes": { "POSITION": 0 }, "material": 0 } ] },
                    { "name": "Walker", "primitives": [ { "attributes": { "POSITION": 0 } } ] } ],
        "materials": [ { "name": "Turf", "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } }, "emissiveTexture": { "index": 1 } } ],
        "textures": [ { "source": 0 }, { "source": 1 } ],
        "images": [ { "name": "grass", "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==" },
                    { "name": "broken" } ],
        "buffers": [ { "uri": "data:application/octet-stream;base64,)")) + FString(Buffer) + FString(TEXT(R"(", "byteLength": 60 } ],
        "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 36 }, { "buffer": 0, "byteOffset": 36, "byteLength": 24 } ],
        "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
                       { "bufferView": 1, "componentType": 5126, "count": 2, "type": "VEC3" } ]
    })"))));

    // Which kind each asset is by the fixtures' names: the meshes not skinned, the one skinned where the format skins it, as OBJ and Alembic
    // hold Arm as a mesh of its own, and the meshes instancers place
    const TArray<FString> StaticMeshes   = { TEXT("Crate"), TEXT("Floor"), TEXT("Wave"), TEXT("Ground") };
    const TArray<FString> InstanceMeshes = { TEXT("StatueA_StatueA"), TEXT("Scatter_Pebble"), TEXT("Crowd_Walker") };

    struct FIncludeCase
    {
        const CHAR_T* Setting;

        /** @brief Text a warning the import with everything gives contains, which none may contain without the kind */
        TArray<FString> Warnings;
    };

    const FIncludeCase Cases[] =
    {
        { TEXT("ImportMeshes"),        { TEXT("geometry caches") } },
        { TEXT("ImportSkinnedMeshes"), { TEXT("skinned") } },
        { TEXT("ImportMaterials"),     { TEXT("uncompressed"), TEXT("neither a URI"), TEXT("one texel") } },
        { TEXT("ImportTextures"),      { TEXT("uncompressed"), TEXT("neither a URI"), TEXT("one texel") } },
        { TEXT("ImportLights"),        { TEXT("lights"), TEXT("portal") } },
        { TEXT("ImportCameras"),       { TEXT("cameras") } },
        { TEXT("ImportAnimations"),    { TEXT("animation"), TEXT("animates"), TEXT("poses the skeleton"), TEXT("geometry caches") } },
        { TEXT("ImportInstancers"),    { TEXT("instances") } },
        { TEXT("ImportVolumes"),       {} },
    };

    const auto IsLeftOut = [&](const CHAR_T* Setting, bool bSkins, const FString& Path, EAssetType Type)
    {
        const FString Name      = GetAssetName(Path);
        const auto    IsSetting = [Setting](const CHAR_T* Other) { return CString::Strcmp(Setting, Other) == 0; };
        const bool    bMesh     = Type == EAssetType::Mesh;
        const bool    bArm      = Name.Equals(TEXT("Arm"));
        return (IsSetting(TEXT("ImportMeshes")) && ((bMesh && (StaticMeshes.Contains(Name) || (bArm && !bSkins))) || Type == EAssetType::GeometryCache)) ||
               (IsSetting(TEXT("ImportSkinnedMeshes")) && bMesh && bArm && bSkins) ||
               (IsSetting(TEXT("ImportMaterials")) && (Type == EAssetType::Material || Type == EAssetType::Texture)) ||
               (IsSetting(TEXT("ImportTextures")) && Type == EAssetType::Texture) ||
               (IsSetting(TEXT("ImportLights")) && Type == EAssetType::Environment) ||
               (IsSetting(TEXT("ImportAnimations")) && (Type == EAssetType::Animation || Type == EAssetType::GeometryCache)) ||
               (IsSetting(TEXT("ImportInstancers")) && (Type == EAssetType::InstanceList || (bMesh && InstanceMeshes.Contains(Name)))) ||
               (IsSetting(TEXT("ImportVolumes")) && (Type == EAssetType::Volume || Type == EAssetType::VolumeSequence));
    };

    TEST_SECTION(TEXT("Each kind left out of every source is gone with its warnings, and everything else is as the import with everything writes it"));
    {
        const FString Sources[] = { GetIncludeFixture(TEXT("includes.fbx")), GetIncludeFixture(TEXT("includes.glb")), GetIncludeFixture(TEXT("includes.usda")),
                                    GetIncludeFixture(TEXT("includes.obj")), GetIncludeFixture(TEXT("includes.abc")), Extras + TEXT("/yard.usda"), Extras + TEXT("/crowd.gltf") };
        const bool Skins[] = { true, true, true, false, false, false, false };
        TMap<FString, int32> NumLeftOut;
        TMap<FString, int32> NumWarnedOf;
        for (int32 Index = 0; Index < static_cast<int32>(ARRAY_COUNT(Sources)); ++Index)
        {
            FIncludeProject Project(Root + FString::Printf(TEXT("/Project%d/Content"), Index));
            FIncludedImport Baseline;
            TEST_EXPECT(Project.Import(Sources[Index], FJsonValue::MakeObject(), Baseline));
            for (const FIncludeCase& Case : Cases)
            {
                FIncludedImport Import;
                const bool bImported = Project.Import(Sources[Index], MakeIncludes({ Case.Setting }), Import);
                int32      Count     = 0;

                // The import fails only where the kind is all the import with everything writes
                bool bAllLeftOut = !Baseline.Assets.IsEmpty();
                for (const TPair<const FString&, FIncludedAsset&>& Pair : Baseline.Assets)
                {
                    bAllLeftOut = bAllLeftOut && IsLeftOut(Case.Setting, Skins[Index], Pair.First, Pair.Second.Type);
                }

                TEST_EXPECT(bImported || bAllLeftOut);
                if (!bImported)
                {
                    continue;
                }

                const bool bMatches = MatchesBaseline(Baseline, Import, Sources[Index], Case.Setting, [&](const FString& Path, EAssetType Type) { return IsLeftOut(Case.Setting, Skins[Index], Path, Type); }, Count);
                TEST_EXPECT(bMatches);
                NumLeftOut.FindOrAdd(Case.Setting) += Count;

                for (const FString& Text : Case.Warnings)
                {
                    NumWarnedOf.FindOrAdd(Text) += HasWarning(Baseline.Result, *Text) ? 1 : 0;
                    TEST_EXPECT(!HasWarning(Import.Result, *Text));
                    if (HasWarning(Import.Result, *Text))
                    {
                        LOG_ERROR("Without %s, '%s' still warns of %s", Case.Setting, *Sources[Index], *Text);
                    }
                }

                // Nothing new is said: each warning is one the import with everything gives, or the count of what's placed that's still placed
                for (const FString& Warning : Import.Result.Warnings)
                {
                    const bool bKnown = Baseline.Result.Warnings.Contains(Warning) || Warning.StartsWith(TEXT("the nodes to import place"));
                    TEST_EXPECT(bKnown);
                    if (!bKnown)
                    {
                        LOG_ERROR("Without %s, '%s' warns: %s", Case.Setting, *Sources[Index], *Warning);
                    }
                }
            }
        }

        // Every kind is left out somewhere and warned of somewhere, so every check above has something to find
        for (const FIncludeCase& Case : Cases)
        {
            const int32* Count  = NumLeftOut.Find(Case.Setting);
            const bool   bAssets = Count && *Count > 0;
            TEST_EXPECT(bAssets || CString::Strcmp(Case.Setting, TEXT("ImportCameras")) == 0);
            for (const FString& Text : Case.Warnings)
            {
                const int32* Warned = NumWarnedOf.Find(Text);
                TEST_EXPECT(Warned && *Warned > 0);
                if (!Warned || *Warned == 0)
                {
                    LOG_ERROR("No source warns of '%s', which %s leaves out", *Text, Case.Setting);
                }
            }
        }
    }

    TEST_SECTION(TEXT("Each importer leaves out what's excluded as it reads, and keeps every node, so their paths are the same whatever's left out but instancers"));
    {
        FFBXImporter     FBX;
        FGLTFImporter    GLTF;
        FUSDImporter     USD;
        FOBJImporter     OBJ;
        FAlembicImporter Alembic;
        struct FImporterSource
        {
            FString         Path;
            IModelImporter* Importer;
        };

        const FImporterSource Sources[] =
        {
            { GetIncludeFixture(TEXT("includes.fbx")), &FBX }, { GetIncludeFixture(TEXT("includes.glb")), &GLTF }, { GetIncludeFixture(TEXT("includes.usda")), &USD },
            { GetIncludeFixture(TEXT("includes.obj")), &OBJ }, { GetIncludeFixture(TEXT("includes.abc")), &Alembic }, { Extras + TEXT("/yard.usda"), &USD },
            { Extras + TEXT("/crowd.gltf"), &GLTF },
        };

        const EMeshImportFlags Exclusions[] = { EMeshImportFlags::ExcludeMeshes, EMeshImportFlags::ExcludeSkinnedMeshes, EMeshImportFlags::ExcludeMaterials, EMeshImportFlags::ExcludeTextures,
                                                EMeshImportFlags::ExcludeLights, EMeshImportFlags::ExcludeCameras, EMeshImportFlags::ExcludeAnimations, EMeshImportFlags::ExcludeVolumes };
        const auto GetPaths = [](const FImportScene& Scene)
        {
            TArray<FString> Paths;
            for (int32 Node = 0; Node < Scene.Nodes.Size(); ++Node)
            {
                Paths.Add(FModelAssetFactory::GetNodePath(Scene, Node));
            }

            return Paths;
        };

        for (const FImporterSource& Source : Sources)
        {
            FImportScene Baseline;
            FString      Error;
            TEST_EXPECT(Source.Importer->ImportFromFile(FStringView(Source.Path), EMeshImportFlags::Default, Baseline, Error));
            for (EMeshImportFlags Exclusion : Exclusions)
            {
                FImportScene Scene;
                TEST_EXPECT(Source.Importer->ImportFromFile(FStringView(Source.Path), EMeshImportFlags::Default | Exclusion, Scene, Error));
                const bool bSamePaths = GetPaths(Scene) == GetPaths(Baseline);
                TEST_EXPECT(bSamePaths);
                if (!bSamePaths)
                {
                    LOG_ERROR("%s without 0x%x has other nodes", *File::ExtractFilename(Source.Path), static_cast<uint32>(Exclusion));
                }

                bool bLeftOut = true;
                for (const FImportNode& Node : Scene.Nodes)
                {
                    const bool bPlaced = Node.Mesh >= 0 && !Node.bPrototype;
                    bLeftOut = bLeftOut && !(Exclusion == EMeshImportFlags::ExcludeMeshes && bPlaced && !Node.bSkinned);
                    bLeftOut = bLeftOut && !(Exclusion == EMeshImportFlags::ExcludeSkinnedMeshes && bPlaced && Node.bSkinned);
                    bLeftOut = bLeftOut && !(Exclusion == EMeshImportFlags::ExcludeLights && Node.Light >= 0);
                    bLeftOut = bLeftOut && !(Exclusion == EMeshImportFlags::ExcludeCameras && Node.Camera >= 0);
                    bLeftOut = bLeftOut && !(Exclusion == EMeshImportFlags::ExcludeVolumes && Node.Volume >= 0);
                    bLeftOut = bLeftOut && !(Exclusion == EMeshImportFlags::ExcludeAnimations && Node.GeometryCache >= 0);
                }

                bLeftOut = bLeftOut && !(Exclusion == EMeshImportFlags::ExcludeLights && (!Scene.Lights.IsEmpty() || !Scene.Environments.IsEmpty()));
                bLeftOut = bLeftOut && !(Exclusion == EMeshImportFlags::ExcludeCameras && !Scene.Cameras.IsEmpty());
                bLeftOut = bLeftOut && !(Exclusion == EMeshImportFlags::ExcludeVolumes && !Scene.Volumes.IsEmpty());
                bLeftOut = bLeftOut && !(Exclusion == EMeshImportFlags::ExcludeAnimations && (!Scene.Animations.IsEmpty() || !Scene.GeometryCaches.IsEmpty()));
                TEST_EXPECT(bLeftOut);
                if (!bLeftOut)
                {
                    LOG_ERROR("%s without 0x%x still has what it leaves out", *File::ExtractFilename(Source.Path), static_cast<uint32>(Exclusion));
                }
            }

            // Without instancers, an instancer's node stays, but not the prototypes under it or a native instance's children
            FImportScene Scene;
            TEST_EXPECT(Source.Importer->ImportFromFile(FStringView(Source.Path), EMeshImportFlags::Default | EMeshImportFlags::ExcludeInstancers, Scene, Error));
            bool bPrototypes = false;
            for (const FImportNode& Node : Scene.Nodes)
            {
                bPrototypes = bPrototypes || Node.bPrototype;
            }

            TEST_EXPECT(Scene.Instancers.IsEmpty() && !bPrototypes);
        }

        // Lights and cameras aimed at targets: the warning of them goes with them, and so does Blender's light that casts nothing
        const FString Lights = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/FBX/lights_hand.fbx");
        FImportScene  Aimed;
        FImportScene  Unaimed;
        FString       Error;
        TEST_EXPECT(FBX.ImportFromFile(FStringView(Lights), EMeshImportFlags::Default, Aimed, Error) && !Aimed.Lights.IsEmpty() && !Aimed.Cameras.IsEmpty());
        TEST_EXPECT(Aimed.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("at targets")); }));
        TEST_EXPECT(FBX.ImportFromFile(FStringView(Lights), EMeshImportFlags::Default | EMeshImportFlags::ExcludeLights | EMeshImportFlags::ExcludeCameras, Unaimed, Error));
        TEST_EXPECT(Unaimed.Lights.IsEmpty() && Unaimed.Cameras.IsEmpty() && Unaimed.Nodes.Size() == Aimed.Nodes.Size());
        TEST_EXPECT(!Unaimed.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("at targets")); }));
    }

    TEST_SECTION(TEXT("An FBX imported with only its meshes gives mesh assets with the default material and no material or texture assets"));
    {
        FIncludeProject Project(Root + TEXT("/MeshesOnly/Content"));
        FIncludedImport Import;
        TEST_EXPECT(Project.Import(GetIncludeFixture(TEXT("includes.fbx")), MakeIncludes({ TEXT("ImportMaterials"), TEXT("ImportTextures"), TEXT("ImportAnimations"), TEXT("ImportLights"), TEXT("ImportCameras") }), Import));
        // Its skinned mesh, Arm, is one of them
        TEST_EXPECT(Import.Assets.Size() == 4 && Import.Result.Warnings.Size() == 1 && HasWarning(Import.Result, TEXT("1 skinned meshes")));
        const FIncludedAsset* Crate = Import.Assets.Find(FString(TEXT("Meshes/Crate.dxrasset")));
        FMeshAssetData        Mesh;
        FString               Error;
        TEST_EXPECT(Crate && MeshAssets::Read(Crate->Payload, Mesh, Error));
        TEST_EXPECT(Mesh.MaterialSlots.Size() == 1 && Mesh.MaterialSlots[0].Name.Equals(TEXT("Painted")) && !Mesh.MaterialSlots[0].Material.IsSet());
    }

    TEST_SECTION(TEXT("A file imported without its meshes gives only its materials and their textures"));
    {
        FIncludeProject Project(Root + TEXT("/MaterialsOnly/Content"));
        for (const CHAR_T* Name : { TEXT("includes.fbx"), TEXT("includes.glb"), TEXT("includes.usda"), TEXT("includes.obj") })
        {
            FIncludedImport Import;
            TEST_EXPECT(Project.Import(GetIncludeFixture(Name), MakeIncludes({ TEXT("ImportMeshes"), TEXT("ImportSkinnedMeshes"), TEXT("ImportAnimations") }), Import));
            int32 NumMaterials = 0;
            int32 NumTextures  = 0;
            for (const TPair<const FString&, FIncludedAsset&>& Pair : Import.Assets)
            {
                NumMaterials += Pair.Second.Type == EAssetType::Material ? 1 : 0;
                NumTextures  += Pair.Second.Type == EAssetType::Texture ? 1 : 0;
            }

            TEST_EXPECT(NumMaterials == 2 && NumTextures == 2 && Import.Assets.Size() == 4);
        }
    }

    TEST_SECTION(TEXT("A combined mesh leaves out what's left out too: without the skinned meshes the FBX's combines three meshes of its four"));
    {
        FIncludeProject Project(Root + TEXT("/Combined/Content"));
        FJsonValue      Combine = FJsonValue::MakeObject();
        Combine.AddMember(TEXT("Mode"), FJsonValue(TEXT("Combine")));
        FJsonValue Unskinned = MakeIncludes({ TEXT("ImportSkinnedMeshes") });
        Unskinned.AddMember(TEXT("Mode"), FJsonValue(TEXT("Combine")));

        FIncludedImport All;
        FIncludedImport Three;
        FMeshAssetData  AllMesh;
        FMeshAssetData  ThreeMesh;
        FString         Error;
        TEST_EXPECT(Project.Import(GetIncludeFixture(TEXT("includes.fbx")), Combine, All) && Project.Import(GetIncludeFixture(TEXT("includes.fbx")), Unskinned, Three));
        const FIncludedAsset* AllAsset   = All.Assets.Find(FString(TEXT("Meshes/includes.dxrasset")));
        const FIncludedAsset* ThreeAsset = Three.Assets.Find(FString(TEXT("Meshes/includes.dxrasset")));
        TEST_EXPECT(AllAsset && ThreeAsset && MeshAssets::Read(AllAsset->Payload, AllMesh, Error) && MeshAssets::Read(ThreeAsset->Payload, ThreeMesh, Error));
        TEST_EXPECT(ThreeMesh.Mesh.Indices.Size() > 0 && ThreeMesh.Mesh.Indices.Size() < AllMesh.Mesh.Indices.Size());
    }

    TEST_SECTION(TEXT("Without textures, a material that has them keeps its factors, and the emission its texture gave goes with it"));
    {
        FIncludeProject Project(Root + TEXT("/Untextured/Content"));
        FIncludedImport Import;
        TEST_EXPECT(Project.Import(GetIncludeFixture(TEXT("includes.glb")), MakeIncludes({ TEXT("ImportTextures") }), Import));
        const FIncludedAsset* Painted = Import.Assets.Find(FString(TEXT("Materials/Painted.dxrmaterial")));
        FJsonValue            Document;
        FMaterialAssetData    Material;
        FString               Error;
        TEST_EXPECT(Painted && Json::Parse(FStringView(Painted->Text), Document) && MaterialAssets::FromJson(Document, Material, Error));
        TEST_EXPECT(!Material.Textures[EMaterialTextureSlot::BaseColor].IsSet() && !Material.EmissiveTexture.IsSet());
        TEST_EXPECT(Material.EmissiveColor.R == 0.0f && Material.EmissiveColor.G == 0.0f && Material.EmissiveColor.B == 0.0f);
    }

    TEST_SECTION(TEXT("Without textures, those a material names that aren't there aren't looked for, so nothing is said of them"));
    {
        const FString Missing = Root + TEXT("/Missing");
        TEST_EXPECT(File::CreateDirectoryTree(Missing));
        TEST_EXPECT(TestFile::WriteText(Missing + TEXT("/missing.mtl"), TEXT("newmtl Gone\nmap_Kd textures/gone.png\nmap_Ns /nowhere/also_gone.png\n")));
        TEST_EXPECT(TestFile::WriteText(Missing + TEXT("/missing.obj"), TEXT("mtllib missing.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 0 1\nusemtl Gone\nf 1/1 2/2 3/3\n")));
        FIncludeProject Project(Root + TEXT("/MissingGame/Content"));
        FIncludedImport With;
        FIncludedImport Without;
        TEST_EXPECT(Project.Import(Missing + TEXT("/missing.obj"), FJsonValue::MakeObject(), With) && HasWarning(With.Result, TEXT("gone.png")));
        TEST_EXPECT(Project.Import(Missing + TEXT("/missing.obj"), MakeIncludes({ TEXT("ImportTextures") }), Without) && !HasWarning(Without.Result, TEXT("gone")));
    }

    TEST_SECTION(TEXT("Without meshes, what an OBJ's meshes would leave out, its lines and points, isn't said"));
    {
        const FString Lines = Root + TEXT("/Lines");
        TEST_EXPECT(File::CreateDirectoryTree(Lines));
        TEST_EXPECT(TestFile::WriteText(Lines + TEXT("/lines.mtl"), TEXT("newmtl Ink\nKd 0.1 0.1 0.1\n")));
        TEST_EXPECT(TestFile::WriteText(Lines + TEXT("/lines.obj"), TEXT("mtllib lines.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl Ink\nf 1 2 3\nl 1 2\np 3\n")));
        FIncludeProject Project(Root + TEXT("/LinesGame/Content"));
        FIncludedImport With;
        FIncludedImport Without;
        TEST_EXPECT(Project.Import(Lines + TEXT("/lines.obj"), FJsonValue::MakeObject(), With) && HasWarning(With.Result, TEXT("1 lines, 1 points")));
        TEST_EXPECT(Project.Import(Lines + TEXT("/lines.obj"), MakeIncludes({ TEXT("ImportMeshes") }), Without) && !HasWarning(Without.Result, TEXT("lines")));
        TEST_EXPECT(Without.Assets.Size() == 1 && Without.Assets.Find(FString(TEXT("Materials/Ink.dxrmaterial"))));
    }

    TEST_SECTION(TEXT("A material file imports nothing without its materials, and without textures its materials alone, nothing said of the textures"));
    {
        const FString Library = Root + TEXT("/Library");
        TEST_EXPECT(File::CreateDirectoryTree(Library));
        TEST_EXPECT(FPlatformFile::CopyFile(*GetIncludeFixture(TEXT("paint.png")), *(Library + TEXT("/paint.png")), true));
        TEST_EXPECT(TestFile::WriteText(Library + TEXT("/library.mtlx"), TEXT(R"(<?xml version="1.0"?>
<materialx version="1.39">
  <image name="paint" type="color3">
    <input name="file" type="filename" value="paint.png" colorspace="acescg" />
  </image>
  <standard_surface name="Surface" type="surfaceshader">
    <input name="base_color" type="color3" nodename="paint" />
  </standard_surface>
  <surfacematerial name="Painted" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="Surface" />
  </surfacematerial>
</materialx>
)")));
        FIncludeProject Project(Root + TEXT("/LibraryGame/Content"));
        FIncludedImport All;
        FIncludedImport Untextured;
        FIncludedImport None;
        TEST_EXPECT(Project.Import(Library + TEXT("/library.mtlx"), FJsonValue::MakeObject(), All) && All.Assets.Size() == 2 && HasWarning(All.Result, TEXT("acescg")));
        TEST_EXPECT(Project.Import(Library + TEXT("/library.mtlx"), MakeIncludes({ TEXT("ImportTextures") }), Untextured) && Untextured.Assets.Size() == 1);
        TEST_EXPECT(!HasWarning(Untextured.Result, TEXT("acescg")));
        TEST_EXPECT(Untextured.Assets.Find(FString(TEXT("Materials/Painted.dxrmaterial"))));
        TEST_EXPECT(!Project.Import(Library + TEXT("/library.mtlx"), MakeIncludes({ TEXT("ImportMaterials") }), None) && None.Result.Message.Contains(TEXT("nothing a model import writes")));
    }

    TEST_SECTION(TEXT("USD's purposes one by one through the settings, as OpenUSD shows them, and the older KeepProxiesAndGuides read as proxies and guides"));
    {
        const FString Purposes = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD/purposes.usda");
        FJsonValue    Expected;
        TEST_EXPECT(Json::LoadFromFile(File::GetDirectoryOf(Purposes) + TEXT("/purposes.results.json"), Expected));

        FIncludeProject Project(Root + TEXT("/PurposesGame/Content"));
        for (int32 Combination = 0; Combination < 8; ++Combination)
        {
            const bool bRender = (Combination & 1) != 0;
            const bool bProxy  = (Combination & 2) != 0;
            const bool bGuide  = (Combination & 4) != 0;
            FJsonValue Settings = FJsonValue::MakeObject();
            Settings.AddMember(TEXT("ImportRenderPurpose"), FJsonValue(bRender));
            Settings.AddMember(TEXT("ImportProxyPurpose"), FJsonValue(bProxy));
            Settings.AddMember(TEXT("ImportGuidePurpose"), FJsonValue(bGuide));

            TArray<FString> Shown;
            for (int32 Member = 0; Member < Expected.NumMembers(); ++Member)
            {
                const FString Purpose = Expected.GetMemberValue(Member).Find(TEXT("purpose"))->GetStringOr(TEXT(""));
                const bool    bKept   = Purpose == TEXT("default") || (Purpose == TEXT("render") && bRender) || (Purpose == TEXT("proxy") && bProxy) || (Purpose == TEXT("guide") && bGuide);
                if (bKept && Expected.GetMemberValue(Member).Find(TEXT("effective"))->GetBoolOr(false))
                {
                    Shown.Add(Expected.GetMemberName(Member));
                }
            }

            Shown.SortWithPredicate([](const FString& Left, const FString& Right) { return Left.Compare(Right) < 0; });
            FIncludedImport Import;
            TEST_EXPECT(Project.Import(Purposes, Settings, Import) && GetMeshNames(Import) == Shown);
        }

        FJsonValue Old = FJsonValue::MakeObject();
        Old.AddMember(TEXT("KeepProxiesAndGuides"), FJsonValue(true));
        FJsonValue New = FJsonValue::MakeObject();
        New.AddMember(TEXT("ImportProxyPurpose"), FJsonValue(true));
        New.AddMember(TEXT("ImportGuidePurpose"), FJsonValue(true));
        FIncludedImport OldImport;
        FIncludedImport NewImport;
        TEST_EXPECT(Project.Import(Purposes, Old, OldImport) && Project.Import(Purposes, New, NewImport) && GetMeshNames(OldImport) == GetMeshNames(NewImport));
        TEST_EXPECT(GetMeshNames(OldImport).Contains(FString(TEXT("ProxyBody"))) && GetMeshNames(OldImport).Contains(FString(TEXT("GuideShown"))));
    }

    TEST_SECTION(TEXT("USD's payloads left out are neither composed nor read, so a payload's file isn't one the import depends on"));
    {
        const FString Stage = Root + TEXT("/Payloads");
        TEST_EXPECT(File::CreateDirectoryTree(Stage));
        TEST_EXPECT(TestFile::WriteText(Stage + TEXT("/statue.usda"), TEXT(R"(#usda 1.0
(
    defaultPrim = "Statue"
    metersPerUnit = 1
    upAxis = "Y"
)

def Xform "Statue"
{
    def Mesh "Body"
    {
        int[] faceVertexCounts = [3]
        int[] faceVertexIndices = [0, 1, 2]
        point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
        uniform token subdivisionScheme = "none"
    }
}
)")));
        TEST_EXPECT(TestFile::WriteText(Stage + TEXT("/garden.usda"), TEXT(R"(#usda 1.0
(
    metersPerUnit = 1
    upAxis = "Y"
)

def Xform "Garden"
{
    def Mesh "Lawn"
    {
        int[] faceVertexCounts = [3]
        int[] faceVertexIndices = [0, 1, 2]
        point3f[] points = [(0, 0, 0), (5, 0, 0), (0, 0, 5)]
        uniform token subdivisionScheme = "none"
    }

    def Xform "Statue" (
        payload = @./statue.usda@
    )
    {
    }
}
)")));
        FIncludeProject Project(Root + TEXT("/PayloadsGame/Content"));
        FIncludedImport Loaded;
        FIncludedImport Unloaded;
        TEST_EXPECT(Project.Import(Stage + TEXT("/garden.usda"), FJsonValue::MakeObject(), Loaded) && GetMeshNames(Loaded) == TArray<FString>({ FString(TEXT("Body")), FString(TEXT("Lawn")) }));
        TEST_EXPECT(Project.Import(Stage + TEXT("/garden.usda"), MakeIncludes({ TEXT("ImportPayloads") }), Unloaded) && GetMeshNames(Unloaded) == TArray<FString>({ FString(TEXT("Lawn")) }));

        FAssetMetadata Metadata;
        FString        Error;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Project.GetContent() + TEXT("/Model/Meshes/Lawn.dxrasset"), Metadata, Error));
        TEST_EXPECT(!Metadata.CompanionFiles.ContainsWithPredicate([](const FAssetSourceFile& Companion) { return Companion.File.EndsWith(TEXT("statue.usda")); }));
    }

    TEST_SECTION(TEXT("A glTF's scene by its name or index, said of only when the default is taken, and one the file hasn't refused"));
    {
        TEST_EXPECT(TestFile::WriteText(Extras + TEXT("/sky.gltf"), FString(TEXT(R"({
            "asset": { "version": "2.0" },
            "scene": 0,
            "scenes": [ { "name": "Day", "nodes": [ 0 ] }, { "name": "Night", "nodes": [ 1 ] } ],
            "nodes": [ { "name": "Sun", "mesh": 0 }, { "name": "Moon", "mesh": 1 } ],
            "meshes": [ { "name": "Sun", "primitives": [ { "attributes": { "POSITION": 0 } } ] }, { "name": "Moon", "primitives": [ { "attributes": { "POSITION": 0 } } ] } ],
            "buffers": [ { "uri": "data:application/octet-stream;base64,)")) + FString(Buffer) + FString(TEXT(R"(", "byteLength": 60 } ],
            "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 36 } ],
            "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] } ]
        })"))));
        FIncludeProject Project(Root + TEXT("/SkyGame/Content"));
        const auto WithScene = [](const CHAR_T* Scene)
        {
            FJsonValue Settings = FJsonValue::MakeObject();
            Settings.AddMember(TEXT("GLTFScene"), FJsonValue(Scene));
            return Settings;
        };

        FIncludedImport Day;
        FIncludedImport Night;
        FIncludedImport Numbered;
        FIncludedImport Dusk;
        TEST_EXPECT(Project.Import(Extras + TEXT("/sky.gltf"), FJsonValue::MakeObject(), Day) && GetMeshNames(Day) == TArray<FString>({ FString(TEXT("Sun")) }) && HasWarning(Day.Result, TEXT("has 2 scenes")));
        TEST_EXPECT(Project.Import(Extras + TEXT("/sky.gltf"), WithScene(TEXT("Night")), Night) && GetMeshNames(Night) == TArray<FString>({ FString(TEXT("Moon")) }) && !HasWarning(Night.Result, TEXT("scenes")));
        TEST_EXPECT(Project.Import(Extras + TEXT("/sky.gltf"), WithScene(TEXT("1")), Numbered) && GetMeshNames(Numbered) == TArray<FString>({ FString(TEXT("Moon")) }));
        TEST_EXPECT(!Project.Import(Extras + TEXT("/sky.gltf"), WithScene(TEXT("Dusk")), Dusk) && Dusk.Result.Message.Contains(TEXT("'Dusk'")));
    }

    TEST_SECTION(TEXT("An FBX's animation stacks by name, one the file hasn't refused unless animations are left out"));
    {
        FFBXImporter  FBX;
        FImportScene  Every;
        FString       Error;
        const FString Source = GetIncludeFixture(TEXT("includes.fbx"));
        // Blender writes each action once for every object that can play it: the crate's for the crate and the rig, and the rig's
        TEST_EXPECT(FBX.ImportFromFile(FStringView(Source), EMeshImportFlags::Default, Every, Error) && Every.Animations.Size() == 3);

        FModelImportOptions Options;
        FImportScene        Chosen;
        Options.FBXAnimationStacks.Add(Every.Animations.Size() == 3 ? Every.Animations[1].Name : FString());
        TEST_EXPECT(FBX.ImportFromFile(FStringView(Source), Options, Chosen, Error) && Chosen.Animations.Size() == 1 && Every.Animations.Size() == 3 && Chosen.Animations[0].Name == Every.Animations[1].Name);

        FImportScene Missing;
        Options.FBXAnimationStacks = { FString(TEXT("Nope")) };
        TEST_EXPECT(!FBX.ImportFromFile(FStringView(Source), Options, Missing, Error) && Error.Contains(TEXT("'Nope'")));
        Options.Flags |= EMeshImportFlags::ExcludeAnimations;
        TEST_EXPECT(FBX.ImportFromFile(FStringView(Source), Options, Missing, Error) && Missing.Animations.IsEmpty());

        // Through the settings
        FIncludeProject Project(Root + TEXT("/StacksGame/Content"));
        FJsonValue      Settings = FJsonValue::MakeObject();
        FJsonValue      Stacks   = FJsonValue::MakeArray();
        Stacks.Add(FJsonValue(Every.Animations.Size() == 3 ? Every.Animations[0].Name : FString()));
        Settings.AddMember(TEXT("FBXAnimationStacks"), ::Move(Stacks));
        FIncludedImport Import;
        int32           NumAnimations = 0;
        TEST_EXPECT(Project.Import(Source, Settings, Import));
        for (const TPair<const FString&, FIncludedAsset&>& Pair : Import.Assets)
        {
            NumAnimations += Pair.Second.Type == EAssetType::Animation ? 1 : 0;
        }

        TEST_EXPECT(NumAnimations == 1);
    }

    TEST_SECTION(TEXT("An Alembic's time range bounds its first frame, its caches' frames and its animations, and one outside the archive is refused"));
    {
        FAlembicImporter Alembic;
        const FString    Source = GetIncludeFixture(TEXT("includes.abc"));
        FImportScene     Whole;
        FString          Error;
        TEST_EXPECT(Alembic.ImportFromFile(FStringView(Source), EMeshImportFlags::Default, Whole, Error) && !Whole.GeometryCaches.IsEmpty() && !Whole.Animations.IsEmpty());

        // Blender writes frame f at f / 24 s; from 3 to 6 are four frames, and a start between frames starts at the next
        FModelImportOptions Options;
        Options.AlembicStartTime = 3.0 / 24.0;
        Options.AlembicEndTime   = 6.0 / 24.0;
        FImportScene Range;
        TEST_EXPECT(Alembic.ImportFromFile(FStringView(Source), Options, Range, Error) && !Range.GeometryCaches.IsEmpty() && !Range.Animations.IsEmpty());
        for (const FImportGeometryCache& Cache : Range.GeometryCaches)
        {
            TEST_EXPECT(Cache.Desc.NumFrames == 4);
        }

        TEST_EXPECT(!Range.Animations.IsEmpty() && Math::Abs(Range.Animations[0].StartTime - 3.0 / 24.0) < 1.0e-9 && Math::Abs(Range.Animations[0].EndTime - 6.0 / 24.0) < 1.0e-9);

        FImportScene Between;
        Options.AlembicStartTime = 2.4 / 24.0;
        TEST_EXPECT(Alembic.ImportFromFile(FStringView(Source), Options, Between, Error));
        const auto FindWave = [](const FImportScene& Scene) -> const FMeshData*
        {
            for (const FImportNode& Node : Scene.Nodes)
            {
                if (Node.Name == TEXT("Wave") && Node.Mesh >= 0)
                {
                    return &Scene.Meshes[Node.Mesh];
                }
            }

            return nullptr;
        };

        const FMeshData* WaveWhole   = FindWave(Whole);
        const FMeshData* WaveRange   = FindWave(Range);
        const FMeshData* WaveBetween = FindWave(Between);
        TEST_EXPECT(WaveWhole && WaveRange && WaveBetween);
        TEST_EXPECT(WaveRange && WaveBetween && WaveRange->Vertices.Size() == WaveBetween->Vertices.Size() && Memory::Memcmp(WaveRange->Vertices.Data(), WaveBetween->Vertices.Data(), WaveRange->Vertices.Size() * sizeof(FSourceVertex)) == 0);
        TEST_EXPECT(WaveWhole && WaveRange && (WaveWhole->Vertices.Size() != WaveRange->Vertices.Size() || Memory::Memcmp(WaveWhole->Vertices.Data(), WaveRange->Vertices.Data(), WaveRange->Vertices.Size() * sizeof(FSourceVertex)) != 0));

        FImportScene Outside;
        Options.AlembicStartTime = 100.0;
        Options.AlembicEndTime   = 200.0;
        TEST_EXPECT(!Alembic.ImportFromFile(FStringView(Source), Options, Outside, Error) && Error.Contains(TEXT("outside the archive")));

        // Through the settings, the caches written hold the frames within
        FIncludeProject Project(Root + TEXT("/TimeGame/Content"));
        FJsonValue      Settings = FJsonValue::MakeObject();
        Settings.AddMember(TEXT("AlembicStartTime"), FJsonValue(3.0 / 24.0));
        Settings.AddMember(TEXT("AlembicEndTime"), FJsonValue(6.0 / 24.0));
        FIncludedImport      Import;
        FGeometryCacheReader Reader;
        TEST_EXPECT(Project.Import(Source, Settings, Import) && Reader.OpenAsset(Project.GetContent() + TEXT("/Model/GeometryCaches/Wave.dxrasset"), Error) && Reader.GetNumFrames() == 4);
    }

    TEST_SECTION(TEXT("A scale and an up axis change every mesh, prototype and instance the import writes and every frame of its caches, each axis from the up axis the source has to the one asked for"));
    {
        // In the engine's space, mirrored in Z: a Y-up source taken as Z-up has (x, y, z) at (x, -z, y), and a Z-up one taken as Y-up at
        // (x, z, -y); asking for the up axis the source has changes nothing
        struct FTurnCase
        {
            FString       Source;
            const CHAR_T* UpAxis;
            int32         Axes[3];
            float         Signs[3];
            float         Scale;
            const CHAR_T* Mode;
        };

        const FTurnCase TurnCases[] =
        {
            { GetIncludeFixture(TEXT("includes.obj")), TEXT("Z"), { 0, 2, 1 }, { 1.0f, -1.0f, 1.0f }, 1.0f, TEXT("Separate") },
            { GetIncludeFixture(TEXT("includes.glb")), TEXT("Z"), { 0, 2, 1 }, { 1.0f, -1.0f, 1.0f }, 1.0f, TEXT("Separate") },
            { GetIncludeFixture(TEXT("includes.fbx")), TEXT("Z"), { 0, 2, 1 }, { 1.0f, -1.0f, 1.0f }, 1.0f, TEXT("Separate") },
            { GetIncludeFixture(TEXT("includes.fbx")), TEXT("Z"), { 0, 2, 1 }, { 1.0f, -1.0f, 1.0f }, 3.0f, TEXT("Combine") },
            { GetIncludeFixture(TEXT("includes_zup.fbx")), TEXT("Z"), { 0, 1, 2 }, { 1.0f, 1.0f, 1.0f }, 1.0f, TEXT("Combine") },
            { GetIncludeFixture(TEXT("includes.abc")), TEXT("Z"), { 0, 2, 1 }, { 1.0f, -1.0f, 1.0f }, 1.0f, TEXT("Separate") },
            { GetIncludeFixture(TEXT("includes.usda")), TEXT("Y"), { 0, 2, 1 }, { 1.0f, 1.0f, -1.0f }, 1.0f, TEXT("Separate") },
            { GetIncludeFixture(TEXT("includes.usda")), TEXT("Z"), { 0, 1, 2 }, { 1.0f, 1.0f, 1.0f }, 1.0f, TEXT("Separate") },
            { GetIncludeFixture(TEXT("includes.glb")), TEXT("Y"), { 0, 1, 2 }, { 1.0f, 1.0f, 1.0f }, 2.0f, TEXT("Separate") },
            { Extras + TEXT("/yard.usda"), TEXT("Source"), { 0, 1, 2 }, { 1.0f, 1.0f, 1.0f }, 0.5f, TEXT("Separate") },
        };

        for (int32 Index = 0; Index < static_cast<int32>(ARRAY_COUNT(TurnCases)); ++Index)
        {
            const FTurnCase& Case = TurnCases[Index];
            FIncludeProject  Project(Root + FString::Printf(TEXT("/Turned%d/Content"), Index));
            FJsonValue       Settings = FJsonValue::MakeObject();
            FJsonValue       Plain    = FJsonValue::MakeObject();
            Settings.AddMember(TEXT("UpAxis"), FJsonValue(Case.UpAxis));
            Settings.AddMember(TEXT("Scale"), FJsonValue(static_cast<double>(Case.Scale)));
            Settings.AddMember(TEXT("Mode"), FJsonValue(Case.Mode));
            Plain.AddMember(TEXT("Mode"), FJsonValue(Case.Mode));
            FIncludedImport Baseline;
            FIncludedImport Turned;
            TEST_EXPECT(Project.Import(Case.Source, Plain, Baseline));

            // Each cache's last frame, read before the turned import writes over it
            TMap<FString, FGeometryCacheFrame> BaselineFrames;
            for (const TPair<const FString&, FIncludedAsset&>& Pair : Baseline.Assets)
            {
                FGeometryCacheReader Reader;
                FString              Error;
                if (Pair.Second.Type == EAssetType::GeometryCache && Reader.OpenAsset(Project.GetContent() + TEXT("/Model/") + Pair.First, Error))
                {
                    TEST_EXPECT(Reader.ReadFrame(Reader.GetNumFrames() - 1, BaselineFrames.FindOrAdd(Pair.First), Error));
                }
            }

            TEST_EXPECT(Project.Import(Case.Source, Settings, Turned));

            int32 NumMeshes = 0;
            bool  bTurned   = true;
            for (const TPair<const FString&, FIncludedAsset&>& Pair : Baseline.Assets)
            {
                const FIncludedAsset* After = Turned.Assets.Find(Pair.First);
                if (Pair.Second.Type == EAssetType::Mesh)
                {
                    const TArray<float> Before   = GetPositions(Pair.Second);
                    const TArray<float> Positions = After ? GetPositions(*After) : TArray<float>();
                    bTurned = bTurned && !Before.IsEmpty() && Before.Size() == Positions.Size();
                    for (int32 Value = 0; bTurned && Value < Before.Size(); Value += 3)
                    {
                        const FVector3 Want = TurnPosition(&Before[Value], Case.Axes, Case.Signs, Case.Scale);
                        bTurned = Math::Abs(Positions[Value] - Want.X) < 1.0e-5f && Math::Abs(Positions[Value + 1] - Want.Y) < 1.0e-5f && Math::Abs(Positions[Value + 2] - Want.Z) < 1.0e-5f;
                    }

                    ++NumMeshes;
                }
                else if (Pair.Second.Type == EAssetType::InstanceList)
                {
                    FInstanceListAssetData BeforeList;
                    FInstanceListAssetData AfterList;
                    FString                Error;
                    bTurned = bTurned && After && InstanceListAssets::Read(Pair.Second.Payload, BeforeList, Error) && InstanceListAssets::Read(After->Payload, AfterList, Error) &&
                              AfterList.Positions.Size() == BeforeList.Positions.Size();
                    for (int32 Instance = 0; bTurned && Instance < BeforeList.Positions.Size(); ++Instance)
                    {
                        const float    Position[3] = { BeforeList.Positions[Instance].X, BeforeList.Positions[Instance].Y, BeforeList.Positions[Instance].Z };
                        const FVector3 Want        = TurnPosition(Position, Case.Axes, Case.Signs, Case.Scale);
                        bTurned = (AfterList.Positions[Instance] - Want).GetLength() < 1.0e-5f;
                    }
                }
                else if (Pair.Second.Type == EAssetType::GeometryCache)
                {
                    // Quantized against each frame's bounds, so alike to a part in a few thousand of them
                    FGeometryCacheReader       Reader;
                    FGeometryCacheFrame        AfterFrame;
                    FString                    Error;
                    const FGeometryCacheFrame* BeforeFrame = BaselineFrames.Find(Pair.First);
                    bTurned = bTurned && BeforeFrame && Reader.OpenAsset(Project.GetContent() + TEXT("/Model/") + Pair.First, Error) && Reader.ReadFrame(Reader.GetNumFrames() - 1, AfterFrame, Error);
                    bTurned = bTurned && AfterFrame.Positions.Size() == BeforeFrame->Positions.Size();
                    float Size = 0.0f;
                    for (int32 Axis = 0; bTurned && Axis < 3; ++Axis)
                    {
                        Size = Math::Max(Size, (BeforeFrame->BoundsMax[Axis] - BeforeFrame->BoundsMin[Axis]) * Case.Scale);
                    }

                    for (int32 Value = 0; bTurned && Value < AfterFrame.Positions.Size(); Value += 3)
                    {
                        const FVector3 Want = TurnPosition(&BeforeFrame->Positions[Value], Case.Axes, Case.Signs, Case.Scale);
                        bTurned = (FVector3(AfterFrame.Positions[Value], AfterFrame.Positions[Value + 1], AfterFrame.Positions[Value + 2]) - Want).GetLength() < Size * 1.0e-3f + 1.0e-5f;
                    }
                }
            }

            TEST_EXPECT(NumMeshes > 0 && bTurned);
            if (!bTurned)
            {
                LOG_ERROR("%s with UpAxis %s and scale %g isn't turned as it should be", *File::ExtractFilename(Case.Source), Case.UpAxis, Case.Scale);
            }
        }
    }

    TEST_SECTION(TEXT("Computed normals are smooth to the angle asked, and normals from smoothing groups follow OBJ's s and FBX's smoothing, computed where a source has none"));
    {
        const FString Cubes = Root + TEXT("/Cubes");
        TEST_EXPECT(File::CreateDirectoryTree(Cubes));
        const FString Points = TEXT("v -1 -1 -1\nv 1 -1 -1\nv 1 1 -1\nv -1 1 -1\nv -1 -1 1\nv 1 -1 1\nv 1 1 1\nv -1 1 1\n");
        const FString Faces  = TEXT("f 1 4 3 2\nf 5 6 7 8\nf 1 2 6 5\nf 2 3 7 6\nf 3 4 8 7\nf 4 1 5 8\n");
        TEST_EXPECT(TestFile::WriteText(Cubes + TEXT("/plain.obj"), Points + Faces));
        TEST_EXPECT(TestFile::WriteText(Cubes + TEXT("/smooth.obj"), Points + TEXT("vn 0 0 -1\nvn 0 0 1\nvn 0 -1 0\nvn 1 0 0\nvn 0 1 0\nvn -1 0 0\ns 1\n") +
            TEXT("f 1//1 4//1 3//1 2//1\nf 5//2 6//2 7//2 8//2\nf 1//3 2//3 6//3 5//3\nf 2//4 3//4 7//4 6//4\nf 3//5 4//5 8//5 7//5\nf 4//6 1//6 5//6 8//6\n")));
        TEST_EXPECT(TestFile::WriteText(Cubes + TEXT("/two.mtl"), TEXT("newmtl Red\nKd 1 0 0\n\nnewmtl Blue\nKd 0 0 1\n")));
        TEST_EXPECT(TestFile::WriteText(Cubes + TEXT("/two.obj"), TEXT("mtllib two.mtl\n") + Points + TEXT("usemtl Red\nf 1 4 3 2\nf 5 6 7 8\nf 1 2 6 5\nusemtl Blue\nf 2 3 7 6\nf 3 4 8 7\nf 4 1 5 8\n")));
        TEST_EXPECT(TestFile::WriteText(Cubes + TEXT("/lid.obj"), Points + TEXT("s 1\nf 1 4 3 2\nf 1 2 6 5\nf 2 3 7 6\nf 3 4 8 7\nf 4 1 5 8\ns 2\nf 5 6 7 8\n")));

        FIncludeProject Project(Root + TEXT("/CubesGame/Content"));
        const auto CountVertices = [&Project](const FString& Source, const CHAR_T* Normals, double Angle, FIncludedImport& OutImport)
        {
            FJsonValue Settings = FJsonValue::MakeObject();
            Settings.AddMember(TEXT("Normals"), FJsonValue(Normals));
            Settings.AddMember(TEXT("NormalSmoothingAngle"), FJsonValue(Angle));
            int32 Count = 0;
            if (Project.Import(Source, Settings, OutImport))
            {
                for (const TPair<const FString&, FIncludedAsset&>& Pair : OutImport.Assets)
                {
                    Count += Pair.Second.Type == EAssetType::Mesh ? GetVertexCount(Pair.Second) : 0;
                }
            }

            return Count;
        };

        // A cube's faces meet at right angles: hard to 60 degrees, 24 vertices, and smooth over every edge to 180, 8
        FIncludedImport Import;
        TEST_EXPECT(CountVertices(Cubes + TEXT("/plain.obj"), TEXT("Import"), 60.0, Import) == 24);
        TEST_EXPECT(CountVertices(Cubes + TEXT("/plain.obj"), TEXT("Compute"), 60.0, Import) == 24);
        TEST_EXPECT(CountVertices(Cubes + TEXT("/plain.obj"), TEXT("Compute"), 180.0, Import) == 8);
        TEST_EXPECT(CountVertices(Cubes + TEXT("/smooth.obj"), TEXT("Import"), 60.0, Import) == 24);

        // Its one group smooths it whatever its vn says, and a lid of a group of its own stays apart
        TEST_EXPECT(CountVertices(Cubes + TEXT("/smooth.obj"), TEXT("SmoothingGroups"), 60.0, Import) == 8 && !HasWarning(Import.Result, TEXT("smoothing groups")));
        TEST_EXPECT(CountVertices(Cubes + TEXT("/lid.obj"), TEXT("SmoothingGroups"), 60.0, Import) == 12);
        TEST_EXPECT(CountVertices(Cubes + TEXT("/plain.obj"), TEXT("SmoothingGroups"), 180.0, Import) == 8 && HasWarning(Import.Result, TEXT("no smoothing groups")));

        // Blender's cube of smooth faces and a sharp lid: by edge and as groups the lid's corners stand apart, 12; by face all are smooth, 8; and
        // without smoothing its normals are computed, hard to 60 degrees, 24
        const FString Normals = Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/Normals/");
        TEST_EXPECT(CountVertices(Normals + TEXT("smoothing_edge.fbx"), TEXT("SmoothingGroups"), 60.0, Import) == 12);
        TEST_EXPECT(CountVertices(Normals + TEXT("smoothing_groups.fbx"), TEXT("SmoothingGroups"), 60.0, Import) == 12);
        TEST_EXPECT(CountVertices(Normals + TEXT("smoothing_face.fbx"), TEXT("SmoothingGroups"), 60.0, Import) == 8);
        TEST_EXPECT(CountVertices(Normals + TEXT("smoothing_off.fbx"), TEXT("SmoothingGroups"), 60.0, Import) == 24 && HasWarning(Import.Result, TEXT("without smoothing groups")));

        // The normals themselves, smooth ones out along the cube's diagonals, each face weighing in by its angle at the corner however it was
        // split into triangles
        FOBJImporter OBJ;
        FImportScene Scene;
        FString      Error;

        // A mesh of two materials keeps each submesh's indices inside its own vertices, as each is welded apart
        FImportScene Two;
        TEST_EXPECT(OBJ.ImportFromFile(FStringView(Cubes + TEXT("/two.obj")), EMeshImportFlags::Default, Two, Error) && Two.Meshes.Size() == 1 && Two.Meshes[0].SubMeshes.Size() == 2);
        if (Two.Meshes.Size() == 1)
        {
            Two.Meshes[0].ComputeNormals(180.0f);
            bool bInside = Two.Meshes[0].SubMeshes.Size() == 2;
            for (const FSubMesh& SubMesh : Two.Meshes[0].SubMeshes)
            {
                for (uint32 Corner = SubMesh.StartIndex; bInside && Corner < SubMesh.StartIndex + SubMesh.IndexCount; ++Corner)
                {
                    bInside = Two.Meshes[0].Indices[Corner] >= SubMesh.BaseVertex && Two.Meshes[0].Indices[Corner] < SubMesh.BaseVertex + SubMesh.VertexCount;
                }
            }

            TEST_EXPECT(bInside && Two.Meshes[0].Vertices.Size() == 16);

            // One of no triangles between them, as a material no face uses gives, stays empty and inside the vertices
            FMeshAssetData Gapped;
            Gapped.Mesh = Two.Meshes[0];
            Gapped.MaterialSlots.Resize(2);
            FSubMesh Gap = Gapped.Mesh.SubMeshes[0];
            Gap.BaseVertex  = Gapped.Mesh.Vertices.Size() + 8;
            Gap.StartIndex += Gap.IndexCount;
            Gap.IndexCount  = 0;
            Gapped.Mesh.SubMeshes.Insert(1, Gap);
            Gapped.Mesh.ComputeNormals(180.0f);
            bInside = Gapped.Mesh.SubMeshes.Size() == 3 && Gapped.Mesh.SubMeshes[1].VertexCount == 0 && Gapped.Mesh.SubMeshes[2].BaseVertex == 8;
            for (const FSubMesh& SubMesh : Gapped.Mesh.SubMeshes)
            {
                bInside = bInside && SubMesh.BaseVertex + SubMesh.VertexCount <= static_cast<uint32>(Gapped.Mesh.Vertices.Size());
            }

            TArray64<uint8> Payload;
            TEST_EXPECT(bInside && MeshAssets::Write(Gapped, Payload, Error));
        }

        TEST_EXPECT(OBJ.ImportFromFile(FStringView(Cubes + TEXT("/plain.obj")), EMeshImportFlags::Default, Scene, Error) && Scene.Meshes.Size() == 1);
        if (Scene.Meshes.Size() == 1)
        {
            FMeshData& Mesh = Scene.Meshes[0];
            Mesh.ComputeNormals(180.0f);
            bool bDiagonal = Mesh.Vertices.Size() == 8;
            for (const FSourceVertex& Vertex : Mesh.Vertices)
            {
                bDiagonal = bDiagonal && (Vertex.Normal - Vertex.Position.GetNormalized()).GetLength() < 1.0e-5f;
            }

            TEST_EXPECT(bDiagonal);

            // A corner's normal doesn't take the faces without area at it, and however many there are takes no longer: 100,000 on one point
            static constexpr int32 NumCollapsed = 100000;
            FMeshData              Crowded      = Mesh;
            Crowded.Indices.Reserve(Mesh.Indices.Size() + NumCollapsed * 3);
            for (int32 Corner = 0; Corner < NumCollapsed * 3; ++Corner)
            {
                Crowded.Indices.Add(0);
            }

            Crowded.SubMeshes.Clear();
            FMeshData Smooth = Crowded;
            Crowded.ComputeNormals(60.0f);
            Smooth.ComputeNormals(90.0f);
            bool bFlat = Crowded.Indices.Size() == Mesh.Indices.Size() + NumCollapsed * 3;
            for (int32 Corner = 0; bFlat && Corner < Mesh.Indices.Size(); ++Corner)
            {
                const FVector3& Normal = Crowded.Vertices[Crowded.Indices[Corner]].Normal;
                bFlat = Math::Max(Math::Max(Math::Abs(Normal.X), Math::Abs(Normal.Y)), Math::Abs(Normal.Z)) > 0.99999f;
            }

            // On their own they've no direction to be within an angle of: up below a right angle, and every face's together from one on
            const FVector3 Alone    = Crowded.Vertices[Crowded.Indices.Last()].Normal;
            const FVector3 Together = Smooth.Vertices[Smooth.Indices.Last()].Normal;
            TEST_EXPECT(bFlat && Alone == FVector3(0.0f, 1.0f, 0.0f) && (Together - Mesh.Vertices[0].Position.GetNormalized()).GetLength() < 1.0e-5f);
        }
    }

    TEST_SECTION(TEXT("A change of basis turns an instance's orientation and swaps its scales as the space turns, and a cache's frames as they're read"));
    {
        // A turn of +Z to +Y and +Y to -Z, twice the size
        FMatrix4 Basis = FMatrix4::Identity();
        Basis.M[1][1] = 0.0f;
        Basis.M[1][2] = -2.0f;
        Basis.M[2][1] = 2.0f;
        Basis.M[2][2] = 0.0f;
        Basis.M[0][0] = 2.0f;

        FImportScene Scene;
        FMeshData&   Mesh = Scene.Meshes.Emplace();
        Scene.Environments.Emplace();
        Mesh.Vertices.Add(FSourceVertex(FVector3(1.0f, 2.0f, 3.0f), FVector3(0.0f, 0.0f, 1.0f), FVector3(1.0f, 0.0f, 0.0f), FVector2(0.0f, 0.0f)));
        FImportInstancer& Instancer = Scene.Instancers.Emplace();
        const FVector3   Axis       = FVector3(0.3f, 0.5f, 0.8f).GetNormalized();
        const float      Half       = 0.4f;
        Instancer.Positions.Add(FVector3(1.0f, 2.0f, 3.0f));
        Instancer.Orientations.Add(FVector4(Axis.X * std::sin(Half), Axis.Y * std::sin(Half), Axis.Z * std::sin(Half), std::cos(Half)));
        Instancer.Scales.Add(FVector3(1.0f, 2.0f, 3.0f));
        const FImportInstancer Before = Instancer;
        ImportScenes::ChangeBasis(Scene, Basis);

        // A prototype's point placed by the instance lands, through the changed space, where the old one's did through the basis
        const FVector3 Point(0.7f, -0.2f, 0.4f);
        const auto Place = [](const FImportInstancer& Placing, const FVector3& Local)
        {
            const FMatrix3 Rotation = FQuaternion(Placing.Orientations[0].X, Placing.Orientations[0].Y, Placing.Orientations[0].Z, Placing.Orientations[0].W).ToMatrix3();
            const FVector3 Scaled(Local.X * Placing.Scales[0].X, Local.Y * Placing.Scales[0].Y, Local.Z * Placing.Scales[0].Z);
            FVector3       Placed = Placing.Positions[0];
            for (int32 Column = 0; Column < 3; ++Column)
            {
                Placed[Column] += Scaled.X * Rotation.M[0][Column] + Scaled.Y * Rotation.M[1][Column] + Scaled.Z * Rotation.M[2][Column];
            }

            return Placed;
        };

        const FVector3 Want = Basis.TransformCoord(Place(Before, Point));
        const FVector3 Have = Place(Scene.Instancers[0], Basis.TransformCoord(Point));
        TEST_EXPECT((Want - Have).GetLength() < 1.0e-4f);

        // A vertex's point scaled and turned, its normal and tangent turned alone, and a sky's turn turned with the space
        const FSourceVertex& Turned = Scene.Meshes[0].Vertices[0];
        TEST_EXPECT((Turned.Position - FVector3(2.0f, 6.0f, -4.0f)).GetLength() < 1.0e-6f && (Turned.Normal - FVector3(0.0f, 1.0f, 0.0f)).GetLength() < 1.0e-6f);
        TEST_EXPECT((Turned.Tangent - FVector3(1.0f, 0.0f, 0.0f)).GetLength() < 1.0e-6f && (Scene.Environments[0].Orientation.TransformNormal(FVector3(0.0f, 0.0f, 1.0f)) - FVector3(0.0f, 1.0f, 0.0f)).GetLength() < 1.0e-6f);
    }

    TEST_SECTION(TEXT("The include settings are read and written, each true unless it says otherwise"));
    {
        FModelImportSettings Settings;
        FString              Error;
        TEST_EXPECT(FModelAssetFactory::ReadSettings(MakeIncludes({ TEXT("ImportSkinnedMeshes"), TEXT("ImportVolumes") }), Settings, Error));
        TEST_EXPECT(Settings.bImportMeshes && !Settings.bImportSkinnedMeshes && Settings.bImportMaterials && Settings.bImportTextures && Settings.bImportLights &&
                    Settings.bImportCameras && Settings.bImportAnimations && Settings.bImportInstancers && !Settings.bImportVolumes);

        FModelImportSettings Read;
        TEST_EXPECT(FModelAssetFactory::ReadSettings(FModelAssetFactory::WriteSettings(Settings), Read, Error) && !Read.bImportSkinnedMeshes && !Read.bImportVolumes && Read.bImportMeshes);

        FJsonValue Wrong = FJsonValue::MakeObject();
        Wrong.AddMember(TEXT("ImportLights"), FJsonValue(TEXT("no")));
        TEST_EXPECT(!FModelAssetFactory::ReadSettings(Wrong, Settings, Error) && Error.Contains(TEXT("ImportLights")));

        // Each format's own: the purposes, payloads, a glTF's scene, an FBX's stacks and an Alembic's time, unbounded written as null
        FModelImportSettings Own;
        Own.bImportRenderPurpose = false;
        Own.bImportGuidePurpose  = true;
        Own.bImportPayloads      = false;
        Own.GLTFScene            = TEXT("Night");
        Own.FBXAnimationStacks   = { FString(TEXT("Walk")), FString(TEXT("Run")) };
        Own.AlembicStartTime     = 0.5;
        FModelImportSettings OwnRead;
        const FJsonValue     Written = FModelAssetFactory::WriteSettings(Own);
        TEST_EXPECT(Written.Find(TEXT("AlembicEndTime")) && Written.Find(TEXT("AlembicEndTime"))->IsNull());
        TEST_EXPECT(FModelAssetFactory::ReadSettings(Written, OwnRead, Error) && !OwnRead.bImportRenderPurpose && !OwnRead.bImportProxyPurpose && OwnRead.bImportGuidePurpose &&
                    !OwnRead.bImportPayloads && OwnRead.GLTFScene == TEXT("Night") && OwnRead.FBXAnimationStacks.Size() == 2 && OwnRead.AlembicStartTime == 0.5 &&
                    OwnRead.AlembicEndTime == TNumericLimits<double>::Max());

        // How it imports: a scale above 0, an up axis and normals by name, and an angle from 0 to 180
        FModelImportSettings How;
        How.Scale                = 0.01f;
        How.UpAxis               = EModelUpAxis::Z;
        How.Normals              = EModelNormals::SmoothingGroups;
        How.NormalSmoothingAngle = 30.0f;
        FModelImportSettings HowRead;
        TEST_EXPECT(FModelAssetFactory::ReadSettings(FModelAssetFactory::WriteSettings(How), HowRead, Error) && HowRead.Scale == 0.01f && HowRead.UpAxis == EModelUpAxis::Z &&
                    HowRead.Normals == EModelNormals::SmoothingGroups && HowRead.NormalSmoothingAngle == 30.0f);
        for (const TPair<const CHAR_T*, FJsonValue>& BadValue : { TPair<const CHAR_T*, FJsonValue>(TEXT("Scale"), FJsonValue(0.0)), TPair<const CHAR_T*, FJsonValue>(TEXT("UpAxis"), FJsonValue(TEXT("X"))),
                                                               TPair<const CHAR_T*, FJsonValue>(TEXT("Normals"), FJsonValue(TEXT("Flat"))), TPair<const CHAR_T*, FJsonValue>(TEXT("NormalSmoothingAngle"), FJsonValue(200.0)) })
        {
            FJsonValue Bad = FJsonValue::MakeObject();
            Bad.AddMember(BadValue.First, FJsonValue(BadValue.Second));
            TEST_EXPECT(!FModelAssetFactory::ReadSettings(Bad, Settings, Error) && Error.Contains(BadValue.First));
        }

        FJsonValue Backwards = FJsonValue::MakeObject();
        Backwards.AddMember(TEXT("AlembicStartTime"), FJsonValue(2.0));
        Backwards.AddMember(TEXT("AlembicEndTime"), FJsonValue(1.0));
        TEST_EXPECT(!FModelAssetFactory::ReadSettings(Backwards, Settings, Error) && Error.Contains(TEXT("after")));
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
