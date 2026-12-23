#include "Core/Containers/Map.h"
#include "Core/Filesystem/File.h"
#include "Core/Math/Math.h"
#include "Core/Math/Matrix4.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Misc/OutputDeviceManager.h"
#include "Core/Platform/PlatformFile.h"
#include "AssetCore/VertexWelder.h"
#include "AssetCore/ModelImporters/FBXImporter.h"
#include "AssetCore/TextureAssetFactory.h"
#include "AssetCore/ModelAssetFactory.h"
#include "FormatFBX/FBX.h"
#include "FormatFBX/FBXScene.h"

// A material property's texture as the import reads it into the material's slots
struct FFBXTextureSlot
{
    const CHAR_T*          Property;
    EMaterialTexture::Type Slot;
};

// FBX gives its units as centimetres per unit, and the engine works in metres
static constexpr float CENTIMETRES_PER_METRE = 100.0f;

// The properties a texture fills a slot through: a classic FBX material's, then 3ds Max's Physical Material's, whose bump map is a normal map
// unless its texture's name says otherwise, and Blender's, which puts roughness on the shininess and metalness on the reflection factor
static constexpr FFBXTextureSlot PHYSICAL_TEXTURE_SLOTS[] =
{
    { TEXT("3dsMax|Parameters|base_color_map"),   EMaterialTexture::Diffuse },
    { TEXT("3dsMax|Parameters|roughness_map"),    EMaterialTexture::Roughness },
    { TEXT("3dsMax|Parameters|metalness_map"),    EMaterialTexture::Metallic },
    { TEXT("3dsMax|Parameters|normalCamera"),     EMaterialTexture::Normal },
    { TEXT("3dsMax|Parameters|bump_map"),         EMaterialTexture::Normal },
    { TEXT("3dsMax|Parameters|cutout_map"),       EMaterialTexture::AlphaMask },
    { TEXT("3dsMax|Parameters|transparency_map"), EMaterialTexture::Transmission },
    { TEXT("3dsMax|Parameters|emit_color_map"),   EMaterialTexture::Emissive },
    { TEXT("3dsMax|Parameters|displacement_map"), EMaterialTexture::Height },
};

static constexpr FFBXTextureSlot BLENDER_TEXTURE_SLOTS[] =
{
    { TEXT("ShininessExponent"), EMaterialTexture::Roughness },
    { TEXT("Shininess"),         EMaterialTexture::Roughness },
    { TEXT("ReflectionFactor"),  EMaterialTexture::Metallic },
};

static constexpr FFBXTextureSlot TEXTURE_SLOTS[] =
{
    { TEXT("DiffuseColor"),  EMaterialTexture::Diffuse },
    { TEXT("NormalMap"),     EMaterialTexture::Normal },
    { TEXT("Bump"),          EMaterialTexture::Normal },
    { TEXT("3dsMax|maps|texmap_bump"), EMaterialTexture::Normal },
    { TEXT("SpecularColor"), EMaterialTexture::Specular },
    { TEXT("EmissiveColor"), EMaterialTexture::Emissive },
    { TEXT("AmbientColor"),  EMaterialTexture::AmbientOcclusion },
    { TEXT("DisplacementColor"),  EMaterialTexture::Height },
    { TEXT("TransparentColor"),   EMaterialTexture::AlphaMask },
    { TEXT("TransparencyFactor"), EMaterialTexture::AlphaMask },
};

// Whether a property holds a height map as often as a normal map, which its texture's name then tells
static bool IsBumpProperty(const FString& Property)
{
    return Property == TEXT("Bump") || Property == TEXT("3dsMax|maps|texmap_bump") || Property == TEXT("3dsMax|Parameters|bump_map");
}

// A film format's gate in inches, a camera's film when it names a format and no size
struct FFBXApertureFormat
{
    double Width;
    double Height;
};

// FbxCamera::EApertureFormat's gates, custom first; the anamorphic one squeezes its width by 2
static constexpr FFBXApertureFormat APERTURE_FORMATS[] =
{
    { 0.816, 0.612 },
    { 0.404, 0.295 },
    { 0.493, 0.292 },
    { 0.864, 0.630 },
    { 0.816, 0.612 },
    { 0.980, 0.735 },
    { 0.825, 0.446 },
    { 0.864, 0.732 },
    { 2.066, 0.906 },
    { 1.485, 0.991 },
    { 2.080, 1.480 },
    { 2.772, 2.072 },
};

static constexpr int64  ANAMORPHIC_APERTURE_FORMAT = 7;
static constexpr double MILLIMETRES_PER_INCH       = 25.4;
static constexpr double DEGREES_TO_RADIANS         = 3.14159265358979323846 / 180.0;

// Maya's orthographic camera is 30 units wide at a zoom of 1; Blender writes its orthographic scale, the width in metres, as the zoom
static constexpr double ORTHOGRAPHIC_UNITS_PER_ZOOM = 30.0;

// FBX aims a camera down its node's +X axis with +Y up and a light down -Y with -Z up, where the import's nodes aim both down -Z with +Y
// up, as Blender turns them. Each row is where a node axis of the import's points in the FBX node's space
static constexpr double CAMERA_AIM[3][3] = { { 0.0, 0.0, 1.0 }, { 0.0, 1.0, 0.0 }, { -1.0, 0.0, 0.0 } };
static constexpr double LIGHT_AIM[3][3]  = { { 1.0, 0.0, 0.0 }, { 0.0, 0.0, -1.0 }, { 0.0, 1.0, 0.0 } };

// The turn a model's node takes to aim its light or camera as the import does, or its inverse, the identity for other models
static FDoubleMatrix GetAimCorrection(const FFBXObject& Model, bool bInverse)
{
    const double (*Aim)[3] = Model.SubClass == TEXT("Camera") ? CAMERA_AIM : Model.SubClass == TEXT("Light") ? LIGHT_AIM : nullptr;
    FDoubleMatrix Correction = DoubleMatrix::MakeIdentity();
    for (int32 Row = 0; Aim && Row < 3; ++Row)
    {
        for (int32 Column = 0; Column < 3; ++Column)
        {
            Correction.M[Row][Column] = bInverse ? Aim[Column][Row] : Aim[Row][Column];
        }
    }

    return Correction;
}

static FMatrix4 ToMatrix4(const FDoubleMatrix& Matrix)
{
    FMatrix4 Result;
    for (int32 Row = 0; Row < 4; ++Row)
    {
        for (int32 Column = 0; Column < 4; ++Column)
        {
            Result.M[Row][Column] = static_cast<float>(Matrix.M[Row][Column]);
        }
    }

    return Result;
}

// An opacity texture's route: the base colour's own alpha where it's the same image, else its red
static void RouteOpacity(FImportMaterial& Data, int32 AlphaTexture)
{
    if (AlphaTexture >= 0 && AlphaTexture == Data.Textures[EMaterialTexture::Diffuse])
    {
        Data.Textures[EMaterialTexture::AlphaMask] = -1;
        Data.Routes[EMaterialScalar::Opacity]      = FMaterialSourceRoute(EMaterialTexture::Diffuse, ETextureChannel::A);
    }
    else if (AlphaTexture >= 0)
    {
        Data.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute(EMaterialTexture::AlphaMask, ETextureChannel::R);
    }
}

// A scalar a texture routes takes a factor of 1, as a routed texture is scaled by it; without one, the value
static void RouteScalar(FImportMaterial& Data, EMaterialScalar::Type Scalar, EMaterialTexture::Type Texture, bool bInvert, float& OutFactor, double Value)
{
    if (Data.Textures[Texture] >= 0)
    {
        Data.Routes[Scalar] = FMaterialSourceRoute(Texture, ETextureChannel::R, bInvert);
        OutFactor = 1.0f;
        return;
    }

    OutFactor = static_cast<float>(Math::Clamp(Value, 0.0, 1.0));
}

static double GetShininessRoughness(double Exponent)
{
    return Math::Clamp(1.0 - Math::Sqrt(Math::Max(Exponent, 0.0)) / 10.0, 0.0, 1.0);
}

static const FFBXLayerElement* FindElement(const FFBXMesh& Mesh, const CHAR_T* Type, int32 TypedIndex)
{
    for (const FFBXLayerElement& Element : Mesh.Elements)
    {
        if (Element.Type == Type && (TypedIndex < 0 || Element.TypedIndex == TypedIndex))
        {
            return &Element;
        }
    }

    return nullptr;
}

// A layer element that gives every polygon vertex a value or none, as ResolveElement accepts one, or nullptr for one it refuses, so each
// corner's value can be looked up where it's needed rather than copied per corner
static const FFBXLayerElement* CheckCornerElement(const FFBXMesh& Mesh, const FFBXLayerElement* Element)
{
    if (!Element || Element->NumComponents <= 0)
    {
        return nullptr;
    }

    const int32 NumCorners  = Mesh.PolygonVertices.Size();
    const int32 NumPolygons = Mesh.PolygonStarts.Size() - 1;
    int32       MaxSource   = -1;
    switch (Element->Mapping)
    {
        case EFBXMapping::ByPolygonVertex: MaxSource = NumCorners - 1; break;
        case EFBXMapping::ByPolygon:       MaxSource = NumCorners > 0 ? NumPolygons - 1 : -1; break;
        case EFBXMapping::AllSame:         MaxSource = NumCorners > 0 ? 0 : -1; break;
        case EFBXMapping::ByControlPoint:
        {
            for (int32 Point : Mesh.PolygonVertices)
            {
                MaxSource = Math::Max(MaxSource, Point);
            }

            break;
        }

        default: return nullptr;
    }

    const int32 NumSources = Element->Reference == EFBXReference::IndexToDirect ? Element->Indices.Size() : Element->Values.Size() / Element->NumComponents;
    return NumCorners > 0 && MaxSource < NumSources ? Element : nullptr;
}

// A component of the value a corner of Polygon reads from a checked element, zero where its index is -1
static float GetCornerComponent(const FFBXMesh& Mesh, const FFBXLayerElement& Element, int32 Corner, int32 Polygon, int32 Component)
{
    int32 Source = Corner;
    if (Element.Mapping == EFBXMapping::AllSame)
    {
        Source = 0;
    }
    else if (Element.Mapping == EFBXMapping::ByControlPoint)
    {
        Source = Mesh.PolygonVertices[Corner];
    }
    else if (Element.Mapping == EFBXMapping::ByPolygon)
    {
        Source = Polygon;
    }

    const int32 Value = Element.Reference == EFBXReference::IndexToDirect ? Element.Indices[Source] : Source;
    return Value >= 0 ? static_cast<float>(Element.Values[Value * Element.NumComponents + Component]) : 0.0f;
}

// A polygon's normal as Newell's method gives it, as long as twice its area
static FVector3 GetPolygonNormal(const FFBXMesh& Mesh, int32 Polygon)
{
    const int32 First  = Mesh.PolygonStarts[Polygon];
    const int32 Count  = Mesh.PolygonStarts[Polygon + 1] - First;
    double      Sum[3] = {};
    for (int32 Corner = 0; Corner < Count; ++Corner)
    {
        const double* Current = &Mesh.Points[Mesh.PolygonVertices[First + Corner] * 3];
        const double* Next    = &Mesh.Points[Mesh.PolygonVertices[First + (Corner + 1 < Count ? Corner + 1 : 0)] * 3];
        Sum[0] += (Current[1] - Next[1]) * (Current[2] + Next[2]);
        Sum[1] += (Current[2] - Next[2]) * (Current[0] + Next[0]);
        Sum[2] += (Current[0] - Next[0]) * (Current[1] + Next[1]);
    }

    return FVector3(static_cast<float>(Sum[0]), static_cast<float>(Sum[1]), static_cast<float>(Sum[2]));
}

// A smoothing value's groups, a bit each, which files keep signed or not, or none for a value that can't be either
static uint32 GetSmoothingGroups(double Value)
{
    return Value >= -2147483648.0 && Value <= 4294967295.0 ? static_cast<uint32>(static_cast<int64>(Value)) : 0;
}

// Whether a transform is the same as another but for rounding, relative to the larger of 1 and each value
static bool IsNearlySame(const FDoubleMatrix& Left, const FDoubleMatrix& Right)
{
    bool bSame = true;
    for (int32 Row = 0; Row < 4; ++Row)
    {
        for (int32 Column = 0; Column < 4; ++Column)
        {
            bSame = bSame && std::fabs(Left.M[Row][Column] - Right.M[Row][Column]) <= 1.0e-6 * Math::Max(1.0, std::fabs(Right.M[Row][Column]));
        }
    }

    return bSame;
}

// How a material's textures lie on its meshes: the UV set they name, and what takes a coordinate into the image. Its two halves are swapped
// when asked, moved back by the translation, turned about one pivot and tiled about the other by the scale, as Blender reads and writes them;
// the FBX SDK doesn't say, and readers disagree on whether the scale tiles or stretches
struct FFBXPlacement
{
    /** @brief The slot of the texture that gave it, or -1 without one */
    int32   Texture = -1;

    FString UVSet;
    double  Translation[2]   = { 0.0, 0.0 };

    /** @brief In radians */
    double  Rotation         = 0.0;
    double  Tiling[2]        = { 1.0, 1.0 };
    double  RotationPivot[2] = { 0.0, 0.0 };
    double  TilingPivot[2]   = { 0.0, 0.0 };
    bool    bSwap            = false;
};

// A texture's own placement. Its rotation is in degrees, but Blender writes radians, and reads them back as such
static FFBXPlacement GetPlacement(const FFBXTexture& Texture, bool bBlenderFile)
{
    FFBXPlacement Placement;
    Placement.UVSet    = Texture.UVSet;
    Placement.Rotation = Texture.Rotation[2] * (bBlenderFile ? 1.0 : DEGREES_TO_RADIANS);
    Placement.bSwap    = Texture.bSwapUV;
    for (int32 Axis = 0; Axis < 2; ++Axis)
    {
        Placement.Translation[Axis]   = Texture.Translation[Axis];
        Placement.Tiling[Axis]        = Texture.Scaling[Axis] != 0.0 ? Texture.Scaling[Axis] : 1.0;
        Placement.RotationPivot[Axis] = Texture.RotationPivot[Axis];
        Placement.TilingPivot[Axis]   = Texture.ScalingPivot[Axis];
    }

    return Placement;
}

static bool IsMoved(const FFBXPlacement& Placement)
{
    return Placement.Translation[0] != 0.0 || Placement.Translation[1] != 0.0 || Placement.Rotation != 0.0 || Placement.Tiling[0] != 1.0 || Placement.Tiling[1] != 1.0 || Placement.bSwap;
}

// Whether two placements move a coordinate alike, whichever UV sets they name
static bool MovesAlike(const FFBXPlacement& Left, const FFBXPlacement& Right)
{
    bool bAlike = Left.Rotation == Right.Rotation && Left.bSwap == Right.bSwap;
    for (int32 Axis = 0; Axis < 2; ++Axis)
    {
        bAlike = bAlike && Left.Translation[Axis] == Right.Translation[Axis] && Left.Tiling[Axis] == Right.Tiling[Axis] &&
                 Left.RotationPivot[Axis] == Right.RotationPivot[Axis] && Left.TilingPivot[Axis] == Right.TilingPivot[Axis];
    }

    return bAlike || (!IsMoved(Left) && !IsMoved(Right));
}

// A partition's coordinates: the mesh's UV layer they come from, counted among its UV layers, and how they're moved
struct FFBXPartitionUVs
{
    int32         Layer = 0;
    FFBXPlacement Placement;
};

// What a placement does to a coordinate: each half of the result from its u, its v and 1
struct FFBXUVTransform
{
    double U[3] = { 1.0, 0.0, 0.0 };
    double V[3] = { 0.0, 1.0, 0.0 };
};

static FFBXUVTransform MakeUVTransform(const FFBXPlacement& Placement)
{
    const double Cosine = std::cos(Placement.Rotation);
    const double Sine   = std::sin(Placement.Rotation);
    const double MovedU = -Placement.Translation[0] - Placement.RotationPivot[0];
    const double MovedV = -Placement.Translation[1] - Placement.RotationPivot[1];
    const int32  FromU  = Placement.bSwap ? 1 : 0;
    const int32  FromV  = Placement.bSwap ? 0 : 1;

    FFBXUVTransform Result;
    Result.U[FromU] = Cosine * Placement.Tiling[0];
    Result.U[FromV] = -Sine * Placement.Tiling[0];
    Result.U[2]     = (MovedU * Cosine - MovedV * Sine + Placement.RotationPivot[0] - Placement.TilingPivot[0]) * Placement.Tiling[0] + Placement.TilingPivot[0];
    Result.V[FromU] = Sine * Placement.Tiling[1];
    Result.V[FromV] = Cosine * Placement.Tiling[1];
    Result.V[2]     = (MovedU * Sine + MovedV * Cosine + Placement.RotationPivot[1] - Placement.TilingPivot[1]) * Placement.Tiling[1] + Placement.TilingPivot[1];
    return Result;
}

// Imports through the engine's own FBX reader: each mesh model a node under its parent models, its geometry split by the material each
// polygon names, the polygons made into triangles, with the first normal and tangent layers and the UV layer its textures name
class FFBXSceneConverter : private FNonCopyable
{
public:
    FFBXSceneConverter(const FFBXScene& InSource, const FString& InFilename, const FModelImportOptions& InOptions, bool bInBlenderFile, FImportScene& InScene)
        : Source(InSource)
        , Directory(File::GetDirectoryOf(InFilename))
        , SourceFilename(InFilename)
        , ChosenStacks(InOptions.FBXAnimationStacks)
        , Scene(InScene)
    {
        const EMeshImportFlags InFlags = InOptions.Flags;
        const FFBXGlobalSettings& Settings = Source.GetGlobalSettings();
        bApplyScaleFactor    = (InFlags & EMeshImportFlags::ApplyScaleFactor) != EMeshImportFlags::None;
        bInvertAxisX         = (InFlags & EMeshImportFlags::InvertAxisX) != EMeshImportFlags::None;
        bRecalculateTangents = (InFlags & EMeshImportFlags::RecalculateTangents) != EMeshImportFlags::None;
        bSpecularMapIsORM    = (InFlags & EMeshImportFlags::SpecularMapIsORM) != EMeshImportFlags::None;
        bMeshes              = (InFlags & EMeshImportFlags::ExcludeMeshes) == EMeshImportFlags::None;
        bSkinnedMeshes       = (InFlags & EMeshImportFlags::ExcludeSkinnedMeshes) == EMeshImportFlags::None;
        bMaterials           = (InFlags & EMeshImportFlags::ExcludeMaterials) == EMeshImportFlags::None;
        bTextures            = bMaterials && (InFlags & EMeshImportFlags::ExcludeTextures) == EMeshImportFlags::None;
        bLights              = (InFlags & EMeshImportFlags::ExcludeLights) == EMeshImportFlags::None;
        bCameras             = (InFlags & EMeshImportFlags::ExcludeCameras) == EMeshImportFlags::None;
        bAnimations          = (InFlags & EMeshImportFlags::ExcludeAnimations) == EMeshImportFlags::None;
        bKeepInvisible       = (InFlags & EMeshImportFlags::KeepInvisible) != EMeshImportFlags::None;
        bSmoothingGroups     = (InFlags & EMeshImportFlags::NormalsFromSmoothingGroups) != EMeshImportFlags::None;
        SmoothingAngle       = InOptions.NormalSmoothingAngle;
        Scene.bSmoothingGroups = bSmoothingGroups;
        bBlenderFile         = bInBlenderFile;
        CentimetresPerUnit   = Settings.UnitScaleFactor;
        if (!(CentimetresPerUnit > 0.0) || !std::isfinite(CentimetresPerUnit))
        {
            Scene.Warnings.Add(FString::Printf(TEXT("'%s' gives its unit as %g centimetres, which no unit is, so it's taken as in centimetres"), *InFilename, CentimetresPerUnit));
            CentimetresPerUnit = 1.0;
        }

        MetresPerUnit        = bApplyScaleFactor ? static_cast<float>(CentimetresPerUnit) / CENTIMETRES_PER_METRE : 1.0f;
        bReverseHandedness   = (InFlags & EMeshImportFlags::ForceLeftHanded) != EMeshImportFlags::None;

        // The file's axes as the engine's Y-up: its side axis becomes X, its up axis Y and its front axis Z, each with its sign, so a Z-up
        // file stands up and every file faces as its Y-up twin does. Axes that aren't three different ones are taken as Y-up
        const int32 Axes[3]  = { Settings.CoordAxis, Settings.UpAxis, Settings.FrontAxis };
        const int32 Signs[3] = { Settings.CoordAxisSign, Settings.UpAxisSign, Settings.FrontAxisSign };
        bool        bValid   = true;
        for (int32 Index = 0; Index < 3; ++Index)
        {
            bValid = bValid && Axes[Index] >= 0 && Axes[Index] < 3 && Axes[Index] != Axes[(Index + 1) % 3] && (Signs[Index] == 1 || Signs[Index] == -1);
        }

        AxisConversion = FMatrix4::Identity();
        if (bValid)
        {
            for (int32 Index = 0; Index < 3; ++Index)
            {
                for (int32 Column = 0; Column < 3; ++Column)
                {
                    AxisConversion.M[Axes[Index]][Column] = Column == Index ? static_cast<float>(Signs[Index]) : 0.0f;
                }
            }
        }
        else
        {
            Scene.Warnings.Add(FString::Printf(TEXT("'%s' names axes that aren't three different ones (up %d, front %d, side %d), so it's taken as Y-up"), *InFilename,
                Settings.UpAxis, Settings.FrontAxis, Settings.CoordAxis));
        }

        Scene.SourceBasis = AxisConversion;
    }

    // Every mesh, light and camera; what can't be read is left out with a warning rather than failing the import
    void Convert(const FString& Filename)
    {
        const bool bVersion6 = Source.GetDocument().GetVersion() < 7000;
        for (int32 Object = 1; Object < Source.GetNumObjects(); ++Object)
        {
            const FFBXObject& Model = Source.GetObjectAt(Object);
            if (Model.Class == TEXT("Model") && Model.SubClass == TEXT("Mesh") && IsShown(Object))
            {
                ConvertMesh(Object);
            }
            else if (Model.Class == TEXT("Model") && Model.SubClass != TEXT("Mesh"))
            {
                CheckOtherGeometry(Object);
            }
        }

        for (int32 Object = 1; Object < Source.GetNumObjects(); ++Object)
        {
            // Version 6 lists the viewport's producer cameras among the models, which aren't the scene's
            const FFBXObject& Model     = Source.GetObjectAt(Object);
            const bool        bProducer = bVersion6 && Model.SubClass == TEXT("Camera") && Model.Name.StartsWith(TEXT("Producer "));
            if (Model.Class == TEXT("Model") && (Model.SubClass == TEXT("Light") || Model.SubClass == TEXT("Camera")) && !bProducer && IsShown(Object))
            {
                ConvertLightOrCamera(Object);
            }
        }

        if (NumTargeted > 0)
        {
            Scene.Warnings.Add(FString::Printf(TEXT("'%s' aims %d lights and cameras at targets, which aren't followed; they keep the rotations the file gives them"), *Filename,
                                               NumTargeted));
        }

        AddListWarning(MeshesWithoutMaterial, TEXT("meshes with polygons that name no material, which import without one"));
        AddListWarning(EmptyMeshes, TEXT("meshes with no polygon of three or more corners, which are left out"));
        AddListWarning(UnreadableLayers, TEXT("layers that can't be read, which the meshes go without"));
        AddListWarning(LayeredMaterials, TEXT("layered textures, of which the first layer alone is imported"));
        AddListWarning(ProceduralMaterials, TEXT("procedural textures, which are left out"));
        AddListWarning(OtherGeometries, TEXT("surfaces and curves that aren't polygon meshes, which are left out"));
        AddListWarning(MeshesWithoutSmoothing, TEXT("meshes without smoothing groups, whose normals are computed from their faces"));
        if (NumShortPolygons > 0)
        {
            Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d polygons of fewer than three corners, lines and points, which are left out"), *Filename, NumShortPolygons));
        }

        if (NumHidden > 0)
        {
            Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d hidden meshes, lights and cameras, which are left out"), *Filename, NumHidden));
        }

        if (NumBlendShapes > 0)
        {
            Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d meshes with blend shapes, imported in their base shape"), *Filename, NumBlendShapes));
        }

        if (NumSkinned > 0)
        {
            Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d skinned meshes, imported as static meshes in their bind pose; their bones and weights come with skinning"), *Filename, NumSkinned));
        }

        if (bAnimations)
        {
            ConvertAnimationStacks(Filename);
        }
    }

private:
    // A geometry as it was imported: its mesh, the partitions a node using it gives materials to, the one of no material, or -1, the names of
    // its UV sets, and the coordinates each partition took
    struct FSharedGeometry
    {
        int32                    Mesh             = -1;
        int32                    NumPartitions    = 1;
        int32                    UnnamedPartition = -1;
        TArray<FString>          UVSets;
        TArray<FFBXPartitionUVs> UVs;
    };

    // Whether a model is imported: one the file hides is counted and left out, unless hidden content is kept
    bool IsShown(int32 Model)
    {
        const bool bShown = bKeepInvisible || Source.IsVisible(Model);
        NumHidden += bShown ? 0 : 1;
        return bShown;
    }

    // Names a model for the import's warnings whose geometry is a surface or a curve that isn't a polygon mesh, its own in version 7 and the
    // model's kind in version 6
    void CheckOtherGeometry(int32 Model)
    {
        TArray<int32> Geometries;
        Source.GetChildren(Model, TEXT("Geometry"), nullptr, Geometries);
        const FFBXObject& Object = Source.GetObjectAt(Model);
        const FString&    Kind   = Geometries.IsEmpty() ? Object.SubClass : Source.GetObjectAt(Geometries[0]).SubClass;
        for (const CHAR_T* Other : { TEXT("Nurb"), TEXT("NurbsSurface"), TEXT("TrimNurbsSurface"), TEXT("NurbsCurve"), TEXT("Patch"), TEXT("Line"), TEXT("Boundary") })
        {
            if (Kind == Other && (bKeepInvisible || Source.IsVisible(Model)))
            {
                OtherGeometries.Add(FString::Printf(TEXT("'%s' (%s)"), *Object.Name, Other));
            }
        }
    }

    // One warning for a list of what the import loses, naming the first five
    void AddListWarning(const TArray<FString>& Items, const CHAR_T* What)
    {
        if (Items.IsEmpty())
        {
            return;
        }

        FString List;
        for (int32 Index = 0; Index < Items.Size() && Index < 5; ++Index)
        {
            List += FString::Printf(TEXT("%s%s"), Index > 0 ? TEXT(", ") : TEXT(""), *Items[Index]);
        }

        if (Items.Size() > 5)
        {
            List += FString::Printf(TEXT(" and %d more"), Items.Size() - 5);
        }

        Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d %s: %s"), *SourceFilename, Items.Size(), What, *List));
    }

    // A texture's image: the file its relative name gives beside the FBX, or its absolute name; else the image its Video embeds, named by
    // the path beside the FBX; else a file of its name in the FBX's folder or a folder under it, with a warning naming both. Found nowhere,
    // the path beside the FBX stays, and the import leaves the texture out naming it
    int32 AddTexture(int32 Texture)
    {
        const FFBXTexture Read     = Source.ReadTexture(Texture);
        FString           Absolute = Read.FileName;
        FString           Relative = Read.RelativeFileName;
        Absolute.ReplaceAll('\\', '/');
        Relative.ReplaceAll('\\', '/');
        const FString Named  = Relative.IsEmpty() ? Absolute : Relative;
        const FString Name   = File::ExtractFilename(Named);
        const FString Beside = File::CombinePath(Directory, Relative.IsEmpty() ? Name : Relative);

        // Left out, a texture is named by the path beside the FBX without being looked for, so the materials read as they do with it
        FString         Path = Beside;
        TArray64<uint8> Embedded;
        if (bTextures && !FPlatformFile::IsFile(*Beside))
        {
            if (!Absolute.IsEmpty() && FPlatformFile::IsFile(*Absolute))
            {
                Path = Absolute;
            }
            else if (Read.Video < 0 || !Source.ReadVideoContent(Read.Video, Embedded) || Embedded.IsEmpty())
            {
                Embedded.Clear();
                if (const FString* Found = FindBesideByName(Name))
                {
                    Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' names its texture '%s', which isn't there, so '%s', found under the file's folder, is used"),
                        *SourceFilename, *Named, **Found));
                    Path = *Found;
                }
            }
        }

        // Two embedded images may share a name, as those of two folders do whose own paths the file lost, and stay apart where they differ
        TArray<int32>& SamePath = UniqueTextures.FindOrAdd(Path);
        for (int32 Existing : SamePath)
        {
            TArray64<uint8>& Held = Scene.Textures[Existing].EmbeddedData;
            if (Held.IsEmpty() || Embedded.IsEmpty() || Held == Embedded)
            {
                if (Held.IsEmpty())
                {
                    Held = ::Move(Embedded);
                }

                return Existing;
            }
        }

        const int32     Index    = Scene.Textures.Size();
        FImportTexture& Imported = Scene.Textures.Emplace();
        Imported.SourcePath   = Path;
        Imported.EmbeddedData = ::Move(Embedded);
        SamePath.Add(Index);
        return Index;
    }

    // The first file of a name, ignoring case, in the FBX's folder or under it, the shortest path first; the folder is listed the first time
    const FString* FindBesideByName(const FString& Name)
    {
        if (Name.IsEmpty())
        {
            return nullptr;
        }

        if (!bListedFiles)
        {
            bListedFiles = true;
            File::IterateDirectoryTree(Directory, [this](const FString& Path, bool bIsDirectory)
            {
                if (!bIsDirectory)
                {
                    FString Normal = Path;
                    Normal.ReplaceAll('\\', '/');
                    const FString Key      = File::ExtractFilename(Normal).ToLower();
                    FString*      Existing = FilesByName.Find(Key);
                    if (!Existing || Normal.Length() < Existing->Length() || (Normal.Length() == Existing->Length() && Normal < *Existing))
                    {
                        FilesByName.Add(Key, Normal);
                    }
                }

                return true;
            });
        }

        return FilesByName.Find(Name.ToLower());
    }

    int32 AddMaterial(int32 Material)
    {
        if (const int32* Existing = UniqueMaterials.Find(Material))
        {
            return *Existing;
        }

        const FFBXObject& Object = Source.GetObjectAt(Material);
        FImportMaterial Data;
        Data.Name = Object.Name;

        // Left out, a material is its name alone, which the slots of the meshes binding it keep
        if (!bMaterials)
        {
            UniqueMaterials.Add(Material, Scene.Materials.Size());
            MaterialPlacements.Emplace();
            Scene.Materials.Add(::Move(Data));
            return Scene.Materials.Size() - 1;
        }

        // 3ds Max's Physical Material keeps its own parameters beside the classic ones it also writes
        const bool bPhysical = Source.FindProperty(Object, TEXT("3dsMax|Parameters|base_color")) != nullptr;

        FFBXPlacement           Placement;
        TArray<FFBXTextureLink> Links;
        Source.GetTextureLinks(Material, Links);
        for (const FFBXTextureLink& Link : Links)
        {
            if (Source.GetObjectAt(Link.Texture).Class == TEXT("ProceduralTexture"))
            {
                ProceduralMaterials.Add(FString::Printf(TEXT("the %s of '%s'"), *Link.Property, *Data.Name));
            }
        }

        if (bPhysical)
        {
            LinkTextures(Object, Links, PHYSICAL_TEXTURE_SLOTS, Data, Placement);
        }
        else if (bBlenderFile)
        {
            LinkTextures(Object, Links, BLENDER_TEXTURE_SLOTS, Data, Placement);
        }

        // A Physical Material's cutout comes from its cutout map alone, not a transparency texture the exporter also linked the classic way
        const int32 Cutout = Data.Textures[EMaterialTexture::AlphaMask];
        LinkTextures(Object, Links, TEXTURE_SLOTS, Data, Placement);
        if (bPhysical)
        {
            Data.Textures[EMaterialTexture::AlphaMask] = Cutout;
        }

        // The material's own diffuse colour, white without one, and its emission: EmissiveColor times EmissiveFactor, or the older Emissive,
        // which is their product, where a file has that alone
        double Diffuse[3]        = { 1.0, 1.0, 1.0 };
        double Emissive[3]       = { 0.0, 0.0, 0.0 };
        double LegacyEmissive[3] = { 0.0, 0.0, 0.0 };
        double Transparent[3]    = { 0.0, 0.0, 0.0 };
        double EmissiveFactor    = 1.0;
        double Transparency      = 0.0;
        double Opacity           = -1.0;
        bool   bEmissiveColor    = false;
        for (const FFBXPropertyValue& Property : Object.Properties)
        {
            double* Target = Property.Name == TEXT("DiffuseColor") ? Diffuse : Property.Name == TEXT("EmissiveColor") ? Emissive : Property.Name == TEXT("Emissive") ? LegacyEmissive :
                             Property.Name == TEXT("TransparentColor") ? Transparent : nullptr;
            if (Target && Property.NumValues >= 3)
            {
                for (int32 Channel = 0; Channel < 3; ++Channel)
                {
                    Target[Channel] = Source.GetValueNumber(Property, Channel);
                }

                bEmissiveColor = bEmissiveColor || Target == Emissive;
            }
            else if (Property.NumValues >= 1 && (Property.Name == TEXT("EmissiveFactor") || Property.Name == TEXT("TransparencyFactor") || Property.Name == TEXT("Opacity")))
            {
                double& Value = Property.Name == TEXT("EmissiveFactor") ? EmissiveFactor : Property.Name == TEXT("TransparencyFactor") ? Transparency : Opacity;
                Value = Source.GetValueNumber(Property, 0);
            }
        }

        // Alpha as Blender and Unity read it: 1 - TransparencyFactor, or where that's 0 or 1, Opacity, or else 1 - TransparentColor's red. A
        // transparency texture blends: the base colour's own alpha where it's the same image, else its red
        double Alpha = 1.0 - Transparency;
        if (Alpha == 0.0 || Alpha == 1.0)
        {
            Alpha = Opacity >= 0.0 ? Opacity : 1.0 - Transparent[0];
        }

        const int32 AlphaTexture = Data.Textures[EMaterialTexture::AlphaMask];
        Data.Opacity     = static_cast<float>(Math::Clamp(Alpha, 0.0, 1.0));
        Data.bAlphaBlend = Data.Opacity < 1.0f || AlphaTexture >= 0;
        RouteOpacity(Data, AlphaTexture);

        const double* Emission = bEmissiveColor ? Emissive : LegacyEmissive;
        Data.EmissiveColor     = FVector3(static_cast<float>(Emission[0]), static_cast<float>(Emission[1]), static_cast<float>(Emission[2]));
        Data.EmissiveIntensity = bEmissiveColor ? static_cast<float>(EmissiveFactor) : 1.0f;
        Data.Diffuse           = FVector3(static_cast<float>(Diffuse[0]), static_cast<float>(Diffuse[1]), static_cast<float>(Diffuse[2]));
        Data.NormalScale       = !bPhysical && Data.Textures[EMaterialTexture::Normal] >= 0 ? static_cast<float>(GetNumber(Object, TEXT("BumpFactor"), 0, 1.0)) : 1.0f;
        Data.AmbientFactor     = 1.0f;
        Data.Roughness         = 1.0f;
        Data.Metallic          = 0.0f;

        if (bPhysical)
        {
            ReadPhysicalMaterial(Object, Data);
        }
        else if (bBlenderFile)
        {
            ReadBlenderMaterial(Object, Data);
        }
        else
        {
            ReadClassicMaterial(Material, Object, Data);
        }

        // Without transparency declared, a base colour texture's alpha may still hold it, as the samples' Maya foliage keeps it; Blender
        // declares its alpha whenever it has one
        Data.bAlphaFromBaseColor = !bBlenderFile && Data.Textures[EMaterialTexture::Diffuse] >= 0 && !Data.bAlphaBlend && Data.Transmission <= 0.0f &&
            !IsEnumFlagSet(Data.MaterialFlags, EMaterialFlags::EnableAlpha);

        const int32 Index = Scene.Materials.Size();
        UniqueMaterials.Add(Material, Index);
        MaterialPlacements.Add(::Move(Placement));
        Scene.Materials.Add(::Move(Data));
        return Index;
    }

    // Each slot's first texture among the links to the properties Slots names, a slot already filled kept; a 3ds Max map switched off by
    // its _on flag is left out, and a bump map is a height map when its texture's name doesn't say normal
    template<int32 NumSlots>
    void LinkTextures(const FFBXObject& Object, const TArray<FFBXTextureLink>& Links, const FFBXTextureSlot (&Slots)[NumSlots], FImportMaterial& Data, FFBXPlacement& InOutPlacement)
    {
        for (const FFBXTextureSlot& Slot : Slots)
        {
            for (const FFBXTextureLink& Link : Links)
            {
                const FFBXObject& Linked = Source.GetObjectAt(Link.Texture);
                if (Link.Property != Slot.Property || (Linked.Class != TEXT("Texture") && Linked.Class != TEXT("LayeredTexture")))
                {
                    continue;
                }

                const FFBXPropertyValue* Enabled = Source.FindProperty(Object, *(Link.Property + TEXT("_on")));
                if (Enabled && Enabled->NumValues > 0 && Source.GetValueNumber(*Enabled, 0) == 0.0)
                {
                    continue;
                }

                const int32 FileTexture = FindFileTexture(Link.Texture);
                if (FileTexture < 0)
                {
                    continue;
                }

                EMaterialTexture::Type Target = Slot.Slot;
                if (IsBumpProperty(Link.Property) &&
                    FTextureAssetFactory::GuessUsage(Source.ReadTexture(FileTexture).RelativeFileName, 4, false) != ETextureUsage::Normal)
                {
                    Target = EMaterialTexture::Height;
                }

                if (Data.Textures[Target] >= 0)
                {
                    continue;
                }

                if (Linked.Class == TEXT("LayeredTexture") && Source.ReadLayeredTexture(Link.Texture).Layers.Size() > 1)
                {
                    LayeredMaterials.Add(FString::Printf(TEXT("the %s of '%s'"), *Link.Property, *Data.Name));
                }

                Data.Textures[Target] = AddTexture(FileTexture);
                PlaceTexture(Data, Target, FileTexture, InOutPlacement);

                // WrapModeU and WrapModeV: 0 repeats and 1 clamps
                const FFBXObject&        Texture = Source.GetObjectAt(FileTexture);
                const FFBXPropertyValue* WrapU   = Source.FindProperty(Texture, TEXT("WrapModeU"));
                const FFBXPropertyValue* WrapV   = Source.FindProperty(Texture, TEXT("WrapModeV"));
                const EMaterialTextureWrap U = WrapU && WrapU->NumValues > 0 && Source.GetValueNumber(*WrapU, 0) == 1.0 ? EMaterialTextureWrap::Clamp : EMaterialTextureWrap::Repeat;
                const EMaterialTextureWrap V = WrapV && WrapV->NumValues > 0 && Source.GetValueNumber(*WrapV, 0) == 1.0 ? EMaterialTextureWrap::Clamp : EMaterialTextureWrap::Repeat;
                if (!ImportScenes::SetTextureWrap(Data, Target, U, V) && bTextures)
                {
                    Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' wraps its textures in more than one way, which its one sampler can't, so it wraps them as its base colour does"), *Data.Name));
                }
            }
        }
    }

    // The material's placement from a texture's: a mesh has one set of coordinates for all of them, so the base colour's wins, or else the
    // first that has one, as the material's one sampler does
    void PlaceTexture(const FImportMaterial& Data, EMaterialTexture::Type Slot, int32 FileTexture, FFBXPlacement& InOutPlacement)
    {
        FFBXPlacement Placement = GetPlacement(Source.ReadTexture(FileTexture), bBlenderFile);
        Placement.Texture = Slot;
        if (InOutPlacement.Texture >= 0 && bTextures && (!MovesAlike(InOutPlacement, Placement) || InOutPlacement.UVSet != Placement.UVSet))
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' lays its textures on its meshes in more than one way, which their one set of coordinates can't, so they lie as its base colour does"), *Data.Name));
        }

        if (InOutPlacement.Texture < 0 || (Slot == EMaterialTexture::Diffuse && InOutPlacement.Texture != EMaterialTexture::Diffuse))
        {
            InOutPlacement = ::Move(Placement);
        }
    }

    // The texture a link reaches an image through: itself, or for a node without a file of its own, such as a layered texture, 3ds Max's
    // Normal Bump or Arnold's bump2d, the first texture under it that has one; -1 without any
    int32 FindFileTexture(int32 Texture) const
    {
        const FFBXTexture Read = Source.ReadTexture(Texture);
        if (!Read.RelativeFileName.IsEmpty() || !Read.FileName.IsEmpty())
        {
            return Texture;
        }

        // Joined through one of the node's parameters, so any connection below it is looked at, not only plain ones
        for (int32 Connection : Source.GetObjectAt(Texture).ChildConnections)
        {
            const int32 Child = Source.GetConnections()[Connection].Child;
            if (Source.GetObjectAt(Child).Class != TEXT("Texture"))
            {
                continue;
            }

            const FFBXTexture Inner = Source.ReadTexture(Child);
            if (!Inner.RelativeFileName.IsEmpty() || !Inner.FileName.IsEmpty())
            {
                return Child;
            }
        }

        return -1;
    }

    double GetNumber(const FFBXObject& Object, const CHAR_T* Name, int32 Component, double Default) const
    {
        const FFBXPropertyValue* Property = Source.FindProperty(Object, Name);
        return Property && Property->NumValues > Component ? Source.GetValueNumber(*Property, Component) : Default;
    }

    // A classic Lambert or Phong material: its diffuse colour scaled by DiffuseFactor; a Phong's shininess exponent made a roughness as
    // Blender and ufbx read it, 1 - sqrt(exponent) / 10. A specular map holds occlusion, roughness and metalness when asked, as the
    // samples' Lumberyard and Unreal exports pack it, its routed channels then scaled by factors of 1
    void ReadClassicMaterial(int32 Material, const FFBXObject& Object, FImportMaterial& Data) const
    {
        Data.Diffuse = Data.Diffuse * static_cast<float>(GetNumber(Object, TEXT("DiffuseFactor"), 0, 1.0));
        if (Data.Textures[EMaterialTexture::Specular] >= 0 && bSpecularMapIsORM)
        {
            Data.Routes[EMaterialScalar::Occlusion] = FMaterialSourceRoute(EMaterialTexture::Specular, ETextureChannel::R);
            Data.Routes[EMaterialScalar::Roughness] = FMaterialSourceRoute(EMaterialTexture::Specular, ETextureChannel::G);
            Data.Routes[EMaterialScalar::Metallic]  = FMaterialSourceRoute(EMaterialTexture::Specular, ETextureChannel::B);
            Data.Metallic = 1.0f;
            return;
        }

        Data.Routes[EMaterialScalar::Occlusion] = FMaterialSourceRoute(EMaterialTexture::AmbientOcclusion, ETextureChannel::R);
        const FFBXPropertyValue* Exponent = Source.FindProperty(Object, TEXT("ShininessExponent"));
        Exponent = Exponent ? Exponent : Source.FindProperty(Object, TEXT("Shininess"));
        if (Source.GetShadingModel(Material) == TEXT("phong") && Exponent && Exponent->NumValues > 0)
        {
            Data.Roughness = static_cast<float>(GetShininessRoughness(Source.GetValueNumber(*Exponent, 0)));
        }
    }

    // Blender's export: its base colour as DiffuseColor alone, roughness from Shininess, metalness as ReflectionFactor, each a factor of 1
    // under the texture that routes it, as Blender's own importer reads them back
    void ReadBlenderMaterial(const FFBXObject& Object, FImportMaterial& Data) const
    {
        Data.Routes[EMaterialScalar::Occlusion] = FMaterialSourceRoute(EMaterialTexture::AmbientOcclusion, ETextureChannel::R);
        RouteScalar(Data, EMaterialScalar::Roughness, EMaterialTexture::Roughness, false, Data.Roughness, GetShininessRoughness(GetNumber(Object, TEXT("Shininess"), 0, 20.0)));
        RouteScalar(Data, EMaterialScalar::Metallic, EMaterialTexture::Metallic, false, Data.Metallic, GetNumber(Object, TEXT("ReflectionFactor"), 0, 0.0));
    }

    // 3ds Max's Physical Material: base colour times its weight, roughness or, with roughness_inv, glossiness, metalness, emission colour
    // times its weight, transparency as transmission with its IOR, and a cutout map alpha-testing the surface
    void ReadPhysicalMaterial(const FFBXObject& Object, FImportMaterial& Data) const
    {
        // A map takes the colour's place, as a 3ds Max map does, so under one the weight alone is left
        const double Weight = GetNumber(Object, TEXT("3dsMax|Parameters|base_weight"), 0, 1.0);
        const bool   bMap   = Data.Textures[EMaterialTexture::Diffuse] >= 0;
        Data.Diffuse = FVector3(static_cast<float>((bMap ? 1.0 : GetNumber(Object, TEXT("3dsMax|Parameters|base_color"), 0, 1.0)) * Weight),
                                static_cast<float>((bMap ? 1.0 : GetNumber(Object, TEXT("3dsMax|Parameters|base_color"), 1, 1.0)) * Weight),
                                static_cast<float>((bMap ? 1.0 : GetNumber(Object, TEXT("3dsMax|Parameters|base_color"), 2, 1.0)) * Weight));

        const bool   bGlossiness = GetNumber(Object, TEXT("3dsMax|Parameters|roughness_inv"), 0, 0.0) != 0.0;
        const double Roughness   = GetNumber(Object, TEXT("3dsMax|Parameters|roughness"), 0, 0.0);
        RouteScalar(Data, EMaterialScalar::Roughness, EMaterialTexture::Roughness, bGlossiness, Data.Roughness, bGlossiness ? 1.0 - Roughness : Roughness);
        RouteScalar(Data, EMaterialScalar::Metallic, EMaterialTexture::Metallic, false, Data.Metallic, GetNumber(Object, TEXT("3dsMax|Parameters|metalness"), 0, 0.0));

        const bool bEmissionMap = Data.Textures[EMaterialTexture::Emissive] >= 0;
        Data.EmissiveIntensity = static_cast<float>(GetNumber(Object, TEXT("3dsMax|Parameters|emission"), 0, 0.0));
        Data.EmissiveColor     = bEmissionMap ? FVector3(1.0f, 1.0f, 1.0f) :
            FVector3(static_cast<float>(GetNumber(Object, TEXT("3dsMax|Parameters|emit_color"), 0, 0.0)), static_cast<float>(GetNumber(Object, TEXT("3dsMax|Parameters|emit_color"), 1, 0.0)),
                     static_cast<float>(GetNumber(Object, TEXT("3dsMax|Parameters|emit_color"), 2, 0.0)));

        // The classic transparency the exporter also wrote stands aside for the Physical Material's own
        Data.Opacity     = 1.0f;
        Data.bAlphaBlend = false;
        Data.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute(EMaterialTexture::Diffuse, ETextureChannel::A);
        const int32 Cutout = Data.Textures[EMaterialTexture::AlphaMask];
        if (Cutout >= 0)
        {
            RouteOpacity(Data, Cutout);
            Data.MaterialFlags |= EMaterialFlags::EnableAlpha;
        }

        // A transparency map of the cutout's own image is a blend, not glass: opacity 1 - transparency through that image, as the samples'
        // dirt decal has it and its glTF twin reads it
        if (Cutout >= 0 && Data.Textures[EMaterialTexture::Transmission] == Cutout)
        {
            Data.Textures[EMaterialTexture::Transmission] = -1;
            Data.MaterialFlags &= ~EMaterialFlags::EnableAlpha;
            Data.bAlphaBlend = true;
            Data.Opacity     = static_cast<float>(1.0 - GetNumber(Object, TEXT("3dsMax|Parameters|transparency"), 0, 0.0));
            return;
        }

        const double Transparency = GetNumber(Object, TEXT("3dsMax|Parameters|transparency"), 0, 0.0);
        if (Transparency > 0.0 || Data.Textures[EMaterialTexture::Transmission] >= 0)
        {
            Data.Transmission      = static_cast<float>(Data.Textures[EMaterialTexture::Transmission] >= 0 ? 1.0 : Transparency);
            Data.IndexOfRefraction = static_cast<float>(GetNumber(Object, TEXT("3dsMax|Parameters|trans_ior"), 0, 1.52));
            if (Data.Textures[EMaterialTexture::Transmission] >= 0)
            {
                Data.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute(EMaterialTexture::Transmission, ETextureChannel::R, true);
            }
        }
    }

    // A node's transform from its parent as the import places it: its translation in metres, as the meshes' points are, so a mesh in its
    // own space is in metres too; at the roots turned from the file's axes to the engine's; and mirrored with the meshes, which are mirrored
    // in their own space
    FMatrix4 ToEngineLocal(const FDoubleMatrix& Transform, bool bRoot) const
    {
        FMatrix4 Local = ToMatrix4(Transform);
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Local.M[3][Axis] *= MetresPerUnit;
        }

        if (bRoot)
        {
            Local = Local * AxisConversion;
        }

        if (bReverseHandedness)
        {
            Local = ImportScenes::MirrorTransform(Local, 2);
        }

        if (bInvertAxisX)
        {
            Local = ImportScenes::MirrorTransform(Local, 0);
        }

        return Local;
    }

    // Each polygon vertex's normal from the smoothing groups: polygons sharing a group's bit smooth together, one of none staying flat, or
    // corners at a point smooth across the soft edges between their polygons; each polygon's normal weighted by its area, as Newell's
    // method gives it. False where the element maps otherwise
    bool ComputeGroupNormals(const FFBXMesh& Mesh, const FFBXLayerElement& Element, TArray<FVector3>& OutNormals) const
    {
        const int32    NumPolygons = Mesh.PolygonStarts.Size() - 1;
        const int32    NumCorners  = Mesh.PolygonVertices.Size();
        TArray<double> Values;
        FString        Error;
        if (!(Element.Mapping == EFBXMapping::ByPolygon || Element.Mapping == EFBXMapping::ByEdge) || !FFBXScene::ResolveElement(Mesh, Element, Element.Mapping, Values, Error))
        {
            return false;
        }

        TArray<FVector3> PolygonNormals;
        TArray<int32>    PolygonOf;
        PolygonNormals.Reset(NumPolygons, FVector3(0.0f, 0.0f, 0.0f));
        PolygonOf.Resize(NumCorners);
        for (int32 Polygon = 0; Polygon < NumPolygons; ++Polygon)
        {
            PolygonNormals[Polygon] = GetPolygonNormal(Mesh, Polygon);
            for (int32 Corner = Mesh.PolygonStarts[Polygon]; Corner < Mesh.PolygonStarts[Polygon + 1]; ++Corner)
            {
                PolygonOf[Corner] = Polygon;
            }
        }

        // Corners smoothing together are joined into sets, each at one point
        TArray<int32> Sets;
        Sets.Resize(NumCorners);
        for (int32 Corner = 0; Corner < NumCorners; ++Corner)
        {
            Sets[Corner] = Corner;
        }

        const auto Find = [&Sets](int32 Corner)
        {
            while (Sets[Corner] != Corner)
            {
                Sets[Corner] = Sets[Sets[Corner]];
                Corner       = Sets[Corner];
            }

            return Corner;
        };

        const auto Join = [&Sets, &Find](int32 First, int32 Second)
        {
            Sets[Find(First)] = Find(Second);
        };

        const auto GetNext = [&Mesh, &PolygonOf](int32 Corner)
        {
            const int32 First = Mesh.PolygonStarts[PolygonOf[Corner]];
            const int32 Count = Mesh.PolygonStarts[PolygonOf[Corner] + 1] - First;
            return First + (Corner - First + 1) % Count;
        };

        if (Element.Mapping == EFBXMapping::ByPolygon)
        {
            // The corners at each point, which join where their polygons share a group: each to the first with a group's bit
            TArray<TArray<int32>> PointCorners;
            PointCorners.Resize(Mesh.Points.Size() / 3);
            for (int32 Corner = 0; Corner < NumCorners; ++Corner)
            {
                PointCorners[Mesh.PolygonVertices[Corner]].Add(Corner);
            }

            for (const TArray<int32>& Corners : PointCorners)
            {
                int32  FirstOfGroup[32] = {};
                uint32 Seen             = 0;
                for (int32 Corner : Corners)
                {
                    const uint32 Groups = GetSmoothingGroups(Values[PolygonOf[Corner]]);
                    for (int32 Group = 0; Group < 32; ++Group)
                    {
                        const uint32 Bit = Groups & (1u << Group);
                        if ((Seen & Bit) != 0)
                        {
                            Join(FirstOfGroup[Group], Corner);
                        }
                        else if (Bit != 0)
                        {
                            FirstOfGroup[Group] = Corner;
                        }
                    }

                    Seen |= Groups;
                }
            }
        }
        else
        {
            // Each soft edge joins, at each of its two points, the corners of every polygon running along it
            TMap<uint64, TArray<int32>> HalfEdges;
            for (int32 Corner = 0; Corner < NumCorners; ++Corner)
            {
                const uint32 Start = static_cast<uint32>(Mesh.PolygonVertices[Corner]);
                const uint32 End   = static_cast<uint32>(Mesh.PolygonVertices[GetNext(Corner)]);
                HalfEdges.FindOrAdd((static_cast<uint64>(Math::Min(Start, End)) << 32) | Math::Max(Start, End)).Add(Corner);
            }

            for (int32 Edge = 0; Edge < Mesh.Edges.Size(); ++Edge)
            {
                int32 First  = 0;
                int32 Second = 0;
                FFBXScene::GetEdgePoints(Mesh, Edge, First, Second);
                const TArray<int32>* Along = HalfEdges.Find((static_cast<uint64>(Math::Min<uint32>(First, Second)) << 32) | Math::Max<uint32>(First, Second));
                for (int32 Index = 1; Along && Values[Edge] != 0.0 && Index < Along->Size(); ++Index)
                {
                    const int32 Left  = (*Along)[0];
                    const int32 Right = (*Along)[Index];
                    for (const int32 Point : { First, Second })
                    {
                        Join(Mesh.PolygonVertices[Left] == Point ? Left : GetNext(Left), Mesh.PolygonVertices[Right] == Point ? Right : GetNext(Right));
                    }
                }
            }
        }

        TArray<FVector3> SetNormals;
        SetNormals.Reset(NumCorners, FVector3(0.0f, 0.0f, 0.0f));
        for (int32 Corner = 0; Corner < NumCorners; ++Corner)
        {
            SetNormals[Find(Corner)] += PolygonNormals[PolygonOf[Corner]];
        }

        OutNormals.Resize(NumCorners);
        for (int32 Corner = 0; Corner < NumCorners; ++Corner)
        {
            OutNormals[Corner] = FoldNegativeZero(SetNormals[Find(Corner)].GetNormalized());
        }

        return true;
    }

    // A skinned mesh placed where its bind pose puts it: its matrix in the bind pose, or else its first cluster's Transform, the mesh's from
    // the bone's space when it was bound, by the bone's TransformLink, taken from its parent's
    void PlaceInBindPose(int32 Model, int32 Geometry, int32 NodeIndex)
    {
        TArray<int32> Skins;
        Source.GetDeformers(Geometry, TEXT("Skin"), Skins);
        if (Skins.IsEmpty())
        {
            return;
        }

        FString Error;
        bool          bFound = false;
        FDoubleMatrix World  = DoubleMatrix::MakeIdentity();
        TArray<int32> Poses;
        Source.GetPoses(Poses);
        for (int32 Pose : Poses)
        {
            FFBXPose Data;
            if (!bFound && Source.ReadPose(Pose, Data, Error) && Data.Type == TEXT("BindPose"))
            {
                for (const FFBXPoseNode& Node : Data.Nodes)
                {
                    if (!bFound && Node.Model == Model && !Node.bLocal)
                    {
                        World  = Node.Matrix;
                        bFound = true;
                    }
                }
            }
        }

        FFBXSkin Skin;
        FFBXCluster Cluster;
        if (!bFound && Source.ReadSkin(Skins[0], Skin, Error) && !Skin.Clusters.IsEmpty() && Source.ReadCluster(Skin.Clusters[0], Cluster, Error))
        {
            World  = DoubleMatrix::Multiply(Cluster.Transform, Cluster.TransformLink);
            bFound = true;
        }

        if (bFound)
        {
            const int32 Parent = Source.GetParentModel(Model);
            const FDoubleMatrix ParentWorld = Parent > 0 ? Source.ComputeWorldTransform(Parent) : DoubleMatrix::MakeIdentity();
            Scene.Nodes[NodeIndex].LocalTransform = ToEngineLocal(AimLocal(Model, DoubleMatrix::Multiply(World, DoubleMatrix::Invert(ParentWorld))), Scene.Nodes[NodeIndex].Parent < 0);
        }
    }

    // Each animation stack the options name, or each one, as a stub animation over its local span, or else the span its take gives, naming
    // the models it moves
    void ConvertAnimationStacks(const FString& Filename)
    {
        TRACE_SCOPE(TEXT("FBX: animation stacks"));
        TArray<int32> Stacks;
        Source.GetAnimationStacks(Stacks);
        const FFBXDocument& Document = Source.GetDocument();
        const int32         Takes    = Document.FindChild(0, TEXT("Takes"));
        const double        Units    = static_cast<double>(Source.GetTimeUnitsPerSecond());
        for (int32 Stack : Stacks)
        {
            const FFBXObject&        Object = Source.GetObjectAt(Stack);
            const FFBXAnimationStack Data   = Source.ReadAnimationStack(Stack);
            if (!ChosenStacks.IsEmpty() && !ChosenStacks.Contains(Object.Name))
            {
                continue;
            }

            int64 Start = Data.LocalStart;
            int64 Stop  = Data.LocalStop;
            for (int32 Take = Takes >= 0 && Start == 0 && Stop == 0 ? Document.GetNode(Takes).FirstChild : -1; Take >= 0; Take = Document.GetNode(Take).NextSibling)
            {
                const FFBXNode& TakeNode = Document.GetNode(Take);
                const int32     Local    = Document.FindChild(Take, TEXT("LocalTime"));
                if (TakeNode.Name == TEXT("Take") && TakeNode.NumProperties > 0 && Document.GetString(Document.GetProperty(TakeNode, 0)) == Object.Name && Local >= 0 &&
                    Document.GetNode(Local).NumProperties >= 2)
                {
                    Start = Document.GetInteger(Document.GetProperty(Document.GetNode(Local), 0));
                    Stop  = Document.GetInteger(Document.GetProperty(Document.GetNode(Local), 1));
                }
            }

            FImportAnimation& Animation = Scene.Animations.Emplace();
            Animation.Name      = Object.Name.IsEmpty() ? FString(TEXT("Take")) : Object.Name;
            Animation.StartTime = static_cast<double>(Start) / Units;
            Animation.EndTime   = static_cast<double>(Stop) / Units;
            for (int32 Layer : Data.Layers)
            {
                for (int32 CurveNode : Source.ReadAnimationLayer(Layer).CurveNodes)
                {
                    const int32 Target = Source.ReadCurveNode(CurveNode).Target;
                    if (Target <= 0 || Source.GetObjectAt(Target).Class != TEXT("Model"))
                    {
                        continue;
                    }

                    const int32* Node = UniqueNodes.Find(Target);
                    const FString Path = Node ? FModelAssetFactory::GetNodePath(Scene, *Node) : Source.GetObjectAt(Target).Name;
                    if (!Animation.AnimatedNodes.Contains(Path))
                    {
                        Animation.AnimatedNodes.Add(Path);
                    }
                }
            }

            Scene.Warnings.Add(FString::Printf(TEXT("'%s' has the animation stack '%s', imported as a stub animation that names the %d models it moves"), *Filename, *Animation.Name,
                                               Animation.AnimatedNodes.Size()));
        }
    }

    // Parents before their children; the scene's root isn't a node, so its children are the roots
    int32 AddNode(int32 Model)
    {
        TArray<int32> Added;
        const int32*  Existing = nullptr;
        for (int32 Ancestor = Model; Ancestor > 0; Ancestor = Source.GetParentModel(Ancestor))
        {
            Existing = UniqueNodes.Find(Ancestor);
            if (Existing)
            {
                break;
            }

            Added.Add(Ancestor);
        }

        int32 Index = Existing ? *Existing : -1;
        for (int32 Depth = Added.Size() - 1; Depth >= 0; --Depth)
        {
            // The scene's nodes pass their parents' whole transforms on, as only the inherit type RSrs does, so under another the transform
            // from the parent is the one that puts the model where the file has it. It keeps its own where that's the same, or where the
            // parent's flattens the scene and has no inverse
            const FFBXObject&   Object      = Source.GetObjectAt(Added[Depth]);
            const FFBXTransform Transform   = Source.GetTransform(Object);
            const FDoubleMatrix ParentWorld = Index >= 0 ? NodeWorlds[Index] : DoubleMatrix::MakeIdentity();
            FDoubleMatrix       FromParent  = FFBXScene::ComputeLocalTransform(Transform);
            FDoubleMatrix       World       = DoubleMatrix::Multiply(FromParent, ParentWorld);
            if (Index >= 0 && Transform.InheritType != EFBXInheritType::RSrs)
            {
                World = FFBXScene::ComputeWorldTransform(ParentWorld, Source.GetTransform(Source.GetObjectAt(Source.GetParentModel(Added[Depth]))), Transform);
                const FDoubleMatrix Exact = DoubleMatrix::Multiply(World, DoubleMatrix::Invert(ParentWorld));
                if (IsNearlySame(DoubleMatrix::Multiply(Exact, ParentWorld), World) && !IsNearlySame(Exact, FromParent))
                {
                    FromParent = Exact;
                }
            }

            NodeWorlds.Add(World);
            const FMatrix4 Local = ToEngineLocal(AimLocal(Added[Depth], FromParent), Index < 0);
            FImportNode& Node = Scene.Nodes.Emplace();
            Node.Name           = Object.Name;
            Node.Parent         = Index;
            Node.LocalTransform = Local;
            Index = Scene.Nodes.Size() - 1;
            UniqueNodes.Add(Added[Depth], Index);
        }

        return Index;
    }

    // A model's transform from its parent's, turned to aim the light or camera it places as the import does and turned back from its
    // parent's turn, so the model's children stay where the file puts them
    FDoubleMatrix AimLocal(int32 Model, const FDoubleMatrix& Local) const
    {
        const int32         Parent = Source.GetParentModel(Model);
        const FDoubleMatrix Turned = DoubleMatrix::Multiply(GetAimCorrection(Source.GetObjectAt(Model), false), Local);
        return Parent > 0 ? DoubleMatrix::Multiply(Turned, GetAimCorrection(Source.GetObjectAt(Parent), true)) : Turned;
    }

    // The light or camera a model places, from its node attribute or, in version 6, the model's own properties
    void ConvertLightOrCamera(int32 Model)
    {
        TArray<int32> Attributes;
        Source.GetChildren(Model, TEXT("NodeAttribute"), nullptr, Attributes);
        const FFBXObject& Object    = Source.GetObjectAt(Model);
        const FFBXObject& Attribute = Attributes.IsEmpty() ? Object : Source.GetObjectAt(Attributes[0]);

        TArray<int32> Targets;
        Source.GetChildren(Model, TEXT("Model"), TEXT("LookAtProperty"), Targets);

        // Left out, a light or camera keeps its node, so the paths of the nodes under it stay
        const bool  bLight    = Object.SubClass == TEXT("Light");
        const int32 NodeIndex = AddNode(Model);
        if (bLight ? !bLights : !bCameras)
        {
            return;
        }

        NumTargeted += Targets.IsEmpty() ? 0 : 1;
        if (bLight)
        {
            ConvertLight(Attribute, Object.Name, NodeIndex);
        }
        else
        {
            ConvertCamera(Attribute, Object.Name, NodeIndex);
        }
    }

    // FBX writes a light's intensity as a percentage, 100 for Maya's and Blender's 1, which becomes the engine's candela, or lux for a
    // directional light. Its angles are a spot's whole cone in degrees; an area light is a 2 x 2 rectangle, or a sphere of radius 1, in
    // its node's units, as Maya's are. How a light falls off isn't read: the engine's lights fall off with the square of the distance
    void ConvertLight(const FFBXObject& Attribute, const FString& Name, int32 NodeIndex)
    {
        if (Source.GetInteger(Attribute, TEXT("CastLight"), 1) == 0)
        {
            Scene.Warnings.Add(FString::Printf(TEXT("'%s' is a light that casts no light, so it's left out"), *Name));
            return;
        }

        FImportLight& Light = Scene.Lights.Emplace();
        Light.Name = Name;

        double Color[3] = { 1.0, 1.0, 1.0 };
        Source.GetVector(Attribute, TEXT("Color"), Color);
        Light.Color     = FVector3(static_cast<float>(Color[0]), static_cast<float>(Color[1]), static_cast<float>(Color[2]));
        Light.Intensity = static_cast<float>(Source.GetNumber(Attribute, TEXT("Intensity"), 100.0) / 100.0 * std::pow(2.0, Source.GetNumber(Attribute, TEXT("Exposure"), 0.0)));
        if (Source.GetInteger(Attribute, TEXT("EnableFarAttenuation"), 0) != 0)
        {
            Light.Range = static_cast<float>(Math::Max(Source.GetNumber(Attribute, TEXT("FarAttenuationEnd"), 0.0), 0.0) * MetresPerUnit);
        }

        const int64 Type = Source.GetInteger(Attribute, TEXT("LightType"), 0);
        if (Type == 1)
        {
            Light.Type  = EImportLightType::Directional;
            Light.Shape = EImportLightShape::Distant;
        }
        else if (Type == 2)
        {
            // Older files name the cone's angles HotSpot and Cone angle
            const double Outer = Source.GetNumber(Attribute, TEXT("OuterAngle"), Source.GetNumber(Attribute, TEXT("ConeAngle"), Source.GetNumber(Attribute, TEXT("Cone angle"), 45.0)));
            const double Inner = Source.GetNumber(Attribute, TEXT("InnerAngle"), Source.GetNumber(Attribute, TEXT("HotSpot"), 0.0));
            Light.Type           = EImportLightType::Spot;
            Light.OuterConeAngle = static_cast<float>(Math::Clamp(Outer, 0.0, 180.0) * 0.5 * DEGREES_TO_RADIANS);
            Light.InnerConeAngle = Math::Min(static_cast<float>(Math::Clamp(Inner, 0.0, 180.0) * 0.5 * DEGREES_TO_RADIANS), Light.OuterConeAngle);
        }
        else if (Type == 3 && Source.GetInteger(Attribute, TEXT("AreaLightShape"), 0) == 1)
        {
            Light.Type   = EImportLightType::Point;
            Light.Shape  = EImportLightShape::Sphere;
            Light.Radius = MetresPerUnit;
        }
        else if (Type == 3)
        {
            // A rectangle lights the half space it faces, as a spot of a half-space cone
            Light.Type           = EImportLightType::Spot;
            Light.Shape          = EImportLightShape::Rect;
            Light.Width          = 2.0f * MetresPerUnit;
            Light.Height         = 2.0f * MetresPerUnit;
            Light.OuterConeAngle = static_cast<float>(90.0 * DEGREES_TO_RADIANS);
            Light.InnerConeAngle = Light.OuterConeAngle;
        }
        else
        {
            if (Type != 0)
            {
                Scene.Warnings.Add(FString::Printf(TEXT("'%s' is a light of type %lld, a volume light or one FBX doesn't define, imported as a point light"), *Name, Type));
            }

            Light.Type = EImportLightType::Point;
        }

        Scene.Nodes[NodeIndex].Light = Scene.Lights.Size() - 1;
    }

    // As FbxCamera has a camera: the film gate in inches, squeezed, fitted to the image's aspect ratio by the gate fit, and the field of
    // view from the focal length over that gate or from the angles the aperture mode names
    void ConvertCamera(const FFBXObject& Attribute, const FString& Name, int32 NodeIndex)
    {
        FImportCamera& Camera = Scene.Cameras.Emplace();
        Camera.Name      = Name;
        Camera.NearPlane = static_cast<float>(Source.GetNumber(Attribute, TEXT("NearPlane"), 10.0) * MetresPerUnit);
        Camera.FarPlane  = static_cast<float>(Source.GetNumber(Attribute, TEXT("FarPlane"), 4000.0) * MetresPerUnit);

        // A film without a size takes its format's, or FbxCamera's default of a 35mm TV projection's
        const int64  Format       = Source.GetInteger(Attribute, TEXT("ApertureFormat"), 0);
        const bool   bKnownFormat = Format > 0 && Format < static_cast<int64>(sizeof(APERTURE_FORMATS) / sizeof(APERTURE_FORMATS[0]));
        const double FilmWidth    = Source.GetNumber(Attribute, TEXT("FilmWidth"), APERTURE_FORMATS[bKnownFormat ? Format : 0].Width);
        const double FilmHeight   = Source.GetNumber(Attribute, TEXT("FilmHeight"), APERTURE_FORMATS[bKnownFormat ? Format : 0].Height);
        const double Squeeze      = Source.GetNumber(Attribute, TEXT("FilmSqueezeRatio"), Format == ANAMORPHIC_APERTURE_FORMAT ? 2.0 : 1.0);
        const double FilmX        = FilmWidth > 0.0 ? FilmWidth * (Squeeze > 0.0 ? Squeeze : 1.0) : 1.0;
        const double FilmY        = FilmHeight > 0.0 ? FilmHeight : 1.0;

        // The image's aspect ratio, from its width and height as the aspect ratio mode reads them; a side that's missing follows the film
        double AspectX = Source.GetNumber(Attribute, TEXT("AspectWidth"), Source.GetNumber(Attribute, TEXT("AspectW"), 0.0));
        double AspectY = Source.GetNumber(Attribute, TEXT("AspectHeight"), Source.GetNumber(Attribute, TEXT("AspectH"), 0.0));
        if (AspectX <= 0.0 && AspectY <= 0.0)
        {
            AspectX = FilmX;
            AspectY = FilmY;
        }
        else if (AspectX <= 0.0)
        {
            AspectX = AspectY * FilmX / FilmY;
        }
        else if (AspectY <= 0.0)
        {
            AspectY = AspectX * FilmY / FilmX;
        }

        const int64  AspectMode = Source.GetInteger(Attribute, TEXT("AspectRatioMode"), 0);
        const double Aspect     = AspectMode == 3 ? 1.0 / AspectY : AspectMode == 4 ? AspectX : AspectX / AspectY;
        const double FilmAspect = FilmX / FilmY;

        // Fill and overscan fit the side that keeps the gate over the image or the image over the gate
        int64 GateFit = Source.GetInteger(Attribute, TEXT("GateFit"), 0);
        if (GateFit == 3)
        {
            GateFit = Aspect > FilmAspect ? 2 : 1;
        }
        else if (GateFit == 4)
        {
            GateFit = Aspect < FilmAspect ? 2 : 1;
        }

        double GateX = FilmX;
        double GateY = FilmY;
        if (GateFit == 1)
        {
            GateX = FilmY * Aspect;
        }
        else if (GateFit == 2)
        {
            GateY = FilmX / Aspect;
        }

        if (Source.GetInteger(Attribute, TEXT("CameraProjectionType"), 0) == 1)
        {
            const double OrthoZoom         = Source.GetNumber(Attribute, TEXT("OrthoZoom"), 1.0);
            const double Zoom              = OrthoZoom > 0.0 ? OrthoZoom : 1.0;
            const double FileMetresPerUnit = CentimetresPerUnit / CENTIMETRES_PER_METRE;
            const double Size              = bBlenderFile ? Zoom * MetresPerUnit / FileMetresPerUnit : ORTHOGRAPHIC_UNITS_PER_ZOOM * Zoom * MetresPerUnit;
            Camera.bOrthographic      = true;
            Camera.OrthographicWidth  = static_cast<float>(0.5 * (GateFit == 1 ? Size * Aspect : Size));
            Camera.OrthographicHeight = static_cast<float>(0.5 * (GateFit == 2 ? Size / Aspect : Size));
            Camera.AspectRatio        = Camera.OrthographicWidth / Camera.OrthographicHeight;
        }
        else
        {
            // Half the field of view's tangent across and up; the aperture mode, vertical by default, says which the file gives
            const int64 ApertureMode = Source.GetInteger(Attribute, TEXT("ApertureMode"), 2);
            double TangentX = 0.0;
            double TangentY = 0.0;
            if (ApertureMode == 0)
            {
                TangentX = std::tan(Source.GetNumber(Attribute, TEXT("FieldOfViewX"), 40.0) * 0.5 * DEGREES_TO_RADIANS);
                TangentY = std::tan(Source.GetNumber(Attribute, TEXT("FieldOfViewY"), 40.0) * 0.5 * DEGREES_TO_RADIANS);
            }
            else if (ApertureMode == 1)
            {
                TangentX = std::tan(Source.GetNumber(Attribute, TEXT("FieldOfView"), 25.115) * 0.5 * DEGREES_TO_RADIANS);
                TangentY = TangentX / Aspect;
            }
            else if (ApertureMode == 2)
            {
                TangentY = std::tan(Source.GetNumber(Attribute, TEXT("FieldOfView"), 25.115) * 0.5 * DEGREES_TO_RADIANS);
                TangentX = TangentY * Aspect;
            }
            else
            {
                const double FocalLength = Math::Max(Source.GetNumber(Attribute, TEXT("FocalLength"), 34.893), 1.0e-6);
                TangentX = GateX * MILLIMETRES_PER_INCH * 0.5 / FocalLength;
                TangentY = GateY * MILLIMETRES_PER_INCH * 0.5 / FocalLength;
            }

            if (TangentX > 0.0 && TangentY > 0.0)
            {
                Camera.VerticalFov = static_cast<float>(2.0 * std::atan(TangentY));
                Camera.AspectRatio = static_cast<float>(TangentX / TangentY);
            }
            else
            {
                Scene.Warnings.Add(FString::Printf(TEXT("'%s' is a camera with no field of view, given the import's default"), *Name));
            }
        }

        Scene.Nodes[NodeIndex].Camera = Scene.Cameras.Size() - 1;
    }

    // A layer element checked as CheckCornerElement does, one the mesh has but that can't be read named for the import's warnings
    const FFBXLayerElement* CheckLayer(const FFBXMesh& Mesh, const FFBXLayerElement* Element, const CHAR_T* Kind, const FString& Name)
    {
        const FFBXLayerElement* Checked = CheckCornerElement(Mesh, Element);
        if (Element && !Checked)
        {
            UnreadableLayers.Add(FString::Printf(TEXT("the %s of '%s'"), Kind, *Name));
        }

        return Checked;
    }

    // The most materials of any model placing a geometry, which its polygons may name whichever model is converted first
    int32 GetNumMaterials(int32 Geometry)
    {
        if (const int32* Known = GeometryMaterials.Find(Geometry))
        {
            return *Known;
        }

        TArray<int32> Models;
        TArray<int32> Materials;
        int32         NumMaterials = 0;
        Source.GetParents(Geometry, TEXT("Model"), Models);
        for (int32 Model : Models)
        {
            Source.GetChildren(Model, TEXT("Material"), nullptr, Materials);
            NumMaterials = Math::Max(NumMaterials, Materials.Size());
        }

        GeometryMaterials.Add(Geometry, NumMaterials);
        return NumMaterials;
    }

    // The coordinates each partition reads as the material a model gives it lays its textures: the UV layer of the set they name, or the first
    // where the mesh has none of that name
    void GetPartitionUVs(const TArray<int32>& Materials, int32 NumPartitions, int32 UnnamedPartition, const TArray<FString>& UVSets, TArray<FFBXPartitionUVs>& OutUVs) const
    {
        OutUVs.Clear();
        for (int32 Partition = 0; Partition < NumPartitions; ++Partition)
        {
            FFBXPartitionUVs& UVs      = OutUVs.Emplace();
            const int32*      Material = Partition < Materials.Size() && Partition != UnnamedPartition ? UniqueMaterials.Find(Materials[Partition]) : nullptr;
            if (Material)
            {
                UVs.Placement = MaterialPlacements[*Material];
                UVs.Layer     = Math::Max(UVs.Placement.UVSet.IsEmpty() ? 0 : UVSets.Find(UVs.Placement.UVSet), 0);
            }
        }
    }

    // The mesh a geometry was imported as whose coordinates are what a model of these materials needs, or nullptr
    const FSharedGeometry* FindSharedGeometry(int64 Key, const TArray<int32>& Materials) const
    {
        const TArray<FSharedGeometry>* Imported = UniqueGeometries.Find(Key);
        TArray<FFBXPartitionUVs>       Needed;
        for (int32 Index = 0; Imported && Index < Imported->Size(); ++Index)
        {
            const FSharedGeometry& Shared = (*Imported)[Index];
            GetPartitionUVs(Materials, Shared.NumPartitions, Shared.UnnamedPartition, Shared.UVSets, Needed);

            bool bSame = true;
            for (int32 Partition = 0; Partition < Shared.NumPartitions; ++Partition)
            {
                bSame = bSame && Needed[Partition].Layer == Shared.UVs[Partition].Layer && MovesAlike(Needed[Partition].Placement, Shared.UVs[Partition].Placement);
            }

            if (bSame)
            {
                return &Shared;
            }
        }

        return nullptr;
    }

    void ConvertMesh(int32 Model)
    {
        TRACE_SCOPE(TEXT("FBX: mesh"));
        TArray<int32> Materials;
        Source.GetChildren(Model, TEXT("Material"), nullptr, Materials);
        for (int32 Material : Materials)
        {
            AddMaterial(Material);
        }

        TArray<int32> Geometries;
        Source.GetChildren(Model, TEXT("Geometry"), nullptr, Geometries);
        const int32 Geometry = Geometries.IsEmpty() ? -1 : Geometries[0];
        if (Geometry < 0 || Source.GetObjectAt(Geometry).SubClass != TEXT("Mesh"))
        {
            CheckOtherGeometry(Model);
            return;
        }

        // A skinned mesh is placed in its bind pose; one left out isn't read, its node keeping the model's materials in their order
        TArray<int32> Skins;
        Source.GetDeformers(Geometry, TEXT("Skin"), Skins);
        const bool bSkinned = !Skins.IsEmpty();
        if (bSkinned ? !bSkinnedMeshes : !bMeshes)
        {
            const int32 NodeIndex = AddNode(Model);
            PlaceInBindPose(Model, Geometry, NodeIndex);
            Scene.Nodes[NodeIndex].bSkinned = bSkinned;
            for (int32 Material : Materials)
            {
                Scene.Nodes[NodeIndex].Materials.Add(*UniqueMaterials.Find(Material));
            }

            return;
        }

        // The geometric transform places the geometry alone, not child nodes, so it's part of the mesh; geometry shared by several nodes
        // imports once, unless their geometric transforms or how their textures lie on it differ, and is read only the first time
        const FFBXTransform    Transform = Source.GetTransform(Source.GetObjectAt(Model));
        const FMatrix4         Geometric = ToMatrix4(FFBXScene::ComputeGeometricTransform(Transform));
        const int64            SharedKey = Geometric == FMatrix4::Identity() ? Source.GetObjectAt(Geometry).Id : Source.GetObjectAt(Model).Id;
        const FSharedGeometry* Shared    = FindSharedGeometry(SharedKey, Materials);

        // Only the layer elements the mesh is made from are read
        static const TArray<FString> MeshElements     = { TEXT("LayerElementNormal"), TEXT("LayerElementTangent"), TEXT("LayerElementUV"), TEXT("LayerElementColor"), TEXT("LayerElementMaterial") };
        static const TArray<FString> SmoothedElements = { TEXT("LayerElementUV"), TEXT("LayerElementColor"), TEXT("LayerElementMaterial"), TEXT("LayerElementSmoothing") };
        const FString& Name = Source.GetObjectAt(Model).Name;
        FFBXMesh       Mesh;
        FString        Error;
        if (!Shared && !Source.ReadMesh(Geometry, Mesh, Error, bSmoothingGroups ? &SmoothedElements : &MeshElements))
        {
            Scene.Warnings.Add(FString::Printf(TEXT("'%s': the mesh '%s' can't be read, so it's left out: %s"), *SourceFilename, *Name, *Error));
            return;
        }

        for (const FString& Unread : Mesh.UnreadElements)
        {
            UnreadableLayers.Add(FString::Printf(TEXT("one of '%s' (%s)"), *Name, *Unread));
        }

        const int32 NodeIndex = AddNode(Model);
        PlaceInBindPose(Model, Geometry, NodeIndex);
        Scene.Nodes[NodeIndex].bSkinned = bSkinned;
        NumSkinned += bSkinned ? 1 : 0;

        TArray<int32> BlendShapes;
        Source.GetDeformers(Geometry, TEXT("BlendShape"), BlendShapes);
        NumBlendShapes += BlendShapes.IsEmpty() ? 0 : 1;

        // Polygons go to the partition of the material they name, by polygon or one for all; those that name none, or a material past those of
        // every model placing the geometry, to a partition of no material after the others; without names, every polygon to the first
        const int32    NumNamed = GetNumMaterials(Geometry);
        TArray<double> PolygonMaterials;
        const FFBXLayerElement* MaterialElement = Shared ? nullptr : FindElement(Mesh, TEXT("LayerElementMaterial"), -1);
        const bool bPartitioned = MaterialElement && FFBXScene::ResolveElement(Mesh, *MaterialElement, EFBXMapping::ByPolygon, PolygonMaterials, Error);
        if (MaterialElement && !bPartitioned)
        {
            UnreadableLayers.Add(FString::Printf(TEXT("the materials of '%s'"), *Name));
        }

        int32 NumPartitions    = Shared ? Shared->NumPartitions : bPartitioned ? 0 : 1;
        int32 UnnamedPartition = Shared ? Shared->UnnamedPartition : -1;
        bool  bUnnamed         = false;
        for (int32 Polygon = 0; bPartitioned && Polygon < PolygonMaterials.Size(); ++Polygon)
        {
            const double Value = PolygonMaterials[Polygon];
            const bool   bNamed = Value >= 0.0 && Value < static_cast<double>(NumNamed);
            NumPartitions = bNamed ? Math::Max(NumPartitions, static_cast<int32>(Value) + 1) : NumPartitions;
            bUnnamed      = bUnnamed || !bNamed;
        }

        if (bUnnamed)
        {
            UnnamedPartition = NumPartitions++;
        }

        NumPartitions = Math::Max(NumPartitions, 1);
        TArray<int32> NodeMaterials;
        bool          bMissingMaterial = false;
        for (int32 Partition = 0; Partition < NumPartitions; ++Partition)
        {
            const int32* Material = Partition < Materials.Size() && Partition != UnnamedPartition ? UniqueMaterials.Find(Materials[Partition]) : nullptr;
            bMissingMaterial = bMissingMaterial || !Material;
            NodeMaterials.Add(Material ? *Material : -1);
        }

        if (bMissingMaterial)
        {
            MeshesWithoutMaterial.Add(FString::Printf(TEXT("'%s'"), *Name));
        }

        Scene.Nodes[NodeIndex].Materials = ::Move(NodeMaterials);
        if (Shared)
        {
            Scene.Nodes[NodeIndex].Mesh = Shared->Mesh;
            return;
        }

        // Each partition's polygons of three or more corners, in order, grouped in one pass; lines and points are left out
        const int32   NumPolygons = Mesh.PolygonStarts.Size() - 1;
        TArray<int32> PolygonPartitions;
        TArray<int32> PartitionStarts;
        int32         NumIndices = 0;
        PolygonPartitions.Reset(NumPolygons, 0);
        PartitionStarts.Reset(NumPartitions + 1, 0);
        for (int32 Polygon = 0; Polygon < NumPolygons; ++Polygon)
        {
            const double Value = bPartitioned ? PolygonMaterials[Polygon] : 0.0;
            const int32  Count = Mesh.PolygonStarts[Polygon + 1] - Mesh.PolygonStarts[Polygon];
            PolygonPartitions[Polygon] = !bPartitioned ? 0 : Value >= 0.0 && Value < static_cast<double>(NumNamed) ? static_cast<int32>(Value) : UnnamedPartition;
            if (Count >= 3)
            {
                ++PartitionStarts[PolygonPartitions[Polygon] + 1];
                NumIndices += (Count - 2) * 3;
            }
            else
            {
                ++NumShortPolygons;
            }
        }

        for (int32 Partition = 0; Partition < NumPartitions; ++Partition)
        {
            PartitionStarts[Partition + 1] += PartitionStarts[Partition];
        }

        TArray<int32> PartitionPolygons;
        TArray<int32> PartitionEnds = PartitionStarts;
        PartitionPolygons.Resize(PartitionStarts[NumPartitions]);
        for (int32 Polygon = 0; Polygon < NumPolygons; ++Polygon)
        {
            if (Mesh.PolygonStarts[Polygon + 1] - Mesh.PolygonStarts[Polygon] >= 3)
            {
                PartitionPolygons[PartitionEnds[PolygonPartitions[Polygon]]++] = Polygon;
            }
        }

        const FFBXLayerElement* NormalElement  = CheckLayer(Mesh, FindElement(Mesh, TEXT("LayerElementNormal"), -1), TEXT("normals"), Name);
        const FFBXLayerElement* TangentElement = CheckLayer(Mesh, FindElement(Mesh, TEXT("LayerElementTangent"), -1), TEXT("tangents"), Name);
        const FFBXLayerElement* ColorElement   = CheckLayer(Mesh, FindElement(Mesh, TEXT("LayerElementColor"), 0), TEXT("colours"), Name);

        // The UV layers, the first ahead of the rest, of which each partition reads one
        TArray<const FFBXLayerElement*> UVElements;
        TArray<FString>                 UVSets;
        if (const FFBXLayerElement* First = FindElement(Mesh, TEXT("LayerElementUV"), 0))
        {
            UVElements.Add(First);
            for (const FFBXLayerElement& Element : Mesh.Elements)
            {
                if (Element.Type == TEXT("LayerElementUV") && &Element != First)
                {
                    UVElements.Add(&Element);
                }
            }
        }

        for (const FFBXLayerElement* Element : UVElements)
        {
            UVSets.Add(Element->Name);
        }

        // The file's tangents follow its first UV layer as it is, so textures laid otherwise need tangents of their own
        TArray<FFBXPartitionUVs> PartitionUVs;
        GetPartitionUVs(Materials, NumPartitions, UnnamedPartition, UVSets, PartitionUVs);
        bool bTangents = TangentElement != nullptr;
        for (const FFBXPartitionUVs& UVs : PartitionUVs)
        {
            bTangents = bTangents && (UVElements.IsEmpty() || (UVs.Layer == 0 && !IsMoved(UVs.Placement)));
        }

        TangentElement = bTangents ? TangentElement : nullptr;

        TArray<const FFBXLayerElement*> CheckedUVs;
        CheckedUVs.Reset(UVElements.Size(), nullptr);
        for (int32 Layer = 0; Layer < UVElements.Size(); ++Layer)
        {
            if (PartitionUVs.ContainsWithPredicate([Layer](const FFBXPartitionUVs& UVs) { return UVs.Layer == Layer; }))
            {
                CheckedUVs[Layer] = CheckLayer(Mesh, UVElements[Layer], TEXT("UVs"), Name);
            }
        }

        // From the smoothing groups, as asked, the file's normals and tangents not read; a mesh without groups has its normals computed
        const FFBXLayerElement* SmoothingElement = bSmoothingGroups ? FindElement(Mesh, TEXT("LayerElementSmoothing"), -1) : nullptr;
        TArray<FVector3>        GroupNormals;
        if (SmoothingElement && !ComputeGroupNormals(Mesh, *SmoothingElement, GroupNormals))
        {
            UnreadableLayers.Add(FString::Printf(TEXT("the smoothing groups of '%s'"), *Name));
        }

        // Without normals, each control point's is smooth over the polygons around it, each weighted by its area
        TArray<FVector3> PointNormals;
        if (!NormalElement)
        {
            PointNormals.Reset(Mesh.Points.Size() / 3, FVector3(0.0f, 0.0f, 0.0f));
            for (int32 Polygon = 0; Polygon < NumPolygons; ++Polygon)
            {
                const FVector3 Normal = GetPolygonNormal(Mesh, Polygon);
                for (int32 Corner = Mesh.PolygonStarts[Polygon]; Corner < Mesh.PolygonStarts[Polygon + 1]; ++Corner)
                {
                    PointNormals[Mesh.PolygonVertices[Corner]] += Normal;
                }
            }

            for (FVector3& Normal : PointNormals)
            {
                Normal = FoldNegativeZero(Normal.GetNormalized());
            }
        }

        FMeshData Data;
        Data.VertexAttributes |= ColorElement ? EMeshVertexAttributes::Color : EMeshVertexAttributes::None;
        Data.SubMeshes.Resize(NumPartitions);
        Data.Indices.Reserve(NumIndices);
        // Each partition welds its corners on its own, so a submesh's indices stay inside the vertices its range gives. The vertices go into
        // chunks while the source mesh is held, and into one array once it's freed, so a mesh of millions isn't held twice as its array grows
        FVertexWelder Welder;
        FVertexChunks Vertices;
        TArray<int32> PolygonCorners;

        // Normals stand on a surface the geometric transform stretches as its inverse does, and tangents along it, neither keeping its length;
        // a turn alone leaves both as they are. One that mirrors the mesh turns its triangles over too
        const bool     bStretched      = Transform.GeometricScaling[0] != 1.0 || Transform.GeometricScaling[1] != 1.0 || Transform.GeometricScaling[2] != 1.0;
        const double   Stretch         = Transform.GeometricScaling[0] * Transform.GeometricScaling[1] * Transform.GeometricScaling[2];
        const FMatrix4 NormalTransform = bStretched && Stretch != 0.0 ? ToMatrix4(DoubleMatrix::Invert(FFBXScene::ComputeGeometricTransform(Transform))).GetTranspose() : Geometric;
        for (int32 Partition = 0; Partition < NumPartitions; ++Partition)
        {
            const FFBXPartitionUVs& UVs         = PartitionUVs[Partition];
            const FFBXLayerElement* UVElement   = CheckedUVs.IsEmpty() ? nullptr : CheckedUVs[UVs.Layer];
            const bool              bMovedUVs   = IsMoved(UVs.Placement);
            const FFBXUVTransform   UVTransform = MakeUVTransform(UVs.Placement);

            Welder.Reset();
            FSubMesh& SubMesh = Data.SubMeshes[Partition];
            SubMesh.BaseVertex    = Vertices.Size();
            SubMesh.StartIndex    = Data.Indices.Size();
            SubMesh.MaterialIndex = Partition;
            for (int32 Grouped = PartitionStarts[Partition]; Grouped < PartitionStarts[Partition + 1]; ++Grouped)
            {
                const int32 Polygon = PartitionPolygons[Grouped];
                const int32 First   = Mesh.PolygonStarts[Polygon];
                const int32 Count   = Mesh.PolygonStarts[Polygon + 1] - First;

                PolygonCorners.Clear();
                ImportScenes::TriangulatePolygon(Mesh.Points, Mesh.PolygonVertices.Data() + First, Count, PolygonCorners);
                for (int32 Triangle = 0; Triangle < PolygonCorners.Size(); Triangle += 3)
                {
                    const int32 Corners[3] = { PolygonCorners[Triangle], PolygonCorners[Triangle + (Stretch < 0.0 ? 2 : 1)], PolygonCorners[Triangle + (Stretch < 0.0 ? 1 : 2)] };
                    for (int32 PolygonCorner : Corners)
                    {
                        const int32 Corner = First + PolygonCorner;
                        const int32 Point  = Mesh.PolygonVertices[Corner];
                        FSourceVertex Vertex;
                        const FVector3 Position(static_cast<float>(Mesh.Points[Point * 3]), static_cast<float>(Mesh.Points[Point * 3 + 1]), static_cast<float>(Mesh.Points[Point * 3 + 2]));
                        Vertex.Position = Geometric.Transform(Position) * MetresPerUnit;
                        if (!GroupNormals.IsEmpty())
                        {
                            Vertex.Normal = NormalTransform.TransformNormal(GroupNormals[Corner]);
                        }
                        else if (NormalElement)
                        {
                            const FFBXLayerElement& Element = *NormalElement;
                            Vertex.Normal = NormalTransform.TransformNormal(FVector3(GetCornerComponent(Mesh, Element, Corner, Polygon, 0), GetCornerComponent(Mesh, Element, Corner, Polygon, 1), GetCornerComponent(Mesh, Element, Corner, Polygon, 2)));
                        }
                        else
                        {
                            Vertex.Normal = NormalTransform.TransformNormal(PointNormals[Point]);
                        }

                        if (TangentElement)
                        {
                            const FFBXLayerElement& Element = *TangentElement;
                            Vertex.Tangent = Geometric.TransformNormal(FVector3(GetCornerComponent(Mesh, Element, Corner, Polygon, 0), GetCornerComponent(Mesh, Element, Corner, Polygon, 1), GetCornerComponent(Mesh, Element, Corner, Polygon, 2)));
                        }

                        if (bStretched)
                        {
                            Vertex.Normal  = Vertex.Normal.GetNormalized();
                            Vertex.Tangent = Vertex.Tangent.GetNormalized();
                        }

                        if (UVElement)
                        {
                            float U = GetCornerComponent(Mesh, *UVElement, Corner, Polygon, 0);
                            float V = GetCornerComponent(Mesh, *UVElement, Corner, Polygon, 1);
                            if (bMovedUVs)
                            {
                                const double SourceU = U;
                                const double SourceV = V;
                                U = static_cast<float>(SourceU * UVTransform.U[0] + SourceV * UVTransform.U[1] + UVTransform.U[2]);
                                V = static_cast<float>(SourceU * UVTransform.V[0] + SourceV * UVTransform.V[1] + UVTransform.V[2]);
                            }

                            Vertex.TexCoord = FVector2(U, 1.0f - V);
                        }

                        // Colour layers hold sRGB-encoded values, as Blender and the DCCs write them
                        if (ColorElement)
                        {
                            const FFBXLayerElement& Element = *ColorElement;
                            Vertex.Color = FSourceVertex::MakeEncodedColor(GetCornerComponent(Mesh, Element, Corner, Polygon, 0), GetCornerComponent(Mesh, Element, Corner, Polygon, 1),
                                GetCornerComponent(Mesh, Element, Corner, Polygon, 2), Element.NumComponents >= 4 ? GetCornerComponent(Mesh, Element, Corner, Polygon, 3) : 1.0f);
                        }

                        Data.Indices.Add(Welder.Weld(Vertices, Vertex));
                    }
                }
            }

            SubMesh.VertexCount = Vertices.Size() - SubMesh.BaseVertex;
            SubMesh.IndexCount  = Data.Indices.Size() - SubMesh.StartIndex;
        }

        // The source mesh and the weld table aren't needed for the rest
        Welder.Reset();
        Mesh = FFBXMesh();
        PartitionPolygons.Reset();
        PolygonMaterials.Reset();
        const bool bGroupNormals = !GroupNormals.IsEmpty();
        PointNormals.Clear(true);
        GroupNormals.Clear(true);
        Vertices.MoveTo(Data.Vertices);

        if (bReverseHandedness)
        {
            Data.ReverseHandedness();
        }

        if (bInvertAxisX)
        {
            Data.InvertAxisX();
        }

        if (bSmoothingGroups && !bGroupNormals && !Data.Indices.IsEmpty())
        {
            MeshesWithoutSmoothing.Add(FString::Printf(TEXT("'%s'"), *Name));
            Data.ComputeNormals(SmoothingAngle);
        }

        if (!bTangents || bRecalculateTangents)
        {
            Data.CalculateTangents();
        }
        else
        {
            Data.CalculateTangentSigns();
        }

        int32 MeshIndex = -1;
        if (!Data.Vertices.IsEmpty())
        {
            Data.Name = Source.GetObjectAt(Model).Name;
            MeshIndex = Scene.Meshes.Size();
            Scene.Meshes.Add(::Move(Data));
        }
        else
        {
            EmptyMeshes.Add(FString::Printf(TEXT("'%s'"), *Name));
        }

        Scene.Nodes[NodeIndex].Mesh = MeshIndex;

        FSharedGeometry& Imported = UniqueGeometries.FindOrAdd(SharedKey).Emplace();
        Imported.Mesh             = MeshIndex;
        Imported.NumPartitions    = NumPartitions;
        Imported.UnnamedPartition = UnnamedPartition;
        Imported.UVSets           = ::Move(UVSets);
        Imported.UVs              = ::Move(PartitionUVs);
    }

    const FFBXScene& Source;
    FString          Directory;
    FString          SourceFilename;
    TArray<FString>  ChosenStacks;
    FImportScene&    Scene;
    bool             bApplyScaleFactor    = false;
    bool             bReverseHandedness   = false;
    bool             bInvertAxisX         = false;
    bool             bRecalculateTangents = false;
    bool             bSpecularMapIsORM    = false;
    bool             bMeshes              = true;
    bool             bSkinnedMeshes       = true;
    bool             bMaterials           = true;
    bool             bTextures            = true;
    bool             bLights              = true;
    bool             bCameras             = true;
    bool             bAnimations          = true;
    bool             bKeepInvisible       = false;
    bool             bSmoothingGroups     = false;
    float            SmoothingAngle       = 60.0f;
    bool             bBlenderFile         = false;
    int32            NumSkinned           = 0;
    int32            NumTargeted          = 0;
    int32            NumShortPolygons     = 0;
    int32            NumHidden            = 0;
    int32            NumBlendShapes       = 0;

    // What the meshes lose, each named, for the warnings the import ends with
    TArray<FString> MeshesWithoutMaterial;
    TArray<FString> EmptyMeshes;
    TArray<FString> UnreadableLayers;
    TArray<FString> LayeredMaterials;
    TArray<FString> ProceduralMaterials;
    TArray<FString> OtherGeometries;
    TArray<FString> MeshesWithoutSmoothing;

    // Metres in one of the file's units, from its UnitScaleFactor in centimetres, or 1 to keep its own units; and its axes as the engine's
    double   CentimetresPerUnit = 1.0;
    float    MetresPerUnit      = 1.0f;
    FMatrix4 AxisConversion;

    TMap<int32, int32>                   UniqueMaterials;
    TMap<FString, TArray<int32>>         UniqueTextures;
    TMap<FString, FString>               FilesByName;
    bool                                 bListedFiles = false;
    TMap<int32, int32>                   UniqueNodes;
    TMap<int64, TArray<FSharedGeometry>> UniqueGeometries;

    /** @brief How each scene material's textures lie on its meshes, and the most materials of any model placing a geometry */
    TArray<FFBXPlacement> MaterialPlacements;
    TMap<int32, int32>    GeometryMaterials;

    /** @brief Each node's transform to the file's scene, before the import turns or scales anything */
    TArray<FDoubleMatrix> NodeWorlds;
};

// The application that wrote the file, as its SceneInfo's Original|ApplicationName gives it, or LastSaved|ApplicationName, or empty
static FString GetApplicationName(const FFBXDocument& Document)
{
    const int32 Header     = Document.FindChild(0, TEXT("FBXHeaderExtension"));
    const int32 Info       = Header >= 0 ? Document.FindChild(Header, TEXT("SceneInfo")) : -1;
    const int32 Properties = Info >= 0 ? Document.FindChild(Info, TEXT("Properties70")) : -1;
    FString Original;
    FString LastSaved;
    for (int32 Child = Properties >= 0 ? Document.GetNode(Properties).FirstChild : -1; Child >= 0; Child = Document.GetNode(Child).NextSibling)
    {
        const FFBXNode& Node = Document.GetNode(Child);
        if (Node.Name != TEXT("P") || Node.NumProperties < 5)
        {
            continue;
        }

        const FString Name = Document.GetString(Document.GetProperty(Node, 0));
        FString& Target = Name == TEXT("Original|ApplicationName") ? Original : LastSaved;
        if (Name == TEXT("Original|ApplicationName") || Name == TEXT("LastSaved|ApplicationName"))
        {
            Target = Document.GetString(Document.GetProperty(Node, 4));
        }
    }

    return Original.IsEmpty() ? LastSaved : Original;
}

bool FFBXImporter::ImportFromFile(const FStringView& InFilename, EMeshImportFlags InFlags, FImportScene& OutScene, FString& OutError)
{
    FModelImportOptions Options;
    Options.Flags = InFlags;
    return ImportFromFile(InFilename, Options, OutScene, OutError);
}

bool FFBXImporter::ImportFromFile(const FStringView& InFilename, const FModelImportOptions& Options, FImportScene& OutScene, FString& OutError)
{
    TRACE_SCOPE(TEXT("FBX: import"));
    const FString Filename = FString(InFilename);
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
    TArray64<uint8>         Bytes;
    if (!FileHandle || !File::ReadFile(FileHandle.Get(), Bytes))
    {
        OutError = FString::Printf(TEXT("'%s' can't be read"), *Filename);
        return false;
    }

    FFBXDocument Document;
    FFBXScene    Source;
    FString      Error;
    if (!Document.Read(::Move(Bytes), Error) || !Source.Read(Document, Error))
    {
        OutError = FString::Printf(TEXT("'%s' isn't an FBX file that can be read: %s"), *Filename, *Error);
        return false;
    }

    // The stacks the options name must be the file's, unless animations are left out
    TArray<int32> Stacks;
    Source.GetAnimationStacks(Stacks);
    for (const FString& Name : (Options.Flags & EMeshImportFlags::ExcludeAnimations) == EMeshImportFlags::None ? Options.FBXAnimationStacks : TArray<FString>())
    {
        if (!Stacks.ContainsWithPredicate([&Source, &Name](int32 Stack) { return Source.GetObjectAt(Stack).Name == Name; }))
        {
            OutError = FString::Printf(TEXT("'%s' has no animation stack '%s', which the settings name"), *Filename, *Name);
            return false;
        }
    }

    // Blender writes its materials by conventions of its own, and its normal maps green-up
    const bool bBlender = GetApplicationName(Document).StartsWith(TEXT("Blender"));

    FImportScene       Scene;
    FFBXSceneConverter Converter(Source, Filename, Options, bBlender, Scene);
    Converter.Convert(Filename);

    // Normal maps are green-down unless Blender wrote the file, as it renders them green-up alone; the application saving a file doesn't
    // tell otherwise, as Maya saved the samples' Bistro and Sun Temple with green-down maps made for Lumberyard and Unreal
    if (bBlender)
    {
        for (FImportMaterial& Material : Scene.Materials)
        {
            Material.MaterialFlags |= EMaterialFlags::NormalMapPositiveY;
        }
    }

    for (const FString& Warning : Source.GetWarnings())
    {
        Scene.Warnings.Add(FString::Printf(TEXT("'%s': %s"), *Filename, *Warning));
    }

    Scene.Meshes.Shrink();
    Scene.Materials.Shrink();
    LOG_INFO("[FFBXImporter]: Loaded Model '%s' which contains %d nodes, %d meshes and %d materials", *Filename, Scene.Nodes.Size(), Scene.Meshes.Size(), Scene.Materials.Size());
    OutScene = ::Move(Scene);
    return true;
}

bool FFBXImporter::MatchExtenstion(const FStringView& FileName)
{
    return FileName.EndsWith(TEXT(".fbx"), EStringCaseType::NoCase);
}
