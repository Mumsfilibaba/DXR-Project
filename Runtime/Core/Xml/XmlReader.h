#pragma once
#include "Core/Xml/XmlDocument.h"
#include "Core/Containers/StringView.h"

// Parser over XML 1.0's grammar producing a FXmlDocument. It keeps the open elements in a list rather than calling itself, so no
// document can overflow the stack, however deep it is
class CORE_API FXmlReader
{
public:
    explicit FXmlReader(EXmlParseFlags InFlags = EXmlParseFlags::None, int32 InMaxDepth = XML_DEFAULT_MAX_DEPTH);
    ~FXmlReader();

    /**
     * @brief Parse a well-formed document in UTF-8, with or without a byte order mark: its declaration, comments, processing instructions
     * and DOCTYPE passed over (internal subsets included), elements with their attributes, character and entity references (the five
     * predefined entities and numeric ones), and CDATA sections. Anything not well-formed is refused with where it is, and so is a document
     * in UTF-16 or one that uses entities of its own
     * @return Returns false for a document that's refused, with OutDocument left as it was
     */
    bool Parse(const uint8* Data, uint64 Size, FXmlDocument& OutDocument, FXmlError* OutError = nullptr);

private:
    struct FOpenElement
    {
        int32           Index;
        FAnsiStringView Name;
    };

    bool ParseDocument(FXmlDocument& OutDocument);
    bool ParseProlog();
    bool ParseDeclaration();
    bool ParseMisc();
    bool ParseComment();
    bool ParseProcessingInstruction();
    bool ParseStartTag(FXmlDocument& OutDocument);
    bool ParseEndTag();
    bool ParseAttribute(FXmlElement& OutElement);
    bool ParseContent(FXmlDocument& OutDocument);
    bool ParseCDATA(FString& OutText);
    bool ParseReference(FString& OutText);
    bool ParseCharacterReference(FString& OutText);

    // An & as pugixml takes it: a character reference ended by ; and a predefined entity are read, and any other is kept as written
    void ParseLenientReference(FString& OutText);

    bool SkipDoctype();
    bool SkipSpace();

    // Moves past the next Terminator, or fails with Message when the document ends first
    bool SkipPast(const ANSICHAR* Terminator, const CHAR_T* Message);

    bool ReadName(FAnsiStringView& OutName);

    NODISCARD bool     IsAtEnd() const;
    NODISCARD bool     IsLenient() const;
    NODISCARD ANSICHAR Peek(int32 Lookahead = 0) const;
    NODISCARD bool     StartsWith(const ANSICHAR* Text) const;

    // Counts the line ends up to Position, which is never before the one it was last called with but when an error is reported
    int32 GetLineAt(const ANSICHAR* Position);

    // Reports the first failure, at the cursor or at a position before it
    bool Fail(const CHAR_T* Format, ...);
    bool FailAt(const ANSICHAR* Position, const CHAR_T* Message);

    const ANSICHAR* Start;
    const ANSICHAR* Current;
    const ANSICHAR* End;

    EXmlParseFlags Flags;
    int32          MaxDepth;

    TArray<FOpenElement> OpenElements;

    // The line of the last position asked for, which is where the next one is counted from
    const ANSICHAR* CountedTo;
    int32           CountedLine;

    FXmlError Error;
    bool      bHasError;
};
