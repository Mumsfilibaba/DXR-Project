#include "FBXImporterTests.h"

#include <AssetCore/ModelImporters/FBXImporter.h>
#include <Core/Json/Json.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>
#include <Core/Filesystem/File.h>
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/TestMacros.h"

#include <cmath>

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

    TEST_SECTION(TEXT("A mesh without a normal layer gets smooth normals from its polygons, of unit length (B5)"));
    {
        // A pyramid written here as text, its four sides and base with no normals
        const FString Root = File::MakeAbsolute(TEXT("FBXImporterTests.Scratch"));
        const FString Pyramid = Root + TEXT("/pyramid.fbx");
        File::CreateDirectoryTree(Root);
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Pyramid);
            TEST_EXPECT(Handle && File::WriteTextFile(Handle.Get(), FString(TEXT("; FBX 7.4.0 project file\nObjects:  {\n\tGeometry: 10, \"Geometry::Pyramid\", \"Mesh\" {\n")
                TEXT("\t\tVertices: *15 {\n\t\t\ta: -1,0,-1,1,0,-1,1,0,1,-1,0,1,0,2,0\n\t\t}\n")
                TEXT("\t\tPolygonVertexIndex: *16 {\n\t\t\ta: 0,1,2,-4,0,4,-2,1,4,-3,2,4,-4,3,4,-1\n\t\t}\n\t}\n")
                TEXT("\tModel: 20, \"Model::Pyramid\", \"Mesh\" {\n\t}\n}\nConnections:  {\n\tC: \"OO\",20,0\n\tC: \"OO\",10,20\n}\n"))));
        }

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Pyramid), EMeshImportFlags::None, Scene, Error) && Scene.Meshes.Size() == 1);
        for (int32 Index = 0; Scene.Meshes.Size() == 1 && Index < Scene.Meshes[0].Vertices.Size(); ++Index)
        {
            const float Length = Scene.Meshes[0].Vertices[Index].Normal.GetLength();
            TEST_EXPECT(Length > 0.999f && Length < 1.001f);
        }

        // The apex is shared by the four sides alone, so its normal points straight along their sum, up from the base
        bool bApex = false;
        for (int32 Index = 0; Scene.Meshes.Size() == 1 && Index < Scene.Meshes[0].Vertices.Size(); ++Index)
        {
            const FSourceVertex& Vertex = Scene.Meshes[0].Vertices[Index];
            bApex = bApex || (Vertex.Position.Y > 1.99f && std::fabs(std::fabs(Vertex.Normal.Y) - 1.0f) < 1.0e-4f);
        }

        TEST_EXPECT(bApex);
        File::DeleteDirectoryTree(Root);
    }

    TEST_SECTION(TEXT("Two materials' polygons sharing an edge weld apart, each submesh's indices inside its own range (B20)"));
    {
        // Two quads written here as text, sharing the edge from (1, 0, 0) to (1, 0, 1), each given its own material by polygon
        const FString Root  = File::MakeAbsolute(TEXT("FBXImporterTests.Scratch"));
        const FString Quads = Root + TEXT("/quads.fbx");
        File::CreateDirectoryTree(Root);
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Quads);
            TEST_EXPECT(Handle && File::WriteTextFile(Handle.Get(), FString(TEXT("; FBX 7.4.0 project file\nObjects:  {\n\tGeometry: 10, \"Geometry::Quads\", \"Mesh\" {\n")
                TEXT("\t\tVertices: *18 {\n\t\t\ta: 0,0,0,1,0,0,1,0,1,0,0,1,2,0,0,2,0,1\n\t\t}\n")
                TEXT("\t\tPolygonVertexIndex: *8 {\n\t\t\ta: 0,3,2,-2,1,2,5,-5\n\t\t}\n")
                TEXT("\t\tLayerElementMaterial: 0 {\n\t\t\tMappingInformationType: \"ByPolygon\"\n\t\t\tReferenceInformationType: \"IndexToDirect\"\n")
                TEXT("\t\t\tMaterials: *2 {\n\t\t\t\ta: 0,1\n\t\t\t}\n\t\t}\n\t}\n")
                TEXT("\tModel: 20, \"Model::Quads\", \"Mesh\" {\n\t}\n")
                TEXT("\tMaterial: 30, \"Material::Left\", \"\" {\n\t}\n\tMaterial: 31, \"Material::Right\", \"\" {\n\t}\n}\n")
                TEXT("Connections:  {\n\tC: \"OO\",20,0\n\tC: \"OO\",10,20\n\tC: \"OO\",30,20\n\tC: \"OO\",31,20\n}\n"))));
        }

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Quads), EMeshImportFlags::None, Scene, Error) && Scene.Meshes.Size() == 1);
        if (Scene.Meshes.Size() == 1)
        {
            const FMeshData& Mesh = Scene.Meshes[0];
            TEST_EXPECT(Mesh.SubMeshes.Size() == 2 && Mesh.Vertices.Size() == 8);
            for (const FSubMesh& SubMesh : Mesh.SubMeshes)
            {
                bool bInside = SubMesh.IndexCount == 6 && SubMesh.VertexCount == 4;
                for (uint32 Index = SubMesh.StartIndex; Index < SubMesh.StartIndex + SubMesh.IndexCount; ++Index)
                {
                    bInside = bInside && Mesh.Indices[Index] >= SubMesh.BaseVertex && Mesh.Indices[Index] < SubMesh.BaseVertex + SubMesh.VertexCount;
                }

                TEST_EXPECT(bInside);
            }
        }

        File::DeleteDirectoryTree(Root);
    }

    TEST_SECTION(TEXT("A texture's path of more than 255 bytes is kept whole (B10)"));
    {
        const FString Root = File::MakeAbsolute(TEXT("FBXImporterTests.Scratch"));
        const FString Path = Root + TEXT("/textured.fbx");
        FString LongName = TEXT("Textures/");
        for (int32 Index = 0; Index < 30; ++Index)
        {
            LongName += TEXT("long_name_");
        }

        LongName += TEXT(".png");
        File::CreateDirectoryTree(Root);
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Path);
            TEST_EXPECT(Handle && File::WriteTextFile(Handle.Get(), FString(TEXT("; FBX 7.4.0 project file\nObjects:  {\n\tGeometry: 10, \"Geometry::Pyramid\", \"Mesh\" {\n")
                TEXT("\t\tVertices: *15 {\n\t\t\ta: -1,0,-1,1,0,-1,1,0,1,-1,0,1,0,2,0\n\t\t}\n")
                TEXT("\t\tPolygonVertexIndex: *16 {\n\t\t\ta: 0,1,2,-4,0,4,-2,1,4,-3,2,4,-4,3,4,-1\n\t\t}\n\t}\n")
                TEXT("\tModel: 20, \"Model::Pyramid\", \"Mesh\" {\n\t}\n")
                TEXT("\tMaterial: 30, \"Material::Stone\", \"\" {\n\t}\n")
                TEXT("\tTexture: 40, \"Texture::Stone\", \"\" {\n\t\tRelativeFilename: \"")) + LongName + FString(TEXT("\"\n\t}\n}\n")
                TEXT("Connections:  {\n\tC: \"OO\",20,0\n\tC: \"OO\",10,20\n\tC: \"OO\",30,20\n\tC: \"OP\",40,30, \"DiffuseColor\"\n}\n"))));
        }

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(LongName.Length() > 255);
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Path), EMeshImportFlags::None, Scene, Error) && Scene.Textures.Size() == 1);
        TEST_EXPECT(Scene.Textures.Size() == 1 && Scene.Textures[0].SourcePath.EndsWith(LongName));
        File::DeleteDirectoryTree(Root);
    }

    TEST_SECTION(TEXT("A file of 2 GB or more is refused by name rather than read (B6)"));
    {
        const FString Root = File::MakeAbsolute(TEXT("FBXImporterTests.Scratch"));
        const FString Big  = Root + TEXT("/Big.fbx");
        File::CreateDirectoryTree(Root);
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Big);
            TEST_EXPECT(Handle && Handle->Truncate(int64(5) << 29));
        }

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(!Importer.ImportFromFile(FStringView(Big), EMeshImportFlags::None, Scene, Error) && Error.Contains(TEXT("Big.fbx")) && Error.Contains(TEXT("2.50 GB")));
        File::DeleteDirectoryTree(Root);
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
