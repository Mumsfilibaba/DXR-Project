#pragma once
#include "Core/Algorithms/Algorithm.h"
#include "Core/Math/Float.h"
#include "FormatUSD/USD.h"

#include <limits>
#include <string>
#include <type_traits>

// Internal to the USD readers: how the text and crate readers build the same values

enum class EUSDListOpPart : uint8
{
    Explicit  = 0,
    Added     = 1,
    Prepended = 2,
    Appended  = 3,
    Deleted   = 4,
    Ordered   = 5,
};

inline constexpr int32 NUM_LIST_OP_PARTS = 6;

// How many elements deep a layer's paths may go, and targets inside targets: far past any real file's, and what composing one recurses to
inline constexpr int32 MAX_PATH_DEPTH        = 256;
inline constexpr int32 MAX_PATH_TARGET_DEPTH = 16;

// Array edits' indexes: the end of the array, which an append inserts at
inline constexpr int64 ARRAY_EDIT_END_INDEX = std::numeric_limits<int64>::min();

// The end of the identifier that starts at Start, or Start when none does: letters, digits and underscores, a digit not first, and
// anything past ASCII
inline int32 FindIdentifierEnd(const FString& Text, int32 Start)
{
    int32 End = Start;
    for (; End < Text.Length(); ++End)
    {
        const uint32 Character = static_cast<uint32>(static_cast<std::make_unsigned_t<CHAR_T>>(Text[End]));
        const bool   bLetter   = (Character >= 'a' && Character <= 'z') || (Character >= 'A' && Character <= 'Z') || Character == '_' || Character >= 0x80;
        const bool   bDigit    = Character >= '0' && Character <= '9';
        if (!bLetter && (!bDigit || End == Start))
        {
            break;
        }
    }

    return End;
}

// The end of the property name that starts at Start, identifiers with a colon between each two, or Start when none does
inline int32 FindPropertyNameEnd(const FString& Text, int32 Start)
{
    int32 End = FindIdentifierEnd(Text, Start);
    while (End > Start && End < Text.Length() && Text[End] == ':')
    {
        const int32 Next = FindIdentifierEnd(Text, End + 1);
        if (Next == End + 1)
        {
            return Start;
        }

        End = Next;
    }

    return End;
}

inline bool IsPrimName(const FString& Name)
{
    return !Name.IsEmpty() && FindIdentifierEnd(Name, 0) == Name.Length();
}

inline bool IsPropertyName(const FString& Name)
{
    return !Name.IsEmpty() && FindPropertyNameEnd(Name, 0) == Name.Length();
}

// Whether a variant set's or a variant's name can stand in a path. OpenUSD allows fewer characters, but these are the ones that would change what the path says
inline bool IsVariantName(const FString& Name)
{
    for (int32 Index = 0; Index < Name.Length(); ++Index)
    {
        if (Name[Index] == '{' || Name[Index] == '}' || Name[Index] == '[' || Name[Index] == ']' || Name[Index] == '=' || Name[Index] == '/')
        {
            return false;
        }
    }

    return true;
}

// Whether a path is absolute and Sdf's grammar allows it: prims and variant selections, then, unless it's prims only, a property and its target
// or mapper
inline bool IsValidPath(const FString& Path, bool bPrimsOnly = false, int32 Depth = 0)
{
    const int32 Length = Path.Length();
    if (Length == 0 || Path[0] != '/' || Depth > MAX_PATH_TARGET_DEPTH)
    {
        return false;
    }

    if (Length == 1)
    {
        return true;
    }

    int32 Position  = 1;
    int32 NameStart = 1;
    while (true)
    {
        NameStart = Position;
        Position  = FindIdentifierEnd(Path, Position);
        if (Position == NameStart)
        {
            return false;
        }

        bool bSelection = false;
        while (Position < Length && Path[Position] == '{')
        {
            const int32 Equals = Path.Find(TEXT("="), Position + 1);
            const int32 End    = Equals < 0 ? -1 : Path.Find(TEXT("}"), Equals + 1);
            if (End < 0 || !IsVariantName(Path.SubString(Position + 1, Equals - Position - 1)) || !IsVariantName(Path.SubString(Equals + 1, End - Equals - 1)))
            {
                return false;
            }

            Position   = End + 1;
            bSelection = true;
        }

        if (Position == Length)
        {
            return true;
        }

        if (Path[Position] == '.')
        {
            if (bPrimsOnly)
            {
                return false;
            }

            break;
        }

        // A prim follows a slash, or a variant selection directly
        if (!bSelection && Path[Position] != '/')
        {
            return false;
        }

        Position += bSelection ? 0 : 1;
    }

    NameStart = Position + 1;
    Position  = FindPropertyNameEnd(Path, NameStart);
    if (Position == NameStart)
    {
        return false;
    }

    // Targets, and after one an attribute of the relationship's own, a mapper or an expression, and a mapper's arguments
    bool bAfterTarget = false;
    while (Position < Length)
    {
        if (Path[Position] == '[' && !bAfterTarget)
        {
            int32 End     = Position + 1;
            int32 Nesting = 1;
            for (; End < Length && Nesting > 0; ++End)
            {
                Nesting += Path[End] == '[' ? 1 : (Path[End] == ']' ? -1 : 0);
            }

            if (Nesting > 0 || !IsValidPath(Path.SubString(Position + 1, End - Position - 2), false, Depth + 1))
            {
                return false;
            }

            Position     = End;
            bAfterTarget = true;
            continue;
        }

        if (Path[Position] != '.')
        {
            return false;
        }

        NameStart = Position + 1;
        Position  = FindPropertyNameEnd(Path, NameStart);
        const FString Name = Path.SubString(NameStart, Position - NameStart);
        if (Position == NameStart || (!bAfterTarget && Name != TEXT("mapper") && Name != TEXT("expression")))
        {
            return false;
        }

        bAfterTarget = false;
    }

    return true;
}

// The path of a child of a prim or variant: a variant's children follow its selection without a slash
inline FString GetChildPath(const FString& Parent, const FString& Name)
{
    if (Parent == TEXT("/"))
    {
        return Parent + Name;
    }

    return Parent.EndsWith(TEXT("}")) ? Parent + Name : Parent + TEXT("/") + Name;
}

// The character an escape in a string stands for, as TfEscapeString reads one. Cursor is past the backslash, and moves past the escape
inline void ReadEscape(const char*& Cursor, const char* End, std::string& OutText)
{
    const char Escape = *Cursor++;
    switch (Escape)
    {
        case 'n': OutText += '\n'; return;
        case 't': OutText += '\t'; return;
        case 'r': OutText += '\r'; return;
        case 'a': OutText += '\a'; return;
        case 'b': OutText += '\b'; return;
        case 'f': OutText += '\f'; return;
        case 'v': OutText += '\v'; return;
        default:  break;
    }

    const bool bHex = Escape == 'x';
    if (!bHex && (Escape < '0' || Escape > '7'))
    {
        OutText += Escape;
        return;
    }

    int32 Value = bHex ? 0 : Escape - '0';
    for (int32 Digit = bHex ? 0 : 1; Digit < (bHex ? 2 : 3) && Cursor < End; ++Digit, ++Cursor)
    {
        const char Lower = static_cast<char>(*Cursor | 0x20);
        const bool bLetter = bHex && Lower >= 'a' && Lower <= 'f';
        if (!bLetter && (*Cursor < '0' || *Cursor > (bHex ? '9' : '7')))
        {
            break;
        }

        Value = Value * (bHex ? 16 : 8) + (bLetter ? Lower - 'a' + 10 : *Cursor - '0');
    }

    OutText += static_cast<char>(Value);
}

template<typename ElementType>
inline void AppendBytes(TArray<uint8>& OutData, ElementType Value)
{
    OutData.Append(reinterpret_cast<const uint8*>(&Value), static_cast<int32>(sizeof(ElementType)));
}

inline FUSDValue MakeValue(EUSDValueType Type, bool bArray = false)
{
    FUSDValue Value;
    Value.Type   = Type;
    Value.bArray = bArray;
    return Value;
}

inline TArray<FUSDValue>& GetChildren(FUSDValue& Value)
{
    if (!Value.Children)
    {
        Value.Children = MakeSharedPtr<TArray<FUSDValue>>();
    }

    return *Value.Children;
}

// A value's own copy of its children, which copies of a value otherwise share, so changing them leaves the value it was copied from as it was
inline void DetachChildren(FUSDValue& Value)
{
    if (Value.Children)
    {
        Value.Children = MakeSharedPtr<TArray<FUSDValue>>(*Value.Children);
    }
}

inline FUSDValue MakeEnum(EUSDValueType Type, uint8 Value)
{
    FUSDValue Enum = MakeValue(Type);
    Enum.Data.Add(Value);
    return Enum;
}

inline FUSDValue MakeBool(bool bValue)
{
    FUSDValue Value = MakeValue(EUSDValueType::Bool);
    Value.Data.Add(bValue ? 1 : 0);
    return Value;
}

inline FUSDValue MakeText(EUSDValueType Type, const FString& Text)
{
    FUSDValue Value = MakeValue(Type);
    Value.Strings.Add(Text);
    return Value;
}

inline FUSDValue MakeIndex(int64 Index)
{
    FUSDValue Value = MakeValue(EUSDValueType::Int64, true);
    AppendBytes(Value.Data, Index);
    return Value;
}

inline FUSDValue MakeSize(int64 Size)
{
    FUSDValue Value = MakeValue(EUSDValueType::Int64);
    AppendBytes(Value.Data, Size);
    return Value;
}

inline EUSDValueType GetListOpItemType(EUSDValueType ListOpType)
{
    switch (ListOpType)
    {
        case EUSDValueType::TokenListOp:        return EUSDValueType::Token;
        case EUSDValueType::StringListOp:       return EUSDValueType::String;
        case EUSDValueType::PathListOp:         return EUSDValueType::Path;
        case EUSDValueType::IntListOp:          return EUSDValueType::Int;
        case EUSDValueType::Int64ListOp:        return EUSDValueType::Int64;
        case EUSDValueType::UIntListOp:         return EUSDValueType::UInt;
        case EUSDValueType::UInt64ListOp:       return EUSDValueType::UInt64;
        case EUSDValueType::ReferenceListOp:    return EUSDValueType::Reference;
        case EUSDValueType::PayloadListOp:      return EUSDValueType::Payload;
        case EUSDValueType::UnregisteredListOp: return EUSDValueType::UnregisteredValue;
        default:                                return EUSDValueType::Invalid;
    }
}

inline FUSDValue MakeListOp(EUSDValueType ListOpType)
{
    FUSDValue ListOp = MakeValue(ListOpType);
    ListOp.Data.Add(0);
    TArray<FUSDValue>& Parts = GetChildren(ListOp);
    for (int32 Part = 0; Part < NUM_LIST_OP_PARTS; ++Part)
    {
        Parts.Add(MakeValue(GetListOpItemType(ListOpType), true));
    }

    return ListOp;
}

// A spline with the defaults OpenUSD gives one: Bezier, held both ways, no inner loops and no knots
inline FUSDValue MakeSpline(const FString& ValueType)
{
    FUSDValue Spline = MakeValue(EUSDValueType::Spline);
    Spline.Strings = { ValueType, FString(TEXT("bezier")), FString(TEXT("held")), FString(TEXT("held")) };
    for (int32 Number = 0; Number < static_cast<int32>(EUSDSplineNumber::Count); ++Number)
    {
        const bool bBoundary = Number == static_cast<int32>(EUSDSplineNumber::PreLoopBoundary) || Number == static_cast<int32>(EUSDSplineNumber::PostLoopBoundary);
        AppendBytes(Spline.Data, bBoundary ? std::numeric_limits<double>::quiet_NaN() : 0.0);
    }

    GetChildren(Spline);
    return Spline;
}

// A knot with the defaults OpenUSD gives one: held after it, single-valued, zero tangents with no algorithm
inline FUSDValue MakeKnot(double Time)
{
    FUSDValue Knot = MakeValue(EUSDValueType::Double, true);
    Knot.Strings = { FString(TEXT("held")), FString(TEXT("none")), FString(TEXT("none")) };
    for (int32 Number = 0; Number < static_cast<int32>(EUSDKnotNumber::Count); ++Number)
    {
        AppendBytes(Knot.Data, Number == static_cast<int32>(EUSDKnotNumber::Time) ? Time : 0.0);
    }

    return Knot;
}

inline void SetSplineNumber(FUSDValue& Value, int32 Index, double Number)
{
    Memory::Memcpy(Value.Data.Data() + Index * static_cast<int32>(sizeof(double)), &Number, sizeof(double));
}

// A spline's value in its value type, as OpenUSD keeps it: floats and halves rounded, doubles and time codes as they are
inline double RoundSplineValue(const FString& ValueType, double Value)
{
    if (ValueType == TEXT("float"))
    {
        return static_cast<double>(static_cast<float>(Value));
    }

    if (ValueType == TEXT("half"))
    {
        return static_cast<double>(FFloat16(static_cast<float>(Value)).GetFloat());
    }

    return Value;
}

// Puts samples or knots in time order, the last of those at one time kept as OpenUSD's maps do. Most files write them that way already
inline void SortByTime(TArray<double>& Times, TArray<FUSDValue>& Values)
{
    int32 NumSorted = 1;
    while (NumSorted < Times.Size() && Times[NumSorted - 1] < Times[NumSorted])
    {
        ++NumSorted;
    }

    if (NumSorted >= Times.Size())
    {
        return;
    }

    TArray<int32> Order;
    Order.Reserve(Times.Size());
    for (int32 Index = 0; Index < Times.Size(); ++Index)
    {
        Order.Add(Index);
    }

    Algorithm::StableSort(Order, [&Times](int32 Left, int32 Right)
    {
        return Times[Left] < Times[Right];
    });

    TArray<double>    SortedTimes;
    TArray<FUSDValue> SortedValues;
    SortedTimes.Reserve(Times.Size());
    SortedValues.Reserve(Times.Size());
    for (int32 Index = 0; Index < Order.Size(); ++Index)
    {
        if (Index + 1 == Order.Size() || Times[Order[Index]] != Times[Order[Index + 1]])
        {
            SortedTimes.Add(Times[Order[Index]]);
            SortedValues.Add(::Move(Values[Order[Index]]));
        }
    }

    Times  = ::Move(SortedTimes);
    Values = ::Move(SortedValues);
}

inline TArray<double> GetKnotTimes(const TArray<FUSDValue>& Knots)
{
    TArray<double> Times;
    Times.Reserve(Knots.Size());
    for (const FUSDValue& Knot : Knots)
    {
        Times.Add(USD::GetComponent(Knot, static_cast<int32>(EUSDKnotNumber::Time)));
    }

    return Times;
}

// How many of Count sorted times, which GetTime gives by index, are before Time
template<typename GetTimeType>
int32 CountTimesBefore(int32 Count, double Time, GetTimeType&& GetTime)
{
    int32 Begin = 0;
    int32 End   = Count;
    while (Begin < End)
    {
        const int32 Middle = Begin + (End - Begin) / 2;
        if (GetTime(Middle) < Time)
        {
            Begin = Middle + 1;
        }
        else
        {
            End = Middle;
        }
    }

    return Begin;
}

inline void SortKnots(FUSDValue& Spline)
{
    TArray<FUSDValue>& Knots = GetChildren(Spline);
    TArray<double>     Times = GetKnotTimes(Knots);
    SortByTime(Times, Knots);
}

// The type of value a metadata field that Sdf or the plugins of OpenUSD's own schemas register holds, or Invalid for one they don't
EUSDValueType GetMetadataType(const FString& Name);

// The fields Sdf's schema requires of each kind of spec, their fallbacks filled in where a layer leaves them out, as OpenUSD's API reports
// them: a prim's or variant's specifier, a property's custom and variability, and an attribute's type name
inline void AddRequiredFields(FUSDLayer& Layer)
{
    for (FUSDSpec& Spec : Layer.Specs)
    {
        const auto AddField = [&Spec](const CHAR_T* Name, FUSDValue&& Fallback)
        {
            if (!USD::FindField(Spec, Name))
            {
                FUSDField& Field = Spec.Fields.Emplace();
                Field.Name  = FString(Name);
                Field.Value = ::Move(Fallback);
            }
        };

        if (Spec.Type == EUSDSpecType::Prim || Spec.Type == EUSDSpecType::Variant)
        {
            AddField(TEXT("specifier"), MakeEnum(EUSDValueType::Specifier, static_cast<uint8>(EUSDSpecifier::Over)));
        }
        else if (Spec.Type == EUSDSpecType::Attribute || Spec.Type == EUSDSpecType::Relationship)
        {
            AddField(TEXT("custom"), MakeBool(false));
            AddField(TEXT("variability"), MakeEnum(EUSDValueType::Variability, static_cast<uint8>(EUSDVariability::Varying)));
            if (Spec.Type == EUSDSpecType::Attribute)
            {
                AddField(TEXT("typeName"), MakeText(EUSDValueType::Token, FString()));
            }
        }
    }
}
