#pragma once
#include "AssetCore/AssetFactory.h"

// Imports an OpenVDB file as a volume asset holding every grid of the file, each with its name, class, value type, voxel count and bounds
class ASSETCORE_API FVolumeAssetFactory final : public IAssetFactory
{
public:
    virtual const CHAR_T* GetName() const override;
    virtual TArray<FString> GetExtensions() const override;
    virtual TArray<EAssetType> GetAssetTypes() const override;
    virtual bool Import(FAssetImportContext& Context, TArray<FImportedAsset>& OutAssets, FJsonValue& OutSettings, FString& OutError) override;
};
