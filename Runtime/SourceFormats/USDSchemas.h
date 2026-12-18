#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

enum class EUSDAPISchemaKind : uint8
{
    NonApplied    = 0,
    SingleApply   = 1,
    MultipleApply = 2,
};

struct FUSDTypedSchema
{
    const CHAR_T* Name;

    /** @brief Whether a prim can have the schema as its type, which an abstract schema such as Gprim can't */
    bool          bConcrete;

    /** @brief The schema's bases, nearest first, and the API schemas built into it, each a list separated by spaces */
    const CHAR_T* Bases;
    const CHAR_T* BuiltinAPIs;
};

struct FUSDAPISchema
{
    const CHAR_T*     Name;
    EUSDAPISchemaKind Kind;

    /** @brief The API schemas this one includes, a list separated by spaces */
    const CHAR_T*     BuiltinAPIs;
};

struct FUSDSchemaProperty
{
    /** @brief The schema whose prim definition gives the property, and its name, a multiple-apply schema's with __INSTANCE_NAME__ in it */
    const CHAR_T* Schema;
    const CHAR_T* Name;

    /** @brief An attribute's value type name, empty for a relationship */
    const CHAR_T* TypeName;
    bool          bUniform;
    bool          bRelationship;
};

// The schema registry of OpenUSD 26.03 with the schema libraries Blender 5.2 ships, as UsdSchemaRegistry and UsdPrimDefinition answer for
// them; plugin schemas aren't known
struct SOURCEFORMATS_API USDSchemas
{
    NODISCARD static const FUSDTypedSchema* FindTypedSchema(const FString& Name);
    NODISCARD static const FUSDAPISchema* FindAPISchema(const FString& Name);

    /**
     * @brief The API schemas a prim has as its prim definition lists them: its type's built-in ones when the type is concrete, then each it
     * applies that the registry knows, a multiple-apply one with an instance name and a single-apply one without, with those it includes
     */
    static void GetAppliedSchemas(const FString& TypeName, const TArray<FString>& Authored, TArray<FString>& OutApplied);

    /**
     * @return Returns the property a prim's definition gives under Name, its type's first and then its applied schemas' in order, or nullptr
     * when the definition has none
     */
    NODISCARD static const FUSDSchemaProperty* FindProperty(const FString& TypeName, const TArray<FString>& Applied, const FString& Name);

    /** @brief Append the words of a list separated by spaces, as the schema tables keep bases and built-in schemas */
    static void AppendWords(const CHAR_T* List, TArray<FString>& OutWords);
};
