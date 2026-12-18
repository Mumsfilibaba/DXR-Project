#include "SourceFormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <SourceFormats/XML.h>

#include "TestCommon/TestMacros.h"

#include <cstring>

// Documents read as xml.dom.minidom reads them with expat, which write_xml_results.py writes: names as written, attributes compared in
// name order since XML gives them none, and the character data directly inside each element joined

static FString GetXMLFixturePath(const CHAR_T* Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/XML/") + Name;
}

static bool MatchesElement(const FXMLDocument& Document, int32 Index, const FJsonValue& Expected, FString& OutDifference)
{
    const FXMLElement& Element = Document.GetElement(Index);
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

static bool ParseText(const char* Text, FXMLDocument& OutDocument, FString& OutError)
{
    return FXMLDocument::Parse(reinterpret_cast<const uint8*>(Text), std::strlen(Text), OutDocument, OutError);
}

static bool ParseLenient(const char* Text, FXMLDocument& OutDocument, FString& OutError)
{
    return FXMLDocument::Parse(reinterpret_cast<const uint8*>(Text), std::strlen(Text), OutDocument, OutError, EXMLStrictness::AsPugiXML);
}

bool XML_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A document using every construct XML 1.0 has, read as expat reads it"));
    {
        TArray<uint8>           Bytes;
        TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(GetXMLFixturePath(TEXT("constructs.xml")));
        TEST_EXPECT(Handle && File::ReadFile(Handle.Get(), Bytes));

        FXMLDocument Document;
        FString      Error;
        TEST_EXPECT(FXMLDocument::Parse(Bytes.Data(), Bytes.Size(), Document, Error));

        FJsonValue Expected;
        FString    Difference;
        TEST_EXPECT(Json::LoadFromFile(GetXMLFixturePath(TEXT("constructs.json")), Expected));
        const bool bMatches = !Document.GetElements().IsEmpty() && MatchesElement(Document, 0, Expected, Difference);
        if (!bMatches)
        {
            LOG_ERROR("constructs.xml: %s", *Difference);
        }

        TEST_EXPECT(bMatches);
        TEST_EXPECT(Document.GetElements().Size() == 9 && Document.GetElement(2).Line == 10);
    }

    TEST_SECTION(TEXT("Refusals, by line: what isn't well-formed, entities a document declares, and other encodings"));
    {
        FXMLDocument Document;
        FString      Error;
        TEST_EXPECT(!ParseText("<a><b></a></b>", Document, Error) && Error.Contains(TEXT("end tag")));
        TEST_EXPECT(!ParseText("<a>\n<b x='1' x='2'/></a>", Document, Error) && Error.Contains(TEXT("line 2")) && Error.Contains(TEXT("twice")));
        TEST_EXPECT(!ParseText("<a>&custom;</a>", Document, Error) && Error.Contains(TEXT("&custom;")));
        TEST_EXPECT(!ParseText("<a><!-- open </a>", Document, Error) && Error.Contains(TEXT("comment")));
        TEST_EXPECT(!ParseText("<a/><b/>", Document, Error) && Error.Contains(TEXT("after the root")));
        TEST_EXPECT(!ParseText("<a v=\"x<y\"/>", Document, Error) && Error.Contains(TEXT("<")));
        TEST_EXPECT(!ParseText("<a>&#1;</a>", Document, Error) && Error.Contains(TEXT("character reference")));
        TEST_EXPECT(!ParseText("<?xml version=\"1.0\" encoding=\"ISO-8859-1\"?><a/>", Document, Error) && Error.Contains(TEXT("ISO-8859-1")));

        const uint8 Utf16[] = { 0xFF, 0xFE, '<', 0, 'a', 0, '/', 0, '>', 0 };
        TEST_EXPECT(!FXMLDocument::Parse(Utf16, sizeof(Utf16), Document, Error) && Error.Contains(TEXT("UTF-16")));
        TEST_EXPECT(ParseText("<a b = \"1\"\t/>", Document, Error) && *Document.FindAttribute(0, TEXT("b")) == TEXT("1"));
    }

    TEST_SECTION(TEXT("Read as pugixml reads what isn't well-formed: an & starting no reference kept, < in values, attributes twice, -- in comments"));
    {
        FXMLDocument Document;
        FString      Error;
        TEST_EXPECT(ParseLenient("<a v=\"x && y &amp; &#65;&#x42; &custom; &#; &#12x; &lt\"/>", Document, Error));
        TEST_EXPECT(*Document.FindAttribute(0, TEXT("v")) == TEXT("x && y & AB &custom; &#; &#12x; &lt"));
        TEST_EXPECT(ParseLenient("<a v=\"x<y\" w='1' w='2'><!-- a -- b --></a>", Document, Error));
        TEST_EXPECT(*Document.FindAttribute(0, TEXT("v")) == TEXT("x<y") && Document.GetElement(0).Attributes.Size() == 3);
        TEST_EXPECT(ParseLenient("<a>]]> &amp;&</a>", Document, Error) && Document.GetElement(0).Text == TEXT("]]> &&"));
        TEST_EXPECT(!ParseLenient("<a><b></a></b>", Document, Error) && Error.Contains(TEXT("end tag")));
    }

    TEST_END();
}
