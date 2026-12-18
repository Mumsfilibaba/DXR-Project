#pragma once
#include "Core/Core.h"
#include "Core/Containers/String.h"
#include "AssetCore/ImportScene.h"
#include "AssetCore/IModelImporter.h"

struct ASSETCORE_API FUSDImporter : public IModelImporter
{
    virtual ~FUSDImporter() = default;

    /**
     * @brief Import a USD stage, text or crate, composed and flattened: the transform hierarchy, meshes triangulated with their primvars and
     * GeomSubsets, UsdPreviewSurface materials bound to them and their UsdUVTexture images, converted to Y-up metres from the stage's up axis
     * and units. PointInstancers, lights, cameras and the other gprims come in later steps and are left out with a warning
     */
    virtual bool ImportFromFile(const FStringView& Filename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError) override final;

    /** @brief Import with the import's own variant selections, which win over the stage's */
    virtual bool ImportFromFile(const FStringView& Filename, const FModelImportOptions& Options, FImportScene& OutScene, FString& OutError) override final;
    virtual bool MatchExtenstion(const FStringView& FileName) override final;
};
