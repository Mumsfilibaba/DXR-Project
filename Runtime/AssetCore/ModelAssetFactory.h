#pragma once
#include "AssetCore/AssetFactory.h"
#include "AssetCore/TextureAssetFactory.h"
#include "AssetCore/IModelImporter.h"
#include "AssetCore/ImportScene.h"

enum class EModelBlendMode : uint8
{
    /** @brief A mask where the opacity's texture is mostly clear or solid, and translucent where it isn't or the opacity has no texture */
    Auto = 0,

    /** @brief Alpha-tested at BlendMaskCutoff */
    Mask = 1,

    /** @brief Alpha-blended in the forward pass */
    Translucent = 2,
};

enum class ENormalMapConvention : uint8
{
    /** @brief As the source says: green-up for glTF, USD and MaterialX and for files Blender wrote, green-down for other FBX and OBJ files */
    Source = 0,

    /** @brief Green up, as OpenGL, Blender and Maya author them */
    PositiveY = 1,

    /** @brief Green down, as Direct3D, 3ds Max and Unreal author them */
    NegativeY = 2,
};

enum class EModelUpAxis : uint8
{
    /** @brief The axis the source says is up, such as an FBX's or a USD stage's, or Y where it says none, as OBJ, glTF and Alembic don't */
    Source = 0,

    Y = 1,
    Z = 2,
};

enum class EModelNormals : uint8
{
    /** @brief As the source gives them, and where it gives none as its format makes them */
    Import = 0,

    /** @brief From the faces, smooth across edges where they turn by at most NormalSmoothingAngle degrees */
    Compute = 1,

    /** @brief From the source's smoothing groups, such as OBJ's s and FBX's smoothing; a source without them computes them */
    SmoothingGroups = 2,
};

enum class EModelImportMode : uint8
{
    /** @brief A mesh asset for each mesh the selected nodes place, in its own space, with the first such node's materials as its defaults */
    Separate = 0,

    /** @brief One mesh asset holding the selected nodes' meshes with their transforms applied, a submesh and material slot for each part */
    Combine = 1,
};

struct FModelImportSettings
{
    EModelImportMode Mode = EModelImportMode::Separate;

    /** @brief The paths of the nodes to import, such as "Building/Door", each with the nodes under it, or empty for every node */
    TArray<FString> Nodes;

    bool bForceLeftHanded     = true;
    bool bInvertAxisX         = false;
    bool bApplyScaleFactor    = true;
    bool bRecalculateTangents = false;

    /** @brief Look beside each material's base colour for maps the source doesn't name, such as a _Translucency map */
    bool bFindCompanionMaps = true;

    /** @brief A scale over the source's units, and the axis its content has up, which the import turns to the engine's +Y */
    float        Scale  = 1.0f;
    EModelUpAxis UpAxis = EModelUpAxis::Source;

    /** @brief The meshes' normals, and the angle computed ones stay smooth to; computed normals take computed tangents */
    EModelNormals Normals              = EModelNormals::Import;
    float         NormalSmoothingAngle = 60.0f;

    /**
     * @brief What the import includes, each left out completely when off, its warnings with it: meshes, those the source skins apart, which
     * import static in their bind pose; the materials the nodes bind, a mesh's slots keeping their names without them, and their textures;
     * lights with dome lights' skies; cameras; animations, a geometry cache's frames among them, without which it's its first frame; instancers
     * with their prototypes; and volumes
     */
    bool bImportMeshes        = true;
    bool bImportSkinnedMeshes = true;
    bool bImportMaterials     = true;
    bool bImportTextures      = true;
    bool bImportLights        = true;
    bool bImportCameras       = true;
    bool bImportAnimations    = true;
    bool bImportInstancers    = true;
    bool bImportVolumes       = true;

    /**
     * @brief The purposes imported, such as USD's: what's for final renders, proxies and guides, what has no purpose always; each left out
     * isn't warned of, but proxies and guides are, as they're left out unless asked for
     */
    bool bImportRenderPurpose = true;
    bool bImportProxyPurpose  = false;
    bool bImportGuidePurpose  = false;

    /** @brief Import what the source loads on demand, such as USD's payloads, which otherwise aren't composed or read */
    bool bImportPayloads = true;

    /** @brief Keep what the source marks invisible */
    bool bKeepInvisible = false;

    /** @brief An FBX material's specular map holds occlusion, roughness and metalness in red, green and blue, as Lumberyard and Unreal exports pack them */
    bool bSpecularMapIsORM = true;

    /** @brief An OBJ material's map_Ka and Ka are its metalness and its Kd multiplies its base colour map, as Crytek's PBR Sponza writes them */
    bool bOBJSponzaConvention = false;

    /** @brief A material whose source declares no transparency blends with its base colour's alpha when enough of it is clear, as BlendMode says */
    bool bAlphaFromBaseColor = true;

    /** @brief A selection for each variant set by its name, which wins over the source's own, for formats with variant sets such as USD */
    TMap<FString, FString> VariantSelections;

    /** @brief The glTF scene imported, by its name or index, or empty for its default scene, or else its first */
    FString GLTFScene;

    /** @brief The FBX animation stacks imported, by name, or empty for every one */
    TArray<FString> FBXAnimationStacks;

    /** @brief The time an Alembic import spans, in seconds, each end the archive's own where it isn't given */
    double AlembicStartTime = TNumericLimits<double>::Lowest();
    double AlembicEndTime   = TNumericLimits<double>::Max();

    /** @brief How many times subdivision surfaces are refined, from 1 to 6, where the source doesn't author a level of its own */
    int32 SubdivisionLevel = 2;

    /** @brief Import subdivision surfaces as their cages, unrefined */
    bool bSubdivisionCages = false;

    /** @brief Compress the textures to the BCn format their use calls for */
    bool bCompressTextures = true;

    /** @brief The largest width or height a texture keeps, or 0 for its source's size */
    int32 MaxTextureResolution = 0;

    /**
     * @brief Settings for single textures by asset name, such as "Textures/Brick", each an object of the texture factory's settings that
     * replace the ones the import gives that texture, so a texture's own settings survive the model's reimport
     */
    TMap<FString, FJsonValue> TextureSettings;

    /** @brief Which way the normal maps' green points, for every material, and for materials by name over it */
    ENormalMapConvention                  NormalMapConvention = ENormalMapConvention::Source;
    TMap<FString, ENormalMapConvention>   MaterialNormalMapConventions;

    /** @brief How the materials the source alpha-blends are imported; BlendAsMask, kept from before, makes them masks whatever BlendMode says */
    EModelBlendMode BlendMode       = EModelBlendMode::Auto;
    bool            bBlendAsMask    = false;
    float           BlendMaskCutoff = 0.5f;
};

class ASSETCORE_API FModelAssetFactory final : public IAssetFactory
{
public:
    static bool ReadSettings(const FJsonValue& Value, FModelImportSettings& OutSettings, FString& OutError);

    NODISCARD static FJsonValue WriteSettings(const FModelImportSettings& Settings);

    /** @return Returns the node's name after its parents', joined by '/', which the Nodes setting selects it by */
    NODISCARD static FString GetNodePath(const FImportScene& Scene, int32 NodeIndex);

    /** @return Returns Name with the characters a file name can't hold replaced by '_', or "Unnamed" for nothing left */
    NODISCARD static FString MakeFileName(const FString& Name);

    explicit FModelAssetFactory(const TSharedPtr<FTextureAssetFactory>& InTextureFactory);
    ~FModelAssetFactory();

    virtual const CHAR_T* GetName() const override;
    virtual TArray<FString> GetExtensions() const override;
    virtual TArray<EAssetType> GetAssetTypes() const override;
    virtual void GetCompanionFiles(const FString& SourcePath, TArray<FString>& OutFiles) const override;
    virtual bool Import(FAssetImportContext& Context, TArray<FImportedAsset>& OutAssets, FJsonValue& OutSettings, FString& OutError) override;

    /** @brief The factory a source's skies, such as USD's dome lights, import with as environment assets; without one they're left out with a warning */
    void SetEnvironmentFactory(const TSharedPtr<IAssetFactory>& InEnvironmentFactory);

    /** @brief The factory a scene's volumes import through, each of their files a volume asset beside the model's */
    void SetVolumeFactory(const TSharedPtr<IAssetFactory>& InVolumeFactory);

    /** @brief Import the files Importer matches with it, ahead of the importers registered before it, such as a format a plugin reads */
    void RegisterImporter(const TSharedPtr<IModelImporter>& Importer);

private:
    NODISCARD IModelImporter* FindImporter(const FString& SourcePath) const;

    TSharedPtr<FTextureAssetFactory>   TextureFactory;
    TSharedPtr<IAssetFactory>          EnvironmentFactory;
    TSharedPtr<IAssetFactory>          VolumeFactory;
    TArray<TSharedPtr<IModelImporter>> Importers;
};
