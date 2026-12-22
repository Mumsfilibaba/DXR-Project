#include "XmlWriterTests.h"

#include <Core/Containers/Array.h>
#include <Core/Containers/StringConversion.h>
#include <Core/Filesystem/File.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <Core/Templates/CString.h>
#include <Core/Templates/NumericLimits.h>
#include <Core/Xml/Xml.h>

#include "TestCommon/TestMacros.h"

static constexpr EXmlParseFlags GReadWhole = EXmlParseFlags::KeepNodes | EXmlParseFlags::Namespaces;

static bool IsSameNamespace(const FXmlDocument& A, int32 NamespaceA, const FXmlDocument& B, int32 NamespaceB)
{
    if ((NamespaceA < 0) || (NamespaceB < 0))
    {
        return (NamespaceA < 0) && (NamespaceB < 0);
    }

    return A.GetNamespaces()[NamespaceA] == B.GetNamespaces()[NamespaceB];
}

static bool IsSameNodes(const TArray<FXmlNode>& A, const TArray<FXmlNode>& B)
{
    if (A.Size() != B.Size())
    {
        return false;
    }

    for (int32 Index = 0; Index < A.Size(); ++Index)
    {
        if ((A[Index].Type != B[Index].Type) || (A[Index].Element != B[Index].Element) || (A[Index].Name != B[Index].Name) || (A[Index].Text != B[Index].Text))
        {
            return false;
        }
    }

    return true;
}

// Every element with its attributes, text and nodes, in the same order. Only the lines can differ
static bool IsSameDocument(const FXmlDocument& A, const FXmlDocument& B)
{
    if ((A.GetElements().Size() != B.GetElements().Size()) || !IsSameNodes(A.GetNodes(), B.GetNodes()) || (A.IsStandalone() != B.IsStandalone()))
    {
        return false;
    }

    for (int32 Index = 0; Index < A.GetElements().Size(); ++Index)
    {
        const FXmlElement& First  = A.GetElement(Index);
        const FXmlElement& Second = B.GetElement(Index);
        if ((First.Name != Second.Name) || (First.Text != Second.Text) || (First.Parent != Second.Parent) || !(First.Children == Second.Children) ||
            !IsSameNodes(First.Nodes, Second.Nodes) || !IsSameNamespace(A, First.Namespace, B, Second.Namespace) || (First.Attributes.Size() != Second.Attributes.Size()))
        {
            LOG_ERROR("element %d, %s, isn't the same", Index, *First.Name);
            return false;
        }

        for (int32 Attribute = 0; Attribute < First.Attributes.Size(); ++Attribute)
        {
            const FXmlAttribute& Left  = First.Attributes[Attribute];
            const FXmlAttribute& Right = Second.Attributes[Attribute];
            if ((Left.Name != Right.Name) || (Left.Value != Right.Value) || (Left.bIsDefault != Right.bIsDefault) || !IsSameNamespace(A, Left.Namespace, B, Right.Namespace))
            {
                LOG_ERROR("%s's attribute %s isn't the same", *First.Name, *Left.Name);
                return false;
            }
        }
    }

    return true;
}

static bool ParseString(const FString& Text, FXmlDocument& OutDocument, EXmlParseFlags Flags = GReadWhole)
{
    const FAnsiString Bytes = StringCast<ANSICHAR>(*Text, Text.Length()).ToString();

    FXmlError Error;
    if (!Xml::Parse(reinterpret_cast<const uint8*>(Bytes.Data()), static_cast<uint64>(Bytes.Length()), OutDocument, &Error, Flags))
    {
        LOG_ERROR("[FAIL] unexpected parse failure: %s", *Error.ToString());
        return false;
    }

    return true;
}

static FString WriteString(const FXmlDocument& Document, EXmlWriteFlags Flags)
{
    FString Text = TEXT("what was there goes");
    FString Error;
    if (!Xml::ToString(Document, Text, &Error, Flags))
    {
        return TEXT("refused: ") + Error;
    }

    return Text;
}

static bool ReadsBack(const FXmlDocument& Document, EXmlParseFlags Flags = GReadWhole)
{
    FXmlDocument ReadBack;
    return ParseString(WriteString(Document, EXmlWriteFlags::Compact), ReadBack, Flags) && IsSameDocument(Document, ReadBack);
}

static bool IsRefused(const FXmlDocument& Document, const CHAR_T* Message)
{
    FString Text = TEXT("kept");
    FString Error;
    return !Xml::ToString(Document, Text, &Error) && (Text == TEXT("kept")) && Error.Contains(Message);
}

bool XmlWriter_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Every fixture reads back as the same document after being written, and is laid out the same every time"));
    {
        for (const CHAR_T* Name : { TEXT("constructs.xml"), TEXT("doctype.xml"), TEXT("namespaces.xml") })
        {
            const FString Path = Paths::GetEngineDir() + TEXT("/Tests/Core/Core-Tests/Fixtures/XML/") + Name;
            FXmlDocument  Document;
            TEST_EXPECT(Xml::LoadFromFile(Path, Document, nullptr, GReadWhole) && ReadsBack(Document));

            const FString LaidOut = WriteString(Document, EXmlWriteFlags::Pretty);
            FXmlDocument  Again;
            TEST_EXPECT(ParseString(LaidOut, Again) && WriteString(Again, EXmlWriteFlags::Pretty) == LaidOut);
            TEST_EXPECT(Again.GetElements().Size() == Document.GetElements().Size());

            // Without nodes the elements are the same, though the text comes before the elements in it
            FXmlDocument WithoutNodes;
            TEST_EXPECT(Xml::LoadFromFile(Path, WithoutNodes) && ParseString(WriteString(WithoutNodes, EXmlWriteFlags::Compact), Again, EXmlParseFlags::None));
            bool bIsSame = Again.GetElements().Size() == WithoutNodes.GetElements().Size();
            for (int32 Index = 0; bIsSame && (Index < Again.GetElements().Size()); ++Index)
            {
                bIsSame = (Again.GetElement(Index).Text == WithoutNodes.GetElement(Index).Text) && (Again.GetElement(Index).Name == WithoutNodes.GetElement(Index).Name) &&
                          (Again.GetElement(Index).Attributes.Size() == WithoutNodes.GetElement(Index).Attributes.Size());
            }

            TEST_EXPECT(bIsSame);
        }
    }

    TEST_SECTION(TEXT("What's written, compact and laid out"));
    {
        FXmlDocument Document;
        TEST_EXPECT(ParseString(TEXT("<!--a--><b c='\"&lt;&#9;&#10;&#13;>&apos;'><d/>\n\n<e>f&amp;&gt;&lt;\"&#13;\n</e><!--g--><h><i> <j><o/></j>k</i><l xml:space='preserve'> <m/></l></h><n> </n></b><?o p?>"), Document));
        TEST_EXPECT(WriteString(Document, EXmlWriteFlags::Compact) == TEXT("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!--a-->\n<b c=\"&quot;&lt;&#9;&#10;&#13;>'\"><d/>\n\n<e>f&amp;&gt;&lt;\"&#13;\n</e><!--g-->")
                                                                        TEXT("<h><i> <j><o/></j>k</i><l xml:space=\"preserve\"> <m/></l></h><n> </n></b>\n<?o p?>\n"));
        TEST_EXPECT(WriteString(Document, EXmlWriteFlags::Pretty | EXmlWriteFlags::NoDeclaration) == TEXT("<!--a-->\n<b c=\"&quot;&lt;&#9;&#10;&#13;>'\">\n  <d/>\n  <e>f&amp;&gt;&lt;\"&#13;\n</e>\n  <!--g-->\n  <h>\n")
                                                                                                        TEXT("    <i> <j><o/></j>k</i>\n    <l xml:space=\"preserve\"> <m/></l>\n  </h>\n  <n> </n>\n</b>\n<?o p?>\n"));

        // Whitespace in a CDATA section is there on purpose
        TEST_EXPECT(ParseString(TEXT("<a><![CDATA[ ]]><b/></a>"), Document) && WriteString(Document, EXmlWriteFlags::Pretty | EXmlWriteFlags::NoDeclaration) == TEXT("<a><![CDATA[ ]]><b/></a>\n"));

        FXmlDocument Standalone;
        TEST_EXPECT(ParseString(TEXT("<?xml version='1.0' standalone='yes'?><!DOCTYPE a [ %b; <!ATTLIST a c CDATA 'd'> ]><a e='f'/>"), Standalone) && ReadsBack(Standalone));
        TEST_EXPECT(WriteString(Standalone, EXmlWriteFlags::Compact) == TEXT("<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n<!DOCTYPE a [ %b; <!ATTLIST a c CDATA 'd'> ]>\n<a e=\"f\"/>\n"));

        // Without the DOCTYPE that gives it, a default is written out
        TEST_EXPECT(ParseString(TEXT("<!DOCTYPE a [ <!ATTLIST a c CDATA 'd'> ]><a/>"), Standalone, EXmlParseFlags::None));
        TEST_EXPECT(WriteString(Standalone, EXmlWriteFlags::NoDeclaration) == TEXT("<a c=\"d\"/>\n"));

        // An empty comment, instruction and CDATA section
        TEST_EXPECT(ParseString(TEXT("<a><!----><?b?><![CDATA[]]></a>"), Standalone) && ReadsBack(Standalone));
        TEST_EXPECT(WriteString(Standalone, EXmlWriteFlags::Pretty | EXmlWriteFlags::NoDeclaration) == TEXT("<a><!----><?b?><![CDATA[]]></a>\n"));

        TEST_EXPECT(ParseString(TEXT("<!DOCTYPE a [ <!ATTLIST a c CDATA 'd'> ]><a/>"), Standalone, EXmlParseFlags::None));
        FString Appended = TEXT("before ");
        TEST_EXPECT(FXmlWriter(EXmlWriteFlags::NoDeclaration).Write(Standalone, Appended) && Appended == TEXT("before <a c=\"d\"/>\n"));
    }

    TEST_SECTION(TEXT("A document made from nothing, with elements put in order and found by name and namespace"));
    {
        FXmlDocument Document;
        const int32  Root = Document.CreateRoot(TEXT("scene"));
        Document.SetAttribute(Root, TEXT("xmlns"), TEXT("urn:scene"));
        Document.SetAttribute(Root, TEXT("xmlns:m"), TEXT("urn:material"));
        const int32 Last  = Document.AddElement(Root, TEXT("mesh"));
        const int32 First = Document.AddElement(Root, TEXT("m:mesh"), Last);
        const int32 After = Document.AddElement(Root, TEXT("mesh"));
        Document.SetAttribute(First, TEXT("m:id"), TEXT("1"));
        Document.SetAttribute(First, TEXT("xml:lang"), TEXT("en"));
        Document.SetAttribute(First, TEXT("id"), TEXT("2"));
        Document.SetAttribute(First, TEXT("id"), TEXT("3"));
        Document.AddText(Last, TEXT("a "));
        Document.AddText(Last, TEXT("< b"));
        Document.AddElement(Last, TEXT("c"));
        Document.AddText(Last, TEXT("d"));
        Document.AddComment(-1, TEXT(" end "));

        const FString Expected = TEXT("<scene xmlns=\"urn:scene\" xmlns:m=\"urn:material\">\n  <m:mesh m:id=\"1\" xml:lang=\"en\" id=\"3\"/>\n  <mesh>a &lt; b<c/>d</mesh>\n  <mesh/>\n</scene>\n<!-- end -->\n");
        TEST_EXPECT(WriteString(Document, EXmlWriteFlags::Pretty | EXmlWriteFlags::NoDeclaration) == Expected);

        TEST_EXPECT(Document.FindChild(Root, TEXT("mesh")) == Last && Document.FindChild(Root, TEXT("m:mesh")) == First && Document.FindChild(Root, TEXT("other")) == -1);
        TEST_EXPECT(Document.FindChild(Root, TEXT("urn:material"), TEXT("mesh")) == First && Document.FindChild(Root, TEXT("urn:scene"), TEXT("mesh")) == Last && Document.FindChild(Root, TEXT(""), TEXT("mesh")) == -1);

        const TArray<int32> ByName      = Document.FindChildren(Root, TEXT("mesh"));
        const TArray<int32> ByNamespace = Document.FindChildren(Root, TEXT("urn:scene"), TEXT("mesh"));
        TEST_EXPECT(ByName.Size() == 2 && ByName[0] == Last && ByName[1] == After && ByNamespace == ByName);
        TEST_EXPECT(Document.FindAttribute(First, TEXT("urn:material"), TEXT("id")) && *Document.FindAttribute(First, TEXT("urn:material"), TEXT("id")) == TEXT("1"));
        TEST_EXPECT(*Document.FindAttribute(First, TEXT(""), TEXT("id")) == TEXT("3"));

        // Each namespace is there once: the two declared, the declarations' own and xml's, which needs none
        TEST_EXPECT(Document.FindAttribute(First, FXmlDocument::XmlNamespace, TEXT("lang")) && Document.GetNamespaces().Size() == 4);

        // The element that declares a namespace is in it too
        TEST_EXPECT(Document.IsElement(Root, TEXT("urn:scene"), TEXT("scene")));

        // xmlns="" undoes the default one around it
        Document.SetAttribute(After, TEXT("xmlns"), TEXT(""));
        TEST_EXPECT(Document.IsElement(After, TEXT(""), TEXT("mesh")));
        const int32 Plain = Document.AddElement(After, TEXT("mesh"));
        TEST_EXPECT(Document.IsElement(Plain, TEXT(""), TEXT("mesh")) && Document.GetElement(Plain).Namespace == -1);
        Document.RemoveElement(Plain);
        TEST_EXPECT(Document.RemoveAttribute(After, TEXT("xmlns")) && Document.IsElement(After, TEXT("urn:scene"), TEXT("mesh")));

        // Declared, changed and undone after what uses it is there already, two elements down as well
        const int32 Late  = Document.AddElement(Root, TEXT("n:late"));
        const int32 Inner = Document.AddElement(Late, TEXT("inner"));
        const int32 Leaf  = Document.AddElement(Inner, TEXT("n:leaf"));
        Document.SetAttribute(Leaf, TEXT("n:id"), TEXT("4"));
        TEST_EXPECT(Document.GetElement(Late).Namespace == -1 && Document.GetElement(Leaf).Attributes[0].Namespace == -1);
        for (const CHAR_T* Name : { TEXT("urn:late"), TEXT("urn:later") })
        {
            Document.SetAttribute(Late, TEXT("xmlns:n"), Name);
            TEST_EXPECT(Document.IsElement(Late, Name, TEXT("late")) && Document.IsElement(Leaf, Name, TEXT("leaf")) && Document.FindAttribute(Leaf, Name, TEXT("id")));
            TEST_EXPECT(Document.IsElement(Inner, TEXT("urn:scene"), TEXT("inner")));
        }

        // Named by the attribute's own name, which the one after it takes the place of
        Document.SetAttribute(Late, TEXT("id"), TEXT("5"));
        TEST_EXPECT(Document.RemoveAttribute(Late, Document.GetElement(Late).Attributes[0].Name) && Document.GetElement(Late).Attributes.Size() == 1);
        TEST_EXPECT(Document.GetElement(Leaf).Namespace == -1 && Document.GetElement(Leaf).Attributes[0].Namespace == -1);
        Document.RemoveElement(Late);

        // What was made reads back as what it is, but for the order elements are numbered in
        FXmlDocument ReadBack;
        TEST_EXPECT(ParseString(WriteString(Document, EXmlWriteFlags::Compact), ReadBack) && WriteString(ReadBack, EXmlWriteFlags::Compact) == WriteString(Document, EXmlWriteFlags::Compact));
        TEST_EXPECT(ReadBack.IsElement(1, TEXT("urn:material"), TEXT("mesh")) && ReadBack.GetElement(2).Nodes.Size() == 3);
        TEST_EXPECT(Document.GetElement(Last).Nodes.Size() == 3 && Document.GetElement(Last).Nodes[0].Text == TEXT("a < b"));
    }

    TEST_SECTION(TEXT("A document that was read is changed, and what isn't touched stays as it was"));
    {
        FXmlDocument Document;
        TEST_EXPECT(ParseString(TEXT("<!DOCTYPE a [ <!ATTLIST b c CDATA 'd'> ]><a><!--e--><b>one<f/><![CDATA[two]]></b><b/><g h='i' j='k'/>text</a>"), Document));

        Document.SetText(1, TEXT("three"));
        TEST_EXPECT(Document.GetElement(1).Text == TEXT("three") && Document.GetElement(1).Nodes.Size() == 2);
        Document.SetAttribute(3, TEXT("c"), TEXT("d"));
        Document.RemoveElement(2);
        Document.AddComment(1, TEXT("l"));
        TEST_EXPECT(Document.RemoveAttribute(4, TEXT("h")) && !Document.RemoveAttribute(4, TEXT("h")));
        TEST_EXPECT(Document.GetElement(2).Parent == -1 && Document.GetElement(1).Children.IsEmpty() && Document.GetElement(4).Name == TEXT("g"));
        TEST_EXPECT(WriteString(Document, EXmlWriteFlags::NoDeclaration) == TEXT("<!DOCTYPE a [ <!ATTLIST b c CDATA 'd'> ]>\n<a><!--e--><b>three<!--l--></b><b c=\"d\"/><g j=\"k\"/>text</a>\n"));

        // What's put in may be what's in the document
        Document.AddElement(0, Document.GetElement(4).Name);
        Document.SetAttribute(4, Document.GetElement(4).Attributes[0].Name, Document.GetElement(4).Attributes[0].Value + TEXT("l"));
        Document.SetAttribute(4, TEXT("m"), Document.GetElement(4).Attributes[0].Value);
        Document.AddText(1, Document.GetElement(1).Nodes[0].Text);
        Document.AddComment(1, Document.GetElement(1).Nodes[1].Text);
        Document.SetText(0, Document.GetElement(0).Nodes[4].Text);
        TEST_EXPECT(WriteString(Document, EXmlWriteFlags::Compact | EXmlWriteFlags::NoDeclaration) == TEXT("<!DOCTYPE a [ <!ATTLIST b c CDATA 'd'> ]>\n<a>text<!--e--><b>three<!--l-->three<!--l--></b><b c=\"d\"/><g j=\"kl\" m=\"kl\"/><g/></a>\n"));

        Document.SetText(1, TEXT(""));
        TEST_EXPECT(Document.GetElement(1).Text.IsEmpty() && Document.GetElement(1).Nodes.Size() == 2);

        // One read without its nodes or namespaces has none added
        TEST_EXPECT(ParseString(TEXT("<a xmlns='urn:a'>text<b/></a>"), Document, EXmlParseFlags::None));
        Document.AddElement(0, TEXT("c"), 1);
        Document.AddText(0, TEXT(" more"));
        Document.AddComment(0, TEXT("dropped"));
        Document.SetAttribute(0, TEXT("xmlns:d"), TEXT("urn:d"));
        TEST_EXPECT(Document.GetElement(0).Nodes.IsEmpty() && Document.GetElement(2).Namespace == -1 && Document.GetNamespaces().IsEmpty());
        TEST_EXPECT(WriteString(Document, EXmlWriteFlags::NoDeclaration) == TEXT("<a xmlns=\"urn:a\" xmlns:d=\"urn:d\">text more<c/><b/></a>\n"));
    }

    TEST_SECTION(TEXT("What XML can't hold is refused with what it is, and the text it was to go into left as it was"));
    {
        FXmlDocument Document;
        TEST_EXPECT(IsRefused(Document, TEXT("no root")));
        TEST_EXPECT(IsRefused(Document, TEXT("no root")));

        Document.CreateRoot(TEXT("a b"));
        TEST_EXPECT(IsRefused(Document, TEXT("'a b' isn't a name an element")));

        FXmlDocument Unnamed;
        Unnamed.CreateRoot(TEXT(""));
        TEST_EXPECT(IsRefused(Unnamed, TEXT("'' isn't a name an element")));

        const auto MakeWithText = [](const CHAR_T* Text)
        {
            FXmlDocument Made;
            Made.CreateRoot(TEXT("a"));
            Made.AddText(0, Text);
            return Made;
        };

        TEST_EXPECT(IsRefused(MakeWithText(TEXT("\x01")), TEXT("text holds a character")));
        TEST_EXPECT(ReadsBack(MakeWithText(TEXT("]]> & <b>\r\n\t"))));

        // Half a character isn't one, and U+FFFD, which such a half reads as, is
#if WIDE_CHAR_BUILD
        const CHAR_T HalfCharacter[] = { 0xD83D, 0 };
#else
        const CHAR_T HalfCharacter[] = { static_cast<CHAR_T>(0xF0), static_cast<CHAR_T>(0x9F), 0 };
#endif
        TEST_EXPECT(IsRefused(MakeWithText(HalfCharacter), TEXT("text holds a character")) && ReadsBack(MakeWithText(TEXT("\uFFFD"))));
        FXmlDocument WithName;
        WithName.CreateRoot(FString(TEXT("a")) + HalfCharacter);
        TEST_EXPECT(IsRefused(WithName, TEXT("isn't a name an element")));

        FXmlDocument WithAttribute = MakeWithText(TEXT(""));
        WithAttribute.SetAttribute(0, TEXT("1"), TEXT(""));
        TEST_EXPECT(IsRefused(WithAttribute, TEXT("'1' isn't a name an attribute")));
        TEST_EXPECT(WithAttribute.RemoveAttribute(0, TEXT("1")));
        WithAttribute.SetAttribute(0, TEXT("b"), TEXT("\x1F"));
        TEST_EXPECT(IsRefused(WithAttribute, TEXT("the attribute 'b' holds a character")));

        for (const CHAR_T* Comment : { TEXT("a--b"), TEXT("a-"), TEXT("\x02"), TEXT("a\rb") })
        {
            FXmlDocument WithComment = MakeWithText(TEXT(""));
            WithComment.AddComment(0, Comment);
            TEST_EXPECT(IsRefused(WithComment, TEXT("a comment holds")));
        }

        // Read as pugixml reads, a document may hold what isn't XML in what's between its tags too
        const auto IsReadRefused = [](const ANSICHAR* Text, const CHAR_T* Message)
        {
            FXmlDocument Read;
            return Xml::Parse(reinterpret_cast<const uint8*>(Text), static_cast<uint64>(TCString<ANSICHAR>::Strlen(Text)), Read, nullptr, EXmlParseFlags::Lenient | EXmlParseFlags::KeepNodes) && IsRefused(Read, Message);
        };

        TEST_EXPECT(IsReadRefused("<a><?xml b?></a>", TEXT("the processing instruction 'xml'")) && IsReadRefused("<a><?b \x01?></a>", TEXT("the processing instruction 'b'")));
        TEST_EXPECT(IsReadRefused("<a><![CDATA[\x01]]></a>", TEXT("a CDATA section")));

        // Nor is an attribute there twice, whether an element has few of them or many
        TEST_EXPECT(IsReadRefused("<a w='1' x='1' w='2'/>", TEXT("'w' is given twice")));
        FString Many = TEXT("<a");
        for (int32 Index = 0; Index < 40; ++Index)
        {
            Many.Append(FString::Printf(TEXT(" n%d='1'"), Index));
        }

        FXmlDocument WithMany;
        TEST_EXPECT(ParseString(Many + TEXT("/>"), WithMany) && ReadsBack(WithMany));
        TEST_EXPECT(ParseString(Many + TEXT(" n3='2'/>"), WithMany, EXmlParseFlags::Lenient) && IsRefused(WithMany, TEXT("'n3' is given twice")));
    }

    TEST_SECTION(TEXT("Elements nested however deep are written without overflowing the stack"));
    {
        const int32  NumLevels = 100000;
        FXmlDocument Document;
        for (int32 Parent = Document.CreateRoot(TEXT("a")); Document.GetElements().Size() < NumLevels;)
        {
            Parent = Document.AddElement(Parent, TEXT("a"));
        }

        const FString Text  = WriteString(Document, EXmlWriteFlags::NoDeclaration);
        const FAnsiString Bytes = StringCast<ANSICHAR>(*Text, Text.Length()).ToString();
        FXmlDocument  ReadBack;
        FXmlReader    Reader(EXmlParseFlags::None, TNumericLimits<int32>::Max());
        TEST_EXPECT(Reader.Parse(reinterpret_cast<const uint8*>(Bytes.Data()), static_cast<uint64>(Bytes.Length()), ReadBack) && ReadBack.GetElements().Size() == NumLevels);
    }

    TEST_SECTION(TEXT("A file is saved whole, in UTF-8, and one that's refused leaves the last one there"));
    {
        const FString Path = Paths::GetEngineDir() + TEXT("/Tests/Core/Core-Tests/XmlWriter.Scratch/document.xml");
        FXmlDocument  Document;
        FXmlDocument  Saved;
        FString       Error;
        TEST_EXPECT(ParseString(TEXT("<a b='&#x20AC;'>&#x1F600;</a>"), Document) && Xml::SaveToFile(Path, Document, &Error));
        TEST_EXPECT(Xml::LoadFromFile(Path, Saved, nullptr, GReadWhole) && IsSameDocument(Document, Saved));

        FXmlDocument Refused;
        Refused.CreateRoot(TEXT("1"));
        TEST_EXPECT(!Xml::SaveToFile(Path, Refused, &Error) && Error.Contains(TEXT("'1' isn't a name")));
        TEST_EXPECT(Xml::LoadFromFile(Path, Saved, nullptr, GReadWhole) && IsSameDocument(Document, Saved));
        File::DeleteDirectoryTree(Paths::GetEngineDir() + TEXT("/Tests/Core/Core-Tests/XmlWriter.Scratch"));
    }

    TEST_END();
}
