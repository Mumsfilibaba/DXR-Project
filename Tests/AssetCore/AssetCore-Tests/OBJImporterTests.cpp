#include "OBJImporterTests.h"

#include <AssetCore/ModelImporters/OBJImporter.h>
#include <Core/Filesystem/File.h>
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/TestMacros.h"

#include <cmath>

static bool WriteText(const FString& Filename, const FString& Text)
{
    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
    return FileHandle && File::WriteTextFile(FileHandle.Get(), Text);
}

// The OBJ importer on files written here: a triangle imported as it is, mirrored to left-handed and with its X axis inverted
bool OBJImporter_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("OBJImporterTests.Scratch"));
    File::DeleteDirectoryTree(Root);
    FOBJImporter Importer;

    TEST_SECTION(TEXT("The import flags mirror the meshes as they do the other formats': left-handed negates Z and reverses the winding, and inverting X negates X (B4)"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/triangle.obj"), TEXT("v 1 2 3\nv 4 2 3\nv 1 5 6\nvn 0 0 1\nf 1//1 2//1 3//1\n")));

        FImportScene Plain;
        FImportScene LeftHanded;
        FImportScene Inverted;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/triangle.obj")), EMeshImportFlags::None, Plain, Error));
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/triangle.obj")), EMeshImportFlags::ForceLeftHanded, LeftHanded, Error));
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/triangle.obj")), EMeshImportFlags::InvertAxisX, Inverted, Error));
        TEST_EXPECT(Plain.Meshes.Size() == 1 && LeftHanded.Meshes.Size() == 1 && Inverted.Meshes.Size() == 1);
        if (Plain.Meshes.Size() == 1 && LeftHanded.Meshes.Size() == 1 && Inverted.Meshes.Size() == 1)
        {
            const FMeshData& Mesh   = Plain.Meshes[0];
            const FMeshData& Left   = LeftHanded.Meshes[0];
            const FMeshData& Mirror = Inverted.Meshes[0];
            TEST_EXPECT(Mesh.Vertices.Size() == 3 && Left.Vertices.Size() == 3 && Mirror.Vertices.Size() == 3 && Mesh.Indices.Size() == 3 && Left.Indices.Size() == 3);
            for (int32 Vertex = 0; Vertex < Mesh.Vertices.Size() && Vertex < Left.Vertices.Size() && Vertex < Mirror.Vertices.Size(); ++Vertex)
            {
                TEST_EXPECT(Left.Vertices[Vertex].Position.Z == -Mesh.Vertices[Vertex].Position.Z && Left.Vertices[Vertex].Position.X == Mesh.Vertices[Vertex].Position.X);
                TEST_EXPECT(Mirror.Vertices[Vertex].Position.X == -Mesh.Vertices[Vertex].Position.X && Mirror.Vertices[Vertex].Position.Z == Mesh.Vertices[Vertex].Position.Z);
            }

            TEST_EXPECT(Mesh.Indices.Size() == 3 && Left.Indices.Size() == 3 && Left.Indices[0] == Mesh.Indices[0] && Left.Indices[1] == Mesh.Indices[2] && Left.Indices[2] == Mesh.Indices[1]);
        }
    }

    TEST_SECTION(TEXT("A file without normals gets them from its smoothing groups: a fold in one group shares a normal at its edge, and with smoothing off each face keeps its own (B5)"));
    {
        // Two triangles folded along the edge from point 1 to point 2, one lying in z = 0 and one in x = 0
        const FString Fold = TEXT("v 1 0 0\nv 0 0 0\nv 0 1 0\nv 0 0 1\n");
        TEST_EXPECT(WriteText(Root + TEXT("/smooth.obj"), Fold + TEXT("s 1\nf 1 3 2\nf 2 3 4\n")));
        TEST_EXPECT(WriteText(Root + TEXT("/flat.obj"), Fold + TEXT("s off\nf 1 3 2\nf 2 3 4\n")));

        FImportScene Smooth;
        FImportScene Flat;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/smooth.obj")), EMeshImportFlags::None, Smooth, Error) && Smooth.Meshes.Size() == 1);
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/flat.obj")), EMeshImportFlags::None, Flat, Error) && Flat.Meshes.Size() == 1);
        if (Smooth.Meshes.Size() == 1 && Flat.Meshes.Size() == 1)
        {
            // Smoothed, the fold's four points are four vertices, each normal of unit length; flat, the edge's two points are split by face
            TEST_EXPECT(Smooth.Meshes[0].Vertices.Size() == 4 && Flat.Meshes[0].Vertices.Size() == 6);
            for (const FSourceVertex& Vertex : Smooth.Meshes[0].Vertices)
            {
                TEST_EXPECT(Vertex.Normal.GetLength() > 0.999f && Vertex.Normal.GetLength() < 1.001f);
            }

            for (const FSourceVertex& Vertex : Flat.Meshes[0].Vertices)
            {
                const bool bAxis = std::fabs(std::fabs(Vertex.Normal.X) + std::fabs(Vertex.Normal.Y) + std::fabs(Vertex.Normal.Z) - 1.0f) < 1.0e-5f;
                TEST_EXPECT(bAxis && Vertex.Normal.GetLength() > 0.999f);
            }
        }
    }

    File::DeleteDirectoryTree(Root);

    TEST_END();
}
