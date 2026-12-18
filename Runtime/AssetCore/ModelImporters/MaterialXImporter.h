#pragma once
#include "Core/Core.h"
#include "Core/Containers/String.h"
#include "AssetCore/ImportScene.h"
#include "AssetCore/IModelImporter.h"

struct ASSETCORE_API FMaterialXImporter : public IModelImporter
{
    virtual ~FMaterialXImporter() = default;

    /**
     * @brief Import a .mtlx file's materials with the textures they read, and no geometry: each material node, or each surface shader where
     * the file has none, mapped onto the engine's materials with its textures found beside the file
     */
    virtual bool ImportFromFile(const FStringView& Filename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError) override final;

    virtual bool MatchExtenstion(const FStringView& FileName) override final;
};
