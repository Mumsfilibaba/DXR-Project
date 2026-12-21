#pragma once
#include "Core/Core.h"
#include "Core/Containers/String.h"
#include "AssetCore/ImportScene.h"
#include "AssetCore/IModelImporter.h"

struct ASSETCORE_API FGLTFImporter : public IModelImporter
{
    virtual ~FGLTFImporter() = default;

    /**
     * @brief Import a glTF 2.0 file, a .gltf with its buffers and images or a self-contained .glb: the default scene's node hierarchy, its meshes,
     * metallic-roughness and specular-glossiness materials, their textures, lights (KHR_lights_punctual) and cameras. A file requiring an
     * extension the importer doesn't support, such as compressed geometry, fails with the extension named.
     */
    virtual bool ImportFromFile(const FStringView& Filename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError) override final;

    /** @brief Import the scene the options name, by its name or index, rather than the default */
    virtual bool ImportFromFile(const FStringView& Filename, const FModelImportOptions& Options, FImportScene& OutScene, FString& OutError) override final;
    virtual bool MatchExtenstion(const FStringView& FileName) override final;
};
