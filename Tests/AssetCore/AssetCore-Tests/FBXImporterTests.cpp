#include "FBXImporterTests.h"

#include <AssetCore/ModelImporters/FBXImporter.h>
#include <Core/Misc/Paths.h>

#include "TestCommon/TestMacros.h"

// The FBX importer on the engine's own reader: Blender's export of two textured planes, and Blender's rig, a skinned cylinder
bool FBXImporter_Test()
{
    TEST_BEGIN();

    const FString Folder = Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/FBX/");
    FFBXImporter Importer;

    TEST_SECTION(TEXT("Two planes, each its own material whose base colour texture fills the diffuse slot"));
    {
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("blender_textures.fbx")), EMeshImportFlags::None, Scene, Error));
        TEST_EXPECT(Scene.Meshes.Size() == 2 && Scene.Materials.Size() == 2 && Scene.Nodes.Size() == 2);
        for (const FMeshData& Mesh : Scene.Meshes)
        {
            TEST_EXPECT(Mesh.Indices.Size() == 6 && Mesh.Vertices.Size() == 4 && Mesh.SubMeshes.Size() == 1);
        }

        for (const FImportMaterial& Material : Scene.Materials)
        {
            const int32 Diffuse = Material.Textures[EMaterialTexture::Diffuse];
            TEST_EXPECT(Diffuse >= 0 && Scene.Textures[Diffuse].SourcePath.EndsWith(Material.Name + TEXT(".png")));
        }

        // The second plane stands 3 along X, centimetres being Blender's metres times 100 here
        bool bPlaced = false;
        for (const FImportNode& Node : Scene.Nodes)
        {
            bPlaced = bPlaced || Node.LocalTransform.M[3][0] > 299.0f;
        }

        TEST_EXPECT(bPlaced);
    }

    TEST_SECTION(TEXT("A skinned cylinder imports as its mesh, its bones left to come with skinning"));
    {
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("blender_rig.fbx")), EMeshImportFlags::None, Scene, Error));
        TEST_EXPECT(Scene.Meshes.Size() == 1 && Scene.Meshes[0].Indices.Size() > 0);
    }

    TEST_SECTION(TEXT("A file that isn't FBX is refused, naming why"));
    {
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(!Importer.ImportFromFile(FStringView(Folder + TEXT("types.json")), EMeshImportFlags::None, Scene, Error) && Error.Contains(TEXT("isn't an FBX file")));
    }

    TEST_END();
}
