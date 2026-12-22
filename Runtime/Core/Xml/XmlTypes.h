#pragma once
#include "Core/Core.h"
#include "Core/Containers/String.h"
#include "Core/Templates/Utility/EnumOperators.h"
#include "Core/Templates/Utility/UnderlyingTypeValue.h"

enum class EXmlParseFlags : uint8
{
    None = 0,

    // Read what pugixml reads as it reads it, for formats whose own readers use it: an & that starts no reference XML defines kept as
    // written, < in attribute values, an attribute given twice kept twice, -- in comments, ]]> in character data and bytes that aren't
    // characters passed over, and what a DOCTYPE declares left unread
    AsPugiXML = FLAG(1),

    // Resolve the prefixes of elements and attributes to their namespaces, and refuse what breaks the rules of Namespaces in XML 1.0
    Namespaces = FLAG(2),

    // Keep what's between tags as nodes in document order too: text, CDATA sections, comments, processing instructions and the DOCTYPE
    KeepNodes = FLAG(3),
};

ENUM_CLASS_OPERATORS(EXmlParseFlags);

enum class EXmlWriteFlags : uint8
{
    None          = 0,
    Indent        = FLAG(1), // Put what's in an element whose text is only whitespace on lines of its own, unless xml:space keeps it
    NoDeclaration = FLAG(2), // Leave out the XML declaration, for a document that goes inside something else
    Compact       = None,    // Nothing added, so that it reads back as exactly the same document
    Pretty        = Indent,  // Readable, diff-friendly output
};

ENUM_CLASS_OPERATORS(EXmlWriteFlags);

enum class EXmlNodeType : uint8
{
    Element,
    Text,
    CDATA,
    Comment,
    ProcessingInstruction,
    Doctype
};

struct FXmlError
{
    FXmlError()
        : Line(0)
        , Column(0)
        , Offset(0)
        , Message()
    {
    }

    // Formats as "line 3, column 12: an attribute is given twice"
    NODISCARD CORE_API FString ToString() const;

    int32   Line;
    int32   Column; // In characters, from 1
    int32   Offset; // In bytes of the document as it's encoded
    FString Message;
};

// Elements nested deeper than this are refused, as whoever walks the document may do so by calling itself
#ifndef XML_DEFAULT_MAX_DEPTH
    #define XML_DEFAULT_MAX_DEPTH (256)
#endif
