#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/Optional.h"
#include "Core/Containers/String.h"

// A face's corner: its position, texture coordinate and normal, counted from 0, or -1 for those it doesn't name
struct FOBJCorner
{
    int32 Position = -1;
    int32 TexCoord = -1;
    int32 Normal   = -1;
};

// A face of three or more corners, with the material and smoothing group in force where it's read
struct FOBJFace
{
    int32 FirstCorner = 0;
    int32 NumCorners  = 0;

    /** @brief The name the last usemtl gave, an index into FOBJModel::MaterialNames, or -1 before any */
    int32 Material = -1;

    /** @brief The smoothing group, 0 for off */
    uint32 SmoothingGroup = 0;
};

// The faces read after an o or g statement, or before any; each statement starts a shape, though it repeats a name
struct FOBJShape
{
    FString Name;
    int32   FirstFace = 0;
    int32   NumFaces  = 0;
};

struct FOBJModel
{
    /** @brief Each v's x, y and z */
    TArray<double> Positions;

    /** @brief Each v's weight where any v gives one, 1 for the rest; else empty */
    TArray<double> Weights;

    /** @brief Each v's red, green, blue and alpha where any v gives a colour, white for the rest; else empty */
    TArray<float> Colors;

    /** @brief Each vt's u, v and w, the missing ones 0 */
    TArray<double> TexCoords;

    /** @brief Each vn's x, y and z, as written */
    TArray<double> Normals;

    /** @brief Each vp's u, v and w, which only free-form geometry uses */
    TArray<double> ParameterVertices;

    TArray<FOBJCorner> Corners;
    TArray<FOBJFace>   Faces;
    TArray<FOBJShape>  Shapes;

    /** @brief The names usemtl gives, in the order first given */
    TArray<FString> MaterialNames;

    /** @brief Each mtllib statement's text after the keyword, which names one or more files; see OBJ::SplitLibraries */
    TArray<FString> MaterialLibraries;

    /** @brief What's read and left out: faces of fewer than three corners, l and p statements, and free-form curve and surface statements */
    int32 NumShortFaces = 0;
    int32 NumLines      = 0;
    int32 NumPoints     = 0;
    int32 NumFreeForm   = 0;

    TArray<FString> Warnings;
};

// A texture map statement's file and its options as MTL gives them, the defaults those MTL's documentation gives
struct FOBJTextureMap
{
    /** @brief The file, the rest of the statement after its options, spaces kept */
    FString Path;

    bool bBlendU          = true;
    bool bBlendV          = true;
    bool bColorCorrection = false;
    bool bClamp           = false;

    /** @brief -imfchan's channel, r, g, b, m (matte), l (luminance) or z (depth), or 0 where the statement gives none */
    CHAR_T Channel = 0;

    /** @brief -mm's base and gain */
    double Base = 0.0;
    double Gain = 1.0;

    /** @brief -o's offset, -s's scale and -t's turbulence, in u, v and w */
    double Offset[3]     = { 0.0, 0.0, 0.0 };
    double Scale[3]      = { 1.0, 1.0, 1.0 };
    double Turbulence[3] = { 0.0, 0.0, 0.0 };

    /** @brief -texres's resolution, or 0 for none */
    int32 Resolution = 0;

    /** @brief -boost's sharpness boost, 0 for none, and -bm's bump multiplier */
    double Boost          = 0.0;
    double BumpMultiplier = 1.0;

    /** @brief refl's -type, such as sphere or cube_top; and -colorspace, an extension some writers add */
    FString Type;
    FString ColorSpace;
};

// A map statement of a material: its keyword in lower case, map_bump, map_disp, map_decal and map_refl as bump, disp, decal and refl
struct FOBJMaterialMap
{
    FString        Statement;
    FOBJTextureMap Map;
};

struct FOBJColor
{
    double Red   = 0.0;
    double Green = 0.0;
    double Blue  = 0.0;
};

// A material as MTL gives it: each value present only where a statement gives it
struct FORMATOBJ_API FOBJMaterial
{
    FString Name;

    TOptional<FOBJColor> Ambient;
    TOptional<FOBJColor> Diffuse;
    TOptional<FOBJColor> Specular;
    TOptional<FOBJColor> Emissive;
    TOptional<FOBJColor> TransmissionFilter;

    TOptional<double> SpecularExponent;
    TOptional<double> Sharpness;
    TOptional<double> IndexOfRefraction;
    TOptional<double> Dissolve;
    TOptional<double> Transparency;
    TOptional<int32>  Illumination;

    /** @brief d -halo, which makes the dissolve depend on the surface's angle to the viewer */
    bool bDissolveHalo = false;

    /** @brief The PBR extension's roughness, metallic, sheen, clearcoat thickness and roughness, anisotropy and its rotation */
    TOptional<double> Roughness;
    TOptional<double> Metallic;
    TOptional<double> Sheen;
    TOptional<double> ClearcoatThickness;
    TOptional<double> ClearcoatRoughness;
    TOptional<double> Anisotropy;
    TOptional<double> AnisotropyRotation;

    /** @brief Every map statement in order; refl may repeat, a cube's faces each in one */
    TArray<FOBJMaterialMap> Maps;

    /** @return Returns the material's first map of a statement, given in lower case, or nullptr */
    NODISCARD const FOBJTextureMap* FindMap(const CHAR_T* Statement) const;
};

struct FOBJWriteOptions
{
    /** @brief A comment on the first line, such as what wrote the file, or empty for none */
    FString Comment;

    /**
     * @brief Write each number in the fewest digits that read back as the same float rather than the same double, for values that were floats
     * to begin with, whose extra digits say nothing
     */
    bool bFloats = false;
};

struct FORMATOBJ_API OBJ
{
    /**
     * @brief Read an OBJ file's polygonal geometry from its UTF-8 text in one pass: v with its optional weight or colour, vt, vn, vp, f in
     * every index form with positive and negative indices, o, g, s, usemtl and mtllib, # comments and \ line continuations. l, p and the
     * free-form curve and surface statements are read and counted, and other statements listed in one warning. A name is the rest of its
     * statement, with any # in it (see CutComment). An index of 0 or past what the file has, a statement whose numbers can't be read, or a
     * file with statements none of which are OBJ's is refused, with the line or the statements in OutError
     */
    static bool Read(const ANSICHAR* Text, int64 Size, FOBJModel& OutModel, FString& OutError);

    /** @brief Read an OBJ file as Read does, in pieces of whole lines of about ChunkSize bytes rather than all at once */
    static bool ReadFile(const FString& Filename, FOBJModel& OutModel, FString& OutError, uint64 ChunkSize = uint64(64) << 20);

    /**
     * @brief Read an MTL file's materials from its UTF-8 text: every classic statement, the PBR extension, and every map with its options.
     * Statements before the first newmtl, ones not known, and ones that can't be read, with their lines, are left out and named in
     * OutWarnings. A file with statements but without a newmtl is refused
     */
    static bool ReadMaterials(const ANSICHAR* Text, int64 Size, TArray<FOBJMaterial>& OutMaterials, TArray<FString>& OutWarnings, FString& OutError);

    /** @return Returns a name up to a # after white space, where a comment may start, for a name that isn't found as a whole */
    NODISCARD static FString CutComment(const FString& Name);

    /** @brief The file names an mtllib statement's text gives, split at white space, a backslash keeping the space after it, up to a comment */
    static void SplitLibraries(const FString& Text, TArray<FString>& OutFiles);

    /**
     * @brief Write a model as Read reads it back: every mtllib, v with its weight or colour, vt, vn and vp, then each shape as an o with its
     * faces, a usemtl and an s where they change. Numbers read back exactly; what Read only counts isn't in the model, so it isn't written.
     * Refused, with why in OutError, where OBJ can't say it: a name that doesn't read back as it is (see MakeName), a vertex with both a
     * weight and a colour, a face without a material after one with one, or faces, corners and shapes that don't fit each other
     */
    static bool Write(const FOBJModel& Model, TArray64<ANSICHAR>& OutText, FString& OutError, const FOBJWriteOptions& Options = FOBJWriteOptions());

    /** @brief Write a model to a file as Write does, a block at a time, creating the directories its path names. Nothing is written if it's refused */
    static bool WriteFile(const FString& Filename, const FOBJModel& Model, FString& OutError, const FOBJWriteOptions& Options = FOBJWriteOptions());

    /**
     * @brief Write materials as ReadMaterials reads them back: each value that's present and every map in order, with the options that aren't
     * their defaults and a bump map's multiplier always. Refused where a name, a map's statement or its file doesn't read back as it is
     */
    static bool WriteMaterials(const TArray<FOBJMaterial>& Materials, TArray64<ANSICHAR>& OutText, FString& OutError, const FOBJWriteOptions& Options = FOBJWriteOptions());

    /** @return Returns Name with _ for white space, control characters, # and a \ at its end, so it reads back whole in any reader */
    NODISCARD static FString MakeName(const FString& Name);
};
