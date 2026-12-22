#pragma once
#include "AssetCore/ImportScene.h"
#include "FormatMaterialX/MaterialX.h"

// The texture coordinates a material's textures read: a set by index or by name, through an affine transform, u' = M[0] u + M[1] v + M[2]
// and v' = M[3] u + M[4] v + M[5]
struct FMaterialXCoordinates
{
    /** @brief The set by geometric property or primvar name, such as "st", or empty for the set by index */
    FString Name;
    int32   Index = 0;
    float   Transform[6] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };

    bool IsTransformed() const
    {
        return Transform[0] != 1.0f || Transform[1] != 0.0f || Transform[2] != 0.0f || Transform[3] != 0.0f || Transform[4] != 1.0f || Transform[5] != 0.0f;
    }

    bool operator==(const FMaterialXCoordinates& Other) const
    {
        for (int32 Element = 0; Element < 6; ++Element)
        {
            if (Transform[Element] != Other.Transform[Element])
            {
                return false;
            }
        }

        return Name == Other.Name && Index == Other.Index;
    }
};

// Where a converted material's textures go: the importer finds the file its way, the textures of a USD stage or a .mtlx's folder
struct IMaterialXTextures
{
    virtual ~IMaterialXTextures() = default;

    /** @return Returns the scene texture a file a material reads becomes, or -1 when it isn't there */
    virtual int32 AddTexture(FImportMaterial& Material, EMaterialTexture::Type Slot, const FString& File, bool bLinear) = 0;

    virtual void AddWarning(const FString& Warning) = 0;

    /** @brief A warning about a texture, which goes where the others do unless the import leaves textures out */
    virtual void AddTextureWarning(const FString& Warning) = 0;
};

class ASSETCORE_API FMaterialXMaterialConverter : public FNonCopyable
{
public:
    /**
     * @return Returns the node definitions and implementation graphs of MaterialX 1.39.4's libraries, which the engine ships in
     * Assets/MaterialX, read once and shared, or nullptr with the reason when they can't be read
     */
    static const FMaterialXDocument* GetStandardLibrary(FString* OutError = nullptr);

    explicit FMaterialXMaterialConverter(IMaterialXTextures& InTextures);
    ~FMaterialXMaterialConverter();

    /**
     * @brief Convert a material node, or a surface shader node, of a document whose data library is the standard library: standard_surface,
     * open_pbr_surface, gltf_pbr, UsdPreviewSurface, disney_principled and surface_unlit, each input followed through its graph down to a
     * texture or a constant. An input whose
     * graph doesn't come down to one keeps its default, with a warning naming the node. The material keeps a name the caller gives it, and
     * otherwise takes the node's
     */
    bool Convert(const FMaterialXElement& Node, FImportMaterial& OutMaterial, FMaterialXCoordinates& OutCoordinates);

private:
    IMaterialXTextures& Textures;
};
