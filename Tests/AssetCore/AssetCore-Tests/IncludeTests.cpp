#include "IncludeTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/ContentMounts.h>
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
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/TestMacros.h"

// The model import's include checkboxes over write_include_fixtures.py's scene in every format Blender writes it in, and over a stage and a
// glTF of what Blender doesn't write: a PointInstancer, native instances, a dome light, a volume and GPU instances. Each source imports with
// everything, then with each kind left out: what's left out is gone with its warnings, and every other asset is as it was byte for byte, a
// mesh's material references aside when materials are left out and a textured material's textures when textures are

static FString GetIncludeFixture(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/Includes/") + Name;
}

static bool WriteText(const FString& Filename, const FString& Text)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Filename);
    return Handle && File::WriteTextFile(Handle.Get(), Text);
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

                Document.RemoveMember(FAssetImporter::ImportHashMember);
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

    if (!(Plain.Info.Albedo == Textured.Info.Albedo) || Plain.Info.Roughness != Textured.Info.Roughness || Plain.Info.Metallic != Textured.Info.Metallic)
    {
        OutDifference = FString(TEXT("its factors changed"));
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

bool Includes_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("IncludeTests.Scratch"));
    File::DeleteDirectoryTree(Root);

    // What Blender doesn't write: a stage of a ground, two native instances, a PointInstancer, a dome light and a volume, and a glTF of a ground
    // and a crowd of GPU instances
    const FString Extras = Root + TEXT("/Extras");
    TEST_EXPECT(File::CreateDirectoryTree(Extras));
    TEST_EXPECT(FPlatformFile::CopyFile(*(Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/OpenVDB/fluid_zip_16.vdb")), *(Extras + TEXT("/smoke.vdb")), true));
    TEST_EXPECT(WriteText(Extras + TEXT("/sky.hdr"), TEXT("#?RADIANCE\n")));
    TEST_EXPECT(WriteText(Extras + TEXT("/yard.usda"), TEXT(R"(#usda 1.0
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
    TEST_EXPECT(WriteText(Extras + TEXT("/crowd.gltf"), FString(TEXT(R"({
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
        for (int32 Index = 0; Index < static_cast<int32>(sizeof(Sources) / sizeof(Sources[0])); ++Index)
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
                    NumWarnedOf.FindOrAdd(Case.Setting) += HasWarning(Baseline.Result, *Text) ? 1 : 0;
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
            const int32* Warned = NumWarnedOf.Find(Case.Setting);
            const bool   bAssets = Count && *Count > 0;
            TEST_EXPECT(bAssets || CString::Strcmp(Case.Setting, TEXT("ImportCameras")) == 0);
            TEST_EXPECT(Case.Warnings.IsEmpty() || (Warned && *Warned > 0));
            if (!Case.Warnings.IsEmpty() && !(Warned && *Warned > 0))
            {
                LOG_ERROR("No source warns of what %s leaves out", Case.Setting);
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
        const FString Lights = Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/FBX/lights_hand.fbx");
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
        TEST_EXPECT(WriteText(Missing + TEXT("/missing.mtl"), TEXT("newmtl Gone\nmap_Kd textures/gone.png\nmap_Ns /nowhere/also_gone.png\n")));
        TEST_EXPECT(WriteText(Missing + TEXT("/missing.obj"), TEXT("mtllib missing.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 0 1\nusemtl Gone\nf 1/1 2/2 3/3\n")));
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
        TEST_EXPECT(WriteText(Lines + TEXT("/lines.mtl"), TEXT("newmtl Ink\nKd 0.1 0.1 0.1\n")));
        TEST_EXPECT(WriteText(Lines + TEXT("/lines.obj"), TEXT("mtllib lines.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl Ink\nf 1 2 3\nl 1 2\np 3\n")));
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
        TEST_EXPECT(WriteText(Library + TEXT("/library.mtlx"), TEXT(R"(<?xml version="1.0"?>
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
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
