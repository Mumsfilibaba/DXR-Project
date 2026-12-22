#pragma once
#include "AssetCore/AssetExporter.h"

// Exports a mesh to .obj, as the importer reads it back: its materials in an .mtl beside it, and their textures as PNGs in a folder named
// after it, with what the material multiplies them by in them, as an MTL's map takes the place of its factor
class ASSETCORE_API FMeshAssetExporter : public IAssetExporter
{
public:
    virtual const CHAR_T* GetName() const override;
    virtual TArray<FString> GetExtensions(EAssetType Type) const override;
    virtual bool Export(FAssetExportContext& Context, FString& OutError) override;
};
