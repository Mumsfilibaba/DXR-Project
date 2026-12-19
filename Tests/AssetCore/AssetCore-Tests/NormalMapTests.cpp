#include "NormalMapTests.h"

#include <AssetCore/AssetImporter.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/ModelImporters/FBXImporter.h>
#include <AssetCore/ModelImporters/GLTFImporter.h>
#include <AssetCore/ModelImporters/OBJImporter.h>
#include <Core/Filesystem/File.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/TestMacros.h"

// Blender wrote these, its OBJ beginning with "# Blender" and its FBX naming it in SceneInfo
static FString GetBlenderFixture(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/Blending/") + Name;
}

static bool WriteText(const FString& Filename, const FString& Text)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Filename);
    return Handle && File::WriteTextFile(Handle.Get(), Text);
}

// Whether every material the scene has is green-up, or every one green-down
static bool AllGreenUp(const FImportScene& Scene, bool bGreenUp)
{
    bool bAll = !Scene.Materials.IsEmpty();
    for (const FImportMaterial& Material : Scene.Materials)
    {
        bAll = bAll && IsEnumFlagSet(Material.MaterialFlags, EMaterialFlags::NormalMapPositiveY) == bGreenUp;
    }

    return bAll;
}

static bool IsGreenUp(const FString& Filename)
{
    FMaterialAssetData Material;
    FString            Error;
    return MaterialAssets::LoadFromFile(Filename, Material, Error) && IsEnumFlagSet(Material.Info.MaterialFlags, EMaterialFlags::NormalMapPositiveY);
}

bool NormalMap_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("NormalMapTests.Scratch"));
    File::DeleteDirectoryTree(Root);
    TEST_EXPECT(File::CreateDirectoryTree(Root + TEXT("/Content")));

    TEST_SECTION(TEXT("Files Blender wrote are green-up, as glTF is; other FBX and OBJ files are green-down, as Maya saved the samples' Lumberyard and Unreal maps"));
    {
        FOBJImporter  OBJ;
        FFBXImporter  FBX;
        FGLTFImporter GLTF;
        FImportScene  Scene;
        FString       Error;
        TEST_EXPECT(OBJ.ImportFromFile(FStringView(GetBlenderFixture(TEXT("blending.obj"))), EMeshImportFlags::Default, Scene, Error) && AllGreenUp(Scene, true));
        Scene = FImportScene();
        TEST_EXPECT(FBX.ImportFromFile(FStringView(GetBlenderFixture(TEXT("blending.fbx"))), EMeshImportFlags::Default, Scene, Error) && AllGreenUp(Scene, true));
        Scene = FImportScene();
        TEST_EXPECT(GLTF.ImportFromFile(FStringView(GetBlenderFixture(TEXT("blending.glb"))), EMeshImportFlags::Default, Scene, Error) && AllGreenUp(Scene, true));

        TEST_EXPECT(WriteText(Root + TEXT("/max.obj"), FString(TEXT("# 3ds Max Wavefront OBJ Exporter\nmtllib max.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl Stone\nf 1 2 3\n"))));
        TEST_EXPECT(WriteText(Root + TEXT("/max.mtl"), FString(TEXT("newmtl Stone\nKd 0.5 0.5 0.5\n"))));
        Scene = FImportScene();
        TEST_EXPECT(OBJ.ImportFromFile(FStringView(Root + TEXT("/max.obj")), EMeshImportFlags::Default, Scene, Error) && AllGreenUp(Scene, false));

        TEST_EXPECT(WriteText(Root + TEXT("/maya.fbx"), FString(TEXT("; FBX 7.4.0 project file\nFBXHeaderExtension:  {\n\tSceneInfo: \"GlobalInfo\", \"UserData\" {\n\t\tProperties70:  {\n")
            TEXT("\t\t\tP: \"Original|ApplicationName\", \"KString\", \"\", \"\", \"Maya\"\n\t\t}\n\t}\n}\nObjects:  {\n\tGeometry: 10, \"Geometry::Tri\", \"Mesh\" {\n")
            TEXT("\t\tVertices: *9 {\n\t\t\ta: 0,0,0,1,0,0,0,1,0\n\t\t}\n\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n\t}\n")
            TEXT("\tModel: 20, \"Model::Tri\", \"Mesh\" {\n\t}\n\tMaterial: 30, \"Material::Stone\", \"\" {\n\t}\n}\n")
            TEXT("Connections:  {\n\tC: \"OO\",20,0\n\tC: \"OO\",10,20\n\tC: \"OO\",30,20\n}\n"))));
        Scene = FImportScene();
        TEST_EXPECT(FBX.ImportFromFile(FStringView(Root + TEXT("/maya.fbx")), EMeshImportFlags::None, Scene, Error) && AllGreenUp(Scene, false));
    }

    TEST_SECTION(TEXT("The settings set every material's convention, and a material's own by name over it; they're written back as read"));
    {
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Root + TEXT("/Content")));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter Importer(Mounts);
        Importer.RegisterFactory(TextureFactory);
        Importer.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(TextureFactory));

        FAssetImportOptions Options;
        Options.Settings = FJsonValue::MakeObject();
        Options.Settings.AddMember(TEXT("NormalMapConvention"), FJsonValue(TEXT("NegativeY")));
        FJsonValue Named = FJsonValue::MakeObject();
        Named.AddMember(TEXT("Leaf"), FJsonValue(TEXT("PositiveY")));
        Options.Settings.AddMember(TEXT("MaterialNormalMapConventions"), ::Move(Named));
        TEST_EXPECT(Importer.ImportFile(GetBlenderFixture(TEXT("blending.obj")), TEXT("/Project/Mixed"), Options).Error == EAssetImportError::None);
        const FString Materials = Root + TEXT("/Content/Mixed/Materials/");
        TEST_EXPECT(IsGreenUp(Materials + TEXT("Leaf.dxrmaterial")) && !IsGreenUp(Materials + TEXT("Smoke.dxrmaterial")) && !IsGreenUp(Materials + TEXT("Veil.dxrmaterial")));

        FModelImportSettings Settings;
        FString              Error;
        TEST_EXPECT(FModelAssetFactory::ReadSettings(Options.Settings, Settings, Error));
        TEST_EXPECT(Settings.NormalMapConvention == ENormalMapConvention::NegativeY && Settings.MaterialNormalMapConventions.Find(FString(TEXT("Leaf"))));

        FModelImportSettings Again;
        TEST_EXPECT(FModelAssetFactory::ReadSettings(FModelAssetFactory::WriteSettings(Settings), Again, Error));
        const ENormalMapConvention* Leaf = Again.MaterialNormalMapConventions.Find(FString(TEXT("Leaf")));
        TEST_EXPECT(Again.NormalMapConvention == ENormalMapConvention::NegativeY && Leaf && *Leaf == ENormalMapConvention::PositiveY);

        FJsonValue Wrong = FJsonValue::MakeObject();
        Wrong.AddMember(TEXT("NormalMapConvention"), FJsonValue(TEXT("Sideways")));
        TEST_EXPECT(!FModelAssetFactory::ReadSettings(Wrong, Settings, Error) && Error.Contains(TEXT("NormalMapConvention")));
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
