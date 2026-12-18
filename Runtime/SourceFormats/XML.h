#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

enum class EXMLStrictness : uint8
{
    // Anything that isn't well-formed is refused
    WellFormed,

    // What pugixml reads is read as it reads it, for formats whose own readers use it: an & that starts no reference XML defines kept as
    // written, < in attribute values, an attribute given twice kept twice, and -- in comments and ]]> in character data passed over
    AsPugiXML,
};

struct FXMLAttribute
{
    FString Name;
    FString Value;
};

struct FXMLElement
{
    /** @brief Its name as written, a namespace prefix included, such as "xi:include" */
    FString Name;
    TArray<FXMLAttribute> Attributes;

    /** @brief Its child elements as indices into the document's elements, in document order, and its parent, -1 for the root */
    TArray<int32> Children;
    int32         Parent = -1;

    /** @brief The character data directly inside it, references and CDATA sections resolved, its pieces joined in order */
    FString Text;

    /** @brief The line its start tag is on, for messages */
    int32 Line = 0;
};

// An XML 1.0 document as a tree of elements, the root first: what a well-formed document says, without validating it against a DTD
class SOURCEFORMATS_API FXMLDocument
{
public:
    /**
     * @brief Parse a well-formed XML 1.0 document in UTF-8, with or without a byte order mark: its declaration, comments, processing
     * instructions and DOCTYPE passed over (internal subsets included), elements with their attributes, character and entity references
     * (the five predefined entities and numeric ones), and CDATA sections. Anything not well-formed is refused with its line, and so is a
     * document in UTF-16 or one that defines entities of its own. AsPugiXML reads what pugixml reads of the rest the same way it does
     */
    static bool Parse(const uint8* Data, uint64 Size, FXMLDocument& OutDocument, FString& OutError, EXMLStrictness Strictness = EXMLStrictness::WellFormed);

    /** @return Returns an element's attribute by name, or nullptr */
    NODISCARD const FString* FindAttribute(int32 Element, const CHAR_T* Name) const;

    NODISCARD FORCEINLINE const TArray<FXMLElement>& GetElements() const
    {
        return Elements;
    }

    NODISCARD FORCEINLINE const FXMLElement& GetElement(int32 Index) const
    {
        return Elements[Index];
    }

private:
    friend class FXMLParser;

    TArray<FXMLElement> Elements;
};
