#pragma once
#include "Core/Math/Float.h"
#include "SourceFormats/USD.h"

#include <limits>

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

inline constexpr int32 NumListOpParts = 6;

// Array edits' indexes: the end of the array, which an append inserts at
inline constexpr int64 ArrayEditEndIndex = std::numeric_limits<int64>::min();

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
    for (int32 Part = 0; Part < NumListOpParts; ++Part)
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

// Knots in time order, a later knot at the same time replacing the earlier one
inline void AddKnot(FUSDValue& Spline, FUSDValue&& Knot)
{
    TArray<FUSDValue>& Knots = GetChildren(Spline);
    const double Time = USD::GetComponent(Knot, static_cast<int32>(EUSDKnotNumber::Time));
    int32 At = 0;
    while (At < Knots.Size() && USD::GetComponent(Knots[At], static_cast<int32>(EUSDKnotNumber::Time)) < Time)
    {
        ++At;
    }

    if (At < Knots.Size() && USD::GetComponent(Knots[At], static_cast<int32>(EUSDKnotNumber::Time)) == Time)
    {
        Knots[At] = ::Move(Knot);
    }
    else
    {
        Knots.Insert(At, ::Move(Knot));
    }
}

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
