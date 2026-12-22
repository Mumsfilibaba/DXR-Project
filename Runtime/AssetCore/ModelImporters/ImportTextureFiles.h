#pragma once
#include "Core/Containers/Map.h"
#include "AssetCore/ImportScene.h"

// A container a source keeps files in, such as a USDZ package, which texture paths can point into
struct IImportFilePackages
{
    virtual ~IImportFilePackages() = default;

    /** @return Returns whether a path points into a package rather than at a file on disk */
    virtual bool IsPackaged(const FString& Path) const = 0;

    virtual bool HasFile(const FString& Path) = 0;

    /** @brief Reads a packaged file, and gives the path beside the package it's named by; a file that isn't there is warned about */
    virtual void ReadFile(const FString& Path, TArray64<uint8>& OutBytes, FString& OutSourcePath) = 0;
};

// The textures a source's materials read, each file added to the scene once: found whatever the case of its name, and for a path with
// <UDIM> in it, the tiles from 1001 to 1100 that are there. Without looking for files, as when an import leaves textures out, each is named
// by its path alone, a <UDIM> path as one texture, so the materials read as they do with them
class ASSETCORE_API FImportTextureFiles : public FNonCopyable
{
public:
    explicit FImportTextureFiles(FImportScene& InScene, IImportFilePackages* InPackages = nullptr, bool bInLookForFiles = true);
    ~FImportTextureFiles();

    /** @return Returns a file as it's named on disk when only the case of its name differs, as JungleRuins names one texture, or the path as it is */
    FString ResolveFile(const FString& Path);

    /** @return Returns the files in a folder, read once */
    const TArray<FString>& ListDirectory(const FString& Directory);

    /** @return Returns the scene texture for a file, which is linear only if every material reading it reads it as linear */
    int32 AddTexture(const FString& Path, bool bLinear);

    /**
     * @return Returns a material's texture, or for a path with <UDIM> in it the lowest of its tiles, each a texture of its own recorded on the
     * material, which stands for them all until the engine samples tiles; -1 when no tile is there
     */
    int32 AddMaterialTexture(FImportMaterial& Material, EMaterialTexture::Type Slot, const FString& Path, bool bLinear);

private:
    /** @return Returns the numbers of the UDIM tiles that are there between the two parts of a normalized path, in order */
    TArray<int32> FindTiles(const FString& Before, const FString& After);

    FImportScene&        Scene;
    IImportFilePackages* Packages;
    bool                 bLookForFiles;

    TMap<FString, int32>           TextureIndices;
    TMap<FString, TArray<FString>> DirectoryFiles;
};
