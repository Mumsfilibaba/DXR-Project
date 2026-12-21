#pragma once
#include "Core/Containers/String.h"
#include "Core/Containers/SharedPtr.h"
#include "AssetCore/IModelImporter.h"
#include "AssetCore/ImportScene.h"

struct ASSETCORE_API FFBXImporter : public IModelImporter
{
    virtual ~FFBXImporter() = default;

    virtual bool ImportFromFile(const FStringView& Filename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError) override final;

    /** @brief Import the animation stacks the options name, rather than every one */
    virtual bool ImportFromFile(const FStringView& Filename, const FModelImportOptions& Options, FImportScene& OutScene, FString& OutError) override final;
    virtual bool MatchExtenstion(const FStringView& FileName) override final;
};
