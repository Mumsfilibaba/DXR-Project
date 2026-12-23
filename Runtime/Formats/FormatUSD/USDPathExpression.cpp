#include "FormatUSD/USDPathExpression.h"
#include "Core/Math/Math.h"

#include <charconv>
#include <cmath>
#include <limits>
#include <string>
#include <type_traits>

static bool IsIdentifierFirst(CHAR_T Char)
{
    return (Char >= 'a' && Char <= 'z') || (Char >= 'A' && Char <= 'Z') || Char == '_';
}

static bool IsIdentifierOther(CHAR_T Char)
{
    return IsIdentifierFirst(Char) || (Char >= '0' && Char <= '9');
}

static uint32 GetCharCode(CHAR_T Char)
{
    return static_cast<uint32>(static_cast<std::make_unsigned_t<CHAR_T>>(Char));
}

// The characters an unquoted predicate argument may hold besides identifier characters
static bool IsUnquotedCharacter(CHAR_T Char)
{
    static constexpr const char* Others = "~!@#$%^&*-+=|\\.?/";
    if (IsIdentifierOther(Char))
    {
        return true;
    }

    for (const char* Other = Others; *Other; ++Other)
    {
        if (Char == static_cast<CHAR_T>(*Other))
        {
            return true;
        }
    }

    return false;
}

static bool IsBlank(CHAR_T Char)
{
    return Char == ' ' || Char == '\t';
}

static bool IsIdentifier(const FString& Text, int32 Begin, int32 End)
{
    if (Begin >= End || !IsIdentifierFirst(Text[Begin]))
    {
        return false;
    }

    for (int32 Index = Begin + 1; Index < End; ++Index)
    {
        if (!IsIdentifierOther(Text[Index]))
        {
            return false;
        }
    }

    return true;
}

static bool IsIdentifier(const FString& Text)
{
    return IsIdentifier(Text, 0, Text.Length());
}

static bool IsNamespacedIdentifier(const FString& Text)
{
    int32 Begin = 0;
    for (int32 Index = 0; Index <= Text.Length(); ++Index)
    {
        if (Index == Text.Length() || Text[Index] == ':')
        {
            if (!IsIdentifier(Text, Begin, Index))
            {
                return false;
            }

            Begin = Index + 1;
        }
    }

    return true;
}

static FString ToFString(const std::string& Text)
{
    FString Result;
    Result.Reserve(static_cast<int32>(Text.size()));
    for (char Char : Text)
    {
        Result.Append(static_cast<CHAR_T>(static_cast<unsigned char>(Char)));
    }

    return Result;
}

static std::string ToAscii(const FString& Text, int32 Begin, int32 End)
{
    std::string Result;
    for (int32 Index = Begin; Index < End; ++Index)
    {
        Result.push_back(static_cast<char>(Text[Index]));
    }

    return Result;
}

// The '.' that starts a path's property part, or -1: a path's last element after its last / or variant selection, "." and ".." aside
static int32 FindPropertyDot(const FString& Path)
{
    int32 Start = 0;
    for (int32 Index = Path.Length() - 1; Index >= 0; --Index)
    {
        if (Path[Index] == '/' || Path[Index] == '}')
        {
            Start = Index + 1;
            break;
        }
    }

    const int32 Length = Path.Length() - Start;
    if ((Length == 1 && Path[Start] == '.') || (Length == 2 && Path[Start] == '.' && Path[Start + 1] == '.'))
    {
        return -1;
    }

    for (int32 Index = Start; Index < Path.Length(); ++Index)
    {
        if (Path[Index] == '.')
        {
            return Index;
        }
    }

    return -1;
}

static bool IsAbsolutePath(const FString& Path)
{
    return !Path.IsEmpty() && Path[0] == '/';
}

static bool IsPropertyPath(const FString& Path)
{
    return FindPropertyDot(Path) >= 0;
}

static bool IsRootOrPrimPath(const FString& Path)
{
    return !Path.IsEmpty() && !IsPropertyPath(Path);
}

// SdfPath::GetPathElementCount: the absolute root and . have none, and a property is an element of its own
static int32 CountElements(const FString& Path)
{
    if (Path.IsEmpty() || Path == TEXT("/") || Path == TEXT("."))
    {
        return 0;
    }

    int32 Count = IsAbsolutePath(Path) ? 0 : 1;
    for (int32 Index = 0; Index < Path.Length(); ++Index)
    {
        Count += Path[Index] == '/' ? 1 : 0;
    }

    return Count + (IsPropertyPath(Path) ? 1 : 0);
}

// SdfPath::HasPrefix: whole elements only, and never across absolute and relative paths
static bool HasPathPrefix(const FString& Path, const FString& Prefix)
{
    if (Prefix.IsEmpty() || Path.IsEmpty() || IsAbsolutePath(Path) != IsAbsolutePath(Prefix))
    {
        return false;
    }

    if (Prefix == TEXT("/") || Prefix == TEXT("."))
    {
        return true;
    }

    if (!Path.StartsWith(Prefix))
    {
        return false;
    }

    if (Path.Length() == Prefix.Length() || Prefix.Last() == '}')
    {
        return true;
    }

    const CHAR_T Next = Path[Prefix.Length()];
    return Next == '/' || Next == '.' || Next == '{' || Next == '[';
}

static FString GetParentPath(const FString& Path)
{
    const int32 Dot = FindPropertyDot(Path);
    if (Dot >= 0)
    {
        return Path.SubString(0, Dot);
    }

    // A variant selection's parent is its prim, and the parent of a prim under a selection is the selection
    if (!Path.IsEmpty() && Path.Last() == '}')
    {
        int32 Open = Path.Length() - 1;
        while (Open > 0 && Path[Open] != '{')
        {
            --Open;
        }

        return Path.SubString(0, Open);
    }

    for (int32 Index = Path.Length() - 1; Index >= 0; --Index)
    {
        if (Path[Index] == '}')
        {
            return Path.SubString(0, Index + 1);
        }

        if (Path[Index] == '/')
        {
            return Index == 0 ? FString(TEXT("/")) : Path.SubString(0, Index);
        }
    }

    return FString(TEXT("."));
}

// The name of a path's last element: its property's name, or its prim's
static FString GetElementName(const FString& Path)
{
    const int32 Dot = FindPropertyDot(Path);
    if (Dot >= 0)
    {
        return Path.SubString(Dot + 1, Path.Length() - Dot - 1);
    }

    int32 Start = 0;
    for (int32 Index = Path.Length() - 1; Index >= 0; --Index)
    {
        if (Path[Index] == '/' || Path[Index] == '}')
        {
            Start = Index + 1;
            break;
        }
    }

    return Path.SubString(Start, Path.Length() - Start);
}

// SdfPath::GetPrefixes(Count): the Count longest prefixes of an absolute path, the absolute root aside, shortest first
static TArray<FString> GetPrefixes(const FString& Path, int32 Count)
{
    TArray<FString> All;
    const int32 Dot     = FindPropertyDot(Path);
    const int32 PrimEnd = Dot >= 0 ? Dot : Path.Length();
    for (int32 Index = 1; Index <= PrimEnd; ++Index)
    {
        if ((Index == PrimEnd || Path[Index] == '/') && Index > 1)
        {
            All.Add(Path.SubString(0, Index));
        }
    }

    if (Dot >= 0)
    {
        All.Add(Path);
    }

    TArray<FString> Result;
    for (int32 Index = Math::Max(0, All.Size() - Count); Index < All.Size(); ++Index)
    {
        Result.Add(All[Index]);
    }

    return Result;
}

// SdfPath::MakeAbsolutePath: a relative path's elements applied to Anchor, ".." stepping up; empty when it steps above the root
static FString MakeAbsolutePath(const FString& Path, const FString& Anchor)
{
    if (Path.IsEmpty() || IsAbsolutePath(Path))
    {
        return Path;
    }

    const int32   Dot      = FindPropertyDot(Path);
    const FString PrimPart = Dot >= 0 ? Path.SubString(0, Dot) : Path;
    FString       Result   = Anchor;
    for (int32 Start = 0; Start <= PrimPart.Length();)
    {
        int32 End = Start;
        while (End < PrimPart.Length() && PrimPart[End] != '/')
        {
            ++End;
        }

        const FString Element = PrimPart.SubString(Start, End - Start);
        if (Element == TEXT(".."))
        {
            if (Result == TEXT("/"))
            {
                return FString();
            }

            Result = GetParentPath(Result);
        }
        else if (!Element.IsEmpty() && Element != TEXT("."))
        {
            Result = Result == TEXT("/") ? FString(TEXT("/")) + Element : Result + TEXT("/") + Element;
        }

        Start = End + 1;
    }

    if (Dot >= 0)
    {
        if (Result == TEXT("/"))
        {
            return FString();
        }

        Result += Path.SubString(Dot, Path.Length() - Dot);
    }

    return Result;
}

static FString AppendChildPath(const FString& Prefix, const FString& Name)
{
    if (Name == TEXT(".."))
    {
        if (Prefix == TEXT("."))
        {
            return FString(TEXT(".."));
        }

        bool bOnlyParents = !IsAbsolutePath(Prefix);
        for (int32 Index = 0; Index < Prefix.Length() && bOnlyParents; ++Index)
        {
            bOnlyParents = Prefix[Index] == '.' || Prefix[Index] == '/';
        }

        if (bOnlyParents)
        {
            return Prefix + TEXT("/..");
        }

        return Prefix == TEXT("/") ? FString() : GetParentPath(Prefix);
    }

    if (Prefix == TEXT("/"))
    {
        return FString(TEXT("/")) + Name;
    }

    return Prefix == TEXT(".") ? Name : Prefix + TEXT("/") + Name;
}

static FString AppendPropertyPath(const FString& Prefix, const FString& Name)
{
    if (Prefix == TEXT("/") || IsPropertyPath(Prefix))
    {
        return FString();
    }

    return Prefix + TEXT(".") + Name;
}

// Sdf_EvalQuotedString's escapes, which hold in unquoted arguments too
static FString EvaluateEscapes(const FString& Text, int32 Begin, int32 End)
{
    FString Result;
    for (int32 Index = Begin; Index < End; ++Index)
    {
        if (Text[Index] != '\\' || Index + 1 >= End)
        {
            Result.Append(Text[Index]);
            continue;
        }

        const CHAR_T Char = Text[++Index];
        switch (Char)
        {
            case 'a':  Result.Append(CHAR_T('\a')); break;
            case 'b':  Result.Append(CHAR_T('\b')); break;
            case 'f':  Result.Append(CHAR_T('\f')); break;
            case 'n':  Result.Append(CHAR_T('\n')); break;
            case 'r':  Result.Append(CHAR_T('\r')); break;
            case 't':  Result.Append(CHAR_T('\t')); break;
            case 'v':  Result.Append(CHAR_T('\v')); break;
            case 'x':
            {
                uint32 Value = 0;
                int32  Digits = 0;
                for (; Digits < 2 && Index + 1 < End; ++Digits)
                {
                    const CHAR_T Hex = Text[Index + 1];
                    const int32  Digit = Hex >= '0' && Hex <= '9' ? Hex - '0' : Hex >= 'a' && Hex <= 'f' ? Hex - 'a' + 10 : Hex >= 'A' && Hex <= 'F' ? Hex - 'A' + 10 : -1;
                    if (Digit < 0)
                    {
                        break;
                    }

                    Value = Value * 16 + Digit;
                    ++Index;
                }

                Result.Append(Digits > 0 ? static_cast<CHAR_T>(Value) : CHAR_T('x'));
                break;
            }

            default:
            {
                if (Char >= '0' && Char <= '7')
                {
                    uint32 Value = Char - '0';
                    for (int32 Digits = 1; Digits < 3 && Index + 1 < End && Text[Index + 1] >= '0' && Text[Index + 1] <= '7'; ++Digits)
                    {
                        Value = Value * 8 + (Text[++Index] - '0');
                    }

                    Result.Append(static_cast<CHAR_T>(Value));
                }
                else
                {
                    Result.Append(Char);
                }

                break;
            }
        }
    }

    return Result;
}

// TfStringify of a double: the shortest digits that read back, fixed from 1e-6 up to 1e15 and with an exponent outside that
static FString FormatDouble(double Value)
{
    if (std::isnan(Value))
    {
        return FString(TEXT("nan"));
    }

    if (std::isinf(Value))
    {
        return FString(Value < 0.0 ? TEXT("-inf") : TEXT("inf"));
    }

    if (Value == 0.0)
    {
        return FString(std::signbit(Value) ? TEXT("-0") : TEXT("0"));
    }

    char Buffer[64];
    const std::to_chars_result Converted = std::to_chars(Buffer, Buffer + sizeof(Buffer), std::fabs(Value), std::chars_format::scientific);
    const std::string Scientific(Buffer, Converted.ptr);
    const size_t      ExponentAt = Scientific.find('e');

    std::string Digits;
    for (size_t Index = 0; Index < ExponentAt; ++Index)
    {
        if (Scientific[Index] != '.')
        {
            Digits.push_back(Scientific[Index]);
        }
    }

    const int32 Exponent = std::atoi(Scientific.c_str() + ExponentAt + 1);
    std::string Text;
    if (Exponent >= -6 && Exponent < 15)
    {
        if (Exponent < 0)
        {
            Text = "0." + std::string(static_cast<size_t>(-Exponent - 1), '0') + Digits;
        }
        else if (static_cast<int32>(Digits.size()) <= Exponent + 1)
        {
            Text = Digits + std::string(static_cast<size_t>(Exponent + 1) - Digits.size(), '0');
        }
        else
        {
            Text = Digits.substr(0, static_cast<size_t>(Exponent + 1)) + "." + Digits.substr(static_cast<size_t>(Exponent + 1));
        }
    }
    else
    {
        Text = Digits.substr(0, 1) + (Digits.size() > 1 ? "." + Digits.substr(1) : std::string()) + "e" + std::to_string(Exponent);
    }

    return ToFString(Value < 0.0 ? "-" + Text : Text);
}

static bool HasCharacter(const FString& Text, CHAR_T Char)
{
    for (int32 Index = 0; Index < Text.Length(); ++Index)
    {
        if (Text[Index] == Char)
        {
            return true;
        }
    }

    return false;
}

// Sdf_FileIOUtility::Quote: double quotes unless the text holds one and no single quote, triple quotes around a newline
static FString QuoteString(const FString& Text)
{
    const CHAR_T Quote   = HasCharacter(Text, '"') && !HasCharacter(Text, '\'') ? CHAR_T('\'') : CHAR_T('"');
    const bool   bTriple = HasCharacter(Text, '\n');

    FString Result;
    for (int32 Count = bTriple ? 3 : 1; Count > 0; --Count)
    {
        Result.Append(Quote);
    }

    for (int32 Index = 0; Index < Text.Length(); ++Index)
    {
        const CHAR_T Char = Text[Index];
        if (Char == '\n')
        {
            Result += bTriple ? FString(TEXT("\n")) : FString(TEXT("\\n"));
        }
        else if (Char == '\r')
        {
            Result += TEXT("\\r");
        }
        else if (Char == '\t')
        {
            Result += TEXT("\\t");
        }
        else if (Char == '\\')
        {
            Result += TEXT("\\\\");
        }
        else if (Char == Quote)
        {
            Result.Append(CHAR_T('\\'));
            Result.Append(Quote);
        }
        else if (GetCharCode(Char) < 0x20 || GetCharCode(Char) == 0x7f)
        {
            static constexpr const char* HexDigits = "0123456789abcdef";
            Result += TEXT("\\x");
            Result.Append(static_cast<CHAR_T>(HexDigits[(GetCharCode(Char) >> 4) & 15]));
            Result.Append(static_cast<CHAR_T>(HexDigits[GetCharCode(Char) & 15]));
        }
        else
        {
            Result.Append(Char);
        }
    }

    for (int32 Count = bTriple ? 3 : 1; Count > 0; --Count)
    {
        Result.Append(Quote);
    }

    return Result;
}

// Sdf_FileIOUtility::StringFromVtValue of an argument: booleans as 1 and 0, and strings quoted
static FString FormatArg(const FUSDPredicateArg& Arg)
{
    switch (Arg.Type)
    {
        case EUSDPredicateArgType::Int:    return ToFString(std::to_string(Arg.Int));
        case EUSDPredicateArgType::Double: return FormatDouble(Arg.Double);
        case EUSDPredicateArgType::Bool:   return FString(Arg.Int != 0 ? TEXT("1") : TEXT("0"));
        default:                           return QuoteString(Arg.String);
    }
}

static bool AreArgsEqual(const TArray<FUSDPredicateArg>& Left, const TArray<FUSDPredicateArg>& Right)
{
    if (Left.Size() != Right.Size())
    {
        return false;
    }

    for (int32 Index = 0; Index < Left.Size(); ++Index)
    {
        const FUSDPredicateArg& A = Left[Index];
        const FUSDPredicateArg& B = Right[Index];
        if (A.Name != B.Name || A.Type != B.Type || A.Int != B.Int || A.String != B.String || !(A.Double == B.Double || (std::isnan(A.Double) && std::isnan(B.Double))))
        {
            return false;
        }
    }

    return true;
}

FUSDPredicateExpression FUSDPredicateExpression::MakeCall(FUSDPredicateCall&& Call)
{
    FUSDPredicateExpression Result;
    Result.Ops.Add(EUSDPredicateOp::Call);
    Result.Calls.Add(::Move(Call));
    return Result;
}

FUSDPredicateExpression FUSDPredicateExpression::MakeNot(FUSDPredicateExpression&& Right)
{
    FUSDPredicateExpression Result = ::Move(Right);
    Result.Ops.Add(EUSDPredicateOp::Not);
    return Result;
}

FUSDPredicateExpression FUSDPredicateExpression::MakeOp(EUSDPredicateOp Op, FUSDPredicateExpression&& Left, FUSDPredicateExpression&& Right)
{
    FUSDPredicateExpression Result;
    Result.Ops = ::Move(Right.Ops);
    Result.Ops.Append(Left.Ops);
    Result.Ops.Add(Op);
    Result.Calls = ::Move(Left.Calls);
    Result.Calls.Append(Right.Calls);
    return Result;
}

void FUSDPredicateExpression::WalkWithStack(TFunctionRef<void(const TArray<FStackEntry>&)> Logic, TFunctionRef<void(const FUSDPredicateCall&)> Call) const
{
    if (Ops.IsEmpty())
    {
        return;
    }

    int32 OpIndex   = Ops.Size() - 1;
    int32 CallIndex = 0;
    TArray<FStackEntry> Stack;
    Stack.Add({ Ops[OpIndex], 0 });
    while (!Stack.IsEmpty())
    {
        const EUSDPredicateOp Op = Stack.Last().Op;
        int32 End = 0;
        if (Op == EUSDPredicateOp::Call)
        {
            Call(Calls[CallIndex++]);
        }
        else
        {
            Logic(Stack);
            ++Stack.Last().Operand;
            End = Op == EUSDPredicateOp::Not ? 2 : 3;
        }

        if (Stack.Last().Operand == End)
        {
            Stack.Pop();
        }
        else
        {
            Stack.Add({ Ops[--OpIndex], 0 });
        }
    }
}

void FUSDPredicateExpression::Walk(TFunctionRef<void(EUSDPredicateOp, int32)> Logic, TFunctionRef<void(const FUSDPredicateCall&)> Call) const
{
    WalkWithStack([&Logic](const TArray<FStackEntry>& Stack) { Logic(Stack.Last().Op, Stack.Last().Operand); }, Call);
}

FString FUSDPredicateExpression::GetText() const
{
    FString Result;
    WalkWithStack([&Result](const TArray<FStackEntry>& Stack)
    {
        const EUSDPredicateOp Op = Stack.Last().Op;
        const int32 Operand = Stack.Last().Operand;
        bool bParenthesize = false;
        if (Stack.Size() >= 2)
        {
            const FStackEntry& Parent = Stack[Stack.Size() - 2];
            bParenthesize = Parent.Op < Op || (Parent.Op == Op && Parent.Operand == 2);
        }

        if (bParenthesize && Operand == 0)
        {
            Result.Append(CHAR_T('('));
        }

        if (Op == EUSDPredicateOp::Not ? Operand == 0 : Operand == 1)
        {
            Result += Op == EUSDPredicateOp::Not ? TEXT("not ") : Op == EUSDPredicateOp::ImpliedAnd ? TEXT(" ") : Op == EUSDPredicateOp::And ? TEXT(" and ") : TEXT(" or ");
        }

        if (bParenthesize && (Op == EUSDPredicateOp::Not ? Operand == 1 : Operand == 2))
        {
            Result.Append(CHAR_T(')'));
        }
    },
    [&Result](const FUSDPredicateCall& Call)
    {
        Result += Call.Name;
        if (Call.Kind == EUSDPredicateCallKind::Colon && !Call.Args.IsEmpty())
        {
            Result.Append(CHAR_T(':'));
            for (int32 Index = 0; Index < Call.Args.Size(); ++Index)
            {
                Result += Index > 0 ? TEXT(",") : TEXT("");
                Result += FormatArg(Call.Args[Index]);
            }
        }
        else if (Call.Kind == EUSDPredicateCallKind::Paren)
        {
            Result.Append(CHAR_T('('));
            for (int32 Index = 0; Index < Call.Args.Size(); ++Index)
            {
                Result += Index > 0 ? TEXT(", ") : TEXT("");
                if (!Call.Args[Index].Name.IsEmpty())
                {
                    Result += Call.Args[Index].Name + TEXT("=");
                }

                Result += FormatArg(Call.Args[Index]);
            }

            Result.Append(CHAR_T(')'));
        }
    });

    return Result;
}

bool FUSDPredicateExpression::operator==(const FUSDPredicateExpression& Other) const
{
    if (Ops.Size() != Other.Ops.Size() || Calls.Size() != Other.Calls.Size())
    {
        return false;
    }

    for (int32 Index = 0; Index < Ops.Size(); ++Index)
    {
        if (Ops[Index] != Other.Ops[Index])
        {
            return false;
        }
    }

    for (int32 Index = 0; Index < Calls.Size(); ++Index)
    {
        const FUSDPredicateCall& A = Calls[Index];
        const FUSDPredicateCall& B = Other.Calls[Index];
        if (A.Kind != B.Kind || A.Name != B.Name || !AreArgsEqual(A.Args, B.Args))
        {
            return false;
        }
    }

    return true;
}

static bool IsStretch(const FUSDPathPatternComponent& Component)
{
    return Component.Text.IsEmpty() && Component.PredicateIndex < 0;
}

void FUSDPathPattern::SetPrefix(const FString& InPrefix)
{
    if (!Components.IsEmpty() ? !IsRootOrPrimPath(InPrefix) : InPrefix.IsEmpty())
    {
        return;
    }

    Prefix = InPrefix;
    if (Components.IsEmpty())
    {
        bProperty = IsPropertyPath(Prefix);
    }
}

void FUSDPathPattern::AppendChild(const FString& Text, FUSDPredicateExpression&& Predicate)
{
    if (bProperty || (Text.IsEmpty() && Predicate.IsEmpty() && HasTrailingStretch()))
    {
        return;
    }

    if (Prefix.IsEmpty())
    {
        Prefix = FString(TEXT("."));
    }

    const bool bLiteral = IsIdentifier(Text);
    if ((bLiteral || Text == TEXT("..")) && Predicate.IsEmpty() && Components.IsEmpty())
    {
        Prefix = AppendChildPath(Prefix, Text);
        return;
    }

    FUSDPathPatternComponent& Component = Components.Emplace();
    Component.Text     = Text;
    Component.bLiteral = bLiteral;
    if (!Predicate.IsEmpty())
    {
        Component.PredicateIndex = Predicates.Size();
        Predicates.Add(::Move(Predicate));
    }
}

void FUSDPathPattern::AppendProperty(const FString& Text, FUSDPredicateExpression&& Predicate)
{
    if (bProperty || (Text.IsEmpty() && Predicate.IsEmpty()))
    {
        return;
    }

    if (Prefix.IsEmpty())
    {
        Prefix = FString(TEXT("."));
    }

    const bool bLiteral = IsNamespacedIdentifier(Text);
    if (bLiteral && Predicate.IsEmpty() && Components.IsEmpty())
    {
        Prefix = AppendPropertyPath(Prefix, Text);
    }
    else
    {
        if (HasTrailingStretch())
        {
            AppendChild(FString(TEXT("*")), FUSDPredicateExpression());
        }

        FUSDPathPatternComponent& Component = Components.Emplace();
        Component.Text     = Text;
        Component.bLiteral = bLiteral;
        if (!Predicate.IsEmpty())
        {
            Component.PredicateIndex = Predicates.Size();
            Predicates.Add(::Move(Predicate));
        }
    }

    bProperty = true;
}

void FUSDPathPattern::AppendStretchIfPossible()
{
    if (!bProperty && !HasTrailingStretch())
    {
        AppendChild(FString(), FUSDPredicateExpression());
    }
}

bool FUSDPathPattern::HasLeadingStretch() const
{
    return Prefix == TEXT("/") && !Components.IsEmpty() && IsStretch(Components[0]);
}

bool FUSDPathPattern::HasTrailingStretch() const
{
    return !bProperty && !Components.IsEmpty() && IsStretch(Components.Last());
}

FString FUSDPathPattern::GetText() const
{
    FString Result;
    if (Prefix == TEXT("."))
    {
        if (Components.IsEmpty() || IsStretch(Components[0]))
        {
            Result = FString(TEXT("."));
        }
    }
    else
    {
        Result = Prefix;
    }

    const bool bRoot = Prefix == TEXT("/");
    for (int32 Index = 0; Index < Components.Size(); ++Index)
    {
        const FUSDPathPatternComponent& Component = Components[Index];
        if (IsStretch(Component))
        {
            Result += Index == 0 && bRoot ? TEXT("/") : TEXT("//");
            continue;
        }

        if (Index + 1 == Components.Size() && bProperty)
        {
            Result.Append(CHAR_T('.'));
        }
        else if (!Result.IsEmpty() && Result.Last() != '/')
        {
            Result.Append(CHAR_T('/'));
        }

        Result += Component.Text;
        if (Component.PredicateIndex >= 0)
        {
            Result += FString(TEXT("{")) + Predicates[Component.PredicateIndex].GetText() + TEXT("}");
        }
    }

    return Result;
}

bool FUSDPathPattern::operator==(const FUSDPathPattern& Other) const
{
    if (Prefix != Other.Prefix || bProperty != Other.bProperty || Components.Size() != Other.Components.Size() || Predicates.Size() != Other.Predicates.Size())
    {
        return false;
    }

    for (int32 Index = 0; Index < Components.Size(); ++Index)
    {
        const FUSDPathPatternComponent& A = Components[Index];
        const FUSDPathPatternComponent& B = Other.Components[Index];
        if (A.Text != B.Text || A.PredicateIndex != B.PredicateIndex || A.bLiteral != B.bLiteral)
        {
            return false;
        }
    }

    for (int32 Index = 0; Index < Predicates.Size(); ++Index)
    {
        if (!(Predicates[Index] == Other.Predicates[Index]))
        {
            return false;
        }
    }

    return true;
}

// The two expression builders, each a stack of groups whose operators reduce by precedence as Sdf's parser builders reduce them
class FPredicateBuilder
{
public:
    FPredicateBuilder()
    {
        Groups.Emplace();
    }

    void PushOp(EUSDPredicateOp Op)
    {
        FGroup& Group = Groups.Last();
        while (!Group.Ops.IsEmpty() && (Group.Ops.Last() < Op || (Group.Ops.Last() == Op && Op != EUSDPredicateOp::Not)))
        {
            Reduce(Group);
        }

        Group.Ops.Add(Op);
    }

    void SetFunctionName(const FString& Name)
    {
        FunctionName = Name;
    }

    void SetKeywordName(const FString& Name)
    {
        KeywordName = Name;
    }

    void PushCall(EUSDPredicateCallKind Kind)
    {
        FUSDPredicateCall Call;
        Call.Kind = Kind;
        Call.Name = FunctionName;
        Call.Args = ::Move(FunctionArgs);
        FunctionName = FString();
        FunctionArgs = TArray<FUSDPredicateArg>();
        Groups.Last().Expressions.Add(FUSDPredicateExpression::MakeCall(::Move(Call)));
    }

    void AddArg(FUSDPredicateArg&& Arg)
    {
        Arg.Name = KeywordName;
        KeywordName = FString();
        FunctionArgs.Add(::Move(Arg));
    }

    void OpenGroup()
    {
        Groups.Emplace();
    }

    void CloseGroup()
    {
        FUSDPredicateExpression Inner = Finish(Groups.Last());
        Groups.Pop();
        Groups.Last().Expressions.Add(::Move(Inner));
    }

    FUSDPredicateExpression Finish()
    {
        return Finish(Groups.Last());
    }

private:
    struct FGroup
    {
        TArray<EUSDPredicateOp>         Ops;
        TArray<FUSDPredicateExpression> Expressions;
    };

    void Reduce(FGroup& Group)
    {
        const EUSDPredicateOp Op = Group.Ops.Last();
        Group.Ops.Pop();
        FUSDPredicateExpression Right = ::Move(Group.Expressions.Last());
        Group.Expressions.Pop();
        if (Op == EUSDPredicateOp::Not)
        {
            Group.Expressions.Add(FUSDPredicateExpression::MakeNot(::Move(Right)));
            return;
        }

        FUSDPredicateExpression Left = ::Move(Group.Expressions.Last());
        Group.Expressions.Pop();
        Group.Expressions.Add(FUSDPredicateExpression::MakeOp(Op, ::Move(Left), ::Move(Right)));
    }

    FUSDPredicateExpression Finish(FGroup& Group)
    {
        while (!Group.Ops.IsEmpty())
        {
            Reduce(Group);
        }

        FUSDPredicateExpression Result = Group.Expressions.IsEmpty() ? FUSDPredicateExpression() : ::Move(Group.Expressions.Last());
        Group.Expressions.Clear();
        return Result;
    }

    TArray<FGroup>           Groups;
    FString                  FunctionName;
    FString                  KeywordName;
    TArray<FUSDPredicateArg> FunctionArgs;
};

class FPathBuilder
{
public:
    FPathBuilder()
    {
        Groups.Emplace();
    }

    void PushOp(EUSDPathExpressionOp Op)
    {
        FGroup& Group = Groups.Last();
        while (!Group.Ops.IsEmpty() && Group.Ops.Last() <= Op)
        {
            Reduce(Group);
        }

        Group.Ops.Add(Op);
    }

    void Push(FUSDPathExpression&& Expression)
    {
        Groups.Last().Expressions.Add(::Move(Expression));
    }

    void OpenGroup()
    {
        Groups.Emplace();
    }

    void CloseGroup()
    {
        FUSDPathExpression Inner = Finish(Groups.Last());
        Groups.Pop();
        Groups.Last().Expressions.Add(::Move(Inner));
    }

    FUSDPathExpression Finish()
    {
        return Finish(Groups.Last());
    }

private:
    struct FGroup
    {
        TArray<EUSDPathExpressionOp> Ops;
        TArray<FUSDPathExpression>   Expressions;
    };

    void Reduce(FGroup& Group)
    {
        const EUSDPathExpressionOp Op = Group.Ops.Last();
        Group.Ops.Pop();
        FUSDPathExpression Right = ::Move(Group.Expressions.Last());
        Group.Expressions.Pop();
        if (Op == EUSDPathExpressionOp::Complement)
        {
            Group.Expressions.Add(FUSDPathExpression::MakeComplement(::Move(Right)));
            return;
        }

        FUSDPathExpression Left = ::Move(Group.Expressions.Last());
        Group.Expressions.Pop();
        Group.Expressions.Add(FUSDPathExpression::MakeOp(Op, ::Move(Left), ::Move(Right)));
    }

    FUSDPathExpression Finish(FGroup& Group)
    {
        while (!Group.Ops.IsEmpty())
        {
            Reduce(Group);
        }

        FUSDPathExpression Result = Group.Expressions.IsEmpty() ? FUSDPathExpression() : ::Move(Group.Expressions.Last());
        Group.Expressions.Clear();
        return Result;
    }

    TArray<FGroup> Groups;
};

// Groups in groups deeper than this are refused
static constexpr int32 MAX_GROUP_DEPTH = 128;

// A recursive descent over SdfPathExpression's PEG grammar, its ordered choices and lookaheads kept: a lookahead runs with its actions off,
// and a failure after a committing point, where the grammar says must, stops the parse with its message. Inside a lookahead what's looked for
// next is taken where it's found, as looking for it first would double the work with every group it's in
class FPathExpressionParser
{
public:
    explicit FPathExpressionParser(const FString& InText)
        : Text(InText)
    {
    }

    bool Parse(FUSDPathExpression& OutExpression, FString& OutError)
    {
        SkipBlanks();
        if (!ParsePathExpression())
        {
            Fail(TEXT("expected path expression"));
            OutError = Error;
            return false;
        }

        SkipBlanks();
        if (Position < Text.Length() && Peek() != '\n' && !(Peek() == '\r' && Peek(1) == '\n'))
        {
            Fail(TEXT("expected end of path expression"));
            OutError = Error;
            return false;
        }

        OutExpression = PathBuilder.Finish();
        return true;
    }

private:
    CHAR_T Peek(int32 Offset = 0) const
    {
        return Position + Offset < Text.Length() ? Text[Position + Offset] : CHAR_T(0);
    }

    bool Fail(const CHAR_T* Message)
    {
        if (!bFailed)
        {
            bFailed = true;
            Error = FString::Printf(TEXT("%s at character %d"), Message, Position + 1);
        }

        return false;
    }

    void SkipBlanks()
    {
        while (IsBlank(Peek()))
        {
            ++Position;
        }
    }

    bool Lookahead(TFunctionRef<bool()> Rule)
    {
        const int32 Saved = Position;
        const bool  bSavedActions = bActions;
        bActions = false;
        const bool bMatched = Rule();
        bActions = bSavedActions;
        Position = Saved;
        return bMatched && !bFailed;
    }

    bool MatchKeyword(const char* Word)
    {
        int32 Length = 0;
        while (Word[Length])
        {
            if (Peek(Length) != static_cast<CHAR_T>(Word[Length]))
            {
                return false;
            }

            ++Length;
        }

        if (IsIdentifierOther(Peek(Length)))
        {
            return false;
        }

        Position += Length;
        return true;
    }

    bool SkipIdentifier()
    {
        if (!IsIdentifierFirst(Peek()))
        {
            return false;
        }

        while (IsIdentifierOther(Peek()))
        {
            ++Position;
        }

        return true;
    }

    // An identifier other than the reserved words, as a function name or an argument's keyword
    bool ReadName(FString& OutName)
    {
        const int32 Start = Position;
        if (!SkipIdentifier())
        {
            return false;
        }

        OutName = Text.SubString(Start, Position - Start);
        if (OutName == TEXT("not") || OutName == TEXT("and") || OutName == TEXT("or") || OutName == TEXT("inf") || OutName == TEXT("true") || OutName == TEXT("false"))
        {
            Position = Start;
            return false;
        }

        return true;
    }

    bool SkipDigits()
    {
        const int32 Start = Position;
        while (Peek() >= '0' && Peek() <= '9')
        {
            ++Position;
        }

        return Position > Start;
    }

    bool ParsePathExpression()
    {
        if (!ParsePathFactor())
        {
            return false;
        }

        for (;;)
        {
            const int32 Saved = Position;
            SkipBlanks();
            const CHAR_T Op = Peek();
            if (Op == '+' || Op == '&' || Op == '-')
            {
                ++Position;
                if (bActions)
                {
                    PathBuilder.PushOp(Op == '+' ? EUSDPathExpressionOp::Union : Op == '&' ? EUSDPathExpressionOp::Intersection : EUSDPathExpressionOp::Difference);
                }

                SkipBlanks();
                if (!ParsePathFactor())
                {
                    return Fail(TEXT("expected path expression after operator"));
                }

                continue;
            }

            Position = Saved;
            if (IsBlank(Peek()) && !bActions)
            {
                SkipBlanks();
                if (ParsePathFactor())
                {
                    continue;
                }

                Position = Saved;
            }
            else if (IsBlank(Peek()) && Lookahead([this]() { SkipBlanks(); return ParsePathFactor(); }))
            {
                SkipBlanks();
                PathBuilder.PushOp(EUSDPathExpressionOp::ImpliedUnion);
                if (!ParsePathFactor())
                {
                    return false;
                }

                continue;
            }

            return !bFailed;
        }
    }

    bool ParsePathFactor()
    {
        const int32 Saved = Position;
        SkipBlanks();
        if (Peek() == '~')
        {
            ++Position;
            if (bActions)
            {
                PathBuilder.PushOp(EUSDPathExpressionOp::Complement);
            }

            SkipBlanks();
        }
        else
        {
            Position = Saved;
        }

        return ParsePathAtom();
    }

    bool ParsePathAtom()
    {
        if (ParseExpressionReference())
        {
            return true;
        }

        if (!bFailed && ParsePathPattern())
        {
            return true;
        }

        if (bFailed || Peek() != '(')
        {
            return false;
        }

        ++Position;
        if (++GroupDepth > MAX_GROUP_DEPTH)
        {
            return Fail(TEXT("groups nested too deep"));
        }

        if (bActions)
        {
            PathBuilder.OpenGroup();
        }

        SkipBlanks();
        if (!ParsePathExpression())
        {
            return Fail(TEXT("expected path expression after '('"));
        }

        SkipBlanks();
        if (Peek() != ')')
        {
            return Fail(TEXT("expected ')' to close expression group"));
        }

        ++Position;
        --GroupDepth;
        if (bActions)
        {
            PathBuilder.CloseGroup();
        }

        return true;
    }

    bool ParseExpressionReference()
    {
        if (Peek() != '%')
        {
            return false;
        }

        if (Peek(1) == '_' && !IsIdentifierOther(Peek(2)) && Peek(2) != ':')
        {
            Position += 2;
            if (bActions)
            {
                FUSDExpressionReference Weaker;
                Weaker.Name = FString(TEXT("_"));
                PathBuilder.Push(FUSDPathExpression::MakeAtom(::Move(Weaker)));
            }

            return true;
        }

        ++Position;
        const int32 Start = Position;
        if (!ParseReferencePath())
        {
            return false;
        }

        if (bActions)
        {
            int32 Colon = Position - 1;
            while (Colon > Start && Text[Colon] != ':')
            {
                --Colon;
            }

            FUSDExpressionReference Reference;
            Reference.Path = Text.SubString(Start, Colon - Start);
            Reference.Name = Text.SubString(Colon + 1, Position - Colon - 1);
            PathBuilder.Push(FUSDPathExpression::MakeAtom(::Move(Reference)));
        }

        return true;
    }

    bool ParseReferencePath()
    {
        if (Peek() == '/')
        {
            ++Position;
            return ParseReferencePathAndName() || Fail(TEXT("expected expression reference path after '/'"));
        }

        if (Peek() == '.' && Peek(1) == '.')
        {
            Position += 2;
            while (Peek() == '/' && Peek(1) == '.' && Peek(2) == '.')
            {
                Position += 3;
            }
        }

        if (Peek() == '/')
        {
            ++Position;
            return ParseReferencePathAndName() || Fail(TEXT("expected expression reference path after '/'"));
        }

        return ParseReferenceName() || Fail(TEXT("expected ':' and a collection name"));
    }

    bool ParseReferencePathAndName()
    {
        if (!SkipIdentifier())
        {
            return false;
        }

        while (Peek() == '/')
        {
            ++Position;
            if (!SkipIdentifier())
            {
                return Fail(TEXT("expected identifier"));
            }
        }

        return ParseReferenceName();
    }

    bool ParseReferenceName()
    {
        if (Peek() != ':')
        {
            return false;
        }

        ++Position;
        return SkipIdentifier() || Fail(TEXT("expected identifier"));
    }

    bool ParsePathPattern()
    {
        if (bActions)
        {
            Pattern = FUSDPathPattern();
        }

        const CHAR_T First = Peek();
        if (First == '/')
        {
            if (bActions)
            {
                Pattern.SetPrefix(FString(TEXT("/")));
            }

            if (Peek(1) == '/')
            {
                Position += 2;
                if (bActions)
                {
                    Pattern.AppendStretchIfPossible();
                }
            }
            else
            {
                ++Position;
            }

            if (!ParsePatternElements() && bFailed)
            {
                return false;
            }
        }
        else if (First == '.' && Peek(1) == '.')
        {
            Position += 2;
            AppendParent();
            while (Peek() == '/' && Peek(1) == '.' && Peek(2) == '.')
            {
                Position += 3;
                AppendParent();
            }

            if (Peek() == '/' && Peek(1) == '/')
            {
                Position += 2;
                if (bActions)
                {
                    Pattern.AppendStretchIfPossible();
                }

                if (!ParsePatternElements() && bFailed)
                {
                    return false;
                }
            }
            else if (Peek() == '/')
            {
                ++Position;
                if (!ParsePatternElements())
                {
                    return Fail(TEXT("expected path pattern element after '/'"));
                }
            }
        }
        else if (!ParsePatternElements())
        {
            if (bFailed || First != '.')
            {
                return false;
            }

            ++Position;
            if (bActions)
            {
                Pattern.SetPrefix(FString(TEXT(".")));
            }

            if (Peek() == '/' && Peek(1) == '/')
            {
                Position += 2;
                if (bActions)
                {
                    Pattern.AppendStretchIfPossible();
                }

                if (!ParsePatternElements() && bFailed)
                {
                    return false;
                }
            }
        }

        if (bActions)
        {
            PathBuilder.Push(FUSDPathExpression::MakeAtom(::Move(Pattern)));
            Pattern = FUSDPathPattern();
        }

        return true;
    }

    void AppendParent()
    {
        if (bActions)
        {
            Pattern.AppendChild(FString(TEXT("..")), FUSDPredicateExpression());
        }
    }

    bool ParsePatternElements()
    {
        if (!ParseElement(false))
        {
            return false;
        }

        for (;;)
        {
            if (Peek() == '/' && Peek(1) == '/')
            {
                if (!Lookahead([this]() { Position += 2; return ParseElement(false); }))
                {
                    if (bFailed)
                    {
                        return false;
                    }

                    break;
                }

                Position += 2;
                if (bActions)
                {
                    Pattern.AppendStretchIfPossible();
                }

                if (!ParseElement(false))
                {
                    return false;
                }

                continue;
            }

            if (Peek() == '/')
            {
                ++Position;
                if (!ParseElement(false))
                {
                    return Fail(TEXT("expected path pattern element"));
                }

                continue;
            }

            break;
        }

        if (Peek() == '.')
        {
            ++Position;
            if (!ParseElement(true))
            {
                return Fail(TEXT("expected property pattern element after '.'"));
            }
        }
        else if (Peek() == '/' && Peek(1) == '/')
        {
            Position += 2;
            if (bActions)
            {
                Pattern.AppendStretchIfPossible();
            }
        }

        return true;
    }

    // A prim or property element: a name or glob, a braced predicate after it or alone
    bool ParseElement(bool bProperty)
    {
        const int32 Start = Position;
        FString     ElementText;
        if (ParseWildcard(bProperty))
        {
            ElementText = Text.SubString(Start, Position - Start);
        }
        else if (bFailed || Peek() != '{')
        {
            return false;
        }

        FUSDPredicateExpression ElementPredicate;
        if (Peek() == '{' && !ParseBracedPredicate(ElementPredicate))
        {
            return false;
        }

        if (bActions)
        {
            if (bProperty)
            {
                Pattern.AppendProperty(ElementText, ::Move(ElementPredicate));
            }
            else
            {
                Pattern.AppendChild(ElementText, ::Move(ElementPredicate));
            }
        }

        return true;
    }

    bool ParseWildcard(bool bProperty)
    {
        const int32 Start = Position;
        for (;;)
        {
            const CHAR_T Char = Peek();
            if (Char == '[')
            {
                ++Position;
                const int32 ClassStart = Position;
                while (IsIdentifierOther(Peek()) || Peek() == '!' || Peek() == '-' || Peek() == '?' || Peek() == '*')
                {
                    ++Position;
                }

                if (Position == ClassStart)
                {
                    return Fail(TEXT("expected characters in bracket class"));
                }

                if (Peek() != ']')
                {
                    return Fail(TEXT("expected ']' to close bracket class"));
                }

                ++Position;
            }
            else if (IsIdentifierOther(Char) || Char == '?' || Char == '*' || (bProperty && Char == ':'))
            {
                ++Position;
            }
            else
            {
                break;
            }
        }

        return Position > Start;
    }

    bool ParseBracedPredicate(FUSDPredicateExpression& OutPredicate)
    {
        ++Position;
        if (bActions)
        {
            Predicate = FPredicateBuilder();
        }

        SkipBlanks();
        if (!ParsePredicateExpression())
        {
            return Fail(TEXT("expected predicate expression"));
        }

        if (bActions)
        {
            OutPredicate = Predicate.Finish();
        }

        SkipBlanks();
        if (Peek() != '}')
        {
            return Fail(TEXT("expected '}' to close predicate expression"));
        }

        ++Position;
        return true;
    }

    bool ParsePredicateExpression()
    {
        if (!ParsePredicateFactor())
        {
            return false;
        }

        for (;;)
        {
            const int32 Saved = Position;
            SkipBlanks();
            const bool bAnd = MatchKeyword("and");
            if (bAnd || MatchKeyword("or"))
            {
                if (bActions)
                {
                    Predicate.PushOp(bAnd ? EUSDPredicateOp::And : EUSDPredicateOp::Or);
                }

                SkipBlanks();
                if (!ParsePredicateFactor())
                {
                    return Fail(TEXT("expected predicate expression after operator"));
                }

                continue;
            }

            Position = Saved;
            if (IsBlank(Peek()) && !bActions)
            {
                SkipBlanks();
                if (ParsePredicateFactor())
                {
                    continue;
                }

                Position = Saved;
            }
            else if (IsBlank(Peek()) && Lookahead([this]() { SkipBlanks(); return ParsePredicateFactor(); }))
            {
                SkipBlanks();
                Predicate.PushOp(EUSDPredicateOp::ImpliedAnd);
                if (!ParsePredicateFactor())
                {
                    return false;
                }

                continue;
            }

            return !bFailed;
        }
    }

    bool ParsePredicateFactor()
    {
        const int32 Saved = Position;
        SkipBlanks();
        if (MatchKeyword("not"))
        {
            if (bActions)
            {
                Predicate.PushOp(EUSDPredicateOp::Not);
            }

            for (;;)
            {
                const int32 Before = Position;
                if (!IsBlank(Peek()))
                {
                    break;
                }

                SkipBlanks();
                if (!MatchKeyword("not"))
                {
                    Position = Before;
                    break;
                }

                if (bActions)
                {
                    Predicate.PushOp(EUSDPredicateOp::Not);
                }
            }

            SkipBlanks();
        }
        else
        {
            Position = Saved;
        }

        return ParsePredicateAtom();
    }

    bool ParsePredicateAtom()
    {
        FString Name;
        if (ReadName(Name))
        {
            if (bActions)
            {
                Predicate.SetFunctionName(Name);
            }

            if (Peek() == ':')
            {
                ++Position;
                if (!ParseArgValue())
                {
                    return Fail(TEXT("expected argument list after ':'"));
                }

                while (Peek() == ',')
                {
                    ++Position;
                    if (!ParseArgValue())
                    {
                        return Fail(TEXT("expected argument value after ','"));
                    }
                }

                if (bActions)
                {
                    Predicate.PushCall(EUSDPredicateCallKind::Colon);
                }

                return true;
            }

            const int32 AfterName = Position;
            SkipBlanks();
            if (Peek() == '(')
            {
                ++Position;
                SkipBlanks();
                if (!ParseParenArgs())
                {
                    return false;
                }

                SkipBlanks();
                if (Peek() != ')')
                {
                    return Fail(TEXT("expected ')' to close function call"));
                }

                ++Position;
                if (bActions)
                {
                    Predicate.PushCall(EUSDPredicateCallKind::Paren);
                }

                return true;
            }

            Position = AfterName;
            if (bActions)
            {
                Predicate.PushCall(EUSDPredicateCallKind::Bare);
            }

            return true;
        }

        if (Peek() != '(')
        {
            return false;
        }

        ++Position;
        if (++GroupDepth > MAX_GROUP_DEPTH)
        {
            return Fail(TEXT("groups nested too deep"));
        }

        if (bActions)
        {
            Predicate.OpenGroup();
        }

        SkipBlanks();
        if (!ParsePredicateExpression())
        {
            return Fail(TEXT("expected predicate expression after '('"));
        }

        SkipBlanks();
        if (Peek() != ')')
        {
            return Fail(TEXT("expected ')' to close predicate expression group"));
        }

        ++Position;
        --GroupDepth;
        if (bActions)
        {
            Predicate.CloseGroup();
        }

        return true;
    }

    bool SkipComma()
    {
        const int32 Saved = Position;
        SkipBlanks();
        if (Peek() != ',')
        {
            Position = Saved;
            return false;
        }

        ++Position;
        SkipBlanks();
        return true;
    }

    bool IsKeywordPrefix()
    {
        const int32 Saved = Position;
        FString     Name;
        bool        bPrefix = ReadName(Name);
        if (bPrefix)
        {
            SkipBlanks();
            bPrefix = Peek() == '=';
        }

        Position = Saved;
        return bPrefix;
    }

    // Positional arguments then keyword ones; an empty unquoted string is an argument, so f() has one
    bool ParseParenArgs()
    {
        if (!IsKeywordPrefix())
        {
            if (!ParseArgValue())
            {
                return false;
            }

            for (;;)
            {
                const int32 Saved = Position;
                if (!SkipComma())
                {
                    return true;
                }

                if (IsKeywordPrefix())
                {
                    Position = Saved;
                    break;
                }

                if (!ParseArgValue())
                {
                    return false;
                }
            }

            if (!SkipComma())
            {
                return true;
            }

            return ParseKeywordArgs() || Fail(TEXT("expected keyword argument after ','"));
        }

        return ParseKeywordArgs() || !bFailed;
    }

    bool ParseKeywordArgs()
    {
        if (!ParseKeywordArg())
        {
            return false;
        }

        while (SkipComma())
        {
            if (!ParseKeywordArg())
            {
                return Fail(TEXT("expected keyword argument after ','"));
            }
        }

        return true;
    }

    bool ParseKeywordArg()
    {
        const int32 Saved = Position;
        FString     Name;
        if (!ReadName(Name))
        {
            return false;
        }

        SkipBlanks();
        if (Peek() != '=')
        {
            Position = Saved;
            return false;
        }

        ++Position;
        SkipBlanks();
        if (bActions)
        {
            Predicate.SetKeywordName(Name);
        }

        return ParseArgValue() || Fail(TEXT("expected argument value after '='"));
    }

    void AddArg(FUSDPredicateArg&& Arg)
    {
        if (bActions)
        {
            Predicate.AddArg(::Move(Arg));
        }
    }

    // A float, then an integer that fits in 64 bits, then true or false, then a quoted or unquoted string, which may be empty
    bool ParseArgValue()
    {
        const int32 Start = Position;
        FUSDPredicateArg Arg;

        const bool bNegative = Peek() == '-';
        Position += bNegative ? 1 : 0;
        if (MatchKeyword("inf"))
        {
            Arg.Type   = EUSDPredicateArgType::Double;
            Arg.Double = bNegative ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity();
            AddArg(::Move(Arg));
            return true;
        }

        if (SkipDigits())
        {
            bool bFloat = false;
            if (Peek() == '.')
            {
                ++Position;
                if (!SkipDigits())
                {
                    return Fail(TEXT("expected digits"));
                }

                bFloat = true;
                if (!ParseExponent() && bFailed)
                {
                    return false;
                }
            }
            else
            {
                bFloat = ParseExponent();
                if (bFailed)
                {
                    return false;
                }
            }

            const std::string Number = ToAscii(Text, Start, Position);
            if (bFloat)
            {
                // A float too large or small to hold reads as TfStringToDouble reads it, as infinity or zero
                Arg.Type = EUSDPredicateArgType::Double;
                if (std::from_chars(Number.data(), Number.data() + Number.size(), Arg.Double).ec == std::errc::result_out_of_range)
                {
                    const size_t Exponent = Number.find_first_of("eE");
                    const bool   bTiny    = Exponent != std::string::npos && Number[Exponent + 1] == '-';
                    Arg.Double = bTiny ? 0.0 : std::numeric_limits<double>::infinity();
                    Arg.Double = bNegative ? -Arg.Double : Arg.Double;
                }

                AddArg(::Move(Arg));
                return true;
            }

            const std::from_chars_result Parsed = std::from_chars(Number.data(), Number.data() + Number.size(), Arg.Int);
            if (Parsed.ec == std::errc())
            {
                Arg.Type = EUSDPredicateArgType::Int;
                AddArg(::Move(Arg));
                return true;
            }
        }

        Position = Start;
        const bool bTrue = MatchKeyword("true");
        if (bTrue || MatchKeyword("false"))
        {
            Arg.Type = EUSDPredicateArgType::Bool;
            Arg.Int  = bTrue ? 1 : 0;
            AddArg(::Move(Arg));
            return true;
        }

        Arg.Type = EUSDPredicateArgType::String;
        const CHAR_T Quote = Peek();
        if (Quote == '"' || Quote == '\'')
        {
            ++Position;
            const int32 Inner = Position;
            while (Peek() != Quote)
            {
                if (Peek() == '\\')
                {
                    const CHAR_T Escaped = Peek(1);
                    if (Escaped != Quote && Escaped != '\\' && Escaped != 'b' && Escaped != 'f' && Escaped != 'n' && Escaped != 'r' && Escaped != 't')
                    {
                        ++Position;
                        return Fail(TEXT("expected escape character after '\\'"));
                    }

                    Position += 2;
                }
                else if (Position >= Text.Length() || GetCharCode(Peek()) < 0x20)
                {
                    return Fail(TEXT("expected the string's closing quote"));
                }
                else
                {
                    ++Position;
                }
            }

            Arg.String = EvaluateEscapes(Text, Inner, Position);
            ++Position;
            AddArg(::Move(Arg));
            return true;
        }

        while (IsUnquotedCharacter(Peek()))
        {
            ++Position;
        }

        Arg.String = EvaluateEscapes(Text, Start, Position);
        AddArg(::Move(Arg));
        return true;
    }

    bool ParseExponent()
    {
        if (Peek() != 'e' && Peek() != 'E')
        {
            return false;
        }

        ++Position;
        if (Peek() == '-' || Peek() == '+')
        {
            ++Position;
        }

        return SkipDigits() || Fail(TEXT("expected digits"));
    }

    const FString&    Text;
    int32             Position = 0;
    int32             GroupDepth = 0;
    bool              bFailed = false;
    bool              bActions = true;
    FString           Error;
    FPathBuilder      PathBuilder;
    FUSDPathPattern   Pattern;
    FPredicateBuilder Predicate;
};

bool FUSDPathExpression::Parse(const FString& Text, FUSDPathExpression& OutExpression, FString& OutError)
{
    OutExpression = FUSDPathExpression();
    if (Text.IsEmpty())
    {
        return true;
    }

    FPathExpressionParser Parser(Text);
    return Parser.Parse(OutExpression, OutError);
}

FUSDPathExpression FUSDPathExpression::Everything()
{
    FUSDPathPattern Pattern;
    Pattern.SetPrefix(FString(TEXT("/")));
    Pattern.AppendStretchIfPossible();
    return MakeAtom(::Move(Pattern));
}

FUSDPathExpression FUSDPathExpression::MakeComplement(FUSDPathExpression&& Right)
{
    if (Right == Everything())
    {
        return FUSDPathExpression();
    }

    if (Right.IsEmpty())
    {
        return Everything();
    }

    FUSDPathExpression Result = ::Move(Right);
    if (Result.Ops.Last() == EUSDPathExpressionOp::Complement)
    {
        Result.Ops.Pop();
    }
    else
    {
        Result.Ops.Add(EUSDPathExpressionOp::Complement);
    }

    return Result;
}

FUSDPathExpression FUSDPathExpression::MakeOp(EUSDPathExpressionOp Op, FUSDPathExpression&& Left, FUSDPathExpression&& Right)
{
    const FUSDPathExpression All = Everything();
    if (Op == EUSDPathExpressionOp::Difference && (Left.IsEmpty() || Right.IsEmpty() || Left == All || Right == All))
    {
        Op    = EUSDPathExpressionOp::Intersection;
        Right = MakeComplement(::Move(Right));
    }

    const bool bIntersection = Op == EUSDPathExpressionOp::Intersection;
    if (Left.IsEmpty())
    {
        return bIntersection ? FUSDPathExpression() : ::Move(Right);
    }

    if (Right.IsEmpty())
    {
        return bIntersection ? FUSDPathExpression() : ::Move(Left);
    }

    if (Left == All)
    {
        return bIntersection ? ::Move(Right) : All;
    }

    if (Right == All)
    {
        return bIntersection ? ::Move(Left) : All;
    }

    FUSDPathExpression Result;
    Result.Ops = ::Move(Right.Ops);
    Result.Ops.Append(Left.Ops);
    Result.Ops.Add(Op);
    Result.References = ::Move(Left.References);
    Result.References.Append(Right.References);
    Result.Patterns = ::Move(Left.Patterns);
    Result.Patterns.Append(Right.Patterns);
    return Result;
}

FUSDPathExpression FUSDPathExpression::MakeAtom(FUSDPathPattern&& Pattern)
{
    FUSDPathExpression Result;
    Result.Ops.Add(EUSDPathExpressionOp::Pattern);
    Result.Patterns.Add(::Move(Pattern));
    return Result;
}

FUSDPathExpression FUSDPathExpression::MakeAtom(FUSDExpressionReference&& Reference)
{
    FUSDPathExpression Result;
    Result.Ops.Add(EUSDPathExpressionOp::ExpressionRef);
    Result.References.Add(::Move(Reference));
    return Result;
}

void FUSDPathExpression::WalkWithStack(TFunctionRef<void(const TArray<FStackEntry>&)> Logic, TFunctionRef<void(const FUSDExpressionReference&)> Reference,
                                       TFunctionRef<void(const FUSDPathPattern&)> Pattern) const
{
    if (Ops.IsEmpty())
    {
        return;
    }

    int32 OpIndex        = Ops.Size() - 1;
    int32 ReferenceIndex = 0;
    int32 PatternIndex   = 0;
    TArray<FStackEntry> Stack;
    Stack.Add({ Ops[OpIndex], 0 });
    while (!Stack.IsEmpty())
    {
        const EUSDPathExpressionOp Op = Stack.Last().Op;
        int32 End = 0;
        if (Op == EUSDPathExpressionOp::ExpressionRef)
        {
            Reference(References[ReferenceIndex++]);
        }
        else if (Op == EUSDPathExpressionOp::Pattern)
        {
            Pattern(Patterns[PatternIndex++]);
        }
        else
        {
            Logic(Stack);
            ++Stack.Last().Operand;
            End = Op == EUSDPathExpressionOp::Complement ? 2 : 3;
        }

        if (Stack.Last().Operand == End)
        {
            Stack.Pop();
        }
        else
        {
            Stack.Add({ Ops[--OpIndex], 0 });
        }
    }
}

void FUSDPathExpression::Walk(TFunctionRef<void(EUSDPathExpressionOp, int32)> Logic, TFunctionRef<void(const FUSDExpressionReference&)> Reference,
                              TFunctionRef<void(const FUSDPathPattern&)> Pattern) const
{
    WalkWithStack([&Logic](const TArray<FStackEntry>& Stack) { Logic(Stack.Last().Op, Stack.Last().Operand); }, Reference, Pattern);
}

FUSDPathExpression FUSDPathExpression::Rebuild(TFunctionRef<FUSDPathExpression(const FUSDExpressionReference&)> Reference,
                                               TFunctionRef<FUSDPathExpression(const FUSDPathPattern&)> Pattern) const
{
    if (IsEmpty())
    {
        return FUSDPathExpression();
    }

    TArray<FUSDPathExpression> Stack;
    Walk([&Stack](EUSDPathExpressionOp Op, int32 Operand)
    {
        if (Op == EUSDPathExpressionOp::Complement)
        {
            if (Operand == 1)
            {
                FUSDPathExpression Right = ::Move(Stack.Last());
                Stack.Last() = MakeComplement(::Move(Right));
            }
        }
        else if (Operand == 2)
        {
            FUSDPathExpression Right = ::Move(Stack.Last());
            Stack.Pop();
            FUSDPathExpression Left = ::Move(Stack.Last());
            Stack.Last() = MakeOp(Op, ::Move(Left), ::Move(Right));
        }
    },
    [&Stack, &Reference](const FUSDExpressionReference& Ref) { Stack.Add(Reference(Ref)); },
    [&Stack, &Pattern](const FUSDPathPattern& Pat) { Stack.Add(Pattern(Pat)); });

    return ::Move(Stack.Last());
}

FUSDPathExpression FUSDPathExpression::MakeAbsolute(const FString& Anchor) const
{
    FUSDPathExpression Result = *this;
    for (FUSDExpressionReference& Reference : Result.References)
    {
        Reference.Path = MakeAbsolutePath(Reference.Path, Anchor);
    }

    for (FUSDPathPattern& Pattern : Result.Patterns)
    {
        Pattern.SetPrefix(MakeAbsolutePath(Pattern.GetPrefix(), Anchor));
    }

    return Result;
}

FUSDPathExpression FUSDPathExpression::MapPaths(TFunctionRef<FString(const FString&)> Map) const
{
    return Rebuild([&Map](const FUSDExpressionReference& Reference)
    {
        if (Reference.Path.IsEmpty())
        {
            FUSDExpressionReference Kept = Reference;
            return MakeAtom(::Move(Kept));
        }

        FUSDExpressionReference Mapped = Reference;
        Mapped.Path = Map(Reference.Path);
        return Mapped.Path.IsEmpty() ? FUSDPathExpression() : MakeAtom(::Move(Mapped));
    },
    [&Map](const FUSDPathPattern& Pattern)
    {
        FUSDPathPattern Mapped = Pattern;
        if (!Pattern.HasLeadingStretch())
        {
            const FString Prefix = Map(Pattern.GetPrefix());
            if (Prefix.IsEmpty())
            {
                return FUSDPathExpression();
            }

            Mapped.SetPrefix(Prefix);
        }

        return MakeAtom(::Move(Mapped));
    });
}

FUSDPathExpression FUSDPathExpression::ResolveReferences(TFunctionRef<FUSDPathExpression(const FUSDExpressionReference&)> Resolve) const
{
    return Rebuild(Resolve, [](const FUSDPathPattern& Pattern)
    {
        FUSDPathPattern Kept = Pattern;
        return MakeAtom(::Move(Kept));
    });
}

FUSDPathExpression FUSDPathExpression::ComposeOver(const FUSDPathExpression& Weaker) const
{
    return ResolveReferences([&Weaker](const FUSDExpressionReference& Reference)
    {
        if (Reference.Name == TEXT("_"))
        {
            return Weaker;
        }

        FUSDExpressionReference Kept = Reference;
        return MakeAtom(::Move(Kept));
    });
}

bool FUSDPathExpression::ContainsWeakerReference() const
{
    for (const FUSDExpressionReference& Reference : References)
    {
        if (Reference.Name == TEXT("_"))
        {
            return true;
        }
    }

    return false;
}

FString FUSDPathExpression::GetText() const
{
    FString Result;
    WalkWithStack([&Result](const TArray<FStackEntry>& Stack)
    {
        const EUSDPathExpressionOp Op = Stack.Last().Op;
        const int32 Operand = Stack.Last().Operand;
        bool bParenthesize = false;
        if (Stack.Size() >= 2)
        {
            const FStackEntry& Parent = Stack[Stack.Size() - 2];
            bParenthesize = Parent.Op < Op || (Parent.Op == Op && Parent.Operand == 2);
        }

        if (bParenthesize && Operand == 0)
        {
            Result.Append(CHAR_T('('));
        }

        const bool bComplement = Op == EUSDPathExpressionOp::Complement;
        if (bComplement ? Operand == 0 : Operand == 1)
        {
            switch (Op)
            {
                case EUSDPathExpressionOp::Complement:   Result += TEXT("~"); break;
                case EUSDPathExpressionOp::ImpliedUnion: Result += TEXT(" "); break;
                case EUSDPathExpressionOp::Union:        Result += TEXT(" + "); break;
                case EUSDPathExpressionOp::Intersection: Result += TEXT(" & "); break;
                default:                                 Result += TEXT(" - "); break;
            }
        }

        if (bParenthesize && (bComplement ? Operand == 1 : Operand == 2))
        {
            Result.Append(CHAR_T(')'));
        }
    },
    [&Result](const FUSDExpressionReference& Reference)
    {
        Result += FString(TEXT("%")) + Reference.Path + (Reference.Name == TEXT("_") ? FString(TEXT("_")) : FString(TEXT(":")) + Reference.Name);
    },
    [&Result](const FUSDPathPattern& Pattern)
    {
        Result += Pattern.GetText();
    });

    return Result;
}

bool FUSDPathExpression::operator==(const FUSDPathExpression& Other) const
{
    if (Ops.Size() != Other.Ops.Size() || References.Size() != Other.References.Size() || Patterns.Size() != Other.Patterns.Size())
    {
        return false;
    }

    for (int32 Index = 0; Index < Ops.Size(); ++Index)
    {
        if (Ops[Index] != Other.Ops[Index])
        {
            return false;
        }
    }

    for (int32 Index = 0; Index < References.Size(); ++Index)
    {
        if (References[Index].Path != Other.References[Index].Path || References[Index].Name != Other.References[Index].Name)
        {
            return false;
        }
    }

    for (int32 Index = 0; Index < Patterns.Size(); ++Index)
    {
        if (!(Patterns[Index] == Other.Patterns[Index]))
        {
            return false;
        }
    }

    return true;
}

// One character of a glob against one of a name: ? any, a bracket class with ranges and ! or ^ negating it, \ escaping, else itself
static bool MatchGlobCharacter(const FString& Glob, int32 Index, CHAR_T Char, int32& OutNext)
{
    const CHAR_T First = Glob[Index];
    if (First == '?')
    {
        OutNext = Index + 1;
        return true;
    }

    if (First == '\\' && Index + 1 < Glob.Length())
    {
        OutNext = Index + 2;
        return Glob[Index + 1] == Char;
    }

    if (First != '[')
    {
        OutNext = Index + 1;
        return First == Char;
    }

    int32 Position = Index + 1;
    bool  bNegated = false;
    if (Position < Glob.Length() && (Glob[Position] == '!' || Glob[Position] == '^'))
    {
        bNegated = true;
        ++Position;
    }

    bool bMatched = false;
    for (bool bFirst = true; Position < Glob.Length() && (bFirst || Glob[Position] != ']'); bFirst = false)
    {
        const CHAR_T Low = Glob[Position++];
        CHAR_T High = Low;
        if (Position + 1 < Glob.Length() && Glob[Position] == '-' && Glob[Position + 1] != ']')
        {
            High = Glob[Position + 1];
            Position += 2;
        }

        bMatched |= Char >= Low && Char <= High;
    }

    if (Position >= Glob.Length())
    {
        OutNext = Glob.Length();
        return false;
    }

    OutNext = Position + 1;
    return bMatched != bNegated;
}

static bool MatchGlob(const FString& Glob, const FString& Name)
{
    int32 GlobIndex = 0;
    int32 NameIndex = 0;
    int32 StarGlob  = -1;
    int32 StarName  = 0;
    while (NameIndex < Name.Length())
    {
        if (GlobIndex < Glob.Length())
        {
            if (Glob[GlobIndex] == '*')
            {
                while (GlobIndex < Glob.Length() && Glob[GlobIndex] == '*')
                {
                    ++GlobIndex;
                }

                StarGlob = GlobIndex;
                StarName = NameIndex;
                continue;
            }

            int32 Next = 0;
            if (MatchGlobCharacter(Glob, GlobIndex, Name[NameIndex], Next))
            {
                GlobIndex = Next;
                ++NameIndex;
                continue;
            }
        }

        if (StarGlob < 0)
        {
            return false;
        }

        GlobIndex = StarGlob;
        NameIndex = ++StarName;
    }

    while (GlobIndex < Glob.Length() && Glob[GlobIndex] == '*')
    {
        ++GlobIndex;
    }

    return GlobIndex == Glob.Length();
}

static constexpr uint8 MATCH_PRIM_OR_PROPERTY = 0;
static constexpr uint8 MATCH_PRIM_ONLY        = 1;
static constexpr uint8 MATCH_PROPERTY_ONLY    = 2;

FUSDPathExpressionEvaluator::FUSDPathExpressionEvaluator(const FUSDPathExpression& Expression, TFunctionRef<FUSDPredicateFunction(const FUSDPredicateCall&)> Bind)
{
    // Predicate expressions link as SdfLinkPredicateExpression links them, into the same infix program the expression becomes, a call as
    // EvalPattern; a call the library can't bind leaves the whole program empty, which never holds
    auto Link = [&Bind](const FUSDPredicateExpression& Predicate)
    {
        FProgram Program;
        bool     bBound = true;
        Predicate.Walk([&Program](EUSDPredicateOp Op, int32 Operand)
        {
            if (Op == EUSDPredicateOp::Not)
            {
                if (Operand == 1)
                {
                    Program.Ops.Add(EOp::Not);
                }
            }
            else if (Operand == 1)
            {
                Program.Ops.Add(Op == EUSDPredicateOp::Or ? EOp::Or : EOp::And);
                Program.Ops.Add(EOp::Open);
            }
            else if (Operand == 2)
            {
                Program.Ops.Add(EOp::Close);
            }
        },
        [&Program, &bBound, &Bind](const FUSDPredicateCall& Call)
        {
            FUSDPredicateFunction Function = Bind(Call);
            if (Function.IsValid())
            {
                Program.Functions.Add(::Move(Function));
                Program.Ops.Add(EOp::EvalPattern);
            }
            else
            {
                bBound = false;
            }
        });

        return bBound ? ::Move(Program) : FProgram();
    };

    Expression.Walk([this](EUSDPathExpressionOp Op, int32 Operand)
    {
        if (Op == EUSDPathExpressionOp::Complement)
        {
            if (Operand == 1)
            {
                Ops.Add(EOp::Not);
            }
        }
        else if (Operand == 1)
        {
            Ops.Add(Op == EUSDPathExpressionOp::Union || Op == EUSDPathExpressionOp::ImpliedUnion ? EOp::Or : EOp::And);
            Ops.Add(EOp::Open);
        }
        else if (Operand == 2)
        {
            if (Op == EUSDPathExpressionOp::Difference)
            {
                Ops.Add(EOp::Not);
            }

            Ops.Add(EOp::Close);
        }
    },
    [this](const FUSDExpressionReference&)
    {
        bValid = false;
    },
    [this, &Link](const FUSDPathPattern& Source)
    {
        Ops.Add(EOp::EvalPattern);
        FPattern& Pattern = Patterns.Emplace();
        Pattern.Prefix = Source.GetPrefix();

        const TArray<FUSDPathPatternComponent>& Components = Source.GetComponents();
        for (int32 Index = 0; Index < Components.Size(); ++Index)
        {
            const FUSDPathPatternComponent& Component = Components[Index];
            if (IsStretch(Component))
            {
                Pattern.bStretchEnd = Index + 1 == Components.Size();
                if (Pattern.Components.IsEmpty())
                {
                    Pattern.bStretchBegin = true;
                }
                else
                {
                    Pattern.Segments.Add({ Pattern.Segments.IsEmpty() ? 0 : Pattern.Segments.Last().End, Pattern.Components.Size() });
                }

                continue;
            }

            FComponent& Compiled = Pattern.Components.Emplace();
            Compiled.Text  = Component.Text;
            Compiled.bGlob = !Component.bLiteral && !Component.Text.IsEmpty();
            if (Component.PredicateIndex >= 0)
            {
                Compiled.Program = Pattern.Programs.Size();
                Pattern.Programs.Add(Link(Source.GetPredicates()[Component.PredicateIndex]));
            }
        }

        if (!Pattern.bStretchEnd && !Pattern.Components.IsEmpty())
        {
            Pattern.Segments.Add({ Pattern.Segments.IsEmpty() ? 0 : Pattern.Segments.Last().End, Pattern.Components.Size() });
        }

        const bool bLastBare = !Pattern.Components.IsEmpty() && !Pattern.Components.Last().bGlob && Pattern.Components.Last().Text.IsEmpty();
        Pattern.MatchType = Source.IsProperty() ? MATCH_PROPERTY_ONLY : Pattern.bStretchEnd || bLastBare ? MATCH_PRIM_OR_PROPERTY : MATCH_PRIM_ONLY;
    });

    if (!bValid)
    {
        Ops.Clear();
        Patterns.Clear();
    }
}

FUSDPathExpressionEvaluator::~FUSDPathExpressionEvaluator() = default;

bool FUSDPathExpressionEvaluator::RunProgram(FProgram& Program, const FString& Path)
{
    bool  bResult  = false;
    int32 Nest     = 0;
    int32 Function = 0;
    for (int32 Index = 0; Index < Program.Ops.Size(); ++Index)
    {
        const EOp Op = Program.Ops[Index];
        if (Op == EOp::EvalPattern)
        {
            bResult = Program.Functions[Function++](Path);
        }
        else if (Op == EOp::Not)
        {
            bResult = !bResult;
        }
        else if (Op == EOp::Open)
        {
            ++Nest;
        }
        else if (Op == EOp::Close)
        {
            --Nest;
        }
        else if (bResult == (Op == EOp::Or))
        {
            // The left side decides, so the right side is skipped up to its close
            const int32 Outer = Nest;
            for (; Index < Program.Ops.Size(); ++Index)
            {
                const EOp Skipped = Program.Ops[Index];
                Function += Skipped == EOp::EvalPattern ? 1 : 0;
                Nest     += Skipped == EOp::Open ? 1 : 0;
                if (Skipped == EOp::Close && --Nest == Outer)
                {
                    break;
                }
            }
        }
    }

    return bResult;
}

bool FUSDPathExpressionEvaluator::CheckExactMatch(FPattern& Pattern, const FSegment& Segment, const TArray<FString>& Prefixes, int32 End, int32& InOutLocation)
{
    int32 Location = InOutLocation;
    if (Location < 0 || Segment.End - Segment.Begin > End - Location)
    {
        return false;
    }

    for (int32 Index = Segment.Begin; Index < Segment.End; ++Index, ++Location)
    {
        const FComponent& Component = Pattern.Components[Index];
        const FString     Name      = GetElementName(Prefixes[Location]);
        if (Component.bGlob ? !MatchGlob(Component.Text, Name) : (!Component.Text.IsEmpty() && Component.Text != Name))
        {
            return false;
        }

        if (Component.Program >= 0 && !RunProgram(Pattern.Programs[Component.Program], Prefixes[Location]))
        {
            return false;
        }
    }

    InOutLocation = Location;
    return true;
}

// A segment that starts with a predicate alone may test the element before the one it would otherwise start at
bool FUSDPathExpressionEvaluator::CheckMatch(FPattern& Pattern, const FSegment& Segment, const TArray<FString>& Prefixes, int32 End, int32& InOutLocation)
{
    const FComponent& First = Pattern.Components[Segment.Begin];
    if (InOutLocation != 0 && !First.bGlob && First.Text.IsEmpty() && First.Program >= 0)
    {
        int32 Location = InOutLocation - 1;
        if (CheckExactMatch(Pattern, Segment, Prefixes, End, Location))
        {
            InOutLocation = Location;
            return true;
        }
    }

    return CheckExactMatch(Pattern, Segment, Prefixes, End, InOutLocation);
}

bool FUSDPathExpressionEvaluator::MatchPattern(FPattern& Pattern, const FString& Path)
{
    if (!HasPathPrefix(Path, Pattern.Prefix))
    {
        return false;
    }

    const bool bProperty = IsPropertyPath(Path);
    if ((Pattern.MatchType == MATCH_PROPERTY_ONLY && !bProperty) || (Pattern.MatchType == MATCH_PRIM_ONLY && bProperty))
    {
        return false;
    }

    if (Pattern.Components.IsEmpty())
    {
        return Pattern.bStretchBegin || Pattern.bStretchEnd || Path == Pattern.Prefix;
    }

    const FComponent& First = Pattern.Components[0];
    const bool  bFirstBare = !First.bGlob && First.Text.IsEmpty() && First.Program >= 0;
    const int32 Extra = Pattern.bStretchBegin && bFirstBare && CountElements(Pattern.Prefix) != 0 ? 1 : 0;
    const int32 Count = CountElements(Path) - CountElements(Pattern.Prefix) + Extra;
    if (Count <= 0)
    {
        return false;
    }

    const TArray<FString> Prefixes = GetPrefixes(Path, Count);
    const int32 End = Prefixes.Size();
    const int32 Last = Pattern.Components.Size();
    int32 Location = 0;
    for (const FSegment& Segment : Pattern.Segments)
    {
        if (!Pattern.bStretchBegin && Segment.Begin == 0)
        {
            if (!CheckMatch(Pattern, Segment, Prefixes, End, Location) || (!Pattern.bStretchEnd && Segment.End == Last && Location != End))
            {
                return false;
            }
        }
        else if (!Pattern.bStretchEnd && Segment.End == Last)
        {
            const FComponent& Start = Pattern.Components[Segment.Begin];
            const int32 MinimumElements = Segment.End - Segment.Begin - (!Start.bGlob && Start.Text.IsEmpty() && Start.Program >= 0 ? 1 : 0);
            if (End - Location < MinimumElements)
            {
                return false;
            }

            Location = End - (Segment.End - Segment.Begin);
            if (!CheckExactMatch(Pattern, Segment, Prefixes, End, Location))
            {
                return false;
            }
        }
        else
        {
            const int32 Size = Segment.End - Segment.Begin;
            if (Size > End - Location)
            {
                return false;
            }

            bool bFound = false;
            for (int32 Begin = Location, SearchEnd = End - Size + 1; Begin < SearchEnd && !bFound; ++Begin)
            {
                int32 Candidate = Begin;
                if (CheckMatch(Pattern, Segment, Prefixes, End, Candidate))
                {
                    Location = Candidate;
                    bFound   = true;
                }
            }

            if (!bFound)
            {
                return false;
            }
        }
    }

    return true;
}

bool FUSDPathExpressionEvaluator::Match(const FString& Path)
{
    if (Ops.IsEmpty())
    {
        return false;
    }

    struct FEntry
    {
        EOp  Op = EOp::EvalPattern;
        bool bResult = false;
    };

    TArray<FEntry> Stack;
    Stack.Add(FEntry());
    int32 PatternIndex = 0;
    for (int32 Index = 0; Index < Ops.Size(); ++Index)
    {
        const EOp Op = Ops[Index];
        if (Op == EOp::EvalPattern)
        {
            Stack.Last().bResult = MatchPattern(Patterns[PatternIndex++], Path);
        }
        else if (Op == EOp::Not)
        {
            Stack.Last().bResult = !Stack.Last().bResult;
        }
        else if (Op == EOp::Close)
        {
            const FEntry Right = Stack.Last();
            Stack.Pop();
            Stack.Last().bResult = Right.Op == EOp::And ? Stack.Last().bResult && Right.bResult : Stack.Last().bResult || Right.bResult;
        }
        else if (Op == EOp::And || Op == EOp::Or)
        {
            if (Stack.Last().bResult == (Op == EOp::Or))
            {
                int32 Nest = 0;
                for (; Index < Ops.Size(); ++Index)
                {
                    const EOp Skipped = Ops[Index];
                    PatternIndex += Skipped == EOp::EvalPattern ? 1 : 0;
                    Nest         += Skipped == EOp::Open ? 1 : 0;
                    if (Skipped == EOp::Close && --Nest == 0)
                    {
                        break;
                    }
                }
            }
            else
            {
                FEntry& Entry = Stack.Emplace();
                Entry.Op = Op;
            }
        }
    }

    return Stack.Last().bResult;
}
