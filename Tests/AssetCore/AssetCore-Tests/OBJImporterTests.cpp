#include "OBJImporterTests.h"

#include <AssetCore/ModelImporters/OBJImporter.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/TestMacros.h"

#include <cmath>

static bool WriteText(const FString& Filename, const FString& Text)
{
    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
    return FileHandle && File::WriteTextFile(FileHandle.Get(), Text);
}

// Whether a material's slot holds the texture of an image file, by its name without its extension
static bool HasImage(const FImportScene& Scene, const FImportMaterial& Material, EMaterialTexture::Type Slot, const FString& Image)
{
    const int32 Texture = Material.Textures[Slot];
    return Texture >= 0 && File::ExtractFilenameWithoutExtension(Scene.Textures[Texture].SourcePath) == Image;
}

static bool IsNearValue(float Value, const FJsonValue& Expected)
{
    return Math::Abs(Value - static_cast<float>(Expected.GetDoubleOr(-100.0))) < 1.0e-4f;
}

static bool IsNearColor(const FVector3& Value, const FJsonValue& Expected)
{
    return Expected.IsArray() && Expected.Num() >= 3 && Math::Abs(Value.X - static_cast<float>(Expected[0].GetDoubleOr(-100.0))) < 1.0e-4f &&
           Math::Abs(Value.Y - static_cast<float>(Expected[1].GetDoubleOr(-100.0))) < 1.0e-4f && Math::Abs(Value.Z - static_cast<float>(Expected[2].GetDoubleOr(-100.0))) < 1.0e-4f;
}

// A scalar Blender reads as a value, which the material holds without a texture, or as an image, which the slot holds at a factor of 1
static bool MatchesScalar(const FImportScene& Scene, const FImportMaterial& Material, EMaterialTexture::Type Slot, float Factor, const FJsonValue& Expected)
{
    const FJsonValue* Image = Expected.IsObject() ? Expected.Find(TEXT("image")) : nullptr;
    return Image ? HasImage(Scene, Material, Slot, Image->GetStringOr(TEXT(""))) && Factor == 1.0f : Material.Textures[Slot] < 0 && IsNearValue(Factor, Expected);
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

    TEST_SECTION(TEXT("A bump map that's a height map, and a disp map, name the multiplier the import doesn't apply"));
    {
        const FString Textures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/OBJ/images/");
        TEST_EXPECT(WriteText(Root + TEXT("/heights.obj"), TEXT("mtllib heights.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl Bump\nf 1 2 3\nusemtl Plain\nf 1 2 3\nusemtl Disp\nf 1 2 3\n")));
        TEST_EXPECT(WriteText(Root + TEXT("/heights.mtl"), FString(TEXT("newmtl Bump\nbump -bm 0.5 ")) + Textures + TEXT("grey_bump.png\nnewmtl Plain\nbump ") + Textures +
                                                           TEXT("grey_bump.png\nnewmtl Disp\ndisp -bm 2 ") + Textures + TEXT("grey_bump.png\n")));
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/heights.obj")), EMeshImportFlags::None, Scene, Error) && Scene.Materials.Size() == 3);
        for (const FImportMaterial& Material : Scene.Materials)
        {
            TEST_EXPECT(Material.Textures[EMaterialTexture::Height] == 0 && Material.Textures[EMaterialTexture::Normal] < 0);
        }

        TEST_EXPECT(Scene.Warnings.Size() == 2 && Scene.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("'Bump''s bump map is a height map, whose -bm of 0.5 isn't applied")); }) &&
                    Scene.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("'Disp' sets -bm, which the import doesn't read")); }));
    }

    TEST_SECTION(TEXT("A smoothing group reaches across the file's objects and groups, so an edge they share has one normal"));
    {
        // The fold above with a face in each group; the third face is of the same group but off the edge, and keeps its own normal
        TEST_EXPECT(WriteText(Root + TEXT("/groups.obj"), TEXT("v 1 0 0\nv 0 0 0\nv 0 1 0\nv 0 0 1\nv 5 0 0\nv 6 0 0\nv 5 1 0\ns 1\ng left\nf 1 3 2\ng right\nf 2 3 4\ng apart\nf 5 6 7\n")));
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/groups.obj")), EMeshImportFlags::None, Scene, Error) && Scene.Meshes.Size() == 3);
        if (Scene.Meshes.Size() == 3)
        {
            const auto FindNormal = [](const FMeshData& Mesh, const FVector3& Position)
            {
                for (const FSourceVertex& Vertex : Mesh.Vertices)
                {
                    if (Vertex.Position == Position)
                    {
                        return Vertex.Normal;
                    }
                }

                return FVector3(0.0f, 0.0f, 0.0f);
            };

            const float    Half = 1.0f / std::sqrt(2.0f);
            const FVector3 Edge(Half, 0.0f, Half);
            for (const FVector3& Point : { FVector3(0.0f, 0.0f, 0.0f), FVector3(0.0f, 1.0f, 0.0f) })
            {
                TEST_EXPECT((FindNormal(Scene.Meshes[0], Point) - Edge).GetLength() < 1.0e-5f && FindNormal(Scene.Meshes[0], Point) == FindNormal(Scene.Meshes[1], Point));
            }

            TEST_EXPECT(FindNormal(Scene.Meshes[2], FVector3(5.0f, 0.0f, 0.0f)) == FVector3(0.0f, 0.0f, 1.0f));
        }
    }

    TEST_SECTION(TEXT("A quad splits along its shorter diagonal, from its second corner when the two are as long, and a larger face keeps every corner"));
    {
        // The first quad's 1-3 diagonal is shorter, the second's 0-2, and the third is a square, whose diagonals are as long
        TEST_EXPECT(WriteText(Root + TEXT("/quads.obj"), TEXT("v 0 0 0\nv 4 0 0\nv 5 1 0\nv 1 1 0\nv 1 0 0\nv 2 0 0\nv 1 4 0\nv 0 4 0\nv 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\n")
                                                               TEXT("vn 0 0 1\ng skew\nf 1//1 2//1 3//1 4//1\ng tall\nf 5//1 6//1 7//1 8//1\ng square\nf 9//1 10//1 11//1 12//1\n")));
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/quads.obj")), EMeshImportFlags::None, Scene, Error) && Scene.Meshes.Size() == 3);
        for (int32 Mesh = 0; Mesh < Scene.Meshes.Size(); ++Mesh)
        {
            // Welded in corner order, the corners are vertices 0 to 3, so the indices name the split
            const TArray<uint32>& Indices = Scene.Meshes[Mesh].Indices;
            const bool bAlong02 = Indices.Size() == 6 && Indices[0] == 0 && Indices[1] == 1 && Indices[2] == 2 && Indices[3] == 0 && Indices[4] == 2 && Indices[5] == 3;
            const bool bAlong13 = Indices.Size() == 6 && Indices[0] == 0 && Indices[1] == 1 && Indices[2] == 2 && Indices[3] == 1 && Indices[4] == 3 && Indices[5] == 2;
            TEST_EXPECT(Scene.Meshes[Mesh].Name == TEXT("skew") ? bAlong13 : Scene.Meshes[Mesh].Name == TEXT("tall") ? bAlong02 : bAlong13);
        }

        // A dart whose 1-3 diagonal is far the shorter but runs outside it, wound both ways
        for (const CHAR_T* Face : { TEXT("f 1 2 3 4\n"), TEXT("f 4 3 2 1\n") })
        {
            FImportScene Dart;
            TEST_EXPECT(WriteText(Root + TEXT("/dart.obj"), FString(TEXT("v 0 10 0\nv -1 0 0\nv 0 1 0\nv 1 0 0\n")) + Face));
            TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/dart.obj")), EMeshImportFlags::None, Dart, Error) && Dart.Meshes.Size() == 1);
            float Area = 0.0f;
            for (int32 Index = 0; Dart.Meshes.Size() == 1 && Index + 2 < Dart.Meshes[0].Indices.Size(); Index += 3)
            {
                const TArray<FSourceVertex>& Vertices = Dart.Meshes[0].Vertices;
                const TArray<uint32>&        Indices  = Dart.Meshes[0].Indices;
                Area += (Vertices[Indices[Index + 1]].Position - Vertices[Indices[Index]].Position).CrossProduct(Vertices[Indices[Index + 2]].Position - Vertices[Indices[Index]].Position).GetLength() * 0.5f;
            }

            TEST_EXPECT(Math::Abs(Area - 9.0f) < 1.0e-4f);
        }

        TEST_EXPECT(WriteText(Root + TEXT("/pentagon.obj"), TEXT("v 12 2 0\nv 10 1.5 0\nv 9.5 0 0\nv 10 -1.5 0\nv 12 -2 0\nvn 0 0 1\nf 1//1 2//1 3//1 4//1 5//1\n")));
        FImportScene Pentagon;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/pentagon.obj")), EMeshImportFlags::None, Pentagon, Error) && Pentagon.Meshes.Size() == 1);
        TEST_EXPECT(Pentagon.Meshes.Size() == 1 && Pentagon.Meshes[0].Indices.Size() == 9 && Pentagon.Meshes[0].Vertices.Size() == 5);
    }

    TEST_SECTION(TEXT("Every library an mtllib names is read, one whose name has spaces too, a name no library gives is warned of, and MTL statements ignore case"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/libraries/my lib.mtl"), TEXT("newmtl Spaced\nKd 1 0 0\n")));
        TEST_EXPECT(WriteText(Root + TEXT("/libraries/a.mtl"), TEXT("newmtl First\nKd 0 1 0\nMAP_NS rough.png\n")));
        TEST_EXPECT(WriteText(Root + TEXT("/libraries/b.mtl"), TEXT("newmtl Second\nkd 0 0 1\n")));
        TEST_EXPECT(WriteText(Root + TEXT("/libraries/model.obj"), TEXT("mtllib my lib.mtl\nmtllib a.mtl b.mtl gone.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\n")
                                                                     TEXT("usemtl Second\nf 1 2 3\nusemtl Missing\nf 1 2 3\n")));
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/libraries/model.obj")), EMeshImportFlags::None, Scene, Error));
        TEST_EXPECT(Scene.Materials.Size() == 3 && Scene.Materials[0].Name == TEXT("Spaced") && Scene.Materials[1].Name == TEXT("First") && Scene.Materials[2].Name == TEXT("Second"));
        TEST_EXPECT(Scene.Materials.Size() == 3 && Scene.Materials[2].Diffuse == FVector3(0.0f, 0.0f, 1.0f) && Scene.Materials[1].Textures[EMaterialTexture::Roughness] >= 0);
        TEST_EXPECT(Scene.Nodes.Size() == 1 && Scene.Nodes[0].Materials.Size() == 1 && Scene.Nodes[0].Materials[0] == 2 && Scene.Meshes[0].SubMeshes.Size() == 2);
        TEST_EXPECT(Scene.Meshes.Size() == 1 && Scene.Meshes[0].SubMeshes.Size() == 2 && Scene.Meshes[0].SubMeshes[1].MaterialIndex == -1);

        bool bMissing = false;
        bool bGone    = false;
        for (const FString& Warning : Scene.Warnings)
        {
            bMissing = bMissing || Warning.Contains(TEXT("uses materials its libraries don't give, so their faces have none: 'Missing'"));
            bGone    = bGone || Warning.Contains(TEXT("names the material library 'gone.mtl', which isn't there"));
        }

        TEST_EXPECT(bMissing && bGone);
    }

    TEST_SECTION(TEXT("Names with a # in them are found whole, as 3ds Max's materials are, and by what's before it where that's a comment; a bad statement leaves the rest of its library"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/names/my lib.mtl"), TEXT("newmtl Material #1\nKd 1 0 0\nmap_Kd wood #2.png\nnewmtl Material #2\nKd 0 1\nPr 0.25\nmap_Kd stone.png # the wall\n")
                                                              TEXT("newmtl Wood\nnewmtl Metal # shiny\nmap_Kd gone.png # lost\n")));
        TEST_EXPECT(WriteText(Root + TEXT("/names/wood #2.png"), TEXT("not decoded here")) && WriteText(Root + TEXT("/names/stone.png"), TEXT("not decoded here")));
        TEST_EXPECT(WriteText(Root + TEXT("/names/model.obj"), TEXT("mtllib my lib.mtl # all of them\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl Material #2\nf 1 2 3\nusemtl Material #1\nf 1 2 3\n")
                                                                TEXT("usemtl Wood # the door\nf 1 2 3\nusemtl Metal\nf 1 2 3\nusemtl Material #3\nf 1 2 3\n")));
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/names/model.obj")), EMeshImportFlags::None, Scene, Error) && Scene.Materials.Size() == 4 && Scene.Nodes.Size() == 1);
        if (Scene.Materials.Size() == 4 && Scene.Nodes.Size() == 1)
        {
            const TArray<int32>& Slots = Scene.Nodes[0].Materials;
            TEST_EXPECT(Slots.Size() == 4 && Slots[0] == 1 && Slots[1] == 0 && Slots[2] == 2 && Slots[3] == 3 && Scene.Materials[1].Roughness == 0.25f);
            const auto IsTexture = [&Scene, &Root](int32 Material, const CHAR_T* Name)
            {
                const int32 Texture = Scene.Materials[Material].Textures[EMaterialTexture::Diffuse];
                return Texture >= 0 && Scene.Textures[Texture].SourcePath == Root + TEXT("/names/") + Name;
            };

            // One found neither way keeps the name the library gives
            TEST_EXPECT(IsTexture(0, TEXT("wood #2.png")) && IsTexture(1, TEXT("stone.png")) && IsTexture(3, TEXT("gone.png # lost")));
        }

        const auto Said = [&Scene](const CHAR_T* Part)
        {
            return Scene.Warnings.ContainsWithPredicate([Part](const FString& Warning) { return Warning.Contains(Part); });
        };

        TEST_EXPECT(Said(TEXT("so their faces have none: 'Material #3'")) && Said(TEXT("/names/my lib.mtl': line 5: 'Kd' needs one or three numbers, so it's left out")));
        TEST_EXPECT(!Said(TEXT("which isn't there")));
    }

    TEST_SECTION(TEXT("A file named without a folder finds its library and textures beside it"));
    {
        const FString Object  = File::MakeAbsolute(TEXT("OBJImporterTests.Bare.obj"));
        const FString Library = File::MakeAbsolute(TEXT("OBJImporterTests.Bare.mtl"));
        TEST_EXPECT(WriteText(Object, TEXT("mtllib OBJImporterTests.Bare.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl a\nf 1 2 3\n")) && WriteText(Library, TEXT("newmtl a\nmap_Kd wood.png\n")));
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(TEXT("OBJImporterTests.Bare.obj")), EMeshImportFlags::None, Scene, Error));
        TEST_EXPECT(Scene.Textures.Size() == 1 && Scene.Textures[0].SourcePath == TEXT("wood.png"));
        FPlatformFile::DeleteFile(*Object);
        FPlatformFile::DeleteFile(*Library);
    }

    TEST_SECTION(TEXT("A file that can't be read is refused naming its line"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/broken.obj"), TEXT("v 0 0 0\nv 1 0 0\nf 1 2 0\n")));
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(!Importer.ImportFromFile(FStringView(Root + TEXT("/broken.obj")), EMeshImportFlags::None, Scene, Error) && Error.Contains(TEXT("line 3: '0' isn't a corner")));
    }

    TEST_SECTION(TEXT("A library's textures are found beside it, an absolute path that isn't there by its name beside it, and -imfchan picks a map's channel"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/Nested/materials/lib.mtl"), TEXT("newmtl Near\nmap_Kd wood.png\nmap_d -imfchan g mask.png\n")
                                                                         TEXT("newmtl Far\nmap_Kd C:/Somewhere/Else/stone.png\nmap_d -imfchan m stone.png\n")));
        TEST_EXPECT(WriteText(Root + TEXT("/Nested/materials/stone.png"), TEXT("not decoded here")));
        TEST_EXPECT(WriteText(Root + TEXT("/Nested/model.obj"), TEXT("mtllib materials/lib.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl Near\nf 1 2 3\nusemtl Far\nf 1 2 3\n")));
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Nested/model.obj")), EMeshImportFlags::None, Scene, Error) && Scene.Materials.Size() == 2);
        if (Scene.Materials.Size() == 2)
        {
            const FImportMaterial& Near = Scene.Materials[0];
            const FImportMaterial& Far  = Scene.Materials[1];
            TEST_EXPECT(Scene.Textures[Near.Textures[EMaterialTexture::Diffuse]].SourcePath == Root + TEXT("/Nested/materials/wood.png"));
            TEST_EXPECT(Near.Routes[EMaterialScalar::Opacity].Texture == EMaterialTexture::AlphaMask && Near.Routes[EMaterialScalar::Opacity].Channel == ETextureChannel::G);
            TEST_EXPECT(Scene.Textures[Far.Textures[EMaterialTexture::Diffuse]].SourcePath == Root + TEXT("/Nested/materials/stone.png"));
            TEST_EXPECT(Far.Routes[EMaterialScalar::Opacity].Texture == EMaterialTexture::Diffuse && Far.Routes[EMaterialScalar::Opacity].Channel == ETextureChannel::A);
        }

        bool bWarned = false;
        for (const FString& Warning : Scene.Warnings)
        {
            bWarned = bWarned || Warning.Contains(TEXT("names the texture 'C:/Somewhere/Else/stone.png', which isn't there, so the one beside it is used"));
        }

        TEST_EXPECT(bWarned);
    }

    TEST_SECTION(TEXT("MTL's classic statements and PBR extension, and Blender's own export, import as Blender reads them, but for what the importer reads that Blender doesn't"));
    {
        const FString Folder = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/OBJ/");
        FJsonValue    Expected;
        TEST_EXPECT(Json::LoadFromFile(Folder + TEXT("obj_materials.json"), Expected) && Expected.NumMembers() == 2);
        for (int32 File = 0; File < Expected.NumMembers(); ++File)
        {
            FImportScene Scene;
            FString      Error;
            TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + Expected.GetMemberName(File)), EMeshImportFlags::Default, Scene, Error));
            const FJsonValue& Materials = Expected.GetMemberValue(File);
            for (int32 Index = 0; Index < Materials.NumMembers(); ++Index)
            {
                const FString&         Name     = Materials.GetMemberName(Index);
                const FJsonValue&      Reading  = Materials.GetMemberValue(Index);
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

                // A base colour map replaces Kd, as Blender reads it
                const FJsonValue& Base      = *Reading.Find(TEXT("Base Color"));
                const bool        bBase     = Base.IsObject() ? HasImage(Scene, *Material, EMaterialTexture::Diffuse, Base.Find(TEXT("image"))->GetStringOr(TEXT(""))) && Material->Diffuse == FVector3(1.0f, 1.0f, 1.0f)
                                                              : Material->Textures[EMaterialTexture::Diffuse] < 0 && IsNearColor(Material->Diffuse, Base);
                const bool        bRough    = MatchesScalar(Scene, *Material, EMaterialTexture::Roughness, Material->Roughness, *Reading.Find(TEXT("Roughness")));
                const bool        bMetal    = MatchesScalar(Scene, *Material, EMaterialTexture::Metallic, Material->Metallic, *Reading.Find(TEXT("Metallic")));
                const bool        bIor      = IsNearValue(Material->IndexOfRefraction, *Reading.Find(TEXT("IOR")));
                const FJsonValue& Emission  = *Reading.Find(TEXT("Emission Color"));
                const bool        bEmission = Emission.IsObject() ? HasImage(Scene, *Material, EMaterialTexture::Emissive, Emission.Find(TEXT("image"))->GetStringOr(TEXT("")))
                                            : Reading.Find(TEXT("Emission Strength"))->GetDoubleOr(0.0) == 0.0 ? Material->EmissiveColor == FVector3(0.0f, 0.0f, 0.0f) : IsNearColor(Material->EmissiveColor, Emission);

                // Blender reads no Tr, a separate map_d image's alpha rather than its red, no norm, no map_Ka and no disp, and a grey bump map as a normal map
                const FJsonValue& Alpha  = *Reading.Find(TEXT("Alpha"));
                const bool bAlpha = Name == TEXT("Transparent") ? Math::Abs(Material->Opacity - 0.75f) < 1.0e-6f
                                  : Alpha.IsObject() ? HasImage(Scene, *Material, EMaterialTexture::AlphaMask, Alpha.Find(TEXT("image"))->GetStringOr(TEXT(""))) &&
                                                       Material->Routes[EMaterialScalar::Opacity].Texture == EMaterialTexture::AlphaMask && Material->Routes[EMaterialScalar::Opacity].Channel == ETextureChannel::R
                                                     : IsNearValue(Material->Opacity, Alpha);
                const FJsonValue* Normal  = Reading.Find(TEXT("Normal"));
                const bool bNormal = Name == TEXT("Extension") ? HasImage(Scene, *Material, EMaterialTexture::Normal, TEXT("normal_map")) && Material->NormalScale == 1.0f
                                   : Name == TEXT("Bumpy") ? Material->Textures[EMaterialTexture::Normal] < 0 && HasImage(Scene, *Material, EMaterialTexture::Height, TEXT("grey_bump")) &&
                                                             HasImage(Scene, *Material, EMaterialTexture::AmbientOcclusion, TEXT("ambient"))
                                   : Name == TEXT("Displaced") ? HasImage(Scene, *Material, EMaterialTexture::Height, TEXT("height"))
                                   : Normal ? HasImage(Scene, *Material, EMaterialTexture::Normal, Normal->Find(TEXT("image"))->GetStringOr(TEXT(""))) &&
                                              Math::Abs(Material->NormalScale - static_cast<float>(Normal->Find(TEXT("strength"))->GetDoubleOr(-1.0))) < 1.0e-6f
                                   : Material->Textures[EMaterialTexture::Normal] < 0;

                const bool bMatches = bBase && bRough && bMetal && bIor && bEmission && bAlpha && bNormal;
                TEST_EXPECT(bMatches);
                if (!bMatches)
                {
                    LOG_ERROR("[OBJImporterTests]: %s's '%s' doesn't import as Blender reads it: base %d roughness %d metallic %d ior %d emission %d alpha %d normal %d",
                              *Expected.GetMemberName(File), *Name, bBase, bRough, bMetal, bIor, bEmission, bAlpha, bNormal);
                }
            }

            // Mapped's -s 2 3 and -o 0.5 0.25 scale and move the coordinates before v turns down: (1, 0) reads (2.5, 0.75)
            if (Expected.GetMemberName(File) == TEXT("classic.obj"))
            {
                bool bMoved = false;
                for (const FMeshData& Mesh : Scene.Meshes)
                {
                    for (const FSubMesh& SubMesh : Mesh.SubMeshes)
                    {
                        const FImportNode& Node = Scene.Nodes[0];
                        const bool bMapped = SubMesh.MaterialIndex >= 0 && Scene.Materials[Node.Materials[SubMesh.MaterialIndex]].Name == TEXT("Mapped");
                        for (uint32 Vertex = SubMesh.BaseVertex; bMapped && Vertex < SubMesh.BaseVertex + SubMesh.VertexCount; ++Vertex)
                        {
                            bMoved = bMoved || (Mesh.Vertices[Vertex].Position == FVector3(1.0f, 0.0f, 0.0f) && Mesh.Vertices[Vertex].TexCoord == FVector2(2.5f, 0.75f));
                        }
                    }
                }

                TEST_EXPECT(bMoved);
            }
        }

        // The Sponza convention reads Blender's Ka 1 1 1 as metalness, which is why classic Phong reads by default
        FImportScene Sponza;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("blender_materials.obj")), EMeshImportFlags::Default | EMeshImportFlags::OBJSponzaConvention, Sponza, Error));
        TEST_EXPECT(Sponza.Materials.Size() == 4 && Sponza.Materials[0].Metallic == 1.0f);
    }

    File::DeleteDirectoryTree(Root);

    TEST_END();
}
