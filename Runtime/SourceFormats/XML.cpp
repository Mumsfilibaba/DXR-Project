#include "Core/Containers/StringConversion.h"
#include "SourceFormats/XML.h"

#include <cstring>
#include <string>
#include <string_view>

// A parser over XML 1.0's grammar for well-formed documents: the prolog's declaration, comments, processing instructions and DOCTYPE,
// elements with attributes normalized as the specification normalizes them, character data with references and CDATA sections, and line
// ends normalized to newlines
class FXMLParser
{
public:
    FXMLParser(const char* InBegin, const char* InEnd, FXMLDocument& InDocument, EXMLStrictness InStrictness)
        : Cursor(InBegin)
        , End(InEnd)
        , Document(InDocument)
        , bLenient(InStrictness == EXMLStrictness::AsPugiXML)
    {
    }

    bool Parse(FString& OutError)
    {
        if (!ParseProlog() || !ParseElement(-1) || !ParseMisc())
        {
            OutError = Error;
            return false;
        }

        if (Cursor < End)
        {
            Fail("expected nothing after the root element");
            OutError = Error;
            return false;
        }

        return true;
    }

private:
    bool Fail(const char* Message)
    {
        if (Error.IsEmpty())
        {
            Error = FString::Printf(TEXT("line %d: %s"), Line, *StringCast<CHAR_T>(Message).ToString());
        }

        return false;
    }

    char Peek(int32 Offset = 0) const
    {
        return Cursor + Offset < End ? Cursor[Offset] : '\0';
    }

    bool StartsWith(std::string_view Text) const
    {
        return size_t(End - Cursor) >= Text.size() && std::string_view(Cursor, Text.size()) == Text;
    }

    void Advance(int32 Count)
    {
        for (int32 Index = 0; Index < Count && Cursor < End; ++Index)
        {
            Line += *Cursor == '\n' ? 1 : 0;
            ++Cursor;
        }
    }

    static bool IsSpace(char Character)
    {
        return Character == ' ' || Character == '\t' || Character == '\n' || Character == '\r';
    }

    // XML's name characters for ASCII; every byte of a multi-byte UTF-8 character is taken as one too
    static bool IsNameStart(char Character)
    {
        return (Character >= 'a' && Character <= 'z') || (Character >= 'A' && Character <= 'Z') || Character == '_' || Character == ':' || static_cast<unsigned char>(Character) >= 0x80;
    }

    static bool IsNameCharacter(char Character)
    {
        return IsNameStart(Character) || (Character >= '0' && Character <= '9') || Character == '-' || Character == '.';
    }

    bool SkipSpace()
    {
        const char* Start = Cursor;
        while (Cursor < End && IsSpace(*Cursor))
        {
            Advance(1);
        }

        return Cursor > Start;
    }

    bool ReadName(std::string_view& OutName)
    {
        const char* Start = Cursor;
        if (Cursor >= End || !IsNameStart(*Cursor))
        {
            return Fail("expected a name");
        }

        while (Cursor < End && IsNameCharacter(*Cursor))
        {
            ++Cursor;
        }

        OutName = std::string_view(Start, size_t(Cursor - Start));
        return true;
    }

    // Everything up to a terminator, which is consumed; false when the document ends first
    bool SkipPast(std::string_view Terminator, const char* What)
    {
        while (Cursor < End && !StartsWith(Terminator))
        {
            Advance(1);
        }

        if (Cursor >= End)
        {
            return Fail(What);
        }

        Advance(static_cast<int32>(Terminator.size()));
        return true;
    }

    bool ParseComment()
    {
        Advance(4);
        while (Cursor < End && !StartsWith("--"))
        {
            Advance(1);
        }

        while (bLenient && Cursor < End && !StartsWith("-->"))
        {
            Advance(1);
            while (Cursor < End && !StartsWith("--"))
            {
                Advance(1);
            }
        }

        if (!StartsWith("-->"))
        {
            return Fail(Cursor >= End ? "a comment isn't closed" : "a comment holds --");
        }

        Advance(3);
        return true;
    }

    // The declaration, comments, processing instructions and a DOCTYPE, in the order the prolog allows them
    bool ParseProlog()
    {
        if (StartsWith("<?xml") && (IsSpace(Peek(5)) || Peek(5) == '?'))
        {
            const char* Declaration = Cursor;
            if (!SkipPast("?>", "the XML declaration isn't closed"))
            {
                return false;
            }

            const std::string_view Text(Declaration, size_t(Cursor - Declaration));
            const size_t Encoding = Text.find("encoding");
            if (Encoding != std::string_view::npos)
            {
                const size_t Quote = Text.find_first_of("\"'", Encoding);
                const size_t Close = Quote != std::string_view::npos ? Text.find(Text[Quote], Quote + 1) : std::string_view::npos;
                std::string Name(Close != std::string_view::npos ? Text.substr(Quote + 1, Close - Quote - 1) : std::string_view());
                for (char& Character : Name)
                {
                    Character = (Character >= 'a' && Character <= 'z') ? char(Character - 'a' + 'A') : Character;
                }

                if (Name != "UTF-8" && Name != "UTF8" && Name != "US-ASCII" && Name != "ASCII")
                {
                    Error = FString::Printf(TEXT("line %d: the document is in %s, and only UTF-8 is read"), Line, *StringCast<CHAR_T>(Name.c_str()).ToString());
                    return false;
                }
            }
        }

        bool bDoctype = false;
        for (;;)
        {
            SkipSpace();
            if (StartsWith("<!--"))
            {
                if (!ParseComment())
                {
                    return false;
                }
            }
            else if (StartsWith("<?"))
            {
                if (!SkipPast("?>", "a processing instruction isn't closed"))
                {
                    return false;
                }
            }
            else if (StartsWith("<!DOCTYPE") && !bDoctype)
            {
                bDoctype = true;
                if (!SkipDoctype())
                {
                    return false;
                }
            }
            else
            {
                return true;
            }
        }
    }

    // A DOCTYPE with its external identifier and internal subset, whose declarations are passed over
    bool SkipDoctype()
    {
        Advance(9);
        char Quote = 0;
        int32 Depth = 0;
        while (Cursor < End)
        {
            const char Character = *Cursor;
            if (Quote)
            {
                Quote = Character == Quote ? 0 : Quote;
            }
            else if (Character == '"' || Character == '\'')
            {
                Quote = Character;
            }
            else if (Character == '[')
            {
                ++Depth;
            }
            else if (Character == ']')
            {
                --Depth;
            }
            else if (Character == '>' && Depth <= 0)
            {
                Advance(1);
                return true;
            }

            Advance(1);
        }

        return Fail("the DOCTYPE isn't closed");
    }

    bool ParseMisc()
    {
        for (;;)
        {
            SkipSpace();
            if (StartsWith("<!--"))
            {
                if (!ParseComment())
                {
                    return false;
                }
            }
            else if (StartsWith("<?"))
            {
                if (!SkipPast("?>", "a processing instruction isn't closed"))
                {
                    return false;
                }
            }
            else
            {
                return true;
            }
        }
    }

    // pugixml's reading of an &: a character reference ended by ; and a predefined entity are read, and anything else keeps the & as
    // written, the text after it read on as usual
    void ParseLenientReference(std::string& InOutText)
    {
        const char* Start = Cursor;
        Advance(1);
        if (Peek() == '#')
        {
            const bool bHex = Peek(1) == 'x';
            const char* Digits = Cursor + (bHex ? 2 : 1);
            const char* Scan = Digits;
            uint32 CodePoint = 0;
            while (Scan < End && *Scan != ';')
            {
                const char Character = *Scan;
                const int32 Digit = Character >= '0' && Character <= '9' ? Character - '0' : bHex && Character >= 'a' && Character <= 'f' ? Character - 'a' + 10 :
                                    bHex && Character >= 'A' && Character <= 'F' ? Character - 'A' + 10 : -1;
                if (Digit < 0)
                {
                    break;
                }

                CodePoint = CodePoint * (bHex ? 16 : 10) + uint32(Digit);
                ++Scan;
            }

            if (Scan < End && *Scan == ';' && Scan > Digits && CodePoint > 0 && CodePoint <= 0x10FFFF)
            {
                UTF8CHAR Encoded[4];
                const int32 Units = FStringConversion::EncodeCodePoint(CodePoint, Encoded);
                InOutText.append(reinterpret_cast<const char*>(Encoded), size_t(Units));
                Cursor = Scan + 1;
                return;
            }
        }
        else
        {
            static constexpr const char* Entities[5][2] = { { "lt;", "<" }, { "gt;", ">" }, { "amp;", "&" }, { "apos;", "'" }, { "quot;", "\"" } };
            for (const char* const (&Entity)[2] : Entities)
            {
                if (StartsWith(Entity[0]))
                {
                    InOutText += Entity[1];
                    Advance(static_cast<int32>(std::strlen(Entity[0])));
                    return;
                }
            }
        }

        Cursor = Start + 1;
        InOutText += '&';
    }

    // A reference after its &: a character reference's code point or a predefined entity's character, in UTF-8
    bool ParseReference(std::string& InOutText)
    {
        if (bLenient)
        {
            ParseLenientReference(InOutText);
            return true;
        }

        Advance(1);
        if (Peek() == '#')
        {
            Advance(1);
            const bool bHex = Peek() == 'x';
            Advance(bHex ? 1 : 0);
            uint32 CodePoint = 0;
            int32  Digits = 0;
            while (Cursor < End && *Cursor != ';')
            {
                const char Character = *Cursor;
                const int32 Digit = Character >= '0' && Character <= '9' ? Character - '0' : bHex && Character >= 'a' && Character <= 'f' ? Character - 'a' + 10 :
                                    bHex && Character >= 'A' && Character <= 'F' ? Character - 'A' + 10 : -1;
                if (Digit < 0 || ++Digits > 8)
                {
                    return Fail("a character reference has a character that isn't a digit");
                }

                CodePoint = CodePoint * (bHex ? 16 : 10) + uint32(Digit);
                ++Cursor;
            }

            const bool bValid = CodePoint == 0x9 || CodePoint == 0xA || CodePoint == 0xD || (CodePoint >= 0x20 && CodePoint <= 0xD7FF) ||
                                (CodePoint >= 0xE000 && CodePoint <= 0xFFFD) || (CodePoint >= 0x10000 && CodePoint <= 0x10FFFF);
            if (Peek() != ';' || Digits == 0 || !bValid)
            {
                return Fail("a character reference isn't a character XML allows");
            }

            Advance(1);
            UTF8CHAR Encoded[4];
            const int32 Units = FStringConversion::EncodeCodePoint(CodePoint, Encoded);
            InOutText.append(reinterpret_cast<const char*>(Encoded), size_t(Units));
            return true;
        }

        std::string_view Name;
        if (!ReadName(Name) || Peek() != ';')
        {
            return Fail("an entity reference isn't closed with ;");
        }

        Advance(1);
        static constexpr const char* Entities[5][2] = { { "lt", "<" }, { "gt", ">" }, { "amp", "&" }, { "apos", "'" }, { "quot", "\"" } };
        for (const char* const (&Entity)[2] : Entities)
        {
            if (Name == Entity[0])
            {
                InOutText += Entity[1];
                return true;
            }
        }

        Error = FString::Printf(TEXT("line %d: the entity &%s; isn't one XML predefines, and entities a document declares aren't read"), Line,
                                *StringCast<CHAR_T>(Name.data(), static_cast<int32>(Name.size())).ToString());
        return false;
    }

    static FString ToFString(const std::string& Text)
    {
        return StringCast<CHAR_T>(Text.data(), static_cast<int32>(Text.size())).ToString();
    }

    bool ParseElement(int32 Parent)
    {
        if (Peek() != '<' || !IsNameStart(Peek(1)))
        {
            return Fail("expected an element");
        }

        Advance(1);
        const int32 ElementLine = Line;
        std::string_view Name;
        ReadName(Name);

        const int32 Index = Document.Elements.Size();
        {
            FXMLElement& Element = Document.Elements.Emplace();
            Element.Name   = ToFString(std::string(Name));
            Element.Parent = Parent;
            Element.Line   = ElementLine;
        }

        if (Parent >= 0)
        {
            Document.Elements[Parent].Children.Add(Index);
        }

        // Attributes, each value's whitespace characters normalized to spaces before its references are resolved
        for (;;)
        {
            const bool bSpace = SkipSpace();
            if (StartsWith("/>"))
            {
                Advance(2);
                return true;
            }

            if (Peek() == '>')
            {
                Advance(1);
                break;
            }

            std::string_view AttributeName;
            if (!bSpace || !ReadName(AttributeName))
            {
                return Fail("expected an attribute or the end of a tag");
            }

            SkipSpace();
            if (Peek() != '=')
            {
                return Fail("expected = after an attribute's name");
            }

            Advance(1);
            SkipSpace();
            const char Quote = Peek();
            if (Quote != '"' && Quote != '\'')
            {
                return Fail("expected a quoted attribute value");
            }

            Advance(1);
            std::string Value;
            while (Cursor < End && *Cursor != Quote)
            {
                const char Character = *Cursor;
                if (Character == '<' && !bLenient)
                {
                    return Fail("an attribute value holds <");
                }

                if (Character == '&')
                {
                    if (!ParseReference(Value))
                    {
                        return false;
                    }

                    continue;
                }

                if (Character == '\r' && Peek(1) == '\n')
                {
                    Advance(1);
                    continue;
                }

                Value += IsSpace(Character) ? ' ' : Character;
                Advance(1);
            }

            if (Cursor >= End)
            {
                return Fail("an attribute value isn't closed");
            }

            Advance(1);
            const FString Key = ToFString(std::string(AttributeName));
            for (const FXMLAttribute& Existing : Document.Elements[Index].Attributes)
            {
                if (Existing.Name == Key && !bLenient)
                {
                    return Fail("an attribute is given twice");
                }
            }

            Document.Elements[Index].Attributes.Add({ Key, ToFString(Value) });
        }

        // Content up to the matching end tag
        std::string Text;
        for (;;)
        {
            if (Cursor >= End)
            {
                return Fail("an element isn't closed");
            }

            const char Character = *Cursor;
            if (Character == '<')
            {
                if (StartsWith("</"))
                {
                    Advance(2);
                    std::string_view EndName;
                    if (!ReadName(EndName) || EndName != Name)
                    {
                        return Fail("an end tag doesn't match its start tag");
                    }

                    SkipSpace();
                    if (Peek() != '>')
                    {
                        return Fail("an end tag isn't closed");
                    }

                    Advance(1);
                    Document.Elements[Index].Text = ToFString(Text);
                    return true;
                }

                if (StartsWith("<!--"))
                {
                    if (!ParseComment())
                    {
                        return false;
                    }
                }
                else if (StartsWith("<![CDATA["))
                {
                    Advance(9);
                    const char* Start = Cursor;
                    while (Cursor < End && !StartsWith("]]>"))
                    {
                        Advance(1);
                    }

                    if (Cursor >= End)
                    {
                        return Fail("a CDATA section isn't closed");
                    }

                    for (const char* Byte = Start; Byte < Cursor; ++Byte)
                    {
                        if (*Byte == '\r')
                        {
                            Text += '\n';
                            Byte += Byte + 1 < Cursor && Byte[1] == '\n' ? 1 : 0;
                        }
                        else
                        {
                            Text += *Byte;
                        }
                    }

                    Advance(3);
                }
                else if (StartsWith("<?"))
                {
                    if (!SkipPast("?>", "a processing instruction isn't closed"))
                    {
                        return false;
                    }
                }
                else if (!ParseElement(Index))
                {
                    return false;
                }

                continue;
            }

            if (Character == '&')
            {
                if (!ParseReference(Text))
                {
                    return false;
                }

                continue;
            }

            if (StartsWith("]]>") && !bLenient)
            {
                return Fail("character data holds ]]>");
            }

            if (Character == '\r')
            {
                Text += '\n';
                Advance(Peek(1) == '\n' ? 2 : 1);
                continue;
            }

            Text += Character;
            Advance(1);
        }
    }

    const char*   Cursor;
    const char*   End;
    FXMLDocument& Document;
    bool          bLenient;
    int32         Line = 1;
    FString       Error;
};

bool FXMLDocument::Parse(const uint8* Data, uint64 Size, FXMLDocument& OutDocument, FString& OutError, EXMLStrictness Strictness)
{
    OutDocument = FXMLDocument();
    if (Size >= 2 && ((Data[0] == 0xFE && Data[1] == 0xFF) || (Data[0] == 0xFF && Data[1] == 0xFE)))
    {
        OutError = FString(TEXT("the document is in UTF-16, and only UTF-8 is read"));
        return false;
    }

    const uint64 Skip = Size >= 3 && Data[0] == 0xEF && Data[1] == 0xBB && Data[2] == 0xBF ? 3 : 0;
    const char*  Begin = reinterpret_cast<const char*>(Data) + Skip;
    FXMLParser   Parser(Begin, reinterpret_cast<const char*>(Data) + Size, OutDocument, Strictness);
    if (!Parser.Parse(OutError))
    {
        OutDocument = FXMLDocument();
        return false;
    }

    return true;
}

const FString* FXMLDocument::FindAttribute(int32 Element, const CHAR_T* Name) const
{
    for (const FXMLAttribute& Attribute : Elements[Element].Attributes)
    {
        if (Attribute.Name == Name)
        {
            return &Attribute.Value;
        }
    }

    return nullptr;
}
