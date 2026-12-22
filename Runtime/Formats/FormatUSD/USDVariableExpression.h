#pragma once
#include "FormatUSD/USD.h"

// Variable expressions as SdfVariableExpression reads and evaluates them: text between backquotes such as `"./Car_${LOD}.usd"`, made of strings
// that variables are put into, variables, numbers, lists and functions, which a layer's asset paths and variant selections can be
struct USDVariableExpression
{
    NODISCARD static bool IsExpression(const FString& Text);

    /**
     * @brief The text Expression gives with Variables, an expressionVariables dictionary: empty when it gives None. False with the reason in
     * OutError when it can't be read or evaluated, or gives something other than a string
     */
    static bool Evaluate(const FString& Expression, const FUSDValue& Variables, FString& OutText, FString& OutError);
};
