#include "Core/Containers/Map.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Filesystem/File.h"
#include "Core/Filesystem/FileBlockReader.h"
#include "Core/Math/Math.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Templates/Utility/NonCopyable.h"
#include "FormatOBJ/OBJ.h"

#include <charconv>
#include <cstring>
#include <limits>

// After Wavefront's OBJ and MTL documentation, as Advanced Visualizer 4.2 gives them, and the PBR extension Exocortex and Clara.io added

// Free-form geometry's statements, read and counted but not made into geometry
static constexpr const ANSICHAR* FREE_FORM_STATEMENTS[] =
{
    "cstype", "deg", "bmat", "step", "curv", "curv2", "surf", "parm", "trim", "hole", "scrv", "sp", "end", "con",
};

// Statements that say how to render or merge what's read, which the import has no use for and leaves out without a warning
static constexpr const ANSICHAR* IGNORED_STATEMENTS[] =
{
    "mg", "usemap", "maplib", "lod", "shadow_obj", "trace_obj", "ctech", "stech", "bevel", "c_interp", "d_interp",
};

// The options a map statement's file comes after, so a file whose name starts with one reads as it
static constexpr const ANSICHAR* MAP_OPTIONS[] =
{
    "-blendu", "-blendv", "-cc", "-clamp", "-bm", "-boost", "-mm", "-o", "-s", "-t", "-texres", "-imfchan", "-type", "-colorspace",
};

// A map's statement as Wavefront and the readers that mind the case spell it
struct FMapKeyword
{
    const CHAR_T*   Statement;
    const ANSICHAR* Keyword;
};

static constexpr FMapKeyword MAP_KEYWORDS[] =
{
    { TEXT("map_ka"), "map_Ka" }, { TEXT("map_kd"), "map_Kd" }, { TEXT("map_ks"), "map_Ks" }, { TEXT("map_ke"), "map_Ke" }, { TEXT("map_ns"), "map_Ns" },
    { TEXT("map_pr"), "map_Pr" }, { TEXT("map_pm"), "map_Pm" }, { TEXT("map_ps"), "map_Ps" }, { TEXT("map_pc"), "map_Pc" }, { TEXT("map_pcr"), "map_Pcr" },
    { TEXT("bump"), "map_Bump" }, { TEXT("refl"), "map_refl" }, { TEXT("disp"), "disp" }, { TEXT("decal"), "decal" }, { TEXT("norm"), "norm" },
};

// How much text WriteFile gathers before it writes it
static constexpr int64 WRITTEN_BLOCK_SIZE = 1024 * 1024;

// How many unknown statements, and how many an MTL file has wrong, are named in warnings before the rest are counted
static constexpr int32 MAX_NAMED_STATEMENTS = 16;

// CIE XYZ to linear sRGB, D65, for a colour MTL gives as Kd xyz
static constexpr double XYZ_TO_RGB[3][3] =
{
    {  3.2404542, -1.5371385, -0.4985314 },
    { -0.9692660,  1.8760108,  0.0415560 },
    {  0.0556434, -0.2040259,  1.0572252 },
};

static bool IsBlank(ANSICHAR Character)
{
    return Character == ' ' || Character == '\t' || Character == '\v' || Character == '\f';
}

static FString MakeString(const ANSICHAR* Begin, const ANSICHAR* End)
{
    return StringCast<CHAR_T>(Begin, static_cast<int32>(End - Begin)).ToString();
}

// The unknown statements a file has, the first few by name
class FUnknownStatements
{
public:
    void Add(const FString& Name)
    {
        ++NumStatements;
        if (Names.Contains(Name))
        {
            return;
        }

        if (Names.Size() < MAX_NAMED_STATEMENTS)
        {
            Names.Add(Name);
        }
        else
        {
            ++NumUnnamed;
        }
    }

    NODISCARD FString List() const
    {
        FString Result;
        for (int32 Index = 0; Index < Names.Size(); ++Index)
        {
            Result += FString::Printf(TEXT("%s%s"), Index > 0 ? TEXT(", ") : TEXT(""), *Names[Index]);
        }

        return NumUnnamed > 0 ? Result + FString::Printf(TEXT(" and %lld others"), NumUnnamed) : Result;
    }

    NODISCARD int64 GetNumStatements() const
    {
        return NumStatements;
    }

private:
    TArray<FString> Names;
    int64           NumStatements = 0;
    int64           NumUnnamed    = 0;
};

static bool EqualsLowerCase(const ANSICHAR* Begin, const ANSICHAR* End, const ANSICHAR* Lower)
{
    const int64 Length = static_cast<int64>(std::strlen(Lower));
    if (End - Begin != Length)
    {
        return false;
    }

    for (int64 Index = 0; Index < Length; ++Index)
    {
        const ANSICHAR Character = Begin[Index] >= 'A' && Begin[Index] <= 'Z' ? static_cast<ANSICHAR>(Begin[Index] - 'A' + 'a') : Begin[Index];
        if (Character != Lower[Index])
        {
            return false;
        }
    }

    return true;
}

// A statement's text: the keyword and the tokens after it, white space between
class FOBJStatement
{
public:
    // A whole token as a number, as strtod reads it and std::from_chars rounds it, with a + in front taken too
    static bool ParseNumber(const ANSICHAR* Begin, const ANSICHAR* Finish, double& OutValue)
    {
        if (Begin < Finish && *Begin == '+')
        {
            ++Begin;
        }

        const std::from_chars_result Result = std::from_chars(Begin, Finish, OutValue, std::chars_format::general);
        return Result.ec == std::errc() && Result.ptr == Finish;
    }

    FOBJStatement(const ANSICHAR* InBegin, const ANSICHAR* InEnd)
        : Cursor(InBegin)
        , End(InEnd)
    {
        SkipBlanks();
        if (Cursor < End && *Cursor == '#')
        {
            End = Cursor;
        }

        TrimEnd();
    }

    // Ends the statement at a # that starts a token, which begins a comment in every statement but those that name something: names have #
    // in them, as 3ds Max's "Material #1" does
    void CutComment()
    {
        for (const ANSICHAR* Character = Cursor; Character < End; ++Character)
        {
            if (*Character == '#' && IsBlank(Character[-1]))
            {
                End = Character;
                TrimEnd();
            }
        }
    }

    bool NextToken(const ANSICHAR*& OutBegin, const ANSICHAR*& OutEnd)
    {
        SkipBlanks();
        if (Cursor >= End)
        {
            return false;
        }

        OutBegin = Cursor;
        while (Cursor < End && !IsBlank(*Cursor))
        {
            ++Cursor;
        }

        OutEnd = Cursor;
        return true;
    }

    // The next token as a number; false, leaving the cursor, where it isn't one
    bool NextNumber(double& OutValue)
    {
        const ANSICHAR* Saved = Cursor;
        const ANSICHAR* Begin = nullptr;
        const ANSICHAR* Finish = nullptr;
        if (!NextToken(Begin, Finish) || !ParseNumber(Begin, Finish, OutValue))
        {
            Cursor = Saved;
            return false;
        }

        return true;
    }

    // The rest of the statement, white space around it trimmed
    void Rest(const ANSICHAR*& OutBegin, const ANSICHAR*& OutEnd)
    {
        SkipBlanks();
        OutBegin = Cursor;
        OutEnd   = End;
        Cursor   = End;
    }

    NODISCARD bool IsDone()
    {
        SkipBlanks();
        return Cursor >= End;
    }

private:
    void SkipBlanks()
    {
        while (Cursor < End && IsBlank(*Cursor))
        {
            ++Cursor;
        }
    }

    void TrimEnd()
    {
        while (End > Cursor && IsBlank(End[-1]))
        {
            --End;
        }
    }

    const ANSICHAR* Cursor;
    const ANSICHAR* End;
};

// The text's logical lines: \n, \r\n or \r ends one, and a \ at the end of a line joins the next to it, which only then is copied
class FOBJLineReader
{
public:
    FOBJLineReader(const ANSICHAR* InText, int64 InSize, int32 InLineNumber = 0)
        : Cursor(InText)
        , End(InText + InSize)
        , LineNumber(InLineNumber)
    {
        // A UTF-8 byte order mark at the start of the file is passed over
        if (InLineNumber == 0 && InSize >= 3 && static_cast<uint8>(InText[0]) == 0xEF && static_cast<uint8>(InText[1]) == 0xBB && static_cast<uint8>(InText[2]) == 0xBF)
        {
            Cursor += 3;
        }
    }

    bool Next(const ANSICHAR*& OutBegin, const ANSICHAR*& OutEnd)
    {
        if (Cursor >= End)
        {
            return false;
        }

        ++LineNumber;
        const ANSICHAR* Begin  = Cursor;
        const ANSICHAR* Finish = ReadPhysical();
        if (!EndsWithContinuation(Begin, Finish))
        {
            OutBegin = Begin;
            OutEnd   = Finish;
            return true;
        }

        Joined.Clear();
        Joined.Append(Begin, static_cast<int32>(ContinuationStart(Begin, Finish) - Begin));
        while (Cursor < End)
        {
            ++LineNumber;
            const ANSICHAR* Next      = Cursor;
            const ANSICHAR* NextEnd   = ReadPhysical();
            const bool      bContinue = EndsWithContinuation(Next, NextEnd);
            Joined.Append(' ');
            Joined.Append(Next, static_cast<int32>((bContinue ? ContinuationStart(Next, NextEnd) : NextEnd) - Next));
            if (!bContinue)
            {
                break;
            }
        }

        OutBegin = *Joined;
        OutEnd   = *Joined + Joined.Length();
        return true;
    }

    NODISCARD int32 GetLineNumber() const
    {
        return LineNumber;
    }

private:
    static const ANSICHAR* ContinuationStart(const ANSICHAR* Begin, const ANSICHAR* Finish)
    {
        while (Finish > Begin && IsBlank(Finish[-1]))
        {
            --Finish;
        }

        return Finish - 1;
    }

    static bool EndsWithContinuation(const ANSICHAR* Begin, const ANSICHAR* Finish)
    {
        while (Finish > Begin && IsBlank(Finish[-1]))
        {
            --Finish;
        }

        return Finish > Begin && Finish[-1] == '\\';
    }

    const ANSICHAR* ReadPhysical()
    {
        const ANSICHAR* Finish = Cursor;
        while (Finish < End && *Finish != '\n' && *Finish != '\r')
        {
            ++Finish;
        }

        Cursor = Finish;
        if (Cursor < End && *Cursor == '\r')
        {
            ++Cursor;
        }

        if (Cursor < End && *Cursor == '\n' && (Cursor == Finish || Cursor[-1] == '\r'))
        {
            ++Cursor;
        }

        return Finish;
    }

    const ANSICHAR* Cursor;
    const ANSICHAR* End;
    int32           LineNumber;
    FAnsiString     Joined;
};

// Reads an OBJ file's statements into a model, the indices checked against what the file has once it's all read
class FOBJModelReader
{
public:
    explicit FOBJModelReader(FOBJModel& InModel)
        : Model(InModel)
    {
    }

    // Whole lines of the file, the first piece starting it; the line numbers carry on from piece to piece
    bool Feed(const ANSICHAR* Text, int64 Size, FString& OutError)
    {
        FOBJLineReader Lines(Text, Size, LineNumber);
        const ANSICHAR* Begin = nullptr;
        const ANSICHAR* End   = nullptr;
        while (Lines.Next(Begin, End))
        {
            FOBJStatement   Statement(Begin, End);
            const ANSICHAR* Keyword    = nullptr;
            const ANSICHAR* KeywordEnd = nullptr;
            if (!Statement.NextToken(Keyword, KeywordEnd))
            {
                continue;
            }

            FString Error;
            ++NumStatements;
            if (!ReadStatement(Statement, Keyword, KeywordEnd, Error))
            {
                OutError = FString::Printf(TEXT("line %d: %s"), Lines.GetLineNumber(), *Error);
                return false;
            }
        }

        LineNumber = Lines.GetLineNumber();
        return true;
    }

    // Faces may name what comes after them, so every index is checked once the file is read
    bool Finish(FString& OutError)
    {
        if (NumStatements > 0 && Unknown.GetNumStatements() == NumStatements)
        {
            OutError = FString::Printf(TEXT("none of its %lld statements are OBJ's, but %s"), NumStatements, *Unknown.List());
            return false;
        }

        const int64 NumPositions = Model.Positions.Size() / 3;
        const int64 NumTexCoords = Model.TexCoords.Size() / 3;
        const int64 NumNormals   = Model.Normals.Size() / 3;
        if (MaxPosition >= NumPositions || MaxTexCoord >= NumTexCoords || MaxNormal >= NumNormals)
        {
            OutError = MaxPosition >= NumPositions ? FString::Printf(TEXT("a face names position %lld, past the file's %lld"), MaxPosition + 1, NumPositions)
                     : MaxTexCoord >= NumTexCoords ? FString::Printf(TEXT("a face names texture coordinate %lld, past the file's %lld"), MaxTexCoord + 1, NumTexCoords)
                     : FString::Printf(TEXT("a face names normal %lld, past the file's %lld"), MaxNormal + 1, NumNormals);
            return false;
        }

        if (Unknown.GetNumStatements() > 0)
        {
            Model.Warnings.Add(FString::Printf(TEXT("statements that aren't OBJ's are left out: %s"), *Unknown.List()));
        }

        return true;
    }

private:
    // One of a corner's indices: counted from 1, or back from the last read where it's negative; 0 is no index
    static bool ResolveIndex(const ANSICHAR* Begin, const ANSICHAR* End, int64 NumRead, int32& OutIndex)
    {
        int64 Value = 0;
        if (std::from_chars(Begin, End, Value).ptr != End || Value == 0)
        {
            return false;
        }

        const int64 Index = Value > 0 ? Value - 1 : NumRead + Value;
        if (Index < 0 || Index > 0x7FFFFFFF)
        {
            return false;
        }

        OutIndex = static_cast<int32>(Index);
        return true;
    }

    bool ReadStatement(FOBJStatement& Statement, const ANSICHAR* Keyword, const ANSICHAR* KeywordEnd, FString& OutError)
    {
        const auto Is = [&](const ANSICHAR* Wanted) { return static_cast<size_t>(KeywordEnd - Keyword) == std::strlen(Wanted) && std::memcmp(Keyword, Wanted, KeywordEnd - Keyword) == 0; };
        if (!Is("o") && !Is("g") && !Is("usemtl") && !Is("mtllib"))
        {
            Statement.CutComment();
        }

        if (Is("v"))
        {
            return ReadVertex(Statement, OutError);
        }

        if (Is("vt") || Is("vp"))
        {
            // A texture coordinate's or parameter vertex's u, with v and w 0 where they aren't given
            double Values[3] = { 0.0, 0.0, 0.0 };
            int32  Count     = 0;
            while (Count < 3 && Statement.NextNumber(Values[Count]))
            {
                ++Count;
            }

            if (Count == 0 || !Statement.IsDone())
            {
                OutError = FString::Printf(TEXT("'%s' needs one to three numbers"), *MakeString(Keyword, KeywordEnd));
                return false;
            }

            TArray<double>& Target = Is("vt") ? Model.TexCoords : Model.ParameterVertices;
            Target.Append({ Values[0], Values[1], Values[2] });
            return true;
        }

        if (Is("vn"))
        {
            double Values[3] = {};
            if (!Statement.NextNumber(Values[0]) || !Statement.NextNumber(Values[1]) || !Statement.NextNumber(Values[2]) || !Statement.IsDone())
            {
                OutError = FString(TEXT("'vn' needs three numbers"));
                return false;
            }

            Model.Normals.Append({ Values[0], Values[1], Values[2] });
            return true;
        }

        if (Is("f") || Is("fo") || Is("l") || Is("p"))
        {
            return ReadElement(Statement, Is("l") ? 'l' : Is("p") ? 'p' : 'f', OutError);
        }

        if (Is("o") || Is("g"))
        {
            // A group statement may name several groups, joined by a space; an object's name is the rest of the statement
            FString ShapeName;
            if (Is("g"))
            {
                const ANSICHAR* Begin = nullptr;
                const ANSICHAR* End   = nullptr;
                while (Statement.NextToken(Begin, End))
                {
                    ShapeName += FString::Printf(TEXT("%s%s"), ShapeName.IsEmpty() ? TEXT("") : TEXT(" "), *MakeString(Begin, End));
                }
            }
            else
            {
                const ANSICHAR* Begin = nullptr;
                const ANSICHAR* End   = nullptr;
                Statement.Rest(Begin, End);
                ShapeName = MakeString(Begin, End);
            }

            PendingShapeName = ShapeName;
            bShapeStarted    = true;
            return true;
        }

        if (Is("s"))
        {
            // off or 0 is no group; a number is its group
            const ANSICHAR* Begin = nullptr;
            const ANSICHAR* End   = nullptr;
            if (!Statement.NextToken(Begin, End))
            {
                OutError = FString(TEXT("'s' needs a group or off"));
                return false;
            }

            uint64 Group = 0;
            if (EqualsLowerCase(Begin, End, "off"))
            {
                SmoothingGroup = 0;
            }
            else if (std::from_chars(Begin, End, Group).ptr == End && Group <= 0xFFFFFFFFull)
            {
                SmoothingGroup = static_cast<uint32>(Group);
            }
            else
            {
                OutError = FString::Printf(TEXT("'s %s' isn't a smoothing group"), *MakeString(Begin, End));
                return false;
            }

            return true;
        }

        if (Is("usemtl"))
        {
            const ANSICHAR* Begin = nullptr;
            const ANSICHAR* End   = nullptr;
            Statement.Rest(Begin, End);
            const FString Material = MakeString(Begin, End);
            const int32   NumMaterials = Model.MaterialNames.Size();
            CurrentMaterial = MaterialIndices.FindOrAdd(Material, NumMaterials);
            if (CurrentMaterial == NumMaterials)
            {
                Model.MaterialNames.Add(Material);
            }

            return true;
        }

        if (Is("mtllib"))
        {
            const ANSICHAR* Begin = nullptr;
            const ANSICHAR* End   = nullptr;
            Statement.Rest(Begin, End);
            if (Begin < End)
            {
                Model.MaterialLibraries.Add(MakeString(Begin, End));
            }

            return true;
        }

        for (const ANSICHAR* FreeForm : FREE_FORM_STATEMENTS)
        {
            if (Is(FreeForm))
            {
                ++Model.NumFreeForm;
                return true;
            }
        }

        for (const ANSICHAR* Ignored : IGNORED_STATEMENTS)
        {
            if (Is(Ignored))
            {
                return true;
            }
        }

        Unknown.Add(MakeString(Keyword, KeywordEnd));
        return true;
    }

    // x, y and z; with a fourth number its weight; with three more its colour, and with four more its colour and alpha
    bool ReadVertex(FOBJStatement& Statement, FString& OutError)
    {
        double Values[7] = {};
        int32  Count     = 0;
        while (Count < 7 && Statement.NextNumber(Values[Count]))
        {
            ++Count;
        }

        if (Count < 3 || Count == 5 || !Statement.IsDone())
        {
            OutError = FString(TEXT("'v' needs x, y and z, then a weight, a colour, or a colour and alpha"));
            return false;
        }

        // The first vertex with a weight or a colour gives the ones before it the defaults
        const int32 Index = Model.Positions.Size() / 3;
        Model.Positions.Append({ Values[0], Values[1], Values[2] });
        if (Count == 4 && !bWeights)
        {
            Model.Weights.Reset(Index, 1.0);
            bWeights = true;
        }

        if (bWeights)
        {
            Model.Weights.Add(Count == 4 ? Values[3] : 1.0);
        }

        if (Count >= 6 && !bColors)
        {
            Model.Colors.Reset(Index * 4, 1.0f);
            bColors = true;
        }

        if (bColors)
        {
            const bool bColor = Count >= 6;
            Model.Colors.Append({ bColor ? static_cast<float>(Values[3]) : 1.0f, bColor ? static_cast<float>(Values[4]) : 1.0f, bColor ? static_cast<float>(Values[5]) : 1.0f,
                                  Count == 7 ? static_cast<float>(Values[6]) : 1.0f });
        }

        return true;
    }

    // A face's, line's or point's corners, each v, v/vt, v//vn or v/vt/vn, with an empty vt or vn none; lines and points are counted and left out
    bool ReadElement(FOBJStatement& Statement, ANSICHAR Kind, FString& OutError)
    {
        const int32     FirstCorner = Model.Corners.Size();
        const ANSICHAR* Begin       = nullptr;
        const ANSICHAR* End         = nullptr;
        while (Statement.NextToken(Begin, End))
        {
            const ANSICHAR* Slash  = static_cast<const ANSICHAR*>(std::memchr(Begin, '/', End - Begin));
            const ANSICHAR* Second = Slash ? static_cast<const ANSICHAR*>(std::memchr(Slash + 1, '/', End - Slash - 1)) : nullptr;
            const ANSICHAR* Third  = Second ? static_cast<const ANSICHAR*>(std::memchr(Second + 1, '/', End - Second - 1)) : nullptr;
            FOBJCorner      Corner;
            const bool bPosition = ResolveIndex(Begin, Slash ? Slash : End, Model.Positions.Size() / 3, Corner.Position);
            const bool bTexCoord = !Slash || (Second ? Slash + 1 == Second : Slash + 1 == End) ||
                                   ResolveIndex(Slash + 1, Second ? Second : End, Model.TexCoords.Size() / 3, Corner.TexCoord);
            const bool bNormal   = !Second || Second + 1 == End || ResolveIndex(Second + 1, End, Model.Normals.Size() / 3, Corner.Normal);
            if (!bPosition || !bTexCoord || !bNormal || Third)
            {
                Model.Corners.Resize(FirstCorner);
                OutError = FString::Printf(TEXT("'%s' isn't a corner: its indices must be counted from 1, or back from -1, and not 0"), *MakeString(Begin, End));
                return false;
            }

            MaxPosition = Math::Max<int64>(MaxPosition, Corner.Position);
            MaxTexCoord = Math::Max<int64>(MaxTexCoord, Corner.TexCoord);
            MaxNormal   = Math::Max<int64>(MaxNormal, Corner.Normal);
            Model.Corners.Add(Corner);
        }

        const int32 NumCorners = Model.Corners.Size() - FirstCorner;
        if (Kind != 'f' || NumCorners < 3)
        {
            Model.Corners.Resize(FirstCorner);
            Model.NumLines      += Kind == 'l' ? 1 : 0;
            Model.NumPoints     += Kind == 'p' ? 1 : 0;
            Model.NumShortFaces += Kind == 'f' ? 1 : 0;
            return true;
        }

        if (bShapeStarted || Model.Shapes.IsEmpty())
        {
            FOBJShape& Shape = Model.Shapes.Emplace();
            Shape.Name      = PendingShapeName;
            Shape.FirstFace = Model.Faces.Size();
            bShapeStarted   = false;
        }

        FOBJFace& Face = Model.Faces.Emplace();
        Face.FirstCorner    = FirstCorner;
        Face.NumCorners     = NumCorners;
        Face.Material       = CurrentMaterial;
        Face.SmoothingGroup = SmoothingGroup;
        ++Model.Shapes.Last().NumFaces;
        return true;
    }

    FOBJModel&         Model;
    int32              LineNumber = 0;
    FString            PendingShapeName;
    bool               bShapeStarted   = false;
    bool               bWeights        = false;
    bool               bColors         = false;
    int32              CurrentMaterial = -1;
    uint32             SmoothingGroup  = 0;
    int64              MaxPosition     = -1;
    int64              MaxTexCoord     = -1;
    int64              MaxNormal       = -1;
    int64              NumStatements   = 0;
    FUnknownStatements Unknown;

    TMap<FString, int32> MaterialIndices;
};

const FOBJTextureMap* FOBJMaterial::FindMap(const CHAR_T* Statement) const
{
    for (const FOBJMaterialMap& Map : Maps)
    {
        if (Map.Statement == Statement)
        {
            return &Map.Map;
        }
    }

    return nullptr;
}

// Reads an MTL file's statements into its materials
class FOBJMaterialReader
{
public:
    FOBJMaterialReader(TArray<FOBJMaterial>& InMaterials, TArray<FString>& InWarnings)
        : Materials(InMaterials)
        , Warnings(InWarnings)
    {
    }

    bool Read(const ANSICHAR* Text, int64 Size, FString& OutError)
    {
        FOBJLineReader Lines(Text, Size);
        const ANSICHAR* Begin = nullptr;
        const ANSICHAR* End   = nullptr;
        int32 NumBeforeFirst = 0;
        int32 NumUnread      = 0;
        int64 NumStatements  = 0;
        while (Lines.Next(Begin, End))
        {
            FOBJStatement   Statement(Begin, End);
            const ANSICHAR* Keyword    = nullptr;
            const ANSICHAR* KeywordEnd = nullptr;
            if (!Statement.NextToken(Keyword, KeywordEnd))
            {
                continue;
            }

            ++NumStatements;
            if (EqualsLowerCase(Keyword, KeywordEnd, "newmtl"))
            {
                const ANSICHAR* NameBegin = nullptr;
                const ANSICHAR* NameEnd   = nullptr;
                Statement.Rest(NameBegin, NameEnd);
                Materials.Emplace().Name = MakeString(NameBegin, NameEnd);
                continue;
            }

            if (Materials.IsEmpty())
            {
                ++NumBeforeFirst;
                continue;
            }

            FString Error;
            if (!ReadStatement(Materials.Last(), Statement, Keyword, KeywordEnd, Error) && ++NumUnread <= MAX_NAMED_STATEMENTS)
            {
                Warnings.Add(FString::Printf(TEXT("line %d: %s, so it's left out"), Lines.GetLineNumber(), *Error));
            }
        }

        if (NumStatements > 0 && Materials.IsEmpty())
        {
            OutError = FString::Printf(TEXT("none of its %lld statements is the newmtl that starts a material"), NumStatements);
            return false;
        }

        if (NumUnread > MAX_NAMED_STATEMENTS)
        {
            Warnings.Add(FString::Printf(TEXT("%d more statements can't be read, so they're left out"), NumUnread - MAX_NAMED_STATEMENTS));
        }

        if (NumBeforeFirst > 0)
        {
            Warnings.Add(FString::Printf(TEXT("%d statements come before the first newmtl, so they belong to no material and are left out"), NumBeforeFirst));
        }

        if (Unknown.GetNumStatements() > 0)
        {
            Warnings.Add(FString::Printf(TEXT("statements that aren't MTL's are left out: %s"), *Unknown.List()));
        }

        return true;
    }

private:
    // Up to Count numbers into Values, keeping the defaults of those left out
    static void ReadNumbers(FOBJStatement& Statement, double* Values, int32 Count)
    {
        for (int32 Index = 0; Index < Count && Statement.NextNumber(Values[Index]); ++Index)
        {
        }
    }

    // A number cut to an integer, or false for one an int32 can't hold
    static bool CutToInteger(double Value, int32& OutInteger)
    {
        if (Math::IsNaN(Value) || Value <= -2147483649.0 || Value >= 2147483648.0)
        {
            return false;
        }

        OutInteger = static_cast<int32>(Value);
        return true;
    }

    // A colour as r g b, g and b being r where they're left out, or as xyz x y z in CIE XYZ; a spectral curve isn't read
    bool ReadColor(FOBJStatement& Statement, const FString& Name, TOptional<FOBJColor>& OutColor, FString& OutError)
    {
        const ANSICHAR* Begin = nullptr;
        const ANSICHAR* End   = nullptr;
        double          Values[3] = {};
        if (Statement.NextNumber(Values[0]))
        {
            const bool bGreen = Statement.NextNumber(Values[1]);
            const bool bBlue  = bGreen && Statement.NextNumber(Values[2]);
            if (bGreen != bBlue || !Statement.IsDone())
            {
                OutError = FString::Printf(TEXT("'%s' needs one or three numbers"), *Name);
                return false;
            }

            OutColor.Emplace(FOBJColor{ Values[0], bGreen ? Values[1] : Values[0], bBlue ? Values[2] : Values[0] });
            return true;
        }

        if (!Statement.NextToken(Begin, End))
        {
            OutError = FString::Printf(TEXT("'%s' needs a colour"), *Name);
            return false;
        }

        if (EqualsLowerCase(Begin, End, "spectral"))
        {
            Warnings.AddUnique(FString::Printf(TEXT("'%s spectral' gives a colour by a spectral curve, which isn't read"), *Name));
            return true;
        }

        if (EqualsLowerCase(Begin, End, "xyz") && Statement.NextNumber(Values[0]))
        {
            const bool bY = Statement.NextNumber(Values[1]);
            const bool bZ = bY && Statement.NextNumber(Values[2]);
            if (bY != bZ || !Statement.IsDone())
            {
                OutError = FString::Printf(TEXT("'%s xyz' needs one or three numbers"), *Name);
                return false;
            }

            const double XYZ[3] = { Values[0], bY ? Values[1] : Values[0], bZ ? Values[2] : Values[0] };
            FOBJColor    Color;
            Color.Red   = XYZ_TO_RGB[0][0] * XYZ[0] + XYZ_TO_RGB[0][1] * XYZ[1] + XYZ_TO_RGB[0][2] * XYZ[2];
            Color.Green = XYZ_TO_RGB[1][0] * XYZ[0] + XYZ_TO_RGB[1][1] * XYZ[1] + XYZ_TO_RGB[1][2] * XYZ[2];
            Color.Blue  = XYZ_TO_RGB[2][0] * XYZ[0] + XYZ_TO_RGB[2][1] * XYZ[1] + XYZ_TO_RGB[2][2] * XYZ[2];
            OutColor.Emplace(Color);
            return true;
        }

        OutError = FString::Printf(TEXT("'%s %s' isn't a colour"), *Name, *MakeString(Begin, End));
        return false;
    }

    bool ReadNumber(FOBJStatement& Statement, const FString& Name, TOptional<double>& OutValue, FString& OutError)
    {
        double Value = 0.0;
        if (!Statement.NextNumber(Value) || !Statement.IsDone())
        {
            OutError = FString::Printf(TEXT("'%s' needs a number"), *Name);
            return false;
        }

        OutValue.Emplace(Value);
        return true;
    }

    // A map's options, each a - and its name followed by its values, then its file, the rest of the statement
    bool ReadMap(FOBJStatement& Statement, const FString& Name, FOBJTextureMap& OutMap, FString& OutError)
    {
        for (;;)
        {
            FOBJStatement   Saved = Statement;
            const ANSICHAR* Begin = nullptr;
            const ANSICHAR* End   = nullptr;
            if (!Statement.NextToken(Begin, End))
            {
                OutError = FString::Printf(TEXT("'%s' names no file"), *Name);
                return false;
            }

            const auto IsOption = [&](const ANSICHAR* Option) { return EqualsLowerCase(Begin, End, Option); };
            const auto ReadSwitch = [&](bool& OutValue)
            {
                const ANSICHAR* ValueBegin = nullptr;
                const ANSICHAR* ValueEnd   = nullptr;
                if (Statement.NextToken(ValueBegin, ValueEnd))
                {
                    OutValue = !EqualsLowerCase(ValueBegin, ValueEnd, "off");
                }
            };

            if (IsOption("-blendu"))
            {
                ReadSwitch(OutMap.bBlendU);
            }
            else if (IsOption("-blendv"))
            {
                ReadSwitch(OutMap.bBlendV);
            }
            else if (IsOption("-cc"))
            {
                ReadSwitch(OutMap.bColorCorrection);
            }
            else if (IsOption("-clamp"))
            {
                ReadSwitch(OutMap.bClamp);
            }
            else if (IsOption("-bm"))
            {
                ReadNumbers(Statement, &OutMap.BumpMultiplier, 1);
            }
            else if (IsOption("-boost"))
            {
                ReadNumbers(Statement, &OutMap.Boost, 1);
            }
            else if (IsOption("-mm"))
            {
                double Values[2] = { OutMap.Base, OutMap.Gain };
                ReadNumbers(Statement, Values, 2);
                OutMap.Base = Values[0];
                OutMap.Gain = Values[1];
            }
            else if (IsOption("-o"))
            {
                ReadNumbers(Statement, OutMap.Offset, 3);
            }
            else if (IsOption("-s"))
            {
                ReadNumbers(Statement, OutMap.Scale, 3);
            }
            else if (IsOption("-t"))
            {
                ReadNumbers(Statement, OutMap.Turbulence, 3);
            }
            else if (IsOption("-texres"))
            {
                double Resolution = 0.0;
                ReadNumbers(Statement, &Resolution, 1);
                if (!CutToInteger(Resolution, OutMap.Resolution))
                {
                    OutError = FString::Printf(TEXT("'%s' has a -texres of %g"), *Name, Resolution);
                    return false;
                }
            }
            else if (IsOption("-imfchan") || IsOption("-type") || IsOption("-colorspace"))
            {
                const ANSICHAR* ValueBegin = nullptr;
                const ANSICHAR* ValueEnd   = nullptr;
                if (Statement.NextToken(ValueBegin, ValueEnd))
                {
                    const FString Value = MakeString(ValueBegin, ValueEnd);
                    if (IsOption("-imfchan"))
                    {
                        OutMap.Channel = Value.Length() == 1 ? Value[0] : 0;
                    }
                    else if (IsOption("-type"))
                    {
                        OutMap.Type = Value;
                    }
                    else
                    {
                        OutMap.ColorSpace = Value;
                    }
                }
            }
            else
            {
                // Not an option, so the file starts here, though its name starts with a -
                Statement = Saved;
                Statement.Rest(Begin, End);
                OutMap.Path = MakeString(Begin, End);
                return true;
            }
        }
    }

    bool ReadStatement(FOBJMaterial& Material, FOBJStatement& Statement, const ANSICHAR* Keyword, const ANSICHAR* KeywordEnd, FString& OutError)
    {
        const FString Name = MakeString(Keyword, KeywordEnd);
        const auto    Is   = [&](const ANSICHAR* Wanted) { return EqualsLowerCase(Keyword, KeywordEnd, Wanted); };
        const bool    bMap = Is("bump") || Is("disp") || Is("decal") || Is("refl") || Is("norm") || (KeywordEnd - Keyword > 4 && EqualsLowerCase(Keyword, Keyword + 4, "map_"));
        if (!bMap)
        {
            Statement.CutComment();
        }

        if (Is("ka") || Is("kd") || Is("ks") || Is("ke") || Is("tf") || Is("kt"))
        {
            TOptional<FOBJColor>& Color = Is("ka") ? Material.Ambient : Is("kd") ? Material.Diffuse : Is("ks") ? Material.Specular : Is("ke") ? Material.Emissive
                                        : Material.TransmissionFilter;
            return ReadColor(Statement, Name, Color, OutError);
        }

        if (Is("d"))
        {
            // d -halo factor
            FOBJStatement   Saved = Statement;
            const ANSICHAR* Begin = nullptr;
            const ANSICHAR* End   = nullptr;
            if (Statement.NextToken(Begin, End) && EqualsLowerCase(Begin, End, "-halo"))
            {
                Material.bDissolveHalo = true;
            }
            else
            {
                Statement = Saved;
            }

            return ReadNumber(Statement, Name, Material.Dissolve, OutError);
        }

        if (Is("illum"))
        {
            TOptional<double> Model;
            if (!ReadNumber(Statement, Name, Model, OutError))
            {
                return false;
            }

            int32 Illumination = 0;
            if (!CutToInteger(Model.GetValue(), Illumination))
            {
                OutError = FString::Printf(TEXT("'illum' has no model %g"), Model.GetValue());
                return false;
            }

            Material.Illumination.Emplace(Illumination);
            return true;
        }

        struct FScalar
        {
            const ANSICHAR*    Keyword;
            TOptional<double>* Value;
        };

        const FScalar Scalars[] =
        {
            { "ns", &Material.SpecularExponent }, { "sharpness", &Material.Sharpness }, { "ni", &Material.IndexOfRefraction }, { "tr", &Material.Transparency },
            { "pr", &Material.Roughness }, { "pm", &Material.Metallic }, { "ps", &Material.Sheen }, { "pc", &Material.ClearcoatThickness },
            { "pcr", &Material.ClearcoatRoughness }, { "aniso", &Material.Anisotropy }, { "anisor", &Material.AnisotropyRotation },
        };

        for (const FScalar& Scalar : Scalars)
        {
            if (Is(Scalar.Keyword))
            {
                return ReadNumber(Statement, Name, *Scalar.Value, OutError);
            }
        }

        // map_bump, map_disp, map_decal and map_refl are their statements without map_; norm is the PBR extension's normal map
        if (bMap)
        {
            FOBJMaterialMap& Map = Material.Maps.Emplace();
            Map.Statement = Name.ToLower();
            for (const CHAR_T* Alias : { TEXT("bump"), TEXT("disp"), TEXT("decal"), TEXT("refl") })
            {
                if (Map.Statement == FString(TEXT("map_")) + Alias)
                {
                    Map.Statement = Alias;
                }
            }

            if (!ReadMap(Statement, Name, Map.Map, OutError))
            {
                Material.Maps.Pop();
                return false;
            }

            return true;
        }

        Unknown.Add(Name);
        return true;
    }

    TArray<FOBJMaterial>& Materials;
    TArray<FString>&      Warnings;
    FUnknownStatements    Unknown;
};

bool OBJ::Read(const ANSICHAR* Text, int64 Size, FOBJModel& OutModel, FString& OutError)
{
    TRACE_SCOPE(TEXT("OBJ: read"));
    OutModel = FOBJModel();
    FOBJModelReader Reader(OutModel);
    return Reader.Feed(Text, Size, OutError) && Reader.Finish(OutError);
}

// Where a piece of the file can be cut: after its last line break whose line doesn't continue onto the next, or 0 where there's none
static int64 FindLastWholeLine(const ANSICHAR* Text, int64 Size)
{
    for (int64 Cut = Size; Cut > 0;)
    {
        while (Cut > 0 && Text[Cut - 1] != '\n')
        {
            --Cut;
        }

        if (Cut == 0)
        {
            return 0;
        }

        int64 LineEnd = Cut - 1;
        while (LineEnd > 0 && (Text[LineEnd - 1] == '\r' || IsBlank(Text[LineEnd - 1])))
        {
            --LineEnd;
        }

        if (LineEnd == 0 || Text[LineEnd - 1] != '\\')
        {
            return Cut;
        }

        Cut = LineEnd - 1;
    }

    return 0;
}

bool OBJ::ReadFile(const FString& Filename, FOBJModel& OutModel, FString& OutError, uint64 ChunkSize)
{
    TRACE_SCOPE(TEXT("OBJ: read file"));
    OutModel = FOBJModel();
    FFileBlockReader File;
    if (!File.Open(Filename))
    {
        OutError = FString(TEXT("it can't be opened"));
        return false;
    }

    // Pieces of whole lines, each one's unfinished last line carried to the front of the next
    FOBJModelReader  Reader(OutModel);
    TArray64<ANSICHAR> Piece;
    int64            Carried = 0;
    for (uint64 Offset = 0; Offset < File.GetSize();)
    {
        const uint64 Count = Math::Min(Math::Max<uint64>(ChunkSize, 1), File.GetSize() - Offset);
        Piece.Resize(Carried + static_cast<int64>(Count));
        if (!File.Read(Offset, Piece.Data() + Carried, Count))
        {
            OutError = FString::Printf(TEXT("it can't be read past byte %llu"), Offset);
            return false;
        }

        Offset += Count;
        const bool  bLast = Offset >= File.GetSize();
        const int64 Cut   = bLast ? Piece.Size() : FindLastWholeLine(Piece.Data(), Piece.Size());
        if (Cut > 0 && !Reader.Feed(Piece.Data(), Cut, OutError))
        {
            return false;
        }

        Carried = Piece.Size() - Cut;
        Memory::Memmove(Piece.Data(), Piece.Data() + Cut, Carried);
    }

    return Reader.Finish(OutError);
}

bool OBJ::ReadMaterials(const ANSICHAR* Text, int64 Size, TArray<FOBJMaterial>& OutMaterials, TArray<FString>& OutWarnings, FString& OutError)
{
    TRACE_SCOPE(TEXT("OBJ: read materials"));
    OutMaterials.Clear();
    FOBJMaterialReader Reader(OutMaterials, OutWarnings);
    return Reader.Read(Text, Size, OutError);
}

FString OBJ::CutComment(const FString& Name)
{
    for (int32 Index = 1; Index < Name.Length(); ++Index)
    {
        if (Name[Index] == '#' && (Name[Index - 1] == ' ' || Name[Index - 1] == '\t'))
        {
            FString Cut = Name.SubString(0, Index);
            Cut.TrimEndInline();
            return Cut;
        }
    }

    return Name;
}

void OBJ::SplitLibraries(const FString& Text, TArray<FString>& OutFiles)
{
    OutFiles.Clear();
    const FString Statement = CutComment(Text);
    FString Current;
    for (int32 Index = 0; Index < Statement.Length(); ++Index)
    {
        const CHAR_T Character = Statement[Index];
        if (Character == '\\' && Index + 1 < Statement.Length() && (Statement[Index + 1] == ' ' || Statement[Index + 1] == '\t'))
        {
            Current += Statement[++Index];
        }
        else if (Character == ' ' || Character == '\t')
        {
            if (!Current.IsEmpty())
            {
                OutFiles.Add(::Move(Current));
                Current = FString();
            }
        }
        else
        {
            Current += Character;
        }
    }

    if (!Current.IsEmpty())
    {
        OutFiles.Add(::Move(Current));
    }
}

// Whether the text after a keyword reads back as it is, here and in readers that take a # after a space for a comment: on one line, with
// nothing they trim, join or cut
static bool ReadsBack(const FString& Text)
{
    FAnsiString Line("o ");
    const auto  Converted = StringCast<ANSICHAR>(*Text, Text.Length());
    Line.Append(Converted.Get(), static_cast<int32>(Converted.Length()));

    FOBJLineReader  Lines(*Line, Line.Length());
    const ANSICHAR* Begin = nullptr;
    const ANSICHAR* End   = nullptr;
    if (!Lines.Next(Begin, End))
    {
        return false;
    }

    FOBJStatement Statement(Begin, End);
    Statement.NextToken(Begin, End);
    Statement.CutComment();
    Statement.Rest(Begin, End);
    return MakeString(Begin, End) == Text;
}

static bool IsToken(const FString& Text)
{
    return !Text.IsEmpty() && ReadsBack(Text) && !Text.Contains(' ') && !Text.Contains('\t') && !Text.Contains('\v') && !Text.Contains('\f');
}

// Statements as text, written on to a file, where there's one, whenever there's a block of them
class FOBJTextWriter : public FNonCopyable
{
public:
    FOBJTextWriter(TArray64<ANSICHAR>& InText, IPlatformFile* InFile, bool bInFloats)
        : Text(InText)
        , File(InFile)
        , bFloats(bInFloats)
        , bFailed(false)
    {
    }

    ~FOBJTextWriter() = default;

    void Append(const ANSICHAR* String)
    {
        Text.Append(String, static_cast<int64>(std::strlen(String)));
    }

    void Append(const FString& String)
    {
        const auto Converted = StringCast<ANSICHAR>(*String, String.Length());
        Text.Append(Converted.Get(), Converted.Length());
    }

    // A space and the number in the fewest digits that read back as it
    void AppendNumber(double Value)
    {
        ANSICHAR Buffer[32];
        const std::to_chars_result Result = bFloats ? std::to_chars(Buffer, Buffer + sizeof(Buffer), static_cast<float>(Value)) : std::to_chars(Buffer, Buffer + sizeof(Buffer), Value);
        Text.Add(' ');
        Text.Append(Buffer, Result.ptr - Buffer);
    }

    void AppendInteger(int64 Value)
    {
        ANSICHAR Buffer[32];
        const std::to_chars_result Result = std::to_chars(Buffer, Buffer + sizeof(Buffer), Value);
        Text.Append(Buffer, Result.ptr - Buffer);
    }

    void EndLine()
    {
        Text.Add('\n');
        if (File && Text.Size() >= WRITTEN_BLOCK_SIZE)
        {
            Flush();
        }
    }

    bool Flush()
    {
        if (File && !Text.IsEmpty())
        {
            const uint32 Count = static_cast<uint32>(Text.Size());
            bFailed = bFailed || File->Write(reinterpret_cast<const uint8*>(Text.Data()), Count) != static_cast<int32>(Count);
            Text.Clear(false);
        }

        return !bFailed;
    }

private:
    TArray64<ANSICHAR>& Text;
    IPlatformFile*      File;
    bool                bFloats;
    bool                bFailed;
};

// The name of the first string that doesn't read back, or false where all do
static bool FindUnwritable(const TArray<FString>& Strings, FString& OutString)
{
    for (const FString& String : Strings)
    {
        if (!ReadsBack(String))
        {
            OutString = String;
            return true;
        }
    }

    return false;
}

// Whether OBJ can say all that's in a model, checked before any of it is written
static bool CheckModel(const FOBJModel& Model, const FOBJWriteOptions& Options, FString& OutError)
{
    const int32 NumPositions = Model.Positions.Size() / 3;
    const int32 NumTexCoords = Model.TexCoords.Size() / 3;
    const int32 NumNormals   = Model.Normals.Size() / 3;
    if (Model.Positions.Size() % 3 != 0 || Model.TexCoords.Size() % 3 != 0 || Model.Normals.Size() % 3 != 0 || Model.ParameterVertices.Size() % 3 != 0 ||
        (!Model.Weights.IsEmpty() && Model.Weights.Size() != NumPositions) || (!Model.Colors.IsEmpty() && Model.Colors.Size() != int64(NumPositions) * 4))
    {
        OutError = FString(TEXT("its vertices, weights, colours, texture coordinates and normals aren't whole, or not one for each vertex"));
        return false;
    }

    for (int32 Vertex = 0; Vertex < NumPositions && !Model.Weights.IsEmpty() && !Model.Colors.IsEmpty(); ++Vertex)
    {
        const float* Color = &Model.Colors[Vertex * 4];
        if (Model.Weights[Vertex] != 1.0 && (Color[0] != 1.0f || Color[1] != 1.0f || Color[2] != 1.0f || Color[3] != 1.0f))
        {
            OutError = FString::Printf(TEXT("vertex %d has a weight and a colour, and OBJ has room for one of them"), Vertex + 1);
            return false;
        }
    }

    // Names are read as the rest of their statement
    FString Name;
    bool    bUnwritable = !ReadsBack(Options.Comment);
    if (bUnwritable)
    {
        Name = Options.Comment;
    }

    bUnwritable = bUnwritable || FindUnwritable(Model.MaterialLibraries, Name) || FindUnwritable(Model.MaterialNames, Name);
    for (int32 Shape = 0; Shape < Model.Shapes.Size() && !bUnwritable; ++Shape)
    {
        bUnwritable = !ReadsBack(Model.Shapes[Shape].Name);
        Name        = Model.Shapes[Shape].Name;
    }

    if (bUnwritable)
    {
        OutError = FString::Printf(TEXT("'%s' isn't a name that would read back as it is"), *Name);
        return false;
    }

    int32 NumShapeFaces = 0;
    for (int32 Shape = 0; Shape < Model.Shapes.Size(); ++Shape)
    {
        if (Model.Shapes[Shape].FirstFace != NumShapeFaces || Model.Shapes[Shape].NumFaces < 0 || Model.Shapes[Shape].NumFaces > Model.Faces.Size() - NumShapeFaces)
        {
            OutError = FString::Printf(TEXT("shape %d doesn't hold the faces after the shape before it"), Shape + 1);
            return false;
        }

        NumShapeFaces += Model.Shapes[Shape].NumFaces;
    }

    if (!Model.Shapes.IsEmpty() && NumShapeFaces != Model.Faces.Size())
    {
        OutError = FString::Printf(TEXT("%d of its faces are in no shape"), Model.Faces.Size() - NumShapeFaces);
        return false;
    }

    int32 Material = -1;
    for (int32 Index = 0; Index < Model.Faces.Size(); ++Index)
    {
        const FOBJFace& Face = Model.Faces[Index];
        if (Face.NumCorners < 3 || Face.FirstCorner < 0 || Face.FirstCorner > Model.Corners.Size() - Face.NumCorners)
        {
            OutError = FString::Printf(TEXT("face %d doesn't have three corners or more"), Index + 1);
            return false;
        }

        for (int32 Corner = Face.FirstCorner; Corner < Face.FirstCorner + Face.NumCorners; ++Corner)
        {
            const FOBJCorner& Indices = Model.Corners[Corner];
            if (Indices.Position < 0 || Indices.Position >= NumPositions || Indices.TexCoord < -1 || Indices.TexCoord >= NumTexCoords || Indices.Normal < -1 || Indices.Normal >= NumNormals)
            {
                OutError = FString::Printf(TEXT("face %d names a vertex, texture coordinate or normal the model doesn't have"), Index + 1);
                return false;
            }
        }

        if (Face.Material >= Model.MaterialNames.Size() || (Face.Material < 0 && Material >= 0))
        {
            OutError = Face.Material < 0 ? FString::Printf(TEXT("face %d has no material after one that has, which OBJ can't say"), Index + 1)
                                         : FString::Printf(TEXT("face %d has a material without a name"), Index + 1);
            return false;
        }

        Material = Face.Material;
    }

    return true;
}

static void WriteModel(const FOBJModel& Model, const FOBJWriteOptions& Options, FOBJTextWriter& Output)
{
    if (!Options.Comment.IsEmpty())
    {
        Output.Append("# ");
        Output.Append(Options.Comment);
        Output.EndLine();
    }

    for (const FString& Library : Model.MaterialLibraries)
    {
        Output.Append("mtllib ");
        Output.Append(Library);
        Output.EndLine();
    }

    // A vertex has room for a weight or a colour; where the model has both, one that's neither gives its white, so the model has colours
    for (int32 Vertex = 0; Vertex < Model.Positions.Size() / 3; ++Vertex)
    {
        Output.Append("v");
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Output.AppendNumber(Model.Positions[Vertex * 3 + Axis]);
        }

        if (!Model.Weights.IsEmpty() && (Model.Colors.IsEmpty() || Model.Weights[Vertex] != 1.0))
        {
            Output.AppendNumber(Model.Weights[Vertex]);
        }
        else if (!Model.Colors.IsEmpty())
        {
            const int32 NumChannels = Model.Colors[Vertex * 4 + 3] != 1.0f ? 4 : 3;
            for (int32 Channel = 0; Channel < NumChannels; ++Channel)
            {
                Output.AppendNumber(Model.Colors[Vertex * 4 + Channel]);
            }
        }

        Output.EndLine();
    }

    for (int32 TexCoord = 0; TexCoord < Model.TexCoords.Size(); TexCoord += 3)
    {
        Output.Append("vt");
        Output.AppendNumber(Model.TexCoords[TexCoord]);
        Output.AppendNumber(Model.TexCoords[TexCoord + 1]);
        if (Model.TexCoords[TexCoord + 2] != 0.0)
        {
            Output.AppendNumber(Model.TexCoords[TexCoord + 2]);
        }

        Output.EndLine();
    }

    const auto WriteTriples = [&Output](const ANSICHAR* Keyword, const TArray<double>& Values)
    {
        for (int32 Value = 0; Value < Values.Size(); Value += 3)
        {
            Output.Append(Keyword);
            Output.AppendNumber(Values[Value]);
            Output.AppendNumber(Values[Value + 1]);
            Output.AppendNumber(Values[Value + 2]);
            Output.EndLine();
        }
    };

    WriteTriples("vn", Model.Normals);
    WriteTriples("vp", Model.ParameterVertices);

    int32  Material       = -1;
    uint32 SmoothingGroup = 0;
    int32  Shape          = 0;
    for (int32 Index = 0; Index <= Model.Faces.Size(); ++Index)
    {
        // The shapes that start here, of which those without faces give their name alone; a first one of no name needs no statement
        for (; Shape < Model.Shapes.Size() && Model.Shapes[Shape].FirstFace == Index; ++Shape)
        {
            if (Shape > 0 || !Model.Shapes[Shape].Name.IsEmpty())
            {
                Output.Append("o ");
                Output.Append(Model.Shapes[Shape].Name);
                Output.EndLine();
            }
        }

        if (Index == Model.Faces.Size())
        {
            break;
        }

        const FOBJFace& Face = Model.Faces[Index];
        if (Face.Material != Material)
        {
            Material = Face.Material;
            Output.Append("usemtl ");
            Output.Append(Model.MaterialNames[Material]);
            Output.EndLine();
        }

        if (Face.SmoothingGroup != SmoothingGroup)
        {
            SmoothingGroup = Face.SmoothingGroup;
            Output.Append("s ");
            if (SmoothingGroup == 0)
            {
                Output.Append("off");
            }
            else
            {
                Output.AppendInteger(SmoothingGroup);
            }

            Output.EndLine();
        }

        Output.Append("f");
        for (int32 Corner = Face.FirstCorner; Corner < Face.FirstCorner + Face.NumCorners; ++Corner)
        {
            const FOBJCorner& Indices = Model.Corners[Corner];
            Output.Append(" ");
            Output.AppendInteger(int64(Indices.Position) + 1);
            if (Indices.TexCoord >= 0 || Indices.Normal >= 0)
            {
                Output.Append("/");
            }

            if (Indices.TexCoord >= 0)
            {
                Output.AppendInteger(int64(Indices.TexCoord) + 1);
            }

            if (Indices.Normal >= 0)
            {
                Output.Append("/");
                Output.AppendInteger(int64(Indices.Normal) + 1);
            }
        }

        Output.EndLine();
    }
}

bool OBJ::Write(const FOBJModel& Model, TArray64<ANSICHAR>& OutText, FString& OutError, const FOBJWriteOptions& Options)
{
    TRACE_SCOPE(TEXT("OBJ: write"));
    OutText.Clear();
    if (!CheckModel(Model, Options, OutError))
    {
        return false;
    }

    FOBJTextWriter Output(OutText, nullptr, Options.bFloats);
    WriteModel(Model, Options, Output);
    return true;
}

bool OBJ::WriteFile(const FString& Filename, const FOBJModel& Model, FString& OutError, const FOBJWriteOptions& Options)
{
    TRACE_SCOPE(TEXT("OBJ: write file"));
    if (!CheckModel(Model, Options, OutError))
    {
        return false;
    }

    const FString Directory = File::GetDirectoryOf(Filename);
    bool          bWritten  = Directory.IsEmpty() || File::CreateDirectoryTree(Directory);
    if (bWritten)
    {
        TFileRef<IPlatformFile> Target = FPlatformFile::OpenForWrite(Filename);
        bWritten = Target.IsValid();
        if (bWritten)
        {
            TArray64<ANSICHAR> Text;
            FOBJTextWriter     Output(Text, Target.Get(), Options.bFloats);
            WriteModel(Model, Options, Output);
            bWritten = Output.Flush();
        }
    }

    if (!bWritten)
    {
        OutError = FString(TEXT("the file couldn't be written"));
    }

    return bWritten;
}

// Whether a map's statement, options and file read back as they are
static bool CheckMap(const FOBJMaterialMap& Map, FString& OutError)
{
    const FString& Statement  = Map.Statement;
    const bool     bNamed     = Statement == TEXT("bump") || Statement == TEXT("disp") || Statement == TEXT("decal") || Statement == TEXT("refl") || Statement == TEXT("norm");
    if (!bNamed && (!Statement.StartsWith(TEXT("map_")) || Statement.Length() == 4 || !IsToken(Statement)))
    {
        OutError = FString::Printf(TEXT("'%s' isn't a map's statement"), *Statement);
        return false;
    }

    if ((Map.Map.Channel != 0 && !IsToken(FString(&Map.Map.Channel, 1))) || (!Map.Map.Type.IsEmpty() && !IsToken(Map.Map.Type)) || (!Map.Map.ColorSpace.IsEmpty() && !IsToken(Map.Map.ColorSpace)))
    {
        OutError = FString::Printf(TEXT("the channel, type and colour space of '%s' are a word each"), *Statement);
        return false;
    }

    // The file is what's left after the options, so its first word can't be one
    const auto      Path  = StringCast<ANSICHAR>(*Map.Map.Path, Map.Map.Path.Length());
    const ANSICHAR* Begin = Path.Get();
    const ANSICHAR* End   = Begin;
    while (End < Path.Get() + Path.Length() && !IsBlank(*End))
    {
        ++End;
    }

    bool bOption = false;
    for (const ANSICHAR* Option : MAP_OPTIONS)
    {
        bOption = bOption || EqualsLowerCase(Begin, End, Option);
    }

    if (Map.Map.Path.IsEmpty() || bOption || !ReadsBack(Map.Map.Path))
    {
        OutError = FString::Printf(TEXT("'%s' isn't a file that would read back as it is"), *Map.Map.Path);
        return false;
    }

    return true;
}

static void WriteMap(const FOBJMaterialMap& Map, FOBJTextWriter& Output)
{
    const FMapKeyword* Known = nullptr;
    for (const FMapKeyword& Keyword : MAP_KEYWORDS)
    {
        Known = Map.Statement == Keyword.Statement ? &Keyword : Known;
    }

    if (Known)
    {
        Output.Append(Known->Keyword);
    }
    else
    {
        Output.Append(Map.Statement);
    }

    const FOBJTextureMap& Options = Map.Map;
    const auto WriteSwitch = [&Output](bool bWrite, const ANSICHAR* Option)
    {
        if (bWrite)
        {
            Output.Append(Option);
        }
    };

    const auto WriteNumbers = [&Output](const ANSICHAR* Option, const double* Values, int32 Count, double Default)
    {
        bool bDefault = true;
        for (int32 Index = 0; Index < Count; ++Index)
        {
            bDefault = bDefault && Values[Index] == Default;
        }

        if (!bDefault)
        {
            Output.Append(Option);
            for (int32 Index = 0; Index < Count; ++Index)
            {
                Output.AppendNumber(Values[Index]);
            }
        }
    };

    const auto WriteWord = [&Output](const ANSICHAR* Option, const FString& Word)
    {
        if (!Word.IsEmpty())
        {
            Output.Append(Option);
            Output.Append(Word);
        }
    };

    WriteSwitch(!Options.bBlendU, " -blendu off");
    WriteSwitch(!Options.bBlendV, " -blendv off");
    WriteSwitch(Options.bColorCorrection, " -cc on");
    WriteSwitch(Options.bClamp, " -clamp on");
    WriteWord(" -imfchan ", Options.Channel != 0 ? FString(&Options.Channel, 1) : FString());
    if (Options.Base != 0.0 || Options.Gain != 1.0)
    {
        Output.Append(" -mm");
        Output.AppendNumber(Options.Base);
        Output.AppendNumber(Options.Gain);
    }

    WriteNumbers(" -o", Options.Offset, 3, 0.0);
    WriteNumbers(" -s", Options.Scale, 3, 1.0);
    WriteNumbers(" -t", Options.Turbulence, 3, 0.0);
    if (Options.Resolution != 0)
    {
        Output.Append(" -texres ");
        Output.AppendInteger(Options.Resolution);
    }

    WriteNumbers(" -boost", &Options.Boost, 1, 0.0);

    // Blender takes a bump map without a multiplier at none, not at 1
    if (Map.Statement == TEXT("bump") || Options.BumpMultiplier != 1.0)
    {
        Output.Append(" -bm");
        Output.AppendNumber(Options.BumpMultiplier);
    }

    WriteWord(" -type ", Options.Type);
    WriteWord(" -colorspace ", Options.ColorSpace);
    Output.Append(" ");
    Output.Append(Options.Path);
    Output.EndLine();
}

bool OBJ::WriteMaterials(const TArray<FOBJMaterial>& Materials, TArray64<ANSICHAR>& OutText, FString& OutError, const FOBJWriteOptions& Options)
{
    OutText.Clear();
    if (!ReadsBack(Options.Comment))
    {
        OutError = FString::Printf(TEXT("'%s' isn't a name that would read back as it is"), *Options.Comment);
        return false;
    }

    for (const FOBJMaterial& Material : Materials)
    {
        if (!ReadsBack(Material.Name))
        {
            OutError = FString::Printf(TEXT("'%s' isn't a name that would read back as it is"), *Material.Name);
            return false;
        }

        for (const FOBJMaterialMap& Map : Material.Maps)
        {
            FString Error;
            if (!CheckMap(Map, Error))
            {
                OutError = FString::Printf(TEXT("'%s': %s"), *Material.Name, *Error);
                return false;
            }
        }
    }

    FOBJTextWriter Output(OutText, nullptr, Options.bFloats);
    if (!Options.Comment.IsEmpty())
    {
        Output.Append("# ");
        Output.Append(Options.Comment);
        Output.EndLine();
    }

    const auto WriteColor = [&Output](const ANSICHAR* Keyword, const TOptional<FOBJColor>& Color)
    {
        if (Color.HasValue())
        {
            Output.Append(Keyword);
            Output.AppendNumber(Color.GetValue().Red);
            Output.AppendNumber(Color.GetValue().Green);
            Output.AppendNumber(Color.GetValue().Blue);
            Output.EndLine();
        }
    };

    const auto WriteNumber = [&Output](const ANSICHAR* Keyword, const TOptional<double>& Value)
    {
        if (Value.HasValue())
        {
            Output.Append(Keyword);
            Output.AppendNumber(Value.GetValue());
            Output.EndLine();
        }
    };

    for (int32 Index = 0; Index < Materials.Size(); ++Index)
    {
        const FOBJMaterial& Material = Materials[Index];
        if (Index > 0)
        {
            Output.EndLine();
        }

        Output.Append("newmtl ");
        Output.Append(Material.Name);
        Output.EndLine();
        WriteNumber("Ns", Material.SpecularExponent);
        WriteColor("Ka", Material.Ambient);
        WriteColor("Kd", Material.Diffuse);
        WriteColor("Ks", Material.Specular);
        WriteColor("Ke", Material.Emissive);
        WriteColor("Tf", Material.TransmissionFilter);
        WriteNumber("Ni", Material.IndexOfRefraction);
        WriteNumber("sharpness", Material.Sharpness);
        WriteNumber(Material.bDissolveHalo ? "d -halo" : "d", Material.Dissolve);
        WriteNumber("Tr", Material.Transparency);
        if (Material.Illumination.HasValue())
        {
            Output.Append("illum ");
            Output.AppendInteger(Material.Illumination.GetValue());
            Output.EndLine();
        }

        WriteNumber("Pr", Material.Roughness);
        WriteNumber("Pm", Material.Metallic);
        WriteNumber("Ps", Material.Sheen);
        WriteNumber("Pc", Material.ClearcoatThickness);
        WriteNumber("Pcr", Material.ClearcoatRoughness);
        WriteNumber("aniso", Material.Anisotropy);
        WriteNumber("anisor", Material.AnisotropyRotation);
        for (const FOBJMaterialMap& Map : Material.Maps)
        {
            WriteMap(Map, Output);
        }
    }

    return true;
}

FString OBJ::MakeName(const FString& Name)
{
    FString Result = Name;
    for (int32 Index = 0; Index < Result.Length(); ++Index)
    {
        const CHAR_T Character = Result[Index];
        if ((Character >= 0 && Character <= ' ') || Character == 127 || Character == '#' || (Character == '\\' && Index == Result.Length() - 1))
        {
            Result[Index] = '_';
        }
    }

    return Result;
}
