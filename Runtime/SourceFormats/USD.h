#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/Map.h"
#include "Core/Containers/SharedPtr.h"
#include "Core/Containers/String.h"

enum class EUSDValueType : uint8
{
    /** @brief Invalid to AnimationBlock are numbered as crate files number them */
    Invalid             = 0,
    Bool                = 1,
    UChar               = 2,
    Int                 = 3,
    UInt                = 4,
    Int64               = 5,
    UInt64              = 6,
    Half                = 7,
    Float               = 8,
    Double              = 9,
    String              = 10,
    Token               = 11,
    AssetPath           = 12,
    Matrix2d            = 13,
    Matrix3d            = 14,
    Matrix4d            = 15,
    Quatd               = 16,
    Quatf               = 17,
    Quath               = 18,
    Vec2d               = 19,
    Vec2f               = 20,
    Vec2h               = 21,
    Vec2i               = 22,
    Vec3d               = 23,
    Vec3f               = 24,
    Vec3h               = 25,
    Vec3i               = 26,
    Vec4d               = 27,
    Vec4f               = 28,
    Vec4h               = 29,
    Vec4i               = 30,
    Dictionary          = 31,
    TokenListOp         = 32,
    StringListOp        = 33,
    PathListOp          = 34,
    ReferenceListOp     = 35,
    IntListOp           = 36,
    Int64ListOp         = 37,
    UIntListOp          = 38,
    UInt64ListOp        = 39,
    PathVector          = 40,
    TokenVector         = 41,
    Specifier           = 42,
    Permission          = 43,
    Variability         = 44,
    VariantSelectionMap = 45,
    TimeSamples         = 46,
    Payload             = 47,
    DoubleVector        = 48,
    LayerOffsetVector   = 49,
    StringVector        = 50,
    ValueBlock          = 51,
    Value               = 52,
    UnregisteredValue   = 53,
    UnregisteredListOp  = 54,
    PayloadListOp       = 55,
    TimeCode            = 56,
    PathExpression      = 57,
    Relocates           = 58,
    Spline              = 59,
    AnimationBlock      = 60,

    /** @brief A single path, a reference, a display unit, an array edit */
    Path                = 100,
    Reference           = 101,
    Unit                = 102,
    ArrayEdit           = 103,
};

enum class EUSDSpecType : uint8
{
    Unknown            = 0,
    Attribute          = 1,
    Connection         = 2,
    Expression         = 3,
    Mapper             = 4,
    MapperArg          = 5,
    Prim               = 6,
    PseudoRoot         = 7,
    Relationship       = 8,
    RelationshipTarget = 9,
    Variant            = 10,
    VariantSet         = 11,
};

enum class EUSDSpecifier : uint8
{
    Def   = 0,
    Over  = 1,
    Class = 2,
};

enum class EUSDVariability : uint8
{
    Varying = 0,
    Uniform = 1,
};

enum class EUSDPermission : uint8
{
    Public  = 0,
    Private = 1,
};

struct FUSDValue
{
    EUSDValueType Type   = EUSDValueType::Invalid;
    bool          bArray = false;

    /** @brief Numbers, booleans and enums, each element's components in their type's little-endian bytes: halves as 16 bits, quaternions imaginary first, matrices row by row */
    TArray<uint8> Data;

    /** @brief Strings, tokens, asset paths and paths */
    TArray<FString> Strings;

    /**
     * @brief The values a structure holds. How each structure uses Data, Strings and Children:
     * - Dictionary: Strings its keys, Children its values
     * - list ops: Data[0] is 1 when explicit, Children six arrays of items: explicit, added, prepended, appended, deleted and ordered
     * - Reference and Payload: Strings the asset path and prim path, Data the layer offset and scale as doubles, a reference's Children its
     *   custom data dictionary
     * - TimeSamples: Data the times as doubles, Children the values
     * - VariantSelectionMap and Relocates: Strings pairs of set and variant, or source and target
     * - LayerOffsetVector: Data pairs of offset and scale as doubles
     * - Spline: Children its items in the order written (curve type, extrapolations, loop, knots), each a Value array of its words, numbers,
     *   marks (":", ";", "&", parentheses and the commas inside them, as tokens) and dictionaries
     * - ArrayEdit: Children its instructions, each a Token naming it (prepend, append, write, insert, erase, minsize, resize, maxsize) with
     *   its operands as Children: an element literal, an index [n] as an Int64 array of one, or a size as an Int64
     */
    TSharedPtr<TArray<FUSDValue>> Children;
};

struct FUSDField
{
    FString   Name;
    FUSDValue Value;
};

struct FUSDSpec
{
    FString           Path;
    EUSDSpecType      Type = EUSDSpecType::Unknown;
    TArray<FUSDField> Fields;
};

struct FUSDLayer
{
    TArray<FUSDSpec>     Specs;
    TMap<FString, int32> SpecIndices;
};

struct SOURCEFORMATS_API USD
{
    /** @return Returns true when the bytes start with the text format's header, #usda */
    NODISCARD static bool IsUSDA(const uint8* Data, uint64 Size);

    /**
     * @brief Read a text layer into its specs and fields as OpenUSD's text format parser makes them, every construct of its grammar
     * included; what isn't valid is refused with its line and what was expected in OutError
     */
    static bool ReadUSDA(const uint8* Data, uint64 Size, FUSDLayer& OutLayer, FString& OutError);

    NODISCARD static const FUSDSpec* FindSpec(const FUSDLayer& Layer, const FString& Path);

    NODISCARD static const FUSDValue* FindField(const FUSDSpec& Spec, const CHAR_T* Name);

    /** @return Returns the bytes one component of a value of Type takes, 0 for a type that isn't numbers */
    NODISCARD static int32 GetComponentSize(EUSDValueType Type);

    /** @return Returns the components an element of Type has: 3 for a Vec3f, 4 for a quaternion, 16 for a Matrix4d */
    NODISCARD static int32 GetNumComponents(EUSDValueType Type);

    /** @return Returns how many elements a numeric value holds */
    NODISCARD static int32 GetNumElements(const FUSDValue& Value);

    /** @brief A component of a numeric value as a double: Index counts components across the elements */
    NODISCARD static double GetComponent(const FUSDValue& Value, int32 Index);
};
