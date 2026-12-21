#include "SourceFormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Math/Math.h>
#include <Core/Platform/PlatformFile.h>
#include <SourceFormats/OBJ.h>

#include "TestCommon/TestMacros.h"

#include <cstring>

static bool ReadOBJ(const char* Text, FOBJModel& OutModel, FString& OutError)
{
    return OBJ::Read(Text, static_cast<int64>(std::strlen(Text)), OutModel, OutError);
}

static bool ReadMTL(const char* Text, TArray<FOBJMaterial>& OutMaterials, TArray<FString>& OutWarnings)
{
    FString Error;
    return OBJ::ReadMaterials(Text, static_cast<int64>(std::strlen(Text)), OutMaterials, OutWarnings, Error);
}

static bool OBJRefusesWith(const char* Text, const CHAR_T* Expected)
{
    FOBJModel Model;
    FString   Error;
    return !ReadOBJ(Text, Model, Error) && Error.Contains(Expected);
}

static bool MTLRefusesWith(const char* Text, const CHAR_T* Expected)
{
    TArray<FOBJMaterial> Materials;
    TArray<FString>      Warnings;
    FString              Error;
    return !OBJ::ReadMaterials(Text, static_cast<int64>(std::strlen(Text)), Materials, Warnings, Error) && Error.Contains(Expected);
}

static bool HasOBJWarning(const TArray<FString>& Warnings, const CHAR_T* Text)
{
    for (const FString& Warning : Warnings)
    {
        if (Warning.Contains(Text))
        {
            return true;
        }
    }

    return false;
}

static bool IsCorner(const FOBJCorner& Corner, int32 Position, int32 TexCoord, int32 Normal)
{
    return Corner.Position == Position && Corner.TexCoord == TexCoord && Corner.Normal == Normal;
}

bool OBJ_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Vertices, texture coordinates, normals and parameter vertices are read with their optional parts, numbers in every form"));
    {
        FOBJModel Model;
        FString   Error;
        TEST_EXPECT(ReadOBJ("v 1 2 3\nv +1.5 .5 5.\nv 1e3 -0 2.5E-1\nvt 0.25\nvt 0.5 0.75\nvt 1 2 3\nvn 0 0 1\nvp 0.5 0.25\n", Model, Error));
        TEST_EXPECT(Model.Positions.Size() == 9 && Model.Positions[3] == 1.5 && Model.Positions[4] == 0.5 && Model.Positions[5] == 5.0 && Model.Positions[6] == 1000.0);
        TEST_EXPECT(Model.Positions.Size() == 9 && Model.Positions[8] == 0.25 && Model.Weights.IsEmpty() && Model.Colors.IsEmpty());
        TEST_EXPECT(Model.TexCoords.Size() == 9 && Model.TexCoords[0] == 0.25 && Model.TexCoords[1] == 0.0 && Model.TexCoords[4] == 0.75 && Model.TexCoords[8] == 3.0);
        TEST_EXPECT(Model.Normals.Size() == 3 && Model.Normals[2] == 1.0 && Model.ParameterVertices.Size() == 3 && Model.ParameterVertices[1] == 0.25);
    }

    TEST_SECTION(TEXT("A vertex's fourth number is its weight, three more its colour and four more its colour and alpha; the vertices before the first give the defaults"));
    {
        FOBJModel Model;
        FString   Error;
        TEST_EXPECT(ReadOBJ("v 0 0 0 0.5 0.25 0.125\nv 1 0 0\nv 0 1 0 2\nv 0 0 1 0.1 0.2 0.3 0.4\n", Model, Error));
        TEST_EXPECT(Model.Colors.Size() == 16 && Model.Colors[0] == 0.5f && Model.Colors[1] == 0.25f && Model.Colors[2] == 0.125f && Model.Colors[3] == 1.0f);
        TEST_EXPECT(Model.Colors.Size() == 16 && Model.Colors[4] == 1.0f && Model.Colors[8] == 1.0f && Model.Colors[12] == 0.1f && Model.Colors[15] == 0.4f);
        TEST_EXPECT(Model.Weights.Size() == 4 && Model.Weights[0] == 1.0 && Model.Weights[1] == 1.0 && Model.Weights[2] == 2.0 && Model.Weights[3] == 1.0);
        TEST_EXPECT(OBJRefusesWith("v 1 2\n", TEXT("line 1: 'v' needs x, y and z")) && OBJRefusesWith("v 1 2 3 4 5\n", TEXT("'v' needs")));
        TEST_EXPECT(OBJRefusesWith("v 1 2 x\n", TEXT("'v' needs")) && OBJRefusesWith("vn 0 1\n", TEXT("'vn' needs three numbers")));
    }

    TEST_SECTION(TEXT("A face's corners in every index form, counted from 1 or back from the last read, and faces may name what comes after them"));
    {
        FOBJModel Model;
        FString   Error;
        TEST_EXPECT(ReadOBJ("v 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvn 0 0 1\nf 1 2 3\nf 1/1 2/2 3/1\nf 1//1 2//1 3//1\nf -3/-2/-1 -2/-1/-1 -1/-2/-1\nf 1 2 4\nv 1 1 0\n", Model, Error));
        TEST_EXPECT(Model.Faces.Size() == 5 && Model.Corners.Size() == 15);
        TEST_EXPECT(Model.Corners.Size() == 15 && IsCorner(Model.Corners[0], 0, -1, -1) && IsCorner(Model.Corners[4], 1, 1, -1) && IsCorner(Model.Corners[6], 0, -1, 0));
        TEST_EXPECT(Model.Corners.Size() == 15 && IsCorner(Model.Corners[9], 0, 0, 0) && IsCorner(Model.Corners[10], 1, 1, 0) && IsCorner(Model.Corners[11], 2, 0, 0));
        TEST_EXPECT(Model.Corners.Size() == 15 && IsCorner(Model.Corners[14], 3, -1, -1));

        // An index of 0, one back past the first, one past what the file ends with and a fourth part aren't corners
        TEST_EXPECT(OBJRefusesWith("v 0 0 0\nf 1 0 1\n", TEXT("line 2: '0' isn't a corner")));
        TEST_EXPECT(OBJRefusesWith("v 0 0 0\nf 1 -2 1\n", TEXT("'-2' isn't a corner")));
        TEST_EXPECT(OBJRefusesWith("v 0 0 0\nf 1 1 2\n", TEXT("a face names position 2, past the file's 1")));
        TEST_EXPECT(OBJRefusesWith("v 0 0 0\nvt 0 0\nf 1/2 1/1 1/1\n", TEXT("texture coordinate 2, past the file's 1")));
        TEST_EXPECT(OBJRefusesWith("v 0 0 0\nf 1//3 1 1\n", TEXT("normal 3, past the file's 0")));
        TEST_EXPECT(OBJRefusesWith("v 0 0 0\nf 1/1/1/1 1 1\n", TEXT("'1/1/1/1' isn't a corner")));
        TEST_EXPECT(OBJRefusesWith("v 0 0 0\nf a 1 1\n", TEXT("'a' isn't a corner")));
    }

    TEST_SECTION(TEXT("Each o or g starts a shape, faces before either form one of no name, and the material and smoothing group in force go with each face"));
    {
        FOBJModel Model;
        FString   Error;
        TEST_EXPECT(ReadOBJ("mtllib my lib.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\no  Chair  \ns 4\nusemtl Wood Oak\nf 1 2 3\ng left right\nusemtl Metal\ns off\nf 1 2 3\ng left right\nf 1 2 3\ng empty\no Table\nusemtl Wood Oak\ns 2\nf 1 2 3\n", Model, Error));
        TEST_EXPECT(Model.Shapes.Size() == 5 && Model.Faces.Size() == 5);
        TEST_EXPECT(Model.Shapes.Size() == 5 && Model.Shapes[0].Name.IsEmpty() && Model.Shapes[1].Name == TEXT("Chair") && Model.Shapes[2].Name == TEXT("left right"));
        TEST_EXPECT(Model.Shapes.Size() == 5 && Model.Shapes[3].Name == TEXT("left right") && Model.Shapes[4].Name == TEXT("Table") && Model.Shapes[4].FirstFace == 4 && Model.Shapes[4].NumFaces == 1);
        TEST_EXPECT(Model.MaterialNames.Size() == 2 && Model.MaterialNames[0] == TEXT("Wood Oak") && Model.MaterialNames[1] == TEXT("Metal"));
        TEST_EXPECT(Model.Faces.Size() == 5 && Model.Faces[0].Material == -1 && Model.Faces[1].Material == 0 && Model.Faces[2].Material == 1 && Model.Faces[4].Material == 0);
        TEST_EXPECT(Model.Faces.Size() == 5 && Model.Faces[0].SmoothingGroup == 0 && Model.Faces[1].SmoothingGroup == 4 && Model.Faces[2].SmoothingGroup == 0 && Model.Faces[4].SmoothingGroup == 2);
        TEST_EXPECT(Model.MaterialLibraries.Size() == 1 && Model.MaterialLibraries[0] == TEXT("my lib.mtl"));
        TEST_EXPECT(OBJRefusesWith("s on\n", TEXT("'s on' isn't a smoothing group")));
    }

    TEST_SECTION(TEXT("Comments, continued lines, every line ending and a byte order mark are read; lines, points, short faces and free-form statements are counted, and unknown statements listed"));
    {
        FOBJModel Model;
        FString   Error;
        const char Text[] = "\xEF\xBB\xBF# a comment\r\nv 0 0 0 # its end\rv 1 0 0\nv 0 1 \\\n 0\r\nv 1 1 0\nf 1 2 \\\r\n 4 3\nl 1 2\np 1\nf 1 2\ncstype bezier\ndeg 3\nmg 1\nzz 1\nqq\nzz 2\n";
        TEST_EXPECT(ReadOBJ(Text, Model, Error));
        TEST_EXPECT(Model.Positions.Size() == 12 && Model.Positions[7] == 1.0 && Model.Positions[8] == 0.0);
        TEST_EXPECT(Model.Faces.Size() == 1 && Model.Faces[0].NumCorners == 4 && Model.Corners.Size() == 4 && Model.Corners[3].Position == 2);
        TEST_EXPECT(Model.NumLines == 1 && Model.NumPoints == 1 && Model.NumShortFaces == 1 && Model.NumFreeForm == 2);
        TEST_EXPECT(HasOBJWarning(Model.Warnings, TEXT("statements that aren't OBJ's are left out: zz, qq")) && Model.Warnings.Size() == 1);

        // A # inside a token isn't a comment, and the line of an error counts continued lines
        FOBJModel Named;
        TEST_EXPECT(ReadOBJ("usemtl a#1\n", Named, Error) && Named.MaterialNames.Size() == 1 && Named.MaterialNames[0] == TEXT("a#1"));
        TEST_EXPECT(OBJRefusesWith("v 0 0 \\\n0\nv 1\n", TEXT("line 3:")));
    }

    TEST_SECTION(TEXT("An MTL file's colours, scalars and the PBR extension, a single number being grey, XYZ converted, and d -halo"));
    {
        TArray<FOBJMaterial> Materials;
        TArray<FString>      Warnings;
        TEST_EXPECT(ReadMTL("Ns 5\nnewmtl  Painted Wood \nKa 0.5\nKd 0.1 0.2 0.3\nKs xyz 0.95047 1 1.08883\nKe 1 2 3\nTf 0.9 0.8 0.7\nNs 250\nNi 1.45\nd -halo 0.75\nTr 0.1\n"
                            "illum 2\nsharpness 60\nPr 0.4\nPm 0.9\nPs 0.2\nPc 0.3\nPcr 0.05\naniso 0.5\nanisor 0.25\nKd spectral blue.rfl\nfoo 1\nnewmtl Empty\n", Materials, Warnings));
        TEST_EXPECT(Materials.Size() == 2 && Materials[0].Name == TEXT("Painted Wood") && Materials[1].Name == TEXT("Empty"));
        if (Materials.Size() != 2)
        {
            TEST_END();
        }

        const FOBJMaterial& Wood = Materials[0];
        TEST_EXPECT(Wood.Ambient.HasValue() && Wood.Ambient.GetValue().Red == 0.5 && Wood.Ambient.GetValue().Green == 0.5 && Wood.Ambient.GetValue().Blue == 0.5);
        TEST_EXPECT(Wood.Diffuse.HasValue() && Wood.Diffuse.GetValue().Green == 0.2 && Wood.Emissive.HasValue() && Wood.Emissive.GetValue().Blue == 3.0);
        TEST_EXPECT(Wood.Specular.HasValue() && Math::Abs(Wood.Specular.GetValue().Red - 1.0) < 1.0e-3 && Math::Abs(Wood.Specular.GetValue().Green - 1.0) < 1.0e-3 &&
                    Math::Abs(Wood.Specular.GetValue().Blue - 1.0) < 1.0e-3);
        TEST_EXPECT(Wood.TransmissionFilter.HasValue() && Wood.TransmissionFilter.GetValue().Blue == 0.7 && Wood.SpecularExponent.GetValueOrDefault(0.0) == 250.0);
        TEST_EXPECT(Wood.IndexOfRefraction.GetValueOrDefault(0.0) == 1.45 && Wood.Dissolve.GetValueOrDefault(0.0) == 0.75 && Wood.bDissolveHalo && Wood.Transparency.GetValueOrDefault(0.0) == 0.1);
        TEST_EXPECT(Wood.Illumination.GetValueOrDefault(0) == 2 && Wood.Sharpness.GetValueOrDefault(0.0) == 60.0 && Wood.Roughness.GetValueOrDefault(0.0) == 0.4 && Wood.Metallic.GetValueOrDefault(0.0) == 0.9);
        TEST_EXPECT(Wood.Sheen.GetValueOrDefault(0.0) == 0.2 && Wood.ClearcoatThickness.GetValueOrDefault(0.0) == 0.3 && Wood.ClearcoatRoughness.GetValueOrDefault(0.0) == 0.05);
        TEST_EXPECT(Wood.Anisotropy.GetValueOrDefault(0.0) == 0.5 && Wood.AnisotropyRotation.GetValueOrDefault(0.0) == 0.25 && !Materials[1].Diffuse.HasValue() && !Materials[1].Dissolve.HasValue());
        TEST_EXPECT(HasOBJWarning(Warnings, TEXT("1 statements come before the first newmtl")) && HasOBJWarning(Warnings, TEXT("statements that aren't MTL's are left out: foo")));
        TEST_EXPECT(HasOBJWarning(Warnings, TEXT("'Kd spectral' gives a colour by a spectral curve")));

        TEST_EXPECT(MTLRefusesWith("newmtl a\nKd 1 2\n", TEXT("line 2: 'Kd' needs one or three numbers")));
        TEST_EXPECT(MTLRefusesWith("newmtl a\nNs\n", TEXT("'Ns' needs a number")));
    }

    TEST_SECTION(TEXT("Every map statement with every option, its file the rest of the statement with its spaces, and map_bump, map_disp, map_decal and map_refl named without map_"));
    {
        TArray<FOBJMaterial> Materials;
        TArray<FString>      Warnings;
        TEST_EXPECT(ReadMTL("newmtl m\nmap_Kd -blendu off -blendv off -cc on -clamp on -mm 0.1 0.9 -o 1 2 3 -s 2 -t 0.1 0.2 -texres 512 -boost 2.5 textures/base colour.png\n"
                            "map_Bump -bm 0.5 -imfchan l bump.png\nbump other.png\nmap_disp -imfchan r height.png\nrefl -type cube_top top.png\nrefl -type sphere -colorspace linear sky.hdr\n"
                            "norm normal.png\nmap_Pr rough.png\ndecal -o 0.5 0.5 sticker.png\nmap_d -file.png\n", Materials, Warnings));
        TEST_EXPECT(Materials.Size() == 1 && Materials[0].Maps.Size() == 10);
        if (Materials.Size() != 1 || Materials[0].Maps.Size() != 10)
        {
            TEST_END();
        }

        const FOBJMaterial&   Material = Materials[0];
        const FOBJTextureMap* Base     = Material.FindMap(TEXT("map_kd"));
        TEST_EXPECT(Base && Base->Path == TEXT("textures/base colour.png") && !Base->bBlendU && !Base->bBlendV && Base->bColorCorrection && Base->bClamp);
        TEST_EXPECT(Base && Base->Base == 0.1 && Base->Gain == 0.9 && Base->Offset[0] == 1.0 && Base->Offset[2] == 3.0 && Base->Scale[0] == 2.0 && Base->Scale[1] == 1.0);
        TEST_EXPECT(Base && Base->Turbulence[1] == 0.2 && Base->Turbulence[2] == 0.0 && Base->Resolution == 512 && Base->Boost == 2.5 && Base->Channel == 0);
        const FOBJTextureMap* Bump = Material.FindMap(TEXT("bump"));
        TEST_EXPECT(Bump && Bump->Path == TEXT("bump.png") && Bump->BumpMultiplier == 0.5 && Bump->Channel == 'l');
        TEST_EXPECT(Material.Maps[2].Statement == TEXT("bump") && Material.Maps[2].Map.Path == TEXT("other.png") && Material.FindMap(TEXT("disp")) &&
                    Material.FindMap(TEXT("disp"))->Channel == 'r');
        TEST_EXPECT(Material.Maps[4].Statement == TEXT("refl") && Material.Maps[4].Map.Type == TEXT("cube_top") && Material.Maps[5].Map.Type == TEXT("sphere") &&
                    Material.Maps[5].Map.ColorSpace == TEXT("linear"));
        TEST_EXPECT(Material.FindMap(TEXT("norm")) && Material.FindMap(TEXT("map_pr")) && Material.FindMap(TEXT("decal")) && Material.FindMap(TEXT("decal"))->Offset[1] == 0.5);
        TEST_EXPECT(Material.FindMap(TEXT("map_d")) && Material.FindMap(TEXT("map_d"))->Path == TEXT("-file.png"));

        TEST_EXPECT(MTLRefusesWith("newmtl a\nmap_Kd -clamp on\n", TEXT("'map_Kd' names no file")));
    }

    TEST_SECTION(TEXT("A file read in pieces of a few bytes reads as it does whole, its lines, line breaks and continuations split across them"));
    {
        const char Text[] = "# made here\r\nv 0 0 0\r\nv 1 0 0 \\\r\n  # never a comment\nv 0 1 0\nvt 0.5 0.25\ng first \\\n second\nf 1/1 2/1 3/1\nf -3 -2 \\\r\n-1\nusemtl last";
        const FString Path = File::MakeAbsolute(TEXT("OBJTests.Pieces.obj"));
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Path);
            TEST_EXPECT(Handle && Handle->Write(reinterpret_cast<const uint8*>(Text), static_cast<uint32>(std::strlen(Text))) == static_cast<int32>(std::strlen(Text)));
        }

        FOBJModel Whole;
        FString   Error;
        TEST_EXPECT(ReadOBJ(Text, Whole, Error) && Whole.Positions.Size() == 9 && Whole.Faces.Size() == 2 && Whole.Shapes.Size() == 1 && Whole.MaterialNames.Size() == 1);
        for (uint64 ChunkSize : { uint64(1), uint64(3), uint64(7), uint64(16), uint64(1000) })
        {
            FOBJModel Pieces;
            const bool bRead = OBJ::ReadFile(Path, Pieces, Error, ChunkSize);
            TEST_EXPECT(bRead && Pieces.Positions == Whole.Positions && Pieces.TexCoords == Whole.TexCoords && Pieces.Faces.Size() == 2 && Pieces.Corners.Size() == 6);
            TEST_EXPECT(Pieces.Shapes.Size() == 1 && Pieces.Shapes[0].Name == TEXT("first second") && Pieces.MaterialNames.Size() == 1 && Pieces.MaterialNames[0] == TEXT("last"));
        }

        // An error's line counts every line before it, across pieces
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Path);
            const char Broken[] = "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 0\n";
            TEST_EXPECT(Handle && Handle->Write(reinterpret_cast<const uint8*>(Broken), static_cast<uint32>(std::strlen(Broken))) == static_cast<int32>(std::strlen(Broken)));
        }

        FOBJModel Broken;
        TEST_EXPECT(!OBJ::ReadFile(Path, Broken, Error, 5) && Error.Contains(TEXT("line 4: '0' isn't a corner")));
        FPlatformFile::DeleteFile(*Path);
        TEST_EXPECT(!OBJ::ReadFile(Path, Broken, Error) && Error.Contains(TEXT("it can't be opened")));
    }

    TEST_SECTION(TEXT("An mtllib statement's files split at spaces, a backslash keeping the space after it"));
    {
        TArray<FString> Files;
        OBJ::SplitLibraries(TEXT("a.mtl  b.mtl\tc\\ d.mtl"), Files);
        TEST_EXPECT(Files.Size() == 3 && Files[0] == TEXT("a.mtl") && Files[1] == TEXT("b.mtl") && Files[2] == TEXT("c d.mtl"));
        OBJ::SplitLibraries(TEXT("dir\\file.mtl"), Files);
        TEST_EXPECT(Files.Size() == 1 && Files[0] == TEXT("dir\\file.mtl"));
    }

    TEST_END();
}
