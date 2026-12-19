#include "FBXImporterTests.h"

#include <AssetCore/ModelImporters/FBXImporter.h>
#include <Core/Json/Json.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>

#include "TestCommon/TestMacros.h"

static bool HasFBXWarning(const FImportScene& Scene, const CHAR_T* Text)
{
    for (const FString& Warning : Scene.Warnings)
    {
        if (Warning.Contains(Text))
        {
            return true;
        }
    }

    return false;
}

// The FBX importer on the engine's own reader: Blender's export of two textured planes, of two cubes sharing a mesh, Blender's rig of a
// skinned cylinder, and the rig's animation alone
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

        // Without a specular map, whose channels route roughness and metallic, a material is a dielectric (B2)
        for (const FImportMaterial& Material : Scene.Materials)
        {
            const int32 Diffuse = Material.Textures[EMaterialTexture::Diffuse];
            TEST_EXPECT(Diffuse >= 0 && Scene.Textures[Diffuse].SourcePath.EndsWith(Material.Name + TEXT(".png")));
            TEST_EXPECT(Material.Textures[EMaterialTexture::Specular] < 0 && Material.Metallic == 0.0f && !Material.Routes[EMaterialScalar::Metallic].IsRouted());
        }

        // The second plane stands 3 along X, centimetres being Blender's metres times 100 here
        bool bPlaced = false;
        for (const FImportNode& Node : Scene.Nodes)
        {
            bPlaced = bPlaced || Node.LocalTransform.M[3][0] > 299.0f;
        }

        TEST_EXPECT(bPlaced);

        // Asked to apply the file's units, the planes are placed in metres: Blender's 3 along X lands at 3 (B3)
        FImportScene Metres;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("blender_textures.fbx")), EMeshImportFlags::ApplyScaleFactor, Metres, Error));
        float Farthest = 0.0f;
        for (const FImportNode& Node : Metres.Nodes)
        {
            Farthest = Math::Max(Farthest, Node.LocalTransform.M[3][0]);
        }

        TEST_EXPECT(Farthest > 2.99f && Farthest < 3.01f);
    }

    TEST_SECTION(TEXT("A geometry two models share imports once, as one mesh both nodes place"));
    {
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("blender_shared.fbx")), EMeshImportFlags::None, Scene, Error));
        TEST_EXPECT(Scene.Meshes.Size() == 2 && Scene.Nodes.Size() == 3);

        int32 First  = -1;
        int32 Second = -1;
        int32 Cone   = -1;
        for (const FImportNode& Node : Scene.Nodes)
        {
            First  = Node.Name == TEXT("First") ? Node.Mesh : First;
            Second = Node.Name == TEXT("Second") ? Node.Mesh : Second;
            Cone   = Node.Name == TEXT("Cone") ? Node.Mesh : Cone;
        }

        TEST_EXPECT(First >= 0 && First == Second && Cone >= 0 && Cone != First);
        TEST_EXPECT(First >= 0 && Scene.Meshes[First].Indices.Size() == 36);
    }

    TEST_SECTION(TEXT("A skinned cylinder imports as a static mesh in its bind pose, and its animation stack as a stub over the stack's span"));
    {
        FImportScene Scene;
        FString      Error;
        FJsonValue   Expected;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("blender_rig.fbx")), EMeshImportFlags::None, Scene, Error));
        TEST_EXPECT(Json::LoadFromFile(Folder + TEXT("fbx_animation.json"), Expected));
        TEST_EXPECT(Scene.Meshes.Size() == 1 && Scene.Meshes[0].Indices.Size() > 0 && HasFBXWarning(Scene, TEXT("1 skinned meshes")));

        const FJsonValue* Stacks = Expected.Find(TEXT("stacks"));
        TEST_EXPECT(Stacks && Scene.Animations.Size() == Stacks->Num());
        for (int32 Index = 0; Stacks && Index < Scene.Animations.Size() && Index < Stacks->Num(); ++Index)
        {
            const FImportAnimation& Animation = Scene.Animations[Index];
            const double Start = static_cast<double>((*Stacks)[Index].Find(TEXT("localStart"))->GetInt64Or(-1)) / 46186158000.0;
            const double Stop  = static_cast<double>((*Stacks)[Index].Find(TEXT("localStop"))->GetInt64Or(-1)) / 46186158000.0;
            TEST_EXPECT(Math::Abs(Animation.StartTime - Start) < 1.0e-9 && Math::Abs(Animation.EndTime - Stop) < 1.0e-9 && Stop > Start && !Animation.AnimatedNodes.IsEmpty());
        }
    }

    TEST_SECTION(TEXT("A file of animation alone imports as stub animations and no meshes"));
    {
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("blender_animation.fbx")), EMeshImportFlags::None, Scene, Error));
        TEST_EXPECT(Scene.Meshes.IsEmpty() && !Scene.Animations.IsEmpty() && Scene.Animations[0].EndTime > Scene.Animations[0].StartTime);
    }

    TEST_SECTION(TEXT("A file that isn't FBX is refused, naming why"));
    {
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(!Importer.ImportFromFile(FStringView(Folder + TEXT("types.json")), EMeshImportFlags::None, Scene, Error) && Error.Contains(TEXT("isn't an FBX file")));
    }

    TEST_END();
}
