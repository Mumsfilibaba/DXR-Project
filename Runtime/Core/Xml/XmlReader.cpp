#include "Core/Xml/XmlReader.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Math/Math.h"
#include "Core/Templates/CString.h"
#include "Core/Templates/NumericLimits.h"

#include <cstdarg>

static constexpr int32 GMaxErrorMessageLength = 256;

struct FPredefinedEntity
{
    const ANSICHAR* Name;
    ANSICHAR        Character;
};

static constexpr FPredefinedEntity GPredefinedEntities[] = { { "lt;", '<' }, { "gt;", '>' }, { "amp;", '&' }, { "apos;", '\'' }, { "quot;", '"' } };

static FORCEINLINE bool IsSpace(ANSICHAR Character)
{
    return (Character == ' ') || (Character == '\t') || (Character == '\n') || (Character == '\r');
}

// XML's name characters for ASCII; every byte of a multi-byte UTF-8 character is taken as one too
static FORCEINLINE bool IsNameStart(ANSICHAR Character)
{
    return ((Character >= 'a') && (Character <= 'z')) || ((Character >= 'A') && (Character <= 'Z')) || (Character == '_') || (Character == ':') || (static_cast<uint8>(Character) >= 0x80);
}

static FORCEINLINE bool IsNameCharacter(ANSICHAR Character)
{
    return IsNameStart(Character) || ((Character >= '0') && (Character <= '9')) || (Character == '-') || (Character == '.');
}

// A digit's value in the base, or -1 for any other character
static FORCEINLINE int32 GetDigit(ANSICHAR Character, bool bIsHex)
{
    if ((Character >= '0') && (Character <= '9'))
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

static FORCEINLINE bool IsXmlCharacter(uint32 CodePoint)
{
    return (CodePoint == 0x9) || (CodePoint == 0xA) || (CodePoint == 0xD) || ((CodePoint >= 0x20) && (CodePoint <= 0xD7FF)) ||
           ((CodePoint >= 0xE000) && (CodePoint <= 0xFFFD)) || ((CodePoint >= 0x10000) && (CodePoint <= 0x10FFFF));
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

static void AppendCodePoint(FString& OutText, uint32 CodePoint)
{
    CHAR_T Encoded[FStringConversion::MaxCodeUnitsPerCodePoint];
    const int32 NumUnits = FStringConversion::EncodeCodePoint(CodePoint, Encoded);
    OutText.Append(Encoded, NumUnits);
}

FXmlReader::FXmlReader(EXmlParseFlags InFlags, int32 InMaxDepth)
    : Start(nullptr)
    , Current(nullptr)
    , End(nullptr)
    , Flags(InFlags)
    , MaxDepth(InMaxDepth)
    , OpenElements()
    , CountedTo(nullptr)
    , CountedLine(1)
    , Error()
    , bHasError(false)
{
}

FXmlReader::~FXmlReader() = default;

bool FXmlReader::Parse(const uint8* Data, uint64 Size, FXmlDocument& OutDocument, FXmlError* OutError)
{
    Start       = reinterpret_cast<const ANSICHAR*>(Data);
    Current     = Start;
    CountedTo   = Start;
    CountedLine = 1;
    Error       = FXmlError();
    bHasError   = false;
    OpenElements.Clear();

    FXmlDocument Document;
    bool         bResult = false;
    if (Size > static_cast<uint64>(TNumericLimits<int32>::Max()))
    {
        End     = Start;
        bResult = Fail(TEXT("the document is over 2 GB"));
    }
    else
    {
        End     = Start + Size;
        bResult = ParseDocument(Document);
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
    if (StartsWith("\xFE\xFF") || StartsWith("\xFF\xFE"))
    {
        return Fail(TEXT("the document is in UTF-16, and only UTF-8 is read"));
    }

    if (StartsWith("\xEF\xBB\xBF"))
    {
        Current += 3;
    }

    if (!ParseProlog() || !ParseStartTag(OutDocument))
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

    if (!ParseMisc())
    {
        return false;
    }

    return IsAtEnd() || Fail(TEXT("expected nothing after the root element"));
}

bool FXmlReader::ParseProlog()
{
    if (StartsWith("<?xml") && (IsSpace(Peek(5)) || (Peek(5) == '?')) && !ParseDeclaration())
    {
        return false;
    }

    if (!ParseMisc())
    {
        return false;
    }

    if (StartsWith("<!DOCTYPE"))
    {
        return SkipDoctype() && ParseMisc();
    }

    return true;
}

bool FXmlReader::ParseDeclaration()
{
    const ANSICHAR* Declaration = Current;
    if (!SkipPast("?>", TEXT("the XML declaration isn't closed")))
    {
        return false;
    }

    const FAnsiStringView Text(Declaration, static_cast<int32>(Current - Declaration));
    const int32           Encoding = Text.Find("encoding");
    if (Encoding == FAnsiStringView::InvalidIndex)
    {
        return true;
    }

    int32 First = Encoding;
    while ((First < Text.Length()) && (Text[First] != '"') && (Text[First] != '\''))
    {
        ++First;
    }

    int32 Last = First + 1;
    while ((Last < Text.Length()) && (Text[Last] != Text[First]))
    {
        ++Last;
    }

    const FString Name = (Last < Text.Length()) ? StringCast<CHAR_T>(Text.Data() + First + 1, Last - First - 1).ToString() : FString();
    for (const CHAR_T* Known : { TEXT("UTF-8"), TEXT("UTF8"), TEXT("US-ASCII"), TEXT("ASCII") })
    {
        if (Name.Equals(Known, EStringCaseType::NoCase))
        {
            return true;
        }
    }

    return Fail(TEXT("the document is in %s, and only UTF-8 is read"), *Name);
}

bool FXmlReader::ParseMisc()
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
            if (!ParseProcessingInstruction())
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

bool FXmlReader::ParseComment()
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

    Current += 3;
    return true;
}

bool FXmlReader::ParseProcessingInstruction()
{
    return SkipPast("?>", TEXT("a processing instruction isn't closed"));
}

bool FXmlReader::ParseStartTag(FXmlDocument& OutDocument)
{
    if ((Peek() != '<') || !IsNameStart(Peek(1)))
    {
        return Fail(TEXT("expected an element"));
    }

    if (OpenElements.Size() >= MaxDepth)
    {
        return Fail(TEXT("elements are nested more than %d deep"), MaxDepth);
    }

    const int32 Line = GetLineAt(Current);
    ++Current;

    FAnsiStringView Name;
    if (!ReadName(Name))
    {
        return false;
    }

    const int32 Index  = OutDocument.Elements.Size();
    const int32 Parent = OpenElements.IsEmpty() ? -1 : OpenElements.Last().Index;

    FXmlElement& Element = OutDocument.Elements.Emplace();
    AppendUTF8(Element.Name, Name.Data(), Name.Length());
    Element.Parent = Parent;
    Element.Line   = Line;

    if (Parent >= 0)
    {
        OutDocument.Elements[Parent].Children.Add(Index);
    }

    for (;;)
    {
        const bool bHasSpace = SkipSpace();
        if (StartsWith("/>"))
        {
            Current += 2;
            return true;
        }

        if (Peek() == '>')
        {
            ++Current;
            OpenElements.Add({ Index, Name });
            return true;
        }

        if (!bHasSpace || !IsNameStart(Peek()))
        {
            return Fail(TEXT("expected an attribute or the end of a tag"));
        }

        if (!ParseAttribute(Element))
        {
            return false;
        }
    }
}

bool FXmlReader::ParseEndTag()
{
    const ANSICHAR* Opening = Current;
    Current += 2;

    const FAnsiStringView Expected = OpenElements.Last().Name;

    FAnsiStringView Name;
    if (!ReadName(Name) || !Name.Equals(Expected))
    {
        Current = Opening;
        return Fail(TEXT("expected the end tag of '%s'"), *StringCast<CHAR_T>(Expected).ToString());
    }

    SkipSpace();
    if (Peek() != '>')
    {
        return Fail(TEXT("an end tag isn't closed"));
    }

    ++Current;
    OpenElements.Pop();
    return true;
}

// Its value's whitespace characters become spaces, but not the ones references stand for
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

    if (!IsLenient())
    {
        for (const FXmlAttribute& Existing : OutElement.Attributes)
        {
            if (Existing.Name == Attribute.Name)
            {
                return FailAt(NameStart, TEXT("an attribute is given twice"));
            }
        }
    }

    SkipSpace();
    if (Peek() != '=')
    {
        return Fail(TEXT("expected = after an attribute's name"));
    }

    ++Current;
    SkipSpace();

    const ANSICHAR  Quote   = Peek();
    const ANSICHAR* Opening = Current;
    if ((Quote != '"') && (Quote != '\''))
    {
        return Fail(TEXT("expected a quoted attribute value"));
    }

    ++Current;
    while (!IsAtEnd() && (*Current != Quote))
    {
        const ANSICHAR* RunStart = Current;
        while (!IsAtEnd() && (*Current != Quote) && (*Current != '<') && (*Current != '&') && (!IsSpace(*Current) || (*Current == ' ')))
        {
            ++Current;
        }

        AppendUTF8(Attribute.Value, RunStart, static_cast<int32>(Current - RunStart));
        if (IsAtEnd() || (*Current == Quote))
        {
            break;
        }

        if (*Current == '&')
        {
            if (!ParseReference(Attribute.Value))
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

            Attribute.Value.Append('<');
            ++Current;
        }
        else
        {
            Attribute.Value.Append(' ');
            Current += ((*Current == '\r') && (Peek(1) == '\n')) ? 2 : 1;
        }
    }

    if (IsAtEnd())
    {
        return FailAt(Opening, TEXT("an attribute value isn't closed"));
    }

    ++Current;
    OutElement.Attributes.Add(::Move(Attribute));
    return true;
}

// The innermost open element's text up to the next markup or reference, and that
bool FXmlReader::ParseContent(FXmlDocument& OutDocument)
{
    const FOpenElement Element = OpenElements.Last();
    FString&           Text    = OutDocument.Elements[Element.Index].Text;

    const ANSICHAR* RunStart = Current;
    while (!IsAtEnd() && (*Current != '<') && (*Current != '&') && (*Current != '\r') && (IsLenient() || !StartsWith("]]>")))
    {
        ++Current;
    }

    AppendUTF8(Text, RunStart, static_cast<int32>(Current - RunStart));

    if (IsAtEnd())
    {
        return Fail(TEXT("the element '%s' isn't closed"), *StringCast<CHAR_T>(Element.Name).ToString());
    }

    if (*Current == '&')
    {
        return ParseReference(Text);
    }

    if (*Current == '\r')
    {
        Text.Append('\n');
        Current += (Peek(1) == '\n') ? 2 : 1;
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
        return ParseComment();
    }

    if (StartsWith("<![CDATA["))
    {
        return ParseCDATA(Text);
    }

    if (StartsWith("<?"))
    {
        return ParseProcessingInstruction();
    }

    return ParseStartTag(OutDocument);
}

bool FXmlReader::ParseCDATA(FString& OutText)
{
    Current += 9;

    const ANSICHAR* RunStart = Current;
    if (!SkipPast("]]>", TEXT("a CDATA section isn't closed")))
    {
        return false;
    }

    const ANSICHAR* SectionEnd = Current - 3;
    for (const ANSICHAR* Position = RunStart; Position < SectionEnd; ++Position)
    {
        if (*Position == '\r')
        {
            AppendUTF8(OutText, RunStart, static_cast<int32>(Position - RunStart));
            OutText.Append('\n');

            Position += ((Position + 1 < SectionEnd) && (Position[1] == '\n')) ? 1 : 0;
            RunStart  = Position + 1;
        }
    }

    AppendUTF8(OutText, RunStart, static_cast<int32>(SectionEnd - RunStart));
    return true;
}

bool FXmlReader::ParseReference(FString& OutText)
{
    if (IsLenient())
    {
        ParseLenientReference(OutText);
        return true;
    }

    if (Peek(1) == '#')
    {
        return ParseCharacterReference(OutText);
    }

    const ANSICHAR* Opening = Current;
    ++Current;

    FAnsiStringView Name;
    if (!IsNameStart(Peek()) || !ReadName(Name) || (Peek() != ';'))
    {
        return FailAt(Opening, TEXT("an entity reference isn't closed with ;"));
    }

    Current = Opening + 1;
    for (const FPredefinedEntity& Entity : GPredefinedEntities)
    {
        if (StartsWith(Entity.Name))
        {
            Current += Name.Length() + 1;
            OutText.Append(static_cast<CHAR_T>(Entity.Character));
            return true;
        }
    }

    Current = Opening;
    return Fail(TEXT("the entity &%s; isn't one XML predefines, and entities a document declares aren't read"), *StringCast<CHAR_T>(Name).ToString());
}

bool FXmlReader::ParseCharacterReference(FString& OutText)
{
    const ANSICHAR* Opening = Current;
    Current += 2;

    const bool bIsHex = Peek() == 'x';
    Current += bIsHex ? 1 : 0;

    uint32 CodePoint = 0;
    int32  NumDigits = 0;
    for (; GetDigit(Peek(), bIsHex) >= 0; ++Current, ++NumDigits)
    {
        // Past the last character it stays past it, so that no number of digits brings it round to one again
        CodePoint = Math::Min<uint32>((CodePoint * (bIsHex ? 16u : 10u)) + static_cast<uint32>(GetDigit(Peek(), bIsHex)), 0x110000u);
    }

    if ((NumDigits == 0) || (Peek() != ';'))
    {
        return FailAt(Opening, TEXT("a character reference has a character that isn't a digit"));
    }

    if (!IsXmlCharacter(CodePoint))
    {
        return FailAt(Opening, TEXT("a character reference isn't a character XML allows"));
    }

    ++Current;
    AppendCodePoint(OutText, CodePoint);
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

// Its external identifier and internal subset, whose declarations are passed over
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
            if (!ParseComment())
            {
                return false;
            }

            continue;
        }
        else if (StartsWith("<?"))
        {
            if (!ParseProcessingInstruction())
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

bool FXmlReader::SkipSpace()
{
    const ANSICHAR* SpaceStart = Current;
    while (!IsAtEnd() && IsSpace(*Current))
    {
        ++Current;
    }

    return Current > SpaceStart;
}

bool FXmlReader::SkipPast(const ANSICHAR* Terminator, const CHAR_T* Message)
{
    const ANSICHAR* Opening = Current;
    while (!IsAtEnd() && !StartsWith(Terminator))
    {
        ++Current;
    }

    if (IsAtEnd())
    {
        return FailAt(Opening, Message);
    }

    Current += TCString<ANSICHAR>::Strlen(Terminator);
    return true;
}

bool FXmlReader::ReadName(FAnsiStringView& OutName)
{
    if (!IsNameStart(Peek()))
    {
        return Fail(TEXT("expected a name"));
    }

    const ANSICHAR* NameStart = Current;
    while (!IsAtEnd() && IsNameCharacter(*Current))
    {
        ++Current;
    }

    OutName = FAnsiStringView(NameStart, static_cast<int32>(Current - NameStart));
    return true;
}

bool FXmlReader::IsAtEnd() const
{
    return Current >= End;
}

bool FXmlReader::IsLenient() const
{
    return IsEnumFlagSet(Flags, EXmlParseFlags::AsPugiXML);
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
    if (Position < CountedTo)
    {
        CountedTo   = Start;
        CountedLine = 1;
    }

    for (; CountedTo < Position; ++CountedTo)
    {
        const bool bIsReturn = (*CountedTo == '\r') && ((CountedTo + 1 >= End) || (CountedTo[1] != '\n'));
        CountedLine += ((*CountedTo == '\n') || bIsReturn) ? 1 : 0;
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

    return FailAt(Current, Message);
}

bool FXmlReader::FailAt(const ANSICHAR* Position, const CHAR_T* Message)
{
    if (!bHasError)
    {
        const ANSICHAR* LineStart = Position;
        while ((LineStart > Start) && (LineStart[-1] != '\n') && (LineStart[-1] != '\r'))
        {
            --LineStart;
        }

        Error.Line    = GetLineAt(Position);
        Error.Column  = static_cast<int32>(Position - LineStart) + 1;
        Error.Offset  = static_cast<int32>(Position - Start);
        Error.Message = Message;
        bHasError     = true;
    }

    return false;
}
