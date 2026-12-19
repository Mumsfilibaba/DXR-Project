#include "WrappingTests.h"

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

// The fixtures write_wrapping_fixtures.py writes with Blender, and wrapping.json, the image extension Blender's importers read back from each
static FString GetWrappingFixture(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/Wrapping/") + Name;
}

static bool WriteText(const FString& Filename, const FString& Text)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Filename);
    return Handle && File::WriteTextFile(Handle.Get(), Text);
}

// Blender's extension as the wrap it is: extend clamps and clip is black past the edge
static EMaterialTextureWrap FromExtension(const FString& Extension)
{
    return Extension == TEXT("EXTEND") ? EMaterialTextureWrap::Clamp : Extension == TEXT("MIRROR") ? EMaterialTextureWrap::Mirror :
           Extension == TEXT("CLIP") ? EMaterialTextureWrap::Border : EMaterialTextureWrap::Repeat;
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

bool Wrapping_Test()
{
    TEST_BEGIN();

    FJsonValue Readings;
    TEST_EXPECT(Json::LoadFromFile(GetWrappingFixture(TEXT("wrapping.json")), Readings) && Readings.Find(TEXT("files")));
    if (!Readings.Find(TEXT("files")))
    {
        TEST_END();
    }

    TEST_SECTION(TEXT("Each importer wraps the textures Blender wrote as Blender reads them back: repeating, clamped, mirrored or black past the edge"));
    {
        FOBJImporter      OBJ;
        FFBXImporter      FBX;
        FGLTFImporter     GLTF;
        FUSDImporter      USD;
        IModelImporter*   Importers[] = { &OBJ, &FBX, &GLTF, &USD };
        const FJsonValue& Files       = *Readings.Find(TEXT("files"));
        TEST_EXPECT(Files.Num() == 4);
        for (int32 Index = 0; Index < Files.Num() && Index < 4; ++Index)
        {
            const FString File = Files[Index].Find(TEXT("file"))->GetStringOr(TEXT(""));
            FImportScene  Scene;
            FString       Error;
            TEST_EXPECT(Importers[Index]->ImportFromFile(FStringView(GetWrappingFixture(File)), EMeshImportFlags::Default, Scene, Error));

            const FJsonValue& Materials = *Files[Index].Find(TEXT("materials"));
            for (const CHAR_T* Name : { TEXT("Tiled"), TEXT("Edged"), TEXT("Mirrored"), TEXT("Bordered") })
            {
                const FImportMaterial*     Material = FindMaterial(Scene, Name);
                const EMaterialTextureWrap Expected = Materials.Find(Name) ? FromExtension(Materials.Find(Name)->GetStringOr(TEXT(""))) : EMaterialTextureWrap::Repeat;
                const bool                 bMatches = Material && Material->WrapU == Expected && Material->WrapV == Expected;
                TEST_EXPECT(bMatches);
                if (!bMatches)
                {
                    LOG_ERROR("%s: '%s' wraps %d and %d where Blender reads %d", *File, Name, Material ? int32(Material->WrapU) : -1, Material ? int32(Material->WrapV) : -1, int32(Expected));
                }
            }
        }
    }

    TEST_SECTION(TEXT("OBJ's -clamp on clamps a map; a material whose textures wrap differently keeps its base colour's and says so"));
    {
        const FString Root = File::MakeAbsolute(TEXT("WrappingTests.Scratch"));
        File::DeleteDirectoryTree(Root);
        File::CreateDirectoryTree(Root);
        TEST_EXPECT(WriteText(Root + TEXT("/clamp.obj"), FString(TEXT("mtllib clamp.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 0 1\nusemtl Edge\nf 1/1 2/2 3/3\nusemtl Both\nf 1/1 2/2 3/3\n"))));
        TEST_EXPECT(WriteText(Root + TEXT("/clamp.mtl"), FString(TEXT("newmtl Edge\nmap_Kd -clamp on checker.png\nnewmtl Both\nmap_Kd checker.png\nmap_d -clamp on mask.png\n"))));

        FOBJImporter Importer;
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/clamp.obj")), EMeshImportFlags::Default, Scene, Error));
        const FImportMaterial* Edge = FindMaterial(Scene, TEXT("Edge"));
        const FImportMaterial* Both = FindMaterial(Scene, TEXT("Both"));
        TEST_EXPECT(Edge && Edge->WrapU == EMaterialTextureWrap::Clamp && Edge->WrapV == EMaterialTextureWrap::Clamp);
        TEST_EXPECT(Both && Both->WrapU == EMaterialTextureWrap::Repeat && Both->WrapV == EMaterialTextureWrap::Repeat);

        bool bWarned = false;
        for (const FString& Warning : Scene.Warnings)
        {
            bWarned = bWarned || (Warning.Contains(TEXT("'Both'")) && Warning.Contains(TEXT("more than one way")));
        }

        TEST_EXPECT(bWarned);
        File::DeleteDirectoryTree(Root);
    }

    TEST_SECTION(TEXT("A base colour's wrap wins over a texture's given before it, saying they differ; other textures' don't replace it"));
    {
        FImportMaterial Material;
        TEST_EXPECT(ImportScenes::SetTextureWrap(Material, EMaterialTexture::Normal, EMaterialTextureWrap::Clamp, EMaterialTextureWrap::Clamp));
        TEST_EXPECT(!ImportScenes::SetTextureWrap(Material, EMaterialTexture::Diffuse, EMaterialTextureWrap::Mirror, EMaterialTextureWrap::Repeat));
        TEST_EXPECT(Material.WrapU == EMaterialTextureWrap::Mirror && Material.WrapV == EMaterialTextureWrap::Repeat);
        TEST_EXPECT(!ImportScenes::SetTextureWrap(Material, EMaterialTexture::Roughness, EMaterialTextureWrap::Clamp, EMaterialTextureWrap::Clamp));
        TEST_EXPECT(Material.WrapU == EMaterialTextureWrap::Mirror && ImportScenes::SetTextureWrap(Material, EMaterialTexture::Emissive, EMaterialTextureWrap::Mirror, EMaterialTextureWrap::Repeat));
    }

    TEST_SECTION(TEXT("Imported as assets, a material writes its wrap"));
    {
        const FString Scratch = File::MakeAbsolute(TEXT("WrappingTests.Scratch"));
        File::DeleteDirectoryTree(Scratch);
        TEST_EXPECT(File::CreateDirectoryTree(Scratch + TEXT("/Content")));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Scratch + TEXT("/Content")));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter Importer(Mounts);
        Importer.RegisterFactory(TextureFactory);
        Importer.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(TextureFactory));
        TEST_EXPECT(Importer.ImportFile(GetWrappingFixture(TEXT("wrapping.usda")), TEXT("/Project/Wrapping")).Error == EAssetImportError::None);

        FMaterialAssetData Mirrored;
        FMaterialAssetData Tiled;
        FString            Error;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Scratch + TEXT("/Content/Wrapping/Materials/Mirrored.dxrmaterial"), Mirrored, Error));
        TEST_EXPECT(MaterialAssets::LoadFromFile(Scratch + TEXT("/Content/Wrapping/Materials/Tiled.dxrmaterial"), Tiled, Error));
        TEST_EXPECT(Mirrored.WrapU == EMaterialTextureWrap::Mirror && Mirrored.WrapV == EMaterialTextureWrap::Mirror && Tiled.WrapU == EMaterialTextureWrap::Repeat);
        File::DeleteDirectoryTree(Scratch);
    }

    TEST_END();
}
