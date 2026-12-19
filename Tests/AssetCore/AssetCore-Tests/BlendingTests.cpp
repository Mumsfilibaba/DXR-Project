#include "BlendingTests.h"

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

// The fixtures write_blending_fixtures.py writes with Blender, and blending.json, what Blender's importers read back from each
static FString GetBlendingFixture(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/Blending/") + Name;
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

// Blender's alpha, transmission and index of refraction against the material's, and whether a texture drives its opacity
static bool MatchesBlender(const FImportScene& Scene, const FImportMaterial& Material, const FJsonValue& Want, FString& OutDifference)
{
    const FMaterialSourceRoute& Route     = Material.Routes[EMaterialScalar::Opacity];
    const bool                  bTextured = Material.bAlphaBlend && Route.IsRouted() && Material.Textures[Route.Texture] >= 0 && Route.Texture != EMaterialTexture::Transmission;
    const float                 Alpha     = Material.bAlphaBlend ? Material.Opacity : 1.0f;
    const double                Expected[3] = { Want.Find(TEXT("alpha"))->GetDoubleOr(-1.0), Want.Find(TEXT("transmission"))->GetDoubleOr(-1.0), Want.Find(TEXT("ior"))->GetDoubleOr(-1.0) };
    const float                 Have[3]     = { Alpha, Material.Transmission, Material.IndexOfRefraction };
    for (int32 Index = 0; Index < 3; ++Index)
    {
        if (std::fabs(Have[Index] - Expected[Index]) > 2.0e-3)
        {
            OutDifference = FString::Printf(TEXT("'%s' has %f where Blender reads %f (alpha, transmission, IOR: %d)"), *Material.Name, Have[Index], Expected[Index], Index);
            return false;
        }
    }

    if (bTextured != Want.Find(TEXT("alpha_textured"))->GetBoolOr(!bTextured))
    {
        OutDifference = FString::Printf(TEXT("'%s' %s a texture for its alpha where Blender reads the opposite"), *Material.Name, bTextured ? TEXT("has") : TEXT("lacks"));
        return false;
    }

    return true;
}

bool Blending_Test()
{
    TEST_BEGIN();

    FJsonValue Readings;
    TEST_EXPECT(Json::LoadFromFile(GetBlendingFixture(TEXT("blending.json")), Readings) && Readings.Find(TEXT("files")));
    if (!Readings.Find(TEXT("files")))
    {
        TEST_END();
    }

    TEST_SECTION(TEXT("Each importer reads the alpha, transmission and index of refraction Blender wrote as Blender reads them, and whether a texture drives the alpha"));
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
            TEST_EXPECT(Importers[Index]->ImportFromFile(FStringView(GetBlendingFixture(File)), EMeshImportFlags::Default, Scene, Error));

            const FJsonValue& Materials = *Files[Index].Find(TEXT("materials"));
            for (const CHAR_T* Name : { TEXT("Veil"), TEXT("Glass"), TEXT("Leaf"), TEXT("Smoke") })
            {
                const FImportMaterial* Material = FindMaterial(Scene, Name);
                FString                Difference;
                const bool bMatches = Material && Materials.Find(Name) && MatchesBlender(Scene, *Material, *Materials.Find(Name), Difference);
                TEST_EXPECT(bMatches);
                if (!bMatches)
                {
                    LOG_ERROR("%s: %s", *File, Material ? *Difference : TEXT("no such material"));
                }
            }
        }
    }

    TEST_SECTION(TEXT("FBX's alpha as Blender reads it: 1 - TransparencyFactor, or Opacity where that's 0 or 1, as 3ds Max writes it"));
    {
        // Two quads written here as text, one material with TransparencyFactor alone and one with Opacity alone under a factor of 0
        const FString Root = File::MakeAbsolute(TEXT("BlendingTests.Scratch"));
        File::CreateDirectoryTree(Root);
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Root + TEXT("/alpha.fbx"));
            TEST_EXPECT(Handle && File::WriteTextFile(Handle.Get(), FString(TEXT("; FBX 7.4.0 project file\nObjects:  {\n")
                TEXT("\tGeometry: 10, \"Geometry::Quad\", \"Mesh\" {\n\t\tVertices: *12 {\n\t\t\ta: 0,0,0,1,0,0,1,1,0,0,1,0\n\t\t}\n")
                TEXT("\t\tPolygonVertexIndex: *4 {\n\t\t\ta: 0,1,2,-4\n\t\t}\n\t}\n")
                TEXT("\tModel: 20, \"Model::Factor\", \"Mesh\" {\n\t}\n\tModel: 21, \"Model::Max\", \"Mesh\" {\n\t}\n")
                TEXT("\tMaterial: 30, \"Material::Factor\", \"\" {\n\t\tProperties70:  {\n\t\t\tP: \"TransparencyFactor\", \"Number\", \"\", \"A\",0.25\n\t\t}\n\t}\n")
                TEXT("\tMaterial: 31, \"Material::Max\", \"\" {\n\t\tProperties70:  {\n\t\t\tP: \"TransparentColor\", \"Color\", \"\", \"A\",1,1,1\n")
                TEXT("\t\t\tP: \"TransparencyFactor\", \"Number\", \"\", \"A\",0\n\t\t\tP: \"Opacity\", \"Number\", \"\", \"A\",0.6\n\t\t}\n\t}\n}\n")
                TEXT("Connections:  {\n\tC: \"OO\",20,0\n\tC: \"OO\",21,0\n\tC: \"OO\",10,20\n\tC: \"OO\",10,21\n\tC: \"OO\",30,20\n\tC: \"OO\",31,21\n}\n"))));
        }

        FFBXImporter Importer;
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/alpha.fbx")), EMeshImportFlags::None, Scene, Error));
        const FImportMaterial* Factor = FindMaterial(Scene, TEXT("Factor"));
        const FImportMaterial* Max    = FindMaterial(Scene, TEXT("Max"));
        TEST_EXPECT(Factor && Max && Factor->bAlphaBlend && std::fabs(Factor->Opacity - 0.75f) < 1.0e-4f && Max->bAlphaBlend && std::fabs(Max->Opacity - 0.6f) < 1.0e-4f);
        File::DeleteDirectoryTree(Root);
    }

    TEST_SECTION(TEXT("Imported as assets under the Auto blend mode, a clean cut-out is a mask, a soft one and a constant alpha blend, and transmission refracts"));
    {
        const FString Scratch = File::MakeAbsolute(TEXT("BlendingTests.Scratch"));
        const FString Content = Scratch + TEXT("/Content");
        File::DeleteDirectoryTree(Scratch);
        TEST_EXPECT(File::CreateDirectoryTree(Content));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter Importer(Mounts);
        Importer.RegisterFactory(TextureFactory);
        Importer.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(TextureFactory));
        for (const CHAR_T* Source : { TEXT("blending.glb"), TEXT("blending.obj") })
        {
            const FString            Folder = FString(TEXT("/Project/")) + File::ExtractExtension(FString(Source));
            const FAssetImportResult Result = Importer.ImportFile(GetBlendingFixture(Source), Folder);
            TEST_EXPECT(Result.Error == EAssetImportError::None);

            const FString      Materials = Content + TEXT("/") + File::ExtractExtension(FString(Source)) + TEXT("/Materials/");
            FMaterialAssetData Leaf;
            FMaterialAssetData Smoke;
            FMaterialAssetData Veil;
            FString            Error;
            TEST_EXPECT(MaterialAssets::LoadFromFile(Materials + TEXT("Leaf.dxrmaterial"), Leaf, Error));
            TEST_EXPECT(MaterialAssets::LoadFromFile(Materials + TEXT("Smoke.dxrmaterial"), Smoke, Error));
            TEST_EXPECT(MaterialAssets::LoadFromFile(Materials + TEXT("Veil.dxrmaterial"), Veil, Error));
            TEST_EXPECT(IsEnumFlagSet(Leaf.Info.MaterialFlags, EMaterialFlags::EnableAlpha) && !IsEnumFlagSet(Leaf.Info.MaterialFlags, EMaterialFlags::Translucent));
            TEST_EXPECT(IsEnumFlagSet(Smoke.Info.MaterialFlags, EMaterialFlags::Translucent) && !IsEnumFlagSet(Smoke.Info.MaterialFlags, EMaterialFlags::EnableAlpha));
            TEST_EXPECT(IsEnumFlagSet(Veil.Info.MaterialFlags, EMaterialFlags::Translucent) && std::fabs(Veil.Info.Opacity - 0.5f) < 1.0e-3f);

            // Only glTF keeps the glass's transmission: everything through, refracted at 1.45
            FMaterialAssetData Glass;
            TEST_EXPECT(MaterialAssets::LoadFromFile(Materials + TEXT("Glass.dxrmaterial"), Glass, Error));
            const bool bRefracts = IsEnumFlagSet(Glass.Info.MaterialFlags, EMaterialFlags::Translucent) && IsEnumFlagSet(Glass.Info.MaterialFlags, EMaterialFlags::EnableRefraction);
            TEST_EXPECT(FString(Source).EndsWith(TEXT(".glb")) ? bRefracts && Glass.Info.Opacity < 1.0e-3f && std::fabs(Glass.Info.IndexOfRefraction - 1.45f) < 1.0e-3f : !bRefracts);
        }

        // A clean cut-out at a factor below 1 blends, as the factor fades it where a mask would cut it
        TEST_EXPECT(File::CreateDirectoryTree(Scratch + TEXT("/Faded")));
        TArray<uint8> Leaf;
        {
            TFileRef<IPlatformFile> Fixture = FPlatformFile::OpenForRead(GetBlendingFixture(TEXT("leaf.png")));
            TEST_EXPECT(Fixture && File::ReadFile(Fixture.Get(), Leaf));
        }
        {
            TFileRef<IPlatformFile> Image = FPlatformFile::OpenForWrite(Scratch + TEXT("/Faded/leaf.png"));
            TEST_EXPECT(Image && Image->Write(Leaf.Data(), static_cast<uint32>(Leaf.Size())) == Leaf.Size());
            TFileRef<IPlatformFile> Model = FPlatformFile::OpenForWrite(Scratch + TEXT("/Faded/faded.obj"));
            TEST_EXPECT(Model && File::WriteTextFile(Model.Get(), FString(TEXT("mtllib faded.mtl\nv 0 0 0\nv 1 0 0\nv 1 1 0\nvt 0 0\nvt 1 0\nvt 1 1\nusemtl Faded\nf 1/1 2/2 3/3\n"))));
            TFileRef<IPlatformFile> Library = FPlatformFile::OpenForWrite(Scratch + TEXT("/Faded/faded.mtl"));
            TEST_EXPECT(Library && File::WriteTextFile(Library.Get(), FString(TEXT("newmtl Faded\nd 0.5\nmap_Kd leaf.png\nmap_d leaf.png\n"))));
        }

        TEST_EXPECT(Importer.ImportFile(Scratch + TEXT("/Faded/faded.obj"), TEXT("/Project/Faded")).Error == EAssetImportError::None);
        FMaterialAssetData Faded;
        FString            Error;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Faded/Materials/Faded.dxrmaterial"), Faded, Error));
        TEST_EXPECT(IsEnumFlagSet(Faded.Info.MaterialFlags, EMaterialFlags::Translucent) && std::fabs(Faded.Info.Opacity - 0.5f) < 1.0e-3f);

        File::DeleteDirectoryTree(Scratch);
    }

    TEST_END();
}
