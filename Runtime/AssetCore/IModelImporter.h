#pragma once
#include "Core/Core.h"
#include "Core/Containers/Map.h"
#include "Core/Containers/String.h"
#include "Core/Containers/SharedPtr.h"
#include "Core/Templates/NumericLimits.h"

struct FImportScene;

enum class EMeshImportFlags : uint32
{
    None = 0,

    ApplyScaleFactor    = BIT(1),
    ForceLeftHanded     = BIT(2),
    InvertAxisX         = BIT(3),
    RecalculateTangents = BIT(4),

    /** Look beside a material's base colour for maps the source doesn't name, such as a _Translucency map */
    FindCompanionMaps   = BIT(5),

    /** Keep what the source marks as a proxy or a guide, such as USD's proxy and guide purposes, which are otherwise left out */
    KeepProxies         = BIT(6),
    KeepGuides          = BIT(19),

    /** Leave out what the source marks for final renders, such as USD's render purpose, as an import of proxies alone does */
    ExcludeRenderPurpose = BIT(20),

    /** Leave out what the source loads on demand, such as USD's payloads, which aren't composed or read */
    ExcludePayloads     = BIT(21),

    /** Make the meshes' normals from the source's smoothing groups rather than its normals, computing them where a mesh has none */
    NormalsFromSmoothingGroups = BIT(22),

    /** Keep what the source marks invisible, which is otherwise left out */
    KeepInvisible       = BIT(7),

    /** An FBX material's specular map holds occlusion, roughness and metalness in red, green and blue, as Lumberyard and Unreal exports pack them */
    SpecularMapIsORM    = BIT(8),

    /** An OBJ material's map_Ka and Ka are its metalness and its Kd multiplies its base colour map, as Crytek's PBR Sponza writes them, rather than classic Phong */
    OBJSponzaConvention = BIT(9),

    /**
     * Leave out what's named, its reading and its warnings with it, keeping every node so their paths stay. Meshes are those not skinned,
     * outside instancers' prototypes, which go with the instancers; a mesh left out keeps its node's material slots. Materials left out are
     * read quietly and textures left out named without being read, so each mesh is as it is with them, its coordinates read from its
     * material; the model factory then writes neither. Lights take dome lights' skies with them, and animations geometry caches
     */
    ExcludeMeshes        = BIT(10),
    ExcludeSkinnedMeshes = BIT(11),
    ExcludeMaterials     = BIT(12),
    ExcludeTextures      = BIT(13),
    ExcludeLights        = BIT(14),
    ExcludeCameras       = BIT(15),
    ExcludeAnimations    = BIT(16),
    ExcludeInstancers    = BIT(17),
    ExcludeVolumes       = BIT(18),

    Default = ApplyScaleFactor | ForceLeftHanded | FindCompanionMaps | SpecularMapIsORM
};

ENUM_CLASS_OPERATORS(EMeshImportFlags);

struct FModelImportOptions
{
    EMeshImportFlags Flags = EMeshImportFlags::Default;

    /** @brief A selection for each variant set by its name, which wins over the source's own, for formats with variant sets such as USD */
    TMap<FString, FString> VariantSelections;

    /** @brief How many times subdivision surfaces are refined where the source doesn't author a level, or their cages imported instead */
    int32 SubdivisionLevel  = 2;
    bool  bSubdivisionCages = false;

    /** @brief The angle in degrees normals computed where smoothing groups are wanted but a mesh has none stay smooth to */
    float NormalSmoothingAngle = 60.0f;

    /** @brief The glTF scene to import, by its name or its index, or empty for the default scene, or the first */
    FString GLTFScene;

    /** @brief The FBX animation stacks to import, by name, or empty for every one */
    TArray<FString> FBXAnimationStacks;

    /** @brief The time an Alembic import spans, in seconds: its first frame at the start, and its caches' and animations' frames within */
    double AlembicStartTime = TNumericLimits<double>::Lowest();
    double AlembicEndTime   = TNumericLimits<double>::Max();
};

struct IModelImporter
{
    virtual ~IModelImporter() = default;

    /** @return Returns false when the file can't be imported, with OutError saying why */
    virtual bool ImportFromFile(const FStringView& Filename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError) = 0;

    /** @brief Import with options a format may use besides the flags; one that has none of its own imports with the flags alone */
    virtual bool ImportFromFile(const FStringView& Filename, const FModelImportOptions& Options, FImportScene& OutScene, FString& OutError)
    {
        return ImportFromFile(Filename, Options.Flags, OutScene, OutError);
    }

    virtual bool MatchExtenstion(const FStringView& FileName) = 0;
};
