#include "XmlReaderTests.h"

#include <Core/Containers/Array.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <Core/Templates/CString.h>
#include <Core/Templates/NumericLimits.h>
#include <Core/Xml/Xml.h>

#include "TestCommon/TestMacros.h"

// Documents read as xml.dom.minidom reads them with expat, which write_xml_results.py writes: names as written, attributes compared in
// name order since XML gives them none, and the character data directly inside each element joined

static FString GetXmlFixturePath(const CHAR_T* Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Core/Core-Tests/Fixtures/XML/") + Name;
}

static bool MatchesElement(const FXmlDocument& Document, int32 Index, const FJsonValue& Expected, FString& OutDifference)
{
    const FXmlElement& Element = Document.GetElement(Index);
    if (Element.Name != Expected.Find(TEXT("name"))->GetStringOr(TEXT("")))
    {
        OutDifference = FString::Printf(TEXT("element %s isn't %s"), *Element.Name, *Expected.Find(TEXT("name"))->GetStringOr(TEXT("")));
        return false;
    }

    if (Element.Text != Expected.Find(TEXT("text"))->GetStringOr(TEXT("?")))
    {
        OutDifference = FString::Printf(TEXT("%s's text '%s' differs"), *Element.Name, *Element.Text);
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
        if (!Value || *Value != Attributes[Attribute][1].GetStringOr(TEXT("?")))
        {
            OutDifference = FString::Printf(TEXT("%s's attribute %s is '%s'"), *Element.Name, *Name, Value ? **Value : TEXT("missing"));
            return false;
        }
    }

    const FJsonValue& Children = *Expected.Find(TEXT("children"));
    if (Children.Num() != Element.Children.Size())
    {
        OutDifference = FString::Printf(TEXT("%s has %d children, not %d"), *Element.Name, Element.Children.Size(), Children.Num());
        return false;
    }

    for (int32 Child = 0; Child < Children.Num(); ++Child)
    {
        if (Document.GetElement(Element.Children[Child]).Parent != Index || !MatchesElement(Document, Element.Children[Child], Children[Child], OutDifference))
        {
            return false;
        }
    }

    return true;
}

static bool ParseText(const ANSICHAR* Text, FXmlDocument& OutDocument, EXmlParseFlags Flags = EXmlParseFlags::None)
{
    FXmlError Error;
    if (!Xml::Parse(reinterpret_cast<const uint8*>(Text), static_cast<uint64>(TCString<ANSICHAR>::Strlen(Text)), OutDocument, &Error, Flags))
    {
        LOG_ERROR("[FAIL] unexpected parse failure: %s", *Error.ToString());
        return false;
    }

    return true;
}

static bool FailsWith(const ANSICHAR* Text, int32 ExpectedLine, int32 ExpectedColumn, const CHAR_T* ExpectedMessage, EXmlParseFlags Flags = EXmlParseFlags::None)
{
    FXmlDocument Document;
    FXmlError    Error;
    if (Xml::Parse(reinterpret_cast<const uint8*>(Text), static_cast<uint64>(TCString<ANSICHAR>::Strlen(Text)), Document, &Error, Flags))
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

// Builds "<a><a> ... </a></a>" nested Depth elements deep
static TArray<uint8> MakeNested(int32 Depth)
{
    TArray<uint8> Bytes;
    Bytes.Reserve(Depth * 7);

    for (int32 Index = 0; Index < Depth; ++Index)
    {
        Bytes.Append(reinterpret_cast<const uint8*>("<a>"), 3);
    }

    for (int32 Index = 0; Index < Depth; ++Index)
    {
        Bytes.Append(reinterpret_cast<const uint8*>("</a>"), 4);
    }

    return Bytes;
}

bool XmlReader_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A document using every construct XML 1.0 has, read as expat reads it"));
    {
        FXmlDocument Document;
        FXmlError    Error;
        TEST_EXPECT(Xml::LoadFromFile(GetXmlFixturePath(TEXT("constructs.xml")), Document, &Error));

        FJsonValue Expected;
        FString    Difference;
        TEST_EXPECT(Json::LoadFromFile(GetXmlFixturePath(TEXT("constructs.json")), Expected));

        const bool bMatches = !Document.GetElements().IsEmpty() && MatchesElement(Document, 0, Expected, Difference);
        if (!bMatches)
        {
            LOG_ERROR("constructs.xml: %s", *Difference);
        }

        TEST_EXPECT(bMatches);
        TEST_EXPECT(Document.GetElements().Size() == 9 && Document.GetElement(2).Line == 10);

        TEST_EXPECT(!Xml::LoadFromFile(GetXmlFixturePath(TEXT("missing.xml")), Document, &Error));
        TEST_EXPECT(Error.Line == 0 && Error.ToString() == TEXT("the file could not be opened for reading"));
    }

    TEST_SECTION(TEXT("What isn't well-formed is refused with where it is, and so are entities a document declares and other encodings"));
    {
        TEST_EXPECT(FailsWith("<a><b></a></b>", 1, 7, TEXT("end tag of 'b'")));
        TEST_EXPECT(FailsWith("<ab></a>", 1, 5, TEXT("end tag of 'ab'")));
        TEST_EXPECT(FailsWith("<a></ab>", 1, 4, TEXT("end tag of 'a'")));
        TEST_EXPECT(FailsWith("<a></a", 1, 7, TEXT("isn't closed")));
        TEST_EXPECT(FailsWith("<a>\n <b>", 2, 5, TEXT("'b' isn't closed")));
        TEST_EXPECT(FailsWith("<a>\n<b x='1' x='2'/></a>", 2, 10, TEXT("twice")));
        TEST_EXPECT(FailsWith("<a>\r<b\r\n x='1' x='2'/></a>", 3, 8, TEXT("twice")));
        TEST_EXPECT(FailsWith("<a>\r </b></a>", 2, 2, TEXT("end tag of 'a'")));
        TEST_EXPECT(FailsWith("<a>&custom;</a>", 1, 4, TEXT("&custom;")));
        TEST_EXPECT(FailsWith("<a>&lt</a>", 1, 4, TEXT("closed with ;")));
        TEST_EXPECT(FailsWith("<a><!-- open </a>", 1, 4, TEXT("a comment isn't closed")));
        TEST_EXPECT(FailsWith("<a><!-- a -- b --></a>", 1, 11, TEXT("--")));
        TEST_EXPECT(FailsWith("<a><![CDATA[ open ]]</a>", 1, 13, TEXT("CDATA")));
        TEST_EXPECT(FailsWith("<a>]]></a>", 1, 4, TEXT("]]>")));
        TEST_EXPECT(FailsWith("<a/><b/>", 1, 5, TEXT("after the root")));
        TEST_EXPECT(FailsWith("<!DOCTYPE a><!DOCTYPE a><a/>", 1, 13, TEXT("expected an element")));
        TEST_EXPECT(FailsWith("<!DOCTYPE a [ <a/>", 1, 1, TEXT("DOCTYPE")));
        TEST_EXPECT(FailsWith("", 1, 1, TEXT("expected an element")));
        TEST_EXPECT(FailsWith("<a v=\"x<y\"/>", 1, 8, TEXT("<")));
        TEST_EXPECT(FailsWith("<a v=\"x", 1, 6, TEXT("value isn't closed")));
        TEST_EXPECT(FailsWith("<a v=x/>", 1, 6, TEXT("quoted")));
        TEST_EXPECT(FailsWith("<a v/>", 1, 5, TEXT("expected =")));
        TEST_EXPECT(FailsWith("<a v='1'w='2'/>", 1, 9, TEXT("the end of a tag")));
        TEST_EXPECT(FailsWith("<?xml version=\"1.0\" encoding=\"ISO-8859-1\"?><a/>", 1, 44, TEXT("ISO-8859-1")));

        const uint8  LittleEndian[] = { 0xFF, 0xFE, '<', 0, 'a', 0, '/', 0, '>', 0 };
        FXmlDocument Document;
        FXmlError    Error;
        TEST_EXPECT(!Xml::Parse(LittleEndian, sizeof(LittleEndian), Document, &Error) && Error.Message.Contains(TEXT("UTF-16")));
        TEST_EXPECT(!Xml::Parse(LittleEndian, 3ull << 30, Document, &Error) && Error.Message.Contains(TEXT("2 GB")));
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

    TEST_SECTION(TEXT("Quotes and brackets in a DOCTYPE's comments and processing instructions open nothing"));
    {
        FXmlDocument Document;
        TEST_EXPECT(ParseText("<!DOCTYPE a [ <!-- don't ] > --> <?note it's ]> [ ?> <!ENTITY b \"]>\"> ]><a/>", Document));
        TEST_EXPECT_EQ(Document.GetElements().Size(), 1);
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
        FXmlReader   Reader;
        TEST_EXPECT(Reader.Parse(reinterpret_cast<const uint8*>("<kept/>"), 7, Document));
        TEST_EXPECT(!Reader.Parse(reinterpret_cast<const uint8*>("<a>\n<b>"), 7, Document) && Document.GetElement(0).Name == TEXT("kept"));
        TEST_EXPECT(Reader.Parse(reinterpret_cast<const uint8*>("<next/>"), 7, Document));
        TEST_EXPECT(Document.GetElements().Size() == 1 && Document.GetElement(0).Name == TEXT("next") && Document.GetElement(0).Line == 1);
    }

    TEST_SECTION(TEXT("Read as pugixml reads what isn't well-formed: an & starting no reference kept, < in values, attributes twice, -- in comments"));
    {
        constexpr EXmlParseFlags Lenient = EXmlParseFlags::AsPugiXML;

        FXmlDocument Document;
        TEST_EXPECT(ParseText("<a v=\"x && y &amp; &#65;&#x42; &custom; &#; &#12x; &lt\"/>", Document, Lenient));
        TEST_EXPECT(*Document.FindAttribute(0, TEXT("v")) == TEXT("x && y & AB &custom; &#; &#12x; &lt"));
        TEST_EXPECT(ParseText("<a v=\"x<y\" w='1' w='2'><!-- a -- b --></a>", Document, Lenient));
        TEST_EXPECT(*Document.FindAttribute(0, TEXT("v")) == TEXT("x<y") && Document.GetElement(0).Attributes.Size() == 3);
        TEST_EXPECT(ParseText("<a>]]> &amp;&</a>", Document, Lenient) && Document.GetElement(0).Text == TEXT("]]> &&"));
        TEST_EXPECT(FailsWith("<a><b></a></b>", 1, 7, TEXT("end tag"), Lenient));
        TEST_EXPECT(FailsWith("<a><!-- a -- b -></a>", 1, 4, TEXT("a comment isn't closed"), Lenient));
    }

    TEST_END();
}
