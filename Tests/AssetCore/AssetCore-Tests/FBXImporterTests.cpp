#include "FBXImporterTests.h"

#include <AssetCore/ImportScene.h>
#include <AssetCore/ModelImporters/FBXImporter.h>
#include <AssetCore/TextureAsset.h>
#include <AssetCore/TextureAssetFactory.h>
#include <Core/Json/Json.h>
#include <Core/Math/Math.h>
#include <Core/Misc/OutputDeviceManager.h>
#include <Core/Misc/Paths.h>
#include <Core/Filesystem/File.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatPNG/PNG.h>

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

static FVector3 ReadVector3(const FJsonValue& Value)
{
    return FVector3(static_cast<float>(Value[0].GetDoubleOr(0.0)), static_cast<float>(Value[1].GetDoubleOr(0.0)), static_cast<float>(Value[2].GetDoubleOr(0.0)));
}

// Whether a node's mesh, placed in the world, has a vertex at each point Expected lists as [x, y, z] arrays, in any order, and none elsewhere
static bool HasWorldVertices(const FImportScene& Scene, const FString& NodeName, const FJsonValue& Expected)
{
    for (int32 Node = 0; Node < Scene.Nodes.Size(); ++Node)
    {
        if (Scene.Nodes[Node].Name != NodeName || Scene.Nodes[Node].Mesh < 0)
        {
            continue;
        }

        const FMeshData Mesh = ImportScenes::BakeNodeMesh(Scene, Node);
        if (Mesh.Vertices.Size() < Expected.Num())
        {
            return false;
        }

        for (int32 Point = 0; Point < Expected.Num(); ++Point)
        {
            const FVector3 Want(static_cast<float>(Expected[Point][0].GetDoubleOr(0.0)), static_cast<float>(Expected[Point][1].GetDoubleOr(0.0)),
                                static_cast<float>(Expected[Point][2].GetDoubleOr(0.0)));
            bool bFound = false;
            for (const FSourceVertex& Vertex : Mesh.Vertices)
            {
                bFound = bFound || (Vertex.Position - Want).GetLength() < 1.0e-3f;
            }

            if (!bFound)
            {
                return false;
            }
        }

        for (const FSourceVertex& Vertex : Mesh.Vertices)
        {
            bool bListed = false;
            for (int32 Point = 0; Point < Expected.Num(); ++Point)
            {
                bListed = bListed || (Vertex.Position - ReadVector3(Expected[Point])).GetLength() < 1.0e-3f;
            }

            if (!bListed)
            {
                return false;
            }
        }

        return true;
    }

    return false;
}

// A node's light or camera, or one at its defaults for a node without, for what's expected of it to fail on
static const FImportLight& GetNodeLight(const FImportScene& Scene, int32 Node)
{
    static const FImportLight None;
    return Scene.Nodes.IsValidIndex(Node) && Scene.Lights.IsValidIndex(Scene.Nodes[Node].Light) ? Scene.Lights[Scene.Nodes[Node].Light] : None;
}

static const FImportCamera& GetNodeCamera(const FImportScene& Scene, int32 Node)
{
    static const FImportCamera None;
    return Scene.Nodes.IsValidIndex(Node) && Scene.Cameras.IsValidIndex(Scene.Nodes[Node].Camera) ? Scene.Cameras[Scene.Nodes[Node].Camera] : None;
}

static int32 FindFBXNode(const FImportScene& Scene, const CHAR_T* Name)
{
    for (int32 Node = 0; Node < Scene.Nodes.Size(); ++Node)
    {
        if (Scene.Nodes[Node].Name == Name)
        {
            return Node;
        }
    }

    return -1;
}

// Whether a node stands at Position in the world and aims its -Z axis down Forward with its +Y axis up Up
static bool IsAimed(const FImportScene& Scene, int32 Node, const FVector3& Position, const FVector3& Forward, const FVector3& Up)
{
    const FMatrix4 World = ImportScenes::GetWorldTransform(Scene, Node);
    return (World.GetTranslation() - Position).GetLength() < 1.0e-3f * Math::Max(1.0f, Position.GetLength()) &&
           (World.TransformNormal(FVector3(0.0f, 0.0f, -1.0f)).GetNormalized() - Forward.GetNormalized()).GetLength() < 1.0e-3f &&
           (World.TransformNormal(FVector3(0.0f, 1.0f, 0.0f)).GetNormalized() - Up.GetNormalized()).GetLength() < 1.0e-3f;
}

static bool IsNearValue(double Value, const FJsonValue* Expected)
{
    return Expected && Math::Abs(Value - Expected->GetDoubleOr(0.0)) <= 1.0e-4 * Math::Max(1.0, Math::Abs(Expected->GetDoubleOr(0.0)));
}

// The file name, without its extension, of the scene texture a material slot holds, or empty without one
static FString GetSlotImage(const FImportScene& Scene, const FImportMaterial& Material, EMaterialTexture::Type Slot)
{
    const int32 Texture = Material.Textures[Slot];
    return Texture >= 0 ? File::ExtractFilenameWithoutExtension(Scene.Textures[Texture].SourcePath) : FString();
}

// Whether a scalar is what Blender read: routed to Slot's texture of that image at a factor of 1, or, without a texture, Blender's value
static bool MatchesBlenderScalar(const FImportScene& Scene, const FImportMaterial& Material, EMaterialScalar::Type Scalar, EMaterialTexture::Type Slot, float Factor,
    const FJsonValue& Expected, const CHAR_T* ValueName, const CHAR_T* TextureName)
{
    const FJsonValue* Texture = Expected.Find(TextureName);
    if (Texture && Texture->IsString())
    {
        return Material.Routes[Scalar].IsRouted() && Material.Routes[Scalar].Texture == Slot && GetSlotImage(Scene, Material, Slot) == Texture->GetStringOr(TEXT("")) && Factor == 1.0f;
    }

    return !Material.Routes[Scalar].IsRouted() && Math::Abs(Factor - static_cast<float>(Expected.Find(ValueName)->GetDoubleOr(-1.0))) < 1.0e-4f;
}

static const FImportMaterial* FindMaterial(const FImportScene& Scene, const CHAR_T* Name)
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

static bool IsRoute(const FMaterialSourceRoute& Route, EMaterialTexture::Type Texture, ETextureChannel Channel, bool bInvert = false)
{
    return Route.IsRouted() && Route.Texture == Texture && Route.Channel == Channel && Route.bInvert == bInvert;
}

static bool IsNear(const FVector3& Value, float X, float Y, float Z)
{
    return Math::Abs(Value.X - X) < 1.0e-4f && Math::Abs(Value.Y - Y) < 1.0e-4f && Math::Abs(Value.Z - Z) < 1.0e-4f;
}

// An ASCII file of a triangle's geometry 10, the objects and the connections given
static bool WriteFBX(const FString& Filename, const FString& Objects, const FString& Links)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Filename);
    return Handle && File::WriteTextFile(Handle.Get(), FString(TEXT("; FBX 7.4.0 project file\nObjects:  {\n\tGeometry: 10, \"Geometry::Tri\", \"Mesh\" {\n")) +
        TEXT("\t\tVertices: *9 {\n\t\t\ta: 0,0,0,1,0,0,0,1,0\n\t\t}\n\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n\t}\n") + Objects + TEXT("}\nConnections:  {\n") + Links + TEXT("}\n"));
}

// Imports an ASCII file of the objects and connections given, and of whatever top-level nodes Rest adds
static bool ImportFBXText(const FString& Objects, const FString& Links, EMeshImportFlags Flags, FImportScene& OutScene, const FString& Rest = FString())
{
    const FString Path = File::MakeAbsolute(TEXT("FBXImporterTests.Text.fbx"));
    {
        TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Path);
        if (!Handle || !File::WriteTextFile(Handle.Get(), FString(TEXT("; FBX 7.4.0 project file\n")) + Rest + TEXT("Objects:  {\n") + Objects + TEXT("}\nConnections:  {\n") + Links + TEXT("}\n")))
        {
            return false;
        }
    }

    FFBXImporter Importer;
    FString      Error;
    const bool   bImported = Importer.ImportFromFile(FStringView(Path), Flags, OutScene, Error);
    if (!bImported)
    {
        LOG_ERROR("%s", *Error);
    }

    FPlatformFile::DeleteFile(*Path);
    return bImported;
}

// An ASCII array node of the values a list has, as many as it has
static FString MakeFBXArray(const CHAR_T* Name, const CHAR_T* Values)
{
    int32 NumValues = 1;
    for (const CHAR_T* Character = Values; *Character; ++Character)
    {
        NumValues += *Character == TEXT(',') ? 1 : 0;
    }

    return FString::Printf(TEXT("\t\t%s: *%d {\n\t\t\ta: %s\n\t\t}\n"), Name, NumValues, Values);
}

// An ASCII mesh: its points and polygon vertices as the file lists them, each polygon's last one negated less one, and its layers
static FString MakeFBXMesh(int32 Id, const CHAR_T* Points, const CHAR_T* Polygons, const FString& Layers = FString())
{
    return FString::Printf(TEXT("\tGeometry: %d, \"Geometry::Mesh\", \"Mesh\" {\n"), Id) + MakeFBXArray(TEXT("Vertices"), Points) + MakeFBXArray(TEXT("PolygonVertexIndex"), Polygons) + Layers + TEXT("\t}\n");
}

static FString MakeFBXLayer(const CHAR_T* Type, int32 Index, const CHAR_T* Name, const CHAR_T* Mapping, const CHAR_T* Array, const CHAR_T* Values)
{
    return FString::Printf(TEXT("\t\t%s: %d {\n\t\t\tName: \"%s\"\n\t\t\tMappingInformationType: \"%s\"\n\t\t\tReferenceInformationType: \"Direct\"\n"), Type, Index, Name, Mapping) +
           MakeFBXArray(Array, Values) + TEXT("\t\t}\n");
}

static FString MakeFBXObject(const CHAR_T* Class, int32 Id, const CHAR_T* Name, const CHAR_T* SubClass, const FString& Properties = FString(), const FString& Nodes = FString())
{
    return FString::Printf(TEXT("\t%s: %d, \"%s::%s\", \"%s\" {\n\t\tProperties70:  {\n"), Class, Id, Class, Name, SubClass) + Properties + TEXT("\t\t}\n") + Nodes + TEXT("\t}\n");
}

static FString MakeFBXProperty(const CHAR_T* Name, const CHAR_T* Type, const CHAR_T* Value)
{
    return FString::Printf(TEXT("\t\t\tP: \"%s\", \"%s\", \"\", \"\",%s\n"), Name, Type, Value);
}

static const FMeshData* FindFBXMesh(const FImportScene& Scene, const CHAR_T* Node)
{
    const int32 Index = FindFBXNode(Scene, Node);
    return Index >= 0 && Scene.Nodes[Index].Mesh >= 0 ? &Scene.Meshes[Scene.Nodes[Index].Mesh] : nullptr;
}

// Whether a mesh has a vertex at a position whose coordinate, turned back up as the source has it, is (U, V)
static bool HasPlacedUV(const FMeshData& Mesh, const FVector3& Position, float U, float V, float Tolerance)
{
    return Mesh.Vertices.ContainsWithPredicate([&](const FSourceVertex& Vertex)
    {
        return (Vertex.Position - Position).GetLength() < 1.0e-5f && Math::Abs(Vertex.TexCoord.X - U) < Tolerance && Math::Abs(1.0f - Vertex.TexCoord.Y - V) < Tolerance;
    });
}

// The summed area of a mesh's triangles, each negative where it turns away from Normal, or a very large one where any does
static float GetFacingArea(const FMeshData& Mesh, const FVector3& Normal)
{
    float Area = 0.0f;
    for (int32 Index = 0; Index + 2 < Mesh.Indices.Size(); Index += 3)
    {
        const FVector3& A      = Mesh.Vertices[Mesh.Indices[Index]].Position;
        const FVector3& B      = Mesh.Vertices[Mesh.Indices[Index + 1]].Position;
        const FVector3& C      = Mesh.Vertices[Mesh.Indices[Index + 2]].Position;
        const float     Facing = (B - A).CrossProduct(C - A).DotProduct(Normal) * 0.5f;
        Area += Facing >= 0.0f ? Facing : 1.0e6f;
    }

    return Area;
}

// The FBX importer on the engine's own reader: Blender's export of two textured planes, of two cubes sharing a mesh, Blender's rig of a
// skinned cylinder, and the rig's animation alone
bool FBXImporter_Test()
{
    TEST_BEGIN();

    const FString Folder = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/FBX/");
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

    TEST_SECTION(TEXT("Every file of one scene Blender exported up Y, Z, X and -Z, in centimetres or with metres in its FBX scale, places its vertices where Blender has them, Y-up in metres (3.23a)"));
    {
        FJsonValue Axes;
        TEST_EXPECT(Json::LoadFromFile(Folder + TEXT("fbx_axes.json"), Axes) && Axes.Find(TEXT("Files")) && Axes.Find(TEXT("Nodes")));
        const FJsonValue& Files = *Axes.Find(TEXT("Files"));
        const FJsonValue& Nodes = *Axes.Find(TEXT("Nodes"));
        TEST_EXPECT(Files.Num() == 6 && Nodes.NumMembers() == 2);
        for (int32 Index = 0; Index < Files.Num(); ++Index)
        {
            const FString Name = Files[Index].GetStringOr(TEXT(""));
            FImportScene  Scene;
            FString       Error;
            TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + Name), EMeshImportFlags::ApplyScaleFactor, Scene, Error));
            for (int32 Node = 0; Node < Nodes.NumMembers(); ++Node)
            {
                const bool bPlaced = HasWorldVertices(Scene, Nodes.GetMemberName(Node), Nodes.GetMemberValue(Node));
                TEST_EXPECT(bPlaced);
                if (!bPlaced)
                {
                    LOG_ERROR("[FBXImporterTests]: '%s' doesn't place '%s' where Blender has it", *Name, *Nodes.GetMemberName(Node));
                }
            }
        }

        // Without the scale factor a file stays in its own units, here centimetres, but still turned upright
        FImportScene Centimetres;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("axes_zup.fbx")), EMeshImportFlags::None, Centimetres, Error));
        TEST_EXPECT(Centimetres.Nodes.Size() == 2 && Centimetres.Nodes[0].Name == TEXT("Marker") && Math::Abs(Centimetres.Nodes[0].LocalTransform.M[3][1] - 300.0f) < 0.01f);

        // Axes naming X twice warn, naming the file, and are taken as Y-up: the model's translation stays as it is
        const FString Root = File::MakeAbsolute(TEXT("FBXImporterTests.Scratch"));
        const FString Path = Root + TEXT("/twice.fbx");
        File::CreateDirectoryTree(Root);
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Path);
            TEST_EXPECT(Handle && File::WriteTextFile(Handle.Get(), FString(TEXT("; FBX 7.4.0 project file\nGlobalSettings:  {\n\tVersion: 1000\n\tProperties70:  {\n")
                TEXT("\t\tP: \"UpAxis\", \"int\", \"Integer\", \"\",0\n\t\tP: \"UpAxisSign\", \"int\", \"Integer\", \"\",1\n")
                TEXT("\t\tP: \"FrontAxis\", \"int\", \"Integer\", \"\",2\n\t\tP: \"FrontAxisSign\", \"int\", \"Integer\", \"\",1\n")
                TEXT("\t\tP: \"CoordAxis\", \"int\", \"Integer\", \"\",0\n\t\tP: \"CoordAxisSign\", \"int\", \"Integer\", \"\",1\n\t}\n}\n")
                TEXT("Objects:  {\n\tGeometry: 10, \"Geometry::Tri\", \"Mesh\" {\n\t\tVertices: *9 {\n\t\t\ta: 0,0,0,1,0,0,0,1,0\n\t\t}\n")
                TEXT("\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n\t}\n")
                TEXT("\tModel: 20, \"Model::Tri\", \"Mesh\" {\n\t\tProperties70:  {\n\t\t\tP: \"Lcl Translation\", \"Lcl Translation\", \"\", \"A\",1,2,3\n\t\t}\n\t}\n}\n")
                TEXT("Connections:  {\n\tC: \"OO\",20,0\n\tC: \"OO\",10,20\n}\n"))));
        }

        FImportScene Twice;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Path), EMeshImportFlags::None, Twice, Error) && Twice.Nodes.Size() == 1);
        TEST_EXPECT(HasFBXWarning(Twice, TEXT("twice.fbx")) && HasFBXWarning(Twice, TEXT("aren't three different ones")));
        TEST_EXPECT(!Twice.Nodes.IsEmpty() && Twice.Nodes[0].LocalTransform.M[3][0] == 1.0f && Twice.Nodes[0].LocalTransform.M[3][1] == 2.0f && Twice.Nodes[0].LocalTransform.M[3][2] == 3.0f);

        // In centimetres, the mesh in its own space and the node's translation are both in metres once applied, as a USD's are, so a mesh
        // imported on its own is in metres too
        const FString Units = Root + TEXT("/centimetres.fbx");
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Units);
            TEST_EXPECT(Handle && File::WriteTextFile(Handle.Get(), FString(TEXT("; FBX 7.4.0 project file\nGlobalSettings:  {\n\tVersion: 1000\n\tProperties70:  {\n")
                TEXT("\t\tP: \"UnitScaleFactor\", \"double\", \"Number\", \"\",1\n\t}\n}\n")
                TEXT("Objects:  {\n\tGeometry: 10, \"Geometry::Tri\", \"Mesh\" {\n\t\tVertices: *9 {\n\t\t\ta: 0,0,0,100,0,0,0,100,0\n\t\t}\n")
                TEXT("\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n\t}\n")
                TEXT("\tModel: 20, \"Model::Tri\", \"Mesh\" {\n\t\tProperties70:  {\n\t\t\tP: \"Lcl Translation\", \"Lcl Translation\", \"\", \"A\",200,0,0\n\t\t}\n\t}\n}\n")
                TEXT("Connections:  {\n\tC: \"OO\",20,0\n\tC: \"OO\",10,20\n}\n"))));
        }

        for (const bool bMetres : { true, false })
        {
            FImportScene Triangle;
            const float  Unit = bMetres ? 0.01f : 1.0f;
            TEST_EXPECT(Importer.ImportFromFile(FStringView(Units), bMetres ? EMeshImportFlags::ApplyScaleFactor : EMeshImportFlags::None, Triangle, Error));
            TEST_EXPECT(Triangle.Meshes.Size() == 1 && Triangle.Nodes.Size() == 1 && Math::Abs(Triangle.Nodes[0].LocalTransform.M[3][0] - 200.0f * Unit) < 1.0e-4f);
            float Farthest = 0.0f;
            for (const FSourceVertex& Vertex : Triangle.Meshes.IsEmpty() ? TArray<FSourceVertex>() : Triangle.Meshes[0].Vertices)
            {
                Farthest = Math::Max(Farthest, Vertex.Position.GetLength());
            }

            TEST_EXPECT(Math::Abs(Farthest - 100.0f * Unit) < 1.0e-4f);
        }

        File::DeleteDirectoryTree(Root);
    }

    TEST_SECTION(TEXT("Blender's Principled materials import as Blender's own importer reads them back: base colour, roughness and metalness or their textures, alpha, emission and the normal map (3.23b)"));
    {
        FJsonValue Expected;
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Json::LoadFromFile(Folder + TEXT("fbx_pbr.json"), Expected) && Expected.NumMembers() == 3);
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("blender_pbr.fbx")), EMeshImportFlags::Default, Scene, Error));
        for (int32 Member = 0; Member < Expected.NumMembers(); ++Member)
        {
            const FString&    Name  = Expected.GetMemberName(Member);
            const FJsonValue& Blend = Expected.GetMemberValue(Member);
            const FImportMaterial* Material = nullptr;
            for (const FImportMaterial& Candidate : Scene.Materials)
            {
                Material = Candidate.Name == Name ? &Candidate : Material;
            }

            TEST_EXPECT(Material != nullptr);
            if (!Material)
            {
                continue;
            }

            const FJsonValue& Base     = *Blend.Find(TEXT("BaseColor"));
            const FJsonValue& Emission = *Blend.Find(TEXT("EmissionColor"));
            const float       Strength = static_cast<float>(Blend.Find(TEXT("EmissionStrength"))->GetDoubleOr(0.0));
            bool bMatches = true;
            for (int32 Channel = 0; Channel < 3; ++Channel)
            {
                bMatches = bMatches && Math::Abs(Material->Diffuse[Channel] - static_cast<float>(Base[Channel].GetDoubleOr(-1.0))) < 1.0e-4f;
                bMatches = bMatches && Math::Abs(Material->EmissiveColor[Channel] * Material->EmissiveIntensity - static_cast<float>(Emission[Channel].GetDoubleOr(-1.0)) * Strength) < 1.0e-4f;
            }

            bMatches = bMatches && GetSlotImage(Scene, *Material, EMaterialTexture::Diffuse) == Blend.Find(TEXT("BaseColorTexture"))->GetStringOr(TEXT(""));
            bMatches = bMatches && GetSlotImage(Scene, *Material, EMaterialTexture::Normal) == Blend.Find(TEXT("NormalTexture"))->GetStringOr(TEXT(""));
            bMatches = bMatches && MatchesBlenderScalar(Scene, *Material, EMaterialScalar::Roughness, EMaterialTexture::Roughness, Material->Roughness, Blend, TEXT("Roughness"), TEXT("RoughnessTexture"));
            bMatches = bMatches && MatchesBlenderScalar(Scene, *Material, EMaterialScalar::Metallic, EMaterialTexture::Metallic, Material->Metallic, Blend, TEXT("Metallic"), TEXT("MetallicTexture"));

            // Alpha: a factor, opaque without a texture, or blending by the base colour's own alpha where Blender reads the same image into it
            const FString AlphaImage = Blend.Find(TEXT("AlphaTexture"))->GetStringOr(TEXT(""));
            bMatches = bMatches && Math::Abs(Material->Opacity - static_cast<float>(Blend.Find(TEXT("Alpha"))->GetDoubleOr(-1.0))) < 1.0e-4f;
            bMatches = bMatches && (AlphaImage.IsEmpty() ? !Material->bAlphaBlend :
                (Material->Routes[EMaterialScalar::Opacity].Texture == EMaterialTexture::Diffuse && Material->Routes[EMaterialScalar::Opacity].Channel == ETextureChannel::A &&
                 AlphaImage == GetSlotImage(Scene, *Material, EMaterialTexture::Diffuse) && Material->bAlphaBlend));
            TEST_EXPECT(bMatches);
            if (!bMatches)
            {
                LOG_ERROR("[FBXImporterTests]: '%s' doesn't import as Blender reads it", *Name);
            }
        }
    }

    TEST_SECTION(TEXT("3ds Max's Physical Material, as the Intel packages export it, and classic Phong and Lambert factors; a specular map packs occlusion, roughness and metalness only when asked (3.23b)"));
    {
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("max_classic_materials.fbx")), EMeshImportFlags::Default, Scene, Error) && Scene.Materials.Size() == 7);

        // A base colour map leaves the weight alone; glossiness is roughness inverted; the bump node's normal map below it is the normal map
        const FImportMaterial* Rock = FindMaterial(Scene, TEXT("Rock"));
        TEST_EXPECT(Rock && IsNear(Rock->Diffuse, 0.8f, 0.8f, 0.8f) && GetSlotImage(Scene, *Rock, EMaterialTexture::Diffuse) == TEXT("rock_basecolor"));
        TEST_EXPECT(Rock && IsRoute(Rock->Routes[EMaterialScalar::Roughness], EMaterialTexture::Roughness, ETextureChannel::R, true) && Rock->Roughness == 1.0f && GetSlotImage(Scene, *Rock, EMaterialTexture::Roughness) == TEXT("rock_gloss"));
        TEST_EXPECT(Rock && IsRoute(Rock->Routes[EMaterialScalar::Metallic], EMaterialTexture::Metallic, ETextureChannel::R) && Rock->Metallic == 1.0f && GetSlotImage(Scene, *Rock, EMaterialTexture::Metallic) == TEXT("rock_metalness"));
        TEST_EXPECT(Rock && GetSlotImage(Scene, *Rock, EMaterialTexture::Normal) == TEXT("rock_normal") && IsNear(Rock->EmissiveColor, 1.0f, 0.5f, 0.25f) && Rock->EmissiveIntensity == 2.0f);
        TEST_EXPECT(Rock && !Rock->bAlphaBlend && !IsEnumFlagSet(Rock->MaterialFlags, EMaterialFlags::EnableAlpha) && Rock->Transmission == 0.0f);

        // A cutout alpha-tests the surface through its mask; a map switched off by its _on flag is left out
        const FImportMaterial* Leaf = FindMaterial(Scene, TEXT("Leaf"));
        TEST_EXPECT(Leaf && IsEnumFlagSet(Leaf->MaterialFlags, EMaterialFlags::EnableAlpha) && !Leaf->bAlphaBlend && IsRoute(Leaf->Routes[EMaterialScalar::Opacity], EMaterialTexture::AlphaMask, ETextureChannel::R));
        TEST_EXPECT(Leaf && GetSlotImage(Scene, *Leaf, EMaterialTexture::AlphaMask) == TEXT("leaf_mask") && !Leaf->Routes[EMaterialScalar::Metallic].IsRouted() && Leaf->Metallic == 0.0f && IsNear(Leaf->Diffuse, 1.0f, 1.0f, 1.0f));

        // Cutout and transparency of one mask blend at 1 - transparency; transparency alone is glass
        const FImportMaterial* Decal = FindMaterial(Scene, TEXT("Decal"));
        TEST_EXPECT(Decal && Decal->bAlphaBlend && !IsEnumFlagSet(Decal->MaterialFlags, EMaterialFlags::EnableAlpha) && Math::Abs(Decal->Opacity - 0.35f) < 1.0e-4f && Decal->Transmission == 0.0f);
        TEST_EXPECT(Decal && IsRoute(Decal->Routes[EMaterialScalar::Opacity], EMaterialTexture::AlphaMask, ETextureChannel::R) && GetSlotImage(Scene, *Decal, EMaterialTexture::AlphaMask) == TEXT("decal_mask"));
        const FImportMaterial* Glass = FindMaterial(Scene, TEXT("Glass"));
        TEST_EXPECT(Glass && Math::Abs(Glass->Transmission - 0.9f) < 1.0e-4f && Math::Abs(Glass->IndexOfRefraction - 1.4f) < 1.0e-4f && IsNear(Glass->Diffuse, 0.0f, 0.0f, 0.0f));

        // Phong: DiffuseFactor scales the colour and an exponent of 25 is a roughness of 1 - 5 / 10; Lambert has no exponent
        const FImportMaterial* Painted = FindMaterial(Scene, TEXT("Painted"));
        TEST_EXPECT(Painted && IsNear(Painted->Diffuse, 0.25f, 0.2f, 0.1f) && Math::Abs(Painted->Roughness - 0.5f) < 1.0e-4f && Painted->Metallic == 0.0f);
        const FImportMaterial* Chalk = FindMaterial(Scene, TEXT("Chalk"));
        TEST_EXPECT(Chalk && IsNear(Chalk->Diffuse, 0.72f, 0.72f, 0.72f) && Chalk->Roughness == 1.0f);

        // The packed specular map routes occlusion, roughness and metalness when asked, as by default, and nothing otherwise
        const FImportMaterial* Packed = FindMaterial(Scene, TEXT("Packed"));
        TEST_EXPECT(Packed && IsRoute(Packed->Routes[EMaterialScalar::Occlusion], EMaterialTexture::Specular, ETextureChannel::R) && IsRoute(Packed->Routes[EMaterialScalar::Roughness], EMaterialTexture::Specular, ETextureChannel::G));
        TEST_EXPECT(Packed && IsRoute(Packed->Routes[EMaterialScalar::Metallic], EMaterialTexture::Specular, ETextureChannel::B) && Packed->Metallic == 1.0f && Packed->Roughness == 1.0f);

        FImportScene Unpacked;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("max_classic_materials.fbx")), EMeshImportFlags::Default & ~EMeshImportFlags::SpecularMapIsORM, Unpacked, Error));
        const FImportMaterial* Plain = FindMaterial(Unpacked, TEXT("Packed"));
        TEST_EXPECT(Plain && !Plain->Routes[EMaterialScalar::Roughness].IsRouted() && !Plain->Routes[EMaterialScalar::Metallic].IsRouted() && Plain->Metallic == 0.0f && Math::Abs(Plain->Roughness - 0.2f) < 1.0e-4f);
    }

    TEST_SECTION(TEXT("Blender's embedded export imports its images from the file when they aren't beside it, and from beside it when they are (3.23d)"));
    {
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("blender_pbr.fbx")), EMeshImportFlags::Default, Scene, Error) && Scene.Textures.Size() >= 5);
        FTextureAssetFactory Factory;
        for (const FImportTexture& Texture : Scene.Textures)
        {
            const TArray64<uint8>& Bytes = Texture.EmbeddedData;
            TEST_EXPECT(Texture.SourcePath.StartsWith(Folder + TEXT("blender_pbr.fbm/")) && Bytes.Size() > 8 && Bytes[0] == 0x89 && Bytes[1] == 'P' && Bytes[2] == 'N' && Bytes[3] == 'G');

            TArray<FTextureBuildJob> Jobs;
            FTextureAssetData        Built;
            Jobs.Emplace().SourcePath = Texture.SourcePath;
            Jobs[0].SourceBytes = Texture.EmbeddedData;
            TEST_EXPECT(Factory.BuildTextures(Jobs) && TextureAssets::Read(Jobs[0].Data, Built, Error) && Built.Mips[0].Width == 8 && Built.Mips[0].Height == 8);
        }

        // Copied beside an image where it names one, in the .fbm folder Blender names them in, that file is used instead of the embedded one
        const FString Root = File::MakeAbsolute(TEXT("FBXImporterTests.Scratch"));
        File::DeleteDirectoryTree(Root);
        File::CreateDirectoryTree(Root + TEXT("/blender_pbr.fbm"));
        TEST_EXPECT(FPlatformFile::CopyFile(*(Folder + TEXT("blender_pbr.fbx")), *(Root + TEXT("/blender_pbr.fbx")), true));
        TArray<uint8> Pixels;
        Pixels.Resize(4 * 4 * 4);
        Memory::Memset(Pixels.Data(), 0x7F, Pixels.Size());
        TEST_EXPECT(PNG::WriteFile(Root + TEXT("/blender_pbr.fbm/TexturedBase.png"), FImageView(Pixels.Data(), 4, 4), Error));

        FImportScene Beside;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/blender_pbr.fbx")), EMeshImportFlags::Default, Beside, Error));
        const int32 Found = Beside.Textures.FindWithPredicate([](const FImportTexture& Texture) { return Texture.SourcePath.EndsWith(TEXT("/blender_pbr.fbm/TexturedBase.png")); });
        TEST_EXPECT(Found >= 0 && Beside.Textures[Found].EmbeddedData.IsEmpty());
        TEST_EXPECT(!Beside.Textures.ContainsWithPredicate([](const FImportTexture& Texture) { return !Texture.SourcePath.EndsWith(TEXT("/blender_pbr.fbm/TexturedBase.png")) && Texture.EmbeddedData.IsEmpty(); }));
        File::DeleteDirectoryTree(Root);
    }

    TEST_SECTION(TEXT("A texture named by a path that isn't there is found by its name, any case, in the file's folder or a folder under it, with a warning naming both; found nowhere, its path stays (3.23e)"));
    {
        const FString Root = File::MakeAbsolute(TEXT("FBXImporterTests.Scratch"));
        File::DeleteDirectoryTree(Root);
        TEST_EXPECT(File::CreateDirectoryTree(Root + TEXT("/maps/deep")) && File::CreateDirectoryTree(Root + TEXT("/other/farther/away")) && File::CreateDirectoryTree(Root + TEXT("/elsewhere")));
        TArray<uint8> Pixels;
        Pixels.Resize(4 * 4 * 4);
        Memory::Memset(Pixels.Data(), 0x40, Pixels.Size());
        FString Error;
        TEST_EXPECT(PNG::WriteFile(Root + TEXT("/maps/deep/STONE.png"), FImageView(Pixels.Data(), 4, 4), Error));
        TEST_EXPECT(PNG::WriteFile(Root + TEXT("/elsewhere/placed.png"), FImageView(Pixels.Data(), 4, 4), Error));
        TEST_EXPECT(PNG::WriteFile(Root + TEXT("/other/farther/away/Stone.png"), FImageView(Pixels.Data(), 4, 4), Error));
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Root + TEXT("/moved.fbx"));
            TEST_EXPECT(Handle && File::WriteTextFile(Handle.Get(), FString(TEXT("; FBX 7.4.0 project file\nObjects:  {\n\tGeometry: 10, \"Geometry::Tri\", \"Mesh\" {\n")
                TEXT("\t\tVertices: *9 {\n\t\t\ta: 0,0,0,1,0,0,0,1,0\n\t\t}\n\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n\t}\n")
                TEXT("\tModel: 20, \"Model::Tri\", \"Mesh\" {\n\t}\n\tMaterial: 30, \"Material::Stone\", \"\" {\n\t}\n\tMaterial: 31, \"Material::Lost\", \"\" {\n\t}\n")
                TEXT("\tTexture: 40, \"Texture::Stone\", \"\" {\n\t\tFileName: \"C:\\Artist\\Machine\\Stone.PNG\"\n\t\tRelativeFilename: \"..\\..\\Artist\\Stone.PNG\"\n\t}\n")
                TEXT("\tTexture: 41, \"Texture::Lost\", \"\" {\n\t\tRelativeFilename: \"textures/lost.png\"\n\t}\n")
                TEXT("\tMaterial: 32, \"Material::Placed\", \"\" {\n\t}\n\tTexture: 42, \"Texture::Placed\", \"\" {\n\t\tFileName: \"") + Root + TEXT("/elsewhere/placed.png\"\n\t\tRelativeFilename: \"gone/placed.png\"\n\t}\n}\n")
                TEXT("Connections:  {\n\tC: \"OO\",20,0\n\tC: \"OO\",10,20\n\tC: \"OO\",30,20\n\tC: \"OO\",31,20\n\tC: \"OO\",32,20\n\tC: \"OP\",40,30, \"DiffuseColor\"\n\tC: \"OP\",41,31, \"DiffuseColor\"\n\tC: \"OP\",42,32, \"DiffuseColor\"\n}\n"))));
        }

        FImportScene Scene;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/moved.fbx")), EMeshImportFlags::Default, Scene, Error) && Scene.Textures.Size() == 3);
        const FImportMaterial* Stone = FindMaterial(Scene, TEXT("Stone"));
        const FImportMaterial* Lost  = FindMaterial(Scene, TEXT("Lost"));
        TEST_EXPECT(Stone && Stone->Textures[EMaterialTexture::Diffuse] >= 0 && Scene.Textures[Stone->Textures[EMaterialTexture::Diffuse]].SourcePath.EndsWith(TEXT("/maps/deep/STONE.png")));
        TEST_EXPECT(HasFBXWarning(Scene, TEXT("Stone.PNG")) && HasFBXWarning(Scene, TEXT("/maps/deep/STONE.png")) && HasFBXWarning(Scene, TEXT("moved.fbx")));

        // A relative name that's wrong where the absolute one is right takes the absolute one, without a warning
        const FImportMaterial* Placed = FindMaterial(Scene, TEXT("Placed"));
        TEST_EXPECT(Placed && Placed->Textures[EMaterialTexture::Diffuse] >= 0 && Scene.Textures[Placed->Textures[EMaterialTexture::Diffuse]].SourcePath == Root + TEXT("/elsewhere/placed.png"));
        TEST_EXPECT(!HasFBXWarning(Scene, TEXT("placed.png")));
        TEST_EXPECT(Lost && Lost->Textures[EMaterialTexture::Diffuse] >= 0 && Scene.Textures[Lost->Textures[EMaterialTexture::Diffuse]].SourcePath == Root + TEXT("/textures/lost.png"));
        TEST_EXPECT(Lost && Scene.Textures[Lost->Textures[EMaterialTexture::Diffuse]].EmbeddedData.IsEmpty());
        File::DeleteDirectoryTree(Root);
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
            bApex = bApex || (Vertex.Position.Y > 1.99f && std::fabs(Vertex.Normal.Y - 1.0f) < 1.0e-4f);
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

    TEST_SECTION(TEXT("Blender's lights and cameras, up Y, up Z and in centimetres, are placed, aimed down -Z, coloured, shaped and framed as Blender reads them back"));
    {
        FJsonValue Expected;
        TEST_CHECK(Json::LoadFromFile(Folder + TEXT("fbx_lights.json"), Expected) && Expected.NumMembers() == 3);
        for (int32 File = 0; File < Expected.NumMembers(); ++File)
        {
            FImportScene Scene;
            FString      Error;
            const FJsonValue& Lights  = *Expected.GetMemberValue(File).Find(TEXT("Lights"));
            const FJsonValue& Cameras = *Expected.GetMemberValue(File).Find(TEXT("Cameras"));
            TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + Expected.GetMemberName(File)), EMeshImportFlags::ApplyScaleFactor, Scene, Error));
            TEST_EXPECT(Scene.Lights.Size() == Lights.NumMembers() && Scene.Cameras.Size() == Cameras.NumMembers() && Scene.Warnings.IsEmpty());
            for (int32 Node = 0; Node < Scene.Nodes.Size(); ++Node)
            {
                const FImportNode& Placed = Scene.Nodes[Node];
                const FJsonValue*  Want   = Placed.Light >= 0 ? Lights.Find(*Placed.Name) : Placed.Camera >= 0 ? Cameras.Find(*Placed.Name) : nullptr;
                if (!Want)
                {
                    TEST_EXPECT(Placed.Light < 0 && Placed.Camera < 0);
                    continue;
                }

                const bool bAimed = IsAimed(Scene, Node, ReadVector3(*Want->Find(TEXT("Position"))), ReadVector3(*Want->Find(TEXT("Forward"))), ReadVector3(*Want->Find(TEXT("Up"))));
                TEST_EXPECT(bAimed);
                if (!bAimed)
                {
                    LOG_ERROR("[FBXImporterTests]: '%s' doesn't place or aim '%s' as Blender reads it", *Expected.GetMemberName(File), *Placed.Name);
                }

                if (Placed.Light >= 0)
                {
                    const FImportLight& Light = Scene.Lights[Placed.Light];
                    const FString       Type  = Want->Find(TEXT("Type"))->GetStringOr(TEXT(""));
                    TEST_EXPECT((Light.Color - ReadVector3(*Want->Find(TEXT("Color")))).GetLength() < 1.0e-4f && IsNearValue(Light.Intensity, Want->Find(TEXT("Energy"))));
                    TEST_EXPECT(Type != TEXT("SUN") || (Light.Type == EImportLightType::Directional && Light.Shape == EImportLightShape::Distant));
                    TEST_EXPECT(Type != TEXT("SPOT") || (Light.Type == EImportLightType::Spot && IsNearValue(Light.OuterConeAngle, Want->Find(TEXT("OuterConeAngle"))) &&
                                                         IsNearValue(Light.InnerConeAngle, Want->Find(TEXT("InnerConeAngle")))));

                    // Blender reads an area light as a point light; FBX gives it no size, so it's Maya's 2 x 2 of the file's units, here
                    // centimetres, in the light's own space
                    TEST_EXPECT(Placed.Name != TEXT("Panel") || (Light.Type == EImportLightType::Spot && Light.Shape == EImportLightShape::Rect &&
                                                                Math::Abs(Light.Width - 0.02f) < 1.0e-6f && Math::Abs(Light.Height - 0.02f) < 1.0e-6f));
                    TEST_EXPECT(Type != TEXT("POINT") || Placed.Name == TEXT("Panel") || (Light.Type == EImportLightType::Point && Light.Shape == EImportLightShape::Point));
                }
                else
                {
                    const FImportCamera& Camera = Scene.Cameras[Placed.Camera];
                    const bool bOrthographic = Want->Find(TEXT("Orthographic"))->GetBoolOr(false);
                    TEST_EXPECT(Camera.bOrthographic == bOrthographic && IsNearValue(Camera.AspectRatio, Want->Find(TEXT("AspectRatio"))));
                    TEST_EXPECT(IsNearValue(Camera.NearPlane, Want->Find(TEXT("NearPlane"))) && IsNearValue(Camera.FarPlane, Want->Find(TEXT("FarPlane"))));
                    TEST_EXPECT(bOrthographic ? IsNearValue(Camera.OrthographicWidth, Want->Find(TEXT("OrthographicWidth"))) && IsNearValue(Camera.OrthographicHeight, Want->Find(TEXT("OrthographicHeight")))
                                              : IsNearValue(Camera.VerticalFov, Want->Find(TEXT("VerticalFov"))));
                }
            }
        }
    }

    TEST_SECTION(TEXT("A light's and a camera's children stay where the file puts them, and every light type, aperture mode and gate fit reads as FbxCamera and FbxLight have them"));
    {
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("lights_hand.fbx")), EMeshImportFlags::None, Scene, Error));

        // Lamp aims its -Y down +X with -Z up, Eye its +X down -Z with +Y up; their meshes stand as plain FBX transforms put them
        const int32 Lamp = FindFBXNode(Scene, TEXT("Lamp"));
        const int32 Eye  = FindFBXNode(Scene, TEXT("Eye"));
        TEST_CHECK(Lamp >= 0 && IsAimed(Scene, Lamp, FVector3(0.0f, 5.0f, 0.0f), FVector3(1.0f, 0.0f, 0.0f), FVector3(0.0f, 0.0f, -1.0f)));
        TEST_CHECK(Eye >= 0 && IsAimed(Scene, Eye, FVector3(0.0f, 0.0f, 10.0f), FVector3(0.0f, 0.0f, -1.0f), FVector3(0.0f, 1.0f, 0.0f)));
        FJsonValue Shade;
        FJsonValue Strap;
        TEST_EXPECT(Json::Parse(TEXT("[[0,7,0],[0,8,0],[-1,7,0]]"), Shade) && HasWorldVertices(Scene, TEXT("Shade"), Shade));
        TEST_EXPECT(Json::Parse(TEXT("[[0,1,10],[0,1,9],[0,2,10]]"), Strap) && HasWorldVertices(Scene, TEXT("Strap"), Strap));

        // The spot reads its cone from the older names, and its intensity is a percentage
        const FImportLight& Spot = GetNodeLight(Scene, Lamp);
        TEST_EXPECT(Spot.Type == EImportLightType::Spot && Math::Abs(Spot.Intensity - 2.5f) < 1.0e-5f && Spot.Color == FVector3(1.0f, 0.0f, 0.0f));
        TEST_EXPECT(Math::Abs(Spot.OuterConeAngle - 0.25f * 3.14159265f) < 1.0e-5f && Math::Abs(Spot.InnerConeAngle - 3.14159265f / 12.0f) < 1.0e-5f);

        // A horizontal field of view of 90 degrees over a 2:1 image is 2 atan(1/2) high
        const FImportCamera& Lens = GetNodeCamera(Scene, Eye);
        TEST_EXPECT(!Lens.bOrthographic && Math::Abs(Lens.VerticalFov - 2.0f * std::atan(0.5f)) < 1.0e-5f && Math::Abs(Lens.AspectRatio - 2.0f) < 1.0e-5f);
        TEST_EXPECT(Lens.NearPlane == 5.0f && Lens.FarPlane == 500.0f && HasFBXWarning(Scene, TEXT("aims 1 lights and cameras at targets")));

        // A spherical area light is a sphere of radius 1, a rectangular one 2 x 2 lighting its half space, its exposure doubling it; a light
        // that casts none is left out, a volume light is a point light, and far attenuation is the light's range
        const int32 Plate = FindFBXNode(Scene, TEXT("Plate"));
        const int32 Panel = FindFBXNode(Scene, TEXT("Panel"));
        const int32 Off   = FindFBXNode(Scene, TEXT("Off"));
        const int32 Fog   = FindFBXNode(Scene, TEXT("Fog"));
        const int32 Far   = FindFBXNode(Scene, TEXT("Far"));
        TEST_EXPECT(Plate >= 0 && GetNodeLight(Scene, Plate).Shape == EImportLightShape::Sphere && GetNodeLight(Scene, Plate).Radius == 1.0f);
        TEST_EXPECT(Panel >= 0 && GetNodeLight(Scene, Panel).Shape == EImportLightShape::Rect && GetNodeLight(Scene, Panel).Width == 2.0f &&
                    GetNodeLight(Scene, Panel).Type == EImportLightType::Spot && GetNodeLight(Scene, Panel).Intensity == 2.0f);
        TEST_EXPECT(Off >= 0 && Scene.Nodes[Off].Light < 0 && HasFBXWarning(Scene, TEXT("'Off' is a light that casts no light")));
        TEST_EXPECT(Fog >= 0 && GetNodeLight(Scene, Fog).Type == EImportLightType::Point && HasFBXWarning(Scene, TEXT("'Fog' is a light of type 4")));
        TEST_EXPECT(Far >= 0 && GetNodeLight(Scene, Far).Range == 30.0f && GetNodeLight(Scene, Far).Shape == EImportLightShape::Point);
        TEST_EXPECT(Scene.Lights.Size() == 5 && Scene.Cameras.Size() == 7);

        // An orthographic camera is 30 units wide a zoom, fitted here to its height on a 3:1 image
        const int32 Side = FindFBXNode(Scene, TEXT("Side"));
        TEST_EXPECT(Side >= 0 && GetNodeCamera(Scene, Side).bOrthographic && GetNodeCamera(Scene, Side).OrthographicWidth == 90.0f &&
                    GetNodeCamera(Scene, Side).OrthographicHeight == 30.0f);

        // A 2:1 film filling a square image is fitted to its height; an anamorphic format's film is squeezed to twice its width
        const int32 Wide     = FindFBXNode(Scene, TEXT("Wide"));
        const int32 Squeezed = FindFBXNode(Scene, TEXT("Squeezed"));
        TEST_EXPECT(Wide >= 0 && Math::Abs(GetNodeCamera(Scene, Wide).VerticalFov - 2.0f * std::atan(0.127f)) < 1.0e-5f &&
                    Math::Abs(GetNodeCamera(Scene, Wide).AspectRatio - 1.0f) < 1.0e-5f);
        TEST_EXPECT(Squeezed >= 0 && Math::Abs(GetNodeCamera(Scene, Squeezed).VerticalFov - 2.0f * std::atan(0.732f * 25.4f / 70.0f)) < 1.0e-5f &&
                    Math::Abs(GetNodeCamera(Scene, Squeezed).AspectRatio - 1.728f / 0.732f) < 1.0e-4f);

        // A vertical field of view, by default, over an image of no size, or of a height or width alone, takes the film's 2:1 shape
        for (const CHAR_T* Name : { TEXT("Bare"), TEXT("Tall"), TEXT("Broad") })
        {
            const int32 Node = FindFBXNode(Scene, Name);
            TEST_EXPECT(Node >= 0 && Math::Abs(GetNodeCamera(Scene, Node).VerticalFov - 50.0f * 3.14159265f / 180.0f) < 1.0e-5f &&
                        Math::Abs(GetNodeCamera(Scene, Node).AspectRatio - 2.0f) < 1.0e-5f);
        }
    }

    TEST_SECTION(TEXT("Version 6 keeps a light's and a camera's properties on the model, and its producer cameras aren't the scene's"));
    {
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("lights_6100.fbx")), EMeshImportFlags::None, Scene, Error));
        TEST_EXPECT(Scene.Lights.Size() == 1 && Scene.Cameras.Size() == 1 && FindFBXNode(Scene, TEXT("Producer Perspective")) < 0);
        TEST_EXPECT(Scene.Lights.Size() == 1 && Scene.Lights[0].Color == FVector3(0.0f, 1.0f, 0.0f) && Math::Abs(Scene.Lights[0].Intensity - 0.5f) < 1.0e-6f);
        TEST_EXPECT(Scene.Cameras.Size() == 1 && Math::Abs(Scene.Cameras[0].VerticalFov - 60.0f * 3.14159265f / 180.0f) < 1.0e-5f &&
                    Math::Abs(Scene.Cameras[0].AspectRatio - 4.0f / 3.0f) < 1.0e-5f);
        const int32 Lantern = FindFBXNode(Scene, TEXT("Lantern"));
        TEST_EXPECT(Lantern >= 0 && IsAimed(Scene, Lantern, FVector3(0.0f, 3.0f, 0.0f), FVector3(0.0f, -1.0f, 0.0f), FVector3(0.0f, 0.0f, -1.0f)));
    }

    TEST_SECTION(TEXT("What a mesh loses on import reaches the import's warnings, naming the file and the meshes, and polygons naming no material keep their geometry"));
    {
        FImportScene  Scene;
        FString       Error;
        const FString Path = Folder + TEXT("warnings.fbx");
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Path), EMeshImportFlags::None, Scene, Error));
        TEST_EXPECT(HasFBXWarning(Scene, *FString::Printf(TEXT("'%s' has 4 meshes with polygons that name no material, which import without one: 'Bare', 'Mixed', 'Gap', 'GapCopy'"), *Path)));
        TEST_EXPECT(HasFBXWarning(Scene, *FString::Printf(TEXT("'%s' has 1 meshes with no polygon of three or more corners, which are left out: 'Lines'"), *Path)));
        TEST_EXPECT(HasFBXWarning(Scene, *FString::Printf(TEXT("'%s' has 4 layers that can't be read, which the meshes go without: the normals of 'Smooth', the UVs of 'Smooth', one of 'Broken' (a LayerElementUV whose index 2 is 5, past its 1 values), the materials of 'Odd'"), *Path)));
        TEST_EXPECT(HasFBXWarning(Scene, *FString::Printf(TEXT("'%s' has 2 polygons of fewer than three corners, lines and points, which are left out"), *Path)));
        TEST_EXPECT(Scene.Nodes[FindFBXNode(Scene, TEXT("Lines"))].Mesh < 0 && Scene.Nodes.Size() == 9);

        // A mesh with a bad UV index is without its UVs, and one with a corner past its points is left out
        const int32 Broken = FindFBXNode(Scene, TEXT("Broken"));
        TEST_EXPECT(Broken >= 0 && Scene.Nodes[Broken].Mesh >= 0 && Scene.Meshes[Scene.Nodes[Broken].Mesh].Indices.Size() == 3);
        const FString Outside = File::MakeAbsolute(TEXT("FBXImporterTests.Outside.fbx"));
        FImportScene  Without;
        TEST_EXPECT(WriteFBX(Outside, TEXT("\tModel: 20, \"Model::Kept\", \"Mesh\" {\n\t}\n\tModel: 21, \"Model::Lost\", \"Mesh\" {\n\t}\n\tGeometry: 11, \"Geometry::Lost\", \"Mesh\" {\n\t\tVertices: *3 {\n\t\t\ta: 0,0,0\n\t\t}\n")
                                      TEXT("\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n\t}\n"), TEXT("\tC: \"OO\",20,0\n\tC: \"OO\",21,0\n\tC: \"OO\",10,20\n\tC: \"OO\",11,21\n")));
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Outside), EMeshImportFlags::None, Without, Error) && Without.Nodes.Size() == 1 && Without.Meshes.Size() == 1);
        TEST_EXPECT(HasFBXWarning(Without, TEXT("the mesh 'Lost' can't be read, so it's left out: ")));
        FPlatformFile::DeleteFile(*Outside);

        // Mixed's triangles naming -1 and 7 go to a third submesh of no material, after A's and B's; Single's all name B
        const FImportMaterial* MaterialA = FindMaterial(Scene, TEXT("A"));
        const FImportMaterial* MaterialB = FindMaterial(Scene, TEXT("B"));
        const int32 IndexA = MaterialA ? static_cast<int32>(MaterialA - Scene.Materials.Data()) : -2;
        const int32 IndexB = MaterialB ? static_cast<int32>(MaterialB - Scene.Materials.Data()) : -2;
        const FImportNode& Mixed = Scene.Nodes[FindFBXNode(Scene, TEXT("Mixed"))];
        TEST_EXPECT(Mixed.Materials.Size() == 3 && Mixed.Materials[0] == IndexA && Mixed.Materials[1] == IndexB && Mixed.Materials[2] == -1);
        TEST_EXPECT(Mixed.Mesh >= 0 && Scene.Meshes[Mixed.Mesh].Indices.Size() == 12 && Scene.Meshes[Mixed.Mesh].SubMeshes.Size() == 3);
        TEST_EXPECT(Mixed.Mesh >= 0 && Scene.Meshes[Mixed.Mesh].SubMeshes.Size() == 3 && Scene.Meshes[Mixed.Mesh].SubMeshes[0].IndexCount == 3 &&
                    Scene.Meshes[Mixed.Mesh].SubMeshes[1].IndexCount == 3 && Scene.Meshes[Mixed.Mesh].SubMeshes[2].IndexCount == 6);
        const FImportNode& Single = Scene.Nodes[FindFBXNode(Scene, TEXT("Single"))];
        TEST_EXPECT(Single.Materials.Size() == 2 && Single.Materials[1] == IndexB && Single.Mesh >= 0 && Scene.Meshes[Single.Mesh].SubMeshes.Size() == 2 &&
                    Scene.Meshes[Single.Mesh].SubMeshes[0].IndexCount == 0 && Scene.Meshes[Single.Mesh].SubMeshes[1].IndexCount == 3);

        // Gap's partition of no material follows its first, though a second material is there to take, for GapCopy sharing its mesh too
        for (const CHAR_T* Name : { TEXT("Gap"), TEXT("GapCopy") })
        {
            const FImportNode& Gap = Scene.Nodes[FindFBXNode(Scene, Name)];
            TEST_EXPECT(Gap.Materials.Size() == 2 && Gap.Materials[0] == IndexA && Gap.Materials[1] == -1 && Gap.Mesh >= 0 && Scene.Meshes[Gap.Mesh].SubMeshes.Size() == 2);
        }

        TEST_EXPECT(Scene.Nodes[FindFBXNode(Scene, TEXT("Gap"))].Mesh == Scene.Nodes[FindFBXNode(Scene, TEXT("GapCopy"))].Mesh);

        // A mesh whose layers can't be read still imports, its normals made from its faces
        const FImportNode& Smooth = Scene.Nodes[FindFBXNode(Scene, TEXT("Smooth"))];
        TEST_EXPECT(Smooth.Mesh >= 0 && Scene.Meshes[Smooth.Mesh].Indices.Size() == 3 && Scene.Meshes[Smooth.Mesh].Vertices[0].Normal == FVector3(0.0f, 0.0f, 1.0f));

        // A list of more than five names names the first five and counts the rest
        FString Text = TEXT("; FBX 7.4.0 project file\nObjects:  {\n");
        FString Links = TEXT("Connections:  {\n");
        for (int32 Index = 0; Index < 7; ++Index)
        {
            Text += FString::Printf(TEXT("\tGeometry: %d, \"Geometry::M%d\", \"Mesh\" {\n\t\tVertices: *9 {\n\t\t\ta: 0,0,0,1,0,0,0,1,0\n\t\t}\n\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n\t}\n"), 100 + Index, Index);
            Text += FString::Printf(TEXT("\tModel: %d, \"Model::M%d\", \"Mesh\" {\n\t}\n"), 200 + Index, Index);
            Links += FString::Printf(TEXT("\tC: \"OO\",%d,0\n\tC: \"OO\",%d,%d\n"), 200 + Index, 100 + Index, 200 + Index);
        }

        const FString Many = File::MakeAbsolute(TEXT("FBXImporterTests.Many.fbx"));
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Many);
            TEST_EXPECT(Handle && File::WriteTextFile(Handle.Get(), Text + TEXT("}\n") + Links + TEXT("}\n")));
        }

        FImportScene Seven;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Many), EMeshImportFlags::None, Seven, Error) && Seven.Meshes.Size() == 7);
        TEST_EXPECT(HasFBXWarning(Seven, TEXT("has 7 meshes with polygons that name no material, which import without one: 'M0', 'M1', 'M2', 'M3', 'M4' and 2 more")));
        FPlatformFile::DeleteFile(*Many);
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

    TEST_SECTION(TEXT("Without a bind pose a skinned mesh is placed by its first cluster, whose Transform is in the bone's space, turned back by its TransformLink"));
    {
        // Bound at (5, 0, 0) to a bone turned a quarter around Z at (0, 2, 0), and posed elsewhere since
        const FString Path = File::MakeAbsolute(TEXT("FBXImporterTests.Skin.fbx"));
        TEST_EXPECT(WriteFBX(Path, TEXT("\tModel: 20, \"Model::Body\", \"Mesh\" {\n\t\tProperties70:  {\n\t\t\tP: \"Lcl Translation\", \"Lcl Translation\", \"\", \"A\",9,9,9\n\t\t}\n\t}\n\tModel: 21, \"Model::Bone\", \"LimbNode\" {\n\t}\n")
                                   TEXT("\tDeformer: 30, \"Deformer::\", \"Skin\" {\n\t}\n\tDeformer: 31, \"SubDeformer::\", \"Cluster\" {\n\t\tIndexes: *1 {\n\t\t\ta: 0\n\t\t}\n\t\tWeights: *1 {\n\t\t\ta: 1\n\t\t}\n")
                                   TEXT("\t\tTransform: *16 {\n\t\t\ta: 0,-1,0,0,1,0,0,0,0,0,1,0,-2,-5,0,1\n\t\t}\n\t\tTransformLink: *16 {\n\t\t\ta: 0,1,0,0,-1,0,0,0,0,0,1,0,0,2,0,1\n\t\t}\n\t}\n"),
                             TEXT("\tC: \"OO\",20,0\n\tC: \"OO\",21,0\n\tC: \"OO\",10,20\n\tC: \"OO\",30,10\n\tC: \"OO\",31,30\n\tC: \"OO\",21,31\n")));
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Path), EMeshImportFlags::None, Scene, Error));
        const int32 Body = FindFBXNode(Scene, TEXT("Body"));
        TEST_EXPECT(Body >= 0 && IsAimed(Scene, Body, FVector3(5.0f, 0.0f, 0.0f), FVector3(0.0f, 0.0f, -1.0f), FVector3(0.0f, 1.0f, 0.0f)));
        FPlatformFile::DeleteFile(*Path);
    }

    TEST_SECTION(TEXT("A layered texture gives its first layer, with a warning where it has more, and a chain of models may be any length"));
    {
        const FString Path = File::MakeAbsolute(TEXT("FBXImporterTests.Layers.fbx"));
        TEST_EXPECT(WriteFBX(Path, TEXT("\tModel: 20, \"Model::Body\", \"Mesh\" {\n\t}\n\tMaterial: 30, \"Material::Two\", \"\" {\n\t}\n\tMaterial: 31, \"Material::One\", \"\" {\n\t}\n")
                                   TEXT("\tTexture: 40, \"Texture::Low\", \"\" {\n\t\tRelativeFilename: \"low.png\"\n\t}\n\tTexture: 41, \"Texture::High\", \"\" {\n\t\tRelativeFilename: \"high.png\"\n\t}\n")
                                   TEXT("\tLayeredTexture: 50, \"LayeredTexture::Both\", \"\" {\n\t}\n\tLayeredTexture: 51, \"LayeredTexture::Single\", \"\" {\n\t}\n"),
                             TEXT("\tC: \"OO\",20,0\n\tC: \"OO\",10,20\n\tC: \"OO\",30,20\n\tC: \"OO\",31,20\n\tC: \"OO\",40,50\n\tC: \"OO\",41,50\n\tC: \"OO\",41,51\n")
                             TEXT("\tC: \"OP\",50,30, \"DiffuseColor\"\n\tC: \"OP\",51,31, \"DiffuseColor\"\n")));
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Path), EMeshImportFlags::None, Scene, Error));
        const FImportMaterial* Two = FindMaterial(Scene, TEXT("Two"));
        const FImportMaterial* One = FindMaterial(Scene, TEXT("One"));
        TEST_EXPECT(Two && GetSlotImage(Scene, *Two, EMaterialTexture::Diffuse) == TEXT("low") && One && GetSlotImage(Scene, *One, EMaterialTexture::Diffuse) == TEXT("high"));
        TEST_EXPECT(HasFBXWarning(Scene, TEXT("has 1 layered textures, of which the first layer alone is imported: the DiffuseColor of 'Two'")));

        static constexpr int32 NumLinks = 100000;
        FString Models;
        FString Links = TEXT("\tC: \"OO\",10,1000\n");
        for (int32 Index = 0; Index < NumLinks; ++Index)
        {
            Models += FString::Printf(TEXT("\tModel: %d, \"Model::M%d\", \"%s\" {\n\t}\n"), 1000 + Index, Index, Index == 0 ? TEXT("Mesh") : TEXT("Null"));
            Links  += FString::Printf(TEXT("\tC: \"OO\",%d,%d\n"), 1000 + Index, Index + 1 < NumLinks ? 1001 + Index : 0);
        }

        FImportScene Chain;
        TEST_EXPECT(WriteFBX(Path, Models, Links) && Importer.ImportFromFile(FStringView(Path), EMeshImportFlags::None, Chain, Error) && Chain.Nodes.Size() == NumLinks);
        TEST_EXPECT(Chain.Nodes.Size() == NumLinks && Chain.Nodes.Last().Name == TEXT("M0") && Chain.Nodes.Last().Mesh == 0 && Chain.Nodes.Last().Parent == NumLinks - 2 && Chain.Nodes[0].Parent == -1);
        FPlatformFile::DeleteFile(*Path);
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

    TEST_SECTION(TEXT("Textures moved, turned and tiled on their meshes lie as Blender's do, in meshes shared only where they lie alike"));
    {
        FImportScene Scene;
        FString      Error;
        FJsonValue   Expected;
        TEST_EXPECT(Json::LoadFromFile(Folder + TEXT("fbx_placement.json"), Expected));
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("blender_placement.fbx")), EMeshImportFlags::None, Scene, Error));
        for (const CHAR_T* Name : { TEXT("Sheet"), TEXT("Twin"), TEXT("Copy") })
        {
            const FMeshData*  Mesh    = FindFBXMesh(Scene, Name);
            const FJsonValue* Corners = Expected.Find(Name);
            TEST_EXPECT(Mesh && Corners && Corners->Num() == 8 && Mesh->Vertices.Size() == 8);
            for (int32 Corner = 0; Mesh && Corners && Corner < Corners->Num(); ++Corner)
            {
                // Cycles bakes a little inside each corner
                const FJsonValue& Values = (*Corners)[Corner];
                TEST_EXPECT(HasPlacedUV(*Mesh, ReadVector3(Values), static_cast<float>(Values[3].GetDoubleOr(0.0)), static_cast<float>(Values[4].GetDoubleOr(0.0)), 2.0e-3f));
            }
        }

        TEST_EXPECT(FindFBXMesh(Scene, TEXT("Sheet")) == FindFBXMesh(Scene, TEXT("Copy")) && FindFBXMesh(Scene, TEXT("Sheet")) != FindFBXMesh(Scene, TEXT("Twin")));
    }

    TEST_SECTION(TEXT("A texture reads the UV set it names, or the first, with its halves swapped and its own pivots, and tangents of its own where it lies otherwise"));
    {
        const CHAR_T* Points  = TEXT("0,0,0,1,0,0,0,1,0");
        const FString Layers  = MakeFBXLayer(TEXT("LayerElementUV"), 0, TEXT("First"), TEXT("ByPolygonVertex"), TEXT("UV"), TEXT("0,0,1,0,0,1")) +
                                MakeFBXLayer(TEXT("LayerElementUV"), 1, TEXT("Second"), TEXT("ByPolygonVertex"), TEXT("UV"), TEXT("0.25,0,0.5,0.25,0.75,1")) +
                                MakeFBXLayer(TEXT("LayerElementTangent"), 0, TEXT(""), TEXT("AllSame"), TEXT("Tangents"), TEXT("0,1,0"));
        FString       Objects = MakeFBXMesh(10, Points, TEXT("0,1,-3"), Layers);
        FString       Links   = TEXT("\tC: \"OP\",49,30, \"NormalMap\"\n");
        const FString Texture = TEXT("\t\tRelativeFilename: \"paint.png\"\n");
        const FString Placed[4] =
        {
            MakeFBXProperty(TEXT("UVSet"), TEXT("KString"), TEXT("\"Second\"")),
            MakeFBXProperty(TEXT("UVSet"), TEXT("KString"), TEXT("\"default\"")),
            MakeFBXProperty(TEXT("UVSet"), TEXT("KString"), TEXT("\"First\"")),
            MakeFBXProperty(TEXT("UVSet"), TEXT("KString"), TEXT("\"Second\"")) + MakeFBXProperty(TEXT("UVSwap"), TEXT("bool"), TEXT("1")) +
                MakeFBXProperty(TEXT("Rotation"), TEXT("Vector"), TEXT("0,0,53.13010235415598")) + MakeFBXProperty(TEXT("Scaling"), TEXT("Vector"), TEXT("2,4,1")) +
                MakeFBXProperty(TEXT("TextureRotationPivot"), TEXT("Vector3D"), TEXT("0.5,0.5,0")) + MakeFBXProperty(TEXT("TextureScalingPivot"), TEXT("Vector3D"), TEXT("0.5,0.25,0")),
        };

        const CHAR_T* Names[4] = { TEXT("Second"), TEXT("Default"), TEXT("First"), TEXT("Swapped") };
        for (int32 Index = 0; Index < 4; ++Index)
        {
            Objects += MakeFBXObject(TEXT("Model"), 20 + Index, Names[Index], TEXT("Mesh")) + MakeFBXObject(TEXT("Material"), 30 + Index, Names[Index], TEXT(""));
            Objects += MakeFBXObject(TEXT("Texture"), 40 + Index, Names[Index], TEXT(""), Placed[Index], Texture);
            Links   += FString::Printf(TEXT("\tC: \"OO\",%d,0\n\tC: \"OO\",10,%d\n\tC: \"OO\",%d,%d\n\tC: \"OP\",%d,%d, \"DiffuseColor\"\n"), 20 + Index, 20 + Index, 30 + Index, 20 + Index, 40 + Index, 30 + Index);
        }

        Objects += MakeFBXObject(TEXT("Texture"), 49, TEXT("Normal"), TEXT(""), FString(), TEXT("\t\tRelativeFilename: \"normal.png\"\n"));

        FImportScene Scene;
        TEST_EXPECT(ImportFBXText(Objects, Links, EMeshImportFlags::None, Scene) && Scene.Meshes.Size() == 3);
        const FMeshData* Second  = FindFBXMesh(Scene, TEXT("Second"));
        const FMeshData* Default = FindFBXMesh(Scene, TEXT("Default"));
        const FMeshData* Swapped = FindFBXMesh(Scene, TEXT("Swapped"));
        TEST_EXPECT(Second && HasPlacedUV(*Second, FVector3(0.0f, 0.0f, 0.0f), 0.25f, 0.0f, 1.0e-6f) && HasPlacedUV(*Second, FVector3(1.0f, 0.0f, 0.0f), 0.5f, 0.25f, 1.0e-6f));
        TEST_EXPECT(Default && Default == FindFBXMesh(Scene, TEXT("First")) && HasPlacedUV(*Default, FVector3(1.0f, 0.0f, 0.0f), 1.0f, 0.0f, 1.0e-6f));

        // (0.25, 0) swapped is (0, 0.25), a turn of cosine 0.6 and sine 0.8 about (0.5, 0.5) takes it to (0.4, -0.05), and scaling by (2, 4) about
        // (0.5, 0.25) to (0.3, -0.95), and likewise (0.5, 0.25) to (0.2, 0.45)
        TEST_EXPECT(Swapped && HasPlacedUV(*Swapped, FVector3(0.0f, 0.0f, 0.0f), 0.3f, -0.95f, 1.0e-6f) && HasPlacedUV(*Swapped, FVector3(1.0f, 0.0f, 0.0f), 0.2f, 0.45f, 1.0e-6f));

        // The file's tangents, up the first set's v, are kept with that set alone; the second set's u grows along (3, 1), or so
        TEST_EXPECT(Default && Default->Vertices[0].Tangent == FVector3(0.0f, 1.0f, 0.0f) && Second && Second->Vertices[0].Tangent.X > 0.5f);

        // The normal map lies on no set by name, unlike the base colour, whose way the material takes
        TEST_EXPECT(HasFBXWarning(Scene, TEXT("'Second' lays its textures on its meshes in more than one way")) && !HasFBXWarning(Scene, TEXT("'Default' lays its textures")));

        // A corner whose index is -1 has no coordinate, which reads as zero rather than as the first one
        const FString Indexed = TEXT("\t\tLayerElementUV: 0 {\n\t\t\tName: \"\"\n\t\t\tMappingInformationType: \"ByPolygonVertex\"\n\t\t\tReferenceInformationType: \"IndexToDirect\"\n") +
                                MakeFBXArray(TEXT("UV"), TEXT("0.25,0.75,0.5,0.5")) + MakeFBXArray(TEXT("UVIndex"), TEXT("0,-1,1")) + TEXT("\t\t}\n");
        FImportScene  Loose;
        TEST_EXPECT(ImportFBXText(MakeFBXMesh(10, Points, TEXT("0,1,-3"), Indexed) + MakeFBXObject(TEXT("Model"), 20, TEXT("Loose"), TEXT("Mesh")), TEXT("\tC: \"OO\",20,0\n\tC: \"OO\",10,20\n"), EMeshImportFlags::None, Loose));
        const FMeshData* Mesh = FindFBXMesh(Loose, TEXT("Loose"));
        TEST_EXPECT(Mesh && HasPlacedUV(*Mesh, FVector3(0.0f, 0.0f, 0.0f), 0.25f, 0.75f, 1.0e-6f) && HasPlacedUV(*Mesh, FVector3(1.0f, 0.0f, 0.0f), 0.0f, 0.0f, 1.0e-6f));
    }

    TEST_SECTION(TEXT("Models under an unevenly scaled parent stand where their inherit types put them"));
    {
        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(Folder + TEXT("inherit_types.json"), Expected));
        const auto Placed = [](int32 Id, const CHAR_T* Name, const CHAR_T* Translation, const CHAR_T* Rotation, const CHAR_T* Scaling, const CHAR_T* Inherit)
        {
            return MakeFBXObject(TEXT("Model"), Id, Name, TEXT("Mesh"), MakeFBXProperty(TEXT("Lcl Translation"), TEXT("Lcl Translation"), Translation) +
                MakeFBXProperty(TEXT("Lcl Rotation"), TEXT("Lcl Rotation"), Rotation) + MakeFBXProperty(TEXT("Lcl Scaling"), TEXT("Lcl Scaling"), Scaling) + MakeFBXProperty(TEXT("InheritType"), TEXT("enum"), Inherit));
        };

        const FString Objects = MakeFBXMesh(10, TEXT("0,0,0,1,0,0,0,1,0"), TEXT("0,1,-3")) + Placed(20, TEXT("Parent"), TEXT("1,2,3"), TEXT("10,20,30"), TEXT("2,1,0.5"), TEXT("1")) +
            Placed(21, TEXT("ChildRrSs"), TEXT("0.5,-1,2"), TEXT("45,0,0"), TEXT("1,3,1"), TEXT("0")) + Placed(22, TEXT("ChildRSrs"), TEXT("0.5,-1,2"), TEXT("45,0,0"), TEXT("1,3,1"), TEXT("1")) +
            Placed(23, TEXT("ChildRrs"), TEXT("0.5,-1,2"), TEXT("45,0,0"), TEXT("1,3,1"), TEXT("2")) + Placed(24, TEXT("Grandchild"), TEXT("1,1,1"), TEXT("0,0,15"), TEXT("1,1,1"), TEXT("1"));
        const FString Links = TEXT("\tC: \"OO\",20,0\n\tC: \"OO\",21,20\n\tC: \"OO\",22,20\n\tC: \"OO\",23,20\n\tC: \"OO\",24,21\n")
                              TEXT("\tC: \"OO\",10,20\n\tC: \"OO\",10,21\n\tC: \"OO\",10,22\n\tC: \"OO\",10,23\n\tC: \"OO\",10,24\n");
        FImportScene Scene;
        TEST_EXPECT(ImportFBXText(Objects, Links, EMeshImportFlags::None, Scene) && Scene.Nodes.Size() == 5);
        for (const CHAR_T* Name : { TEXT("Parent"), TEXT("ChildRrSs"), TEXT("ChildRSrs"), TEXT("ChildRrs"), TEXT("Grandchild") })
        {
            const int32       Node  = FindFBXNode(Scene, Name);
            const FJsonValue* Model = Expected.Find(Name);
            const FJsonValue* World = Model ? Model->Find(TEXT("world")) : nullptr;
            TEST_EXPECT(Node >= 0 && World && World->Num() == 16);
            const FMatrix4 Read = Node >= 0 ? ImportScenes::GetWorldTransform(Scene, Node) : FMatrix4::Identity();
            for (int32 Index = 0; World && Index < World->Num(); ++Index)
            {
                TEST_EXPECT(Math::Abs(Read.M[Index / 4][Index % 4] - static_cast<float>((*World)[Index].GetDoubleOr(0.0))) < 1.0e-5f);
            }
        }
    }

    TEST_SECTION(TEXT("Hidden meshes, lights and cameras are left out with a warning, unless what's invisible is kept"));
    {
        const FString Hidden  = MakeFBXProperty(TEXT("Show"), TEXT("bool"), TEXT("0"));
        const FString Objects = MakeFBXMesh(10, TEXT("0,0,0,1,0,0,0,1,0"), TEXT("0,1,-3")) + MakeFBXObject(TEXT("Model"), 20, TEXT("Seen"), TEXT("Mesh")) +
            MakeFBXObject(TEXT("Model"), 21, TEXT("Unseen"), TEXT("Mesh"), Hidden) + MakeFBXObject(TEXT("Model"), 22, TEXT("Group"), TEXT("Null"), MakeFBXProperty(TEXT("Visibility"), TEXT("Visibility"), TEXT("0"))) +
            MakeFBXObject(TEXT("Model"), 23, TEXT("Below"), TEXT("Mesh")) + MakeFBXObject(TEXT("Model"), 24, TEXT("Apart"), TEXT("Mesh"), MakeFBXProperty(TEXT("Visibility Inheritance"), TEXT("Visibility Inheritance"), TEXT("0"))) +
            MakeFBXObject(TEXT("Model"), 25, TEXT("Lamp"), TEXT("Light"), Hidden) + MakeFBXObject(TEXT("Model"), 26, TEXT("Eye"), TEXT("Camera"), Hidden);
        const FString Links = TEXT("\tC: \"OO\",20,0\n\tC: \"OO\",21,0\n\tC: \"OO\",22,0\n\tC: \"OO\",23,22\n\tC: \"OO\",24,22\n\tC: \"OO\",25,0\n\tC: \"OO\",26,0\n")
                              TEXT("\tC: \"OO\",10,20\n\tC: \"OO\",10,21\n\tC: \"OO\",10,23\n\tC: \"OO\",10,24\n");
        FImportScene Shown;
        TEST_EXPECT(ImportFBXText(Objects, Links, EMeshImportFlags::None, Shown) && HasFBXWarning(Shown, TEXT("has 4 hidden meshes, lights and cameras, which are left out")));
        TEST_EXPECT(FindFBXMesh(Shown, TEXT("Seen")) && FindFBXMesh(Shown, TEXT("Apart")) && FindFBXNode(Shown, TEXT("Unseen")) < 0 && FindFBXNode(Shown, TEXT("Below")) < 0);
        TEST_EXPECT(Shown.Lights.IsEmpty() && Shown.Cameras.IsEmpty());

        FImportScene All;
        TEST_EXPECT(ImportFBXText(Objects, Links, EMeshImportFlags::KeepInvisible, All) && !HasFBXWarning(All, TEXT("hidden")));
        TEST_EXPECT(FindFBXMesh(All, TEXT("Unseen")) && FindFBXMesh(All, TEXT("Below")) && All.Lights.Size() == 1 && All.Cameras.Size() == 1);
    }

    TEST_SECTION(TEXT("A geometry's polygons keep the materials they name whichever of the models sharing it comes first"));
    {
        const FString Layer = TEXT("\t\tLayerElementMaterial: 0 {\n\t\t\tMappingInformationType: \"ByPolygon\"\n\t\t\tReferenceInformationType: \"IndexToDirect\"\n\t\t\tMaterials: *2 {\n\t\t\t\ta: 0,1\n\t\t\t}\n\t\t}\n");
        const FString Mesh  = MakeFBXMesh(10, TEXT("0,0,0,1,0,0,0,1,0,1,1,0"), TEXT("0,1,-3,1,3,-3"), Layer);
        const FString One   = MakeFBXObject(TEXT("Model"), 20, TEXT("One"), TEXT("Mesh"));
        const FString Two   = MakeFBXObject(TEXT("Model"), 21, TEXT("Two"), TEXT("Mesh"));
        const FString Rest  = MakeFBXObject(TEXT("Material"), 30, TEXT("A"), TEXT("")) + MakeFBXObject(TEXT("Material"), 31, TEXT("B"), TEXT(""));
        const FString Links = TEXT("\tC: \"OO\",20,0\n\tC: \"OO\",21,0\n\tC: \"OO\",10,20\n\tC: \"OO\",10,21\n\tC: \"OO\",30,20\n\tC: \"OO\",30,21\n\tC: \"OO\",31,21\n");
        for (const bool bOneFirst : { true, false })
        {
            FImportScene Scene;
            TEST_EXPECT(ImportFBXText(Mesh + (bOneFirst ? One + Two : Two + One) + Rest, Links, EMeshImportFlags::None, Scene) && Scene.Meshes.Size() == 1);
            const int32 NodeOne = FindFBXNode(Scene, TEXT("One"));
            const int32 NodeTwo = FindFBXNode(Scene, TEXT("Two"));
            const FImportMaterial* MaterialA = FindMaterial(Scene, TEXT("A"));
            const FImportMaterial* MaterialB = FindMaterial(Scene, TEXT("B"));
            TEST_EXPECT(NodeOne >= 0 && NodeTwo >= 0 && MaterialA && MaterialB && Scene.Meshes[0].SubMeshes.Size() == 2);
            if (NodeOne >= 0 && NodeTwo >= 0 && MaterialA && MaterialB && Scene.Meshes.Size() == 1 && Scene.Meshes[0].SubMeshes.Size() == 2)
            {
                const int32 IndexA = static_cast<int32>(MaterialA - Scene.Materials.Data());
                const int32 IndexB = static_cast<int32>(MaterialB - Scene.Materials.Data());
                TEST_EXPECT(Scene.Nodes[NodeOne].Materials == TArray<int32>({ IndexA, -1 }) && Scene.Nodes[NodeTwo].Materials == TArray<int32>({ IndexA, IndexB }));
                TEST_EXPECT(Scene.Meshes[0].SubMeshes[0].IndexCount == 3 && Scene.Meshes[0].SubMeshes[1].IndexCount == 3);
            }
        }
    }

    TEST_SECTION(TEXT("Concave polygons are split without covering their notches"));
    {
        // An L of six corners from the one its notch hides others from, and a dart whose second corner is concave
        const FString Objects = MakeFBXMesh(10, TEXT("2,1,0,1,1,0,1,2,0,0,2,0,0,0,0,2,0,0"), TEXT("0,1,2,3,4,-6")) + MakeFBXMesh(11, TEXT("2,0,0,0.5,0.5,0,0,2,0,0,0,0"), TEXT("0,1,2,-4")) +
                                MakeFBXObject(TEXT("Model"), 20, TEXT("L"), TEXT("Mesh")) + MakeFBXObject(TEXT("Model"), 21, TEXT("Dart"), TEXT("Mesh"));
        FImportScene Scene;
        TEST_EXPECT(ImportFBXText(Objects, TEXT("\tC: \"OO\",20,0\n\tC: \"OO\",21,0\n\tC: \"OO\",10,20\n\tC: \"OO\",11,21\n"), EMeshImportFlags::None, Scene));
        const FMeshData* Bent = FindFBXMesh(Scene, TEXT("L"));
        const FMeshData* Dart = FindFBXMesh(Scene, TEXT("Dart"));
        TEST_EXPECT(Bent && Bent->Indices.Size() == 12 && Math::Abs(GetFacingArea(*Bent, FVector3(0.0f, 0.0f, 1.0f)) - 3.0f) < 1.0e-5f);
        TEST_EXPECT(Dart && Dart->Indices.Size() == 6 && Math::Abs(GetFacingArea(*Dart, FVector3(0.0f, 0.0f, 1.0f)) - 1.0f) < 1.0e-5f);
    }

    TEST_SECTION(TEXT("A geometric transform that scales a mesh keeps its normals and tangents of unit length and on its surface, and one that mirrors it turns its triangles over"));
    {
        const FString Layers = MakeFBXLayer(TEXT("LayerElementNormal"), 0, TEXT(""), TEXT("AllSame"), TEXT("Normals"), TEXT("0.6,0.8,0")) +
                               MakeFBXLayer(TEXT("LayerElementTangent"), 0, TEXT(""), TEXT("AllSame"), TEXT("Tangents"), TEXT("0.8,-0.6,0"));
        const FString Mesh   = MakeFBXMesh(10, TEXT("0,0,0,1,0,0,0,1,0"), TEXT("0,1,-3"), Layers);
        const auto Import = [&Mesh](const CHAR_T* Scaling, FImportScene& OutScene)
        {
            return ImportFBXText(Mesh + MakeFBXObject(TEXT("Model"), 20, TEXT("Scaled"), TEXT("Mesh"), MakeFBXProperty(TEXT("GeometricScaling"), TEXT("Vector3D"), Scaling)),
                                 TEXT("\tC: \"OO\",20,0\n\tC: \"OO\",10,20\n"), EMeshImportFlags::None, OutScene) && OutScene.Meshes.Size() == 1 && OutScene.Meshes[0].Vertices.Size() == 3;
        };

        FImportScene Inches;
        TEST_EXPECT(Import(TEXT("2.54,2.54,2.54"), Inches) && IsNear(Inches.Meshes[0].Vertices[0].Normal, 0.6f, 0.8f, 0.0f) && IsNear(Inches.Meshes[0].Vertices[0].Tangent, 0.8f, -0.6f, 0.0f));

        FImportScene Tall;
        const float  NormalLength  = std::sqrt(0.6f * 0.6f + 0.4f * 0.4f);
        const float  TangentLength = std::sqrt(0.8f * 0.8f + 1.2f * 1.2f);
        TEST_EXPECT(Import(TEXT("1,2,1"), Tall) && IsNear(Tall.Meshes[0].Vertices[0].Normal, 0.6f / NormalLength, 0.4f / NormalLength, 0.0f) &&
                    IsNear(Tall.Meshes[0].Vertices[0].Tangent, 0.8f / TangentLength, -1.2f / TangentLength, 0.0f));

        FImportScene Mirrored;
        TEST_EXPECT(Import(TEXT("-1,1,1"), Mirrored) && IsNear(Mirrored.Meshes[0].Vertices[0].Normal, -0.6f, 0.8f, 0.0f));
        TEST_EXPECT(Mirrored.Meshes.Size() == 1 && Math::Abs(GetFacingArea(Mirrored.Meshes[0], FVector3(0.0f, 0.0f, 1.0f)) - 0.5f) < 1.0e-6f);

        // Flattened, it still imports, with normals that are numbers
        FImportScene Flat;
        TEST_EXPECT(ImportFBXText(Mesh + MakeFBXObject(TEXT("Model"), 20, TEXT("Scaled"), TEXT("Mesh"), MakeFBXProperty(TEXT("GeometricScaling"), TEXT("Vector3D"), TEXT("1,0,1"))),
                                  TEXT("\tC: \"OO\",20,0\n\tC: \"OO\",10,20\n"), EMeshImportFlags::None, Flat) && Flat.Meshes.Size() == 1);
        for (int32 Index = 0; Flat.Meshes.Size() == 1 && Index < Flat.Meshes[0].Vertices.Size(); ++Index)
        {
            TEST_EXPECT(!Math::IsNaN(Flat.Meshes[0].Vertices[Index].Normal.X) && Flat.Meshes[0].Vertices[Index].Normal.GetLength() < 1.001f);
        }
    }

    TEST_SECTION(TEXT("Smoothing groups are read as bits whether a file keeps them signed or not, and a value that's neither has none"));
    {
        // Two triangles at right angles, facing +Z and +Y, sharing the edge along X
        const auto Import = [](const CHAR_T* Groups, FImportScene& OutScene)
        {
            return ImportFBXText(MakeFBXMesh(10, TEXT("0,0,0,1,0,0,0,1,0,0,0,1"), TEXT("0,1,-3,1,0,-4"), MakeFBXLayer(TEXT("LayerElementSmoothing"), 0, TEXT(""), TEXT("ByPolygon"), TEXT("Smoothing"), Groups)) +
                                 MakeFBXObject(TEXT("Model"), 20, TEXT("Bent"), TEXT("Mesh")), TEXT("\tC: \"OO\",20,0\n\tC: \"OO\",10,20\n"), EMeshImportFlags::NormalsFromSmoothingGroups, OutScene) && OutScene.Meshes.Size() == 1;
        };

        FImportScene Smooth;
        FImportScene Flat;
        TEST_EXPECT(Import(TEXT("-1,2147483648"), Smooth) && Smooth.Meshes[0].Vertices.Size() == 4);
        TEST_EXPECT(Import(TEXT("30000000000,-1"), Flat) && Flat.Meshes[0].Vertices.Size() == 6);
    }

    TEST_SECTION(TEXT("Embedded images sharing a name stay apart where they differ, and a texture whose image is lost takes the one of its name"));
    {
        const CHAR_T* Contents[4] = { TEXT(""), TEXT("\t\tContent: , \"AAAA\"\n"), TEXT("\t\tContent: , \"BBBB\"\n"), TEXT("\t\tContent: , \"AAAA\"\n") };
        FString       Objects     = MakeFBXMesh(10, TEXT("0,0,0,1,0,0,0,1,0"), TEXT("0,1,-3"));
        FString       Links;
        for (int32 Index = 0; Index < 4; ++Index)
        {
            const FString Name = FString::Printf(TEXT("Part%d"), Index);
            Objects += MakeFBXObject(TEXT("Model"), 20 + Index, *Name, TEXT("Mesh")) + MakeFBXObject(TEXT("Material"), 30 + Index, *Name, TEXT(""));
            Objects += MakeFBXObject(TEXT("Texture"), 40 + Index, *Name, TEXT(""), FString(), TEXT("\t\tRelativeFilename: \"embedded_paint.png\"\n"));
            Objects += MakeFBXObject(TEXT("Video"), 50 + Index, *Name, TEXT("Clip"), FString(), FString(TEXT("\t\tRelativeFilename: \"embedded_paint.png\"\n")) + Contents[Index]);
            Links   += FString::Printf(TEXT("\tC: \"OO\",%d,0\n\tC: \"OO\",10,%d\n\tC: \"OO\",%d,%d\n\tC: \"OP\",%d,%d, \"DiffuseColor\"\n\tC: \"OO\",%d,%d\n"), 20 + Index, 20 + Index, 30 + Index, 20 + Index, 40 + Index, 30 + Index, 50 + Index, 40 + Index);
        }

        FImportScene Scene;
        TEST_EXPECT(ImportFBXText(Objects, Links, EMeshImportFlags::None, Scene) && Scene.Textures.Size() == 2 && Scene.Materials.Size() == 4);
        const int32 Expected[4] = { 0, 0, 1, 0 };
        for (int32 Index = 0; Scene.Materials.Size() == 4 && Index < 4; ++Index)
        {
            TEST_EXPECT(Scene.Materials[Index].Textures[EMaterialTexture::Diffuse] == Expected[Index]);
        }

        TEST_EXPECT(Scene.Textures.Size() == 2 && Scene.Textures[0].EmbeddedData.Size() == 3 && Scene.Textures[0].EmbeddedData[0] == 0 && Scene.Textures[1].EmbeddedData.Size() == 3 && Scene.Textures[1].EmbeddedData[0] == 4);
    }

    TEST_SECTION(TEXT("Blend shapes, surfaces and curves that aren't polygons, procedural textures, and units and zooms that can't be are warned about"));
    {
        const FString Objects = MakeFBXMesh(10, TEXT("0,0,0,1,0,0,0,1,0"), TEXT("0,1,-3")) + MakeFBXObject(TEXT("Model"), 20, TEXT("Face"), TEXT("Mesh")) + MakeFBXObject(TEXT("Deformer"), 60, TEXT("Smile"), TEXT("BlendShape")) +
            MakeFBXObject(TEXT("Geometry"), 12, TEXT("Hull"), TEXT("NurbsSurface")) + MakeFBXObject(TEXT("Model"), 22, TEXT("Hull"), TEXT("Nurb")) + MakeFBXObject(TEXT("Model"), 23, TEXT("Rope"), TEXT("Line")) +
            MakeFBXObject(TEXT("Material"), 30, TEXT("Marble"), TEXT("")) + MakeFBXObject(TEXT("ProceduralTexture"), 40, TEXT("Noise"), TEXT("")) +
            MakeFBXObject(TEXT("Model"), 24, TEXT("Eye"), TEXT("Camera")) + MakeFBXObject(TEXT("NodeAttribute"), 25, TEXT("Eye"), TEXT("Camera"), MakeFBXProperty(TEXT("CameraProjectionType"), TEXT("enum"), TEXT("1")) + MakeFBXProperty(TEXT("OrthoZoom"), TEXT("double"), TEXT("0")));
        const FString Links = TEXT("\tC: \"OO\",20,0\n\tC: \"OO\",10,20\n\tC: \"OO\",60,10\n\tC: \"OO\",22,0\n\tC: \"OO\",12,22\n\tC: \"OO\",23,0\n\tC: \"OO\",30,20\n\tC: \"OP\",40,30, \"DiffuseColor\"\n\tC: \"OO\",24,0\n\tC: \"OO\",25,24\n");
        const FString Units = FString(TEXT("GlobalSettings:  {\n\tProperties70:  {\n")) + MakeFBXProperty(TEXT("UnitScaleFactor"), TEXT("double"), TEXT("0")) + TEXT("\t}\n}\n");
        FImportScene Scene;
        TEST_EXPECT(ImportFBXText(Objects, Links, EMeshImportFlags::ApplyScaleFactor, Scene, Units));
        TEST_EXPECT(HasFBXWarning(Scene, TEXT("has 1 meshes with blend shapes, imported in their base shape")));
        TEST_EXPECT(HasFBXWarning(Scene, TEXT("has 2 surfaces and curves that aren't polygon meshes, which are left out: 'Hull' (NurbsSurface), 'Rope' (Line)")));
        TEST_EXPECT(HasFBXWarning(Scene, TEXT("has 1 procedural textures, which are left out: the DiffuseColor of 'Marble'")));
        TEST_EXPECT(HasFBXWarning(Scene, TEXT("gives its unit as 0 centimetres, which no unit is, so it's taken as in centimetres")));

        // Taken as centimetres, a unit is 0.01 metres, and a zoom of none is 1, so the camera sees 30 units across
        const FMeshData* Face = FindFBXMesh(Scene, TEXT("Face"));
        TEST_EXPECT(Face && Face->Vertices.ContainsWithPredicate([](const FSourceVertex& Vertex) { return Math::Abs(Vertex.Position.X - 0.01f) < 1.0e-6f; }));
        TEST_EXPECT(Scene.Cameras.Size() == 1 && Math::Abs(Scene.Cameras[0].OrthographicWidth - 0.15f) < 1.0e-6f);
    }

    TEST_END();
}

// Every record end offset in [Position, End) moved on by Delta, children included, as a version 7400 file's 32-bit records hold them
static void ShiftRecords(TArray64<uint8>& Bytes, uint64 Position, uint64 End, uint32 Delta)
{
    while (Position + 13 <= End)
    {
        uint32 RecordEnd = 0;
        Memory::Memcpy(&RecordEnd, &Bytes[static_cast<int64>(Position)], 4);
        if (RecordEnd == 0)
        {
            return;
        }

        uint32 PropertyBytes = 0;
        Memory::Memcpy(&PropertyBytes, &Bytes[static_cast<int64>(Position) + 8], 4);
        const uint64 Children = Position + 13 + Bytes[static_cast<int64>(Position) + 12] + PropertyBytes;
        if (Children < RecordEnd)
        {
            ShiftRecords(Bytes, Children, RecordEnd, Delta);
        }

        const uint32 Shifted = RecordEnd + Delta;
        Memory::Memcpy(&Bytes[static_cast<int64>(Position)], &Shifted, 4);
        Position = RecordEnd;
    }
}

bool FBXLarge_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A 3 GB FBX, a Blender scene after 3 GB of padding, imports as the scene alone does, its records past 2 GB (3.20f)"));
    {
        const FString Root = File::MakeAbsolute(TEXT("FBXLargeTests.Scratch"));
        const FString Big  = Root + TEXT("/Padded.fbx");
        File::DeleteDirectoryTree(Root);
        File::CreateDirectoryTree(Root);

        TArray64<uint8>         Scene;
        TFileRef<IPlatformFile> Source = FPlatformFile::OpenForRead(Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/FBX/blender_shared.fbx"));
        TEST_EXPECT(Source && File::ReadFile(Source.Get(), Scene) && Scene.Size() > 27);

        // A record of one raw property, 3 GB and 4 bytes long so the record keeps the footer's 16-byte alignment; the file only grows to hold it
        static constexpr char   PaddingName[] = "DXRPadding";
        static constexpr uint32 NameLength    = sizeof(PaddingName) - 1;
        const uint32            PaddingSize   = (3u << 30) + 4u;
        const uint32            RecordSize    = 13 + NameLength + 5 + PaddingSize;
        ShiftRecords(Scene, 27, static_cast<uint64>(Scene.Size()), RecordSize);

        TArray<uint8> Record;
        const uint32  RecordHeader[3] = { 27 + RecordSize, 1, 5 + PaddingSize };
        Record.Append(reinterpret_cast<const uint8*>(RecordHeader), 12);
        Record.Add(static_cast<uint8>(NameLength));
        Record.Append(reinterpret_cast<const uint8*>(PaddingName), NameLength);
        Record.Add('R');
        Record.Append(reinterpret_cast<const uint8*>(&PaddingSize), 4);

        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Big);
            const uint32 Rest = static_cast<uint32>(Scene.Size() - 27);
            TEST_EXPECT(Handle && Handle->Write(Scene.Data(), 27) == 27 && Handle->Write(Record.Data(), static_cast<uint32>(Record.Size())) == Record.Size());
            TEST_EXPECT(Handle && Handle->Truncate(Handle->Tell() + PaddingSize) && Handle->SeekFromStart(Handle->Size()));
            TEST_EXPECT(Handle && Handle->Write(Scene.Data() + 27, Rest) == static_cast<int32>(Rest));
        }

        FFBXImporter Importer;
        FImportScene Imported;
        FString      Error;
        TEST_EXPECT(FPlatformFile::OpenForRead(Big)->Size() > (int64(3) << 30));
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Big), EMeshImportFlags::None, Imported, Error));
        TEST_EXPECT(Imported.Meshes.Size() == 2 && Imported.Nodes.Size() == 3 && Imported.Meshes[0].Indices.Size() + Imported.Meshes[1].Indices.Size() > 36);
        File::DeleteDirectoryTree(Root);
    }

    TEST_END();
}
