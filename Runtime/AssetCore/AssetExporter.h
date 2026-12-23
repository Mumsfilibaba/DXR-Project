#pragma once
#include "AssetCore/AssetRef.h"
#include "AssetCore/AssetRegistry.h"
#include "Core/Containers/ArrayView.h"
#include "Core/Containers/SharedPtr.h"
#include "Core/Json/JsonValue.h"

enum class EAssetExportError : uint8
{
    None,

    /** @brief No asset has the path */
    AssetMissing,

    /** @brief No exporter writes the asset's type to the file's extension */
    NoExporter,

    /** @brief A file the export would write exists already, and replacing wasn't asked for */
    FileExists,

    /** @brief The asset couldn't be read, or the exporter refused it or its settings */
    ExportFailed,

    /** @brief A file couldn't be written */
    WriteFailed,
};

struct FAssetExportOptions
{
    /** @brief The settings to export with, a JSON object; empty for the exporter's defaults */
    FJsonValue Settings;

    /** @brief Replace files that exist already */
    bool bReplaceExisting = false;
};

struct FAssetExportResult
{
    EAssetExportError Error = EAssetExportError::None;

    /** @brief Why it failed, naming the asset or file involved */
    FString Message;

    /** @brief The files written, the one asked for first */
    TArray<FString> WrittenFiles;

    /** @brief What the format can't say or the export left out, such as a material that shows both sides in an OBJ */
    TArray<FString> Warnings;
};

class ASSETCORE_API FAssetExportContext : public FNonCopyable
{
public:
    FAssetExportContext(const FAssetRegistry& InRegistry, const FAssetData& InAsset, const FString& InFilename, const FJsonValue& InSettings, bool bInReplaceExisting);

    /** @brief Deletes the files staged and not placed, and the directories made for them that are left empty */
    ~FAssetExportContext();

    /** @brief Refuse a setting that isn't one of Names, so a misspelt one isn't exported without */
    bool CheckSettings(TArrayView<const CHAR_T* const> Names, FString& OutError) const;

    /** @brief Read a whole number setting from Minimum to Maximum, leaving InOutValue as it is without one */
    bool ReadSetting(const CHAR_T* Name, int32 Minimum, int32 Maximum, int32& InOutValue, FString& OutError) const;

    /** @brief Read a setting that's one of Names, ignoring case, as its index, leaving InOutIndex as it is without one */
    bool ReadSetting(const CHAR_T* Name, TArrayView<const CHAR_T* const> Names, int32& InOutIndex, FString& OutError) const;

    /** @return Returns the asset a reference names, or nullptr when it's unset or isn't registered */
    NODISCARD const FAssetData* FindAsset(const FAssetRef& Ref) const;

    /** @brief The file an asset is */
    bool GetAssetFile(const FAssetData& Asset, FString& OutFilename, FString& OutError) const;

    /** @brief Read an asset's DATA payload; other threads can too */
    bool ReadPayload(const FAssetData& Asset, TArray64<uint8>& OutPayload, FString& OutError) const;

    /**
     * @brief Name a file the export writes: OutStagedFile is the temporary one beside it to write instead, whose directory is made, which is
     * renamed into place once the whole export is written, and deleted otherwise. Refused when the file exists and isn't to be replaced
     */
    bool StageFile(const FString& Filename, FString& OutStagedFile, FString& OutError);

    /** @brief Rename the staged files into place, in the order they were staged, adding each to OutFiles */
    bool PlaceFiles(TArray<FString>& OutFiles, FString& OutError);

    /** @brief Report something the format can't say or the export left out */
    void AddWarning(const FString& Warning);

    FORCEINLINE const FAssetData& GetAsset() const
    {
        return Asset;
    }

    /** @return Returns the file to export to, as a normalized absolute path */
    FORCEINLINE const FString& GetFilename() const
    {
        return Filename;
    }

    FORCEINLINE const TArray<FString>& GetWarnings() const
    {
        return Warnings;
    }

    /** @return Returns why StageFile refused a file, or None */
    FORCEINLINE EAssetExportError GetStageError() const
    {
        return StageError;
    }

private:
    // A file of the export: its name, the name it's written under until it's placed, and, once it is, where what it replaced was copied to
    struct FStagedFile
    {
        FString Filename;
        FString StagedFile;
        FString ReplacedFile;
    };

    const FAssetRegistry& Registry;
    FAssetData            Asset;
    FString               Filename;
    FJsonValue            Settings;
    bool                  bReplaceExisting;
    EAssetExportError     StageError;
    TArray<FStagedFile>   StagedFiles;
    TArray<FString>       MadeDirectories;
    TArray<FString>       Warnings;
};

struct IAssetExporter
{
    virtual ~IAssetExporter() = default;

    /** @return Returns the exporter's name, used in messages, such as "Texture" */
    virtual const CHAR_T* GetName() const = 0;

    /** @return Returns the extensions it writes assets of Type to, with the dot, such as ".png", none for a type it doesn't export */
    virtual TArray<FString> GetExtensions(EAssetType Type) const = 0;

    /**
     * @brief Export the context's asset to its file, and any files beside it, each through StageFile
     * @return Returns false and says why in OutError if it couldn't be exported
     */
    virtual bool Export(FAssetExportContext& Context, FString& OutError) = 0;
};

class ASSETCORE_API FAssetExporter : public FNonCopyable
{
public:
    explicit FAssetExporter(const FAssetRegistry& InRegistry);
    ~FAssetExporter();

    /** @brief Export Exporter's types and extensions with it from now on, ahead of exporters registered before it */
    void RegisterExporter(const TSharedPtr<IAssetExporter>& Exporter);
    void UnregisterExporter(const TSharedPtr<IAssetExporter>& Exporter);

    /**
     * @brief Export the asset at a virtual path, such as "/Project/Textures/Brick.dxrasset", to the format Filename's extension names
     * @return Returns the files written, or why none were: no file is replaced or left behind unless the whole export can be written
     */
    FAssetExportResult Export(const FString& AssetPath, const FString& Filename, const FAssetExportOptions& Options = FAssetExportOptions());

    /** @return Returns the extensions assets of Type can be exported to, with the dot, once each */
    NODISCARD TArray<FString> GetExtensions(EAssetType Type) const;

    /** @return Returns the last exporter registered that writes assets of Type to Extension, or nullptr */
    NODISCARD IAssetExporter* FindExporter(EAssetType Type, const FString& Extension) const;

private:
    const FAssetRegistry&              Registry;
    TArray<TSharedPtr<IAssetExporter>> Exporters;
};
