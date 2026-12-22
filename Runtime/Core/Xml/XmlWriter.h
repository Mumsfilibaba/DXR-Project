#pragma once
#include "Core/Xml/XmlDocument.h"

// Turns a FXmlDocument into text that reads back as the same document: XML 1.0 in UTF-8 with LF line endings and no byte order mark. It
// keeps the elements it's inside in a list rather than calling itself, as the reader does
class CORE_API FXmlWriter
{
public:

    /**
     * @brief Append text with every character escaped that would be markup in it or read back as another one
     * @param bIsAttribute Escape what's special in an attribute's value in double quotes, rather than between tags
     * @return Returns false for text with a character XML doesn't allow, which can't be written at all
     */
    static bool WriteEscapedText(const FString& Text, bool bIsAttribute, FString& Output);

    explicit FXmlWriter(EXmlWriteFlags InFlags = EXmlWriteFlags::Pretty);
    ~FXmlWriter();

    /**
     * @brief Append a document, leaving anything already there untouched
     * @return Returns false for a document XML can't hold, such as one with a space in a name or -- in a comment, with Output as it was
     */
    bool Write(const FXmlDocument& Document, FString& Output, FString* OutError = nullptr) const;

private:
    struct FOpenElement
    {
        int32 Index;
        int32 NextNode;
        bool  bIsIndented;
    };

    bool WriteDocument(const FXmlDocument& Document, FString& Output, FString& OutError) const;
    bool WriteElement(const FXmlDocument& Document, int32 Root, FString& Output, FString& OutError) const;
    bool WriteStartTag(const FXmlDocument& Document, const FXmlElement& Element, bool bIsEmpty, FString& Output, FString& OutError) const;
    bool WriteNode(const FXmlNode& Node, FString& Output, FString& OutError) const;

    void WriteNewLine(int32 Depth, FString& Output) const;

    EXmlWriteFlags Flags;
};
