#include "XmlReaderTests.h"

#include <Core/Containers/Array.h>
#include <Core/Containers/StringConversion.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <Core/Templates/CString.h>
#include <Core/Templates/NumericLimits.h>
#include <Core/Xml/Xml.h>

#include "TestCommon/TestMacros.h"
#include "TestCommon/TestText.h"

// Documents read as expat reads them, which write_xml_results.py writes, and what expat doesn't read or says less about against XML 1.0's
// and Namespaces in XML's own text. The reader was also run over the W3C's conformance suite of 2013-09-23, which isn't in the repository

struct FRefusedDocument
{
    const ANSICHAR* Text;
    int32           Line;
    int32           Column;
    const CHAR_T*   Message;
};

static FString GetXmlFixturePath(const CHAR_T* Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Core/Core-Tests/Fixtures/XML/") + Name;
}

static const CHAR_T* GetNodeTypeName(EXmlNodeType Type)
{
    switch (Type)
    {
    case EXmlNodeType::Element:
        return TEXT("element");
    case EXmlNodeType::Text:
        return TEXT("text");
    case EXmlNodeType::CDATA:
        return TEXT("cdata");
    case EXmlNodeType::Comment:
        return TEXT("comment");
    case EXmlNodeType::ProcessingInstruction:
        return TEXT("pi");
    default:
        return TEXT("doctype");
    }
}

static bool MatchesNodes(const FXmlDocument& Document, const TArray<FXmlNode>& Nodes, const FJsonValue& Expected, FString& OutDifference);

static bool MatchesElement(const FXmlDocument& Document, int32 Index, const FJsonValue& Expected, FString& OutDifference)
{
    const FXmlElement& Element = Document.GetElement(Index);
    if (Element.Name != Expected.Find(TEXT("name"))->GetStringOr(TEXT("")))
    {
        OutDifference = FString::Printf(TEXT("element %s isn't %s"), *Element.Name, *Expected.Find(TEXT("name"))->GetStringOr(TEXT("")));
        return false;
    }

    const FJsonValue& Attributes = *Expected.Find(TEXT("attributes"));
    if (Attributes.Num() != Element.Attributes.Size())
    {
        OutDifference = FString::Printf(TEXT("%s has %d attributes, not %d"), *Element.Name, Element.Attributes.Size(), Attributes.Num());
        return false;
    }

    for (int32 Attribute = 0; Attribute < Attributes.Num(); ++Attribute)
    {
        const FString  Name  = Attributes[Attribute][0].GetStringOr(TEXT(""));
        const FString* Value = Document.FindAttribute(Index, *Name);
        if (!Value || (*Value != Attributes[Attribute][1].GetStringOr(TEXT("?"))))
        {
            OutDifference = FString::Printf(TEXT("%s's attribute %s is '%s'"), *Element.Name, *Name, Value ? **Value : TEXT("missing"));
            return false;
        }

        for (const FXmlAttribute& Candidate : Element.Attributes)
        {
            if ((Candidate.Name == Name) && (Candidate.bIsDefault != Attributes[Attribute][2].GetBoolOr(false)))
            {
                OutDifference = FString::Printf(TEXT("%s's attribute %s is wrong about being the default"), *Element.Name, *Name);
                return false;
            }
        }
    }

    // The joined text and the child elements are the nodes' own
    FString Joined;
    int32   NumChildren = 0;
    for (const FXmlNode& Node : Element.Nodes)
    {
        if ((Node.Type == EXmlNodeType::Text) || (Node.Type == EXmlNodeType::CDATA))
        {
            Joined.Append(Node.Text.Data(), Node.Text.Length());
        }
        else if (Node.Type == EXmlNodeType::Element)
        {
            if ((NumChildren >= Element.Children.Size()) || (Element.Children[NumChildren] != Node.Element) || (Document.GetElement(Node.Element).Parent != Index))
            {
                OutDifference = FString::Printf(TEXT("%s's children aren't its nodes"), *Element.Name);
                return false;
            }

            ++NumChildren;
        }
    }

    if ((Joined != Element.Text) || (NumChildren != Element.Children.Size()))
    {
        OutDifference = FString::Printf(TEXT("%s's text '%s' isn't its nodes'"), *Element.Name, *Element.Text);
        return false;
    }

    return MatchesNodes(Document, Element.Nodes, *Expected.Find(TEXT("nodes")), OutDifference);
}

static bool MatchesNodes(const FXmlDocument& Document, const TArray<FXmlNode>& Nodes, const FJsonValue& Expected, FString& OutDifference)
{
    if (Expected.Num() != Nodes.Size())
    {
        OutDifference = FString::Printf(TEXT("%d nodes, not %d"), Nodes.Size(), Expected.Num());
        return false;
    }

    for (int32 Index = 0; Index < Expected.Num(); ++Index)
    {
        const FXmlNode&   Node         = Nodes[Index];
        const FJsonValue& ExpectedNode = Expected[Index];
        if (ExpectedNode[0].GetStringOr(TEXT("")) != GetNodeTypeName(Node.Type))
        {
            OutDifference = FString::Printf(TEXT("a %s, not a %s"), GetNodeTypeName(Node.Type), *ExpectedNode[0].GetStringOr(TEXT("")));
            return false;
        }

        bool bMatches = true;
        if (Node.Type == EXmlNodeType::Element)
        {
            if (!MatchesElement(Document, Node.Element, ExpectedNode[1], OutDifference))
            {
                return false;
            }
        }
        else if (Node.Type == EXmlNodeType::ProcessingInstruction)
        {
            bMatches = (Node.Name == ExpectedNode[1].GetStringOr(TEXT("?"))) && (Node.Text == ExpectedNode[2].GetStringOr(TEXT("?")));
        }
        else
        {
            bMatches = ((Node.Type == EXmlNodeType::Doctype) ? Node.Name : Node.Text) == ExpectedNode[1].GetStringOr(TEXT("?"));
        }

        if (!bMatches)
        {
            OutDifference = FString::Printf(TEXT("the %s '%s' differs"), GetNodeTypeName(Node.Type), *Node.Text);
            return false;
        }
    }

    return true;
}

static bool IsNamed(const FXmlDocument& Document, const FString& Name, int32 Namespace, const FJsonValue& Expected)
{
    const FString Actual    = (Namespace >= 0) ? Document.GetNamespaces()[Namespace] : FString();
    const FString LocalName = Expected[1].GetStringOr(TEXT("?"));
    return (Actual == Expected[0].GetStringOr(TEXT("?"))) && FXmlDocument::GetLocalName(Name).Equals(*LocalName, LocalName.Length());
}

// Elements are in document order, and expat leaves out the attributes that declare namespaces
static bool MatchesNamespaces(const FXmlDocument& Document, const FJsonValue& Expected, FString& OutDifference)
{
    if (Expected.Num() != Document.GetElements().Size())
    {
        OutDifference = TEXT("another number of elements");
        return false;
    }

    for (int32 Index = 0; Index < Expected.Num(); ++Index)
    {
        const FXmlElement& Element = Document.GetElement(Index);
        OutDifference              = FString::Printf(TEXT("the namespaces of element %d, %s"), Index, *Element.Name);
        if (!IsNamed(Document, Element.Name, Element.Namespace, Expected[Index][0]))
        {
            return false;
        }

        int32 NumAttributes = 0;
        for (const FXmlAttribute& Attribute : Element.Attributes)
        {
            if ((Attribute.Name == TEXT("xmlns")) || Attribute.Name.StartsWith(TEXT("xmlns:")))
            {
                if ((Attribute.Namespace < 0) || (Document.GetNamespaces()[Attribute.Namespace] != TEXT("http://www.w3.org/2000/xmlns/")))
                {
                    return false;
                }

                continue;
            }

            if ((NumAttributes >= Expected[Index][1].Num()) || !IsNamed(Document, Attribute.Name, Attribute.Namespace, Expected[Index][1][NumAttributes]))
            {
                return false;
            }

            ++NumAttributes;
        }

        if (NumAttributes != Expected[Index][1].Num())
        {
            return false;
        }
    }

    return true;
}

static bool ParseBytes(const uint8* Bytes, int32 Size, FXmlDocument& OutDocument, EXmlParseFlags Flags = EXmlParseFlags::None)
{
    FXmlError Error;
    if (!Xml::Parse(Bytes, static_cast<uint64>(Size), OutDocument, &Error, Flags))
    {
        LOG_ERROR("[FAIL] unexpected parse failure: %s", *Error.ToString());
        return false;
    }

    return true;
}

static bool ParseText(const ANSICHAR* Text, FXmlDocument& OutDocument, EXmlParseFlags Flags = EXmlParseFlags::None)
{
    return ParseBytes(reinterpret_cast<const uint8*>(Text), TCString<ANSICHAR>::Strlen(Text), OutDocument, Flags);
}

static bool BytesFailWith(const uint8* Bytes, int32 Size, int32 ExpectedLine, int32 ExpectedColumn, const CHAR_T* ExpectedMessage, EXmlParseFlags Flags = EXmlParseFlags::None)
{
    FXmlDocument Document;
    FXmlError    Error;
    if (Xml::Parse(Bytes, static_cast<uint64>(Size), Document, &Error, Flags))
    {
        LOG_ERROR("[FAIL] expected a parse failure with '%s'", ExpectedMessage);
        return false;
    }

    if ((Error.Line != ExpectedLine) || (Error.Column != ExpectedColumn) || !Error.Message.Contains(ExpectedMessage))
    {
        LOG_ERROR("[FAIL] expected '%s' at line %d column %d but got %s", ExpectedMessage, ExpectedLine, ExpectedColumn, *Error.ToString());
        return false;
    }

    return true;
}

static bool FailsWith(const ANSICHAR* Text, int32 ExpectedLine, int32 ExpectedColumn, const CHAR_T* ExpectedMessage, EXmlParseFlags Flags = EXmlParseFlags::None)
{
    return BytesFailWith(reinterpret_cast<const uint8*>(Text), TCString<ANSICHAR>::Strlen(Text), ExpectedLine, ExpectedColumn, ExpectedMessage, Flags);
}

static void AppendText(TArray<uint8>& OutBytes, const ANSICHAR* Text)
{
    OutBytes.Append(reinterpret_cast<const uint8*>(Text), TCString<ANSICHAR>::Strlen(Text));
}

static void AppendRepeated(TArray<uint8>& OutBytes, ANSICHAR Character, int32 Count)
{
    for (int32 Index = 0; Index < Count; ++Index)
    {
        OutBytes.Add(static_cast<uint8>(Character));
    }
}

// Builds "<a><a> ... </a></a>" nested Depth elements deep
static TArray<uint8> MakeNested(int32 Depth)
{
    TArray<uint8> Bytes;
    Bytes.Reserve(Depth * 7);

    for (int32 Index = 0; Index < Depth; ++Index)
    {
        AppendText(Bytes, "<a>");
    }

    for (int32 Index = 0; Index < Depth; ++Index)
    {
        AppendText(Bytes, "</a>");
    }

    return Bytes;
}

static void AppendUTF16(TArray<uint8>& OutBytes, const char16_t* Text, bool bIsBigEndian)
{
    for (; *Text != 0; ++Text)
    {
        const uint8 Low  = static_cast<uint8>(*Text & 0xFF);
        const uint8 High = static_cast<uint8>(*Text >> 8);
        OutBytes.Add(bIsBigEndian ? High : Low);
        OutBytes.Add(bIsBigEndian ? Low : High);
    }
}

bool XmlReader_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Documents using every construct XML 1.0 has, a DOCTYPE's declarations and namespaces, read as expat reads them"));
    {
        for (const CHAR_T* Name : { TEXT("constructs"), TEXT("doctype"), TEXT("namespaces") })
        {
            FXmlDocument Document;
            FXmlDocument WithoutNodes;
            FXmlError    Error;
            const bool   bIsRead = Xml::LoadFromFile(GetXmlFixturePath(Name) + TEXT(".xml"), Document, &Error, EXmlParseFlags::KeepNodes | EXmlParseFlags::Namespaces);
            if (!bIsRead)
            {
                LOG_ERROR("%s.xml: %s", Name, *Error.ToString());
            }

            FJsonValue Expected;
            FString    Difference;
            TEST_EXPECT(bIsRead && Xml::LoadFromFile(GetXmlFixturePath(Name) + TEXT(".xml"), WithoutNodes));
            TEST_EXPECT(Json::LoadFromFile(GetXmlFixturePath(Name) + TEXT(".json"), Expected));

            const FJsonValue* Nodes      = Expected.Find(TEXT("nodes"));
            const FJsonValue* Namespaces = Expected.Find(TEXT("namespaces"));
            const bool        bMatches   = bIsRead && Nodes && MatchesNodes(Document, Document.GetNodes(), *Nodes, Difference) &&
                                           (!Namespaces || MatchesNamespaces(Document, *Namespaces, Difference));
            if (!bMatches)
            {
                LOG_ERROR("%s.xml: %s", Name, *Difference);
            }

            TEST_EXPECT(bMatches);

            // Without the flags the same elements hold the same text, and neither nodes nor namespaces are there
            bool bIsSame = WithoutNodes.GetNodes().IsEmpty() && WithoutNodes.GetNamespaces().IsEmpty() && (WithoutNodes.GetElements().Size() == Document.GetElements().Size());
            for (int32 Index = 0; bIsSame && (Index < Document.GetElements().Size()); ++Index)
            {
                const FXmlElement& Element = WithoutNodes.GetElement(Index);
                bIsSame = Element.Nodes.IsEmpty() && (Element.Namespace == -1) && (Element.Text == Document.GetElement(Index).Text) && (Element.Line == Document.GetElement(Index).Line);
            }

            TEST_EXPECT(bIsSame);
        }

        FXmlDocument Document;
        FXmlError    Error;
        TEST_EXPECT(Xml::LoadFromFile(GetXmlFixturePath(TEXT("constructs.xml")), Document, &Error));
        TEST_EXPECT(Document.GetElements().Size() == 9 && Document.GetElement(2).Line == 10);

        TEST_EXPECT(!Xml::LoadFromFile(GetXmlFixturePath(TEXT("missing.xml")), Document, &Error));
        TEST_EXPECT(Error.Line == 0 && Error.ToString() == TEXT("the file could not be opened for reading"));
    }

    TEST_SECTION(TEXT("What isn't well-formed is refused with where it is"));
    {
        static constexpr FRefusedDocument Refused[] =
        {
            { "<a><b></a></b>",                    1, 7,  TEXT("end tag of 'b'") },
            { "<ab></a>",                          1, 5,  TEXT("end tag of 'ab'") },
            { "<a></ab>",                          1, 4,  TEXT("end tag of 'a'") },
            { "<a></ a>",                          1, 4,  TEXT("end tag of 'a'") },
            { "<a></a",                            1, 7,  TEXT("isn't closed") },
            { "<a>\n <b>",                         2, 5,  TEXT("'b' isn't closed") },
            { "<a>\n<b x='1' x='2'/></a>",         2, 10, TEXT("twice") },
            { "<a>\r<b\r\n x='1' x='2'/></a>",     3, 8,  TEXT("twice") },
            { "<a>\r </b></a>",                    2, 2,  TEXT("end tag of 'a'") },
            { "<a>&custom;</a>",                   1, 4,  TEXT("doesn't declare the entity &custom;") },
            { "<a>&lt</a>",                        1, 4,  TEXT("closed with ;") },
            { "<a>& b</a>",                        1, 4,  TEXT("closed with ;") },
            { "<a><!-- open </a>",                 1, 4,  TEXT("a comment isn't closed") },
            { "<a><!-- a -- b --></a>",            1, 11, TEXT("--") },
            { "<a><!-- a ---></a>",                1, 11, TEXT("--") },
            { "<a><![CDATA[ open ]]</a>",          1, 4,  TEXT("CDATA") },
            { "<a>]]></a>",                        1, 4,  TEXT("]]>") },
            { "<a/><b/>",                          1, 5,  TEXT("after the root") },
            { "<a/>text",                          1, 5,  TEXT("after the root") },
            { "<a/><![CDATA[]]>",                  1, 5,  TEXT("after the root") },
            { "text<a/>",                          1, 1,  TEXT("expected an element") },
            { "",                                  1, 1,  TEXT("expected an element") },
            { "<",                                 1, 1,  TEXT("expected an element") },
            { "<1/>",                              1, 1,  TEXT("expected an element") },
            { "<a v=\"x<y\"/>",                    1, 8,  TEXT("<") },
            { "<a v=\"x",                          1, 6,  TEXT("value isn't closed") },
            { "<a v=x/>",                          1, 6,  TEXT("quoted") },
            { "<a v/>",                            1, 5,  TEXT("expected =") },
            { "<a v='1'w='2'/>",                   1, 9,  TEXT("the end of a tag") },
            { "<a><?p open</a>",                   1, 4,  TEXT("a processing instruction isn't closed") },
            { "<a><?p+?></a>",                     1, 7,  TEXT("expected a space") },
            { "<a><? p?></a>",                     1, 6,  TEXT("expected a name") },
            { "<a><?XML p?></a>",                  1, 4,  TEXT("isn't at the start") },
            { " <?xml version='1.0'?><a/>",        1, 2,  TEXT("isn't at the start") },
            { "<?xml?><a/>",                       1, 6,  TEXT("version") },
            { "<?xml encoding='UTF-8'?><a/>",      1, 7,  TEXT("version") },
            { "<?xml version='2.0'?><a/>",         1, 16, TEXT("XML '2.0'") },
            { "<?xml version='1.'?><a/>",          1, 16, TEXT("XML '1.'") },
            { "<?xml version='1.x'?><a/>",         1, 16, TEXT("XML '1.x'") },
            { "<?xml version=1.0?><a/>",           1, 15, TEXT("quoted") },
            { "<?xml version '1.0'?><a/>",         1, 15, TEXT("expected =") },
            { "<?xml version='1.0'encoding='UTF-8'?><a/>", 1, 20, TEXT("the end of the XML declaration") },
            { "<?xml version='1.0' standalone='yes' encoding='UTF-8'?><a/>", 1, 38, TEXT("the end of the XML declaration") },
            { "<?xml version='1.0' standalone='YES'?><a/>", 1, 33, TEXT("yes or no") },
            { "<?xml version='1.0' ><a/>",         1, 21, TEXT("the end of the XML declaration") },
        };

        for (const FRefusedDocument& Case : Refused)
        {
            TEST_EXPECT(FailsWith(Case.Text, Case.Line, Case.Column, Case.Message));
        }

        FXmlDocument Document;
        TEST_EXPECT(ParseText("<?xml  version = \"1.1\"\tencoding\n=\n'us-ascii' standalone='no' ?><a/>", Document));
        TEST_EXPECT(ParseText("<?xml version='1.0'?><?xml-stylesheet href='a'?><a/>", Document));
        TEST_EXPECT(!Xml::Parse(reinterpret_cast<const uint8*>("<a/>"), 3ull << 30, Document));

        // An instruction whose name only starts as the declaration's does says nothing of the encoding
        TEST_EXPECT(ParseText("<?xml-stylesheet href=\"encoding.xsl\" type=\"text/xsl\"?><a/>", Document));
        TEST_EXPECT(ParseText("<?xml-stylesheet encoding='ISO-8859-1'?><a>\xC3\xA9</a>", Document) && Document.GetElement(0).Text == TestText::FromUTF8(u8"\u00E9"));
        for (const ANSICHAR* Declared : { "<?xml version='1.0' encoding='ISO-8859-1'?><a>\xE9</a>", "<?xml\tversion='1.0' encoding='ISO-8859-1'?><a>\xE9</a>",
                                          "<?xml\rversion='1.0' encoding='ISO-8859-1'?><a>\xE9</a>", "<?xml\nversion='1.0' encoding='ISO-8859-1'?><a>\xE9</a>" })
        {
            TEST_EXPECT(ParseText(Declared, Document) && Document.GetElement(0).Text == TestText::FromUTF8(u8"\u00E9"));
        }
    }

    TEST_SECTION(TEXT("UTF-8, UTF-16 in both byte orders with a byte order mark or without, ISO-8859-1 and Windows-1252 read the same"));
    {
        const FString Name  = TestText::FromUTF8(u8"\u00E9l");
        const FString Value = TestText::FromUTF8(u8"\u20AC \U0001F600");
        const FString Text  = TestText::FromUTF8(u8"\u00E5\n\uFFFD\n");

        const auto IsRead = [&](const FXmlDocument& Document)
        {
            return (Document.GetElements().Size() == 2) && (Document.GetElement(0).Name == Name) && (Document.GetElement(0).Attributes.Size() == 1) && (Document.GetElement(0).Attributes[0].Value == Value) && (Document.GetElement(0).Text == Text) && (Document.GetElement(1).Line == 3);
        };

        FXmlDocument   Document;
        const char8_t* AsUTF8 = u8"<\u00E9l a='\u20AC \U0001F600'>\u00E5\r\n\uFFFD\r<b/></\u00E9l>";
        TEST_EXPECT(ParseText(reinterpret_cast<const ANSICHAR*>(AsUTF8), Document) && IsRead(Document));

        for (const bool bIsBigEndian : { false, true })
        {
            for (const char16_t* Start : { u"\uFEFF", u"\uFEFF<?xml version='1.0' encoding='utf-16'?>", u"<?xml version='1.0' encoding='UTF-16'?>", u"<?xml version='1.0'?>" })
            {
                TArray<uint8> Bytes;
                AppendUTF16(Bytes, Start, bIsBigEndian);
                AppendUTF16(Bytes, u"<\u00E9l a='\u20AC \U0001F600'>\u00E5\r\n\uFFFD\r<b/></\u00E9l>", bIsBigEndian);
                TEST_EXPECT(ParseBytes(Bytes.Data(), Bytes.Size(), Document) && IsRead(Document));
            }
        }

        TEST_CHECK(ParseText("<?xml version='1.0' encoding='iso-8859-1'?><a b='\x80\xFF'>\xE5</a>", Document));
        TEST_EXPECT(Document.GetElement(0).Attributes[0].Value == TestText::FromUTF8(u8"\u0080\u00FF") && Document.GetElement(0).Text == TestText::FromUTF8(u8"\u00E5"));
        TEST_CHECK(ParseText("<?xml version='1.0' encoding=\"Windows-1252\"?><a b='\x80\x9F\xFF'>\x93\r\n\x94</a>", Document));
        TEST_EXPECT(Document.GetElement(0).Attributes[0].Value == TestText::FromUTF8(u8"\u20AC\u0178\u00FF") && Document.GetElement(0).Text == TestText::FromUTF8(u8"\u201C\n\u201D"));
    }

    TEST_SECTION(TEXT("An encoding that isn't read, one the document isn't in, and bytes that aren't characters in it are refused"));
    {
        TEST_EXPECT(FailsWith("<?xml version=\"1.0\" encoding=\"EUC-JP\"?><a/>", 1, 31, TEXT("the document is in EUC-JP")));
        TEST_EXPECT(FailsWith("<?xml version='1.0' encoding='UTF-16'?><a/>", 1, 31, TEXT("says it's in UTF-16 and isn't")));
        TEST_EXPECT(FailsWith("\xEF\xBB\xBF<?xml version='1.0' encoding='ISO-8859-1'?><a/>", 1, 31, TEXT("'ISO-8859-1', and it's in UTF-8")));

        TArray<uint8> Bytes;
        AppendUTF16(Bytes, u"\uFEFF<?xml version='1.0' encoding='UTF-8'?><a/>", false);
        TEST_EXPECT(BytesFailWith(Bytes.Data(), Bytes.Size(), 1, 31, TEXT("'UTF-8', and it's in UTF-16")));

        const uint8 UTF32[] = { 0xFF, 0xFE, 0, 0, '<', 0, 0, 0 };
        TEST_EXPECT(BytesFailWith(UTF32, sizeof(UTF32), 1, 1, TEXT("UTF-32")));

        // Cut short, a continuation byte alone, overlong, a surrogate, and past the last character
        TEST_EXPECT(FailsWith("<a>\n\xC3\xA5\xE2\x82</a>", 2, 2, TEXT("0xE2")));
        TEST_EXPECT(FailsWith("<a>\x80</a>", 1, 4, TEXT("0x80")));
        TEST_EXPECT(FailsWith("<a>\xC0\xBC</a>", 1, 4, TEXT("0xC0")));
        TEST_EXPECT(FailsWith("<a>\xED\xA0\x80</a>", 1, 4, TEXT("0xED")));
        TEST_EXPECT(FailsWith("<a>\xF4\x90\x80\x80</a>", 1, 4, TEXT("0xF4")));
        TEST_EXPECT(FailsWith("<?xml version='1.0' encoding='cp1252'?><a>\x81</a>", 1, 43, TEXT("0x81")));

        // Half a character at the end, and half a pair
        Bytes.Clear();
        AppendUTF16(Bytes, u"<a/>", false);
        Bytes.Add('\n');
        TEST_EXPECT(BytesFailWith(Bytes.Data(), Bytes.Size(), 1, 5, TEXT("UTF-16")));

        const char16_t HalfPair[] = { '<', 'a', '>', 0xD83D, '<', '/', 'a', '>', 0 };
        Bytes.Clear();
        AppendUTF16(Bytes, HalfPair, true);
        TEST_EXPECT(BytesFailWith(Bytes.Data(), Bytes.Size(), 1, 4, TEXT("UTF-16")));

        // Where it is is counted in the document's own bytes
        FXmlDocument Document;
        FXmlError    Error;
        Bytes.Clear();
        AppendUTF16(Bytes, u"\uFEFF<a>\r\n\u20AC&b;</a>", true);
        TEST_EXPECT(!Xml::Parse(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Document, &Error) && (Error.Line == 2) && (Error.Column == 2));
        TEST_EXPECT_EQ(Error.Offset, 14);
    }

    TEST_SECTION(TEXT("Characters XML doesn't allow are refused, as is a name with one that names don't have"));
    {
        TEST_EXPECT(FailsWith("<a>\x01</a>", 1, 4, TEXT("U+0001")));
        TEST_EXPECT(FailsWith("<a>\n<!-- \x1F --></a>", 2, 6, TEXT("U+001F")));
        TEST_EXPECT(FailsWith("<a>\xEF\xBF\xBE</a>", 1, 4, TEXT("U+FFFE")));
        TEST_EXPECT(BytesFailWith(reinterpret_cast<const uint8*>("<a>\0</a>"), 8, 1, 4, TEXT("U+0000")));

        FXmlDocument Document;
        TEST_EXPECT(ParseText("<a>\x7F\xC2\x85\xEF\xBB\xBF\xF4\x8F\xBF\xBF</a>", Document));

        // A middle dot can follow and not start, and a multiplication sign is in no name. The characters past the first 65536 are letters
        TEST_EXPECT(ParseText("<a\xC2\xB7-.1 \xF0\x90\x80\x80='1'/>", Document));
        TEST_EXPECT(FailsWith("<\xC2\xB7/>", 1, 1, TEXT("expected an element")));
        TEST_EXPECT(FailsWith("<a\xC3\x97/>", 1, 3, TEXT("the end of a tag")));
        TEST_EXPECT(FailsWith("<a -b='1'/>", 1, 4, TEXT("the end of a tag")));
    }

    TEST_SECTION(TEXT("Space around = and before the end of a tag, and one element with no content either way of writing it"));
    {
        FXmlDocument Document;
        TEST_EXPECT(ParseText("<a b = \"1\"\t/>", Document) && *Document.FindAttribute(0, TEXT("b")) == TEXT("1"));
        TEST_EXPECT(!Document.FindAttribute(0, TEXT("c")));
        TEST_EXPECT(ParseText("<a b='1'\n></a\r\n>", Document) && Document.GetElement(0).Text.IsEmpty());
    }

    TEST_SECTION(TEXT("Every way of ending a line is one newline in text and CDATA sections and one space in attributes, but referenced returns are kept"));
    {
        FXmlDocument Document;
        TEST_EXPECT(ParseText("<a b='1\r\n2\r3\n4\t5&#13;&#10;6'>1\r\n2\r3\n\r4&#13;<![CDATA[\r\n5\r6\n\r]]></a>", Document));
        TEST_EXPECT(*Document.FindAttribute(0, TEXT("b")) == TEXT("1 2 3 4 5\r\n6"));
        TEST_EXPECT(Document.GetElement(0).Text == TEXT("1\n2\n3\n\n4\r\n5\n6\n\n"));
    }

    TEST_SECTION(TEXT("A character reference has any number of digits, and one past Unicode's last character is none"));
    {
        FXmlDocument Document;
        TEST_EXPECT(ParseText("<a>&#0000000000000065;&#x0000000000042;</a>", Document) && Document.GetElement(0).Text == TEXT("AB"));
        TEST_EXPECT(FailsWith("<a>&#1;</a>", 1, 4, TEXT("XML allows")));
        TEST_EXPECT(FailsWith("<a>&#x110000;</a>", 1, 4, TEXT("XML allows")));
        TEST_EXPECT(FailsWith("<a>&#4294967361;</a>", 1, 4, TEXT("XML allows")));
        TEST_EXPECT(FailsWith("<a>&#x1000000000000041;</a>", 1, 4, TEXT("XML allows")));
        TEST_EXPECT(FailsWith("<a>&#xD800;</a>", 1, 4, TEXT("XML allows")));
        TEST_EXPECT(FailsWith("<a>&#;</a>", 1, 4, TEXT("digit")));
        TEST_EXPECT(FailsWith("<a>&#6A;</a>", 1, 4, TEXT("digit")));
    }

    TEST_SECTION(TEXT("A DOCTYPE that breaks its grammar is refused where it does, whatever it declares"));
    {
        static constexpr FRefusedDocument Refused[] =
        {
            { "<!DOCTYPE a><!DOCTYPE a><a/>",                        1, 13, TEXT("expected an element") },
            { "<!DOCTYPE a [ <a/>",                                  1, 15, TEXT("expected a declaration") },
            { "<!DOCTYPE a [ ",                                      1, 1,  TEXT("DOCTYPE isn't closed") },
            { "<!DOCTYPEa><a/>",                                     1, 10, TEXT("expected a space") },
            { "<!DOCTYPE a [] b><a/>",                               1, 16, TEXT("the end of the DOCTYPE") },
            { "<!DOCTYPE a SYSTEM><a/>",                             1, 19, TEXT("expected a space") },
            { "<!DOCTYPE a PUBLIC 'b'><a/>",                         1, 23, TEXT("expected a space") },
            { "<!DOCTYPE a PUBLIC 'b{' 'c'><a/>",                    1, 22, TEXT("public identifier") },
            { "<!DOCTYPE a [ <!ELEMENT a> ]><a/>",                   1, 26, TEXT("expected a space") },
            { "<!DOCTYPE a [ <!ELEMENT a b> ]><a/>",                 1, 27, TEXT("allows in it") },
            { "<!DOCTYPE a [ <!ELEMENT a (b,c|d)> ]><a/>",           1, 31, TEXT("next name of a group") },
            { "<!DOCTYPE a [ <!ELEMENT a ((b,c)|d,e)> ]><a/>",       1, 35, TEXT("next name of a group") },
            { "<!DOCTYPE a [ <!ELEMENT a (b,)> ]><a/>",              1, 30, TEXT("expected a name") },
            { "<!DOCTYPE a [ <!ELEMENT a (b> ]><a/>",                1, 29, TEXT("next name of a group") },
            { "<!DOCTYPE a [ <!ELEMENT a (b)) > ]><a/>",             1, 30, TEXT("the end of an element's declaration") },
            { "<!DOCTYPE a [ <!ELEMENT a (#PCDATA|b)> ]><a/>",       1, 37, TEXT("#PCDATA") },
            { "<!DOCTYPE a [ <!ELEMENT a (b|#PCDATA)*> ]><a/>",      1, 30, TEXT("expected a name") },
            { "<!DOCTYPE a [ <!ATTLIST a b CDAT #IMPLIED> ]><a/>",   1, 29, TEXT("attribute's type") },
            { "<!DOCTYPE a [ <!ATTLIST a b CDATA> ]><a/>",           1, 34, TEXT("expected a space") },
            { "<!DOCTYPE a [ <!ATTLIST a b CDATA c> ]><a/>",         1, 35, TEXT("quoted attribute value") },
            { "<!DOCTYPE a [ <!ATTLIST a b CDATA '<'> ]><a/>",       1, 36, TEXT("holds <") },
            { "<!DOCTYPE a [ <!ATTLIST a b CDATA '&c;'> ]><a/>",     1, 36, TEXT("doesn't declare the entity &c;") },
            { "<!DOCTYPE a [ <!ATTLIST a b CDATA 'c'd ID #IMPLIED> ]><a/>", 1, 38, TEXT("expected a space or the end") },
            { "<!DOCTYPE a [ <!ATTLIST a b (c d) #IMPLIED> ]><a/>",  1, 32, TEXT("next of a list") },
            { "<!DOCTYPE a [ <!ATTLIST a b () #IMPLIED> ]><a/>",     1, 30, TEXT("a name's characters") },
            { "<!DOCTYPE a [ <!ATTLIST a b NOTATION (1) #IMPLIED> ]><a/>", 1, 39, TEXT("expected a name") },
            { "<!DOCTYPE a [ <!ENTITY b> ]><a/>",                    1, 25, TEXT("expected a space") },
            { "<!DOCTYPE a [ <!ENTITY b 'c' d> ]><a/>",              1, 30, TEXT("the end of an entity's declaration") },
            { "<!DOCTYPE a [ <!ENTITY b '&'> ]><a/>",                1, 27, TEXT("closed with ;") },
            { "<!DOCTYPE a [ <!ENTITY b '&#1;'> ]><a/>",             1, 27, TEXT("XML allows") },
            { "<!DOCTYPE a [ <!ENTITY b '%c;'> ]><a/>",              1, 27, TEXT("between declarations") },
            { "<!DOCTYPE a [ <!ENTITY % b SYSTEM 'c' NDATA d> ]><a/>", 1, 39, TEXT("the end of an entity's declaration") },
            { "<!DOCTYPE a [ <!ENTITY b 'c'> <!ELEMENT b %b;> ]><a/>", 1, 43, TEXT("allows in it") },
            { "<!DOCTYPE a [ <!NOTATION b> ]><a/>",                  1, 27, TEXT("expected a space") },
            { "<!DOCTYPE a [ <!NOTATION b 'c'> ]><a/>",              1, 28, TEXT("SYSTEM or PUBLIC") },
            { "<!DOCTYPE a [ <![INCLUDE[ ]]> ]><a/>",                1, 15, TEXT("expected a declaration") },
            { "<!DOCTYPE a [ %b ]><a/>",                             1, 15, TEXT("closed with ;") },
            { "<!DOCTYPE a [ <?xml version='1.0'?> ]><a/>",          1, 15, TEXT("isn't at the start") },

            // A declaration can't go on past the end of a parameter entity
            { "<!DOCTYPE a [ <!ENTITY % b '<!ELEMENT c '> %b; ANY> ]><a/>", 1, 44, TEXT("allows in it, in the entity 'b'") },
        };

        for (const FRefusedDocument& Case : Refused)
        {
            TEST_EXPECT(FailsWith(Case.Text, Case.Line, Case.Column, Case.Message));
        }

        FXmlDocument Document;
        TEST_CHECK(ParseText("<!DOCTYPE a [ <!-- don't ] > --> <?note it's ]> [ ?> <!ENTITY b \"]>\"> ]><a>&b;</a>", Document));
        TEST_EXPECT(Document.GetElements().Size() == 1 && Document.GetElement(0).Text == TEXT("]>"));
    }

    TEST_SECTION(TEXT("An attribute's first declaration is the one that counts, for its type as for its default, and a DOCTYPE's text is what's after its name"));
    {
        FXmlDocument Document;
        TEST_CHECK(ParseText("<!DOCTYPE  a  SYSTEM 'b' [ <!ATTLIST a c CDATA 'd  e' f NMTOKENS #IMPLIED> <!ATTLIST a c NMTOKENS 'g' f CDATA 'h'> ]  ><a><a c='  i  j ' f='  i  j '/></a>", Document, EXmlParseFlags::KeepNodes));
        TEST_EXPECT(Document.GetNodes()[0].Name == TEXT("a") && Document.GetNodes()[0].Text.StartsWith(TEXT("SYSTEM 'b' [")) && Document.GetNodes()[0].Text.EndsWith(TEXT("'h'> ]")));
        TEST_EXPECT(Document.GetElement(0).Attributes.Size() == 1 && *Document.FindAttribute(0, TEXT("c")) == TEXT("d  e"));
        TEST_EXPECT(*Document.FindAttribute(1, TEXT("c")) == TEXT("  i  j ") && *Document.FindAttribute(1, TEXT("f")) == TEXT("i j"));
    }

    TEST_SECTION(TEXT("What an entity stands for ends what it begins, doesn't hold itself, and isn't anything outside the document"));
    {
        static constexpr FRefusedDocument Refused[] =
        {
            { "<!DOCTYPE a [ <!ENTITY b '<c>'> ]>\n<a>&b;</c></a>",              2, 4, TEXT("the element 'c' isn't closed, in the entity 'b'") },
            { "<!DOCTYPE a [ <!ENTITY b '</a>'> ]>\n<a>&b;",                     2, 4, TEXT("opened before the entity it's in, in the entity 'b'") },
            { "<!DOCTYPE a [ <!ENTITY b '<!--'> ]>\n<a>&b;--></a>",              2, 4, TEXT("a comment isn't closed, in the entity 'b'") },
            { "<!DOCTYPE a [ <!ENTITY b '&c;'> <!ENTITY c '&b;'> ]>\n<a>&b;</a>", 2, 4, TEXT("the entity 'b' refers to itself, in the entity 'c'") },
            { "<!DOCTYPE a [ <!ENTITY b '&b;'> ]>\n<a c='&b;'/>",                2, 7, TEXT("the entity 'b' refers to itself") },
            { "<!DOCTYPE a [ <!ENTITY b '&#60;'> ]>\n<a c='&b;'/>",              2, 7, TEXT("holds <, in the entity 'b'") },
            { "<!DOCTYPE a [ <!ENTITY b '&#38;'> ]>\n<a>&b;</a>",                2, 4, TEXT("closed with ;, in the entity 'b'") },
            { "<!DOCTYPE a [ <!ENTITY b SYSTEM 'c'> ]>\n<a>&b;</a>",             2, 4, TEXT("&b; is outside the document, which isn't read") },
            { "<!DOCTYPE a [ <!ENTITY b SYSTEM 'c'> ]>\n<a d='&b;'/>",           2, 7, TEXT("&b; is outside the document, which an attribute's value can't be") },
            { "<!DOCTYPE a [ <!ENTITY b SYSTEM 'c' NDATA d> ]>\n<a>&b;</a>",     2, 4, TEXT("&b; isn't XML") },
            { "<!DOCTYPE a SYSTEM 'b'>\n<a>&c;</a>",                             2, 4, TEXT("&c;, or only outside it") },
            { "<!DOCTYPE a [ <!ENTITY % b '&#37;b;'> %b; ]><a/>",                1, 39, TEXT("the entity 'b' refers to itself") },

            // One declared after declarations that aren't read may have been declared by them already
            { "<!DOCTYPE a [ <!ENTITY % b SYSTEM 'c'> %b; <!ENTITY d 'e'> ]>\n<a>&d;</a>", 2, 4, TEXT("&d;, or only outside it") },
            { "<!DOCTYPE a [ %b; <!ENTITY d 'e'> ]>\n<a>&d;</a>",                2, 4, TEXT("&d;, or only outside it") },
            { "<?xml version='1.0' standalone='yes'?><!DOCTYPE a [ <!ENTITY % b '<!ENTITY c \"d\">'> %b; ]>\n<a>&c;</a>", 2, 4, TEXT("standalone") },
        };

        for (const FRefusedDocument& Case : Refused)
        {
            TEST_EXPECT(FailsWith(Case.Text, Case.Line, Case.Column, Case.Message));
        }

        // The declarations before those that aren't read count, and all of them do when the document says it's standalone
        FXmlDocument Document;
        TEST_CHECK(ParseText("<!DOCTYPE a PUBLIC '-//b' 'c' [ <!ENTITY d 'e'> %f; <!ATTLIST a g CDATA '&h;' i CDATA 'j'> ]><a>&d;</a>", Document));
        TEST_EXPECT(Document.GetElement(0).Text == TEXT("e") && Document.GetElement(0).Attributes.IsEmpty());
        TEST_CHECK(ParseText("<?xml version='1.0' standalone='yes'?><!DOCTYPE a [ %b; <!ENTITY c 'd'> ]><a>&c;</a>", Document));
        TEST_EXPECT(Document.GetElement(0).Text == TEXT("d"));

        // Text goes on across an entity, a line is where the document has it, and the entities XML predefines stay what they are
        TEST_CHECK(ParseText("<!DOCTYPE a [ <!ENTITY lt '&#38;#60;'>\n<!ENTITY b 'x\n<c/>&d;'><!ENTITY d 'y'> ]>\n<a>\n1&b;2&lt;<c/></a>", Document, EXmlParseFlags::KeepNodes));
        TEST_EXPECT(Document.GetElement(0).Text == TEXT("\n1x\ny2<") && Document.GetElement(0).Nodes.Size() == 4);
        TEST_EXPECT(Document.GetElement(1).Line == 5 && Document.GetElement(2).Line == 5 && Document.GetElement(1).Parent == 0);

        // A reference in an entity's value to a return is one, where the document's own are newlines
        TEST_CHECK(ParseText("<!DOCTYPE a [ <!ENTITY b '&#13;\r\n'> ]><a c='&b;'>&b;</a>", Document));
        TEST_EXPECT(Document.GetElement(0).Text == TEXT("\r\n") && Document.GetElement(0).Attributes[0].Value == TEXT("  "));
    }

    TEST_SECTION(TEXT("Entities and defaults that expand to far more than the document are refused, and long chains of them read"));
    {
        TArray<uint8> Laughs;
        AppendText(Laughs, "<!DOCTYPE a [ <!ENTITY e0 'ha'>");
        for (int32 Index = 1; Index < 40; ++Index)
        {
            const FString Declaration = FString::Printf(TEXT("<!ENTITY e%d '&e%d;&e%d;'>"), Index, Index - 1, Index - 1);
            AppendText(Laughs, *StringCast<ANSICHAR>(*Declaration).ToString());
        }

        const int32 NumDeclared = Laughs.Size();
        AppendText(Laughs, " ]>\n<a>&e39;</a>");
        TEST_EXPECT(BytesFailWith(Laughs.Data(), Laughs.Size(), 2, 4, TEXT("expand to over 8 MB")));

        Laughs.Resize(NumDeclared);
        AppendText(Laughs, " ]>\n<a b='&e39;'/>");
        TEST_EXPECT(BytesFailWith(Laughs.Data(), Laughs.Size(), 2, 7, TEXT("expand to over 8 MB")));

        FXmlDocument Document;
        Laughs.Resize(NumDeclared);
        AppendText(Laughs, " ]>\n<a>&e16;</a>");
        TEST_EXPECT(ParseBytes(Laughs.Data(), Laughs.Size(), Document) && Document.GetElement(0).Text.Length() == (2 << 16));

        // However large the document, what it expands to is less than one string holds
        TEST_EXPECT(FXmlReader::GetMaxExpandedSize(100) == 8 * 1024 * 1024 && FXmlReader::GetMaxExpandedSize(100000) == 10000000);
        TEST_EXPECT(FXmlReader::GetMaxExpandedSize(22000000) == 2147483646ll - 22000000 && FXmlReader::GetMaxExpandedSize(TNumericLimits<int32>::Max()) < 0);

        // A default given to every element, and entities that are empty
        TArray<uint8> Defaults;
        AppendText(Defaults, "<!DOCTYPE a [ <!ENTITY e0 ''> <!ATTLIST b c CDATA '");
        AppendRepeated(Defaults, 'x', 100000);
        AppendText(Defaults, "'> ]><a>");
        for (int32 Index = 0; Index < 200; ++Index)
        {
            AppendText(Defaults, "<b/>");
        }

        AppendText(Defaults, "</a>");
        TEST_EXPECT(BytesFailWith(Defaults.Data(), Defaults.Size(), 1, 100060 + (100 * 4), TEXT("expand to over 9 MB")));

        // Each entity in the next, which no list of them being read from can overflow the stack with, and groups in groups
        TArray<uint8> Chain;
        AppendText(Chain, "<!DOCTYPE a [ <!ELEMENT a ");
        AppendRepeated(Chain, '(', 100000);
        AppendText(Chain, "b");
        AppendRepeated(Chain, ')', 100000);
        AppendText(Chain, "><!ENTITY e0 'end'>");
        for (int32 Index = 1; Index < 50000; ++Index)
        {
            const FString Declaration = FString::Printf(TEXT("<!ENTITY e%d '&e%d;'>"), Index, Index - 1);
            AppendText(Chain, *StringCast<ANSICHAR>(*Declaration).ToString());
        }

        AppendText(Chain, " ]><a>&e49999;</a>");
        TEST_EXPECT(ParseBytes(Chain.Data(), Chain.Size(), Document) && Document.GetElement(0).Text == TEXT("end"));
    }

    TEST_SECTION(TEXT("Names are looked up by their namespace, and ones that break its rules are refused only when it's asked for"));
    {
        constexpr EXmlParseFlags Namespaces = EXmlParseFlags::Namespaces;

        FXmlDocument Document;
        TEST_EXPECT(ParseText("<p:a xmlns:p='urn:p' xmlns='urn:q' p:x='1' x='2' xml:lang='en'><b xmlns=''/></p:a>", Document, Namespaces));
        TEST_EXPECT(Document.IsElement(0, TEXT("urn:p"), TEXT("a")) && !Document.IsElement(0, TEXT("urn:q"), TEXT("a")) && !Document.IsElement(0, TEXT("urn:p"), TEXT("ab")));
        TEST_EXPECT(Document.IsElement(1, TEXT(""), TEXT("b")) && !Document.IsElement(1, TEXT("urn:q"), TEXT("b")));
        TEST_EXPECT(Document.GetElement(1).Namespace == -1 && !Document.GetNamespaces().Contains(FString()));

        const FString* Prefixed = Document.FindAttribute(0, TEXT("urn:p"), TEXT("x"));
        const FString* Plain    = Document.FindAttribute(0, TEXT(""), TEXT("x"));
        const FString* Language = Document.FindAttribute(0, TEXT("http://www.w3.org/XML/1998/namespace"), TEXT("lang"));
        TEST_EXPECT(Prefixed && (*Prefixed == TEXT("1")) && Plain && (*Plain == TEXT("2")) && Language && (*Language == TEXT("en")));
        TEST_EXPECT(!Document.FindAttribute(0, TEXT("urn:q"), TEXT("x")));

        static constexpr FRefusedDocument Refused[] =
        {
            { "<a>\n <p:b/></a>",                                        2, 2,  TEXT("the prefix of 'p:b' isn't declared") },
            { "<a p:b='1'/>",                                            1, 1,  TEXT("the prefix of 'p:b' isn't declared") },
            { "<a><b xmlns:p='urn:p'/><p:c/></a>",                       1, 24, TEXT("the prefix of 'p:c' isn't declared") },
            { "<a><b xmlns:p='urn:p'></b><p:c/></a>",                    1, 27, TEXT("the prefix of 'p:c' isn't declared") },
            { "<a xmlns:p='urn:p' xmlns:q='urn:p' p:x='1' q:x='2'/>",    1, 1,  TEXT("twice, as 'q:x'") },
            { "<a xmlns:p=''/>",                                         1, 1,  TEXT("no namespace") },
            { "<a xmlns:xml='urn:p'/>",                                  1, 1,  TEXT("keeps for itself") },
            { "<a xmlns:p='http://www.w3.org/XML/1998/namespace'/>",     1, 1,  TEXT("keeps for itself") },
            { "<a xmlns='http://www.w3.org/2000/xmlns/'/>",              1, 1,  TEXT("keeps for itself") },
            { "<a xmlns:xmlns='urn:p'/>",                                1, 1,  TEXT("keeps for itself") },
            { "<xmlns:a/>",                                              1, 1,  TEXT("the prefix of 'xmlns:a' isn't declared") },
            { "<a:b:c xmlns:a='urn:a'/>",                                1, 1,  TEXT("isn't a name with a prefix") },
            { "<:a/>",                                                   1, 1,  TEXT("isn't a name with a prefix") },
            { "<a:/>",                                                   1, 1,  TEXT("isn't a name with a prefix") },
            { "<a:1 xmlns:a='urn:a'/>",                                  1, 1,  TEXT("isn't a name with a prefix") },
            { "<a xmlns:='urn:a'/>",                                     1, 1,  TEXT("isn't a name with a prefix") },
            { "<a><?b:c d?></a>",                                        1, 6,  TEXT("where there can't be one") },
            { "<!DOCTYPE a [ <!ENTITY b:c 'd'> ]><a/>",                  1, 24, TEXT("where there can't be one") },
            { "<!DOCTYPE a [ <!NOTATION b:c SYSTEM 'd'> ]><a/>",         1, 26, TEXT("where there can't be one") },
        };

        for (const FRefusedDocument& Case : Refused)
        {
            TEST_EXPECT(FailsWith(Case.Text, Case.Line, Case.Column, Case.Message, Namespaces));
            TEST_EXPECT(ParseText(Case.Text, Document));
        }

        TEST_EXPECT(ParseText("<a xmlns:xml='http://www.w3.org/XML/1998/namespace' xmlns:p='urn:p' p:x='1' x='2'/>", Document, Namespaces));
    }

    TEST_SECTION(TEXT("Elements with thousands of attributes are read, each with its own, and one given twice is refused"));
    {
        TArray<uint8> Bytes;
        AppendText(Bytes, "<!DOCTYPE a [ <!ATTLIST a b7 CDATA 'unused' c CDATA 'used'> ]>\n<a");
        for (int32 Index = 0; Index < 5000; ++Index)
        {
            const FString Attribute = FString::Printf(TEXT(" b%d='%d'"), Index, Index);
            AppendText(Bytes, *StringCast<ANSICHAR>(*Attribute).ToString());
        }

        FXmlDocument Document;
        const int32  NumBytes = Bytes.Size();
        AppendText(Bytes, "><d");
        for (int32 Index = 0; Index < 20; ++Index)
        {
            const FString Attribute = FString::Printf(TEXT(" b%d='d%d'"), Index, Index);
            AppendText(Bytes, *StringCast<ANSICHAR>(*Attribute).ToString());
        }

        AppendText(Bytes, "/></a>");
        TEST_CHECK(ParseBytes(Bytes.Data(), Bytes.Size(), Document) && Document.GetElement(0).Attributes.Size() == 5001);
        TEST_EXPECT(Document.GetElements().Size() == 2 && Document.GetElement(1).Attributes.Size() == 20 && *Document.FindAttribute(1, TEXT("b19")) == TEXT("d19"));
        TEST_EXPECT(*Document.FindAttribute(0, TEXT("b4999")) == TEXT("4999") && *Document.FindAttribute(0, TEXT("b7")) == TEXT("7") && *Document.FindAttribute(0, TEXT("c")) == TEXT("used"));

        FXmlError Error;
        Bytes.Resize(NumBytes);
        AppendText(Bytes, " b4321=''/>");
        TEST_EXPECT(!Xml::Parse(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Document, &Error) && Error.Message.Contains(TEXT("twice")) && (Error.Offset == NumBytes + 1));
    }

    TEST_SECTION(TEXT("Elements nested as deep as allowed are read and one more is refused, and no depth overflows the stack"));
    {
        const TArray<uint8> Allowed = MakeNested(XML_DEFAULT_MAX_DEPTH);
        const TArray<uint8> TooDeep = MakeNested(XML_DEFAULT_MAX_DEPTH + 1);
        FXmlDocument        Document;
        FXmlError           Error;
        TEST_EXPECT(Xml::Parse(Allowed.Data(), static_cast<uint64>(Allowed.Size()), Document));
        TEST_EXPECT_EQ(Document.GetElements().Size(), XML_DEFAULT_MAX_DEPTH);
        TEST_EXPECT(!Xml::Parse(TooDeep.Data(), static_cast<uint64>(TooDeep.Size()), Document, &Error) && Error.Message.Contains(TEXT("256 deep")));
        TEST_EXPECT_EQ(Error.Offset, XML_DEFAULT_MAX_DEPTH * 3);

        const int32         ManyLevels = 200000;
        const TArray<uint8> Deepest    = MakeNested(ManyLevels);
        FXmlReader          Reader(EXmlParseFlags::None, TNumericLimits<int32>::Max());
        TEST_EXPECT(Reader.Parse(Deepest.Data(), static_cast<uint64>(Deepest.Size()), Document));
        TEST_EXPECT(Document.GetElements().Size() == ManyLevels && Document.GetElement(ManyLevels - 1).Parent == ManyLevels - 2);
    }

    TEST_SECTION(TEXT("A document that's refused leaves the one it was to replace as it was, and a reader reads the next one after it"));
    {
        FXmlDocument Document;
        FXmlReader   Reader(EXmlParseFlags::Namespaces);

        const auto Read = [&](const ANSICHAR* Text)
        {
            return Reader.Parse(reinterpret_cast<const uint8*>(Text), static_cast<uint64>(TCString<ANSICHAR>::Strlen(Text)), Document);
        };

        TEST_EXPECT(Read("<!DOCTYPE kept [ <!ENTITY a '&#38;b;'> <!ATTLIST next c CDATA 'd'> ]><kept xmlns='urn:a'/>"));
        TEST_EXPECT(!Read("<!DOCTYPE a [ <!ENTITY b '<c>'> ]><a>\n&b;") && Document.GetElement(0).Name == TEXT("kept"));
        TEST_EXPECT(Read("<next xmlns:p='urn:b'/>"));
        TEST_EXPECT(Document.GetElements().Size() == 1 && Document.GetElement(0).Name == TEXT("next") && Document.GetElement(0).Line == 1);
        TEST_EXPECT(Document.GetElement(0).Attributes.Size() == 1 && Document.GetElement(0).Namespace == -1 && Document.GetNamespaces().Size() == 2);
        TEST_EXPECT(!Read("<a>&a;</a>") && !Read("<p:a/>"));

        // Nothing one leaves behind is in the next, whether it was read or refused halfway through a tag, an element or an entity
        FXmlError  Error;
        const auto Refuse = [&](const ANSICHAR* Text)
        {
            Error = FXmlError();
            return !Reader.Parse(reinterpret_cast<const uint8*>(Text), static_cast<uint64>(TCString<ANSICHAR>::Strlen(Text)), Document, &Error);
        };

        TEST_EXPECT(Read("<!DOCTYPE a [ <!ENTITY b 'c'> ]><a>&b;</a>") && Refuse("<!DOCTYPE a [ <!ENTITY d 'e'> ]><a>&b;</a>") && Error.Message.Contains(TEXT("doesn't declare the entity &b;")));
        TEST_EXPECT(Refuse("<a xmlns:p='urn:b'>") && Refuse("<p:a/>") && Error.Message.Contains(TEXT("the prefix of 'p:a'")));
        TEST_EXPECT(Refuse("<!DOCTYPE a [ <!ENTITY b '<c>'> ]><a>\n\n\n&b;</a>") && Error.Message.Contains(TEXT("in the entity")));
        TEST_EXPECT(Refuse("<a>\n <b></c></a>") && Error.Line == 2 && Error.Column == 5 && !Error.Message.Contains(TEXT("in the entity")));

        // Five of these are more than one document may expand to
        TArray<uint8> Large;
        AppendText(Large, "<!DOCTYPE a [ <!ENTITY b '");
        AppendRepeated(Large, 'c', 1024);
        AppendText(Large, "'> ]><a>");
        for (int32 Index = 0; Index < 2048; ++Index)
        {
            AppendText(Large, "&b;");
        }

        AppendText(Large, "</a>");
        for (int32 Index = 0; Index < 5; ++Index)
        {
            TEST_EXPECT(Reader.Parse(Large.Data(), static_cast<uint64>(Large.Size()), Document) && Document.GetElement(0).Text.Length() == 2048 * 1024);
        }
    }

    TEST_SECTION(TEXT("Read as pugixml reads what isn't well-formed: an & starting no reference kept, < in values, attributes twice, -- in comments"));
    {
        constexpr EXmlParseFlags Lenient = EXmlParseFlags::Lenient;

        FXmlDocument Document;
        TEST_EXPECT(ParseText("<a v=\"x && y &amp; &#65;&#x42; &custom; &#; &#12x; &lt\"/>", Document, Lenient));
        TEST_EXPECT(*Document.FindAttribute(0, TEXT("v")) == TEXT("x && y & AB &custom; &#; &#12x; &lt"));
        TEST_CHECK(ParseText("<a v=\"x<y\" w='1' w='2'><!-- a -- b --></a>", Document, Lenient));
        TEST_EXPECT(*Document.FindAttribute(0, TEXT("v")) == TEXT("x<y") && Document.GetElement(0).Attributes.Size() == 3);
        TEST_EXPECT(ParseText("<a>]]> &amp;&</a>", Document, Lenient) && Document.GetElement(0).Text == TEXT("]]> &&"));
        TEST_EXPECT(FailsWith("<a><b></a></b>", 1, 7, TEXT("end tag"), Lenient));
        TEST_EXPECT(FailsWith("<a><!-- a -- b -></a>", 1, 4, TEXT("a comment isn't closed"), Lenient));

        // What a DOCTYPE declares isn't read, nor what the declaration says but for the encoding
        TEST_CHECK(ParseText("<?xml encoding='UTF-8'?><!DOCTYPE a [ <!ENTITY b 'c'> <nothing> <!ATTLIST a d CDATA 'e'> ]><a>&b;</a>", Document, Lenient));
        TEST_EXPECT(Document.GetElement(0).Text == TEXT("&b;") && Document.GetElement(0).Attributes.IsEmpty());

        // Nor are characters checked
        TEST_EXPECT(ParseText("<a\xC3\x97><?xml?>\x01\x80z</a\xC3\x97>", Document, Lenient) && Document.GetElement(0).Text.Length() == 3);
        TEST_EXPECT(FailsWith("<a>\n\x80\r\n &amp;", 3, 7, TEXT("isn't closed"), Lenient));
    }

    TEST_END();
}
