#include "Core/Compression/Inflate.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/BinaryReader.h"
#include "Core/Misc/FrameProfiler.h"
#include "FormatFBX/FBX.h"

#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <limits>

// Binary FBX as Autodesk's FBX SDK writes it: a 22-byte magic, a byte that's 1 when the numbers are big-endian, and the version, then node
// records, each its end offset, property count, property bytes and name, its properties typed by a letter, and its children closed by a null
// record; the record's three counts are 64-bit from version 7500. Arrays are raw or zlib streams. The file ends with a null record and a
// footer that repeats the version. ASCII FBX writes the same tree as text: "Name: values {" blocks, quoted strings, ";" comments, and from
// version 7 arrays as "*N { a: ... }"

static constexpr uint8  BINARY_MAGIC[22]    = { 'K', 'a', 'y', 'd', 'a', 'r', 'a', ' ', 'F', 'B', 'X', ' ', 'B', 'i', 'n', 'a', 'r', 'y', ' ', ' ', 0x00, 0x1A };
static constexpr uint8  FOOTER_MAGIC[16]    = { 0xF8, 0x5A, 0x8C, 0x6A, 0xDE, 0xF5, 0xD9, 0x7E, 0xEC, 0xE9, 0x0C, 0xE3, 0x75, 0x8F, 0x29, 0x0B };
static constexpr uint32 WIDE_RECORD_VERSION = 7500;
static constexpr uint64 FOOTER_ZEROS        = 120;
static constexpr int32  MAX_DEPTH           = 128;
static constexpr uint64 MAX_DEFLATE_RATIO   = 1032;
static constexpr uint64 MAX_PROPERTY_BYTES  = static_cast<uint64>(std::numeric_limits<int32>::max());
static constexpr int32  FILE_BUFFER         = 0;
static constexpr int32  TEXT_BUFFER         = 1;

// ASCII FBX's escapes in quoted text, as the FBX SDK writes them
static constexpr const char* TEXT_ESCAPES[3][2] = { { "&quot;", "\"" }, { "&lf;", "\n" }, { "&cr;", "\r" } };

// Bytes as text, kept whole: FBX joins a name and its class with a zero byte, which a copy that stops at the first zero would lose
static FString BytesToString(const uint8* Bytes, uint64 Count)
{
    FString Result;
    if constexpr (sizeof(CHAR_T) == 1)
    {
        Result.Resize(static_cast<int32>(Count));
        if (Count > 0)
        {
            Memory::Memcpy(Result.Data(), Bytes, Count);
        }
    }
    else if (Count > 0)
    {
        Result = StringCast<CHAR_T>(reinterpret_cast<const ANSICHAR*>(Bytes), static_cast<int32>(Count)).ToString();
    }

    return Result;
}

static int32 GetElementSize(EFBXPropertyType Type)
{
    switch (Type)
    {
        case EFBXPropertyType::BoolArray:   case EFBXPropertyType::ByteArray:  return 1;
        case EFBXPropertyType::Int32Array:  case EFBXPropertyType::FloatArray: return 4;
        case EFBXPropertyType::Int64Array:  case EFBXPropertyType::DoubleArray: return 8;
        default:                                                               return 0;
    }
}

static bool IsArrayType(EFBXPropertyType Type)
{
    return GetElementSize(Type) > 0;
}

static bool IsStringType(EFBXPropertyType Type)
{
    return Type == EFBXPropertyType::String || Type == EFBXPropertyType::Raw;
}

// A number as an integer: cut towards zero, the nearest end for one out of range, and 0 for one that isn't a number
template<typename IntegerType>
static IntegerType TruncateNumber(double Number)
{
    constexpr double Lowest = static_cast<double>(std::numeric_limits<IntegerType>::min());
    if (Math::IsNaN(Number))
    {
        return 0;
    }

    // The highest integer may round up to its power of two as a double, which is already out of range
    return Number < Lowest ? std::numeric_limits<IntegerType>::min() : Number >= -Lowest ? std::numeric_limits<IntegerType>::max() : static_cast<IntegerType>(Number);
}

// Infinity and what isn't a number, as the C library prints them today, "inf", "infinity", "nan", "-nan(ind)" and "nan(snan)" in any case,
// and as Microsoft's older ones did, "1.#INF", "-1.#IND", "1.#QNAN" and "1.#SNAN", with digits after them to the width asked for
static bool ParseSpecialNumber(const char* First, const char* Last, double& OutNumber)
{
    const auto IsDigit = [](char Char) { return Char >= '0' && Char <= '9'; };
    const auto Skip    = [&First, Last](const char* Word)
    {
        const int64 Length = static_cast<int64>(std::strlen(Word));
        bool bSame = Last - First >= Length;
        for (int64 Index = 0; bSame && Index < Length; ++Index)
        {
            bSame = (First[Index] | 0x20) == Word[Index];
        }

        First += bSame ? Length : 0;
        return bSame;
    };

    const bool bNegative = First < Last && *First == '-';
    First += First < Last && (*First == '-' || *First == '+') ? 1 : 0;
    bool bInfinity = false;
    if (Last - First > 3 && IsDigit(First[0]) && First[1] == '.' && First[2] == '#')
    {
        First    += 3;
        bInfinity = Skip("inf");
        if (!bInfinity && !Skip("ind") && !Skip("qnan") && !Skip("snan") && !Skip("nan"))
        {
            return false;
        }

        while (First < Last && IsDigit(*First))
        {
            ++First;
        }
    }
    else if (Skip("infinity") || Skip("inf"))
    {
        bInfinity = true;
    }
    else if (!Skip("nan"))
    {
        return false;
    }
    else if (First < Last && *First == '(' && Last[-1] == ')')
    {
        First = Last;
    }

    OutNumber = !bInfinity ? std::numeric_limits<double>::quiet_NaN() : bNegative ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity();
    return First == Last;
}

// Reads binary FBX into a document, every record checked against the bytes it claims
class FFBXBinaryParser
{
public:
    FFBXBinaryParser(FFBXDocument& InDocument, FString& InError)
        : Document(InDocument)
        , Error(InError)
        , Reader(InDocument.Buffers[FILE_BUFFER].Data(), static_cast<uint64>(InDocument.Buffers[FILE_BUFFER].Size()))
    {
    }

    bool Parse()
    {
        Reader.Skip(sizeof(BINARY_MAGIC));
        bBigEndian       = Reader.ReadUInt8() != 0;
        Document.Version = ReadUInt32();
        bWide            = Document.Version >= WIDE_RECORD_VERSION;
        SentinelSize     = bWide ? 25 : 13;

        // The top-level nodes end at a null record
        while (true)
        {
            bool bNull = false;
            if (!ReadNode(0, 0, bNull))
            {
                return false;
            }

            if (bNull)
            {
                break;
            }
        }

        ReadFooter();
        return true;
    }

private:
    bool Fail(int32 Node, uint64 Offset, const FString& Reason)
    {
        Error = Node > 0 ? FString::Printf(TEXT("the node '%s' at offset %llu %s"), *Document.GetNodePath(Node), Offset, *Reason)
                         : FString::Printf(TEXT("at offset %llu, %s"), Offset, *Reason);
        return false;
    }

    uint32 ReadUInt32()
    {
        return bBigEndian ? Reader.ReadUInt32BE() : Reader.ReadUInt32();
    }

    uint64 ReadUInt64()
    {
        return bBigEndian ? Reader.ReadUInt64BE() : Reader.ReadUInt64();
    }

    uint64 ReadCount()
    {
        return bWide ? ReadUInt64() : ReadUInt32();
    }

    bool ReadNode(int32 Parent, int32 Depth, bool& bOutNull)
    {
        const uint64 Start         = Reader.Tell();
        uint64       EndOffset     = ReadCount();
        const uint64 NumProperties = ReadCount();
        const uint64 PropertyBytes = ReadCount();
        const uint8  NameLength    = Reader.ReadUInt8();
        if (Reader.HasError())
        {
            return Fail(Parent, Start, FString(TEXT("is cut short where a node record should start")));
        }

        bOutNull = EndOffset == 0 && NumProperties == 0 && NameLength == 0;
        if (bOutNull)
        {
            return true;
        }

        const uint8*  NameBytes = Reader.ReadView(NameLength);
        const FString Name      = NameBytes ? BytesToString(NameBytes, NameLength) : FString();

        // Maya has written nodes with an end of zero, which end after their properties
        if (EndOffset == 0 && PropertyBytes <= Reader.GetRemaining())
        {
            EndOffset = Reader.Tell() + PropertyBytes;
        }

        if (Reader.HasError() || EndOffset < Reader.Tell() || EndOffset > Reader.GetSize())
        {
            return Fail(Parent, Start, FString::Printf(TEXT("has a node record that claims to end at offset %llu, outside its bytes"), EndOffset));
        }

        if (Depth >= MAX_DEPTH)
        {
            return Fail(Parent, Start, FString::Printf(TEXT("nests nodes deeper than %d"), MAX_DEPTH));
        }

        // Each property takes at least two bytes
        const int32 Node = Document.AddNode(Parent, Name);
        if (NumProperties > (EndOffset - Reader.Tell()) / 2)
        {
            return Fail(Node, Start, FString::Printf(TEXT("claims %llu properties, more than its bytes can hold"), NumProperties));
        }

        Document.Nodes[Node].FirstProperty = Document.Properties.Size();
        Document.Nodes[Node].NumProperties = static_cast<int32>(NumProperties);
        for (uint64 Index = 0; Index < NumProperties; ++Index)
        {
            if (!ReadProperty(Node, static_cast<int32>(Index), EndOffset))
            {
                return false;
            }
        }

        // Children run to a null record just before the node's end
        if (Reader.Tell() < EndOffset)
        {
            if (EndOffset - Reader.Tell() < SentinelSize)
            {
                return Fail(Node, Reader.Tell(), FString::Printf(TEXT("ends %llu bytes after its properties, too few for the null record that closes its children"), EndOffset - Reader.Tell()));
            }

            while (Reader.Tell() < EndOffset - SentinelSize)
            {
                bool bNull = false;
                const uint64 ChildStart = Reader.Tell();
                if (!ReadNode(Node, Depth + 1, bNull))
                {
                    return false;
                }

                if (bNull)
                {
                    return Fail(Node, ChildStart, FString(TEXT("has a null record before the end of its children")));
                }
            }

            const uint8* Sentinel = Reader.ReadView(SentinelSize);
            for (uint64 Index = 0; Sentinel && Index < SentinelSize; ++Index)
            {
                Sentinel = Sentinel[Index] == 0 ? Sentinel : nullptr;
            }

            if (!Sentinel)
            {
                return Fail(Node, EndOffset - SentinelSize, FString(TEXT("doesn't close its children with a null record")));
            }
        }

        if (Reader.Tell() != EndOffset)
        {
            return Fail(Node, Start, FString::Printf(TEXT("claims to end at offset %llu but its contents end at %llu"), EndOffset, Reader.Tell()));
        }

        return true;
    }

    bool ReadProperty(int32 Node, int32 Index, uint64 EndOffset)
    {
        const uint64 Start = Reader.Tell();
        FFBXProperty Property;
        Property.Type = static_cast<EFBXPropertyType>(Reader.ReadUInt8());
        switch (Property.Type)
        {
            case EFBXPropertyType::Int8:   Property.Integer = Reader.ReadInt8();  break;
            case EFBXPropertyType::Int16:  Property.Integer = bBigEndian ? Reader.ReadInt16BE() : Reader.ReadInt16(); break;
            case EFBXPropertyType::Bool:   Property.Integer = Reader.ReadUInt8(); break;
            case EFBXPropertyType::Char:   Property.Integer = Reader.ReadUInt8(); break;
            case EFBXPropertyType::Int32:  Property.Integer = static_cast<int32>(ReadUInt32()); break;
            case EFBXPropertyType::Int64:  Property.Integer = static_cast<int64>(ReadUInt64()); break;
            case EFBXPropertyType::Float:  Property.Number  = bBigEndian ? Reader.ReadFloatBE() : Reader.ReadFloat(); break;
            case EFBXPropertyType::Double: Property.Number  = bBigEndian ? Reader.ReadDoubleBE() : Reader.ReadDouble(); break;

            case EFBXPropertyType::String:
            case EFBXPropertyType::Raw:
            {
                Property.Size   = ReadUInt32();
                Property.Offset = Reader.Tell();
                Property.Buffer = FILE_BUFFER;
                if (Property.Type == EFBXPropertyType::String && Property.Size > MAX_PROPERTY_BYTES)
                {
                    return Fail(Node, Start, FString::Printf(TEXT("has property %d, a string of %llu bytes, more than the reader can hold"), Index, Property.Size));
                }

                if (!Reader.Skip(Property.Size))
                {
                    return Fail(Node, Start, FString::Printf(TEXT("has property %d of %llu bytes, past the end of the file"), Index, Property.Size));
                }

                break;
            }

            case EFBXPropertyType::BoolArray: case EFBXPropertyType::ByteArray: case EFBXPropertyType::Int32Array: case EFBXPropertyType::Int64Array:
            case EFBXPropertyType::FloatArray: case EFBXPropertyType::DoubleArray:
            {
                if (!ReadArray(Node, Index, Start, Property))
                {
                    return false;
                }

                break;
            }

            default:
            {
                return Fail(Node, Start, FString::Printf(TEXT("has property %d of the unknown type '%c' (%u)"), Index, static_cast<char>(Property.Type), static_cast<uint32>(Property.Type)));
            }
        }

        if (Reader.HasError() || Reader.Tell() > EndOffset)
        {
            return Fail(Node, Start, FString::Printf(TEXT("has property %d past the end of the node"), Index));
        }

        Document.Properties.Add(Property);
        return true;
    }

    bool ReadArray(int32 Node, int32 Index, uint64 Start, FFBXProperty& Property)
    {
        const uint64 Count      = ReadUInt32();
        const uint32 Encoding   = ReadUInt32();
        const uint64 StoredSize = ReadUInt32();
        const uint64 Size       = Count * GetElementSize(Property.Type);
        if (Size > MAX_PROPERTY_BYTES)
        {
            return Fail(Node, Start, FString::Printf(TEXT("has array property %d of %llu elements, more than the reader can hold"), Index, Count));
        }

        const uint8* Stored = Reader.ReadView(StoredSize);
        if (!Stored)
        {
            return Fail(Node, Start, FString::Printf(TEXT("has array property %d of %llu bytes, past the end of the file"), Index, StoredSize));
        }

        Property.Count = static_cast<int64>(Count);
        Property.Size  = Size;
        if (Encoding == 0)
        {
            if (StoredSize != Size)
            {
                return Fail(Node, Start, FString::Printf(TEXT("has array property %d of %llu elements stored in %llu bytes, which should be %llu"), Index, Count, StoredSize, Size));
            }

            Property.Buffer = FILE_BUFFER;
            Property.Offset = Stored - Reader.GetData();
            if (bBigEndian)
            {
                TurnAround(Stored, Property);
            }

            return true;
        }

        if (Encoding != 1)
        {
            return Fail(Node, Start, FString::Printf(TEXT("has array property %d of the unknown encoding %u"), Index, Encoding));
        }

        if (Size > StoredSize * MAX_DEFLATE_RATIO + 64)
        {
            return Fail(Node, Start, FString::Printf(TEXT("has array property %d of %llu elements, more than its %llu deflated bytes can hold"), Index, Count, StoredSize));
        }

        // Inflated here only to check it, into scratch the next array reuses; it's inflated again where it's read
        Scratch.Resize(static_cast<int64>(Size));
        if (Size > 0 && !Inflate::DecompressZlib(Stored, StoredSize, Scratch.Data(), Size))
        {
            return Fail(Node, Start, FString::Printf(TEXT("has array property %d whose %llu deflated bytes don't inflate to its %llu elements"), Index, StoredSize, Count));
        }

        if (bBigEndian)
        {
            TurnAround(Scratch.Data(), Property);
            return true;
        }

        Property.Buffer     = FILE_BUFFER;
        Property.Offset     = Stored - Reader.GetData();
        Property.bDeflated  = true;
        Property.StoredSize = StoredSize;
        return true;
    }

    // A big-endian file's array, its elements turned around in a buffer of its own
    void TurnAround(const uint8* Bytes, FFBXProperty& Property)
    {
        const int64 Size        = static_cast<int64>(Property.Size);
        const int64 ElementSize = GetElementSize(Property.Type);
        TArray64<uint8> Turned;
        Turned.Resize(Size);
        for (int64 Index = 0; Index < Size; ++Index)
        {
            const int64 InElement = Index % ElementSize;
            Turned[Index] = Bytes[Index - InElement + (ElementSize - 1 - InElement)];
        }

        Property.Buffer = Document.Buffers.Size();
        Property.Offset = 0;
        Document.Buffers.Add(::Move(Turned));
    }

    // The footer FBX writes after the last null record: an identifier, padding, the version, 120 zeros and a fixed magic
    void ReadFooter()
    {
        const uint64 Size = Reader.GetSize();
        const uint8* Data = Reader.GetData();
        if (Size < Reader.Tell() + sizeof(FOOTER_MAGIC) + FOOTER_ZEROS + sizeof(uint32) || Memory::Memcmp(Data + Size - sizeof(FOOTER_MAGIC), FOOTER_MAGIC, sizeof(FOOTER_MAGIC)) != 0)
        {
            return;
        }

        const uint64 VersionOffset = Size - sizeof(FOOTER_MAGIC) - FOOTER_ZEROS - sizeof(uint32);
        for (uint64 Index = VersionOffset + sizeof(uint32); Index < Size - sizeof(FOOTER_MAGIC); ++Index)
        {
            if (Data[Index] != 0)
            {
                return;
            }
        }

        FBinaryReader VersionReader(Data + VersionOffset, sizeof(uint32));
        Document.bHasFooter    = true;
        Document.FooterVersion = bBigEndian ? VersionReader.ReadUInt32BE() : VersionReader.ReadUInt32();
    }

    FFBXDocument&   Document;
    FString&        Error;
    FBinaryReader   Reader;
    TArray64<uint8> Scratch;
    uint64          SentinelSize = 13;
    bool            bWide        = false;
    bool            bBigEndian   = false;
};

enum class EFBXToken : uint8
{
    End,
    Newline,
    Key,
    String,
    Number,
    Word,
    Comma,
    Open,
    Close,
    Star,
};

struct FFBXToken
{
    EFBXToken Type   = EFBXToken::End;
    uint64    Start  = 0;
    uint64    Length = 0;
    int32     Line   = 1;
};

// Reads ASCII FBX into a document: integers become Int64, other numbers Double, quoted text String, a bare letter a Char, and arrays
// Int64Array or DoubleArray by what they hold
class FFBXTextParser
{
public:
    FFBXTextParser(FFBXDocument& InDocument, FString& InError)
        : Document(InDocument)
        , Error(InError)
        , Text(reinterpret_cast<const char*>(InDocument.Buffers[FILE_BUFFER].Data()))
        , Size(static_cast<uint64>(InDocument.Buffers[FILE_BUFFER].Size()))
    {
        Document.Buffers.Emplace();
        if (Size >= 3 && static_cast<uint8>(Text[0]) == 0xEF && static_cast<uint8>(Text[1]) == 0xBB && static_cast<uint8>(Text[2]) == 0xBF)
        {
            Position = 3;
        }
    }

    bool Parse()
    {
        ReadVersionComment();
        if (!ParseNodes(0, 0, false))
        {
            return false;
        }

        // The version FBXHeaderExtension declares outranks the comment's
        const int32 Header      = Document.FindChild(0, TEXT("FBXHeaderExtension"));
        const int32 VersionNode = Header >= 0 ? Document.FindChild(Header, TEXT("FBXVersion")) : -1;
        if (VersionNode >= 0 && Document.Nodes[VersionNode].NumProperties > 0)
        {
            Document.Version = static_cast<uint32>(Document.GetInteger(Document.GetProperty(Document.Nodes[VersionNode], 0)));
        }

        return true;
    }

private:
    static bool IsNameChar(char Char)
    {
        return (Char >= 'a' && Char <= 'z') || (Char >= 'A' && Char <= 'Z') || (Char >= '0' && Char <= '9') || Char == '_' || Char == '|' || Char == '-' || Char == '.' ||
               static_cast<uint8>(Char) >= 0x80;
    }

    bool Fail(int32 Node, int32 AtLine, const FString& Reason)
    {
        Error = Node > 0 ? FString::Printf(TEXT("line %d, in the node '%s', %s"), AtLine, *Document.GetNodePath(Node), *Reason) : FString::Printf(TEXT("line %d, %s"), AtLine, *Reason);
        return false;
    }

    // "; FBX 7.3.0 project file" gives 7300
    void ReadVersionComment()
    {
        uint64 Cursor = Position;
        while (Cursor < Size && (Text[Cursor] == ' ' || Text[Cursor] == '\t' || Text[Cursor] == '\r' || Text[Cursor] == '\n'))
        {
            ++Cursor;
        }

        static constexpr char Prefix[] = "; FBX ";
        if (Size - Cursor < sizeof(Prefix) - 1 || Memory::Memcmp(Text + Cursor, Prefix, sizeof(Prefix) - 1) != 0)
        {
            return;
        }

        Cursor += sizeof(Prefix) - 1;
        uint32 Parts[3] = {};
        for (int32 Part = 0; Part < 3 && Cursor < Size; ++Part)
        {
            while (Cursor < Size && Text[Cursor] >= '0' && Text[Cursor] <= '9')
            {
                Parts[Part] = Parts[Part] * 10 + (Text[Cursor++] - '0');
            }

            if (Cursor < Size && Text[Cursor] == '.')
            {
                ++Cursor;
            }
            else
            {
                break;
            }
        }

        Document.Version = Parts[0] * 1000 + Parts[1] * 100 + Parts[2] * 10;
    }

    FFBXToken ReadToken()
    {
        while (Position < Size)
        {
            const char Char = Text[Position];
            if (Char == ' ' || Char == '\t' || Char == '\r')
            {
                ++Position;
            }
            else if (Char == ';')
            {
                while (Position < Size && Text[Position] != '\n')
                {
                    ++Position;
                }
            }
            else
            {
                break;
            }
        }

        FFBXToken Token;
        Token.Start = Position;
        Token.Line  = Line;
        if (Position >= Size)
        {
            return Token;
        }

        const char Char = Text[Position];
        Token.Length = 1;
        switch (Char)
        {
            case '\n': ++Position; ++Line; Token.Type = EFBXToken::Newline; return Token;
            case ',':  ++Position; Token.Type = EFBXToken::Comma; return Token;
            case '{':  ++Position; Token.Type = EFBXToken::Open; return Token;
            case '}':  ++Position; Token.Type = EFBXToken::Close; return Token;
            case '*':  ++Position; Token.Type = EFBXToken::Star; return Token;
            default:   break;
        }

        if (Char == '"')
        {
            ++Position;
            Token.Type  = EFBXToken::String;
            Token.Start = Position;
            while (Position < Size && Text[Position] != '"')
            {
                Line += Text[Position] == '\n' ? 1 : 0;
                ++Position;
            }

            Token.Length = Position - Token.Start;
            if (Position >= Size)
            {
                Token.Type = EFBXToken::End;
                TokenError = FString(TEXT("has a string without its closing quote"));
                return Token;
            }

            // MotionBuilder quotes the names of nodes that have spaces in them
            ++Position;
            if (Position < Size && Text[Position] == ':')
            {
                ++Position;
                Token.Type = EFBXToken::Key;
            }

            return Token;
        }

        // A number: digits with an optional sign, point and exponent, or one of the spellings of infinity and what isn't a number
        if ((Char >= '0' && Char <= '9') || Char == '-' || Char == '+' || Char == '.')
        {
            Token.Type = EFBXToken::Number;
            ++Position;
            while (Position < Size && ((Text[Position] >= '0' && Text[Position] <= '9') || Text[Position] == '.' || Text[Position] == 'e' || Text[Position] == 'E' ||
                                       Text[Position] == '#' || Text[Position] == '+' || Text[Position] == '-' || (Text[Position] >= 'A' && Text[Position] <= 'Z') ||
                                       (Text[Position] >= 'a' && Text[Position] <= 'z')))
            {
                ++Position;
            }

            SkipBrackets();
            Token.Length = Position - Token.Start;
            return Token;
        }

        if (IsNameChar(Char))
        {
            while (Position < Size && IsNameChar(Text[Position]))
            {
                ++Position;
            }

            Token.Length = Position - Token.Start;
            Token.Type   = EFBXToken::Word;
            if (Position < Size && Text[Position] == ':')
            {
                ++Position;
                Token.Type = EFBXToken::Key;
                return Token;
            }

            double Unused = 0.0;
            if (ParseSpecialNumber(Text + Token.Start, Text + Position, Unused))
            {
                SkipBrackets();
                Token.Length = Position - Token.Start;
                Token.Type   = EFBXToken::Number;
            }

            return Token;
        }

        Token.Type   = EFBXToken::End;
        Token.Length = 0;
        TokenError   = FString::Printf(TEXT("has a character that can't start a token ('%c')"), Char);
        return Token;
    }

    // What kind of not-a-number a number is, "(ind)" or "(snan)", which is part of it
    void SkipBrackets()
    {
        uint64 End = Position + 1;
        while (Position < Size && Text[Position] == '(' && End < Size && ((Text[End] >= '0' && Text[End] <= '9') || (Text[End] >= 'A' && Text[End] <= 'Z') || (Text[End] >= 'a' && Text[End] <= 'z')))
        {
            ++End;
        }

        Position = Position < Size && Text[Position] == '(' && End < Size && Text[End] == ')' ? End + 1 : Position;
    }

    FFBXToken PeekToken()
    {
        const uint64 SavedPosition = Position;
        const int32  SavedLine     = Line;
        const FFBXToken Token = ReadToken();
        Position = SavedPosition;
        Line     = SavedLine;
        return Token;
    }

    // The next token past line ends
    FFBXToken PeekPastNewlines()
    {
        const uint64 SavedPosition = Position;
        const int32  SavedLine     = Line;
        FFBXToken Token = ReadToken();
        while (Token.Type == EFBXToken::Newline)
        {
            Token = ReadToken();
        }

        Position = SavedPosition;
        Line     = SavedLine;
        return Token;
    }

    FFBXToken ReadPastNewlines()
    {
        FFBXToken Token = ReadToken();
        while (Token.Type == EFBXToken::Newline)
        {
            Token = ReadToken();
        }

        return Token;
    }

    FString GetText(const FFBXToken& Token) const
    {
        return BytesToString(reinterpret_cast<const uint8*>(Text + Token.Start), Token.Length);
    }

    // A number token as an integer, or as a double when it has a point, an exponent or an infinity, or doesn't fit
    bool ParseNumber(const FFBXToken& Token, bool& bOutInteger, int64& OutInteger, double& OutDouble) const
    {
        char Buffer[128];
        if (Token.Length >= sizeof(Buffer))
        {
            return false;
        }

        // A plain decimal integer or number, as almost every value is, read where it lies: std::from_chars gives what strtoll and strtod
        // give for it, correctly rounded. Anything else, such as a leading plus or a #INF, is read below
        const char* const First = Text + Token.Start;
        const char* const Last  = First + Token.Length;
        if (Token.Length > 0 && ((First[0] >= '0' && First[0] <= '9') || First[0] == '-' || First[0] == '.'))
        {
            int64                        Integer       = 0;
            const std::from_chars_result IntegerResult = std::from_chars(First, Last, Integer);
            if (IntegerResult.ec == std::errc() && IntegerResult.ptr == Last)
            {
                bOutInteger = true;
                OutInteger  = Integer;
                return true;
            }

            double                       Number       = 0.0;
            const std::from_chars_result NumberResult = std::from_chars(First, Last, Number, std::chars_format::general);
            if (NumberResult.ec == std::errc() && NumberResult.ptr == Last)
            {
                bOutInteger = false;
                OutDouble   = Number;
                return true;
            }
        }

        Memory::Memcpy(Buffer, Text + Token.Start, Token.Length);
        Buffer[Token.Length] = 0;

        bOutInteger = false;
        if (ParseSpecialNumber(First, Last, OutDouble))
        {
            return true;
        }

        char* End = nullptr;
        bOutInteger = !std::strpbrk(Buffer, ".eEiInN");
        if (bOutInteger)
        {
            errno = 0;
            OutInteger = std::strtoll(Buffer, &End, 10);
            if (End && *End == 0 && errno == 0)
            {
                return true;
            }

            bOutInteger = false;
        }

        OutDouble = std::strtod(Buffer, &End);
        return End && *End == 0 && End != Buffer;
    }

    // Quoted text as the FBX SDK unescapes it: &quot; for a quote, &lf; and &cr; for line ends
    void AddString(FFBXProperty& Property, const FFBXToken& Token)
    {
        TArray64<uint8>& Strings = Document.Buffers[TEXT_BUFFER];
        Property.Type   = EFBXPropertyType::String;
        Property.Buffer = TEXT_BUFFER;
        Property.Offset = Strings.Size();
        for (uint64 Index = Token.Start; Index < Token.Start + Token.Length; ++Index)
        {
            bool bEscaped = false;
            for (int32 Escape = 0; Escape < 3 && !bEscaped && Text[Index] == '&'; ++Escape)
            {
                const uint64 Length = std::strlen(TEXT_ESCAPES[Escape][0]);
                if (Index + Length <= Token.Start + Token.Length && Memory::Memcmp(Text + Index, TEXT_ESCAPES[Escape][0], Length) == 0)
                {
                    Strings.Add(static_cast<uint8>(TEXT_ESCAPES[Escape][1][0]));
                    Index += Length - 1;
                    bEscaped = true;
                }
            }

            if (!bEscaped)
            {
                Strings.Add(static_cast<uint8>(Text[Index]));
            }
        }

        Property.Size = Strings.Size() - Property.Offset;
    }

    bool AddValue(int32 Node, const FFBXToken& Token)
    {
        FFBXProperty Property;
        if (Token.Type == EFBXToken::String)
        {
            AddString(Property, Token);
        }
        else if (Token.Type == EFBXToken::Number)
        {
            bool bInteger = false;
            if (!ParseNumber(Token, bInteger, Property.Integer, Property.Number))
            {
                return Fail(Node, Token.Line, FString::Printf(TEXT("'%s' isn't a number"), *GetText(Token)));
            }

            Property.Type = bInteger ? EFBXPropertyType::Int64 : EFBXPropertyType::Double;
        }
        else if (Token.Type == EFBXToken::Word && Token.Length == 1)
        {
            Property.Type    = EFBXPropertyType::Char;
            Property.Integer = static_cast<uint8>(Text[Token.Start]);
        }
        else if (Token.Type == EFBXToken::Word)
        {
            AddString(Property, Token);
        }
        else
        {
            return Fail(Node, Token.Line, FString(TEXT("has something that isn't a value where a value should be")));
        }

        Document.Properties.Add(Property);
        ++Document.Nodes[Node].NumProperties;
        return true;
    }

    // "*N { a: v, v, ... }", the values numbers across any lines, N of them
    bool ParseArray(int32 Node)
    {
        const FFBXToken CountToken = ReadToken();
        bool   bInteger = false;
        int64  Declared = 0;
        double Unused   = 0.0;
        if (CountToken.Type != EFBXToken::Number || !ParseNumber(CountToken, bInteger, Declared, Unused) || !bInteger || Declared < 0 ||
            static_cast<uint64>(Declared) > Math::Min((Size - Position) / 2 + 1, MAX_PROPERTY_BYTES / 8))
        {
            return Fail(Node, CountToken.Line, FString(TEXT("has an array whose length isn't a count its text can hold")));
        }

        const FFBXToken Open = ReadPastNewlines();
        const FFBXToken Key  = ReadPastNewlines();
        if (Open.Type != EFBXToken::Open || Key.Type != EFBXToken::Key || GetText(Key) != TEXT("a"))
        {
            return Fail(Node, Open.Line, FString(TEXT("has an array that doesn't open with \"{ a:\"")));
        }

        TArray<int64>  Integers;
        TArray<double> Doubles;
        Integers.Reserve(static_cast<int32>(Declared));
        Doubles.Reserve(static_cast<int32>(Declared));
        bool bAllIntegers = true;
        bool bExpectValue = true;
        while (true)
        {
            const FFBXToken Token = ReadPastNewlines();
            if (Token.Type == EFBXToken::Close)
            {
                break;
            }

            if (Token.Type == EFBXToken::Comma && !bExpectValue)
            {
                bExpectValue = true;
                continue;
            }

            int64  Integer = 0;
            double Number  = 0.0;
            if (!bExpectValue || Token.Type != EFBXToken::Number || !ParseNumber(Token, bInteger, Integer, Number))
            {
                return Fail(Node, Token.Line, FString(TEXT("has an array with something other than numbers separated by commas")));
            }

            if (Integers.Size() >= Declared)
            {
                return Fail(Node, Token.Line, FString::Printf(TEXT("has an array of more values than the %lld it declares"), Declared));
            }

            bAllIntegers = bAllIntegers && bInteger;
            Integers.Add(bInteger ? Integer : 0);
            Doubles.Add(bInteger ? static_cast<double>(Integer) : Number);
            bExpectValue = false;
        }

        if (Integers.Size() != Declared)
        {
            return Fail(Node, Line, FString::Printf(TEXT("has an array of %d values where it declares %lld"), Integers.Size(), Declared));
        }

        FFBXProperty Property;
        Property.Type   = bAllIntegers ? EFBXPropertyType::Int64Array : EFBXPropertyType::DoubleArray;
        Property.Count  = Declared;
        Property.Size   = static_cast<uint64>(Declared) * 8;
        Property.Buffer = Document.Buffers.Size();
        TArray64<uint8>& Bytes = Document.Buffers.Emplace();
        Bytes.Resize(static_cast<int64>(Property.Size));
        if (Property.Size > 0)
        {
            Memory::Memcpy(Bytes.Data(), bAllIntegers ? static_cast<const void*>(Integers.Data()) : static_cast<const void*>(Doubles.Data()), Property.Size);
        }

        Document.Properties.Add(Property);
        ++Document.Nodes[Node].NumProperties;
        return true;
    }

    // A node's values to the end of its line, a value list going on past a line that ends with a comma or one that starts with one, and
    // starting on the next line when that starts with a value, as Blender's version 6 keys do; then its block of children when it has one
    bool ParseValues(int32 Node, int32 Depth)
    {
        Document.Nodes[Node].FirstProperty = Document.Properties.Size();
        bool bExpectValue = false;
        while (true)
        {
            FFBXToken Token = PeekToken();
            if (Token.Type == EFBXToken::Newline)
            {
                const FFBXToken Next = PeekPastNewlines();
                const bool bFirstValue = Document.Nodes[Node].NumProperties == 0 &&
                                         (Next.Type == EFBXToken::String || Next.Type == EFBXToken::Number || Next.Type == EFBXToken::Word || Next.Type == EFBXToken::Star);
                if (!bExpectValue && !bFirstValue && Next.Type != EFBXToken::Comma && Next.Type != EFBXToken::Open)
                {
                    ReadToken();
                    return true;
                }

                while (PeekToken().Type == EFBXToken::Newline)
                {
                    ReadToken();
                }

                continue;
            }

            if (Token.Type == EFBXToken::End || Token.Type == EFBXToken::Close)
            {
                return !bExpectValue || Fail(Node, Token.Line, FString(TEXT("ends its values with a comma")));
            }

            ReadToken();
            if (Token.Type == EFBXToken::Open)
            {
                return bExpectValue ? Fail(Node, Token.Line, FString(TEXT("ends its values with a comma"))) : ParseNodes(Node, Depth + 1, true);
            }

            // The FBX SDK starts a video's embedded content with an empty value, "Content: ," before the base64 text
            if (Token.Type == EFBXToken::Comma)
            {
                bExpectValue = true;
                continue;
            }

            if (!bExpectValue && Document.Nodes[Node].NumProperties > 0)
            {
                return Fail(Node, Token.Line, FString(TEXT("has two values without a comma between them")));
            }

            if (Token.Type == EFBXToken::Star ? !ParseArray(Node) : !AddValue(Node, Token))
            {
                return false;
            }

            bExpectValue = false;
        }
    }

    bool ParseNodes(int32 Parent, int32 Depth, bool bInBlock)
    {
        if (Depth >= MAX_DEPTH)
        {
            return Fail(Parent, Line, FString::Printf(TEXT("nests nodes deeper than %d"), MAX_DEPTH));
        }

        while (true)
        {
            const FFBXToken Token = ReadPastNewlines();
            if (!TokenError.IsEmpty())
            {
                return Fail(Parent, Token.Line, TokenError);
            }

            if (Token.Type == EFBXToken::End)
            {
                return !bInBlock || Fail(Parent, Token.Line, FString(TEXT("ends before the block's closing brace")));
            }

            if (Token.Type == EFBXToken::Close)
            {
                return bInBlock || Fail(Parent, Token.Line, FString(TEXT("has a closing brace with no block open")));
            }

            if (Token.Type != EFBXToken::Key)
            {
                return Fail(Parent, Token.Line, FString::Printf(TEXT("has '%s' where a node's name should be"), *GetText(Token)));
            }

            const FString Name = GetText(Token);
            const int32   Node = Document.AddNode(Parent, Name);
            if (!ParseValues(Node, Depth) || !TokenError.IsEmpty())
            {
                return TokenError.IsEmpty() ? false : Fail(Node, Line, TokenError);
            }
        }
    }

    FFBXDocument& Document;
    FString&      Error;
    const char*   Text;
    uint64        Size;
    uint64        Position = 0;
    int32         Line     = 1;

    /** @brief Why the last token read can't be one, or empty */
    FString       TokenError;
};

bool FFBXDocument::IsBinary(const uint8* Data, uint64 Size)
{
    return Size >= sizeof(BINARY_MAGIC) + sizeof(uint8) + sizeof(uint32) && Memory::Memcmp(Data, BINARY_MAGIC, sizeof(BINARY_MAGIC)) == 0 &&
           Data[sizeof(BINARY_MAGIC)] <= 1;
}

bool FFBXDocument::IsASCII(const uint8* Data, uint64 Size)
{
    uint64 Position = Size >= 3 && Data[0] == 0xEF && Data[1] == 0xBB && Data[2] == 0xBF ? 3 : 0;
    while (Position < Size && (Data[Position] == ' ' || Data[Position] == '\t' || Data[Position] == '\r' || Data[Position] == '\n'))
    {
        ++Position;
    }

    static constexpr char Comment[] = "; FBX";
    static constexpr char Header[]  = "FBXHeaderExtension:";
    return (Size - Position >= sizeof(Comment) - 1 && Memory::Memcmp(Data + Position, Comment, sizeof(Comment) - 1) == 0) ||
           (Size - Position >= sizeof(Header) - 1 && Memory::Memcmp(Data + Position, Header, sizeof(Header) - 1) == 0);
}

FFBXDocument::FFBXDocument() = default;

FFBXDocument::~FFBXDocument() = default;

bool FFBXDocument::Read(TArray64<uint8>&& FileBytes, FString& OutError)
{
    TRACE_SCOPE(TEXT("FBX: parse"));
    Nodes.Clear();
    Properties.Clear();
    Buffers.Clear();
    InflatedArrays.Reset();
    Version       = 0;
    FooterVersion = 0;
    bHasFooter    = false;
    bBinary       = IsBinary(FileBytes.Data(), static_cast<uint64>(FileBytes.Size()));
    Buffers.Add(::Move(FileBytes));
    AddNode(-1, FString());

    if (bBinary)
    {
        FFBXBinaryParser Parser(*this, OutError);
        return Parser.Parse();
    }

    FFBXTextParser Parser(*this, OutError);
    return Parser.Parse();
}

int32 FFBXDocument::FindChild(int32 Parent, const CHAR_T* Name) const
{
    for (int32 Child = Nodes[Parent].FirstChild; Child >= 0; Child = Nodes[Child].NextSibling)
    {
        if (Nodes[Child].Name == Name)
        {
            return Child;
        }
    }

    return -1;
}

FString FFBXDocument::GetNodePath(int32 Index) const
{
    FString Path;
    for (int32 Node = Index; Node > 0; Node = Nodes[Node].Parent)
    {
        Path = Path.IsEmpty() ? Nodes[Node].Name : Nodes[Node].Name + TEXT(" > ") + Path;
    }

    return Path;
}

const uint8* FFBXDocument::GetBytes(const FFBXProperty& Property) const
{
    if (!Property.bDeflated)
    {
        return Buffers[Property.Buffer].Data() + Property.Offset;
    }

    // Each array inflated checked when it was read, so this one inflates; were it to fail, it reads as zeros
    TUniquePtr<TArray64<uint8>>& Inflated = InflatedArrays.FindOrAdd(Property.Offset);
    if (!Inflated)
    {
        Inflated = MakeUniquePtr<TArray64<uint8>>();
        Inflated->Reset(static_cast<int64>(Property.Size), 0);
        if (Property.Size > 0 && !Inflate::DecompressZlib(Buffers[FILE_BUFFER].Data() + Property.Offset, Property.StoredSize, Inflated->Data(), Property.Size))
        {
            Inflated->Reset(static_cast<int64>(Property.Size), 0);
        }
    }

    return Inflated->Data();
}

FString FFBXDocument::GetString(const FFBXProperty& Property) const
{
    return IsStringType(Property.Type) && Property.Size <= MAX_PROPERTY_BYTES ? BytesToString(GetBytes(Property), Property.Size) : FString();
}

int64 FFBXDocument::GetInteger(const FFBXProperty& Property) const
{
    if (Property.Type == EFBXPropertyType::Float || Property.Type == EFBXPropertyType::Double)
    {
        return TruncateNumber<int64>(Property.Number);
    }

    return IsStringType(Property.Type) || IsArrayType(Property.Type) ? 0 : Property.Integer;
}

double FFBXDocument::GetNumber(const FFBXProperty& Property) const
{
    if (Property.Type == EFBXPropertyType::Float || Property.Type == EFBXPropertyType::Double)
    {
        return Property.Number;
    }

    return IsStringType(Property.Type) || IsArrayType(Property.Type) ? 0.0 : static_cast<double>(Property.Integer);
}

// Count elements of SourceType from Bytes, each converted to ElementType
template<typename SourceType, typename ElementType>
static void ConvertElements(const uint8* Bytes, int64 Count, ElementType* OutValues)
{
    for (int64 Index = 0; Index < Count; ++Index)
    {
        SourceType Value{};
        Memory::Memcpy(&Value, Bytes + Index * static_cast<int64>(sizeof(SourceType)), sizeof(SourceType));
        if constexpr (TIsFloatingPoint<SourceType>::Value && !TIsFloatingPoint<ElementType>::Value)
        {
            OutValues[Index] = TruncateNumber<ElementType>(static_cast<double>(Value));
        }
        else
        {
            OutValues[Index] = static_cast<ElementType>(Value);
        }
    }
}

template<typename ElementType>
bool FFBXDocument::ConvertArray(const FFBXProperty& Property, TArray<ElementType>& OutValues) const
{
    if (!IsArrayType(Property.Type))
    {
        return false;
    }

    // A deflated array is inflated for this read alone
    TArray64<uint8> Inflated;
    const uint8*    Bytes = nullptr;
    if (Property.bDeflated)
    {
        Inflated.Resize(static_cast<int64>(Property.Size));
        if (Property.Size > 0 && !Inflate::DecompressZlib(Buffers[FILE_BUFFER].Data() + Property.Offset, Property.StoredSize, Inflated.Data(), Property.Size))
        {
            return false;
        }

        Bytes = Inflated.Data();
    }
    else
    {
        Bytes = GetBytes(Property);
    }

    OutValues.Resize(static_cast<int32>(Property.Count));
    switch (Property.Type)
    {
        case EFBXPropertyType::BoolArray: case EFBXPropertyType::ByteArray: ConvertElements<uint8>(Bytes, Property.Count, OutValues.Data());  break;
        case EFBXPropertyType::Int32Array:                                  ConvertElements<int32>(Bytes, Property.Count, OutValues.Data());  break;
        case EFBXPropertyType::FloatArray:                                  ConvertElements<float>(Bytes, Property.Count, OutValues.Data());  break;
        case EFBXPropertyType::Int64Array:                                  ConvertElements<int64>(Bytes, Property.Count, OutValues.Data());  break;
        default:                                                            ConvertElements<double>(Bytes, Property.Count, OutValues.Data()); break;
    }

    return true;
}

bool FFBXDocument::GetArray(const FFBXProperty& Property, TArray<double>& OutValues) const
{
    return ConvertArray(Property, OutValues);
}

bool FFBXDocument::GetArray(const FFBXProperty& Property, TArray<float>& OutValues) const
{
    return ConvertArray(Property, OutValues);
}

bool FFBXDocument::GetArray(const FFBXProperty& Property, TArray<int64>& OutValues) const
{
    return ConvertArray(Property, OutValues);
}

bool FFBXDocument::GetArray(const FFBXProperty& Property, TArray<int32>& OutValues) const
{
    return ConvertArray(Property, OutValues);
}

int32 FFBXDocument::AddNode(int32 Parent, const FString& Name)
{
    const int32 Index = Nodes.Size();
    FFBXNode& Node = Nodes.Emplace();
    Node.Name          = Name;
    Node.Parent        = Parent;
    Node.FirstProperty = Properties.Size();
    if (Parent >= 0)
    {
        FFBXNode& ParentNode = Nodes[Parent];
        if (ParentNode.LastChild >= 0)
        {
            Nodes[ParentNode.LastChild].NextSibling = Index;
        }
        else
        {
            ParentNode.FirstChild = Index;
        }

        ParentNode.LastChild = Index;
        ++ParentNode.NumChildren;
    }

    return Index;
}
