#include "AlembicImporterTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/AssetMetadata.h>
#include <AssetCore/GeometryCacheAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/ModelImporters/AlembicImporter.h>
#include <AssetCore/ModelImporters/USDImporter.h>
#include <Core/Containers/Function.h>
#include <Core/Containers/Pair.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/AlembicTestArchive.h"
#include "TestCommon/TestMacros.h"

#include <cmath>

// Blender's Alembic exports imported: the scene against Blender's USD export of it through the USD importer, which places, mirrors and
// winds meshes the engine's way already; the schema fixture's face sets, SubD, NURBS surface, instance, camera and what's left out; caches
// of constant and changing topology through the factory; Maya's centimetres and hidden objects in patched copies

static FString GetFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/Alembic/") + Name;
}

static bool Import(IModelImporter& Importer, const FString& Path, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError)
{
    return Importer.ImportFromFile(FStringView(Path), Flags, OutScene, OutError);
}

static bool Import(IModelImporter& Importer, const FString& Path, const FModelImportOptions& Options, FImportScene& OutScene, FString& OutError)
{
    return Importer.ImportFromFile(FStringView(Path), Options, OutScene, OutError);
}

static int32 FindNode(const FImportScene& Scene, const FString& Name, int32 Parent = -2)
{
    for (int32 Index = 0; Index < Scene.Nodes.Size(); ++Index)
    {
        if (Scene.Nodes[Index].Name == Name && (Parent == -2 || Scene.Nodes[Index].Parent == Parent))
        {
            return Index;
        }
    }

    return -1;
}

// The mesh node named Name under a transform node of ParentName
static int32 FindMeshNode(const FImportScene& Scene, const FString& ParentName, const FString& Name)
{
    for (int32 Index = 0; Index < Scene.Nodes.Size(); ++Index)
    {
        const FImportNode& Node = Scene.Nodes[Index];
        if (Node.Name == Name && Node.Mesh >= 0 && Node.Parent >= 0 && Scene.Nodes[Node.Parent].Name == ParentName)
        {
            return Index;
        }
    }

    return -1;
}

static FVector3 TransformPoint(const FMatrix4& Matrix, const FVector3& Point)
{
    return FVector3(Point.X * Matrix.M[0][0] + Point.Y * Matrix.M[1][0] + Point.Z * Matrix.M[2][0] + Matrix.M[3][0],
                    Point.X * Matrix.M[0][1] + Point.Y * Matrix.M[1][1] + Point.Z * Matrix.M[2][1] + Matrix.M[3][1],
                    Point.X * Matrix.M[0][2] + Point.Y * Matrix.M[1][2] + Point.Z * Matrix.M[2][2] + Matrix.M[3][2]);
}

static bool HasWarning(const FImportScene& Scene, const CHAR_T* Text)
{
    return Scene.Warnings.ContainsWithPredicate([Text](const FString& Warning) { return Warning.Contains(Text); });
}

// A placed mesh's corners in the scene's space, each with its UV
struct FPlacedCorner
{
    FVector3 Position;
    FVector2 UV;
};

static TArray<FPlacedCorner> GetPlacedCorners(const FImportScene& Scene, int32 NodeIndex)
{
    TArray<FPlacedCorner> Corners;
    const FMatrix4   World = ImportScenes::GetWorldTransform(Scene, NodeIndex);
    const FMeshData& Mesh  = Scene.Meshes[Scene.Nodes[NodeIndex].Mesh];
    for (uint32 Index : Mesh.Indices)
    {
        Corners.Add({ TransformPoint(World, Mesh.Vertices[Index].Position), Mesh.Vertices[Index].TexCoord });
    }

    return Corners;
}

// Whether every corner of one mesh has a corner of the other at the same place with the same UV, both ways
static bool SameCorners(const TArray<FPlacedCorner>& Left, const TArray<FPlacedCorner>& Right)
{
    const auto Covers = [](const TArray<FPlacedCorner>& From, const TArray<FPlacedCorner>& To)
    {
        for (const FPlacedCorner& Corner : From)
        {
            bool bFound = false;
            for (int32 Index = 0; !bFound && Index < To.Size(); ++Index)
            {
                bFound = (Corner.Position - To[Index].Position).GetLength() < 1.0e-5f && std::fabs(Corner.UV.X - To[Index].UV.X) < 1.0e-5f && std::fabs(Corner.UV.Y - To[Index].UV.Y) < 1.0e-5f;
            }

            if (!bFound)
            {
                return false;
            }
        }

        return true;
    };

    return !Left.IsEmpty() && Covers(Left, Right) && Covers(Right, Left);
}

// The area a mesh covers once placed, and whether each triangle's front, by its winding as the engine reads it, faces where its corners'
// normals do
static double GetPlacedArea(const FImportScene& Scene, int32 NodeIndex, bool& bOutFacing)
{
    const FMatrix4   World = ImportScenes::GetWorldTransform(Scene, NodeIndex);
    const FMeshData& Mesh  = Scene.Meshes[Scene.Nodes[NodeIndex].Mesh];
    double Area = 0.0;
    bOutFacing = true;
    for (int32 Index = 0; Index + 2 < Mesh.Indices.Size(); Index += 3)
    {
        const FVector3 A     = TransformPoint(World, Mesh.Vertices[Mesh.Indices[Index]].Position);
        const FVector3 B     = TransformPoint(World, Mesh.Vertices[Mesh.Indices[Index + 1]].Position);
        const FVector3 C     = TransformPoint(World, Mesh.Vertices[Mesh.Indices[Index + 2]].Position);
        const FVector3 Cross = (B - A).CrossProduct(C - A);
        Area += 0.5 * Cross.GetLength();
        const FVector3& Normal = Mesh.Vertices[Mesh.Indices[Index]].Normal;
        bOutFacing = bOutFacing && Cross.DotProduct(Normal) > 0.0f;
    }

    return Area;
}

static bool ReadBytes(const FString& Filename, TArray<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
    return FileHandle && File::ReadFile(FileHandle.Get(), OutBytes);
}

static bool WriteBytes(const FString& Filename, const TArray<uint8>& Bytes)
{
    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
    return FileHandle && FileHandle->Write(Bytes.Data(), static_cast<uint32>(Bytes.Size())) == Bytes.Size();
}

// A copy of a fixture with the bytes at Offset replaced
static bool PatchCopy(const FString& From, const FString& To, int32 Offset, const TArray<uint8>& Replacement)
{
    TArray<uint8> Bytes;
    if (!ReadBytes(From, Bytes) || Offset < 0 || Offset + Replacement.Size() > Bytes.Size())
    {
        return false;
    }

    for (int32 Index = 0; Index < Replacement.Size(); ++Index)
    {
        Bytes[Offset + Index] = Replacement[Index];
    }

    return WriteBytes(To, Bytes);
}

static int32 FindBytes(const TArray<uint8>& Bytes, const char* Text)
{
    const int32 Length = static_cast<int32>(std::strlen(Text));
    for (int32 Offset = 0; Offset + Length <= Bytes.Size(); ++Offset)
    {
        if (Memory::Memcmp(Bytes.Data() + Offset, Text, static_cast<uint64>(Length)) == 0)
        {
            return Offset;
        }
    }

    return -1;
}

// A property's samples, one per 1/24 s from 1/24 s, each stored apart
template<typename ValueType>
static FTestProperty MakeAnimated(const FString& Name, EAlembicDataType DataType, uint8 Extent, const TArray<TArray<ValueType>>& Samples, const FString& MetaData = FString())
{
    TArray<TArray<uint8>> Blocks;
    for (int32 Sample = 0; Sample < Samples.Size(); ++Sample)
    {
        Blocks.Add(MakeBlock(static_cast<uint8>(20 + Sample), ToBytes(Samples[Sample])));
        Blocks.Add({});
    }

    FTestProperty Property = MakeSampled(Name, EAlembicPropertyType::Array, DataType, Extent, static_cast<uint32>(Samples.Size()), Blocks, MetaData);
    Property.TimeSampling = 1;
    return Property;
}

// Two unit squares side by side along X in the XY plane, sharing an edge, clockwise as Alembic winds them, whose points move up a unit a frame
static const TArray<int32> TwoQuadIndices = { 0, 3, 4, 1, 1, 4, 5, 2 };

static TArray<float> MakeTwoQuadPoints(float Height)
{
    return { 0, 0, Height, 1, 0, Height, 2, 0, Height, 0, 1, Height, 1, 1, Height, 2, 1, Height };
}

static FTestObject MakeMovingQuads(int32 NumFrames)
{
    FTestObject           Mesh = MakeMesh(TEXT("Mesh"), {}, TwoQuadIndices, { 4, 4 });
    TArray<TArray<float>> Points;
    for (int32 Frame = 0; Frame < NumFrames; ++Frame)
    {
        Points.Add(MakeTwoQuadPoints(static_cast<float>(Frame)));
    }

    Mesh.Properties[0].Children[0] = MakeAnimated<float>(TEXT("P"), EAlembicDataType::Float32, 3, Points);
    return Mesh;
}

// An archive of one object imported through the factory, and the frames of the geometry cache it writes; false when anything fails
static bool ImportFrames(FAssetImporter& Importer, const FString& Root, const CHAR_T* Name, const FTestObject& Object, uint32 NumSamples, TArray<FGeometryCacheFrame>& OutFrames, FAssetImportResult& OutResult)
{
    FTestArchive Archive = MakeArchive(FString(), NumSamples);
    Archive.Top.Children.Add(Object);
    const FString Filename = Root + TEXT("/") + Name + TEXT(".abc");
    if (!WriteBytes(Filename, WriteArchive(Archive)))
    {
        return false;
    }

    OutResult = Importer.ImportFile(Filename, FString(TEXT("/Project/")) + Name);
    if (OutResult.Error != EAssetImportError::None)
    {
        LOG_ERROR("'%s' doesn't import: %s", Name, *OutResult.Message);
        return false;
    }

    FGeometryCacheReader Reader;
    FString              Error;
    OutFrames.Clear();
    if (!Reader.OpenAsset(Root + TEXT("/Game/Content/") + Name + TEXT("/GeometryCaches/Mesh.dxrasset"), Error))
    {
        LOG_ERROR("'%s' has no cache: %s", Name, *Error);
        return false;
    }

    for (int32 Frame = 0; Frame < Reader.GetNumFrames(); ++Frame)
    {
        if (!Reader.ReadFrame(Frame, OutFrames.Emplace(), Error))
        {
            LOG_ERROR("'%s''s frame %d doesn't read: %s", Name, Frame, *Error);
            return false;
        }
    }

    return true;
}

bool AlembicImporter_Test()
{
    TEST_BEGIN();

    // What reading a cache's frames warns of, which the import hands on once each
    TArray<FString> FrameWarnings;

    const FString Root = File::MakeAbsolute(TEXT("AlembicImporterTests.Scratch"));
    File::DeleteDirectoryTree(Root);

    TEST_SECTION(TEXT("Blender's scene through the Alembic importer against the same scene through Blender's USD export and the USD importer: placement, mirroring, winding, UVs and the camera"));
    {
        FAlembicImporter Alembic;
        FUSDImporter     USD;
        FImportScene     FromAlembic;
        FImportScene     FromUSD;
        FString          Error;
        TEST_EXPECT(Alembic.MatchExtenstion(TEXT("scene.ABC")) && !Alembic.MatchExtenstion(TEXT("scene.usd")));
        TEST_EXPECT(Import(Alembic, GetFixturePath(TEXT("blender_scene.abc")), EMeshImportFlags::Default, FromAlembic, Error));
        TEST_EXPECT(Import(USD, GetFixturePath(TEXT("blender_scene_usd.usda")), EMeshImportFlags::Default, FromUSD, Error));

        // The same corners with the same UVs, the same area, and every triangle facing where its normals do, for the cube and the sphere
        const CHAR_T* const Meshes[][2] = { { TEXT("Cube"), TEXT("Cube") }, { TEXT("Sphere"), TEXT("Sphere") } };
        for (const auto& Names : Meshes)
        {
            const int32 AlembicNode = FindMeshNode(FromAlembic, Names[0], Names[1]);
            const int32 USDNode     = FindMeshNode(FromUSD, Names[0], Names[1]);
            bool bAlembicFacing = false;
            bool bUSDFacing     = false;
            TEST_EXPECT(AlembicNode >= 0 && USDNode >= 0);
            if (AlembicNode < 0 || USDNode < 0)
            {
                continue;
            }

            TEST_EXPECT(SameCorners(GetPlacedCorners(FromAlembic, AlembicNode), GetPlacedCorners(FromUSD, USDNode)));
            const double AlembicArea = GetPlacedArea(FromAlembic, AlembicNode, bAlembicFacing);
            const double USDArea     = GetPlacedArea(FromUSD, USDNode, bUSDFacing);
            TEST_EXPECT(std::fabs(AlembicArea - USDArea) < 1.0e-4 && AlembicArea > 0.0 && bAlembicFacing && bUSDFacing);
            TEST_EXPECT(FromAlembic.Nodes[AlembicNode].Materials.Size() == 1 && FromAlembic.Nodes[AlembicNode].GeometryCache < 0);
        }

        // The camera's field of view, aspect and planes
        const int32 AlembicCamera = FindNode(FromAlembic, TEXT("Camera"));
        int32       USDCamera     = -1;
        for (int32 Index = 0; Index < FromUSD.Nodes.Size(); ++Index)
        {
            USDCamera = FromUSD.Nodes[Index].Camera >= 0 ? Index : USDCamera;
        }

        int32 AlembicCameraIndex = -1;
        for (int32 Index = 0; Index < FromAlembic.Nodes.Size(); ++Index)
        {
            AlembicCameraIndex = FromAlembic.Nodes[Index].Camera >= 0 ? FromAlembic.Nodes[Index].Camera : AlembicCameraIndex;
        }

        TEST_EXPECT(AlembicCamera >= 0 && USDCamera >= 0 && AlembicCameraIndex >= 0);
        if (USDCamera >= 0 && AlembicCameraIndex >= 0)
        {
            const FImportCamera& A = FromAlembic.Cameras[AlembicCameraIndex];
            const FImportCamera& B = FromUSD.Cameras[FromUSD.Nodes[USDCamera].Camera];
            // Blender writes an Alembic camera's film back as its 36 by 24 mm sensor whatever the render's aspect, where its USD export uses the
            // render's 16:9, so the field of view is the 50 mm lens over 24 mm
            TEST_EXPECT(std::fabs(A.VerticalFov - 2.0f * std::atan(12.0f / 50.0f)) < 1.0e-5f && std::fabs(A.AspectRatio - 1.5f) < 1.0e-5f);
            TEST_EXPECT(std::fabs(A.NearPlane - B.NearPlane) < 1.0e-5f && std::fabs(A.FarPlane - B.FarPlane) < 1.0e-3f);
        }

        // The moving cube is a stub animation; nothing deforms
        TEST_EXPECT(FromAlembic.Animations.Size() == 1 && FromAlembic.Animations[0].AnimatedNodes.Contains(FString(TEXT("Cube"))) && FromAlembic.GeometryCaches.IsEmpty());
        TEST_EXPECT(std::fabs(FromAlembic.Animations[0].StartTime - 1.0 / 24.0) < 1.0e-9 && std::fabs(FromAlembic.Animations[0].EndTime - 10.0 / 24.0) < 1.0e-9 && HasWarning(FromAlembic, TEXT("animates 1 transforms")));
    }

    TEST_SECTION(TEXT("Blender's schema fixture: face sets as material slots, a SubD refined or as its cage, a NURBS surface tessellated, an instance sharing its mesh, the camera, and what's left out"));
    {
        FAlembicImporter Importer;
        FImportScene     Scene;
        FString          Error;
        TEST_EXPECT(Import(Importer, GetFixturePath(TEXT("blender_schemas.abc")), EMeshImportFlags::Default, Scene, Error));

        // The plane's two face sets, a submesh and a material each, its quads split
        const int32 Plane = FindMeshNode(Scene, TEXT("Plane"), TEXT("Plane"));
        TEST_EXPECT(Plane >= 0 && Scene.Nodes[Plane].Materials.Size() == 2 && Scene.Meshes[Scene.Nodes[Plane].Mesh].SubMeshes.Size() == 2);
        TEST_EXPECT(Plane >= 0 && Scene.Meshes[Scene.Nodes[Plane].Mesh].Indices.Size() == 4 * 2 * 3);
        bool bNamed = Plane >= 0;
        for (int32 Material : Plane >= 0 ? Scene.Nodes[Plane].Materials : TArray<int32>())
        {
            bNamed = bNamed && Material >= 0 && (Scene.Materials[Material].Name == TEXT("Red") || Scene.Materials[Material].Name == TEXT("Blue"));
        }

        TEST_EXPECT(bNamed);

        // The SubD refined twice, 96 quads; the NURBS surface of one span each way, 8 by 8 quads; the cone's instance sharing its mesh
        const int32 Smooth  = FindMeshNode(Scene, TEXT("Smooth"), TEXT("Cube_001"));
        const int32 Surface = FindMeshNode(Scene, TEXT("Surface"), TEXT("SurfPatch_0"));
        const int32 First   = FindMeshNode(Scene, TEXT("Cone-0"), TEXT("Cone"));
        int32       Second  = -1;
        for (int32 Index = 0; Index < Scene.Nodes.Size(); ++Index)
        {
            Second = Index != First && Scene.Nodes[Index].Name == TEXT("Cone") && Scene.Nodes[Index].Mesh >= 0 ? Index : Second;
        }

        TEST_EXPECT(Smooth >= 0 && Scene.Meshes[Scene.Nodes[Smooth].Mesh].Indices.Size() == 96 * 2 * 3);
        TEST_EXPECT(Surface >= 0 && Scene.Meshes[Scene.Nodes[Surface].Mesh].Indices.Size() == 8 * 8 * 2 * 3);
        TEST_EXPECT(First >= 0 && Second >= 0 && Scene.Nodes[First].Mesh == Scene.Nodes[Second].Mesh);
        if (First >= 0 && Second >= 0)
        {
            const float FirstX  = ImportScenes::GetWorldTransform(Scene, First).M[3][0];
            const float SecondX = ImportScenes::GetWorldTransform(Scene, Second).M[3][0];
            TEST_EXPECT(Math::Min(FirstX, SecondX) == -8.0f && Math::Max(FirstX, SecondX) == -4.0f);
        }

        // A 35 mm lens over Blender's 36 by 24 mm sensor, as Blender writes it, clipping at 0.5 and 200
        TEST_EXPECT(Scene.Cameras.Size() == 1 && std::fabs(Scene.Cameras[0].VerticalFov - 2.0f * std::atan(12.0f / 35.0f)) < 1.0e-5f);
        TEST_EXPECT(Scene.Cameras.Size() == 1 && std::fabs(Scene.Cameras[0].AspectRatio - 1.5f) < 1.0e-5f && Scene.Cameras[0].NearPlane == 0.5f && Scene.Cameras[0].FarPlane == 200.0f);
        TEST_EXPECT(HasWarning(Scene, TEXT("1 curves and 1 point clouds")) && HasWarning(Scene, TEXT("orders and knots are read as Blender writes them")));

        // As its cage, the SubD is its six quads
        FModelImportOptions Options;
        Options.Flags             = EMeshImportFlags::Default;
        Options.bSubdivisionCages = true;
        FImportScene Cages;
        TEST_EXPECT(Import(Importer, GetFixturePath(TEXT("blender_schemas.abc")), Options, Cages, Error));
        const int32 Cage = FindMeshNode(Cages, TEXT("Smooth"), TEXT("Cube_001"));
        TEST_EXPECT(Cage >= 0 && Cages.Meshes[Cages.Nodes[Cage].Mesh].Indices.Size() == 6 * 2 * 3);
    }

    TEST_SECTION(TEXT("Deforming meshes: the shape-key grid as a cache of one topology and the Array cube as one that changes, their frames in the engine's space and the first placed"));
    {
        FAlembicImporter Importer;
        FImportScene     Scene;
        FString          Error;
        TEST_EXPECT(Import(Importer, GetFixturePath(TEXT("blender_return.abc")), EMeshImportFlags::Default, Scene, Error));
        const int32 Grid = FindMeshNode(Scene, TEXT("Grid"), TEXT("Grid"));
        TEST_EXPECT(Grid >= 0 && Scene.GeometryCaches.Size() == 1 && Scene.Nodes[Grid].GeometryCache == 0 && HasWarning(Scene, TEXT("1 meshes whose points change over time")));
        if (Grid >= 0 && Scene.GeometryCaches.Size() == 1)
        {
            const FImportGeometryCache& Cache = Scene.GeometryCaches[0];
            TEST_EXPECT(Cache.Desc.NumFrames == 9 && Cache.Desc.bConstantTopology && Cache.Desc.bNormals && Cache.Desc.bUVs && Cache.Desc.SlotNames.Size() == 1);

            // Its frames come through the archive every cache of the import shares, so none is read alongside another, its basis changed too
            TEST_EXPECT(!Cache.Source->IsIndependent());
            FImportScene Turned = Scene;
            ImportScenes::ChangeBasis(Turned, FMatrix4::Scale(2.0f));
            TEST_EXPECT(Turned.GeometryCaches.Size() == 1 && !Turned.GeometryCaches[0].Source->IsIndependent());

            // Frame 0 is the placed mesh: the same points; at its fifth frame the last point is raised 0.25 times the point count
            FGeometryCacheSourceFrame Frame;
            TEST_EXPECT(Cache.Source->ReadFrame(0, Frame, FrameWarnings, Error) && Frame.Time == 1.0 / 24.0);
            const FMeshData& Mesh = Scene.Meshes[Scene.Nodes[Grid].Mesh];
            bool bPlaced = !Mesh.Vertices.IsEmpty();
            for (const FSourceVertex& Vertex : Mesh.Vertices)
            {
                bool bFound = false;
                for (int32 Point = 0; !bFound && Point * 3 < Frame.Positions.Size(); ++Point)
                {
                    bFound = (Vertex.Position - FVector3(Frame.Positions[Point * 3], Frame.Positions[Point * 3 + 1], Frame.Positions[Point * 3 + 2])).GetLength() < 1.0e-6f;
                }

                bPlaced = bPlaced && bFound;
            }

            TEST_EXPECT(bPlaced && Frame.FaceCounts.Size() * 3 == Frame.FaceIndices.Size());
            TEST_EXPECT(Cache.Source->ReadFrame(4, Frame, FrameWarnings, Error) && Frame.Positions.Size() >= 12);
            float Top = -1.0f;
            for (int32 Point = 0; Point * 3 < Frame.Positions.Size(); ++Point)
            {
                Top = Math::Max(Top, Frame.Positions[Point * 3 + 1]);
            }

            TEST_EXPECT(std::fabs(Top - 0.25f * static_cast<float>(Frame.Positions.Size() / 3)) < 1.0e-5f && !Cache.Source->ReadFrame(9, Frame, FrameWarnings, Error));
        }

        FImportScene Changing;
        TEST_EXPECT(Import(Importer, GetFixturePath(TEXT("blender_changing.abc")), EMeshImportFlags::Default, Changing, Error) && Changing.GeometryCaches.Size() == 1);
        if (Changing.GeometryCaches.Size() == 1)
        {
            const FImportGeometryCache& Cache = Changing.GeometryCaches[0];
            TEST_EXPECT(Cache.Desc.NumFrames == 4 && !Cache.Desc.bConstantTopology);
            for (int32 Index = 0; Index < 4; ++Index)
            {
                FGeometryCacheSourceFrame Frame;
                TEST_EXPECT(Cache.Source->ReadFrame(Index, Frame, FrameWarnings, Error) && Frame.FaceCounts.Size() == 12 * (Index + 1) && Frame.Positions.Size() == 8 * 3 * (Index + 1));
            }
        }

        // Its face sets, which Blender writes once, cover only the first frame's faces: each later frame's slots read at its own time, the
        // faces it adds in none taking the first material, as Blender's importer reads them back
        FImportScene ChangingSets;
        FJsonValue   Expected;
        TEST_EXPECT(Json::LoadFromFile(GetFixturePath(TEXT("blender_changing_sets.json")), Expected) && Expected.Find(TEXT("scene")));
        const FJsonValue* ReadBack = Expected.Find(TEXT("scene")) ? Expected.Find(TEXT("scene"))->Find(TEXT("read_back_materials")) : nullptr;
        TEST_EXPECT(ReadBack && ReadBack->Num() == 4);
        TEST_EXPECT(Import(Importer, GetFixturePath(TEXT("blender_changing_sets.abc")), EMeshImportFlags::Default, ChangingSets, Error) && ChangingSets.GeometryCaches.Size() == 1);
        if (ChangingSets.GeometryCaches.Size() == 1 && ReadBack && ReadBack->Num() == 4)
        {
            const FImportGeometryCache& Cache = ChangingSets.GeometryCaches[0];
            TEST_EXPECT(Cache.Desc.SlotNames.Size() == 2 && Cache.Desc.SlotNames[0] == TEXT("Even") && Cache.Desc.SlotNames[1] == TEXT("Odd"));
            FrameWarnings.Clear();
            for (int32 Index = 0; Index < 4 && Cache.Desc.SlotNames.Size() == 2; ++Index)
            {
                // Each quad is two triangles, in the faces' order
                FGeometryCacheSourceFrame Frame;
                const FJsonValue&         Faces = (*ReadBack)[Index];
                TEST_EXPECT(Cache.Source->ReadFrame(Index, Frame, FrameWarnings, Error) && Frame.FaceSlots.Size() == Faces.Num() * 2);
                int32 NumOff = 0;
                for (int32 Triangle = 0; Triangle < Frame.FaceSlots.Size() && Triangle / 2 < Faces.Num(); ++Triangle)
                {
                    const int32 Slot = Frame.FaceSlots[Triangle];
                    NumOff += Slot >= 0 && Slot < 2 && Cache.Desc.SlotNames[Slot] == Faces[Triangle / 2].GetStringOr(TEXT("")) ? 0 : 1;
                }

                TEST_EXPECT(NumOff == 0);
            }

            TEST_EXPECT(FrameWarnings.ContainsWithPredicate([](const FString& Warning) { return Warning.StartsWith(TEXT("'/Stack/")) && Warning.Contains(TEXT("the faces its later frames add in no face set take its first material")); }));
        }

        // A painted grid whose points move plays as a cache, which holds no colours, so the import says they're left out of it
        FImportScene Painted;
        TEST_EXPECT(Import(Importer, GetFixturePath(TEXT("blender_painted.abc")), EMeshImportFlags::Default, Painted, Error) && Painted.GeometryCaches.Size() == 1);
        TEST_EXPECT(Painted.Meshes.Size() == 1 && Painted.Meshes[0].HasVertexColors());
        TEST_EXPECT(Painted.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("'/Painted/Grid''s vertex colours aren't in its geometry cache, which plays without them")); }));
    }

    TEST_SECTION(TEXT("Through the factory: the grid's cache written as an asset read back frame by frame, its mesh, the stub animation, no payload file left, the smooth sphere's corners welded, and a combined import keeping the first frame"));
    {
        const FString Content = Root + TEXT("/Game/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(ModelFactory);

        // The changing stack's frames warn of their faces in no face set, which the import says once
        const FAssetImportResult Sets = AssetImporter.ImportFile(GetFixturePath(TEXT("blender_changing_sets.abc")), TEXT("/Project/Sets"));
        int32 NumSaid = 0;
        for (const FString& Warning : Sets.Warnings)
        {
            NumSaid += Warning.Contains(TEXT("the faces its later frames add in no face set")) ? 1 : 0;
        }

        TEST_EXPECT(Sets.Error == EAssetImportError::None && NumSaid == 1);

        const FAssetImportResult Result = AssetImporter.ImportFile(GetFixturePath(TEXT("blender_return.abc")), TEXT("/Project/Return"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Return/GeometryCaches/Grid.dxrasset"))) && Result.WrittenAssets.Contains(FString(TEXT("/Project/Return/Meshes/Grid.dxrasset"))));
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Return/Animations/blender_return.dxrasset"))));

        FGeometryCacheReader Reader;
        FGeometryCacheFrame  Frame;
        FString              Error;
        TEST_EXPECT(Reader.OpenAsset(Content + TEXT("/Return/GeometryCaches/Grid.dxrasset"), Error) && Reader.GetNumFrames() == 9 && (Reader.GetFlags() & GeometryCacheAssets::ConstantTopologyFlag));
        TEST_EXPECT(Reader.ReadFrame(8, Frame, Error) && std::fabs(Frame.Time - 9.0 / 24.0) < 1.0e-12 && !Frame.Indices.IsEmpty() && Reader.GetSlotNames().Size() == 1);

        FAssetMetadata Metadata;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Return/GeometryCaches/Grid.dxrasset"), Metadata, Error) && Metadata.Details.Find(TEXT("Frames"))->GetInt64Or(-1) == 9);
        TEST_EXPECT(Metadata.Details.Find(TEXT("Materials"))->Num() == 1 && Metadata.Dependencies.Size() == 1);

        int32 Leftovers = 0;
        File::IterateDirectoryTree(Content, [&Leftovers](const FString& Path, bool bIsDirectory)
        {
            Leftovers += !bIsDirectory && Path.EndsWith(TEXT(".tmp")) ? 1 : 0;
            return true;
        });

        TEST_EXPECT(Leftovers == 0);

        // A cache that keeps its faces shares a vertex among corners whose normals and UVs never differ: the smooth sphere's 176 corners,
        // each with a normal of its own, make 70 vertices
        const FAssetImportResult Smooth = AssetImporter.ImportFile(GetFixturePath(TEXT("blender_smooth.abc")), TEXT("/Project/Smooth"));
        TEST_EXPECT(Smooth.Error == EAssetImportError::None && Reader.OpenAsset(Content + TEXT("/Smooth/GeometryCaches/Sphere.dxrasset"), Error) && Reader.GetNumFrames() == 3);
        TEST_EXPECT(Reader.GetNumVertices(0) == 70 && Reader.GetNumIndices(0) == (8 * 4 * 2 + 16) * 3);

        FAssetImportOptions Options;
        Options.Settings = FJsonValue::MakeObject();
        Options.Settings.AddMember(TEXT("Mode"), FJsonValue(TEXT("Combine")));
        const FAssetImportResult Combined = AssetImporter.ImportFile(GetFixturePath(TEXT("blender_return.abc")), TEXT("/Project/Combined"), Options);
        TEST_EXPECT(Combined.Error == EAssetImportError::None && !Combined.WrittenAssets.ContainsWithPredicate([](const FString& Path) { return Path.Contains(TEXT("GeometryCaches")); }));
        TEST_EXPECT(Combined.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("only its first frame")); }));
    }

    TEST_SECTION(TEXT("Patched copies: Maya's centimetres scaled to metres, a hidden camera left out unless kept, and a file that isn't Alembic refused"));
    {
        // Blender's scene recorded as Maya's, which writes centimetres: the cube's mesh, 2 units across, comes in 2 cm across
        TArray<uint8> Bytes;
        TEST_EXPECT(ReadBytes(GetFixturePath(TEXT("blender_scene.abc")), Bytes));
        const int32 Application = FindBytes(Bytes, "_ai_Application=Blender");
        TEST_EXPECT(Application >= 0 && PatchCopy(GetFixturePath(TEXT("blender_scene.abc")), Root + TEXT("/maya.abc"), Application + 16, { 'M', 'a', 'y', 'a', ' ', '2', '4' }));

        FAlembicImporter Importer;
        FImportScene     Scene;
        FString          Error;
        TEST_EXPECT(Import(Importer, Root + TEXT("/maya.abc"), EMeshImportFlags::Default, Scene, Error) && HasWarning(Scene, TEXT("centimetres")));
        const int32 Cube = FindMeshNode(Scene, TEXT("Cube"), TEXT("Cube"));
        float Extent = 0.0f;
        for (const FSourceVertex& Vertex : Cube >= 0 ? Scene.Meshes[Scene.Nodes[Cube].Mesh].Vertices : TArray<FSourceVertex>())
        {
            Extent = Math::Max(Extent, std::fabs(Vertex.Position.X));
        }

        TEST_EXPECT(Cube >= 0 && std::fabs(Extent - 0.01f) < 1.0e-7f);

        // The camera's visibility, its single stored sample's value after the 16-byte key, set to hidden. The writer stores equal samples once,
        // so every object whose visibility is the same block is hidden with it
        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(GetFixturePath(TEXT("blender_scene.json")), Expected));
        TArray<TPair<FString, int64>> Visibilities;
        TFunction<void(const FJsonValue&)> Collect = [&](const FJsonValue& Object)
        {
            const FJsonValue& Properties = *Object.Find(TEXT("properties"));
            for (int32 Property = 0; Property < Properties.Num(); ++Property)
            {
                if (Properties[Property].Find(TEXT("name"))->GetStringOr(TEXT("")) == TEXT("visible"))
                {
                    Visibilities.Add(TPair<FString, int64>(Object.Find(TEXT("full_name"))->GetStringOr(TEXT("")), (*Properties[Property].Find(TEXT("stored")))[0].Find(TEXT("offset"))->GetInt64Or(-1)));
                }
            }

            for (int32 Child = 0; Child < Object.Find(TEXT("children"))->Num(); ++Child)
            {
                Collect((*Object.Find(TEXT("children")))[Child]);
            }
        };

        Collect(*Expected.Find(TEXT("alembic"))->Find(TEXT("top")));
        int64 Offset = -1;
        for (const TPair<FString, int64>& Visibility : Visibilities)
        {
            Offset = Visibility.First == TEXT("/Camera") ? Visibility.Second : Offset;
        }

        int32 Sharing = 0;
        for (const TPair<FString, int64>& Visibility : Visibilities)
        {
            Sharing += Visibility.Second == Offset ? 1 : 0;
        }

        TEST_EXPECT(Offset > 0 && PatchCopy(GetFixturePath(TEXT("blender_scene.abc")), Root + TEXT("/hidden.abc"), static_cast<int32>(Offset) + 8 + 16, { 0 }));
        FImportScene Hidden;
        TEST_EXPECT(Import(Importer, Root + TEXT("/hidden.abc"), EMeshImportFlags::Default, Hidden, Error) && Hidden.Cameras.IsEmpty() && FindNode(Hidden, TEXT("Camera")) < 0);
        // The cube, the sphere under it and the camera share the block; the sphere goes with the cube, so two are left out for themselves
        TEST_EXPECT(Sharing == 3 && HasWarning(Hidden, TEXT("has 2 hidden objects")) && FindNode(Hidden, TEXT("Cube")) < 0 && FindNode(Hidden, TEXT("Sphere")) < 0);
        FImportScene Kept;
        TEST_EXPECT(Import(Importer, Root + TEXT("/hidden.abc"), EMeshImportFlags::Default | EMeshImportFlags::KeepInvisible, Kept, Error) && Kept.Cameras.Size() == 1);

        FImportScene Refused;
        TEST_EXPECT(!Import(Importer, GetFixturePath(TEXT("blender_scene.json")), EMeshImportFlags::Default, Refused, Error) && Error.Contains(TEXT("can't be imported")));
    }

    TEST_SECTION(TEXT("A geometry cache's frames: the samples within the import's time, of 2 stored samples up to 2^20 frames, and past those, up to the 4294967295 a file can claim, the mesh's first frame alone with a warning"));
    {
        const TArray<uint8> First  = ToBytes(TArray<float>({ 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f }));
        const TArray<uint8> Second = ToBytes(TArray<float>({ 0.0f, 0.0f, 0.0f, 0.0f, 2.0f, 0.0f, 1.0f, 0.0f, 0.0f }));
        const auto WriteFrames = [&](const CHAR_T* Name, uint32 NumSamples, uint32 TimeSampling)
        {
            // The first sample, then the second for every one after it
            FTestArchive Archive = MakeArchive(FString(), NumSamples);
            Archive.TimesPerCycle.Add(FAlembicTimeSampling::AcyclicTimePerCycle);
            Archive.Times.Add({ 0.0, 0.1, 0.5, 1.0 });
            Archive.MaxSamples.Add(4);
            FTestObject    Mesh   = MakeMesh(TEXT("Mesh"), {}, { 0, 1, 2 }, { 3 });
            FTestProperty& Points = Mesh.Properties[0].Children[0];
            Points.NumSamples   = NumSamples;
            Points.TimeSampling = TimeSampling;
            Points.SizeHint     = 2;
            Points.FirstChanged = 1;
            Points.LastChanged  = 1;
            Points.Blocks       = { MakeBlock(5, First), {}, MakeBlock(9, Second), {} };
            Archive.Top.Children.Add(Mesh);
            const FString Filename = Root + TEXT("/") + Name;
            return WriteBytes(Filename, WriteArchive(Archive)) ? Filename : FString();
        };

        const auto CountFrames = [&](const FString& Filename, double StartTime, double EndTime, FImportScene& OutScene)
        {
            FModelImportOptions Options;
            Options.AlembicStartTime = StartTime;
            Options.AlembicEndTime   = EndTime;
            FAlembicImporter Importer;
            FString          Error;
            if (!Import(Importer, Filename, Options, OutScene, Error) || OutScene.Meshes.Size() != 1)
            {
                LOG_ERROR("%s", *Error);
                return -1;
            }

            return OutScene.GeometryCaches.IsEmpty() ? 0 : static_cast<int32>(OutScene.GeometryCaches[0].Desc.NumFrames);
        };

        static constexpr double Always = std::numeric_limits<double>::max();
        const FString Few = WriteFrames(TEXT("few.abc"), 5, 1);
        FImportScene  Whole;
        TEST_EXPECT(CountFrames(Few, -Always, Always, Whole) == 5 && Whole.Warnings.Size() == 1);
        for (int32 First0 = 0; First0 < 5; ++First0)
        {
            for (int32 Last = First0 + 1; Last < 5; ++Last)
            {
                FImportScene Scene;
                TEST_EXPECT(CountFrames(Few, (First0 + 1) / 24.0, (Last + 1) / 24.0, Scene) == Last - First0 + 1);
            }
        }

        // Between samples, the frames are the ones inside
        FImportScene Inside;
        TEST_EXPECT(CountFrames(Few, 1.5 / 24.0, 4.5 / 24.0, Inside) == 3);
        const FString Stored = WriteFrames(TEXT("stored.abc"), 4, 2);
        FImportScene  StoredWhole;
        FImportScene  StoredInside;
        TEST_EXPECT(CountFrames(Stored, -Always, Always, StoredWhole) == 4 && CountFrames(Stored, 0.1, 0.5, StoredInside) == 2);

        FImportScene Most;
        TEST_EXPECT(CountFrames(WriteFrames(TEXT("most.abc"), 1u << 20, 1), -Always, Always, Most) == 1 << 20 && !HasWarning(Most, TEXT("more than the")));
        for (uint32 NumSamples : { (1u << 20) + 1, 4294967295u })
        {
            FImportScene Many;
            TEST_EXPECT(CountFrames(WriteFrames(TEXT("many.abc"), NumSamples, 1), -Always, Always, Many) == 0 && HasWarning(Many, *FString::Printf(TEXT("has %u samples of its points, more than the 1048576 frames"), NumSamples)));
            TEST_EXPECT(Many.Meshes.Size() == 1 && Many.Meshes[0].Vertices.Size() == 3 && Many.Nodes.Size() == 1 && Many.Nodes[0].GeometryCache < 0);
        }

        // A few of its samples are a cache all the same
        FImportScene Window;
        TEST_EXPECT(CountFrames(Root + TEXT("/many.abc"), 1000.0 / 24.0, 1009.0 / 24.0, Window) == 10);
    }

    TEST_SECTION(TEXT("What may change over a deforming mesh's frames without its faces changing: holes, UV and normal indices, the number of UVs, face sets, velocities, and faces that only come later"));
    {
        const FString Content = Root + TEXT("/Game/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(TextureFactory));
        TArray<FGeometryCacheFrame> Frames;
        FAssetImportResult          Result;

        // A SubD's second frame makes its first quad a hole, so level 2 has half the triangles
        FTestObject SubD = MakeMovingQuads(2);
        SubD.MetaData               = TEXT("schema=AbcGeom_SubD_v1;schemaBaseType=AbcGeom_GeomBase_v1");
        SubD.Properties[0].MetaData = TEXT("schema=AbcGeom_SubD_v1");
        SubD.Properties[0].Children.Add(MakeAnimated<int32>(TEXT(".holes"), EAlembicDataType::Int32, 1, { {}, { 0 } }));
        TEST_EXPECT(ImportFrames(AssetImporter, Root, TEXT("Holes"), SubD, 2, Frames, Result) && Frames.Size() == 2);
        TEST_EXPECT(Frames.Size() == 2 && Frames[0].Indices.Size() == 2 * 16 * 2 * 3 && Frames[1].Indices.Size() == 16 * 2 * 3);

        // A boundary rule of none leaves the faces along the boundary out, here all of them
        FTestObject   Boundary = SubD;
        FTestProperty Rule     = MakeSampled(TEXT(".interpolateBoundary"), EAlembicPropertyType::Scalar, EAlembicDataType::Int32, 1, 2, { MakeBlock(30, ToBytes(TArray<int32>({ 1 }))), MakeBlock(31, ToBytes(TArray<int32>({ 0 }))) });
        Rule.TimeSampling = 1;
        Boundary.Properties[0].Children.Last() = Rule;
        TEST_EXPECT(ImportFrames(AssetImporter, Root, TEXT("Boundary"), Boundary, 2, Frames, Result) && Frames.Size() == 2);
        TEST_EXPECT(Frames.Size() == 2 && Frames[0].Indices.Size() == 2 * 16 * 2 * 3 && Frames[1].Indices.IsEmpty());

        // Kept as its cage, it leaves the hole out too
        FTestObject Cage = SubD;
        Cage.Properties[0].Children.Last() = MakeSampled(TEXT(".holes"), EAlembicPropertyType::Array, EAlembicDataType::Int32, 1, 1, { MakeBlock(9, ToBytes(TArray<int32>({ 1, 7, -1 }))), {} });
        {
            FTestArchive Archive = MakeArchive(FString(), 2);
            Archive.Top.Children.Add(Cage);
            FModelImportOptions Options;
            Options.bSubdivisionCages = true;
            FAlembicImporter Importer;
            FImportScene     Scene;
            FString          Error;
            TEST_EXPECT(WriteBytes(Root + TEXT("/cage.abc"), WriteArchive(Archive)) && Import(Importer, Root + TEXT("/cage.abc"), Options, Scene, Error));
            TEST_EXPECT(Scene.Meshes.Size() == 1 && Scene.Meshes[0].Indices.Size() == 6 && Scene.GeometryCaches.Size() == 1 && Scene.GeometryCaches[0].Desc.bConstantTopology);
            for (const FSourceVertex& Vertex : Scene.Meshes.IsEmpty() ? TArray<FSourceVertex>() : Scene.Meshes[0].Vertices)
            {
                TEST_EXPECT(Vertex.Position.X <= 1.0f);
            }
        }

        // The second frame's UVs swap the squares, by their indices or by naming fewer of them, and its normals are per point rather than per corner
        const FString FaceVarying = TEXT("isGeomParam=true;geoScope=fvr");
        FTestObject   Indexed     = MakeMovingQuads(2);
        FTestProperty UVs         = MakeProperty(TEXT("uv"), EAlembicPropertyType::Compound, FaceVarying);
        UVs.Children = { MakeSampled(TEXT(".vals"), EAlembicPropertyType::Array, EAlembicDataType::Float32, 2, 1, { MakeBlock(7, ToBytes(TArray<float>({ 0.25f, 0.0f, 0.75f, 0.0f }))), {} }, FaceVarying),
                         MakeAnimated<uint32>(TEXT(".indices"), EAlembicDataType::UInt32, 1, { { 0, 0, 0, 0, 1, 1, 1, 1 }, { 1, 1, 1, 1, 0, 0, 0, 0 } }) };
        Indexed.Properties[0].Children.Add(UVs);
        TEST_EXPECT(ImportFrames(AssetImporter, Root, TEXT("UVIndices"), Indexed, 2, Frames, Result) && Frames.Size() == 2);
        for (int32 Frame = 0; Frame < Frames.Size(); ++Frame)
        {
            // The first square's outer edge is at X 0, the second's at X 2
            bool bPlaced = Frames[Frame].UVs.Size() == Frames[Frame].Positions.Size() / 3 * 2 && Frames[Frame].Positions.Size() == 8 * 3;
            for (int32 Vertex = 0; bPlaced && Vertex < 8; ++Vertex)
            {
                const float X = Frames[Frame].Positions[Vertex * 3];
                bPlaced = X == 1.0f || Frames[Frame].UVs[Vertex * 2] == ((X == 0.0f) == (Frame == 0) ? 0.25f : 0.75f);
            }

            TEST_EXPECT(bPlaced);
        }

        // UVs without indices, one per corner and then too few of them: the second frame's are zero, with a warning
        FTestObject Fewer = MakeMovingQuads(2);
        Fewer.Properties[0].Children.Add(MakeAnimated<float>(TEXT("uv"), EAlembicDataType::Float32, 2, { { 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 }, { 1, 1, 1, 1 } }, FaceVarying));
        TEST_EXPECT(ImportFrames(AssetImporter, Root, TEXT("FewerUVs"), Fewer, 2, Frames, Result) && Frames.Size() == 2 && Frames[0].UVs[0] == 1.0f && Frames[1].UVs[0] == 0.0f);
        TEST_EXPECT(Result.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("its UVs don't map onto its faces")); }));

        // As many UVs at every frame, though they move, keep one topology
        FTestObject Sliding = MakeMovingQuads(3);
        Sliding.Properties[0].Children.Add(MakeAnimated<float>(TEXT("uv"), EAlembicDataType::Float32, 2, { TArray<float>(16, 0.0f), TArray<float>(16, 0.5f), TArray<float>(16, 1.0f) }, FaceVarying));
        {
            FTestArchive Archive = MakeArchive(FString(), 3);
            Archive.Top.Children.Add(Sliding);
            FAlembicImporter Importer;
            FImportScene     Scene;
            FString          Error;
            TEST_EXPECT(WriteBytes(Root + TEXT("/sliding.abc"), WriteArchive(Archive)) && Import(Importer, Root + TEXT("/sliding.abc"), EMeshImportFlags::Default, Scene, Error));
            TEST_EXPECT(Scene.GeometryCaches.Size() == 1 && Scene.GeometryCaches[0].Desc.bConstantTopology && Scene.GeometryCaches[0].Desc.bUVs);
        }

        // Velocities for some of the second frame's points only are zero for all of them
        FTestObject Moving = MakeMovingQuads(2);
        Moving.Properties[0].Children.Add(MakeAnimated<float>(TEXT(".velocities"), EAlembicDataType::Float32, 3, { TArray<float>(18, 2.0f), TArray<float>(6, 2.0f) }));
        TEST_EXPECT(ImportFrames(AssetImporter, Root, TEXT("Velocities"), Moving, 2, Frames, Result) && Frames.Size() == 2);
        TEST_EXPECT(Frames.Size() == 2 && Frames[0].Velocities.Size() == Frames[0].Positions.Size() && Frames[0].Velocities[0] == 2.0f && Frames[1].Velocities.Size() == Frames[1].Positions.Size() && Frames[1].Velocities[0] == 0.0f);

        // Two face sets that swap their squares at the second frame
        FTestObject Swapping = MakeMovingQuads(2);
        for (int32 Set = 0; Set < 2; ++Set)
        {
            FTestObject   FaceSet = MakeObject(Set == 0 ? TEXT("Red") : TEXT("Blue"), TEXT("schema=AbcGeom_FaceSet_v1;schemaBaseType="));
            FTestProperty Faces   = MakeProperty(TEXT(".faceset"), EAlembicPropertyType::Compound, TEXT("schema=AbcGeom_FaceSet_v1"));
            Faces.Children.Add(MakeAnimated<int32>(TEXT(".faces"), EAlembicDataType::Int32, 1, { { Set }, { 1 - Set } }));
            FaceSet.Properties.Add(Faces);
            Swapping.Children.Add(FaceSet);
        }

        TEST_EXPECT(ImportFrames(AssetImporter, Root, TEXT("FaceSets"), Swapping, 2, Frames, Result) && Frames.Size() == 2);
        for (int32 Frame = 0; Frame < Frames.Size(); ++Frame)
        {
            TEST_EXPECT(Frames[Frame].SubMeshes.Size() == 2);
            for (const FGeometryCacheSubMesh& SubMesh : Frames[Frame].SubMeshes)
            {
                // The square of the submesh by its lowest X
                float Lowest = 2.0f;
                for (uint32 Index = 0; Index < SubMesh.NumIndices; ++Index)
                {
                    Lowest = Math::Min(Lowest, Frames[Frame].Positions[Frames[Frame].Indices[SubMesh.FirstIndex + Index] * 3]);
                }

                TEST_EXPECT(Lowest == static_cast<float>(Frame == 0 ? SubMesh.Slot : 1 - SubMesh.Slot));
            }
        }

        // Nothing at first, then two squares, nothing again, and one square: a cache of all four frames, the mesh its second
        const TArray<int32> None;
        FTestObject         Filling = MakeMovingQuads(4);
        Filling.Properties[0].Children[0] = MakeAnimated<float>(TEXT("P"), EAlembicDataType::Float32, 3, { {}, MakeTwoQuadPoints(1.0f), {}, MakeTwoQuadPoints(3.0f) });
        Filling.Properties[0].Children[1] = MakeAnimated<int32>(TEXT(".faceIndices"), EAlembicDataType::Int32, 1, { None, TwoQuadIndices, None, { 0, 3, 4, 1 } });
        Filling.Properties[0].Children[2] = MakeAnimated<int32>(TEXT(".faceCounts"), EAlembicDataType::Int32, 1, { None, { 4, 4 }, None, { 4 } });
        TEST_EXPECT(ImportFrames(AssetImporter, Root, TEXT("Filling"), Filling, 4, Frames, Result) && Frames.Size() == 4);
        TEST_EXPECT(Frames.Size() == 4 && Frames[0].Indices.IsEmpty() && Frames[1].Indices.Size() == 12 && Frames[2].Indices.IsEmpty() && Frames[3].Indices.Size() == 6);
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Filling/Meshes/Mesh.dxrasset"))));

        // UV indices for one of the squares only leave the UVs out, with a warning
        FTestObject Short = MakeMovingQuads(1);
        UVs.Children[1] = MakeSampled(TEXT(".indices"), EAlembicPropertyType::Array, EAlembicDataType::UInt32, 1, 1, { MakeBlock(8, ToBytes(TArray<uint32>({ 1, 1, 1, 1 }))), {} });
        Short.Properties[0].Children.Add(UVs);
        FTestArchive Archive = MakeArchive(FString(), 1);
        Archive.Top.Children.Add(Short);
        FAlembicImporter Importer;
        FImportScene     Scene;
        FString          Error;
        TEST_EXPECT(WriteBytes(Root + TEXT("/short.abc"), WriteArchive(Archive)) && Import(Importer, Root + TEXT("/short.abc"), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(HasWarning(Scene, TEXT("its UVs don't map onto its faces")) && Scene.Meshes.Size() == 1 && Scene.Meshes[0].Vertices[0].TexCoord == FVector2(0.0f, 0.0f));
    }

    TEST_SECTION(TEXT("Instances of instances, doubling at every level: 2^22 of the objects they place, the rest left out with a warning"));
    {
        FTestArchive Archive = MakeArchive(FString(), 1);
        for (int32 Level = 0; Level < 23; ++Level)
        {
            char Next[8] = {};
            std::snprintf(Next, sizeof(Next), "/L%d", Level + 1);
            Archive.Top.Children.Add(MakeObject(FString::Printf(TEXT("L%d"), Level), FString(), { MakeInstance(TEXT("a"), Next), MakeInstance(TEXT("b"), Next) }));
        }

        Archive.Top.Children.Add(MakeObject(TEXT("L23")));
        FAlembicImporter Importer;
        FImportScene     Scene;
        FString          Error;
        TEST_EXPECT(WriteBytes(Root + TEXT("/doubling.abc"), WriteArchive(Archive)) && Import(Importer, Root + TEXT("/doubling.abc"), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(Scene.Nodes.Size() == 1 << 22 && Scene.Warnings.Size() == 1 && HasWarning(Scene, TEXT("places more than 4194304 objects")));
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
