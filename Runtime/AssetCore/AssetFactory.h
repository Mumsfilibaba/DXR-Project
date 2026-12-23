#pragma once
#include "AssetCore/AssetRef.h"
#include "AssetCore/AssetType.h"
#include "Core/Containers/Array.h"
#include "Core/Containers/Function.h"
#include "Core/Containers/Map.h"
#include "Core/Containers/String.h"
#include "Core/Json/JsonValue.h"
#include "Core/Misc/Guid.h"
#include "Core/Templates/Utility/NonCopyable.h"

struct FImportedAsset
{
    /**
     * @brief The file name without its extension, which names the file in the destination folder, such as "Brick", or in a folder under
     * it, such as "Textures/Brick"
     */
    FString Name;

    EAssetType Type = EAssetType::Unknown;

    /** @brief From FAssetImportContext::GetGuid, which the importer also fills in when it is left unset */
    FGuid Guid;

    /** @brief The payload, written as the DATA chunk, or for a text asset such as a material the whole file: a JSON object in UTF-8 */
    TArray64<uint8> Data;

    /**
     * @brief A file holding the payload in place of Data, for one too large to hold in memory, such as a geometry cache: written as the
     * DATA chunk a block at a time and deleted once the asset is written
     */
    FString DataFile;

    /** @brief A PNG thumbnail, written as the THMB chunk, or empty for none */
    TArray<uint8> Thumbnail;

    /** @brief Every asset it references, which the cook follows */
    TArray<FGuid> Dependencies;

    /** @brief What a stub asset records in its metadata in place of a payload, such as an animation's stacks, or null for none */
    FJsonValue Details;

    /**
     * @brief The asset written already, under a temporary name beside its destination, by FAssetImportContext::FinishAsset: renamed into
     * place once the whole import can be written, and deleted otherwise
     */
    FString StagedFile;

    /**
     * @brief What the asset was built from on its own, so another import of the same file with the same settings can use it rather than
     * build its own (see FAssetImportContext::FindBuiltAsset): an object of File, the file on disk, which the import's source or companions
     * name, Settings, the settings it was built with, and Measured, what the build found that a user of the asset reads, such as a texture's
     * alpha. META adds the file's hash. Null for none
     */
    FJsonValue BuiltFrom;
};

class ASSETCORE_API FAssetImportContext : public FNonCopyable
{
public:
    FAssetImportContext(const FString& InSourcePath, const FString& InDestinationFolder, const FString& InDestinationDirectory, const FJsonValue& InSettings, const FString& InImportName);
    ~FAssetImportContext();

    /**
     * @return Returns the GUID for the asset of Type named Name: the GUID of the file already in the destination folder when
     * reimporting or replacing, so references to it stay valid, and otherwise a new one. The same name and type always give
     * the same GUID within an import, so one asset can reference another before either is written.
     */
    FGuid GetGuid(const FString& Name, EAssetType Type);

    /** @brief Make GetGuid return Guid for the asset named Name, whatever the destination holds */
    void RequestGuid(const FString& Name, const FGuid& Guid);

    /** @return Returns the virtual path the asset of Type named Name is written to, such as "/Project/Textures/Brick.dxrasset" */
    NODISCARD FString GetAssetPath(const FString& Name, EAssetType Type) const;

    /** @brief Report something the import left out or worked around, such as a texture that couldn't be read */
    void AddWarning(const FString& Warning);

    /**
     * @brief Name a file besides the source that the import reads, such as a glTF's buffers, a model's textures or a USD stage's layers,
     * before finishing any asset: META records it with its hash, so a change to it makes the import's assets stale (see
     * FAssetImporter::CheckSource). The source itself, and a file named before, are left out
     */
    void AddCompanionFile(const FString& DiskPath);

    /** @brief Give the source's bytes for one that isn't a file on disk, such as an image in a model's package, which the source path only names */
    void SetSourceBytes(TArray64<uint8>&& InSourceBytes);

    /** @brief Declare the settings the import uses, as the factory will return them, which lets FinishAsset write each asset as it's finished */
    void SetUsedSettings(const FJsonValue& InUsedSettings);

    /**
     * @brief Hand over a finished asset. Once the settings are declared, a binary asset the whole import could write is written under a
     * temporary name beside its destination and its payload freed, so a large import doesn't hold every payload until it returns.
     * Otherwise it's left for the importer to check and write
     */
    void FinishAsset(FImportedAsset& Asset);

    /** @brief How FinishAsset writes an asset ahead of the importer, given the declared settings; without one, it writes nothing */
    void SetAssetStager(TFunction<void(FImportedAsset&, const FJsonValue&)>&& InAssetStager);

    /**
     * @brief Find an asset of Type that an import built from File on its own with BuildSettings, File unchanged since, to use rather than build it
     * again: OutAsset references it and OutMeasured holds what its build measured. Never one of this import's own, which a reimport writes
     * again
     */
    bool FindBuiltAsset(EAssetType Type, const FString& File, const FJsonValue& BuildSettings, FAssetRef& OutAsset, FJsonValue& OutMeasured);

    /** @brief How FindBuiltAsset finds an asset; without one, it finds none */
    void SetBuiltAssetFinder(TFunction<bool(EAssetType, const FString&, const FJsonValue&, FAssetRef&, FJsonValue&)>&& InBuiltAssetFinder);

    FORCEINLINE const TArray<FString>& GetWarnings() const
    {
        return Warnings;
    }

    /** @return Returns the files AddCompanionFile named, as normalized absolute paths, in the order they were named */
    FORCEINLINE const TArray<FString>& GetCompanionFiles() const
    {
        return CompanionFiles;
    }

    /**
     * @return Returns the base name to name the imported assets after: the source's file name on a first import, and the
     * name recorded then on a reimport, so a renamed source still updates the same assets
     */
    FORCEINLINE const FString& GetImportName() const
    {
        return ImportName;
    }

    /** @return Returns the source file on disk, which is the copy in ContentSources when one was made */
    FORCEINLINE const FString& GetSourcePath() const
    {
        return SourcePath;
    }

    /** @return Returns the folder the assets are written to, as a virtual path such as "/Project/Rocks/" */
    FORCEINLINE const FString& GetDestinationFolder() const
    {
        return DestinationFolder;
    }

    /** @return Returns the bytes SetSourceBytes gave, or none for a source on disk */
    FORCEINLINE const TArray64<uint8>& GetSourceBytes() const
    {
        return SourceBytes;
    }

    /** @return Returns the directory on disk the assets are written to */
    FORCEINLINE const FString& GetDestinationDirectory() const
    {
        return DestinationDirectory;
    }

    /** @return Returns the settings to import with, a JSON object that is empty for the factory's defaults */
    FORCEINLINE const FJsonValue& GetSettings() const
    {
        return Settings;
    }

    /** @return Returns the settings SetUsedSettings declared, or null */
    FORCEINLINE const FJsonValue& GetUsedSettings() const
    {
        return UsedSettings;
    }

private:
    FString              SourcePath;
    TArray64<uint8>      SourceBytes;
    FString              DestinationFolder;
    FString              DestinationDirectory;
    FJsonValue           Settings;
    FString              ImportName;
    TMap<FString, FGuid> Guids;
    TMap<FString, FGuid> RequestedGuids;
    TArray<FString>      Warnings;
    TArray<FString>      CompanionFiles;
    FJsonValue           UsedSettings;

    TFunction<void(FImportedAsset&, const FJsonValue&)> AssetStager;
    TFunction<bool(EAssetType, const FString&, const FJsonValue&, FAssetRef&, FJsonValue&)> BuiltAssetFinder;
};

struct ASSETCORE_API ImportSettings
{
    /** @brief Read a setting that's true or false, leaving OutValue as it is when the settings don't name it. Returns false when it's neither */
    static bool ReadBool(const FJsonValue& Settings, const CHAR_T* Name, bool& OutValue, FString& OutError);
};

struct IAssetFactory
{
    virtual ~IAssetFactory() = default;

    /** @return Returns the factory's name, recorded in META and used in messages, such as "Texture" */
    virtual const CHAR_T* GetName() const = 0;

    /** @return Returns the source extensions it imports, with the dot, such as ".png" */
    virtual TArray<FString> GetExtensions() const = 0;

    /** @return Returns the asset types an import can produce */
    virtual TArray<EAssetType> GetAssetTypes() const = 0;

    /** @brief List the other files an import reads, such as an OBJ's MTL and textures, so they are copied to ContentSources too */
    virtual void GetCompanionFiles(const FString& /*SourcePath*/, TArray<FString>& /*OutFiles*/) const
    {
    }

    /**
     * @brief Import the source into one or more assets
     * @param OutSettings Receives the settings that were used, with defaults filled in, which META records so a reimport
     * gives the same result. Left null, the given settings are recorded.
     * @return Returns false and says why in OutError if the source couldn't be imported
     */
    virtual bool Import(FAssetImportContext& Context, TArray<FImportedAsset>& OutAssets, FJsonValue& OutSettings, FString& OutError) = 0;
};
