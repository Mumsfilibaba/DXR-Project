#include "Core/Xml/XmlWriter.h"
#include "Core/Containers/Set.h"
#include "Core/Xml/XmlCharacters.h"

static constexpr int32 INDENT_WIDTH = 2;

// An element's attributes are compared with each other up to this many, and looked up in a set where there are more
static constexpr int32 MAX_ATTRIBUTES_COMPARED = 16;

static bool Fail(FString& OutError, const FString& Message)
{
    OutError = Message;
    return false;
}

static bool IsWhitespace(const FString& Text)
{
    for (int32 Index = 0; Index < Text.Length(); ++Index)
    {
        if ((Text[Index] != ' ') && (Text[Index] != '\t') && (Text[Index] != '\n') && (Text[Index] != '\r'))
        {
            return false;
        }
    }

    return true;
}

// Whether every character is one XML allows, for what's written as it is
static bool IsWritable(const FString& Text)
{
    for (int32 Index = 0; Index < Text.Length();)
    {
        uint32 CodePoint = 0;
        int32  NumUnits  = 0;
        if (!FXmlCharacters::ReadCharacter(Text.Data() + Index, Text.Length() - Index, CodePoint, NumUnits) || (CodePoint == '\r'))
        {
            return false;
        }

        Index += NumUnits;
    }

    return true;
}

// An element whose text is only whitespace between its tags can be laid out, unless it says its whitespace matters
static bool HoldsOnlyElements(const FXmlElement& Element)
{
    if (Element.Children.IsEmpty() || !IsWhitespace(Element.Text))
    {
        return false;
    }

    for (const FXmlNode& Node : Element.Nodes)
    {
        if (Node.Type == EXmlNodeType::CDATA)
        {
            return false;
        }
    }

    return true;
}

// An attribute with the name of one before it, which only a document read leniently has
static const FXmlAttribute* FindRepeatedAttribute(const TArray<FXmlAttribute>& Attributes)
{
    TSet<FString> Names;
    for (int32 Index = 0; Index < Attributes.Size(); ++Index)
    {
        bool bIsRepeated = false;
        if (Attributes.Size() <= MAX_ATTRIBUTES_COMPARED)
        {
            for (int32 Before = 0; (Before < Index) && !bIsRepeated; ++Before)
            {
                bIsRepeated = Attributes[Before].Name == Attributes[Index].Name;
            }
        }
        else
        {
            bIsRepeated = Names.Contains(Attributes[Index].Name);
            Names.Add(Attributes[Index].Name);
        }

        if (bIsRepeated)
        {
            return &Attributes[Index];
        }
    }

    return nullptr;
}

bool FXmlWriter::WriteEscapedText(const FString& Text, bool bIsAttribute, FString& Output)
{
    int32 RunStart = 0;
    for (int32 Index = 0; Index < Text.Length();)
    {
        uint32 CodePoint = 0;
        int32  NumUnits  = 0;
        if (!FXmlCharacters::ReadCharacter(Text.Data() + Index, Text.Length() - Index, CodePoint, NumUnits))
        {
            return false;
        }

        // Between tags a return would read as a newline, and in a value every whitespace character but a space as one
        const CHAR_T* Escaped = nullptr;
        switch (CodePoint)
        {
        case '&':
            Escaped = TEXT("&amp;");
            break;

        case '<':
            Escaped = TEXT("&lt;");
            break;

        case '>':
            Escaped = bIsAttribute ? nullptr : TEXT("&gt;");
            break;

        case '"':
            Escaped = bIsAttribute ? TEXT("&quot;") : nullptr;
            break;

        case '\r':
            Escaped = TEXT("&#13;");
            break;

        case '\n':
            Escaped = bIsAttribute ? TEXT("&#10;") : nullptr;
            break;

        case '\t':
            Escaped = bIsAttribute ? TEXT("&#9;") : nullptr;
            break;
        }

        if (Escaped)
        {
            Output.Append(Text.Data() + RunStart, Index - RunStart);
            Output.Append(Escaped);
            RunStart = Index + NumUnits;
        }

        Index += NumUnits;
    }

    Output.Append(Text.Data() + RunStart, Text.Length() - RunStart);
    return true;
}

FXmlWriter::FXmlWriter(EXmlWriteFlags InFlags)
    : Flags(InFlags)
{
}

FXmlWriter::~FXmlWriter() = default;

bool FXmlWriter::Write(const FXmlDocument& Document, FString& Output, FString* OutError) const
{
    FString Error;
    FString Text;
    if (!WriteDocument(Document, Text, Error))
    {
        if (OutError)
        {
            *OutError = Error;
        }

        return false;
    }

    Output.Append(Text);
    return true;
}

bool FXmlWriter::WriteDocument(const FXmlDocument& Document, FString& Output, FString& OutError) const
{
    if (Document.GetElements().IsEmpty())
    {
        return Fail(OutError, TEXT("the document has no root element"));
    }

    if (!IsEnumFlagSet(Flags, EXmlWriteFlags::NoDeclaration))
    {
        Output.Append(TEXT("<?xml version=\"1.0\" encoding=\"UTF-8\""));
        Output.Append(Document.IsStandalone() ? TEXT(" standalone=\"yes\"?>\n") : TEXT("?>\n"));
    }

    // Outside the root element whitespace is only layout, so what's there gets a line each
    bool bHasRoot = false;
    for (const FXmlNode& Node : Document.GetNodes())
    {
        bHasRoot = bHasRoot || (Node.Type == EXmlNodeType::Element);
        if ((Node.Type == EXmlNodeType::Element) ? !WriteElement(Document, Node.Element, Output, OutError) : !WriteNode(Node, Output, OutError))
        {
            return false;
        }

        Output.Append('\n');
    }

    if (!bHasRoot)
    {
        if (!WriteElement(Document, 0, Output, OutError))
        {
            return false;
        }

        Output.Append('\n');
    }

    return true;
}

bool FXmlWriter::WriteElement(const FXmlDocument& Document, int32 Root, FString& Output, FString& OutError) const
{
    TArray<FOpenElement> Open;

    const auto Begin = [&](int32 Index)
    {
        const FXmlElement& Element  = Document.GetElement(Index);
        const bool         bIsEmpty = Element.Nodes.IsEmpty() && Element.Children.IsEmpty() && Element.Text.IsEmpty();
        if (!WriteStartTag(Document, Element, bIsEmpty, Output, OutError))
        {
            return false;
        }

        if (!bIsEmpty)
        {
            // Whitespace inside one that isn't laid out matters as much as the text around it
            const FString* Space       = Document.FindAttribute(Index, TEXT("xml:space"));
            const bool     bCanIndent  = Open.IsEmpty() ? IsEnumFlagSet(Flags, EXmlWriteFlags::Indent) : Open.Last().bIsIndented;
            const bool     bIsIndented = bCanIndent && (!Space || (*Space != TEXT("preserve"))) && HoldsOnlyElements(Element);
            Open.Add({ Index, 0, bIsIndented });
        }

        return true;
    };

    if (!Begin(Root))
    {
        return false;
    }

    while (!Open.IsEmpty())
    {
        FOpenElement&      Current = Open.Last();
        const FXmlElement& Element = Document.GetElement(Current.Index);

        // Without its nodes, an element's text comes before the elements in it
        const bool  bHasNodes = !Element.Nodes.IsEmpty();
        const int32 NumNodes  = bHasNodes ? Element.Nodes.Size() : (Element.Children.Size() + 1);
        if (Current.NextNode == NumNodes)
        {
            const bool bIsIndented = Current.bIsIndented;
            Open.Pop();
            if (bIsIndented)
            {
                WriteNewLine(Open.Size(), Output);
            }

            Output.Append(TEXT("</"));
            Output.Append(Element.Name);
            Output.Append('>');
            continue;
        }

        const int32 Index   = Current.NextNode++;
        int32       Child   = -1;
        bool        bIsText = false;
        if (bHasNodes)
        {
            Child   = (Element.Nodes[Index].Type == EXmlNodeType::Element) ? Element.Nodes[Index].Element : -1;
            bIsText = Element.Nodes[Index].Type == EXmlNodeType::Text;
        }
        else
        {
            Child   = (Index > 0) ? Element.Children[Index - 1] : -1;
            bIsText = Index == 0;
        }

        if (Current.bIsIndented)
        {
            if (bIsText)
            {
                continue;
            }

            WriteNewLine(Open.Size(), Output);
        }

        if (Child >= 0)
        {
            if (!Begin(Child))
            {
                return false;
            }
        }
        else if (!bHasNodes)
        {
            if (!WriteEscapedText(Element.Text, false, Output))
            {
                return Fail(OutError, FString::Printf(TEXT("the text of '%s' holds a character XML doesn't allow"), *Element.Name));
            }
        }
        else if (!WriteNode(Element.Nodes[Index], Output, OutError))
        {
            return false;
        }
    }

    return true;
}

bool FXmlWriter::WriteStartTag(const FXmlDocument& Document, const FXmlElement& Element, bool bIsEmpty, FString& Output, FString& OutError) const
{
    if (!FXmlCharacters::IsName(Element.Name))
    {
        return Fail(OutError, FString::Printf(TEXT("'%s' isn't a name an element can have"), *Element.Name));
    }

    const FXmlAttribute* const Repeated = FindRepeatedAttribute(Element.Attributes);
    if (Repeated)
    {
        return Fail(OutError, FString::Printf(TEXT("the attribute '%s' is given twice"), *Repeated->Name));
    }

    Output.Append('<');
    Output.Append(Element.Name);
    for (const FXmlAttribute& Attribute : Element.Attributes)
    {
        // The DOCTYPE gives it again
        if (Attribute.bIsDefault && Document.HasDoctype())
        {
            continue;
        }

        if (!FXmlCharacters::IsName(Attribute.Name))
        {
            return Fail(OutError, FString::Printf(TEXT("'%s' isn't a name an attribute can have"), *Attribute.Name));
        }

        Output.Append(' ');
        Output.Append(Attribute.Name);
        Output.Append(TEXT("=\""));
        if (!WriteEscapedText(Attribute.Value, true, Output))
        {
            return Fail(OutError, FString::Printf(TEXT("the attribute '%s' holds a character XML doesn't allow"), *Attribute.Name));
        }

        Output.Append('"');
    }

    Output.Append(bIsEmpty ? TEXT("/>") : TEXT(">"));
    return true;
}

bool FXmlWriter::WriteNode(const FXmlNode& Node, FString& Output, FString& OutError) const
{
    switch (Node.Type)
    {
    case EXmlNodeType::Text:
        return WriteEscapedText(Node.Text, false, Output) || Fail(OutError, TEXT("text holds a character XML doesn't allow"));

    // Only the reader makes these, so none holds what would end it
    case EXmlNodeType::CDATA:
        if (!IsWritable(Node.Text))
        {
            return Fail(OutError, TEXT("a CDATA section holds a character it can't"));
        }

        Output.Append(TEXT("<![CDATA["));
        Output.Append(Node.Text);
        Output.Append(TEXT("]]>"));
        return true;

    case EXmlNodeType::Comment:
        if (!IsWritable(Node.Text) || (!Node.Text.IsEmpty() && (Node.Text.Contains(TEXT("--")) || (Node.Text[Node.Text.Length() - 1] == '-'))))
        {
            return Fail(OutError, TEXT("a comment holds --, ends in - or holds a character it can't"));
        }

        Output.Append(TEXT("<!--"));
        Output.Append(Node.Text);
        Output.Append(TEXT("-->"));
        return true;

    case EXmlNodeType::ProcessingInstruction:
        if (!FXmlCharacters::IsName(Node.Name) || Node.Name.Equals(TEXT("xml"), EStringCaseType::NoCase) || !IsWritable(Node.Text))
        {
            return Fail(OutError, FString::Printf(TEXT("the processing instruction '%s' has a name or text it can't"), *Node.Name));
        }

        Output.Append(TEXT("<?"));
        Output.Append(Node.Name);
        Output.Append(Node.Text.IsEmpty() ? TEXT("") : TEXT(" "));
        Output.Append(Node.Text);
        Output.Append(TEXT("?>"));
        return true;

    case EXmlNodeType::Doctype:
        Output.Append(TEXT("<!DOCTYPE "));
        Output.Append(Node.Name);
        Output.Append(Node.Text.IsEmpty() ? TEXT("") : TEXT(" "));
        Output.Append(Node.Text);
        Output.Append('>');
        return true;

    default:
        return true;
    }
}

void FXmlWriter::WriteNewLine(int32 Depth, FString& Output) const
{
    Output.Append('\n');
    for (int32 Index = 0; Index < Depth * INDENT_WIDTH; ++Index)
    {
        Output.Append(' ');
    }
}
