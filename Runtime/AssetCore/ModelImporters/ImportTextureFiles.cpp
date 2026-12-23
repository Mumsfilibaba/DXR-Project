#include "Core/Filesystem/File.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Templates/CString.h"
#include "AssetCore/ModelImporters/ImportTextureFiles.h"

// The tile numbers a <UDIM> path stands for, those from 1001 to the last of ten rows imported and any past it said to be left out
static constexpr int32 FIRST_UDIM_TILE    = 1001;
static constexpr int32 LAST_IMPORTED_TILE = 1100;
static constexpr int32 LAST_UDIM_TILE     = 1999;
static constexpr int32 UDIM_DIGITS        = 4;

static constexpr const CHAR_T* UDIM_PATTERN = TEXT("<UDIM>");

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
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' is read both as data and as colour, so it's read as colour"), *Resolved));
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

TArray<int32> FImportTextureFiles::FindTiles(const FString& Before, const FString& After)
{
    // In a folder, the files that differ from the pattern in the tile's digits alone. Those of a package, or of a pattern that names a folder
    // for each tile, are looked for by number
    TArray<int32> Tiles;
    const bool bPackaged = Packages && Packages->IsPackaged(Before + TEXT("1001") + After);
    if (bPackaged || After.FindChar('/') >= 0)
    {
        for (int32 Tile = FIRST_UDIM_TILE; Tile <= LAST_UDIM_TILE; ++Tile)
        {
            const FString Resolved = ResolveFile(Before + FString::Printf(TEXT("%d"), Tile) + After);
            if (bPackaged ? Packages->HasFile(Resolved) : FPlatformFile::IsFile(*Resolved))
            {
                Tiles.Add(Tile);
            }
        }

        return Tiles;
    }

    for (const FString& Candidate : ListDirectory(File::GetDirectoryOf(Before + After)))
    {
        if (Candidate.Length() != Before.Length() + UDIM_DIGITS + After.Length() || !Candidate.StartsWith(Before, EStringCaseType::NoCase) || !Candidate.EndsWith(After, EStringCaseType::NoCase))
        {
            continue;
        }

        int32 Tile = 0;
        for (int32 Digit = 0; Digit < UDIM_DIGITS; ++Digit)
        {
            const CHAR_T Char = Candidate[Before.Length() + Digit];
            Tile = Tile >= 0 && Char >= '0' && Char <= '9' ? Tile * 10 + (Char - '0') : -1;
        }

        if (Tile >= FIRST_UDIM_TILE && Tile <= LAST_UDIM_TILE)
        {
            Tiles.AddUnique(Tile);
        }
    }

    Tiles.Sort();
    return Tiles;
}

int32 FImportTextureFiles::AddMaterialTexture(FImportMaterial& Material, EMaterialTexture::Type Slot, const FString& Path, bool bLinear)
{
    if (!bLookForFiles || Path.Find(UDIM_PATTERN) < 0)
    {
        return AddTexture(Path, bLinear);
    }

    const FString Normalized = File::NormalizePath(Path);
    const int32   Number     = Normalized.Find(UDIM_PATTERN);
    const int32   Rest       = Number + CString::Strlen(UDIM_PATTERN);
    const FString Before     = Normalized.SubString(0, Number);
    const FString After      = Normalized.SubString(Rest, Normalized.Length() - Rest);

    int32 First = -1;
    int32 Count = 0;
    for (int32 Tile : FindTiles(Before, After))
    {
        // Tiles past the tenth row are left out, said once for the first there
        if (Tile > LAST_IMPORTED_TILE)
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' has UDIM tiles past %d in '%s', such as %d, which are left out"), *Material.Name, LAST_IMPORTED_TILE, *Path, Tile));
            break;
        }

        FImportUDIMTile& Imported = Material.UDIMTiles.Emplace();
        Imported.Slot    = Slot;
        Imported.Tile    = Tile;
        Imported.Texture = AddTexture(Before + FString::Printf(TEXT("%d"), Tile) + After, bLinear);
        First = First < 0 ? Imported.Texture : First;
        ++Count;
    }

    if (First < 0)
    {
        Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' names UDIM tiles in '%s', but no tile from %d to %d is there, so it's left out"), *Material.Name, *Path, FIRST_UDIM_TILE, LAST_IMPORTED_TILE));
        return -1;
    }

    Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' has a texture in %d UDIM tiles, which the engine can't sample yet, so it shows tile %d"), *Material.Name, Count,
                                             Material.UDIMTiles[Material.UDIMTiles.Size() - Count].Tile));
    return First;
}
