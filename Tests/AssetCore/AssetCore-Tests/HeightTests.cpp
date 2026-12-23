#include "HeightTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAsset.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/ModelImporters/FBXImporter.h>
#include <AssetCore/ModelImporters/MaterialXImporter.h>
#include <AssetCore/ModelImporters/OBJImporter.h>
#include <AssetCore/ModelImporters/USDImporter.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/TestMacros.h"

static FString GetHeightFixture(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/Height/") + Name;
}

static bool WriteText(const FString& Filename, const FString& Text)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Filename);
    return Handle && File::WriteTextFile(Handle.Get(), Text);
}

// The file the material's height map reads, or empty for none
static FString GetHeightMap(const FImportScene& Scene, const CHAR_T* MaterialName)
{
    for (const FImportMaterial& Material : Scene.Materials)
    {
        const int32 Texture = Material.Textures[EMaterialTexture::Height];
        if (Material.Name == MaterialName && Texture >= 0)
        {
            return Scene.Textures[Texture].SourcePath;
        }
    }

    return FString();
}

bool Height_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("HeightTests.Scratch"));
    File::DeleteDirectoryTree(Root);
    TEST_EXPECT(File::CreateDirectoryTree(Root + TEXT("/Content")) && FPlatformFile::CopyFile(*GetHeightFixture(TEXT("bumps.png")), *(Root + TEXT("/bumps.png")), true));

    TEST_SECTION(TEXT("USD's displacement from a texture, which Blender writes and reads back as displacement, is the height map"));
    {
        FJsonValue Reading;
        TEST_EXPECT(Json::LoadFromFile(GetHeightFixture(TEXT("height.json")), Reading) && Reading.Find(TEXT("displaced")) && Reading.Find(TEXT("displaced"))->GetBoolOr(false));

        FUSDImporter Importer;
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(GetHeightFixture(TEXT("height.usda"))), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(GetHeightMap(Scene, TEXT("Bumpy")).EndsWith(TEXT("bumps.png")));
    }

    TEST_SECTION(TEXT("OBJ's disp, FBX's DisplacementColor and a MaterialX displacement shader's texture are the height map; OBJ's bump and FBX's Bump of a normal map stay normal maps, and FBX's of heights is one"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/height.obj"), FString(TEXT("mtllib height.mtl\nv 0 0 0\nv 1 0 0\nv 1 1 0\nvt 0 0\nvt 1 0\nvt 1 1\nusemtl Stone\nf 1/1 2/2 3/3\n"))));
        TEST_EXPECT(WriteText(Root + TEXT("/height.mtl"), FString(TEXT("newmtl Stone\ndisp bumps.png\nbump normal.png\n"))));
        FOBJImporter OBJ;
        FImportScene OBJScene;
        FString      Error;
        TEST_EXPECT(OBJ.ImportFromFile(FStringView(Root + TEXT("/height.obj")), EMeshImportFlags::Default, OBJScene, Error));
        TEST_EXPECT(GetHeightMap(OBJScene, TEXT("Stone")).EndsWith(TEXT("bumps.png")));
        TEST_EXPECT(!OBJScene.Materials.IsEmpty() && OBJScene.Materials[0].Textures[EMaterialTexture::Normal] >= 0);

        TEST_EXPECT(WriteText(Root + TEXT("/height.fbx"), FString(TEXT("; FBX 7.4.0 project file\nObjects:  {\n\tGeometry: 10, \"Geometry::Quad\", \"Mesh\" {\n")
            TEXT("\t\tVertices: *9 {\n\t\t\ta: 0,0,0,1,0,0,0,1,0\n\t\t}\n\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n\t}\n")
            TEXT("\tModel: 20, \"Model::Quad\", \"Mesh\" {\n\t}\n\tMaterial: 30, \"Material::Stone\", \"\" {\n\t\tProperties70:  {\n\t\t\tP: \"BumpFactor\", \"double\", \"Number\", \"\",0.5\n\t\t}\n\t}\n")
            TEXT("\tMaterial: 31, \"Material::Gravel\", \"\" {\n\t}\n")
            TEXT("\tTexture: 40, \"Texture::Bumps\", \"\" {\n\t\tRelativeFilename: \"bumps.png\"\n\t}\n")
            TEXT("\tTexture: 41, \"Texture::Normal\", \"\" {\n\t\tRelativeFilename: \"normal.png\"\n\t}\n}\n")
            TEXT("Connections:  {\n\tC: \"OO\",20,0\n\tC: \"OO\",10,20\n\tC: \"OO\",30,20\n\tC: \"OO\",31,20\n\tC: \"OP\",40,30, \"DisplacementColor\"\n\tC: \"OP\",41,30, \"Bump\"\n")
            TEXT("\tC: \"OP\",40,31, \"Bump\"\n}\n"))));
        FFBXImporter FBX;
        FImportScene FBXScene;
        TEST_EXPECT(FBX.ImportFromFile(FStringView(Root + TEXT("/height.fbx")), EMeshImportFlags::None, FBXScene, Error));
        TEST_EXPECT(GetHeightMap(FBXScene, TEXT("Stone")).EndsWith(TEXT("bumps.png")));
        TEST_CHECK(FBXScene.Materials.Size() == 2);
        TEST_EXPECT(FBXScene.Materials[0].Textures[EMaterialTexture::Normal] >= 0 && FBXScene.Materials[0].NormalScale == 0.5f);
        TEST_EXPECT(GetHeightMap(FBXScene, TEXT("Gravel")).EndsWith(TEXT("bumps.png")) && FBXScene.Materials[1].Textures[EMaterialTexture::Normal] < 0 && FBXScene.Materials[1].NormalScale == 1.0f);

        TEST_EXPECT(WriteText(Root + TEXT("/height.mtlx"), FString(TEXT(R"(<?xml version="1.0"?>
<materialx version="1.39">
  <image name="bumps" type="float">
    <input name="file" type="filename" value="bumps.png"/>
  </image>
  <displacement name="Raise" type="displacementshader">
    <input name="displacement" type="float" nodename="bumps"/>
    <input name="scale" type="float" value="0.1"/>
  </displacement>
  <standard_surface name="Surface" type="surfaceshader"/>
  <surfacematerial name="Stone" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="Surface"/>
    <input name="displacementshader" type="displacementshader" nodename="Raise"/>
  </surfacematerial>
</materialx>
)"))));
        FMaterialXImporter MaterialX;
        FImportScene       MaterialXScene;
        TEST_EXPECT(MaterialX.ImportFromFile(FStringView(Root + TEXT("/height.mtlx")), EMeshImportFlags::Default, MaterialXScene, Error));
        TEST_EXPECT(GetHeightMap(MaterialXScene, TEXT("Stone")).EndsWith(TEXT("bumps.png")));
    }

    TEST_SECTION(TEXT("Imported as assets, the height map lands in the material's height slot with EnableHeight, built as a single channel"));
    {
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Root + TEXT("/Content")));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter Importer(Mounts);
        Importer.RegisterFactory(TextureFactory);
        Importer.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(TextureFactory));
        TEST_EXPECT(WriteText(Root + TEXT("/height.mtl"), FString(TEXT("newmtl Stone\ndisp bumps.png\n"))));
        const FAssetImportResult Result = Importer.ImportFile(Root + TEXT("/height.obj"), TEXT("/Project/Height"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);

        FMaterialAssetData Stone;
        FString            Error;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Root + TEXT("/Content/Height/Materials/Stone.dxrmaterial"), Stone, Error));
        TEST_EXPECT(Stone.Textures[EMaterialTextureSlot::Height].IsSet() && IsEnumFlagSet(Stone.Info.MaterialFlags, EMaterialFlags::EnableHeight));
        TEST_EXPECT(Stone.Textures[EMaterialTextureSlot::Height].GetPath() == TEXT("/Project/Height/Textures/bumps.dxrasset"));

        FAssetFileReader  Reader;
        TArray64<uint8>   Payload;
        FTextureAssetData Bumps;
        TEST_EXPECT(Reader.Open(Root + TEXT("/Content/Height/Textures/bumps.dxrasset"), Error) && Reader.ReadChunk(AssetChunk::Data, Payload, Error) && TextureAssets::Read(Payload, Bumps, Error));
        TEST_EXPECT(Bumps.Usage == ETextureUsage::Single && Bumps.Format == ETextureFormat::R8_UNorm && !Bumps.bSRGB);
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
