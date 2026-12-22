#include "SourceFormatsTests.h"

#include <Core/Containers/StringConversion.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatMaterialX/MaterialX.h>

#include "TestCommon/TestMacros.h"

#include <cstring>

// Documents read as MaterialX 1.39.4 reads them, which write_materialx_results.py writes: each element's category, name, class and
// attributes in order, the node definitions nodes match, what ports connect to, interface inputs, and filenames resolved

static FString GetMaterialXFixtureFolder()
{
    return Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/MaterialX");
}

static FString GetMaterialXFixturePath(const FString& Name)
{
    return GetMaterialXFixtureFolder() + TEXT("/") + Name;
}

// A source as the script writes one: relative to the fixtures when it's a path there, in lower case as Windows compares paths
static FString GetComparableSource(const FString& Source)
{
    FString Path = Source;
    for (int32 Index = 0; Index < Path.Length(); ++Index)
    {
        if (Path[Index] == '\\')
        {
            Path[Index] = '/';
        }
    }

    const FString Folder = File::NormalizePath(GetMaterialXFixtureFolder()).ToLower() + TEXT("/");
    if (File::IsAbsolutePath(Path))
    {
        Path = File::NormalizePath(Path).ToLower();
        if (Path.StartsWith(Folder))
        {
            Path = Path.SubString(Folder.Length(), Path.Length() - Folder.Length());
        }
    }

    return Path.ToLower();
}

static bool MatchesOptionalPath(const FJsonValue& Expected, const CHAR_T* Key, const FMaterialXElement* Found, const FMaterialXElement& Element, FString& OutDifference)
{
    const FJsonValue* Value = Expected.Find(Key);
    const FString ExpectedPath = Value && !Value->IsNull() ? Value->GetStringOr(TEXT("")) : FString();
    const bool bExpected = Value && !Value->IsNull();
    if (bExpected != (Found != nullptr) || (Found && Found->GetNamePath() != ExpectedPath))
    {
        OutDifference = FString::Printf(TEXT("%s's %s is %s, not %s"), *Element.GetNamePath(), Key, Found ? *Found->GetNamePath() : TEXT("none"),
                                        bExpected ? *ExpectedPath : TEXT("none"));
        return false;
    }

    return true;
}

static bool MatchesElement(const FMaterialXElement& Element, const FJsonValue& Expected, FString& OutDifference)
{
    const FString Path = Element.GetNamePath();
    if (Element.GetCategory() != Expected.Find(TEXT("category"))->GetStringOr(TEXT("?")) || Element.GetName() != Expected.Find(TEXT("name"))->GetStringOr(TEXT("?"))
        || FString(FMaterialXElement::GetClassName(Element.GetClass())) != Expected.Find(TEXT("class"))->GetStringOr(TEXT("?")))
    {
        OutDifference = FString::Printf(TEXT("%s is %s %s (%s), not %s %s (%s)"), *Path, *Element.GetCategory(), *Element.GetName(),
                                        FMaterialXElement::GetClassName(Element.GetClass()), *Expected.Find(TEXT("category"))->GetStringOr(TEXT("?")),
                                        *Expected.Find(TEXT("name"))->GetStringOr(TEXT("?")), *Expected.Find(TEXT("class"))->GetStringOr(TEXT("?")));
        return false;
    }

    const FJsonValue& Attributes = *Expected.Find(TEXT("attributes"));
    if (Attributes.Num() != Element.GetAttributeNames().Size())
    {
        OutDifference = FString::Printf(TEXT("%s has %d attributes, not %d"), *Path, Element.GetAttributeNames().Size(), Attributes.Num());
        return false;
    }

    for (int32 Index = 0; Index < Attributes.Num(); ++Index)
    {
        const FString& Name = Element.GetAttributeNames()[Index];
        if (Name != Attributes[Index][0].GetStringOr(TEXT("?")) || Element.GetAttribute(Name) != Attributes[Index][1].GetStringOr(TEXT("?")))
        {
            OutDifference = FString::Printf(TEXT("%s's attribute %d is %s=\"%s\""), *Path, Index, *Name, *Element.GetAttribute(Name));
            return false;
        }
    }

    const FJsonValue* Source = Expected.Find(TEXT("source"));
    const FString ExpectedSource = Source ? Source->GetStringOr(TEXT("")).ToLower() : FString();
    if (GetComparableSource(Element.GetSourceURI()) != ExpectedSource)
    {
        OutDifference = FString::Printf(TEXT("%s's source is %s, not %s"), *Path, *Element.GetSourceURI(), *ExpectedSource);
        return false;
    }

    if (Element.GetClass() == EMaterialXElementClass::Node || Element.GetClass() == EMaterialXElementClass::NodeGraph)
    {
        if (!MatchesOptionalPath(Expected, TEXT("nodedef"), Element.GetNodeDef(), Element, OutDifference))
        {
            return false;
        }
    }

    if (Element.IsPortElement())
    {
        if (!MatchesOptionalPath(Expected, TEXT("connectednode"), Element.GetConnectedNode(), Element, OutDifference)
            || !MatchesOptionalPath(Expected, TEXT("connectedoutput"), Element.GetConnectedOutput(), Element, OutDifference))
        {
            return false;
        }
    }

    if (Element.GetClass() == EMaterialXElementClass::Input && !MatchesOptionalPath(Expected, TEXT("interfaceinput"), Element.GetInterfaceInput(), Element, OutDifference))
    {
        return false;
    }

    if (Element.IsValueElement() && Element.GetType() == TEXT("filename"))
    {
        if (Element.GetActiveColorSpace() != Expected.Find(TEXT("colorspace"))->GetStringOr(TEXT("?"))
            || Element.GetActiveFilePrefix() != Expected.Find(TEXT("fileprefix"))->GetStringOr(TEXT("?"))
            || Element.GetResolvedValueString() != Expected.Find(TEXT("resolved"))->GetStringOr(TEXT("?")))
        {
            OutDifference = FString::Printf(TEXT("%s resolves to %s in %s"), *Path, *Element.GetResolvedValueString(), *Element.GetActiveColorSpace());
            return false;
        }
    }

    const FJsonValue& Children = *Expected.Find(TEXT("children"));
    if (Children.Num() != Element.GetChildren().Size())
    {
        OutDifference = FString::Printf(TEXT("%s has %d children, not %d"), *Path, Element.GetChildren().Size(), Children.Num());
        return false;
    }

    for (int32 Index = 0; Index < Children.Num(); ++Index)
    {
        if (!MatchesElement(*Element.GetChildren()[Index], Children[Index], OutDifference))
        {
            return false;
        }
    }

    return true;
}

bool MaterialX_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Fixtures read, included and upgraded from 1.22 as MaterialX 1.39.4 reads them, with its connections and definitions"));
    {
        FJsonValue Results;
        TEST_EXPECT(Json::LoadFromFile(GetMaterialXFixturePath(TEXT("materialx_results.json")), Results) && Results.Num() == 12);
        for (int32 Index = 0; Index < Results.Num(); ++Index)
        {
            const FJsonValue& Entry = Results[Index];
            const FString File = Entry.Find(TEXT("file"))->GetStringOr(TEXT(""));

            FMaterialXDocument Document;
            FString Error;
            const bool bRead = FMaterialXDocument::ReadFile(GetMaterialXFixturePath(File), TArray<FString>(), Document, Error);
            if (const FJsonValue* ExpectedError = Entry.Find(TEXT("error")))
            {
                if (bRead || Error != ExpectedError->GetStringOr(TEXT("?")))
                {
                    LOG_ERROR("%s: '%s' instead of '%s'", *File, bRead ? TEXT("read") : *Error, *ExpectedError->GetStringOr(TEXT("?")));
                    TEST_FAILED();
                }

                continue;
            }

            if (!bRead)
            {
                LOG_ERROR("%s: %s", *File, *Error);
                TEST_FAILED();
                continue;
            }

            FMaterialXDocument Library;
            const FJsonValue* LibraryName = Entry.Find(TEXT("library"));
            if (LibraryName && LibraryName->IsString())
            {
                TEST_EXPECT(FMaterialXDocument::ReadFile(GetMaterialXFixturePath(LibraryName->GetStringOr(TEXT(""))), TArray<FString>(), Library, Error));
                Document.SetDataLibrary(&Library);
            }

            FString Difference;
            if (!MatchesElement(Document.GetRoot(), *Entry.Find(TEXT("document")), Difference))
            {
                LOG_ERROR("%s: %s", *File, *Difference);
                TEST_FAILED();
            }
        }
    }

    TEST_SECTION(TEXT("A document read from memory finds its includes through the search paths"));
    {
        const char* Text = "<materialx version=\"1.39\"><xi:include href=\"include_leaf.mtlx\"/><nodedef name=\"ND_own\" node=\"own\"/></materialx>";
        FMaterialXDocument Document;
        FString Error;
        TEST_EXPECT(!FMaterialXDocument::Read(reinterpret_cast<const uint8*>(Text), std::strlen(Text), TArray<FString>(), Document, Error));
        TEST_EXPECT(Error == TEXT("Failed to open file for reading: include_leaf.mtlx"));

        FMaterialXDocument Found;
        TEST_EXPECT(FMaterialXDocument::Read(reinterpret_cast<const uint8*>(Text), std::strlen(Text), { GetMaterialXFixtureFolder() }, Found, Error));
        const FMaterialXElement* Leaf = Found.GetRoot().GetChild(TEXT("ND_leaf"));
        TEST_EXPECT(Leaf && Leaf->GetAttribute(TEXT("geomprefix")) == TEXT("/leaf") && Found.GetRoot().GetChildren().Size() == 2);
        TEST_EXPECT(Found.GetRoot().GetSourceURI().IsEmpty() && Leaf->GetSourceURI() == TEXT("include_leaf.mtlx"));
    }

    TEST_SECTION(TEXT("Elements nested as deep as MaterialX allows are read, and deeper ones refused by its own limit however deep they go"));
    {
        for (const int32 Depth : { 256, 257, 20000 })
        {
            FString Text = TEXT("<materialx version=\"1.39\">");
            for (int32 Level = 1; Level < Depth; ++Level)
            {
                Text += TEXT("<nodegraph name=\"n\">");
            }

            for (int32 Level = 1; Level < Depth; ++Level)
            {
                Text += TEXT("</nodegraph>");
            }

            Text += TEXT("</materialx>");

            FMaterialXDocument Document;
            FString            Error;
            const bool         bIsRead = FMaterialXDocument::Read(reinterpret_cast<const uint8*>(*StringCast<ANSICHAR>(Text).ToString()), static_cast<uint64>(Text.Length()), TArray<FString>(), Document, Error);
            TEST_EXPECT_EQ(bIsRead, Depth == 256);
            TEST_EXPECT(bIsRead || Error == TEXT("Maximum tree depth exceeded."));
        }
    }

    TEST_SECTION(TEXT("The files a document's includes read are recorded, an include's own includes too, as the search paths found them"));
    {
        FMaterialXDocument Document;
        FString Error;
        TEST_EXPECT(FMaterialXDocument::ReadFile(GetMaterialXFixturePath(TEXT("includes.mtlx")), TArray<FString>(), Document, Error));
        const TArray<FString>& Included = Document.GetIncludedFiles();
        TEST_EXPECT(Included.Size() == 3);
        TEST_EXPECT(Included.Size() == 3 && GetComparableSource(Included[0]) == TEXT("include_library.mtlx") && GetComparableSource(Included[1]) == TEXT("sub/include_nested.mtlx"));
        TEST_EXPECT(Included.Size() == 3 && GetComparableSource(Included[2]) == TEXT("include_leaf.mtlx"));
    }

    TEST_SECTION(TEXT("Editing: unique names, names counted up, categories changed in place and contents copied over existing children"));
    {
        FMaterialXDocument Document;
        FMaterialXElement& Root = Document.GetRoot();
        FMaterialXElement* Graph = Root.AddChildOfCategory(TEXT("nodegraph"), TEXT("graph"));
        FMaterialXElement* Mystery = Graph->AddChildOfCategory(TEXT("mystery"), FString());
        FMaterialXElement* Unknown = Root.AddChildOfCategory(TEXT("mystery"), FString());
        TEST_EXPECT(Graph->GetClass() == EMaterialXElementClass::NodeGraph && Mystery->GetClass() == EMaterialXElementClass::Node);
        TEST_EXPECT(Mystery->GetName() == TEXT("mystery1") && Unknown->GetClass() == EMaterialXElementClass::Node);
        TEST_EXPECT(!Root.AddChildOfCategory(TEXT("look"), TEXT("graph")) && Root.CreateValidChildName(TEXT("graph")) == TEXT("graph2"));
        TEST_EXPECT(Graph->CreateValidChildName(TEXT("mystery9")) == TEXT("mystery9") && Graph->CreateValidChildName(TEXT("mystery1")) == TEXT("mystery2"));
        TEST_EXPECT(Root.CreateValidChildName(TEXT("a b-c")) == TEXT("a_b_c") && Root.CreateValidChildName(FString()) == TEXT("_"));

        FMaterialXElement* Parameter = Mystery->AddChildOfCategory(TEXT("parameter"), TEXT("p"));
        Parameter->SetAttribute(TEXT("type"), TEXT("float"));
        Parameter->SetAttribute(TEXT("value"), TEXT("1"));
        Mystery->AddChildOfCategory(TEXT("input"), TEXT("q"));
        TEST_EXPECT(Parameter->GetClass() == EMaterialXElementClass::Generic);
        FMaterialXElement* Input = Mystery->ChangeChildCategory(Parameter, TEXT("input"));
        TEST_EXPECT(Input && Input->GetClass() == EMaterialXElementClass::Input && Mystery->GetChildIndex(TEXT("p")) == 0 && Input->GetValueString() == TEXT("1"));
        TEST_EXPECT(!Input->SetName(TEXT("q")) && Input->SetName(TEXT("r")) && Mystery->GetChild(TEXT("r")) == Input && !Mystery->GetChild(TEXT("p")));

        FMaterialXElement* Copy = Graph->AddChildOfCategory(TEXT("other"), TEXT("copy"));
        Copy->AddChildOfCategory(TEXT("input"), TEXT("q"))->SetAttribute(TEXT("kept"), TEXT("yes"));
        Copy->CopyContentFrom(*Mystery);
        TEST_EXPECT(Copy->GetAttribute(TEXT("kept")).IsEmpty() && Copy->GetChildren().Size() == 2 && Copy->GetChild(TEXT("q"))->GetAttribute(TEXT("kept")) == TEXT("yes"));
        TEST_EXPECT(Copy->GetChild(TEXT("r"))->GetValueString() == TEXT("1") && Copy->GetChild(TEXT("q"))->GetCategory() == TEXT("input"));
    }

    TEST_END();
}
