#include "Core/Filesystem/File.h"
#include "Core/Misc/FrameProfiler.h"
#include "AssetCore/ModelImporters/ImportTextureFiles.h"
#include "AssetCore/ModelImporters/MaterialXImporter.h"
#include "AssetCore/ModelImporters/MaterialXMaterials.h"

// A .mtlx file's textures, found relative to the file as MaterialX's own viewer finds them
class FMaterialXFileTextures final : public IMaterialXTextures
{
public:
    FMaterialXFileTextures(FImportScene& InScene, const FString& InFolder, bool bInTextures)
        : Scene(InScene)
        , Folder(InFolder)
        , TextureFiles(InScene, nullptr, bInTextures)
        , bTextures(bInTextures)
    {
    }

    virtual int32 AddTexture(FImportMaterial& Material, EMaterialTexture::Type Slot, const FString& File, bool bLinear) override
    {
        const FString Path = File::IsAbsolutePath(File) ? File : File::CombinePath(Folder, File);
        return TextureFiles.AddMaterialTexture(Material, Slot, Path, bLinear);
    }

    virtual void AddWarning(const FString& Warning) override
    {
        if (!Scene.Warnings.Contains(Warning))
        {
            Scene.Warnings.Add(Warning);
        }
    }

    virtual void AddTextureWarning(const FString& Warning) override
    {
        if (bTextures)
        {
            AddWarning(Warning);
        }
    }

private:
    FImportScene&       Scene;
    FString             Folder;
    FImportTextureFiles TextureFiles;
    bool                bTextures;
};

bool FMaterialXImporter::ImportFromFile(const FStringView& Filename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError)
{
    TRACE_SCOPE(TEXT("MaterialX: import"));

    const FString Path(Filename);
    FMaterialXDocument Document;
    if (!FMaterialXDocument::ReadFile(Path, TArray<FString>(), Document, OutError))
    {
        return false;
    }

    FString LibraryError;
    if (const FMaterialXDocument* Library = FMaterialXMaterialConverter::GetStandardLibrary(&LibraryError))
    {
        Document.SetDataLibrary(Library);
    }
    else
    {
        OutScene.Warnings.Add(FString::Printf(TEXT("MaterialX's libraries can't be read, so inputs a material leaves unset keep the import's defaults: %s"), *LibraryError));
    }

    // Material nodes, or where a file has none, its surface shaders on their own
    TArray<const FMaterialXElement*> Nodes;
    for (const TUniquePtr<FMaterialXElement>& Child : Document.GetRoot().GetChildren())
    {
        if (Child->GetClass() == EMaterialXElementClass::Node && Child->GetType() == TEXT("material"))
        {
            Nodes.Add(Child.Get());
        }
    }

    if (Nodes.IsEmpty())
    {
        for (const TUniquePtr<FMaterialXElement>& Child : Document.GetRoot().GetChildren())
        {
            if (Child->GetClass() == EMaterialXElementClass::Node && Child->GetType() == TEXT("surfaceshader"))
            {
                Nodes.Add(Child.Get());
            }
        }
    }

    if (Nodes.IsEmpty())
    {
        OutError = FString(TEXT("it has no materials or surface shaders"));
        return false;
    }

    // Without textures, the materials name theirs without looking for them
    FMaterialXFileTextures Textures(OutScene, File::GetDirectoryOf(File::NormalizePath(Path)), (Flags & EMeshImportFlags::ExcludeTextures) == EMeshImportFlags::None);
    FMaterialXMaterialConverter Converter(Textures);
    for (const FMaterialXElement* Node : Nodes)
    {
        FImportMaterial Material;
        FMaterialXCoordinates Coordinates;
        Converter.Convert(*Node, Material, Coordinates);
        if (Coordinates.IsTransformed() || Coordinates.Index != 0)
        {
            Textures.AddTextureWarning(FString::Printf(TEXT("'%s' reads its textures through another texture coordinate set or a transform, which a material on its own doesn't keep"),
                                                *Material.Name));
        }

        OutScene.Materials.Add(::Move(Material));
    }

    for (const FString& Included : Document.GetIncludedFiles())
    {
        OutScene.CompanionFiles.AddUnique(File::NormalizePath(Included));
    }

    return true;
}

bool FMaterialXImporter::MatchExtenstion(const FStringView& FileName)
{
    return File::ExtractExtension(FString(FileName)).Equals(TEXT(".mtlx"), EStringCaseType::NoCase);
}
