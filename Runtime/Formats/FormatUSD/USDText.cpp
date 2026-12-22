#include "Core/Containers/StringConversion.h"
#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "FormatUSD/USDPathExpression.h"
#include "FormatUSD/USDValues.h"

#include <cctype>
#include <charconv>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>

// The text format as OpenUSD 26.08 parses it: the grammar of textFileFormatParser.h and the specs and fields its actions in
// textFileFormatParser.cpp make (Apache 2.0 modified, Copyright Pixar, see LICENSE-OpenUSD.md). Newlines separate statements there; every
// construct is also told apart by its keywords and brackets, so here they're read as any other space

static constexpr int32 MaxDepth = 256;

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

// The attribute type names, their roles (point, normal, color, texCoord and the rest) read as the type they're stored as
static constexpr FUSDNamedType TypeNames[] =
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
};

// The metadata fields Sdf and the plugins of OpenUSD's own schemas register, and the types they're read as
struct FUSDFieldType
{
    const char*   Name;
    EUSDValueType Type;
};

static constexpr FUSDFieldType FieldTypes[] =
{
    { "active", EUSDValueType::Bool }, { "allowedTokens", EUSDValueType::TokenVector }, { "assetInfo", EUSDValueType::Dictionary },
    { "colorConfiguration", EUSDValueType::AssetPath }, { "colorManagementSystem", EUSDValueType::Token }, { "colorSpace", EUSDValueType::Token },
    { "comment", EUSDValueType::String }, { "customData", EUSDValueType::Dictionary }, { "customLayerData", EUSDValueType::Dictionary },
    { "defaultPrim", EUSDValueType::Token }, { "displayGroup", EUSDValueType::String }, { "displayGroupOrder", EUSDValueType::StringVector },
    { "displayName", EUSDValueType::String }, { "documentation", EUSDValueType::String }, { "endFrame", EUSDValueType::Double },
    { "endTimeCode", EUSDValueType::Double }, { "expressionVariables", EUSDValueType::Dictionary }, { "framePrecision", EUSDValueType::Int },
    { "framesPerSecond", EUSDValueType::Double }, { "hasOwnedSubLayers", EUSDValueType::Bool }, { "hidden", EUSDValueType::Bool },
    { "instanceable", EUSDValueType::Bool }, { "kind", EUSDValueType::Token }, { "noLoadHint", EUSDValueType::Bool },
    { "owner", EUSDValueType::String }, { "prefix", EUSDValueType::String }, { "prefixSubstitutions", EUSDValueType::Dictionary },
    { "sessionOwner", EUSDValueType::String }, { "startFrame", EUSDValueType::Double }, { "startTimeCode", EUSDValueType::Double },
    { "suffix", EUSDValueType::String }, { "suffixSubstitutions", EUSDValueType::Dictionary }, { "symmetricPeer", EUSDValueType::String },
    { "symmetryArguments", EUSDValueType::Dictionary }, { "timeCodesPerSecond", EUSDValueType::Double },
    { "apiSchemas", EUSDValueType::TokenListOp }, { "clips", EUSDValueType::Dictionary }, { "clipSets", EUSDValueType::StringListOp },
    { "fallbackPrimTypes", EUSDValueType::Dictionary }, { "elementSize", EUSDValueType::Int }, { "interpolation", EUSDValueType::Token },
    { "unauthoredValuesIndex", EUSDValueType::Int }, { "upAxis", EUSDValueType::Token }, { "metersPerUnit", EUSDValueType::Double },
    { "kilogramsPerUnit", EUSDValueType::Double }, { "bindMaterialAs", EUSDValueType::Token }, { "connectability", EUSDValueType::Token },
    { "renderType", EUSDValueType::Token }, { "outputName", EUSDValueType::Token }, { "sdrMetadata", EUSDValueType::Dictionary },
    { "constraintTargetIdentifier", EUSDValueType::Token }, { "inactiveIds", EUSDValueType::Int64ListOp }, { "subLayers", EUSDValueType::StringVector },
    { "renderSettingsPrimPath", EUSDValueType::String }, { "arraySizeConstraint", EUSDValueType::Int64 }, { "limits", EUSDValueType::Dictionary },
    { "uiHints", EUSDValueType::Dictionary },
};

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

static std::string MakeAbsolutePath(const std::string& Path, const std::string& Anchor)
{
    if (Path.empty() || Path[0] == '/')
    {
        return Path;
    }

    // The anchor's prim path, its variant selections kept, then the relative path's .. and . steps
    std::string Result = Anchor;
    size_t      At     = 0;
    while (At < Path.size())
    {
        if (Path.compare(At, 2, "..") == 0 && (At + 2 == Path.size() || Path[At + 2] == '/'))
        {
            const size_t Slash   = Result.find_last_of('/');
            const size_t Variant = Result.find_last_of('}');
            const size_t Cut     = (Variant != std::string::npos && (Slash == std::string::npos || Variant > Slash)) ? Result.find_last_of('{', Variant) : Slash;
            Result.resize(Cut == 0 ? 1 : Cut);
            At += Path.compare(At, 3, "../") == 0 ? 3 : 2;
        }
        else if (Path.compare(At, 2, "./") == 0)
        {
            At += 2;
        }
        else if (Path[At] == '.' && At + 1 < Path.size() && Path[At + 1] != '.')
        {
            Result += Path.substr(At);
            break;
        }
        else
        {
            if (Result.back() != '/' && Result.back() != '}')
            {
                Result += '/';
            }

            Result += Path.substr(At);
            break;
        }
    }

    return Result;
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
    double Fast = 0.0;
    if (ReadFastDouble(Text, Fast))
    {
        return Fast;
    }

    if (Text == "inf")
    {
        return std::numeric_limits<double>::infinity();
    }

    if (Text == "-inf")
    {
        return -std::numeric_limits<double>::infinity();
    }

    if (Text == "nan" || Text == "-nan")
    {
        return std::numeric_limits<double>::quiet_NaN();
    }

    double Value = 0.0;
    std::from_chars(Text.data(), Text.data() + Text.size(), Value);
    return Value;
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

static EUSDValueType FindFieldType(std::string_view Name)
{
    for (const FUSDFieldType& Field : FieldTypes)
    {
        if (Name == Field.Name)
        {
            return Field.Type;
        }
    }

    return EUSDValueType::Invalid;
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

// The path of a child of a prim or variant: a variant's children follow its selection without a slash
static FString GetChildPath(const FString& Parent, const FString& Name)
{
    if (Parent == TEXT("/"))
    {
        return FString(TEXT("/")) + Name;
    }

    return Parent.EndsWith(TEXT("}")) ? Parent + Name : Parent + TEXT("/") + Name;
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
    bool Fail(const char* Message)
    {
        if (Error.IsEmpty())
        {
            Error = FString::Printf(TEXT("line %d: %s"), Line, *StringCast<CHAR_T>(Message).ToString());
        }

        Cursor = End;
        return false;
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

    // An identifier, with namespace colons when asked: a property's name such as primvars:st, or a type's such as Foo::Bar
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
            else if (*Cursor == ':' && Peek(1) == ':' && IsIdentifierStart(Peek(2)))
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
                const char Escape = Cursor[1];
                Cursor += 2;
                switch (Escape)
                {
                    case 'n': Text += '\n'; break;
                    case 't': Text += '\t'; break;
                    case 'r': Text += '\r'; break;
                    case 'a': Text += '\a'; break;
                    case 'b': Text += '\b'; break;
                    case 'f': Text += '\f'; break;
                    case 'v': Text += '\v'; break;
                    case 'x':
                    {
                        int32 Value = 0;
                        for (int32 Digit = 0; Digit < 2 && Cursor < End && std::isxdigit(static_cast<uint8>(*Cursor)); ++Digit, ++Cursor)
                        {
                            Value = Value * 16 + (*Cursor <= '9' ? *Cursor - '0' : (*Cursor | 0x20) - 'a' + 10);
                        }

                        Text += static_cast<char>(Value);
                        break;
                    }

                    default:
                        if (Escape >= '0' && Escape <= '7')
                        {
                            int32 Value = Escape - '0';
                            for (int32 Digit = 1; Digit < 3 && Cursor < End && *Cursor >= '0' && *Cursor <= '7'; ++Digit, ++Cursor)
                            {
                                Value = Value * 8 + (*Cursor - '0');
                            }

                            Text += static_cast<char>(Value);
                        }
                        else
                        {
                            Text += Escape;
                        }

                        break;
                }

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

            if (!Consume('@'))
            {
                return Fail("an asset path isn't closed");
            }
        }

        OutPath = ToString(Text);
        return true;
    }

    // A path between angle brackets, possibly empty
    bool ReadPathText(std::string& OutPath)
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

        OutPath.assign(Start, size_t(Cursor - Start));
        ++Cursor;
        return true;
    }

    // A path made absolute: a relative one is anchored at the prim the statement is on, as the text parser anchors them
    FString ReadPath()
    {
        std::string Text;
        if (!ReadPathText(Text))
        {
            return FString();
        }

        return ToString(MakeAbsolutePath(Text, AnchorPath));
    }

    // A number: digits with a fraction or exponent, or inf, -inf and nan; bOutWhole when it's only digits, which read as an integer
    bool ReadNumberText(std::string_view& OutText, bool& bOutWhole)
    {
        SkipSpace();
        const char* Start = Cursor;
        if (Peek() == '-')
        {
            ++Cursor;
        }

        bOutWhole = true;
        if ((Peek() == 'i' || Peek() == 'n') && (ConsumeWord("inf") || (Cursor == Start && ConsumeWord("nan"))))
        {
            OutText   = std::string_view(Start, size_t(Cursor - Start));
            bOutWhole = false;
            return true;
        }

        const char* Digits = Cursor;
        while (Cursor < End)
        {
            const char Character = *Cursor;
            if (Character == '.')
            {
                bOutWhole = false;
            }
            else if (Character < '0' || Character > '9')
            {
                break;
            }

            ++Cursor;
        }

        if (Cursor == Digits)
        {
            Cursor = Start;
            return Fail("expected a number");
        }

        if (Peek() == 'e' || Peek() == 'E')
        {
            bOutWhole = false;
            ++Cursor;
            if (Peek() == '+' || Peek() == '-')
            {
                ++Cursor;
            }

            while (Cursor < End && *Cursor >= '0' && *Cursor <= '9')
            {
                ++Cursor;
            }
        }

        OutText = std::string_view(Start, size_t(Cursor - Start));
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
            else if (IsIdentifierStart(Peek()))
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

        std::string_view Text;
        bool             bWhole = true;
        if (!ReadNumberText(Text, bWhole))
        {
            return false;
        }

        // A whole number too large for 64 bits reads as a double, as Sdf's parser reads it
        int64  Signed = 0;
        uint64 Unsigned = 0;
        if (bWhole)
        {
            if (Text[0] == '-')
            {
                bWhole   = std::from_chars(Text.data(), Text.data() + Text.size(), Signed).ec == std::errc();
                Unsigned = static_cast<uint64>(Signed);
            }
            else
            {
                bWhole = std::from_chars(Text.data(), Text.data() + Text.size(), Unsigned).ec == std::errc();
                Signed = static_cast<int64>(Unsigned);
            }
        }

        const double Value = bWhole ? (Text[0] == '-' ? double(Signed) : double(Unsigned)) : ToDouble(Text);
        switch (GetComponentType(Type))
        {
            case EUSDValueType::Bool:     OutData.Add(Value != 0.0 ? 1 : 0); break;
            case EUSDValueType::UChar:    OutData.Add(static_cast<uint8>(bWhole ? Unsigned : uint64(Value))); break;
            case EUSDValueType::Int:      AppendBytes(OutData, static_cast<int32>(bWhole ? Signed : int64(Value))); break;
            case EUSDValueType::UInt:     AppendBytes(OutData, static_cast<uint32>(bWhole ? Unsigned : uint64(Value))); break;
            case EUSDValueType::Int64:    AppendBytes(OutData, bWhole ? Signed : int64(Value)); break;
            case EUSDValueType::UInt64:   AppendBytes(OutData, bWhole ? Unsigned : uint64(Value)); break;
            case EUSDValueType::Half:     AppendBytes(OutData, FFloat16(static_cast<float>(Value)).Encoded); break;
            case EUSDValueType::Float:    AppendBytes(OutData, static_cast<float>(Value)); break;
            default:                      AppendBytes(OutData, Value); break;
        }

        return true;
    }


    // One element of a typed value: a number, a tuple of them, rows of a matrix, a quaternion written real first, or text
    bool ParseElement(EUSDValueType Type, FUSDValue& InOutValue, int32 Depth)
    {
        if (Depth > MaxDepth)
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
                SkipSpace();
                InOutValue.Strings.Add(ReadPath());
                return Error.IsEmpty();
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

            Consume(',');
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
                Operands.Add(MakeIndex(Operation == "prepend" ? 0 : ArrayEditEndIndex));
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
        if (Depth > MaxDepth)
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

        if (IsIdentifierStart(Character) && PeekIdentifier() != "inf" && PeekIdentifier() != "nan")
        {
            OutValue = MakeValue(EUSDValueType::Token);
            OutValue.Strings.Add(ToString(ReadIdentifier(true)));
            return true;
        }

        OutValue = MakeValue(EUSDValueType::Double);
        return AppendNumber(EUSDValueType::Double, OutValue.Data);
    }

    // A type name such as float3, token[] or a role name, and whether it's an array
    bool ParseTypeName(FUSDTypeName& OutType, std::string_view& OutText)
    {
        OutText = ReadIdentifier(false);
        bool bFound = false;
        for (const FUSDNamedType& Named : TypeNames)
        {
            if (OutText == Named.Name)
            {
                OutType.Type = Named.Type;
                bFound       = true;
                break;
            }
        }

        if (!bFound)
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
        if (Depth > MaxDepth)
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
                if (!ParseTypeName(TypeName, TypeText) || !ReadDictionaryKey(Key) || !Expect('=', "expected = after a dictionary key") ||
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

            // Kept sorted by time, a time given again replacing its sample
            double SampleTime = 0.0;
            Memory::Memcpy(&SampleTime, Time.Data(), sizeof(double));
            int32 At = 0;
            while (At < Times.Size() && Times[At] < SampleTime)
            {
                ++At;
            }

            if (At < Times.Size() && Times[At] == SampleTime)
            {
                Values[At] = ::Move(Sample);
            }
            else
            {
                Times.Insert(At, SampleTime);
                Values.Insert(At, ::Move(Sample));
            }

            Consume(',');
        }

        OutValue.Data.Resize(Times.Size() * static_cast<int32>(sizeof(double)));
        Memory::Memcpy(OutValue.Data.Data(), Times.Data(), OutValue.Data.Size());
        return true;
    }

    bool ReadDoubleValue(double& OutValue)
    {
        std::string_view Text;
        bool             bWhole = true;
        if (!ReadNumberText(Text, bWhole))
        {
            return false;
        }

        OutValue = ToDouble(Text);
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
                return Expect('}', "expected , or } after a spline item");
            }
        }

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

        AddKnot(Spline, ::Move(Knot));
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
            if (IsIdentifierStart(Peek()) && PeekIdentifier() != "inf" && PeekIdentifier() != "nan")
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

    // A name appended to one of a spec's token lists: its children, properties, variant sets or variants
    void AppendName(int32 SpecIndex, const CHAR_T* FieldName, const FString& Name)
    {
        FUSDValue* List = FindField(SpecIndex, FString(FieldName));
        if (!List)
        {
            List = &SetField(SpecIndex, FString(FieldName), MakeValue(EUSDValueType::TokenVector));
        }

        if (!List->Strings.Contains(Name))
        {
            List->Strings.Add(Name);
        }
    }

    // A metadata value of a registered field's type, or one the text gives
    bool ParseFieldValue(std::string_view Name, FUSDValue& OutValue)
    {
        const EUSDValueType Type = FindFieldType(Name);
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
    bool ParseListOpItems(EUSDValueType ItemType, FUSDValue& InOutItems, bool bAllowSingle)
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

            if (!ParseListOpItem(ItemType, InOutItems))
            {
                return false;
            }

            if (!bList)
            {
                return true;
            }

            Consume(',');
        }
    }

    bool ParseListOpItem(EUSDValueType ItemType, FUSDValue& InOutItems)
    {
        switch (ItemType)
        {
            case EUSDValueType::Reference:
            case EUSDValueType::Payload:
                return ParseReference(ItemType, InOutItems);

            case EUSDValueType::Path:
                SkipSpace();
                InOutItems.Strings.Add(ReadPath());
                return Error.IsEmpty();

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
        if (Peek() == '@' && !ReadAssetPath(Asset))
        {
            return false;
        }

        SkipSpace();
        FString Prim;
        if (Peek() == '<')
        {
            Prim = ReadPath();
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
    bool ParseListOpField(int32 SpecIndex, const FString& FieldName, EUSDValueType ListOpType, EUSDListOpPart Part, bool bAllowSingle)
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
        return ParseListOpItems(GetListOpItemType(ListOpType), Items, bAllowSingle);
    }

    // A list op metadata item for a field Sdf doesn't type as a list op: its items' type from the first of them
    EUSDValueType GuessListOpType(std::string_view Name)
    {
        const EUSDValueType Registered = FindFieldType(Name);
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

        // A list op edit: references, payloads, inherits, specializes, variant sets, or any list op field
        EUSDListOpPart Part = EUSDListOpPart::Explicit;
        if (GetListOpPart(Name, Part))
        {
            Name = ReadIdentifier(false);
            if (!Expect('=', "expected = after a list op's field"))
            {
                return false;
            }

            return ParseListOpMetadata(SpecIndex, Name, Part);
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
        if (Name == "references" || Name == "payload" || Name == "inherits" || Name == "specializes" || Name == "variantSets" ||
            GetListOpItemType(FindFieldType(Name)) != EUSDValueType::Invalid)
        {
            return ParseListOpMetadata(SpecIndex, Name, EUSDListOpPart::Explicit);
        }

        if (Name == "kind")
        {
            FString Kind;
            if (!ReadString(Kind))
            {
                return false;
            }

            SetField(SpecIndex, FString(TEXT("kind")), MakeText(EUSDValueType::Token, Kind));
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
                Selection.Strings.Add(Dictionary.Strings[Index]);
                Selection.Strings.Add(Variant.Strings.IsEmpty() ? FString() : Variant.Strings[0]);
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
                SkipSpace();
                const FString Source = ReadPath();
                if (!Error.IsEmpty() || !Expect(':', "expected : between relocated paths"))
                {
                    return false;
                }

                SkipSpace();
                const FString Target = ReadPath();
                if (!Error.IsEmpty())
                {
                    return false;
                }

                Relocates.Strings.Add(Source);
                Relocates.Strings.Add(Target);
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

        SkipSpace();
        if (ConsumeKeyword("None"))
        {
            SetField(SpecIndex, ToString(Name), MakeValue(EUSDValueType::ValueBlock));
            return true;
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
            return ParseListOpField(SpecIndex, FString(Name == "inherits" ? TEXT("inheritPaths") : TEXT("specializes")), EUSDValueType::PathListOp, Part, true);
        }

        if (Name == "variantSets")
        {
            return ParseListOpField(SpecIndex, FString(TEXT("variantSetNames")), EUSDValueType::StringListOp, Part, true);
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
        if (!ParseTypeName(TypeName, TypeText))
        {
            return false;
        }

        const std::string_view Name = ReadIdentifier(true);
        if (Name.empty())
        {
            return Fail("expected an attribute's name");
        }

        const FString Path  = PrimPath + TEXT(".") + ToString(Name);
        bool          bAdded = false;
        const int32   Index  = FindOrAddSpec(Path, EUSDSpecType::Attribute, bAdded);
        if (bAdded)
        {
            AppendName(PrimIndex, TEXT("properties"), ToString(Name));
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
            return Fail((std::string("attribute '") + std::string(Name) + "' already has type '" + std::string(StringCast<char>(*OldType->Strings[0]).Get()) + "'").c_str());
        }

        const FUSDValue* OldVariability = FindField(Index, FString(TEXT("variability")));
        if (OldVariability && !OldVariability->Data.IsEmpty() && OldVariability->Data[0] != (bUniform ? 1 : 0))
        {
            return Fail((std::string("attribute '") + std::string(Name) + "' already has another variability").c_str());
        }

        SetField(Index, FString(TEXT("typeName")), MakeText(EUSDValueType::Token, AttributeType));
        SetField(Index, FString(TEXT("variability")), MakeEnum(EUSDValueType::Variability, bUniform ? 1 : 0));

        const std::string SavedAnchor = AnchorPath;
        AnchorPath = std::string(StringCast<char>(*PrimPath).Get());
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
                if (!ParseListOpField(Index, FString(TEXT("connectionPaths")), EUSDValueType::PathListOp, Part, true) ||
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
        const std::string_view Name = ReadIdentifier(true);
        if (Name.empty())
        {
            return Fail("expected a relationship's name");
        }

        const FString Path   = PrimPath + TEXT(".") + ToString(Name);
        bool          bAdded = false;
        const int32   Index  = FindOrAddSpec(Path, EUSDSpecType::Relationship, bAdded);
        if (bAdded)
        {
            AppendName(PrimIndex, TEXT("properties"), ToString(Name));
        }

        // Relationships are uniform unless declared varying, and only a custom statement authors whether they're custom
        if (bCustom)
        {
            SetField(Index, FString(TEXT("custom")), MakeBool(true));
        }

        SetField(Index, FString(TEXT("variability")), MakeEnum(EUSDValueType::Variability, bVarying ? 0 : 1));

        const std::string SavedAnchor = AnchorPath;
        AnchorPath = std::string(StringCast<char>(*PrimPath).Get());
        SkipSpace();
        if (!bListOp && Peek() == '.')
        {
            ++Cursor;
            if (!ConsumeKeyword("default") || !Expect('=', "expected = after default"))
            {
                return Fail("expected a relationship's default");
            }

            SkipSpace();
            SetField(Index, FString(TEXT("default")), MakeText(EUSDValueType::Path, ReadPath()));
            AnchorPath = SavedAnchor;
            return Error.IsEmpty();
        }

        if (!bListOp && Peek() == '[')
        {
            ++Cursor;
            SkipSpace();
            const FString Target = ReadPath();
            bool          bTargetAdded = false;
            FindOrAddSpec(Path + TEXT("[") + Target + TEXT("]"), EUSDSpecType::RelationshipTarget, bTargetAdded);
            AnchorPath = SavedAnchor;
            return Expect(']', "a relationship target isn't closed");
        }

        if (Consume('='))
        {
            if (!ParseListOpField(Index, FString(TEXT("targetPaths")), EUSDValueType::PathListOp, Part, true) ||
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

        AppendName(PrimIndex, TEXT("variantSetChildren"), SetName);
        bool        bAdded   = false;
        const int32 SetIndex = FindOrAddSpec(PrimPath + TEXT("{") + SetName + TEXT("=}"), EUSDSpecType::VariantSet, bAdded);
        while (!Consume('}'))
        {
            FString VariantName;
            if (AtEnd() || !ReadString(VariantName))
            {
                return Fail("a variant set isn't closed");
            }

            AppendName(SetIndex, TEXT("variantChildren"), VariantName);
            const FString VariantPath  = PrimPath + TEXT("{") + SetName + TEXT("=") + VariantName + TEXT("}");
            const int32   VariantIndex = FindOrAddSpec(VariantPath, EUSDSpecType::Variant, bAdded);
            SetField(VariantIndex, FString(TEXT("specifier")), MakeEnum(EUSDValueType::Specifier, static_cast<uint8>(EUSDSpecifier::Over)));
            SkipSpace();
            if (Peek() == '(' && !ParseMetadataBlock(VariantIndex, EUSDSpecType::Prim))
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
        if (Depth > MaxDepth)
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

        const std::string SavedAnchor = AnchorPath;
        AnchorPath = std::string(StringCast<char>(*Path).Get());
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

    /** @brief The prim relative paths are anchored at */
    std::string AnchorPath = "/";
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
