#include "Core/Xml/XmlSource.h"
#include "Core/Xml/XmlCharacters.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Memory/Memory.h"
#include "Core/Templates/NumericLimits.h"

struct FXmlEncodingName
{
    const ANSICHAR* Name;
    EXmlEncoding    Encoding;
};

// What a declaration may call the encodings that are ASCII's superset, the only ones it can be read in before it's known
static constexpr FXmlEncodingName BYTE_ENCODING_NAMES[] =
{
    { "UTF-8",        EXmlEncoding::UTF8 },
    { "UTF8",         EXmlEncoding::UTF8 },
    { "US-ASCII",     EXmlEncoding::UTF8 },
    { "ASCII",        EXmlEncoding::UTF8 },
    { "ISO-8859-1",   EXmlEncoding::Latin1 },
    { "ISO_8859-1",   EXmlEncoding::Latin1 },
    { "ISO8859-1",    EXmlEncoding::Latin1 },
    { "LATIN1",       EXmlEncoding::Latin1 },
    { "WINDOWS-1252", EXmlEncoding::Windows1252 },
    { "CP1252",       EXmlEncoding::Windows1252 },
};

// Windows-1252's characters from 0x80 to 0x9F, where Latin-1 has control characters, with 0 for the five bytes that are none
static constexpr uint16 WINDOWS1252_CHARACTERS[] =
{
    0x20AC, 0x0000, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x0000, 0x017D, 0x0000,
    0x0000, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x0000, 0x017E, 0x0178,
};

static bool Fail(FXmlError& OutError, const FString& Message)
{
    OutError.Message = Message;
    return false;
}

// The name a declaration gives, as written, or an empty one. Other instructions' names may start as it does, such as xml-stylesheet
static FAnsiStringView FindDeclaredName(const ANSICHAR* Document, int32 Length)
{
    static constexpr int32 MaxDeclarationLength = 1024;

    const FAnsiStringView Text(Document, (Length < MaxDeclarationLength) ? Length : MaxDeclarationLength);
    if (!Text.StartsWith("<?xml ") && !Text.StartsWith("<?xml\t") && !Text.StartsWith("<?xml\r") && !Text.StartsWith("<?xml\n"))
    {
        return FAnsiStringView();
    }

    int32 End = 0;
    while ((End < Text.Length()) && (Text[End] != '>'))
    {
        ++End;
    }

    const FAnsiStringView Declaration(Document, End);
    const int32           Attribute = Declaration.Find("encoding");
    if (Attribute == FAnsiStringView::InvalidIndex)
    {
        return FAnsiStringView();
    }

    int32 NameStart = Attribute;
    while ((NameStart < End) && (Text[NameStart] != '"') && (Text[NameStart] != '\''))
    {
        ++NameStart;
    }

    int32 NameEnd = NameStart + 1;
    while ((NameEnd < End) && (Text[NameEnd] != Text[NameStart]))
    {
        ++NameEnd;
    }

    return (NameEnd < End) ? FAnsiStringView(Document + NameStart + 1, NameEnd - NameStart - 1) : FAnsiStringView();
}

static bool IsUTF16Name(FAnsiStringView Name)
{
    for (const ANSICHAR* Known : { "UTF-16", "UTF-16LE", "UTF-16BE", "UTF16", "ISO-10646-UCS-2", "UCS-2" })
    {
        if (Name.Equals(Known, EStringCaseType::NoCase))
        {
            return true;
        }
    }

    return false;
}

FXmlSource::FXmlSource()
    : Data(nullptr)
    , Size(0)
    , First(0)
    , Encoding(EXmlEncoding::UTF8)
    , bIsLenient(false)
    , Text()
{
}

FXmlSource::~FXmlSource() = default;

bool FXmlSource::Decode(const uint8* InData, uint64 InSize, bool bInIsLenient, FXmlError& OutError)
{
    Data       = InData;
    Size       = 0;
    First      = 0;
    Encoding   = EXmlEncoding::UTF8;
    bIsLenient = bInIsLenient;
    Text.Clear();

    if (InSize > static_cast<uint64>(TNumericLimits<int32>::Max()))
    {
        Locate(0, OutError);
        return Fail(OutError, TEXT("the document is over 2 GB"));
    }

    Size = static_cast<int32>(InSize);
    if (!FindEncoding(OutError))
    {
        return false;
    }

    Text.Reserve(Size - First);

    int32 Position = First;
    while (Position < Size)
    {
        // Most of a document is ASCII, which is the same in all but UTF-16
        const int32 RunStart = Position;
        if ((Encoding != EXmlEncoding::UTF16LittleEndian) && (Encoding != EXmlEncoding::UTF16BigEndian))
        {
            while ((Position < Size) && (((Data[Position] >= 0x20) && (Data[Position] < 0x80)) || (Data[Position] == '\n') || (Data[Position] == '\t')))
            {
                ++Position;
            }
        }

        if (Text.Size() > (TNumericLimits<int32>::Max() - (Position - RunStart) - FStringConversion::MaxCodeUnitsPerCodePoint))
        {
            Locate(Text.Size(), OutError);
            return Fail(OutError, TEXT("the document is over 2 GB as UTF-8"));
        }

        Text.Append(reinterpret_cast<const ANSICHAR*>(Data + RunStart), Position - RunStart);
        if (Position == Size)
        {
            break;
        }

        uint32     CodePoint    = 0;
        int32      NumBytes     = 0;
        const bool bIsCharacter = ReadCharacter(Position, CodePoint, NumBytes);
        if (!bIsLenient && !bIsCharacter)
        {
            Locate(Text.Size(), OutError);
            return Fail(OutError, FString::Printf(TEXT("the byte 0x%02X isn't part of a character in %s"), Data[Position], GetEncodingName()));
        }

        if (!bIsLenient && !FXmlCharacters::IsAllowed(CodePoint))
        {
            Locate(Text.Size(), OutError);
            return Fail(OutError, FString::Printf(TEXT("the document holds U+%04X, a character XML doesn't allow"), CodePoint));
        }

        AppendCharacter(Position, CodePoint, bIsCharacter);
        Position += NumBytes;
    }

    return true;
}

void FXmlSource::Locate(int32 TextOffset, FXmlError& OutError) const
{
    int32 Position  = First;
    int32 Produced  = 0;

    OutError.Line   = 1;
    OutError.Column = 1;
    while ((Produced < TextOffset) && (Position < Size))
    {
        uint32   CodePoint = 0;
        int32    NumBytes  = 0;
        UTF8CHAR Encoded[FStringConversion::MaxCodeUnitsPerCodePoint];
        const bool bIsRawByte = !ReadCharacter(Position, CodePoint, NumBytes) && (Encoding == EXmlEncoding::UTF8);

        Produced += bIsRawByte ? 1 : FStringConversion::EncodeCodePoint(CodePoint, Encoded);
        Position += NumBytes;

        const bool bIsNewline = !bIsRawByte && (CodePoint == '\n');
        OutError.Line        += bIsNewline ? 1 : 0;
        OutError.Column       = bIsNewline ? 1 : (OutError.Column + 1);
    }

    OutError.Offset = Position;
}

bool FXmlSource::IsEncodingName(FAnsiStringView Name) const
{
    if ((Encoding == EXmlEncoding::UTF16LittleEndian) || (Encoding == EXmlEncoding::UTF16BigEndian))
    {
        return IsUTF16Name(Name);
    }

    for (const FXmlEncodingName& Known : BYTE_ENCODING_NAMES)
    {
        if (Name.Equals(Known.Name, EStringCaseType::NoCase))
        {
            return Known.Encoding == Encoding;
        }
    }

    return false;
}

const CHAR_T* FXmlSource::GetEncodingName() const
{
    switch (Encoding)
    {
    case EXmlEncoding::UTF16LittleEndian:
    case EXmlEncoding::UTF16BigEndian:
        return TEXT("UTF-16");

    case EXmlEncoding::Latin1:
        return TEXT("ISO-8859-1");

    case EXmlEncoding::Windows1252:
        return TEXT("Windows-1252");

    default:
        return TEXT("UTF-8");
    }
}

// By its byte order mark, by the zeros in UTF-16's first characters, or by the name it declares, which is in ASCII in every other encoding
bool FXmlSource::FindEncoding(FXmlError& OutError)
{
    const auto GetByte = [this](int32 Index)
    {
        return (Index < Size) ? static_cast<int32>(Data[Index]) : -1;
    };

    const bool bIsUTF32 = ((GetByte(0) == 0xFF) && (GetByte(1) == 0xFE) && (GetByte(2) == 0) && (GetByte(3) == 0)) ||
                          ((GetByte(0) == 0) && (GetByte(1) == 0) && ((GetByte(2) == 0xFE) || (GetByte(2) == 0))) ||
                          ((GetByte(0) == '<') && (GetByte(1) == 0) && (GetByte(2) == 0) && (GetByte(3) == 0));
    if (bIsUTF32)
    {
        Locate(0, OutError);
        return Fail(OutError, TEXT("the document is in UTF-32, and only UTF-8, UTF-16, ISO-8859-1 and Windows-1252 are read"));
    }

    if (((GetByte(0) == 0xFF) && (GetByte(1) == 0xFE)) || ((GetByte(0) == 0xFE) && (GetByte(1) == 0xFF)))
    {
        Encoding = (GetByte(0) == 0xFF) ? EXmlEncoding::UTF16LittleEndian : EXmlEncoding::UTF16BigEndian;
        First    = 2;
        return true;
    }

    if (((GetByte(0) == '<') && (GetByte(1) == 0)) || ((GetByte(0) == 0) && (GetByte(1) == '<')))
    {
        Encoding = (GetByte(0) == '<') ? EXmlEncoding::UTF16LittleEndian : EXmlEncoding::UTF16BigEndian;
        return true;
    }

    if ((GetByte(0) == 0xEF) && (GetByte(1) == 0xBB) && (GetByte(2) == 0xBF))
    {
        First = 3;
        return true;
    }

    const FAnsiStringView Name = FindDeclaredName(reinterpret_cast<const ANSICHAR*>(Data), Size);
    if (Name.IsEmpty())
    {
        return true;
    }

    for (const FXmlEncodingName& Known : BYTE_ENCODING_NAMES)
    {
        if (Name.Equals(Known.Name, EStringCaseType::NoCase))
        {
            Encoding = Known.Encoding;
            return true;
        }
    }

    Locate(static_cast<int32>(Name.Data() - reinterpret_cast<const ANSICHAR*>(Data)), OutError);

    const FString Declared = StringCast<CHAR_T>(Name).ToString();
    if (IsUTF16Name(Name))
    {
        return Fail(OutError, FString::Printf(TEXT("the document says it's in %s and isn't"), *Declared));
    }

    return Fail(OutError, FString::Printf(TEXT("the document is in %s, and only UTF-8, UTF-16, ISO-8859-1 and Windows-1252 are read"), *Declared));
}

bool FXmlSource::ReadCharacter(int32 Position, uint32& OutCodePoint, int32& OutNumBytes) const
{
    if (!DecodeCharacter(Position, OutCodePoint, OutNumBytes))
    {
        return false;
    }

    if (OutCodePoint == '\r')
    {
        uint32 Next         = 0;
        int32  NumNextBytes = 0;
        if (((Position + OutNumBytes) < Size) && DecodeCharacter(Position + OutNumBytes, Next, NumNextBytes) && (Next == '\n'))
        {
            OutNumBytes += NumNextBytes;
        }

        OutCodePoint = '\n';
    }

    return true;
}

bool FXmlSource::DecodeCharacter(int32 Position, uint32& OutCodePoint, int32& OutNumBytes) const
{
    const uint8* Source    = Data + Position;
    const int32  Remaining = Size - Position;

    OutCodePoint = Source[0];
    OutNumBytes  = 1;

    if (Encoding == EXmlEncoding::Latin1)
    {
        return true;
    }

    if (Encoding == EXmlEncoding::Windows1252)
    {
        OutCodePoint = ((Source[0] >= 0x80) && (Source[0] < 0xA0)) ? WINDOWS1252_CHARACTERS[Source[0] - 0x80] : Source[0];
        if ((OutCodePoint == 0) && (Source[0] != 0))
        {
            OutCodePoint = Source[0];
            return false;
        }

        return true;
    }

    if (Encoding == EXmlEncoding::UTF8)
    {
        if (Source[0] < 0x80)
        {
            return true;
        }

        // An invalid sequence decodes to the replacement character, which a document may also hold as itself
        int32 NumUnits = 0;
        OutCodePoint   = FStringConversion::DecodeCodePoint(reinterpret_cast<const UTF8CHAR*>(Source), Remaining, NumUnits);

        const bool bIsReplacement = (Remaining >= 3) && (Source[0] == 0xEF) && (Source[1] == 0xBF) && (Source[2] == 0xBD);
        if ((OutCodePoint == FStringConversion::ReplacementCharacter) && !bIsReplacement)
        {
            return false;
        }

        OutNumBytes = NumUnits;
        return true;
    }

    if (Remaining < 2)
    {
        OutCodePoint = FStringConversion::ReplacementCharacter;
        return false;
    }

    char16_t    Units[2];
    const int32 NumAvailable = (Remaining >= 4) ? 2 : 1;
    for (int32 Index = 0; Index < NumAvailable; ++Index)
    {
        const uint32 Low  = Source[(Index * 2) + ((Encoding == EXmlEncoding::UTF16LittleEndian) ? 0 : 1)];
        const uint32 High = Source[(Index * 2) + ((Encoding == EXmlEncoding::UTF16LittleEndian) ? 1 : 0)];
        Units[Index]      = static_cast<char16_t>((High << 8) | Low);
    }

    int32 NumUnits = 0;
    OutCodePoint   = FStringConversion::DecodeCodePoint(Units, NumAvailable, NumUnits);
    OutNumBytes    = NumUnits * 2;
    return (OutCodePoint != FStringConversion::ReplacementCharacter) || (Units[0] == FStringConversion::ReplacementCharacter);
}

void FXmlSource::AppendCharacter(int32 Position, uint32 CodePoint, bool bIsCharacter)
{
    if (!bIsCharacter && (Encoding == EXmlEncoding::UTF8))
    {
        Text.Add(static_cast<ANSICHAR>(Data[Position]));
        return;
    }

    UTF8CHAR    Encoded[FStringConversion::MaxCodeUnitsPerCodePoint];
    const int32 NumUnits = FStringConversion::EncodeCodePoint(CodePoint, Encoded);
    Text.Append(reinterpret_cast<const ANSICHAR*>(Encoded), NumUnits);
}
