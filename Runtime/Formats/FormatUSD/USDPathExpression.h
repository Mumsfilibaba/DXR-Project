#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/Function.h"
#include "Core/Containers/String.h"
#include "Core/Templates/Utility/NonCopyable.h"

enum class EUSDPredicateArgType : uint8
{
    Int    = 0,
    Double = 1,
    Bool   = 2,
    String = 3,
};

struct FUSDPredicateArg
{
    /** @brief The argument's keyword, empty for a positional argument */
    FString              Name;
    EUSDPredicateArgType Type = EUSDPredicateArgType::String;

    /** @brief An Int's value, and a Bool's as 0 or 1 */
    int64                Int = 0;
    double               Double = 0.0;
    FString              String;
};

enum class EUSDPredicateCallKind : uint8
{
    /** @brief name */
    Bare  = 0,
    /** @brief name:arg,arg */
    Colon = 1,
    /** @brief name(arg, keyword=arg) */
    Paren = 2,
};

struct FUSDPredicateCall
{
    EUSDPredicateCallKind    Kind = EUSDPredicateCallKind::Bare;
    FString                  Name;
    TArray<FUSDPredicateArg> Args;
};

enum class EUSDPredicateOp : uint8
{
    /** @brief Ordered as SdfPredicateExpression orders them, the tightest binding first */
    Call       = 0,
    Not        = 1,
    ImpliedAnd = 2,
    And        = 3,
    Or         = 4,
};

// A predicate expression as SdfPredicateExpression holds one: its operators in prefix order kept backwards, and its calls in order
class FORMATUSD_API FUSDPredicateExpression
{
public:
    NODISCARD static FUSDPredicateExpression MakeCall(FUSDPredicateCall&& Call);
    NODISCARD static FUSDPredicateExpression MakeNot(FUSDPredicateExpression&& Right);
    NODISCARD static FUSDPredicateExpression MakeOp(EUSDPredicateOp Op, FUSDPredicateExpression&& Left, FUSDPredicateExpression&& Right);

    /** @brief Visit the expression as SdfPredicateExpression::Walk does: Logic for each operator before, between and after its operands, by operand index */
    void Walk(TFunctionRef<void(EUSDPredicateOp, int32)> Logic, TFunctionRef<void(const FUSDPredicateCall&)> Call) const;

    /** @return Returns the expression's text as SdfPredicateExpression::GetText writes it */
    NODISCARD FString GetText() const;

    NODISCARD bool operator==(const FUSDPredicateExpression& Other) const;

    NODISCARD FORCEINLINE bool IsEmpty() const
    {
        return Ops.IsEmpty();
    }

private:
    struct FStackEntry
    {
        EUSDPredicateOp Op = EUSDPredicateOp::Call;
        int32           Operand = 0;
    };

    void WalkWithStack(TFunctionRef<void(const TArray<FStackEntry>&)> Logic, TFunctionRef<void(const FUSDPredicateCall&)> Call) const;

    TArray<EUSDPredicateOp>   Ops;
    TArray<FUSDPredicateCall> Calls;
};

struct FUSDPathPatternComponent
{
    /** @brief The name or glob a path element must match; empty for a stretch, //, and for a predicate on its own */
    FString Text;

    /** @brief The component's predicate in its pattern's predicates, or -1 */
    int32   PredicateIndex = -1;

    /** @brief Whether Text is a plain name rather than a glob */
    bool    bLiteral = false;
};

// A path pattern as SdfPathPattern holds one: the path its literal start makes, then the components that match the elements below it
class FORMATUSD_API FUSDPathPattern
{
public:
    /** @brief Set the pattern's prefix as SdfPathPattern::SetPrefix sets it, ignoring a path that can't start the pattern's components */
    void SetPrefix(const FString& InPrefix);

    /** @brief Append a prim element: a literal name extends the prefix while there are no components yet, anything else becomes a component */
    void AppendChild(const FString& Text, FUSDPredicateExpression&& Predicate);

    /** @brief Append the property element that ends a property pattern */
    void AppendProperty(const FString& Text, FUSDPredicateExpression&& Predicate);

    /** @brief Append a stretch, //, unless the pattern ends in one already */
    void AppendStretchIfPossible();

    NODISCARD bool HasLeadingStretch() const;
    NODISCARD bool HasTrailingStretch() const;

    /** @return Returns the pattern's text as SdfPathPattern::GetText writes it */
    NODISCARD FString GetText() const;

    NODISCARD bool operator==(const FUSDPathPattern& Other) const;

    NODISCARD FORCEINLINE const FString& GetPrefix() const
    {
        return Prefix;
    }

    NODISCARD FORCEINLINE const TArray<FUSDPathPatternComponent>& GetComponents() const
    {
        return Components;
    }

    NODISCARD FORCEINLINE const TArray<FUSDPredicateExpression>& GetPredicates() const
    {
        return Predicates;
    }

    NODISCARD FORCEINLINE bool IsProperty() const
    {
        return bProperty;
    }

private:
    FString                          Prefix;
    TArray<FUSDPathPatternComponent> Components;
    TArray<FUSDPredicateExpression>  Predicates;
    bool                             bProperty = false;
};

enum class EUSDPathExpressionOp : uint8
{
    /** @brief Ordered as SdfPathExpression orders them, the tightest binding first */
    Complement    = 0,
    ImpliedUnion  = 1,
    Union         = 2,
    Intersection  = 3,
    Difference    = 4,
    ExpressionRef = 5,
    Pattern       = 6,
};

struct FUSDExpressionReference
{
    /** @brief The referenced collection's prim; empty for a collection on the expression's own prim, %:name, and for the weaker reference, %_ */
    FString Path;

    /** @brief The collection's name, _ for the weaker reference */
    FString Name;
};

// A path expression as SdfPathExpression holds one: its operators in prefix order kept backwards, its references and its patterns in order.
// The empty expression matches nothing
class FORMATUSD_API FUSDPathExpression
{
public:
    /**
     * @brief Parse Text as SdfPathExpression's grammar parses it: patterns, expression references, ~ + & - and implied unions, groups, and
     * braced predicates with their calls and arguments. Empty text is the empty expression; text that isn't valid is refused with the
     * character where it stopped in OutError
     */
    static bool Parse(const FString& Text, FUSDPathExpression& OutExpression, FString& OutError);

    /** @return Returns //, the expression that matches everything */
    NODISCARD static FUSDPathExpression Everything();

    /** @brief The complement and binary operators as SdfPathExpression makes them, simplified where an operand is nothing or everything */
    NODISCARD static FUSDPathExpression MakeComplement(FUSDPathExpression&& Right);
    NODISCARD static FUSDPathExpression MakeOp(EUSDPathExpressionOp Op, FUSDPathExpression&& Left, FUSDPathExpression&& Right);
    NODISCARD static FUSDPathExpression MakeAtom(FUSDPathPattern&& Pattern);
    NODISCARD static FUSDPathExpression MakeAtom(FUSDExpressionReference&& Reference);

    /** @brief Visit the expression as SdfPathExpression::Walk does */
    void Walk(TFunctionRef<void(EUSDPathExpressionOp, int32)> Logic, TFunctionRef<void(const FUSDExpressionReference&)> Reference,
              TFunctionRef<void(const FUSDPathPattern&)> Pattern) const;

    /** @return Returns the expression with relative pattern prefixes and reference paths made absolute against Anchor */
    NODISCARD FUSDPathExpression MakeAbsolute(const FString& Anchor) const;

    /**
     * @return Returns the expression moved into another namespace as UsdStage moves an opinion's: each pattern prefix and reference path
     * mapped by Map, those it can't map, which it returns empty for, replaced with nothing, and patterns that start with // kept as they are
     */
    NODISCARD FUSDPathExpression MapPaths(TFunctionRef<FString(const FString&)> Map) const;

    /** @return Returns the expression with each reference replaced by what Resolve gives for it */
    NODISCARD FUSDPathExpression ResolveReferences(TFunctionRef<FUSDPathExpression(const FUSDExpressionReference&)> Resolve) const;

    /** @return Returns the expression composed over a weaker one: each weaker reference, %_, replaced by Weaker */
    NODISCARD FUSDPathExpression ComposeOver(const FUSDPathExpression& Weaker) const;

    NODISCARD bool ContainsWeakerReference() const;

    /** @return Returns the expression's text as SdfPathExpression::GetText writes it */
    NODISCARD FString GetText() const;

    NODISCARD bool operator==(const FUSDPathExpression& Other) const;

    NODISCARD FORCEINLINE int32 GetNumPatterns() const
    {
        return Patterns.Size();
    }

    NODISCARD FORCEINLINE bool IsEmpty() const
    {
        return Ops.IsEmpty();
    }

private:
    struct FStackEntry
    {
        EUSDPathExpressionOp Op = EUSDPathExpressionOp::Pattern;
        int32                Operand = 0;
    };

    void WalkWithStack(TFunctionRef<void(const TArray<FStackEntry>&)> Logic,
                       TFunctionRef<void(const FUSDExpressionReference&)> Reference, TFunctionRef<void(const FUSDPathPattern&)> Pattern) const;

    NODISCARD FUSDPathExpression Rebuild(TFunctionRef<FUSDPathExpression(const FUSDExpressionReference&)> Reference,
                                         TFunctionRef<FUSDPathExpression(const FUSDPathPattern&)> Pattern) const;

    TArray<EUSDPathExpressionOp>    Ops;
    TArray<FUSDExpressionReference> References;
    TArray<FUSDPathPattern>         Patterns;
};

// A predicate call bound to its arguments, as an SdfPredicateLibrary binds one: whether the object at a path satisfies it
using FUSDPredicateFunction = TFunction<bool(const FString&)>;

// A path expression made ready to match paths as SdfPathExpressionEval matches them: its predicates bound by a library, a predicate
// expression with a call the library can't bind never holding, and an expression with references left in it matching nothing
class FORMATUSD_API FUSDPathExpressionEvaluator : public FNonCopyable
{
public:
    FUSDPathExpressionEvaluator(const FUSDPathExpression& Expression, TFunctionRef<FUSDPredicateFunction(const FUSDPredicateCall&)> Bind);
    ~FUSDPathExpressionEvaluator();

    /** @return Returns whether the prim or property at an absolute Path matches the expression */
    NODISCARD bool Match(const FString& Path);

    /** @return Returns false when the expression couldn't be made ready, as one with references left in it can't */
    NODISCARD FORCEINLINE bool IsValid() const
    {
        return bValid;
    }

private:
    enum class EOp : uint8
    {
        EvalPattern = 0,
        Not         = 1,
        Open        = 2,
        Close       = 3,
        Or          = 4,
        And         = 5,
    };

    struct FProgram
    {
        TArray<EOp>                   Ops;
        TArray<FUSDPredicateFunction> Functions;
    };

    struct FComponent
    {
        FString Text;
        bool    bGlob = false;
        int32   Program = -1;
    };

    struct FSegment
    {
        int32 Begin = 0;
        int32 End = 0;
    };

    struct FPattern
    {
        FString            Prefix;
        TArray<FComponent> Components;
        TArray<FSegment>   Segments;
        TArray<FProgram>   Programs;
        bool               bStretchBegin = false;
        bool               bStretchEnd = false;
        uint8              MatchType = 0;
    };

    NODISCARD bool RunProgram(FProgram& Program, const FString& Path);
    NODISCARD bool MatchPattern(FPattern& Pattern, const FString& Path);
    NODISCARD bool CheckExactMatch(FPattern& Pattern, const FSegment& Segment, const TArray<FString>& Prefixes, int32 End, int32& InOutLocation);
    NODISCARD bool CheckMatch(FPattern& Pattern, const FSegment& Segment, const TArray<FString>& Prefixes, int32 End, int32& InOutLocation);

    TArray<EOp>      Ops;
    TArray<FPattern> Patterns;
    bool             bValid = true;
};
