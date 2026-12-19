#pragma once
#include "AssetCore/IModelImporter.h"

struct ASSETCORE_API FAlembicImporter : public IModelImporter
{
    virtual ~FAlembicImporter() = default;

    /**
     * @brief Import an Alembic archive at its first sample: the transform hierarchy, polygon meshes, SubDs refined and NURBS patches
     * tessellated, triangulated in the engine's space with their normals, UVs and face sets, materials whose shader is a surface MaterialX
     * knows, cameras, and instances; meshes whose points change over time as geometry caches of every frame, their first frame placed;
     * animated transforms as a stub animation. Curves, points and lights are left out with a warning
     */
    virtual bool ImportFromFile(const FStringView& Filename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError) override final;

    /** @brief Import with the import's own subdivision level, or SubDs as their cages */
    virtual bool ImportFromFile(const FStringView& Filename, const FModelImportOptions& Options, FImportScene& OutScene, FString& OutError) override final;

    virtual bool MatchExtenstion(const FStringView& FileName) override final;
};
