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

// An XML 1.0 document as a tree of elements, the root first: what a well-formed document says, without validating it against a DTD. What's
// added to one goes in as it is, and what XML can't hold is refused when it's written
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

    /** @brief Make the root element of a document that has none, which is element 0 */
    int32 CreateRoot(const FString& Name);

    /**
     * @brief Add an element to another, after everything in it or before one of its child elements. It's in the namespace its prefix is
     * declared with around it
     * @return Returns the index of the element
     */
    int32 AddElement(int32 Parent, const FString& Name, int32 Before = -1);

    /** @brief Take an element out of the one it's in. It and what's in it keep their indices, and so does every other element */
    void RemoveElement(int32 Element);

    /** @brief Add a comment after everything in an element, or after everything in the document with -1 */
    void AddComment(int32 Parent, const FString& Text);

    /** @brief Add text after everything in an element */
    void AddText(int32 Element, const FString& Text);

    /** @brief Replace all the text directly inside an element, which then comes before the elements in it */
    void SetText(int32 Element, const FString& Text);

    /** @brief Change an element's attribute, or add it after its others. One that declares a namespace puts what uses it in it, there already or not */
    void SetAttribute(int32 Element, const FString& Name, const FString& Value);

    /**
     * @brief Take an attribute from an element, and what uses it out of a namespace it declared
     * @return Returns false if the element has no such attribute
     */
    bool RemoveAttribute(int32 Element, const FString& Name);

    /** @return Returns the first child element with a name, or -1 */
    NODISCARD int32 FindChild(int32 Parent, const CHAR_T* Name) const;
    NODISCARD int32 FindChild(int32 Parent, const CHAR_T* NamespaceName, const CHAR_T* LocalName) const;

    /** @return Returns every child element with a name, in document order */
    NODISCARD TArray<int32> FindChildren(int32 Parent, const CHAR_T* Name) const;
    NODISCARD TArray<int32> FindChildren(int32 Parent, const CHAR_T* NamespaceName, const CHAR_T* LocalName) const;

    /** @return Returns an element's attribute by name, or nullptr */
    NODISCARD const FString* FindAttribute(int32 Element, const CHAR_T* Name) const;

    /** @return Returns an element's attribute by its namespace and the name in it, whatever its prefix, or nullptr */
    NODISCARD const FString* FindAttribute(int32 Element, const CHAR_T* NamespaceName, const CHAR_T* LocalName) const;

    /** @return Returns true if an element has this name in this namespace, whatever its prefix, with an empty namespace for none */
    NODISCARD bool IsElement(int32 Element, const CHAR_T* NamespaceName, const CHAR_T* LocalName) const;

    /** @return Returns true if the document's DOCTYPE is among its nodes, which writes the defaults it gives attributes */
    NODISCARD bool HasDoctype() const;

    /** @return Returns true if the document says it can be read without the declarations outside it */
    NODISCARD FORCEINLINE bool IsStandalone() const
    {
        return bIsStandalone;
    }

    /** @return Returns every element there is, the ones taken out of the document included */
    NODISCARD FORCEINLINE const TArray<FXmlElement>& GetElements() const
    {
        return Elements;
    }

    NODISCARD FORCEINLINE const FXmlElement& GetElement(int32 Index) const
    {
        return Elements[Index];
    }

    /** @return Returns what's outside the root element in document order, the root included, when nodes are kept, as a new document's are */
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

    // Adds an element's node to the ones it's among, before another's or last
    void InsertNode(TArray<FXmlNode>& OutNodes, int32 Element, int32 Before);

    // The namespace a prefix is declared with in an element or the ones around it, or -1
    NODISCARD int32 FindNamespace(int32 Element, const FString& Name, bool bIsAttribute);

    // Works out again what namespaces an element, its attributes and all in it are in, once an attribute that may declare one has changed
    void UpdateNamespaces(int32 Element, const FString& ChangedAttribute);

    NODISCARD bool IsNamed(const FString& Name, int32 Namespace, const CHAR_T* NamespaceName, const CHAR_T* LocalName) const;

    TArray<FXmlElement> Elements;
    TArray<FXmlNode>    Nodes;
    TArray<FString>     Namespaces;
    bool                bKeepsNodes;
    bool                bResolvesNamespaces;
    bool                bIsStandalone;
};
