#include "Core/Containers/StringConversion.h"
#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "FormatUSD/USDPathExpression.h"
#include "FormatUSD/USDValues.h"
#include "FormatUSD/USDVariableExpression.h"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>

// The text format as OpenUSD 26.08 parses it: the grammar of textFileFormatParser.h and the specs and fields its actions in
// textFileFormatParser.cpp make (Apache 2.0 modified, Copyright Pixar, see LICENSE-OpenUSD.md). Newlines separate statements there; every
// construct is also told apart by its keywords and brackets, so here they're read as any other space

static constexpr int32 MAX_DEPTH = 256;

// The most bytes of a value that are read, which leaves an array of them room to grow by one more element
static constexpr int32 MAX_VALUE_BYTES = std::numeric_limits<int32>::max() - 128;

// What a path is read for, which decides what it may be: kept as it's written, a relationship's or connection's target, a prim an arc goes to, a
// reference's prim, or the two ends of a relocation
enum class EUSDPathUse : uint8
{
    Value,
    Target,
    Arc,
    Reference,
    RelocateSource,
    RelocateTarget,
};

// A number as it's written: the nearest double, and when it's whole its digits, which an integer keeps all of
struct FUSDNumber
{
    double Value     = 0.0;
    uint64 Magnitude = 0;
    bool   bNegative = false;

    /** @brief Only digits, and whether 64 bits hold them */
    bool bWhole = false;
    bool bFits  = false;
};

struct FUSDTypeName
{
    EUSDValueType Type   = EUSDValueType::Invalid;
    bool          bArray = false;
};

struct FUSDNamedType
{
    const char*   Name;
    EUSDValueType Type;
};

// The attribute type names, their roles (point, normal, color, texCoord and the rest) read as the type they're stored as, and the names files
// had for them before OpenUSD was released, which it still reads. Opaque and group attributes have no value
static constexpr FUSDNamedType TYPE_NAMES[] =
{
    { "bool", EUSDValueType::Bool }, { "uchar", EUSDValueType::UChar }, { "int", EUSDValueType::Int }, { "uint", EUSDValueType::UInt },
    { "int64", EUSDValueType::Int64 }, { "uint64", EUSDValueType::UInt64 }, { "half", EUSDValueType::Half }, { "float", EUSDValueType::Float },
    { "double", EUSDValueType::Double }, { "timecode", EUSDValueType::TimeCode }, { "string", EUSDValueType::String }, { "token", EUSDValueType::Token },
    { "asset", EUSDValueType::AssetPath }, { "pathExpression", EUSDValueType::PathExpression },
    { "matrix2d", EUSDValueType::Matrix2d }, { "matrix3d", EUSDValueType::Matrix3d }, { "matrix4d", EUSDValueType::Matrix4d }, { "frame4d", EUSDValueType::Matrix4d },
    { "quatd", EUSDValueType::Quatd }, { "quatf", EUSDValueType::Quatf }, { "quath", EUSDValueType::Quath },
    { "double2", EUSDValueType::Vec2d }, { "float2", EUSDValueType::Vec2f }, { "half2", EUSDValueType::Vec2h }, { "int2", EUSDValueType::Vec2i },
    { "double3", EUSDValueType::Vec3d }, { "float3", EUSDValueType::Vec3f }, { "half3", EUSDValueType::Vec3h }, { "int3", EUSDValueType::Vec3i },
    { "double4", EUSDValueType::Vec4d }, { "float4", EUSDValueType::Vec4f }, { "half4", EUSDValueType::Vec4h }, { "int4", EUSDValueType::Vec4i },
    { "point3d", EUSDValueType::Vec3d }, { "point3f", EUSDValueType::Vec3f }, { "point3h", EUSDValueType::Vec3h },
    { "normal3d", EUSDValueType::Vec3d }, { "normal3f", EUSDValueType::Vec3f }, { "normal3h", EUSDValueType::Vec3h },
    { "vector3d", EUSDValueType::Vec3d }, { "vector3f", EUSDValueType::Vec3f }, { "vector3h", EUSDValueType::Vec3h },
    { "color3d", EUSDValueType::Vec3d }, { "color3f", EUSDValueType::Vec3f }, { "color3h", EUSDValueType::Vec3h },
    { "color4d", EUSDValueType::Vec4d }, { "color4f", EUSDValueType::Vec4f }, { "color4h", EUSDValueType::Vec4h },
    { "texCoord2d", EUSDValueType::Vec2d }, { "texCoord2f", EUSDValueType::Vec2f }, { "texCoord2h", EUSDValueType::Vec2h },
    { "texCoord3d", EUSDValueType::Vec3d }, { "texCoord3f", EUSDValueType::Vec3f }, { "texCoord3h", EUSDValueType::Vec3h },
    { "opaque", EUSDValueType::Invalid }, { "group", EUSDValueType::Invalid },
    { "Vec2i", EUSDValueType::Vec2i }, { "Vec2h", EUSDValueType::Vec2h }, { "Vec2f", EUSDValueType::Vec2f }, { "Vec2d", EUSDValueType::Vec2d },
    { "Vec3i", EUSDValueType::Vec3i }, { "Vec3h", EUSDValueType::Vec3h }, { "Vec3f", EUSDValueType::Vec3f }, { "Vec3d", EUSDValueType::Vec3d },
    { "Vec4i", EUSDValueType::Vec4i }, { "Vec4h", EUSDValueType::Vec4h }, { "Vec4f", EUSDValueType::Vec4f }, { "Vec4d", EUSDValueType::Vec4d },
    { "Point", EUSDValueType::Vec3d }, { "PointFloat", EUSDValueType::Vec3f }, { "Normal", EUSDValueType::Vec3d }, { "NormalFloat", EUSDValueType::Vec3f },
    { "Vector", EUSDValueType::Vec3d }, { "VectorFloat", EUSDValueType::Vec3f }, { "Color", EUSDValueType::Vec3d }, { "ColorFloat", EUSDValueType::Vec3f },
    { "Quath", EUSDValueType::Quath }, { "Quatf", EUSDValueType::Quatf }, { "Quatd", EUSDValueType::Quatd },
    { "Matrix2d", EUSDValueType::Matrix2d }, { "Matrix3d", EUSDValueType::Matrix3d }, { "Matrix4d", EUSDValueType::Matrix4d },
    { "Frame", EUSDValueType::Matrix4d }, { "Transform", EUSDValueType::Matrix4d },
    { "PointIndex", EUSDValueType::Int }, { "EdgeIndex", EUSDValueType::Int }, { "FaceIndex", EUSDValueType::Int },
};

// Fields that statements of their own write, which metadata can't set by their names
static constexpr const char* STATEMENT_FIELDS[] =
{
    "timeSamples", "spline", "default", "specifier", "inheritPaths", "variantSetNames", "variantSelection", "variantSetChildren", "primChildren",
    "properties", "primOrder", "propertyOrder", "connectionPaths", "targetPaths", "layerRelocates", "variability",
};

// Metadata only a prim or a variant has, and metadata a list op's keyword can't come before beside the registered fields that aren't lists
static constexpr const char* PRIM_FIELDS[]   = { "references", "payload", "inherits", "specializes", "variantSets", "variants", "typeName", "kind" };
static constexpr const char* SINGLE_FIELDS[] = { "doc", "permission", "symmetryFunction", "displayUnit", "relocates", "variants", "typeName" };

template<int32 NumNames>
static bool IsOneOf(std::string_view Name, const char* const (&Names)[NumNames])
{
    for (const char* Candidate : Names)
    {
        if (Name == Candidate)
        {
            return true;
        }
    }

    return false;
}

static bool IsIdentifierStart(char Character)
{
    return (Character >= 'a' && Character <= 'z') || (Character >= 'A' && Character <= 'Z') || Character == '_' || static_cast<uint8>(Character) >= 0x80;
}

static bool IsIdentifierCharacter(char Character)
{
    return IsIdentifierStart(Character) || (Character >= '0' && Character <= '9');
}

static FString ToString(std::string_view Text)
{
    return StringCast<CHAR_T>(Text.data(), static_cast<int32>(Text.size())).ToString();
}

// A relative path from the prim or variant a statement is on: up a step for each .. it starts with, from a prim inside a variant to the variant
// and from there to the variant's prim, then to what it names. Empty when that's above the root
static FString MakeAbsolutePath(const FString& Path, const FString& Anchor)
{
    if (Path.IsEmpty() || Path[0] == '/')
    {
        return Path;
    }

    // On a variant itself, paths start from its prim
    FString Result = Anchor;
    while (Result.EndsWith(TEXT("}")))
    {
        Result = Result.SubString(0, Result.FindLastChar('{'));
    }

    if (Path == TEXT("."))
    {
        return Result;
    }

    int32 At = 0;
    while (At + 2 <= Path.Length() && Path[At] == '.' && Path[At + 1] == '.' && (At + 2 == Path.Length() || Path[At + 2] == '/'))
    {
        if (Result.Length() <= 1)
        {
            return FString();
        }

        const int32 Slash     = Result.FindLastChar('/');
        const int32 Selection = Result.FindLastChar('}');
        if (Selection == Result.Length() - 1)
        {
            Result = Result.SubString(0, Result.FindLastChar('{'));
        }
        else
        {
            Result = Result.SubString(0, Selection > Slash ? Selection + 1 : Math::Max(Slash, 1));
        }

        if (At + 2 == Path.Length())
        {
            return Result;
        }

        At += 3;
    }

    const FString Rest = Path.SubString(At, Path.Length() - At);
    return Rest.StartsWith(TEXT(".")) ? Result + Rest : GetChildPath(Result, Rest);
}

// Clinger's fast path: a decimal whose digits fit in 53 bits, scaled by a power of ten up to 22, is one correctly rounded multiplication or
// division of two exact doubles, so it reads exactly as a full parse would; anything else is left to that parse
static bool ReadFastDouble(std::string_view Text, double& OutValue)
{
    static constexpr double PowersOfTen[23] = { 1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22 };
    static constexpr uint64 MaxExactMantissa = uint64(1) << 53;

    const char* Current = Text.data();
    const char* End     = Current + Text.size();
    const bool  bNegative = Current < End && *Current == '-';
    Current += bNegative ? 1 : 0;

    uint64 Mantissa  = 0;
    int32  Exponent  = 0;
    int32  Digits    = 0;
    bool   bFraction = false;
    for (; Current < End; ++Current)
    {
        const char Character = *Current;
        if (Character == '.' && !bFraction)
        {
            bFraction = true;
            continue;
        }

        if (Character < '0' || Character > '9')
        {
            break;
        }

        if (Mantissa != 0 || Character != '0')
        {
            if (++Digits > 19)
            {
                return false;
            }
        }

        Mantissa = Mantissa * 10 + uint64(Character - '0');
        Exponent -= bFraction ? 1 : 0;
    }

    if (Current < End && (*Current == 'e' || *Current == 'E'))
    {
        ++Current;
        const bool bNegativeExponent = Current < End && *Current == '-';
        Current += Current < End && (*Current == '-' || *Current == '+') ? 1 : 0;
        int32 Written = 0;
        for (int32 Count = 0; Current < End && *Current >= '0' && *Current <= '9'; ++Current, ++Count)
        {
            if (Count > 6)
            {
                return false;
            }

            Written = Written * 10 + (*Current - '0');
        }

        Exponent += bNegativeExponent ? -Written : Written;
    }

    if (Current != End || Mantissa > MaxExactMantissa || Exponent < -22 || Exponent > 22)
    {
        return false;
    }

    const double Value = Exponent < 0 ? double(Mantissa) / PowersOfTen[-Exponent] : double(Mantissa) * PowersOfTen[Exponent];
    OutValue = bNegative ? -Value : Value;
    return true;
}

static double ToDouble(std::string_view Text)
{
    double Value = 0.0;
    if (ReadFastDouble(Text, Value) || std::from_chars(Text.data(), Text.data() + Text.size(), Value).ec == std::errc())
    {
        return Value;
    }

    // Too large or too small for a double, which strtod gives as an infinity or as nearly zero
    return std::strtod(std::string(Text).c_str(), nullptr);
}

// The scalar type a vector, quaternion or matrix type's components have
static EUSDValueType GetComponentType(EUSDValueType Type)
{
    switch (Type)
    {
        case EUSDValueType::Vec2h: case EUSDValueType::Vec3h: case EUSDValueType::Vec4h: case EUSDValueType::Quath: return EUSDValueType::Half;
        case EUSDValueType::Vec2f: case EUSDValueType::Vec3f: case EUSDValueType::Vec4f: case EUSDValueType::Quatf: return EUSDValueType::Float;
        case EUSDValueType::Vec2i: case EUSDValueType::Vec3i: case EUSDValueType::Vec4i:                            return EUSDValueType::Int;
        case EUSDValueType::Vec2d: case EUSDValueType::Vec3d: case EUSDValueType::Vec4d: case EUSDValueType::Quatd:
        case EUSDValueType::Matrix2d: case EUSDValueType::Matrix3d: case EUSDValueType::Matrix4d:                    return EUSDValueType::Double;
        default:                                                                                                    return Type;
    }
}

static bool GetListOpPart(std::string_view Keyword, EUSDListOpPart& OutPart)
{
    if (Keyword == "add")     { OutPart = EUSDListOpPart::Added;     return true; }
    if (Keyword == "prepend") { OutPart = EUSDListOpPart::Prepended; return true; }
    if (Keyword == "append")  { OutPart = EUSDListOpPart::Appended;  return true; }
    if (Keyword == "delete")  { OutPart = EUSDListOpPart::Deleted;   return true; }
    if (Keyword == "reorder") { OutPart = EUSDListOpPart::Ordered;   return true; }
    return false;
}

static FString GetSplineValueType(const FUSDTypeName& TypeName)
{
    if (TypeName.bArray)
    {
        return FString();
    }

    switch (TypeName.Type)
    {
        case EUSDValueType::Double:   return FString(TEXT("double"));
        case EUSDValueType::Float:    return FString(TEXT("float"));
        case EUSDValueType::Half:     return FString(TEXT("half"));
        case EUSDValueType::TimeCode: return FString(TEXT("timecode"));
        default:                      return FString();
    }
}

class FUSDTextParser
{
public:
    FUSDTextParser(const uint8* InData, uint64 InSize, FUSDLayer& InLayer)
        : Cursor(reinterpret_cast<const char*>(InData))
        , End(reinterpret_cast<const char*>(InData) + InSize)
        , Layer(InLayer)
    {
    }

    bool Parse(FString& OutError);

private:
    bool Fail(const FString& Message)
    {
        if (Error.IsEmpty())
        {
            Error = FString::Printf(TEXT("line %d: %s"), Line, *Message);
        }

        Cursor = End;
        return false;
    }

    bool Fail(const char* Message)
    {
        return Fail(ToString(Message));
    }

    bool AtEnd() const
    {
        return Cursor >= End;
    }

    char Peek(int32 Offset = 0) const
    {
        return Cursor + Offset < End ? Cursor[Offset] : '\0';
    }

    void SkipSpace()
    {
        while (Cursor < End)
        {
            const char Character = *Cursor;
            if (Character == '\n')
            {
                ++Line;
                ++Cursor;
            }
            else if (Character == ' ' || Character == '\t' || Character == '\r')
            {
                ++Cursor;
            }
            else if (Character == '#' || (Character == '/' && Peek(1) == '/'))
            {
                while (Cursor < End && *Cursor != '\n')
                {
                    ++Cursor;
                }
            }
            else if (Character == '/' && Peek(1) == '*')
            {
                Cursor += 2;
                while (Cursor < End && !(*Cursor == '*' && Peek(1) == '/'))
                {
                    Line += *Cursor == '\n' ? 1 : 0;
                    ++Cursor;
                }

                Cursor = Cursor + 2 < End ? Cursor + 2 : End;
            }
            else
            {
                break;
            }
        }
    }

    bool Consume(char Character)
    {
        SkipSpace();
        if (Peek() == Character)
        {
            ++Cursor;
            return true;
        }

        return false;
    }

    bool Expect(char Character, const char* What)
    {
        if (!Consume(Character))
        {
            return Fail(What);
        }

        return true;
    }

    // Statements end at a newline or a semicolon; the semicolons are passed over here
    void SkipSeparators()
    {
        while (Consume(';') || Consume(','))
        {
        }
    }

    // Whether a list goes on after one of its values: a comma comes between two, and may come after the last
    bool ReadSeparator(char Close, const char* Message)
    {
        return Consume(',') || Peek() == Close || Fail(Message);
    }

    // An identifier, with namespace colons when asked: a property's name such as primvars:st, or without them a type's such as Foo::Bar
    std::string_view ReadIdentifier(bool bNamespaced)
    {
        SkipSpace();
        const char* Start = Cursor;
        if (!IsIdentifierStart(Peek()))
        {
            return std::string_view();
        }

        while (Cursor < End)
        {
            if (IsIdentifierCharacter(*Cursor))
            {
                ++Cursor;
            }
            else if (bNamespaced && *Cursor == ':' && IsIdentifierStart(Peek(1)))
            {
                ++Cursor;
            }
            else if (!bNamespaced && *Cursor == ':' && Peek(1) == ':' && IsIdentifierStart(Peek(2)))
            {
                Cursor += 2;
            }
            else
            {
                break;
            }
        }

        return std::string_view(Start, size_t(Cursor - Start));
    }

    // A property's name, whose namespaces each have one
    bool ReadPropertyName(FString& OutName)
    {
        const std::string_view Name = ReadIdentifier(true);
        if (Name.empty() || Peek() == ':')
        {
            return Fail("expected a property's name");
        }

        OutName = ToString(Name);
        return true;
    }

    // The identifier ahead, left unread
    std::string_view PeekIdentifier()
    {
        const char* Saved     = Cursor;
        const int32 SavedLine = Line;
        const std::string_view Word = ReadIdentifier(false);
        Cursor = Saved;
        Line   = SavedLine;
        return Word;
    }

    // Whether a word is ahead, which the numbers inf and nan aren't
    bool IsWordAhead()
    {
        return IsIdentifierStart(Peek()) && PeekIdentifier() != "inf" && PeekIdentifier() != "nan";
    }

    bool ConsumeKeyword(const char* Keyword)
    {
        const char* Saved     = Cursor;
        const int32 SavedLine = Line;
        if (ReadIdentifier(false) == Keyword)
        {
            return true;
        }

        Cursor = Saved;
        Line   = SavedLine;
        return false;
    }

    // A quoted string, single or double quotes, once or three times, its escapes as TfEscapeString reads them
    bool ReadString(FString& OutString)
    {
        SkipSpace();
        const char Quote = Peek();
        if (Quote != '"' && Quote != '\'')
        {
            return Fail("expected a string");
        }

        const bool  bTriple = Peek(1) == Quote && Peek(2) == Quote;
        std::string Text;
        Cursor += bTriple ? 3 : 1;
        while (true)
        {
            if (Cursor >= End || (!bTriple && *Cursor == '\n'))
            {
                return Fail("a string isn't closed");
            }

            if (*Cursor == Quote && (!bTriple || (Peek(1) == Quote && Peek(2) == Quote)))
            {
                Cursor += bTriple ? 3 : 1;
                break;
            }

            if (*Cursor == '\\' && Cursor + 1 < End)
            {
                ++Cursor;
                ReadEscape(Cursor, End, Text);
                continue;
            }

            Line += *Cursor == '\n' ? 1 : 0;
            Text += *Cursor++;
        }

        OutString = ToString(Text);
        return true;
    }

    // An asset path, between @ or between @@@, in which \@@@ is an escaped @@@; a triple-quoted path keeps up to two @ before its end
    bool ReadAssetPath(FString& OutPath)
    {
        SkipSpace();
        if (Peek() != '@')
        {
            return Fail("expected an asset path");
        }

        std::string Text;
        if (Peek(1) == '@' && Peek(2) == '@')
        {
            Cursor += 3;
            while (true)
            {
                if (Cursor >= End || *Cursor == '\n')
                {
                    return Fail("an asset path isn't closed");
                }

                if (*Cursor == '\\' && Peek(1) == '@' && Peek(2) == '@' && Peek(3) == '@')
                {
                    Text += "@@@";
                    Cursor += 4;
                    continue;
                }

                if (*Cursor == '@' && Peek(1) == '@' && Peek(2) == '@')
                {
                    int32 Extra = 0;
                    while (Extra < 2 && Peek(3 + Extra) == '@')
                    {
                        ++Extra;
                    }

                    Text.append(size_t(Extra), '@');
                    Cursor += 3 + Extra;
                    break;
                }

                Text += *Cursor++;
            }
        }
        else
        {
            ++Cursor;
            while (Cursor < End && *Cursor != '@' && *Cursor != '\n')
            {
                Text += *Cursor++;
            }

            if (Peek() != '@')
            {
                return Fail("an asset path isn't closed");
            }

            ++Cursor;
        }

        OutPath = ToString(Text);
        return true;
    }

    // A path between angle brackets, possibly empty
    bool ReadPathText(FString& OutPath)
    {
        if (!Expect('<', "expected a path"))
        {
            return false;
        }

        const char* Start = Cursor;
        while (Cursor < End && *Cursor != '>' && *Cursor != '\n')
        {
            ++Cursor;
        }

        if (Peek() != '>')
        {
            return Fail("a path isn't closed");
        }

        OutPath = ToString(std::string_view(Start, size_t(Cursor - Start)));
        ++Cursor;
        return true;
    }

    // A path for its use, a relative one anchored at the prim the statement is on, and refused where OpenUSD refuses it: variant selections
    // are never written into one, arcs go to prims, and a reference's prim is always absolute
    bool ReadPath(EUSDPathUse Use, FString& OutPath)
    {
        FString Written;
        if (!ReadPathText(Written))
        {
            return false;
        }

        if (Use == EUSDPathUse::Value)
        {
            OutPath = ::Move(Written);
            return true;
        }

        const bool bRelocate = Use == EUSDPathUse::RelocateSource || Use == EUSDPathUse::RelocateTarget;
        const bool bRelative = !Written.IsEmpty() && Written[0] != '/';
        OutPath = MakeAbsolutePath(Written, AnchorPath);

        bool bValid = false;
        if (Written.IsEmpty())
        {
            bValid = Use == EUSDPathUse::Reference || Use == EUSDPathUse::RelocateTarget;
        }
        else if (Written.Contains('{') || Written.EndsWith(TEXT("/")) || (bRelative && Use == EUSDPathUse::Reference))
        {
            bValid = false;
        }
        else if (bRelocate)
        {
            // One that steps up to the root or past it is read, and relocates nothing
            bValid = OutPath.IsEmpty() || IsValidPath(OutPath, true);
        }
        else
        {
            bValid = OutPath.Length() > 1 && !OutPath.Contains('{') && !OutPath.EndsWith(TEXT("]")) && IsValidPath(OutPath, Use != EUSDPathUse::Target);
        }

        return bValid || Fail(FString::Printf(TEXT("<%s> isn't a path that can be here"), *Written));
    }

    // A number: digits, a fraction and an exponent, or inf, -inf and nan
    bool ReadNumber(FUSDNumber& OutNumber)
    {
        SkipSpace();
        const char* Start = Cursor;
        OutNumber = FUSDNumber();
        OutNumber.bNegative = Peek() == '-';
        Cursor += OutNumber.bNegative ? 1 : 0;
        if (ConsumeWord("inf"))
        {
            OutNumber.Value = OutNumber.bNegative ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity();
            return true;
        }

        if (!OutNumber.bNegative && ConsumeWord("nan"))
        {
            OutNumber.Value = std::numeric_limits<double>::quiet_NaN();
            return true;
        }

        const char* Digits   = Cursor;
        const int32 NumWhole = SkipDigits();
        const bool  bPoint   = Peek() == '.';
        Cursor += bPoint ? 1 : 0;

        const int32 NumFraction = bPoint ? SkipDigits() : 0;
        const bool  bExponent   = Peek() == 'e' || Peek() == 'E';
        if (bExponent)
        {
            ++Cursor;
            Cursor += Peek() == '+' || Peek() == '-' ? 1 : 0;
        }

        if (NumWhole + NumFraction == 0 || (bExponent && SkipDigits() == 0) || IsIdentifierCharacter(Peek()) || Peek() == '.')
        {
            return Fail("expected a number");
        }

        // A whole number that 64 bits can't hold is still one, which only a double can be
        OutNumber.bWhole = !bPoint && !bExponent;
        OutNumber.bFits  = OutNumber.bWhole && std::from_chars(Digits, Cursor, OutNumber.Magnitude).ec == std::errc();
        if (OutNumber.bFits)
        {
            const double Value = static_cast<double>(OutNumber.Magnitude);
            OutNumber.Value = OutNumber.bNegative ? -Value : Value;
        }
        else
        {
            OutNumber.Value = ToDouble(std::string_view(Start, size_t(Cursor - Start)));
        }

        return true;
    }

    int32 SkipDigits()
    {
        const char* Start = Cursor;
        while (Cursor < End && *Cursor >= '0' && *Cursor <= '9')
        {
            ++Cursor;
        }

        return static_cast<int32>(Math::Min<int64>(Cursor - Start, std::numeric_limits<int32>::max() / 2));
    }

    // A number in an integer type: a whole one has to be in the type's range, and another is cut to a whole one that has to be
    template<typename IntType>
    bool AppendInteger(const FUSDNumber& Number, TArray<uint8>& OutData)
    {
        IntType Value = 0;
        bool    bFits = false;
        if (Number.bWhole)
        {
            const uint64 Limit = Number.bNegative ? uint64(0) - static_cast<uint64>(std::numeric_limits<IntType>::min()) : static_cast<uint64>(std::numeric_limits<IntType>::max());
            bFits = Number.bFits && Number.Magnitude <= Limit;
            Value = static_cast<IntType>(Number.bNegative ? uint64(0) - Number.Magnitude : Number.Magnitude);
        }
        else if (!Math::IsNaN(Number.Value))
        {
            const double Whole = std::trunc(Number.Value);
            bFits = Whole >= static_cast<double>(std::numeric_limits<IntType>::min()) && Whole < std::ldexp(1.0, std::numeric_limits<IntType>::digits);
            Value = bFits ? static_cast<IntType>(Whole) : IntType(0);
        }

        if (!bFits)
        {
            return Fail("a number doesn't fit in its type");
        }

        AppendBytes(OutData, Value);
        return true;
    }

    bool ConsumeWord(const char* Word)
    {
        const size_t Length = std::char_traits<char>::length(Word);
        if (size_t(End - Cursor) >= Length && std::string_view(Cursor, Length) == Word && (Cursor + Length >= End || !IsIdentifierCharacter(Cursor[Length])))
        {
            Cursor += Length;
            return true;
        }

        return false;
    }

    // One number in the component type: integers read whole so 64-bit values keep every digit
    bool AppendNumber(EUSDValueType Type, TArray<uint8>& OutData)
    {
        // Booleans may be written as words or strings, as Sdf_BoolFromString reads them: true, false, yes, no, 1 and 0 in any case
        if (Type == EUSDValueType::Bool)
        {
            SkipSpace();
            FString Word;
            bool    bWord = false;
            if (Peek() == '"' || Peek() == '\'')
            {
                if (!ReadString(Word))
                {
                    return false;
                }

                bWord = true;
            }
            else if (IsWordAhead())
            {
                Word  = ToString(ReadIdentifier(false));
                bWord = true;
            }

            if (bWord)
            {
                const FString Lower = Word.ToLower();
                if (Lower == TEXT("true") || Lower == TEXT("yes") || Lower == TEXT("1") || Lower == TEXT("false") || Lower == TEXT("no") || Lower == TEXT("0"))
                {
                    OutData.Add(Lower == TEXT("true") || Lower == TEXT("yes") || Lower == TEXT("1") ? 1 : 0);
                    return true;
                }

                return Fail("expected a bool");
            }
        }

        FUSDNumber Number;
        if (!ReadNumber(Number))
        {
            return false;
        }

        switch (GetComponentType(Type))
        {
            case EUSDValueType::Bool:     OutData.Add(Math::IsNaN(Number.Value) || Number.Value != 0.0 ? 1 : 0); return true;
            case EUSDValueType::UChar:    return AppendInteger<uint8>(Number, OutData);
            case EUSDValueType::Int:      return AppendInteger<int32>(Number, OutData);
            case EUSDValueType::UInt:     return AppendInteger<uint32>(Number, OutData);
            case EUSDValueType::Int64:    return AppendInteger<int64>(Number, OutData);
            case EUSDValueType::UInt64:   return AppendInteger<uint64>(Number, OutData);
            case EUSDValueType::Half:     AppendBytes(OutData, FFloat16(static_cast<float>(Number.Value)).Encoded); return true;
            case EUSDValueType::Float:    AppendBytes(OutData, static_cast<float>(Number.Value)); return true;
            case EUSDValueType::Double:
            case EUSDValueType::TimeCode: AppendBytes(OutData, Number.Value); return true;
            default:                      return Fail("a value of this type isn't a number");
        }
    }

    // One element of a typed value: a number, a tuple of them, rows of a matrix, a quaternion written real first, or text
    bool ParseElement(EUSDValueType Type, FUSDValue& InOutValue, int32 Depth)
    {
        if (Depth > MAX_DEPTH)
        {
            return Fail("values nest too deeply");
        }

        switch (Type)
        {
            case EUSDValueType::String:
            case EUSDValueType::Token:
            case EUSDValueType::PathExpression:
            {
                FString Text;
                SkipSpace();
                if (Type == EUSDValueType::Token && IsIdentifierStart(Peek()))
                {
                    Text = ToString(ReadIdentifier(true));
                }
                else if (!ReadString(Text))
                {
                    return false;
                }

                InOutValue.Strings.Add(::Move(Text));
                return true;
            }

            case EUSDValueType::AssetPath:
            {
                FString Path;
                if (!ReadAssetPath(Path))
                {
                    return false;
                }

                InOutValue.Strings.Add(::Move(Path));
                return true;
            }

            case EUSDValueType::Path:
            {
                FString Path;
                if (!ReadPath(EUSDPathUse::Value, Path))
                {
                    return false;
                }

                InOutValue.Strings.Add(::Move(Path));
                return true;
            }

            case EUSDValueType::Matrix2d:
            case EUSDValueType::Matrix3d:
            case EUSDValueType::Matrix4d:
            {
                const int32 Rows = Type == EUSDValueType::Matrix2d ? 2 : (Type == EUSDValueType::Matrix3d ? 3 : 4);
                if (!Expect('(', "expected a matrix"))
                {
                    return false;
                }

                for (int32 Row = 0; Row < Rows; ++Row)
                {
                    if (!Expect('(', "expected a matrix row"))
                    {
                        return false;
                    }

                    for (int32 Column = 0; Column < Rows; ++Column)
                    {
                        if ((Column > 0 && !Expect(',', "expected a comma between matrix values")) || !AppendNumber(EUSDValueType::Double, InOutValue.Data))
                        {
                            return false;
                        }
                    }

                    Consume(',');
                    if (!Expect(')', "a matrix row isn't closed") || (Row + 1 < Rows && !Expect(',', "expected a comma between matrix rows")))
                    {
                        return false;
                    }
                }

                Consume(',');
                return Expect(')', "a matrix isn't closed");
            }

            case EUSDValueType::Quatd:
            case EUSDValueType::Quatf:
            case EUSDValueType::Quath:
            {
                // Written real first, stored imaginary first as Gf holds them
                TArray<uint8> Parts;
                if (!Expect('(', "expected a quaternion"))
                {
                    return false;
                }

                for (int32 Part = 0; Part < 4; ++Part)
                {
                    if ((Part > 0 && !Expect(',', "expected a comma between quaternion values")) || !AppendNumber(GetComponentType(Type), Parts))
                    {
                        return false;
                    }
                }

                Consume(',');
                if (!Expect(')', "a quaternion isn't closed"))
                {
                    return false;
                }

                const int32 Size = USD::GetComponentSize(Type);
                InOutValue.Data.Append(Parts.Data() + Size, Size * 3);
                InOutValue.Data.Append(Parts.Data(), Size);
                return true;
            }

            default:
            {
                const int32 Components = USD::GetNumComponents(Type);
                if (Components <= 1)
                {
                    return AppendNumber(Type, InOutValue.Data);
                }

                if (!Expect('(', "expected a tuple"))
                {
                    return false;
                }

                for (int32 Component = 0; Component < Components; ++Component)
                {
                    if ((Component > 0 && !Expect(',', "expected a comma between tuple values")) || !AppendNumber(GetComponentType(Type), InOutValue.Data))
                    {
                        return false;
                    }
                }

                Consume(',');
                return Expect(')', "a tuple isn't closed");
            }
        }
    }

    // A value of a known type: None as a value block, AnimationBlock, an array edit, a list for an array, or one element
    bool ParseTypedValue(const FUSDTypeName& TypeName, FUSDValue& OutValue, int32 Depth)
    {
        SkipSpace();
        if (ConsumeKeyword("None"))
        {
            OutValue = MakeValue(EUSDValueType::ValueBlock);
            return true;
        }

        if (ConsumeKeyword("AnimationBlock"))
        {
            OutValue = MakeValue(EUSDValueType::AnimationBlock);
            return true;
        }

        if (TypeName.Type == EUSDValueType::Invalid)
        {
            return Fail("an opaque or group attribute has no value but None");
        }

        // OpenUSD keeps a type it doesn't know and its values as they're written; what they are is told from the text here
        if (TypeName.Type == EUSDValueType::UnregisteredValue)
        {
            return ParseUntypedValue(OutValue, Depth + 1);
        }

        if (TypeName.bArray && PeekIdentifier() == "edit")
        {
            return ParseArrayEdit(TypeName, OutValue, Depth);
        }

        OutValue = MakeValue(TypeName.Type, TypeName.bArray);
        if (!TypeName.bArray)
        {
            return ParseElement(TypeName.Type, OutValue, Depth + 1);
        }

        if (!Expect('[', "expected a list"))
        {
            return false;
        }

        while (!Consume(']'))
        {
            if (AtEnd() || !ParseElement(TypeName.Type, OutValue, Depth + 1))
            {
                return Fail("a list isn't closed");
            }

            if (OutValue.Data.Size() > MAX_VALUE_BYTES)
            {
                return Fail("a list holds more than the 2 GB a value can");
            }

            if (!ReadSeparator(']', "expected , between a list's values"))
            {
                return false;
            }
        }

        return true;
    }

    // An array edit, edit [ ... ]: instructions separated by semicolons or newlines, each kept as a token naming it with its operands
    bool ParseArrayEdit(const FUSDTypeName& TypeName, FUSDValue& OutValue, int32 Depth)
    {
        ConsumeKeyword("edit");
        OutValue = MakeValue(EUSDValueType::ArrayEdit);
        TArray<FUSDValue>& Instructions = GetChildren(OutValue);
        if (!Expect('[', "expected an array edit's instructions"))
        {
            return false;
        }

        while (true)
        {
            while (Consume(';'))
            {
            }

            if (Consume(']'))
            {
                return true;
            }

            if (AtEnd())
            {
                return Fail("an array edit isn't closed");
            }

            const std::string_view Operation = ReadIdentifier(false);
            FUSDValue Instruction = MakeValue(EUSDValueType::Token);
            Instruction.Strings.Add(ToString(Operation));
            TArray<FUSDValue>& Operands = GetChildren(Instruction);

            bool bRead = false;
            if (Operation == "prepend" || Operation == "append")
            {
                Instruction.Strings[0] = FString(TEXT("insert"));
                bRead = ParseEditOperand(TypeName, Operands, Depth);
                Operands.Add(MakeIndex(Operation == "prepend" ? 0 : ARRAY_EDIT_END_INDEX));
            }
            else if (Operation == "write" || Operation == "insert")
            {
                bRead = ParseEditOperand(TypeName, Operands, Depth) && ConsumeKeyword(Operation == "write" ? "to" : "at") && ParseEditIndex(Operands);
            }
            else if (Operation == "erase")
            {
                bRead = ParseEditIndex(Operands);
            }
            else if (Operation == "minsize" || Operation == "resize" || Operation == "maxsize")
            {
                FUSDValue Size = MakeValue(EUSDValueType::Int64);
                bRead = AppendNumber(EUSDValueType::Int64, Size.Data);
                Operands.Add(::Move(Size));
                if (bRead && Operation != "maxsize" && ConsumeKeyword("fill"))
                {
                    FUSDValue Fill = MakeValue(TypeName.Type);
                    bRead = ParseElement(TypeName.Type, Fill, Depth + 1);
                    Operands.Add(::Move(Fill));
                }
            }

            if (!bRead)
            {
                return Fail("expected an array edit instruction: prepend, append, write, insert, erase, minsize, resize or maxsize");
            }

            Instructions.Add(::Move(Instruction));
        }
    }

    // An index, [n], kept as an Int64 array of one so it isn't taken for a literal
    bool ParseEditIndex(TArray<FUSDValue>& OutOperands)
    {
        FUSDValue Index = MakeValue(EUSDValueType::Int64, true);
        if (!Expect('[', "expected an index") || !AppendNumber(EUSDValueType::Int64, Index.Data) || !Expect(']', "an index isn't closed"))
        {
            return false;
        }

        OutOperands.Add(::Move(Index));
        return true;
    }

    // An element literal of the array's type, or an index into the array
    bool ParseEditOperand(const FUSDTypeName& TypeName, TArray<FUSDValue>& OutOperands, int32 Depth)
    {
        SkipSpace();
        if (Peek() == '[')
        {
            return ParseEditIndex(OutOperands);
        }

        FUSDValue Literal = MakeValue(TypeName.Type);
        if (!ParseElement(TypeName.Type, Literal, Depth + 1))
        {
            return false;
        }

        OutOperands.Add(::Move(Literal));
        return true;
    }

    // A value whose type the text alone gives, for metadata Sdf doesn't register: numbers as doubles, words as tokens, strings, asset paths,
    // and tuples and lists of them
    bool ParseUntypedValue(FUSDValue& OutValue, int32 Depth)
    {
        if (Depth > MAX_DEPTH)
        {
            return Fail("values nest too deeply");
        }

        SkipSpace();
        const char Character = Peek();
        if (Character == '"' || Character == '\'')
        {
            OutValue = MakeValue(EUSDValueType::String);
            return ParseElement(EUSDValueType::String, OutValue, Depth);
        }

        if (Character == '@')
        {
            OutValue = MakeValue(EUSDValueType::AssetPath);
            return ParseElement(EUSDValueType::AssetPath, OutValue, Depth);
        }

        if (Character == '<')
        {
            OutValue = MakeValue(EUSDValueType::Path);
            return ParseElement(EUSDValueType::Path, OutValue, Depth);
        }

        if (Character == '{')
        {
            return ParseDictionary(OutValue, Depth + 1);
        }

        if (Character == '(' || Character == '[')
        {
            ++Cursor;
            OutValue = MakeValue(EUSDValueType::Value, true);
            TArray<FUSDValue>& Items = GetChildren(OutValue);
            const char Close = Character == '(' ? ')' : ']';
            while (!Consume(Close))
            {
                FUSDValue Item;
                if (AtEnd() || !ParseUntypedValue(Item, Depth + 1))
                {
                    return Fail("a tuple or list isn't closed");
                }

                Items.Add(::Move(Item));
                Consume(',');
            }

            return true;
        }

        if (IsWordAhead())
        {
            OutValue = MakeValue(EUSDValueType::Token);
            OutValue.Strings.Add(ToString(ReadIdentifier(true)));
            return true;
        }

        OutValue = MakeValue(EUSDValueType::Double);
        return AppendNumber(EUSDValueType::Double, OutValue.Data);
    }

    // A type name such as float3, token[] or a role name, and whether it's an array. An attribute can have a type that isn't known
    bool ParseTypeName(FUSDTypeName& OutType, std::string_view& OutText, bool bAllowUnknown)
    {
        OutText      = ReadIdentifier(false);
        OutType.Type = EUSDValueType::UnregisteredValue;
        bool bFound = false;
        for (const FUSDNamedType& Named : TYPE_NAMES)
        {
            if (OutText == Named.Name)
            {
                OutType.Type = Named.Type;
                bFound       = true;
                break;
            }
        }

        if (!bFound && (!bAllowUnknown || OutText.empty()))
        {
            return Fail("unknown value type name");
        }

        SkipSpace();
        OutType.bArray = false;
        if (Peek() == '[')
        {
            const char* Saved = Cursor;
            ++Cursor;
            if (Consume(']'))
            {
                OutType.bArray = true;
            }
            else
            {
                Cursor = Saved;
            }
        }

        return true;
    }

    // A dictionary: entries of a type name, a key and a value, or dictionary, a key and a nested dictionary
    bool ParseDictionary(FUSDValue& OutValue, int32 Depth)
    {
        if (Depth > MAX_DEPTH)
        {
            return Fail("dictionaries nest too deeply");
        }

        OutValue = MakeValue(EUSDValueType::Dictionary);
        TArray<FUSDValue>& Values = GetChildren(OutValue);
        if (!Expect('{', "expected a dictionary"))
        {
            return false;
        }

        while (true)
        {
            SkipSeparators();
            if (Consume('}'))
            {
                return true;
            }

            if (AtEnd())
            {
                return Fail("a dictionary isn't closed");
            }

            FUSDValue Value;
            FString   Key;
            if (ConsumeKeyword("dictionary"))
            {
                if (!ReadDictionaryKey(Key) || !Expect('=', "expected = after a dictionary key") || !ParseDictionary(Value, Depth + 1))
                {
                    return false;
                }
            }
            else
            {
                FUSDTypeName     TypeName;
                std::string_view TypeText;
                if (!ParseTypeName(TypeName, TypeText, false) || !ReadDictionaryKey(Key) || !Expect('=', "expected = after a dictionary key") ||
                    !ParseTypedValue(TypeName, Value, Depth + 1))
                {
                    return false;
                }
            }

            // A key given again replaces its value, as a map does
            int32 Existing = OutValue.Strings.Find(Key);
            if (Existing >= 0)
            {
                Values[Existing] = ::Move(Value);
            }
            else
            {
                OutValue.Strings.Add(::Move(Key));
                Values.Add(::Move(Value));
            }
        }
    }

    bool ReadDictionaryKey(FString& OutKey)
    {
        SkipSpace();
        if (Peek() == '"' || Peek() == '\'')
        {
            return ReadString(OutKey);
        }

        const std::string_view Word = ReadIdentifier(false);
        if (Word.empty())
        {
            return Fail("expected a dictionary key");
        }

        OutKey = ToString(Word);
        return true;
    }

    // A time sample map: times and their values, None blocking a sample
    bool ParseTimeSamples(const FUSDTypeName& TypeName, FUSDValue& OutValue)
    {
        OutValue = MakeValue(EUSDValueType::TimeSamples);
        TArray<FUSDValue>& Values = GetChildren(OutValue);
        if (!Expect('{', "expected a time sample map"))
        {
            return false;
        }

        TArray<double> Times;
        while (!Consume('}'))
        {
            TArray<uint8> Time;
            if (AtEnd() || !AppendNumber(EUSDValueType::Double, Time) || !Expect(':', "expected : after a sample's time"))
            {
                return Fail("a time sample map isn't closed");
            }

            FUSDValue Sample;
            if (!ParseTypedValue(TypeName, Sample, 1))
            {
                return false;
            }

            double SampleTime = 0.0;
            Memory::Memcpy(&SampleTime, Time.Data(), sizeof(double));
            if (Math::IsNaN(SampleTime))
            {
                return Fail("a sample's time isn't a number");
            }

            Times.Add(SampleTime);
            Values.Add(::Move(Sample));
            if (!ReadSeparator('}', "expected , between time samples"))
            {
                return false;
            }
        }

        SortByTime(Times, Values);
        OutValue.Data.Resize(Times.Size() * static_cast<int32>(sizeof(double)));
        Memory::Memcpy(OutValue.Data.Data(), Times.Data(), OutValue.Data.Size());
        return true;
    }

    bool ReadDoubleValue(double& OutValue)
    {
        FUSDNumber Number;
        if (!ReadNumber(Number))
        {
            return false;
        }

        OutValue = Number.Value;
        return true;
    }

    // Spaces and comments up to the end of the line, which separates a knot's parameters as a semicolon does
    void SkipInlineSpace()
    {
        while (Cursor < End && (*Cursor == ' ' || *Cursor == '\t' || *Cursor == '\r' || (*Cursor == '/' && Peek(1) == '*')))
        {
            if (*Cursor == '/')
            {
                Cursor += 2;
                while (Cursor < End && !(*Cursor == '*' && Peek(1) == '/'))
                {
                    Line += *Cursor == '\n' ? 1 : 0;
                    ++Cursor;
                }

                Cursor = Cursor + 2 < End ? Cursor + 2 : End;
                continue;
            }

            ++Cursor;
        }
    }

    // A spline, in OpenUSD's own model: its curve type, extrapolations, inner loops and knots
    bool ParseSpline(const FUSDTypeName& TypeName, FUSDValue& OutValue)
    {
        const FString ValueType = GetSplineValueType(TypeName);
        if (ValueType.IsEmpty())
        {
            return Fail("only a double, float, half or timecode attribute can have a spline");
        }

        OutValue = MakeSpline(ValueType);
        if (!Expect('{', "expected a spline"))
        {
            return false;
        }

        while (!Consume('}'))
        {
            if (AtEnd())
            {
                return Fail("a spline isn't closed");
            }

            if (!ParseSplineItem(ValueType, OutValue))
            {
                return false;
            }

            if (!Consume(','))
            {
                if (!Expect('}', "expected , or } after a spline item"))
                {
                    return false;
                }

                break;
            }
        }

        SortKnots(OutValue);
        return true;
    }

    bool ParseSplineItem(const FString& ValueType, FUSDValue& Spline)
    {
        const std::string_view Word = PeekIdentifier();
        if (Word == "bezier" || Word == "hermite")
        {
            ReadIdentifier(false);
            Spline.Strings[static_cast<int32>(EUSDSplineText::CurveType)] = ToString(Word);
            return true;
        }

        if (Word == "pre" || Word == "post")
        {
            ReadIdentifier(false);
            return Expect(':', "expected : after pre or post") && ParseSplineExtrapolation(Spline, Word == "pre");
        }

        if (Word == "loop")
        {
            ReadIdentifier(false);
            double Numbers[5] = {};
            if (!Expect(':', "expected : after loop") || !Expect('(', "expected a spline's loop parameters"))
            {
                return false;
            }

            for (int32 Index = 0; Index < 5; ++Index)
            {
                if ((Index > 0 && !Expect(',', "expected , between loop parameters")) || !ReadDoubleValue(Numbers[Index]))
                {
                    return false;
                }
            }

            if (!Expect(')', "a spline's loop parameters aren't closed"))
            {
                return false;
            }

            if (std::trunc(Numbers[2]) != Numbers[2] || std::trunc(Numbers[3]) != Numbers[3])
            {
                return Fail("a spline's loop counts are whole numbers");
            }

            SetSplineNumber(Spline, static_cast<int32>(EUSDSplineNumber::HasInnerLoops), 1.0);
            for (int32 Index = 0; Index < 5; ++Index)
            {
                SetSplineNumber(Spline, static_cast<int32>(EUSDSplineNumber::ProtoStart) + Index, Numbers[Index]);
            }

            return true;
        }

        return ParseSplineKnot(ValueType, Spline);
    }

    bool ParseSplineExtrapolation(FUSDValue& Spline, bool bPre)
    {
        const std::string_view Mode = ReadIdentifier(false);
        FString Name = ToString(Mode);
        if (Mode == "sloped")
        {
            double Slope = 0.0;
            if (!Expect('(', "expected a sloped extrapolation's slope") || !ReadDoubleValue(Slope) || !Expect(')', "a slope isn't closed"))
            {
                return false;
            }

            SetSplineNumber(Spline, static_cast<int32>(bPre ? EUSDSplineNumber::PreSlope : EUSDSplineNumber::PostSlope), Slope);
        }
        else if (Mode == "loop")
        {
            const std::string_view Kind = ReadIdentifier(false);
            if (Kind != "repeat" && Kind != "reset" && Kind != "oscillate")
            {
                return Fail("a looping extrapolation is repeat, reset or oscillate");
            }

            Name = FString(Kind == "repeat" ? TEXT("loopRepeat") : (Kind == "reset" ? TEXT("loopReset") : TEXT("loopOscillate")));
            if (Consume('('))
            {
                double Boundary = 0.0;
                if (!ReadDoubleValue(Boundary) || !Expect(')', "a loop boundary isn't closed"))
                {
                    return false;
                }

                SetSplineNumber(Spline, static_cast<int32>(bPre ? EUSDSplineNumber::PreLoopBoundary : EUSDSplineNumber::PostLoopBoundary), Boundary);
            }
        }
        else if (Mode != "none" && Mode != "held" && Mode != "linear")
        {
            return Fail("an extrapolation is none, held, linear, sloped or loop");
        }

        Spline.Strings[static_cast<int32>(bPre ? EUSDSplineText::PreExtrapolation : EUSDSplineText::PostExtrapolation)] = Name;
        return true;
    }

    // A knot: its time, a value with an optional value before it, and parameters after semicolons or newlines
    bool ParseSplineKnot(const FString& ValueType, FUSDValue& Spline)
    {
        double Time  = 0.0;
        double First = 0.0;
        if (!ReadDoubleValue(Time))
        {
            return Fail("expected a spline item: bezier, hermite, pre, post, loop or a knot");
        }

        if (Math::IsNaN(Time))
        {
            return Fail("a knot's time isn't a number");
        }

        if (!Expect(':', "expected : after a knot's time") || !ReadDoubleValue(First))
        {
            return false;
        }

        FUSDValue Knot = MakeKnot(Time);
        double Value = First;
        if (Consume('&'))
        {
            if (!ReadDoubleValue(Value))
            {
                return false;
            }

            SetSplineNumber(Knot, static_cast<int32>(EUSDKnotNumber::DualValued), 1.0);
            SetSplineNumber(Knot, static_cast<int32>(EUSDKnotNumber::PreValue), RoundSplineValue(ValueType, First));
        }

        SetSplineNumber(Knot, static_cast<int32>(EUSDKnotNumber::Value), RoundSplineValue(ValueType, Value));
        while (true)
        {
            SkipInlineSpace();
            if (Peek() != ';' && Peek() != '\n')
            {
                break;
            }

            ++Cursor;
            Line += Cursor[-1] == '\n' ? 1 : 0;
            SkipSpace();
            const std::string_view Word = PeekIdentifier();
            if (Word == "pre" || Word == "post")
            {
                ReadIdentifier(false);
                if (!ParseKnotTangent(ValueType, Knot, Word == "pre"))
                {
                    return false;
                }
            }
            else if (Peek() == '{')
            {
                FUSDValue CustomData;
                if (!ParseDictionary(CustomData, 1))
                {
                    return false;
                }

                TArray<FUSDValue>& KnotData = GetChildren(Knot);
                KnotData.Clear();
                KnotData.Add(::Move(CustomData));
            }
            else
            {
                break;
            }
        }

        GetChildren(Spline).Add(::Move(Knot));
        return true;
    }

    // A knot's pre tangent, or its post interpolation with an optional tangent: (width, slope, algorithm), (width, slope), (slope, algorithm)
    // or (slope)
    bool ParseKnotTangent(const FString& ValueType, FUSDValue& Knot, bool bPre)
    {
        if (!bPre)
        {
            const std::string_view Interpolation = ReadIdentifier(false);
            if (Interpolation != "none" && Interpolation != "held" && Interpolation != "linear" && Interpolation != "curve")
            {
                return Fail("an interpolation is none, held, linear or curve");
            }

            Knot.Strings[static_cast<int32>(EUSDKnotText::NextInterpolation)] = ToString(Interpolation);
            SkipInlineSpace();
            if (Peek() != '(')
            {
                return true;
            }
        }

        if (!Expect('(', "expected a tangent"))
        {
            return false;
        }

        double Numbers[2] = {};
        int32  NumNumbers = 0;
        FString Algorithm(TEXT("none"));
        while (true)
        {
            SkipSpace();
            if (IsWordAhead())
            {
                const std::string_view Word = ReadIdentifier(false);
                if (Word != "custom" && Word != "autoEase" && Word != "none")
                {
                    return Fail("a tangent's algorithm is custom or autoEase");
                }

                Algorithm = ToString(Word);
            }
            else if (NumNumbers == 2 || !ReadDoubleValue(Numbers[NumNumbers++]))
            {
                return Fail("a tangent is (width, slope, algorithm), (width, slope), (slope, algorithm) or (slope)");
            }

            if (Consume(')'))
            {
                break;
            }

            if (!Expect(',', "expected , between a tangent's numbers"))
            {
                return false;
            }
        }

        if (NumNumbers == 0)
        {
            return Fail("a tangent has a slope");
        }

        const double Width = NumNumbers == 2 ? Numbers[0] : 0.0;
        const double Slope = RoundSplineValue(ValueType, Numbers[NumNumbers - 1]);
        SetSplineNumber(Knot, static_cast<int32>(bPre ? EUSDKnotNumber::PreTanWidth : EUSDKnotNumber::PostTanWidth), Width);
        SetSplineNumber(Knot, static_cast<int32>(bPre ? EUSDKnotNumber::PreTanSlope : EUSDKnotNumber::PostTanSlope), Slope);
        Knot.Strings[static_cast<int32>(bPre ? EUSDKnotText::PreTanAlgorithm : EUSDKnotText::PostTanAlgorithm)] = Algorithm;
        return true;
    }

    int32 FindOrAddSpec(const FString& Path, EUSDSpecType Type, bool& bOutAdded)
    {
        if (const int32* Existing = Layer.SpecIndices.Find(Path))
        {
            bOutAdded = false;
            return *Existing;
        }

        bOutAdded = true;
        const int32 Index = Layer.Specs.Size();
        FUSDSpec&   Spec  = Layer.Specs.Emplace();
        Spec.Path = Path;
        Spec.Type = Type;
        Layer.SpecIndices.Add(Path, Index);
        return Index;
    }

    FUSDValue& SetField(int32 SpecIndex, const FString& Name, FUSDValue&& Value)
    {
        TArray<FUSDField>& Fields = Layer.Specs[SpecIndex].Fields;
        for (FUSDField& Field : Fields)
        {
            if (Field.Name == Name)
            {
                Field.Value = ::Move(Value);
                return Field.Value;
            }
        }

        FUSDField& Field = Fields.Emplace();
        Field.Name  = Name;
        Field.Value = ::Move(Value);
        return Field.Value;
    }

    FUSDValue* FindField(int32 SpecIndex, const FString& Name)
    {
        for (FUSDField& Field : Layer.Specs[SpecIndex].Fields)
        {
            if (Field.Name == Name)
            {
                return &Field.Value;
            }
        }

        return nullptr;
    }

    // The name of a spec just added appended to one of its owner's token lists: its children, properties, variant sets or variants
    void AppendName(int32 SpecIndex, const CHAR_T* FieldName, const FString& Name)
    {
        FUSDValue* List = FindField(SpecIndex, FString(FieldName));
        if (!List)
        {
            List = &SetField(SpecIndex, FString(FieldName), MakeValue(EUSDValueType::TokenVector));
        }

        List->Strings.Add(Name);
    }

    // A metadata value of a registered field's type, or one the text gives
    bool ParseFieldValue(std::string_view Name, FUSDValue& OutValue)
    {
        const EUSDValueType Type = GetMetadataType(ToString(Name));
        SkipSpace();
        if (Type == EUSDValueType::Dictionary || (Type == EUSDValueType::Invalid && Peek() == '{'))
        {
            if (ConsumeKeyword("None"))
            {
                OutValue = MakeValue(EUSDValueType::ValueBlock);
                return true;
            }

            return ParseDictionary(OutValue, 1);
        }

        if (Type == EUSDValueType::TokenVector || Type == EUSDValueType::StringVector)
        {
            FUSDTypeName List;
            List.Type   = Type == EUSDValueType::TokenVector ? EUSDValueType::Token : EUSDValueType::String;
            List.bArray = true;
            if (!ParseTypedValue(List, OutValue, 1))
            {
                return false;
            }

            OutValue.Type   = Type;
            OutValue.bArray = false;
            return true;
        }

        if (Type == EUSDValueType::Invalid || GetListOpItemType(Type) != EUSDValueType::Invalid)
        {
            return ParseUntypedValue(OutValue, 1);
        }

        FUSDTypeName Single;
        Single.Type = Type;
        return ParseTypedValue(Single, OutValue, 1);
    }

    // A list op's items in a field: None for an empty list, one item, or a list of them
    bool ParseListOpItems(EUSDValueType ItemType, FUSDValue& InOutItems, bool bAllowSingle, EUSDPathUse PathUse)
    {
        SkipSpace();
        if (ConsumeKeyword("None"))
        {
            return true;
        }

        const bool bList = Peek() == '[';
        if (!bList && !bAllowSingle)
        {
            return Fail("expected a list");
        }

        if (bList)
        {
            ++Cursor;
        }

        while (true)
        {
            if (bList && Consume(']'))
            {
                return true;
            }

            if (AtEnd())
            {
                return Fail("a list isn't closed");
            }

            if (!ParseListOpItem(ItemType, InOutItems, PathUse))
            {
                return false;
            }

            if (InOutItems.Data.Size() > MAX_VALUE_BYTES)
            {
                return Fail("a list holds more than the 2 GB a value can");
            }

            if (!bList)
            {
                return true;
            }

            Consume(',');
        }
    }

    bool ParseListOpItem(EUSDValueType ItemType, FUSDValue& InOutItems, EUSDPathUse PathUse)
    {
        switch (ItemType)
        {
            case EUSDValueType::Reference:
            case EUSDValueType::Payload:
                return ParseReference(ItemType, InOutItems);

            case EUSDValueType::Path:
            {
                FString Path;
                if (!ReadPath(PathUse, Path))
                {
                    return false;
                }

                InOutItems.Strings.Add(::Move(Path));
                return true;
            }

            case EUSDValueType::Token:
            case EUSDValueType::String:
                return ParseElement(ItemType, InOutItems, 1);

            case EUSDValueType::Int:
            case EUSDValueType::Int64:
            case EUSDValueType::UInt:
            case EUSDValueType::UInt64:
                return AppendNumber(ItemType, InOutItems.Data);

            default:
            {
                FUSDValue Item;
                if (!ParseUntypedValue(Item, 1))
                {
                    return false;
                }

                GetChildren(InOutItems).Add(::Move(Item));
                return true;
            }
        }
    }

    // A reference or payload: an asset path and a prim path, or a prim path alone for one inside the layer, then its layer offset and, for
    // a reference, custom data
    bool ParseReference(EUSDValueType Type, FUSDValue& InOutItems)
    {
        FUSDValue Item = MakeValue(Type);
        FString   Asset;
        SkipSpace();
        const bool bAsset = Peek() == '@';
        if (bAsset && !ReadAssetPath(Asset))
        {
            return false;
        }

        SkipSpace();
        FString    Prim;
        const bool bPrim = Peek() == '<';
        if (bPrim && !ReadPath(EUSDPathUse::Reference, Prim))
        {
            return false;
        }

        if (bAsset ? Asset.IsEmpty() : !bPrim)
        {
            return Fail("a reference or payload names an asset, or a prim in its own layer");
        }

        Item.Strings.Add(::Move(Asset));
        Item.Strings.Add(::Move(Prim));
        double Offset = 0.0;
        double Scale  = 1.0;
        FUSDValue CustomData = MakeValue(EUSDValueType::Dictionary);
        GetChildren(CustomData);
        SkipSpace();
        if (Peek() == '(')
        {
            ++Cursor;
            while (true)
            {
                SkipSeparators();
                if (Consume(')'))
                {
                    break;
                }

                const std::string_view Key = PeekIdentifier();
                if (Key == "offset" || Key == "scale")
                {
                    ReadIdentifier(false);
                    const bool    bOffset = Key == "offset";
                    TArray<uint8> Number;
                    if (!Expect('=', "expected = after offset or scale") || !AppendNumber(EUSDValueType::Double, Number))
                    {
                        return false;
                    }

                    Memory::Memcpy(bOffset ? &Offset : &Scale, Number.Data(), sizeof(double));
                }
                else if (Type == EUSDValueType::Reference && ConsumeKeyword("customData"))
                {
                    if (!Expect('=', "expected = after customData") || !ParseDictionary(CustomData, 1))
                    {
                        return false;
                    }
                }
                else
                {
                    return Fail("expected offset, scale or customData");
                }
            }
        }

        AppendBytes(Item.Data, Offset);
        AppendBytes(Item.Data, Scale);
        if (Type == EUSDValueType::Reference)
        {
            GetChildren(Item).Add(::Move(CustomData));
        }

        GetChildren(InOutItems).Add(::Move(Item));
        return true;
    }

    // A list op field's edit: the list op made or found, and the part the keyword writes filled from the text
    bool ParseListOpField(int32 SpecIndex, const FString& FieldName, EUSDValueType ListOpType, EUSDListOpPart Part, bool bAllowSingle, EUSDPathUse PathUse = EUSDPathUse::Value)
    {
        FUSDValue* ListOp = FindField(SpecIndex, FieldName);
        if (!ListOp || ListOp->Type != ListOpType)
        {
            ListOp = &SetField(SpecIndex, FieldName, MakeListOp(ListOpType));
        }

        // An explicit list replaces every edit before it
        if (Part == EUSDListOpPart::Explicit)
        {
            *ListOp = MakeListOp(ListOpType);
            ListOp->Data[0] = 1;
        }

        FUSDValue& Items = (*ListOp->Children)[static_cast<int32>(Part)];
        Items = MakeValue(GetListOpItemType(ListOpType), true);
        return ParseListOpItems(GetListOpItemType(ListOpType), Items, bAllowSingle, PathUse);
    }

    // A list op metadata item for a field Sdf doesn't type as a list op: its items' type from the first of them
    EUSDValueType GuessListOpType(std::string_view Name)
    {
        const EUSDValueType Registered = GetMetadataType(ToString(Name));
        if (GetListOpItemType(Registered) != EUSDValueType::Invalid)
        {
            return Registered;
        }

        SkipSpace();
        const char* Saved = Cursor;
        if (Peek() == '[')
        {
            ++Cursor;
            SkipSpace();
        }

        const char First = Peek();
        Cursor = Saved;
        if (First == '<')
        {
            return EUSDValueType::PathListOp;
        }

        if (First == '"' || First == '\'')
        {
            return EUSDValueType::StringListOp;
        }

        return First == '-' || (First >= '0' && First <= '9') ? EUSDValueType::Int64ListOp : EUSDValueType::TokenListOp;
    }

    // A NameList: a string or a list of them, as a token or string vector
    bool ParseNameList(FUSDValue& OutValue, EUSDValueType Type)
    {
        OutValue = MakeValue(Type);
        SkipSpace();
        if (Peek() != '[')
        {
            return ParseElement(EUSDValueType::String, OutValue, 1);
        }

        ++Cursor;
        while (!Consume(']'))
        {
            if (AtEnd() || !ParseElement(EUSDValueType::String, OutValue, 1))
            {
                return Fail("a name list isn't closed");
            }

            Consume(',');
        }

        return true;
    }

    // One metadata item in a block, the kinds a layer, prim, attribute or relationship takes
    bool ParseMetadataItem(int32 SpecIndex, EUSDSpecType Owner)
    {
        SkipSpace();
        if (Peek() == '"' || Peek() == '\'')
        {
            FString Comment;
            if (!ReadString(Comment))
            {
                return false;
            }

            SetField(SpecIndex, FString(TEXT("comment")), MakeText(EUSDValueType::String, Comment));
            return true;
        }

        std::string_view Name = ReadIdentifier(false);
        if (Name.empty())
        {
            return Fail("expected a metadata name");
        }

        EUSDListOpPart Part  = EUSDListOpPart::Explicit;
        const bool     bEdit = GetListOpPart(Name, Part);
        if (bEdit)
        {
            Name = ReadIdentifier(false);
        }

        const bool          bPrim      = Owner == EUSDSpecType::Prim || Owner == EUSDSpecType::Variant;
        const bool          bLayer     = Owner == EUSDSpecType::PseudoRoot;
        const EUSDValueType Registered = GetMetadataType(ToString(Name));
        const bool          bListField = GetListOpItemType(Registered) != EUSDValueType::Invalid;
        if (IsOneOf(Name, STATEMENT_FIELDS) || (Name == "subLayerOffsets" && bLayer) || (Name == "subLayers" && !bLayer) || (!bPrim && IsOneOf(Name, PRIM_FIELDS)) ||
            (Name == "relocates" && Owner != EUSDSpecType::Prim && !bLayer) || (bEdit && ((Registered != EUSDValueType::Invalid && !bListField) || IsOneOf(Name, SINGLE_FIELDS))))
        {
            return Fail(ToString(Name) + TEXT(" can't be set by this metadata"));
        }

        // A list op edit: references, payloads, inherits, specializes, variant sets, or any list op field
        if (bEdit)
        {
            return Expect('=', "expected = after a list op's field") && ParseListOpMetadata(SpecIndex, Name, Part);
        }

        if (!Expect('=', "expected = after a metadata name"))
        {
            return false;
        }

        if (Name == "doc")
        {
            FString Documentation;
            if (!ReadString(Documentation))
            {
                return false;
            }

            SetField(SpecIndex, FString(TEXT("documentation")), MakeText(EUSDValueType::String, Documentation));
            return true;
        }

        // A list op field set without a keyword is an explicit list
        if (Name == "references" || Name == "payload" || Name == "inherits" || Name == "specializes" || Name == "variantSets" || bListField)
        {
            return ParseListOpMetadata(SpecIndex, Name, EUSDListOpPart::Explicit);
        }

        if (Name == "kind" || Name == "typeName")
        {
            FString Token;
            if (!ReadString(Token))
            {
                return false;
            }

            SetField(SpecIndex, ToString(Name), MakeText(EUSDValueType::Token, Token));
            return true;
        }

        if (Name == "variants")
        {
            FUSDValue Dictionary;
            if (!ParseDictionary(Dictionary, 1))
            {
                return false;
            }

            FUSDValue Selection = MakeValue(EUSDValueType::VariantSelectionMap);
            for (int32 Index = 0; Index < Dictionary.Strings.Size(); ++Index)
            {
                const FUSDValue& Variant = (*Dictionary.Children)[Index];
                if (Variant.Type != EUSDValueType::String || Variant.bArray || !(USDVariableExpression::IsExpression(Variant.Strings[0]) || IsVariantName(Variant.Strings[0])))
                {
                    return Fail("a variant set's selection isn't a variant's name");
                }

                Selection.Strings.Add(Dictionary.Strings[Index]);
                Selection.Strings.Add(Variant.Strings[0]);
            }

            SetField(SpecIndex, FString(TEXT("variantSelection")), ::Move(Selection));
            return true;
        }

        if (Name == "relocates")
        {
            FUSDValue Relocates = MakeValue(EUSDValueType::Relocates);
            if (!Expect('{', "expected relocates"))
            {
                return false;
            }

            while (!Consume('}'))
            {
                FString Source;
                FString Target;
                if (!ReadPath(EUSDPathUse::RelocateSource, Source) || !Expect(':', "expected : between relocated paths") || !ReadPath(EUSDPathUse::RelocateTarget, Target))
                {
                    return false;
                }

                Relocates.Strings.Add(::Move(Source));
                Relocates.Strings.Add(::Move(Target));
                Consume(',');
            }

            SetField(SpecIndex, FString(Owner == EUSDSpecType::PseudoRoot ? TEXT("layerRelocates") : TEXT("relocates")), ::Move(Relocates));
            return true;
        }

        if (Name == "prefixSubstitutions" || Name == "suffixSubstitutions")
        {
            FUSDValue Substitutions = MakeValue(EUSDValueType::Dictionary);
            TArray<FUSDValue>& Values = GetChildren(Substitutions);
            if (!Expect('{', "expected substitutions"))
            {
                return false;
            }

            while (!Consume('}'))
            {
                FString From;
                FString To;
                if (!ReadString(From) || !Expect(':', "expected : in a substitution") || !ReadString(To))
                {
                    return false;
                }

                Substitutions.Strings.Add(From);
                Values.Add(MakeText(EUSDValueType::String, To));
                Consume(',');
            }

            SetField(SpecIndex, ToString(Name), ::Move(Substitutions));
            return true;
        }

        if (Name == "permission")
        {
            const std::string_view Permission = ReadIdentifier(false);
            if (Permission != "public" && Permission != "private")
            {
                return Fail("permission is public or private");
            }

            SetField(SpecIndex, FString(TEXT("permission")), MakeEnum(EUSDValueType::Permission, Permission == "private" ? 1 : 0));
            return true;
        }

        if (Name == "symmetryFunction")
        {
            // The function's name is optional, so only one on the same line is its own
            while (Peek() == ' ' || Peek() == '\t')
            {
                ++Cursor;
            }

            FString Function;
            if (IsIdentifierStart(Peek()))
            {
                Function = ToString(ReadIdentifier(false));
            }

            SetField(SpecIndex, FString(TEXT("symmetryFunction")), MakeText(EUSDValueType::Token, Function));
            return true;
        }

        if (Name == "displayUnit")
        {
            SetField(SpecIndex, FString(TEXT("displayUnit")), MakeText(EUSDValueType::Unit, ToString(ReadIdentifier(false))));
            return Error.IsEmpty();
        }

        if (Name == "subLayers")
        {
            return ParseSubLayers(SpecIndex);
        }

        // None is no value for a field whose type is known
        SkipSpace();
        if (ConsumeKeyword("None"))
        {
            SetField(SpecIndex, ToString(Name), MakeValue(EUSDValueType::ValueBlock));
            return Registered == EUSDValueType::Invalid || Fail(ToString(Name) + TEXT(" can't be None"));
        }

        FUSDValue Value;
        if (!ParseFieldValue(Name, Value))
        {
            return false;
        }

        SetField(SpecIndex, ToString(Name), ::Move(Value));
        return true;
    }

    // A list op metadata item, its field and list op type from the name
    bool ParseListOpMetadata(int32 SpecIndex, std::string_view Name, EUSDListOpPart Part)
    {
        if (Name == "references")
        {
            return ParseListOpField(SpecIndex, FString(TEXT("references")), EUSDValueType::ReferenceListOp, Part, true);
        }

        if (Name == "payload")
        {
            return ParseListOpField(SpecIndex, FString(TEXT("payload")), EUSDValueType::PayloadListOp, Part, true);
        }

        if (Name == "inherits" || Name == "specializes")
        {
            return ParseListOpField(SpecIndex, FString(Name == "inherits" ? TEXT("inheritPaths") : TEXT("specializes")), EUSDValueType::PathListOp, Part, true, EUSDPathUse::Arc);
        }

        if (Name == "variantSets")
        {
            const FString FieldName(TEXT("variantSetNames"));
            if (!ParseListOpField(SpecIndex, FieldName, EUSDValueType::StringListOp, Part, true))
            {
                return false;
            }

            for (const FString& SetName : (*FindField(SpecIndex, FieldName)->Children)[static_cast<int32>(Part)].Strings)
            {
                if (!IsVariantName(SetName))
                {
                    return Fail(FString::Printf(TEXT("'%s' isn't a variant set's name"), *SetName));
                }
            }

            return true;
        }

        return ParseListOpField(SpecIndex, ToString(Name), GuessListOpType(Name), Part, false);
    }

    // The layer's sublayers, each an asset path with an optional layer offset
    bool ParseSubLayers(int32 SpecIndex)
    {
        FUSDValue Paths   = MakeValue(EUSDValueType::StringVector);
        FUSDValue Offsets = MakeValue(EUSDValueType::LayerOffsetVector);
        if (!Expect('[', "expected a list of sublayers"))
        {
            return false;
        }

        while (!Consume(']'))
        {
            FString Path;
            if (AtEnd() || !ReadAssetPath(Path))
            {
                return Fail("the sublayers aren't closed");
            }

            double Offset = 0.0;
            double Scale  = 1.0;
            if (Consume('('))
            {
                while (true)
                {
                    SkipSeparators();
                    if (Consume(')'))
                    {
                        break;
                    }

                    const std::string_view Key = ReadIdentifier(false);
                    TArray<uint8>          Number;
                    if ((Key != "offset" && Key != "scale") || !Expect('=', "expected = after offset or scale") || !AppendNumber(EUSDValueType::Double, Number))
                    {
                        return Fail("expected a sublayer's offset or scale");
                    }

                    Memory::Memcpy(Key == "offset" ? &Offset : &Scale, Number.Data(), sizeof(double));
                }
            }

            Paths.Strings.Add(::Move(Path));
            AppendBytes(Offsets.Data, Offset);
            AppendBytes(Offsets.Data, Scale);
            Consume(',');
        }

        SetField(SpecIndex, FString(TEXT("subLayers")), ::Move(Paths));
        SetField(SpecIndex, FString(TEXT("subLayerOffsets")), ::Move(Offsets));
        return true;
    }

    bool ParseMetadataBlock(int32 SpecIndex, EUSDSpecType Owner)
    {
        if (!Expect('(', "expected metadata"))
        {
            return false;
        }

        while (true)
        {
            SkipSeparators();
            if (Consume(')'))
            {
                return true;
            }

            if (AtEnd() || !ParseMetadataItem(SpecIndex, Owner))
            {
                return Fail("metadata isn't closed");
            }
        }
    }

    // The targets an explicit or added edit of a relationship or connection names, each a target spec under the property; only an
    // explicit edit may name none
    bool AddTargetSpecs(int32 PropertyIndex, const FString& PropertyPath, const CHAR_T* FieldName, EUSDSpecType TargetType, EUSDListOpPart Part)
    {
        const FUSDValue* ListOp = FindField(PropertyIndex, FString(FieldName));
        const FUSDValue& Items  = (*ListOp->Children)[static_cast<int32>(Part)];
        if (Items.Strings.IsEmpty() && Part != EUSDListOpPart::Explicit)
        {
            return Fail("only an explicit edit can set targets or connections to None or an empty list");
        }

        if (Part != EUSDListOpPart::Explicit && Part != EUSDListOpPart::Added)
        {
            return true;
        }

        for (const FString& Target : Items.Strings)
        {
            bool bAdded = false;
            FindOrAddSpec(PropertyPath + TEXT("[") + Target + TEXT("]"), TargetType, bAdded);
        }

        return true;
    }

    // A property: an attribute with its type, value, time samples, connections or spline and metadata, or a relationship with its targets;
    // a list op keyword in front edits connections or targets
    bool ParseProperty(int32 PrimIndex, const FString& PrimPath, EUSDListOpPart Part, bool bListOp)
    {
        bool bCustom = ConsumeKeyword("custom");
        bool bVarying = ConsumeKeyword("varying");
        if (ConsumeKeyword("rel"))
        {
            return ParseRelationship(PrimIndex, PrimPath, bCustom, bVarying, Part, bListOp);
        }

        if (bVarying)
        {
            return Fail("only a relationship can be declared varying");
        }

        // Attributes are uniform when declared uniform, or config as older files wrote, and varying otherwise
        bool bUniform = ConsumeKeyword("uniform") || ConsumeKeyword("config");
        bCustom = bCustom || ConsumeKeyword("custom");

        FUSDTypeName     TypeName;
        std::string_view TypeText;
        FString          Name;
        if (!ParseTypeName(TypeName, TypeText, true) || !ReadPropertyName(Name))
        {
            return false;
        }

        const FString Path  = PrimPath + TEXT(".") + Name;
        bool          bAdded = false;
        const int32   Index  = FindOrAddSpec(Path, EUSDSpecType::Attribute, bAdded);
        if (bAdded)
        {
            AppendName(PrimIndex, TEXT("properties"), Name);
        }

        if (Layer.Specs[Index].Type != EUSDSpecType::Attribute)
        {
            return Fail(FString::Printf(TEXT("'%s' is already a relationship"), *Name));
        }

        // As _CreateAttributeSpec: a new attribute isn't custom until a statement says it is, and a later statement can't change its type or
        // variability
        if (bAdded || bCustom)
        {
            SetField(Index, FString(TEXT("custom")), MakeBool(bCustom));
        }

        const FString   AttributeType = ToString(TypeText) + (TypeName.bArray ? TEXT("[]") : TEXT(""));
        const FUSDValue* OldType      = FindField(Index, FString(TEXT("typeName")));
        if (OldType && !OldType->Strings.IsEmpty() && OldType->Strings[0] != AttributeType)
        {
            return Fail(FString::Printf(TEXT("attribute '%s' already has type '%s'"), *Name, *OldType->Strings[0]));
        }

        const FUSDValue* OldVariability = FindField(Index, FString(TEXT("variability")));
        if (OldVariability && !OldVariability->Data.IsEmpty() && OldVariability->Data[0] != (bUniform ? 1 : 0))
        {
            return Fail(FString::Printf(TEXT("attribute '%s' already has another variability"), *Name));
        }

        SetField(Index, FString(TEXT("typeName")), MakeText(EUSDValueType::Token, AttributeType));
        SetField(Index, FString(TEXT("variability")), MakeEnum(EUSDValueType::Variability, bUniform ? 1 : 0));

        const FString SavedAnchor = AnchorPath;
        AnchorPath = PrimPath;
        SkipSpace();
        if (Peek() == '.')
        {
            ++Cursor;
            const std::string_view Kind = ReadIdentifier(false);
            if (!Expect('=', "expected = after an attribute's field"))
            {
                return false;
            }

            if (Kind == "timeSamples" && !bListOp)
            {
                FUSDValue Samples;
                if (!ParseTimeSamples(TypeName, Samples))
                {
                    return false;
                }

                SetField(Index, FString(TEXT("timeSamples")), ::Move(Samples));
            }
            else if (Kind == "connect")
            {
                if (!ParseListOpField(Index, FString(TEXT("connectionPaths")), EUSDValueType::PathListOp, Part, true, EUSDPathUse::Target) ||
                    !AddTargetSpecs(Index, Path, TEXT("connectionPaths"), EUSDSpecType::Connection, Part))
                {
                    return false;
                }
            }
            else if (Kind == "spline" && !bListOp)
            {
                FUSDValue Spline;
                if (!ParseSpline(TypeName, Spline))
                {
                    return false;
                }

                SetField(Index, FString(TEXT("spline")), ::Move(Spline));
            }
            else
            {
                return Fail("expected timeSamples, connect or spline");
            }

            AnchorPath = SavedAnchor;
            return true;
        }

        if (bListOp)
        {
            return Fail("a list op edits an attribute's connections only");
        }

        if (Consume('='))
        {
            FUSDValue Default;
            if (!ParseTypedValue(TypeName, Default, 1))
            {
                return false;
            }

            // As _SetDefault: a path expression's relative paths are made absolute against the attribute's prim, and one that doesn't
            // parse becomes the empty expression without failing the layer
            if (Default.Type == EUSDValueType::PathExpression)
            {
                for (FString& Text : Default.Strings)
                {
                    FUSDPathExpression Expression;
                    FString            ExpressionError;
                    Text = FUSDPathExpression::Parse(Text, Expression, ExpressionError) ? Expression.MakeAbsolute(PrimPath).GetText() : FString();
                }
            }

            SetField(Index, FString(TEXT("default")), ::Move(Default));
        }

        SkipSpace();
        if (Peek() == '(' && !ParseMetadataBlock(Index, EUSDSpecType::Attribute))
        {
            return false;
        }

        AnchorPath = SavedAnchor;
        return true;
    }

    bool ParseRelationship(int32 PrimIndex, const FString& PrimPath, bool bCustom, bool bVarying, EUSDListOpPart Part, bool bListOp)
    {
        FString Name;
        if (!ReadPropertyName(Name))
        {
            return false;
        }

        const FString Path   = PrimPath + TEXT(".") + Name;
        bool          bAdded = false;
        const int32   Index  = FindOrAddSpec(Path, EUSDSpecType::Relationship, bAdded);
        if (bAdded)
        {
            AppendName(PrimIndex, TEXT("properties"), Name);
        }

        if (Layer.Specs[Index].Type != EUSDSpecType::Relationship)
        {
            return Fail(FString::Printf(TEXT("'%s' is already an attribute"), *Name));
        }

        // Relationships are uniform unless declared varying, and only a custom statement authors whether they're custom
        if (bCustom)
        {
            SetField(Index, FString(TEXT("custom")), MakeBool(true));
        }

        SetField(Index, FString(TEXT("variability")), MakeEnum(EUSDValueType::Variability, bVarying ? 0 : 1));

        const FString SavedAnchor = AnchorPath;
        AnchorPath = PrimPath;
        SkipSpace();
        if (!bListOp && Peek() == '.')
        {
            ++Cursor;
            if (!ConsumeKeyword("default") || !Expect('=', "expected = after default"))
            {
                return Fail("expected a relationship's default");
            }

            FString Default;
            if (!ReadPath(EUSDPathUse::Value, Default))
            {
                return false;
            }

            SetField(Index, FString(TEXT("default")), MakeText(EUSDValueType::Path, Default));
            AnchorPath = SavedAnchor;
            return true;
        }

        if (!bListOp && Peek() == '[')
        {
            ++Cursor;
            FString Target;
            if (!ReadPath(EUSDPathUse::Target, Target) || !Expect(']', "a relationship target isn't closed"))
            {
                return false;
            }

            bool bTargetAdded = false;
            FindOrAddSpec(Path + TEXT("[") + Target + TEXT("]"), EUSDSpecType::RelationshipTarget, bTargetAdded);
            AnchorPath = SavedAnchor;
            return true;
        }

        if (Consume('='))
        {
            if (!ParseListOpField(Index, FString(TEXT("targetPaths")), EUSDValueType::PathListOp, Part, true, EUSDPathUse::Target) ||
                !AddTargetSpecs(Index, Path, TEXT("targetPaths"), EUSDSpecType::RelationshipTarget, Part))
            {
                return false;
            }
        }
        else if (bListOp)
        {
            return Fail("expected = after a relationship's list op");
        }

        SkipSpace();
        if (!bListOp && Peek() == '(' && !ParseMetadataBlock(Index, EUSDSpecType::Relationship))
        {
            return false;
        }

        AnchorPath = SavedAnchor;
        return true;
    }

    // A variant set: each variant a spec under it, with its metadata and contents
    bool ParseVariantSet(int32 PrimIndex, const FString& PrimPath, int32 Depth)
    {
        FString SetName;
        if (!ReadString(SetName) || !Expect('=', "expected = after a variant set's name") || !Expect('{', "expected a variant set's variants"))
        {
            return false;
        }

        if (SetName.IsEmpty() || !IsVariantName(SetName))
        {
            return Fail(FString::Printf(TEXT("'%s' isn't a variant set's name"), *SetName));
        }

        bool        bAdded   = false;
        const int32 SetIndex = FindOrAddSpec(PrimPath + TEXT("{") + SetName + TEXT("=}"), EUSDSpecType::VariantSet, bAdded);
        if (bAdded)
        {
            AppendName(PrimIndex, TEXT("variantSetChildren"), SetName);
        }

        while (!Consume('}'))
        {
            FString VariantName;
            if (AtEnd() || !ReadString(VariantName))
            {
                return Fail("a variant set isn't closed");
            }

            if (VariantName.IsEmpty() || !IsVariantName(VariantName))
            {
                return Fail(FString::Printf(TEXT("'%s' isn't a variant's name"), *VariantName));
            }

            const FString VariantPath  = PrimPath + TEXT("{") + SetName + TEXT("=") + VariantName + TEXT("}");
            const int32   VariantIndex = FindOrAddSpec(VariantPath, EUSDSpecType::Variant, bAdded);
            if (bAdded)
            {
                AppendName(SetIndex, TEXT("variantChildren"), VariantName);
            }

            SetField(VariantIndex, FString(TEXT("specifier")), MakeEnum(EUSDValueType::Specifier, static_cast<uint8>(EUSDSpecifier::Over)));
            SkipSpace();
            if (Peek() == '(' && !ParseMetadataBlock(VariantIndex, EUSDSpecType::Variant))
            {
                return false;
            }

            if (!Expect('{', "expected a variant's contents") || !ParsePrimContents(VariantIndex, VariantPath, Depth + 1))
            {
                return false;
            }
        }

        return true;
    }

    // A prim's statements up to its closing brace: properties, order statements, child prims and variant sets
    bool ParsePrimContents(int32 PrimIndex, const FString& PrimPath, int32 Depth)
    {
        if (Depth > MAX_DEPTH)
        {
            return Fail("prims nest too deeply");
        }

        while (true)
        {
            SkipSeparators();
            if (Consume('}'))
            {
                return true;
            }

            if (AtEnd())
            {
                return Fail("a prim isn't closed");
            }

            const std::string_view Word = PeekIdentifier();
            if (Word == "def" || Word == "over" || Word == "class")
            {
                if (!ParsePrim(PrimIndex, PrimPath, Depth + 1))
                {
                    return false;
                }

                continue;
            }

            if (Word == "variantSet")
            {
                ConsumeKeyword("variantSet");
                if (!ParseVariantSet(PrimIndex, PrimPath, Depth))
                {
                    return false;
                }

                continue;
            }

            EUSDListOpPart Part = EUSDListOpPart::Explicit;
            if (GetListOpPart(Word, Part))
            {
                ReadIdentifier(false);
                const std::string_view Next = PeekIdentifier();
                if (Part == EUSDListOpPart::Ordered && (Next == "nameChildren" || Next == "properties"))
                {
                    ReadIdentifier(false);
                    FUSDValue Order;
                    if (!Expect('=', "expected = after reorder") || !ParseNameList(Order, EUSDValueType::TokenVector))
                    {
                        return false;
                    }

                    SetField(PrimIndex, FString(Next == "nameChildren" ? TEXT("primOrder") : TEXT("propertyOrder")), ::Move(Order));
                    continue;
                }

                if (!ParseProperty(PrimIndex, PrimPath, Part, true))
                {
                    return false;
                }

                continue;
            }

            if (!ParseProperty(PrimIndex, PrimPath, EUSDListOpPart::Explicit, false))
            {
                return false;
            }
        }
    }

    // A prim: its specifier, type name, name, metadata and contents
    bool ParsePrim(int32 ParentIndex, const FString& ParentPath, int32 Depth)
    {
        const std::string_view Keyword = ReadIdentifier(false);
        const EUSDSpecifier Specifier = Keyword == "def" ? EUSDSpecifier::Def : (Keyword == "over" ? EUSDSpecifier::Over : EUSDSpecifier::Class);

        // A type name is identifiers joined by dots, before the quoted name
        SkipSpace();
        FString TypeName;
        while (IsIdentifierStart(Peek()))
        {
            TypeName += ToString(ReadIdentifier(false));
            if (!Consume('.'))
            {
                break;
            }

            TypeName += TEXT(".");
        }

        FString Name;
        if (!ReadString(Name))
        {
            return false;
        }

        if (!IsPrimName(Name))
        {
            return Fail(FString::Printf(TEXT("'%s' isn't a prim's name"), *Name));
        }

        const FString Path   = GetChildPath(ParentPath, Name);
        bool          bAdded = false;
        const int32   Index  = FindOrAddSpec(Path, EUSDSpecType::Prim, bAdded);
        if (!bAdded)
        {
            return Fail("a prim is declared twice in one parent");
        }

        AppendName(ParentIndex, TEXT("primChildren"), Name);
        SetField(Index, FString(TEXT("specifier")), MakeEnum(EUSDValueType::Specifier, static_cast<uint8>(Specifier)));
        if (!TypeName.IsEmpty())
        {
            SetField(Index, FString(TEXT("typeName")), MakeText(EUSDValueType::Token, TypeName));
        }

        const FString SavedAnchor = AnchorPath;
        AnchorPath = Path;
        SkipSpace();
        if (Peek() == '(' && !ParseMetadataBlock(Index, EUSDSpecType::Prim))
        {
            return false;
        }

        if (!Expect('{', "expected a prim's contents") || !ParsePrimContents(Index, Path, Depth))
        {
            return false;
        }

        AnchorPath = SavedAnchor;
        return true;
    }

    const char* Cursor;
    const char* End;
    FUSDLayer&  Layer;
    int32       Line = 1;
    FString     Error;

    /** @brief The prim or variant relative paths are anchored at */
    FString AnchorPath = FString(TEXT("/"));
};

bool FUSDTextParser::Parse(FString& OutError)
{
    // The header, #usda and a version, on the first line
    if (size_t(End - Cursor) < 5 || std::string_view(Cursor, 5) != "#usda")
    {
        OutError = FString(TEXT("it doesn't start with #usda"));
        return false;
    }

    while (Cursor < End && *Cursor != '\n')
    {
        ++Cursor;
    }

    bool        bAdded = false;
    const int32 Root   = FindOrAddSpec(FString(TEXT("/")), EUSDSpecType::PseudoRoot, bAdded);
    SkipSpace();
    if (Peek() == '(' && !ParseMetadataBlock(Root, EUSDSpecType::PseudoRoot))
    {
        OutError = Error;
        return false;
    }

    while (true)
    {
        SkipSeparators();
        if (AtEnd())
        {
            break;
        }

        if (ConsumeKeyword("reorder"))
        {
            FUSDValue Order;
            if (!ConsumeKeyword("rootPrims") || !Expect('=', "expected = after reorder rootPrims") || !ParseNameList(Order, EUSDValueType::TokenVector))
            {
                Fail("expected reorder rootPrims");
                break;
            }

            SetField(Root, FString(TEXT("primOrder")), ::Move(Order));
            continue;
        }

        const std::string_view Word = PeekIdentifier();
        if ((Word != "def" && Word != "over" && Word != "class") || !ParsePrim(Root, FString(TEXT("/")), 1))
        {
            Fail("expected a prim");
            break;
        }
    }

    OutError = Error;
    return Error.IsEmpty();
}

bool USD::ReadUSDA(const uint8* Data, uint64 Size, FUSDLayer& OutLayer, FString& OutError)
{
    TRACE_SCOPE(TEXT("USD: read text"));
    OutLayer = FUSDLayer();
    FUSDTextParser Parser(Data, Size, OutLayer);
    if (!Parser.Parse(OutError))
    {
        return false;
    }

    AddRequiredFields(OutLayer);
    return true;
}
