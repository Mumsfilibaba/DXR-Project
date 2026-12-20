#include "Core/Math/Math.h"
#include "Core/Containers/Map.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Filesystem/File.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Misc/OutputDeviceManager.h"
#include "AssetCore/VertexWelder.h"
#include "AssetCore/ModelImporters/OBJImporter.h"
#include "SourceFormats/OBJ.h"

// A file's bytes, or false where it can't be read
static bool ReadBytes(const FString& Filename, TArray64<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
    return FileHandle && File::ReadFile(FileHandle.Get(), OutBytes);
}

// A quad's two triangles split along its shorter diagonal, the one from its second corner where the two are as long. The lengths are
// compared in doubles from the corners' float positions, which is exact for them, so the split doesn't depend on how floats round
static void SplitQuad(const FOBJModel& Model, const FOBJCorner* Corners, int32 (&OutCorners)[6])
{
    double Points[4][3];
    for (int32 Corner = 0; Corner < 4; ++Corner)
    {
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Points[Corner][Axis] = static_cast<double>(static_cast<float>(Model.Positions[Corners[Corner].Position * 3 + Axis]));
        }
    }

    double Length02 = 0.0;
    double Length13 = 0.0;
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        Length02 += (Points[2][Axis] - Points[0][Axis]) * (Points[2][Axis] - Points[0][Axis]);
        Length13 += (Points[3][Axis] - Points[1][Axis]) * (Points[3][Axis] - Points[1][Axis]);
    }

    const int32 Along02[6] = { 0, 1, 2, 0, 2, 3 };
    const int32 Along13[6] = { 0, 1, 3, 1, 2, 3 };
    for (int32 Index = 0; Index < 6; ++Index)
    {
        OutCorners[Index] = Length02 < Length13 ? Along02[Index] : Along13[Index];
    }
}

// What the file has that the import leaves out, counted in one warning, or empty
static FString ListLeftOut(const FString& Filename, const FOBJModel& Model)
{
    FString Text;
    const auto Add = [&](int32 Count, const CHAR_T* What)
    {
        if (Count > 0)
        {
            Text += FString::Printf(TEXT("%s%d %s"), Text.IsEmpty() ? TEXT("") : TEXT(", "), Count, What);
        }
    };

    Add(Model.NumShortFaces, TEXT("faces of fewer than three corners"));
    Add(Model.NumLines, TEXT("lines"));
    Add(Model.NumPoints, TEXT("points"));
    Add(Model.NumFreeForm, TEXT("free-form curve and surface statements"));
    return Text.IsEmpty() ? Text : FString::Printf(TEXT("'%s' has %s, which are left out"), *Filename, *Text);
}

bool FOBJImporter::ImportFromFile(const FStringView& InFilename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError)
{
    TRACE_SCOPE(TEXT("OBJ: import"));
    const FString Filename            = FString(InFilename);
    const FString Directory           = File::GetDirectoryOf(Filename);
    const FString FilenameWithoutPath = File::ExtractFilenameWithoutExtension(Filename);

    TArray64<uint8> Bytes;
    if (!ReadBytes(Filename, Bytes))
    {
        OutError = FString::Printf(TEXT("'%s' can't be opened"), *Filename);
        return false;
    }

    FOBJModel Model;
    FString   Error;
    if (!OBJ::Read(reinterpret_cast<const ANSICHAR*>(Bytes.Data()), Bytes.Size(), Model, Error))
    {
        OutError = FString::Printf(TEXT("'%s' can't be read: %s"), *Filename, *Error);
        return false;
    }

    // Normal maps are green-down unless Blender wrote the file, which its first comment says, as it renders them green-up alone
    static constexpr ANSICHAR BlenderComment[] = "# Blender";
    const bool bBlender = Bytes.Size() >= static_cast<int64>(sizeof(BlenderComment) - 1) && Memory::Memcmp(Bytes.Data(), BlenderComment, sizeof(BlenderComment) - 1) == 0;
    Bytes.Clear();

    FImportScene Scene;
    for (const FString& Warning : Model.Warnings)
    {
        Scene.Warnings.Add(FString::Printf(TEXT("'%s': %s"), *Filename, *Warning));
    }

    const FString LeftOut = ListLeftOut(Filename, Model);
    if (!LeftOut.IsEmpty())
    {
        Scene.Warnings.Add(LeftOut);
    }

    // Each mtllib names one file, or several split at spaces; every one found is read, its materials after the ones before it
    TArray<FOBJMaterial> Materials;
    TArray<FString>      LoadedLibraries;
    for (const FString& Statement : Model.MaterialLibraries)
    {
        TArray<FString> Files;
        if (FPlatformFile::IsFile(*File::CombinePath(Directory, Statement)))
        {
            Files.Add(Statement);
        }
        else
        {
            OBJ::SplitLibraries(Statement, Files);
        }

        for (const FString& Library : Files)
        {
            const FString Path = File::CombinePath(Directory, Library);
            if (LoadedLibraries.Contains(Path))
            {
                continue;
            }

            TArray64<uint8>      Text;
            TArray<FOBJMaterial> Read;
            TArray<FString>      Warnings;
            if (!ReadBytes(Path, Text))
            {
                Scene.Warnings.Add(FString::Printf(TEXT("'%s' names the material library '%s', which isn't there"), *Filename, *Library));
                continue;
            }

            if (!OBJ::ReadMaterials(reinterpret_cast<const ANSICHAR*>(Text.Data()), Text.Size(), Read, Warnings, Error))
            {
                Scene.Warnings.Add(FString::Printf(TEXT("'%s' can't be read, so its materials are left out: %s"), *Path, *Error));
                continue;
            }

            for (const FString& Warning : Warnings)
            {
                Scene.Warnings.Add(FString::Printf(TEXT("'%s': %s"), *Path, *Warning));
            }

            LoadedLibraries.Add(Path);
            for (FOBJMaterial& Material : Read)
            {
                Materials.Add(::Move(Material));
            }
        }
    }

    // A texture's path is beside the OBJ file
    TMap<FString, int32> TextureIndices;
    const auto AddTexture = [&](const FOBJTextureMap* Map) -> int32
    {
        if (!Map || Map->Path.IsEmpty())
        {
            return -1;
        }

        FString TexturePath = Directory + '/' + Map->Path;
        TexturePath.ReplaceAll('\\', '/');
        if (const int32* ExistingIndex = TextureIndices.Find(TexturePath))
        {
            return *ExistingIndex;
        }

        const int32 TextureIndex = Scene.Textures.Size();
        Scene.Textures.Emplace().SourcePath = TexturePath;
        TextureIndices.Add(TexturePath, TextureIndex);
        return TextureIndex;
    };

    // The maps' slots as the Sponza convention has them: map_Ka metalness and map_Ns roughness
    struct FMapSlot
    {
        EMaterialTexture::Type Slot;
        const CHAR_T*          Statement;
    };

    static const FMapSlot MapSlots[] =
    {
        { EMaterialTexture::Metallic, TEXT("map_ka") }, { EMaterialTexture::Diffuse, TEXT("map_kd") }, { EMaterialTexture::Roughness, TEXT("map_ns") },
        { EMaterialTexture::Normal, TEXT("bump") }, { EMaterialTexture::AlphaMask, TEXT("map_d") }, { EMaterialTexture::Emissive, TEXT("map_ke") },
        { EMaterialTexture::Height, TEXT("disp") },
    };

    // A material's name finds the first of that name
    TMap<FString, int32> MaterialsByName;
    for (int32 Index = 0; Index < Materials.Size(); ++Index)
    {
        const FOBJMaterial& Mat          = Materials[Index];
        FImportMaterial&    MaterialData = Scene.Materials.Emplace();
        if (!MaterialsByName.Find(Mat.Name))
        {
            MaterialsByName.Add(Mat.Name, Index);
        }

        for (const FMapSlot& MapSlot : MapSlots)
        {
            const FOBJTextureMap* Map = Mat.FindMap(MapSlot.Statement);
            MaterialData.Textures[MapSlot.Slot] = AddTexture(Map);

            // A map's -clamp on clamps it both ways
            const EMaterialTextureWrap Wrap = Map && Map->bClamp ? EMaterialTextureWrap::Clamp : EMaterialTextureWrap::Repeat;
            if (MaterialData.Textures[MapSlot.Slot] >= 0 && !ImportScenes::SetTextureWrap(MaterialData, MapSlot.Slot, Wrap, Wrap))
            {
                Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' wraps its textures in more than one way, which its one sampler can't, so it wraps them as its base colour does"), *Mat.Name));
            }
        }

        // Ke, or white under an emissive map that has none, as Blender reads a map_Ke alone
        const FOBJColor Emission          = Mat.Emissive.GetValueOrDefault(FOBJColor());
        const bool      bEmissiveMapAlone = MaterialData.Textures[EMaterialTexture::Emissive] >= 0 && Emission.Red == 0.0 && Emission.Green == 0.0 && Emission.Blue == 0.0;
        MaterialData.EmissiveColor = bEmissiveMapAlone ? FVector3(1.0f, 1.0f, 1.0f) : FVector3(static_cast<float>(Emission.Red), static_cast<float>(Emission.Green), static_cast<float>(Emission.Blue));

        MaterialData.Routes[EMaterialScalar::Roughness] = FMaterialSourceRoute(EMaterialTexture::Roughness, ETextureChannel::R);
        MaterialData.Routes[EMaterialScalar::Metallic]  = FMaterialSourceRoute(EMaterialTexture::Metallic, ETextureChannel::R);

        // d, or else 1 - Tr, and map_d blend; the blend mode decides whether a map's material is a mask. A map_d that's the base colour's
        // image is its alpha, and one of its own its red, as a grayscale mask is. Ni is the index of refraction
        if (MaterialData.Textures[EMaterialTexture::AlphaMask] >= 0 && MaterialData.Textures[EMaterialTexture::AlphaMask] == MaterialData.Textures[EMaterialTexture::Diffuse])
        {
            MaterialData.Textures[EMaterialTexture::AlphaMask] = -1;
            MaterialData.Routes[EMaterialScalar::Opacity]      = FMaterialSourceRoute(EMaterialTexture::Diffuse, ETextureChannel::A);
        }
        else if (MaterialData.Textures[EMaterialTexture::AlphaMask] >= 0)
        {
            MaterialData.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute(EMaterialTexture::AlphaMask, ETextureChannel::R);
        }

        const float Dissolve = Mat.Dissolve.HasValue() ? static_cast<float>(Mat.Dissolve.GetValue())
                             : Mat.Transparency.HasValue() ? 1.0f - static_cast<float>(Mat.Transparency.GetValue()) : 1.0f;
        MaterialData.Opacity     = Math::Clamp(Dissolve, 0.0f, 1.0f);
        MaterialData.bAlphaBlend = MaterialData.Opacity < 1.0f || Mat.FindMap(TEXT("map_d")) != nullptr;

        // A missing Ni is 1, and a missing Kd black, or 0.6 grey under a map_Kd, as tinyobjloader read them
        const float IndexOfRefraction = static_cast<float>(Mat.IndexOfRefraction.GetValueOrDefault(1.0));
        MaterialData.IndexOfRefraction = IndexOfRefraction > 0.0f ? IndexOfRefraction : 1.5f;

        const double    Missing = Mat.FindMap(TEXT("map_kd")) ? static_cast<double>(0.6f) : 0.0;
        const FOBJColor Diffuse = Mat.Diffuse.GetValueOrDefault(FOBJColor{ Missing, Missing, Missing });
        MaterialData.Diffuse       = FVector3(static_cast<float>(Diffuse.Red), static_cast<float>(Diffuse.Green), static_cast<float>(Diffuse.Blue));
        MaterialData.Metallic      = static_cast<float>(Mat.Ambient.GetValueOrDefault(FOBJColor()).Red);
        MaterialData.AmbientFactor = 1.0f;
        MaterialData.Roughness     = 1.0f;
        MaterialData.MaterialFlags = bBlender ? EMaterialFlags::NormalMapPositiveY : EMaterialFlags::None;
        MaterialData.Name          = Mat.Name.IsEmpty() ? FString::Printf(TEXT("%s_material_%d"), *FilenameWithoutPath, Index) : Mat.Name;
    }

    // Each usemtl name's material, or none for a name no library gives
    TArray<int32>   FaceMaterials;
    TArray<FString> UnknownMaterials;
    for (const FString& Name : Model.MaterialNames)
    {
        const int32* Found = MaterialsByName.Find(Name);
        FaceMaterials.Add(Found ? *Found : -1);
        if (!Found)
        {
            UnknownMaterials.Add(FString::Printf(TEXT("'%s'"), *Name));
        }
    }

    if (!UnknownMaterials.IsEmpty())
    {
        FString List;
        for (int32 Index = 0; Index < UnknownMaterials.Size(); ++Index)
        {
            List += FString::Printf(TEXT("%s%s"), Index > 0 ? TEXT(", ") : TEXT(""), *UnknownMaterials[Index]);
        }

        Scene.Warnings.Add(FString::Printf(TEXT("'%s' uses materials its libraries don't give, so their faces have none: %s"), *Filename, *List));
    }

    // A file has colours when a point's isn't white; Blender writes them sRGB-encoded, as it reads them
    bool bHasColors = false;
    for (int32 Component = 0; Component < Model.Colors.Size() && !bHasColors; ++Component)
    {
        bHasColors = Model.Colors[Component] != 1.0f;
    }

    const auto GetPosition = [&](int32 Point)
    {
        return FVector3(static_cast<float>(Model.Positions[Point * 3]), static_cast<float>(Model.Positions[Point * 3 + 1]), static_cast<float>(Model.Positions[Point * 3 + 2]));
    };

    // Every object and group becomes a node with an identity transform, placing its own mesh; each face is triangles, a quad split along its
    // shorter diagonal and a larger face clipped in its plane
    FVertexWelder      Welder;
    TArray<FOBJCorner> Triangles;
    TArray<int32>      TriangleFaces;
    TArray<int32>      FacePoints;
    TArray<int32>      Clipped;
    for (int32 ShapeIndex = 0; ShapeIndex < Model.Shapes.Size(); ++ShapeIndex)
    {
        const FOBJShape& Shape = Model.Shapes[ShapeIndex];
        Triangles.Clear();
        TriangleFaces.Clear();
        for (int32 Face = Shape.FirstFace; Face < Shape.FirstFace + Shape.NumFaces; ++Face)
        {
            const FOBJFace&   Polygon = Model.Faces[Face];
            const FOBJCorner* Corners = &Model.Corners[Polygon.FirstCorner];
            if (Polygon.NumCorners == 3)
            {
                Triangles.Append({ Corners[0], Corners[1], Corners[2] });
                TriangleFaces.Add(Face);
            }
            else if (Polygon.NumCorners == 4)
            {
                int32 Split[6];
                SplitQuad(Model, Corners, Split);
                for (int32 Corner = 0; Corner < 6; ++Corner)
                {
                    Triangles.Add(Corners[Split[Corner]]);
                }

                TriangleFaces.Append({ Face, Face });
            }
            else
            {
                FacePoints.Clear();
                Clipped.Clear();
                for (int32 Corner = 0; Corner < Polygon.NumCorners; ++Corner)
                {
                    FacePoints.Add(Corners[Corner].Position);
                }

                ImportScenes::TriangulatePolygon(Model.Positions, FacePoints.Data(), Polygon.NumCorners, Clipped);
                for (int32 Corner = 0; Corner < Clipped.Size(); ++Corner)
                {
                    Triangles.Add(Corners[Clipped[Corner]]);
                    if (Corner % 3 == 0)
                    {
                        TriangleFaces.Add(Face);
                    }
                }
            }
        }

        // Start a new mesh, whose submeshes pick their materials through the node's slots
        const int32 NumTriangles = TriangleFaces.Size();
        FMeshData   MeshData;
        FImportNode Node;
        MeshData.Indices.Reserve(NumTriangles * 3);
        MeshData.VertexAttributes |= bHasColors ? EMeshVertexAttributes::Color : EMeshVertexAttributes::None;
        Welder.Reset();

        // A corner without a normal of its own gets one from its face's smoothing group: the face's own in group 0, which is off, and in any
        // other the faces of that group around the same point, each weighted by its area
        TArray<FVector3>       FaceNormals;
        TMap<uint64, FVector3> SmoothNormals;
        bool bGenerated = false;
        for (int32 Corner = 0; Corner < Triangles.Size() && !bGenerated; ++Corner)
        {
            bGenerated = Triangles[Corner].Normal < 0;
        }

        for (int32 Triangle = 0; bGenerated && Triangle < NumTriangles; ++Triangle)
        {
            const FVector3 Corners[3] = { GetPosition(Triangles[Triangle * 3].Position), GetPosition(Triangles[Triangle * 3 + 1].Position), GetPosition(Triangles[Triangle * 3 + 2].Position) };
            const FVector3 Normal     = (Corners[1] - Corners[0]).CrossProduct(Corners[2] - Corners[0]);
            FaceNormals.Add(Normal);
            const uint32 Group = Model.Faces[TriangleFaces[Triangle]].SmoothingGroup;
            for (int32 Corner = 0; Group != 0 && Corner < 3; ++Corner)
            {
                const uint64 Key = (static_cast<uint64>(Group) << 32) | static_cast<uint32>(Triangles[Triangle * 3 + Corner].Position);
                SmoothNormals.FindOrAdd(Key) += Normal;
            }
        }

        const auto GetMaterial = [&](int32 Triangle)
        {
            const int32 Name = Model.Faces[TriangleFaces[Triangle]].Material;
            return Name >= 0 ? FaceMaterials[Name] : -1;
        };

        int32 Triangle = 0;
        while (Triangle < NumTriangles)
        {
            // A run of triangles of one material is a submesh
            const int32 MaterialID = GetMaterial(Triangle);
            FSubMesh    SubMesh;
            SubMesh.BaseVertex = MeshData.Vertices.Size();
            SubMesh.StartIndex = MeshData.Indices.Size();
            if (MaterialID >= 0)
            {
                SubMesh.MaterialIndex = Node.Materials.Find(MaterialID);
                if (SubMesh.MaterialIndex < 0)
                {
                    SubMesh.MaterialIndex = Node.Materials.Size();
                    Node.Materials.Add(MaterialID);
                }
            }

            for (; Triangle < NumTriangles && GetMaterial(Triangle) == MaterialID; ++Triangle)
            {
                const uint32 Group = Model.Faces[TriangleFaces[Triangle]].SmoothingGroup;
                for (int32 Corner = 0; Corner < 3; ++Corner)
                {
                    const FOBJCorner& Index = Triangles[Triangle * 3 + Corner];
                    FSourceVertex     Vertex;
                    Vertex.Position = GetPosition(Index.Position);
                    if (bHasColors)
                    {
                        const float* Color = &Model.Colors[Index.Position * 4];
                        Vertex.Color = FSourceVertex::MakeEncodedColor(Color[0], Color[1], Color[2], Color[3]);
                    }

                    if (Index.Normal >= 0)
                    {
                        Vertex.Normal = FVector3(static_cast<float>(Model.Normals[Index.Normal * 3]), static_cast<float>(Model.Normals[Index.Normal * 3 + 1]),
                                                 static_cast<float>(Model.Normals[Index.Normal * 3 + 2]));
                        Vertex.Normal.Normalize();
                    }
                    else
                    {
                        const FVector3* Smooth = Group != 0 ? SmoothNormals.Find((static_cast<uint64>(Group) << 32) | static_cast<uint32>(Index.Position)) : nullptr;
                        // A face of the same plane may have -0 or +0 (B15)
                        Vertex.Normal = FoldNegativeZero((Smooth ? *Smooth : FaceNormals[Triangle]).GetNormalized());
                    }

                    if (Index.TexCoord >= 0)
                    {
                        Vertex.TexCoord = FVector2(static_cast<float>(Model.TexCoords[Index.TexCoord * 3]), 1.0f - static_cast<float>(Model.TexCoords[Index.TexCoord * 3 + 1]));
                    }

                    MeshData.Indices.Add(Welder.Weld(MeshData.Vertices, Vertex));
                }
            }

            SubMesh.VertexCount = MeshData.Vertices.Size() - SubMesh.BaseVertex;
            SubMesh.IndexCount  = MeshData.Indices.Size() - SubMesh.StartIndex;
            MeshData.SubMeshes.Add(SubMesh);
        }

        // Mirrored as the flags ask, as the other importers mirror their meshes, before the tangents are made from them
        if ((Flags & EMeshImportFlags::ForceLeftHanded) != EMeshImportFlags::None)
        {
            MeshData.ReverseHandedness();
        }

        if ((Flags & EMeshImportFlags::InvertAxisX) != EMeshImportFlags::None)
        {
            MeshData.InvertAxisX();
        }

        MeshData.CalculateTangents();
        MeshData.Name = Shape.Name.IsEmpty() ? FString::Printf(TEXT("%s_%d"), *FilenameWithoutPath, ShapeIndex) : Shape.Name;
        Node.Name     = MeshData.Name;
        Node.Mesh     = Scene.Meshes.Size();
        Scene.Nodes.Add(::Move(Node));
        Scene.Meshes.Add(::Move(MeshData));
    }

    LOG_INFO("[FOBJImporter]: Loaded Model '%s' which contains %d models and %d materials", *Filename, Scene.Meshes.Size(), Scene.Materials.Size());
    OutScene = ::Move(Scene);
    return true;
}

bool FOBJImporter::MatchExtenstion(const FStringView& FileName)
{
    return FileName.EndsWith(TEXT(".obj"), EStringCaseType::NoCase);
}
