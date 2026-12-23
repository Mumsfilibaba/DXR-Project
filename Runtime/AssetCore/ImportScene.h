#pragma once
#include "Core/Math/Matrix4.h"
#include "AssetCore/MaterialDescription.h"
#include "AssetCore/MeshData.h"
#include "AssetCore/GeometryCacheAsset.h"
#include "Core/Containers/SharedPtr.h"

struct EMaterialTexture
{
    enum Type
    {
        Diffuse = 0,
        Normal,
        Specular,
        Emissive,
        AmbientOcclusion,
        Roughness,
        Metallic,
        AlphaMask,

        /** @brief Light let through a thin surface such as a leaf, kept in the material's reserved slot until the renderer takes it */
        Translucency,
        /** @brief How much light passes through, refracted, as glTF's transmission texture; opacity reads it inverted */
        Transmission,
        /** @brief A height or displacement map, its red read as the height parallax marches */
        Height,
        Count
    };
};

struct FMaterialSourceRoute
{
    FMaterialSourceRoute() = default;

    FMaterialSourceRoute(EMaterialTexture::Type InTexture, ETextureChannel InChannel, bool bInInvert = false)
        : Texture(InTexture)
        , Channel(InChannel)
        , bInvert(bInInvert)
    {
    }

    bool IsRouted() const
    {
        return Texture < EMaterialTexture::Count;
    }

    EMaterialTexture::Type Texture = EMaterialTexture::Count;
    ETextureChannel        Channel = ETextureChannel::R;
    bool                   bInvert = false;
};

struct FImportTexture
{
    /** @brief The image file on disk, or for an image embedded in the source a path beside the source naming it, such as "Car/wheel.png" */
    FString SourcePath;

    /** @brief The encoded image of an embedded texture, such as a glTF data URI or a GLB buffer view; empty for a file on disk */
    TArray64<uint8> EmbeddedData;

    /** @brief The source says the image's colour is linear, as UsdUVTexture's raw colour space does, so a colour texture isn't read as sRGB */
    bool bLinear = false;
};

struct FImportUDIMTile
{
    /** @brief The material texture the tile is part of, its UDIM number from 1001, and its scene texture */
    EMaterialTexture::Type Slot    = EMaterialTexture::Diffuse;
    int32                  Tile    = 1001;
    int32                  Texture = -1;
};

struct FImportMaterial
{
    FImportMaterial();

    FString              Name;

    /** @brief The scene texture each source texture is, or -1 for none */
    int32                Textures[EMaterialTexture::Count];
    FMaterialSourceRoute Routes[EMaterialScalar::Count];
    FVector3             Diffuse;
    float                AmbientFactor;
    float                Roughness;
    float                Metallic;

    /** @brief Multiplies the opacity the alpha test compares with its cutoff of 0.5, so a source cutoff c becomes a factor of 0.5 / c */
    float                Opacity;

    /** @brief The source blends with its opacity; the import settings say whether the material is translucent or alpha-tested */
    bool                 bAlphaBlend;

    /**
     * @brief The source declares no transparency, but its base colour's alpha may hold some, as foliage exported without a transparency map
     * does: the import blends with it as with a declared one when enough of the texture is clear
     */
    bool                 bAlphaFromBaseColor;
    /** @brief The source multiplies the base colour by the vertices' colours, as glTF does with COLOR_0 */
    bool                 bMultiplyVertexColor;
    /** @brief Light the surface gives off: the colour, linear, times the intensity, times the emissive texture where it has one */
    FVector3             EmissiveColor;
    float                EmissiveIntensity;

    /** @brief How strongly the normal texture bends the surface, 1 as it's written, and how much the occlusion texture darkens it */
    float                NormalScale;
    float                OcclusionStrength;

    /** @brief A volume's thickness, in the mesh's units, and the distance its light travels before it's the attenuation colour, 0 for no limit */
    float                Thickness;
    float                AttenuationDistance;
    FVector3             AttenuationColor;

    /** @brief How the textures are filtered when magnified, as the base colour's sampler, or else the first, filters */
    EMaterialTextureFilter Filter;
    /** @brief How much light passes through the surface, refracted by IndexOfRefraction, from 0 to 1; a transmission texture's route is opacity's */
    float                Transmission;
    float                IndexOfRefraction;
    /** @brief How the textures wrap: the base colour's, or else the first texture's that says, as a material has one sampler; see SetTextureWrap */
    EMaterialTextureWrap WrapU;
    EMaterialTextureWrap WrapV;
    int32                WrapTexture;

    EMaterialFlags       MaterialFlags;

    /** @brief Every tile of a texture split into UDIM tiles, the lowest of which is the texture its slot shows until the engine samples tiles */
    TArray<FImportUDIMTile> UDIMTiles;
};

enum class EImportLightType : uint8
{
    Directional,
    Point,
    Spot,
};

// The emitter a light is in its source, which the engine's light types approximate
enum class EImportLightShape : uint8
{
    Point,
    Sphere,
    Disk,
    Rect,
    Cylinder,
    Distant,
};

struct FImportLight
{
    FString           Name;
    EImportLightType  Type = EImportLightType::Point;
    EImportLightShape Shape = EImportLightShape::Point;
    FVector3          Color = FVector3(1.0f, 1.0f, 1.0f);

    /**
     * @brief The emitter's size in metres: a sphere's, disk's or cylinder's radius, a rect's width and height, a cylinder's length, and a
     * distant light's angular diameter in radians
     */
    float             Radius = 0.0f;
    float             Width  = 0.0f;
    float             Height = 0.0f;
    float             Length = 0.0f;
    float             Angle  = 0.0f;

    /** @brief In candela for point and spot lights and in lux for directional ones, as glTF's KHR_lights_punctual has them */
    float            Intensity = 1.0f;

    /** @brief Where the light reaches zero, or 0 for no limit */
    float            Range = 0.0f;

    /** @brief A spot light's cone angles from its axis, in radians */
    float            InnerConeAngle = 0.0f;
    float            OuterConeAngle = 0.785398163f;
};

struct FImportCamera
{
    FString Name;
    bool    bOrthographic = false;

    /** @brief A perspective camera's vertical field of view in radians, and its aspect ratio or 0 for the viewport's */
    float   VerticalFov = 0.785398163f;
    float   AspectRatio = 0.0f;

    /** @brief An orthographic camera's half width and half height */
    float   OrthographicWidth  = 1.0f;
    float   OrthographicHeight = 1.0f;

    /** @brief The far plane is 0 for an infinite perspective projection */
    float   NearPlane = 0.01f;
    float   FarPlane  = 0.0f;
};

struct FImportNode
{
    FString       Name;

    /** @brief The parent node, which comes before this one in the scene, or -1 for a root */
    int32         Parent = -1;

    /** @brief Relative to the parent, for row vectors like every FMatrix4 */
    FMatrix4      LocalTransform = FMatrix4::Identity();

    /** @brief The scene mesh the node places, or -1 for none */
    int32         Mesh = -1;

    /** @brief The scene material of each of the mesh's material slots, which its submeshes' MaterialIndex picks, or -1 for none */
    TArray<int32> Materials;

    /**
     * @brief The scene light and camera the node places, or -1 for none. They look down the node's -Z axis as the source has it, which is
     * +Z once the import mirrors the scene into the engine's left-handed space
     */
    int32         Light  = -1;
    int32         Camera = -1;

    /** @brief The scene volume the node places, or -1 for none */
    int32         Volume = -1;

    /** @brief The scene geometry cache the node plays, or -1 for none; the node's mesh is then the cache's first frame */
    int32         GeometryCache = -1;

    /** @brief Part of an instancer's prototype, placed only through its instances */
    bool          bPrototype = false;

    /** @brief The mesh it places, or would place, is skinned in the source, imported static in its bind pose */
    bool          bSkinned = false;
};

struct FImportEnvironment
{
    FString Name;

    /** @brief The panorama a dome light shows, which imports as an environment asset; one in a package a path beside the package naming it */
    FString SourcePath;

    /** @brief The encoded panorama of one in a package; empty for a file on disk */
    TArray64<uint8> EmbeddedData;

    /** @brief The dome light's node, or -1 for one the source has no node for, which every import takes */
    int32 Node = -1;

    /** @brief The dome light's intensity, its exposure applied */
    float    Intensity = 1.0f;

    /**
     * @brief The turn from the panorama's own frame, OpenEXR's latitude-longitude one with its pole along +Y and longitude 0 along +Z, to
     * the engine's world space, mirrored as the scene is; the scene that places the sky applies it
     */
    FMatrix4 Orientation = FMatrix4::Identity();
};

struct FImportVolumeField
{
    /** @brief The field's name on its volume, such as density */
    FString Name;

    /** @brief The grid it reads from its files, by name, and by index among grids of that name */
    FString GridName;
    int32   GridIndex = 0;

    /** @brief Its file, or for a field that changes over time a file per time sample, with each sample's time in seconds */
    TArray<FString> SourcePaths;
    TArray<double>  Times;
};

struct FImportVolume
{
    FString Name;

    /** @brief The grids the volume reads, which a volume importer such as the OpenVDB one turns into volume assets */
    TArray<FImportVolumeField> Fields;
};

struct FImportInstancer
{
    FString Name;

    /** @brief The node whose space the instances are in */
    int32 Node = -1;

    /** @brief Each prototype's root node, under the instancer's node with the root's own transform */
    TArray<int32> Prototypes;

    /** @brief Per instance, in the instancer node's space: its prototype, position, rotation as a quaternion (x, y, z, w) and scale */
    TArray<int32>    ProtoIndices;
    TArray<FVector3> Positions;
    TArray<FVector4> Orientations;
    TArray<FVector3> Scales;
};

// An animation the source holds, imported as a stub until assets can hold one: its name, the time it spans in seconds, and what it moves
struct FImportAnimation
{
    FString Name;
    double  StartTime = 0.0;
    double  EndTime   = 0.0;

    /** @brief The paths of the nodes it moves, as the Nodes setting names them, such as "Building/Door" */
    TArray<FString> AnimatedNodes;

    /** @brief For a skeleton's animation: the skeleton as the source names it, its joints, the joints and blend shapes the animation poses, and the nodes of the prims it skins */
    FString         Skeleton;
    TArray<FString> SkeletonJoints;
    TArray<FString> AnimatedJoints;
    TArray<FString> BlendShapes;
    TArray<FString> SkinnedNodes;
};

// Gives a deforming mesh's frames, in the engine's space as the import made the rest of the scene, for the factory to write a geometry
// cache from once the import is done
class IGeometryCacheFrameSource
{
public:
    virtual ~IGeometryCacheFrameSource() = default;

    /** @brief Read a frame; OutWarnings receives what reading it left out or worked around, which the factory adds to the import once each */
    virtual bool ReadFrame(int32 Index, FGeometryCacheSourceFrame& OutFrame, TArray<FString>& OutWarnings, FString& OutError) = 0;

    /** @return Returns true when reading frames touches nothing another source of the same import reads, so several are read at once */
    NODISCARD virtual bool IsIndependent() const
    {
        return false;
    }
};

// A mesh whose points change over time: what its cache holds, its material slots named, and where its frames come from
struct FImportGeometryCache
{
    FString                               Name;
    FGeometryCacheDesc                    Desc;
    TSharedPtr<IGeometryCacheFrameSource> Source;
};

struct FImportScene
{
    TArray<FImportNode>     Nodes;

    /** @brief In the local space of the nodes that place them, each once however many nodes do */
    TArray<FMeshData>       Meshes;
    TArray<FImportMaterial> Materials;
    TArray<FImportTexture>  Textures;
    TArray<FImportLight>    Lights;
    TArray<FImportCamera>   Cameras;

    /** @brief Instancers, such as USD's PointInstancers, which place their prototypes many times without a node for each */
    TArray<FImportInstancer> Instancers;

    /** @brief Skies the source lights the scene with, such as USD's dome lights */
    TArray<FImportEnvironment> Environments;

    /** @brief Volumes whose grids live in files of their own, such as USD's volumes of OpenVDB fields */
    TArray<FImportVolume> Volumes;

    /** @brief Animations of the nodes' transforms, which import as stub animation assets */
    TArray<FImportAnimation> Animations;

    /** @brief Meshes whose points change over time, which nodes play through their GeometryCache */
    TArray<FImportGeometryCache> GeometryCaches;

    /** @brief What the importer left out or changed, shown with the import's result */
    TArray<FString>         Warnings;

    /** @brief Files besides the source and its textures that the import read, such as a glTF's buffers, which a reimport watches */
    TArray<FString>         CompanionFiles;

    /**
     * @brief The turn the importer gave the source's space to stand it up in the engine's, before mirroring it, for row vectors: its up
     * axis to +Y, such as an FBX's axes or a Z-up USD stage's; identity for a source taken as Y-up
     */
    FMatrix4                SourceBasis = FMatrix4::Identity();

    /** @brief The importer made the meshes' normals from their smoothing groups, as NormalsFromSmoothingGroups asks */
    bool                    bSmoothingGroups = false;
};

struct ASSETCORE_API ImportScenes
{
    /**
     * @brief Give the material a texture's wrap: the base colour's wins, and another's is taken until it does
     * @return Returns false where the material wraps otherwise than this texture, which it can't, having one sampler
     */
    static bool SetTextureWrap(FImportMaterial& Material, EMaterialTexture::Type Texture, EMaterialTextureWrap WrapU, EMaterialTextureWrap WrapV);

    /** @brief A face's corners as triangles in its own winding: a quad split from its first corner unless that turns a triangle over, and ear
     *  clipping in the face's plane for a larger face, which may have holes bridged to its outline by edges used twice. OutCorners gets three
     *  corner numbers, counted within the face, per triangle */
    static void TriangulatePolygon(const TArray<double>& Points, const int32* FacePoints, int32 NumCorners, TArray<int32>& OutCorners);

    /** @brief A frame of triangles as the engine's mesh: a submesh per slot, each with its own vertices welded where position, normal and UV
     *  all match. Normals are taken as they are, and tangents are left to the caller, who may still mirror the mesh */
    NODISCARD static FMeshData MakeMesh(const FString& Name, const FGeometryCacheSourceFrame& Frame, int32 NumSlots);

    /** @brief Gives a frame the UVs and velocities its cache holds in every frame, zero where it has none, and takes away what the cache has not */
    static void FitFrame(FGeometryCacheSourceFrame& Frame, const FGeometryCacheDesc& Desc);

    /** @return Returns the node's transform relative to the scene: its local transform followed by its parents' */
    NODISCARD static FMatrix4 GetWorldTransform(const FImportScene& Scene, int32 NodeIndex);

    /**
     * @return Returns Transform for a scene mirrored along Axis (0, 1 or 2 for X, Y or Z), whose meshes are mirrored the same way,
     * such as by FMeshData::ReverseHandedness, so the mirrored scene places them where the original did, mirrored
     */
    NODISCARD static FMatrix4 MirrorTransform(const FMatrix4& Transform, int32 Axis);

    /**
     * @brief Change every space of the scene by a basis for row vectors, a turn between axes times a uniform scale: points and translations
     * by it, directions by its turn, transforms conjugated, instances' orientations turned and scales swapped with their axes, skies' turns
     * and geometry caches' frames as they're read. Lights and cameras keep the -Z their nodes aim them down, as yet
     */
    static void ChangeBasis(FImportScene& Scene, const FMatrix4& Basis);

    /**
     * @return Returns the mesh the node places, named after the node, with the node's transform relative to the scene applied and
     * its submeshes' MaterialIndex turned from the node's slots into scene materials
     */
    NODISCARD static FMeshData BakeNodeMesh(const FImportScene& Scene, int32 NodeIndex);

    /** @return Returns the mesh the node places with Transform applied instead of its transform relative to the scene */
    NODISCARD static FMeshData BakeNodeMesh(const FImportScene& Scene, int32 NodeIndex, const FMatrix4& Transform);
};
