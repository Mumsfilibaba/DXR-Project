#include "OBJImporterTests.h"

#include <AssetCore/ModelImporters/OBJImporter.h>
#include <Core/Filesystem/File.h>
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/TestMacros.h"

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

    File::DeleteDirectoryTree(Root);

    TEST_END();
}
