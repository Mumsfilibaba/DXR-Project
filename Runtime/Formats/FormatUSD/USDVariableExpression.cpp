#include "Core/Containers/StringConversion.h"
#include "FormatUSD/USDValues.h"
#include "FormatUSD/USDVariableExpression.h"

#include <charconv>
#include <string>
#include <string_view>

// The grammar of variableExpressionParser.cpp and the rules of variableExpressionImpl.cpp in OpenUSD 26.03 (Apache 2.0 modified, Copyright
// Pixar, see LICENSE-OpenUSD.md). A string is UTF-8 here, as its functions count and index bytes

static constexpr int32 MAX_EXPRESSION_DEPTH = 64;

// What evaluating one expression may come to, in steps and in bytes of text gone through, as variables that hold others twice over double it each time
static constexpr int32 MAX_EXPRESSION_STEPS = 1 << 16;
static constexpr int64 MAX_EXPRESSION_TEXT  = 1 << 24;

enum class EUSDExpressionType : uint8
{
    None    = 0,
    String  = 1,
    Bool    = 2,
    Integer = 3,
    List    = 4,
};

// What an expression gives. An error stands in for the value, as an if only gives its errors when it gives the branch they're in
struct FUSDExpressionValue
{
    EUSDExpressionType Type = EUSDExpressionType::None;

    /** @brief A list's, None for one written without elements */
    EUSDExpressionType ElementType = EUSDExpressionType::None;

    /** @brief A string, or a list's strings, and an integer or a bool, or a list's */
    TArray<std::string> Strings;
    TArray<int64>       Integers;

    std::string Error;
};

static const char* GetTypeName(const FUSDExpressionValue& Value)
{
    switch (Value.Type)
    {
        case EUSDExpressionType::String:  return "string";
        case EUSDExpressionType::Bool:    return "bool";
        case EUSDExpressionType::Integer: return "int";
        case EUSDExpressionType::List:    return "list";
        default:                          return "None";
    }
}

static FUSDExpressionValue MakeExpressionString(std::string&& Text)
{
    FUSDExpressionValue Value;
    Value.Type = EUSDExpressionType::String;
    Value.Strings.Add(::Move(Text));
    return Value;
}

static FUSDExpressionValue MakeExpressionNumber(EUSDExpressionType Type, int64 Number)
{
    FUSDExpressionValue Value;
    Value.Type = Type;
    Value.Integers.Add(Number);
    return Value;
}

static FUSDExpressionValue MakeExpressionError(std::string&& Error)
{
    FUSDExpressionValue Value;
    Value.Error = ::Move(Error);
    return Value;
}

static bool IsSameType(const FUSDExpressionValue& Left, const FUSDExpressionValue& Right)
{
    return Left.Type == Right.Type && Left.ElementType == Right.ElementType;
}

class FUSDExpressionEvaluator
{
public:
    explicit FUSDExpressionEvaluator(const FUSDValue& InVariables)
        : Variables(InVariables)
    {
    }

    // An expression with its backquotes. OutError says why it can't be read, which is an error whatever it would have given
    FUSDExpressionValue Evaluate(const std::string& Text)
    {
        if (!TakeText(Text.size()))
        {
            return MakeExpressionError("it gives too much text");
        }

        FReader Reader = { Text };
        FUSDExpressionValue Value;
        if (!Take(Reader, '`') || !ReadExpression(Reader, Value, true) || (!Take(Reader, '`') && !Fail(Reader, "missing ending '`'")))
        {
            return MakeExpressionError(Reader.Error.empty() ? std::string("it isn't an expression") : ::Move(Reader.Error));
        }

        return Value;
    }

private:
    struct FReader
    {
        std::string_view Text;
        size_t           Position = 0;
        std::string      Error;
    };

    static bool Fail(FReader& Reader, std::string&& Message)
    {
        if (Reader.Error.empty())
        {
            Reader.Error = ::Move(Message) + " at character " + std::to_string(Reader.Position);
        }

        return false;
    }

    static bool Take(FReader& Reader, char Character)
    {
        if (Reader.Position >= Reader.Text.size() || Reader.Text[Reader.Position] != Character)
        {
            return false;
        }

        ++Reader.Position;
        return true;
    }

    static void SkipSpaces(FReader& Reader)
    {
        while (Take(Reader, ' '))
        {
        }
    }

    static std::string_view ReadName(FReader& Reader)
    {
        const size_t Start = Reader.Position;
        while (Reader.Position < Reader.Text.size())
        {
            const char Character = Reader.Text[Reader.Position];
            const bool bLetter   = (Character >= 'a' && Character <= 'z') || (Character >= 'A' && Character <= 'Z') || Character == '_';
            if (!bLetter && (Character < '0' || Character > '9' || Reader.Position == Start))
            {
                break;
            }

            ++Reader.Position;
        }

        return Reader.Text.substr(Start, Reader.Position - Start);
    }

    // The rest of a variable, whose ${ has been read
    static bool ReadVariableName(FReader& Reader, std::string& OutName)
    {
        OutName = ReadName(Reader);
        if (OutName.empty())
        {
            return Fail(Reader, "a variable needs a name");
        }

        return Take(Reader, '}') || Fail(Reader, "missing ending '}'");
    }

    // A comma with the spaces around it, which are left when there's none
    static bool TakeSeparator(FReader& Reader)
    {
        const size_t Start = Reader.Position;
        SkipSpaces(Reader);
        if (Take(Reader, ','))
        {
            return true;
        }

        Reader.Position = Start;
        return false;
    }

    static FUSDExpressionValue CallIf(TArray<FUSDExpressionValue>& Args)
    {
        if (!Args[0].Error.empty())
        {
            return ::Move(Args[0]);
        }

        if (Args[0].Type != EUSDExpressionType::Bool)
        {
            return MakeExpressionError("if's condition isn't a bool");
        }

        const bool bThree = Args.Size() == 3;
        if (bThree && Args[1].Type != EUSDExpressionType::None && Args[2].Type != EUSDExpressionType::None && !IsSameType(Args[1], Args[2]))
        {
            return MakeExpressionError("if's two values are of different types");
        }

        return Args[0].Integers[0] != 0 ? ::Move(Args[1]) : (bThree ? ::Move(Args[2]) : FUSDExpressionValue());
    }

    static FUSDExpressionValue CallLogic(std::string_view Name, const TArray<FUSDExpressionValue>& Args)
    {
        bool bAll = true;
        bool bAny = false;
        for (const FUSDExpressionValue& Arg : Args)
        {
            if (Arg.Type != EUSDExpressionType::Bool)
            {
                return MakeExpressionError(std::string(Name) + " takes bools, not a value of type " + GetTypeName(Arg));
            }

            bAll = bAll && Arg.Integers[0] != 0;
            bAny = bAny || Arg.Integers[0] != 0;
        }

        return MakeExpressionNumber(EUSDExpressionType::Bool, (Name == "and" ? bAll : (Name == "or" ? bAny : !bAny)) ? 1 : 0);
    }

    static FUSDExpressionValue CallComparison(std::string_view Name, const FUSDExpressionValue& Left, const FUSDExpressionValue& Right)
    {
        if (!IsSameType(Left, Right) || Left.Type == EUSDExpressionType::List || (Left.Type == EUSDExpressionType::None && Name != "eq" && Name != "neq"))
        {
            return MakeExpressionError(std::string(Name) + " can't compare values of type " + GetTypeName(Left) + " and " + GetTypeName(Right));
        }

        int32 Order = 0;
        if (Left.Type == EUSDExpressionType::String)
        {
            Order = Left.Strings[0].compare(Right.Strings[0]);
        }
        else if (Left.Type != EUSDExpressionType::None)
        {
            Order = Left.Integers[0] < Right.Integers[0] ? -1 : (Left.Integers[0] > Right.Integers[0] ? 1 : 0);
        }

        const bool bResult = (Name == "eq" && Order == 0) || (Name == "neq" && Order != 0) || (Name == "lt" && Order < 0) || (Name == "leq" && Order <= 0) ||
                             (Name == "gt" && Order > 0) || (Name == "geq" && Order >= 0);
        return MakeExpressionNumber(EUSDExpressionType::Bool, bResult ? 1 : 0);
    }

    static FUSDExpressionValue CallContains(const FUSDExpressionValue& In, const FUSDExpressionValue& For)
    {
        bool bFound = false;
        if (In.Type == EUSDExpressionType::String && For.Type == EUSDExpressionType::String)
        {
            bFound = In.Strings[0].find(For.Strings[0]) != std::string::npos;
        }
        else if (In.Type == EUSDExpressionType::List && (In.ElementType == For.Type || In.ElementType == EUSDExpressionType::None))
        {
            bFound = In.ElementType == EUSDExpressionType::String ? In.Strings.Contains(For.Strings[0]) : (!In.Integers.IsEmpty() && In.Integers.Contains(For.Integers[0]));
        }
        else
        {
            return MakeExpressionError(std::string("contains can't look for a value of type ") + GetTypeName(For) + " in one of type " + GetTypeName(In));
        }

        return MakeExpressionNumber(EUSDExpressionType::Bool, bFound ? 1 : 0);
    }

    static int64 GetLength(const FUSDExpressionValue& Value)
    {
        return Value.Type == EUSDExpressionType::String ? static_cast<int64>(Value.Strings[0].size()) : static_cast<int64>(Value.Strings.Size()) + Value.Integers.Size();
    }

    static FUSDExpressionValue CallAt(const FUSDExpressionValue& Source, const FUSDExpressionValue& Index)
    {
        if (Index.Type != EUSDExpressionType::Integer || (Source.Type != EUSDExpressionType::String && Source.Type != EUSDExpressionType::List))
        {
            return MakeExpressionError(std::string("at takes a string or a list and an integer, not values of type ") + GetTypeName(Source) + " and " + GetTypeName(Index));
        }

        const int64 Length = GetLength(Source);
        const int64 At     = Index.Integers[0] < 0 ? Index.Integers[0] + Length : Index.Integers[0];
        if (At < 0 || At >= Length)
        {
            return MakeExpressionError("at's index is out of range");
        }

        if (Source.Type == EUSDExpressionType::String)
        {
            return MakeExpressionString(Source.Strings[0].substr(static_cast<size_t>(At), 1));
        }

        return Source.ElementType == EUSDExpressionType::String ? MakeExpressionString(std::string(Source.Strings[static_cast<int32>(At)]))
                                                                : MakeExpressionNumber(Source.ElementType, Source.Integers[static_cast<int32>(At)]);
    }

    static FUSDExpressionValue CallLength(const FUSDExpressionValue& Source)
    {
        if (Source.Type != EUSDExpressionType::String && Source.Type != EUSDExpressionType::List)
        {
            return MakeExpressionError(std::string("len takes a string or a list, not a value of type ") + GetTypeName(Source));
        }

        return MakeExpressionNumber(EUSDExpressionType::Integer, GetLength(Source));
    }

    static int64 GetInteger(const FUSDValue& Value, int32 Index)
    {
        if (Value.Type == EUSDValueType::Bool)
        {
            return Value.Data[Index] != 0 ? 1 : 0;
        }

        int64 Number = 0;
        if (Value.Type == EUSDValueType::Int)
        {
            int32 Narrow = 0;
            Memory::Memcpy(&Narrow, Value.Data.Data() + Index * static_cast<int32>(sizeof(int32)), sizeof(int32));
            Number = Narrow;
        }
        else
        {
            Memory::Memcpy(&Number, Value.Data.Data() + Index * static_cast<int32>(sizeof(int64)), sizeof(int64));
        }

        return Number;
    }

    // Counts text gone through; false once it's too much
    bool TakeText(uint64 NumBytes)
    {
        NumText = NumBytes > static_cast<uint64>(MAX_EXPRESSION_TEXT - NumText) ? MAX_EXPRESSION_TEXT : NumText + static_cast<int64>(NumBytes);
        return NumText < MAX_EXPRESSION_TEXT;
    }

    bool ReadString(FReader& Reader, char Quote, FUSDExpressionValue& OutValue)
    {
        std::string Text;
        std::string Error;
        while (Reader.Position < Reader.Text.size() && Reader.Text[Reader.Position] != Quote)
        {
            if (Reader.Text.substr(Reader.Position, 2) == "${")
            {
                Reader.Position += 2;
                std::string Name;
                if (!ReadVariableName(Reader, Name))
                {
                    return false;
                }

                // A variable that isn't set leaves its name
                bool bSet = false;
                const FUSDExpressionValue Value = GetVariable(Name, bSet);
                if (!Value.Error.empty() || (Value.Type != EUSDExpressionType::String && Value.Type != EUSDExpressionType::None))
                {
                    Error = !Error.empty() ? Error : (!Value.Error.empty() ? Value.Error : "'" + Name + "' is put into a string, but it's of type " + GetTypeName(Value));
                }
                else
                {
                    Text += !bSet ? Name : (Value.Strings.IsEmpty() ? std::string() : Value.Strings[0]);
                }

                continue;
            }

            if (Reader.Text[Reader.Position] == '\\' && Reader.Position + 1 < Reader.Text.size())
            {
                const char* Cursor = Reader.Text.data() + Reader.Position + 1;
                ReadEscape(Cursor, Reader.Text.data() + Reader.Text.size(), Text);
                Reader.Position = Cursor - Reader.Text.data();
                continue;
            }

            Text += Reader.Text[Reader.Position++];
        }

        if (!Take(Reader, Quote))
        {
            return Fail(Reader, "a string doesn't end");
        }

        OutValue = Error.empty() ? MakeExpressionString(::Move(Text)) : MakeExpressionError(::Move(Error));
        return true;
    }

    // A list, whose [ has been read: its elements are anything but lists, all of one type
    bool ReadList(FReader& Reader, FUSDExpressionValue& OutValue)
    {
        FUSDExpressionValue List;
        List.Type = EUSDExpressionType::List;
        if (Reader.Position < Reader.Text.size() && (Reader.Text[Reader.Position] == ' ' || Reader.Text[Reader.Position] == ']'))
        {
            SkipSpaces(Reader);
        }
        else
        {
            do
            {
                SkipSpaces(Reader);
                FUSDExpressionValue Element;
                if (!ReadExpression(Reader, Element, false))
                {
                    return false;
                }

                if (!List.Error.empty())
                {
                    continue;
                }

                if (!Element.Error.empty())
                {
                    List.Error = ::Move(Element.Error);
                }
                else if (Element.Type == EUSDExpressionType::None || Element.Type == EUSDExpressionType::List ||
                         (List.ElementType != EUSDExpressionType::None && List.ElementType != Element.Type))
                {
                    List.Error = std::string("a list can't hold a value of type ") + GetTypeName(Element) + " there";
                }
                else
                {
                    List.ElementType = Element.Type;
                    List.Strings.Append(Element.Strings);
                    List.Integers.Append(Element.Integers);
                }
            } while (TakeSeparator(Reader));
        }

        if (!Take(Reader, ']'))
        {
            return Fail(Reader, "missing ending ']'");
        }

        OutValue = List.Error.empty() ? ::Move(List) : MakeExpressionError(::Move(List.Error));
        return true;
    }

    bool ReadExpression(FReader& Reader, FUSDExpressionValue& OutValue, bool bLists)
    {
        if (++NumSteps > MAX_EXPRESSION_STEPS || Depth >= MAX_EXPRESSION_DEPTH)
        {
            return Fail(Reader, "it nests too deeply or takes too long");
        }

        ++Depth;
        const bool bRead = ReadExpressionBody(Reader, OutValue, bLists);
        --Depth;
        return bRead;
    }

    bool ReadExpressionBody(FReader& Reader, FUSDExpressionValue& OutValue, bool bLists)
    {
        if (Reader.Text.substr(Reader.Position, 2) == "${")
        {
            Reader.Position += 2;
            std::string Name;
            if (!ReadVariableName(Reader, Name))
            {
                return false;
            }

            bool bSet = false;
            OutValue = GetVariable(Name, bSet);
            if (!bSet)
            {
                OutValue = MakeExpressionError("there's no variable '" + Name + "'");
            }

            return true;
        }

        for (const char Quote : { '"', '\'' })
        {
            if (Take(Reader, Quote))
            {
                return ReadString(Reader, Quote, OutValue);
            }
        }

        const char  First  = Reader.Position < Reader.Text.size() ? Reader.Text[Reader.Position] : '\0';
        const char* Digits = Reader.Text.data() + Reader.Position + (First == '-' ? 1 : 0);
        const char* End    = Reader.Text.data() + Reader.Text.size();
        if (Digits < End && *Digits >= '0' && *Digits <= '9')
        {
            int64 Number = 0;
            const std::from_chars_result Result = std::from_chars(Reader.Text.data() + Reader.Position, End, Number);
            if (Result.ec != std::errc())
            {
                return Fail(Reader, "an integer is out of range");
            }

            Reader.Position = Result.ptr - Reader.Text.data();
            OutValue = MakeExpressionNumber(EUSDExpressionType::Integer, Number);
            return true;
        }

        if (bLists && Take(Reader, '['))
        {
            return ReadList(Reader, OutValue);
        }

        const std::string_view Name = ReadName(Reader);
        if (Name == "True" || Name == "true" || Name == "False" || Name == "false")
        {
            OutValue = MakeExpressionNumber(EUSDExpressionType::Bool, Name == "True" || Name == "true" ? 1 : 0);
            return true;
        }

        if (Name == "None" || Name == "none")
        {
            OutValue = FUSDExpressionValue();
            return true;
        }

        SkipSpaces(Reader);
        if (Name.empty() || !Take(Reader, '('))
        {
            return Fail(Reader, "expected a string, a variable, a number, a list or a function");
        }

        return ReadFunction(Reader, Name, OutValue);
    }

    // A function, whose name and ( have been read. All its arguments are evaluated, and any that fail fail it, but for the branch an if doesn't give
    bool ReadFunction(FReader& Reader, std::string_view Name, FUSDExpressionValue& OutValue)
    {
        TArray<FUSDExpressionValue> Args;
        SkipSpaces(Reader);
        if (Reader.Position < Reader.Text.size() && Reader.Text[Reader.Position] != ')')
        {
            do
            {
                SkipSpaces(Reader);
                if (!ReadExpression(Reader, Args.Emplace(), true))
                {
                    return false;
                }
            } while (TakeSeparator(Reader));
        }

        SkipSpaces(Reader);
        if (!Take(Reader, ')'))
        {
            return Fail(Reader, "missing ending ')'");
        }

        SkipSpaces(Reader);

        struct FFunction
        {
            std::string_view Name;
            int32            MinArgs;
            int32            MaxArgs;
        };

        static constexpr int32     AnyNumber   = 0x7FFFFFFF;
        static constexpr FFunction Functions[] =
        {
            { "if", 2, 3 }, { "eq", 2, 2 }, { "neq", 2, 2 }, { "lt", 2, 2 }, { "leq", 2, 2 }, { "gt", 2, 2 }, { "geq", 2, 2 }, { "and", 2, AnyNumber },
            { "or", 2, AnyNumber }, { "not", 1, 1 }, { "contains", 2, 2 }, { "at", 2, 2 }, { "len", 1, 1 }, { "defined", 1, AnyNumber },
        };

        const FFunction* Function = nullptr;
        for (const FFunction& Candidate : Functions)
        {
            Function = Candidate.Name == Name ? &Candidate : Function;
        }

        if (!Function)
        {
            return Fail(Reader, "there's no function " + std::string(Name));
        }

        if (Args.Size() < Function->MinArgs || Args.Size() > Function->MaxArgs)
        {
            return Fail(Reader, std::string(Name) + " doesn't take " + std::to_string(Args.Size()) + " arguments");
        }

        if (Name == "if")
        {
            OutValue = CallIf(Args);
            return true;
        }

        for (FUSDExpressionValue& Arg : Args)
        {
            if (!Arg.Error.empty())
            {
                OutValue = MakeExpressionError(::Move(Arg.Error));
                return true;
            }
        }

        if (Name == "and" || Name == "or" || Name == "not")
        {
            OutValue = CallLogic(Name, Args);
        }
        else if (Name == "contains")
        {
            OutValue = CallContains(Args[0], Args[1]);
        }
        else if (Name == "at")
        {
            OutValue = CallAt(Args[0], Args[1]);
        }
        else if (Name == "len")
        {
            OutValue = CallLength(Args[0]);
        }
        else if (Name == "defined")
        {
            OutValue = CallDefined(Args);
        }
        else
        {
            OutValue = CallComparison(Name, Args[0], Args[1]);
        }

        return true;
    }

    FUSDExpressionValue CallDefined(const TArray<FUSDExpressionValue>& Args) const
    {
        bool bDefined = true;
        for (const FUSDExpressionValue& Arg : Args)
        {
            if (Arg.Type != EUSDExpressionType::String)
            {
                return MakeExpressionError(std::string("defined takes variables' names, not a value of type ") + GetTypeName(Arg));
            }

            bDefined = bDefined && FindVariable(Arg.Strings[0]) != nullptr;
        }

        return MakeExpressionNumber(EUSDExpressionType::Bool, bDefined ? 1 : 0);
    }

    const FUSDValue* FindVariable(const std::string& Name) const
    {
        const int32 Found = Variables.Strings.Find(StringCast<CHAR_T>(Name.c_str(), static_cast<int32>(Name.size())).ToString());
        return Found >= 0 && Variables.Children && Found < Variables.Children->Size() ? &(*Variables.Children)[Found] : nullptr;
    }

    // A variable's value, evaluated first when it's an expression of its own
    FUSDExpressionValue GetVariable(const std::string& Name, bool& bOutSet)
    {
        if (Substituted.Contains(Name))
        {
            bOutSet = true;
            return MakeExpressionError("the variable '" + Name + "' holds itself");
        }

        const FUSDValue* Variable = FindVariable(Name);
        bOutSet = Variable != nullptr;
        if (!Variable)
        {
            return FUSDExpressionValue();
        }

        FUSDExpressionValue Value;
        switch (Variable->Type)
        {
            case EUSDValueType::String: Value.ElementType = EUSDExpressionType::String;  break;
            case EUSDValueType::Bool:   Value.ElementType = EUSDExpressionType::Bool;    break;
            case EUSDValueType::Int:
            case EUSDValueType::Int64:  Value.ElementType = EUSDExpressionType::Integer; break;
            default:                    return MakeExpressionError("the variable '" + Name + "' is of a type expressions don't take");
        }

        if (Value.ElementType == EUSDExpressionType::String)
        {
            for (const FString& Text : Variable->Strings)
            {
                if (!TakeText(static_cast<uint64>(Text.Length())))
                {
                    return MakeExpressionError("it gives too much text");
                }

                Value.Strings.Add(std::string(StringCast<char>(*Text).Get()));
            }
        }
        else
        {
            if (!TakeText(static_cast<uint64>(Variable->Data.Size())))
            {
                return MakeExpressionError("it gives too much text");
            }

            for (int32 Index = 0; Index < USD::GetNumElements(*Variable); ++Index)
            {
                Value.Integers.Add(GetInteger(*Variable, Index));
            }
        }

        Value.Type        = Variable->bArray ? EUSDExpressionType::List : Value.ElementType;
        Value.ElementType = Variable->bArray ? Value.ElementType : EUSDExpressionType::None;
        if (Value.Type == EUSDExpressionType::String && USDVariableExpression::IsExpression(Variable->Strings[0]))
        {
            Substituted.Add(Name);
            Value = Evaluate(Value.Strings[0]);
            Substituted.Pop();
        }

        return Value;
    }

    const FUSDValue&    Variables;
    TArray<std::string> Substituted;
    int64               NumText  = 0;
    int32               NumSteps = 0;
    int32               Depth    = 0;
};

bool USDVariableExpression::IsExpression(const FString& Text)
{
    return Text.Length() > 2 && Text[0] == '`' && Text[Text.Length() - 1] == '`';
}

bool USDVariableExpression::Evaluate(const FString& Expression, const FUSDValue& Variables, FString& OutText, FString& OutError)
{
    OutText = FString();
    FUSDExpressionEvaluator   Evaluator(Variables);
    const FUSDExpressionValue Value = Evaluator.Evaluate(std::string(StringCast<char>(*Expression).Get()));
    std::string Error = Value.Error;
    if (Error.empty() && Value.Type != EUSDExpressionType::String && Value.Type != EUSDExpressionType::None)
    {
        Error = std::string("it gives a value of type ") + GetTypeName(Value) + ", not a string";
    }

    if (!Error.empty())
    {
        OutError = StringCast<CHAR_T>(Error.c_str(), static_cast<int32>(Error.size())).ToString();
        return false;
    }

    if (Value.Type == EUSDExpressionType::String)
    {
        OutText = StringCast<CHAR_T>(Value.Strings[0].c_str(), static_cast<int32>(Value.Strings[0].size())).ToString();
    }

    return true;
}
