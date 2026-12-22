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
     * GeomSubsets, subdivision surfaces refined, the geometric primitives, NURBS patches and tetrahedral meshes, instancers and native
     * instances, UsdPreviewSurface and MaterialX materials with their images, lights, cameras, dome lights, volumes, skinned meshes in their
     * bind pose, deforming meshes as geometry caches and other animation as stubs that name what it moves, converted to Y-up metres from the
     * stage's up axis and units. What a scene can't hold is left out with a warning
     */
    virtual bool ImportFromFile(const FStringView& Filename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError) override final;

    /** @brief Import with the import's own variant selections, which win over the stage's */
    virtual bool ImportFromFile(const FStringView& Filename, const FModelImportOptions& Options, FImportScene& OutScene, FString& OutError) override final;
    virtual bool MatchExtenstion(const FStringView& FileName) override final;
};
