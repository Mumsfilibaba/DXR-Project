#include "FBXImporterTests.h"

#include <AssetCore/ImportScene.h>
#include <AssetCore/ModelImporters/FBXImporter.h>
#include <AssetCore/TextureAsset.h>
#include <AssetCore/TextureAssetFactory.h>
#include <Core/Image/PngWriter.h>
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

// Whether a node's mesh, placed in the world, has exactly the vertices Expected lists as [x, y, z] arrays, in any order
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

        return true;
    }

    return false;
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
        FPngWriter Writer;
        TEST_EXPECT(Writer.WriteToFile(Root + TEXT("/blender_pbr.fbm/TexturedBase.png"), FImageView(Pixels.Data(), 4, 4)));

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
        FPngWriter Writer;
        TEST_EXPECT(Writer.WriteToFile(Root + TEXT("/maps/deep/STONE.png"), FImageView(Pixels.Data(), 4, 4)));
        TEST_EXPECT(Writer.WriteToFile(Root + TEXT("/elsewhere/placed.png"), FImageView(Pixels.Data(), 4, 4)));
        TEST_EXPECT(Writer.WriteToFile(Root + TEXT("/other/farther/away/Stone.png"), FImageView(Pixels.Data(), 4, 4)));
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
        FString      Error;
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
        TFileRef<IPlatformFile> Source = FPlatformFile::OpenForRead(Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/FBX/blender_shared.fbx"));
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
