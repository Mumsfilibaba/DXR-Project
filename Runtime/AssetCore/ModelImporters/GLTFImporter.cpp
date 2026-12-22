#include "Core/Containers/StringConversion.h"
#include "Core/Filesystem/File.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Platform/PlatformFile.h"
#include "AssetCore/ModelAssetFactory.h"
#include "AssetCore/ModelImporters/GLTFImporter.h"
#include "FormatGLTF/GLTF.h"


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
    "EXT_meshopt_compression",
    "KHR_meshopt_compression",
};

static constexpr const ANSICHAR* CompressedGeometryExtensions[] =
{
    "KHR_draco_mesh_compression",
};

// The extensions whose content the import applies, or warns of on its own; the others a file uses are named in one warning
static const CHAR_T* const ImportedExtensions[] =
{
    TEXT("KHR_mesh_quantization"), TEXT("KHR_texture_transform"), TEXT("KHR_lights_punctual"), TEXT("KHR_materials_pbrSpecularGlossiness"),
    TEXT("KHR_materials_emissive_strength"), TEXT("KHR_materials_unlit"), TEXT("KHR_materials_transmission"), TEXT("KHR_materials_ior"),
    TEXT("KHR_materials_volume"), TEXT("EXT_meshopt_compression"), TEXT("KHR_meshopt_compression"), TEXT("EXT_mesh_gpu_instancing"),
    TEXT("KHR_texture_basisu"), TEXT("EXT_texture_webp"),
};

// GL's magnification filter that picks the nearest texel
static constexpr int32 NearestFilter = 9728;

// GL's wrap modes, as samplers give them
static constexpr int32 ClampToEdge    = 33071;
static constexpr int32 MirroredRepeat = 33648;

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

static bool IsListed(const FString& Name, const ANSICHAR* const* Names, int32 NumNames)
{
    for (int32 Index = 0; Index < NumNames; ++Index)
    {
        if (Name == StringCast<CHAR_T>(Names[Index]).ToString())
        {
            return true;
        }
    }

    return false;
}

static FString ToString(const FString& Text, const FString& Fallback)
{
    return Text.IsEmpty() ? Fallback : Text;
}

static void AddWarningOnce(TArray<FString>& Warnings, const FString& Warning)
{
    if (!Warnings.Contains(Warning))
    {
        Warnings.Add(Warning);
    }
}

static void AddWarningOnce(FImportScene& Scene, const FString& Warning)
{
    AddWarningOnce(Scene.Warnings, Warning);
}

// A MIME type, or the start of a data URI's, names the image's format, which the texture factory reads from the bytes either way
static FString GetImageExtension(const FString& MimeType)
{
    if (MimeType.StartsWith(TEXT("image/jpeg")))
    {
        return FString(TEXT(".jpg"));
    }

    return FString(TEXT(".png"));
}

static FMaterialCoordinates GetCoordinates(const FGLTFTextureInfo& View)
{
    FMaterialCoordinates Result;
    Result.Set = View.TexCoord;

    if (View.bHasTransform)
    {
        const FGLTFTextureTransform& Transform = View.Transform;
        Result.bTransformed = true;
        Result.Offset[0]    = Transform.Offset[0];
        Result.Offset[1]    = Transform.Offset[1];
        Result.Rotation     = Transform.Rotation;
        Result.Scale[0]     = Transform.Scale[0];
        Result.Scale[1]     = Transform.Scale[1];
        Result.Set          = Transform.TexCoord >= 0 ? Transform.TexCoord : Result.Set;
    }

    return Result;
}

static bool HasSameCoordinates(const FGLTFTextureInfo& First, const FGLTFTextureInfo& Second)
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
    FGLTFConverter(const FGLTFDocument& InData, const FString& InFilename, const FModelImportOptions& InOptions, FImportScene& InScene)
        : Data(InData)
        , Filename(InFilename)
        , Directory(File::GetDirectoryOf(InFilename))
        , Flags(InOptions.Flags)
        , SceneName(InOptions.GLTFScene)
        , Scene(InScene)
    {
        SceneTextures.Reset(Data.Images.Size(), -2);
        SceneMaterials.Reset(Data.Materials.Size(), -1);
        SceneMeshes.Reset(Data.Meshes.Size(), -1);
        MeshSlots.Resize(Data.Meshes.Size());
        Coordinates.Resize(Data.Materials.Size());
    }

    ~FGLTFConverter() = default;

    bool Convert(FString& OutError)
    {
        // Materials left out are read, quietly, for the coordinates their textures pick, which the meshes take as they do with them
        TArray<FString> Kept;
        if (!IsIncluded(EMeshImportFlags::ExcludeMaterials))
        {
            Kept = ::Move(Scene.Warnings);
        }

        for (int32 Index = 0; Index < Data.Materials.Size(); ++Index)
        {
            ConvertMaterial(Index);
        }

        if (!IsIncluded(EMeshImportFlags::ExcludeMaterials))
        {
            Scene.Warnings = ::Move(Kept);
        }

        for (int32 Index = 0; Index < Data.Lights.Size() && IsIncluded(EMeshImportFlags::ExcludeLights); ++Index)
        {
            ConvertLight(Data.Lights[Index]);
        }

        for (int32 Index = 0; Index < Data.Cameras.Size() && IsIncluded(EMeshImportFlags::ExcludeCameras); ++Index)
        {
            ConvertCamera(Data.Cameras[Index], Index);
        }

        // The roots of the scene the options name, by its name or else its index, or the default scene's, or every node without a parent when
        // the file names no scene
        const FGLTFScene* Named = nullptr;
        for (int32 Index = 0; Index < Data.Scenes.Size() && !SceneName.IsEmpty() && !Named; ++Index)
        {
            Named = Data.Scenes[Index].Name == SceneName ? &Data.Scenes[Index] : nullptr;
        }

        CHAR_T*     End    = nullptr;
        const int32 Number = SceneName.IsEmpty() ? -1 : CString::Strtoi(*SceneName, &End, 10);
        if (!Named && !SceneName.IsEmpty() && End == *SceneName + SceneName.Length() && Number >= 0 && Number < Data.Scenes.Size())
        {
            Named = &Data.Scenes[Number];
        }

        if (!SceneName.IsEmpty() && !Named)
        {
            OutError = FString::Printf(TEXT("the settings name the scene '%s', which isn't one of its %d scenes"), *SceneName, Data.Scenes.Size());
            return false;
        }

        const FGLTFScene* DefaultScene = Named ? Named : Data.Scene >= 0 ? &Data.Scenes[Data.Scene] : (Data.Scenes.IsEmpty() ? nullptr : &Data.Scenes[0]);
        if (DefaultScene)
        {
            // A node listed twice, or under another that's listed, is placed once
            TArray<bool> Listed;
            Listed.Reset(Data.Nodes.Size(), false);
            for (int32 Node : DefaultScene->Nodes)
            {
                Listed[Node] = true;
            }

            TArray<bool> Placed;
            Placed.Reset(Data.Nodes.Size(), false);
            int32 NumRepeated = 0;
            for (int32 Node : DefaultScene->Nodes)
            {
                int32 Ancestor = Data.Nodes[Node].Parent;
                while (Ancestor >= 0 && !Listed[Ancestor])
                {
                    Ancestor = Data.Nodes[Ancestor].Parent;
                }

                if (Placed[Node] || Ancestor >= 0)
                {
                    ++NumRepeated;
                    continue;
                }

                Placed[Node] = true;
                if (!ConvertNodes(Node, OutError))
                {
                    return false;
                }
            }

            if (NumRepeated > 0)
            {
                Scene.Warnings.Add(FString::Printf(TEXT("'%s' lists %d nodes of its scene more than once, or under another it lists, and each is placed once"), *Filename, NumRepeated));
            }

            // Roots another scene places, or none does, aren't in the one imported
            int32 NumOutside = 0;
            for (int32 Index = 0; Index < Data.Nodes.Size(); ++Index)
            {
                NumOutside += Data.Nodes[Index].Parent < 0 && !Listed[Index] ? 1 : 0;
            }

            if (NumOutside > 0 && !Named)
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has %d scenes, of which the import takes the %s, so %d root nodes outside it are left out"), *Filename, Data.Scenes.Size(),
                                                      Data.Scene >= 0 ? TEXT("default") : TEXT("first"), NumOutside));
            }
        }
        else
        {
            for (int32 Index = 0; Index < Data.Nodes.Size(); ++Index)
            {
                if (Data.Nodes[Index].Parent < 0 && !ConvertNodes(Index, OutError))
                {
                    return false;
                }
            }
        }

        if (!Data.Animations.IsEmpty() && IsIncluded(EMeshImportFlags::ExcludeAnimations))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has %d animations, which are left out"), *Filename, Data.Animations.Size()));
        }

        return true;
    }

private:
    bool IsIncluded(EMeshImportFlags Exclusion) const
    {
        return (Flags & Exclusion) == EMeshImportFlags::None;
    }

    // Textures are left out with the materials that read them
    bool AreTexturesIncluded() const
    {
        return IsIncluded(EMeshImportFlags::ExcludeMaterials) && IsIncluded(EMeshImportFlags::ExcludeTextures);
    }

    // Where a warning about textures goes: nowhere when they're left out
    TArray<FString>& GetTextureWarnings()
    {
        return AreTexturesIncluded() ? Scene.Warnings : Unheard;
    }

    // The materials a mesh's slots take, one a primitive of triangles, as converting it gives them
    TArray<int32> GetSlotMaterials(int32 MeshIndex) const
    {
        TArray<int32> Slots;
        for (const FGLTFPrimitive& Primitive : Data.Meshes[MeshIndex].Primitives)
        {
            if (Primitive.Mode == EGLTFPrimitiveMode::Triangles || Primitive.Mode == EGLTFPrimitiveMode::TriangleStrip || Primitive.Mode == EGLTFPrimitiveMode::TriangleFan)
            {
                Slots.Add(Primitive.Material >= 0 ? SceneMaterials[Primitive.Material] : -1);
            }
        }

        return Slots;
    }

    static EMaterialTextureWrap ToWrap(int32 Mode)
    {
        return Mode == ClampToEdge ? EMaterialTextureWrap::Clamp : Mode == MirroredRepeat ? EMaterialTextureWrap::Mirror : EMaterialTextureWrap::Repeat;
    }

    int32 GetSceneTexture(int32 TextureIndex)
    {
        if (TextureIndex < 0)
        {
            return -1;
        }

        const FGLTFTexture& Texture = Data.Textures[TextureIndex];
        if (Texture.Source < 0)
        {
            AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' has textures only as %s images, which are left out"), *Filename, Texture.BasisuSource >= 0 ? TEXT("KTX2") : TEXT("WebP")));
            return -1;
        }

        if (SceneTextures[Texture.Source] == -2)
        {
            SceneTextures[Texture.Source] = ConvertImage(Data.Images[Texture.Source], Texture.Source);
        }

        return SceneTextures[Texture.Source];
    }

    int32 ConvertImage(const FGLTFImage& Image, int32 ImageIndex)
    {
        FImportTexture Texture;

        // Left out, an image is named without its bytes being read, so the materials read as they do with it
        const FString Name = File::ExtractFilenameWithoutExtension(Filename) + FString::Printf(TEXT("_image%d"), ImageIndex);
        if (!AreTexturesIncluded())
        {
            const bool bFile   = Image.BufferView < 0 && !Image.Uri.IsEmpty() && !Image.Uri.StartsWith(TEXT("data:"));
            Texture.SourcePath = bFile ? File::NormalizePath(File::CombinePath(Directory, GLTF::DecodeUri(Image.Uri))) : File::CombinePath(Directory, FModelAssetFactory::MakeFileName(ToString(Image.Name, Name)));
        }
        else if (Image.BufferView >= 0)
        {
            const uint8* Bytes = GLTF::GetBufferViewData(Data, Image.BufferView);
            if (!Bytes)
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("Image %d of '%s' has no data, so it's left out"), ImageIndex, *Filename));
                return -1;
            }

            Texture.EmbeddedData.Append(Bytes, Data.BufferViews[Image.BufferView].ByteLength);
            Texture.SourcePath = File::CombinePath(Directory, FModelAssetFactory::MakeFileName(ToString(Image.Name, Name)) + GetImageExtension(Image.MimeType));
        }
        else if (Image.Uri.StartsWith(TEXT("data:")))
        {
            FString MimeType;
            if (!GLTF::DecodeDataUri(Image.Uri, Texture.EmbeddedData, &MimeType) || Texture.EmbeddedData.IsEmpty())
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("Image %d of '%s' is a data URI that isn't base64, so it's left out"), ImageIndex, *Filename));
                return -1;
            }

            Texture.SourcePath = File::CombinePath(Directory, FModelAssetFactory::MakeFileName(ToString(Image.Name, Name)) + GetImageExtension(MimeType));
        }
        else if (!Image.Uri.IsEmpty())
        {
            Texture.SourcePath = File::NormalizePath(File::CombinePath(Directory, GLTF::DecodeUri(Image.Uri)));
        }
        else
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("Image %d of '%s' has neither a URI nor a buffer view, so it's left out"), ImageIndex, *Filename));
            return -1;
        }

        Scene.Textures.Add(::Move(Texture));
        return Scene.Textures.Size() - 1;
    }

    void ConvertMaterial(int32 MaterialIndex)
    {
        TRACE_SCOPE(TEXT("glTF: material"));
        const FGLTFMaterial& Source = Data.Materials[MaterialIndex];

        FImportMaterial Material;
        Material.Name          = ToString(Source.Name, FString::Printf(TEXT("Material%d"), MaterialIndex));
        Material.MaterialFlags = EMaterialFlags::NormalMapPositiveY;

        float BaseAlpha = 1.0f;
        const FGLTFTextureInfo* Views[NumMaterialTextureViews] = {};

        if (Source.bSpecularGlossiness)
        {
            Material.Diffuse   = FVector3(Source.DiffuseFactor[0], Source.DiffuseFactor[1], Source.DiffuseFactor[2]);
            Material.Roughness = 1.0f - Source.GlossinessFactor;
            Material.Metallic  = 0.0f;
            BaseAlpha          = Source.DiffuseFactor[3];

            Material.Textures[EMaterialTexture::Diffuse]  = GetSceneTexture(Source.DiffuseTexture.Texture);
            Material.Textures[EMaterialTexture::Specular] = GetSceneTexture(Source.SpecularGlossinessTexture.Texture);
            Material.Routes[EMaterialScalar::Roughness]   = FMaterialSourceRoute(EMaterialTexture::Specular, ETextureChannel::A, true);

            Views[0] = &Source.DiffuseTexture;
            Views[2] = &Source.SpecularGlossinessTexture;
        }
        else
        {
            Material.Diffuse   = FVector3(Source.BaseColorFactor[0], Source.BaseColorFactor[1], Source.BaseColorFactor[2]);
            Material.Roughness = Source.RoughnessFactor;
            Material.Metallic  = Source.MetallicFactor;
            BaseAlpha          = Source.BaseColorFactor[3];

            // Roughness in green and metallic in blue
            Material.Textures[EMaterialTexture::Diffuse]   = GetSceneTexture(Source.BaseColorTexture.Texture);
            Material.Textures[EMaterialTexture::Roughness] = GetSceneTexture(Source.MetallicRoughnessTexture.Texture);
            Material.Routes[EMaterialScalar::Roughness]    = FMaterialSourceRoute(EMaterialTexture::Roughness, ETextureChannel::G);
            Material.Routes[EMaterialScalar::Metallic]     = FMaterialSourceRoute(EMaterialTexture::Roughness, ETextureChannel::B);

            Views[0] = &Source.BaseColorTexture;
            Views[2] = &Source.MetallicRoughnessTexture;
        }

        Material.Textures[EMaterialTexture::Normal]           = GetSceneTexture(Source.NormalTexture.Texture);
        Material.Textures[EMaterialTexture::AmbientOcclusion] = GetSceneTexture(Source.OcclusionTexture.Texture);
        Material.Textures[EMaterialTexture::Emissive]         = GetSceneTexture(Source.EmissiveTexture.Texture);
        Material.EmissiveColor     = FVector3(Source.EmissiveFactor[0], Source.EmissiveFactor[1], Source.EmissiveFactor[2]);
        Material.EmissiveIntensity = Source.bEmissiveStrength ? Source.EmissiveStrength : 1.0f;
        Material.Routes[EMaterialScalar::Occlusion]           = FMaterialSourceRoute(EMaterialTexture::AmbientOcclusion, ETextureChannel::R);

        Views[1] = &Source.NormalTexture;
        Views[3] = &Source.OcclusionTexture;
        Views[4] = &Source.EmissiveTexture;

        // Each texture's sampler wraps it; the material keeps its base colour's
        const EMaterialTexture::Type ViewSlots[] = { EMaterialTexture::Diffuse, EMaterialTexture::Normal, EMaterialTexture::Roughness, EMaterialTexture::AmbientOcclusion,
                                                     EMaterialTexture::Emissive };
        for (int32 View = 0; View < 5; ++View)
        {
            const int32         TextureIndex = Views[View] ? Views[View]->Texture : -1;
            const FGLTFSampler* Sampler      = TextureIndex >= 0 && Data.Textures[TextureIndex].Sampler >= 0 ? &Data.Samplers[Data.Textures[TextureIndex].Sampler] : nullptr;
            if (TextureIndex >= 0 && !ImportScenes::SetTextureWrap(Material, ViewSlots[View], ToWrap(Sampler ? Sampler->WrapS : 0), ToWrap(Sampler ? Sampler->WrapT : 0)))
            {
                AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' wraps its textures in more than one way, which its one sampler can't, so it wraps them as its base colour does"), *Material.Name));
            }
        }

        // KHR_materials_transmission's light passes through refracted by KHR_materials_ior's index; on an opaque material its texture's
        // red is opacity's, inverted, which approximates a factor below 1 with it, where a masked or blended one keeps its base colour's alpha
        Material.IndexOfRefraction = Source.bIor ? Source.Ior : 1.5f;
        if (Source.bTransmission && Source.TransmissionFactor > 0.0f)
        {
            Material.Transmission = Source.TransmissionFactor;
            if (Source.TransmissionTexture.Texture >= 0)
            {
                Material.Textures[EMaterialTexture::Transmission] = GetSceneTexture(Source.TransmissionTexture.Texture);
                if (Source.AlphaMode == EGLTFAlphaMode::Opaque)
                {
                    Material.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute(EMaterialTexture::Transmission, ETextureChannel::R, true);
                }

                Views[5] = &Source.TransmissionTexture;
                if (Material.Transmission < 1.0f)
                {
                    AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' scales its transmission texture by %g, which the import reads as 1"), *Material.Name, Material.Transmission));
                }
            }
        }

        // The alpha test passes where the opacity times its factor reaches 0.5, so a cutoff c scales the factor by 0.5 / c
        if (Source.AlphaMode == EGLTFAlphaMode::Mask)
        {
            Material.MaterialFlags |= EMaterialFlags::EnableAlpha;
            Material.Opacity        = BaseAlpha * 0.5f / Math::Max(Source.AlphaCutoff, 1.0e-3f);
        }
        else if (Source.AlphaMode == EGLTFAlphaMode::Blend)
        {
            Material.bAlphaBlend = true;
            Material.Opacity     = BaseAlpha;
        }
        else if (Material.Textures[EMaterialTexture::Transmission] < 0)
        {
            Material.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute();
        }

        if (Source.bDoubleSided)
        {
            Material.MaterialFlags |= EMaterialFlags::DoubleSided;
        }

        if (Source.bUnlit)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' is unlit in the source, which the engine doesn't have, so it's lit"), *Material.Name));
        }

        Material.NormalScale       = Source.NormalTexture.Texture >= 0 ? Source.NormalTexture.Scale : 1.0f;
        Material.OcclusionStrength = Source.OcclusionTexture.Texture >= 0 ? Source.OcclusionTexture.Scale : 1.0f;
        if (Source.bVolume)
        {
            Material.Thickness           = Source.ThicknessFactor;
            Material.AttenuationDistance = Source.AttenuationDistance;
            Material.AttenuationColor    = FVector3(Source.AttenuationColor[0], Source.AttenuationColor[1], Source.AttenuationColor[2]);
            if (Source.ThicknessTexture.Texture >= 0)
            {
                AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' has a thickness texture, which is left out, so its thickness is its factor"), *Material.Name));
            }
        }

        // The first texture picks the coordinates, and its sampler how they're filtered; one on another set of coordinates, which the engine's
        // one set can't give, is left out, and one through another transform reads the first's
        static const CHAR_T* const ViewNames[NumMaterialTextureViews] = { TEXT("base colour"), TEXT("normal"), TEXT("roughness"), TEXT("occlusion"), TEXT("emissive"), TEXT("transmission") };
        const EMaterialTexture::Type ViewTextures[NumMaterialTextureViews] = { EMaterialTexture::Diffuse, EMaterialTexture::Normal, Source.bSpecularGlossiness ? EMaterialTexture::Specular : EMaterialTexture::Roughness,
                                                                               EMaterialTexture::AmbientOcclusion, EMaterialTexture::Emissive, EMaterialTexture::Transmission };
        const FGLTFTextureInfo* First = nullptr;
        for (int32 View = 0; View < NumMaterialTextureViews; ++View)
        {
            if (!Views[View] || Views[View]->Texture < 0)
            {
                continue;
            }

            if (!First)
            {
                First = Views[View];
                Coordinates[MaterialIndex] = GetCoordinates(*First);
                const int32 Sampler = Data.Textures[First->Texture].Sampler;
                Material.Filter = Sampler >= 0 && Data.Samplers[Sampler].MagFilter == NearestFilter ? EMaterialTextureFilter::Nearest : EMaterialTextureFilter::Linear;
            }
            else if (GetCoordinates(*Views[View]).Set != Coordinates[MaterialIndex].Set)
            {
                // Emission and transmission go with their texture, as their factor alone would light or clear all of a surface the texture marks parts of
                static const CHAR_T* const LeftOutWith[NumMaterialTextureViews] = { TEXT(""), TEXT(""), TEXT(""), TEXT(""), TEXT(", and so is the light it gives off"), TEXT(", and so is the light it lets through") };
                AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' reads its %s texture through texture coordinates %d, where its first reads %d, which the engine's one set of coordinates can't, so it's left out%s"),
                                                      *Material.Name, ViewNames[View], GetCoordinates(*Views[View]).Set, Coordinates[MaterialIndex].Set, LeftOutWith[View]));
                Material.Textures[ViewTextures[View]] = -1;
                for (FMaterialSourceRoute& Route : Material.Routes)
                {
                    Route = Route.Texture == ViewTextures[View] ? FMaterialSourceRoute() : Route;
                }

                if (ViewTextures[View] == EMaterialTexture::Emissive)
                {
                    Material.EmissiveColor = FVector3(0.0f, 0.0f, 0.0f);
                }
                else if (ViewTextures[View] == EMaterialTexture::Transmission)
                {
                    Material.Transmission = 0.0f;
                }
            }
            else if (!HasSameCoordinates(*First, *Views[View]))
            {
                AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' transforms its textures' coordinates in different ways, so all of them take its first's"), *Material.Name));
            }
        }

        SceneMaterials[MaterialIndex] = Scene.Materials.Size();
        Scene.Materials.Add(::Move(Material));
    }

    void ConvertLight(const FGLTFLight& Source)
    {
        FImportLight& Light = Scene.Lights.Emplace();
        Light.Name           = ToString(Source.Name, FString::Printf(TEXT("Light%d"), Scene.Lights.Size() - 1));
        Light.Color          = FVector3(Source.Color[0], Source.Color[1], Source.Color[2]);
        Light.Intensity      = Source.Intensity;
        Light.Range          = Source.Range;
        Light.InnerConeAngle = Source.InnerConeAngle;
        Light.OuterConeAngle = Source.OuterConeAngle;

        switch (Source.Type)
        {
            case EGLTFLightType::Directional: Light.Type = EImportLightType::Directional; break;
            case EGLTFLightType::Spot:        Light.Type = EImportLightType::Spot;        break;
            default:                          Light.Type = EImportLightType::Point;       break;
        }
    }

    void ConvertCamera(const FGLTFCamera& Source, int32 CameraIndex)
    {
        FImportCamera& Camera = Scene.Cameras.Emplace();
        Camera.Name = ToString(Source.Name, FString::Printf(TEXT("Camera%d"), CameraIndex));

        if (Source.bOrthographic)
        {
            Camera.bOrthographic      = true;
            Camera.OrthographicWidth  = Source.XMag;
            Camera.OrthographicHeight = Source.YMag;
            Camera.NearPlane          = Source.ZNear;
            Camera.FarPlane           = Source.ZFar;
        }
        else
        {
            Camera.VerticalFov = Source.YFov;
            Camera.AspectRatio = Source.AspectRatio;
            Camera.NearPlane   = Source.ZNear;
            Camera.FarPlane    = Source.ZFar;
        }
    }

    // A node's transform from its parent, its matrix or its translation, rotation and scale composed, column by column as glTF has them
    static void GetLocalMatrix(const FGLTFNode& Node, float (&OutMatrix)[16])
    {
        if (Node.bHasMatrix)
        {
            Memory::Memcpy(OutMatrix, Node.Matrix, sizeof(OutMatrix));
            return;
        }

        const float X = Node.Rotation[0];
        const float Y = Node.Rotation[1];
        const float Z = Node.Rotation[2];
        const float W = Node.Rotation[3];
        OutMatrix[0]  = (1 - 2 * Y * Y - 2 * Z * Z) * Node.Scale[0];
        OutMatrix[1]  = (2 * X * Y + 2 * Z * W) * Node.Scale[0];
        OutMatrix[2]  = (2 * X * Z - 2 * Y * W) * Node.Scale[0];
        OutMatrix[3]  = 0.0f;
        OutMatrix[4]  = (2 * X * Y - 2 * Z * W) * Node.Scale[1];
        OutMatrix[5]  = (1 - 2 * X * X - 2 * Z * Z) * Node.Scale[1];
        OutMatrix[6]  = (2 * Y * Z + 2 * X * W) * Node.Scale[1];
        OutMatrix[7]  = 0.0f;
        OutMatrix[8]  = (2 * X * Z + 2 * Y * W) * Node.Scale[2];
        OutMatrix[9]  = (2 * Y * Z - 2 * X * W) * Node.Scale[2];
        OutMatrix[10] = (1 - 2 * X * X - 2 * Y * Y) * Node.Scale[2];
        OutMatrix[11] = 0.0f;
        OutMatrix[12] = Node.Translation[0];
        OutMatrix[13] = Node.Translation[1];
        OutMatrix[14] = Node.Translation[2];
        OutMatrix[15] = 1.0f;
    }

    // A node and all under it, each before its children, which come in their order
    bool ConvertNodes(int32 Root, FString& OutError)
    {
        struct FPendingNode
        {
            int32 SourceIndex;
            int32 Parent;
        };

        TArray<FPendingNode> Pending;
        Pending.Add({ Root, -1 });
        while (!Pending.IsEmpty())
        {
            const FPendingNode Next      = Pending.Last();
            const int32        NodeIndex = Scene.Nodes.Size();
            Pending.Pop();
            if (!ConvertNode(Next.SourceIndex, Next.Parent, OutError))
            {
                return false;
            }

            const TArray<int32>& Children = Data.Nodes[Next.SourceIndex].Children;
            for (int32 Child = Children.Size() - 1; Child >= 0; --Child)
            {
                Pending.Add({ Children[Child], NodeIndex });
            }
        }

        return true;
    }

    bool ConvertNode(int32 SourceIndex, int32 Parent, FString& OutError)
    {
        const int32      NodeIndex = Scene.Nodes.Size();
        const FGLTFNode& Source    = Data.Nodes[SourceIndex];

        float Matrix[16];
        GetLocalMatrix(Source, Matrix);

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
        Node.Name           = ToString(Source.Name, FString::Printf(TEXT("Node%d"), SourceIndex));
        Node.Parent         = Parent;
        Node.LocalTransform = LocalTransform;
        Node.Light          = IsIncluded(EMeshImportFlags::ExcludeLights) ? Source.Light : -1;
        Node.Camera         = IsIncluded(EMeshImportFlags::ExcludeCameras) ? Source.Camera : -1;

        // A skinned mesh imports in its bind pose. A mesh left out isn't read, its node keeping the materials its slots would take; one
        // instanced goes with its instancer
        const bool bSkinned  = Source.Skin >= 0;
        const bool bIncluded = Source.bGpuInstancing ? IsIncluded(EMeshImportFlags::ExcludeInstancers)
                                                     : IsIncluded(bSkinned ? EMeshImportFlags::ExcludeSkinnedMeshes : EMeshImportFlags::ExcludeMeshes);
        if (Source.Mesh >= 0 && !bIncluded && !Source.bGpuInstancing)
        {
            Node.Materials = GetSlotMaterials(Source.Mesh);
            Node.bSkinned  = bSkinned;
        }
        else if (Source.Mesh >= 0 && bIncluded)
        {
            const int32 MeshIndex = Source.Mesh;
            if (SceneMeshes[MeshIndex] == -1 && !ConvertMesh(MeshIndex, OutError))
            {
                return false;
            }

            // A mesh of points or lines alone is left out, and its node kept for its children
            if (SceneMeshes[MeshIndex] >= 0 && !Source.bGpuInstancing)
            {
                Node.Mesh      = SceneMeshes[MeshIndex];
                Node.Materials = MeshSlots[MeshIndex];
                Node.bSkinned  = bSkinned;
            }
        }

        if (Source.Skin >= 0 && IsIncluded(EMeshImportFlags::ExcludeSkinnedMeshes))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has skinned meshes, which are imported in their bind pose without their skeletons"), *Filename));
        }

        Scene.Nodes.Add(::Move(Node));
        return !Source.bGpuInstancing || !bIncluded || Source.Mesh < 0 || SceneMeshes[Source.Mesh] < 0 || ConvertInstances(Source, NodeIndex, OutError);
    }

    // EXT_mesh_gpu_instancing's instances of a node's mesh, an instancer of the node whose prototype is a child placing the mesh; each
    // instance's translation, rotation and scale are in the node's space, mirrored as the scene is
    bool ConvertInstances(const FGLTFNode& Source, int32 NodeIndex, FString& OutError)
    {
        int32 Accessors[3] = { -1, -1, -1 };
        static const CHAR_T* const Names[3] = { TEXT("TRANSLATION"), TEXT("ROTATION"), TEXT("SCALE") };
        int32 NumInstances = -1;
        for (const FGLTFAttribute& Attribute : Source.InstancingAttributes)
        {
            for (int32 Index = 0; Index < 3; ++Index)
            {
                Accessors[Index] = Attribute.Name == Names[Index] ? Attribute.Accessor : Accessors[Index];
            }

            NumInstances = Math::Max(NumInstances, Data.Accessors[Attribute.Accessor].Count);
        }

        TArray<float> Values[3];
        const int32   Components[3] = { 3, 4, 3 };
        for (int32 Index = 0; Index < 3; ++Index)
        {
            if (Accessors[Index] >= 0 && (!ReadFloats(Accessors[Index], Components[Index], Values[Index], OutError) || Data.Accessors[Accessors[Index]].Count != NumInstances))
            {
                OutError = OutError.IsEmpty() ? FString::Printf(TEXT("'%s''s instances have attributes of different counts"), *Scene.Nodes[NodeIndex].Name) : OutError;
                return false;
            }
        }

        // Placed only through the instances, as the extension draws the node's mesh
        FImportNode Prototype;
        Prototype.Name       = Scene.Meshes[SceneMeshes[Source.Mesh]].Name;
        Prototype.Parent     = NodeIndex;
        Prototype.Mesh       = SceneMeshes[Source.Mesh];
        Prototype.Materials  = MeshSlots[Source.Mesh];
        Prototype.bPrototype = true;
        Prototype.bSkinned   = Source.Skin >= 0;

        FImportInstancer& Instancer = Scene.Instancers.Emplace();
        Instancer.Name = Scene.Nodes[NodeIndex].Name;
        Instancer.Node = NodeIndex;
        Instancer.Prototypes.Add(Scene.Nodes.Size());
        Scene.Nodes.Add(::Move(Prototype));

        // Mirroring a space along an axis negates that coordinate and the rotation's other two axes
        const bool bMirrorZ = (Flags & EMeshImportFlags::ForceLeftHanded) != EMeshImportFlags::None;
        const bool bMirrorX = (Flags & EMeshImportFlags::InvertAxisX) != EMeshImportFlags::None;
        for (int32 Instance = 0; Instance < Math::Max(NumInstances, 0); ++Instance)
        {
            FVector3 Position = Values[0].IsEmpty() ? FVector3(0.0f, 0.0f, 0.0f) : FVector3(Values[0][Instance * 3], Values[0][Instance * 3 + 1], Values[0][Instance * 3 + 2]);
            FVector4 Rotation = Values[1].IsEmpty() ? FVector4(0.0f, 0.0f, 0.0f, 1.0f) : FVector4(Values[1][Instance * 4], Values[1][Instance * 4 + 1], Values[1][Instance * 4 + 2], Values[1][Instance * 4 + 3]);
            const FVector3 Scale = Values[2].IsEmpty() ? FVector3(1.0f, 1.0f, 1.0f) : FVector3(Values[2][Instance * 3], Values[2][Instance * 3 + 1], Values[2][Instance * 3 + 2]);
            if (bMirrorZ)
            {
                Position.Z = -Position.Z;
                Rotation   = FVector4(-Rotation.X, -Rotation.Y, Rotation.Z, Rotation.W);
            }

            if (bMirrorX)
            {
                Position.X = -Position.X;
                Rotation   = FVector4(Rotation.X, -Rotation.Y, -Rotation.Z, Rotation.W);
            }

            Instancer.ProtoIndices.Add(0);
            Instancer.Positions.Add(Position);
            Instancer.Orientations.Add(Rotation);
            Instancer.Scales.Add(Scale);
        }

        return true;
    }

    bool ReadFloats(int32 Accessor, int32 NumComponents, TArray<float>& OutValues, FString& OutError) const
    {
        FString Error;
        if (!GLTF::ReadFloats(Data, Accessor, NumComponents, OutValues, Error))
        {
            OutError = FString::Printf(TEXT("accessor %d of '%s' can't be read: %s"), Accessor, *Filename, *Error);
            return false;
        }

        return true;
    }

    bool ConvertMesh(int32 MeshIndex, FString& OutError)
    {
        TRACE_SCOPE(TEXT("glTF: mesh"));
        const FGLTFMesh& Source = Data.Meshes[MeshIndex];

        FMeshData      Mesh;
        TArray<int32>& Slots = MeshSlots[MeshIndex];
        Mesh.Name = ToString(Source.Name, FString::Printf(TEXT("Mesh%d"), MeshIndex));

        bool bNeedsTangents = false;
        for (const FGLTFPrimitive& Primitive : Source.Primitives)
        {
            if (Primitive.Mode != EGLTFPrimitiveMode::Triangles && Primitive.Mode != EGLTFPrimitiveMode::TriangleStrip && Primitive.Mode != EGLTFPrimitiveMode::TriangleFan)
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has points or lines, which are left out"), *Mesh.Name));
                continue;
            }

            if (!Primitive.Targets.IsEmpty())
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has morph targets, which are left out"), *Mesh.Name));
            }

            const int32 MaterialIndex = Primitive.Material;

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

    bool ConvertPrimitive(const FGLTFPrimitive& Primitive, int32 MaterialIndex, int32 Slot, FMeshData& Mesh, bool& bOutHasTangents, FString& OutError)
    {
        const FMaterialCoordinates Coordinate = MaterialIndex >= 0 ? Coordinates[MaterialIndex] : FMaterialCoordinates();
        const int32 Positions = Primitive.FindAttribute(TEXT("POSITION"));
        const int32 Normals   = Primitive.FindAttribute(TEXT("NORMAL"));
        const int32 Tangents  = Primitive.FindAttribute(TEXT("TANGENT"));
        const int32 Fallback  = Primitive.FindAttribute(TEXT("TEXCOORD_0"));
        const int32 Colors    = Primitive.FindAttribute(TEXT("COLOR_0"));
        int32       TexCoords = Primitive.FindAttribute(*FString::Printf(TEXT("TEXCOORD_%d"), Coordinate.Set));

        if (Positions < 0)
        {
            OutError = FString::Printf(TEXT("a primitive of '%s' has no positions"), *Mesh.Name);
            return false;
        }

        if (TexCoords < 0 && Fallback >= 0 && Coordinate.Set != 0)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' reads texture coordinates %d, which a primitive lacks, so it uses set 0"), *Mesh.Name, Coordinate.Set));
            TexCoords = Fallback;
        }

        if (TexCoords < 0 && MaterialIndex >= 0 && SceneMaterials[MaterialIndex] >= 0)
        {
            bool bTextured = false;
            for (int32 Texture : Scene.Materials[SceneMaterials[MaterialIndex]].Textures)
            {
                bTextured = bTextured || Texture >= 0;
            }

            if (bTextured)
            {
                AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' has a primitive of a textured material without texture coordinates, so its textures show one texel there"), *Mesh.Name));
            }
        }

        TArray<float> PositionValues;
        TArray<float> NormalValues;
        TArray<float> TangentValues;
        TArray<float> TexCoordValues;
        TArray<float> ColorValues;
        const int32   ColorComponents = Colors >= 0 ? GLTF::GetNumComponents(Data.Accessors[Colors].Type) : 0;
        if (!ReadFloats(Positions, 3, PositionValues, OutError) || (Normals >= 0 && !ReadFloats(Normals, 3, NormalValues, OutError)) ||
            (Tangents >= 0 && !ReadFloats(Tangents, 4, TangentValues, OutError)) || (TexCoords >= 0 && !ReadFloats(TexCoords, 2, TexCoordValues, OutError)) ||
            (Colors >= 0 && (ColorComponents < 3 || !ReadFloats(Colors, ColorComponents, ColorValues, OutError))))
        {
            OutError = OutError.IsEmpty() ? FString::Printf(TEXT("a primitive of '%s' has colours of %d components"), *Mesh.Name, ColorComponents) : OutError;
            return false;
        }

        // COLOR_0 multiplies the base colour, white where a primitive has none, normalized integers read as their fraction of the largest
        if (Colors >= 0)
        {
            Mesh.VertexAttributes |= EMeshVertexAttributes::Color;
            if (MaterialIndex >= 0 && SceneMaterials[MaterialIndex] >= 0)
            {
                Scene.Materials[SceneMaterials[MaterialIndex]].bMultiplyVertexColor = true;
            }
        }

        const int32 NumVertices = Data.Accessors[Positions].Count;
        const auto  HasOtherCount = [&](int32 Accessor) { return Accessor >= 0 && Data.Accessors[Accessor].Count != NumVertices; };
        if (HasOtherCount(Normals) || HasOtherCount(Tangents) || HasOtherCount(TexCoords) || HasOtherCount(Colors))
        {
            OutError = FString::Printf(TEXT("a primitive of '%s' has attributes of different lengths"), *Mesh.Name);
            return false;
        }

        TArray<uint32> Elements;
        if (Primitive.Indices >= 0)
        {
            FString Error;
            if (!GLTF::ReadIndices(Data, Primitive.Indices, Elements, Error))
            {
                OutError = FString::Printf(TEXT("the indices of a primitive of '%s' can't be read: %s"), *Mesh.Name, *Error);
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
        if (Primitive.Mode == EGLTFPrimitiveMode::Triangles)
        {
            Triangles = ::Move(Elements);
            if (Triangles.Size() % 3 != 0)
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has a primitive of %d indices, not whole triangles, so its last %d are left out"), *Mesh.Name, Triangles.Size(), Triangles.Size() % 3));
            }

            Triangles.Resize(Triangles.Size() - Triangles.Size() % 3);
        }
        else
        {
            for (int32 Index = 0; Index + 2 < Elements.Size(); ++Index)
            {
                const bool bStrip = Primitive.Mode == EGLTFPrimitiveMode::TriangleStrip;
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

            if (Normals >= 0)
            {
                Vertex.Normal = FVector3(NormalValues[Element * 3 + 0], NormalValues[Element * 3 + 1], NormalValues[Element * 3 + 2]);
            }

            // glTF's bitangent is the cross product times w and points up the image, the engine's points down it as v grows
            if (Tangents >= 0)
            {
                Vertex.Tangent     = FVector3(TangentValues[Element * 4 + 0], TangentValues[Element * 4 + 1], TangentValues[Element * 4 + 2]);
                Vertex.TangentSign = TangentValues[Element * 4 + 3] < 0.0f ? 1.0f : -1.0f;
            }

            if (TexCoords >= 0)
            {
                const float U = TexCoordValues[Element * 2 + 0];
                const float V = TexCoordValues[Element * 2 + 1];

                // KHR_texture_transform: offset, then rotation, then scale, applied to the coordinates in reverse
                Vertex.TexCoord = Coordinate.bTransformed
                    ? FVector2(Coordinate.Offset[0] + CosRotation * Coordinate.Scale[0] * U + SinRotation * Coordinate.Scale[1] * V,
                               Coordinate.Offset[1] - SinRotation * Coordinate.Scale[0] * U + CosRotation * Coordinate.Scale[1] * V)
                    : FVector2(U, V);
            }

            if (Colors >= 0)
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
        ReserveMore(Mesh.Vertices, Normals >= 0 ? NumVertices : Triangles.Size());
        if (Normals >= 0)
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
        bOutHasTangents     = Tangents >= 0 && Normals >= 0;
        return true;
    }

    const FGLTFDocument& Data;
    FString              Filename;
    FString              Directory;
    EMeshImportFlags     Flags;
    FString              SceneName;
    FImportScene&        Scene;

    // Per glTF image, material and mesh: the scene's, -1 for none, and for images -2 until converted
    TArray<int32>                SceneTextures;
    TArray<int32>                SceneMaterials;
    TArray<int32>                SceneMeshes;
    TArray<TArray<int32>>        MeshSlots;
    TArray<FMaterialCoordinates> Coordinates;
    TArray<FString>              Unheard;
};

bool FGLTFImporter::ImportFromFile(const FStringView& InFilename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError)
{
    FModelImportOptions Options;
    Options.Flags = Flags;
    return ImportFromFile(InFilename, Options, OutScene, OutError);
}

bool FGLTFImporter::ImportFromFile(const FStringView& InFilename, const FModelImportOptions& Options, FImportScene& OutScene, FString& OutError)
{
    TRACE_SCOPE(TEXT("glTF: import"));
    const FString Filename = File::NormalizePath(FString(InFilename));

    TArray64<uint8>         Bytes;
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
    if (!FileHandle || !File::ReadFile(FileHandle.Get(), Bytes) || Bytes.IsEmpty())
    {
        OutError = FString::Printf(TEXT("'%s' can't be opened"), *Filename);
        return false;
    }

    FGLTFDocument Data;
    FString       Error;
    if (!GLTF::Read(Bytes.Data(), Bytes.Size(), Data, Error))
    {
        OutError = FString::Printf(TEXT("'%s' can't be read: %s"), *Filename, *Error);
        return false;
    }

    Bytes.Clear();
    for (const FString& Extension : Data.ExtensionsRequired)
    {
        if (IsListed(Extension, SupportedRequiredExtensions, ARRAY_COUNT(SupportedRequiredExtensions)))
        {
            continue;
        }

        const bool bCompressed = IsListed(Extension, CompressedGeometryExtensions, ARRAY_COUNT(CompressedGeometryExtensions));
        OutError = FString::Printf(TEXT("'%s' requires %s, %s"), *Filename, *Extension,
            bCompressed ? TEXT("compressed geometry the importer doesn't decode; export it without compression") : TEXT("an extension the importer doesn't support"));
        return false;
    }

    // Buffers in files are beside the glTF file, and are its companions
    const FString Directory = File::GetDirectoryOf(Filename);
    if (!GLTF::LoadBuffers(Data, Directory, Error))
    {
        OutError = FString::Printf(TEXT("'%s' can't be read: %s"), *Filename, *Error);
        return false;
    }

    for (const FString& Warning : Data.Warnings)
    {
        OutScene.Warnings.Add(FString::Printf(TEXT("'%s': %s"), *Filename, *Warning));
    }

    FString LeftOut;
    for (const FString& Extension : Data.ExtensionsUsed)
    {
        bool bImported = false;
        for (const CHAR_T* Imported : ImportedExtensions)
        {
            bImported = bImported || Extension == Imported;
        }

        LeftOut += bImported ? FString() : FString::Printf(TEXT("%s%s"), LeftOut.IsEmpty() ? TEXT("") : TEXT(", "), *Extension);
    }

    if (!LeftOut.IsEmpty())
    {
        OutScene.Warnings.Add(FString::Printf(TEXT("'%s' uses extensions the import leaves out: %s"), *Filename, *LeftOut));
    }

    FGLTFConverter Converter(Data, Filename, Options, OutScene);
    if (!Converter.Convert(OutError))
    {
        OutError = FString::Printf(TEXT("'%s' can't be imported: %s"), *Filename, *OutError);
        return false;
    }

    for (const FGLTFBuffer& Buffer : Data.Buffers)
    {
        const FString Companion = Buffer.Uri.IsEmpty() || Buffer.Uri.StartsWith(TEXT("data:")) ? FString() : File::NormalizePath(File::CombinePath(Directory, GLTF::DecodeUri(Buffer.Uri)));
        if (!Companion.IsEmpty() && !Companion.Equals(Filename, EStringCaseType::NoCase))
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
