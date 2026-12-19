#include "EmissiveTests.h"

#include <AssetCore/AssetImporter.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/ModelImporters/FBXImporter.h>
#include <AssetCore/ModelImporters/GLTFImporter.h>
#include <AssetCore/ModelImporters/OBJImporter.h>
#include <AssetCore/ModelImporters/USDImporter.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/TestMacros.h"

#include <cmath>

// The fixtures write_emissive_fixtures.py writes with Blender, and emissive.json, what Blender's importers read back from each
static FString GetEmissiveFixture(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/Emissive/") + Name;
}

static bool WriteText(const FString& Filename, const FString& Text)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Filename);
    return Handle && File::WriteTextFile(Handle.Get(), Text);
}

static const FImportMaterial* FindMaterial(const FImportScene& Scene, const FString& Name)
{
    for (const FImportMaterial& Material : Scene.Materials)
    {
        if (Material.Name == Name)
        {
            return &Material;
        }
    }

    return nullptr;
}

// Blender's emission, its colour times its strength, against the material's colour times its intensity, and whether a texture feeds it
static bool MatchesBlender(const FImportMaterial& Material, const FJsonValue& Want, FString& OutDifference)
{
    const FJsonValue& Emission = *Want.Find(TEXT("emission"));
    const float       Have[3]  = { Material.EmissiveColor.X * Material.EmissiveIntensity, Material.EmissiveColor.Y * Material.EmissiveIntensity,
                                   Material.EmissiveColor.Z * Material.EmissiveIntensity };
    for (int32 Channel = 0; Channel < 3; ++Channel)
    {
        const double Expected = Emission[Channel].GetDoubleOr(-1.0);
        if (std::fabs(Have[Channel] - Expected) > 1.0e-3 * (1.0 + std::fabs(Expected)))
        {
            OutDifference = FString::Printf(TEXT("'%s' emits %f, %f, %f where Blender reads %f in channel %d"), *Material.Name, Have[0], Have[1], Have[2], Expected, Channel);
            return false;
        }
    }

    const bool bTextured = Material.Textures[EMaterialTexture::Emissive] >= 0;
    if (bTextured != Want.Find(TEXT("textured"))->GetBoolOr(!bTextured))
    {
        OutDifference = FString::Printf(TEXT("'%s' %s an emissive texture where Blender reads the opposite"), *Material.Name, bTextured ? TEXT("has") : TEXT("lacks"));
        return false;
    }

    return true;
}

bool Emissive_Test()
{
    TEST_BEGIN();

    FJsonValue Readings;
    TEST_EXPECT(Json::LoadFromFile(GetEmissiveFixture(TEXT("emissive.json")), Readings) && Readings.Find(TEXT("files")));
    if (!Readings.Find(TEXT("files")))
    {
        TEST_END();
    }

    TEST_SECTION(TEXT("Each importer reads the emission Blender wrote as Blender reads it: its colour times its strength, and its texture"));
    {
        FOBJImporter    OBJ;
        FFBXImporter    FBX;
        FGLTFImporter   GLTF;
        FUSDImporter    USD;
        IModelImporter* Importers[] = { &OBJ, &FBX, &GLTF, &USD };
        const FJsonValue& Files     = *Readings.Find(TEXT("files"));
        TEST_EXPECT(Files.Num() == 4);
        for (int32 Index = 0; Index < Files.Num() && Index < 4; ++Index)
        {
            const FString File = Files[Index].Find(TEXT("file"))->GetStringOr(TEXT(""));
            FImportScene  Scene;
            FString       Error;
            TEST_EXPECT(Importers[Index]->ImportFromFile(FStringView(GetEmissiveFixture(File)), EMeshImportFlags::Default, Scene, Error));

            const FJsonValue& Materials = *Files[Index].Find(TEXT("materials"));
            for (const CHAR_T* Name : { TEXT("Glow"), TEXT("Lamp") })
            {
                const FImportMaterial* Material = FindMaterial(Scene, Name);
                FString                Difference;
                const bool bMatches = Material && Materials.Find(Name) && MatchesBlender(*Material, *Materials.Find(Name), Difference);
                TEST_EXPECT(bMatches);
                if (!bMatches)
                {
                    LOG_ERROR("%s: %s", *File, Material ? *Difference : TEXT("no such material"));
                }
            }

            for (const FString& Warning : Scene.Warnings)
            {
                TEST_EXPECT(!Warning.Contains(TEXT("emissive, which")));
            }
        }
    }

    TEST_SECTION(TEXT("USD's geometry lights: a mesh with MeshLightAPI and one a GeometryLight names, before or after it, give off the light's colour and intensity"));
    {
        const FString Root = File::MakeAbsolute(TEXT("EmissiveTests.Scratch"));
        File::CreateDirectoryTree(Root);
        TEST_EXPECT(WriteText(Root + TEXT("/lights.usda"), FString(TEXT(R"(#usda 1.0
(
    metersPerUnit = 1
    upAxis = "Y"
)

def Mesh "Panel" (
    prepend apiSchemas = ["MaterialBindingAPI", "MeshLightAPI"]
)
{
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
    color3f inputs:color = (1, 0.5, 0.25)
    float inputs:intensity = 4
    float inputs:exposure = 1
    rel material:binding = </Looks/Plain>
    uniform token subdivisionScheme = "none"
}

def GeometryLight "Strip"
{
    color3f inputs:color = (0, 1, 0)
    float inputs:intensity = 3
    rel geometry = [</Early>, </Late>]
}

def Mesh "Late"
{
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
    uniform token subdivisionScheme = "none"
}

def Mesh "Plain" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
    rel material:binding = </Looks/Plain>
    uniform token subdivisionScheme = "none"
}

def Scope "Looks"
{
    def Material "Plain"
    {
        token outputs:surface.connect = </Looks/Plain/Surface.outputs:surface>

        def Shader "Surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor = (0.5, 0.5, 0.5)
            token outputs:surface
        }
    }
}
)"))));

        FUSDImporter Importer;
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/lights.usda")), EMeshImportFlags::Default, Scene, Error));
        const auto GetEmission = [&Scene](const CHAR_T* NodeName) -> const FImportMaterial*
        {
            for (const FImportNode& Node : Scene.Nodes)
            {
                if (Node.Name == NodeName && !Node.Materials.IsEmpty() && Node.Materials[0] >= 0)
                {
                    return &Scene.Materials[Node.Materials[0]];
                }
            }

            return nullptr;
        };

        // The mesh light's emission copies its own material, which the plain mesh keeps without light
        const FImportMaterial* Panel = GetEmission(TEXT("Panel"));
        const FImportMaterial* Plain = GetEmission(TEXT("Plain"));
        const FImportMaterial* Late  = GetEmission(TEXT("Late"));
        TEST_EXPECT(Panel && Plain && Late);
        if (Panel && Plain && Late)
        {
            TEST_EXPECT(Panel->Name == TEXT("Plain_PanelLight") && Panel->Diffuse.X == 0.5f && Panel->EmissiveColor.Y == 0.5f && Panel->EmissiveIntensity == 8.0f);
            TEST_EXPECT(Plain->Name == TEXT("Plain") && Plain->EmissiveColor.X == 0.0f);
            TEST_EXPECT(Late->EmissiveColor.Y == 1.0f && Late->EmissiveColor.X == 0.0f && Late->EmissiveIntensity == 3.0f);
        }

        for (const FString& Warning : Scene.Warnings)
        {
            TEST_EXPECT(!Warning.Contains(TEXT("plugin lights")));
        }

        File::DeleteDirectoryTree(Root);
    }

    TEST_SECTION(TEXT("Imported as assets, the emission lands in the material's emissive fields and its texture is written as colour"));
    {
        const FString Scratch = File::MakeAbsolute(TEXT("EmissiveTests.Scratch"));
        const FString Content = Scratch + TEXT("/Content");
        File::DeleteDirectoryTree(Scratch);
        TEST_EXPECT(File::CreateDirectoryTree(Content));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter Importer(Mounts);
        Importer.RegisterFactory(TextureFactory);
        Importer.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(TextureFactory));
        const FAssetImportResult Result = Importer.ImportFile(GetEmissiveFixture(TEXT("emissive.glb")), TEXT("/Project/Emissive"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);

        FMaterialAssetData Glow;
        FMaterialAssetData Lamp;
        FString            Error;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Emissive/Materials/Glow.dxrmaterial"), Glow, Error));
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Emissive/Materials/Lamp.dxrmaterial"), Lamp, Error));
        TEST_EXPECT(std::fabs(Glow.EmissiveColor.R * Glow.EmissiveIntensity - 3.0f) < 1.0e-3f && std::fabs(Glow.EmissiveColor.B * Glow.EmissiveIntensity - 0.75f) < 1.0e-3f);
        TEST_EXPECT(!Glow.EmissiveTexture.IsSet() && Lamp.EmissiveTexture.IsSet() && std::fabs(Lamp.EmissiveIntensity * Lamp.EmissiveColor.G - 2.0f) < 1.0e-3f);
        File::DeleteDirectoryTree(Scratch);
    }

    TEST_END();
}
