#include "Core/Filesystem/File.h"
#include "Core/Platform/PlatformFile.h"
#include "AssetCore/ModelImporters/ImportTextureFiles.h"

FImportTextureFiles::FImportTextureFiles(FImportScene& InScene, IImportFilePackages* InPackages, bool bInLookForFiles)
    : Scene(InScene)
    , Packages(InPackages)
    , bLookForFiles(bInLookForFiles)
{
}

FImportTextureFiles::~FImportTextureFiles() = default;

FString FImportTextureFiles::ResolveFile(const FString& Path)
{
    if (!bLookForFiles || FPlatformFile::IsFile(*Path) || (Packages && Packages->IsPackaged(Path)))
    {
        return Path;
    }

    for (const FString& Candidate : ListDirectory(File::GetDirectoryOf(Path)))
    {
        if (Candidate.Equals(Path, EStringCaseType::NoCase))
        {
            return Candidate;
        }
    }

    return Path;
}

const TArray<FString>& FImportTextureFiles::ListDirectory(const FString& Directory)
{
    if (const TArray<FString>* Existing = DirectoryFiles.Find(Directory))
    {
        return *Existing;
    }

    TArray<FString> Files;
    if (bLookForFiles)
    {
        File::IterateDirectoryTree(Directory, [&Files, &Directory](const FString& Entry, bool bIsDirectory)
        {
            if (!bIsDirectory && File::GetDirectoryOf(Entry).Equals(Directory, EStringCaseType::NoCase))
            {
                Files.Add(Entry);
            }

            return !bIsDirectory;
        });
    }

    DirectoryFiles.Add(Directory, ::Move(Files));
    return *DirectoryFiles.Find(Directory);
}

int32 FImportTextureFiles::AddTexture(const FString& Path, bool bLinear)
{
    const FString Resolved = ResolveFile(File::NormalizePath(Path));
    if (const int32* Existing = TextureIndices.Find(Resolved))
    {
        if (Scene.Textures[*Existing].bLinear != bLinear && bLookForFiles)
        {
            AddWarningOnce(FString::Printf(TEXT("'%s' is read both as data and as colour, so it's read as colour"), *Resolved));
        }

        Scene.Textures[*Existing].bLinear = Scene.Textures[*Existing].bLinear && bLinear;
        return *Existing;
    }

    FImportTexture Texture;
    Texture.SourcePath = Resolved;
    Texture.bLinear    = bLinear;

    // A packaged image is carried in the scene, named as though it lay beside its package
    if (bLookForFiles && Packages && Packages->IsPackaged(Resolved))
    {
        Packages->ReadFile(Resolved, Texture.EmbeddedData, Texture.SourcePath);
    }

    TextureIndices.Add(Resolved, Scene.Textures.Size());
    Scene.Textures.Add(::Move(Texture));
    return Scene.Textures.Size() - 1;
}

int32 FImportTextureFiles::AddMaterialTexture(FImportMaterial& Material, EMaterialTexture::Type Slot, const FString& Path, bool bLinear)
{
    const int32 Pattern = Path.Find(TEXT("<UDIM>"));
    if (Path.IsEmpty() || Pattern < 0 || !bLookForFiles)
    {
        return AddTexture(Path, bLinear);
    }

    int32 First = -1;
    int32 Count = 0;
    for (int32 Tile = 1001; Tile <= 1100; ++Tile)
    {
        const FString TilePath = Path.SubString(0, Pattern) + FString::Printf(TEXT("%d"), Tile) + Path.SubString(Pattern + 6, Path.Length() - Pattern - 6);
        const FString Resolved = ResolveFile(File::NormalizePath(TilePath));
        const bool bThere = Packages && Packages->IsPackaged(Resolved) ? Packages->HasFile(Resolved) : FPlatformFile::IsFile(*Resolved);
        if (!bThere)
        {
            continue;
        }

        FImportUDIMTile& Imported = Material.UDIMTiles.Emplace();
        Imported.Slot    = Slot;
        Imported.Tile    = Tile;
        Imported.Texture = AddTexture(Resolved, bLinear);
        First = First < 0 ? Imported.Texture : First;
        ++Count;
    }

    // Tiles past the tenth row are left out, said once for the first there
    for (int32 Tile = 1101; Tile <= 1999; ++Tile)
    {
        const FString TilePath = Path.SubString(0, Pattern) + FString::Printf(TEXT("%d"), Tile) + Path.SubString(Pattern + 6, Path.Length() - Pattern - 6);
        const FString Resolved = ResolveFile(File::NormalizePath(TilePath));
        if (Packages && Packages->IsPackaged(Resolved) ? Packages->HasFile(Resolved) : FPlatformFile::IsFile(*Resolved))
        {
            AddWarningOnce(FString::Printf(TEXT("'%s' has UDIM tiles past 1100 in '%s', such as %d, which are left out"), *Material.Name, *Path, Tile));
            break;
        }
    }

    if (First < 0)
    {
        AddWarningOnce(FString::Printf(TEXT("'%s' names UDIM tiles in '%s', but no tile from 1001 to 1100 is there, so it's left out"), *Material.Name, *Path));
        return -1;
    }

    AddWarningOnce(FString::Printf(TEXT("'%s' has a texture in %d UDIM tiles, which the engine can't sample yet, so it shows tile %d"), *Material.Name, Count,
                                   Material.UDIMTiles[Material.UDIMTiles.Size() - Count].Tile));
    return First;
}

void FImportTextureFiles::AddWarningOnce(const FString& Warning)
{
    if (!Scene.Warnings.Contains(Warning))
    {
        Scene.Warnings.Add(Warning);
    }
}
