#include "Core/Containers/StringConversion.h"
#include "Core/Filesystem/File.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Templates/CString.h"
#include "AssetCore/ModelAssetFactory.h"
#include "AssetCore/ModelImporters/GLTFImporter.h"

#define CGLTF_IMPLEMENTATION
#include <cgltf.h>

typedef TCString<ANSICHAR> CStringAnsi;

// The extensions a file may require: the ones the importer reads, and ones that change nothing it imports
static constexpr const ANSICHAR* SupportedRequiredExtensions[] =
{
    "KHR_mesh_quantization",
    "KHR_texture_transform",
    "KHR_lights_punctual",
    "KHR_materials_pbrSpecularGlossiness",
    "KHR_materials_emissive_strength",
    "KHR_materials_unlit",
    "KHR_materials_transmission",
    "KHR_materials_ior",
};

static constexpr const ANSICHAR* CompressedGeometryExtensions[] =
{
    "KHR_draco_mesh_compression",
    "EXT_meshopt_compression",
};

// The texture views of a material, in the order the one that picks the material's texture coordinates is chosen
static constexpr int32 NumMaterialTextureViews = 6;

// A mesh converted to nothing, being of points or lines alone, where -1 is a mesh not yet converted
static constexpr int32 LeftOutMesh = -2;

// The texture coordinates a material's textures read: one set and transform for all of them, as the engine has one set of coordinates
struct FMaterialCoordinates
{
    int32 Set          = 0;
    bool  bTransformed = false;
    float Offset[2]    = { 0.0f, 0.0f };
    float Rotation     = 0.0f;
    float Scale[2]     = { 1.0f, 1.0f };
};

// Room for Count more elements, grown at least by half so a mesh of many primitives doesn't reallocate for each
template<typename ElementType>
static void ReserveMore(TArray<ElementType>& Array, int32 Count)
{
    if (Array.Size() + Count > Array.Capacity())
    {
        Array.Reserve(Math::Max(Array.Size() + Count, Array.Capacity() + Array.Capacity() / 2));
    }
}

static void* AllocateForGLTF(void*, cgltf_size Size)
{
    return Memory::Malloc(Size);
}

static void FreeForGLTF(void*, void* Pointer)
{
    Memory::Free(Pointer);
}

// Reads the files a .gltf names through the engine's file layer, which opens any path the platform can, and lists them for reimports
static cgltf_result ReadFileForGLTF(const cgltf_memory_options*, const cgltf_file_options* FileOptions, const char* Path, cgltf_size* OutSize, void** OutData)
{
    const FString Filename = File::NormalizePath(StringCast<CHAR_T>(Path).ToString());

    // Read straight into the block cgltf keeps, a gigabyte at a time
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
    const int64             Size       = FileHandle ? FileHandle->Size() : -1;
    if (Size < 0)
    {
        return cgltf_result_file_not_found;
    }

    uint8* Data = static_cast<uint8*>(Memory::Malloc(Size > 0 ? static_cast<uint64>(Size) : 1));
    for (int64 Done = 0; Done < Size;)
    {
        const uint32 Count = static_cast<uint32>(Math::Min<int64>(Size - Done, int64(1) << 30));
        if (FileHandle->Read(Data + Done, Count) != static_cast<int32>(Count))
        {
            Memory::Free(Data);
            return cgltf_result_io_error;
        }

        Done += Count;
    }

    static_cast<TArray<FString>*>(FileOptions->user_data)->AddUnique(Filename);
    *OutSize = static_cast<cgltf_size>(Size);
    *OutData = Data;
    return cgltf_result_success;
}

static void ReleaseFileForGLTF(const cgltf_memory_options*, const cgltf_file_options*, void* Data)
{
    Memory::Free(Data);
}

static const CHAR_T* GetResultName(cgltf_result Result)
{
    switch (Result)
    {
        case cgltf_result_data_too_short:   return TEXT("the data ends too early");
        case cgltf_result_unknown_format:   return TEXT("it isn't glTF or GLB");
        case cgltf_result_invalid_json:     return TEXT("its JSON isn't valid");
        case cgltf_result_invalid_gltf:     return TEXT("it breaks a rule of glTF 2.0");
        case cgltf_result_invalid_options:  return TEXT("the options aren't valid");
        case cgltf_result_file_not_found:   return TEXT("a file it names doesn't exist");
        case cgltf_result_io_error:         return TEXT("a file couldn't be read");
        case cgltf_result_out_of_memory:    return TEXT("it needs more memory than there is");
        case cgltf_result_legacy_gltf:      return TEXT("it's glTF 1.0, which isn't supported");
        case cgltf_result_max_enum:
        case cgltf_result_success:          break;
    }

    return TEXT("it can't be read");
}

static bool IsListed(const char* Name, const ANSICHAR* const* Names, int32 NumNames)
{
    for (int32 Index = 0; Index < NumNames; ++Index)
    {
        if (CStringAnsi::Strcmp(Name, Names[Index]) == 0)
        {
            return true;
        }
    }

    return false;
}

static FString ToString(const char* Text, const FString& Fallback)
{
    return Text && *Text ? StringCast<CHAR_T>(Text).ToString() : Fallback;
}

static void AddWarningOnce(FImportScene& Scene, const FString& Warning)
{
    if (!Scene.Warnings.Contains(Warning))
    {
        Scene.Warnings.Add(Warning);
    }
}

// A MIME type, or the start of a data URI's, names the image's format, which the texture factory reads from the bytes either way
static FString GetImageExtension(const char* MimeType)
{
    if (MimeType && CStringAnsi::Strncmp(MimeType, "image/jpeg", 10) == 0)
    {
        return FString(TEXT(".jpg"));
    }

    return FString(TEXT(".png"));
}

static FMaterialCoordinates GetCoordinates(const cgltf_texture_view& View)
{
    FMaterialCoordinates Result;
    Result.Set = View.texcoord;

    if (View.has_transform)
    {
        const cgltf_texture_transform& Transform = View.transform;
        Result.bTransformed = true;
        Result.Offset[0]    = Transform.offset[0];
        Result.Offset[1]    = Transform.offset[1];
        Result.Rotation     = Transform.rotation;
        Result.Scale[0]     = Transform.scale[0];
        Result.Scale[1]     = Transform.scale[1];
        Result.Set          = Transform.has_texcoord ? Transform.texcoord : Result.Set;
    }

    return Result;
}

static bool HasSameCoordinates(const cgltf_texture_view& First, const cgltf_texture_view& Second)
{
    const FMaterialCoordinates A = GetCoordinates(First);
    const FMaterialCoordinates B = GetCoordinates(Second);
    return A.Set == B.Set && A.bTransformed == B.bTransformed && A.Offset[0] == B.Offset[0] && A.Offset[1] == B.Offset[1] && A.Rotation == B.Rotation &&
        A.Scale[0] == B.Scale[0] && A.Scale[1] == B.Scale[1];
}

// Converts the parsed file into the import scene
class FGLTFConverter : public FNonCopyable
{
public:
    FGLTFConverter(const cgltf_options& InOptions, const cgltf_data& InData, const FString& InFilename, EMeshImportFlags InFlags, FImportScene& InScene)
        : Options(InOptions)
        , Data(InData)
        , Filename(InFilename)
        , Directory(File::GetDirectoryOf(InFilename))
        , Flags(InFlags)
        , Scene(InScene)
    {
        SceneTextures.Reset(static_cast<int32>(Data.images_count), -2);
        SceneMaterials.Reset(static_cast<int32>(Data.materials_count), -1);
        SceneMeshes.Reset(static_cast<int32>(Data.meshes_count), -1);
        MeshSlots.Resize(static_cast<int32>(Data.meshes_count));
        Coordinates.Resize(static_cast<int32>(Data.materials_count));
    }

    ~FGLTFConverter() = default;

    bool Convert(FString& OutError)
    {
        for (cgltf_size Index = 0; Index < Data.materials_count; ++Index)
        {
            ConvertMaterial(static_cast<int32>(Index));
        }

        for (cgltf_size Index = 0; Index < Data.lights_count; ++Index)
        {
            ConvertLight(Data.lights[Index]);
        }

        for (cgltf_size Index = 0; Index < Data.cameras_count; ++Index)
        {
            ConvertCamera(Data.cameras[Index], static_cast<int32>(Index));
        }

        // The default scene's roots, or every node without a parent when the file names no scene
        const cgltf_scene* DefaultScene = Data.scene ? Data.scene : (Data.scenes_count > 0 ? &Data.scenes[0] : nullptr);
        if (DefaultScene)
        {
            for (cgltf_size Index = 0; Index < DefaultScene->nodes_count; ++Index)
            {
                if (!ConvertNode(DefaultScene->nodes[Index], -1, OutError))
                {
                    return false;
                }
            }
        }
        else
        {
            for (cgltf_size Index = 0; Index < Data.nodes_count; ++Index)
            {
                if (!Data.nodes[Index].parent && !ConvertNode(&Data.nodes[Index], -1, OutError))
                {
                    return false;
                }
            }
        }

        if (Data.animations_count > 0)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has %d animations, which are left out"), *Filename, static_cast<int32>(Data.animations_count)));
        }

        return true;
    }

private:
    static EMaterialTextureWrap ToWrap(cgltf_wrap_mode Mode)
    {
        return Mode == cgltf_wrap_mode_clamp_to_edge ? EMaterialTextureWrap::Clamp : Mode == cgltf_wrap_mode_mirrored_repeat ? EMaterialTextureWrap::Mirror : EMaterialTextureWrap::Repeat;
    }

    int32 GetSceneTexture(const cgltf_texture* Texture)
    {
        if (!Texture)
        {
            return -1;
        }

        if (!Texture->image)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has textures only as %s images, which are left out"), *Filename, Texture->has_basisu ? TEXT("KTX2") : TEXT("WebP")));
            return -1;
        }

        const int32 ImageIndex = static_cast<int32>(cgltf_image_index(&Data, Texture->image));
        if (SceneTextures[ImageIndex] == -2)
        {
            SceneTextures[ImageIndex] = ConvertImage(*Texture->image, ImageIndex);
        }

        return SceneTextures[ImageIndex];
    }

    int32 ConvertImage(const cgltf_image& Image, int32 ImageIndex)
    {
        FImportTexture Texture;

        const FString Name = File::ExtractFilenameWithoutExtension(Filename) + FString::Printf(TEXT("_image%d"), ImageIndex);
        if (Image.buffer_view)
        {
            const uint8* Bytes = cgltf_buffer_view_data(Image.buffer_view);
            if (!Bytes)
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("Image %d of '%s' has no data, so it's left out"), ImageIndex, *Filename));
                return -1;
            }

            Texture.EmbeddedData.Append(Bytes, static_cast<int32>(Image.buffer_view->size));
            Texture.SourcePath = File::CombinePath(Directory, FModelAssetFactory::MakeFileName(ToString(Image.name, Name)) + GetImageExtension(Image.mime_type));
        }
        else if (Image.uri && CStringAnsi::Strncmp(Image.uri, "data:", 5) == 0)
        {
            const char* Base64 = CStringAnsi::Strstr(Image.uri, ";base64,");
            if (!Base64 || !DecodeBase64(Base64 + 8, Texture.EmbeddedData))
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("Image %d of '%s' is a data URI that isn't base64, so it's left out"), ImageIndex, *Filename));
                return -1;
            }

            Texture.SourcePath = File::CombinePath(Directory, FModelAssetFactory::MakeFileName(ToString(Image.name, Name)) + GetImageExtension(Image.uri + 5));
        }
        else if (Image.uri)
        {
            TArray<ANSICHAR> Uri;
            Uri.Append(Image.uri, static_cast<int32>(CStringAnsi::Strlen(Image.uri)) + 1);
            cgltf_decode_uri(Uri.Data());
            Texture.SourcePath = File::NormalizePath(File::CombinePath(Directory, StringCast<CHAR_T>(Uri.Data()).ToString()));
        }
        else
        {
            return -1;
        }

        Scene.Textures.Add(::Move(Texture));
        return Scene.Textures.Size() - 1;
    }

    bool DecodeBase64(const char* Base64, TArray<uint8>& OutBytes) const
    {
        const cgltf_size Length  = CStringAnsi::Strlen(Base64);
        cgltf_size       Padding = 0;
        while (Padding < Length && Padding < 2 && Base64[Length - 1 - Padding] == '=')
        {
            ++Padding;
        }

        const cgltf_size Size    = Length / 4 * 3 - Padding;
        void*            Decoded = nullptr;
        if (Size == 0 || cgltf_load_buffer_base64(&Options, Size, Base64, &Decoded) != cgltf_result_success)
        {
            return false;
        }

        OutBytes.Append(static_cast<const uint8*>(Decoded), static_cast<int32>(Size));
        Options.memory.free_func(Options.memory.user_data, Decoded);
        return true;
    }

    void ConvertMaterial(int32 MaterialIndex)
    {
        TRACE_SCOPE(TEXT("glTF: material"));
        const cgltf_material& Source = Data.materials[MaterialIndex];

        FImportMaterial Material;
        Material.Name          = ToString(Source.name, FString::Printf(TEXT("Material%d"), MaterialIndex));
        Material.MaterialFlags = EMaterialFlags::NormalMapPositiveY;

        float BaseAlpha = 1.0f;
        const cgltf_texture_view* Views[NumMaterialTextureViews] = {};

        if (Source.has_pbr_specular_glossiness)
        {
            const cgltf_pbr_specular_glossiness& SpecularGlossiness = Source.pbr_specular_glossiness;
            Material.Diffuse   = FVector3(SpecularGlossiness.diffuse_factor[0], SpecularGlossiness.diffuse_factor[1], SpecularGlossiness.diffuse_factor[2]);
            Material.Roughness = 1.0f - SpecularGlossiness.glossiness_factor;
            Material.Metallic  = 0.0f;
            BaseAlpha          = SpecularGlossiness.diffuse_factor[3];

            Material.Textures[EMaterialTexture::Diffuse]  = GetSceneTexture(SpecularGlossiness.diffuse_texture.texture);
            Material.Textures[EMaterialTexture::Specular] = GetSceneTexture(SpecularGlossiness.specular_glossiness_texture.texture);
            Material.Routes[EMaterialScalar::Roughness]   = FMaterialSourceRoute(EMaterialTexture::Specular, ETextureChannel::A, true);

            Views[0] = &SpecularGlossiness.diffuse_texture;
            Views[2] = &SpecularGlossiness.specular_glossiness_texture;
        }
        else
        {
            const cgltf_pbr_metallic_roughness& MetallicRoughness = Source.pbr_metallic_roughness;
            Material.Diffuse   = FVector3(MetallicRoughness.base_color_factor[0], MetallicRoughness.base_color_factor[1], MetallicRoughness.base_color_factor[2]);
            Material.Roughness = MetallicRoughness.roughness_factor;
            Material.Metallic  = MetallicRoughness.metallic_factor;
            BaseAlpha          = MetallicRoughness.base_color_factor[3];

            // Roughness in green and metallic in blue
            Material.Textures[EMaterialTexture::Diffuse]   = GetSceneTexture(MetallicRoughness.base_color_texture.texture);
            Material.Textures[EMaterialTexture::Roughness] = GetSceneTexture(MetallicRoughness.metallic_roughness_texture.texture);
            Material.Routes[EMaterialScalar::Roughness]    = FMaterialSourceRoute(EMaterialTexture::Roughness, ETextureChannel::G);
            Material.Routes[EMaterialScalar::Metallic]     = FMaterialSourceRoute(EMaterialTexture::Roughness, ETextureChannel::B);

            Views[0] = &MetallicRoughness.base_color_texture;
            Views[2] = &MetallicRoughness.metallic_roughness_texture;
        }

        Material.Textures[EMaterialTexture::Normal]           = GetSceneTexture(Source.normal_texture.texture);
        Material.Textures[EMaterialTexture::AmbientOcclusion] = GetSceneTexture(Source.occlusion_texture.texture);
        Material.Textures[EMaterialTexture::Emissive]         = GetSceneTexture(Source.emissive_texture.texture);
        Material.EmissiveColor     = FVector3(Source.emissive_factor[0], Source.emissive_factor[1], Source.emissive_factor[2]);
        Material.EmissiveIntensity = Source.has_emissive_strength ? Source.emissive_strength.emissive_strength : 1.0f;
        Material.Routes[EMaterialScalar::Occlusion]           = FMaterialSourceRoute(EMaterialTexture::AmbientOcclusion, ETextureChannel::R);

        Views[1] = &Source.normal_texture;
        Views[3] = &Source.occlusion_texture;
        Views[4] = &Source.emissive_texture;

        // Each texture's sampler wraps it; the material keeps its base colour's
        const EMaterialTexture::Type ViewSlots[] = { EMaterialTexture::Diffuse, EMaterialTexture::Normal, EMaterialTexture::Roughness, EMaterialTexture::AmbientOcclusion,
                                                     EMaterialTexture::Emissive };
        for (int32 View = 0; View < 5; ++View)
        {
            const cgltf_texture* Texture = Views[View] ? Views[View]->texture : nullptr;
            if (Texture && !ImportScenes::SetTextureWrap(Material, ViewSlots[View], ToWrap(Texture->sampler ? Texture->sampler->wrap_s : cgltf_wrap_mode_repeat),
                                                         ToWrap(Texture->sampler ? Texture->sampler->wrap_t : cgltf_wrap_mode_repeat)))
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' wraps its textures in more than one way, which its one sampler can't, so it wraps them as its base colour does"), *Material.Name));
            }
        }

        // KHR_materials_transmission's light passes through refracted by KHR_materials_ior's index; its texture's red is opacity's,
        // inverted, which approximates a factor below 1 with it
        Material.IndexOfRefraction = Source.has_ior ? Source.ior.ior : 1.5f;
        if (Source.has_transmission && Source.transmission.transmission_factor > 0.0f)
        {
            Material.Transmission = Source.transmission.transmission_factor;
            if (Source.transmission.transmission_texture.texture)
            {
                Material.Textures[EMaterialTexture::Transmission] = GetSceneTexture(Source.transmission.transmission_texture.texture);
                Material.Routes[EMaterialScalar::Opacity]         = FMaterialSourceRoute(EMaterialTexture::Transmission, ETextureChannel::R, true);
                Views[5] = &Source.transmission.transmission_texture;
                if (Material.Transmission < 1.0f)
                {
                    AddWarningOnce(Scene, FString::Printf(TEXT("'%s' scales its transmission texture by %g, which the import reads as 1"), *Material.Name, Material.Transmission));
                }
            }
        }

        // The alpha test passes where the opacity times its factor reaches 0.5, so a cutoff c scales the factor by 0.5 / c
        if (Source.alpha_mode == cgltf_alpha_mode_mask)
        {
            Material.MaterialFlags |= EMaterialFlags::EnableAlpha;
            Material.Opacity        = BaseAlpha * 0.5f / Math::Max(Source.alpha_cutoff, 1.0e-3f);
        }
        else if (Source.alpha_mode == cgltf_alpha_mode_blend)
        {
            Material.bAlphaBlend = true;
            Material.Opacity     = BaseAlpha;
        }
        else if (Material.Textures[EMaterialTexture::Transmission] < 0)
        {
            Material.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute();
        }

        if (Source.double_sided)
        {
            Material.MaterialFlags |= EMaterialFlags::DoubleSided;
        }

        if (Source.unlit)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' is unlit in the source, which the engine doesn't have, so it's lit"), *Material.Name));
        }

        // The first texture picks the coordinates; the others are expected to read the same
        const cgltf_texture_view* First = nullptr;
        for (const cgltf_texture_view* View : Views)
        {
            if (!View || !View->texture)
            {
                continue;
            }

            if (!First)
            {
                First = View;
                Coordinates[MaterialIndex] = GetCoordinates(*View);
            }
            else if (!HasSameCoordinates(*First, *View))
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' reads its textures through different texture coordinates or transforms, so all of them use its base colour's"), *Material.Name));
            }
        }

        SceneMaterials[MaterialIndex] = Scene.Materials.Size();
        Scene.Materials.Add(::Move(Material));
    }

    void ConvertLight(const cgltf_light& Source)
    {
        FImportLight& Light = Scene.Lights.Emplace();
        Light.Name           = ToString(Source.name, FString::Printf(TEXT("Light%d"), Scene.Lights.Size() - 1));
        Light.Color          = FVector3(Source.color[0], Source.color[1], Source.color[2]);
        Light.Intensity      = Source.intensity;
        Light.Range          = Source.range;
        Light.InnerConeAngle = Source.spot_inner_cone_angle;
        Light.OuterConeAngle = Source.spot_outer_cone_angle;

        switch (Source.type)
        {
            case cgltf_light_type_directional: Light.Type = EImportLightType::Directional; break;
            case cgltf_light_type_spot:        Light.Type = EImportLightType::Spot;        break;
            default:                           Light.Type = EImportLightType::Point;       break;
        }
    }

    void ConvertCamera(const cgltf_camera& Source, int32 CameraIndex)
    {
        FImportCamera& Camera = Scene.Cameras.Emplace();
        Camera.Name = ToString(Source.name, FString::Printf(TEXT("Camera%d"), CameraIndex));

        if (Source.type == cgltf_camera_type_orthographic)
        {
            Camera.bOrthographic      = true;
            Camera.OrthographicWidth  = Source.data.orthographic.xmag;
            Camera.OrthographicHeight = Source.data.orthographic.ymag;
            Camera.NearPlane          = Source.data.orthographic.znear;
            Camera.FarPlane           = Source.data.orthographic.zfar;
        }
        else
        {
            const cgltf_camera_perspective& Perspective = Source.data.perspective;
            Camera.VerticalFov = Perspective.yfov;
            Camera.AspectRatio = Perspective.has_aspect_ratio ? Perspective.aspect_ratio : 0.0f;
            Camera.NearPlane   = Perspective.znear;
            Camera.FarPlane    = Perspective.has_zfar ? Perspective.zfar : 0.0f;
        }
    }

    bool ConvertNode(const cgltf_node* Source, int32 Parent, FString& OutError)
    {
        const int32 NodeIndex = Scene.Nodes.Size();

        float Matrix[16];
        cgltf_node_transform_local(Source, Matrix);

        // Column-major for column vectors is row-major for the row vectors FMatrix4 uses, and the meshes are mirrored to match the transforms
        FMatrix4 LocalTransform(Matrix);
        if ((Flags & EMeshImportFlags::ForceLeftHanded) != EMeshImportFlags::None)
        {
            LocalTransform = ImportScenes::MirrorTransform(LocalTransform, 2);
        }

        if ((Flags & EMeshImportFlags::InvertAxisX) != EMeshImportFlags::None)
        {
            LocalTransform = ImportScenes::MirrorTransform(LocalTransform, 0);
        }

        FImportNode Node;
        Node.Name           = ToString(Source->name, FString::Printf(TEXT("Node%d"), static_cast<int32>(cgltf_node_index(&Data, Source))));
        Node.Parent         = Parent;
        Node.LocalTransform = LocalTransform;
        Node.Light          = Source->light ? static_cast<int32>(cgltf_light_index(&Data, Source->light)) : -1;
        Node.Camera         = Source->camera ? static_cast<int32>(cgltf_camera_index(&Data, Source->camera)) : -1;

        if (Source->mesh)
        {
            const int32 MeshIndex = static_cast<int32>(cgltf_mesh_index(&Data, Source->mesh));
            if (SceneMeshes[MeshIndex] == -1 && !ConvertMesh(MeshIndex, OutError))
            {
                return false;
            }

            // A mesh of points or lines alone is left out, and its node kept for its children
            if (SceneMeshes[MeshIndex] >= 0)
            {
                Node.Mesh      = SceneMeshes[MeshIndex];
                Node.Materials = MeshSlots[MeshIndex];
            }
        }

        if (Source->skin)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has skinned meshes, which are imported in their bind pose without their skeletons"), *Filename));
        }

        if (Source->has_mesh_gpu_instancing)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' instances meshes with EXT_mesh_gpu_instancing, which is left out, so each is placed once"), *Filename));
        }

        Scene.Nodes.Add(::Move(Node));

        for (cgltf_size Index = 0; Index < Source->children_count; ++Index)
        {
            if (!ConvertNode(Source->children[Index], NodeIndex, OutError))
            {
                return false;
            }
        }

        return true;
    }

    bool ReadFloats(const cgltf_accessor* Accessor, int32 NumComponents, TArray<float>& OutValues, FString& OutError) const
    {
        const cgltf_size Count = Accessor->count * static_cast<cgltf_size>(NumComponents);
        OutValues.Resize(static_cast<int32>(Count));

        if (cgltf_num_components(Accessor->type) != static_cast<cgltf_size>(NumComponents) || cgltf_accessor_unpack_floats(Accessor, OutValues.Data(), Count) != Count)
        {
            OutError = FString::Printf(TEXT("accessor %d of '%s' can't be read"), static_cast<int32>(cgltf_accessor_index(&Data, Accessor)), *Filename);
            return false;
        }

        return true;
    }

    bool ConvertMesh(int32 MeshIndex, FString& OutError)
    {
        TRACE_SCOPE(TEXT("glTF: mesh"));
        const cgltf_mesh& Source = Data.meshes[MeshIndex];

        FMeshData      Mesh;
        TArray<int32>& Slots = MeshSlots[MeshIndex];
        Mesh.Name = ToString(Source.name, FString::Printf(TEXT("Mesh%d"), MeshIndex));

        bool bNeedsTangents = false;
        for (cgltf_size PrimitiveIndex = 0; PrimitiveIndex < Source.primitives_count; ++PrimitiveIndex)
        {
            const cgltf_primitive& Primitive = Source.primitives[PrimitiveIndex];
            if (Primitive.type != cgltf_primitive_type_triangles && Primitive.type != cgltf_primitive_type_triangle_strip && Primitive.type != cgltf_primitive_type_triangle_fan)
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has points or lines, which are left out"), *Mesh.Name));
                continue;
            }

            if (Primitive.targets_count > 0)
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has morph targets, which are left out"), *Mesh.Name));
            }

            const int32 MaterialIndex = Primitive.material ? static_cast<int32>(cgltf_material_index(&Data, Primitive.material)) : -1;

            bool bPrimitiveTangents = false;
            if (!ConvertPrimitive(Primitive, MaterialIndex, Slots.Size(), Mesh, bPrimitiveTangents, OutError))
            {
                return false;
            }

            bNeedsTangents = bNeedsTangents || !bPrimitiveTangents;
            Slots.Add(MaterialIndex >= 0 ? SceneMaterials[MaterialIndex] : -1);
        }

        if ((Flags & EMeshImportFlags::ForceLeftHanded) != EMeshImportFlags::None)
        {
            Mesh.ReverseHandedness();
        }

        if ((Flags & EMeshImportFlags::InvertAxisX) != EMeshImportFlags::None)
        {
            Mesh.InvertAxisX();
        }

        if (!Mesh.Indices.IsEmpty() && (bNeedsTangents || (Flags & EMeshImportFlags::RecalculateTangents) != EMeshImportFlags::None))
        {
            Mesh.CalculateTangents();
        }

        if (Mesh.Indices.IsEmpty())
        {
            SceneMeshes[MeshIndex] = LeftOutMesh;
            return true;
        }

        SceneMeshes[MeshIndex] = Scene.Meshes.Size();
        Scene.Meshes.Add(::Move(Mesh));
        return true;
    }

    bool ConvertPrimitive(const cgltf_primitive& Primitive, int32 MaterialIndex, int32 Slot, FMeshData& Mesh, bool& bOutHasTangents, FString& OutError)
    {
        const FMaterialCoordinates Coordinate = MaterialIndex >= 0 ? Coordinates[MaterialIndex] : FMaterialCoordinates();

        const cgltf_accessor* Positions = nullptr;
        const cgltf_accessor* Normals   = nullptr;
        const cgltf_accessor* Tangents  = nullptr;
        const cgltf_accessor* TexCoords = nullptr;
        const cgltf_accessor* Fallback  = nullptr;
        const cgltf_accessor* Colors    = nullptr;

        for (cgltf_size Index = 0; Index < Primitive.attributes_count; ++Index)
        {
            const cgltf_attribute& Attribute = Primitive.attributes[Index];
            switch (Attribute.type)
            {
                case cgltf_attribute_type_position: Positions = Attribute.data; break;
                case cgltf_attribute_type_normal:   Normals   = Attribute.data; break;
                case cgltf_attribute_type_tangent:  Tangents  = Attribute.data; break;
                case cgltf_attribute_type_texcoord:
                    TexCoords = Attribute.index == Coordinate.Set ? Attribute.data : TexCoords;
                    Fallback  = Attribute.index == 0 ? Attribute.data : Fallback;
                    break;

                case cgltf_attribute_type_color:
                    Colors = Attribute.index == 0 ? Attribute.data : Colors;
                    break;

                default:
                    break;
            }
        }

        if (!Positions)
        {
            OutError = FString::Printf(TEXT("a primitive of '%s' has no positions"), *Mesh.Name);
            return false;
        }

        if (!TexCoords && Fallback && Coordinate.Set != 0)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' reads texture coordinates %d, which a primitive lacks, so it uses set 0"), *Mesh.Name, Coordinate.Set));
            TexCoords = Fallback;
        }

        TArray<float> PositionValues;
        TArray<float> NormalValues;
        TArray<float> TangentValues;
        TArray<float> TexCoordValues;
        TArray<float> ColorValues;
        const int32   ColorComponents = Colors ? static_cast<int32>(cgltf_num_components(Colors->type)) : 0;
        if (!ReadFloats(Positions, 3, PositionValues, OutError) || (Normals && !ReadFloats(Normals, 3, NormalValues, OutError)) ||
            (Tangents && !ReadFloats(Tangents, 4, TangentValues, OutError)) || (TexCoords && !ReadFloats(TexCoords, 2, TexCoordValues, OutError)) ||
            (Colors && (ColorComponents < 3 || !ReadFloats(Colors, ColorComponents, ColorValues, OutError))))
        {
            OutError = OutError.IsEmpty() ? FString::Printf(TEXT("a primitive of '%s' has colours of %d components"), *Mesh.Name, ColorComponents) : OutError;
            return false;
        }

        // COLOR_0 multiplies the base colour, white where a primitive has none, normalized integers read as their fraction of the largest
        if (Colors)
        {
            Mesh.VertexAttributes |= EMeshVertexAttributes::Color;
            if (MaterialIndex >= 0 && SceneMaterials[MaterialIndex] >= 0)
            {
                Scene.Materials[SceneMaterials[MaterialIndex]].bMultiplyVertexColor = true;
            }
        }

        const int32 NumVertices = static_cast<int32>(Positions->count);
        if ((Normals && Normals->count != Positions->count) || (Tangents && Tangents->count != Positions->count) || (TexCoords && TexCoords->count != Positions->count) ||
            (Colors && Colors->count != Positions->count))
        {
            OutError = FString::Printf(TEXT("a primitive of '%s' has attributes of different lengths"), *Mesh.Name);
            return false;
        }

        TArray<uint32> Elements;
        if (Primitive.indices)
        {
            Elements.Resize(static_cast<int32>(Primitive.indices->count));
            if (cgltf_accessor_unpack_indices(Primitive.indices, Elements.Data(), sizeof(uint32), Primitive.indices->count) != Primitive.indices->count)
            {
                OutError = FString::Printf(TEXT("the indices of a primitive of '%s' can't be read"), *Mesh.Name);
                return false;
            }
        }
        else
        {
            Elements.Resize(NumVertices);
            for (int32 Index = 0; Index < NumVertices; ++Index)
            {
                Elements[Index] = static_cast<uint32>(Index);
            }
        }

        // As triangles: a strip's triangle i is (i, i + 1 + i % 2, i + 2 - i % 2) and a fan's (i + 1, i + 2, 0)
        TArray<uint32> Triangles;
        if (Primitive.type == cgltf_primitive_type_triangles)
        {
            Triangles = ::Move(Elements);
            Triangles.Resize(Triangles.Size() - Triangles.Size() % 3);
        }
        else
        {
            for (int32 Index = 0; Index + 2 < Elements.Size(); ++Index)
            {
                const bool bStrip = Primitive.type == cgltf_primitive_type_triangle_strip;
                Triangles.Add(bStrip ? Elements[Index] : Elements[Index + 1]);
                Triangles.Add(bStrip ? Elements[Index + 1 + Index % 2] : Elements[Index + 2]);
                Triangles.Add(bStrip ? Elements[Index + 2 - Index % 2] : Elements[0]);
            }
        }

        for (uint32 Element : Triangles)
        {
            if (Element >= static_cast<uint32>(NumVertices))
            {
                OutError = FString::Printf(TEXT("a primitive of '%s' has an index past its vertices"), *Mesh.Name);
                return false;
            }
        }

        const float CosRotation = Math::Cos(Coordinate.Rotation);
        const float SinRotation = Math::Sin(Coordinate.Rotation);
        const auto  MakeVertex  = [&](uint32 Element)
        {
            FSourceVertex Vertex;
            Vertex.Position = FVector3(PositionValues[Element * 3 + 0], PositionValues[Element * 3 + 1], PositionValues[Element * 3 + 2]);

            if (Normals)
            {
                Vertex.Normal = FVector3(NormalValues[Element * 3 + 0], NormalValues[Element * 3 + 1], NormalValues[Element * 3 + 2]);
            }

            // glTF's bitangent is the cross product times w and points up the image, the engine's points down it as v grows
            if (Tangents)
            {
                Vertex.Tangent     = FVector3(TangentValues[Element * 4 + 0], TangentValues[Element * 4 + 1], TangentValues[Element * 4 + 2]);
                Vertex.TangentSign = TangentValues[Element * 4 + 3] < 0.0f ? 1.0f : -1.0f;
            }

            if (TexCoords)
            {
                const float U = TexCoordValues[Element * 2 + 0];
                const float V = TexCoordValues[Element * 2 + 1];

                // KHR_texture_transform: offset, then rotation, then scale, applied to the coordinates in reverse
                Vertex.TexCoord = Coordinate.bTransformed
                    ? FVector2(Coordinate.Offset[0] + CosRotation * Coordinate.Scale[0] * U + SinRotation * Coordinate.Scale[1] * V,
                               Coordinate.Offset[1] - SinRotation * Coordinate.Scale[0] * U + CosRotation * Coordinate.Scale[1] * V)
                    : FVector2(U, V);
            }

            if (Colors)
            {
                const float* Color = ColorValues.Data() + Element * ColorComponents;
                Vertex.Color = FSourceVertex::MakeColor(Color[0], Color[1], Color[2], ColorComponents == 4 ? Color[3] : 1.0f);
            }

            return Vertex;
        };

        FSubMesh& SubMesh = Mesh.SubMeshes.Emplace();
        SubMesh.BaseVertex    = static_cast<uint32>(Mesh.Vertices.Size());
        SubMesh.StartIndex    = static_cast<uint32>(Mesh.Indices.Size());
        SubMesh.MaterialIndex = Slot;

        ReserveMore(Mesh.Indices, Triangles.Size());
        ReserveMore(Mesh.Vertices, Normals ? NumVertices : Triangles.Size());
        if (Normals)
        {
            for (int32 Vertex = 0; Vertex < NumVertices; ++Vertex)
            {
                Mesh.Vertices.Add(MakeVertex(static_cast<uint32>(Vertex)));
            }

            for (uint32 Element : Triangles)
            {
                Mesh.Indices.Add(SubMesh.BaseVertex + Element);
            }
        }
        else
        {
            // Without normals glTF asks for flat ones, so each triangle gets its own vertices facing the way it winds
            for (int32 Index = 0; Index < Triangles.Size(); Index += 3)
            {
                FSourceVertex Corners[3] = { MakeVertex(Triangles[Index]), MakeVertex(Triangles[Index + 1]), MakeVertex(Triangles[Index + 2]) };
                const FVector3 Normal = (Corners[1].Position - Corners[0].Position).CrossProduct(Corners[2].Position - Corners[0].Position).GetNormalized();

                for (FSourceVertex& Corner : Corners)
                {
                    Corner.Normal = Normal;
                    Mesh.Indices.Add(static_cast<uint32>(Mesh.Vertices.Size()));
                    Mesh.Vertices.Add(Corner);
                }
            }
        }

        SubMesh.VertexCount = static_cast<uint32>(Mesh.Vertices.Size()) - SubMesh.BaseVertex;
        SubMesh.IndexCount  = static_cast<uint32>(Mesh.Indices.Size()) - SubMesh.StartIndex;
        bOutHasTangents     = Tangents != nullptr && Normals != nullptr;
        return true;
    }

    const cgltf_options& Options;
    const cgltf_data&    Data;
    FString              Filename;
    FString              Directory;
    EMeshImportFlags     Flags;
    FImportScene&        Scene;

    // Per glTF image, material and mesh: the scene's, -1 for none, and for images -2 until converted
    TArray<int32>                SceneTextures;
    TArray<int32>                SceneMaterials;
    TArray<int32>                SceneMeshes;
    TArray<TArray<int32>>        MeshSlots;
    TArray<FMaterialCoordinates> Coordinates;
};

bool FGLTFImporter::ImportFromFile(const FStringView& InFilename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError)
{
    TRACE_SCOPE(TEXT("glTF: import"));
    const FString Filename = File::NormalizePath(FString(InFilename));

    TArray<uint8>           Bytes;
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
    OutError = File::GetTooLargeReason(FileHandle.Get(), Filename);
    if (!OutError.IsEmpty())
    {
        return false;
    }

    if (!FileHandle || !File::ReadFile(FileHandle.Get(), Bytes) || Bytes.IsEmpty())
    {
        OutError = FString::Printf(TEXT("'%s' can't be opened"), *Filename);
        return false;
    }

    TArray<FString> CompanionFiles;

    cgltf_options Options = {};
    Options.memory.alloc_func = AllocateForGLTF;
    Options.memory.free_func  = FreeForGLTF;
    Options.file.read         = ReadFileForGLTF;
    Options.file.release      = ReleaseFileForGLTF;
    Options.file.user_data    = &CompanionFiles;

    cgltf_data* Data = nullptr;
    cgltf_result Result = cgltf_parse(&Options, Bytes.Data(), static_cast<cgltf_size>(Bytes.Size()), &Data);
    if (Result != cgltf_result_success)
    {
        OutError = FString::Printf(TEXT("'%s' can't be read: %s"), *Filename, GetResultName(Result));
        return false;
    }

    for (cgltf_size Index = 0; Index < Data->extensions_required_count; ++Index)
    {
        const char* Extension = Data->extensions_required[Index];
        if (IsListed(Extension, SupportedRequiredExtensions, ARRAY_COUNT(SupportedRequiredExtensions)))
        {
            continue;
        }

        const bool bCompressed = IsListed(Extension, CompressedGeometryExtensions, ARRAY_COUNT(CompressedGeometryExtensions));
        OutError = FString::Printf(TEXT("'%s' requires %s, %s"), *Filename, StringCast<CHAR_T>(Extension).Get(),
            bCompressed ? TEXT("compressed geometry the importer doesn't decode; export it without compression") : TEXT("an extension the importer doesn't support"));
        cgltf_free(Data);
        return false;
    }

    Result = cgltf_load_buffers(&Options, Data, StringCast<ANSICHAR>(*Filename).Get());
    if (Result == cgltf_result_success)
    {
        Result = cgltf_validate(Data);
    }

    if (Result != cgltf_result_success)
    {
        OutError = FString::Printf(TEXT("'%s' can't be read: %s"), *Filename, GetResultName(Result));
        cgltf_free(Data);
        return false;
    }

    FGLTFConverter Converter(Options, *Data, Filename, Flags, OutScene);
    const bool bConverted = Converter.Convert(OutError);
    cgltf_free(Data);

    if (!bConverted)
    {
        OutError = FString::Printf(TEXT("'%s' can't be imported: %s"), *Filename, *OutError);
        return false;
    }

    for (const FString& Companion : CompanionFiles)
    {
        if (!Companion.Equals(Filename, EStringCaseType::NoCase))
        {
            OutScene.CompanionFiles.AddUnique(Companion);
        }
    }

    return true;
}

bool FGLTFImporter::MatchExtenstion(const FStringView& FileName)
{
    const FString Extension = File::ExtractExtension(FString(FileName));
    return Extension.Equals(TEXT(".gltf"), EStringCaseType::NoCase) || Extension.Equals(TEXT(".glb"), EStringCaseType::NoCase);
}
