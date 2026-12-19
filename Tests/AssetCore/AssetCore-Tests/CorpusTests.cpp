#include "CorpusTests.h"

#include <AssetCore/AssetImporter.h>
#include <AssetCore/ImportScene.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/ModelImporters/GLTFImporter.h>
#include <AssetCore/ModelImporters/OBJImporter.h>
#include <AssetCore/TextureAsset.h>
#include <AssetCore/TextureAssetFactory.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Math/Float.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/Paths.h>

#include "TestCommon/TestMacros.h"

#include <cmath>

// Real files of every format the importers take, written by other programs (Fixtures/Corpus): each imported and checked against what an
// independent reader makes of the same file

static FString GetCorpusPath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/Corpus/") + Name;
}

static bool DecodeHex(const FString& Hex, TArray<uint8>& OutBytes)
{
    OutBytes.Clear();
    const auto Digit = [](CHAR_T Character) { return Character >= TEXT('0') && Character <= TEXT('9') ? Character - TEXT('0') : Character >= TEXT('a') && Character <= TEXT('f') ? Character - TEXT('a') + 10 : -1; };
    for (int32 Index = 0; Index + 1 < Hex.Length(); Index += 2)
    {
        const int32 High = Digit(Hex[Index]);
        const int32 Low  = Digit(Hex[Index + 1]);
        if (High < 0 || Low < 0)
        {
            return false;
        }

        OutBytes.Add(static_cast<uint8>(High * 16 + Low));
    }

    return Hex.Length() % 2 == 0;
}

// An image of images.json built by the texture factory as data, uncompressed and without mips, against Blender's decode of the same file
static bool MatchesImage(const FTextureAssetFactory& Factory, const FJsonValue& Image, FString& OutDifference)
{
    const FString File  = Image.Find(TEXT("file"))->GetStringOr(TEXT(""));
    const FString Check = Image.Find(TEXT("check"))->GetStringOr(TEXT(""));
    FJsonValue    Settings = FJsonValue::MakeObject();
    Settings.AddMember(TEXT("Usage"), FJsonValue(FString(Check == TEXT("float") ? TEXT("HDR") : TEXT("Mask"))));
    Settings.AddMember(TEXT("SRGB"), FJsonValue(false));
    Settings.AddMember(TEXT("Compress"), FJsonValue(false));
    Settings.AddMember(TEXT("GenerateMips"), FJsonValue(false));

    TArray<FTextureBuildJob> Jobs;
    Jobs.Emplace().SourcePath = GetCorpusPath(TEXT("Images/") + File);
    Jobs[0].Settings          = Settings;
    FTextureAssetData Texture;
    FString           Error;
    const bool        bBuilt = Factory.BuildTextures(Jobs) && TextureAssets::Read(Jobs[0].Data, Texture, Error);
    if (Check == TEXT("refused"))
    {
        if (bBuilt || Jobs[0].Error.IsEmpty())
        {
            OutDifference = FString::Printf(TEXT("%s imports, where it should be refused"), *File);
            return false;
        }

        return true;
    }

    const int32 Width  = static_cast<int32>(Image.Find(TEXT("width"))->GetInt64Or(0));
    const int32 Height = static_cast<int32>(Image.Find(TEXT("height"))->GetInt64Or(0));
    if (!bBuilt || Texture.Mips.Size() != 1 || Texture.Mips[0].Width != Width || Texture.Mips[0].Height != Height)
    {
        OutDifference = FString::Printf(TEXT("%s doesn't build as a %dx%d image: %s"), *File, Width, Height, *Jobs[0].Error);
        return false;
    }

    const TArray<uint8>& Pixels = Texture.Mips[0].Data;
    if (Check == TEXT("crc"))
    {
        const uint32 Expected = static_cast<uint32>(Image.Find(TEXT("crc"))->GetInt64Or(0));
        if (Texture.Format != ETextureFormat::R8G8B8A8_UNorm || CRC32::Generate(Pixels.Data(), static_cast<uint64>(Pixels.Size())) != Expected)
        {
            OutDifference = FString::Printf(TEXT("%s decodes to other pixels than Blender's reading"), *File);
            return false;
        }

        return true;
    }

    if (Check == TEXT("near") || Check == TEXT("masked"))
    {
        TArray<uint8> Expected;
        const int32   Tolerance = static_cast<int32>(Image.Find(TEXT("tolerance"))->GetInt64Or(0));
        int32         Largest   = 0;
        if (!DecodeHex(Image.Find(TEXT("pixels"))->GetStringOr(TEXT("")), Expected) || Expected.Size() != Pixels.Size())
        {
            OutDifference = FString::Printf(TEXT("%s's reference pixels don't fit its %d bytes"), *File, Pixels.Size());
            return false;
        }

        for (int32 Index = 0; Index < Pixels.Size(); ++Index)
        {
            // A transparent pixel's colour is the decoder's choice
            if (Check == TEXT("masked") && Index % 4 != 3 && Expected[Index - Index % 4 + 3] == 0)
            {
                continue;
            }

            const int32 Difference = Pixels[Index] > Expected[Index] ? Pixels[Index] - Expected[Index] : Expected[Index] - Pixels[Index];
            Largest = Difference > Largest ? Difference : Largest;
        }

        if (Largest > Tolerance)
        {
            OutDifference = FString::Printf(TEXT("%s differs from Blender's decode by %d, more than %d"), *File, Largest, Tolerance);
            return false;
        }

        return true;
    }

    // Radiance HDR as half floats against Blender's floats, within a half's precision of the larger
    const FJsonValue& Expected = *Image.Find(TEXT("pixels"));
    if (Texture.Format != ETextureFormat::R16G16B16A16_Float || Expected.Num() * 2 != Pixels.Size())
    {
        OutDifference = FString::Printf(TEXT("%s isn't built as half floats of its %d values"), *File, Expected.Num());
        return false;
    }

    for (int32 Index = 0; Index < Expected.Num(); ++Index)
    {
        FFloat16 Half;
        Memory::Memcpy(&Half.Encoded, Pixels.Data() + Index * 2, sizeof(uint16));
        const double Want = Expected[Index].GetDoubleOr(1.0e300);
        if (std::fabs(Half.GetFloat() - Want) > (std::fabs(Want) + 1.0e-3) / 128.0)
        {
            OutDifference = FString::Printf(TEXT("%s's value %d is %f where Blender reads %f"), *File, Index, Half.GetFloat(), Want);
            return false;
        }
    }

    return true;
}

// A model of models.json read by its importer against Blender's reading of the same file: the nodes placing meshes, their triangles, the
// bounds of the vertices those use in the file's own space (the engine mirrors glTF's z; OBJ isn't mirrored until 3.18's B4), skinned
// meshes' bounds left out as Blender doesn't keep the bind pose; the materials the meshes use by name with their base colour, and for glTF
// their metallic and roughness where no texture drives them; and the cameras and lights
static bool MatchesModel(const FJsonValue& Model, FString& OutDifference)
{
    const FString  File   = Model.Find(TEXT("file"))->GetStringOr(TEXT(""));
    const bool     bOBJ   = File.EndsWith(TEXT(".obj"));
    FOBJImporter   OBJ;
    FGLTFImporter  GLTF;
    IModelImporter& Importer = bOBJ ? static_cast<IModelImporter&>(OBJ) : static_cast<IModelImporter&>(GLTF);
    FImportScene   Scene;
    FString        Error;
    const bool     bImported = Importer.ImportFromFile(FStringView(GetCorpusPath(TEXT("Models/") + File)), EMeshImportFlags::Default, Scene, Error);
    if (const FJsonValue* Refused = Model.Find(TEXT("refused")))
    {
        // A file refused until a later step, naming what it needs
        if (bImported || !Error.Contains(Refused->GetStringOr(TEXT("?"))))
        {
            OutDifference = FString::Printf(TEXT("%s isn't refused for needing %s: %s"), *File, *Refused->GetStringOr(TEXT("?")), *Error);
            return false;
        }

        return true;
    }

    if (!bImported)
    {
        OutDifference = FString::Printf(TEXT("%s doesn't import: %s"), *File, *Error);
        return false;
    }

    int32         MeshNodes = 0;
    int64         Triangles = 0;
    double        Low[3]    = { 1.0e300, 1.0e300, 1.0e300 };
    double        High[3]   = { -1.0e300, -1.0e300, -1.0e300 };
    TArray<int32> Used;
    for (int32 Index = 0; Index < Scene.Nodes.Size(); ++Index)
    {
        const FImportNode& Node = Scene.Nodes[Index];
        if (Node.Mesh < 0 || Node.bPrototype)
        {
            continue;
        }

        ++MeshNodes;
        const FMeshData Mesh = ImportScenes::BakeNodeMesh(Scene, Index);
        for (const FSubMesh& SubMesh : Mesh.SubMeshes)
        {
            Triangles += SubMesh.IndexCount / 3;
            for (uint32 Corner = 0; Corner < SubMesh.IndexCount; ++Corner)
            {
                const FVector3& Position = Mesh.Vertices[Mesh.Indices[SubMesh.StartIndex + Corner]].Position;
                const double    Source[3] = { Position.X, Position.Y, bOBJ ? Position.Z : -Position.Z };
                for (int32 Axis = 0; Axis < 3; ++Axis)
                {
                    Low[Axis]  = Source[Axis] < Low[Axis] ? Source[Axis] : Low[Axis];
                    High[Axis] = Source[Axis] > High[Axis] ? Source[Axis] : High[Axis];
                }
            }

            // A baked mesh's submeshes name scene materials rather than the node's slots
            if (SubMesh.MaterialIndex >= 0 && SubMesh.MaterialIndex < Scene.Materials.Size())
            {
                Used.AddUnique(SubMesh.MaterialIndex);
            }
        }
    }

    int32 Cameras = 0;
    int32 Lights  = 0;
    for (const FImportNode& Node : Scene.Nodes)
    {
        Cameras += Node.Camera >= 0 ? 1 : 0;
        Lights  += Node.Light >= 0 ? 1 : 0;
    }

    const FJsonValue& Materials = *Model.Find(TEXT("materials"));
    if (MeshNodes != Model.Find(TEXT("mesh_objects"))->GetInt64Or(-1) || Triangles != Model.Find(TEXT("triangles"))->GetInt64Or(-1) ||
        Cameras != Model.Find(TEXT("cameras"))->GetInt64Or(-1) || Lights != Model.Find(TEXT("lights"))->GetInt64Or(-1) || Used.Size() != Materials.Num())
    {
        OutDifference = FString::Printf(TEXT("%s has %d mesh nodes, %lld triangles, %d cameras, %d lights and %d materials"), *File, MeshNodes, Triangles, Cameras, Lights, Used.Size());
        return false;
    }

    const FJsonValue* Bounds = Model.Find(TEXT("bounds"));
    for (int32 Axis = 0; Bounds && Bounds->IsArray() && !Model.Find(TEXT("skinned"))->GetBoolOr(false) && Axis < 3; ++Axis)
    {
        const double Size = (*Bounds)[1][Axis].GetDoubleOr(0.0) - (*Bounds)[0][Axis].GetDoubleOr(0.0);
        const double Slack = 1.0e-4 * (Size > 1.0 ? Size : 1.0);
        if (std::fabs(Low[Axis] - (*Bounds)[0][Axis].GetDoubleOr(1.0e300)) > Slack || std::fabs(High[Axis] - (*Bounds)[1][Axis].GetDoubleOr(1.0e300)) > Slack)
        {
            OutDifference = FString::Printf(TEXT("%s's bounds on axis %d are %f to %f"), *File, Axis, Low[Axis], High[Axis]);
            return false;
        }
    }

    for (int32 Index = 0; Index < Materials.Num(); ++Index)
    {
        const FJsonValue& Want  = Materials[Index];
        const FString     Name  = Want.Find(TEXT("name"))->GetStringOr(TEXT(""));
        const int32       Found = Used.FindWithPredicate([&Scene, &Name](int32 Material) { return Scene.Materials[Material].Name == Name; });
        if (Found < 0)
        {
            OutDifference = FString::Printf(TEXT("%s has no material '%s'"), *File, *Name);
            return false;
        }

        const FImportMaterial& Material = Scene.Materials[Used[Found]];
        const FJsonValue*      Base     = Want.Find(TEXT("base"));
        const FJsonValue*      Metallic = bOBJ ? nullptr : Want.Find(TEXT("metallic"));
        const FJsonValue*      Rough    = bOBJ ? nullptr : Want.Find(TEXT("roughness"));
        const bool bSame = (!Base || (std::fabs(Material.Diffuse.X - (*Base)[0].GetDoubleOr(9.0)) < 1.0e-4 && std::fabs(Material.Diffuse.Y - (*Base)[1].GetDoubleOr(9.0)) < 1.0e-4 &&
                                      std::fabs(Material.Diffuse.Z - (*Base)[2].GetDoubleOr(9.0)) < 1.0e-4)) &&
                           (!Metallic || std::fabs(Material.Metallic - Metallic->GetDoubleOr(9.0)) < 1.0e-4) && (!Rough || std::fabs(Material.Roughness - Rough->GetDoubleOr(9.0)) < 1.0e-4);
        if (!bSame)
        {
            OutDifference = FString::Printf(TEXT("%s's material '%s' has base colour (%f, %f, %f), metallic %f and roughness %f"), *File, *Name, Material.Diffuse.X, Material.Diffuse.Y, Material.Diffuse.Z,
                                            Material.Metallic, Material.Roughness);
            return false;
        }
    }

    return true;
}

bool Corpus_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Images (write_image_corpus.py): PngSuite, Blender's JPEG, TGA, BMP, PNG and HDR, and PSDs and GIFs built by the format, each decoded as Blender's own readers decode it, 16-bit samples to their top 8 bits, JPEG within 4 of libjpeg-turbo, a transparent GIF pixel's colour left out, HDR within a half's precision; damaged PNGs refused, and 16-bit PackBits and grey PSDs until 3.21"));
    {
        FJsonValue Manifest;
        TEST_EXPECT(Json::LoadFromFile(GetCorpusPath(TEXT("Images/images.json")), Manifest) && Manifest.Find(TEXT("images")));
        const FJsonValue*    Images = Manifest.Find(TEXT("images"));
        FTextureAssetFactory Factory;
        int32                Checked = 0;
        for (int32 Index = 0; Images && Index < Images->Num(); ++Index)
        {
            FString Difference;
            TEST_EXPECT(MatchesImage(Factory, (*Images)[Index], Difference));
            if (!Difference.IsEmpty())
            {
                LOG_ERROR("%s", *Difference);
            }

            ++Checked;
        }

        TEST_EXPECT(Checked == 190);
    }

    TEST_SECTION(TEXT("Models (write_model_corpus.py): a Blender scene as OBJ, glTF and GLB, and Khronos samples, each read as Blender's importers read it: mesh nodes, triangles, bounds, the materials used with their factors, cameras and lights; UnlitTest refused for requiring KHR_materials_unlit until 3.18"));
    {
        FJsonValue Manifest;
        TEST_EXPECT(Json::LoadFromFile(GetCorpusPath(TEXT("Models/models.json")), Manifest) && Manifest.Find(TEXT("models")));
        const FJsonValue* Models = Manifest.Find(TEXT("models"));
        for (int32 Index = 0; Models && Index < Models->Num(); ++Index)
        {
            FString Difference;
            TEST_EXPECT(MatchesModel((*Models)[Index], Difference));
            if (!Difference.IsEmpty())
            {
                LOG_ERROR("%s", *Difference);
            }
        }

        TEST_EXPECT(Models && Models->Num() == 17);

        // Through the model factory as assets: each file that imports writes a material asset for each material its meshes use; a file of a
        // mesh of points alone is refused until 3.18
        const FString Content = File::MakeAbsolute(TEXT("CorpusTests.Scratch/Content"));
        File::DeleteDirectoryTree(File::MakeAbsolute(TEXT("CorpusTests.Scratch")));
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        TSharedPtr<FTextureAssetFactory> Textures = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter                   AssetImporter(Mounts);
        AssetImporter.RegisterFactory(Textures);
        AssetImporter.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(Textures));
        for (int32 Index = 0; Models && Index < Models->Num(); ++Index)
        {
            const FJsonValue& Model = (*Models)[Index];
            const FString     File  = Model.Find(TEXT("file"))->GetStringOr(TEXT(""));
            if (Model.Find(TEXT("refused")))
            {
                continue;
            }

            const FAssetImportResult Result = AssetImporter.ImportFile(GetCorpusPath(TEXT("Models/") + File), FString::Printf(TEXT("/Project/Model%d"), Index));
            int32 MaterialAssets = 0;
            int32 Written        = 0;
            for (const FString& Path : Result.WrittenAssets)
            {
                MaterialAssets += Path.EndsWith(TEXT(".dxrmaterial")) ? 1 : 0;
                ++Written;
            }

            if (const FJsonValue* Refused = Model.Find(TEXT("factory_refused")))
            {
                TEST_EXPECT(Result.Error != EAssetImportError::None && Result.Message.Contains(Refused->GetStringOr(TEXT("?"))));
                continue;
            }

            TEST_EXPECT(Result.Error == EAssetImportError::None && MaterialAssets == Model.Find(TEXT("materials"))->Num());
            if (Result.Error != EAssetImportError::None || MaterialAssets != Model.Find(TEXT("materials"))->Num())
            {
                LOG_ERROR("%s imports as %d assets, %d of them materials: %s", *File, Written, MaterialAssets, *Result.Message);
            }
        }

        File::DeleteDirectoryTree(File::MakeAbsolute(TEXT("CorpusTests.Scratch")));
    }

    TEST_END();
}
