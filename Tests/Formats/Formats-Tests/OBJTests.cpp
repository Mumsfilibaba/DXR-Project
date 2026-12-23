#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Math/Math.h>
#include <Core/Platform/PlatformFile.h>
#include <Core/Templates/Utility/BitCast.h>
#include <FormatOBJ/OBJ.h>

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

// Whether a statement of a material is left out with this warning, and the statement after it and the next material are read
static bool MTLLeavesOut(const char* Statement, const CHAR_T* Expected)
{
    const FString        Text = FString(TEXT("newmtl a\n")) + FString(Statement) + FString(TEXT("\nPr 0.25\nnewmtl b\nPm 0.5\n"));
    TArray<FOBJMaterial> Materials;
    TArray<FString>      Warnings;
    FString              Error;
    const auto           Converted = StringCast<ANSICHAR>(*Text, Text.Length());
    const bool           bRead     = OBJ::ReadMaterials(Converted.Get(), Converted.Length(), Materials, Warnings, Error);
    return bRead && Warnings.Size() == 1 && Warnings[0].StartsWith(TEXT("line 2: ")) && Warnings[0].EndsWith(TEXT(", so it's left out")) && Warnings[0].Contains(Expected) &&
           Materials.Size() == 2 && Materials[0].Roughness.GetValueOrDefault(0.0) == 0.25 && Materials[1].Metallic.GetValueOrDefault(0.0) == 0.5;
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

static bool IsSameModel(const FOBJModel& A, const FOBJModel& B)
{
    bool bSame = A.Positions == B.Positions && A.Weights == B.Weights && A.Colors == B.Colors && A.TexCoords == B.TexCoords && A.Normals == B.Normals && A.ParameterVertices == B.ParameterVertices;
    bSame = bSame && A.MaterialNames == B.MaterialNames && A.MaterialLibraries == B.MaterialLibraries;
    bSame = bSame && A.Corners.Size() == B.Corners.Size() && A.Faces.Size() == B.Faces.Size() && A.Shapes.Size() == B.Shapes.Size();
    for (int32 Index = 0; bSame && Index < A.Corners.Size(); ++Index)
    {
        bSame = IsCorner(A.Corners[Index], B.Corners[Index].Position, B.Corners[Index].TexCoord, B.Corners[Index].Normal);
    }

    for (int32 Index = 0; bSame && Index < A.Faces.Size(); ++Index)
    {
        bSame = A.Faces[Index].FirstCorner == B.Faces[Index].FirstCorner && A.Faces[Index].NumCorners == B.Faces[Index].NumCorners && A.Faces[Index].Material == B.Faces[Index].Material &&
                A.Faces[Index].SmoothingGroup == B.Faces[Index].SmoothingGroup;
    }

    for (int32 Index = 0; bSame && Index < A.Shapes.Size(); ++Index)
    {
        bSame = A.Shapes[Index].Name == B.Shapes[Index].Name && A.Shapes[Index].FirstFace == B.Shapes[Index].FirstFace && A.Shapes[Index].NumFaces == B.Shapes[Index].NumFaces;
    }

    return bSame;
}

static bool IsText(const TArray64<ANSICHAR>& Text, const char* Expected)
{
    return Text.Size() == static_cast<int64>(std::strlen(Expected)) && std::memcmp(Text.Data(), Expected, std::strlen(Expected)) == 0;
}

// A triangle whose three corners are the first three vertices
static void AddTriangle(FOBJModel& Model, int32 Material)
{
    FOBJFace& Face = Model.Faces.Emplace();
    Face.FirstCorner = Model.Corners.Size();
    Face.NumCorners  = 3;
    Face.Material    = Material;
    for (int32 Corner = 0; Corner < 3; ++Corner)
    {
        Model.Corners.Emplace().Position = Corner;
    }
}

static bool OBJCannotSay(const FOBJModel& Model, const CHAR_T* Expected)
{
    TArray64<ANSICHAR> Text;
    FString            Error;
    return !OBJ::Write(Model, Text, Error) && Text.IsEmpty() && Error.Contains(Expected);
}

static bool MTLCannotSay(const FOBJMaterialMap& Map, const CHAR_T* Expected)
{
    TArray<FOBJMaterial> Materials;
    TArray64<ANSICHAR>   Text;
    FString              Error;
    Materials.Emplace().Name = TEXT("m");
    Materials[0].Maps.Add(Map);
    return !OBJ::WriteMaterials(Materials, Text, Error) && Text.IsEmpty() && Error.Contains(TEXT("'m': ")) && Error.Contains(Expected);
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
        TEST_EXPECT(OBJRefusesWith("v 0 0 0\nf 1//0 1 1\n", TEXT("'1//0' isn't a corner")) && OBJRefusesWith("v 0 0 0\nf /1 1 1\n", TEXT("'/1' isn't a corner")));

        // An empty part is none, and fo is a face by its old name
        FOBJModel Empty;
        TEST_EXPECT(ReadOBJ("v 0 0 0\nvt 0 0\nvn 0 0 1\nf 1/ 1// 1/1/\nfo 1//1 1/1/1 1\n", Empty, Error) && Empty.Faces.Size() == 2 && Empty.Corners.Size() == 6 && Empty.Warnings.IsEmpty());
        TEST_EXPECT(Empty.Corners.Size() == 6 && IsCorner(Empty.Corners[0], 0, -1, -1) && IsCorner(Empty.Corners[1], 0, -1, -1) && IsCorner(Empty.Corners[2], 0, 0, -1));
        TEST_EXPECT(Empty.Corners.Size() == 6 && IsCorner(Empty.Corners[3], 0, -1, 0) && IsCorner(Empty.Corners[4], 0, 0, 0) && IsCorner(Empty.Corners[5], 0, -1, -1));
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

    TEST_SECTION(TEXT("A name is the rest of its statement with any # in it, as 3ds Max's materials have, and what's before a # after a space is what it may mean instead"));
    {
        FOBJModel Model;
        FString   Error;
        TEST_EXPECT(ReadOBJ("mtllib a #1.mtl  \nv 0 0 0 #1\no Box #1 # first \ns 2 # two\nusemtl Material #1\nf 1 1 1 #4\ng #Four\nusemtl Material #2\nf 1 1 1\nusemtl Material #1\nf 1 1 1\n", Model, Error));
        TEST_EXPECT(Model.MaterialNames.Size() == 2 && Model.MaterialNames[0] == TEXT("Material #1") && Model.MaterialNames[1] == TEXT("Material #2"));
        TEST_EXPECT(Model.Faces.Size() == 3 && Model.Faces[0].Material == 0 && Model.Faces[1].Material == 1 && Model.Faces[2].Material == 0 && Model.Corners.Size() == 9);
        TEST_EXPECT(Model.Shapes.Size() == 2 && Model.Shapes[0].Name == TEXT("Box #1 # first") && Model.Shapes[1].Name == TEXT("#Four") && Model.Faces.Size() == 3 && Model.Faces[0].SmoothingGroup == 2);
        TEST_EXPECT(Model.MaterialLibraries.Size() == 1 && Model.MaterialLibraries[0] == TEXT("a #1.mtl") && Model.Positions.Size() == 3 && Model.Weights.IsEmpty());

        TArray<FOBJMaterial> Materials;
        TArray<FString>      Warnings;
        TEST_EXPECT(ReadMTL("  # made by hand\nnewmtl Material #1\nKd 0.5 # grey\nmap_Kd -s 2 2 wood #2.png\nnewmtl Material #2\nPr 0.5 #1\n", Materials, Warnings) && Warnings.IsEmpty());
        TEST_EXPECT(Materials.Size() == 2 && Materials[0].Name == TEXT("Material #1") && Materials[1].Name == TEXT("Material #2") && Materials[1].Roughness.GetValueOrDefault(0.0) == 0.5);
        TEST_EXPECT(Materials.Size() == 2 && Materials[0].Diffuse.HasValue() && Materials[0].Diffuse.GetValue().Blue == 0.5 && Materials[0].Maps.Size() == 1 && Materials[0].Maps[0].Map.Path == TEXT("wood #2.png"));

        TEST_EXPECT(OBJ::CutComment(TEXT("Wood  # the door # left")) == TEXT("Wood") && OBJ::CutComment(TEXT("Wood\t#1")) == TEXT("Wood") && OBJ::CutComment(TEXT("Wood#1")) == TEXT("Wood#1"));
        TEST_EXPECT(OBJ::CutComment(TEXT("#Four")) == TEXT("#Four") && OBJ::CutComment(FString()).IsEmpty());
    }

    TEST_SECTION(TEXT("A file none of whose statements are known is refused, quickly and with a few of them named; one that has any is read, the rest counted"));
    {
        FAnsiString Words;
        for (int32 Index = 0; Index < 100000; ++Index)
        {
            const FString Word      = FString::Printf(TEXT("word%d 1\n"), Index);
            const auto    Converted = StringCast<ANSICHAR>(*Word, Word.Length());
            Words.Append(Converted.Get(), static_cast<int32>(Converted.Length()));
        }

        FOBJModel Model;
        FString   Error;
        TEST_EXPECT(!OBJ::Read(*Words, Words.Length(), Model, Error));
        TEST_EXPECT(Error == TEXT("none of its 100000 statements are OBJ's, but word0, word1, word2, word3, word4, word5, word6, word7, word8, word9, word10, word11, word12, word13, word14, word15 and 99984 others"));

        TArray<FOBJMaterial> Materials;
        TArray<FString>      Warnings;
        TEST_EXPECT(!OBJ::ReadMaterials(*Words, Words.Length(), Materials, Warnings, Error) && Error.Contains(TEXT("none of its 100000 statements is the newmtl")));

        const FAnsiString Known = Words + FAnsiString("v 0 0 0\n");
        TEST_EXPECT(OBJ::Read(*Known, Known.Length(), Model, Error) && Model.Positions.Size() == 3 && Model.Warnings.Size() == 1 && Model.Warnings[0].EndsWith(TEXT("word15 and 99984 others")));
        const FAnsiString Named = FAnsiString("newmtl a\n") + Words;
        TEST_EXPECT(OBJ::ReadMaterials(*Named, Named.Length(), Materials, Warnings, Error) && Materials.Size() == 1 && Warnings.Size() == 1 && Warnings[0].EndsWith(TEXT("word15 and 99984 others")));

        // Nothing but comments is an empty file, not a wrong one
        TEST_EXPECT(ReadOBJ("# nothing\n\n", Model, Error) && Model.Positions.IsEmpty() && ReadMTL("# nothing\n", Materials, Warnings) && Materials.IsEmpty());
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

        TEST_EXPECT(ReadMTL("newmtl a\nKt 0.1 0.2 0.3\nillum -1.5\n", Materials, Warnings) && Materials.Size() == 1 && Materials[0].TransmissionFilter.HasValue() && Materials[0].TransmissionFilter.GetValue().Green == 0.2);
        TEST_EXPECT(Materials.Size() == 1 && Materials[0].Illumination.GetValueOrDefault(0) == -1);
    }

    TEST_SECTION(TEXT("A material's statement that can't be read is left out with a warning, and the rest of the library kept"));
    {
        TEST_EXPECT(MTLLeavesOut("Kd 1 2", TEXT("'Kd' needs one or three numbers")) && MTLLeavesOut("Ns", TEXT("'Ns' needs a number")));
        TEST_EXPECT(MTLLeavesOut("map_Kd -clamp on", TEXT("'map_Kd' names no file")) && MTLLeavesOut("illum 1e20", TEXT("'illum' has no model 1e+20")));
        TEST_EXPECT(MTLLeavesOut("illum nan", TEXT("'illum' has no model")) && MTLLeavesOut("illum -2147483649", TEXT("'illum' has no model")));
        TEST_EXPECT(MTLLeavesOut("map_Kd -texres 1e20 a.png", TEXT("'map_Kd' has a -texres of 1e+20")));

        // The first of many are named, the rest counted
        FAnsiString Many("newmtl a\n");
        for (int32 Index = 0; Index < 20; ++Index)
        {
            Many.Append("Ns\n");
        }

        TArray<FOBJMaterial> Materials;
        TArray<FString>      Warnings;
        FString              Error;
        TEST_EXPECT(OBJ::ReadMaterials(*Many, Many.Length(), Materials, Warnings, Error) && Materials.Size() == 1 && Warnings.Size() == 17);
        TEST_EXPECT(Warnings.Size() == 17 && Warnings[15].StartsWith(TEXT("line 17: ")) && Warnings[16] == TEXT("4 more statements can't be read, so they're left out"));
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

        // Old Macs' files have no line feed to cut at
        FString Returns(Text);
        const auto Converted = StringCast<ANSICHAR>(*Returns, Returns.Length());
        FAnsiString Mac;
        for (int32 Index = 0; Index < static_cast<int32>(Converted.Length()); ++Index)
        {
            const ANSICHAR Character = Converted.Get()[Index];
            if (Character != '\r')
            {
                Mac.Append(Character == '\n' ? '\r' : Character);
            }
        }

        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Path);
            TEST_EXPECT(Handle && Handle->Write(reinterpret_cast<const uint8*>(*Mac), static_cast<uint32>(Mac.Length())) == Mac.Length());
        }

        for (uint64 ChunkSize : { uint64(1), uint64(7), uint64(1000) })
        {
            FOBJModel Pieces;
            TEST_EXPECT(OBJ::ReadFile(Path, Pieces, Error, ChunkSize) && IsSameModel(Pieces, Whole));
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
        OBJ::SplitLibraries(TEXT("a#1.mtl b.mtl # two of them"), Files);
        TEST_EXPECT(Files.Size() == 2 && Files[0] == TEXT("a#1.mtl") && Files[1] == TEXT("b.mtl"));
    }

    TEST_SECTION(TEXT("A model is written as its statements, and reads back as it was"));
    {
        const char Text[] = "mtllib my lib.mtl\nmtllib b.mtl\nv 0 -0 1e-05\nv 1 0.1 0\nv 0 1 1234567.125\nv 1 1 0.30000000000000004\nvt 0.5 0.25\nvt 1 2 0.5\nvt 1 2 -3\nvn 0 0 1\nvn 0.1 0.2 0.3\nvp 0.5 0.25 0\n"
                            "f 1 2 3\no Chair leg\nusemtl Wood Oak\ns 4\nf 1/1 2/2 3/1\nf 1//1 2//2 3//1 4//2\no \nusemtl Metal\ns off\nf 1/1/1 2/2/2 3/1/1\no Chair leg\nusemtl Wood Oak\nf 4 2 3\n";
        FOBJModel          Model;
        FOBJModel          Again;
        TArray64<ANSICHAR> Written;
        FString            Error;
        TEST_EXPECT(ReadOBJ(Text, Model, Error) && Model.Shapes.Size() == 4 && Model.Warnings.IsEmpty());
        TEST_EXPECT(OBJ::Write(Model, Written, Error) && OBJ::Read(Written.Data(), Written.Size(), Again, Error) && IsSameModel(Model, Again) && Again.Warnings.IsEmpty());

        TEST_EXPECT(IsText(Written, Text));

        // The comment comes first, and floats are written in their own fewest digits
        FOBJWriteOptions Options;
        Options.Comment = TEXT("Written by a test");
        Options.bFloats = true;
        FOBJModel Floats;
        Floats.Positions = { double(0.1f), double(0.33333334f), double(16777216.0f), 0.1, 0.0, 1.0 };
        TEST_EXPECT(OBJ::Write(Floats, Written, Error, Options) && IsText(Written, "# Written by a test\nv 0.1 0.33333334 16777216\nv 0.1 0 1\n"));
        TEST_EXPECT(OBJ::Write(Floats, Written, Error) && IsText(Written, "v 0.10000000149011612 0.3333333432674408 16777216\nv 0.1 0 1\n"));
    }

    TEST_SECTION(TEXT("Weights and colours are written with their vertices, alpha where it isn't 1, and a vertex has room for one of them"));
    {
        const char* const Texts[] =
        {
            "v 0 0 0 1\nv 1 0 0 2.5\n",
            "v 0 0 0 0.5 0.25 0.125\nv 1 0 0 1 1 1\nv 1 0 0 0.1 0.2 0.3 0.4\n",
            "v 0 0 0 2\nv 1 0 0 1 1 1\nv 1 0 0 0.1 0.2 0.3\nv 1 0 0 1 1 1 0.5\n",
        };

        for (const char* Text : Texts)
        {
            FOBJModel          Model;
            FOBJModel          Again;
            TArray64<ANSICHAR> Written;
            FString            Error;
            TEST_EXPECT(ReadOBJ(Text, Model, Error) && OBJ::Write(Model, Written, Error, FOBJWriteOptions{ FString(), true }) && IsText(Written, Text));
            TEST_EXPECT(OBJ::Write(Model, Written, Error) && OBJ::Read(Written.Data(), Written.Size(), Again, Error) && IsSameModel(Model, Again));
        }

        FOBJModel Both;
        Both.Positions = { 0.0, 0.0, 0.0, 1.0, 1.0, 1.0 };
        Both.Weights   = { 2.0, 2.0 };
        Both.Colors    = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.5f };
        TEST_EXPECT(OBJCannotSay(Both, TEXT("vertex 2 has a weight and a colour")));
        for (int32 Component = 0; Component < 4; ++Component)
        {
            Both.Colors = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
            Both.Colors[Component] = 0.5f;
            TEST_EXPECT(OBJCannotSay(Both, TEXT("vertex 1 has a weight and a colour")));
        }
    }

    TEST_SECTION(TEXT("Every float reads back as it was, though the reader's numbers are doubles"));
    {
        FOBJModel Model;
        uint32    Bits = 1;
        while (Model.Positions.Size() < 300000)
        {
            Bits = Bits * 1664525u + 1013904223u;
            if (((Bits >> 23) & 0xFF) != 0xFF)
            {
                Model.Positions.Add(double(BitCast<float>(Bits)));
            }
        }

        FOBJModel          Again;
        TArray64<ANSICHAR> Written;
        FString            Error;
        TEST_EXPECT(OBJ::Write(Model, Written, Error, FOBJWriteOptions{ FString(), true }) && OBJ::Read(Written.Data(), Written.Size(), Again, Error) && Again.Positions.Size() == Model.Positions.Size());
        int32 NumSame = 0;
        for (int32 Index = 0; Index < Again.Positions.Size(); ++Index)
        {
            NumSame += BitCast<uint32>(static_cast<float>(Again.Positions[Index])) == BitCast<uint32>(static_cast<float>(Model.Positions[Index])) ? 1 : 0;
        }

        TEST_EXPECT(NumSame == Model.Positions.Size());

        // A file of several blocks holds what Write gives, and directories are made for it
        const FString Folder   = File::MakeAbsolute(TEXT("OBJTests.Write"));
        const FString Filename = Folder + TEXT("/a/b.obj");
        TArray64<uint8> Bytes;
        TEST_EXPECT(Written.Size() > 2 * 1024 * 1024 && OBJ::WriteFile(Filename, Model, Error, FOBJWriteOptions{ FString(), true }));
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Filename);
            TEST_EXPECT(Handle && File::ReadFile(Handle.Get(), Bytes));
        }

        TEST_EXPECT(Bytes.Size() == Written.Size() && std::memcmp(Bytes.Data(), Written.Data(), static_cast<size_t>(Bytes.Size())) == 0);

        // One that's refused leaves the file that's there, and one that can't be opened says so
        Model.Positions.Add(1.0);
        TEST_EXPECT(!OBJ::WriteFile(Filename, Model, Error) && Error.Contains(TEXT("aren't whole")));
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Filename);
            TEST_EXPECT(Handle && Handle->Size() == Written.Size());
        }

        TEST_EXPECT(!OBJ::WriteFile(Folder + TEXT("/a"), FOBJModel(), Error) && Error.Contains(TEXT("couldn't be written")));
        File::DeleteDirectoryTree(Folder);
    }

    TEST_SECTION(TEXT("A model OBJ can't say is refused: names that don't read back, faces that don't fit, and none for a material after one"));
    {
        FOBJModel Model;
        Model.Positions     = { 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0, 0.0 };
        Model.MaterialNames = { FString(TEXT("a")) };
        AddTriangle(Model, 0);
        AddTriangle(Model, 0);
        TArray64<ANSICHAR> Text;
        FString            Error;
        TEST_EXPECT(OBJ::Write(Model, Text, Error) && IsText(Text, "v 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl a\nf 1 2 3\nf 1 2 3\n"));

        for (const CHAR_T* Name : { TEXT(" a"), TEXT("a "), TEXT("a #b"), TEXT("#a"), TEXT("a\nb"), TEXT("a\rb"), TEXT("a\\"), TEXT("a\n") })
        {
            FOBJModel Named = Model;
            Named.MaterialNames[0] = Name;
            TEST_EXPECT(OBJCannotSay(Named, TEXT("isn't a name that would read back")));
            Named = Model;
            Named.MaterialLibraries.Add(Name);
            TEST_EXPECT(OBJCannotSay(Named, TEXT("isn't a name that would read back")));
            Named = Model;
            FOBJShape Shape;
            Shape.Name     = Name;
            Shape.NumFaces = 2;
            Named.Shapes.Add(Shape);
            TEST_EXPECT(OBJCannotSay(Named, TEXT("isn't a name that would read back")));
            TEST_EXPECT(!OBJ::Write(Model, Text, Error, FOBJWriteOptions{ FString(Name), false }) && Error.Contains(TEXT("isn't a name that would read back")));

            // MakeName makes each one that reads back
            Named = Model;
            Named.MaterialNames[0] = OBJ::MakeName(Name);
            FOBJModel Again;
            TEST_EXPECT(OBJ::Write(Named, Text, Error) && OBJ::Read(Text.Data(), Text.Size(), Again, Error) && Again.MaterialNames == Named.MaterialNames);
        }

        TEST_EXPECT(OBJ::MakeName(TEXT("Cube #1\t(\xC3\xA5\\b)\\")) == TEXT("Cube__1_(\xC3\xA5\\b)_") && OBJ::MakeName(FString()).IsEmpty());

        FOBJModel Broken = Model;
        Broken.Faces[1].Material = -1;
        TEST_EXPECT(OBJCannotSay(Broken, TEXT("face 2 has no material after one that has")));
        Broken.Faces[1].Material = 1;
        TEST_EXPECT(OBJCannotSay(Broken, TEXT("face 2 has a material without a name")));
        Broken = Model;
        Broken.Faces[1].NumCorners = 2;
        TEST_EXPECT(OBJCannotSay(Broken, TEXT("face 2 doesn't have three corners")));
        Broken.Faces[1].NumCorners = 4;
        TEST_EXPECT(OBJCannotSay(Broken, TEXT("face 2 doesn't have three corners")));
        for (int32 Part = 0; Part < 4; ++Part)
        {
            Broken = Model;
            FOBJCorner& Corner = Broken.Corners[4];
            Corner.Position = Part == 0 ? 3 : Part == 1 ? -1 : 1;
            Corner.TexCoord = Part == 2 ? 0 : -1;
            Corner.Normal   = Part == 3 ? 0 : -1;
            TEST_EXPECT(OBJCannotSay(Broken, TEXT("face 2 names a vertex, texture coordinate or normal")));
        }

        // Shapes hold the faces in order, all of them, though one may hold none
        FOBJShape Shape;
        Shape.Name     = TEXT("s");
        Shape.NumFaces = 1;
        Broken = Model;
        Broken.Shapes = { Shape };
        TEST_EXPECT(OBJCannotSay(Broken, TEXT("1 of its faces are in no shape")));
        Broken.Shapes.Add(Shape);
        TEST_EXPECT(OBJCannotSay(Broken, TEXT("shape 2 doesn't hold the faces after")));
        Broken.Shapes[1].FirstFace = 1;
        Broken.Shapes[1].NumFaces  = 2;
        TEST_EXPECT(OBJCannotSay(Broken, TEXT("shape 2 doesn't hold the faces after")));
        Broken.Shapes[1].NumFaces  = 0;
        Broken.Shapes.Add(Shape);
        Broken.Shapes[2].FirstFace = 1;
        TEST_EXPECT(OBJ::Write(Broken, Text, Error) && IsText(Text, "v 0 0 0\nv 1 0 0\nv 0 1 0\no s\nusemtl a\nf 1 2 3\no s\no s\nf 1 2 3\n"));

        Broken = Model;
        Broken.Weights = { 1.0 };
        TEST_EXPECT(OBJCannotSay(Broken, TEXT("not one for each vertex")));
        Broken = Model;
        Broken.Colors = { 1.0f, 1.0f, 1.0f };
        TEST_EXPECT(OBJCannotSay(Broken, TEXT("not one for each vertex")));
    }

    TEST_SECTION(TEXT("Materials are written with what they give and nothing else, and read back as they were"));
    {
        const char Text[] = "# By a test\nnewmtl Painted Wood\nNs 250\nKa 0.5 0.5 0.5\nKd 0.1 0.2 0.3\nKs 1 0.9 0.8\nKe 1 2 3\nTf 0.9 0.8 0.7\nNi 1.45\nsharpness 60\nd -halo 0.75\nTr 0.1\nillum 2\n"
                            "Pr 0.4\nPm 0.9\nPs 0.2\nPc 0.3\nPcr 0.05\naniso 0.5\nanisor 0.25\n"
                            "map_Kd -blendu off -blendv off -cc on -clamp on -imfchan r -mm 0.1 0.9 -o 1 2 3 -s 2 1 1 -t 0.1 0.2 0 -texres 512 -boost 2.5 -bm 0.5 -type sphere -colorspace linear textures/base colour.png\n"
                            "map_Bump -bm 0.5 bump.png\nmap_Bump -bm 1 other.png\ndisp height.png\nmap_refl -type cube_top top.png\nmap_refl -type cube_left left.png\nnorm normal.png\n"
                            "map_Ka a\nmap_Ks a\nmap_Ke a\nmap_Ns a\nmap_Pr a\nmap_Pm a\nmap_Ps a\nmap_Pc a\nmap_Pcr a\ndecal a\nmap_d -file.png\nmap_tr a\n"
                            "\nnewmtl Empty\n\nnewmtl Clear\nd 0.5\n";
        TArray<FOBJMaterial> Materials;
        TArray<FString>      Warnings;
        TArray64<ANSICHAR>   Written;
        FString              Error;
        TEST_EXPECT(ReadMTL(Text, Materials, Warnings) && Materials.Size() == 3 && Warnings.IsEmpty());
        TEST_EXPECT(OBJ::WriteMaterials(Materials, Written, Error, FOBJWriteOptions{ FString(TEXT("By a test")), false }) && IsText(Written, Text));

        TArray<FOBJMaterial> Third;
        Third.Emplace().Name = TEXT("m");
        Third[0].Roughness.Emplace(double(0.1f));
        TEST_EXPECT(OBJ::WriteMaterials(Third, Written, Error, FOBJWriteOptions{ FString(), true }) && IsText(Written, "newmtl m\nPr 0.1\n"));
        TEST_EXPECT(OBJ::WriteMaterials(Third, Written, Error) && IsText(Written, "newmtl m\nPr 0.10000000149011612\n"));
        Third[0].Name = TEXT("m #1");
        TEST_EXPECT(!OBJ::WriteMaterials(Third, Written, Error) && Error.Contains(TEXT("'m #1' isn't a name that would read back")) && Written.IsEmpty());
    }

    TEST_SECTION(TEXT("A map that doesn't read back is refused: its statement, its words and its file, whose name can't be an option"));
    {
        FOBJMaterialMap Map;
        Map.Map.Path = TEXT("a.png");
        for (const CHAR_T* Statement : { TEXT(""), TEXT("map_"), TEXT("kd"), TEXT("map_a b") })
        {
            Map.Statement = Statement;
            TEST_EXPECT(MTLCannotSay(Map, TEXT("isn't a map's statement")));
        }

        Map.Statement = TEXT("map_kd");
        for (const CHAR_T* Path : { TEXT(""), TEXT("-s"), TEXT("-Clamp on.png"), TEXT("a #1.png"), TEXT(" a.png"), TEXT("a\\") })
        {
            Map.Map.Path = Path;
            TEST_EXPECT(MTLCannotSay(Map, TEXT("isn't a file that would read back")));
        }

        Map.Map.Path = TEXT("a.png");
        Map.Map.Type = TEXT("cube top");
        TEST_EXPECT(MTLCannotSay(Map, TEXT("are a word each")));
        Map.Map.Type.Clear();
        Map.Map.ColorSpace = TEXT("#linear");
        TEST_EXPECT(MTLCannotSay(Map, TEXT("are a word each")));
        Map.Map.ColorSpace.Clear();
        Map.Map.Channel = ' ';
        TEST_EXPECT(MTLCannotSay(Map, TEXT("are a word each")));
    }

    TEST_END();
}
