#include "Core/Containers/Map.h"
#include "Core/Containers/Set.h"
#include "Core/Filesystem/File.h"
#include "Core/Geometry/NURBS.h"
#include "Core/Geometry/Subdivision.h"
#include "Core/Math/DoubleMatrix.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/CRC.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Tasks/TaskGraph.h"
#include "Core/Tasks/Tasks.h"
#include "Core/Templates/CString.h"
#include "Core/Templates/Utility/NonCopyable.h"
#include "AssetCore/ModelImporters/ImportTextureFiles.h"
#include "AssetCore/ModelImporters/MaterialXMaterials.h"
#include "AssetCore/ModelAssetFactory.h"
#include "AssetCore/ModelImporters/USDImporter.h"
#include "FormatUSD/USD.h"
#include "FormatUSD/USDPathExpression.h"
#include "FormatUSD/USDSchemas.h"
#include "FormatUSD/USDSkel.h"

#include <algorithm>
#include <cmath>
#include <limits>

// How much of the frames meshes are made from may wait for workers at once
static constexpr int64 PendingMeshBudget = int64(1) << 30;

static int64 GetSourceFrameBytes(const FGeometryCacheSourceFrame& Frame)
{
    const int64 Floats = int64(Frame.Positions.Size()) + Frame.Normals.Size() + Frame.UVs.Size() + Frame.Colors.Size() + Frame.Velocities.Size();
    const int64 Ints   = int64(Frame.FaceCounts.Size()) + Frame.FaceIndices.Size() + Frame.FaceSlots.Size() + Frame.NormalIndices.Size() + Frame.UVIndices.Size() + Frame.ColorIndices.Size();
    return (Floats + Ints) * 4;
}

// The schemas as UsdGeom, UsdShade and UsdPreviewSurface define them (Apache 2.0 modified, Copyright Pixar): xform ops composed for row
// vectors with the last op in xformOpOrder applied first, primvars by their interpolation, and the preview surface's inputs and fallbacks

static constexpr double Pi               = 3.14159265358979323846;
static constexpr double DegreesToRadians = Pi / 180.0;

// How deep collections may include or refer to one another, how often one membership query may come back to a collection it has expanded, and
// how many patterns an expression may have once those it refers to are part of it
static constexpr int32 MaxCollectionDepth    = 64;
static constexpr int32 MaxCollectionRepeats  = 1000;
static constexpr int64 MaxCollectionPatterns = 1 << 17;

// UsdGeom's fallbacks for a stage that doesn't author its units or up axis
static constexpr double DefaultMetersPerUnit = 0.01;

static const CHAR_T* const MapSuffixes[]       = { TEXT("_BaseColor"), TEXT("_Base_Color"), TEXT("_Albedo"), TEXT("_Diffuse"), TEXT("_Color"), TEXT("_Col") };
static const CHAR_T* const ImageExtensions[]   = { TEXT(".tif"), TEXT(".tiff"), TEXT(".png"), TEXT(".jpg"), TEXT(".jpeg"), TEXT(".exr"), TEXT(".tga"), TEXT(".dds"), TEXT(".bmp"), TEXT(".psd") };

// A rotation about one axis by degrees, as GfRotation makes one for row vectors
static FDoubleMatrix MakeRotation(int32 Axis, double Degrees)
{
    const double Cosine = std::cos(Degrees * DegreesToRadians);
    const double Sine   = std::sin(Degrees * DegreesToRadians);
    const int32  First  = (Axis + 1) % 3;
    const int32  Second = (Axis + 2) % 3;

    FDoubleMatrix Result = DoubleMatrix::MakeIdentity();
    Result.M[First][First]   = Cosine;
    Result.M[First][Second]  = Sine;
    Result.M[Second][First]  = -Sine;
    Result.M[Second][Second] = Cosine;
    return Result;
}

// A unit quaternion as a rotation for row vectors, from its real part and imaginary parts
static FDoubleMatrix MakeQuaternionRotation(double Real, double I, double J, double K)
{
    const double Length = std::sqrt(Real * Real + I * I + J * J + K * K);
    if (Length > 0.0)
    {
        Real /= Length;
        I    /= Length;
        J    /= Length;
        K    /= Length;
    }

    FDoubleMatrix Result = DoubleMatrix::MakeIdentity();
    Result.M[0][0] = 1.0 - 2.0 * (J * J + K * K);
    Result.M[0][1] = 2.0 * (I * J + K * Real);
    Result.M[0][2] = 2.0 * (I * K - J * Real);
    Result.M[1][0] = 2.0 * (I * J - K * Real);
    Result.M[1][1] = 1.0 - 2.0 * (I * I + K * K);
    Result.M[1][2] = 2.0 * (J * K + I * Real);
    Result.M[2][0] = 2.0 * (I * K + J * Real);
    Result.M[2][1] = 2.0 * (J * K - I * Real);
    Result.M[2][2] = 1.0 - 2.0 * (I * I + J * J);
    return Result;
}

static FMatrix4 ToMatrix4(const FDoubleMatrix& Matrix)
{
    float Values[16];
    for (int32 Index = 0; Index < 16; ++Index)
    {
        Values[Index] = static_cast<float>(Matrix.M[Index / 4][Index % 4]);
    }

    return FMatrix4(Values);
}

static FString GetName(const FString& Path)
{
    const int32 Slash = Path.FindLast(TEXT("/"));
    return Path.SubString(Slash + 1, Path.Length() - Slash - 1);
}

static void AddWarningOnce(TArray<FString>& Warnings, const FString& Warning)
{
    if (!Warnings.Contains(Warning))
    {
        Warnings.Add(Warning);
    }
}

static void AddWarningOnce(FImportScene& Scene, const FString& Warning)
{
    if (!Scene.Warnings.Contains(Warning))
    {
        Scene.Warnings.Add(Warning);
    }
}

// A texture input of a preview surface: the UsdUVTexture it reads and how
struct FUSDTextureInput
{
    FString File;
    FString Output;
    FString ColorSpace;
    FString WrapS;
    FString WrapT;
    double  Scale[4] = { 1.0, 1.0, 1.0, 1.0 };
    double  Bias[4]  = { 0.0, 0.0, 0.0, 0.0 };
};

// The primvar a material's textures read and the affine transform they read it through: u' = T[0] u + T[1] v + T[2], v' = T[3] u + T[4] v + T[5];
// and the primvar its base colour reads as vertex colours, if it reads one
struct FUSDCoordinates
{
    FString Primvar;
    bool    bTransformed = false;
    double  Transform[6] = { 1.0, 0.0, 0.0, 0.0, 1.0, 0.0 };
    FString ColorPrimvar;
};

// A primvar a subdivision surface refines with it, and the components each of its values has
struct FUSDRefinedPrimvar
{
    FString Name;
    int32   Width = 2;
};

struct FUSDScalarInput
{
    const CHAR_T*          Name;
    EMaterialTexture::Type Slot;
    EMaterialScalar::Type  Scalar;
    double                 Fallback;
};

struct FUSDCompanionMap
{
    const CHAR_T*          Suffix;
    EMaterialTexture::Type Slot;
    const CHAR_T*          What;
};

// A material converted once, put in the scene single-sided, double-sided or both as gprims bind it
struct FUSDMaterialEntry
{
    FImportMaterial Material;
    bool            bConverted = false;
    int32           Single = -1;
    int32           Double = -1;
    FUSDCoordinates Coordinates;
};

// A gprim as the mesh OpenUSD's GeomUtil generates for Hydra: points and faces right-handed, with the analytic normals per point, or per
// face for a cube and a plane
struct FUSDGeneratedMesh
{
    TArray<double> Points;
    TArray<int32>  Counts;
    TArray<int32>  Indices;

    /** @brief Normals and their interpolation; with none the prim's own normals apply, or else smooth ones from the faces */
    FUSDValue      Normals;
    FString        NormalsInterpolation;

    /** @brief Texture coordinates per point by primvar name, which replace the prim's own; under an empty name, those for a primvar it lacks */
    TMap<FString, TArray<double>> PointTexCoords;

    /** @brief Whether the faces wind clockwise, and whether GeomSubsets' face indices count these faces */
    bool           bLeftHanded  = false;
    bool           bFaceSubsets = true;

    /** @brief Whether the points are already in their bind pose, posed before a patch was tessellated from them */
    bool           bBindPosed   = false;
};

// A skeleton the stage has, read once, with the nodes of the prims it skins
struct FUSDSkeletonEntry
{
    FUSDSkeleton  Skeleton;
    bool          bValid = false;
    TArray<int32> SkinnedNodes;
};

// The steps a NURBS patch is tessellated with across each knot span where it isn't linear
static constexpr int32 NurbsSegmentsPerSpan = 8;

// How far short of a whole frame a mesh's samples may end and still reach it, and the most frames a geometry cache is made with
static constexpr double FrameTolerance = 1e-6;
static constexpr int32  MaxCacheFrames = 1 << 20;

// The radial and axial resolutions HdsiImplicitSurfaceSceneIndex tessellates spheres, cones, cylinders and capsules with
static constexpr int32 GprimRadialSegments  = 10;
static constexpr int32 GprimAxialSegments   = 10;
static constexpr int32 GprimCapAxialSegments = 4;

namespace GprimCap
{
    static constexpr int32 None     = 0;
    static constexpr int32 Shared   = 1;
    static constexpr int32 Separate = 2;
}

// _GenerateCappedQuadTopology for a closed sweep: a fan at the bottom, strips of quads, and a fan at the top
static void AppendCappedQuadTopology(int32 NumRadial, int32 NumQuadStrips, int32 BottomCap, int32 TopCap, FUSDGeneratedMesh& Mesh)
{
    int32 Point = 0;
    if (BottomCap != GprimCap::None)
    {
        const int32 Bottom = Point++;
        for (int32 Radial = 0; Radial < NumRadial; ++Radial)
        {
            Mesh.Counts.Add(3);
            Mesh.Indices.Append({ Point + (Radial + 1) % NumRadial, Point + Radial, Bottom });
        }

        Point += BottomCap == GprimCap::Separate ? NumRadial : 0;
    }

    for (int32 Strip = 0; Strip < NumQuadStrips; ++Strip)
    {
        for (int32 Radial = 0; Radial < NumRadial; ++Radial)
        {
            Mesh.Counts.Add(4);
            Mesh.Indices.Append({ Point + Radial, Point + (Radial + 1) % NumRadial, Point + (Radial + 1) % NumRadial + NumRadial, Point + Radial + NumRadial });
        }

        Point += NumRadial;
    }

    if (TopCap != GprimCap::None)
    {
        Point += NumQuadStrips > 0 && TopCap == GprimCap::Separate ? NumRadial : 0;
        const int32 Top = Point + NumRadial;
        for (int32 Radial = 0; Radial < NumRadial; ++Radial)
        {
            Mesh.Counts.Add(3);
            Mesh.Indices.Append({ Point + Radial, Point + (Radial + 1) % NumRadial, Top });
        }
    }
}

// A ring of a circle's points at a height, scaled from the unit circle, along +Z before the gprim's axis turns it
static void AppendRing(int32 NumRadial, double Scale, double Z, TArray<double>& OutValues)
{
    for (int32 Radial = 0; Radial < NumRadial; ++Radial)
    {
        const double Angle = 2.0 * Pi * double(Radial) / double(NumRadial);
        OutValues.Append({ Scale * std::cos(Angle), Scale * std::sin(Angle), Z });
    }
}

static void AppendPoint(double X, double Y, double Z, TArray<double>& OutValues)
{
    OutValues.Append({ X, Y, Z });
}

// A binding relationship that resolved: the material it binds, the prim it's on, whether it's stronger than its descendants' and its purpose
struct FUSDBinding
{
    FString Material;
    FString Collection;
    FString Owner;
    FString Purpose;
    bool    bStronger = false;
};

// UsdShadeMaterialBindingAPI::BindingsAtPrim: a prim's direct binding for a purpose, or else for every purpose, and its collection
// bindings for the purpose and for every purpose, in property order
struct FUSDBindingsAtPrim
{
    bool                bDirect = false;
    FUSDBinding         Direct;
    TArray<FUSDBinding> PurposeCollections;
    TArray<FUSDBinding> AllPurposeCollections;
};

// The material purpose bindings are resolved for, as Hydra's Storm resolves them: preview, then the bindings for every purpose
static constexpr const CHAR_T* BindingPurpose = TEXT("preview");

// The kinds KindRegistry holds without plugins, each with its base
static constexpr const CHAR_T* Kinds[][2] =
{
    { TEXT("model"), TEXT("") }, { TEXT("component"), TEXT("model") }, { TEXT("group"), TEXT("model") }, { TEXT("assembly"), TEXT("group") },
    { TEXT("subcomponent"), TEXT("") },
};

// Whether a list of words separated by spaces holds Word
static bool HasWord(const CHAR_T* List, const FString& Word)
{
    TArray<FString> Words;
    USDSchemas::AppendWords(List, Words);
    return Words.Contains(Word);
}

static bool IsKnownKind(const FString& Kind)
{
    for (const CHAR_T* const (&Entry)[2] : Kinds)
    {
        if (Kind == Entry[0])
        {
            return true;
        }
    }

    return false;
}

// KindRegistry::IsA: the kind itself or one of its bases; a kind the registry doesn't hold is only itself
static bool IsKindA(const FString& Kind, const FString& Base)
{
    FString Current = Kind;
    while (!Current.IsEmpty())
    {
        if (Current == Base)
        {
            return true;
        }

        FString Next;
        for (const CHAR_T* const (&Entry)[2] : Kinds)
        {
            if (Current == Entry[0])
            {
                Next = Entry[1];
            }
        }

        Current = Next;
    }

    return false;
}

static bool IsPlainIdentifier(const FString& Text)
{
    if (Text.IsEmpty() || !((Text[0] >= 'a' && Text[0] <= 'z') || (Text[0] >= 'A' && Text[0] <= 'Z') || Text[0] == '_'))
    {
        return false;
    }

    for (int32 Index = 1; Index < Text.Length(); ++Index)
    {
        const CHAR_T Char = Text[Index];
        if (!((Char >= 'a' && Char <= 'z') || (Char >= 'A' && Char <= 'Z') || (Char >= '0' && Char <= '9') || Char == '_'))
        {
            return false;
        }
    }

    return true;
}

// How SdfPredicateLibrary binds a predicate's one boolean parameter: a positional argument or the parameter by name, as a boolean or
// number, else the default true; more than one argument, or text, doesn't bind
static bool BindBoolArgument(const FUSDPredicateCall& Call, const FString& Parameter, bool& OutValue)
{
    OutValue = true;
    if (Call.Args.Size() > 1)
    {
        return false;
    }

    if (Call.Args.IsEmpty() || (!Call.Args[0].Name.IsEmpty() && Call.Args[0].Name != Parameter))
    {
        return true;
    }

    const FUSDPredicateArg& Arg = Call.Args[0];
    if (Arg.Type == EUSDPredicateArgType::String)
    {
        return false;
    }

    OutValue = Arg.Type == EUSDPredicateArgType::Double ? Arg.Double != 0.0 : Arg.Int != 0;
    return true;
}

// The strict argument as the kind and isa predicates read it: a boolean, or text starting 1, y or Y; a number doesn't count
static bool IsStrict(const FUSDPredicateCall& Call)
{
    for (const FUSDPredicateArg& Arg : Call.Args)
    {
        if (Arg.Name == TEXT("strict"))
        {
            if (Arg.Type == EUSDPredicateArgType::Bool)
            {
                return Arg.Int != 0;
            }

            return Arg.Type == EUSDPredicateArgType::String && !Arg.String.IsEmpty() && (Arg.String[0] == '1' || Arg.String[0] == 'y' || Arg.String[0] == 'Y');
        }
    }

    return false;
}

// A variant selection glob as ArchRegex's GLOB flag reads one: made a POSIX extended regex, . escaped, * as .* and ? as ., which is then
// searched for anywhere in a selection rather than matched against all of it
class FUSDSelectionGlob
{
public:
    bool Compile(const FString& Glob)
    {
        Pattern = FString();
        for (int32 Index = 0; Index < Glob.Length(); ++Index)
        {
            const CHAR_T Char = Glob[Index];
            if (Char == '.')
            {
                Pattern += TEXT("\\.");
            }
            else if (Char == '*')
            {
                Pattern += TEXT(".*");
            }
            else
            {
                Pattern.Append(Char == '?' ? CHAR_T('.') : Char);
            }
        }

        Nodes.Clear();
        Sequences.Clear();
        Position = 0;
        bValid   = true;
        Root     = ParseAlternation();
        bValid   = bValid && Position == Pattern.Length();
        return bValid;
    }

    bool Search(const FString& Text) const
    {
        for (int32 Start = 0; Start <= Text.Length(); ++Start)
        {
            if (MatchOnce(Text, Root, Start, [](int32) { return true; }))
            {
                return true;
            }
        }

        return false;
    }

private:
    enum class EType : uint8
    {
        Literal   = 0,
        Any       = 1,
        Class     = 2,
        Group     = 3,
        LineStart = 4,
        LineEnd   = 5,
    };

    struct FNode
    {
        EType  Type = EType::Literal;
        CHAR_T Char = 0;
        bool   bNegated = false;
        bool   bQuantified = false;
        int32  Min = 1;
        int32  Max = 1;

        /** @brief A class's ranges as pairs of first and last character, and a group's alternatives as sequences */
        TArray<int32> Ranges;
        TArray<int32> Alternatives;
    };

    CHAR_T Peek() const
    {
        return Position < Pattern.Length() ? Pattern[Position] : CHAR_T(0);
    }

    int32 ParseAlternation()
    {
        const int32 Group = Nodes.Size();
        Nodes.Emplace().Type = EType::Group;
        for (;;)
        {
            const int32 Sequence = Sequences.Size();
            Sequences.Emplace();
            Nodes[Group].Alternatives.Add(Sequence);
            ParseSequence(Sequence);
            if (Peek() != '|')
            {
                return Group;
            }

            ++Position;
        }
    }

    void ParseSequence(int32 Sequence)
    {
        while (bValid && Position < Pattern.Length() && Peek() != '|' && Peek() != ')')
        {
            const CHAR_T Char = Peek();
            if (Char == '*' || Char == '+' || Char == '?' || Char == '{')
            {
                bValid = false;
                return;
            }

            int32 Atom = -1;
            if (Char == '(')
            {
                ++Position;
                Atom = ParseAlternation();
                if (Peek() != ')')
                {
                    bValid = false;
                    return;
                }

                ++Position;
            }
            else
            {
                Atom = Nodes.Size();
                Nodes.Emplace();
                ++Position;
                if (Char == '.')
                {
                    Nodes[Atom].Type = EType::Any;
                }
                else if (Char == '^')
                {
                    Nodes[Atom].Type = EType::LineStart;
                }
                else if (Char == '$')
                {
                    Nodes[Atom].Type = EType::LineEnd;
                }
                else if (Char == '[')
                {
                    ParseBracket(Atom);
                }
                else if (Char == '\\')
                {
                    if (Position >= Pattern.Length())
                    {
                        bValid = false;
                        return;
                    }

                    Nodes[Atom].Char = Pattern[Position++];
                }
                else
                {
                    Nodes[Atom].Char = Char;
                }
            }

            ParseQuantifiers(Atom);
            Sequences[Sequence].Add(Atom);
        }
    }

    void ParseBracket(int32 Atom)
    {
        Nodes[Atom].Type = EType::Class;
        if (Peek() == '^')
        {
            Nodes[Atom].bNegated = true;
            ++Position;
        }

        for (bool bFirst = true; bValid; bFirst = false)
        {
            if (Position >= Pattern.Length())
            {
                bValid = false;
                return;
            }

            if (Peek() == ']' && !bFirst)
            {
                ++Position;
                return;
            }

            if (Peek() == '[' && Position + 1 < Pattern.Length() && Pattern[Position + 1] == ':')
            {
                const int32 Close = Pattern.Find(TEXT(":]"), Position + 2);
                if (Close < 0)
                {
                    bValid = false;
                    return;
                }

                AppendNamedClass(Atom, Pattern.SubString(Position + 2, Close - Position - 2));
                Position = Close + 2;
                continue;
            }

            const CHAR_T Low = Pattern[Position++];
            CHAR_T High = Low;
            if (Peek() == '-' && Position + 1 < Pattern.Length() && Pattern[Position + 1] != ']')
            {
                High = Pattern[Position + 1];
                Position += 2;
                bValid = Low <= High;
            }

            Nodes[Atom].Ranges.Add(int32(Low));
            Nodes[Atom].Ranges.Add(int32(High));
        }
    }

    // POSIX's named classes in ASCII
    void AppendNamedClass(int32 Atom, const FString& Name)
    {
        TArray<int32>& Ranges = Nodes[Atom].Ranges;
        const auto AddRange = [&Ranges](int32 Low, int32 High)
        {
            Ranges.Add(Low);
            Ranges.Add(High);
        };

        const bool bLetters = Name == TEXT("alpha") || Name == TEXT("alnum");
        if (bLetters || Name == TEXT("upper"))
        {
            AddRange('A', 'Z');
        }

        if (bLetters || Name == TEXT("lower"))
        {
            AddRange('a', 'z');
        }

        if (Name == TEXT("digit") || Name == TEXT("alnum") || Name == TEXT("xdigit"))
        {
            AddRange('0', '9');
        }

        if (Name == TEXT("xdigit"))
        {
            AddRange('a', 'f');
            AddRange('A', 'F');
        }

        if (Name == TEXT("space"))
        {
            AddRange(' ', ' ');
            AddRange('\t', '\r');
        }

        if (Name == TEXT("blank"))
        {
            AddRange(' ', ' ');
            AddRange('\t', '\t');
        }

        if (Name == TEXT("punct"))
        {
            AddRange('!', '/');
            AddRange(':', '@');
            AddRange('[', '`');
            AddRange('{', '~');
        }

        if (Name == TEXT("print") || Name == TEXT("graph"))
        {
            AddRange(Name == TEXT("print") ? ' ' : '!', '~');
        }

        if (Name == TEXT("cntrl"))
        {
            AddRange(0, 31);
            AddRange(127, 127);
        }
    }

    void ParseQuantifiers(int32 Atom)
    {
        while (bValid && (Peek() == '*' || Peek() == '+' || Peek() == '?' || Peek() == '{'))
        {
            FNode& Node = Nodes[Atom];
            if (Node.bQuantified)
            {
                bValid = false;
                return;
            }

            Node.bQuantified = true;
            const CHAR_T Char = Pattern[Position++];
            if (Char != '{')
            {
                Node.Min = Char == '+' ? 1 : 0;
                Node.Max = Char == '?' ? 1 : -1;
                continue;
            }

            Node.Min = ReadCount();
            Node.Max = Node.Min;
            if (Peek() == ',')
            {
                ++Position;
                Node.Max = Peek() == '}' ? -1 : ReadCount();
            }

            if (Node.Min < 0 || Peek() != '}' || (Node.Max >= 0 && Node.Max < Node.Min))
            {
                bValid = false;
                return;
            }

            ++Position;
        }
    }

    int32 ReadCount()
    {
        if (!(Peek() >= '0' && Peek() <= '9'))
        {
            return -1;
        }

        int32 Count = 0;
        while (Peek() >= '0' && Peek() <= '9' && Count < 100000)
        {
            Count = Count * 10 + (Pattern[Position++] - '0');
        }

        return Count;
    }

    bool MatchSequence(const FString& Text, int32 Sequence, int32 Index, int32 Start, TFunctionRef<bool(int32)> Next) const
    {
        if (Index == Sequences[Sequence].Size())
        {
            return Next(Start);
        }

        return MatchRepeat(Text, Sequences[Sequence][Index], 0, Start, [&](int32 After) { return MatchSequence(Text, Sequence, Index + 1, After, Next); });
    }

    // Greedy repetition, the longest first; a repeat that matched nothing only counts toward the minimum
    bool MatchRepeat(const FString& Text, int32 NodeIndex, int32 Count, int32 Start, TFunctionRef<bool(int32)> Next) const
    {
        const FNode& Node = Nodes[NodeIndex];
        if (Node.Max < 0 || Count < Node.Max)
        {
            const bool bMatched = MatchOnce(Text, NodeIndex, Start, [&](int32 After)
            {
                return (After != Start || Count < Node.Min) && MatchRepeat(Text, NodeIndex, Count + 1, After, Next);
            });

            if (bMatched)
            {
                return true;
            }
        }

        return Count >= Node.Min && Next(Start);
    }

    bool MatchOnce(const FString& Text, int32 NodeIndex, int32 Start, TFunctionRef<bool(int32)> Next) const
    {
        const FNode& Node = Nodes[NodeIndex];
        if (Node.Type == EType::Group)
        {
            for (int32 Sequence : Node.Alternatives)
            {
                if (MatchSequence(Text, Sequence, 0, Start, Next))
                {
                    return true;
                }
            }

            return false;
        }

        if (Node.Type == EType::LineStart || Node.Type == EType::LineEnd)
        {
            return Start == (Node.Type == EType::LineStart ? 0 : Text.Length()) && Next(Start);
        }

        if (Start >= Text.Length())
        {
            return false;
        }

        const CHAR_T Char = Text[Start];
        bool bMatched = Node.Type == EType::Any ? Char != '\n' : Char == Node.Char;
        if (Node.Type == EType::Class)
        {
            bMatched = false;
            for (int32 Index = 0; Index + 1 < Node.Ranges.Size(); Index += 2)
            {
                bMatched |= int32(Char) >= Node.Ranges[Index] && int32(Char) <= Node.Ranges[Index + 1];
            }

            bMatched = bMatched != Node.bNegated;
        }

        return bMatched && Next(Start + 1);
    }

    FString               Pattern;
    TArray<FNode>         Nodes;
    TArray<TArray<int32>> Sequences;
    int32                 Root = 0;
    int32                 Position = 0;
    bool                  bValid = true;
};

// A collection's membership as UsdCollectionAPI's membership query has it: the rules its relationships make, or else the expression its
// membershipExpression resolves to, made ready to match
struct FUSDCollection
{
    TMap<FString, FString>                  Rules;
    TSharedPtr<FUSDPathExpressionEvaluator> Evaluator;
    bool                                    bRelationships = true;
};

// The collections a membership query came through to the one it's expanding, outermost first
struct FUSDCollectionWalk
{
    struct FStep
    {
        FString Path;
        int32   Outermost = INT32_MAX;  // The first step whose collection was mentioned again below this one and left out there
    };

    TArray<FStep> Steps;
    TSet<FString> Expanded;
    int32         NumRepeats = 0;
};

// What a primvar's elements follow: one for the mesh, one per face, one per point (vertex and varying), or one per face corner
enum class EUSDLookUp : uint8
{
    Constant,
    Face,
    Point,
    Corner,
};

// A primvar's values, indices and interpolation, looked up per face, point and face corner; LookUpBy follows Interpolation, which
// SetInterpolation sets both of, so a lookup per corner doesn't compare the token
struct FUSDPrimvar
{
    const FUSDValue* Values = nullptr;
    TArray<int32>    Indices;
    FString          Interpolation;
    EUSDLookUp       LookUpBy = EUSDLookUp::Corner;
    int32            Count    = 0;
};

static void SetInterpolation(FUSDPrimvar& Primvar, const FString& Interpolation)
{
    Primvar.Interpolation = Interpolation;
    Primvar.LookUpBy      = Interpolation == TEXT("constant") ? EUSDLookUp::Constant : Interpolation == TEXT("uniform") ? EUSDLookUp::Face :
                            Interpolation == TEXT("vertex") || Interpolation == TEXT("varying") ? EUSDLookUp::Point : EUSDLookUp::Corner;
}

// A composed stage and how it was composed, kept by the geometry caches that evaluate it after the import
struct FUSDComposedStage
{
    FUSDLayer           Stage;
    FUSDCompositionInfo Composition;
};

// A mesh prim's faces at the time the converter evaluates, in the prim's space: its points, in their bind pose when it's skinned, its holes,
// and each face's material slot with the material each slot binds
struct FUSDMeshFaces
{
    TArray<double>  Points;
    TArray<int32>   Counts;
    TArray<int32>   Indices;
    TArray<bool>    Holes;
    TArray<int32>   FaceSlots;
    TArray<FString> SlotMaterials;
    bool            bLeftHanded  = false;
    bool            bDoubleSided = false;

    /** @brief The skeleton it's skinned to, or -1, with its binding */
    int32           SkinSkeleton = -1;
    FUSDSkinBinding Skin;
    FDoubleMatrix   SkelToPrim;
};

// A deforming mesh's geometry cache: its prim, the coordinates each material slot reads, the time codes of its frames, whether its faces stay
// the same over them, and whether its frames carry UVs and velocities
struct FUSDMeshCache
{
    FString                 Path;
    TArray<FUSDCoordinates> SlotCoordinates;
    TArray<double>          TimeCodes;
    bool                    bConstantTopology = false;
    bool                    bUVs              = false;
    bool                    bVelocities       = false;
};

class FUSDConverter;

// A MaterialX network's textures, added as the USD importer adds a preview surface's
class FUSDMaterialXTextures final : public IMaterialXTextures
{
public:
    explicit FUSDMaterialXTextures(FUSDConverter& InConverter)
        : Converter(InConverter)
    {
    }

    virtual int32 AddTexture(FImportMaterial& Material, EMaterialTexture::Type Slot, const FString& File, bool bLinear) override;
    virtual void AddWarning(const FString& Warning) override;
    virtual void AddTextureWarning(const FString& Warning) override;

private:
    FUSDConverter& Converter;
};

class FUSDConverter : public FNonCopyable, public IImportFilePackages
{
    friend class FUSDMaterialXTextures;

public:
    FUSDConverter(const TSharedPtr<FUSDComposedStage>& InComposed, const FString& InFilename, const FModelImportOptions& InOptions, FImportScene& InScene)
        : Composed(InComposed)
        , Stage(InComposed->Stage)
        , Composition(InComposed->Composition)
        , Filename(InFilename)
        , ImportOptions(InOptions)
        , Flags(InOptions.Flags)
        , SubdivisionLevel(InOptions.SubdivisionLevel)
        , bSubdivisionCages(InOptions.bSubdivisionCages)
        , Scene(InScene)
        , TextureFiles(InScene, this, (InOptions.Flags & (EMeshImportFlags::ExcludeMaterials | EMeshImportFlags::ExcludeTextures)) == EMeshImportFlags::None)
    {
    }

    // A conversion that stops early still waits for the meshes it queued, which write into the queue's own storage
    ~FUSDConverter()
    {
        for (FPendingMesh& Pending : PendingMeshes)
        {
            Pending.Task.Wait();
        }
    }

    /** @brief The stage's up axis, units and time codes, which every conversion reads */
    void ReadStageSettings();

    bool Convert(FString& OutError);

    /** @brief A deforming mesh's frame at its time code, in the engine's space and mirrored as the settings ask; with constant topology
     *  InOutCorners and InOutTriangleFaces keep the first frame's triangles, so every frame shares its faces */
    bool ReadMeshFrame(const FUSDMeshCache& Cache, int32 Frame, TArray<int32>& InOutCorners, TArray<int32>& InOutTriangleFaces, FGeometryCacheSourceFrame& OutFrame, FString& OutError)
    {
        if (Frame < 0 || Frame >= Cache.TimeCodes.Size())
        {
            OutError = FString::Printf(TEXT("'%s' has no frame %d"), *Cache.Path, Frame);
            return false;
        }

        bHasEvaluationTime = true;
        EvaluationTime     = Cache.TimeCodes[Frame];
        EvaluatedValues.Clear();
        FUSDMeshFaces Faces;
        bool          bRead = false;
        {
            TRACE_SCOPE(TEXT("USD: frame faces"));
            bRead = ReadMeshFaces(Cache.Path, nullptr, Faces, OutError);
        }

        if (!bRead)
        {
            return false;
        }

        if (Faces.Counts.IsEmpty())
        {
            OutError = FString::Printf(TEXT("'%s' has no points or faces at time code %g"), *Cache.Path, EvaluationTime);
            return false;
        }

        if (!Cache.bConstantTopology)
        {
            InOutCorners.Clear();
            InOutTriangleFaces.Clear();
        }

        {
            TRACE_SCOPE(TEXT("USD: build frame"));
            BuildMeshFrame(Cache.Path, nullptr, Cache.SlotCoordinates, Faces, InOutCorners, InOutTriangleFaces, OutFrame, false);
        }

        OutFrame.Time = EvaluationTime / TimeCodesPerSecond;

        // Every frame carries the UVs and velocities the cache's first frame does, zero where this one lacks them
        if (!Cache.bUVs)
        {
            OutFrame.UVs.Clear();
            OutFrame.UVIndices.Clear();
        }
        else if (OutFrame.UVIndices.IsEmpty())
        {
            OutFrame.UVs.Reset(2, 0.0f);
            OutFrame.UVIndices.Reset(OutFrame.FaceIndices.Size(), 0);
        }

        if (!Cache.bVelocities)
        {
            OutFrame.Velocities.Clear();
        }
        else if (OutFrame.Velocities.Size() != OutFrame.Positions.Size())
        {
            OutFrame.Velocities.Reset(OutFrame.Positions.Size(), 0.0f);
        }

        TRACE_SCOPE(TEXT("USD: mirror frame"));
        MirrorFrame(OutFrame);
        return true;
    }

private:
    const FUSDValue* GetPrimField(const FString& Path, const CHAR_T* Field) const
    {
        const FUSDSpec* Spec = USD::FindSpec(Stage, Path);
        return Spec ? USD::FindField(*Spec, Field) : nullptr;
    }

    FString GetPrimToken(const FString& Path, const CHAR_T* Field) const
    {
        const FUSDValue* Value = GetPrimField(Path, Field);
        return Value && !Value->Strings.IsEmpty() ? Value->Strings[0] : FString();
    }

    // An attribute's value at the frame the import places: at the stage's start time code when it authors one, else its first time sample
    // or its spline at its first knot; without either, its default. A geometry cache's frame evaluates at its own time code instead
    const FUSDValue* GetValue(const FString& AttributePath) const
    {
        const FUSDSpec* Spec = USD::FindSpec(Stage, AttributePath);
        if (!Spec)
        {
            return nullptr;
        }

        const FUSDValue* Samples  = USD::FindField(*Spec, TEXT("timeSamples"));
        const FUSDValue* Spline   = USD::FindField(*Spec, TEXT("spline"));
        const bool       bSamples = Samples && Samples->Children && !Samples->Children->IsEmpty();
        if (bSamples && !bHasStartTimeCode && !bHasEvaluationTime)
        {
            for (const FUSDValue& Sample : *Samples->Children)
            {
                if (Sample.Type != EUSDValueType::ValueBlock)
                {
                    return &Sample;
                }
            }
        }
        else if (bSamples || (Spline && Spline->Children && !Spline->Children->IsEmpty()))
        {
            if (const TSharedPtr<FUSDValue>* Evaluated = EvaluatedValues.Find(AttributePath))
            {
                return Evaluated->Get();
            }

            double Time = bHasEvaluationTime ? EvaluationTime : StartTimeCode;
            if (!bHasStartTimeCode && !bHasEvaluationTime)
            {
                Memory::Memcpy(&Time, (*Spline->Children)[0].Data.Data(), sizeof(double));
            }

            TSharedPtr<FUSDValue> Value = MakeSharedPtr<FUSDValue>();
            if (!USD::GetValueAtTime(*Spec, Time, *Value))
            {
                Value.Reset();
            }

            EvaluatedValues.Add(AttributePath, Value);
            return Value.Get();
        }

        const FUSDValue* Default = USD::FindField(*Spec, TEXT("default"));
        return Default && Default->Type != EUSDValueType::ValueBlock && Default->Type != EUSDValueType::AnimationBlock ? Default : nullptr;
    }

    // Whether an attribute changes over time, two or more time samples or spline knots, widening the times it changes over
    bool IsAnimated(const FString& AttributePath, double& InOutStart, double& InOutEnd) const
    {
        const FUSDSpec* Spec = USD::FindSpec(Stage, AttributePath);
        const FUSDValue* Samples = Spec ? USD::FindField(*Spec, TEXT("timeSamples")) : nullptr;
        const FUSDValue* Spline  = Spec ? USD::FindField(*Spec, TEXT("spline")) : nullptr;
        TArray<double> Times;
        if (Samples && Samples->Children && Samples->Children->Size() > 1)
        {
            for (int32 Index = 0; Index < Samples->Children->Size(); ++Index)
            {
                double Time = 0.0;
                Memory::Memcpy(&Time, Samples->Data.Data() + Index * static_cast<int32>(sizeof(double)), sizeof(double));
                Times.Add(Time);
            }
        }
        else if (Spline && Spline->Children && Spline->Children->Size() > 1)
        {
            for (const FUSDValue& Knot : *Spline->Children)
            {
                double Time = 0.0;
                Memory::Memcpy(&Time, Knot.Data.Data(), sizeof(double));
                Times.Add(Time);
            }
        }

        for (double Time : Times)
        {
            InOutStart = Math::Min(InOutStart, Time);
            InOutEnd   = Math::Max(InOutEnd, Time);
        }

        return !Times.IsEmpty();
    }

    // Whether an attribute's time samples hold more than one value, so a writer that repeats a value at every frame doesn't count, or a
    // spline moves it
    bool ChangesOverTime(const FString& AttributePath) const
    {
        const FUSDSpec*  Spec    = USD::FindSpec(Stage, AttributePath);
        const FUSDValue* Samples = Spec ? USD::FindField(*Spec, TEXT("timeSamples")) : nullptr;
        const FUSDValue* Spline  = Spec ? USD::FindField(*Spec, TEXT("spline")) : nullptr;
        if (Spline && Spline->Children && Spline->Children->Size() > 1)
        {
            return true;
        }

        for (int32 Index = 1; Samples && Samples->Children && Index < Samples->Children->Size(); ++Index)
        {
            const FUSDValue&     First       = (*Samples->Children)[0];
            const FUSDValue&     Sample      = (*Samples->Children)[Index];
            const TArray<uint8>& FirstBytes  = First.Data;
            const TArray<uint8>& SampleBytes = Sample.Data;
            if (Sample.Type != First.Type || SampleBytes != FirstBytes || Sample.Strings != First.Strings)
            {
                return true;
            }
        }

        return false;
    }

    // Whether every time sample of an attribute that isn't blocked has as many elements as the others
    bool HasConstantSize(const FString& AttributePath) const
    {
        const FUSDSpec*  Spec    = USD::FindSpec(Stage, AttributePath);
        const FUSDValue* Samples = Spec ? USD::FindField(*Spec, TEXT("timeSamples")) : nullptr;
        int32 Size = -1;
        for (int32 Index = 0; Samples && Samples->Children && Index < Samples->Children->Size(); ++Index)
        {
            const FUSDValue& Sample = (*Samples->Children)[Index];
            if (Sample.Type == EUSDValueType::ValueBlock)
            {
                continue;
            }

            const int32 Elements = USD::GetNumElements(Sample);
            if (Size >= 0 && Elements != Size)
            {
                return false;
            }

            Size = Elements;
        }

        return true;
    }

    // Whether a deforming mesh keeps its faces over time: its faces, holes, subsets and the indices of its normals and texture coordinates
    // don't change, and every sample of its points, normals and texture coordinates has as many values
    bool HasConstantTopology(const FString& Path, const TArray<FUSDCoordinates>& SlotCoordinates) const
    {
        TArray<FString> Fixed;
        TArray<FString> Sized;
        Fixed.Add(Path + TEXT(".faceVertexCounts"));
        Fixed.Add(Path + TEXT(".faceVertexIndices"));
        Fixed.Add(Path + TEXT(".holeIndices"));
        Fixed.Add(Path + TEXT(".primvars:normals:indices"));
        Sized.Add(Path + TEXT(".points"));
        Sized.Add(Path + TEXT(".primvars:normals"));
        Sized.Add(Path + TEXT(".normals"));
        for (const FUSDCoordinates& Coordinates : SlotCoordinates)
        {
            const FString Name = Coordinates.Primvar.IsEmpty() ? FString(TEXT("st")) : Coordinates.Primvar;
            Fixed.Add(Path + TEXT(".primvars:") + Name + TEXT(":indices"));
            Sized.Add(Path + TEXT(".primvars:") + Name);
        }

        if (const FUSDValue* Children = GetPrimField(Path, TEXT("primChildren")))
        {
            for (const FString& Name : Children->Strings)
            {
                Fixed.Add(Path + TEXT("/") + Name + TEXT(".indices"));
            }
        }

        for (const FString& Attribute : Fixed)
        {
            if (ChangesOverTime(Attribute))
            {
                return false;
            }
        }

        for (const FString& Attribute : Sized)
        {
            if (!HasConstantSize(Attribute))
            {
                return false;
            }
        }

        return true;
    }

    bool IsTransformAnimated(const FString& Path)
    {
        const FUSDValue* Order = GetValue(Path + TEXT(".xformOpOrder"));
        bool bAnimated = false;
        for (int32 Index = 0; Order && Index < Order->Strings.Size(); ++Index)
        {
            const FString& OpName = Order->Strings[Index];
            const FString  Name   = OpName.StartsWith(TEXT("!invert!")) ? OpName.SubString(8, OpName.Length() - 8) : OpName;
            bAnimated = (Name != TEXT("!resetXformStack!") && IsAnimated(Path + TEXT(".") + Name, AnimationStart, AnimationEnd)) || bAnimated;
        }

        return bAnimated;
    }

    FString GetToken(const FString& AttributePath, const CHAR_T* Fallback) const
    {
        const FUSDValue* Value = GetValue(AttributePath);
        return Value && !Value->Strings.IsEmpty() ? Value->Strings[0] : FString(Fallback);
    }

    double GetNumber(const FString& AttributePath, double Fallback) const
    {
        const FUSDValue* Value = GetValue(AttributePath);
        return Value && USD::GetNumElements(*Value) > 0 ? USD::GetComponent(*Value, 0) : Fallback;
    }

    // Every component of an attribute's value as integers, so an int4 array gives four per element
    TArray<int32> GetInts(const FString& AttributePath) const
    {
        TArray<int32>  Result;
        TArray<double> Components;
        if (const FUSDValue* Value = GetValue(AttributePath))
        {
            USD::GetComponents(*Value, Components);
            Result.Resize(Components.Size());
            for (int32 Index = 0; Index < Components.Size(); ++Index)
            {
                Result[Index] = static_cast<int32>(Components[Index]);
            }
        }

        return Result;
    }

    // The explicit targets or connections a flattened stage gives a property
    TArray<FString> GetPaths(const FString& PropertyPath, const CHAR_T* Field) const
    {
        const FUSDSpec*  Spec   = USD::FindSpec(Stage, PropertyPath);
        const FUSDValue* ListOp = Spec ? USD::FindField(*Spec, Field) : nullptr;
        return ListOp && ListOp->Children ? (*ListOp->Children)[0].Strings : TArray<FString>();
    }

    // A prim's xform ops composed as UsdGeomXformable composes them: each op's matrix, inverted for !invert!, the last op first
    FDoubleMatrix ComputeLocalTransform(const FString& Path, bool& bOutResetsStack)
    {
        bOutResetsStack = false;
        const FUSDValue* Order = GetValue(Path + TEXT(".xformOpOrder"));
        if (!Order)
        {
            return DoubleMatrix::MakeIdentity();
        }

        FDoubleMatrix Result = DoubleMatrix::MakeIdentity();
        for (int32 Index = Order->Strings.Size() - 1; Index >= 0; --Index)
        {
            FString OpName = Order->Strings[Index];
            if (OpName == TEXT("!resetXformStack!"))
            {
                bOutResetsStack = true;
                continue;
            }

            const bool bInvert = OpName.StartsWith(TEXT("!invert!"));
            if (bInvert)
            {
                OpName = OpName.SubString(8, OpName.Length() - 8);
            }

            FDoubleMatrix Op;
            if (!GetOpMatrix(Path, OpName, Op))
            {
                continue;
            }

            Result = DoubleMatrix::Multiply(Result, bInvert ? DoubleMatrix::Invert(Op) : Op);
        }

        return Result;
    }

    bool GetOpMatrix(const FString& Path, const FString& OpName, FDoubleMatrix& OutMatrix)
    {
        const FUSDValue* Value = GetValue(Path + TEXT(".") + OpName);
        if (!Value || !OpName.StartsWith(TEXT("xformOp:")))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' names the transform op %s, which has no value, so it's left out"), *Path, *OpName));
            return false;
        }

        const FString Rest   = OpName.SubString(8, OpName.Length() - 8);
        const int32   Colon  = Rest.FindChar(':');
        const FString Type   = Colon >= 0 ? Rest.SubString(0, Colon) : Rest;
        const auto    Number = [Value](int32 Index) { return USD::GetComponent(*Value, Index); };

        OutMatrix = DoubleMatrix::MakeIdentity();
        if (Type == TEXT("translate"))
        {
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                OutMatrix.M[3][Axis] = Number(Axis);
            }
        }
        else if (Type == TEXT("scale"))
        {
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                OutMatrix.M[Axis][Axis] = Number(Axis);
            }
        }
        else if (Type == TEXT("rotateX") || Type == TEXT("rotateY") || Type == TEXT("rotateZ"))
        {
            OutMatrix = MakeRotation(Type[6] - 'X', Number(0));
        }
        else if (Type.Length() == 9 && Type.StartsWith(TEXT("rotate")))
        {
            // rotateXYZ and its orders: the first axis's rotation is applied first, each by its own component of the value
            for (int32 Position = 0; Position < 3; ++Position)
            {
                const int32 Axis = Type[6 + Position] - 'X';
                OutMatrix = DoubleMatrix::Multiply(OutMatrix, MakeRotation(Axis, Number(Axis)));
            }
        }
        else if (Type == TEXT("orient"))
        {
            OutMatrix = MakeQuaternionRotation(Number(3), Number(0), Number(1), Number(2));
        }
        else if (Type == TEXT("transform"))
        {
            for (int32 Index = 0; Index < 16; ++Index)
            {
                OutMatrix.M[Index / 4][Index % 4] = Number(Index);
            }
        }
        else
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' uses the transform op %s, which isn't a UsdGeom op, so it's left out"), *Path, *OpName));
            return false;
        }

        return true;
    }

    // A transform in the stage's space to the engine's: turned to Y-up, its translation in metres, and mirrored as the flags ask
    FMatrix4 ToEngineTransform(const FDoubleMatrix& Transform) const
    {
        FDoubleMatrix Converted = DoubleMatrix::Multiply(DoubleMatrix::Multiply(UpInverse, Transform), UpRotation);
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Converted.M[3][Axis] *= MetersPerUnit;
        }

        FMatrix4 Result = ToMatrix4(Converted);
        if ((Flags & EMeshImportFlags::ForceLeftHanded) != EMeshImportFlags::None)
        {
            Result = ImportScenes::MirrorTransform(Result, 2);
        }

        if ((Flags & EMeshImportFlags::InvertAxisX) != EMeshImportFlags::None)
        {
            Result = ImportScenes::MirrorTransform(Result, 0);
        }

        return Result;
    }

    FVector3 ToEnginePoint(const double (&Point)[3], bool bPosition) const
    {
        double Result[3] = {};
        for (int32 Column = 0; Column < 3; ++Column)
        {
            for (int32 Row = 0; Row < 3; ++Row)
            {
                Result[Column] += Point[Row] * UpRotation.M[Row][Column];
            }
        }

        const double Scale = bPosition ? MetersPerUnit : 1.0;
        return FVector3(static_cast<float>(Result[0] * Scale), static_cast<float>(Result[1] * Scale), static_cast<float>(Result[2] * Scale));
    }

    // Whether the default traversal reaches a prim: active, defined rather than only overridden, and not a class; a prototype is drawn through
    // its instancer whatever its specifier
    bool IsImported(const FString& Path) const
    {
        const FUSDValue* Specifier = GetPrimField(Path, TEXT("specifier"));
        const FUSDValue* Active    = GetPrimField(Path, TEXT("active"));
        const bool bDefined = Specifier && !Specifier->Data.IsEmpty() && Specifier->Data[0] == static_cast<uint8>(EUSDSpecifier::Def);
        return (bDefined || bInPrototype) && !(Active && !Active->Data.IsEmpty() && Active->Data[0] == 0);
    }

    // A rotation for row vectors as a quaternion (x, y, z, w)
    static void ToQuaternion(const FDoubleMatrix& Matrix, double (&OutQuaternion)[4])
    {
        const double Trace = Matrix.M[0][0] + Matrix.M[1][1] + Matrix.M[2][2];
        if (Trace > 0.0)
        {
            const double Scale = std::sqrt(Trace + 1.0) * 2.0;
            OutQuaternion[0] = (Matrix.M[1][2] - Matrix.M[2][1]) / Scale;
            OutQuaternion[1] = (Matrix.M[2][0] - Matrix.M[0][2]) / Scale;
            OutQuaternion[2] = (Matrix.M[0][1] - Matrix.M[1][0]) / Scale;
            OutQuaternion[3] = 0.25 * Scale;
        }
        else if (Matrix.M[0][0] > Matrix.M[1][1] && Matrix.M[0][0] > Matrix.M[2][2])
        {
            const double Scale = std::sqrt(1.0 + Matrix.M[0][0] - Matrix.M[1][1] - Matrix.M[2][2]) * 2.0;
            OutQuaternion[0] = 0.25 * Scale;
            OutQuaternion[1] = (Matrix.M[0][1] + Matrix.M[1][0]) / Scale;
            OutQuaternion[2] = (Matrix.M[2][0] + Matrix.M[0][2]) / Scale;
            OutQuaternion[3] = (Matrix.M[1][2] - Matrix.M[2][1]) / Scale;
        }
        else if (Matrix.M[1][1] > Matrix.M[2][2])
        {
            const double Scale = std::sqrt(1.0 + Matrix.M[1][1] - Matrix.M[0][0] - Matrix.M[2][2]) * 2.0;
            OutQuaternion[0] = (Matrix.M[0][1] + Matrix.M[1][0]) / Scale;
            OutQuaternion[1] = 0.25 * Scale;
            OutQuaternion[2] = (Matrix.M[1][2] + Matrix.M[2][1]) / Scale;
            OutQuaternion[3] = (Matrix.M[2][0] - Matrix.M[0][2]) / Scale;
        }
        else
        {
            const double Scale = std::sqrt(1.0 + Matrix.M[2][2] - Matrix.M[0][0] - Matrix.M[1][1]) * 2.0;
            OutQuaternion[0] = (Matrix.M[2][0] + Matrix.M[0][2]) / Scale;
            OutQuaternion[1] = (Matrix.M[1][2] + Matrix.M[2][1]) / Scale;
            OutQuaternion[2] = 0.25 * Scale;
            OutQuaternion[3] = (Matrix.M[0][1] - Matrix.M[1][0]) / Scale;
        }
    }

    // The change of basis from the stage's space to the engine's: up axis, then the mirrors the flags ask for
    FDoubleMatrix GetEngineBasis() const
    {
        FDoubleMatrix Basis = UpRotation;
        for (int32 Row = 0; Row < 3; ++Row)
        {
            Basis.M[Row][2] *= (Flags & EMeshImportFlags::ForceLeftHanded) != EMeshImportFlags::None ? -1.0 : 1.0;
            Basis.M[Row][0] *= (Flags & EMeshImportFlags::InvertAxisX) != EMeshImportFlags::None ? -1.0 : 1.0;
        }

        return Basis;
    }

    // A native instance as an instance of its prototype: the first instance of each prototype converts its children once, under a prototype
    // root beneath an instancer node at the scene's root, and every instance is placed by its world transform, scaled, then rotated, then
    // positioned as an instance list holds them. A transform that shears can't be held that way, so that instance keeps its own copy
    bool PlaceInstance(const FString& Path, int32 Prototype, const FDoubleMatrix& World, bool& bOutPlaced, FString& OutError)
    {
        bOutPlaced = false;
        double Scale[3];
        FDoubleMatrix Rotation = DoubleMatrix::MakeIdentity();
        for (int32 Row = 0; Row < 3; ++Row)
        {
            Scale[Row] = std::sqrt(World.M[Row][0] * World.M[Row][0] + World.M[Row][1] * World.M[Row][1] + World.M[Row][2] * World.M[Row][2]);
            if (Scale[Row] < 1e-12)
            {
                ++NumExpandedInstances;
                return true;
            }

            for (int32 Column = 0; Column < 3; ++Column)
            {
                Rotation.M[Row][Column] = World.M[Row][Column] / Scale[Row];
            }
        }

        for (int32 Row = 0; Row < 3; ++Row)
        {
            const int32  Next = (Row + 1) % 3;
            const double Dot  = Rotation.M[Row][0] * Rotation.M[Next][0] + Rotation.M[Row][1] * Rotation.M[Next][1] + Rotation.M[Row][2] * Rotation.M[Next][2];
            if (std::fabs(Dot) > 1e-6)
            {
                ++NumExpandedInstances;
                return true;
            }
        }

        // A mirroring transform is a negative scale along X with a proper rotation
        const double Determinant = Rotation.M[0][0] * (Rotation.M[1][1] * Rotation.M[2][2] - Rotation.M[1][2] * Rotation.M[2][1]) -
                                   Rotation.M[0][1] * (Rotation.M[1][0] * Rotation.M[2][2] - Rotation.M[1][2] * Rotation.M[2][0]) +
                                   Rotation.M[0][2] * (Rotation.M[1][0] * Rotation.M[2][1] - Rotation.M[1][1] * Rotation.M[2][0]);
        if (Determinant < 0.0)
        {
            Scale[0] = -Scale[0];
            for (int32 Column = 0; Column < 3; ++Column)
            {
                Rotation.M[0][Column] = -Rotation.M[0][Column];
            }
        }

        int32* Instancer = NativeInstancers.Find(Prototype);
        if (!Instancer)
        {
            FImportNode InstancerNode;
            InstancerNode.Name = GetName(Path) + TEXT("_Instances");
            const int32 InstancerNodeIndex = Scene.Nodes.Size();
            Scene.Nodes.Add(::Move(InstancerNode));

            FImportNode Root;
            Root.Name       = GetName(Path);
            Root.Parent     = InstancerNodeIndex;
            Root.bPrototype = true;
            const int32 RootIndex = Scene.Nodes.Size();
            Scene.Nodes.Add(::Move(Root));

            bInPrototype = true;
            for (const FString& Name : GetPrimField(Path, TEXT("primChildren"))->Strings)
            {
                if (!ConvertPrim(Path + TEXT("/") + Name, RootIndex, DoubleMatrix::MakeIdentity(), OutError))
                {
                    bInPrototype = false;
                    return false;
                }
            }

            bInPrototype = false;

            FImportInstancer Native;
            Native.Name = GetName(Path);
            Native.Node = InstancerNodeIndex;
            Native.Prototypes.Add(RootIndex);
            NativeInstancers.Add(Prototype, Scene.Instancers.Size());
            Scene.Instancers.Add(::Move(Native));
            Instancer = NativeInstancers.Find(Prototype);
        }

        // Rotation and scale conjugated by the change of basis, which only permutes and flips the axes
        const FDoubleMatrix Basis        = GetEngineBasis();
        const FDoubleMatrix BasisInverse = DoubleMatrix::Invert(Basis);
        FDoubleMatrix Scaling = DoubleMatrix::MakeIdentity();
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Scaling.M[Axis][Axis] = Scale[Axis];
        }

        const FDoubleMatrix Turned = DoubleMatrix::Multiply(DoubleMatrix::Multiply(BasisInverse, Rotation), Basis);
        const FDoubleMatrix Scaled = DoubleMatrix::Multiply(DoubleMatrix::Multiply(BasisInverse, Scaling), Basis);
        double Quaternion[4];
        ToQuaternion(Turned, Quaternion);

        double Moved[3] = {};
        for (int32 Column = 0; Column < 3; ++Column)
        {
            for (int32 Row = 0; Row < 3; ++Row)
            {
                Moved[Column] += World.M[3][Row] * Basis.M[Row][Column];
            }
        }

        FImportInstancer& Native = Scene.Instancers[*Instancer];
        Native.ProtoIndices.Add(0);
        Native.Positions.Add(FVector3(static_cast<float>(Moved[0] * MetersPerUnit), static_cast<float>(Moved[1] * MetersPerUnit), static_cast<float>(Moved[2] * MetersPerUnit)));
        Native.Orientations.Add(FVector4(static_cast<float>(Quaternion[0]), static_cast<float>(Quaternion[1]), static_cast<float>(Quaternion[2]), static_cast<float>(Quaternion[3])));
        Native.Scales.Add(FVector3(static_cast<float>(Scaled.M[0][0]), static_cast<float>(Scaled.M[1][1]), static_cast<float>(Scaled.M[2][2])));
        ++NumNativeInstances;
        bOutPlaced = true;
        return true;
    }

    // A PointInstancer: its node, its prototypes converted under it with their roots' own transforms, and its instances in its space, as
    // UsdGeomPointInstancer places them: scaled, then oriented, then positioned, those with invisible or inactive ids left out
    bool ConvertInstancer(const FString& Path, int32 Parent, const FDoubleMatrix& ParentWorld, FString& OutError)
    {
        TRACE_SCOPE(TEXT("USD: instancer"));
        bool       bResetsStack = false;
        FDoubleMatrix Local        = ComputeLocalTransform(Path, bResetsStack);
        if (bResetsStack)
        {
            Local = DoubleMatrix::Multiply(Local, DoubleMatrix::Invert(ParentWorld));
        }

        FImportNode InstancerNode;
        InstancerNode.Name           = GetName(Path);
        InstancerNode.Parent         = Parent;
        InstancerNode.LocalTransform = ToEngineTransform(Local);
        InstancerNode.bPrototype     = bInPrototype;
        const int32 NodeIndex = Scene.Nodes.Size();
        Scene.Nodes.Add(::Move(InstancerNode));

        // Left out, an instancer keeps its node alone, so the paths of the nodes around it stay
        if (!IsIncluded(EMeshImportFlags::ExcludeInstancers))
        {
            return true;
        }

        FImportInstancer Instancer;
        Instancer.Name = GetName(Path);
        Instancer.Node = NodeIndex;

        // Each prototype's subtree, its root's transform kept and its ancestors' between it and the instancer left out
        const TArray<FString> PrototypePaths = GetPaths(Path + TEXT(".prototypes"), TEXT("targetPaths"));
        TArray<int32> PrototypeIndices;
        const bool bWasInPrototype = bInPrototype;
        bInPrototype = true;
        for (const FString& PrototypePath : PrototypePaths)
        {
            const int32 First = Scene.Nodes.Size();
            if (!ConvertPrim(PrototypePath, NodeIndex, DoubleMatrix::MakeIdentity(), OutError))
            {
                bInPrototype = bWasInPrototype;
                return false;
            }

            PrototypeIndices.Add(Scene.Nodes.Size() > First ? Instancer.Prototypes.Size() : -1);
            if (Scene.Nodes.Size() > First)
            {
                Instancer.Prototypes.Add(First);
            }
        }

        bInPrototype = bWasInPrototype;

        // Children that aren't prototypes and hold none are converted as any others
        if (const FUSDValue* Children = GetPrimField(Path, TEXT("primChildren")))
        {
            const TArray<FString> Names = Children->Strings;
            for (const FString& Name : Names)
            {
                const FString ChildPath = Path + TEXT("/") + Name;
                bool bHoldsPrototype = false;
                for (const FString& PrototypePath : PrototypePaths)
                {
                    bHoldsPrototype = bHoldsPrototype || PrototypePath == ChildPath || PrototypePath.StartsWith(ChildPath + TEXT("/"));
                }

                if (!bHoldsPrototype && !ConvertPrim(ChildPath, NodeIndex, DoubleMatrix::Multiply(Local, ParentWorld), OutError))
                {
                    return false;
                }
            }
        }

        const TArray<int32> ProtoIndices = GetInts(Path + TEXT(".protoIndices"));
        const FUSDValue*    Positions    = GetValue(Path + TEXT(".positions"));
        const FUSDValue*    Orientations = GetValue(Path + TEXT(".orientations"));
        const FUSDValue*    Scales       = GetValue(Path + TEXT(".scales"));
        if (!Orientations)
        {
            Orientations = GetValue(Path + TEXT(".orientationsf"));
        }

        const int32 NumInstances = ProtoIndices.Size();
        if (!Positions || USD::GetNumElements(*Positions) != NumInstances)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has %d prototype indices but not as many positions, so it places nothing"), *Path, NumInstances));
            Scene.Instancers.Add(::Move(Instancer));
            return true;
        }

        const bool bOrientations = Orientations && USD::GetNumElements(*Orientations) == NumInstances;
        const bool bScales       = Scales && USD::GetNumElements(*Scales) == NumInstances;
        if ((Orientations && !bOrientations) || (Scales && !bScales))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has %d instances but %s, so they're left %s"), *Path, NumInstances,
                                                  Orientations && !bOrientations ? TEXT("not as many orientations") : TEXT("not as many scales"),
                                                  Orientations && !bOrientations ? TEXT("unturned") : TEXT("unscaled")));
        }

        // The ids instances are hidden or deactivated by, which are their indices unless the instancer authors ids
        TArray<int64> Ids;
        if (const FUSDValue* IdValues = GetValue(Path + TEXT(".ids")))
        {
            for (int32 Index = 0; Index < USD::GetNumElements(*IdValues); ++Index)
            {
                Ids.Add(static_cast<int64>(USD::GetComponent(*IdValues, Index)));
            }
        }

        TArray<int64> Excluded;
        if (const FUSDValue* Invisible = GetValue(Path + TEXT(".invisibleIds")))
        {
            for (int32 Index = 0; Index < USD::GetNumElements(*Invisible); ++Index)
            {
                Excluded.Add(static_cast<int64>(USD::GetComponent(*Invisible, Index)));
            }
        }

        if (const FUSDValue* Inactive = GetPrimField(Path, TEXT("inactiveIds")))
        {
            const FUSDValue& Items = (*Inactive->Children)[0];
            for (int32 Index = 0; Index < USD::GetNumElements(Items); ++Index)
            {
                Excluded.Add(static_cast<int64>(USD::GetComponent(Items, Index)));
            }
        }

        Excluded.Sort();
        const FDoubleMatrix Basis        = GetEngineBasis();
        const FDoubleMatrix BasisInverse = DoubleMatrix::Invert(Basis);
        int32 NumDropped = 0;
        for (int32 Index = 0; Index < NumInstances; ++Index)
        {
            const int64 Id = Ids.Size() == NumInstances ? Ids[Index] : Index;
            const int32 Prototype = ProtoIndices[Index] >= 0 && ProtoIndices[Index] < PrototypeIndices.Size() ? PrototypeIndices[ProtoIndices[Index]] : -1;
            if (Prototype < 0 || std::binary_search(Excluded.Data(), Excluded.Data() + Excluded.Size(), Id))
            {
                NumDropped += Prototype < 0 ? 1 : 0;
                continue;
            }

            // Rotation and scale conjugated by the change of basis, which only permutes and flips the axes, so a negative scale, a mirrored
            // instance, keeps its sign
            FDoubleMatrix Rotation = bOrientations
                ? MakeQuaternionRotation(USD::GetComponent(*Orientations, Index * 4 + 3), USD::GetComponent(*Orientations, Index * 4), USD::GetComponent(*Orientations, Index * 4 + 1), USD::GetComponent(*Orientations, Index * 4 + 2))
                : DoubleMatrix::MakeIdentity();
            FDoubleMatrix Scale = DoubleMatrix::MakeIdentity();
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                Scale.M[Axis][Axis] = bScales ? USD::GetComponent(*Scales, Index * 3 + Axis) : 1.0;
            }

            Rotation = DoubleMatrix::Multiply(DoubleMatrix::Multiply(BasisInverse, Rotation), Basis);
            Scale    = DoubleMatrix::Multiply(DoubleMatrix::Multiply(BasisInverse, Scale), Basis);

            double Quaternion[4];
            ToQuaternion(Rotation, Quaternion);
            const double Position[3] = { USD::GetComponent(*Positions, Index * 3), USD::GetComponent(*Positions, Index * 3 + 1), USD::GetComponent(*Positions, Index * 3 + 2) };
            double Moved[3] = {};
            for (int32 Column = 0; Column < 3; ++Column)
            {
                for (int32 Row = 0; Row < 3; ++Row)
                {
                    Moved[Column] += Position[Row] * Basis.M[Row][Column];
                }
            }

            Instancer.ProtoIndices.Add(Prototype);
            Instancer.Positions.Add(FVector3(static_cast<float>(Moved[0] * MetersPerUnit), static_cast<float>(Moved[1] * MetersPerUnit), static_cast<float>(Moved[2] * MetersPerUnit)));
            Instancer.Orientations.Add(FVector4(static_cast<float>(Quaternion[0]), static_cast<float>(Quaternion[1]), static_cast<float>(Quaternion[2]), static_cast<float>(Quaternion[3])));
            Instancer.Scales.Add(FVector3(static_cast<float>(Scale.M[0][0]), static_cast<float>(Scale.M[1][1]), static_cast<float>(Scale.M[2][2])));
        }

        if (NumDropped > 0)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' places %d instances of prototypes it can't import, which are left out"), *Path, NumDropped));
        }

        TotalInstances += Instancer.ProtoIndices.Size();
        Scene.Instancers.Add(::Move(Instancer));
        return true;
    }

    bool ConvertPrim(const FString& Path, int32 Parent, const FDoubleMatrix& ParentWorld, FString& OutError)
    {
        if (!IsImported(Path))
        {
            return true;
        }

        // A skeleton is read for the meshes it skins and the animation posing it, and left out with both
        const FString TypeName = GetPrimToken(Path, TEXT("typeName"));
        if (TypeName == TEXT("Skeleton"))
        {
            if (IsIncluded(EMeshImportFlags::ExcludeSkinnedMeshes) || IsIncluded(EMeshImportFlags::ExcludeAnimations))
            {
                FindSkeleton(Path);
            }

            return true;
        }

        if (TypeName == TEXT("Material") || TypeName == TEXT("Shader") || TypeName == TEXT("NodeGraph") || TypeName == TEXT("GeomSubset") ||
            TypeName == TEXT("SkelAnimation") || TypeName == TEXT("BlendShape"))
        {
            return true;
        }

        // An invisible prim hides everything under it; a proxy or a guide, or one its purpose's visibility hides, is left out on its own,
        // its node kept only for children that are shown
        const bool bKeepInvisible = (Flags & EMeshImportFlags::KeepInvisible) != EMeshImportFlags::None;
        if (!bKeepInvisible && IsImageable(Path) && GetToken(Path + TEXT(".visibility"), TEXT("inherited")) == TEXT("invisible"))
        {
            ++NumInvisible;
            return true;
        }

        // A purpose kept shows by its own visibility, as UsdGeomImageable::ComputeEffectiveVisibility has it; proxies and guides left out are
        // counted, as they're left out unless asked for, and the render purpose left out isn't
        const FString Purpose = ComputePurpose(Path);
        const bool    bProxy  = Purpose == TEXT("proxy");
        const bool    bGuide  = Purpose == TEXT("guide");
        const bool    bRender = Purpose == TEXT("render");
        const bool    bKept   = bProxy ? (Flags & EMeshImportFlags::KeepProxies) != EMeshImportFlags::None : bGuide ? (Flags & EMeshImportFlags::KeepGuides) != EMeshImportFlags::None :
                                !bRender || IsIncluded(EMeshImportFlags::ExcludeRenderPurpose);
        bool bShown = true;
        if (!bKept)
        {
            NumProxiesAndGuides += bProxy || bGuide ? 1 : 0;
            bShown = false;
        }
        else if ((bProxy || bGuide || bRender) && !bKeepInvisible && ComputePurposeVisibility(Path, Purpose) == TEXT("invisible"))
        {
            ++NumInvisible;
            bShown = false;
        }

        if (TypeName == TEXT("PointInstancer"))
        {
            if (!bShown)
            {
                return true;
            }

            NumInstancers += IsIncluded(EMeshImportFlags::ExcludeInstancers) ? 1 : 0;
            return ConvertInstancer(Path, Parent, ParentWorld, OutError);
        }

        bool       bResetsStack = false;
        FDoubleMatrix Local        = ComputeLocalTransform(Path, bResetsStack);
        if (bResetsStack)
        {
            Local = DoubleMatrix::Multiply(Local, DoubleMatrix::Invert(ParentWorld));
        }

        const FDoubleMatrix World = DoubleMatrix::Multiply(Local, ParentWorld);

        FImportNode Node;
        Node.Name           = GetName(Path);
        Node.Parent         = Parent;
        Node.LocalTransform = ToEngineTransform(Local);
        Node.bPrototype     = bInPrototype;

        // Cameras and lights look down their own -Z axis, which turning the stage upright mustn't turn with it; a prim with children gets the
        // turn on a node of its own, so the children keep their place
        const bool       bLooksDownZ  = TypeName == TEXT("Camera") || TypeName == TEXT("DistantLight") || TypeName == TEXT("SphereLight") || TypeName == TEXT("DiskLight") ||
                                        TypeName == TEXT("RectLight") || TypeName == TEXT("CylinderLight");
        const FUSDValue* ChildNames   = GetPrimField(Path, TEXT("primChildren"));
        const bool       bHasChildren = ChildNames && !ChildNames->Strings.IsEmpty();
        FImportNode*     Looker       = &Node;
        FImportNode      LookerNode;
        if (bLooksDownZ && !bUpright)
        {
            if (bHasChildren)
            {
                LookerNode.Name           = Node.Name;
                LookerNode.LocalTransform = ToEngineTransform(UpRotation);
                LookerNode.bPrototype     = bInPrototype;
                Looker = &LookerNode;
            }
            else
            {
                Node.LocalTransform = ToEngineTransform(DoubleMatrix::Multiply(UpRotation, Local));
            }
        }

        if (!bShown)
        {
            // Left out, and counted above
        }
        else if (TypeName == TEXT("Mesh"))
        {
            if (!ConvertMesh(Path, Node, OutError))
            {
                return false;
            }
        }
        else if (TypeName == TEXT("Camera"))
        {
            Looker->Camera = IsIncluded(EMeshImportFlags::ExcludeCameras) ? ConvertCamera(Path) : -1;
        }
        else if (TypeName == TEXT("DistantLight") || TypeName == TEXT("SphereLight") || TypeName == TEXT("DiskLight") || TypeName == TEXT("RectLight") ||
                 TypeName == TEXT("CylinderLight"))
        {
            Looker->Light = IsIncluded(EMeshImportFlags::ExcludeLights) ? ConvertLight(Path, TypeName) : -1;
        }
        else if (!IsIncluded(EMeshImportFlags::ExcludeLights) && (TypeName.EndsWith(TEXT("Light")) || TypeName.EndsWith(TEXT("LightFilter")) || TypeName == TEXT("DomeLight_1")))
        {
            // Left out with the lights: a dome light's sky, the light geometry gives off, portals and the lights the import doesn't read
        }
        else if (TypeName == TEXT("DomeLight") || TypeName == TEXT("DomeLight_1"))
        {
            ConvertDomeLight(Path, TypeName, World);
        }
        else if (TypeName == TEXT("GeometryLight"))
        {
            // Its geometry gives off its light, now if converted already or else when it is
            for (const FString& Target : USD::GetForwardedTargets(Stage, Path + TEXT(".geometry")))
            {
                if (const int32* Gprim = GprimNodes.Find(Target))
                {
                    MakeEmissive(*Gprim, Path);
                }
                else
                {
                    PendingGeometryLights.Add(Target, Path);
                }
            }
        }
        else if (TypeName == TEXT("PortalLight"))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' is a portal, which only guides a dome light's sampling, so it's left out"), *Node.Name));
        }
        else if (TypeName.EndsWith(TEXT("Light")) || TypeName.EndsWith(TEXT("LightFilter")))
        {
            ++NumOtherLights;
        }
        else if (TypeName == TEXT("Cube") || TypeName == TEXT("Sphere") || TypeName == TEXT("Cylinder") || TypeName == TEXT("Cylinder_1") || TypeName == TEXT("Cone") ||
                 TypeName == TEXT("Capsule") || TypeName == TEXT("Capsule_1") || TypeName == TEXT("Plane"))
        {
            FUSDGeneratedMesh Generated;
            GenerateGprim(Path, TypeName, Generated);
            if (!ConvertMesh(Path, Node, OutError, &Generated))
            {
                return false;
            }
        }
        else if (TypeName == TEXT("NurbsPatch"))
        {
            if (!ConvertNurbsPatch(Path, Node, OutError))
            {
                return false;
            }
        }
        else if (TypeName == TEXT("TetMesh"))
        {
            if (!ConvertTetMesh(Path, Node, OutError))
            {
                return false;
            }
        }
        else if (TypeName == TEXT("Volume"))
        {
            Node.Volume = IsIncluded(EMeshImportFlags::ExcludeVolumes) ? ConvertVolume(Path, Node.Name) : -1;
        }
        else if (TypeName == TEXT("BasisCurves") || TypeName == TEXT("NurbsCurves") || TypeName == TEXT("HermiteCurves") || TypeName == TEXT("Points") ||
                 TypeName.StartsWith(TEXT("ParticleField")))
        {
            ++NumOtherGprims;
        }

        const int32 NodeIndex = Scene.Nodes.Size();
        Scene.Nodes.Add(::Move(Node));
        if (Scene.Nodes[NodeIndex].Mesh >= 0)
        {
            GprimNodes.Add(Path, NodeIndex);
            const FString* GeometryLight = PendingGeometryLights.Find(Path);
            if (IsIncluded(EMeshImportFlags::ExcludeLights) && (HasAppliedSchema(Path, TEXT("MeshLightAPI")) || GeometryLight))
            {
                MakeEmissive(NodeIndex, GeometryLight ? *GeometryLight : Path);
            }
        }

        if (const int32* Skeleton = SkinnedPrims.Find(Path))
        {
            SkeletonEntries[*Skeleton].SkinnedNodes.Add(NodeIndex);
        }

        if (Looker == &LookerNode)
        {
            LookerNode.Parent = NodeIndex;
            Scene.Nodes.Add(::Move(LookerNode));
        }

        // A native instance's children are its prototype's, imported once and placed through an instance list; one inside a prototype is
        // part of it
        // part of it. Left out with the instancers, its children are too
        const int32* Prototype = bShown && bHasChildren && !bInPrototype ? Composition.InstancePrototypes.Find(Path) : nullptr;
        bool bPlaced = Prototype && !IsIncluded(EMeshImportFlags::ExcludeInstancers);
        if (Prototype && !bPlaced && !PlaceInstance(Path, *Prototype, World, bPlaced, OutError))
        {
            return false;
        }

        if (bHasChildren && !bPlaced)
        {
            const TArray<FString> Names = ChildNames->Strings;
            for (const FString& Name : Names)
            {
                if (!ConvertPrim(Path == TEXT("/") ? FString(TEXT("/")) + Name : Path + TEXT("/") + Name, NodeIndex, World, OutError))
                {
                    return false;
                }
            }
        }

        // A prim left out whose children were too leaves no node
        const int32 OwnNodes = Looker == &LookerNode ? 2 : 1;
        if (!bShown && Scene.Nodes.Size() == NodeIndex + OwnNodes)
        {
            Scene.Nodes.Pop();
            if (OwnNodes == 2)
            {
                Scene.Nodes.Pop();
            }
        }

        if (Scene.Nodes.Size() > NodeIndex && IsIncluded(EMeshImportFlags::ExcludeAnimations) && IsTransformAnimated(Path))
        {
            AnimatedNodes.Add(NodeIndex);
        }

        return true;
    }

    bool HasAppliedSchemaInstance(const FString& Path, const CHAR_T* Schema, const FString& Instance) const
    {
        const FUSDValue* Schemas = GetPrimField(Path, TEXT("apiSchemas"));
        const FString    Name    = FString(Schema) + TEXT(":") + Instance;
        return Schemas && Schemas->Children && (*Schemas->Children)[0].Strings.Contains(Name);
    }

    // Whether the prim's composed apiSchemas apply a schema, any instance of a multiple-apply one included
    bool HasAppliedSchema(const FString& Path, const CHAR_T* Schema) const
    {
        const FUSDValue* Schemas = GetPrimField(Path, TEXT("apiSchemas"));
        if (!Schemas || !Schemas->Children)
        {
            return false;
        }

        for (const FString& Name : (*Schemas->Children)[0].Strings)
        {
            if (Name == Schema || Name.StartsWith(FString(Schema) + TEXT(":")))
            {
                return true;
            }
        }

        return false;
    }

    bool IsIncluded(EMeshImportFlags Exclusion) const
    {
        return (Flags & Exclusion) == EMeshImportFlags::None;
    }

    // Where a warning about textures goes: nowhere when they're left out, or the materials that read them are
    TArray<FString>& GetTextureWarnings()
    {
        return IsIncluded(EMeshImportFlags::ExcludeMaterials) && IsIncluded(EMeshImportFlags::ExcludeTextures) ? Scene.Warnings : Unheard;
    }

    // A light's input, read from its inputs: name or, in files older than UsdLux's connectable inputs, its plain name
    double GetLightNumber(const FString& Path, const CHAR_T* Name, double Fallback) const
    {
        const FString Input = Path + TEXT(".inputs:") + Name;
        return USD::FindSpec(Stage, Input) ? GetNumber(Input, Fallback) : GetNumber(Path + TEXT(".") + Name, Fallback);
    }

    // A gprim that gives off light, through MeshLightAPI or a GeometryLight naming it: each of its slots an emissive copy of its material, the
    // light's colour its emission's colour and its intensity times two to its exposure, the luminance in nits, its emission's intensity
    void MakeEmissive(int32 NodeIndex, const FString& LightPath)
    {
        double Color[4] = { 1.0, 1.0, 1.0, 1.0 };
        ReadVector4(LightPath + (USD::FindSpec(Stage, LightPath + TEXT(".inputs:color")) ? FString(TEXT(".inputs:color")) : FString(TEXT(".color"))), Color);
        FVector3 Emission(static_cast<float>(Color[0]), static_cast<float>(Color[1]), static_cast<float>(Color[2]));
        if (GetLightNumber(LightPath, TEXT("enableColorTemperature"), 0.0) != 0.0)
        {
            const FVector3 Tint = GetBlackbodyColor(static_cast<float>(GetLightNumber(LightPath, TEXT("colorTemperature"), 6500.0)));
            Emission = FVector3(Emission.X * Tint.X, Emission.Y * Tint.Y, Emission.Z * Tint.Z);
        }

        if (GetLightNumber(LightPath, TEXT("normalize"), 0.0) != 0.0)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' normalizes its light by its area, which the import leaves out, so it gives off its intensity unnormalized"), *LightPath));
        }

        const float Intensity = static_cast<float>(GetLightNumber(LightPath, TEXT("intensity"), 1.0) * std::pow(2.0, GetLightNumber(LightPath, TEXT("exposure"), 0.0)));
        FImportNode& Node     = Scene.Nodes[NodeIndex];
        if (Node.Materials.IsEmpty())
        {
            Node.Materials.Add(-1);
        }

        for (int32& Slot : Node.Materials)
        {
            FImportMaterial Material = Slot >= 0 ? Scene.Materials[Slot] : FImportMaterial();
            if (Slot < 0)
            {
                Material.Diffuse       = FVector3(0.18f, 0.18f, 0.18f);
                Material.Roughness     = 0.5f;
                Material.Metallic      = 0.0f;
                Material.MaterialFlags = EMaterialFlags::NormalMapPositiveY;
                Material.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute();
            }

            Material.Name              = (Slot >= 0 ? Material.Name : Node.Name) + TEXT("_") + GetName(LightPath) + TEXT("Light");
            Material.EmissiveColor     = Emission;
            Material.EmissiveIntensity = Intensity;
            Slot = Scene.Materials.Size();
            Scene.Materials.Add(::Move(Material));
        }
    }

    // A camera as UsdGeomCamera defines one: its field of view from its focal length and apertures, which share their unit, and its clipping
    // range in stage units
    int32 ConvertCamera(const FString& Path)
    {
        const double FocalLength = GetNumber(Path + TEXT(".focalLength"), 50.0);
        const double Horizontal  = GetNumber(Path + TEXT(".horizontalAperture"), 20.955);
        const double Vertical    = GetNumber(Path + TEXT(".verticalAperture"), 15.2908);
        const FUSDValue* Clipping = GetValue(Path + TEXT(".clippingRange"));

        FImportCamera& Camera = Scene.Cameras.Emplace();
        Camera.Name          = GetName(Path);
        Camera.bOrthographic = GetToken(Path + TEXT(".projection"), TEXT("perspective")) == TEXT("orthographic");
        Camera.VerticalFov   = static_cast<float>(2.0 * std::atan(Vertical / (2.0 * FocalLength)));
        Camera.AspectRatio   = static_cast<float>(Horizontal / Vertical);
        Camera.NearPlane     = static_cast<float>((Clipping ? USD::GetComponent(*Clipping, 0) : 1.0) * MetersPerUnit);
        Camera.FarPlane      = static_cast<float>((Clipping ? USD::GetComponent(*Clipping, 1) : 1000000.0) * MetersPerUnit);

        // An orthographic camera's apertures are tenths of a stage unit across
        Camera.OrthographicWidth  = static_cast<float>(Horizontal * 0.1 * 0.5 * MetersPerUnit);
        Camera.OrthographicHeight = static_cast<float>(Vertical * 0.1 * 0.5 * MetersPerUnit);
        return Scene.Cameras.Size() - 1;
    }

    // A distant light as a directional one in lux and a sphere light as a point light in candela, a spot light when it's shaped into a cone,
    // with UsdLux's quantities: the intensity is the luminance in nits, divided by the light's size when normalized; a sphere seen from afar
    // shines its luminance through its silhouette, and a distant light through the solid angle of its disc
    int32 ConvertLight(const FString& Path, const FString& TypeName)
    {
        FImportLight& Light = Scene.Lights.Emplace();
        Light.Name = GetName(Path);

        double Color[4] = { 1.0, 1.0, 1.0, 1.0 };
        ReadVector4(Path + (USD::FindSpec(Stage, Path + TEXT(".inputs:color")) ? FString(TEXT(".inputs:color")) : FString(TEXT(".color"))), Color);
        Light.Color = FVector3(static_cast<float>(Color[0]), static_cast<float>(Color[1]), static_cast<float>(Color[2]));
        if (GetLightNumber(Path, TEXT("enableColorTemperature"), 0.0) != 0.0)
        {
            const FVector3 Tint = GetBlackbodyColor(static_cast<float>(GetLightNumber(Path, TEXT("colorTemperature"), 6500.0)));
            Light.Color = FVector3(Light.Color.X * Tint.X, Light.Color.Y * Tint.Y, Light.Color.Z * Tint.Z);
        }

        if (const FUSDSpec* Filters = USD::FindSpec(Stage, Path + TEXT(".light:filters")))
        {
            const FUSDValue* Targets = USD::FindField(*Filters, TEXT("targetPaths"));
            if (Targets && Targets->Children && !(*Targets->Children)[0].Strings.IsEmpty())
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has light filters, which the import leaves out"), *Light.Name));
            }
        }

        for (const CHAR_T* Unsupported : { TEXT("shaping:ies:file"), TEXT("texture:file") })
        {
            if (USD::FindSpec(Stage, Path + TEXT(".inputs:") + Unsupported))
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' shapes its light with %s, which the import leaves out"), *Light.Name, Unsupported));
            }
        }

        const bool   bNormalize = GetLightNumber(Path, TEXT("normalize"), 0.0) != 0.0;
        const double Luminance  = GetLightNumber(Path, TEXT("intensity"), TypeName == TEXT("DistantLight") ? 50000.0 : 1.0) * std::pow(2.0, GetLightNumber(Path, TEXT("exposure"), 0.0));
        if (TypeName == TEXT("DistantLight"))
        {
            const double HalfAngle = Math::Clamp(GetLightNumber(Path, TEXT("angle"), 0.53) * DegreesToRadians * 0.5, 0.0, Pi);
            const double Sine      = std::sin(HalfAngle);
            const double SolidSize = HalfAngle <= Pi * 0.5 ? Sine * Sine * Pi : (2.0 - Sine * Sine) * Pi;

            Light.Type      = EImportLightType::Directional;
            Light.Shape     = EImportLightShape::Distant;
            Light.Angle     = static_cast<float>(2.0 * HalfAngle);
            Light.Intensity = static_cast<float>(bNormalize || HalfAngle <= 0.0 ? Luminance : Luminance * SolidSize);
            return Scene.Lights.Size() - 1;
        }

        // The candela the emitter gives seen face on: its luminance through its silhouette, or its intensity over its area times that
        // silhouette when normalized; an emitter of no size is taken as one of unit area
        double Area       = 0.0;
        double Silhouette = 0.0;
        const double Radius = GetLightNumber(Path, TEXT("radius"), 0.5) * MetersPerUnit;
        if (TypeName == TEXT("SphereLight"))
        {
            Light.Type   = EImportLightType::Point;
            Light.Shape  = GetLightNumber(Path, TEXT("treatAsPoint"), 0.0) != 0.0 || Radius <= 0.0 ? EImportLightShape::Point : EImportLightShape::Sphere;
            Light.Radius = static_cast<float>(Radius);
            Area         = 4.0 * Pi * Radius * Radius;
            Silhouette   = Pi * Radius * Radius;
        }
        else if (TypeName == TEXT("DiskLight"))
        {
            Light.Type           = EImportLightType::Spot;
            Light.Shape          = EImportLightShape::Disk;
            Light.Radius         = static_cast<float>(Radius);
            Light.OuterConeAngle = static_cast<float>(0.5 * Pi);
            Light.InnerConeAngle = Light.OuterConeAngle;
            Area                 = Pi * Radius * Radius;
            Silhouette           = Area;
        }
        else if (TypeName == TEXT("RectLight"))
        {
            Light.Type           = EImportLightType::Spot;
            Light.Shape          = EImportLightShape::Rect;
            Light.Width          = static_cast<float>(GetLightNumber(Path, TEXT("width"), 1.0) * MetersPerUnit);
            Light.Height         = static_cast<float>(GetLightNumber(Path, TEXT("height"), 1.0) * MetersPerUnit);
            Light.OuterConeAngle = static_cast<float>(0.5 * Pi);
            Light.InnerConeAngle = Light.OuterConeAngle;
            Area                 = double(Light.Width) * double(Light.Height);
            Silhouette           = Area;
        }
        else
        {
            // A cylinder's side, seen broadside; its ends don't emit
            Light.Type   = EImportLightType::Point;
            Light.Shape  = EImportLightShape::Cylinder;
            Light.Radius = static_cast<float>(Radius);
            Light.Length = static_cast<float>(GetLightNumber(Path, TEXT("length"), 1.0) * MetersPerUnit);
            Area         = 2.0 * Pi * Radius * double(Light.Length);
            Silhouette   = 2.0 * Radius * double(Light.Length);
        }

        Light.Intensity = static_cast<float>(Area <= 0.0 ? Luminance : bNormalize ? Luminance * Silhouette / Area : Luminance * Silhouette);

        if (USD::FindSpec(Stage, Path + TEXT(".inputs:shaping:cone:angle")) || USD::FindSpec(Stage, Path + TEXT(".shaping:cone:angle")))
        {
            const double Angle    = Math::Clamp(GetLightNumber(Path, TEXT("shaping:cone:angle"), 90.0), 0.0, 180.0) * DegreesToRadians;
            const double Softness = Math::Clamp(GetLightNumber(Path, TEXT("shaping:cone:softness"), 0.0), 0.0, 1.0);
            Light.Type           = EImportLightType::Spot;
            Light.OuterConeAngle = static_cast<float>(Light.Shape == EImportLightShape::Disk || Light.Shape == EImportLightShape::Rect ? Math::Min(Angle, 0.5 * Pi) : Angle);
            Light.InnerConeAngle = static_cast<float>(double(Light.OuterConeAngle) * (1.0 - Softness));
        }

        return Scene.Lights.Size() - 1;
    }

    // UsdLuxBlackbodyTemperatureAsRgb: a colour temperature's Rec. 709 colour, normalized to unit luminance, from Pixar's table of the
    // Planckian locus between 1000 K and 10000 K
    static FVector3 GetBlackbodyColor(float Temperature)
    {
        static constexpr float Knots[22][3] =
        {
            { 1.000000f, 0.027490f, 0.000000f }, { 1.000000f, 0.027490f, 0.000000f }, { 1.000000f, 0.149664f, 0.000000f }, { 1.000000f, 0.256644f, 0.008095f },
            { 1.000000f, 0.372033f, 0.067450f }, { 1.000000f, 0.476725f, 0.153601f }, { 1.000000f, 0.570376f, 0.259196f }, { 1.000000f, 0.653480f, 0.377155f },
            { 1.000000f, 0.726878f, 0.501606f }, { 1.000000f, 0.791543f, 0.628050f }, { 1.000000f, 0.848462f, 0.753228f }, { 1.000000f, 0.898581f, 0.874905f },
            { 1.000000f, 0.942771f, 0.991642f }, { 0.906947f, 0.890456f, 1.000000f }, { 0.828247f, 0.841838f, 1.000000f }, { 0.765791f, 0.801896f, 1.000000f },
            { 0.715255f, 0.768579f, 1.000000f }, { 0.673683f, 0.740423f, 1.000000f }, { 0.638992f, 0.716359f, 1.000000f }, { 0.609681f, 0.695588f, 1.000000f },
            { 0.609681f, 0.695588f, 1.000000f }, { 0.609681f, 0.695588f, 1.000000f },
        };

        static constexpr float Basis[4][4] =
        {
            { -0.5f,  1.5f, -1.5f,  0.5f },
            {  1.0f, -2.5f,  2.0f, -0.5f },
            { -0.5f,  0.0f,  0.5f,  0.0f },
            {  0.0f,  1.0f,  0.0f,  0.0f },
        };

        const float U       = Math::Clamp((Temperature - 1000.0f) / 9000.0f, 0.0f, 1.0f);
        const float X       = U * float(22 - 4);
        const int32 Segment = Math::Min(int32(std::floor(X)), 22 - 4);
        const float T       = X - float(Segment);
        float Rgb[3];
        for (int32 Channel = 0; Channel < 3; ++Channel)
        {
            float Coefficients[4];
            for (int32 Row = 0; Row < 4; ++Row)
            {
                Coefficients[Row] = 0.0f;
                for (int32 Knot = 0; Knot < 4; ++Knot)
                {
                    Coefficients[Row] += Basis[Row][Knot] * Knots[Segment + Knot][Channel];
                }
            }

            Rgb[Channel] = ((Coefficients[0] * T + Coefficients[1]) * T + Coefficients[2]) * T + Coefficients[3];
        }

        const float Luma = 0.2126f * Rgb[0] + 0.7152f * Rgb[1] + 0.0722f * Rgb[2];
        return FVector3(Math::Max(Rgb[0] / Luma, 0.0f), Math::Max(Rgb[1] / Luma, 0.0f), Math::Max(Rgb[2] / Luma, 0.0f));
    }

    // A dome light's panorama, which imports as an environment asset, turned the way the dome is: its pole along +Y for a DomeLight, along
    // the stage's up axis for a DomeLight_1, or as an authored poleAxis says, which tools write on either
    void ConvertDomeLight(const FString& Path, const FString& TypeName, const FDoubleMatrix& World)
    {
        const FUSDValue* Texture = GetValue(Path + TEXT(".inputs:texture:file"));
        if (!Texture)
        {
            Texture = GetValue(Path + TEXT(".texture:file"));
        }

        if (!Texture || Texture->Strings.IsEmpty() || Texture->Strings[0].IsEmpty())
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' is a dome light without a texture, so it's left out"), *GetName(Path)));
            return;
        }

        const FString Format = GetToken(Path + TEXT(".inputs:texture:format"), TEXT("automatic"));
        if (Format != TEXT("automatic") && Format != TEXT("latlong"))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' maps its panorama as %s, which the import reads as latitude-longitude"), *GetName(Path), *Format));
        }

        double Color[4] = { 1.0, 1.0, 1.0, 1.0 };
        ReadVector4(Path + TEXT(".inputs:color"), Color);
        if (Color[0] != 1.0 || Color[1] != 1.0 || Color[2] != 1.0)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' tints its panorama, which the import leaves out"), *GetName(Path)));
        }

        const FString PoleAxis = GetToken(Path + TEXT(".poleAxis"), TypeName == TEXT("DomeLight_1") ? TEXT("scene") : TEXT("Y"));
        const bool    bPoleZ   = PoleAxis == TEXT("Z") || (PoleAxis == TEXT("scene") && !bUpright);

        // The dome's turn without its position or scale, as a sky is infinitely far
        FDoubleMatrix Frame = World;
        for (int32 Row = 0; Row < 3; ++Row)
        {
            const double Length = std::sqrt(Frame.M[Row][0] * Frame.M[Row][0] + Frame.M[Row][1] * Frame.M[Row][1] + Frame.M[Row][2] * Frame.M[Row][2]);
            for (int32 Column = 0; Column < 3 && Length > 0.0; ++Column)
            {
                Frame.M[Row][Column] /= Length;
            }

            Frame.M[3][Row] = 0.0;
        }

        FImportEnvironment& Environment = Scene.Environments.Emplace();
        Environment.Name        = GetName(Path);
        Environment.SourcePath  = ResolveFile(File::NormalizePath(Texture->Strings[0]));
        Environment.Intensity   = static_cast<float>(GetLightNumber(Path, TEXT("intensity"), 1.0) * std::pow(2.0, GetLightNumber(Path, TEXT("exposure"), 0.0)));
        Environment.Orientation = ToMatrix4(DoubleMatrix::Multiply(DoubleMatrix::Multiply(bPoleZ ? MakeRotation(0, 90.0) : DoubleMatrix::MakeIdentity(), Frame), GetEngineBasis()));
    }

    // A primvar or the normals attribute, with its indices and interpolation, its fallback interpolation as the schema has it
    FUSDPrimvar GetPrimvar(const FString& AttributePath, const CHAR_T* FallbackInterpolation) const
    {
        FUSDPrimvar Primvar;
        Primvar.Values = GetValue(AttributePath);
        if (!Primvar.Values)
        {
            return Primvar;
        }

        const FUSDSpec*  Spec          = USD::FindSpec(Stage, AttributePath);
        const FUSDValue* Interpolation = Spec ? USD::FindField(*Spec, TEXT("interpolation")) : nullptr;
        SetInterpolation(Primvar, Interpolation && !Interpolation->Strings.IsEmpty() ? Interpolation->Strings[0] : FString(FallbackInterpolation));
        Primvar.Indices       = GetInts(AttributePath + TEXT(":indices"));
        Primvar.Count         = USD::GetNumElements(*Primvar.Values);
        return Primvar;
    }

    // Which element of a primvar a face corner reads, or -1 for none
    static int32 LookUp(const FUSDPrimvar& Primvar, int32 Face, int32 Point, int32 Corner)
    {
        int32 Element = Corner;
        if (Primvar.LookUpBy == EUSDLookUp::Constant)
        {
            Element = 0;
        }
        else if (Primvar.LookUpBy == EUSDLookUp::Face)
        {
            Element = Face;
        }
        else if (Primvar.LookUpBy == EUSDLookUp::Point)
        {
            Element = Point;
        }

        if (!Primvar.Indices.IsEmpty())
        {
            Element = Element < Primvar.Indices.Size() ? Primvar.Indices[Element] : -1;
        }

        return Element >= 0 && Element < Primvar.Count ? Element : -1;
    }


    static bool IsPrimPathOnly(const FString& Path)
    {
        return Path.StartsWith(TEXT("/")) && Path.FindChar('.') < 0 && Path.FindChar('[') < 0;
    }

    bool MakeBinding(const FString& Owner, const FString& Name, bool bCollection, FUSDBinding& OutBinding) const
    {
        const FString         Relationship = Owner + TEXT(".") + Name;
        const TArray<FString> Targets      = USD::GetForwardedTargets(Stage, Relationship);
        OutBinding.Owner = Owner;
        const FUSDSpec*  Spec     = USD::FindSpec(Stage, Relationship);
        const FUSDValue* Strength = Spec ? USD::FindField(*Spec, TEXT("bindMaterialAs")) : nullptr;
        OutBinding.bStronger = Strength && !Strength->Strings.IsEmpty() && Strength->Strings[0] == TEXT("strongerThanDescendants");

        // material:binding:collection:[purpose:]name or material:binding[:purpose]
        TArray<FString> Parts;
        int32 Start = 0;
        for (int32 Index = 0; Index <= Name.Length(); ++Index)
        {
            if (Index == Name.Length() || Name[Index] == ':')
            {
                Parts.Add(Name.SubString(Start, Index - Start));
                Start = Index + 1;
            }
        }

        OutBinding.Purpose = Parts.Size() == 5 ? Parts[3] : Parts.Size() == 3 ? Parts[2] : FString(TEXT("allPurpose"));
        if (!bCollection)
        {
            OutBinding.Material = Targets.Size() == 1 && IsPrimPathOnly(Targets[0]) ? Targets[0] : FString();
            return !OutBinding.Material.IsEmpty();
        }

        if (Targets.Size() != 2 || IsPrimPathOnly(Targets[0]) == IsPrimPathOnly(Targets[1]))
        {
            return false;
        }

        OutBinding.Material   = IsPrimPathOnly(Targets[0]) ? Targets[0] : Targets[1];
        OutBinding.Collection = IsPrimPathOnly(Targets[0]) ? Targets[1] : Targets[0];
        return true;
    }

    const FUSDBindingsAtPrim& GetBindingsAtPrim(const FString& Path) const
    {
        if (const FUSDBindingsAtPrim* Existing = BindingsCache.Find(Path))
        {
            return *Existing;
        }

        FUSDBindingsAtPrim Bindings;
        const FUSDValue*   Properties = GetPrimField(Path, TEXT("properties"));
        TArray<FString>    Names;
        for (int32 Index = 0; Properties && Index < Properties->Strings.Size(); ++Index)
        {
            if (Properties->Strings[Index].StartsWith(TEXT("material:binding")))
            {
                Names.Add(Properties->Strings[Index]);
            }
        }

        const FString Purposed = FString(TEXT("material:binding:")) + BindingPurpose;
        Bindings.bDirect = Names.Contains(Purposed) && MakeBinding(Path, Purposed, false, Bindings.Direct);
        if (!Bindings.bDirect && Names.Contains(FString(TEXT("material:binding"))))
        {
            Bindings.bDirect = MakeBinding(Path, FString(TEXT("material:binding")), false, Bindings.Direct);
        }

        const FString PurposePrefix = FString(TEXT("material:binding:collection:")) + BindingPurpose + TEXT(":");
        const FString AllPrefix     = FString(TEXT("material:binding:collection:"));
        for (const FString& Name : Names)
        {
            FUSDBinding Binding;
            if (Name.StartsWith(PurposePrefix) && Name.Length() > PurposePrefix.Length())
            {
                if (MakeBinding(Path, Name, true, Binding))
                {
                    Bindings.PurposeCollections.Add(::Move(Binding));
                }
            }
            else if (Name.StartsWith(AllPrefix) && Name.Length() > AllPrefix.Length() && Name.FindChar(':', AllPrefix.Length()) < 0)
            {
                if (MakeBinding(Path, Name, true, Binding))
                {
                    Bindings.AllPurposeCollections.Add(::Move(Binding));
                }
            }
        }

        BindingsCache.Add(Path, ::Move(Bindings));
        return *BindingsCache.Find(Path);
    }

    // The material bound to a prim as UsdShadeMaterialBindingAPI::ComputeBoundMaterial resolves it: the purpose's bindings, then every
    // purpose's, each time walking up from the prim, a binding nearer the prim winning unless one further up is stronger than its
    // descendants', a collection binding counting where its collection includes the prim; a binding to something that isn't a Material
    // binds nothing
    FString ComputeBinding(const FString& PrimPath) const
    {
        for (const CHAR_T* Purpose : { BindingPurpose, TEXT("allPurpose") })
        {
            FString Bound;
            FString Winner;
            bool    bValid = false;
            for (FString Path = PrimPath; Path != TEXT("/") && !Path.IsEmpty(); Path = USD::GetParentPrimPath(Path))
            {
                const FUSDBindingsAtPrim& Bindings = GetBindingsAtPrim(Path);
                if (Bindings.bDirect && Bindings.Direct.Purpose == Purpose && (!bValid || Bindings.Direct.bStronger))
                {
                    bValid = true;
                    Bound  = Bindings.Direct.Material;
                    Winner = Path;
                }

                const TArray<FUSDBinding>& Collections = FString(Purpose) == TEXT("allPurpose") ? Bindings.AllPurposeCollections : Bindings.PurposeCollections;
                for (const FUSDBinding& Binding : Collections)
                {
                    if (!IsInCollection(Binding.Collection, PrimPath))
                    {
                        continue;
                    }

                    if (!bValid || Winner == Path || Binding.bStronger)
                    {
                        bValid = true;
                        Bound  = Binding.Material;
                        Winner = Path;
                        break;
                    }
                }
            }

            if (bValid)
            {
                return GetPrimToken(Bound, TEXT("typeName")) == TEXT("Material") ? Bound : FString();
            }
        }

        return FString();
    }

    // UsdCollectionAPI's membership: in relationship mode the nearest rule up a prim's ancestors decides, an explicitOnly one only for the
    // path itself; in expression mode the collection's resolved membershipExpression matches the prim
    bool IsInCollection(const FString& CollectionPath, const FString& PrimPath) const
    {
        const FUSDCollection* Collection = GetCollection(CollectionPath);
        if (!Collection)
        {
            return false;
        }

        if (!Collection->bRelationships)
        {
            return Collection->Evaluator && Collection->Evaluator->Match(PrimPath);
        }

        for (FString Path = PrimPath;; Path = USD::GetParentPrimPath(Path))
        {
            if (const FString* Rule = Collection->Rules.Find(Path))
            {
                if (*Rule == TEXT("exclude"))
                {
                    return false;
                }

                if (*Rule != TEXT("explicitOnly") || Path == PrimPath)
                {
                    return true;
                }
            }

            if (Path == TEXT("/") || Path.IsEmpty())
            {
                return false;
            }
        }
    }

    // A collection's membership query as ComputeMembershipQuery makes it: its mode, automatic unless it says relationship or expression,
    // takes the rules its relationships make when they make any, and its membershipExpression otherwise
    const FUSDCollection* GetCollection(const FString& CollectionPath) const
    {
        if (const FUSDCollection* Existing = CollectionQueries.Find(CollectionPath))
        {
            return Existing;
        }

        // A collection is only one when its prim applies CollectionAPI with its name
        const int32   Dot  = CollectionPath.FindChar('.');
        const FString Prim = Dot >= 0 ? CollectionPath.SubString(0, Dot) : FString();
        const FString Name = Dot >= 0 && CollectionPath.SubString(Dot + 1, 11) == TEXT("collection:") ? CollectionPath.SubString(Dot + 12, CollectionPath.Length() - Dot - 12) : FString();
        if (Prim.IsEmpty() || Name.IsEmpty() || !HasAppliedSchemaInstance(Prim, TEXT("CollectionAPI"), Name))
        {
            return nullptr;
        }

        const FString Mode = GetToken(CollectionPath + TEXT(":mode"), TEXT("automatic"));
        FUSDCollection Collection;
        if (Mode != TEXT("expression"))
        {
            FUSDCollectionWalk Walk;
            CollectRules(CollectionPath, Walk, Collection.Rules);
        }

        Collection.bRelationships = Mode == TEXT("relationship") || (Mode != TEXT("expression") && Collection.Rules.Size() > 0);
        if (!Collection.bRelationships)
        {
            FUSDCollectionWalk Walk;
            const FUSDPathExpression Expression = ResolveMembershipExpression(CollectionPath, Walk);
            Collection.Evaluator = MakeSharedPtr<FUSDPathExpressionEvaluator>(Expression, [this](const FUSDPredicateCall& Call) { return BindPredicate(Call); });
        }

        CollectionQueries.Add(CollectionPath, ::Move(Collection));
        return CollectionQueries.Find(CollectionPath);
    }

    // Whether a collection is being expanded already, which makes it no part of what's in it: what the steps down to this mention find is then
    // only so for a query that came through it
    static bool IsBeingExpanded(const FString& CollectionPath, FUSDCollectionWalk& InOutWalk)
    {
        for (int32 Index = 0; Index < InOutWalk.Steps.Size(); ++Index)
        {
            if (InOutWalk.Steps[Index].Path == CollectionPath)
            {
                InOutWalk.Steps.Last().Outermost = Math::Min(InOutWalk.Steps.Last().Outermost, Index);
                return true;
            }
        }

        return false;
    }

    bool EnterCollection(const FString& CollectionPath, FUSDCollectionWalk& InOutWalk) const
    {
        bool bExpanded = false;
        InOutWalk.Expanded.Add(CollectionPath, &bExpanded);
        InOutWalk.NumRepeats += bExpanded ? 1 : 0;
        if (InOutWalk.Steps.Size() >= MaxCollectionDepth || InOutWalk.NumRepeats > MaxCollectionRepeats)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("%s is made of collections more than %d deep, or that name one another in too many ways, so some of them are left out of it"),
                *InOutWalk.Steps[0].Path, MaxCollectionDepth));
            InOutWalk.Steps.Last().Outermost = 0;
            return false;
        }

        InOutWalk.Steps.Add({ CollectionPath });
        return true;
    }

    // Leave the last collection, returning whether what it was found to have is so however a query comes to it
    static bool LeaveCollection(FUSDCollectionWalk& InOutWalk)
    {
        const int32 Outermost = InOutWalk.Steps.Last().Outermost;
        InOutWalk.Steps.Pop();
        if (Outermost >= InOutWalk.Steps.Size())
        {
            return true;
        }

        InOutWalk.Steps.Last().Outermost = Math::Min(InOutWalk.Steps.Last().Outermost, Outermost);
        return false;
    }

    void CollectRules(const FString& CollectionPath, FUSDCollectionWalk& InOutWalk, TMap<FString, FString>& InOutRules) const
    {
        TMap<FString, FString>        Found;
        const TMap<FString, FString>* Rules = CollectionRules.Find(CollectionPath);
        if (!Rules)
        {
            if (!EnterCollection(CollectionPath, InOutWalk))
            {
                return;
            }

            const FString ExpansionRule = GetToken(CollectionPath + TEXT(":expansionRule"), TEXT("expandPrims"));
            TArray<FString> Includes = USD::GetForwardedTargets(Stage, CollectionPath + TEXT(":includes"));
            if (ExpansionRule != TEXT("explicitOnly") && GetNumber(CollectionPath + TEXT(":includeRoot"), 0.0) != 0.0)
            {
                Includes.Add(FString(TEXT("/")));
            }

            for (const FString& Included : Includes)
            {
                const int32 Dot = Included.FindChar('.');
                if (Dot < 0 || Included.SubString(Dot + 1, 11) != TEXT("collection:"))
                {
                    Found.Add(Included, ExpansionRule);
                }
                else if (IsBeingExpanded(Included, InOutWalk))
                {
                    AddWarningOnce(Scene, FString::Printf(TEXT("%s includes itself through other collections, so that inclusion is ignored"), *Included));
                }
                else if (USD::FindSpec(Stage, Included.SubString(0, Dot)))
                {
                    CollectRules(Included, InOutWalk, Found);
                }
            }

            for (const FString& Excluded : USD::GetForwardedTargets(Stage, CollectionPath + TEXT(":excludes")))
            {
                Found.Add(Excluded, FString(TEXT("exclude")));
            }

            if (LeaveCollection(InOutWalk))
            {
                CollectionRules.Add(CollectionPath, Found);
            }

            Rules = &Found;
        }

        for (const TPair<const FString&, const FString&>& Rule : *Rules)
        {
            InOutRules.Add(Rule.First, Rule.Second);
        }
    }

    // ResolveCompleteMembershipExpression: references to other collections, %/path:name or %:name for one on the same prim, replaced by
    // their own resolved expressions; the weaker reference, a missing collection and one already being resolved mean nothing
    FUSDPathExpression ResolveMembershipExpression(const FString& CollectionPath, FUSDCollectionWalk& InOutWalk) const
    {
        if (const FUSDPathExpression* Known = CollectionExpressions.Find(CollectionPath))
        {
            return *Known;
        }

        if (!EnterCollection(CollectionPath, InOutWalk))
        {
            return FUSDPathExpression();
        }

        const FUSDValue* Value = GetValue(CollectionPath + TEXT(":membershipExpression"));
        FUSDPathExpression Expression;
        FString            ExpressionError;
        if (!Value || Value->Type != EUSDValueType::PathExpression || Value->Strings.IsEmpty() ||
            !FUSDPathExpression::Parse(Value->Strings[0], Expression, ExpressionError))
        {
            Expression = FUSDPathExpression();
        }

        const FString Prim = CollectionPath.SubString(0, CollectionPath.FindChar('.'));
        const auto GetReferenced = [&Prim](const FUSDExpressionReference& Reference)
        {
            return Reference.Name.IsEmpty() || Reference.Name == TEXT("_") ? FString() : (Reference.Path.IsEmpty() ? Prim : Reference.Path) + TEXT(".collection:") + Reference.Name;
        };

        // Each collection the expression refers to, once however often it does
        TMap<FString, FUSDPathExpression> Resolved;
        int64 NumPatterns = Expression.GetNumPatterns();
        Expression.Walk([](EUSDPathExpressionOp, int32) { }, [&](const FUSDExpressionReference& Reference)
        {
            const FString Referenced = GetReferenced(Reference);
            if (Referenced.IsEmpty())
            {
                return;
            }

            if (!Resolved.Contains(Referenced))
            {
                FUSDPathExpression Found;
                if (!USD::FindSpec(Stage, Referenced.SubString(0, Referenced.FindChar('.'))))
                {
                    AddWarningOnce(Scene, FString::Printf(TEXT("%s refers to %s, which isn't on the stage, so that reference matches nothing"), *CollectionPath, *Referenced));
                }
                else if (IsBeingExpanded(Referenced, InOutWalk))
                {
                    AddWarningOnce(Scene, FString::Printf(TEXT("%s refers to %s through itself, so that reference matches nothing"), *CollectionPath, *Referenced));
                }
                else
                {
                    Found = ResolveMembershipExpression(Referenced, InOutWalk);
                }

                Resolved.Add(Referenced, ::Move(Found));
            }

            NumPatterns += Resolved.Find(Referenced)->GetNumPatterns();
        },
        [](const FUSDPathPattern&) { });

        if (!Resolved.IsEmpty() && NumPatterns > MaxCollectionPatterns)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("%s has more than %lld patterns with those of the collections it refers to, so it matches nothing"), *CollectionPath, MaxCollectionPatterns));
            Expression = FUSDPathExpression();
        }

        Expression = Expression.ResolveReferences([&](const FUSDExpressionReference& Reference)
        {
            const FUSDPathExpression* Found = Resolved.Find(GetReferenced(Reference));
            return Found ? *Found : FUSDPathExpression();
        });

        if (LeaveCollection(InOutWalk))
        {
            CollectionExpressions.Add(CollectionPath, Expression);
        }

        return Expression;
    }

    // The collection predicates as UsdGetCollectionPredicateLibrary defines them, bound to their arguments; a call that names none of them,
    // or whose arguments don't fit it, binds nothing, which makes its whole predicate expression false
    FUSDPredicateFunction BindPredicate(const FUSDPredicateCall& Call) const
    {
        const FString& Name = Call.Name;
        if (Name == TEXT("abstract") || Name == TEXT("defined") || Name == TEXT("model") || Name == TEXT("group"))
        {
            const FString Parameter = FString(TEXT("is")) + FString(Name.SubString(0, 1)).ToUpper() + Name.SubString(1, Name.Length() - 1);
            bool bWanted = true;
            if (!BindBoolArgument(Call, Parameter, bWanted))
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("A collection's predicate %s has arguments it doesn't take, so it holds for nothing"), *Name));
                return FUSDPredicateFunction();
            }

            if (Name == TEXT("abstract"))
            {
                return [this, bWanted](const FString& Path) { return IsAbstractPrim(Path) == bWanted; };
            }

            if (Name == TEXT("defined"))
            {
                return [this, bWanted](const FString& Path) { return IsDefinedPrim(Path) == bWanted; };
            }

            if (Name == TEXT("model"))
            {
                return [this, bWanted](const FString& Path) { return IsModelPrim(Path, false) == bWanted; };
            }

            return [this, bWanted](const FString& Path) { return IsModelPrim(Path, true) == bWanted; };
        }

        if (Name == TEXT("kind"))
        {
            const bool bStrict = IsStrict(Call);
            TArray<FString> Wanted;
            for (const FUSDPredicateArg& Arg : Call.Args)
            {
                if (Arg.Name.IsEmpty() && Arg.Type == EUSDPredicateArgType::String && IsKnownKind(Arg.String))
                {
                    Wanted.Add(Arg.String);
                }
            }

            if (Wanted.IsEmpty())
            {
                AddWarningOnce(Scene, FString(TEXT("A collection's kind predicate names no kind the registry holds, so it holds for nothing")));
                return FUSDPredicateFunction();
            }

            return [this, bStrict, Wanted](const FString& Path)
            {
                const FUSDValue* Kind = GetPrimField(Path, TEXT("kind"));
                if (!Kind || Kind->Strings.IsEmpty())
                {
                    return false;
                }

                for (const FString& Query : Wanted)
                {
                    if (bStrict ? Kind->Strings[0] == Query : IsKindA(Kind->Strings[0], Query))
                    {
                        return true;
                    }
                }

                return false;
            };
        }

        if (Name == TEXT("specifier"))
        {
            bool bSpecifiers[3] = { false, false, false };
            for (const FUSDPredicateArg& Arg : Call.Args)
            {
                const int32 Specifier = Arg.String == TEXT("def") ? 0 : Arg.String == TEXT("over") ? 1 : Arg.String == TEXT("class") ? 2 : -1;
                if (!Arg.Name.IsEmpty() || Arg.Type != EUSDPredicateArgType::String || Specifier < 0)
                {
                    AddWarningOnce(Scene, FString(TEXT("A collection's specifier predicate has an argument other than def, over or class, so it holds for nothing")));
                    return FUSDPredicateFunction();
                }

                bSpecifiers[Specifier] = true;
            }

            return [this, bDef = bSpecifiers[0], bOver = bSpecifiers[1], bClass = bSpecifiers[2]](const FString& Path)
            {
                const int32 Specifier = GetSpecifier(Path);
                return Specifier == 0 ? bDef : Specifier == 1 ? bOver : bClass;
            };
        }

        if (Name == TEXT("isa") || Name == TEXT("hasAPI"))
        {
            TArray<FString> Schemas;
            FString         Instance;
            for (const FUSDPredicateArg& Arg : Call.Args)
            {
                if (Arg.Name == TEXT("instanceName") && Name == TEXT("hasAPI") && Instance.IsEmpty())
                {
                    if (Arg.Type != EUSDPredicateArgType::String)
                    {
                        AddWarningOnce(Scene, FString(TEXT("A collection's hasAPI predicate has an instance name that isn't text, so it holds for nothing")));
                        return FUSDPredicateFunction();
                    }

                    Instance = Arg.String;
                }
                else if (Arg.Name.IsEmpty() && Arg.Type == EUSDPredicateArgType::String && (USDSchemas::FindTypedSchema(Arg.String) || USDSchemas::FindAPISchema(Arg.String)))
                {
                    Schemas.Add(Arg.String);
                }
            }

            if (Name == TEXT("isa"))
            {
                const bool bStrict = IsStrict(Call);
                return [this, bStrict, Schemas](const FString& Path)
                {
                    const FUSDTypedSchema* Type = USDSchemas::FindTypedSchema(GetPrimToken(Path, TEXT("typeName")));
                    if (!Type || !Type->bConcrete)
                    {
                        return false;
                    }

                    for (const FString& Schema : Schemas)
                    {
                        if (Schema == Type->Name || (!bStrict && HasWord(Type->Bases, Schema)))
                        {
                            return true;
                        }
                    }

                    return false;
                };
            }

            return [this, Instance, Schemas](const FString& Path)
            {
                const TArray<FString> Applied = GetAppliedSchemas(Path);
                for (const FString& Schema : Schemas)
                {
                    const FUSDAPISchema* API = USDSchemas::FindAPISchema(Schema);
                    if (!API || API->Kind == EUSDAPISchemaKind::NonApplied || (API->Kind == EUSDAPISchemaKind::SingleApply && !Instance.IsEmpty()))
                    {
                        continue;
                    }

                    if (API->Kind == EUSDAPISchemaKind::SingleApply ? Applied.Contains(Schema) : !Instance.IsEmpty() ? Applied.Contains(Schema + TEXT(":") + Instance) :
                        Applied.ContainsWithPredicate([&Schema](const FString& Entry) { return Entry.StartsWith(Schema + TEXT(":")); }))
                    {
                        return true;
                    }
                }

                return false;
            };
        }

        if (Name == TEXT("variant"))
        {
            TArray<FString>                   Sets;
            TArray<FString>                   Selections;
            TArray<TSharedPtr<FUSDSelectionGlob>> Globs;
            for (const FUSDPredicateArg& Arg : Call.Args)
            {
                if (Arg.Name.IsEmpty() || Arg.Type != EUSDPredicateArgType::String)
                {
                    AddWarningOnce(Scene, FString(TEXT("A collection's variant predicate takes only set=selection arguments, so this one holds for nothing")));
                    return FUSDPredicateFunction();
                }

                TSharedPtr<FUSDSelectionGlob> Glob;
                if (!IsPlainIdentifier(Arg.String))
                {
                    Glob = MakeSharedPtr<FUSDSelectionGlob>();
                    if (!Glob->Compile(Arg.String))
                    {
                        AddWarningOnce(Scene, FString::Printf(TEXT("A collection's variant predicate has the selection pattern %s, which isn't valid, so it holds for nothing"), *Arg.String));
                        return FUSDPredicateFunction();
                    }
                }

                Sets.Add(Arg.Name);
                Selections.Add(Arg.String);
                Globs.Add(Glob);
            }

            return [this, Sets, Selections, Globs](const FString& Path)
            {
                const TArray<FString>* Composed = Composition.VariantSelections.Find(Path);
                for (int32 Index = 0; Index < Sets.Size(); ++Index)
                {
                    FString Selected;
                    for (int32 Pair = 0; Composed && Pair + 1 < Composed->Size(); Pair += 2)
                    {
                        if ((*Composed)[Pair] == Sets[Index])
                        {
                            Selected = (*Composed)[Pair + 1];
                            break;
                        }
                    }

                    if (Globs[Index] ? !Globs[Index]->Search(Selected) : Selected != Selections[Index])
                    {
                        return false;
                    }
                }

                return true;
            };
        }

        AddWarningOnce(Scene, FString::Printf(TEXT("A collection's expression calls %s, which isn't a collection predicate, so that predicate holds for nothing"), *Name));
        return FUSDPredicateFunction();
    }

    // The prim's composed specifier: 0 def, 1 over, 2 class
    int32 GetSpecifier(const FString& Path) const
    {
        const FUSDValue* Specifier = GetPrimField(Path, TEXT("specifier"));
        return Specifier && !Specifier->Data.IsEmpty() ? Specifier->Data[0] : 1;
    }

    // UsdPrim's flags as Usd_PrimData composes them down from the pseudo-root: abstract when it or an ancestor is a class, defined when it and
    // every ancestor are def or class
    bool IsAbstractPrim(const FString& Path) const
    {
        return Path != TEXT("/") && !Path.IsEmpty() && (GetSpecifier(Path) == 2 || IsAbstractPrim(USD::GetParentPrimPath(Path)));
    }

    bool IsDefinedPrim(const FString& Path) const
    {
        return Path == TEXT("/") || Path.IsEmpty() || (GetSpecifier(Path) != 1 && IsDefinedPrim(USD::GetParentPrimPath(Path)));
    }

    // A model, or with bGroup a group, as Usd_PrimData decides: only under a group, the pseudo-root being one, by its kind
    bool IsModelPrim(const FString& Path, bool bGroup) const
    {
        if (Path == TEXT("/") || Path.IsEmpty())
        {
            return true;
        }

        if (!IsModelPrim(USD::GetParentPrimPath(Path), true))
        {
            return false;
        }

        const FUSDValue* Kind = GetPrimField(Path, TEXT("kind"));
        if (!Kind || Kind->Strings.IsEmpty() || Kind->Strings[0].IsEmpty())
        {
            return false;
        }

        return IsKindA(Kind->Strings[0], bGroup ? FString(TEXT("group")) : FString(TEXT("model")));
    }

    // UsdGeomImageable's rules: a prim is imageable when its concrete type is; its purpose is its own authored one, or else its nearest
    // imageable ancestor's, or else default; a purpose's visibility is the nearest authored one up its ancestors, or else visible, a guide's
    // invisible
    bool IsImageable(const FString& Path) const
    {
        const FUSDTypedSchema* Type = USDSchemas::FindTypedSchema(GetPrimToken(Path, TEXT("typeName")));
        return Type && Type->bConcrete && HasWord(Type->Bases, FString(TEXT("Imageable")));
    }

    FString ComputePurpose(const FString& Path) const
    {
        for (FString Current = Path; !Current.IsEmpty() && Current != TEXT("/"); Current = USD::GetParentPrimPath(Current))
        {
            if (IsImageable(Current) && USD::FindSpec(Stage, Current + TEXT(".purpose")))
            {
                const FString Purpose = GetToken(Current + TEXT(".purpose"), TEXT(""));
                if (!Purpose.IsEmpty())
                {
                    return Purpose;
                }
            }
        }

        return FString(TEXT("default"));
    }

    FString ComputePurposeVisibility(const FString& Path, const FString& Purpose) const
    {
        const FString Attribute = FString(TEXT(".")) + Purpose + TEXT("Visibility");
        for (FString Current = Path; !Current.IsEmpty() && Current != TEXT("/"); Current = USD::GetParentPrimPath(Current))
        {
            const FString Visibility = IsImageable(Current) ? GetToken(Current + Attribute, TEXT("")) : FString();
            if (!Visibility.IsEmpty())
            {
                return Visibility;
            }
        }

        return FString(Purpose == TEXT("guide") ? TEXT("invisible") : TEXT("inherited"));
    }

    // The API schemas a prim has as its prim definition lists them
    TArray<FString> GetAppliedSchemas(const FString& Path) const
    {
        const FUSDValue* Schemas = GetPrimField(Path, TEXT("apiSchemas"));
        TArray<FString>  Applied;
        USDSchemas::GetAppliedSchemas(GetPrimToken(Path, TEXT("typeName")), Schemas && Schemas->Children && !Schemas->Children->IsEmpty() ? (*Schemas->Children)[0].Strings : TArray<FString>(), Applied);
        return Applied;
    }

    // A gprim's mesh as GeomUtil generates it, in its own space with its spine along +Z, then turned onto the gprim's axis as
    // HdsiImplicitSurfaceSceneIndex turns it: a cylinder's and a capsule's radii may differ top and bottom in their _1 schemas
    void GenerateGprim(const FString& Path, const FString& TypeName, FUSDGeneratedMesh& Out) const
    {
        TArray<double> Normals;
        const int32 Radial = GprimRadialSegments;
        if (TypeName == TEXT("Cube"))
        {
            const double Half = 0.5 * GetNumber(Path + TEXT(".size"), 2.0);
            static constexpr double Corners[8][3] = { { 1, 1, 1 }, { -1, 1, 1 }, { -1, -1, 1 }, { 1, -1, 1 }, { -1, -1, -1 }, { -1, 1, -1 }, { 1, 1, -1 }, { 1, -1, -1 } };
            for (const double (&Corner)[3] : Corners)
            {
                AppendPoint(Half * Corner[0], Half * Corner[1], Half * Corner[2], Out.Points);
            }

            Out.Counts.Append({ 4, 4, 4, 4, 4, 4 });
            Out.Indices.Append({ 0, 1, 2, 3, 4, 5, 6, 7, 0, 6, 5, 1, 4, 7, 3, 2, 0, 3, 7, 6, 4, 2, 1, 5 });
            Normals.Append({ 0, 0, 1, 0, 0, -1, 0, 1, 0, 0, -1, 0, 1, 0, 0, -1, 0, 0 });
            Out.NormalsInterpolation = FString(TEXT("uniform"));
        }
        else if (TypeName == TEXT("Sphere"))
        {
            const double Radius = GetNumber(Path + TEXT(".radius"), 1.0);
            AppendPoint(0.0, 0.0, -Radius, Out.Points);
            AppendPoint(0.0, 0.0, -1.0, Normals);
            for (int32 Axial = 1; Axial < GprimAxialSegments; ++Axial)
            {
                const double Latitude = (double(Axial) / double(GprimAxialSegments) - 0.5) * Pi;
                AppendRing(Radial, Radius * std::cos(Latitude), Radius * std::sin(Latitude), Out.Points);
                AppendRing(Radial, std::cos(Latitude), std::sin(Latitude), Normals);
            }

            AppendPoint(0.0, 0.0, Radius, Out.Points);
            AppendPoint(0.0, 0.0, 1.0, Normals);
            AppendCappedQuadTopology(Radial, GprimAxialSegments - 2, GprimCap::Shared, GprimCap::Shared, Out);
            Out.NormalsInterpolation = FString(TEXT("vertex"));
        }
        else if (TypeName == TEXT("Cylinder") || TypeName == TEXT("Cylinder_1") || TypeName == TEXT("Cone"))
        {
            const bool   bCone   = TypeName == TEXT("Cone");
            const double Radius  = GetNumber(Path + TEXT(".radius"), 1.0);
            const double Height  = GetNumber(Path + TEXT(".height"), 2.0);
            const double Bottom  = TypeName == TEXT("Cylinder_1") ? GetNumber(Path + TEXT(".radiusBottom"), Radius) : Radius;
            const double Top     = TypeName == TEXT("Cylinder_1") ? GetNumber(Path + TEXT(".radiusTop"), Radius) : bCone ? 0.0 : Radius;
            const double HalfZ   = 0.5 * Height;
            const double Slope   = Height != 0.0 ? (Bottom - Top) / Height : 0.0;
            const double Scale   = Height != 0.0 ? 1.0 / std::sqrt(1.0 + Slope * Slope) : 0.0;
            const double SideZ   = Height != 0.0 ? Slope * Scale : (Bottom >= Top ? 1.0 : -1.0);

            AppendPoint(0.0, 0.0, -HalfZ, Out.Points);
            AppendRing(Radial, Bottom, -HalfZ, Out.Points);
            AppendRing(Radial, Bottom, -HalfZ, Out.Points);
            AppendPoint(0.0, 0.0, -1.0, Normals);
            AppendRing(Radial, 0.0, -1.0, Normals);
            AppendRing(Radial, Scale, SideZ, Normals);
            if (bCone)
            {
                for (int32 Index = 0; Index < Radial; ++Index)
                {
                    AppendPoint(0.0, 0.0, HalfZ, Out.Points);
                }

                AppendRing(Radial, Scale, SideZ, Normals);
                AppendCappedQuadTopology(Radial, 1, GprimCap::Separate, GprimCap::None, Out);
            }
            else
            {
                AppendRing(Radial, Top, HalfZ, Out.Points);
                AppendRing(Radial, Top, HalfZ, Out.Points);
                AppendPoint(0.0, 0.0, HalfZ, Out.Points);
                AppendRing(Radial, Scale, SideZ, Normals);
                AppendRing(Radial, 0.0, 1.0, Normals);
                AppendPoint(0.0, 0.0, 1.0, Normals);
                AppendCappedQuadTopology(Radial, 1, GprimCap::Separate, GprimCap::Separate, Out);
            }

            Out.NormalsInterpolation = FString(TEXT("vertex"));
        }
        else if (TypeName == TEXT("Capsule") || TypeName == TEXT("Capsule_1"))
        {
            const double Radius = GetNumber(Path + TEXT(".radius"), 0.5);
            const double Height = GetNumber(Path + TEXT(".height"), 1.0);
            const double Bottom = TypeName == TEXT("Capsule_1") ? GetNumber(Path + TEXT(".radiusBottom"), Radius) : Radius;
            const double Top    = TypeName == TEXT("Capsule_1") ? GetNumber(Path + TEXT(".radiusTop"), Radius) : Radius;

            // A tapered capsule's caps are spheres whose centres move along the spine so the sides meet them tangentially
            double Offset0 = 0.0;
            double Offset1 = 0.0;
            double Radius0 = Bottom;
            double Radius1 = Top;
            double Range   = 0.0;
            if (Bottom != Top && Height != 0.0)
            {
                const double Slope = (Bottom - Top) / Height;
                Offset0 = -(Slope * Bottom);
                Offset1 = -(Slope * Top);
                Radius0 = std::sqrt(Bottom * Bottom + Offset0 * Offset0);
                Radius1 = std::sqrt(Top * Top + Offset1 * Offset1);
                Range   = std::atan(Slope);
            }

            Offset0 -= 0.5 * Height;
            Offset1 += 0.5 * Height;
            const int32 Rounded     = int32(std::round(2.0 * GprimCapAxialSegments * (0.5 * Pi + Range) / Pi));
            const int32 BottomAxial = Math::Min(Math::Max(Rounded, 1), 2 * GprimCapAxialSegments - 1);
            const int32 TopAxial    = 2 * GprimCapAxialSegments - BottomAxial;

            AppendPoint(0.0, 0.0, Offset0 - Radius0, Out.Points);
            AppendPoint(0.0, 0.0, -1.0, Normals);
            for (int32 Axial = 1; Axial < BottomAxial + 1; ++Axial)
            {
                const double Latitude = -0.5 * Pi + (Range + 0.5 * Pi) * double(Axial) / double(BottomAxial);
                AppendRing(Radial, Radius0 * std::cos(Latitude), Offset0 + Radius0 * std::sin(Latitude), Out.Points);
                AppendRing(Radial, std::cos(Latitude), std::sin(Latitude), Normals);
            }

            for (int32 Axial = 0; Axial < TopAxial; ++Axial)
            {
                const double Latitude = Range + (0.5 * Pi - Range) * double(Axial) / double(TopAxial);
                AppendRing(Radial, Radius1 * std::cos(Latitude), Offset1 + Radius1 * std::sin(Latitude), Out.Points);
                AppendRing(Radial, std::cos(Latitude), std::sin(Latitude), Normals);
            }

            AppendPoint(0.0, 0.0, Offset1 + Radius1, Out.Points);
            AppendPoint(0.0, 0.0, 1.0, Normals);
            AppendCappedQuadTopology(Radial, 2 * (GprimCapAxialSegments - 1) + 1, GprimCap::Shared, GprimCap::Shared, Out);
            Out.NormalsInterpolation = FString(TEXT("vertex"));
        }
        else
        {
            const double HalfX = 0.5 * GetNumber(Path + TEXT(".width"), 2.0);
            const double HalfY = 0.5 * GetNumber(Path + TEXT(".length"), 2.0);
            Out.Points.Append({ HalfX, HalfY, 0.0, -HalfX, HalfY, 0.0, -HalfX, -HalfY, 0.0, HalfX, -HalfY, 0.0 });
            Out.Counts.Add(4);
            Out.Indices.Append({ 0, 1, 2, 3 });
            Normals.Append({ 0.0, 0.0, 1.0 });
            Out.NormalsInterpolation = FString(TEXT("uniform"));
        }

        // _GetBasis: the spine onto the axis, with the other two following round
        const FString Axis = TypeName == TEXT("Cube") || TypeName == TEXT("Sphere") ? FString(TEXT("Z")) : GetToken(Path + TEXT(".axis"), TEXT("Z"));
        const int32   Spine = Axis == TEXT("X") ? 0 : Axis == TEXT("Y") ? 1 : 2;
        const int32   U     = (Spine + 1) % 3;
        const int32   V     = (Spine + 2) % 3;
        for (TArray<double>* Values : { &Out.Points, &Normals })
        {
            for (int32 Index = 0; Index + 2 < Values->Size(); Index += 3)
            {
                double Turned[3];
                Turned[U]     = (*Values)[Index];
                Turned[V]     = (*Values)[Index + 1];
                Turned[Spine] = (*Values)[Index + 2];
                for (int32 Component = 0; Component < 3; ++Component)
                {
                    (*Values)[Index + Component] = Turned[Component];
                }
            }
        }

        Out.Normals.Type   = EUSDValueType::Vec3d;
        Out.Normals.bArray = true;
        for (double Value : Normals)
        {
            const uint8* Bytes = reinterpret_cast<const uint8*>(&Value);
            Out.Normals.Data.Append(Bytes, sizeof(double));
        }
    }

    TArray<double> GetDoubles(const FString& AttributePath) const
    {
        TArray<double> Result;
        if (const FUSDValue* Value = GetValue(AttributePath))
        {
            USD::GetComponents(*Value, Result);
        }

        return Result;
    }

    // A NURBS patch as a mesh: its surface tessellated across each knot span and cut along its trim curves, with its normals from its tangents,
    // and every two-component primvar blended over it as its interpolation says: vertex ones with the surface's basis and weights, varying and
    // faceVarying ones bilinearly between span corners, uniform ones per span. Without st the coordinates are the patch's parameters
    bool ConvertNurbsPatch(const FString& Path, FImportNode& Node, FString& OutError)
    {
        if (LeaveOutMesh(Path, false, false, Node))
        {
            return true;
        }

        FNURBSSurface Surface;
        Surface.UCount = static_cast<int32>(GetNumber(Path + TEXT(".uVertexCount"), 0.0));
        Surface.VCount = static_cast<int32>(GetNumber(Path + TEXT(".vVertexCount"), 0.0));
        Surface.UOrder = static_cast<int32>(GetNumber(Path + TEXT(".uOrder"), 0.0));
        Surface.VOrder = static_cast<int32>(GetNumber(Path + TEXT(".vOrder"), 0.0));
        Surface.UKnots = GetDoubles(Path + TEXT(".uKnots"));
        Surface.VKnots = GetDoubles(Path + TEXT(".vKnots"));
        Surface.Points = GetDoubles(Path + TEXT(".points"));
        FUSDSkinBinding Skin;
        FDoubleMatrix      SkelToPrim;
        const int32     SkinSkeleton = GetSkinning(Path, Skin, SkelToPrim);
        if (SkinSkeleton >= 0 && !PlaceInBindPose(Path, Skin, SkeletonEntries[SkinSkeleton].Skeleton, SkelToPrim, Surface.Points))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' is skinned to '%s' but can't be placed in its bind pose, so its points are placed as authored"), *Path, *Skin.SkeletonPath));
        }

        Surface.Weights = GetDoubles(Path + TEXT(".pointWeights"));
        if (Surface.Weights.Size() != Surface.Points.Size() / 3)
        {
            Surface.Weights.Clear();
        }

        const TArray<double> URange = GetDoubles(Path + TEXT(".uRange"));
        const TArray<double> VRange = GetDoubles(Path + TEXT(".vRange"));
        for (int32 Index = 0; Index < 2; ++Index)
        {
            Surface.URange[Index] = URange.Size() == 2 ? URange[Index] : 0.0;
            Surface.VRange[Index] = VRange.Size() == 2 ? VRange[Index] : 0.0;
        }

        const TArray<int32>  LoopCounts   = GetInts(Path + TEXT(".trimCurve:counts"));
        const TArray<int32>  Orders       = GetInts(Path + TEXT(".trimCurve:orders"));
        const TArray<int32>  VertexCounts = GetInts(Path + TEXT(".trimCurve:vertexCounts"));
        const TArray<double> Knots        = GetDoubles(Path + TEXT(".trimCurve:knots"));
        const TArray<double> Ranges       = GetDoubles(Path + TEXT(".trimCurve:ranges"));
        const TArray<double> TrimPoints   = GetDoubles(Path + TEXT(".trimCurve:points"));
        bool  bTrimsFit = true;
        int32 Curve = 0;
        int32 Knot  = 0;
        int32 Point = 0;
        for (int32 Count : LoopCounts)
        {
            FNURBSTrimLoop& Loop = Surface.TrimLoops.Emplace();
            for (int32 Index = 0; Index < Count && bTrimsFit; ++Index, ++Curve)
            {
                const int32 CurveOrder  = Curve < Orders.Size() ? Orders[Curve] : 0;
                const int32 CurvePoints = Curve < VertexCounts.Size() ? VertexCounts[Curve] : 0;
                bTrimsFit = CurveOrder > 0 && CurvePoints > 0 && static_cast<int64>(CurvePoints) + CurveOrder <= Knots.Size() - Knot &&
                            static_cast<int64>(CurvePoints) * 3 <= TrimPoints.Size() - Point * 3;
                if (!bTrimsFit)
                {
                    break;
                }

                FNURBSTrimCurve& Trim = Loop.Curves.Emplace();
                Trim.Order = CurveOrder;
                for (int32 Step = 0; Step < CurvePoints + CurveOrder; ++Step)
                {
                    Trim.Knots.Add(Knots[Knot++]);
                }

                for (int32 Step = 0; Step < CurvePoints * 3; ++Step)
                {
                    Trim.Points.Add(TrimPoints[Point * 3 + Step]);
                }

                Point += CurvePoints;
                if (Curve * 2 + 1 < Ranges.Size())
                {
                    Trim.Range[0] = Ranges[Curve * 2];
                    Trim.Range[1] = Ranges[Curve * 2 + 1];
                }
            }
        }

        FNURBSTessellation Tessellation;
        FString            Error;
        bool bTessellated = bTrimsFit && NURBS::Tessellate(Surface, NurbsSegmentsPerSpan, Tessellation, Error);
        if (!bTessellated && !Surface.TrimLoops.IsEmpty())
        {
            Surface.TrimLoops.Clear();
            bTessellated = NURBS::Tessellate(Surface, NurbsSegmentsPerSpan, Tessellation, Error);
            if (bTessellated)
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has trim curves that don't fit together, so it's imported untrimmed"), *Path));
            }
        }

        if (!bTessellated)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' can't be tessellated, as %s, so it's left out"), *Path, *Error));
            return true;
        }

        FUSDGeneratedMesh Generated;
        Generated.bLeftHanded  = GetToken(Path + TEXT(".orientation"), TEXT("rightHanded")) == TEXT("leftHanded");
        Generated.bFaceSubsets = false;
        Generated.bBindPosed   = true;
        Generated.Points       = Tessellation.Positions;
        Generated.Indices      = Tessellation.Triangles;
        Generated.Counts.Reset(Tessellation.Triangles.Size() / 3, 3);
        Generated.NormalsInterpolation = FString(TEXT("vertex"));
        Generated.Normals.Type   = EUSDValueType::Vec3d;
        Generated.Normals.bArray = true;
        for (double Component : Tessellation.Normals)
        {
            const double Value = Generated.bLeftHanded ? -Component : Component;
            Generated.Normals.Data.Append(reinterpret_cast<const uint8*>(&Value), sizeof(double));
        }

        double MinU, MaxU, MinV, MaxV;
        NURBS::GetRange(Surface.UKnots, Surface.UCount, Surface.UOrder, Surface.URange, MinU, MaxU);
        NURBS::GetRange(Surface.VKnots, Surface.VCount, Surface.VOrder, Surface.VRange, MinV, MaxV);
        const int32 NumVertices = Tessellation.Parameters.Size() / 2;
        TArray<double>& ParameterCoordinates = Generated.PointTexCoords.FindOrAdd(FString());
        for (int32 Vertex = 0; Vertex < NumVertices; ++Vertex)
        {
            ParameterCoordinates.Add((Tessellation.Parameters[Vertex * 2] - MinU) / (MaxU - MinU));
            ParameterCoordinates.Add((Tessellation.Parameters[Vertex * 2 + 1] - MinV) / (MaxV - MinV));
        }

        const int32 SpansU = Surface.UCount - Surface.UOrder + 1;
        const int32 SpansV = Surface.VCount - Surface.VOrder + 1;
        const FUSDValue* Properties = GetPrimField(Path, TEXT("properties"));
        for (int32 Property = 0; Properties && Property < Properties->Strings.Size(); ++Property)
        {
            const FString& Name = Properties->Strings[Property];
            if (!Name.StartsWith(TEXT("primvars:")) || Name.EndsWith(TEXT(":indices")))
            {
                continue;
            }

            const FUSDPrimvar Primvar = GetPrimvar(Path + TEXT(".") + Name, TEXT("vertex"));
            if (!Primvar.Values || Primvar.Count == 0 || USD::GetNumComponents(Primvar.Values->Type) != 2)
            {
                continue;
            }

            // The primvar's values per element its interpolation counts, indices applied
            const int32 Elements = Primvar.Interpolation == TEXT("constant") ? 1 : Primvar.Interpolation == TEXT("uniform") ? SpansU * SpansV :
                                   Primvar.Interpolation == TEXT("vertex") ? Surface.UCount * Surface.VCount : (SpansU + 1) * (SpansV + 1);
            TArray<double> Values;
            for (int32 Element = 0; Element < Elements; ++Element)
            {
                const int32 Source = Primvar.Indices.IsEmpty() ? Element : (Element < Primvar.Indices.Size() ? Primvar.Indices[Element] : -1);
                const bool  bValid = Source >= 0 && Source < Primvar.Count;
                Values.Add(bValid ? USD::GetComponent(*Primvar.Values, Source * 2) : 0.0);
                Values.Add(bValid ? USD::GetComponent(*Primvar.Values, Source * 2 + 1) : 0.0);
            }

            TArray<double>& PerVertex = Generated.PointTexCoords.FindOrAdd(Name.SubString(9, Name.Length() - 9));
            PerVertex.Clear();
            for (int32 Vertex = 0; Vertex < NumVertices; ++Vertex)
            {
                const double U = Tessellation.Parameters[Vertex * 2];
                const double V = Tessellation.Parameters[Vertex * 2 + 1];
                double Value[2] = {};
                if (Primvar.Interpolation == TEXT("vertex"))
                {
                    NURBS::EvaluateControlData(Surface, Values, 2, U, V, Value);
                }
                else if (Primvar.Interpolation != TEXT("constant"))
                {
                    double FractionU = 0.0, FractionV = 0.0;
                    const int32 SpanU = NURBS::FindSpan(Surface.UKnots, Surface.UCount, Surface.UOrder, U, FractionU);
                    const int32 SpanV = NURBS::FindSpan(Surface.VKnots, Surface.VCount, Surface.VOrder, V, FractionV);
                    for (int32 Axis = 0; Axis < 2; ++Axis)
                    {
                        if (Primvar.Interpolation == TEXT("uniform"))
                        {
                            Value[Axis] = Values[(SpanV * SpansU + SpanU) * 2 + Axis];
                            continue;
                        }

                        const int32  Corner = SpanV * (SpansU + 1) + SpanU;
                        const double Bottom = Values[Corner * 2 + Axis] * (1.0 - FractionU) + Values[(Corner + 1) * 2 + Axis] * FractionU;
                        const double Top    = Values[(Corner + SpansU + 1) * 2 + Axis] * (1.0 - FractionU) + Values[(Corner + SpansU + 2) * 2 + Axis] * FractionU;
                        Value[Axis] = Bottom * (1.0 - FractionV) + Top * FractionV;
                    }
                }
                else
                {
                    Value[0] = Values[0];
                    Value[1] = Values[1];
                }

                PerVertex.Append({ Value[0], Value[1] });
            }
        }

        return ConvertMesh(Path, Node, OutError, &Generated);
    }

    // A tetrahedral mesh as the mesh of its surface: the faces it authors, or else those UsdGeomTetMesh::ComputeSurfaceFaces finds, each
    // tetrahedron's faces that no other tetrahedron shares, in their order
    bool ConvertTetMesh(const FString& Path, FImportNode& Node, FString& OutError)
    {
        if (LeaveOutMesh(Path, true, false, Node))
        {
            return true;
        }

        FUSDGeneratedMesh Generated;
        Generated.bLeftHanded  = GetToken(Path + TEXT(".orientation"), TEXT("rightHanded")) == TEXT("leftHanded");
        Generated.bFaceSubsets = false;
        Generated.Points       = GetDoubles(Path + TEXT(".points"));
        Generated.Indices      = GetInts(Path + TEXT(".surfaceFaceVertexIndices"));
        if (Generated.Indices.IsEmpty())
        {
            static constexpr int32 TetFaces[4][3] = { { 1, 2, 3 }, { 0, 3, 2 }, { 0, 1, 3 }, { 0, 2, 1 } };
            const TArray<int32> Tets = GetInts(Path + TEXT(".tetVertexIndices"));
            TMap<FString, TPair<int32, int32>> Faces;
            TArray<int32> Triangles;
            for (int32 Tet = 0; Tet + 4 <= Tets.Size(); Tet += 4)
            {
                for (const int32 (&Face)[3] : TetFaces)
                {
                    int32 Corners[3] = { Tets[Tet + Face[0]], Tets[Tet + Face[1]], Tets[Tet + Face[2]] };
                    int32 Sorted[3]  = { Corners[0], Corners[1], Corners[2] };
                    std::sort(Sorted, Sorted + 3);
                    const FString Key = FString::Printf(TEXT("%d %d %d"), Sorted[0], Sorted[1], Sorted[2]);
                    if (TPair<int32, int32>* Existing = Faces.Find(Key))
                    {
                        ++Existing->First;
                        continue;
                    }

                    Faces.Add(Key, TPair<int32, int32>(1, Triangles.Size()));
                    Triangles.Append({ Corners[0], Corners[1], Corners[2] });
                }
            }

            TArray<int32> Surface;
            for (int32 Index = 0; Index < Triangles.Size(); Index += 3)
            {
                int32 Sorted[3] = { Triangles[Index], Triangles[Index + 1], Triangles[Index + 2] };
                std::sort(Sorted, Sorted + 3);
                if (Faces.Find(FString::Printf(TEXT("%d %d %d"), Sorted[0], Sorted[1], Sorted[2]))->First == 1)
                {
                    Surface.Add(Index);
                }
            }

            // In the order OpenUSD sorts them, by their corners as authored
            Surface.SortWithPredicate([&Triangles](int32 Left, int32 Right)
            {
                for (int32 Corner = 0; Corner < 3; ++Corner)
                {
                    if (Triangles[Left + Corner] != Triangles[Right + Corner])
                    {
                        return Triangles[Left + Corner] < Triangles[Right + Corner];
                    }
                }

                return false;
            });

            for (int32 Index : Surface)
            {
                Generated.Indices.Append({ Triangles[Index], Triangles[Index + 1], Triangles[Index + 2] });
            }
        }

        Generated.Counts.Reset(Generated.Indices.Size() / 3, 3);
        return ConvertMesh(Path, Node, OutError, &Generated);
    }

    // A volume's fields: each field relationship's field prim, an OpenVDB asset's file or files over time with the grid it names; Field3D
    // files, which nothing reads, are left out with a warning
    int32 ConvertVolume(const FString& Path, const FString& Name)
    {
        FImportVolume Volume;
        Volume.Name = Name;
        const double SecondsPerCode = 1.0 / TimeCodesPerSecond;

        const FUSDValue* Properties = GetPrimField(Path, TEXT("properties"));
        for (int32 Property = 0; Properties && Property < Properties->Strings.Size(); ++Property)
        {
            const FString& Relationship = Properties->Strings[Property];
            const TArray<FString> Targets = Relationship.StartsWith(TEXT("field:")) ? USD::GetForwardedTargets(Stage, Path + TEXT(".") + Relationship) : TArray<FString>();
            if (Targets.IsEmpty())
            {
                continue;
            }

            const FString FieldPath = Targets[0];
            const FString FieldType = GetPrimToken(FieldPath, TEXT("typeName"));
            if (FieldType != TEXT("OpenVDBAsset"))
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' is a %s field, which isn't read, so volume '%s' goes without it"), *FieldPath, FieldType.IsEmpty() ? TEXT("typeless") : *FieldType, *Name));
                continue;
            }

            FImportVolumeField Field;
            Field.Name      = Relationship.SubString(6, Relationship.Length() - 6);
            Field.GridName  = GetToken(FieldPath + TEXT(".fieldName"), TEXT(""));
            Field.GridIndex = static_cast<int32>(GetNumber(FieldPath + TEXT(".fieldIndex"), 0.0));

            const FUSDSpec*  FileSpec = USD::FindSpec(Stage, FieldPath + TEXT(".filePath"));
            const FUSDValue* Samples  = FileSpec ? USD::FindField(*FileSpec, TEXT("timeSamples")) : nullptr;
            const FUSDValue* Default  = FileSpec ? USD::FindField(*FileSpec, TEXT("default")) : nullptr;
            if (Samples && Samples->Children && !Samples->Children->IsEmpty())
            {
                for (int32 Sample = 0; Sample < Samples->Children->Size(); ++Sample)
                {
                    const FUSDValue& File = (*Samples->Children)[Sample];
                    if (File.Type == EUSDValueType::AssetPath && !File.Strings.IsEmpty() && !File.Strings[0].IsEmpty() && Samples->Data.Size() >= (Sample + 1) * 8)
                    {
                        // A time sample map keeps its times as doubles in its data
                        double Time = 0.0;
                        Memory::Memcpy(&Time, Samples->Data.Data() + Sample * sizeof(double), sizeof(double));
                        Field.SourcePaths.Add(ResolveFile(File::NormalizePath(File.Strings[0])));
                        Field.Times.Add(Time * SecondsPerCode);
                    }
                }
            }
            else if (Default && Default->Type == EUSDValueType::AssetPath && !Default->Strings.IsEmpty() && !Default->Strings[0].IsEmpty())
            {
                Field.SourcePaths.Add(ResolveFile(File::NormalizePath(Default->Strings[0])));
            }

            if (Field.SourcePaths.IsEmpty())
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' names no file, so volume '%s' goes without it"), *FieldPath, *Name));
                continue;
            }

            Volume.Fields.Add(::Move(Field));
        }

        if (Volume.Fields.IsEmpty())
        {
            return -1;
        }

        Scene.Volumes.Add(::Move(Volume));
        return Scene.Volumes.Size() - 1;
    }

    // Refine a subdivision surface's cage to the settings' level in place: its points, faces, holes and material slots, and each texture
    // coordinate set's UVs per refined face corner. False, with a warning, leaves the cage for a scheme that can't refine it, such as Loop
    // with a face that isn't a triangle
    bool Subdivide(const FString& Path, const FString& Scheme, const TArray<FUSDRefinedPrimvar>& Primvars, TArray<double>& InOutPoints, TArray<int32>& InOutCounts, TArray<int32>& InOutIndices, TArray<bool>& InOutHoles, TArray<int32>& InOutFaceSlots, TMap<FString, int32>& OutCornerPrimvars)
    {
        static const CHAR_T* const LinearTokens[] = { TEXT("none"), TEXT("cornersOnly"), TEXT("cornersPlus1"), TEXT("cornersPlus2"), TEXT("boundaries"), TEXT("all") };

        FSubdivisionOptions Options;
        Options.Scheme = Scheme == TEXT("loop") ? ESubdivisionScheme::Loop : Scheme == TEXT("bilinear") ? ESubdivisionScheme::Bilinear : ESubdivisionScheme::CatmullClark;
        if (Scheme != TEXT("catmullClark") && Scheme != TEXT("loop") && Scheme != TEXT("bilinear"))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has the subdivision scheme '%s', which USD doesn't define, so it's refined as catmullClark"), *Path, *Scheme));
        }

        const FString Boundary = GetToken(Path + TEXT(".interpolateBoundary"), TEXT("edgeAndCorner"));
        Options.Boundary = Boundary == TEXT("none") ? ESubdivisionBoundary::None : Boundary == TEXT("edgeOnly") ? ESubdivisionBoundary::EdgeOnly : ESubdivisionBoundary::EdgeAndCorner;

        const FString Linear = GetToken(Path + TEXT(".faceVaryingLinearInterpolation"), TEXT("cornersPlus1"));
        Options.FaceVaryingLinear = ESubdivisionFaceVaryingLinear::CornersPlus1;
        for (int32 Index = 0; Index < 6; ++Index)
        {
            Options.FaceVaryingLinear = Linear == LinearTokens[Index] ? static_cast<ESubdivisionFaceVaryingLinear>(Index) : Options.FaceVaryingLinear;
        }

        Options.TriangleRule = GetToken(Path + TEXT(".triangleSubdivisionRule"), TEXT("catmullClark")) == TEXT("smooth") ? ESubdivisionTriangleRule::Smooth : ESubdivisionTriangleRule::CatmullClark;

        // Faces with fewer than three corners aren't part of the surface
        FSubdivisionCage Cage;
        Cage.NumVertices = InOutPoints.Size() / 3;
        TArray<int32> CageFaces;
        TArray<int32> CageCornerStarts;
        for (int32 Face = 0, Start = 0; Face < InOutCounts.Size(); Start += InOutCounts[Face], ++Face)
        {
            if (InOutCounts[Face] < 3)
            {
                continue;
            }

            if (InOutHoles[Face])
            {
                Cage.Holes.Add(CageFaces.Size());
            }

            CageFaces.Add(Face);
            CageCornerStarts.Add(Start);
            Cage.FaceVertexCounts.Add(InOutCounts[Face]);
            for (int32 Corner = 0; Corner < InOutCounts[Face]; ++Corner)
            {
                Cage.FaceVertexIndices.Add(InOutIndices[Start + Corner]);
            }
        }

        // Creases run along chains of vertices, with a sharpness for each chain or for each of its edges
        const TArray<int32>  CreaseIndices     = GetInts(Path + TEXT(".creaseIndices"));
        const TArray<int32>  CreaseLengths     = GetInts(Path + TEXT(".creaseLengths"));
        const TArray<double> CreaseSharpnesses = GetDoubles(Path + TEXT(".creaseSharpnesses"));
        int32 NumCreaseEdges = 0;
        for (int32 Length : CreaseLengths)
        {
            NumCreaseEdges += Math::Max(Length - 1, 0);
        }

        const bool bPerCrease = CreaseSharpnesses.Size() == CreaseLengths.Size();
        if (!CreaseLengths.IsEmpty() && !bPerCrease && CreaseSharpnesses.Size() != NumCreaseEdges)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has %d crease sharpnesses for %d creases of %d edges, so its creases are left out"), *Path, CreaseSharpnesses.Size(), CreaseLengths.Size(), NumCreaseEdges));
        }
        else
        {
            for (int32 Crease = 0, Start = 0, Edge = 0; Crease < CreaseLengths.Size(); Start += CreaseLengths[Crease], ++Crease)
            {
                for (int32 Index = 0; Index + 1 < CreaseLengths[Crease] && Start + Index + 1 < CreaseIndices.Size(); ++Index, ++Edge)
                {
                    Cage.CreaseEdges.Add(CreaseIndices[Start + Index]);
                    Cage.CreaseEdges.Add(CreaseIndices[Start + Index + 1]);
                    Cage.CreaseSharpnesses.Add(static_cast<float>(CreaseSharpnesses[bPerCrease ? Crease : Edge]));
                }
            }
        }

        Cage.Corners = GetInts(Path + TEXT(".cornerIndices"));
        for (double Sharpness : GetDoubles(Path + TEXT(".cornerSharpnesses")))
        {
            Cage.CornerSharpnesses.Add(static_cast<float>(Sharpness));
        }

        // Face-varying primvars refine as channels of the surface, split along their seams: each one's values per corner
        TArray<FString>       ChannelNames;
        TArray<TArray<int32>> ChannelValues;
        TArray<int32>         ChannelCounts;
        for (const FUSDRefinedPrimvar& Each : Primvars)
        {
            const FString&    Name    = Each.Name;
            const FUSDPrimvar Primvar = GetPrimvar(Path + TEXT(".primvars:") + Name, TEXT("constant"));
            if (!Primvar.Values || Primvar.Interpolation != TEXT("faceVarying"))
            {
                continue;
            }

            TArray<int32>& FaceValues = ChannelValues.Emplace();
            FaceValues.Reserve(Cage.FaceVertexIndices.Size());
            for (int32 Face = 0; Face < CageFaces.Size(); ++Face)
            {
                for (int32 Corner = 0; Corner < Cage.FaceVertexCounts[Face]; ++Corner)
                {
                    FaceValues.Add(LookUp(Primvar, CageFaces[Face], 0, CageCornerStarts[Face] + Corner));
                }
            }

            ChannelNames.Add(Name);
            ChannelCounts.Add(Primvar.Count);
        }

        // The last surface's refiner serves any surface identical in everything it was built from, as a deforming mesh's frames are
        const FSubdivisionOptions& KeptOptions = LastRefined.Options;
        const bool bSameSurface = LastRefined.Refiner && KeptOptions.Scheme == Options.Scheme && KeptOptions.Boundary == Options.Boundary &&
                                  KeptOptions.FaceVaryingLinear == Options.FaceVaryingLinear && KeptOptions.TriangleRule == Options.TriangleRule && KeptOptions.CreaseMethod == Options.CreaseMethod &&
                                  LastRefined.Cage.NumVertices == Cage.NumVertices && LastRefined.Cage.FaceVertexCounts == Cage.FaceVertexCounts &&
                                  LastRefined.Cage.FaceVertexIndices == Cage.FaceVertexIndices && LastRefined.Cage.CreaseEdges == Cage.CreaseEdges &&
                                  LastRefined.Cage.CreaseSharpnesses == Cage.CreaseSharpnesses && LastRefined.Cage.Corners == Cage.Corners &&
                                  LastRefined.Cage.CornerSharpnesses == Cage.CornerSharpnesses && LastRefined.Cage.Holes == Cage.Holes && LastRefined.ChannelNames == ChannelNames &&
                                  LastRefined.ChannelValues == ChannelValues && LastRefined.ChannelCounts == ChannelCounts;
        if (!bSameSurface)
        {
            FString                         Error;
            TUniquePtr<FSubdivisionRefiner> Built = MakeUniquePtr<FSubdivisionRefiner>();
            LastRefined = FRefinedSurface();
            if (!Built->Create(Cage, Options, Error))
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' can't be refined as a subdivision surface, so its cage is imported: %s"), *Path, *Error));
                return false;
            }

            for (const FString& Warning : Built->GetWarnings())
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' %s"), *Path, *Warning));
            }

            for (int32 Index = 0; Index < ChannelNames.Size(); ++Index)
            {
                if (Built->AddFaceVaryingChannel(ChannelValues[Index], ChannelCounts[Index], Error) < 0)
                {
                    AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has a primvar '%s' the surface can't refine, so it's left out: %s"), *Path, *ChannelNames[Index], *Error));
                    continue;
                }

                LastRefined.Channels.Add(ChannelNames[Index]);
            }

            if (!Built->Refine(SubdivisionLevel, Error))
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' is refined to level %d rather than %d: %s"), *Path, Built->GetNumLevels() - 1, SubdivisionLevel, *Error));
            }

            LastRefined.FaceStarts.Resize(Built->GetNumFaces());
            for (int32 Face = 0, Start = 0; Face < Built->GetNumFaces(); Start += Built->GetFaceVertexCounts()[Face], ++Face)
            {
                LastRefined.FaceStarts[Face] = Start;
            }

            LastRefined.Options       = Options;
            LastRefined.Cage          = Cage;
            LastRefined.ChannelNames  = ::Move(ChannelNames);
            LastRefined.ChannelValues = ::Move(ChannelValues);
            LastRefined.ChannelCounts = ::Move(ChannelCounts);
            LastRefined.Refiner       = ::Move(Built);
        }

        const FSubdivisionRefiner& Refiner  = *LastRefined.Refiner;
        const TArray<FString>&     Channels = LastRefined.Channels;
        if (LastRefined.CageFaces != CageFaces)
        {
            LastRefined.CageFaces = CageFaces;
            LastRefined.TexCoords.Clear();
        }

        // The points through scratch arrays kept from frame to frame, as a deforming mesh's are refined every frame
        TArray<float>& Source  = SubdivisionSource;
        TArray<float>& Refined = SubdivisionRefined;
        Source.Resize(InOutPoints.Size());
        for (int32 Index = 0; Index < InOutPoints.Size(); ++Index)
        {
            Source[Index] = static_cast<float>(InOutPoints[Index]);
        }

        Refiner.InterpolateVertex(Source.Data(), 3, Refined);

        const TArray<int32>& Indices    = Refiner.GetFaceVertexIndices();
        const TArray<int32>& BaseFaces  = Refiner.GetBaseFaces();
        const TArray<int32>& FaceStarts = LastRefined.FaceStarts;

        // Each set refines into one kept with the surface, which the caller reads in place by its index, so none is copied a frame

        for (const FUSDRefinedPrimvar& Each : Primvars)
        {
            const FString&    Name    = Each.Name;
            const int32       Width   = Each.Width;
            const FUSDPrimvar Primvar = GetPrimvar(Path + TEXT(".primvars:") + Name, TEXT("constant"));
            const int32       Channel = Channels.Find(Name);
            if (!Primvar.Values || (Primvar.Interpolation == TEXT("faceVarying") && Channel < 0))
            {
                continue;
            }

            // A set refines to the same corners as long as it reads the same values, as a deforming mesh's unchanging UVs do every frame
            int32 KeptIndex = -1;
            for (int32 Candidate = 0; Candidate < LastRefined.TexCoords.Size(); ++Candidate)
            {
                KeptIndex = LastRefined.TexCoords[Candidate].Name == Name ? Candidate : KeptIndex;
            }

            FRefinedTexCoords* Kept = KeptIndex >= 0 ? &LastRefined.TexCoords[KeptIndex] : nullptr;

            const FUSDBytes& Data = Primvar.Values->Data;
            if (Kept && Kept->Interpolation == Primvar.Interpolation && Kept->Type == Primvar.Values->Type && Kept->Indices == Primvar.Indices && Kept->Data.Size() == Data.Size() &&
                (Kept->Data.Data() == Data.Data() || Memory::Memcmp(Kept->Data.Data(), Data.Data(), Data.Size()) == 0))
            {
                OutCornerPrimvars.FindOrAdd(Name) = KeptIndex;
                continue;
            }

            // Each set's values as floats, refined as its interpolation says: through the channel, smoothly as the points, or linearly
            const bool bPerPoint = Primvar.Interpolation == TEXT("vertex") || Primvar.Interpolation == TEXT("varying");
            TArray<float> Values;
            Values.Reset((Channel >= 0 ? Primvar.Count : bPerPoint ? Cage.NumVertices : 0) * Width, 0.0f);
            for (int32 Value = 0; Value < Values.Size() / Width; ++Value)
            {
                const int32 Element = Channel >= 0 ? Value : LookUp(Primvar, 0, Value, 0);
                for (int32 Component = 0; Component < Width && Element >= 0; ++Component)
                {
                    Values[Value * Width + Component] = static_cast<float>(USD::GetComponent(*Primvar.Values, Element * Width + Component));
                }
            }

            TArray<float> RefinedValues;
            if (Channel >= 0)
            {
                Refiner.InterpolateFaceVarying(Channel, Values.Data(), Width, RefinedValues);
            }
            else if (Primvar.Interpolation == TEXT("vertex"))
            {
                Refiner.InterpolateVertex(Values.Data(), Width, RefinedValues);
            }
            else if (bPerPoint)
            {
                Refiner.InterpolateVarying(Values.Data(), Width, RefinedValues);
            }

            if (!Kept)
            {
                KeptIndex = LastRefined.TexCoords.Size();
                Kept      = &LastRefined.TexCoords.Emplace();
            }

            TArray<double>& Corners = Kept->Corners;
            Corners.Reset(Indices.Size() * Width, 0.0);
            for (int32 Face = 0; Face < Refiner.GetNumFaces(); ++Face)
            {
                for (int32 Corner = FaceStarts[Face]; Corner < FaceStarts[Face] + Refiner.GetFaceVertexCounts()[Face]; ++Corner)
                {
                    const int32 Element = Channel >= 0 ? Refiner.GetFaceVaryingIndices(Channel)[Corner] : bPerPoint ? Indices[Corner] : LookUp(Primvar, CageFaces[BaseFaces[Face]], 0, 0);
                    for (int32 Component = 0; Component < Width && Element >= 0; ++Component)
                    {
                        Corners[Corner * Width + Component] = Channel >= 0 || bPerPoint ? RefinedValues[Element * Width + Component] : USD::GetComponent(*Primvar.Values, Element * Width + Component);
                    }
                }
            }

            Kept->Name          = Name;
            Kept->Interpolation = Primvar.Interpolation;
            Kept->Type          = Primvar.Values->Type;
            Kept->Data          = Data;
            Kept->Indices       = Primvar.Indices;
            OutCornerPrimvars.FindOrAdd(Name) = KeptIndex;
        }

        InOutPoints.Resize(Refined.Size());
        for (int32 Index = 0; Index < Refined.Size(); ++Index)
        {
            InOutPoints[Index] = Refined[Index];
        }

        TArray<int32> FaceSlots;
        FaceSlots.Resize(Refiner.GetNumFaces());
        InOutHoles.Resize(Refiner.GetNumFaces());
        for (int32 Face = 0; Face < Refiner.GetNumFaces(); ++Face)
        {
            FaceSlots[Face]  = InOutFaceSlots[CageFaces[BaseFaces[Face]]];
            InOutHoles[Face] = Refiner.IsHole(Face);
        }

        InOutFaceSlots = ::Move(FaceSlots);
        InOutCounts    = Refiner.GetFaceVertexCounts();
        InOutIndices   = Indices;
        return true;
    }

    // A prim's transform to the stage's space, its ancestors' composed above its own up to one that resets the transform stack
    FDoubleMatrix ComputeWorldTransform(const FString& Path)
    {
        FDoubleMatrix World = DoubleMatrix::MakeIdentity();
        for (FString Current = Path; Current.Length() > 1; Current = USD::GetParentPrimPath(Current))
        {
            bool bResetsStack = false;
            World = DoubleMatrix::Multiply(World, ComputeLocalTransform(Current, bResetsStack));
            if (bResetsStack)
            {
                break;
            }
        }

        return World;
    }

    // The skeleton at a path, read the first time it's asked for; -1 for none
    int32 FindSkeleton(const FString& Path)
    {
        if (const int32* Index = SkeletonIndices.Find(Path))
        {
            return SkeletonEntries[*Index].bValid ? *Index : -1;
        }

        const int32 Index = SkeletonEntries.Size();
        FUSDSkeletonEntry& Entry = SkeletonEntries.Emplace();
        FString Error;
        Entry.bValid = USDSkel::ReadSkeleton(Stage, Path, Entry.Skeleton, Error);
        if (!Entry.bValid)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("%s, so the prims it skins are placed as authored"), *Error));
        }

        SkeletonIndices.Add(Path, Index);
        return Entry.bValid ? Index : -1;
    }

    // A prim UsdSkel skins with joint influences: its binding, the transform from its skeleton's space into its own, and its skeleton, or -1
    // for one it doesn't. Blend shapes alone leave a bind pose as authored
    int32 GetSkinning(const FString& Path, FUSDSkinBinding& OutBinding, FDoubleMatrix& OutSkelToPrim)
    {
        TArray<FString> Warnings;
        const bool bBound = USDSkel::GetBinding(Stage, Path, bHasStartTimeCode ? StartTimeCode : 0.0, OutBinding, Warnings);
        for (const FString& Warning : Warnings)
        {
            AddWarningOnce(Scene, Warning);
        }

        const int32 Skeleton = bBound && OutBinding.bJointInfluences ? FindSkeleton(OutBinding.SkeletonPath) : -1;
        if (Skeleton < 0)
        {
            return -1;
        }

        OutSkelToPrim = DoubleMatrix::Multiply(ComputeWorldTransform(OutBinding.SkeletonPath), DoubleMatrix::Invert(ComputeWorldTransform(Path)));
        SkinnedPrims.Add(Path, Skeleton);
        ++NumSkinnedPrims;
        return Skeleton;
    }

    // A skinned prim's points in their bind pose, as UsdSkel poses them with each joint at its bind transform: through the geometry bind
    // transform into the skeleton's space, weighted by the joints, and from there into the prim's own space
    bool PlaceInBindPose(const FString& Path, const FUSDSkinBinding& Binding, const FUSDSkeleton& Skeleton, const FDoubleMatrix& SkelToPrim, TArray<double>& InOutPoints)
    {
        if (Skeleton.BindTransforms.IsEmpty())
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has no bind transform for each joint, so '%s' is placed as authored"), *Skeleton.Path, *Path));
            return true;
        }

        const int32 NumPoints = InOutPoints.Size() / 3;
        TArray<float> Points;
        Points.Resize(InOutPoints.Size());
        for (int32 Index = 0; Index < InOutPoints.Size(); ++Index)
        {
            Points[Index] = static_cast<float>(InOutPoints[Index]);
        }

        TArray<FDoubleMatrix> BindPose;
        BindPose.Reset(Skeleton.Joints.Size(), DoubleMatrix::MakeIdentity());
        FString Error;
        if (!USDSkel::SkinPoints(Binding, Skeleton, BindPose, Points.Data(), NumPoints, Error))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' can't be skinned: %s"), *Path, *Error));
            return false;
        }

        for (int32 Point = 0; Point < NumPoints; ++Point)
        {
            const float* const P = &Points[Point * 3];
            double Placed[4];
            for (int32 Axis = 0; Axis < 4; ++Axis)
            {
                Placed[Axis] = P[0] * SkelToPrim.M[0][Axis] + P[1] * SkelToPrim.M[1][Axis] + P[2] * SkelToPrim.M[2][Axis] + SkelToPrim.M[3][Axis];
            }

            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                InOutPoints[Point * 3 + Axis] = Placed[Axis] / Placed[3];
            }
        }

        return true;
    }

    // A skinned prim's normals with its points in their bind pose, one a face corner, carried into the prim's space by the inverse transpose
    void PlaceNormalsInBindPose(const FString& Path, const FUSDSkinBinding& Binding, const FUSDSkeleton& Skeleton, const FDoubleMatrix& SkelToPrim, const TArray<int32>& Counts,
                                const TArray<int32>& Indices, int32 NumPoints, FUSDPrimvar& InOutNormals, FUSDValue& OutStorage)
    {
        if (Skeleton.BindTransforms.IsEmpty())
        {
            return;
        }

        TArray<float> Normals;
        Normals.Reset(Indices.Size() * 3, 0.0f);
        int32 Start = 0;
        for (int32 Face = 0; Face < Counts.Size(); Start += Counts[Face], ++Face)
        {
            for (int32 Corner = Start; Corner < Start + Counts[Face]; ++Corner)
            {
                const int32 Element = LookUp(InOutNormals, Face, Indices[Corner], Corner);
                for (int32 Axis = 0; Axis < 3 && Element >= 0; ++Axis)
                {
                    Normals[Corner * 3 + Axis] = static_cast<float>(USD::GetComponent(*InOutNormals.Values, Element * 3 + Axis));
                }
            }
        }

        TArray<FDoubleMatrix> BindPose;
        BindPose.Reset(Skeleton.Joints.Size(), DoubleMatrix::MakeIdentity());
        FString Error;
        if (!USDSkel::SkinNormals(Binding, Skeleton, BindPose, Indices.Data(), NumPoints, Normals.Data(), Indices.Size(), Error))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' can't have its normals skinned: %s"), *Path, *Error));
            return;
        }

        const FDoubleMatrix Inverse = DoubleMatrix::Invert(SkelToPrim);
        OutStorage = FUSDValue();
        OutStorage.Type   = EUSDValueType::Vec3d;
        OutStorage.bArray = true;
        for (int32 Corner = 0; Corner < Indices.Size(); ++Corner)
        {
            const float* const N = &Normals[Corner * 3];
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                const double Value = N[0] * Inverse.M[Axis][0] + N[1] * Inverse.M[Axis][1] + N[2] * Inverse.M[Axis][2];
                OutStorage.Data.Append(reinterpret_cast<const uint8*>(&Value), sizeof(double));
            }
        }

        InOutNormals.Values        = &OutStorage;
        SetInterpolation(InOutNormals, FString(TEXT("faceVarying")));
        InOutNormals.Indices.Clear();
        InOutNormals.Count         = Indices.Size();
    }

    // A mesh prim's points, faces, holes and material slots at the time the converter evaluates; true with no faces, after a warning, for
    // one that has no points or faces, which is left out
    bool ReadMeshFaces(const FString& Path, const FUSDGeneratedMesh* Generated, FUSDMeshFaces& OutFaces, FString& OutError)
    {
        OutFaces = FUSDMeshFaces();
        const FUSDValue* PointValues = Generated ? nullptr : GetValue(Path + TEXT(".points"));
        TArray<int32>    Counts      = Generated ? Generated->Counts : GetInts(Path + TEXT(".faceVertexCounts"));
        TArray<int32>    Indices     = Generated ? Generated->Indices : GetInts(Path + TEXT(".faceVertexIndices"));
        if ((!Generated && !PointValues) || Counts.IsEmpty() || Indices.IsEmpty())
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has no points or faces, so it's left out"), *Path));
            return true;
        }

        const int32 NumPoints = Generated ? Generated->Points.Size() / 3 : USD::GetNumElements(*PointValues);
        TArray<double> Points;
        if (Generated)
        {
            Points = Generated->Points;
        }
        else
        {
            // Three components per point, zero past a value that holds fewer
            USD::GetComponents(*PointValues, Points);
            const int32 NumRead = Points.Size();
            Points.Resize(NumPoints * 3);
            for (int32 Index = NumRead; Index < Points.Size(); ++Index)
            {
                Points[Index] = 0.0;
            }
        }

        int64 NumCorners = 0;
        for (int32 Count : Counts)
        {
            if (Count < 0)
            {
                OutError = FString::Printf(TEXT("'%s' has a face of %d corners"), *Path, Count);
                return false;
            }

            NumCorners += Count;
        }

        if (NumCorners != Indices.Size())
        {
            OutError = FString::Printf(TEXT("'%s' has %lld face corners but %d face vertex indices"), *Path, NumCorners, Indices.Size());
            return false;
        }

        for (int32 Index : Indices)
        {
            if (Index < 0 || Index >= NumPoints)
            {
                OutError = FString::Printf(TEXT("'%s' indexes a point it doesn't have"), *Path);
                return false;
            }
        }

        OutFaces.SkinSkeleton = Generated && Generated->bBindPosed ? -1 : GetSkinning(Path, OutFaces.Skin, OutFaces.SkelToPrim);
        if (OutFaces.SkinSkeleton >= 0 && !PlaceInBindPose(Path, OutFaces.Skin, SkeletonEntries[OutFaces.SkinSkeleton].Skeleton, OutFaces.SkelToPrim, Points))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' is skinned to '%s' but can't be placed in its bind pose, so its points are placed as authored"), *Path, *OutFaces.Skin.SkeletonPath));
        }

        OutFaces.bLeftHanded  = Generated ? Generated->bLeftHanded : GetToken(Path + TEXT(".orientation"), TEXT("rightHanded")) == TEXT("leftHanded");
        OutFaces.bDoubleSided = GetNumber(Path + TEXT(".doubleSided"), 0.0) != 0.0;
        OutFaces.Holes.Reset(Counts.Size(), false);
        for (int32 Hole : GetInts(Path + TEXT(".holeIndices")))
        {
            if (Hole >= 0 && Hole < OutFaces.Holes.Size())
            {
                OutFaces.Holes[Hole] = true;
            }
        }

        OutFaces.FaceSlots.Reset(Counts.Size(), 0);
        ReadSlotMaterials(Path, !Generated || Generated->bFaceSubsets, OutFaces.SlotMaterials, &OutFaces.FaceSlots);

        OutFaces.Points  = ::Move(Points);
        OutFaces.Counts  = ::Move(Counts);
        OutFaces.Indices = ::Move(Indices);
        return true;
    }

    // Each face's material slot: the mesh's own binding, or that of a GeomSubset of the materialBind family it belongs to; the slots' materials
    // in order, the mesh's own first, and each face's slot where InOutFaceSlots is given
    void ReadSlotMaterials(const FString& Path, bool bSubsets, TArray<FString>& OutMaterials, TArray<int32>* InOutFaceSlots)
    {
        OutMaterials.Add(ComputeBinding(Path));
        const FUSDValue* Children = bSubsets ? GetPrimField(Path, TEXT("primChildren")) : nullptr;
        for (const FString& Name : Children ? Children->Strings : TArray<FString>())
        {
            const FString SubsetPath = Path + TEXT("/") + Name;
            if (GetPrimToken(SubsetPath, TEXT("typeName")) != TEXT("GeomSubset") || GetToken(SubsetPath + TEXT(".elementType"), TEXT("face")) != TEXT("face"))
            {
                continue;
            }

            const FString Family = GetToken(SubsetPath + TEXT(".familyName"), TEXT(""));
            if (!Family.IsEmpty() && Family != TEXT("materialBind"))
            {
                continue;
            }

            const FString Material = ComputeBinding(SubsetPath);
            int32 Slot = OutMaterials.Find(Material);
            if (Slot < 0)
            {
                Slot = OutMaterials.Size();
                OutMaterials.Add(Material);
            }

            for (int32 Face : InOutFaceSlots ? GetInts(SubsetPath + TEXT(".indices")) : TArray<int32>())
            {
                if (Face >= 0 && Face < InOutFaceSlots->Size())
                {
                    (*InOutFaceSlots)[Face] = Slot;
                }
            }
        }
    }

    // A mesh prim's frame at the time the converter evaluates, in the engine's space: its faces refined when it's a subdivision surface, then
    // triangulated, or along InOutCorners and InOutTriangleFaces when they hold an earlier frame's triangles, each triangle a face with its
    // slot; normals as authored or smooth from the faces, UVs as each slot's material reads them, and velocities when authored per point
    // A geometry cache's frames leave colours out, as a cache doesn't hold them
    void BuildMeshFrame(const FString& Path, const FUSDGeneratedMesh* Generated, const TArray<FUSDCoordinates>& SlotCoordinates, FUSDMeshFaces& Faces, TArray<int32>& InOutCorners,
                        TArray<int32>& InOutTriangleFaces, FGeometryCacheSourceFrame& OutFrame, bool bWithColors = true)
    {
        OutFrame = FGeometryCacheSourceFrame();

        // The primvar the vertex colours come from: the one a slot's material reads as its base colour, else displayColor, else the first of a
        // colour type, as Blender writes its colour attributes; kept as the rule below says. displayColor's alpha is displayOpacity
        FString ColorName;
        bool    bColorRead = false;
        for (const FUSDCoordinates& Coordinates : SlotCoordinates)
        {
            if (!bColorRead && !Coordinates.ColorPrimvar.IsEmpty())
            {
                ColorName  = Coordinates.ColorPrimvar;
                bColorRead = true;
            }
        }

        ColorName = bColorRead ? ColorName : FindColorPrimvar(Path);

        const FUSDPrimvar ColorPrimvar   = bWithColors ? GetPrimvar(Path + TEXT(".primvars:") + ColorName, TEXT("constant")) : FUSDPrimvar();
        const FUSDPrimvar OpacityPrimvar = bWithColors && ColorName == TEXT("displayColor") ? GetPrimvar(Path + TEXT(".primvars:displayOpacity"), TEXT("constant")) : FUSDPrimvar();
        const int32       ColorWidth     = ColorPrimvar.Values ? Math::Min(USD::GetNumComponents(ColorPrimvar.Values->Type), 4) : 0;

        // Kept where a material reads them or a gprim without one shows them, or where they vary over the mesh; a constant colour on a gprim
        // whose material doesn't read it is the viewport's, as the curtains' displayColor is. A gprim's generated mesh takes a constant one
        const bool bColors = ColorPrimvar.Values && ColorWidth >= 3 && (bColorRead || ColorPrimvar.LookUpBy != EUSDLookUp::Constant) &&
                             (!Generated || ColorPrimvar.LookUpBy == EUSDLookUp::Constant);

        // A subdivision surface refines to the settings' level with its texture coordinates and colours; its normals, which USD ignores on one,
        // come from the refined faces
        TMap<FString, int32> CornerTexCoords;
        const auto FindRefined = [this, &CornerTexCoords](const FString& Name) -> const TArray<double>*
        {
            const int32* Index = CornerTexCoords.Find(Name);
            return Index ? &LastRefined.TexCoords[*Index].Corners : nullptr;
        };

        bool bSubdivided = false;
        const FString Scheme = Generated ? FString(TEXT("none")) : GetToken(Path + TEXT(".subdivisionScheme"), TEXT("catmullClark"));
        if (Scheme != TEXT("none") && bSubdivisionCages)
        {
            ++NumSubdivisionCages;
        }
        else if (Scheme != TEXT("none"))
        {
            TArray<FUSDRefinedPrimvar> Refined;
            for (const FUSDCoordinates& Coordinates : SlotCoordinates)
            {
                const FString Name = Coordinates.Primvar.IsEmpty() ? FString(TEXT("st")) : Coordinates.Primvar;
                if (!Refined.ContainsWithPredicate([&Name](const FUSDRefinedPrimvar& Primvar) { return Primvar.Name == Name; }))
                {
                    Refined.Add({ Name, 2 });
                }
            }

            if (bColors)
            {
                Refined.Add({ ColorName, ColorWidth });
                if (OpacityPrimvar.Values)
                {
                    Refined.Add({ FString(TEXT("displayOpacity")), 1 });
                }
            }

            TRACE_SCOPE(TEXT("USD: subdivide"));
            bSubdivided = Subdivide(Path, Scheme, Refined, Faces.Points, Faces.Counts, Faces.Indices, Faces.Holes, Faces.FaceSlots, CornerTexCoords);
        }

        const int32 NumPoints = Faces.Points.Size() / 3;
        FUSDPrimvar Normals;
        if (Generated && Generated->Normals.Type != EUSDValueType::Invalid)
        {
            Normals.Values        = &Generated->Normals;
            SetInterpolation(Normals, Generated->NormalsInterpolation);
            Normals.Count         = USD::GetNumElements(Generated->Normals);
        }
        else if (!bSubdivided)
        {
            Normals = GetPrimvar(Path + TEXT(".primvars:normals"), TEXT("constant"));
            if (!Normals.Values)
            {
                Normals = GetPrimvar(Path + TEXT(".normals"), TEXT("vertex"));
            }
        }

        FUSDValue PosedNormals;
        if (Faces.SkinSkeleton >= 0 && Normals.Values)
        {
            PlaceNormalsInBindPose(Path, Faces.Skin, SkeletonEntries[Faces.SkinSkeleton].Skeleton, Faces.SkelToPrim, Faces.Counts, Faces.Indices, NumPoints, Normals, PosedNormals);
        }

        // Without normals, smooth ones per point from the faces around it, weighted by their area
        TArray<double> PointNormals;
        if (!Normals.Values)
        {
            PointNormals.Reset(Faces.Points.Size(), 0.0);
            const double Half  = Faces.bLeftHanded ? -0.5 : 0.5;
            int32        Start = 0;
            for (int32 Face = 0; Face < Faces.Counts.Size(); Start += Faces.Counts[Face], ++Face)
            {
                const int32  Count   = Faces.Counts[Face];
                const int32* Corners = &Faces.Indices[Start];
                double Normal[3] = {};
                for (int32 Corner = 0; Corner < Count; ++Corner)
                {
                    const double* Current = &Faces.Points[Corners[Corner] * 3];
                    const double* Next    = &Faces.Points[Corners[Corner + 1 < Count ? Corner + 1 : 0] * 3];
                    Normal[0] += (Current[1] - Next[1]) * (Current[2] + Next[2]);
                    Normal[1] += (Current[2] - Next[2]) * (Current[0] + Next[0]);
                    Normal[2] += (Current[0] - Next[0]) * (Current[1] + Next[1]);
                }

                for (int32 Corner = 0; Corner < Count; ++Corner)
                {
                    double* Sum = &PointNormals[Corners[Corner] * 3];
                    Sum[0] += Half * Normal[0];
                    Sum[1] += Half * Normal[1];
                    Sum[2] += Half * Normal[2];
                }
            }
        }

        // Each face's triangles in its own winding, a clockwise face's corners taken in reverse
        if (InOutTriangleFaces.IsEmpty())
        {
            int32 NumTriangles = 0;
            for (int32 Face = 0; Face < Faces.Counts.Size(); ++Face)
            {
                NumTriangles += Faces.Holes[Face] ? 0 : Math::Max(Faces.Counts[Face] - 2, 0);
            }

            InOutCorners.Clear();
            InOutCorners.Reserve(NumTriangles * 3);
            InOutTriangleFaces.Reserve(NumTriangles);
            TArray<int32> Triangles;
            int32 Start    = 0;
            int32 NumShort = 0;
            for (int32 Face = 0; Face < Faces.Counts.Size(); Start += Faces.Counts[Face], ++Face)
            {
                if (Faces.Holes[Face] || Faces.Counts[Face] < 3)
                {
                    NumShort += Faces.Holes[Face] ? 0 : 1;
                    continue;
                }

                Triangles.Clear();
                ImportScenes::TriangulatePolygon(Faces.Points, &Faces.Indices[Start], Faces.Counts[Face], Triangles);
                for (int32 Index = 0; Index + 2 < Triangles.Size(); Index += 3)
                {
                    for (int32 Vertex = 0; Vertex < 3; ++Vertex)
                    {
                        InOutCorners.Add(Start + Triangles[Index + (Faces.bLeftHanded ? 2 - Vertex : Vertex)]);
                    }

                    InOutTriangleFaces.Add(Face);
                }
            }

            // A mesh of no whole faces is warned of where it's left out
            if (NumShort > 0 && !InOutTriangleFaces.IsEmpty())
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has %d faces of fewer than three corners, which are left out"), *Path, NumShort));
            }
        }

        const auto AddVector = [](TArray<float>& Values, const FVector3& Vector)
        {
            Values.Add(Vector.X);
            Values.Add(Vector.Y);
            Values.Add(Vector.Z);
        };

        const int32 NumNormals   = Normals.Values ? Normals.Count : NumPoints;
        const int32 NumTriangles = InOutTriangleFaces.Size();
        OutFrame.Positions.Reserve(NumPoints * 3);
        OutFrame.Normals.Reserve(NumNormals * 3 + 3);
        OutFrame.FaceCounts.Reserve(NumTriangles);
        OutFrame.FaceSlots.Reserve(NumTriangles);
        OutFrame.FaceIndices.Reserve(NumTriangles * 3);
        OutFrame.NormalIndices.Reserve(NumTriangles * 3);
        for (int32 Point = 0; Point < NumPoints; ++Point)
        {
            const double Position[3] = { Faces.Points[Point * 3], Faces.Points[Point * 3 + 1], Faces.Points[Point * 3 + 2] };
            AddVector(OutFrame.Positions, ToEnginePoint(Position, true));
        }

        // Authored normals' components read once, zero past those the value holds as GetComponent gives them
        TArray<double> NormalComponents;
        if (Normals.Values)
        {
            USD::GetComponents(*Normals.Values, NormalComponents);
        }

        for (int32 Element = 0; Element < NumNormals; ++Element)
        {
            double Normal[3] = {};
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                const int32 Component = Element * 3 + Axis;
                Normal[Axis] = Normals.Values ? (Component < NormalComponents.Size() ? NormalComponents[Component] : 0.0) : PointNormals[Component];
            }

            const double Length = std::sqrt(Normal[0] * Normal[0] + Normal[1] * Normal[1] + Normal[2] * Normal[2]);
            for (int32 Axis = 0; Axis < 3 && Length > 0.0; ++Axis)
            {
                Normal[Axis] /= Length;
            }

            AddVector(OutFrame.Normals, ToEnginePoint(Normal, false));
        }

        // Each slot's texture coordinates, transformed as its material reads them and with V turned so 0 is the top, shared by the slots that
        // read them alike
        TArray<int32>                 SlotOffsets;
        TArray<FUSDPrimvar>           SlotTexCoords;
        TArray<const TArray<double>*> SlotDirect;
        TArray<bool>                  SlotPerCorner;
        bool                          bAnyTexCoords = false;

        // Reserved, as a slot sharing an earlier one's adds that one's entries, and an array growing as it adds would copy from freed memory
        SlotOffsets.Reserve(SlotCoordinates.Size());
        SlotTexCoords.Reserve(SlotCoordinates.Size());
        SlotDirect.Reserve(SlotCoordinates.Size());
        SlotPerCorner.Reserve(SlotCoordinates.Size());
        for (int32 Slot = 0; Slot < SlotCoordinates.Size(); ++Slot)
        {
            const FUSDCoordinates& Coordinates  = SlotCoordinates[Slot];
            const FString          TexCoordName = Coordinates.Primvar.IsEmpty() ? FString(TEXT("st")) : Coordinates.Primvar;
            int32 Shared = -1;
            for (int32 Earlier = 0; Earlier < Slot && Shared < 0; ++Earlier)
            {
                const FUSDCoordinates& Other = SlotCoordinates[Earlier];
                bool bSame = (Other.Primvar.IsEmpty() ? FString(TEXT("st")) : Other.Primvar) == TexCoordName && Other.bTransformed == Coordinates.bTransformed;
                for (int32 Element = 0; Element < 6 && bSame; ++Element)
                {
                    bSame = Other.Transform[Element] == Coordinates.Transform[Element];
                }

                Shared = bSame ? Earlier : -1;
            }

            if (Shared >= 0)
            {
                SlotOffsets.Add(SlotOffsets[Shared]);
                SlotTexCoords.Add(SlotTexCoords[Shared]);
                SlotDirect.Add(SlotDirect[Shared]);
                SlotPerCorner.Add(SlotPerCorner[Shared]);
                continue;
            }

            const TArray<double>* PointTexCoords = nullptr;
            if (Generated && !Generated->PointTexCoords.IsEmpty())
            {
                PointTexCoords = Generated->PointTexCoords.Find(TexCoordName);
                PointTexCoords = PointTexCoords ? PointTexCoords : Generated->PointTexCoords.Find(FString());
            }

            const TArray<double>* RefinedTexCoords = bSubdivided ? FindRefined(TexCoordName) : nullptr;
            const FUSDPrimvar     TexCoords        = PointTexCoords || bSubdivided ? FUSDPrimvar() : GetPrimvar(Path + TEXT(".primvars:") + TexCoordName, TEXT("constant"));
            const TArray<double>* Direct           = PointTexCoords ? PointTexCoords : RefinedTexCoords;
            const int32           NumValues        = Direct ? Direct->Size() / 2 : TexCoords.Values ? TexCoords.Count : 0;
            SlotOffsets.Add(OutFrame.UVs.Size() / 2);
            SlotTexCoords.Add(TexCoords);
            SlotDirect.Add(Direct);
            SlotPerCorner.Add(RefinedTexCoords != nullptr);
            bAnyTexCoords = bAnyTexCoords || NumValues > 0;
            OutFrame.UVs.Reserve(OutFrame.UVs.Size() + NumValues * 2);
            TArray<double> TexCoordComponents;
            if (!Direct && TexCoords.Values)
            {
                USD::GetComponents(*TexCoords.Values, TexCoordComponents);
            }

            const auto GetTexCoordComponent = [&TexCoordComponents](int32 Component)
            {
                return Component < TexCoordComponents.Size() ? TexCoordComponents[Component] : 0.0;
            };

            for (int32 Element = 0; Element < NumValues; ++Element)
            {
                double U = Direct ? (*Direct)[Element * 2] : GetTexCoordComponent(Element * 2);
                double V = Direct ? (*Direct)[Element * 2 + 1] : GetTexCoordComponent(Element * 2 + 1);
                if (Coordinates.bTransformed)
                {
                    const double* const Transform = Coordinates.Transform;
                    const double TransformedU = Transform[0] * U + Transform[1] * V + Transform[2];
                    V = Transform[3] * U + Transform[4] * V + Transform[5];
                    U = TransformedU;
                }

                OutFrame.UVs.Add(static_cast<float>(U));
                OutFrame.UVs.Add(static_cast<float>(1.0 - V));
            }
        }

        // Each corner's colour, white where the primvar has none for it, its alpha displayOpacity's where the colour has three components
        // The values read once as numbers, a subdivision surface's refined per corner, the others by element
        TArray<double> ColorValues;
        TArray<double> OpacityValues;
        if (bColors)
        {
            const TArray<double>* RefinedColors    = bSubdivided ? FindRefined(ColorName) : nullptr;
            const TArray<double>* RefinedOpacities = bSubdivided && OpacityPrimvar.Values ? FindRefined(FString(TEXT("displayOpacity"))) : nullptr;
            if (RefinedColors)
            {
                ColorValues = *RefinedColors;
            }
            else
            {
                USD::GetComponents(*ColorPrimvar.Values, ColorValues);
            }

            if (RefinedOpacities)
            {
                OpacityValues = *RefinedOpacities;
            }
            else if (OpacityPrimvar.Values)
            {
                USD::GetComponents(*OpacityPrimvar.Values, OpacityValues);
            }
        }

        const bool bRefinedColors = bColors && bSubdivided;

        // Where opacity is constant or comes with the colour, the frame holds each of the primvar's values once, read by element
        const bool bColorTable = bColors && !bRefinedColors && (ColorWidth == 4 || OpacityValues.IsEmpty() || OpacityPrimvar.LookUpBy == EUSDLookUp::Constant);
        if (bColorTable)
        {
            const float Alpha = OpacityValues.IsEmpty() ? 1.0f : static_cast<float>(OpacityValues[0]);
            for (int32 Value = 0; (Value + 1) * ColorWidth <= ColorValues.Size(); ++Value)
            {
                const double* Color = ColorValues.Data() + Value * ColorWidth;
                OutFrame.Colors.Append({ static_cast<float>(Color[0]), static_cast<float>(Color[1]), static_cast<float>(Color[2]), ColorWidth == 4 ? static_cast<float>(Color[3]) : Alpha });
            }

            // White for a corner the primvar has no value for
            OutFrame.Colors.Append({ 1.0f, 1.0f, 1.0f, Alpha });
        }

        const int32 MissingColor = OutFrame.Colors.Size() / 4 - 1;
        const auto GetCornerColor = [&](int32 Face, int32 Point, int32 Corner, float (&OutColor)[4])
        {
            OutColor[0] = OutColor[1] = OutColor[2] = OutColor[3] = 1.0f;
            const int32 Element = bRefinedColors ? Corner : LookUp(ColorPrimvar, Face, Point, Corner);
            if (Element >= 0 && (Element + 1) * ColorWidth <= ColorValues.Size())
            {
                for (int32 Component = 0; Component < ColorWidth; ++Component)
                {
                    OutColor[Component] = static_cast<float>(ColorValues[Element * ColorWidth + Component]);
                }
            }

            const int32 Opacity = OpacityValues.IsEmpty() ? -1 : bRefinedColors ? Corner : LookUp(OpacityPrimvar, Face, Point, Corner);
            if (ColorWidth < 4 && Opacity >= 0 && Opacity < OpacityValues.Size())
            {
                OutColor[3] = static_cast<float>(OpacityValues[Opacity]);
            }
        };

        // A corner without a normal or texture coordinates of its own reads a zero one, added once
        int32 MissingNormal   = -1;
        int32 MissingTexCoord = -1;
        OutFrame.UVIndices.Reserve(bAnyTexCoords ? NumTriangles * 3 : 0);
        for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
        {
            const int32 Face = InOutTriangleFaces[Triangle];
            const int32 Slot = Faces.FaceSlots[Face];
            OutFrame.FaceCounts.Add(3);
            OutFrame.FaceSlots.Add(Slot);
            for (int32 Vertex = 0; Vertex < 3; ++Vertex)
            {
                const int32 Corner = InOutCorners[Triangle * 3 + Vertex];
                const int32 Point  = Faces.Indices[Corner];
                OutFrame.FaceIndices.Add(Point);

                int32 NormalIndex = Normals.Values ? LookUp(Normals, Face, Point, Corner) : Point;
                if (NormalIndex < 0 && MissingNormal < 0)
                {
                    MissingNormal = OutFrame.Normals.Size() / 3;
                    AddVector(OutFrame.Normals, FVector3(0.0f, 0.0f, 0.0f));
                }

                NormalIndex = NormalIndex < 0 ? MissingNormal : NormalIndex;

                OutFrame.NormalIndices.Add(NormalIndex);
                if (bColorTable)
                {
                    const int32 Element = LookUp(ColorPrimvar, Face, Point, Corner);
                    OutFrame.ColorIndices.Add(Element >= 0 && Element < MissingColor ? Element : MissingColor);
                }
                else if (bColors)
                {
                    float Color[4];
                    GetCornerColor(Face, Point, Corner, Color);
                    OutFrame.ColorIndices.Add(OutFrame.Colors.Size() / 4);
                    OutFrame.Colors.Append({ Color[0], Color[1], Color[2], Color[3] });
                }

                if (!bAnyTexCoords)
                {
                    continue;
                }

                const int32 Element = SlotDirect[Slot] ? (SlotPerCorner[Slot] ? Corner : Point) : SlotTexCoords[Slot].Values ? LookUp(SlotTexCoords[Slot], Face, Point, Corner) : -1;
                if (Element >= 0)
                {
                    OutFrame.UVIndices.Add(SlotOffsets[Slot] + Element);
                    continue;
                }

                if (MissingTexCoord < 0)
                {
                    MissingTexCoord = OutFrame.UVs.Size() / 2;
                    OutFrame.UVs.Add(0.0f);
                    OutFrame.UVs.Add(0.0f);
                }

                OutFrame.UVIndices.Add(MissingTexCoord);
            }
        }

        const FUSDValue* Velocities = Generated || bSubdivided ? nullptr : GetValue(Path + TEXT(".velocities"));
        if (Velocities && USD::GetNumElements(*Velocities) == NumPoints)
        {
            OutFrame.Velocities.Reserve(NumPoints * 3);
            TArray<double> VelocityComponents;
            USD::GetComponents(*Velocities, VelocityComponents);
            for (int32 Component = VelocityComponents.Size(); Component < NumPoints * 3; ++Component)
            {
                VelocityComponents.Add(0.0);
            }
            for (int32 Point = 0; Point < NumPoints; ++Point)
            {
                const double Velocity[3] = { VelocityComponents[Point * 3], VelocityComponents[Point * 3 + 1], VelocityComponents[Point * 3 + 2] };
                AddVector(OutFrame.Velocities, ToEnginePoint(Velocity, true));
            }
        }
    }

    // A frame mirrored as the settings ask, as ReverseHandedness and InvertAxisX mirror the placed mesh
    void MirrorFrame(FGeometryCacheSourceFrame& Frame) const
    {
        const bool bMirrorZ = (Flags & EMeshImportFlags::ForceLeftHanded) != EMeshImportFlags::None;
        const bool bMirrorX = (Flags & EMeshImportFlags::InvertAxisX) != EMeshImportFlags::None;
        for (TArray<float>* Values : { &Frame.Positions, &Frame.Normals, &Frame.Velocities })
        {
            for (int32 Index = 0; Index + 2 < Values->Size(); Index += 3)
            {
                (*Values)[Index]     *= bMirrorX ? -1.0f : 1.0f;
                (*Values)[Index + 2] *= bMirrorZ ? -1.0f : 1.0f;
            }
        }

        if (bMirrorZ == bMirrorX)
        {
            return;
        }

        for (TArray<int32>* Corners : { &Frame.FaceIndices, &Frame.NormalIndices, &Frame.UVIndices })
        {
            for (int32 Index = 0; Index + 2 < Corners->Size(); Index += 3)
            {
                ::Swap((*Corners)[Index + 1], (*Corners)[Index + 2]);
            }
        }
    }

    // Weld a frame into a mesh on a worker, mirrored as the settings ask and with tangents, for Scene.Meshes[MeshIndex]. Few are made at
    // once, so the frames waiting for them stay within a budget: the oldest is put in place before another starts once the workers are
    // busy or the frames reach it. A prototype's is hashed too, for an instancer whose prototype is another's copy to share its mesh
    void QueueMesh(int32 MeshIndex, const FString& Name, FGeometryCacheSourceFrame&& Frame, int32 NumSlots)
    {
        const int64 FrameBytes = GetSourceFrameBytes(Frame);
        const int32 MaxPending = FTaskGraph::IsInitialized() ? Math::Max(FTaskGraph::Get().GetNumAnyThreadWorkers(), 1) : 1;
        while (!PendingMeshes.IsEmpty() && (PendingMeshes.Size() >= MaxPending || PendingBytes + FrameBytes > PendingMeshBudget))
        {
            FinishOldestMesh();
        }

        FPendingMesh& Pending = PendingMeshes.Emplace();
        Pending.MeshIndex  = MeshIndex;
        Pending.FrameBytes = FrameBytes;
        Pending.bPrototype = bInPrototype;
        Pending.Made       = MakeUniquePtr<FMadeMesh>();
        PendingBytes      += FrameBytes;

        FMadeMesh* const                            Made          = Pending.Made.Get();
        const bool                                  bHashed       = bInPrototype;
        const TSharedPtr<FGeometryCacheSourceFrame> SharedFrame   = MakeSharedPtr<FGeometryCacheSourceFrame>(::Move(Frame));
        const bool                                  bLeftHanded   = (Flags & EMeshImportFlags::ForceLeftHanded) != EMeshImportFlags::None;
        const bool                                  bInvertAxisX  = (Flags & EMeshImportFlags::InvertAxisX) != EMeshImportFlags::None;
        const auto MakeMesh = [Made, SharedFrame, Name, NumSlots, bLeftHanded, bInvertAxisX, bHashed]()
        {
            FMeshData& Mesh = Made->Mesh;
            Mesh = ImportScenes::MakeMesh(Name, *SharedFrame, NumSlots);
            if (bLeftHanded)
            {
                Mesh.ReverseHandedness();
            }

            if (bInvertAxisX)
            {
                Mesh.InvertAxisX();
            }

            // The scene holds every mesh until it's written, so none keeps the room its vertices grew into
            Mesh.CalculateTangents();
            Mesh.Vertices.Shrink();
            Made->Hash = bHashed ? HashMesh(Mesh) : 0;
        };

        // Without the task graph, as in a tool that doesn't start it, the mesh is made here
        if (FTaskGraph::IsInitialized())
        {
            Pending.Task = Tasks::Launch(TEXT("USD: make mesh"), MakeMesh);
        }
        else
        {
            MakeMesh();
        }
    }

    // Put in place, unless it's a prototype's mesh the same as an earlier prototype's, which its nodes share in the end: a scene whose
    // instancers scatter one library of assets converts each asset for every instancer, and holds it once. Placed meshes stay their own
    void FinishOldestMesh()
    {
        FPendingMesh& Oldest = PendingMeshes[0];
        Oldest.Task.Wait();
        FMeshData&   Mesh   = Oldest.Made->Mesh;
        const int32* Shared = Oldest.bPrototype ? PrototypeMeshes.Find(Oldest.Made->Hash) : nullptr;
        if (Shared && IsSameMesh(Scene.Meshes[*Shared], Mesh))
        {
            SharedMeshes.Add(Oldest.MeshIndex, *Shared);
        }
        else
        {
            if (Oldest.bPrototype && !Shared)
            {
                PrototypeMeshes.Add(Oldest.Made->Hash, Oldest.MeshIndex);
            }

            Scene.Meshes[Oldest.MeshIndex] = ::Move(Mesh);
        }

        PendingBytes -= Oldest.FrameBytes;
        PendingMeshes.RemoveAt(0);
    }

    // The nodes of shared meshes given the ones they share, and the places those left empty closed up, the rest in their order
    void RemoveSharedMeshes()
    {
        if (SharedMeshes.IsEmpty())
        {
            return;
        }

        TArray<int32> NewIndices;
        NewIndices.Resize(Scene.Meshes.Size());
        int32 NumKept = 0;
        for (int32 MeshIndex = 0; MeshIndex < Scene.Meshes.Size(); ++MeshIndex)
        {
            // The mesh shared comes before those sharing it, so its new place is known
            if (const int32* Shared = SharedMeshes.Find(MeshIndex))
            {
                NewIndices[MeshIndex] = NewIndices[*Shared];
                continue;
            }

            NewIndices[MeshIndex] = NumKept;
            if (NumKept != MeshIndex)
            {
                Scene.Meshes[NumKept] = ::Move(Scene.Meshes[MeshIndex]);
            }

            ++NumKept;
        }

        Scene.Meshes.Resize(NumKept);
        for (FImportNode& Node : Scene.Nodes)
        {
            Node.Mesh = Node.Mesh >= 0 ? NewIndices[Node.Mesh] : -1;
        }
    }

    // What tells prototypes' meshes apart before they're compared
    static uint64 HashMesh(const FMeshData& Mesh)
    {
        const uint64 VertexHash = CRC32::Generate(Mesh.Vertices.Data(), static_cast<uint64>(Mesh.Vertices.Size()) * sizeof(FSourceVertex));
        const uint64 IndexHash  = CRC32::Generate(Mesh.Indices.Data(), static_cast<uint64>(Mesh.Indices.Size()) * sizeof(uint32));
        return (VertexHash << 32) | IndexHash;
    }

    // Two meshes byte for byte alike but for their names, which a prototype's bake replaces
    static bool IsSameMesh(const FMeshData& First, const FMeshData& Second)
    {
        static_assert(sizeof(FSubMesh) == 20 && sizeof(FSourceVertex) == 52, "Padding would be compared too");
        return First.VertexAttributes == Second.VertexAttributes && First.SubMeshes.Size() == Second.SubMeshes.Size() && First.Indices.Size() == Second.Indices.Size() &&
               First.Vertices.Size() == Second.Vertices.Size() &&
               Memory::Memcmp(First.SubMeshes.Data(), Second.SubMeshes.Data(), static_cast<uint64>(First.SubMeshes.Size()) * sizeof(FSubMesh)) == 0 &&
               Memory::Memcmp(First.Indices.Data(), Second.Indices.Data(), static_cast<uint64>(First.Indices.Size()) * sizeof(uint32)) == 0 &&
               Memory::Memcmp(First.Vertices.Data(), Second.Vertices.Data(), static_cast<uint64>(First.Vertices.Size()) * sizeof(FSourceVertex)) == 0;
    }

    // A mesh's points, faces, normals and primvars, or for a gprim the mesh generated for it with the gprim's own primvars and bindings; a
    // mesh whose points change over time also makes a geometry cache, unless it's skinned
    bool ConvertMesh(const FString& Path, FImportNode& Node, FString& OutError, const FUSDGeneratedMesh* Generated = nullptr)
    {
        TRACE_SCOPE(TEXT("USD: mesh"));
        if (LeaveOutMesh(Path, !Generated || !Generated->bBindPosed, !Generated || Generated->bFaceSubsets, Node))
        {
            return true;
        }

        FUSDMeshFaces Faces;
        if (!ReadMeshFaces(Path, Generated, Faces, OutError))
        {
            return false;
        }

        if (Faces.Counts.IsEmpty())
        {
            return true;
        }

        TArray<FUSDCoordinates> SlotCoordinates;
        BindSlotMaterials(Path, Faces.SlotMaterials, Faces.bDoubleSided, Node, SlotCoordinates);
        Node.bSkinned = Node.bSkinned || Faces.SkinSkeleton >= 0;

        const int32               NumSlots = Faces.SlotMaterials.Size();
        const bool                bSkinned = Faces.SkinSkeleton >= 0;
        TArray<int32>             Corners;
        TArray<int32>             TriangleFaces;
        FGeometryCacheSourceFrame Frame;
        BuildMeshFrame(Path, Generated, SlotCoordinates, Faces, Corners, TriangleFaces, Frame);
        if (TriangleFaces.IsEmpty())
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has no faces with three or more corners, so it's left out"), *Path));
            Node.Materials.Clear();
            return true;
        }

        // The mesh is welded from its frame and given tangents on a worker while the next prims convert, into the place kept for it
        const bool bFrameUVs        = !Frame.UVIndices.IsEmpty();
        const bool bFrameVelocities = !Frame.Velocities.IsEmpty();
        const bool bFrameColors     = !Frame.Colors.IsEmpty();
        Faces = FUSDMeshFaces();
        Corners.Reset();
        TriangleFaces.Reset();
        Node.Mesh = Scene.Meshes.Size();
        Scene.Meshes.Emplace();
        QueueMesh(Node.Mesh, GetName(Path), ::Move(Frame), NumSlots);

        // Without animations, a mesh whose points change is its first frame
        if (!IsIncluded(EMeshImportFlags::ExcludeAnimations))
        {
            return true;
        }

        double PointsStart = std::numeric_limits<double>::max();
        double PointsEnd   = std::numeric_limits<double>::lowest();
        if (Generated)
        {
            // A NURBS patch's or tetrahedral mesh's points may change, which only a mesh's play
            if (IsAnimated(Path + TEXT(".points"), PointsStart, PointsEnd))
            {
                AddWarningOnce(Scene, FString::Printf(TEXT("'%s''s points change over time, which only a mesh's play, so it's imported at the first frame"), *Path));
            }

            return true;
        }

        if (!IsAnimated(Path + TEXT(".points"), PointsStart, PointsEnd))
        {
            return true;
        }

        if (bSkinned)
        {
            ++NumDeformingMeshes;
            return true;
        }

        AddGeometryCache(Path, Node, SlotCoordinates, bFrameUVs, bFrameVelocities, bFrameColors, PointsStart, PointsEnd);
        return true;
    }

    // A slot without a material shows the gprim's displayColor, as a renderer draws one without a material, where it has one
    void BindSlotMaterials(const FString& Path, const TArray<FString>& SlotMaterials, bool bDoubleSided, FImportNode& Node, TArray<FUSDCoordinates>& OutCoordinates)
    {
        const bool bDisplayColor = GetValue(Path + TEXT(".primvars:displayColor")) != nullptr;
        for (const FString& Material : SlotMaterials)
        {
            FUSDCoordinates Coordinates;
            if (Material.IsEmpty() && bDisplayColor)
            {
                Coordinates.ColorPrimvar = TEXT("displayColor");
                Node.Materials.Add(GetDisplayColorMaterial(bDoubleSided));
            }
            else
            {
                Node.Materials.Add(GetMaterial(Material, bDoubleSided, Coordinates));
            }

            OutCoordinates.Add(Coordinates);
        }
    }

    // A mesh prim the import leaves out: one UsdSkel skins with joint influences with the skinned meshes, any other with the meshes, and one
    // in a prototype with its instancers. Its node keeps the materials its slots would take, read without its faces
    bool LeaveOutMesh(const FString& Path, bool bMaySkin, bool bSubsets, FImportNode& Node)
    {
        const bool bMeshes        = IsIncluded(EMeshImportFlags::ExcludeMeshes);
        const bool bSkinnedMeshes = IsIncluded(EMeshImportFlags::ExcludeSkinnedMeshes);
        if ((bMeshes && bSkinnedMeshes) || bInPrototype)
        {
            return false;
        }

        TArray<FString> Warnings;
        FUSDSkinBinding Binding;
        Node.bSkinned = bMaySkin && USDSkel::GetBinding(Stage, Path, bHasStartTimeCode ? StartTimeCode : 0.0, Binding, Warnings) && Binding.bJointInfluences;
        if (Node.bSkinned ? bSkinnedMeshes : bMeshes)
        {
            return false;
        }

        TArray<FString>         SlotMaterials;
        TArray<FUSDCoordinates> Coordinates;
        ReadSlotMaterials(Path, bSubsets, SlotMaterials, nullptr);
        BindSlotMaterials(Path, SlotMaterials, GetNumber(Path + TEXT(".doubleSided"), 0.0) != 0.0, Node, Coordinates);
        return true;
    }

    // A mesh whose points change over time as a geometry cache over the stage's frames, or the frames its points span when the stage doesn't
    // give its own, each frame evaluated when the factory writes the cache
    void AddGeometryCache(const FString& Path, FImportNode& Node, const TArray<FUSDCoordinates>& SlotCoordinates, bool bFrameUVs, bool bFrameVelocities, bool bFrameColors, double PointsStart,
                          double PointsEnd)
    {
        const double First     = bHasStartTimeCode ? StartTimeCode : PointsStart;
        const double Last      = Math::Max(bHasEndTimeCode ? EndTimeCode : PointsEnd, First);
        const double NumFrames = std::floor(Last - First + FrameTolerance) + 1.0;
        if (NumFrames > static_cast<double>(MaxCacheFrames))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' changes over %.0f frames, more than the %d a geometry cache holds, so it's imported at the first frame"), *Path, NumFrames,
                                                  MaxCacheFrames));
            return;
        }

        FUSDMeshCache MeshCache;
        MeshCache.Path              = Path;
        MeshCache.SlotCoordinates   = SlotCoordinates;
        MeshCache.bConstantTopology = HasConstantTopology(Path, SlotCoordinates);
        MeshCache.bUVs              = bFrameUVs;
        MeshCache.bVelocities       = bFrameVelocities;
        for (int32 Index = 0; Index < static_cast<int32>(NumFrames); ++Index)
        {
            MeshCache.TimeCodes.Add(First + Index);
        }

        FImportGeometryCache& Cache = Scene.GeometryCaches.Emplace();
        Cache.Name                   = GetName(Path);
        Cache.Desc.NumFrames         = static_cast<uint32>(MeshCache.TimeCodes.Size());
        Cache.Desc.bConstantTopology = MeshCache.bConstantTopology;
        Cache.Desc.bNormals          = true;
        Cache.Desc.bUVs              = MeshCache.bUVs;
        Cache.Desc.bVelocities       = MeshCache.bVelocities;
        for (int32 Material : Node.Materials)
        {
            Cache.Desc.SlotNames.Add(Material >= 0 ? Scene.Materials[Material].Name : FString());
        }

        Cache.Source       = MakeFrameSource(MeshCache);
        Node.GeometryCache = Scene.GeometryCaches.Size() - 1;
        ++NumGeometryCaches;

        // A geometry cache holds no colours, so it plays without the first frame's
        if (bFrameColors)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s''s vertex colours aren't in its geometry cache, which plays without them"), *Path));
        }
    }

    TSharedPtr<IGeometryCacheFrameSource> MakeFrameSource(const FUSDMeshCache& Cache) const;

    // What feeds a shader input, through the interface inputs of materials and node graphs: a value, or the shader output it connects to
    bool ResolveInput(const FString& AttributePath, const FUSDValue*& OutValue, FString& OutSourcePrim, FString& OutSourceOutput, int32 Depth = 0) const
    {
        OutValue = nullptr;
        OutSourcePrim.Clear();
        OutSourceOutput.Clear();
        if (Depth > 32)
        {
            return false;
        }

        const TArray<FString> Connections = GetPaths(AttributePath, TEXT("connectionPaths"));
        if (Connections.IsEmpty())
        {
            OutValue = GetValue(AttributePath);
            return OutValue != nullptr;
        }

        const FString& Source = Connections[0];
        const int32    Dot    = Source.FindLast(TEXT("."));
        const FString  Prim   = Dot >= 0 ? Source.SubString(0, Dot) : Source;
        const FString  Name   = Dot >= 0 ? Source.SubString(Dot + 1, Source.Length() - Dot - 1) : FString();
        const FString  Type   = GetPrimToken(Prim, TEXT("typeName"));
        if (Name.StartsWith(TEXT("inputs:")) || ((Type == TEXT("NodeGraph") || Type == TEXT("Material")) && Name.StartsWith(TEXT("outputs:"))))
        {
            return ResolveInput(Source, OutValue, OutSourcePrim, OutSourceOutput, Depth + 1);
        }

        OutSourcePrim   = Prim;
        OutSourceOutput = Name.StartsWith(TEXT("outputs:")) ? Name.SubString(8, Name.Length() - 8) : Name;
        return true;
    }

    FString ResolveText(const FString& AttributePath, const CHAR_T* Fallback) const
    {
        const FUSDValue* Value = nullptr;
        FString Prim;
        FString Output;
        return ResolveInput(AttributePath, Value, Prim, Output) && Value && !Value->Strings.IsEmpty() ? Value->Strings[0] : FString(Fallback);
    }

    void ReadVector4(const FString& AttributePath, double (&InOutValues)[4]) const
    {
        const FUSDValue* Value = nullptr;
        FString Prim;
        FString Output;
        if (ResolveInput(AttributePath, Value, Prim, Output) && Value)
        {
            for (int32 Index = 0; Index < 4 && Index < USD::GetNumComponents(Value->Type); ++Index)
            {
                InOutValues[Index] = USD::GetComponent(*Value, Index);
            }
        }
    }

    // A preview surface input fed by a UsdUVTexture, and the coordinates the texture reads
    bool GetTextureInput(const FString& InputPath, FUSDTextureInput& OutTexture, FUSDCoordinates& InOutCoordinates, const FString& MaterialName)
    {
        const FUSDValue* Value = nullptr;
        FString Prim;
        FString Output;
        if (!ResolveInput(InputPath, Value, Prim, Output) || Prim.IsEmpty())
        {
            return false;
        }

        const FString Id = GetToken(Prim + TEXT(".info:id"), TEXT(""));
        if (Id != TEXT("UsdUVTexture"))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' feeds an input from %s, which only a UsdUVTexture can be, so it's left out"), *MaterialName, Id.IsEmpty() ? *Prim : *Id));
            return false;
        }

        OutTexture.File       = ResolveText(Prim + TEXT(".inputs:file"), TEXT(""));
        OutTexture.Output     = Output;
        OutTexture.ColorSpace = ResolveText(Prim + TEXT(".inputs:sourceColorSpace"), TEXT("auto"));
        OutTexture.WrapS      = ResolveText(Prim + TEXT(".inputs:wrapS"), TEXT("useMetadata"));
        OutTexture.WrapT      = ResolveText(Prim + TEXT(".inputs:wrapT"), TEXT("useMetadata"));
        ReadVector4(Prim + TEXT(".inputs:scale"), OutTexture.Scale);
        ReadVector4(Prim + TEXT(".inputs:bias"), OutTexture.Bias);
        if (OutTexture.File.IsEmpty())
        {
            return false;
        }

        // The texture coordinates: a primvar reader's, perhaps through a UsdTransform2d. The first texture that names them gives the
        // material's, and one that names others is warned of, as the engine has one set
        const FUSDValue* StValue = nullptr;
        FString Reader;
        FString ReaderOutput;
        if (!ResolveInput(Prim + TEXT(".inputs:st"), StValue, Reader, ReaderOutput) || Reader.IsEmpty())
        {
            return true;
        }

        FUSDCoordinates Read;
        ReadTextureCoordinates(Reader, Read);
        if (InOutCoordinates.Primvar.IsEmpty())
        {
            InOutCoordinates.Primvar      = Read.Primvar;
            InOutCoordinates.bTransformed = Read.bTransformed;
            for (int32 Element = 0; Element < 6; ++Element)
            {
                InOutCoordinates.Transform[Element] = Read.Transform[Element];
            }
        }
        else
        {
            bool bSame = Read.Primvar == InOutCoordinates.Primvar && Read.bTransformed == InOutCoordinates.bTransformed;
            for (int32 Element = 0; Element < 6; ++Element)
            {
                bSame = bSame && Read.Transform[Element] == InOutCoordinates.Transform[Element];
            }

            if (!bSame)
            {
                AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' reads its textures through different coordinates or transforms, so all of them take its first's"), *MaterialName));
            }
        }

        return true;
    }

    // A texture's coordinates from what feeds its st: a primvar reader, perhaps through a UsdTransform2d
    void ReadTextureCoordinates(FString Reader, FUSDCoordinates& OutCoordinates)
    {
        const FUSDValue* StValue = nullptr;
        FString ReaderOutput;
        if (GetToken(Reader + TEXT(".info:id"), TEXT("")) == TEXT("UsdTransform2d"))
        {
            OutCoordinates.bTransformed = true;
            double Scale[4]       = { 1.0, 1.0, 0.0, 0.0 };
            double Translation[4] = {};
            double Degrees        = 0.0;
            ReadVector4(Reader + TEXT(".inputs:scale"), Scale);
            ReadVector4(Reader + TEXT(".inputs:translation"), Translation);
            const FUSDValue* Rotation = nullptr;
            FString Unused;
            FString UnusedOutput;
            if (ResolveInput(Reader + TEXT(".inputs:rotation"), Rotation, Unused, UnusedOutput) && Rotation)
            {
                Degrees = USD::GetComponent(*Rotation, 0);
            }

            // UsdTransform2d: scaled, then rotated counterclockwise, then translated
            const double Cosine = std::cos(Degrees * DegreesToRadians);
            const double Sine   = std::sin(Degrees * DegreesToRadians);
            const double Transform[6] = { Cosine * Scale[0], -Sine * Scale[1], Translation[0], Sine * Scale[0], Cosine * Scale[1], Translation[1] };
            for (int32 Element = 0; Element < 6; ++Element)
            {
                OutCoordinates.Transform[Element] = Transform[Element];
            }

            if (!ResolveInput(Reader + TEXT(".inputs:in"), StValue, Reader, ReaderOutput) || Reader.IsEmpty())
            {
                return;
            }
        }

        OutCoordinates.Primvar = ResolveText(Reader + TEXT(".inputs:varname"), TEXT("st"));
    }

    // Textures, and the files volumes and environments read, are found through the shared texture files, which read USDZ packages
    // through the converter
    FString ResolveFile(const FString& Path)
    {
        return TextureFiles.ResolveFile(Path);
    }

    const TArray<FString>& ListDirectory(const FString& Directory)
    {
        return TextureFiles.ListDirectory(Directory);
    }

    int32 AddTexture(const FString& Path, bool bLinear)
    {
        return TextureFiles.AddTexture(Path, bLinear);
    }

    int32 AddMaterialTexture(FImportMaterial& Material, EMaterialTexture::Type Slot, const FString& Path, bool bLinear)
    {
        return TextureFiles.AddMaterialTexture(Material, Slot, Path, bLinear);
    }

    // A UsdUVTexture's file as the material's texture, its wrapS and wrapT the material's where it's the base colour or the first to say;
    // useMetadata repeats, as the file's own metadata is taken to
    int32 AddTextureInput(FImportMaterial& Material, EMaterialTexture::Type Slot, const FUSDTextureInput& Texture, bool bLinear)
    {
        const auto ToWrap = [](const FString& Wrap)
        {
            return Wrap == TEXT("clamp") ? EMaterialTextureWrap::Clamp : Wrap == TEXT("mirror") ? EMaterialTextureWrap::Mirror : Wrap == TEXT("black") ? EMaterialTextureWrap::Border :
                   EMaterialTextureWrap::Repeat;
        };

        if (!ImportScenes::SetTextureWrap(Material, Slot, ToWrap(Texture.WrapS), ToWrap(Texture.WrapT)))
        {
            AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' wraps its textures in more than one way, which its one sampler can't, so it wraps them as its base colour does"), *Material.Name));
        }

        return AddMaterialTexture(Material, Slot, Texture.File, bLinear);
    }

    virtual bool IsPackaged(const FString& Path) const override
    {
        FString Package;
        FString Inner;
        return USD::SplitPackagePath(Path, Package, Inner) && !Inner.IsEmpty();
    }

    virtual bool HasFile(const FString& Path) override
    {
        const FUSDZPackage* Package = nullptr;
        FString             Found;
        FString             PackageError;
        return Packages.Find(Path, Package, Found, PackageError) != nullptr;
    }

    virtual void ReadFile(const FString& Path, TArray64<uint8>& OutBytes, FString& OutSourcePath) override
    {
        const FUSDZPackage* Package = nullptr;
        FString             Found;
        FString             PackageError;
        const FUSDZEntry*   Entry = Packages.Find(Path, Package, Found, PackageError);
        if (Entry)
        {
            Package->Read(*Entry, OutBytes);
        }
        else
        {
            AddWarningOnce(GetTextureWarnings(), PackageError.IsEmpty() ? FString::Printf(TEXT("'%s' isn't in its package, so it's left out"), *Path) : PackageError);
        }

        // As though the packages, and those inside them, were folders' contents
        FString PackagePath;
        FString Inner;
        USD::SplitPackagePath(Found, PackagePath, Inner);
        OutSourcePath = File::CombinePath(File::GetDirectoryOf(PackagePath), Entry ? Entry->Name : Inner);
    }

    static ETextureChannel GetChannel(const FString& Output)
    {
        if (Output == TEXT("g"))
        {
            return ETextureChannel::G;
        }

        if (Output == TEXT("b"))
        {
            return ETextureChannel::B;
        }

        return Output == TEXT("a") ? ETextureChannel::A : ETextureChannel::R;
    }

    // A material bound to geometry, converted once, and once more as double-sided when a double-sided gprim binds it
    // displayColor where a prim authors it, else its first primvar of a colour type, such as color4f[]
    FString FindColorPrimvar(const FString& Path) const
    {
        if (GetValue(Path + TEXT(".primvars:displayColor")))
        {
            return TEXT("displayColor");
        }

        const FUSDValue* Properties = GetPrimField(Path, TEXT("properties"));
        for (int32 Property = 0; Properties && Property < Properties->Strings.Size(); ++Property)
        {
            const FString& Name = Properties->Strings[Property];
            const FString  Type = GetPrimToken(Path + TEXT(".") + Name, TEXT("typeName"));
            if (Name.StartsWith(TEXT("primvars:")) && !Name.EndsWith(TEXT(":indices")) && (Type.StartsWith(TEXT("color3")) || Type.StartsWith(TEXT("color4"))))
            {
                return Name.SubString(9, Name.Length() - 9);
            }
        }

        return TEXT("displayColor");
    }

    int32 GetDisplayColorMaterial(bool bDoubleSided)
    {
        int32& Variant = bDoubleSided ? DisplayColorDouble : DisplayColorSingle;
        if (Variant < 0)
        {
            // UsdPreviewSurface's fallbacks with a white base colour the vertices' colours multiply
            FImportMaterial Material;
            Material.Name                 = (bDoubleSided ? DisplayColorSingle : DisplayColorDouble) >= 0 ? (bDoubleSided ? TEXT("DisplayColor_DoubleSided") : TEXT("DisplayColor_SingleSided")) : TEXT("DisplayColor");
            Material.Diffuse              = FVector3(1.0f, 1.0f, 1.0f);
            Material.Roughness            = 0.5f;
            Material.Metallic             = 0.0f;
            Material.MaterialFlags        = EMaterialFlags::NormalMapPositiveY | (bDoubleSided ? EMaterialFlags::DoubleSided : EMaterialFlags::None);
            Material.bMultiplyVertexColor = true;
            Material.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute();
            Variant = Scene.Materials.Size();
            Scene.Materials.Add(::Move(Material));
        }

        return Variant;
    }

    int32 GetMaterial(const FString& MaterialPath, bool bDoubleSided, FUSDCoordinates& OutCoordinates)
    {
        TRACE_SCOPE(TEXT("USD: material"));
        if (MaterialPath.IsEmpty())
        {
            return -1;
        }

        FUSDMaterialEntry* Entry = Materials.Find(MaterialPath);
        if (!Entry)
        {
            // Left out, a material is still read, quietly, for the coordinates its textures pick, which the meshes take as they do with it
            FUSDMaterialEntry NewEntry;
            TArray<FString>   Kept;
            if (!IsIncluded(EMeshImportFlags::ExcludeMaterials))
            {
                Kept = ::Move(Scene.Warnings);
            }

            NewEntry.bConverted = ConvertMaterial(MaterialPath, NewEntry.Material, NewEntry.Coordinates);
            if (!IsIncluded(EMeshImportFlags::ExcludeMaterials))
            {
                Scene.Warnings = ::Move(Kept);
            }
            Materials.Add(MaterialPath, ::Move(NewEntry));
            Entry = Materials.Find(MaterialPath);
        }

        OutCoordinates = Entry->Coordinates;
        if (!Entry->bConverted)
        {
            return -1;
        }

        // The first variant a gprim binds keeps the material's name, and a second one is named for its sidedness
        int32& Variant = bDoubleSided ? Entry->Double : Entry->Single;
        if (Variant < 0)
        {
            FImportMaterial Material = Entry->Material;
            if (bDoubleSided)
            {
                Material.MaterialFlags |= EMaterialFlags::DoubleSided;
            }

            if ((bDoubleSided ? Entry->Single : Entry->Double) >= 0)
            {
                Material.Name += bDoubleSided ? TEXT("_DoubleSided") : TEXT("_SingleSided");
            }

            Variant = Scene.Materials.Size();
            Scene.Materials.Add(::Move(Material));
        }

        return Variant;
    }

    bool ConvertMaterial(const FString& MaterialPath, FImportMaterial& Material, FUSDCoordinates& OutCoordinates)
    {
        if (GetPrimToken(MaterialPath, TEXT("typeName")) != TEXT("Material"))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("a binding names %s, which isn't a Material, so it's left out"), *MaterialPath));
            return false;
        }

        Material.Name          = GetName(MaterialPath);
        Material.Diffuse       = FVector3(0.18f, 0.18f, 0.18f);
        Material.Roughness     = 0.5f;
        Material.Metallic      = 0.0f;
        Material.MaterialFlags = EMaterialFlags::NormalMapPositiveY;
        Material.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute();

        // MaterialX's render context first, as the fuller of a material's networks, then the universal surface
        const FUSDValue* SurfaceValue = nullptr;
        FString Surface;
        FString SurfaceOutput;
        if (!ResolveInput(MaterialPath + TEXT(".outputs:mtlx:surface"), SurfaceValue, Surface, SurfaceOutput) || Surface.IsEmpty())
        {
            ResolveInput(MaterialPath + TEXT(".outputs:surface"), SurfaceValue, Surface, SurfaceOutput);
        }

        const FString SurfaceId = Surface.IsEmpty() ? FString() : GetToken(Surface + TEXT(".info:id"), TEXT(""));
        if (Surface.IsEmpty())
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has no universal or MaterialX surface output, so it's grey"), *Material.Name));
        }
        else if (SurfaceId == TEXT("UsdPreviewSurface"))
        {
            ConvertPreviewSurface(Surface, Material, OutCoordinates);
        }
        else if (SurfaceId.StartsWith(TEXT("ND_")))
        {
            ConvertMaterialXSurface(Surface, Material, OutCoordinates);
        }
        else
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' is a %s surface, which the import doesn't read, so it's grey"), *Material.Name,
                SurfaceId.IsEmpty() ? TEXT("custom") : *SurfaceId));
        }

        if ((Flags & EMeshImportFlags::FindCompanionMaps) != EMeshImportFlags::None)
        {
            FindCompanionMaps(Material);
        }

        return true;
    }

    // A MaterialX network, its shaders' node definitions named by their ids, rebuilt as a MaterialX document and converted as a .mtlx file's is
    void ConvertMaterialXSurface(const FString& Surface, FImportMaterial& Material, FUSDCoordinates& OutCoordinates)
    {
        FString LibraryError;
        const FMaterialXDocument* Library = FMaterialXMaterialConverter::GetStandardLibrary(&LibraryError);
        if (!Library)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' is a MaterialX network, but MaterialX's libraries can't be read, so it's grey: %s"), *Material.Name, *LibraryError));
            return;
        }

        FMaterialXDocument Document;
        Document.SetDataLibrary(Library);
        TMap<FString, FString> NodeNames;
        const FString SurfaceNode = AddMaterialXNode(Document, *Library, Surface, Material.Name, NodeNames, 0);
        const FMaterialXElement* Node = SurfaceNode.IsEmpty() ? nullptr : Document.GetRoot().GetChild(SurfaceNode);
        if (!Node)
        {
            return;
        }

        FUSDMaterialXTextures Textures(*this);
        FMaterialXMaterialConverter Converter(Textures);
        FImportMaterial Converted;
        FMaterialXCoordinates Coordinates;
        Converted.Name = Material.Name;
        Converter.Convert(*Node, Converted, Coordinates);
        Material = ::Move(Converted);

        // MaterialX's first texture coordinate set is the st primvar, as Hydra reads it
        OutCoordinates.Primvar      = Coordinates.Name;
        OutCoordinates.bTransformed = Coordinates.IsTransformed();
        for (int32 Element = 0; Element < 6; ++Element)
        {
            OutCoordinates.Transform[Element] = Coordinates.Transform[Element];
        }

        if (Coordinates.Name.IsEmpty() && Coordinates.Index != 0)
        {
            AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' reads texture coordinate set %d, which the import reads as st"), *Material.Name, Coordinates.Index));
        }
    }

    // A shader of a MaterialX network as a node: typed and defaulted by its definition, its inputs' values and the shaders they connect to
    FString AddMaterialXNode(FMaterialXDocument& Document, const FMaterialXDocument& Library, const FString& Prim, const FString& MaterialName, TMap<FString, FString>& NodeNames,
                             int32 Depth)
    {
        if (const FString* Existing = NodeNames.Find(Prim))
        {
            return *Existing;
        }

        const FString Id = GetToken(Prim + TEXT(".info:id"), TEXT(""));
        const FMaterialXElement* NodeDef = Library.GetRoot().GetChildOfClass(EMaterialXElementClass::NodeDef, Id);
        if (!NodeDef || Depth > 64)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' reads %s from %s, which isn't a MaterialX node definition, so the input it feeds keeps its default"),
                                                  *MaterialName, Id.IsEmpty() ? TEXT("a shader with no id") : *Id, *Prim));
            NodeNames.Add(Prim, FString());
            return FString();
        }

        FMaterialXElement& Root = Document.GetRoot();
        const FString Name = Root.CreateValidChildName(GetName(Prim));
        FMaterialXElement* Node = Root.AddChildOfCategory(NodeDef->GetAttribute(TEXT("node")), Name);
        Node->SetAttribute(TEXT("type"), NodeDef->GetType());
        Node->SetAttribute(TEXT("nodedef"), Id);
        NodeNames.Add(Prim, Name);

        const FUSDValue* Properties = GetPrimField(Prim, TEXT("properties"));
        for (int32 Property = 0; Properties && Property < Properties->Strings.Size(); ++Property)
        {
            const FString& PropertyName = Properties->Strings[Property];
            if (!PropertyName.StartsWith(TEXT("inputs:")))
            {
                continue;
            }

            const FString InputName = PropertyName.SubString(7, PropertyName.Length() - 7);
            const FMaterialXElement* DefinitionInput = NodeDef->GetActiveInput(InputName);
            const FUSDValue* Value = nullptr;
            FString Source;
            FString SourceOutput;
            if (!DefinitionInput || !ResolveInput(Prim + TEXT(".") + PropertyName, Value, Source, SourceOutput))
            {
                continue;
            }

            const FString& Type = DefinitionInput->GetType();
            if (!Source.IsEmpty())
            {
                const FString Upstream = AddMaterialXNode(Document, Library, Source, MaterialName, NodeNames, Depth + 1);
                const FMaterialXElement* UpstreamNode = Upstream.IsEmpty() ? nullptr : Root.GetChild(Upstream);
                if (!UpstreamNode)
                {
                    continue;
                }

                FMaterialXElement* Input = Node->AddChildOfClass(EMaterialXElementClass::Input, InputName);
                Input->SetAttribute(TEXT("type"), Type);
                Input->SetAttribute(TEXT("nodename"), Upstream);
                if (UpstreamNode->GetType() == TEXT("multioutput") || SourceOutput != TEXT("out"))
                {
                    Input->SetAttribute(TEXT("output"), SourceOutput);
                }
            }
            else if (Value)
            {
                FMaterialXElement* Input = Node->AddChildOfClass(EMaterialXElementClass::Input, InputName);
                Input->SetAttribute(TEXT("type"), Type);
                Input->SetAttribute(TEXT("value"), FormatMaterialXValue(*Value, Type));

                const FString ColorSpace = FindColorSpace(Prim + TEXT(".") + PropertyName);
                if (!ColorSpace.IsEmpty())
                {
                    Input->SetAttribute(TEXT("colorspace"), ColorSpace);
                }
            }
        }

        return Name;
    }

    // An attribute's colorSpace, or that of the interface input it's connected to, where a node graph passes a file down
    FString FindColorSpace(FString AttributePath) const
    {
        for (int32 Depth = 0; Depth < 32; ++Depth)
        {
            const FUSDSpec*  Spec       = USD::FindSpec(Stage, AttributePath);
            const FUSDValue* ColorSpace = Spec ? USD::FindField(*Spec, TEXT("colorSpace")) : nullptr;
            if (ColorSpace && !ColorSpace->Strings.IsEmpty())
            {
                return ColorSpace->Strings[0];
            }

            const TArray<FString> Connections = GetPaths(AttributePath, TEXT("connectionPaths"));
            if (Connections.IsEmpty() || !Connections[0].Contains(TEXT(".inputs:")))
            {
                break;
            }

            AttributePath = Connections[0];
        }

        return FString();
    }

    // A USD value as MaterialX writes one of a type: numbers separated by commas, booleans as words, strings and paths as they are
    static FString FormatMaterialXValue(const FUSDValue& Value, const FString& Type)
    {
        if (!Value.Strings.IsEmpty())
        {
            return Value.Strings[0];
        }

        if (Type == TEXT("boolean"))
        {
            return USD::GetNumElements(Value) > 0 && USD::GetComponent(Value, 0) != 0.0 ? FString(TEXT("true")) : FString(TEXT("false"));
        }

        if (Type == TEXT("integer"))
        {
            return FString::Printf(TEXT("%d"), USD::GetNumElements(Value) > 0 ? static_cast<int32>(USD::GetComponent(Value, 0)) : 0);
        }

        FString Text;
        const int32 NumComponents = USD::GetNumComponents(Value.Type);
        for (int32 Index = 0; Index < NumComponents; ++Index)
        {
            Text += FString::Printf(Index > 0 ? TEXT(", %.9g") : TEXT("%.9g"), USD::GetComponent(Value, Index));
        }

        return Text;
    }

    // A preview surface's inputs as UsdPreviewSurface defines them, each a value or a texture channel
    void ConvertPreviewSurface(const FString& Surface, FImportMaterial& Material, FUSDCoordinates& OutCoordinates)
    {
        const auto Input = [&Surface](const CHAR_T* Name) { return Surface + TEXT(".inputs:") + Name; };
        const auto Number = [this](const FString& Path, double Fallback)
        {
            const FUSDValue* Value = nullptr;
            FString Prim;
            FString Output;
            return ResolveInput(Path, Value, Prim, Output) && Value && USD::GetNumElements(*Value) > 0 ? USD::GetComponent(*Value, 0) : Fallback;
        };

        // A base colour read from a primvar is the vertices' colour, which a white base colour multiplies
        const FUSDValue* DiffuseValue = nullptr;
        FString DiffuseSource;
        FString DiffuseOutput;
        const bool bDiffuseConnected = ResolveInput(Input(TEXT("diffuseColor")), DiffuseValue, DiffuseSource, DiffuseOutput) && !DiffuseSource.IsEmpty();
        FUSDTextureInput Texture;
        if (bDiffuseConnected && GetToken(DiffuseSource + TEXT(".info:id"), TEXT("")).StartsWith(TEXT("UsdPrimvarReader_float")))
        {
            OutCoordinates.ColorPrimvar   = ResolveText(DiffuseSource + TEXT(".inputs:varname"), TEXT("displayColor"));
            Material.Diffuse              = FVector3(1.0f, 1.0f, 1.0f);
            Material.bMultiplyVertexColor = true;
        }
        else if (GetTextureInput(Input(TEXT("diffuseColor")), Texture, OutCoordinates, Material.Name))
        {
            Material.Textures[EMaterialTexture::Diffuse] = AddTextureInput(Material, EMaterialTexture::Diffuse, Texture, Texture.ColorSpace == TEXT("raw"));
            Material.Diffuse = FVector3(static_cast<float>(Texture.Scale[0]), static_cast<float>(Texture.Scale[1]), static_cast<float>(Texture.Scale[2]));
            WarnBias(Texture, Material.Name, TEXT("base colour"));
        }
        else
        {
            double Color[4] = { 0.18, 0.18, 0.18, 1.0 };
            ReadVector4(Input(TEXT("diffuseColor")), Color);
            Material.Diffuse = FVector3(static_cast<float>(Color[0]), static_cast<float>(Color[1]), static_cast<float>(Color[2]));
        }

        const FString DiffuseFile = Texture.File;
        const FUSDScalarInput Scalars[] =
        {
            { TEXT("roughness"), EMaterialTexture::Roughness,        EMaterialScalar::Roughness, 0.5 },
            { TEXT("metallic"),  EMaterialTexture::Metallic,         EMaterialScalar::Metallic,  0.0 },
            { TEXT("occlusion"), EMaterialTexture::AmbientOcclusion, EMaterialScalar::Occlusion, 1.0 },
        };

        for (const FUSDScalarInput& Scalar : Scalars)
        {
            FUSDTextureInput ScalarTexture;
            if (GetTextureInput(Input(Scalar.Name), ScalarTexture, OutCoordinates, Material.Name))
            {
                const ETextureChannel Channel = GetChannel(ScalarTexture.Output);
                Material.Textures[Scalar.Slot] = AddTextureInput(Material, Scalar.Slot, ScalarTexture, true);
                Material.Routes[Scalar.Scalar] = FMaterialSourceRoute(Scalar.Slot, Channel);

                // The shader multiplies a routed texture by the material's factor, so the factor is the texture's scale, not the input's fallback
                const float Scale = static_cast<float>(ScalarTexture.Scale[static_cast<int32>(Channel)]);
                if (Scalar.Scalar == EMaterialScalar::Roughness)
                {
                    Material.Roughness = Scale;
                }
                else if (Scalar.Scalar == EMaterialScalar::Metallic)
                {
                    Material.Metallic = Scale;
                }
                else if (Scale != 1.0f)
                {
                    AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' scales its %s texture, which the import leaves out"), *Material.Name, Scalar.Name));
                }

                WarnChannelBias(ScalarTexture, Channel, Material.Name, Scalar.Name);
                continue;
            }

            const double Value = Number(Input(Scalar.Name), Scalar.Fallback);
            if (Scalar.Scalar == EMaterialScalar::Roughness)
            {
                Material.Roughness = static_cast<float>(Value);
            }
            else if (Scalar.Scalar == EMaterialScalar::Metallic)
            {
                Material.Metallic = static_cast<float>(Value);
            }
        }

        FUSDTextureInput NormalTexture;
        if (GetTextureInput(Input(TEXT("normal")), NormalTexture, OutCoordinates, Material.Name))
        {
            Material.Textures[EMaterialTexture::Normal] = AddTextureInput(Material, EMaterialTexture::Normal, NormalTexture, true);
            const bool bStandard = std::fabs(NormalTexture.Scale[0] - 2.0) < 1.0e-3 && std::fabs(NormalTexture.Bias[0] + 1.0) < 1.0e-3;
            if (!bStandard)
            {
                AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' scales and biases its normal map unusually, which the import doesn't keep"), *Material.Name));
            }
        }

        // Opacity: alpha-tested above opacityThreshold; without one a texture's is blended, and a constant below 1 is light passing through,
        // refracted by ior, as Blender reads a preview surface
        const double Threshold = Number(Input(TEXT("opacityThreshold")), 0.0);
        Material.IndexOfRefraction = static_cast<float>(Number(Input(TEXT("ior")), 1.5));
        FUSDTextureInput OpacityTexture;
        bool bOpacity = false;
        if (GetTextureInput(Input(TEXT("opacity")), OpacityTexture, OutCoordinates, Material.Name))
        {
            bOpacity = true;
            const ETextureChannel Channel = GetChannel(OpacityTexture.Output);
            Material.Opacity = static_cast<float>(OpacityTexture.Scale[static_cast<int32>(Channel)]);
            WarnChannelBias(OpacityTexture, Channel, Material.Name, TEXT("opacity"));
            if (OpacityTexture.File == DiffuseFile && OpacityTexture.Output == TEXT("a"))
            {
                Material.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute(EMaterialTexture::Diffuse, ETextureChannel::A);
            }
            else
            {
                Material.Textures[EMaterialTexture::AlphaMask] = AddTextureInput(Material, EMaterialTexture::AlphaMask, OpacityTexture, true);
                Material.Routes[EMaterialScalar::Opacity]      = FMaterialSourceRoute(EMaterialTexture::AlphaMask, GetChannel(OpacityTexture.Output));
            }
        }
        else
        {
            Material.Opacity = static_cast<float>(Number(Input(TEXT("opacity")), 1.0));
            bOpacity         = Material.Opacity < 1.0f;
        }

        if (bOpacity && Threshold > 0.0)
        {
            Material.MaterialFlags |= EMaterialFlags::EnableAlpha;
            Material.Opacity       *= static_cast<float>(0.5 / Threshold);
        }
        else if (bOpacity && Material.Textures[EMaterialTexture::AlphaMask] < 0 && !Material.Routes[EMaterialScalar::Opacity].IsRouted())
        {
            Material.Transmission = 1.0f - Material.Opacity;
            Material.Opacity      = 1.0f;
        }
        else if (bOpacity)
        {
            Material.bAlphaBlend = true;
        }

        if (Number(Input(TEXT("useSpecularWorkflow")), 0.0) != 0.0)
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' uses the specular workflow, which the import reads as metallic 0"), *Material.Name));
        }

        // What UsdPreviewSurface has that the engine's materials don't: a clearcoat, and opacity as presence alone
        const FUSDValue* Clearcoat = nullptr;
        FString ClearcoatSource;
        FString ClearcoatOutput;
        if (ResolveInput(Input(TEXT("clearcoat")), Clearcoat, ClearcoatSource, ClearcoatOutput) &&
            (!ClearcoatSource.IsEmpty() || (Clearcoat && USD::GetNumElements(*Clearcoat) > 0 && USD::GetComponent(*Clearcoat, 0) != 0.0)))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' has a clearcoat, which the import leaves out"), *Material.Name));
        }

        if (GetToken(Input(TEXT("opacityMode")), TEXT("transparent")) == TEXT("presence"))
        {
            AddWarningOnce(Scene, FString::Printf(TEXT("'%s' gives its opacity as presence, which the import reads as transparency"), *Material.Name));
        }

        // A displacement texture is the height map, its red read; another channel is read as red with a warning
        FUSDTextureInput DisplacementTexture;
        if (GetTextureInput(Input(TEXT("displacement")), DisplacementTexture, OutCoordinates, Material.Name))
        {
            Material.Textures[EMaterialTexture::Height] = AddTextureInput(Material, EMaterialTexture::Height, DisplacementTexture, true);
            if (GetChannel(DisplacementTexture.Output) != ETextureChannel::R)
            {
                AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' displaces by its texture's %s, which the import reads as red"), *Material.Name, *DisplacementTexture.Output));
            }

            const int32 Channel = static_cast<int32>(GetChannel(DisplacementTexture.Output));
            if (DisplacementTexture.Scale[Channel] != 1.0 || DisplacementTexture.Bias[Channel] != 0.0)
            {
                AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' scales or biases its displacement texture, which the import leaves out"), *Material.Name));
            }
        }

        // A texture's scale is its emission's colour, as a routed texture's is its factor
        double Emissive[4] = {};
        FUSDTextureInput EmissiveTexture;
        if (GetTextureInput(Input(TEXT("emissiveColor")), EmissiveTexture, OutCoordinates, Material.Name))
        {
            Material.Textures[EMaterialTexture::Emissive] = AddTextureInput(Material, EMaterialTexture::Emissive, EmissiveTexture, EmissiveTexture.ColorSpace == TEXT("raw"));
            Material.EmissiveColor = FVector3(static_cast<float>(EmissiveTexture.Scale[0]), static_cast<float>(EmissiveTexture.Scale[1]), static_cast<float>(EmissiveTexture.Scale[2]));
            WarnBias(EmissiveTexture, Material.Name, TEXT("emissive"));
        }
        else
        {
            ReadVector4(Input(TEXT("emissiveColor")), Emissive);
            Material.EmissiveColor = FVector3(static_cast<float>(Emissive[0]), static_cast<float>(Emissive[1]), static_cast<float>(Emissive[2]));
        }
    }

    void WarnBias(const FUSDTextureInput& Texture, const FString& MaterialName, const CHAR_T* What)
    {
        if (Texture.Bias[0] != 0.0 || Texture.Bias[1] != 0.0 || Texture.Bias[2] != 0.0)
        {
            AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' biases its %s texture, which the import leaves out"), *MaterialName, What));
        }
    }

    void WarnChannelBias(const FUSDTextureInput& Texture, ETextureChannel Channel, const FString& MaterialName, const CHAR_T* What)
    {
        if (Texture.Bias[static_cast<int32>(Channel)] != 0.0)
        {
            AddWarningOnce(GetTextureWarnings(), FString::Printf(TEXT("'%s' biases its %s texture, which the import leaves out"), *MaterialName, What));
        }
    }

    // Maps the layers don't name but that lie beside the base colour with the same stem and a known suffix, such as JungleRuins'
    // _Translucency maps, which UsdPreviewSurface has no input for. They're looked for beside a base colour on disk, not inside a package
    void FindCompanionMaps(FImportMaterial& Material)
    {
        const int32 Diffuse = Material.Textures[EMaterialTexture::Diffuse];
        if (Diffuse < 0 || !Scene.Textures[Diffuse].EmbeddedData.IsEmpty())
        {
            return;
        }

        const FString BaseColor = Scene.Textures[Diffuse].SourcePath;
        FString Stem = File::ExtractFilenameWithoutExtension(BaseColor);
        bool bFound = false;
        for (const CHAR_T* Suffix : MapSuffixes)
        {
            if (Stem.EndsWith(Suffix, EStringCaseType::NoCase))
            {
                Stem = Stem.SubString(0, Stem.Length() - CString::Strlen(Suffix));
                bFound = true;
                break;
            }
        }

        if (!bFound)
        {
            return;
        }

        const FUSDCompanionMap Companions[] =
        {
            { TEXT("_Translucency"), EMaterialTexture::Translucency,     TEXT("translucency") },
            { TEXT("_Transmission"), EMaterialTexture::Translucency,     TEXT("translucency") },
            { TEXT("_Emissive"),     EMaterialTexture::Emissive,         TEXT("emissive") },
            { TEXT("_AO"),           EMaterialTexture::AmbientOcclusion, TEXT("occlusion") },
        };

        const FString Directory = File::GetDirectoryOf(BaseColor);
        for (const FUSDCompanionMap& Companion : Companions)
        {
            if (Material.Textures[Companion.Slot] >= 0)
            {
                continue;
            }

            for (const FString& Candidate : ListDirectory(Directory))
            {
                const FString CandidateStem = File::ExtractFilenameWithoutExtension(Candidate);
                const FString Extension     = File::ExtractExtension(Candidate);
                bool bImage = false;
                for (const CHAR_T* ImageExtension : ImageExtensions)
                {
                    bImage = bImage || Extension.Equals(ImageExtension, EStringCaseType::NoCase);
                }

                if (!bImage || !CandidateStem.Equals(Stem + Companion.Suffix, EStringCaseType::NoCase))
                {
                    continue;
                }

                Material.Textures[Companion.Slot] = AddTexture(Candidate, Companion.Slot != EMaterialTexture::Translucency && Companion.Slot != EMaterialTexture::Emissive);
                if (Companion.Slot == EMaterialTexture::AmbientOcclusion)
                {
                    Material.Routes[EMaterialScalar::Occlusion] = FMaterialSourceRoute(EMaterialTexture::AmbientOcclusion, ETextureChannel::R);
                }

                Scene.Warnings.Add(FString::Printf(TEXT("'%s' takes %s as its %s map, found beside its base colour"), *Material.Name, *File::ExtractFilename(Candidate), Companion.What));
                break;
            }
        }
    }

    TSharedPtr<FUSDComposedStage> Composed;
    const FUSDLayer&              Stage;
    const FUSDCompositionInfo&    Composition;
    FString                       Filename;
    FModelImportOptions           ImportOptions;
    EMeshImportFlags              Flags;
    int32                         SubdivisionLevel;
    bool                          bSubdivisionCages;
    FImportScene&                 Scene;
    TArray<FString>               Unheard;

    FDoubleMatrix UpRotation    = DoubleMatrix::MakeIdentity();
    FDoubleMatrix UpInverse     = DoubleMatrix::MakeIdentity();
    double     MetersPerUnit = DefaultMetersPerUnit;
    bool       bUpright      = true;

    TMap<FString, FUSDMaterialEntry>        Materials;

    /** @brief The material a gprim without one shows its displayColor with, single- and double-sided, or -1 before one needs it */
    int32 DisplayColorSingle = -1;
    int32 DisplayColorDouble = -1;

    /** @brief The nodes placing each gprim's mesh, and the geometry lights naming a gprim not converted yet, which it gives off once it is */
    TMap<FString, int32>   GprimNodes;
    TMap<FString, FString> PendingGeometryLights;
    mutable TMap<FString, FUSDBindingsAtPrim>     BindingsCache;
    mutable TMap<FString, FUSDCollection>         CollectionQueries;

    /** @brief The rules and resolved expressions of collections other than what a query came through made no difference to */
    mutable TMap<FString, TMap<FString, FString>> CollectionRules;
    mutable TMap<FString, FUSDPathExpression>     CollectionExpressions;
    FUSDZPackageCache Packages;
    FImportTextureFiles                     TextureFiles;


    int32 NumInstancers        = 0;
    int64 TotalInstances       = 0;
    int32 NumNativeInstances   = 0;
    int32 NumExpandedInstances = 0;
    int32 NumOtherLights       = 0;
    int32 NumOtherGprims       = 0;
    int32 NumProxiesAndGuides  = 0;
    int32 NumInvisible         = 0;
    int32 NumSubdivisionCages  = 0;
    int32 NumDeformingMeshes   = 0;
    int32 NumGeometryCaches    = 0;
    int32 NumSkinnedPrims      = 0;

    // A texture coordinate set refined through the last surface, with the values, indices and interpolation it was refined from
    struct FRefinedTexCoords
    {
        FString        Name;
        FString        Interpolation;
        EUSDValueType  Type = EUSDValueType::Invalid;
        FUSDBytes      Data;
        TArray<int32>  Indices;
        TArray<double> Corners;
    };

    // The last subdivision surface refined: its options, cage and face-varying layout, with its refiner, so a deforming mesh's next frame
    // of the same surface refines only its points through it, and only the texture coordinates that changed. CageFaces are the prim's
    // faces the cage's faces come from, which the kept texture coordinates were refined for
    struct FRefinedSurface
    {
        FSubdivisionOptions             Options;
        FSubdivisionCage                Cage;
        TArray<FString>                 ChannelNames;
        TArray<TArray<int32>>           ChannelValues;
        TArray<int32>                   ChannelCounts;
        TArray<FString>                 Channels;
        TUniquePtr<FSubdivisionRefiner> Refiner;
        TArray<int32>                   FaceStarts;
        TArray<int32>                   CageFaces;
        TArray<FRefinedTexCoords>       TexCoords;
    };

    FRefinedSurface LastRefined;

    // A deforming subdivision surface's points as floats and refined, kept from frame to frame
    TArray<float> SubdivisionSource;
    TArray<float> SubdivisionRefined;

    // A mesh as a worker makes it, and a prototype's hash
    struct FMadeMesh
    {
        FMeshData Mesh;
        uint64    Hash = 0;
    };

    // A mesh being made on a worker: its place in the scene, its frame's bytes, whether it's a prototype's, where it's made, and its task
    struct FPendingMesh
    {
        int32                 MeshIndex  = -1;
        int64                 FrameBytes = 0;
        bool                  bPrototype = false;
        TUniquePtr<FMadeMesh> Made;
        FTaskHandle           Task;
    };

    TArray<FPendingMesh> PendingMeshes;
    int64                PendingBytes = 0;

    /** @brief The first prototype's mesh of each hash, and the prototypes' meshes that are the same as one of them, by their places */
    TMap<uint64, int32> PrototypeMeshes;
    TMap<int32, int32>  SharedMeshes;

    /** @brief The skeletons met, by path, and the skeleton each skinned prim is bound to */
    TArray<FUSDSkeletonEntry> SkeletonEntries;
    TMap<FString, int32>      SkeletonIndices;
    TMap<FString, int32>      SkinnedPrims;

    /** @brief The stage's start and end time codes, the import placing animated values at the start, and the rate of its time codes */
    bool   bHasStartTimeCode  = false;
    double StartTimeCode      = 0.0;
    bool   bHasEndTimeCode    = false;
    double EndTimeCode        = 0.0;
    double TimeCodesPerSecond = 24.0;

    /** @brief The time code a geometry cache's frame evaluates animated attributes at, in place of the frame the import places */
    bool   bHasEvaluationTime = false;
    double EvaluationTime     = 0.0;

    /** @brief The nodes whose transforms change over time, and the time codes those changes span */
    TArray<int32> AnimatedNodes;
    double        AnimationStart = std::numeric_limits<double>::max();
    double        AnimationEnd   = std::numeric_limits<double>::lowest();

    /** @brief Animated attributes evaluated at the frame the import places, each kept where its value can be pointed at */
    mutable TMap<FString, TSharedPtr<FUSDValue>> EvaluatedValues;

    /** @brief The prims being converted belong to a prototype, so they're imported whatever their specifier and never placed */
    bool bInPrototype = false;

    /** @brief The scene instancer each native instance prototype is placed through */
    TMap<int32, int32> NativeInstancers;
};

int32 FUSDMaterialXTextures::AddTexture(FImportMaterial& Material, EMaterialTexture::Type Slot, const FString& File, bool bLinear)
{
    return Converter.AddMaterialTexture(Material, Slot, File, bLinear);
}

void FUSDMaterialXTextures::AddWarning(const FString& Warning)
{
    AddWarningOnce(Converter.Scene, Warning);
}

void FUSDMaterialXTextures::AddTextureWarning(const FString& Warning)
{
    AddWarningOnce(Converter.GetTextureWarnings(), Warning);
}

void FUSDConverter::ReadStageSettings()
{
    // A Z-up stage turns to Y-up: its Z becomes Y and its Y becomes -Z
    if (GetPrimToken(FString(TEXT("/")), TEXT("upAxis")) == TEXT("Z"))
    {
        UpRotation = MakeRotation(0, -90.0);
        UpInverse  = MakeRotation(0, 90.0);
        bUpright   = false;
    }

    if (const FUSDValue* Units = GetPrimField(FString(TEXT("/")), TEXT("metersPerUnit")))
    {
        MetersPerUnit = USD::GetNumElements(*Units) > 0 ? USD::GetComponent(*Units, 0) : DefaultMetersPerUnit;
    }

    // The stage's frames: its start and end time codes and their rate, its frame rate standing in for an unauthored one
    const FUSDValue* Start = GetPrimField(FString(TEXT("/")), TEXT("startTimeCode"));
    const FUSDValue* End   = GetPrimField(FString(TEXT("/")), TEXT("endTimeCode"));
    const FUSDValue* Rate  = GetPrimField(FString(TEXT("/")), TEXT("timeCodesPerSecond"));
    Rate = Rate ? Rate : GetPrimField(FString(TEXT("/")), TEXT("framesPerSecond"));
    bHasStartTimeCode = Start && USD::GetNumElements(*Start) > 0;
    StartTimeCode     = bHasStartTimeCode ? USD::GetComponent(*Start, 0) : 0.0;
    TimeCodesPerSecond = Rate && USD::GetNumElements(*Rate) > 0 && USD::GetComponent(*Rate, 0) > 0.0 ? USD::GetComponent(*Rate, 0) : 24.0;
    bHasEndTimeCode    = End && USD::GetNumElements(*End) > 0;
    EndTimeCode        = bHasEndTimeCode ? USD::GetComponent(*End, 0) : 0.0;
}

bool FUSDConverter::Convert(FString& OutError)
{
    ReadStageSettings();
    Scene.SourceBasis = ToMatrix4(UpRotation);

    if (const FUSDValue* Children = GetPrimField(FString(TEXT("/")), TEXT("primChildren")))
    {
        const TArray<FString> Names = Children->Strings;
        for (const FString& Name : Names)
        {
            if (!ConvertPrim(FString(TEXT("/")) + Name, -1, DoubleMatrix::MakeIdentity(), OutError))
            {
                return false;
            }
        }
    }

    if (NumNativeInstances > 0)
    {
        Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d instances of %d prototypes, each prototype imported once and placed through an instance list"), *Filename,
                                           NumNativeInstances, NativeInstancers.Size()));
    }

    if (NumExpandedInstances > 0)
    {
        Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d instances whose transforms shear or flatten, which an instance list can't hold, so each keeps a copy"), *Filename,
                                           NumExpandedInstances));
    }

    if (NumInstancers > 0)
    {
        Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d PointInstancers placing %lld instances, which are imported but not placed until the engine draws instances"), *Filename, NumInstancers, TotalInstances));
    }

    if (NumOtherLights > 0)
    {
        Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d plugin lights or light filters, which the import leaves out"), *Filename, NumOtherLights));
    }

    if (NumProxiesAndGuides > 0)
    {
        Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d proxies or guides, which are left out unless the import keeps them"), *Filename, NumProxiesAndGuides));
    }

    if (NumInvisible > 0)
    {
        Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d invisible prims, which are left out with what's under them unless the import keeps them"), *Filename, NumInvisible));
    }

    if (NumOtherGprims > 0)
    {
        Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d curves, point clouds or particle fields, which import as empty nodes until the engine can draw them"), *Filename, NumOtherGprims));
    }

    // Animated transforms as one stub animation over the stage's frames, which names the nodes it moves; each node is placed at the first
    if (!AnimatedNodes.IsEmpty())
    {
        FImportAnimation& Animation = Scene.Animations.Emplace();
        Animation.Name      = File::ExtractFilenameWithoutExtension(Filename);
        Animation.StartTime = (bHasStartTimeCode ? StartTimeCode : AnimationStart) / TimeCodesPerSecond;
        Animation.EndTime   = (bHasEndTimeCode ? EndTimeCode : AnimationEnd) / TimeCodesPerSecond;
        for (int32 Node : AnimatedNodes)
        {
            Animation.AnimatedNodes.Add(FModelAssetFactory::GetNodePath(Scene, Node));
        }

        Scene.Warnings.Add(FString::Printf(TEXT("'%s' animates %d transforms, imported as a stub animation that names them, each placed at the first frame"), *Filename, AnimatedNodes.Size()));
    }

    // Each skeleton's animation as a stub naming the skeleton, its joints and what the animation poses, over the stage's frames or else its
    // own samples; the prims the skeleton skins are in their bind pose
    for (const FUSDSkeletonEntry& Entry : SkeletonEntries)
    {
        const FString& AnimationPath = Entry.Skeleton.AnimationPath;
        if (!Entry.bValid || AnimationPath.IsEmpty() || !IsIncluded(EMeshImportFlags::ExcludeAnimations))
        {
            continue;
        }

        double SampleStart = std::numeric_limits<double>::max();
        double SampleEnd   = std::numeric_limits<double>::lowest();
        for (const CHAR_T* Attribute : { TEXT(".translations"), TEXT(".rotations"), TEXT(".scales"), TEXT(".blendShapeWeights") })
        {
            IsAnimated(AnimationPath + Attribute, SampleStart, SampleEnd);
        }

        const FUSDValue* Joints      = GetPrimField(AnimationPath + TEXT(".joints"), TEXT("default"));
        const FUSDValue* BlendShapes = GetPrimField(AnimationPath + TEXT(".blendShapes"), TEXT("default"));
        FImportAnimation& Animation = Scene.Animations.Emplace();
        Animation.Name           = GetName(AnimationPath);
        Animation.StartTime      = (bHasStartTimeCode ? StartTimeCode : SampleStart <= SampleEnd ? SampleStart : 0.0) / TimeCodesPerSecond;
        Animation.EndTime        = (bHasEndTimeCode ? EndTimeCode : SampleStart <= SampleEnd ? SampleEnd : 0.0) / TimeCodesPerSecond;
        Animation.Skeleton       = Entry.Skeleton.Path;
        Animation.SkeletonJoints = Entry.Skeleton.Joints;
        Animation.AnimatedJoints = Joints ? Joints->Strings : TArray<FString>();
        Animation.BlendShapes    = BlendShapes ? BlendShapes->Strings : TArray<FString>();
        for (int32 Node : Entry.SkinnedNodes)
        {
            Animation.SkinnedNodes.Add(FModelAssetFactory::GetNodePath(Scene, Node));
        }

        Scene.Warnings.Add(FString::Printf(TEXT("'%s' poses the skeleton '%s' of %d joints, imported as a stub animation that names them"), *AnimationPath, *Entry.Skeleton.Path,
                                           Entry.Skeleton.Joints.Size()));
    }

    if (NumSkinnedPrims > 0)
    {
        Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d prims skinned to skeletons, placed in their bind pose"), *Filename, NumSkinnedPrims));
    }

    if (NumGeometryCaches > 0)
    {
        Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d meshes whose points change over time, imported as geometry caches"), *Filename, NumGeometryCaches));
    }

    if (NumDeformingMeshes > 0)
    {
        Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d skinned meshes whose points also change over time, imported at the first frame"), *Filename, NumDeformingMeshes));
    }

    if (NumSubdivisionCages > 0)
    {
        Scene.Warnings.Add(FString::Printf(TEXT("'%s' has %d subdivision surfaces imported as their cages, as the settings ask"), *Filename, NumSubdivisionCages));
    }

    while (!PendingMeshes.IsEmpty())
    {
        FinishOldestMesh();
    }

    RemoveSharedMeshes();
    return true;
}

// A deforming mesh's frames, each evaluated at its time code by a converter of the source's own over the composed stage it keeps
class FUSDFrameSource final : public IGeometryCacheFrameSource
{
public:
    FUSDFrameSource(const TSharedPtr<FUSDComposedStage>& InComposed, const FString& InFilename, const FModelImportOptions& InOptions, const FUSDMeshCache& InCache)
        : Converter(InComposed, InFilename, InOptions, Scratch)
        , Cache(InCache)
    {
        Converter.ReadStageSettings();
    }

    virtual bool ReadFrame(int32 Index, FGeometryCacheSourceFrame& OutFrame, TArray<FString>& OutWarnings, FString& OutError) override
    {
        TRACE_SCOPE(TEXT("USD: read frame"));
        const bool bRead = Converter.ReadMeshFrame(Cache, Index, Corners, TriangleFaces, OutFrame, OutError);
        OutWarnings.Append(Scratch.Warnings);
        Scratch.Warnings.Clear();
        return bRead;
    }

    // Its converter is its own, and the composed stage it reads is only read
    virtual bool IsIndependent() const override
    {
        return true;
    }

private:
    /** @brief Where the converter's materials go, which no frame needs, and its warnings, handed on with each frame */
    FImportScene  Scratch;
    FUSDConverter Converter;
    FUSDMeshCache Cache;

    /** @brief The first frame's triangles, which every frame of a cache with constant topology keeps */
    TArray<int32> Corners;
    TArray<int32> TriangleFaces;
};

TSharedPtr<IGeometryCacheFrameSource> FUSDConverter::MakeFrameSource(const FUSDMeshCache& Cache) const
{
    return MakeSharedPtr<FUSDFrameSource>(Composed, Filename, ImportOptions, Cache);
}

bool FUSDImporter::ImportFromFile(const FStringView& InFilename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError)
{
    FModelImportOptions Options;
    Options.Flags = Flags;
    return ImportFromFile(InFilename, Options, OutScene, OutError);
}

bool FUSDImporter::ImportFromFile(const FStringView& InFilename, const FModelImportOptions& Options, FImportScene& OutScene, FString& OutError)
{
    TRACE_SCOPE(TEXT("USD: import"));
    const FString Filename = File::NormalizePath(FString(InFilename));
    FUSDComposeOptions ComposeOptions;
    ComposeOptions.MaterialXLibrary  = FMaterialXMaterialConverter::GetStandardLibrary();
    ComposeOptions.VariantSelections = Options.VariantSelections;
    ComposeOptions.bLoadPayloads     = (Options.Flags & EMeshImportFlags::ExcludePayloads) == EMeshImportFlags::None;

    TSharedPtr<FUSDComposedStage> Composed = MakeSharedPtr<FUSDComposedStage>();
    TArray<FString>               Warnings;
    FString                       Error;
    if (!USD::Compose(Filename, ComposeOptions, Composed->Stage, Composed->Composition, Warnings, Error))
    {
        OutError = FString::Printf(TEXT("'%s' can't be imported: %s"), *Filename, *Error);
        return false;
    }

    for (const FString& Warning : Warnings)
    {
        AddWarningOnce(OutScene, Warning);
    }

    FUSDConverter Converter(Composed, Filename, Options, OutScene);
    if (!Converter.Convert(OutError))
    {
        OutError = FString::Printf(TEXT("'%s' can't be imported: %s"), *Filename, *OutError);
        return false;
    }

    // The layers, packages and MaterialX files composition read besides the root, which a reimport watches
    const FString RootFile = File::NormalizePath(File::MakeAbsolute(Filename));
    for (const FString& Path : Composed->Composition.Files)
    {
        if (!Path.Equals(RootFile, EStringCaseType::NoCase))
        {
            OutScene.CompanionFiles.AddUnique(Path);
        }
    }

    return true;
}

bool FUSDImporter::MatchExtenstion(const FStringView& FileName)
{
    const FString Extension = File::ExtractExtension(FString(FileName));
    return Extension.Equals(TEXT(".usd"), EStringCaseType::NoCase) || Extension.Equals(TEXT(".usda"), EStringCaseType::NoCase) ||
           Extension.Equals(TEXT(".usdc"), EStringCaseType::NoCase) || Extension.Equals(TEXT(".usdz"), EStringCaseType::NoCase);
}
