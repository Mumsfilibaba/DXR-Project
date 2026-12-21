#pragma once
#include "AssetCore/AssetType.h"
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"
#include "Core/Json/JsonValue.h"
#include "Core/Misc/Guid.h"

struct FAssetSourceFile
{
    /** @brief Recorded as SourceFile is: "Project:" or "Engine:" and a path under that root, or an absolute path */
    FString File;

    /** @brief Its hash when it was imported (see FAssetImporter::ComputeSourceHash) */
    FString Hash;
};

struct FAssetMetadata
{
    FString Name;

    /**
     * @brief The base name the import named its assets after, the source's file name at the first import. A reimport keeps
     * it, so a renamed or moved source still updates the same assets.
     */
    FString ImportName;

    /** @brief Where the asset was imported from: "Project:" or "Engine:" and a path under that root, or an absolute path */
    FString SourceFile;

    /** @brief The source file's hash when it was imported, to tell whether it changed since (see FAssetImporter::ComputeSourceHash) */
    FString SourceHash;

    /**
     * @brief The other files the import read, such as a glTF's buffers, a model's textures or a USD stage's layers, each with its hash
     * then, so a change to one makes the asset stale as a change to the source does
     */
    TArray<FAssetSourceFile> CompanionFiles;

    /** @brief The name of the factory that imported it */
    FString Factory;

    /** @brief The settings it was imported with, a JSON object, so a reimport gives the same result */
    FJsonValue ImportSettings;

    /** @brief Every asset it references. The cook packages what these lists reach, so they have to be exact. */
    TArray<FGuid> Dependencies;

    /** @brief What a stub asset records in place of a payload, a JSON object such as an animation's stacks, or null for none */
    FJsonValue Details;

    /**
     * @brief What the asset was built from on its own, such as a model's texture from its image, so another import of that file with the
     * same settings can use it: an object of File, recorded as SourceFile is, Hash, Settings and Measured (see FImportedAsset::BuiltFrom),
     * or null for none
     */
    FJsonValue BuiltFrom;
};

struct ASSETCORE_API AssetMetadata
{
    /** @brief The member an imported text asset records its import in, as a .dxrasset's META records it */
    static constexpr const CHAR_T* TextMember = TEXT("Import");

    NODISCARD static FJsonValue ToJson(const FAssetMetadata& Metadata);

    /** @return Returns false and says why if Value isn't an object, or a field has the wrong type */
    static bool FromJson(const FJsonValue& Value, FAssetMetadata& OutMetadata, FString& OutError);

    /** @brief Read the META chunk of a .dxrasset, or the Import member of a text asset (.dxrmaterial, .dxrmodel, ...) an import wrote */
    static bool ReadFromFile(const FString& DiskPath, FAssetMetadata& OutMetadata, FString& OutError);

    /**
     * @brief Read the GUIDs an asset references: the Dependencies in a .dxrasset's META, or the top-level Dependencies field of a
     * text asset (.dxrmaterial, .dxrmodel, .dxrscene). An asset without the field references nothing.
     */
    static bool ReadDependencies(const FString& DiskPath, TArray<FGuid>& OutDependencies, FString& OutError);
};
