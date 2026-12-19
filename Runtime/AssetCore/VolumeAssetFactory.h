#pragma once
#include "AssetCore/AssetFactory.h"

// Imports an OpenVDB file as a volume asset holding every grid of the file as a NanoVDB grid, each with its name, class, value type, voxel
// count and bounds; a numbered file (name.0001.vdb or name_0001.vdb) imports with the rest of its sequence, a volume asset per frame and a
// volume sequence listing them
class ASSETCORE_API FVolumeAssetFactory final : public IAssetFactory
{
public:
    virtual const CHAR_T* GetName() const override;
    virtual TArray<FString> GetExtensions() const override;
    virtual TArray<EAssetType> GetAssetTypes() const override;

    /** @brief A numbered file's other frames, so the whole sequence is copied to ContentSources */
    virtual void GetCompanionFiles(const FString& SourcePath, TArray<FString>& OutFiles) const override;
    virtual bool Import(FAssetImportContext& Context, TArray<FImportedAsset>& OutAssets, FJsonValue& OutSettings, FString& OutError) override;
};
