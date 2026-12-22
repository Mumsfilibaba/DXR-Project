#pragma once
#include "Core/Containers/Pair.h"
#include "FormatMaterialX/MaterialX.h"

// MaterialX's string utilities, as its Util.cpp and Value.cpp behave
struct FORMATMATERIALX_API FMaterialXStrings
{
    /** @return Returns the pieces between runs of separators, none of them empty, as splitString does */
    static TArray<FString> Split(const FString& Text, const CHAR_T* Separators);

    /** @return Returns a text without the spaces at either end, and only spaces, as trimSpaces does */
    static FString TrimSpaces(const FString& Text);

    static FString Join(const TArray<FString>& Parts, const CHAR_T* Separator);

    /** @return Returns a text with every occurrence of a piece replaced, scanning on after each replacement */
    static FString Replace(const FString& Text, const FString& From, const FString& To);

    /** @return Returns a name with every character but letters, digits, underscores and colons made an underscore */
    static FString CreateValidName(const FString& Name);

    /** @return Returns a name with its trailing number counted up, or with 2 appended when it has none */
    static FString IncrementName(const FString& Name);

    /** @return Returns whether a text starts with an integer as std::stoi reads one, and its value */
    static bool ParseLeadingInt(const FString& Text, int32& OutValue);

    /** @return Returns whether a text reads as a value of a type as MaterialX's stringToData does, and the number for integer and float */
    static bool ParseValue(const FString& Text, const FString& Type, double& OutNumber);

    /** @return Returns whether two target strings share a target, or either is empty */
    static bool TargetStringsMatch(const FString& Target1, const FString& Target2);

    /** @return Returns whether two geometry strings name a path in common, as geomStringsMatch does */
    static bool GeomStringsMatch(const FString& Geom1, const FString& Geom2);
};

// MaterialX's TreeIterator: depth first from an element, its children found by position each step, so the walk follows the tree as it
// changes the way MaterialX's does
class FMaterialXTreeWalk
{
public:
    explicit FMaterialXTreeWalk(FMaterialXElement* Start)
        : Current(Start)
    {
    }

    void Next()
    {
        if (Current && !Current->GetChildren().IsEmpty())
        {
            Stack.Emplace(Current, 0);
            Current = Current->GetChildren()[0].Get();
            return;
        }

        while (!Stack.IsEmpty())
        {
            TPair<FMaterialXElement*, int32>& Frame = Stack.Last();
            if (Frame.Second + 1 < Frame.First->GetChildren().Size())
            {
                Current = Frame.First->GetChildren()[++Frame.Second].Get();
                return;
            }

            Stack.Pop();
        }

        Current = nullptr;
    }

    NODISCARD FORCEINLINE FMaterialXElement* Get() const
    {
        return Current;
    }

private:
    FMaterialXElement* Current;
    TArray<TPair<FMaterialXElement*, int32>> Stack;
};
