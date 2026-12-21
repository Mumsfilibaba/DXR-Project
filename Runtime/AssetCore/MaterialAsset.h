#pragma once
#include "AssetCore/AssetRef.h"
#include "AssetCore/MaterialDescription.h"
#include "Core/Json/JsonValue.h"

class FJsonArchive;

struct ASSETCORE_API FMaterialUDIMTile
{
    void Serialize(FJsonArchive& Archive);

    NODISCARD bool operator==(const FMaterialUDIMTile& Other) const;

    /** @brief The texture field the tile is part of, as the file names it, such as "BaseColor" or "TranslucencyTexture" */
    FString   Slot;
    int32     Tile = 1001;
    FAssetRef Texture;
};

struct ASSETCORE_API FMaterialAssetData
{
    void Serialize(FJsonArchive& Archive);

    FGuid               Guid;
    FMaterialInfo       Info;
    FAssetRef Textures[EMaterialTextureSlot::Count];

    /** @brief Reserved until emissive and vertex colours render (R0): read and written, but not used yet */
    FFloatColor         EmissiveColor        = FFloatColor(0.0f, 0.0f, 0.0f, 1.0f);
    float               EmissiveIntensity    = 1.0f;
    FAssetRef EmissiveTexture;

    /** @brief How strongly the normal texture bends the surface and the occlusion texture darkens it, read and written but not yet rendered */
    float               NormalScale          = 1.0f;
    float               OcclusionStrength    = 1.0f;

    /** @brief A volume's thickness and the distance and colour its light attenuates to, 0 for no limit, read and written but not yet rendered */
    float               Thickness            = 0.0f;
    float               AttenuationDistance  = 0.0f;
    FFloatColor         AttenuationColor     = FFloatColor(1.0f, 1.0f, 1.0f, 1.0f);

    /** @brief How the textures are filtered when magnified, read and written but not yet sampled by */
    EMaterialTextureFilter Filter = EMaterialTextureFilter::Linear;

    /** @brief Light let through a thin surface such as a leaf, read and written but not yet rendered */
    FAssetRef TranslucencyTexture;
    bool                bMultiplyVertexColor = false;
    /** @brief How the material's textures wrap, read and written but not yet sampled by, as the renderer repeats every material's */
    EMaterialTextureWrap WrapU = EMaterialTextureWrap::Repeat;
    EMaterialTextureWrap WrapV = EMaterialTextureWrap::Repeat;

    /** @brief The tiles of textures split into UDIM tiles, read and written but not yet sampled; each slot shows its lowest tile */
    TArray<FMaterialUDIMTile> UDIMTiles;
};

struct ASSETCORE_API MaterialAssets
{
    static constexpr int32 CurrentVersion = 1;

    /** @brief Write Material in the text format, with defaults left out and its textures listed as Dependencies */
    NODISCARD static FJsonValue ToJson(const FMaterialAssetData& Material);

    /** @brief Read a material, failing with every error and its field path, such as "Routes.Roughness.Slot" */
    static bool FromJson(const FJsonValue& Value, FMaterialAssetData& OutMaterial, FString& OutError);

    static bool SaveToFile(const FString& Filename, const FMaterialAssetData& Material, FString& OutError);
    static bool LoadFromFile(const FString& Filename, FMaterialAssetData& OutMaterial, FString& OutError);

    /** @return Returns the name a texture slot has in the file, such as "BaseColor" */
    NODISCARD static const CHAR_T* GetTextureSlotName(EMaterialTextureSlot::Type Slot);
};
