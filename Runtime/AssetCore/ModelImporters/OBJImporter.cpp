#include "Core/Math/Math.h"
#include "Core/Containers/Map.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Filesystem/File.h"
#include "Core/Filesystem/FileBlockReader.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Misc/OutputDeviceManager.h"
#include "AssetCore/VertexWelder.h"
#include "AssetCore/ModelImporters/OBJImporter.h"
#include "AssetCore/ImageFile.h"
#include "FormatOBJ/OBJ.h"

// A file's bytes, or false where it can't be read
static bool ReadBytes(const FString& Filename, TArray64<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
    return FileHandle && File::ReadFile(FileHandle.Get(), OutBytes);
}

// The items of a list for a warning
static FString JoinList(const TArray<FString>& Items)
{
    FString List;
    for (const FString& Item : Items)
    {
        List += List.IsEmpty() ? Item : FString(TEXT(", ")) + Item;
    }

    return List;
}

// Whether a quad's two triangles face the way the whole quad does, which one of them doesn't where the split runs outside a concave quad
static bool FacesOneWay(const double (&Points)[4][3], const int32 (&Split)[6])
{
    double Normals[2][3];
    double Whole[3];
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        const int32 U = (Axis + 1) % 3;
        const int32 V = (Axis + 2) % 3;
        for (int32 Triangle = 0; Triangle < 2; ++Triangle)
        {
            const double (&A)[3] = Points[Split[Triangle * 3]];
            const double (&B)[3] = Points[Split[Triangle * 3 + 1]];
            const double (&C)[3] = Points[Split[Triangle * 3 + 2]];
            Normals[Triangle][Axis] = (B[U] - A[U]) * (C[V] - A[V]) - (B[V] - A[V]) * (C[U] - A[U]);
        }

        Whole[Axis] = Normals[0][Axis] + Normals[1][Axis];
    }

    const double First  = Normals[0][0] * Whole[0] + Normals[0][1] * Whole[1] + Normals[0][2] * Whole[2];
    const double Second = Normals[1][0] * Whole[0] + Normals[1][1] * Whole[1] + Normals[1][2] * Whole[2];
    return First >= 0.0 && Second >= 0.0;
}

// A quad's two triangles split along its shorter diagonal, the one from its second corner where the two are as long, unless that runs
// outside a concave quad. The lengths are compared in doubles from the corners' float positions, which is exact for them, so the split
// doesn't depend on how floats round
static void SplitQuad(const FOBJModel& Model, const FOBJCorner* Corners, int32 (&OutCorners)[6])
{
    double Points[4][3];
    for (int32 Corner = 0; Corner < 4; ++Corner)
    {
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Points[Corner][Axis] = static_cast<double>(static_cast<float>(Model.Positions[Corners[Corner].Position * 3 + Axis]));
        }
    }

    double Length02 = 0.0;
    double Length13 = 0.0;
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        Length02 += (Points[2][Axis] - Points[0][Axis]) * (Points[2][Axis] - Points[0][Axis]);
        Length13 += (Points[3][Axis] - Points[1][Axis]) * (Points[3][Axis] - Points[1][Axis]);
    }

    const int32 Along02[6] = { 0, 1, 2, 0, 2, 3 };
    const int32 Along13[6] = { 0, 1, 3, 1, 2, 3 };
    bool bAlong02 = Length02 < Length13;
    if (!FacesOneWay(Points, bAlong02 ? Along02 : Along13) && FacesOneWay(Points, bAlong02 ? Along13 : Along02))
    {
        bAlong02 = !bAlong02;
    }

    for (int32 Index = 0; Index < 6; ++Index)
    {
        OutCorners[Index] = bAlong02 ? Along02[Index] : Along13[Index];
    }
}

// A shape's faces as triangles, each with its face: a quad split along its shorter diagonal and a larger face clipped in its plane
static void TriangulateShape(const FOBJModel& Model, const FOBJShape& Shape, TArray<FOBJCorner>& OutTriangles, TArray<int32>& OutFaces)
{
    OutTriangles.Clear();
    OutFaces.Clear();

    TArray<int32> FacePoints;
    TArray<int32> Clipped;
    for (int32 Face = Shape.FirstFace; Face < Shape.FirstFace + Shape.NumFaces; ++Face)
    {
        const FOBJFace&   Polygon = Model.Faces[Face];
        const FOBJCorner* Corners = &Model.Corners[Polygon.FirstCorner];
        if (Polygon.NumCorners == 3)
        {
            OutTriangles.Append({ Corners[0], Corners[1], Corners[2] });
            OutFaces.Add(Face);
        }
        else if (Polygon.NumCorners == 4)
        {
            int32 Split[6];
            SplitQuad(Model, Corners, Split);
            for (int32 Corner = 0; Corner < 6; ++Corner)
            {
                OutTriangles.Add(Corners[Split[Corner]]);
            }

            OutFaces.Append({ Face, Face });
        }
        else
        {
            FacePoints.Clear();
            Clipped.Clear();
            for (int32 Corner = 0; Corner < Polygon.NumCorners; ++Corner)
            {
                FacePoints.Add(Corners[Corner].Position);
            }

            ImportScenes::TriangulatePolygon(Model.Positions, FacePoints.Data(), Polygon.NumCorners, Clipped);
            for (int32 Corner = 0; Corner < Clipped.Size(); ++Corner)
            {
                OutTriangles.Add(Corners[Clipped[Corner]]);
                if (Corner % 3 == 0)
                {
                    OutFaces.Add(Face);
                }
            }
        }
    }
}

// What the file has that the import leaves out, counted in one warning, or empty
static FString ListLeftOut(const FString& Filename, const FOBJModel& Model)
{
    FString Text;
    const auto Add = [&](int32 Count, const CHAR_T* What)
    {
        if (Count > 0)
        {
            Text += FString::Printf(TEXT("%s%d %s"), Text.IsEmpty() ? TEXT("") : TEXT(", "), Count, What);
        }
    };

    Add(Model.NumShortFaces, TEXT("faces of fewer than three corners"));
    Add(Model.NumLines, TEXT("lines"));
    Add(Model.NumPoints, TEXT("points"));
    Add(Model.NumFreeForm, TEXT("free-form curve and surface statements"));
    return Text.IsEmpty() ? Text : FString::Printf(TEXT("'%s' has %s, which are left out"), *Filename, *Text);
}

// What a material sets that the import doesn't read, as a list for one warning: the PBR extension's sheen, clearcoat and anisotropy, Tf,
// sharpness, d -halo and the lighting models of illum 4 and up, each where it differs from what changes nothing, as writers often give
// the defaults; maps beyond those the convention reads, or one of another file than the first of its kind, as Sponza gives each normal
// map as map_bump and as bump; and on the maps it reads, the options it doesn't apply
static FString ListUnread(const FOBJMaterial& Material, bool bSponza)
{
    TArray<FString> Unread;
    const auto AddIf = [&Unread](bool bSet, const CHAR_T* Name)
    {
        if (bSet)
        {
            Unread.AddUnique(FString(Name));
        }
    };

    const FOBJColor White  = { 1.0, 1.0, 1.0 };
    const FOBJColor Filter = Material.TransmissionFilter.GetValueOrDefault(White);
    AddIf(Material.Sheen.GetValueOrDefault(0.0) != 0.0, TEXT("Ps"));
    AddIf(Material.ClearcoatThickness.GetValueOrDefault(0.0) != 0.0, TEXT("Pc"));
    AddIf(Material.ClearcoatRoughness.GetValueOrDefault(0.0) != 0.0, TEXT("Pcr"));
    AddIf(Material.Anisotropy.GetValueOrDefault(0.0) != 0.0, TEXT("aniso"));
    AddIf(Material.AnisotropyRotation.GetValueOrDefault(0.0) != 0.0, TEXT("anisor"));
    AddIf(Filter.Red != 1.0 || Filter.Green != 1.0 || Filter.Blue != 1.0, TEXT("Tf"));
    AddIf(Material.Sharpness.GetValueOrDefault(60.0) != 60.0, TEXT("sharpness"));
    AddIf(Material.bDissolveHalo, TEXT("d -halo"));
    if (Material.Illumination.HasValue() && Material.Illumination.GetValue() >= 4)
    {
        Unread.Add(FString::Printf(TEXT("illum %d"), Material.Illumination.GetValue()));
    }

    // The first map of each statement the convention reads; roughness and metalness take the first of their kinds the material has
    TArray<FString> Read = { FString(TEXT("map_kd")), FString(TEXT("map_d")), FString(TEXT("bump")), FString(TEXT("norm")), FString(TEXT("disp")), FString(TEXT("map_ke")) };
    if (bSponza)
    {
        Read.Add(FString(TEXT("map_ns")));
        Read.Add(FString(TEXT("map_ka")));
    }
    else
    {
        Read.Add(FString(Material.FindMap(TEXT("map_pr")) ? TEXT("map_pr") : TEXT("map_ns")));
        Read.Add(FString(Material.FindMap(TEXT("map_pm")) ? TEXT("map_pm") : TEXT("refl")));
        Read.Add(FString(TEXT("map_ks")));
        Read.Add(FString(TEXT("map_ka")));
    }

    for (const FOBJMaterialMap& Map : Material.Maps)
    {
        const FOBJTextureMap* First = Material.FindMap(*Map.Statement);
        if (!Read.Contains(Map.Statement) || (First != &Map.Map && First->Path != Map.Map.Path))
        {
            Unread.AddUnique(Map.Statement);
            continue;
        }

        const FOBJTextureMap& Options = Map.Map;
        AddIf(Options.Base != 0.0 || Options.Gain != 1.0, TEXT("-mm"));
        AddIf(Options.Turbulence[0] != 0.0 || Options.Turbulence[1] != 0.0 || Options.Turbulence[2] != 0.0, TEXT("-t"));
        AddIf(Options.Boost != 0.0, TEXT("-boost"));
        AddIf(Options.BumpMultiplier != 1.0 && Map.Statement != TEXT("bump") && Map.Statement != TEXT("norm"), TEXT("-bm"));
        AddIf(Options.bColorCorrection, TEXT("-cc"));
        AddIf(!Options.bBlendU || !Options.bBlendV, TEXT("-blendu or -blendv off"));
        AddIf(Options.Resolution != 0, TEXT("-texres"));
        AddIf(!Options.Type.IsEmpty(), TEXT("-type"));
        AddIf(!Options.ColorSpace.IsEmpty(), TEXT("-colorspace"));
        AddIf(Options.Offset[2] != 0.0 || Options.Scale[2] != 1.0, TEXT("-o or -s in w"));
    }

    return JoinList(Unread);
}

bool FOBJImporter::ImportFromFile(const FStringView& InFilename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError)
{
    TRACE_SCOPE(TEXT("OBJ: import"));
    const FString Filename            = FString(InFilename);
    const FString Directory           = File::GetDirectoryOf(Filename);
    const FString FilenameWithoutPath = File::ExtractFilenameWithoutExtension(Filename);

    FOBJModel Model;
    FString   Error;
    if (!OBJ::ReadFile(Filename, Model, Error))
    {
        OutError = FString::Printf(TEXT("'%s' can't be read: %s"), *Filename, *Error);
        return false;
    }

    // Normal maps are green-down unless Blender or our own exporter wrote the file, which its first comment says, as both take them green-up
    static constexpr const ANSICHAR* GreenUpComments[] = { "# Blender", "# DXR-Engine" };
    FFileBlockReader Head;
    bool             bGreenUp = false;
    for (const ANSICHAR* Comment : GreenUpComments)
    {
        ANSICHAR     Start[16] = {};
        const uint64 Length    = static_cast<uint64>(TCString<ANSICHAR>::Strlen(Comment));
        bGreenUp = bGreenUp || ((Head.IsOpen() || Head.Open(Filename)) && Head.Read(0, Start, Length) && Memory::Memcmp(Start, Comment, Length) == 0);
    }

    const bool bSponza = (Flags & EMeshImportFlags::OBJSponzaConvention) != EMeshImportFlags::None;

    // Materials left out are still read, quietly, for the coordinates their maps move, so the meshes are the same without them; textures left
    // out are named but not looked for or read, so the materials read as they do with them
    const bool bMeshes    = (Flags & EMeshImportFlags::ExcludeMeshes) == EMeshImportFlags::None;
    const bool bMaterials = (Flags & EMeshImportFlags::ExcludeMaterials) == EMeshImportFlags::None;
    const bool bTextures  = bMaterials && (Flags & EMeshImportFlags::ExcludeTextures) == EMeshImportFlags::None;

    // Normals from the smoothing groups, as asked, where the file has any; the factory computes them for one without
    bool bGroups = false;
    for (int32 Face = 0; Face < Model.Faces.Size() && (Flags & EMeshImportFlags::NormalsFromSmoothingGroups) != EMeshImportFlags::None && !bGroups; ++Face)
    {
        bGroups = Model.Faces[Face].SmoothingGroup != 0;
    }

    FImportScene     Scene;
    TArray<FString>  Unheard;
    TArray<FString>& MaterialWarnings = bMaterials ? Scene.Warnings : Unheard;
    TArray<FString>& TextureWarnings  = bTextures ? Scene.Warnings : Unheard;
    for (const FString& Warning : Model.Warnings)
    {
        Scene.Warnings.Add(FString::Printf(TEXT("'%s': %s"), *Filename, *Warning));
    }

    const FString LeftOut = ListLeftOut(Filename, Model);
    if (!LeftOut.IsEmpty() && bMeshes)
    {
        Scene.Warnings.Add(LeftOut);
    }

    // Each mtllib names one file, or several split at spaces; every one found is read, its materials after the ones before it. A name may
    // have a # in it, so what looks like a comment is only one where the name isn't found with it
    TArray<FOBJMaterial> Materials;
    TArray<FString>      MaterialDirectories;
    TArray<FString>      LoadedLibraries;
    for (const FString& Statement : Model.MaterialLibraries)
    {
        TArray<FString> Files;
        for (const FString& Name : { Statement, OBJ::CutComment(Statement) })
        {
            if (Files.IsEmpty() && FPlatformFile::IsFile(*File::CombinePath(Directory, Name)))
            {
                Files.Add(Name);
            }
        }

        if (Files.IsEmpty())
        {
            OBJ::SplitLibraries(Statement, Files);
        }

        for (const FString& Library : Files)
        {
            const FString Path = File::CombinePath(Directory, Library);
            if (LoadedLibraries.Contains(Path))
            {
                continue;
            }

            TArray64<uint8>      Text;
            TArray<FOBJMaterial> Read;
            TArray<FString>      Warnings;
            if (!ReadBytes(Path, Text))
            {
                MaterialWarnings.Add(FString::Printf(TEXT("'%s' names the material library '%s', which isn't there"), *Filename, *Library));
                continue;
            }

            // A library read is one the import depends on, even one it can't parse, as fixing that changes the import
            Scene.CompanionFiles.AddUnique(File::NormalizePath(Path));

            if (!OBJ::ReadMaterials(reinterpret_cast<const ANSICHAR*>(Text.Data()), Text.Size(), Read, Warnings, Error))
            {
                MaterialWarnings.Add(FString::Printf(TEXT("'%s' can't be read, so its materials are left out: %s"), *Path, *Error));
                continue;
            }

            for (const FString& Warning : Warnings)
            {
                MaterialWarnings.Add(FString::Printf(TEXT("'%s': %s"), *Path, *Warning));
            }

            LoadedLibraries.Add(Path);
            for (FOBJMaterial& Material : Read)
            {
                Materials.Add(::Move(Material));
                MaterialDirectories.Add(File::GetDirectoryOf(Path));
            }
        }
    }

    // A texture's path is relative to its library's folder; an absolute one that isn't there is looked for by its name in that folder
    TMap<FString, int32> TextureIndices;
    const auto AddTexture = [&](const FOBJTextureMap* Map, const FString& LibraryDirectory) -> int32
    {
        if (!Map || Map->Path.IsEmpty())
        {
            return -1;
        }

        FString    TexturePath;
        const auto Locate = [&](FString Name)
        {
            Name.ReplaceAll('\\', '/');
            TexturePath = File::IsAbsolutePath(Name) ? Name : File::CombinePath(LibraryDirectory, Name);
            if (!bTextures || FPlatformFile::IsFile(*TexturePath))
            {
                return true;
            }

            const FString Beside = File::CombinePath(LibraryDirectory, File::ExtractFilename(Name));
            if (!File::IsAbsolutePath(Name) || !FPlatformFile::IsFile(*Beside))
            {
                return false;
            }

            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' names the texture '%s', which isn't there, so the one beside it is used"), *Filename, *Map->Path));
            TexturePath = Beside;
            return true;
        };

        const FString Cut = OBJ::CutComment(Map->Path);
        if (!Locate(Map->Path) && Cut != Map->Path && !Locate(Cut))
        {
            Locate(Map->Path);
        }

        if (const int32* ExistingIndex = TextureIndices.Find(TexturePath))
        {
            return *ExistingIndex;
        }

        const int32 TextureIndex = Scene.Textures.Size();
        Scene.Textures.Emplace().SourcePath = TexturePath;
        TextureIndices.Add(TexturePath, TextureIndex);
        return TextureIndex;
    };

    // A bump map of grey is a height map, and one of colour a normal map; one named a normal map is taken as one without being read, and
    // what can't be decoded here is taken as a normal map
    TMap<FString, bool> GreyImages;
    const auto IsGrey = [&](int32 Texture)
    {
        const FString& Path = Scene.Textures[Texture].SourcePath;
        const FString  Name = File::ExtractFilenameWithoutExtension(Path).ToLower();
        if (!bTextures || Name.Contains(TEXT("normal")) || Name.Contains(TEXT("nrm")))
        {
            return false;
        }

        if (const bool* Known = GreyImages.Find(Path))
        {
            return *Known;
        }

        TArray64<uint8> Bytes;
        FDecodedImage   Image;
        FString         ImageError;
        const bool      bBytes = ReadBytes(Path, Bytes);
        bool            bGrey  = bBytes && ImageFile::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Image, ImageError);
        if (bBytes && !bGrey)
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("the bump map '%s' can't be inspected here (%s), so it's read as a normal map rather than a height map"), *Path, *ImageError));
        }

        if (bGrey && Image.NumChannels >= 3)
        {
            const int64 NumPixels = static_cast<int64>(Image.Width) * Image.Height;
            for (int64 Pixel = 0; bGrey && Pixel < NumPixels; ++Pixel)
            {
                if (Image.SampleType == EImageSampleType::Bytes)
                {
                    const uint8* Color = &Image.Pixels[Pixel * 4];
                    bGrey = Color[0] == Color[1] && Color[1] == Color[2];
                }
                else if (Image.SampleType == EImageSampleType::Shorts)
                {
                    const uint16* Color = &Image.Samples[Pixel * 4];
                    bGrey = Color[0] == Color[1] && Color[1] == Color[2];
                }
                else
                {
                    const float* Color = &Image.Colors[Pixel * 4];
                    bGrey = Color[0] == Color[1] && Color[1] == Color[2];
                }
            }
        }

        GreyImages.Add(Path, bGrey);
        return bGrey;
    };

    // A map's -imfchan names the channel a scalar reads; without it, red, or alpha where the map is the base colour's image
    const auto GetChannel = [](const FOBJTextureMap& Map, ETextureChannel Default) -> ETextureChannel
    {
        switch (Map.Channel)
        {
            case 'r': return ETextureChannel::R;
            case 'g': return ETextureChannel::G;
            case 'b': return ETextureChannel::B;
            case 'm': return ETextureChannel::A;
            case 'l':
            case 'z': return ETextureChannel::R;
            default:  return Default;
        }
    };

    // Each material's -s and -o, which the meshes' coordinates take: its base colour map's, or the first map's that has them
    struct FUVTransform
    {
        float Scale[2]  = { 1.0f, 1.0f };
        float Offset[2] = { 0.0f, 0.0f };
    };

    TArray<FUVTransform> UVTransforms;

    // The default reading is classic Phong with the PBR extension, after Blender's: Kd, which a base colour map replaces, Ns as roughness
    // 1 - sqrt(Ns / 1000) unless Pr gives it, Pm or illum 3 as metalness, Ni, d or else 1 - Tr, Ke; map_Kd, map_Ks, map_Ka as ambient
    // occlusion, map_Ns and map_Pr as roughness, map_refl and map_Pm as metalness, map_d, map_Ke, norm and bump as normal or, grey, height
    // maps, disp as height. The Sponza convention reads map_Ka and Ka's red as metalness and multiplies the base colour map by Kd, as
    // Crytek's PBR Sponza is written, and doesn't read map_Ks or map_Ka otherwise
    TMap<FString, int32> MaterialsByName;
    TMap<FString, int32> MaterialsByCutName;
    for (int32 Index = 0; Index < Materials.Size(); ++Index)
    {
        const FOBJMaterial& Mat          = Materials[Index];
        const FString&      Library      = MaterialDirectories[Index];
        FImportMaterial&    MaterialData = Scene.Materials.Emplace();
        const FString CutName = OBJ::CutComment(Mat.Name);
        if (!MaterialsByCutName.Find(CutName))
        {
            MaterialsByCutName.Add(CutName, Index);
        }

        if (!MaterialsByName.Find(Mat.Name))
        {
            MaterialsByName.Add(Mat.Name, Index);
        }
        else
        {
            MaterialWarnings.AddUnique(FString::Printf(TEXT("'%s' is defined more than once, and usemtl takes the first"), *Mat.Name));
        }

        const FString Unread = ListUnread(Mat, bSponza);
        if (!Unread.IsEmpty())
        {
            MaterialWarnings.Add(FString::Printf(TEXT("'%s' sets %s, which the import doesn't read"), *Mat.Name, *Unread));
        }

        const FOBJTextureMap* BaseMap      = Mat.FindMap(TEXT("map_kd"));
        const FOBJTextureMap* RoughnessMap = bSponza ? Mat.FindMap(TEXT("map_ns")) : (Mat.FindMap(TEXT("map_pr")) ? Mat.FindMap(TEXT("map_pr")) : Mat.FindMap(TEXT("map_ns")));
        const FOBJTextureMap* MetallicMap  = bSponza ? Mat.FindMap(TEXT("map_ka")) : (Mat.FindMap(TEXT("map_pm")) ? Mat.FindMap(TEXT("map_pm")) : Mat.FindMap(TEXT("refl")));
        const FOBJTextureMap* AlphaMap     = Mat.FindMap(TEXT("map_d"));
        const FOBJTextureMap* BumpMap      = Mat.FindMap(TEXT("bump"));
        const FOBJTextureMap* NormalMap    = Mat.FindMap(TEXT("norm"));
        const FOBJTextureMap* HeightMap    = Mat.FindMap(TEXT("disp"));

        MaterialData.Textures[EMaterialTexture::Diffuse]   = AddTexture(BaseMap, Library);
        MaterialData.Textures[EMaterialTexture::Roughness] = AddTexture(RoughnessMap, Library);
        MaterialData.Textures[EMaterialTexture::Metallic]  = AddTexture(MetallicMap, Library);
        MaterialData.Textures[EMaterialTexture::AlphaMask] = AddTexture(AlphaMap, Library);
        MaterialData.Textures[EMaterialTexture::Emissive]  = AddTexture(Mat.FindMap(TEXT("map_ke")), Library);
        MaterialData.Textures[EMaterialTexture::Height]    = AddTexture(HeightMap, Library);
        if (!bSponza)
        {
            MaterialData.Textures[EMaterialTexture::Specular]         = AddTexture(Mat.FindMap(TEXT("map_ks")), Library);
            MaterialData.Textures[EMaterialTexture::AmbientOcclusion] = AddTexture(Mat.FindMap(TEXT("map_ka")), Library);
            MaterialData.Routes[EMaterialScalar::Occlusion]           = FMaterialSourceRoute(EMaterialTexture::AmbientOcclusion, ETextureChannel::R);
        }

        // norm is a normal map; a bump map is one too unless it's grey, when it's a height map where disp gives none. Without textures it
        // isn't read, so it's a normal map, as one that can't be decoded is
        const int32 Bump = AddTexture(BumpMap, Library);
        const bool  bGreyBump = Bump >= 0 && IsGrey(Bump);
        const FOBJTextureMap* UsedNormal = NormalMap ? NormalMap : (Bump >= 0 && !bGreyBump ? BumpMap : nullptr);
        MaterialData.Textures[EMaterialTexture::Normal] = AddTexture(UsedNormal, Library);
        MaterialData.NormalScale = UsedNormal ? static_cast<float>(UsedNormal->BumpMultiplier) : 1.0f;
        if (bGreyBump && MaterialData.Textures[EMaterialTexture::Height] < 0)
        {
            MaterialData.Textures[EMaterialTexture::Height] = Bump;
            if (BumpMap->BumpMultiplier != 1.0)
            {
                TextureWarnings.AddUnique(FString::Printf(TEXT("'%s''s bump map is a height map, whose -bm of %g isn't applied"), *Mat.Name, BumpMap->BumpMultiplier));
            }
        }
        else if (Bump >= 0 && UsedNormal != BumpMap)
        {
            TextureWarnings.AddUnique(FString::Printf(TEXT("'%s''s bump map is left out, as its norm or disp map is used"), *Mat.Name));
        }

        // A map's -clamp on clamps it both ways
        const EMaterialTexture::Type Slots[] = { EMaterialTexture::Diffuse, EMaterialTexture::Roughness, EMaterialTexture::Metallic, EMaterialTexture::AlphaMask,
                                                 EMaterialTexture::Emissive, EMaterialTexture::Height, EMaterialTexture::Specular, EMaterialTexture::AmbientOcclusion,
                                                 EMaterialTexture::Normal };
        const FOBJTextureMap* SlotMaps[] = { BaseMap, RoughnessMap, MetallicMap, AlphaMap, Mat.FindMap(TEXT("map_ke")), HeightMap ? HeightMap : (bGreyBump ? BumpMap : nullptr),
                                             bSponza ? nullptr : Mat.FindMap(TEXT("map_ks")), bSponza ? nullptr : Mat.FindMap(TEXT("map_ka")), UsedNormal };
        FUVTransform& UV       = UVTransforms.Emplace();
        bool          bHasUV   = false;
        for (int32 Slot = 0; Slot < static_cast<int32>(sizeof(Slots) / sizeof(Slots[0])); ++Slot)
        {
            const FOBJTextureMap* Map = SlotMaps[Slot];
            if (!Map || MaterialData.Textures[Slots[Slot]] < 0)
            {
                continue;
            }

            const EMaterialTextureWrap Wrap = Map->bClamp ? EMaterialTextureWrap::Clamp : EMaterialTextureWrap::Repeat;
            if (!ImportScenes::SetTextureWrap(MaterialData, Slots[Slot], Wrap, Wrap))
            {
                TextureWarnings.AddUnique(FString::Printf(TEXT("'%s' wraps its textures in more than one way, which its one sampler can't, so it wraps them as its base colour does"), *Mat.Name));
            }

            const FUVTransform Transform = { { static_cast<float>(Map->Scale[0]), static_cast<float>(Map->Scale[1]) }, { static_cast<float>(Map->Offset[0]), static_cast<float>(Map->Offset[1]) } };
            const bool bSame = Transform.Scale[0] == UV.Scale[0] && Transform.Scale[1] == UV.Scale[1] && Transform.Offset[0] == UV.Offset[0] && Transform.Offset[1] == UV.Offset[1];
            if (!bHasUV)
            {
                UV     = Transform;
                bHasUV = true;
            }
            else if (!bSame)
            {
                TextureWarnings.AddUnique(FString::Printf(TEXT("'%s''s maps scale or offset their coordinates differently, so all of them take its first map's"), *Mat.Name));
            }
        }

        // Ke, or white under an emissive map that has none, as Blender reads a map_Ke alone
        const FOBJColor Emission          = Mat.Emissive.GetValueOrDefault(FOBJColor());
        const bool      bEmissiveMapAlone = MaterialData.Textures[EMaterialTexture::Emissive] >= 0 && Emission.Red == 0.0 && Emission.Green == 0.0 && Emission.Blue == 0.0;
        MaterialData.EmissiveColor = bEmissiveMapAlone ? FVector3(1.0f, 1.0f, 1.0f) : FVector3(static_cast<float>(Emission.Red), static_cast<float>(Emission.Green), static_cast<float>(Emission.Blue));

        MaterialData.Routes[EMaterialScalar::Roughness] = FMaterialSourceRoute(EMaterialTexture::Roughness, RoughnessMap ? GetChannel(*RoughnessMap, ETextureChannel::R) : ETextureChannel::R);
        MaterialData.Routes[EMaterialScalar::Metallic]  = FMaterialSourceRoute(EMaterialTexture::Metallic, MetallicMap ? GetChannel(*MetallicMap, ETextureChannel::R) : ETextureChannel::R);

        // A map_d that's the base colour's image is its alpha, and one of its own its red, as a grayscale mask is, unless -imfchan says
        if (MaterialData.Textures[EMaterialTexture::AlphaMask] >= 0 && MaterialData.Textures[EMaterialTexture::AlphaMask] == MaterialData.Textures[EMaterialTexture::Diffuse])
        {
            MaterialData.Textures[EMaterialTexture::AlphaMask] = -1;
            MaterialData.Routes[EMaterialScalar::Opacity]      = FMaterialSourceRoute(EMaterialTexture::Diffuse, GetChannel(*AlphaMap, ETextureChannel::A));
        }
        else if (MaterialData.Textures[EMaterialTexture::AlphaMask] >= 0)
        {
            MaterialData.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute(EMaterialTexture::AlphaMask, GetChannel(*AlphaMap, ETextureChannel::R));
        }

        // d, or else 1 - Tr, which Blender doesn't read but many writers give alone
        const float Dissolve = Mat.Dissolve.HasValue() ? static_cast<float>(Mat.Dissolve.GetValue())
                             : Mat.Transparency.HasValue() ? 1.0f - static_cast<float>(Mat.Transparency.GetValue()) : 1.0f;
        MaterialData.Opacity     = Math::Clamp(Dissolve, 0.0f, 1.0f);
        MaterialData.bAlphaBlend = MaterialData.Opacity < 1.0f || AlphaMap != nullptr;

        const float IndexOfRefraction = static_cast<float>(Mat.IndexOfRefraction.GetValueOrDefault(1.5));
        MaterialData.IndexOfRefraction = IndexOfRefraction > 0.0f ? IndexOfRefraction : 1.5f;
        MaterialData.AmbientFactor     = 1.0f;
        MaterialData.MaterialFlags     = bGreenUp ? EMaterialFlags::NormalMapPositiveY : EMaterialFlags::None;
        MaterialData.Name              = Mat.Name.IsEmpty() ? FString::Printf(TEXT("%s_material_%d"), *FilenameWithoutPath, Index) : Mat.Name;

        const FOBJColor Grey    = { 0.8, 0.8, 0.8 };
        const FOBJColor Diffuse = Mat.Diffuse.GetValueOrDefault(Grey);
        if (bSponza)
        {
            MaterialData.Diffuse   = FVector3(static_cast<float>(Diffuse.Red), static_cast<float>(Diffuse.Green), static_cast<float>(Diffuse.Blue));
            MaterialData.Metallic  = static_cast<float>(Mat.Ambient.GetValueOrDefault(FOBJColor()).Red);
            MaterialData.Roughness = 1.0f;
        }
        else
        {
            const double Shininess = Math::Clamp(Mat.SpecularExponent.GetValueOrDefault(0.0), 0.0, 1000.0);
            MaterialData.Diffuse   = BaseMap ? FVector3(1.0f, 1.0f, 1.0f) : FVector3(static_cast<float>(Diffuse.Red), static_cast<float>(Diffuse.Green), static_cast<float>(Diffuse.Blue));
            MaterialData.Roughness = RoughnessMap ? 1.0f : static_cast<float>(Mat.Roughness.GetValueOrDefault(1.0 - std::sqrt(Shininess / 1000.0)));
            MaterialData.Metallic  = MetallicMap ? 1.0f : static_cast<float>(Mat.Metallic.GetValueOrDefault(Mat.Illumination.GetValueOrDefault(0) == 3 ? 1.0 : 0.0));
        }
    }

    // Each usemtl name's material, by the whole name, or with what may be a comment cut from the one or the other; none for a name no
    // library gives
    TArray<int32>   FaceMaterials;
    TArray<FString> UnknownMaterials;
    for (const FString& Name : Model.MaterialNames)
    {
        const int32* Found = MaterialsByName.Find(Name);
        Found = Found ? Found : MaterialsByName.Find(OBJ::CutComment(Name));
        Found = Found ? Found : MaterialsByCutName.Find(Name);
        FaceMaterials.Add(Found ? *Found : -1);
        if (!Found)
        {
            UnknownMaterials.Add(FString::Printf(TEXT("'%s'"), *Name));
        }
    }

    if (!UnknownMaterials.IsEmpty())
    {
        MaterialWarnings.Add(FString::Printf(TEXT("'%s' uses materials its libraries don't give, so their faces have none: %s"), *Filename, *JoinList(UnknownMaterials)));
    }

    // A file has colours when a point's isn't white; Blender writes them sRGB-encoded, as it reads them
    bool bHasColors = false;
    for (int32 Component = 0; Component < Model.Colors.Size() && !bHasColors; ++Component)
    {
        bHasColors = Model.Colors[Component] != 1.0f;
    }

    const auto GetPosition = [&](int32 Point)
    {
        return FVector3(static_cast<float>(Model.Positions[Point * 3]), static_cast<float>(Model.Positions[Point * 3 + 1]), static_cast<float>(Model.Positions[Point * 3 + 2]));
    };

    const auto GetSmoothingKey = [](uint32 Group, int32 Point)
    {
        return (static_cast<uint64>(Group) << 32) | static_cast<uint32>(Point);
    };

    const auto GetFaceNormal = [&](const FOBJCorner* Corners)
    {
        const FVector3 First = GetPosition(Corners[0].Position);
        return (GetPosition(Corners[1].Position) - First).CrossProduct(GetPosition(Corners[2].Position) - First);
    };

    // A corner without a normal of its own gets one from its face's smoothing group: the face's own in group 0, which is off, and in any
    // other the faces of that group around the same point, each weighted by its area. A smoothing group is the file's, so it reaches across
    // the objects and groups its faces are in
    FVertexWelder          Welder;
    TArray<FOBJCorner>     Triangles;
    TArray<int32>          TriangleFaces;
    TMap<uint64, FVector3> SmoothNormals;
    const bool bSmoothed = bMeshes && (bGroups || Model.Corners.ContainsWithPredicate([](const FOBJCorner& Corner) { return Corner.Normal < 0; })) &&
                           Model.Faces.ContainsWithPredicate([](const FOBJFace& Face) { return Face.SmoothingGroup != 0; });
    for (int32 ShapeIndex = 0; bSmoothed && ShapeIndex < Model.Shapes.Size(); ++ShapeIndex)
    {
        TriangulateShape(Model, Model.Shapes[ShapeIndex], Triangles, TriangleFaces);
        for (int32 Triangle = 0; Triangle < TriangleFaces.Size(); ++Triangle)
        {
            const FVector3 Normal = GetFaceNormal(&Triangles[Triangle * 3]);
            const uint32   Group  = Model.Faces[TriangleFaces[Triangle]].SmoothingGroup;
            for (int32 Corner = 0; Group != 0 && Corner < 3; ++Corner)
            {
                SmoothNormals.FindOrAdd(GetSmoothingKey(Group, Triangles[Triangle * 3 + Corner].Position)) += Normal;
            }
        }
    }

    // Every object and group becomes a node with an identity transform, placing its own mesh
    for (int32 ShapeIndex = 0; ShapeIndex < Model.Shapes.Size(); ++ShapeIndex)
    {
        const FOBJShape& Shape = Model.Shapes[ShapeIndex];

        // Left out, a mesh's node keeps the materials its faces name in the order they first do, which its slots would have
        if (!bMeshes)
        {
            FImportNode& Node = Scene.Nodes.Emplace();
            Node.Name = Shape.Name.IsEmpty() ? FString::Printf(TEXT("%s_%d"), *FilenameWithoutPath, ShapeIndex) : Shape.Name;
            for (int32 Face = Shape.FirstFace; Face < Shape.FirstFace + Shape.NumFaces; ++Face)
            {
                const int32 Name     = Model.Faces[Face].Material;
                const int32 Material = Name >= 0 ? FaceMaterials[Name] : -1;
                if (Material >= 0 && !Node.Materials.Contains(Material))
                {
                    Node.Materials.Add(Material);
                }
            }

            continue;
        }

        TriangulateShape(Model, Shape, Triangles, TriangleFaces);

        // Start a new mesh, whose submeshes pick their materials through the node's slots
        const int32 NumTriangles = TriangleFaces.Size();
        FMeshData   MeshData;
        FImportNode Node;
        MeshData.Indices.Reserve(NumTriangles * 3);
        MeshData.VertexAttributes |= bHasColors ? EMeshVertexAttributes::Color : EMeshVertexAttributes::None;
        Welder.Reset();

        const auto GetMaterial = [&](int32 Triangle)
        {
            const int32 Name = Model.Faces[TriangleFaces[Triangle]].Material;
            return Name >= 0 ? FaceMaterials[Name] : -1;
        };

        int32 Triangle = 0;
        while (Triangle < NumTriangles)
        {
            // A run of triangles of one material is a submesh
            const int32 MaterialID = GetMaterial(Triangle);
            FSubMesh    SubMesh;
            SubMesh.BaseVertex = MeshData.Vertices.Size();
            SubMesh.StartIndex = MeshData.Indices.Size();
            if (MaterialID >= 0)
            {
                SubMesh.MaterialIndex = Node.Materials.Find(MaterialID);
                if (SubMesh.MaterialIndex < 0)
                {
                    SubMesh.MaterialIndex = Node.Materials.Size();
                    Node.Materials.Add(MaterialID);
                }
            }

            for (; Triangle < NumTriangles && GetMaterial(Triangle) == MaterialID; ++Triangle)
            {
                const uint32 Group = Model.Faces[TriangleFaces[Triangle]].SmoothingGroup;
                for (int32 Corner = 0; Corner < 3; ++Corner)
                {
                    const FOBJCorner& Index = Triangles[Triangle * 3 + Corner];
                    FSourceVertex     Vertex;
                    Vertex.Position = GetPosition(Index.Position);
                    if (bHasColors)
                    {
                        const float* Color = &Model.Colors[Index.Position * 4];
                        Vertex.Color = FSourceVertex::MakeEncodedColor(Color[0], Color[1], Color[2], Color[3]);
                    }

                    if (Index.Normal >= 0 && !bGroups)
                    {
                        Vertex.Normal = FVector3(static_cast<float>(Model.Normals[Index.Normal * 3]), static_cast<float>(Model.Normals[Index.Normal * 3 + 1]),
                                                 static_cast<float>(Model.Normals[Index.Normal * 3 + 2]));
                        Vertex.Normal.Normalize();
                    }
                    else
                    {
                        const FVector3* Smooth = Group != 0 ? SmoothNormals.Find(GetSmoothingKey(Group, Index.Position)) : nullptr;
                        // A face of the same plane may have -0 or +0 (B15)
                        Vertex.Normal = FoldNegativeZero((Smooth ? *Smooth : GetFaceNormal(&Triangles[Triangle * 3])).GetNormalized());
                    }

                    // A material's -s and -o scale and move the coordinates, which then turn v downwards
                    if (Index.TexCoord >= 0)
                    {
                        const FUVTransform UV = MaterialID >= 0 ? UVTransforms[MaterialID] : FUVTransform();
                        const bool bMoved = UV.Scale[0] != 1.0f || UV.Scale[1] != 1.0f || UV.Offset[0] != 0.0f || UV.Offset[1] != 0.0f;
                        float      U      = static_cast<float>(Model.TexCoords[Index.TexCoord * 3]);
                        float      V      = static_cast<float>(Model.TexCoords[Index.TexCoord * 3 + 1]);
                        U = bMoved ? U * UV.Scale[0] + UV.Offset[0] : U;
                        V = bMoved ? V * UV.Scale[1] + UV.Offset[1] : V;
                        Vertex.TexCoord = FVector2(U, 1.0f - V);
                    }

                    MeshData.Indices.Add(Welder.Weld(MeshData.Vertices, Vertex));
                }
            }

            SubMesh.VertexCount = MeshData.Vertices.Size() - SubMesh.BaseVertex;
            SubMesh.IndexCount  = MeshData.Indices.Size() - SubMesh.StartIndex;
            MeshData.SubMeshes.Add(SubMesh);
        }

        // Mirrored as the flags ask, as the other importers mirror their meshes, before the tangents are made from them
        if ((Flags & EMeshImportFlags::ForceLeftHanded) != EMeshImportFlags::None)
        {
            MeshData.ReverseHandedness();
        }

        if ((Flags & EMeshImportFlags::InvertAxisX) != EMeshImportFlags::None)
        {
            MeshData.InvertAxisX();
        }

        MeshData.CalculateTangents();
        MeshData.Name = Shape.Name.IsEmpty() ? FString::Printf(TEXT("%s_%d"), *FilenameWithoutPath, ShapeIndex) : Shape.Name;
        Node.Name     = MeshData.Name;
        Node.Mesh     = Scene.Meshes.Size();
        Scene.Nodes.Add(::Move(Node));
        Scene.Meshes.Add(::Move(MeshData));
    }

    Scene.bSmoothingGroups = bGroups;
    LOG_INFO("[FOBJImporter]: Loaded Model '%s' which contains %d models and %d materials", *Filename, Scene.Meshes.Size(), Scene.Materials.Size());
    OutScene = ::Move(Scene);
    return true;
}

bool FOBJImporter::MatchExtenstion(const FStringView& FileName)
{
    return FileName.EndsWith(TEXT(".obj"), EStringCaseType::NoCase);
}
