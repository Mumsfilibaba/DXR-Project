#include "Core/Math/Math.h"
#include "Core/Containers/Map.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/PlatformInterface/IPlatformFileSystem.h"
#include "Core/Filesystem/File.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Misc/OutputDeviceManager.h"
#include "AssetCore/VertexWelder.h"
#include "AssetCore/ModelImporters/OBJImporter.h"

#include <tiny_obj_loader.h>
#include <sstream>

// A file's UTF-8 text as tinyobj reads it, read a gigabyte at a time straight into the string, without a byte order mark
static bool ReadText(const FString& Filename, std::string& OutText)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
    const int64             Size       = FileHandle ? FileHandle->Size() : -1;
    if (Size < 0)
    {
        return false;
    }

    OutText.resize(static_cast<size_t>(Size));
    for (int64 Done = 0; Done < Size;)
    {
        const uint32 Count = static_cast<uint32>(Math::Min<int64>(Size - Done, int64(1) << 30));
        if (FileHandle->Read(reinterpret_cast<uint8*>(OutText.data()) + Done, Count) != static_cast<int32>(Count))
        {
            return false;
        }

        Done += Count;
    }

    if (OutText.size() >= 3 && static_cast<uint8>(OutText[0]) == 0xEF && static_cast<uint8>(OutText[1]) == 0xBB && static_cast<uint8>(OutText[2]) == 0xBF)
    {
        OutText.erase(0, 3);
    }

    return true;
}

class FOBJMaterialReader final : public tinyobj::MaterialReader
{
public:
    explicit FOBJMaterialReader(const FString& InDirectory)
        : Directory(InDirectory)
    {
    }

    virtual bool operator()(const std::string& MaterialFile, std::vector<tinyobj::material_t>* Materials, std::map<std::string, int>* MaterialMap, std::string* Warning, std::string* Error) override final
    {
        const FString Filename = File::CombinePath(Directory, StringCast<CHAR_T>(MaterialFile.c_str(), static_cast<int32>(MaterialFile.size())).ToString());

        std::string Text;
        if (!ReadText(Filename, Text))
        {
            if (Warning)
            {
                *Warning += "Material file [ " + MaterialFile + " ] not found\n";
            }

            return false;
        }

        std::istringstream Stream(::Move(Text));
        tinyobj::LoadMtl(MaterialMap, Materials, &Stream, Warning, Error);
        return true;
    }

private:
    FString Directory;
};

bool FOBJImporter::ImportFromFile(const FStringView& InFilename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError)
{
    TRACE_SCOPE(TEXT("OBJ: import"));
    // Load Scene File
    std::string                      Warning;
    std::string                      Error;
    std::vector<tinyobj::shape_t>    Shapes;
    std::vector<tinyobj::material_t> Materials;
    tinyobj::attrib_t                Attributes;

    // Extract just the name of the file
    const FString Filename            = FString(InFilename);
    const FString MTLFiledir          = File::GetDirectoryOf(Filename);
    const FString FilenameWithoutPath = File::ExtractFilenameWithoutExtension(Filename);

    // Load the OBJ file
    std::string Text;
    if (!ReadText(Filename, Text))
    {
        OutError = FString::Printf(TEXT("'%s' can't be opened"), *Filename);
        return false;
    }

    // Normal maps are green-down unless Blender wrote the file, which its first comment says, as it renders them green-up alone
    const bool bBlender = Text.rfind("# Blender", 0) == 0;
    std::istringstream TextStream(::Move(Text));
    FOBJMaterialReader MaterialReader(MTLFiledir);
    // Colours fall back to white for the points without them, so a file colouring only some keeps theirs
    if (!tinyobj::LoadObj(&Attributes, &Shapes, &Materials, &Warning, &Error, &TextStream, &MaterialReader, true, true))
    {
        OutError = FString::Printf(TEXT("'%s' can't be read: %s %s"), *Filename, StringCast<CHAR_T>(Error.c_str()).Get(), StringCast<CHAR_T>(Warning.c_str()).Get());
        return false;
    }

    if (!Warning.empty())
    {
        LOG_WARNING("[FOBJImporter]: Loaded '%s' with Warning: %s", *Filename, StringCast<CHAR_T>(Warning.c_str()).Get());
    }

    FImportScene         Scene;
    TMap<FString, int32> TextureIndices;

    const auto AddTexture = [&](const std::string& TexName) -> int32
    {
        if (TexName.empty())
        {
            return -1;
        }

        FString TexturePath = MTLFiledir + '/' + StringCast<CHAR_T>(TexName.c_str()).ToString();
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

    // Create all Materials in scene
    int32 SceneMaterialIndex = 0;
    for (tinyobj::material_t& Mat : Materials)
    {
        FImportMaterial& MaterialData = Scene.Materials.Emplace();
        MaterialData.Textures[EMaterialTexture::Metallic]  = AddTexture(Mat.ambient_texname);
        MaterialData.Textures[EMaterialTexture::Diffuse]   = AddTexture(Mat.diffuse_texname);
        MaterialData.Textures[EMaterialTexture::Roughness] = AddTexture(Mat.specular_highlight_texname);
        MaterialData.Textures[EMaterialTexture::Normal]    = AddTexture(Mat.bump_texname);
        MaterialData.Textures[EMaterialTexture::AlphaMask] = AddTexture(Mat.alpha_texname);
        MaterialData.Textures[EMaterialTexture::Emissive]  = AddTexture(Mat.emissive_texname);
        MaterialData.Textures[EMaterialTexture::Height]    = AddTexture(Mat.displacement_texname);

        // A map's -clamp on clamps it both ways
        struct FMapOption
        {
            EMaterialTexture::Type            Slot;
            const tinyobj::texture_option_t* Option;
        };

        const FMapOption Options[] =
        {
            { EMaterialTexture::Diffuse, &Mat.diffuse_texopt }, { EMaterialTexture::Normal, &Mat.bump_texopt }, { EMaterialTexture::AlphaMask, &Mat.alpha_texopt },
            { EMaterialTexture::Emissive, &Mat.emissive_texopt }, { EMaterialTexture::Height, &Mat.displacement_texopt }, { EMaterialTexture::Metallic, &Mat.ambient_texopt },
            { EMaterialTexture::Roughness, &Mat.specular_highlight_texopt },
        };

        for (const FMapOption& Option : Options)
        {
            const EMaterialTextureWrap Wrap = Option.Option->clamp ? EMaterialTextureWrap::Clamp : EMaterialTextureWrap::Repeat;
            if (MaterialData.Textures[Option.Slot] >= 0 && !ImportScenes::SetTextureWrap(MaterialData, Option.Slot, Wrap, Wrap))
            {
                Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' wraps its textures in more than one way, which its one sampler can't, so it wraps them as its base colour does"), StringCast<CHAR_T>(Mat.name.c_str()).Get()));
            }
        }

        // Ke, or white under an emissive map that has none, as Blender reads a map_Ke alone
        const bool bEmissiveMapAlone = MaterialData.Textures[EMaterialTexture::Emissive] >= 0 && Mat.emission[0] == 0.0f && Mat.emission[1] == 0.0f && Mat.emission[2] == 0.0f;
        MaterialData.EmissiveColor = bEmissiveMapAlone ? FVector3(1.0f, 1.0f, 1.0f) : FVector3(Mat.emission[0], Mat.emission[1], Mat.emission[2]);

        MaterialData.Routes[EMaterialScalar::Roughness] = FMaterialSourceRoute(EMaterialTexture::Roughness, ETextureChannel::R);
        MaterialData.Routes[EMaterialScalar::Metallic]  = FMaterialSourceRoute(EMaterialTexture::Metallic, ETextureChannel::R);

        // d, or 1 - Tr, and map_d blend; the blend mode decides whether a map's material is a mask. A map_d that's the base colour's image is
        // its alpha, and one of its own its red, as a grayscale mask is. Ni is the index of refraction
        if (MaterialData.Textures[EMaterialTexture::AlphaMask] >= 0 && MaterialData.Textures[EMaterialTexture::AlphaMask] == MaterialData.Textures[EMaterialTexture::Diffuse])
        {
            MaterialData.Textures[EMaterialTexture::AlphaMask] = -1;
            MaterialData.Routes[EMaterialScalar::Opacity]      = FMaterialSourceRoute(EMaterialTexture::Diffuse, ETextureChannel::A);
        }
        else if (MaterialData.Textures[EMaterialTexture::AlphaMask] >= 0)
        {
            MaterialData.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute(EMaterialTexture::AlphaMask, ETextureChannel::R);
        }

        MaterialData.Opacity           = Math::Clamp(static_cast<float>(Mat.dissolve), 0.0f, 1.0f);
        MaterialData.bAlphaBlend       = MaterialData.Opacity < 1.0f || Mat.alpha_texname.size() > 0;
        MaterialData.IndexOfRefraction = Mat.ior > 0.0f ? static_cast<float>(Mat.ior) : 1.5f;

        MaterialData.Diffuse       = FVector3(Mat.diffuse[0], Mat.diffuse[1], Mat.diffuse[2]);
        MaterialData.Metallic      = Mat.ambient[0];
        MaterialData.AmbientFactor = 1.0f;
        MaterialData.Roughness     = 1.0f;
        MaterialData.MaterialFlags = bBlender ? EMaterialFlags::NormalMapPositiveY : EMaterialFlags::None;

        if (Mat.name.empty())
        {
            MaterialData.Name = FString::Printf(TEXT("%s_material_%d"), *FilenameWithoutPath, SceneMaterialIndex);
        }
        else
        {
            MaterialData.Name = StringCast<CHAR_T>(Mat.name.c_str()).ToString();
        }

        SceneMaterialIndex++;
    }

    // A file has colours when a point's isn't white; Blender writes them sRGB-encoded, as it reads them
    bool bHasColors = false;
    for (size_t Component = 0; Component < Attributes.colors.size() && !bHasColors; ++Component)
    {
        bHasColors = Attributes.colors[Component] != 1.0f;
    }

    // Every object and group becomes a node with an identity transform, placing its own mesh
    FVertexWelder Welder;

    constexpr uint32 NumIndiciesPerTriangle  = 3;
    constexpr uint32 NumPositionsPerTriangle = 3;
    constexpr uint32 NumNormalsPerTriangle   = 3;
    constexpr uint32 NumTexCoordsPerTriangle = 2;

    int32 ShapeIndex = 0;
    for (const tinyobj::shape_t& Shape : Shapes)
    {
        // Start at index zero for each mesh and loop until all indices are processed
        const uint32 IndexCount = static_cast<uint32>(Shape.mesh.indices.size());

        // Start a new mesh, whose submeshes pick their materials through the node's slots
        FMeshData   MeshData;
        FImportNode Node;
        MeshData.Indices.Reserve(IndexCount);
        MeshData.VertexAttributes |= bHasColors ? EMeshVertexAttributes::Color : EMeshVertexAttributes::None;
        Welder.Reset();

        // A corner without a normal of its own gets one from its face's smoothing group: the face's own in group 0, which is off, and in any
        // other the faces of that group around the same point, each weighted by its area
        TArray<FVector3>      FaceNormals;
        TMap<uint64, FVector3> SmoothNormals;
        bool bGenerated = false;
        for (uint32 Corner = 0; Corner < IndexCount && !bGenerated; ++Corner)
        {
            bGenerated = Shape.mesh.indices[Corner].normal_index < 0;
        }

        for (uint32 Face = 0; bGenerated && Face < IndexCount / NumIndiciesPerTriangle; ++Face)
        {
            FVector3 Corners[3];
            for (uint32 Corner = 0; Corner < NumIndiciesPerTriangle; ++Corner)
            {
                const uint32 PositionIndex = NumPositionsPerTriangle * Shape.mesh.indices[Face * NumIndiciesPerTriangle + Corner].vertex_index;
                Corners[Corner] = FVector3(Attributes.vertices[PositionIndex + 0], Attributes.vertices[PositionIndex + 1], Attributes.vertices[PositionIndex + 2]);
            }

            const FVector3 Normal = (Corners[1] - Corners[0]).CrossProduct(Corners[2] - Corners[0]);
            FaceNormals.Add(Normal);
            const uint32 Group = Face < Shape.mesh.smoothing_group_ids.size() ? Shape.mesh.smoothing_group_ids[Face] : 0;
            for (uint32 Corner = 0; Group != 0 && Corner < NumIndiciesPerTriangle; ++Corner)
            {
                const uint64 Key = (static_cast<uint64>(Group) << 32) | static_cast<uint32>(Shape.mesh.indices[Face * NumIndiciesPerTriangle + Corner].vertex_index);
                SmoothNormals.FindOrAdd(Key) += Normal;
            }
        }

        uint32 CurrentIndex = 0;
        while (CurrentIndex < IndexCount)
        {
            // Retrieve the matieralIndex
            int32 Face = CurrentIndex / NumIndiciesPerTriangle;
            const int32 MaterialID = Shape.mesh.material_ids[Face];

            // Create a new partition for the mesh
            FSubMesh SubMesh;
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

            // Retrieve all vertices/indicies for this partition
            for (; CurrentIndex < IndexCount; ++CurrentIndex)
            {
                // Break if material is not the same
                Face = CurrentIndex / NumIndiciesPerTriangle;
                if (Shape.mesh.material_ids[Face] != MaterialID)
                {
                    break;
                }

                // Normals and texcoords are optional, Positions are required
                const tinyobj::index_t& Index = Shape.mesh.indices[CurrentIndex];
                CHECK(Index.vertex_index >= 0);

                FSourceVertex Vertex;

                const uint32 PositionIndex = NumPositionsPerTriangle * Index.vertex_index;
                Vertex.Position = FVector3(Attributes.vertices[PositionIndex + 0], Attributes.vertices[PositionIndex + 1], Attributes.vertices[PositionIndex + 2]);
                if (bHasColors && PositionIndex + 2 < Attributes.colors.size())
                {
                    Vertex.Color = FSourceVertex::MakeEncodedColor(Attributes.colors[PositionIndex + 0], Attributes.colors[PositionIndex + 1], Attributes.colors[PositionIndex + 2], 1.0f);
                }

                if (Index.normal_index >= 0)
                {
                    const uint32 NormalIndex = NumNormalsPerTriangle * Index.normal_index;
                    Vertex.Normal = FVector3(Attributes.normals[NormalIndex + 0], Attributes.normals[NormalIndex + 1], Attributes.normals[NormalIndex + 2]);
                    Vertex.Normal.Normalize();
                }
                else
                {
                    const uint32    Group  = Face < static_cast<int32>(Shape.mesh.smoothing_group_ids.size()) ? Shape.mesh.smoothing_group_ids[Face] : 0;
                    const FVector3* Smooth = Group != 0 ? SmoothNormals.Find((static_cast<uint64>(Group) << 32) | static_cast<uint32>(Index.vertex_index)) : nullptr;
                    // A face of the same plane may have -0 or +0 (B15)
                    Vertex.Normal = FoldNegativeZero((Smooth ? *Smooth : FaceNormals[Face]).GetNormalized());
                }

                if (Index.texcoord_index >= 0)
                {
                    const uint32 TexCoordIndex = NumTexCoordsPerTriangle * Index.texcoord_index;
                    Vertex.TexCoord = FVector2(Attributes.texcoords[TexCoordIndex + 0], 1.0f - Attributes.texcoords[TexCoordIndex + 1]);
                }

                MeshData.Indices.Add(Welder.Weld(MeshData.Vertices, Vertex));
            }

            // Set the number of vertices/indices for this partition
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

        if (Shape.name.empty())
        {
            MeshData.Name = FString::Printf(TEXT("%s_%d"), *FilenameWithoutPath, ShapeIndex);
        }
        else
        {
            MeshData.Name = StringCast<CHAR_T>(Shape.name.c_str()).ToString();
        }

        Node.Name = MeshData.Name;
        Node.Mesh = Scene.Meshes.Size();
        Scene.Nodes.Add(::Move(Node));
        Scene.Meshes.Add(::Move(MeshData));
        ShapeIndex++;
    }

    LOG_INFO("[FOBJImporter]: Loaded Model '%s' which contains %d models and %d materials", *Filename, Scene.Meshes.Size(), Scene.Materials.Size());
    OutScene = ::Move(Scene);
    return true;
}

bool FOBJImporter::MatchExtenstion(const FStringView& FileName)
{
    return FileName.EndsWith(TEXT(".obj"), EStringCaseType::NoCase);
}
