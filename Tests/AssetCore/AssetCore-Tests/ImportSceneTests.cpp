#include "ImportSceneTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Math/Math.h>
#include <Core/Platform/PlatformFile.h>
#include <AssetCore/ModelImporters/OBJImporter.h>
#include <AssetCore/ImportScene.h>

#include "TestCommon/TestMacros.h"

#include <cmath>

static bool WriteText(const FString& Filename, const FString& Text)
{
    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
    return FileHandle && File::WriteTextFile(FileHandle.Get(), Text);
}

static bool IsNear(const FVector3& A, const FVector3& B)
{
    return Math::Abs(A.X - B.X) < 1e-4f && Math::Abs(A.Y - B.Y) < 1e-4f && Math::Abs(A.Z - B.Z) < 1e-4f;
}

static FVector3 MirrorAlong(FVector3 Vector, int32 Axis)
{
    (Axis == 0 ? Vector.X : (Axis == 1 ? Vector.Y : Vector.Z)) *= -1.0f;
    return Vector;
}

static FMeshData MakeTriangle()
{
    FMeshData Mesh;
    Mesh.Name = TEXT("Triangle");

    const FVector3 Positions[] = { FVector3(0.0f, 0.0f, 0.0f), FVector3(1.0f, 0.0f, 0.0f), FVector3(0.0f, 1.0f, 0.0f) };
    for (const FVector3& Position : Positions)
    {
        FSourceVertex& Vertex = Mesh.Vertices.Emplace();
        Vertex.Position    = Position;
        Vertex.Normal      = FVector3(1.0f, 0.0f, 1.0f).GetNormalized();
        Vertex.Tangent     = FVector3(1.0f, 0.0f, 0.0f);
        Vertex.TangentSign = 1.0f;
    }

    Mesh.Indices = { 0, 1, 2 };

    FSubMesh& SubMesh = Mesh.SubMeshes.Emplace();
    SubMesh.VertexCount   = 3;
    SubMesh.IndexCount    = 3;
    SubMesh.MaterialIndex = 0;
    return Mesh;
}

// Whether a polygon laid to face along +X, +Y, +Z, -X, -Y or -Z, by Facing, splits into triangles that cover it once: as many as its corners
// less two, none turned over, their areas adding up to its own
static bool SplitsWhole(const TArray<double>& Outline, int32 Facing = 2)
{
    const int32   Across     = (Facing + (Facing < 3 ? 1 : 2)) % 3;
    const int32   Up         = (Facing + (Facing < 3 ? 2 : 1)) % 3;
    const int32   NumCorners = Outline.Size() / 2;
    TArray<double> Points;
    TArray<int32>  FacePoints;
    double         Area = 0.0;
    for (int32 Corner = 0; Corner < NumCorners; ++Corner)
    {
        const int32 Next = (Corner + 1) % NumCorners;
        Area += Outline[Corner * 2] * Outline[Next * 2 + 1] - Outline[Corner * 2 + 1] * Outline[Next * 2];

        double Point[3] = {};
        Point[Across] = Outline[Corner * 2];
        Point[Up]     = Outline[Corner * 2 + 1];
        Points.Append(Point, 3);
        FacePoints.Add(Corner);
    }

    TArray<int32> Triangles;
    ImportScenes::TriangulatePolygon(Points, FacePoints.Data(), NumCorners, Triangles);
    if (Triangles.Size() != (NumCorners - 2) * 3)
    {
        return false;
    }

    double Covered = 0.0;
    for (int32 Index = 0; Index < Triangles.Size(); Index += 3)
    {
        const double* A = &Outline[Triangles[Index] * 2];
        const double* B = &Outline[Triangles[Index + 1] * 2];
        const double* C = &Outline[Triangles[Index + 2] * 2];
        const double  Turn = (B[0] - A[0]) * (C[1] - A[1]) - (B[1] - A[1]) * (C[0] - A[0]);
        if (Turn < -1.0e-9 * Area)
        {
            return false;
        }

        Covered += Turn;
    }

    return Math::Abs(Covered - Area) <= 1.0e-6 * Area;
}

static bool SplitsInto(const TArray<double>& Points, const TArray<int32>& Expected)
{
    TArray<int32> FacePoints;
    for (int32 Corner = 0; Corner < Points.Size() / 3; ++Corner)
    {
        FacePoints.Add(Corner);
    }

    TArray<int32> Triangles;
    ImportScenes::TriangulatePolygon(Points, FacePoints.Data(), FacePoints.Size(), Triangles);
    return Triangles == Expected;
}

bool ImportScene_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("OBJ objects become nodes with identity transforms, their materials picked through slots and textures listed once"));
    {
        const FString Root = File::MakeAbsolute(TEXT("ImportSceneTests.Scratch"));
        File::DeleteDirectoryTree(Root);

        TEST_EXPECT(WriteText(Root + TEXT("/Crate.mtl"),
            TEXT("newmtl Wood\nKd 0.5 0.4 0.3\nmap_Kd Textures\\wood.png\n\nnewmtl Metal\nmap_Kd Textures/wood.png\nmap_bump Textures/metal_n.png\n")));
        TEST_EXPECT(WriteText(Root + TEXT("/Crate.obj"),
            TEXT("mtllib Crate.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nv 1 1 0\n")
            TEXT("o Crate\nusemtl Wood\nf 1 2 3\nusemtl Metal\nf 2 4 3\n")
            TEXT("o Lid\nusemtl Wood\nf 1 2 4\n")));

        FOBJImporter Importer;
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Crate.obj")), EMeshImportFlags::Default, Scene, Error));

        TEST_EXPECT(Scene.Nodes.Size() == 2 && Scene.Meshes.Size() == 2 && Scene.Materials.Size() == 2 && Scene.Textures.Size() == 2);
        if (Scene.Nodes.Size() == 2 && Scene.Meshes.Size() == 2 && Scene.Materials.Size() == 2 && Scene.Textures.Size() == 2)
        {
            const FImportNode& Crate = Scene.Nodes[0];
            const FImportNode& Lid   = Scene.Nodes[1];
            TEST_EXPECT(Crate.Name.Equals(TEXT("Crate")) && Lid.Name.Equals(TEXT("Lid")));
            TEST_EXPECT(Crate.Parent == -1 && Lid.Parent == -1);
            TEST_EXPECT(Crate.LocalTransform == FMatrix4::Identity() && Lid.LocalTransform == FMatrix4::Identity());
            TEST_EXPECT(Crate.Mesh == 0 && Lid.Mesh == 1);

            TEST_EXPECT(Crate.Materials.Size() == 2 && Crate.Materials[0] == 0 && Crate.Materials[1] == 1);
            TEST_EXPECT(Lid.Materials.Size() == 1 && Lid.Materials[0] == 0);
            TEST_EXPECT(Scene.Meshes[0].SubMeshes.Size() == 2 && Scene.Meshes[0].SubMeshes[0].MaterialIndex == 0 && Scene.Meshes[0].SubMeshes[1].MaterialIndex == 1);
            TEST_EXPECT(Scene.Meshes[0].Vertices.Size() == 4 && Scene.Meshes[0].Indices.Size() == 6);

            TEST_EXPECT(Scene.Textures[0].SourcePath.Equals(Root + TEXT("/Textures/wood.png")));
            TEST_EXPECT(Scene.Textures[1].SourcePath.Equals(Root + TEXT("/Textures/metal_n.png")));

            const FImportMaterial& Wood  = Scene.Materials[0];
            const FImportMaterial& Metal = Scene.Materials[1];
            TEST_EXPECT(Wood.Name.Equals(TEXT("Wood")) && Metal.Name.Equals(TEXT("Metal")));
            TEST_EXPECT(Wood.Textures[EMaterialTexture::Diffuse] == 0 && Wood.Textures[EMaterialTexture::Normal] == -1);
            TEST_EXPECT(Metal.Textures[EMaterialTexture::Diffuse] == 0 && Metal.Textures[EMaterialTexture::Normal] == 1);
            TEST_EXPECT(IsNear(Wood.Diffuse, FVector3(1.0f, 1.0f, 1.0f)));
        }

        // A base colour map replaces Kd, as Blender reads it, unless the Sponza convention multiplies the map by it
        FImportScene Sponza;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Crate.obj")), EMeshImportFlags::Default | EMeshImportFlags::OBJSponzaConvention, Sponza, Error));
        TEST_EXPECT(Sponza.Materials.Size() == 2 && IsNear(Sponza.Materials[0].Diffuse, FVector3(0.5f, 0.4f, 0.3f)));

        File::DeleteDirectoryTree(Root);
    }

    TEST_SECTION(TEXT("Baking places each node's mesh with its transform relative to the scene, through its own material slots"));
    {
        FImportScene Scene;
        Scene.Meshes.Add(MakeTriangle());
        Scene.Materials.Emplace().Name = TEXT("First");
        Scene.Materials.Emplace().Name = TEXT("Second");
        Scene.Materials[1].Textures[EMaterialTexture::Diffuse] = 0;
        Scene.Textures.Emplace().SourcePath = TEXT("C:/Art/Second.png");

        FImportNode& Root = Scene.Nodes.Emplace();
        Root.Name           = TEXT("Root");
        Root.LocalTransform = FMatrix4::Translation(10.0f, 0.0f, 0.0f);

        FImportNode& Child = Scene.Nodes.Emplace();
        Child.Name           = TEXT("Child");
        Child.Parent         = 0;
        Child.LocalTransform = FMatrix4::Translation(0.0f, 5.0f, 0.0f);
        Child.Mesh           = 0;
        Child.Materials      = { 1 };

        FImportNode& Stretched = Scene.Nodes.Emplace();
        Stretched.Name           = TEXT("Stretched");
        Stretched.LocalTransform = FMatrix4::Scale(2.0f, 1.0f, 1.0f);
        Stretched.Mesh           = 0;
        Stretched.Materials      = { 0 };

        FImportNode& Mirrored = Scene.Nodes.Emplace();
        Mirrored.Name           = TEXT("Mirrored");
        Mirrored.LocalTransform = FMatrix4::Scale(-1.0f, 1.0f, 1.0f);
        Mirrored.Mesh           = 0;

        // Flattened along X, as a decal is, and mirrored too
        for (const float Y : { 1.0f, -1.0f })
        {
            FImportNode& Flattened = Scene.Nodes.Emplace();
            Flattened.Name           = TEXT("Flattened");
            Flattened.LocalTransform = FMatrix4::Scale(0.0f, Y, 1.0f);
            Flattened.Mesh           = 0;
        }

        TEST_EXPECT(ImportScenes::GetWorldTransform(Scene, 1).GetTranslation() == FVector3(10.0f, 5.0f, 0.0f));

        const FMeshData Meshes[] = { ImportScenes::BakeNodeMesh(Scene, 1), ImportScenes::BakeNodeMesh(Scene, 2), ImportScenes::BakeNodeMesh(Scene, 3) };
        {
            const FMeshData& Placed = Meshes[0];
            TEST_EXPECT(Placed.Name.Equals(TEXT("Child")));
            TEST_EXPECT(IsNear(Placed.Vertices[1].Position, FVector3(11.0f, 5.0f, 0.0f)));
            TEST_EXPECT(Placed.SubMeshes[0].MaterialIndex == 1);

            const FMeshData& Stretch = Meshes[1];
            TEST_EXPECT(Stretch.Name.Equals(TEXT("Stretched")) && IsNear(Stretch.Vertices[1].Position, FVector3(2.0f, 0.0f, 0.0f)));
            TEST_EXPECT(IsNear(Stretch.Vertices[0].Normal, FVector3(0.5f, 0.0f, 1.0f).GetNormalized()));
            TEST_EXPECT(Stretch.SubMeshes[0].MaterialIndex == 0);

            const FMeshData& Mirror = Meshes[2];
            TEST_EXPECT(IsNear(Mirror.Vertices[1].Position, FVector3(-1.0f, 0.0f, 0.0f)));
            TEST_EXPECT(Mirror.Indices[0] == 0 && Mirror.Indices[1] == 2 && Mirror.Indices[2] == 1);
            TEST_EXPECT(Mirror.Vertices[0].TangentSign == -1.0f && IsNear(Mirror.Vertices[0].Tangent, FVector3(-1.0f, 0.0f, 0.0f)));
            TEST_EXPECT(Mirror.SubMeshes[0].MaterialIndex == -1);
        }

        TEST_EXPECT(Scene.Meshes.Size() == 1 && IsNear(Scene.Meshes[0].Vertices[1].Position, FVector3(1.0f, 0.0f, 0.0f)));

        // What's left of a normal is along the axis it's flattened on, whichever way the scale is written
        for (const int32 Node : { 4, 5 })
        {
            const FMeshData Flat = ImportScenes::BakeNodeMesh(Scene, Node);
            bool bAlongX = !Flat.Vertices.IsEmpty();
            for (const FSourceVertex& Vertex : Flat.Vertices)
            {
                bAlongX = bAlongX && !Vertex.Normal.ContainsNaN() && Math::Abs(Math::Abs(Vertex.Normal.X) - 1.0f) < 1.0e-5f && Vertex.Normal.Y == 0.0f && Vertex.Normal.Z == 0.0f && Vertex.Position.X == 0.0f;
            }

            TEST_EXPECT(bAlongX);
        }
    }

    TEST_SECTION(TEXT("A quad splits from its first corner, or its second where that would turn a triangle over, whichever way it faces"));
    {
        TEST_EXPECT(SplitsInto({ 0, 0, 0, 2, 0, 0, 2, 2, 0, 0, 2, 0 }, { 0, 1, 2, 0, 2, 3 }));
        TEST_EXPECT(SplitsInto({ 0, 0, 0, 2, 0, 0, 0.5, 0.5, 0, 0, 2, 0 }, { 0, 1, 2, 0, 2, 3 }));
        TEST_EXPECT(SplitsInto({ 0, 0, 0, 0, -2, 0, 2, 0, 0, 0.5, -0.5, 0 }, { 0, 1, 3, 1, 2, 3 }));

        // A corner halfway along an edge leaves a triangle without an area, which isn't turned over
        TEST_EXPECT(SplitsInto({ 0, 0, 0, 1, 0, 0, 2, 0, 0, 0, 2, 0 }, { 0, 1, 2, 0, 2, 3 }));
        for (int32 Facing = 0; Facing < 6; ++Facing)
        {
            TEST_EXPECT(SplitsWhole({ 0, 0, 2, 0, 2, 2, 0, 2 }, Facing));
            for (int32 Concave = 0; Concave < 4; ++Concave)
            {
                const double Dart[4][2] = { { 0.5, 0.5 }, { 2, 0 }, { 4, 4 }, { 0, 2 } };
                TArray<double> Outline;
                for (int32 Corner = 0; Corner < 4; ++Corner)
                {
                    Outline.Append(Dart[(Corner + Concave) % 4], 2);
                }

                TEST_EXPECT(SplitsWhole(Outline, Facing));
            }
        }
    }

    TEST_SECTION(TEXT("A larger face is clipped from its lowest ear, with holes bridged to its outline, crossed outlines and thousands of corners"));
    {
        TEST_EXPECT(SplitsInto({ 0, 0, 0, 4, 0, 0, 4, 1, 0, 1, 1, 0, 1, 4, 0, 0, 4, 0 }, { 0, 1, 2, 0, 2, 3, 5, 0, 3, 3, 4, 5 }));
        for (int32 Facing = 0; Facing < 6; ++Facing)
        {
            TEST_EXPECT(SplitsWhole({ 0, 0, 4, 0, 4, 1, 1, 1, 1, 4, 0, 4 }, Facing));
        }

        // A square's hole bridged from the outline's first corner to one of its own and then another, and two holes with a bridge each
        TEST_EXPECT(SplitsWhole({ 0, 0, 3, 3, 3, 7, 7, 7, 7, 3, 3, 3, 0, 0, 10, 0, 10, 10, 0, 10 }));
        TEST_EXPECT(SplitsWhole({ 0, 0, 3, 7, 7, 7, 7, 3, 3, 3, 3, 7, 0, 0, 10, 0, 10, 10, 0, 10 }));
        TEST_EXPECT(SplitsWhole({ 0, 0, 1, 1, 1, 4, 4, 4, 4, 1, 1, 1, 0, 0, 20, 0, 20, 10, 16, 6, 16, 3, 12, 3, 12, 6, 16, 6, 20, 10, 0, 10 }));

        // Clipping a corner frees the one before it as well as the one after, or the next ear is found further on
        TEST_EXPECT(SplitsInto({ 4, 6, 0, 2, 0, 0, 4, 5, 0, 3, 0, 0, 6, 1, 0, 5, 1, 0 }, { 0, 1, 2, 5, 0, 2, 5, 2, 3, 3, 4, 5 }));

        // Two holes bridged from one corner of the outline, which then stands there three times
        TEST_EXPECT(SplitsWhole({ 0, 0, 8, 2, 8, 4, 12, 4, 12, 2, 8, 2, 0, 0, 20, 0, 20, 20, 0, 20, 0, 0, 2, 8, 2, 12, 4, 12, 4, 8, 2, 8 }));

        // A thin ring of 32 corners a side, cut open once
        TArray<double> Ring;
        for (int32 Corner = 0; Corner <= 32; ++Corner)
        {
            const double Angle = 2.0 * 3.14159265358979323846 * (Corner % 32) / 32.0;
            Ring.Append({ 5.0 * std::cos(Angle), 5.0 * std::sin(Angle) });
        }

        for (int32 Corner = 32; Corner >= 0; --Corner)
        {
            const double Angle = 2.0 * 3.14159265358979323846 * (Corner % 32) / 32.0;
            Ring.Append({ 4.9 * std::cos(Angle), 4.9 * std::sin(Angle) });
        }

        TEST_EXPECT(SplitsWhole(Ring));

        // A crossed outline has no ears at some point, and still gives its triangles
        const TArray<double> Crossed = { 0, 0, 0, 4, 4, 0, 4, 0, 0, 0, 4, 0, 2, 6, 0, 2, -2, 0 };
        const int32          Corners[6] = { 0, 1, 2, 3, 4, 5 };
        TArray<int32>        Triangles;
        ImportScenes::TriangulatePolygon(Crossed, Corners, 6, Triangles);
        TEST_EXPECT(Triangles.Size() == 12);

        // 3,000 corners in a star of 50 points
        TArray<double> Star;
        for (int32 Corner = 0; Corner < 3000; ++Corner)
        {
            const double Angle  = 2.0 * 3.14159265358979323846 * Corner / 3000.0;
            const double Radius = 1.0 + 0.3 * std::sin(50.0 * Angle);
            Star.Append({ Radius * std::cos(Angle), Radius * std::sin(Angle) });
        }

        TEST_EXPECT(SplitsWhole(Star));

        Triangles.Reset();
        ImportScenes::TriangulatePolygon(Crossed, Corners, 2, Triangles);
        TEST_EXPECT(Triangles.IsEmpty());
    }

    TEST_SECTION(TEXT("A transform mirrored with its meshes places them where the original did, mirrored"));
    {
        FMatrix4 Transform = FMatrix4::Identity();
        Transform.M[0][0] = 0.0f;
        Transform.M[0][2] = -1.0f;
        Transform.M[2][0] = 1.0f;
        Transform.M[2][2] = 0.0f;
        Transform.SetTranslation(FVector3(1.0f, 2.0f, 3.0f));

        const FVector3 Point(1.0f, 2.0f, 3.0f);
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            const FVector3 Expected = MirrorAlong(Transform.Transform(Point), Axis);
            TEST_EXPECT(IsNear(ImportScenes::MirrorTransform(Transform, Axis).Transform(MirrorAlong(Point, Axis)), Expected));
        }
    }

    TEST_END();
}
