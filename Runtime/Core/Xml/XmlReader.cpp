#include "Core/Xml/XmlReader.h"
#include "Core/Containers/Set.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Math/Math.h"
#include "Core/Templates/CString.h"
#include "Core/Templates/NumericLimits.h"
#include "Core/Xml/XmlCharacters.h"

#include <cstdarg>

static constexpr int32 GMaxErrorMessageLength = 256;

// What entities and attributes' defaults may expand to, so that a small document can't fill memory: this much, or this many times the
// document if that's more
static constexpr int64 GMinExpandedSizeLimit = 8 * 1024 * 1024;
static constexpr int64 GMaxExpansionRatio    = 100;

static constexpr int32 GMaxAttributesSearched = 16;

struct FPredefinedEntity
{
    const ANSICHAR* Name;
    ANSICHAR        Character;
};

static constexpr FPredefinedEntity GPredefinedEntities[] = { { "lt;", '<' }, { "gt;", '>' }, { "amp;", '&' }, { "apos;", '\'' }, { "quot;", '"' } };

// An attribute's types whose values are tokens, the ones another starts with after it
static constexpr const ANSICHAR* GTokenizedTypes[] = { "IDREFS", "IDREF", "ID", "ENTITIES", "ENTITY", "NMTOKENS", "NMTOKEN" };

static FORCEINLINE bool IsSpace(ANSICHAR Character)
{
    return (Character == ' ') || (Character == '\t') || (Character == '\n') || (Character == '\r');
}

// How many bytes the name character at Text takes, or 0 for any other character. Lenient, every byte past ASCII is one
static int32 GetNameCharacterLength(const ANSICHAR* Text, const ANSICHAR* End, bool bIsStart, bool bIsLenient)
{
    if (Text >= End)
    {
        return 0;
    }

    if (static_cast<uint8>(*Text) < 0x80)
    {
        return (bIsStart ? FXmlCharacters::IsNameStart(*Text) : FXmlCharacters::IsNameCharacter(*Text)) ? 1 : 0;
    }

    if (bIsLenient)
    {
        return 1;
    }

    int32        NumUnits  = 0;
    const uint32 CodePoint = FStringConversion::DecodeCodePoint(reinterpret_cast<const UTF8CHAR*>(Text), static_cast<int32>(End - Text), NumUnits);
    return (bIsStart ? FXmlCharacters::IsNameStart(CodePoint) : FXmlCharacters::IsNameCharacter(CodePoint)) ? NumUnits : 0;
}

// A digit's value in the base, or -1 for any other character
static FORCEINLINE int32 GetDigit(ANSICHAR Character, bool bIsHex)
{
    if (FXmlCharacters::IsDigit(Character))
    {
        return Character - '0';
    }

    if (bIsHex && (Character >= 'a') && (Character <= 'f'))
    {
        return (Character - 'a') + 10;
    }

    if (bIsHex && (Character >= 'A') && (Character <= 'F'))
    {
        return (Character - 'A') + 10;
    }

    return -1;
}

static bool IsPublicIdentifierCharacter(ANSICHAR Character)
{
    if (FXmlCharacters::IsLetter(Character) || FXmlCharacters::IsDigit(Character) || (Character == ' ') || (Character == '\n'))
    {
        return true;
    }

    for (const ANSICHAR Punctuation : { '-', '\'', '(', ')', '+', ',', '.', '/', ':', '=', '?', ';', '!', '*', '#', '@', '$', '_', '%' })
    {
        if (Character == Punctuation)
        {
            return true;
        }
    }

    return false;
}

static void AppendUTF8(FString& OutText, const ANSICHAR* Text, int32 Length)
{
    if constexpr (sizeof(CHAR_T) == sizeof(ANSICHAR))
    {
        OutText.Append(reinterpret_cast<const CHAR_T*>(Text), Length);
    }
    else
    {
        const TStringConversion<CHAR_T, ANSICHAR> Converted = StringCast<CHAR_T>(Text, Length);
        OutText.Append(Converted.Get(), Converted.Length());
    }
}

static FString ToString(FAnsiStringView Text)
{
    FString Result;
    AppendUTF8(Result, Text.Data(), Text.Length());
    return Result;
}

static void AppendCodePoint(FString& OutText, uint32 CodePoint)
{
    CHAR_T Encoded[FStringConversion::MaxCodeUnitsPerCodePoint];
    const int32 NumUnits = FStringConversion::EncodeCodePoint(CodePoint, Encoded);
    OutText.Append(Encoded, NumUnits);
}

// No spaces at a value's ends, and one between its tokens
static void CollapseSpaces(FString& Value)
{
    FString Collapsed;
    bool    bHasSpace = false;
    for (int32 Index = 0; Index < Value.Length(); ++Index)
    {
        if (Value[Index] == ' ')
        {
            bHasSpace = !Collapsed.IsEmpty();
            continue;
        }

        if (bHasSpace)
        {
            Collapsed.Append(' ');
            bHasSpace = false;
        }

        Collapsed.Append(Value[Index]);
    }

    Value = ::Move(Collapsed);
}

static bool IsNamespaceDeclaration(const FString& Name)
{
    return (Name == TEXT("xmlns")) || Name.StartsWith(TEXT("xmlns:"));
}

// What's before a name's colon, or nothing without one. Returns false for a name that isn't one or two names with a colon between them
static bool GetPrefix(const FString& Name, FString& OutPrefix)
{
    OutPrefix.Clear();
    for (int32 Index = 0; Index < Name.Length(); ++Index)
    {
        if (Name[Index] != ':')
        {
            continue;
        }

        if ((Index == 0) || !OutPrefix.IsEmpty() || (Index + 1 == Name.Length()))
        {
            return false;
        }

        int32        NumUnits = 0;
        const uint32 First    = FStringConversion::DecodeCodePoint(Name.Data() + Index + 1, Name.Length() - Index - 1, NumUnits);
        if (!FXmlCharacters::IsNameStart(First))
        {
            return false;
        }

        OutPrefix.Append(Name.Data(), Index);
    }

    return true;
}

int64 FXmlReader::GetMaxExpandedSize(int64 DocumentSize)
{
    const int64 StringLimit = static_cast<int64>(TNumericLimits<int32>::Max()) - 1 - DocumentSize;
    return Math::Min(Math::Max(GMinExpandedSizeLimit, DocumentSize * GMaxExpansionRatio), StringLimit);
}

FXmlReader::FXmlReader(EXmlParseFlags InFlags, int32 InMaxDepth)
    : Source()
    , Start(nullptr)
    , Current(nullptr)
    , End(nullptr)
    , Flags(InFlags)
    , MaxDepth(InMaxDepth)
    , OpenElements()
    , Inputs()
    , Entities()
    , GeneralEntities()
    , ParameterEntities()
    , ElementDeclarations()
    , ElementIndices()
    , Bindings()
    , NamespaceIndices()
    , AttributeIndices()
    , CountedTo(nullptr)
    , CountedLine(1)
    , ExpandedSize(0)
    , MaxExpandedSize(0)
    , bHasUnreadDeclarations(false)
    , bReadsDeclarations(true)
    , bIsStandalone(false)
    , Error()
    , bHasError(false)
{
}

FXmlReader::~FXmlReader() = default;

bool FXmlReader::Parse(const uint8* Data, uint64 Size, FXmlDocument& OutDocument, FXmlError* OutError)
{
    OpenElements.Clear();
    Inputs.Clear();
    Entities.Clear();
    GeneralEntities.Clear();
    ParameterEntities.Clear();
    ElementDeclarations.Clear();
    ElementIndices.Clear();
    Bindings.Clear();
    NamespaceIndices.Clear();
    AttributeIndices.Clear();

    ExpandedSize           = 0;
    bHasUnreadDeclarations = false;
    bReadsDeclarations     = true;
    bIsStandalone          = false;
    Error                  = FXmlError();
    bHasError              = false;

    FXmlDocument Document;
    Document.bKeepsNodes         = KeepsNodes();
    Document.bResolvesNamespaces = IsEnumFlagSet(Flags, EXmlParseFlags::Namespaces);

    bool bResult = Source.Decode(Data, Size, IsLenient(), Error);
    if (bResult)
    {
        const TArray<ANSICHAR>& Text = Source.GetText();

        Start           = Text.Data();
        Current         = Start;
        End             = Start + Text.Size();
        CountedTo       = Start;
        CountedLine     = 1;
        MaxExpandedSize = GetMaxExpandedSize(Text.Size());
        bResult         = ParseDocument(Document);

        Document.bIsStandalone = bIsStandalone;
    }

    if (bResult)
    {
        OutDocument = ::Move(Document);
    }
    else if (OutError)
    {
        *OutError = Error;
    }

    return bResult;
}

bool FXmlReader::ParseDocument(FXmlDocument& OutDocument)
{
    TArray<FXmlNode>* OutNodes = KeepsNodes() ? &OutDocument.Nodes : nullptr;
    if (StartsWith("<?xml") && (IsSpace(Peek(5)) || (Peek(5) == '?')) && !ParseDeclaration())
    {
        return false;
    }

    if (!ParseMisc(OutNodes))
    {
        return false;
    }

    if (StartsWith("<!DOCTYPE") && (!ParseDoctype(OutDocument) || !ParseMisc(OutNodes)))
    {
        return false;
    }

    if (!ParseStartTag(OutDocument))
    {
        return false;
    }

    while (!OpenElements.IsEmpty())
    {
        if (!ParseContent(OutDocument))
        {
            return false;
        }
    }

    if (!ParseMisc(OutNodes))
    {
        return false;
    }

    return IsAtEnd() || Fail(TEXT("expected nothing after the root element"));
}

bool FXmlReader::ParseDeclaration()
{
    const ANSICHAR* Opening = Current;
    Current += 5;

    // The encoding it gives has been found already, and pugixml reads no more of it
    if (IsLenient())
    {
        while (!IsAtEnd() && !StartsWith("?>"))
        {
            ++Current;
        }

        if (IsAtEnd())
        {
            return FailAt(Opening, TEXT("the XML declaration isn't closed"));
        }

        Current += 2;
        return true;
    }

    SkipSpace();
    if (!StartsWith("version"))
    {
        return Fail(TEXT("expected the XML declaration's version"));
    }

    FAnsiStringView Version;
    if (!ParsePseudoAttribute("version", Version))
    {
        return false;
    }

    // A later 1.x is read as 1.0, as the fifth edition has it
    bool bIsReadable = (Version.Length() > 2) && (Version[0] == '1') && (Version[1] == '.');
    for (int32 Index = 2; Index < Version.Length(); ++Index)
    {
        bIsReadable = bIsReadable && FXmlCharacters::IsDigit(Version[Index]);
    }

    if (!bIsReadable)
    {
        return FailAt(Version.Data(), TEXT("the document is in XML '%s', and only 1.0 is read"), *ToString(Version));
    }

    bool bHasSpace = SkipSpace();
    if (bHasSpace && StartsWith("encoding"))
    {
        FAnsiStringView Name;
        if (!ParsePseudoAttribute("encoding", Name))
        {
            return false;
        }

        if (!Source.IsEncodingName(Name))
        {
            return FailAt(Name.Data(), TEXT("the document says it's in '%s', and it's in %s"), *ToString(Name), Source.GetEncodingName());
        }

        bHasSpace = SkipSpace();
    }

    if (bHasSpace && StartsWith("standalone"))
    {
        FAnsiStringView Value;
        if (!ParsePseudoAttribute("standalone", Value))
        {
            return false;
        }

        bIsStandalone = Value.Equals("yes", 3);
        if (!bIsStandalone && !Value.Equals("no", 2))
        {
            return FailAt(Value.Data(), TEXT("expected yes or no for standalone"));
        }

        SkipSpace();
    }

    if (!StartsWith("?>"))
    {
        return Fail(TEXT("expected the end of the XML declaration"));
    }

    Current += 2;
    return true;
}

bool FXmlReader::ParsePseudoAttribute(const ANSICHAR* Name, FAnsiStringView& OutValue)
{
    Current += TCString<ANSICHAR>::Strlen(Name);
    SkipSpace();
    if (Peek() != '=')
    {
        return Fail(TEXT("expected = after an attribute's name"));
    }

    ++Current;
    SkipSpace();
    return ReadLiteral(OutValue);
}

bool FXmlReader::ParseMisc(TArray<FXmlNode>* OutNodes)
{
    for (;;)
    {
        SkipSpace();
        if (StartsWith("<!--"))
        {
            if (!ParseComment(OutNodes))
            {
                return false;
            }
        }
        else if (StartsWith("<?"))
        {
            if (!ParseProcessingInstruction(OutNodes))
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

bool FXmlReader::ParseComment(TArray<FXmlNode>* OutNodes)
{
    const ANSICHAR* Opening = Current;
    Current += 4;

    while (!IsAtEnd() && !StartsWith("-->"))
    {
        if (!IsLenient() && StartsWith("--"))
        {
            return Fail(TEXT("a comment holds --"));
        }

        ++Current;
    }

    if (IsAtEnd())
    {
        return FailAt(Opening, TEXT("a comment isn't closed"));
    }

    if (OutNodes)
    {
        FXmlNode& Node = OutNodes->Emplace();
        Node.Type      = EXmlNodeType::Comment;
        AppendUTF8(Node.Text, Opening + 4, static_cast<int32>(Current - Opening) - 4);
    }

    Current += 3;
    return true;
}

bool FXmlReader::ParseProcessingInstruction(TArray<FXmlNode>* OutNodes)
{
    const ANSICHAR* Opening = Current;
    Current += 2;

    FAnsiStringView Target;
    if (IsLenient())
    {
        while (!IsAtEnd() && !IsSpace(*Current) && !StartsWith("?>"))
        {
            ++Current;
        }

        Target = FAnsiStringView(Opening + 2, static_cast<int32>(Current - Opening) - 2);
    }
    else
    {
        if (!ReadName(Target) || !RequireNoColon(Target))
        {
            return false;
        }

        if (Target.Equals("xml", 3, EStringCaseType::NoCase))
        {
            return FailAt(Opening, TEXT("an XML declaration isn't at the start of the document"));
        }

        if (!IsAtEnd() && !StartsWith("?>") && !IsSpace(*Current))
        {
            return Fail(TEXT("expected a space after a processing instruction's target"));
        }
    }

    SkipSpace();

    const ANSICHAR* RunStart = Current;
    while (!IsAtEnd() && !StartsWith("?>"))
    {
        ++Current;
    }

    if (IsAtEnd())
    {
        return FailAt(Opening, TEXT("a processing instruction isn't closed"));
    }

    if (OutNodes)
    {
        FXmlNode& Node = OutNodes->Emplace();
        Node.Type      = EXmlNodeType::ProcessingInstruction;
        AppendUTF8(Node.Name, Target.Data(), Target.Length());
        AppendUTF8(Node.Text, RunStart, static_cast<int32>(Current - RunStart));
    }

    Current += 2;
    return true;
}

// The innermost open element's text up to the next markup or reference, and that
bool FXmlReader::ParseContent(FXmlDocument& OutDocument)
{
    const FOpenElement Open           = OpenElements.Last();
    FXmlElement&       Element        = OutDocument.Elements[Open.Index];
    TArray<FXmlNode>*  OutNodes       = KeepsNodes() ? &Element.Nodes : nullptr;
    const int32        PreviousLength = Element.Text.Length();

    const ANSICHAR* RunStart = Current;
    while (!IsAtEnd() && (*Current != '<') && (*Current != '&') && ((*Current != ']') || IsLenient() || !StartsWith("]]>")))
    {
        ++Current;
    }

    AppendUTF8(Element.Text, RunStart, static_cast<int32>(Current - RunStart));
    if (!IsAtEnd() && (*Current == '&'))
    {
        const bool bResult = ParseReference(Element.Text, false);
        KeepText(Element, PreviousLength);
        return bResult;
    }

    KeepText(Element, PreviousLength);
    if (IsAtEnd())
    {
        if (Inputs.IsEmpty() || (OpenElements.Size() > Inputs.Last().NumOpenElements))
        {
            return Fail(TEXT("the element '%s' isn't closed"), *ToString(Open.Name));
        }

        LeaveEntity();
        return true;
    }

    if (*Current == ']')
    {
        return Fail(TEXT("character data holds ]]>"));
    }

    if (StartsWith("</"))
    {
        return ParseEndTag();
    }

    if (StartsWith("<!--"))
    {
        return ParseComment(OutNodes);
    }

    if (StartsWith("<![CDATA["))
    {
        return ParseCDATA(Element);
    }

    if (StartsWith("<?"))
    {
        return ParseProcessingInstruction(OutNodes);
    }

    return ParseStartTag(OutDocument);
}

bool FXmlReader::ParseCDATA(FXmlElement& OutElement)
{
    const ANSICHAR* Opening = Current;
    Current += 9;

    const ANSICHAR* RunStart = Current;
    while (!IsAtEnd() && !StartsWith("]]>"))
    {
        ++Current;
    }

    if (IsAtEnd())
    {
        return FailAt(Opening, TEXT("a CDATA section isn't closed"));
    }

    const int32 Length = static_cast<int32>(Current - RunStart);
    AppendUTF8(OutElement.Text, RunStart, Length);

    if (KeepsNodes())
    {
        FXmlNode& Node = OutElement.Nodes.Emplace();
        Node.Type      = EXmlNodeType::CDATA;
        AppendUTF8(Node.Text, RunStart, Length);
    }

    Current += 3;
    return true;
}

bool FXmlReader::ParseStartTag(FXmlDocument& OutDocument)
{
    const ANSICHAR* Opening = Current;
    if (Peek() != '<')
    {
        return Fail(TEXT("expected an element"));
    }

    ++Current;

    FAnsiStringView Name;
    if (!IsAtName() || !ReadName(Name))
    {
        return FailAt(Opening, TEXT("expected an element"));
    }

    if (OpenElements.Size() >= MaxDepth)
    {
        return FailAt(Opening, TEXT("elements are nested more than %d deep"), MaxDepth);
    }

    const int32 Index       = OutDocument.Elements.Size();
    const int32 Parent      = OpenElements.IsEmpty() ? -1 : OpenElements.Last().Index;
    const int32 NumBindings = Bindings.Size();

    FXmlElement& Element = OutDocument.Elements.Emplace();
    AppendUTF8(Element.Name, Name.Data(), Name.Length());
    Element.Parent = Parent;
    Element.Line   = GetLineAt(Opening);

    if (Parent >= 0)
    {
        OutDocument.Elements[Parent].Children.Add(Index);
    }

    if (KeepsNodes())
    {
        FXmlNode& Node = (Parent >= 0) ? OutDocument.Elements[Parent].Nodes.Emplace() : OutDocument.Nodes.Emplace();
        Node.Type      = EXmlNodeType::Element;
        Node.Element   = Index;
    }

    bool bIsClosed = false;
    bool bIsEmpty  = false;
    while (!bIsClosed)
    {
        const bool bHasSpace = SkipSpace();
        if (StartsWith("/>"))
        {
            Current  += 2;
            bIsClosed = true;
            bIsEmpty  = true;
        }
        else if (Peek() == '>')
        {
            ++Current;
            bIsClosed = true;
        }
        else if (!bHasSpace || !IsAtName())
        {
            return Fail(TEXT("expected an attribute or the end of a tag"));
        }
        else if (!ParseAttribute(Element))
        {
            return false;
        }
    }

    // What's wrong with the whole tag is reported where it starts
    const ANSICHAR* AfterTag = Current;
    Current = Opening;
    if (!ApplyDeclaration(Element) || (IsEnumFlagSet(Flags, EXmlParseFlags::Namespaces) && !ResolveNamespaces(OutDocument, Element)))
    {
        return false;
    }

    Current = AfterTag;
    if (bIsEmpty)
    {
        Bindings.Resize(NumBindings);
    }
    else
    {
        OpenElements.Add({ Index, Name, NumBindings });
    }

    return true;
}

bool FXmlReader::ParseEndTag()
{
    const ANSICHAR* Opening = Current;
    if (!Inputs.IsEmpty() && (OpenElements.Size() <= Inputs.Last().NumOpenElements))
    {
        return Fail(TEXT("an end tag closes an element opened before the entity it's in"));
    }

    Current += 2;

    const FOpenElement Expected = OpenElements.Last();

    FAnsiStringView Name;
    if (!IsAtName() || !ReadName(Name) || !Name.Equals(Expected.Name))
    {
        return FailAt(Opening, TEXT("expected the end tag of '%s'"), *ToString(Expected.Name));
    }

    SkipSpace();
    if (Peek() != '>')
    {
        return Fail(TEXT("an end tag isn't closed"));
    }

    ++Current;
    Bindings.Resize(Expected.NumBindings);
    OpenElements.Pop();
    return true;
}

bool FXmlReader::ParseAttribute(FXmlElement& OutElement)
{
    const ANSICHAR* NameStart = Current;

    FAnsiStringView Name;
    if (!ReadName(Name))
    {
        return false;
    }

    FXmlAttribute Attribute;
    AppendUTF8(Attribute.Name, Name.Data(), Name.Length());
    if (!IsLenient() && (FindAttribute(OutElement, Attribute.Name) >= 0))
    {
        return FailAt(NameStart, TEXT("an attribute is given twice"));
    }

    SkipSpace();
    if (Peek() != '=')
    {
        return Fail(TEXT("expected = after an attribute's name"));
    }

    ++Current;
    SkipSpace();
    if (!ParseAttributeValue(Attribute.Value))
    {
        return false;
    }

    OutElement.Attributes.Add(::Move(Attribute));
    return true;
}

// Its value's whitespace characters become spaces, but not the ones character references stand for
bool FXmlReader::ParseAttributeValue(FString& OutValue)
{
    const ANSICHAR  Quote   = Peek();
    const ANSICHAR* Opening = Current;
    if ((Quote != '"') && (Quote != '\''))
    {
        return Fail(TEXT("expected a quoted attribute value"));
    }

    const int32 NumInputs = Inputs.Size();
    ++Current;
    for (;;)
    {
        // A quote inside an entity's text is part of the value
        const bool      bIsInEntity = Inputs.Size() > NumInputs;
        const ANSICHAR* RunStart    = Current;
        while (!IsAtEnd() && ((*Current != Quote) || bIsInEntity) && (*Current != '<') && (*Current != '&') && (!IsSpace(*Current) || (*Current == ' ')))
        {
            ++Current;
        }

        AppendUTF8(OutValue, RunStart, static_cast<int32>(Current - RunStart));
        if (IsAtEnd())
        {
            if (!bIsInEntity)
            {
                return FailAt(Opening, TEXT("an attribute value isn't closed"));
            }

            LeaveEntity();
        }
        else if (*Current == '&')
        {
            if (!ParseReference(OutValue, true))
            {
                return false;
            }
        }
        else if (*Current == '<')
        {
            if (!IsLenient())
            {
                return Fail(TEXT("an attribute value holds <"));
            }

            OutValue.Append('<');
            ++Current;
        }
        else if (IsSpace(*Current))
        {
            OutValue.Append(' ');
            ++Current;
        }
        else
        {
            ++Current;
            return true;
        }
    }
}

bool FXmlReader::ParseReference(FString& OutText, bool bIsInAttribute)
{
    if (IsLenient())
    {
        ParseLenientReference(OutText);
        return true;
    }

    const ANSICHAR* Opening = Current;
    if (Peek(1) == '#')
    {
        uint32 CodePoint = 0;
        if (!ParseCharacterReference(CodePoint))
        {
            return false;
        }

        AppendCodePoint(OutText, CodePoint);
        return true;
    }

    ++Current;

    FAnsiStringView Name;
    if (!IsAtName() || !ReadName(Name) || (Peek() != ';'))
    {
        return FailAt(Opening, TEXT("an entity reference isn't closed with ;"));
    }

    ++Current;
    for (const FPredefinedEntity& Entity : GPredefinedEntities)
    {
        if (Name.Equals(Entity.Name, TCString<ANSICHAR>::Strlen(Entity.Name) - 1))
        {
            OutText.Append(static_cast<CHAR_T>(Entity.Character));
            return true;
        }
    }

    const FString EntityName = ToString(Name);
    const int32*  Index      = GeneralEntities.Find(EntityName);
    if (!Index)
    {
        const CHAR_T* Reason = bHasUnreadDeclarations ? TEXT(", or only outside it, which isn't read") : TEXT("");
        return FailAt(Opening, TEXT("the document doesn't declare the entity &%s;%s"), *EntityName, Reason);
    }

    // A standalone document says it can be read without its parameter entities
    const FEntity& Entity         = Entities[*Index];
    const bool     bIsInParameter = !Inputs.IsEmpty() && Entities[Inputs[0].Entity].bIsParameter;
    if (bIsStandalone && Entity.bIsDeclaredInAnother && !bIsInParameter)
    {
        return FailAt(Opening, TEXT("the entity &%s; is declared in a parameter entity, and the document says it's standalone"), *EntityName);
    }

    if (Entity.bIsUnparsed)
    {
        return FailAt(Opening, TEXT("the entity &%s; isn't XML, so it can't be referred to"), *EntityName);
    }

    if (Entity.bIsExternal)
    {
        const CHAR_T* Reason = bIsInAttribute ? TEXT("which an attribute's value can't be") : TEXT("which isn't read");
        return FailAt(Opening, TEXT("the entity &%s; is outside the document, %s"), *EntityName, Reason);
    }

    return EnterEntity(*Index, Opening);
}

bool FXmlReader::ParseCharacterReference(uint32& OutCodePoint)
{
    const ANSICHAR* Opening = Current;
    Current += 2;

    const bool bIsHex = Peek() == 'x';
    Current += bIsHex ? 1 : 0;

    OutCodePoint    = 0;
    int32 NumDigits = 0;
    for (; GetDigit(Peek(), bIsHex) >= 0; ++Current, ++NumDigits)
    {
        // Past the last character it stays past it, so that no number of digits brings it round to one again
        OutCodePoint = Math::Min<uint32>((OutCodePoint * (bIsHex ? 16u : 10u)) + static_cast<uint32>(GetDigit(Peek(), bIsHex)), 0x110000u);
    }

    if ((NumDigits == 0) || (Peek() != ';'))
    {
        return FailAt(Opening, TEXT("a character reference has a character that isn't a digit"));
    }

    if (!FXmlCharacters::IsAllowed(OutCodePoint))
    {
        return FailAt(Opening, TEXT("a character reference isn't a character XML allows"));
    }

    ++Current;
    return true;
}

void FXmlReader::ParseLenientReference(FString& OutText)
{
    const ANSICHAR* Opening = Current;
    ++Current;

    if (Peek() == '#')
    {
        const bool bIsHex = Peek(1) == 'x';
        Current += bIsHex ? 2 : 1;

        const ANSICHAR* Digits    = Current;
        uint32          CodePoint = 0;
        for (; GetDigit(Peek(), bIsHex) >= 0; ++Current)
        {
            CodePoint = (CodePoint * (bIsHex ? 16u : 10u)) + static_cast<uint32>(GetDigit(Peek(), bIsHex));
        }

        if ((Peek() == ';') && (Current > Digits) && (CodePoint > 0) && (CodePoint <= 0x10FFFF))
        {
            ++Current;
            AppendCodePoint(OutText, CodePoint);
            return;
        }
    }
    else
    {
        for (const FPredefinedEntity& Entity : GPredefinedEntities)
        {
            if (StartsWith(Entity.Name))
            {
                Current += TCString<ANSICHAR>::Strlen(Entity.Name);
                OutText.Append(static_cast<CHAR_T>(Entity.Character));
                return;
            }
        }
    }

    Current = Opening + 1;
    OutText.Append('&');
}

bool FXmlReader::ParseDoctype(FXmlDocument& OutDocument)
{
    if (IsLenient())
    {
        return SkipDoctype();
    }

    const ANSICHAR* Opening = Current;
    Current += 9;

    FAnsiStringView Name;
    if (!RequireSpace() || !ReadName(Name))
    {
        return false;
    }

    const ANSICHAR* AfterName = Current;
    if (SkipSpace() && (StartsWith("SYSTEM") || StartsWith("PUBLIC")))
    {
        if (!ParseExternalIdentifier(false))
        {
            return false;
        }

        // Its own declarations come before the ones it names, so they all count
        bHasUnreadDeclarations = true;
        SkipSpace();
    }

    if (Peek() == '[')
    {
        ++Current;
        if (!ParseInternalSubset(Opening))
        {
            return false;
        }
    }

    if (!RequireEnd(TEXT("the DOCTYPE")))
    {
        return false;
    }

    if (KeepsNodes())
    {
        FXmlNode& Node = OutDocument.Nodes.Emplace();
        Node.Type      = EXmlNodeType::Doctype;
        AppendUTF8(Node.Name, Name.Data(), Name.Length());
        AppendUTF8(Node.Text, AfterName, static_cast<int32>(Current - AfterName) - 1);
        Node.Text = Node.Text.Trim();
    }

    return true;
}

// Its declarations, and the ones in the text of the parameter entities it refers to between them
bool FXmlReader::ParseInternalSubset(const ANSICHAR* Doctype)
{
    for (;;)
    {
        SkipSpace();

        bool bResult = true;
        if (IsAtEnd())
        {
            if (Inputs.IsEmpty())
            {
                return FailAt(Doctype, TEXT("the DOCTYPE isn't closed"));
            }

            LeaveEntity();
        }
        else if ((*Current == ']') && Inputs.IsEmpty())
        {
            ++Current;
            return true;
        }
        else if (*Current == '%')
        {
            bResult = ParseParameterReference();
        }
        else if (StartsWith("<!--"))
        {
            bResult = ParseComment(nullptr);
        }
        else if (StartsWith("<?"))
        {
            bResult = ParseProcessingInstruction(nullptr);
        }
        else if (StartsWith("<!ELEMENT"))
        {
            bResult = ParseElementDeclaration();
        }
        else if (StartsWith("<!ATTLIST"))
        {
            bResult = ParseAttributeListDeclaration();
        }
        else if (StartsWith("<!ENTITY"))
        {
            bResult = ParseEntityDeclaration();
        }
        else if (StartsWith("<!NOTATION"))
        {
            bResult = ParseNotationDeclaration();
        }
        else
        {
            bResult = Fail(TEXT("expected a declaration in the DOCTYPE"));
        }

        if (!bResult)
        {
            return false;
        }
    }
}

bool FXmlReader::ParseParameterReference()
{
    const ANSICHAR* Opening = Current;
    ++Current;

    FAnsiStringView Name;
    if (!IsAtName() || !ReadName(Name) || (Peek() != ';'))
    {
        return FailAt(Opening, TEXT("a parameter entity reference isn't closed with ;"));
    }

    ++Current;

    // One that isn't in the document, or isn't declared where it's read, may have declared anything the next ones do
    const int32* Index = ParameterEntities.Find(ToString(Name));
    if (!Index || Entities[*Index].bIsExternal)
    {
        bHasUnreadDeclarations = true;
        bReadsDeclarations     = bReadsDeclarations && bIsStandalone;
        return true;
    }

    return EnterEntity(*Index, Opening);
}

bool FXmlReader::ParseElementDeclaration()
{
    Current += 9;

    FAnsiStringView Name;
    if (!RequireSpace() || !ReadName(Name) || !RequireSpace())
    {
        return false;
    }

    if (StartsWith("EMPTY"))
    {
        Current += 5;
    }
    else if (StartsWith("ANY"))
    {
        Current += 3;
    }
    else if (!ParseContentModel())
    {
        return false;
    }

    return RequireEnd(TEXT("an element's declaration"));
}

// Groups of names and groups in parentheses, separated by commas or bars but not by both, and each once or as its suffix has it
bool FXmlReader::ParseContentModel()
{
    const auto SkipOccurrence = [this]()
    {
        Current += ((Peek() == '?') || (Peek() == '*') || (Peek() == '+')) ? 1 : 0;
    };

    if (Peek() != '(')
    {
        return Fail(TEXT("expected what an element's declaration allows in it"));
    }

    ++Current;
    SkipSpace();
    if (StartsWith("#PCDATA"))
    {
        Current += 7;

        bool bHasNames = false;
        for (SkipSpace(); Peek() == '|'; SkipSpace())
        {
            ++Current;
            SkipSpace();
            bHasNames = true;

            FAnsiStringView Name;
            if (!ReadName(Name))
            {
                return false;
            }
        }

        if ((Peek() != ')') || (bHasNames && (Peek(1) != '*')))
        {
            return Fail(TEXT("expected the end of a group with #PCDATA"));
        }

        Current += (Peek(1) == '*') ? 2 : 1;
        return true;
    }

    // The separator of each open group, 0 until it has one
    TArray<ANSICHAR> Separators;
    Separators.Add('\0');
    for (;;)
    {
        SkipSpace();
        if (Peek() == '(')
        {
            ++Current;
            Separators.Add('\0');
            continue;
        }

        FAnsiStringView Name;
        if (!ReadName(Name))
        {
            return false;
        }

        SkipOccurrence();
        for (SkipSpace(); Peek() == ')'; SkipSpace())
        {
            ++Current;
            SkipOccurrence();
            Separators.Pop();
            if (Separators.IsEmpty())
            {
                return true;
            }
        }

        const ANSICHAR Separator = Peek();
        if (((Separator != ',') && (Separator != '|')) || ((Separators.Last() != '\0') && (Separators.Last() != Separator)))
        {
            return Fail(TEXT("expected the next name of a group or its end"));
        }

        Separators.Last() = Separator;
        ++Current;
    }
}

bool FXmlReader::ParseAttributeListDeclaration()
{
    Current += 9;

    FAnsiStringView ElementName;
    if (!RequireSpace() || !ReadName(ElementName))
    {
        return false;
    }

    int32 Element = -1;
    for (;;)
    {
        const bool bHasSpace = SkipSpace();
        if (Peek() == '>')
        {
            ++Current;
            return true;
        }

        if (!bHasSpace)
        {
            return Fail(TEXT("expected a space or the end of an attribute's declaration"));
        }

        FAttributeDeclaration Declaration;
        FAnsiStringView       Name;
        if (!ReadName(Name) || !RequireSpace() || !ParseAttributeType(Declaration.bIsTokenized) || !RequireSpace())
        {
            return false;
        }

        if (StartsWith("#REQUIRED"))
        {
            Current += 9;
        }
        else if (StartsWith("#IMPLIED"))
        {
            Current += 8;
        }
        else
        {
            if (StartsWith("#FIXED"))
            {
                Current += 6;
                if (!RequireSpace())
                {
                    return false;
                }
            }

            // Where declarations don't count, one it refers to may be missing
            FAnsiStringView Unread;
            if (bReadsDeclarations ? !ParseAttributeValue(Declaration.Default) : !ReadLiteral(Unread))
            {
                return false;
            }

            Declaration.bHasDefault = true;
        }

        if (!bReadsDeclarations)
        {
            continue;
        }

        if (Element < 0)
        {
            const FString Key   = ToString(ElementName);
            const int32*  Index = ElementIndices.Find(Key);

            Element = Index ? *Index : ElementDeclarations.Size();
            if (!Index)
            {
                ElementIndices.Add(Key, Element);
                ElementDeclarations.Emplace();
            }
        }

        // The first of an attribute's declarations is the one that counts
        FElementDeclaration& Declarations = ElementDeclarations[Element];
        AppendUTF8(Declaration.Name, Name.Data(), Name.Length());
        if (Declarations.Indices.Contains(Declaration.Name))
        {
            continue;
        }

        if (Declaration.bIsTokenized)
        {
            CollapseSpaces(Declaration.Default);
        }

        const int32 Index = Declarations.Attributes.Size();
        Declarations.Indices.Add(Declaration.Name, Index);
        if (Declaration.bHasDefault)
        {
            Declarations.Defaults.Add(Index);
        }

        Declarations.Attributes.Add(::Move(Declaration));
    }
}

bool FXmlReader::ParseAttributeType(bool& bOutIsTokenized)
{
    bOutIsTokenized = !StartsWith("CDATA");
    if (!bOutIsTokenized)
    {
        Current += 5;
        return true;
    }

    if (Peek() == '(')
    {
        return ParseEnumeration(false);
    }

    if (StartsWith("NOTATION"))
    {
        Current += 8;
        return RequireSpace() && ParseEnumeration(true);
    }

    for (const ANSICHAR* Type : GTokenizedTypes)
    {
        if (StartsWith(Type))
        {
            Current += TCString<ANSICHAR>::Strlen(Type);
            return true;
        }
    }

    return Fail(TEXT("expected an attribute's type"));
}

bool FXmlReader::ParseEnumeration(bool bIsNotation)
{
    if (Peek() != '(')
    {
        return Fail(TEXT("expected a list in parentheses"));
    }

    do
    {
        ++Current;
        SkipSpace();

        FAnsiStringView Value;
        if (bIsNotation ? !ReadName(Value) : !ReadNameToken(Value))
        {
            return false;
        }

        SkipSpace();
    }
    while (Peek() == '|');

    if (Peek() != ')')
    {
        return Fail(TEXT("expected the next of a list or its end"));
    }

    ++Current;
    return true;
}

bool FXmlReader::ParseEntityDeclaration()
{
    Current += 8;
    if (!RequireSpace())
    {
        return false;
    }

    const bool bIsParameter = Peek() == '%';
    if (bIsParameter)
    {
        ++Current;
        if (!RequireSpace())
        {
            return false;
        }
    }

    FAnsiStringView Name;
    if (!ReadName(Name) || !RequireNoColon(Name) || !RequireSpace())
    {
        return false;
    }

    FEntity Entity;
    if ((Peek() == '"') || (Peek() == '\''))
    {
        if (!ParseEntityValue(Entity.Text))
        {
            return false;
        }
    }
    else
    {
        if (!ParseExternalIdentifier(false))
        {
            return false;
        }

        Entity.bIsExternal   = true;
        const bool bHasSpace = SkipSpace();
        if (!bIsParameter && bHasSpace && StartsWith("NDATA"))
        {
            Current += 5;
            Entity.bIsUnparsed = true;

            FAnsiStringView Notation;
            if (!RequireSpace() || !ReadName(Notation))
            {
                return false;
            }
        }
    }

    if (!RequireEnd(TEXT("an entity's declaration")))
    {
        return false;
    }

    Entity.bIsParameter         = bIsParameter;
    Entity.bIsDeclaredInAnother = !Inputs.IsEmpty();
    AppendUTF8(Entity.Name, Name.Data(), Name.Length());

    // The first of an entity's declarations is the one that counts
    TMap<FString, int32>& Indices = bIsParameter ? ParameterEntities : GeneralEntities;
    if (bReadsDeclarations && !Indices.Contains(Entity.Name))
    {
        Indices.Add(Entity.Name, Entities.Size());
        Entities.Add(::Move(Entity));
    }

    return true;
}

// Character references are read here and entity references where the entity is, so &#38;lt; is &lt; there
bool FXmlReader::ParseEntityValue(TArray<ANSICHAR>& OutText)
{
    const ANSICHAR  Quote   = Peek();
    const ANSICHAR* Opening = Current;
    ++Current;

    while (!IsAtEnd() && (*Current != Quote))
    {
        if (*Current == '%')
        {
            return Fail(TEXT("a parameter entity can only be referred to between declarations"));
        }

        const ANSICHAR* RunStart = Current;
        if ((*Current == '&') && (Peek(1) == '#'))
        {
            uint32 CodePoint = 0;
            if (!ParseCharacterReference(CodePoint))
            {
                return false;
            }

            UTF8CHAR    Encoded[FStringConversion::MaxCodeUnitsPerCodePoint];
            const int32 NumUnits = FStringConversion::EncodeCodePoint(CodePoint, Encoded);
            OutText.Append(reinterpret_cast<const ANSICHAR*>(Encoded), NumUnits);
            continue;
        }

        if (*Current == '&')
        {
            ++Current;

            FAnsiStringView Name;
            if (!IsAtName() || !ReadName(Name) || (Peek() != ';'))
            {
                return FailAt(RunStart, TEXT("an entity reference isn't closed with ;"));
            }
        }

        ++Current;
        OutText.Append(RunStart, static_cast<int32>(Current - RunStart));
    }

    if (IsAtEnd())
    {
        return FailAt(Opening, TEXT("an entity's value isn't closed"));
    }

    ++Current;
    return true;
}

bool FXmlReader::ParseNotationDeclaration()
{
    Current += 10;

    FAnsiStringView Name;
    if (!RequireSpace() || !ReadName(Name) || !RequireNoColon(Name) || !RequireSpace())
    {
        return false;
    }

    return ParseExternalIdentifier(true) && RequireEnd(TEXT("a notation's declaration"));
}

// SYSTEM and where it is, or PUBLIC, its public identifier and where it is, which a notation can leave out
bool FXmlReader::ParseExternalIdentifier(bool bIsNotation)
{
    const bool bIsPublic = StartsWith("PUBLIC");
    if (!bIsPublic && !StartsWith("SYSTEM"))
    {
        return Fail(TEXT("expected SYSTEM or PUBLIC"));
    }

    Current += 6;

    FAnsiStringView Literal;
    if (!RequireSpace() || !ReadLiteral(Literal))
    {
        return false;
    }

    if (!bIsPublic)
    {
        return true;
    }

    for (int32 Index = 0; Index < Literal.Length(); ++Index)
    {
        if (!IsPublicIdentifierCharacter(Literal[Index]))
        {
            return FailAt(Literal.Data() + Index, TEXT("a public identifier holds a character it can't"));
        }
    }

    const ANSICHAR* AfterLiteral = Current;
    const bool      bHasSpace    = SkipSpace();
    if (bIsNotation && (Peek() != '"') && (Peek() != '\''))
    {
        Current = AfterLiteral;
        return true;
    }

    return bHasSpace ? ReadLiteral(Literal) : Fail(TEXT("expected a space"));
}

bool FXmlReader::SkipDoctype()
{
    const ANSICHAR* Opening = Current;
    Current += 9;

    ANSICHAR Quote = 0;
    int32    Depth = 0;
    while (!IsAtEnd())
    {
        const ANSICHAR Character = *Current;
        if (Quote != 0)
        {
            Quote = (Character == Quote) ? static_cast<ANSICHAR>(0) : Quote;
        }
        else if (StartsWith("<!--"))
        {
            if (!ParseComment(nullptr))
            {
                return false;
            }

            continue;
        }
        else if (StartsWith("<?"))
        {
            if (!ParseProcessingInstruction(nullptr))
            {
                return false;
            }

            continue;
        }
        else if ((Character == '"') || (Character == '\''))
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
        else if ((Character == '>') && (Depth <= 0))
        {
            ++Current;
            return true;
        }

        ++Current;
    }

    return FailAt(Opening, TEXT("the DOCTYPE isn't closed"));
}

bool FXmlReader::ApplyDeclaration(FXmlElement& OutElement)
{
    const int32* Index = ElementIndices.Find(OutElement.Name);
    if (!Index)
    {
        return true;
    }

    const FElementDeclaration& Declaration = ElementDeclarations[*Index];
    for (FXmlAttribute& Attribute : OutElement.Attributes)
    {
        const int32* Declared = Declaration.Indices.Find(Attribute.Name);
        if (Declared && Declaration.Attributes[*Declared].bIsTokenized)
        {
            CollapseSpaces(Attribute.Value);
        }
    }

    for (const int32 Default : Declaration.Defaults)
    {
        const FAttributeDeclaration& Declared = Declaration.Attributes[Default];
        if (FindAttribute(OutElement, Declared.Name) >= 0)
        {
            continue;
        }

        if (!Expand(Declared.Name.Length() + Declared.Default.Length()))
        {
            return false;
        }

        FXmlAttribute& Attribute = OutElement.Attributes.Emplace();
        Attribute.Name           = Declared.Name;
        Attribute.Value          = Declared.Default;
        Attribute.bIsDefault     = true;
    }

    return true;
}

bool FXmlReader::ResolveNamespaces(FXmlDocument& OutDocument, FXmlElement& OutElement)
{
    // A tag's own declarations count for its name and all its attributes, wherever they are among them
    for (FXmlAttribute& Attribute : OutElement.Attributes)
    {
        if (IsNamespaceDeclaration(Attribute.Name) && !BindNamespace(OutDocument, Attribute))
        {
            return false;
        }
    }

    if (!ResolvePrefix(OutDocument, OutElement.Name, false, OutElement.Namespace))
    {
        return false;
    }

    int32 NumPrefixed = 0;
    for (FXmlAttribute& Attribute : OutElement.Attributes)
    {
        if (!IsNamespaceDeclaration(Attribute.Name))
        {
            if (!ResolvePrefix(OutDocument, Attribute.Name, true, Attribute.Namespace))
            {
                return false;
            }

            NumPrefixed += (Attribute.Namespace >= 0) ? 1 : 0;
        }
    }

    if (NumPrefixed < 2)
    {
        return true;
    }

    // Two prefixes of one namespace can give the same attribute twice
    TSet<FString> Names;
    for (const FXmlAttribute& Attribute : OutElement.Attributes)
    {
        if ((Attribute.Namespace < 0) || IsNamespaceDeclaration(Attribute.Name))
        {
            continue;
        }

        const FStringView LocalName = FXmlDocument::GetLocalName(Attribute.Name);
        FString           Name      = FString::Printf(TEXT("%d:"), Attribute.Namespace);
        Name.Append(LocalName.Data(), LocalName.Length());
        if (Names.Contains(Name))
        {
            return Fail(TEXT("an attribute is given twice, as '%s' and by another prefix of its namespace"), *Attribute.Name);
        }

        Names.Add(::Move(Name));
    }

    return true;
}

bool FXmlReader::ResolvePrefix(FXmlDocument& OutDocument, const FString& Name, bool bIsAttribute, int32& OutNamespace)
{
    FString Prefix;
    if (!GetPrefix(Name, Prefix))
    {
        return Fail(TEXT("'%s' isn't a name with a prefix"), *Name);
    }

    if (Prefix == TEXT("xml"))
    {
        OutNamespace = AddNamespace(OutDocument, FXmlDocument::XmlNamespace);
        return true;
    }

    OutNamespace = -1;
    if (bIsAttribute && Prefix.IsEmpty())
    {
        return true;
    }

    for (int32 Index = Bindings.Size() - 1; Index >= 0; --Index)
    {
        if (Bindings[Index].Prefix == Prefix)
        {
            OutNamespace = Bindings[Index].Namespace;
            return true;
        }
    }

    return Prefix.IsEmpty() || Fail(TEXT("the prefix of '%s' isn't declared"), *Name);
}

bool FXmlReader::BindNamespace(FXmlDocument& OutDocument, FXmlAttribute& OutAttribute)
{
    FString Declaration;
    if (!GetPrefix(OutAttribute.Name, Declaration))
    {
        return Fail(TEXT("'%s' isn't a name with a prefix"), *OutAttribute.Name);
    }

    // xmlns:a declares the prefix a, and xmlns the namespace of names without one
    FNamespaceBinding Binding;
    if (!Declaration.IsEmpty())
    {
        const FStringView Prefix = FXmlDocument::GetLocalName(OutAttribute.Name);
        Binding.Prefix.Append(Prefix.Data(), Prefix.Length());
    }

    const bool bIsXmlPrefix = Binding.Prefix == TEXT("xml");
    if ((bIsXmlPrefix != (OutAttribute.Value == FXmlDocument::XmlNamespace)) || (Binding.Prefix == TEXT("xmlns")) || (OutAttribute.Value == FXmlDocument::XmlnsNamespace))
    {
        return Fail(TEXT("'%s' gives a prefix or a namespace XML keeps for itself"), *OutAttribute.Name);
    }

    if (!Binding.Prefix.IsEmpty() && OutAttribute.Value.IsEmpty())
    {
        return Fail(TEXT("'%s' gives a prefix no namespace"), *OutAttribute.Name);
    }

    Binding.Namespace      = OutAttribute.Value.IsEmpty() ? -1 : AddNamespace(OutDocument, OutAttribute.Value);
    OutAttribute.Namespace = AddNamespace(OutDocument, FXmlDocument::XmlnsNamespace);
    Bindings.Add(::Move(Binding));
    return true;
}

bool FXmlReader::EnterEntity(int32 Entity, const ANSICHAR* Reference)
{
    FEntity& Entered = Entities[Entity];
    if (Entered.bIsOpen)
    {
        return FailAt(Reference, TEXT("the entity '%s' refers to itself"), *Entered.Name);
    }

    if (!Expand(Entered.Text.Size()))
    {
        return false;
    }

    Inputs.Add({ Reference, Current, End, Entity, OpenElements.Size() });
    Entered.bIsOpen = true;
    Current         = Entered.Text.Data();
    End             = Current + Entered.Text.Size();
    return true;
}

void FXmlReader::LeaveEntity()
{
    const FInput& Input = Inputs.Last();
    Entities[Input.Entity].bIsOpen = false;

    Current = Input.Current;
    End     = Input.End;
    Inputs.Pop();
}

// Counts something the document only refers to, which costs something even when it's empty
bool FXmlReader::Expand(int32 NumBytes)
{
    ExpandedSize += static_cast<int64>(NumBytes) + 1;
    return (ExpandedSize <= MaxExpandedSize) || Fail(TEXT("the document's entities and defaults expand to over %d MB"), static_cast<int32>(MaxExpandedSize / (1024 * 1024)));
}

void FXmlReader::KeepText(FXmlElement& OutElement, int32 PreviousLength)
{
    const int32 Length = OutElement.Text.Length() - PreviousLength;
    if (!KeepsNodes() || (Length == 0))
    {
        return;
    }

    if (OutElement.Nodes.IsEmpty() || (OutElement.Nodes.Last().Type != EXmlNodeType::Text))
    {
        OutElement.Nodes.Emplace();
    }

    OutElement.Nodes.Last().Text.Append(OutElement.Text.Data() + PreviousLength, Length);
}

bool FXmlReader::SkipSpace()
{
    const ANSICHAR* SpaceStart = Current;
    while (!IsAtEnd() && IsSpace(*Current))
    {
        ++Current;
    }

    return Current > SpaceStart;
}

bool FXmlReader::RequireSpace()
{
    return SkipSpace() || Fail(TEXT("expected a space"));
}

bool FXmlReader::RequireEnd(const CHAR_T* What)
{
    SkipSpace();
    if (Peek() != '>')
    {
        return Fail(TEXT("expected the end of %s"), What);
    }

    ++Current;
    return true;
}

bool FXmlReader::ReadName(FAnsiStringView& OutName)
{
    return IsAtName() ? ReadNameToken(OutName) : Fail(TEXT("expected a name"));
}

bool FXmlReader::ReadNameToken(FAnsiStringView& OutToken)
{
    const ANSICHAR* TokenStart = Current;
    for (int32 Length = GetNameCharacterLength(Current, End, false, IsLenient()); Length > 0; Length = GetNameCharacterLength(Current, End, false, IsLenient()))
    {
        Current += Length;
    }

    OutToken = FAnsiStringView(TokenStart, static_cast<int32>(Current - TokenStart));
    return !OutToken.IsEmpty() || Fail(TEXT("expected a name's characters"));
}

bool FXmlReader::ReadLiteral(FAnsiStringView& OutText)
{
    const ANSICHAR  Quote   = Peek();
    const ANSICHAR* Opening = Current;
    if ((Quote != '"') && (Quote != '\''))
    {
        return Fail(TEXT("expected a quoted value"));
    }

    ++Current;
    while (!IsAtEnd() && (*Current != Quote))
    {
        ++Current;
    }

    if (IsAtEnd())
    {
        return FailAt(Opening, TEXT("a quoted value isn't closed"));
    }

    OutText = FAnsiStringView(Opening + 1, static_cast<int32>(Current - Opening) - 1);
    ++Current;
    return true;
}

bool FXmlReader::RequireNoColon(FAnsiStringView Name)
{
    if (IsEnumFlagSet(Flags, EXmlParseFlags::Namespaces))
    {
        for (int32 Index = 0; Index < Name.Length(); ++Index)
        {
            if (Name[Index] == ':')
            {
                return FailAt(Name.Data(), TEXT("'%s' is a name with a prefix where there can't be one"), *ToString(Name));
            }
        }
    }

    return true;
}

int32 FXmlReader::FindAttribute(const FXmlElement& Element, const FString& Name)
{
    const int32 NumAttributes = Element.Attributes.Size();
    if (NumAttributes <= GMaxAttributesSearched)
    {
        AttributeIndices.Clear();
        for (int32 Index = 0; Index < NumAttributes; ++Index)
        {
            if (Element.Attributes[Index].Name == Name)
            {
                return Index;
            }
        }

        return -1;
    }

    // Each name is only there once, so there are as many as have been added
    for (int32 Index = AttributeIndices.Size(); Index < NumAttributes; ++Index)
    {
        AttributeIndices.Add(Element.Attributes[Index].Name, Index);
    }

    const int32* Found = AttributeIndices.Find(Name);
    return Found ? *Found : -1;
}

int32 FXmlReader::AddNamespace(FXmlDocument& OutDocument, const FString& Name)
{
    if (const int32* Index = NamespaceIndices.Find(Name))
    {
        return *Index;
    }

    const int32 NewIndex = OutDocument.Namespaces.Size();
    NamespaceIndices.Add(Name, NewIndex);
    OutDocument.Namespaces.Add(Name);
    return NewIndex;
}

bool FXmlReader::IsAtEnd() const
{
    return Current >= End;
}

bool FXmlReader::IsAtName() const
{
    return GetNameCharacterLength(Current, End, true, IsLenient()) > 0;
}

bool FXmlReader::IsLenient() const
{
    return IsEnumFlagSet(Flags, EXmlParseFlags::Lenient);
}

bool FXmlReader::KeepsNodes() const
{
    return IsEnumFlagSet(Flags, EXmlParseFlags::KeepNodes);
}

ANSICHAR FXmlReader::Peek(int32 Lookahead) const
{
    return ((End - Current) > Lookahead) ? Current[Lookahead] : '\0';
}

bool FXmlReader::StartsWith(const ANSICHAR* Text) const
{
    const ANSICHAR* Position = Current;
    for (; *Text != '\0'; ++Text, ++Position)
    {
        if ((Position >= End) || (*Position != *Text))
        {
            return false;
        }
    }

    return true;
}

int32 FXmlReader::GetLineAt(const ANSICHAR* Position)
{
    const ANSICHAR* InDocument = Inputs.IsEmpty() ? Position : Inputs[0].Reference;
    for (; CountedTo < InDocument; ++CountedTo)
    {
        CountedLine += (*CountedTo == '\n') ? 1 : 0;
    }

    return CountedLine;
}

bool FXmlReader::Fail(const CHAR_T* Format, ...)
{
    CHAR_T Message[GMaxErrorMessageLength];
    Message[0] = 0;

    va_list ArgList;
    va_start(ArgList, Format);
    CString::Vsnprintf(Message, GMaxErrorMessageLength, Format, ArgList);
    va_end(ArgList);

    return Report(Current, Message);
}

bool FXmlReader::FailAt(const ANSICHAR* Position, const CHAR_T* Format, ...)
{
    CHAR_T Message[GMaxErrorMessageLength];
    Message[0] = 0;

    va_list ArgList;
    va_start(ArgList, Format);
    CString::Vsnprintf(Message, GMaxErrorMessageLength, Format, ArgList);
    va_end(ArgList);

    return Report(Position, Message);
}

bool FXmlReader::Report(const ANSICHAR* Position, const CHAR_T* Message)
{
    if (bHasError)
    {
        return false;
    }

    bHasError     = true;
    Error.Message = Message;

    // Inside an entity it's where the document refers to the outermost one
    if (!Inputs.IsEmpty())
    {
        Error.Message += FString::Printf(TEXT(", in the entity '%s'"), *Entities[Inputs.Last().Entity].Name);
        Position       = Inputs[0].Reference;
    }

    Source.Locate(static_cast<int32>(Position - Start), Error);
    return false;
}
