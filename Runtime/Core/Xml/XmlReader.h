#pragma once
#include "Core/Xml/XmlDocument.h"
#include "Core/Xml/XmlSource.h"
#include "Core/Containers/Map.h"
#include "Core/Containers/StringView.h"

// Parser over XML 1.0's grammar (fifth edition) producing a FXmlDocument. It keeps the open elements and the entities it's inside in
// lists rather than calling itself, so no document can overflow the stack, however deep it is
class CORE_API FXmlReader
{
public:
    /** @return Returns how much the entities and defaults of a document of a size may expand to, which one string can hold with the document */
    NODISCARD static int64 GetMaxExpandedSize(int64 DocumentSize);

    explicit FXmlReader(EXmlParseFlags InFlags = EXmlParseFlags::None, int32 InMaxDepth = XML_DEFAULT_MAX_DEPTH);
    ~FXmlReader();

    /**
     * @brief Parse a well-formed document in UTF-8, UTF-16, ISO-8859-1 or Windows-1252: its elements with their attributes, references and
     * CDATA sections, and from its DOCTYPE's internal subset the entities it declares and its attributes' types and defaults. Anything not
     * well-formed is refused with where it is. Nothing outside the document is read, so neither is a DTD it names, and a reference to an
     * external entity is refused. So is a document whose entities and defaults expand to far more than itself
     * @return Returns false for a document that's refused, with OutDocument left as it was
     */
    bool Parse(const uint8* Data, uint64 Size, FXmlDocument& OutDocument, FXmlError* OutError = nullptr);

private:
    struct FOpenElement
    {
        int32           Index;
        FAnsiStringView Name;
        int32           NumBindings; // Of the elements around it
    };

    // What an entity is read from the middle of, to go back to when its text ends
    struct FInput
    {
        const ANSICHAR* Reference;
        const ANSICHAR* Current;
        const ANSICHAR* End;
        int32           Entity;
        int32           NumOpenElements;
    };

    struct FEntity
    {
        FString          Name;
        TArray<ANSICHAR> Text;
        bool             bIsParameter         = false;
        bool             bIsDeclaredInAnother = false; // In a parameter entity's text
        bool             bIsExternal          = false;
        bool             bIsUnparsed          = false;
        bool             bIsOpen              = false;
    };

    struct FAttributeDeclaration
    {
        FString Name;
        FString Default;
        bool    bHasDefault  = false;
        bool    bIsTokenized = false;
    };

    struct FElementDeclaration
    {
        TArray<FAttributeDeclaration> Attributes;
        TArray<int32>                 Defaults;
        TMap<FString, int32>          Indices;
    };

    struct FNamespaceBinding
    {
        FString Prefix;
        int32   Namespace;
    };

    bool ParseDocument(FXmlDocument& OutDocument);
    bool ParseDeclaration();
    bool ParsePseudoAttribute(const ANSICHAR* Name, FAnsiStringView& OutValue);
    bool ParseMisc(TArray<FXmlNode>* OutNodes);
    bool ParseComment(TArray<FXmlNode>* OutNodes);
    bool ParseProcessingInstruction(TArray<FXmlNode>* OutNodes);
    bool ParseContent(FXmlDocument& OutDocument);
    bool ParseCDATA(FXmlElement& OutElement);
    bool ParseStartTag(FXmlDocument& OutDocument);
    bool ParseEndTag();
    bool ParseAttribute(FXmlElement& OutElement);
    bool ParseAttributeValue(FString& OutValue);

    // Appends the character a reference stands for, or goes on inside the entity it names
    bool ParseReference(FString& OutText, bool bIsInAttribute);
    bool ParseCharacterReference(uint32& OutCodePoint);

    // An & as pugixml takes it: a character reference ended by ; and a predefined entity are read, and any other is kept as written
    void ParseLenientReference(FString& OutText);

    bool ParseDoctype(FXmlDocument& OutDocument);
    bool ParseInternalSubset(const ANSICHAR* Doctype);
    bool ParseParameterReference();
    bool ParseElementDeclaration();
    bool ParseContentModel();
    bool ParseAttributeListDeclaration();
    bool ParseAttributeType(bool& bOutIsTokenized);
    bool ParseEnumeration(bool bIsNotation);
    bool ParseEntityDeclaration();
    bool ParseEntityValue(TArray<ANSICHAR>& OutText);
    bool ParseNotationDeclaration();
    bool ParseExternalIdentifier(bool bIsNotation);

    // Passes over a DOCTYPE as pugixml does, whatever it declares
    bool SkipDoctype();

    // Gives an element the defaults of the attributes its tag leaves out, and collapses the spaces in the ones that are lists of tokens
    bool ApplyDeclaration(FXmlElement& OutElement);

    bool ResolveNamespaces(FXmlDocument& OutDocument, FXmlElement& OutElement);
    bool ResolvePrefix(FXmlDocument& OutDocument, const FString& Name, bool bIsAttribute, int32& OutNamespace);
    bool BindNamespace(FXmlDocument& OutDocument, FXmlAttribute& OutAttribute);

    bool EnterEntity(int32 Entity, const ANSICHAR* Reference);
    void LeaveEntity();
    bool Expand(int32 NumBytes);

    // Adds the text an element has gained since it was this long to its nodes
    void KeepText(FXmlElement& OutElement, int32 PreviousLength);

    bool SkipSpace();
    bool RequireSpace();
    bool RequireEnd(const CHAR_T* What);
    bool ReadName(FAnsiStringView& OutName);
    bool ReadNameToken(FAnsiStringView& OutToken);
    bool ReadLiteral(FAnsiStringView& OutText);

    // Refuses a name with a colon where Namespaces in XML allows none
    bool RequireNoColon(FAnsiStringView Name);

    // The index of an element's attribute, looked up in a map once there are enough of them for that to be the faster way
    NODISCARD int32 FindAttribute(const FXmlElement& Element, const FString& Name);

    NODISCARD int32    AddNamespace(FXmlDocument& OutDocument, const FString& Name);
    NODISCARD bool     IsAtEnd() const;
    NODISCARD bool     IsAtName() const;
    NODISCARD bool     IsLenient() const;
    NODISCARD bool     KeepsNodes() const;
    NODISCARD ANSICHAR Peek(int32 Lookahead = 0) const;
    NODISCARD bool     StartsWith(const ANSICHAR* Text) const;

    // The line of a position in the document itself, counted on from the last one asked for. One in an entity is where it's referred to
    int32 GetLineAt(const ANSICHAR* Position);

    // Reports the first failure, at the cursor or at a position before it
    bool Fail(const CHAR_T* Format, ...);
    bool FailAt(const ANSICHAR* Position, const CHAR_T* Format, ...);
    bool Report(const ANSICHAR* Position, const CHAR_T* Message);

    FXmlSource      Source;
    const ANSICHAR* Start;
    const ANSICHAR* Current;
    const ANSICHAR* End;

    EXmlParseFlags Flags;
    int32          MaxDepth;

    TArray<FOpenElement> OpenElements;
    TArray<FInput>       Inputs;

    TArray<FEntity>             Entities;
    TMap<FString, int32>        GeneralEntities;
    TMap<FString, int32>        ParameterEntities;
    TArray<FElementDeclaration> ElementDeclarations;
    TMap<FString, int32>        ElementIndices;

    TArray<FNamespaceBinding> Bindings;
    TMap<FString, int32>      NamespaceIndices;
    TMap<FString, int32>      AttributeIndices;

    const ANSICHAR* CountedTo;
    int32           CountedLine;

    int64 ExpandedSize;
    int64 MaxExpandedSize;

    // Once a document refers to declarations outside it, the ones that follow only count if it says it's standalone
    bool bHasUnreadDeclarations;
    bool bReadsDeclarations;
    bool bIsStandalone;

    FXmlError Error;
    bool      bHasError;
};
