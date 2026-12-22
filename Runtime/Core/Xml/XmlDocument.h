#pragma once
#include "Core/Xml/XmlTypes.h"
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"
#include "Core/Containers/StringView.h"

struct FXmlAttribute
{
    FString Name;
    FString Value;

    /** @brief Its namespace among the document's, or -1 for none, which is what one without a prefix is in */
    int32 Namespace = -1;

    /** @brief The DOCTYPE's default for an attribute the tag leaves out */
    bool bIsDefault = false;
};

struct FXmlNode
{
    EXmlNodeType Type = EXmlNodeType::Text;

    /** @brief The element it is, as an index into the document's elements, or -1 */
    int32 Element = -1;

    /** @brief A processing instruction's target, or the root element a DOCTYPE names */
    FString Name;

    /** @brief What it holds, without its markup. A DOCTYPE's is what follows its name, as written */
    FString Text;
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

    /** @brief Everything directly inside it in document order, when nodes are kept */
    TArray<FXmlNode> Nodes;

    /** @brief Its namespace among the document's, or -1 for none */
    int32 Namespace = -1;

    /** @brief The line its start tag is on, for messages */
    int32 Line = 0;
};

// An XML 1.0 document as a tree of elements, the root first: what a well-formed document says, without validating it against a DTD
class CORE_API FXmlDocument
{
public:

    /** @brief The namespaces the prefixes xml and xmlns are always in */
    static constexpr const CHAR_T* XmlNamespace   = TEXT("http://www.w3.org/XML/1998/namespace");
    static constexpr const CHAR_T* XmlnsNamespace = TEXT("http://www.w3.org/2000/xmlns/");

    /** @return Returns the part of a name after its namespace prefix, which is all of one without */
    NODISCARD static FStringView GetLocalName(const FString& Name);

    FXmlDocument();
    ~FXmlDocument();

    FXmlDocument(const FXmlDocument& Other);
    FXmlDocument(FXmlDocument&& Other);

    FXmlDocument& operator=(const FXmlDocument& Other);
    FXmlDocument& operator=(FXmlDocument&& Other);

    /** @return Returns an element's attribute by name, or nullptr */
    NODISCARD const FString* FindAttribute(int32 Element, const CHAR_T* Name) const;

    /** @return Returns an element's attribute by its namespace and the name in it, whatever its prefix, or nullptr */
    NODISCARD const FString* FindAttribute(int32 Element, const CHAR_T* NamespaceName, const CHAR_T* LocalName) const;

    /** @return Returns true if an element has this name in this namespace, whatever its prefix, with an empty namespace for none */
    NODISCARD bool IsElement(int32 Element, const CHAR_T* NamespaceName, const CHAR_T* LocalName) const;

    NODISCARD FORCEINLINE const TArray<FXmlElement>& GetElements() const
    {
        return Elements;
    }

    NODISCARD FORCEINLINE const FXmlElement& GetElement(int32 Index) const
    {
        return Elements[Index];
    }

    /** @return Returns what's outside the root element in document order, the root included, when nodes are kept */
    NODISCARD FORCEINLINE const TArray<FXmlNode>& GetNodes() const
    {
        return Nodes;
    }

    /** @return Returns the names of the namespaces elements and attributes are in, which are URIs, when they're resolved */
    NODISCARD FORCEINLINE const TArray<FString>& GetNamespaces() const
    {
        return Namespaces;
    }

private:
    friend class FXmlReader;

    NODISCARD bool IsNamed(const FString& Name, int32 Namespace, const CHAR_T* NamespaceName, const CHAR_T* LocalName) const;

    TArray<FXmlElement> Elements;
    TArray<FXmlNode>    Nodes;
    TArray<FString>     Namespaces;
};
