#pragma once
#include "Core/Xml/XmlTypes.h"
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

struct FXmlAttribute
{
    FString Name;
    FString Value;
};

struct FXmlElement
{
    /** @brief Its name as written, a namespace prefix included, such as "xi:include" */
    FString Name;
    TArray<FXmlAttribute> Attributes;

    /** @brief Its child elements as indices into the document's elements, in document order, and its parent, -1 for the root */
    TArray<int32> Children;
    int32         Parent = -1;

    /** @brief The character data directly inside it, references and CDATA sections resolved, its pieces joined in order */
    FString Text;

    /** @brief The line its start tag is on, for messages */
    int32 Line = 0;
};

// An XML 1.0 document as a tree of elements, the root first: what a well-formed document says, without validating it against a DTD
class CORE_API FXmlDocument
{
public:
    FXmlDocument();
    ~FXmlDocument();

    FXmlDocument(const FXmlDocument& Other);
    FXmlDocument(FXmlDocument&& Other);

    FXmlDocument& operator=(const FXmlDocument& Other);
    FXmlDocument& operator=(FXmlDocument&& Other);

    /** @return Returns an element's attribute by name, or nullptr */
    NODISCARD const FString* FindAttribute(int32 Element, const CHAR_T* Name) const;

    NODISCARD FORCEINLINE const TArray<FXmlElement>& GetElements() const
    {
        return Elements;
    }

    NODISCARD FORCEINLINE const FXmlElement& GetElement(int32 Index) const
    {
        return Elements[Index];
    }

private:
    friend class FXmlReader;

    TArray<FXmlElement> Elements;
};
