#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"
#include "Core/Json/JsonValue.h"

// An accessor's component type, by glTF's GL constants
enum class EGLTFComponentType : uint16
{
    Byte          = 5120,
    UnsignedByte  = 5121,
    Short         = 5122,
    UnsignedShort = 5123,
    UnsignedInt   = 5125,
    Float         = 5126,
};

// An accessor's element type, by its number of components
enum class EGLTFType : uint8
{
    Scalar,
    Vec2,
    Vec3,
    Vec4,
    Mat2,
    Mat3,
    Mat4,
};

enum class EGLTFPrimitiveMode : uint8
{
    Points        = 0,
    Lines         = 1,
    LineLoop      = 2,
    LineStrip     = 3,
    Triangles     = 4,
    TriangleStrip = 5,
    TriangleFan   = 6,
};

enum class EGLTFAlphaMode : uint8
{
    Opaque,
    Mask,
    Blend,
};

enum class EGLTFLightType : uint8
{
    Directional,
    Point,
    Spot,
};

struct FGLTFBuffer
{
    FString Name;

    /** @brief Its URI as written, a file, a data URI, or empty for a binary file's chunk */
    FString Uri;
    int64   ByteLength = 0;

    /** @brief Its bytes, once read from its data URI, the binary chunk, or its file by GLTF::LoadBuffers */
    TArray64<uint8> Data;
    bool            bLoaded = false;

    /** @brief A meshopt fallback, which only compressed views name and which a decoder doesn't need: it's never loaded */
    bool bFallback = false;
};

// EXT_meshopt_compression's or KHR_meshopt_compression's buffer view, which decodes from its own buffer into the view
struct FGLTFMeshoptCompression
{
    int32   Buffer     = -1;
    int64   ByteOffset = 0;
    int64   ByteLength = 0;
    int32   ByteStride = 0;
    int32   Count      = 0;
    FString Mode;
    FString Filter;
};

struct FGLTFBufferView
{
    FString Name;
    int32   Buffer     = -1;
    int64   ByteOffset = 0;
    int64   ByteLength = 0;

    /** @brief 0 for tightly packed */
    int32 ByteStride = 0;
    int32 Target     = 0;

    bool                    bMeshopt = false;
    FGLTFMeshoptCompression Meshopt;

    /** @brief A compressed view's bytes once GLTF::LoadBuffers decodes them */
    TArray64<uint8> Decoded;
    bool            bDecoded = false;
};

struct FGLTFSparse
{
    int32              Count             = 0;
    int32              IndicesBufferView = -1;
    int64              IndicesByteOffset = 0;
    EGLTFComponentType IndicesComponentType = EGLTFComponentType::UnsignedInt;
    int32              ValuesBufferView  = -1;
    int64              ValuesByteOffset  = 0;
};

struct FGLTFAccessor
{
    FString Name;

    /** @brief -1 where the accessor is all zeros, but for what its sparse values give */
    int32              BufferView    = -1;
    int64              ByteOffset    = 0;
    EGLTFComponentType ComponentType = EGLTFComponentType::Float;
    bool               bNormalized   = false;
    int32              Count         = 0;
    EGLTFType          Type          = EGLTFType::Scalar;
    TArray<double>     Min;
    TArray<double>     Max;

    bool        bSparse = false;
    FGLTFSparse Sparse;
};

struct FGLTFTextureTransform
{
    float Offset[2] = { 0.0f, 0.0f };
    float Rotation  = 0.0f;
    float Scale[2]  = { 1.0f, 1.0f };

    /** @brief The texture coordinates it reads instead of the texture info's, or -1 */
    int32 TexCoord = -1;
};

// A material's reference to a texture
struct FGLTFTextureInfo
{
    int32 Texture  = -1;
    int32 TexCoord = 0;

    /** @brief A normal texture's scale or an occlusion texture's strength */
    float Scale = 1.0f;

    bool                  bHasTransform = false;
    FGLTFTextureTransform Transform;
};

struct FGLTFMaterial
{
    FString Name;

    float            BaseColorFactor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    FGLTFTextureInfo BaseColorTexture;
    float            MetallicFactor  = 1.0f;
    float            RoughnessFactor = 1.0f;
    FGLTFTextureInfo MetallicRoughnessTexture;

    FGLTFTextureInfo NormalTexture;
    FGLTFTextureInfo OcclusionTexture;
    FGLTFTextureInfo EmissiveTexture;
    float            EmissiveFactor[3] = { 0.0f, 0.0f, 0.0f };

    EGLTFAlphaMode AlphaMode   = EGLTFAlphaMode::Opaque;
    float          AlphaCutoff = 0.5f;
    bool           bDoubleSided = false;

    /** @brief KHR_materials_unlit */
    bool bUnlit = false;

    /** @brief KHR_materials_pbrSpecularGlossiness */
    bool             bSpecularGlossiness      = false;
    float            DiffuseFactor[4]         = { 1.0f, 1.0f, 1.0f, 1.0f };
    FGLTFTextureInfo DiffuseTexture;
    float            SpecularGlossinessSpecularFactor[3] = { 1.0f, 1.0f, 1.0f };
    float            GlossinessFactor         = 1.0f;
    FGLTFTextureInfo SpecularGlossinessTexture;

    /** @brief KHR_materials_emissive_strength */
    bool  bEmissiveStrength = false;
    float EmissiveStrength  = 1.0f;

    /** @brief KHR_materials_ior */
    bool  bIor = false;
    float Ior  = 1.5f;

    /** @brief KHR_materials_transmission */
    bool             bTransmission      = false;
    float            TransmissionFactor = 0.0f;
    FGLTFTextureInfo TransmissionTexture;

    /** @brief KHR_materials_volume; an attenuation distance of 0 is infinite */
    bool             bVolume             = false;
    float            ThicknessFactor     = 0.0f;
    FGLTFTextureInfo ThicknessTexture;
    float            AttenuationDistance = 0.0f;
    float            AttenuationColor[3] = { 1.0f, 1.0f, 1.0f };

    /** @brief KHR_materials_specular */
    bool             bSpecular              = false;
    float            SpecularFactor         = 1.0f;
    FGLTFTextureInfo SpecularTexture;
    float            SpecularColorFactor[3] = { 1.0f, 1.0f, 1.0f };
    FGLTFTextureInfo SpecularColorTexture;

    /** @brief KHR_materials_clearcoat */
    bool             bClearcoat               = false;
    float            ClearcoatFactor          = 0.0f;
    FGLTFTextureInfo ClearcoatTexture;
    float            ClearcoatRoughnessFactor = 0.0f;
    FGLTFTextureInfo ClearcoatRoughnessTexture;
    FGLTFTextureInfo ClearcoatNormalTexture;

    /** @brief KHR_materials_sheen */
    bool             bSheen               = false;
    float            SheenColorFactor[3]  = { 0.0f, 0.0f, 0.0f };
    FGLTFTextureInfo SheenColorTexture;
    float            SheenRoughnessFactor = 0.0f;
    FGLTFTextureInfo SheenRoughnessTexture;

    /** @brief KHR_materials_iridescence */
    bool             bIridescence                = false;
    float            IridescenceFactor           = 0.0f;
    FGLTFTextureInfo IridescenceTexture;
    float            IridescenceIor              = 1.3f;
    float            IridescenceThicknessMinimum = 100.0f;
    float            IridescenceThicknessMaximum = 400.0f;
    FGLTFTextureInfo IridescenceThicknessTexture;

    /** @brief KHR_materials_diffuse_transmission */
    bool             bDiffuseTransmission             = false;
    float            DiffuseTransmissionFactor        = 0.0f;
    FGLTFTextureInfo DiffuseTransmissionTexture;
    float            DiffuseTransmissionColorFactor[3] = { 1.0f, 1.0f, 1.0f };
    FGLTFTextureInfo DiffuseTransmissionColorTexture;

    /** @brief KHR_materials_anisotropy */
    bool             bAnisotropy         = false;
    float            AnisotropyStrength  = 0.0f;
    float            AnisotropyRotation  = 0.0f;
    FGLTFTextureInfo AnisotropyTexture;

    /** @brief KHR_materials_dispersion */
    bool  bDispersion = false;
    float Dispersion  = 0.0f;

    FJsonValue Extras;
};

struct FGLTFSampler
{
    FString Name;

    /** @brief GL's filters, 0 where the file gives none, and wraps, 10497 (repeat) by default */
    int32 MagFilter = 0;
    int32 MinFilter = 0;
    int32 WrapS     = 10497;
    int32 WrapT     = 10497;
};

struct FGLTFTexture
{
    FString Name;
    int32   Sampler = -1;

    /** @brief The image the texture reads, or -1; and the ones KHR_texture_basisu and EXT_texture_webp give */
    int32 Source      = -1;
    int32 BasisuSource = -1;
    int32 WebpSource  = -1;
};

struct FGLTFImage
{
    FString Name;

    /** @brief Its URI as written, a file or a data URI, or else its buffer view */
    FString Uri;
    int32   BufferView = -1;
    FString MimeType;
};

// A vertex attribute: its semantic name, such as POSITION or TEXCOORD_1, and its accessor
struct FGLTFAttribute
{
    FString Name;
    int32   Accessor = -1;
};

struct FGLTFDracoCompression
{
    int32                  BufferView = -1;
    TArray<FGLTFAttribute> Attributes;
};

// KHR_materials_variants: the material a primitive takes for some of the file's variants
struct FGLTFVariantMapping
{
    int32         Material = -1;
    TArray<int32> Variants;
};

struct FGLTFPrimitive
{
    TArray<FGLTFAttribute>         Attributes;
    int32                          Indices  = -1;
    int32                          Material = -1;
    EGLTFPrimitiveMode             Mode     = EGLTFPrimitiveMode::Triangles;
    TArray<TArray<FGLTFAttribute>> Targets;

    bool                        bDraco = false;
    FGLTFDracoCompression       Draco;
    TArray<FGLTFVariantMapping> VariantMappings;

    FJsonValue Extras;

    /** @return Returns the accessor of an attribute by name, or -1 */
    NODISCARD SOURCEFORMATS_API int32 FindAttribute(const CHAR_T* Name) const;
};

struct FGLTFMesh
{
    FString                Name;
    TArray<FGLTFPrimitive> Primitives;

    /** @brief The morph targets' default weights */
    TArray<float> Weights;

    FJsonValue Extras;
};

struct FGLTFNode
{
    FString Name;

    /** @brief A matrix where the file gives one, column by column as glTF writes it; else translation, rotation (x, y, z, w) and scale */
    bool  bHasMatrix     = false;
    float Matrix[16]     = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f };
    float Translation[3] = { 0.0f, 0.0f, 0.0f };
    float Rotation[4]    = { 0.0f, 0.0f, 0.0f, 1.0f };
    float Scale[3]       = { 1.0f, 1.0f, 1.0f };

    TArray<int32> Children;

    /** @brief The node it hangs from, -1 for none, found from the children lists */
    int32 Parent = -1;

    int32         Mesh   = -1;
    int32         Skin   = -1;
    int32         Camera = -1;
    TArray<float> Weights;

    /** @brief KHR_lights_punctual's light */
    int32 Light = -1;

    /** @brief EXT_mesh_gpu_instancing's attributes, such as TRANSLATION, ROTATION and SCALE */
    bool                   bGpuInstancing = false;
    TArray<FGLTFAttribute> InstancingAttributes;

    FJsonValue Extras;
};

struct FGLTFSkin
{
    FString       Name;
    int32         InverseBindMatrices = -1;
    int32         Skeleton            = -1;
    TArray<int32> Joints;
};

struct FGLTFCamera
{
    FString Name;
    bool    bOrthographic = false;

    /** @brief A perspective camera's aspect ratio, 0 where it gives none, and its vertical field of view; its far plane, 0 for infinite */
    float AspectRatio = 0.0f;
    float YFov        = 0.0f;
    float ZFar        = 0.0f;
    float ZNear       = 0.0f;

    /** @brief An orthographic camera's half width and half height */
    float XMag = 0.0f;
    float YMag = 0.0f;
};

struct FGLTFLight
{
    FString        Name;
    EGLTFLightType Type      = EGLTFLightType::Point;
    float          Color[3]  = { 1.0f, 1.0f, 1.0f };
    float          Intensity = 1.0f;

    /** @brief 0 for no limit */
    float Range = 0.0f;

    float InnerConeAngle = 0.0f;
    float OuterConeAngle = 0.785398163f;
};

struct FGLTFAnimationChannel
{
    int32   Sampler = -1;
    int32   Node    = -1;
    FString Path;
};

struct FGLTFAnimationSampler
{
    int32   Input  = -1;
    int32   Output = -1;
    FString Interpolation;
};

struct FGLTFAnimation
{
    FString                       Name;
    TArray<FGLTFAnimationChannel> Channels;
    TArray<FGLTFAnimationSampler> Samplers;
};

struct FGLTFScene
{
    FString       Name;
    TArray<int32> Nodes;
};

struct FGLTFDocument
{
    FString Generator;
    FString Version;

    TArray<FGLTFBuffer>     Buffers;
    TArray<FGLTFBufferView> BufferViews;
    TArray<FGLTFAccessor>   Accessors;
    TArray<FGLTFMesh>       Meshes;
    TArray<FGLTFNode>       Nodes;
    TArray<FGLTFScene>      Scenes;
    TArray<FGLTFSkin>       Skins;
    TArray<FGLTFCamera>     Cameras;
    TArray<FGLTFMaterial>   Materials;
    TArray<FGLTFTexture>    Textures;
    TArray<FGLTFImage>      Images;
    TArray<FGLTFSampler>    Samplers;
    TArray<FGLTFAnimation>  Animations;
    TArray<FGLTFLight>      Lights;

    /** @brief KHR_materials_variants' names */
    TArray<FString> Variants;

    /** @brief The default scene, or -1 */
    int32 Scene = -1;

    TArray<FString> ExtensionsUsed;
    TArray<FString> ExtensionsRequired;

    /** @brief The extensions used that aren't read, which a reader can list in one warning */
    TArray<FString> UnknownExtensions;

    /** @brief What the file does that the specification doesn't allow but that's read anyway, as the reference decoders read it */
    TArray<FString> Warnings;

    FJsonValue Extras;
};

struct SOURCEFORMATS_API GLTF
{
    /** @return Returns true when the bytes are a binary glTF file, starting with its magic */
    NODISCARD static bool IsBinary(const uint8* Data, int64 Size);

    /**
     * @brief Read a glTF 2.0 file, its JSON or a binary file's JSON and BIN chunks: every object of the specification and every extension
     * KHR_ and EXT_ list that describes materials, textures, lights, instancing, variants and compression, each index checked against
     * what it names. Data URIs are decoded and the binary chunk becomes the first buffer; buffers in files are left for LoadBuffers.
     * What isn't a glTF 2.0 file, or names what it doesn't have, is refused with the reason in OutError
     */
    static bool Read(const uint8* Data, int64 Size, FGLTFDocument& OutDocument, FString& OutError);

    /**
     * @brief Read the buffers whose URIs name files, relative to Directory with their percent escapes decoded, but meshopt's fallbacks; then
     * decode every EXT_meshopt_compression and KHR_meshopt_compression view, which reads its own bytes from then on
     */
    static bool LoadBuffers(FGLTFDocument& Document, const FString& Directory, FString& OutError);

    /** @brief A URI with its percent escapes decoded, as a relative file path */
    NODISCARD static FString DecodeUri(const FString& Uri);

    /** @brief A data URI's bytes, which must be base64; false where they aren't */
    static bool DecodeDataUri(const FString& Uri, TArray64<uint8>& OutBytes, FString* OutMimeType = nullptr);

    /** @return Returns the bytes a buffer view covers, a compressed one's decoded, or nullptr where they aren't loaded or decoded */
    NODISCARD static const uint8* GetBufferViewData(const FGLTFDocument& Document, int32 BufferView);

    /** @return Returns the number of components of an accessor's type */
    NODISCARD static int32 GetNumComponents(EGLTFType Type);

    /**
     * @brief An accessor's elements as floats, NumComponents each, normalized integers as their fraction of the largest, signed ones not below
     * -1, and sparse values applied; false where the accessor has another number of components or its views don't hold it
     */
    static bool ReadFloats(const FGLTFDocument& Document, int32 Accessor, int32 NumComponents, TArray<float>& OutValues, FString& OutError);

    /** @brief An accessor of unsigned integers as indices; false for one of other components or whose views don't hold it */
    static bool ReadIndices(const FGLTFDocument& Document, int32 Accessor, TArray<uint32>& OutIndices, FString& OutError);
};
