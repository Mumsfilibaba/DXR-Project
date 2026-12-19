#include "SourceFormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <SourceFormats/FBX.h>
#include <SourceFormats/FBXScene.h>

#include "TestCommon/TestMacros.h"

#include <cmath>
#include <cstring>

// FBX documents checked against Blender's FBX parser (io_scene_fbx/parse_fbx.py) for binary files written by Blender's FBX writer at every
// version (write_fbx_fixtures.py) and for the sample scenes' files (write_fbx_scene_digests.py), against hand-made ASCII files
// (write_fbx_ascii_fixtures.py), and against damaged files built here

static FString GetFBXFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/FBX/") + Name;
}

static bool LoadBytes(const FString& Path, TArray<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Path);
    return FileHandle && File::ReadFile(FileHandle.Get(), OutBytes);
}

static FString ToHex(const uint8* Bytes, uint64 Count)
{
    static constexpr const CHAR_T* Digits = TEXT("0123456789abcdef");
    FString Hex;
    for (uint64 Index = 0; Index < Count; ++Index)
    {
        Hex.Append(Digits[Bytes[Index] >> 4]);
        Hex.Append(Digits[Bytes[Index] & 15]);
    }

    return Hex;
}

// A double against the JSON's number, or its "inf", "-inf" or "nan"
static bool MatchesNumber(double Value, const FJsonValue& Expected)
{
    if (Expected.IsString())
    {
        const FString Special = Expected.GetStringOr(TEXT(""));
        return Special == TEXT("nan") ? std::isnan(Value) : std::isinf(Value) && (Value < 0.0) == (Special == TEXT("-inf"));
    }

    return Value == Expected.GetDoubleOr(std::nan(""));
}

static bool MatchesProperty(const FFBXDocument& Document, const FFBXProperty& Property, const FJsonValue& Expected)
{
    const FString Type = Expected[0].GetStringOr(TEXT(""));
    const FJsonValue& Value = Expected[1];
    if (Type.Length() != 1 || static_cast<CHAR_T>(Property.Type) != Type[0])
    {
        return false;
    }

    switch (Property.Type)
    {
        case EFBXPropertyType::Int8: case EFBXPropertyType::Int16: case EFBXPropertyType::Int32: case EFBXPropertyType::Int64: case EFBXPropertyType::Char:
            return Property.Integer == Value.GetInt64Or(Property.Integer + 1);

        case EFBXPropertyType::Bool:
            return (Property.Integer != 0) == Value.GetBoolOr(Property.Integer == 0);

        case EFBXPropertyType::Float: case EFBXPropertyType::Double:
            return MatchesNumber(Property.Number, Value);

        case EFBXPropertyType::String: case EFBXPropertyType::Raw:
            return ToHex(Document.GetBytes(Property), Property.Size) == Value.GetStringOr(TEXT("-"));

        default:
        {
            TArray<double> Values;
            TArray<int64>  Integers;
            if (!Document.GetArray(Property, Values) || !Document.GetArray(Property, Integers) || Values.Size() != Value.Num())
            {
                return false;
            }

            const bool bFloats = Property.Type == EFBXPropertyType::FloatArray || Property.Type == EFBXPropertyType::DoubleArray;
            for (int32 Index = 0; Index < Values.Size(); ++Index)
            {
                if (bFloats ? !MatchesNumber(Values[Index], Value[Index]) : Integers[Index] != Value[Index].GetInt64Or(Integers[Index] + 1))
                {
                    return false;
                }
            }

            return true;
        }
    }
}

static bool MatchesNode(const FFBXDocument& Document, int32 Index, const FJsonValue& Expected, FString& OutDifference)
{
    const FFBXNode&   Node     = Document.GetNode(Index);
    const FJsonValue& Props    = *Expected.Find(TEXT("props"));
    const FJsonValue& Children = *Expected.Find(TEXT("children"));
    if (Node.Name != Expected.Find(TEXT("name"))->GetStringOr(TEXT("")) || Node.NumProperties != Props.Num() || Node.NumChildren != Children.Num())
    {
        OutDifference = FString::Printf(TEXT("'%s' has %d properties and %d children where %d and %d are expected"), *Document.GetNodePath(Index), Node.NumProperties, Node.NumChildren, Props.Num(), Children.Num());
        return false;
    }

    for (int32 Property = 0; Property < Props.Num(); ++Property)
    {
        if (!MatchesProperty(Document, Document.GetProperty(Node, Property), Props[Property]))
        {
            OutDifference = FString::Printf(TEXT("'%s' differs in property %d"), *Document.GetNodePath(Index), Property);
            return false;
        }
    }

    int32 Child = Node.FirstChild;
    for (int32 Expect = 0; Expect < Children.Num(); ++Expect, Child = Document.GetNode(Child).NextSibling)
    {
        if (!MatchesNode(Document, Child, Children[Expect], OutDifference))
        {
            return false;
        }
    }

    return true;
}

static bool MatchesTree(const FFBXDocument& Document, const FJsonValue& Expected, FString& OutDifference)
{
    const FJsonValue& Nodes = *Expected.Find(TEXT("nodes"));
    if (Document.GetRoot().NumChildren != Nodes.Num())
    {
        OutDifference = FString::Printf(TEXT("%d top-level nodes where %d are expected"), Document.GetRoot().NumChildren, Nodes.Num());
        return false;
    }

    int32 Child = Document.GetRoot().FirstChild;
    for (int32 Index = 0; Index < Nodes.Num(); ++Index, Child = Document.GetNode(Child).NextSibling)
    {
        if (!MatchesNode(Document, Child, Nodes[Index], OutDifference))
        {
            return false;
        }
    }

    return true;
}

// A matrix against the JSON's sixteen numbers, each within a tolerance of its size
static bool MatchesMatrix(const FDoubleMatrix& Matrix, const FJsonValue& Expected, double Tolerance)
{
    for (int32 Index = 0; Index < 16; ++Index)
    {
        const double Value = Expected[Index].GetDoubleOr(1.0e300);
        if (std::fabs(Matrix.M[Index / 4][Index % 4] - Value) > Tolerance * std::fmax(1.0, std::fabs(Value)))
        {
            return false;
        }
    }

    return true;
}

static bool ReadFixture(const FString& Name, FFBXDocument& OutDocument, FString& OutError)
{
    TArray<uint8> Bytes;
    if (!LoadBytes(GetFBXFixturePath(Name), Bytes))
    {
        OutError = FString(TEXT("the file couldn't be read"));
        return false;
    }

    return OutDocument.Read(::Move(Bytes), OutError);
}

// CRC-32 as zlib computes it
class FCRC32
{
public:
    FCRC32()
    {
        for (uint32 Index = 0; Index < 256; ++Index)
        {
            uint32 Entry = Index;
            for (int32 Bit = 0; Bit < 8; ++Bit)
            {
                Entry = (Entry & 1) ? 0xEDB88320u ^ (Entry >> 1) : Entry >> 1;
            }

            Table[Index] = Entry;
        }
    }

    void Add(const void* Data, uint64 Size)
    {
        const uint8* Bytes = static_cast<const uint8*>(Data);
        for (uint64 Index = 0; Index < Size; ++Index)
        {
            Value = Table[(Value ^ Bytes[Index]) & 0xFF] ^ (Value >> 8);
        }
    }

    template<typename ValueType>
    void AddValue(ValueType Number)
    {
        Add(&Number, sizeof(Number));
    }

    uint32 Get() const
    {
        return ~Value;
    }

private:
    uint32 Table[256];
    uint32 Value = ~0u;
};

// The canonical stream write_fbx_scene_digests.py hashes
static void DigestNode(const FFBXDocument& Document, int32 Index, FCRC32& InOutCRC, int64& InOutNodes, int64& InOutProperties)
{
    const FFBXNode& Node = Document.GetNode(Index);
    ++InOutNodes;
    InOutProperties += Node.NumProperties;
    InOutCRC.AddValue(static_cast<uint32>(Node.Name.Length()));
    InOutCRC.Add(*Node.Name, Node.Name.Length());
    InOutCRC.AddValue(static_cast<uint32>(Node.NumProperties));
    for (int32 Index2 = 0; Index2 < Node.NumProperties; ++Index2)
    {
        const FFBXProperty& Property = Document.GetProperty(Node, Index2);
        InOutCRC.AddValue(static_cast<uint8>(Property.Type));
        switch (Property.Type)
        {
            case EFBXPropertyType::Int8:   InOutCRC.AddValue(static_cast<int8>(Property.Integer)); break;
            case EFBXPropertyType::Int16:  InOutCRC.AddValue(static_cast<int16>(Property.Integer)); break;
            case EFBXPropertyType::Bool:   InOutCRC.AddValue(static_cast<uint8>(Property.Integer != 0 ? 1 : 0)); break;
            case EFBXPropertyType::Char:   InOutCRC.AddValue(static_cast<uint8>(Property.Integer)); break;
            case EFBXPropertyType::Int32:  InOutCRC.AddValue(static_cast<int32>(Property.Integer)); break;
            case EFBXPropertyType::Int64:  InOutCRC.AddValue(Property.Integer); break;
            case EFBXPropertyType::Float:  InOutCRC.AddValue(static_cast<float>(Property.Number)); break;
            case EFBXPropertyType::Double: InOutCRC.AddValue(Property.Number); break;
            case EFBXPropertyType::String: case EFBXPropertyType::Raw:
            {
                InOutCRC.AddValue(static_cast<uint32>(Property.Size));
                InOutCRC.Add(Document.GetBytes(Property), Property.Size);
                break;
            }

            default:
            {
                InOutCRC.AddValue(static_cast<uint32>(Property.Count));
                InOutCRC.Add(Document.GetBytes(Property), Property.Size);
                break;
            }
        }
    }

    InOutCRC.AddValue(static_cast<uint32>(Node.NumChildren));
    for (int32 Child = Node.FirstChild; Child >= 0; Child = Document.GetNode(Child).NextSibling)
    {
        DigestNode(Document, Child, InOutCRC, InOutNodes, InOutProperties);
    }
}

// Binary records written by hand for the damaged files, 32-bit counts below version 7500 and 64-bit from it
class FFBXWriter
{
public:
    explicit FFBXWriter(uint32 InVersion)
        : Version(InVersion)
    {
        static constexpr uint8 Magic[23] = { 'K', 'a', 'y', 'd', 'a', 'r', 'a', ' ', 'F', 'B', 'X', ' ', 'B', 'i', 'n', 'a', 'r', 'y', ' ', ' ', 0x00, 0x1A, 0x00 };
        Bytes.Append(Magic, sizeof(Magic));
        AddValue(Version);
    }

    // Opens a record, its end offset filled in by Close
    int32 Open(const char* Name, uint32 NumProperties)
    {
        const int32 Start = Bytes.Size();
        AddCount(0);
        AddCount(NumProperties);
        AddCount(0);
        Bytes.Add(static_cast<uint8>(std::strlen(Name)));
        Bytes.Append(reinterpret_cast<const uint8*>(Name), static_cast<int32>(std::strlen(Name)));
        return Start;
    }

    void Close(int32 Start, bool bChildren)
    {
        if (bChildren)
        {
            AddNull();
        }

        const uint64 End = Bytes.Size();
        Memory::Memcpy(&Bytes[Start], &End, Version >= 7500 ? 8 : 4);
    }

    void AddNull()
    {
        for (int32 Index = 0; Index < (Version >= 7500 ? 25 : 13); ++Index)
        {
            Bytes.Add(0);
        }
    }

    template<typename ValueType>
    void AddValue(ValueType Value)
    {
        Bytes.Append(reinterpret_cast<const uint8*>(&Value), sizeof(Value));
    }

    void AddCount(uint64 Value)
    {
        Version >= 7500 ? AddValue(Value) : AddValue(static_cast<uint32>(Value));
    }

    void AddArray(char Type, uint32 Count, uint32 Encoding, const TArray<uint8>& Stored)
    {
        Bytes.Add(static_cast<uint8>(Type));
        AddValue(Count);
        AddValue(Encoding);
        AddValue(static_cast<uint32>(Stored.Size()));
        Bytes.Append(Stored);
    }

    TArray<uint8> Bytes;
    uint32        Version;
};

static bool RefusesWith(TArray<uint8> Bytes, const CHAR_T* Expected, FString& OutError)
{
    FFBXDocument Document;
    OutError = FString();
    return !Document.Read(::Move(Bytes), OutError) && OutError.Contains(Expected);
}

static bool RefusesText(const char* Text, const CHAR_T* Expected, FString& OutError)
{
    TArray<uint8> Bytes;
    Bytes.Append(reinterpret_cast<const uint8*>(Text), static_cast<int32>(std::strlen(Text)));
    return RefusesWith(::Move(Bytes), Expected, OutError);
}

bool FBX_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Binary FBX of every version from 6100 to 7700 as Blender's FBX parser reads it: every property type, raw and deflated arrays, nesting and the footer"));
    {
        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(GetFBXFixturePath(TEXT("types.json")), Expected));
        const FJsonValue* Versions = Expected.Find(TEXT("versions"));
        for (int32 Index = 0; Versions && Index < Versions->Num(); ++Index)
        {
            const uint32 Version = static_cast<uint32>((*Versions)[Index].GetInt64Or(0));
            FFBXDocument Document;
            FString      Error;
            FString      Difference;
            const bool bRead    = ReadFixture(FString::Printf(TEXT("types_%u.fbx"), Version), Document, Error);
            const bool bMatches = bRead && MatchesTree(Document, Expected, Difference);
            if (!bMatches)
            {
                LOG_ERROR("types_%u.fbx: %s%s", Version, *Error, *Difference);
            }

            TEST_EXPECT(bMatches && Document.IsBinaryFile() && Document.GetVersion() == Version && Document.HasFooter() && Document.GetFooterVersion() == Version);
        }
    }

    TEST_SECTION(TEXT("Blender's own export of a scene, as Blender's FBX parser reads it"));
    {
        FJsonValue   Expected;
        FFBXDocument Document;
        FString      Error;
        FString      Difference;
        TEST_EXPECT(Json::LoadFromFile(GetFBXFixturePath(TEXT("blender_scene.json")), Expected));
        const bool bMatches = ReadFixture(TEXT("blender_scene.fbx"), Document, Error) && MatchesTree(Document, Expected, Difference);
        if (!bMatches)
        {
            LOG_ERROR("blender_scene.fbx: %s%s", *Error, *Difference);
        }

        TEST_EXPECT(bMatches && Document.GetVersion() == 7400);
    }

    TEST_SECTION(TEXT("ASCII FBX of versions 6 and 7: comments, strings and their escapes, arrays, numbers of every spelling, bare letters and values over several lines"));
    {
        for (const CHAR_T* Name : { TEXT("ascii_7300"), TEXT("ascii_6100") })
        {
            FJsonValue   Expected;
            FFBXDocument Document;
            FString      Error;
            FString      Difference;
            TEST_EXPECT(Json::LoadFromFile(GetFBXFixturePath(FString(Name) + TEXT(".json")), Expected));
            const bool bMatches = ReadFixture(FString(Name) + TEXT(".fbx"), Document, Error) && MatchesTree(Document, Expected, Difference);
            if (!bMatches)
            {
                LOG_ERROR("%s.fbx: %s%s", Name, *Error, *Difference);
            }

            TEST_EXPECT(bMatches && !Document.IsBinaryFile() && Document.GetVersion() == static_cast<uint32>((*Expected.Find(TEXT("versions")))[0].GetInt64Or(0)));
        }
    }

    TEST_SECTION(TEXT("Finding nodes, their paths, strings with FBX's separators, and arrays read as any element type"));
    {
        FFBXDocument Document;
        FString      Error;
        TEST_EXPECT(ReadFixture(TEXT("types_7500.fbx"), Document, Error));
        const int32 Scalars = Document.FindChild(0, TEXT("Scalars"));
        const int32 Every   = Scalars >= 0 ? Document.FindChild(Scalars, TEXT("Every")) : -1;
        TEST_EXPECT(Every >= 0 && Document.GetNodePath(Every) == TEXT("Scalars > Every") && Document.FindChild(0, TEXT("Missing")) < 0);
        if (Every >= 0)
        {
            const FFBXNode& Node = Document.GetNode(Every);
            const FString   Name = Document.GetString(Document.GetProperty(Node, 11));
            TEST_EXPECT(Name.Length() == 11 && Name[4] == 0 && Name[5] == 1 && Document.GetInteger(Document.GetProperty(Node, 1)) == -12345);
            TEST_EXPECT(Document.GetNumber(Document.GetProperty(Node, 7)) == 3.25 && Document.GetInteger(Document.GetProperty(Node, 9)) == 3);
        }

        const int32 Arrays = Document.FindChild(0, TEXT("Arrays"));
        const int32 Size40 = Arrays >= 0 ? Document.FindChild(Arrays, TEXT("Size40")) : -1;
        TArray<int32> Integers;
        TArray<float> Floats;
        TEST_EXPECT(Size40 >= 0 && Document.GetArray(Document.GetProperty(Document.GetNode(Size40), 4), Integers) && Integers.Size() == 40 && Integers[3] == -5);
        TEST_EXPECT(Size40 >= 0 && Document.GetArray(Document.GetProperty(Document.GetNode(Size40), 2), Floats) && Floats.Size() == 40 && Floats[2] == 2469134.0f);
        TEST_EXPECT(Size40 >= 0 && !Document.GetArray(Document.GetProperty(Document.GetNode(Every), 0), Floats));
    }

    TEST_SECTION(TEXT("Damaged binary files refused with the offset and the node where they fail"));
    {
        FString Error;
        TArray<uint8> Valid;
        TEST_EXPECT(LoadBytes(GetFBXFixturePath(TEXT("types_7400.fbx")), Valid));

        // Every cut short before the end of the last node fails, none of them crashing
        FFBXDocument Whole;
        TArray<uint8> Copy = Valid;
        TEST_EXPECT(Whole.Read(::Move(Copy), Error));
        int32 Accepted = 0;
        for (int32 Length = 27; Length < Valid.Size() - 200; Length += 7)
        {
            TArray<uint8> Cut(Valid.Data(), Length);
            FFBXDocument Document;
            Accepted += Document.Read(::Move(Cut), Error) ? 1 : 0;
        }

        TEST_EXPECT(Accepted == 0);

        for (const uint32 Version : { 7400u, 7500u })
        {
            // A record whose end lies past the file
            FFBXWriter Past(Version);
            const int32 Node = Past.Open("Node", 0);
            Past.Close(Node, false);
            Memory::Memset(&Past.Bytes[Node], 0x7F, 4);
            Past.AddNull();
            TEST_EXPECT(RefusesWith(Past.Bytes, TEXT("outside its bytes"), Error));

            // Children not closed by a null record
            FFBXWriter Unclosed(Version);
            const int32 Parent = Unclosed.Open("Parent", 0);
            const int32 Child  = Unclosed.Open("Child", 0);
            Unclosed.Close(Child, false);
            for (int32 Index = 0; Index < (Version >= 7500 ? 25 : 13); ++Index)
            {
                Unclosed.Bytes.Add(0xAB);
            }

            Unclosed.Close(Parent, false);
            Unclosed.AddNull();
            TEST_EXPECT(RefusesWith(Unclosed.Bytes, TEXT("doesn't close its children with a null record"), Error) && Error.Contains(TEXT("'Parent'")));

            // A property of an unknown type
            FFBXWriter Unknown(Version);
            const int32 Typed = Unknown.Open("Typed", 1);
            Unknown.Bytes.Add('X');
            Unknown.AddValue(static_cast<uint32>(0));
            Unknown.Close(Typed, false);
            Unknown.AddNull();
            TEST_EXPECT(RefusesWith(Unknown.Bytes, TEXT("unknown type 'X'"), Error) && Error.Contains(TEXT("'Typed' at offset")));

            // Raw arrays of the wrong size, an unknown encoding, deflated bytes that aren't a zlib stream, and too many elements for them
            const auto ArrayFile = [Version](uint32 Count, uint32 Encoding, const TArray<uint8>& Stored)
            {
                FFBXWriter Writer(Version);
                const int32 Start = Writer.Open("Values", 1);
                Writer.AddArray('i', Count, Encoding, Stored);
                Writer.Close(Start, false);
                Writer.AddNull();
                return Writer.Bytes;
            };

            const TArray<uint8> Twelve = { 1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0 };
            TEST_EXPECT(RefusesWith(ArrayFile(4, 0, Twelve), TEXT("stored in 12 bytes, which should be 16"), Error));
            TEST_EXPECT(RefusesWith(ArrayFile(3, 2, Twelve), TEXT("unknown encoding 2"), Error));
            TEST_EXPECT(RefusesWith(ArrayFile(3, 1, Twelve), TEXT("don't inflate"), Error));
            TEST_EXPECT(RefusesWith(ArrayFile(100000000, 1, Twelve), TEXT("more than its 12 deflated bytes"), Error));

            // Nesting deeper than the reader allows
            FFBXWriter Deep(Version);
            TArray<int32> Opened;
            for (int32 Depth = 0; Depth < 200; ++Depth)
            {
                Opened.Add(Deep.Open("Deep", 0));
            }

            for (int32 Depth = 199; Depth >= 0; --Depth)
            {
                Deep.Close(Opened[Depth], Depth < 199);
            }

            Deep.AddNull();
            TEST_EXPECT(RefusesWith(Deep.Bytes, TEXT("deeper than 128"), Error));

            // No null record after the top-level nodes
            FFBXWriter Endless(Version);
            const int32 Only = Endless.Open("Only", 0);
            Endless.Close(Only, false);
            TEST_EXPECT(RefusesWith(Endless.Bytes, TEXT("cut short"), Error));
        }
    }

    TEST_SECTION(TEXT("Damaged ASCII files refused with the line and the node where they fail"));
    {
        FString Error;
        TEST_EXPECT(RefusesText("; FBX 7.3.0 project file\nObjects:  {\n\tModel: 1 {\n\t}\n", TEXT("before the block's closing brace"), Error) && Error.Contains(TEXT("line 5")));
        TEST_EXPECT(RefusesText("; FBX 7.3.0 project file\nVertices: *3 {\n\ta: 1,2\n}\n", TEXT("of 2 values where it declares 3"), Error) && Error.Contains(TEXT("'Vertices'")));
        TEST_EXPECT(RefusesText("; FBX 7.3.0 project file\nVertices: *1 {\n\ta: 1,2\n}\n", TEXT("more values than the 1"), Error));
        TEST_EXPECT(RefusesText("; FBX 7.3.0 project file\nKey: 1,2,\n}\n", TEXT("ends its values with a comma"), Error));
        TEST_EXPECT(RefusesText("; FBX 7.3.0 project file\nKey: 1 2\n", TEXT("two values without a comma"), Error) && Error.Contains(TEXT("line 2")));
        TEST_EXPECT(RefusesText("; FBX 7.3.0 project file\n}\n", TEXT("closing brace with no block open"), Error));
        TEST_EXPECT(RefusesText("; FBX 7.3.0 project file\nKey: 1, @\n", TEXT("can't start a token"), Error));
        TEST_EXPECT(RefusesText("; FBX 7.3.0 project file\nKey: 1x\n", TEXT("isn't a number"), Error));
    }

    TEST_SECTION(TEXT("Every sample scene's FBX file reads as Blender's FBX parser reads it, its whole tree hashed"));
    {
        FJsonValue Scenes;
        TEST_EXPECT(Json::LoadFromFile(GetFBXFixturePath(TEXT("fbx_scenes.json")), Scenes));
        for (int32 Index = 0; Index < Scenes.NumMembers(); ++Index)
        {
            const FString     Path     = Paths::GetEngineDir() + TEXT("/") + Scenes.GetMemberName(Index);
            const FJsonValue& Expected = Scenes.GetMemberValue(Index);
            TArray<uint8> Bytes;
            if (!LoadBytes(Path, Bytes))
            {
                LOG_INFO("%s isn't on this machine, so it's skipped", *Scenes.GetMemberName(Index));
                continue;
            }

            FFBXDocument Document;
            FString      Error;
            FCRC32       CRC;
            int64        Nodes      = 0;
            int64        Properties = 0;
            const bool bRead = Document.Read(::Move(Bytes), Error);
            for (int32 Child = bRead ? Document.GetRoot().FirstChild : -1; Child >= 0; Child = Document.GetNode(Child).NextSibling)
            {
                DigestNode(Document, Child, CRC, Nodes, Properties);
            }

            const bool bMatches = bRead && Document.GetVersion() == Expected.Find(TEXT("version"))->GetInt64Or(0) && Nodes == Expected.Find(TEXT("nodes"))->GetInt64Or(0) &&
                                  Properties == Expected.Find(TEXT("properties"))->GetInt64Or(0) && CRC.Get() == static_cast<uint32>(Expected.Find(TEXT("crc32"))->GetInt64Or(0));
            if (!bMatches)
            {
                LOG_ERROR("%s: %s, %lld nodes, %lld properties, CRC %08x", *Scenes.GetMemberName(Index), *Error, Nodes, Properties, CRC.Get());
            }

            TEST_EXPECT(bMatches);
        }
    }

    TEST_SECTION(TEXT("Objects, connections, global settings and models' transforms as Blender's FBX importer reads them"));
    {
        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(GetFBXFixturePath(TEXT("fbx_objects.json")), Expected));
        for (int32 Index = 0; Index < Expected.NumMembers(); ++Index)
        {
            const FString&    File      = Expected.GetMemberName(Index);
            const FJsonValue& Reference = Expected.GetMemberValue(Index);
            TArray<uint8> Bytes;
            if (!LoadBytes(Paths::GetEngineDir() + TEXT("/") + File, Bytes))
            {
                LOG_INFO("%s isn't on this machine, so it's skipped", *File);
                continue;
            }

            FFBXDocument Document;
            FFBXScene    Scene;
            FString      Error;
            if (!Document.Read(::Move(Bytes), Error) || !Scene.Read(Document, Error))
            {
                LOG_ERROR("%s: %s", *File, *Error);
                TEST_EXPECT(false);
                continue;
            }

            const FFBXGlobalSettings& Settings = Scene.GetGlobalSettings();
            const FJsonValue&         Wanted   = *Reference.Find(TEXT("settings"));
            TEST_EXPECT(Settings.UpAxis == Wanted.Find(TEXT("UpAxis"))->GetInt64Or(-9) && Settings.UpAxisSign == Wanted.Find(TEXT("UpAxisSign"))->GetInt64Or(-9) &&
                        Settings.FrontAxis == Wanted.Find(TEXT("FrontAxis"))->GetInt64Or(-9) && Settings.FrontAxisSign == Wanted.Find(TEXT("FrontAxisSign"))->GetInt64Or(-9) &&
                        Settings.CoordAxis == Wanted.Find(TEXT("CoordAxis"))->GetInt64Or(-9) && Settings.CoordAxisSign == Wanted.Find(TEXT("CoordAxisSign"))->GetInt64Or(-9));
            TEST_EXPECT(Settings.UnitScaleFactor == Wanted.Find(TEXT("UnitScaleFactor"))->GetDoubleOr(-9.0) && Settings.TimeMode == Wanted.Find(TEXT("TimeMode"))->GetInt64Or(-9) &&
                        Settings.CustomFrameRate == Wanted.Find(TEXT("CustomFrameRate"))->GetDoubleOr(-9.0));
            TEST_EXPECT(Scene.GetTimeUnitsPerSecond() == Reference.Find(TEXT("timeUnits"))->GetInt64Or(0));

            // The object table and the connections, hashed as the fixture script hashes them
            FCRC32 Objects;
            for (int32 Object = 1; Object < Scene.GetNumObjects(); ++Object)
            {
                const FFBXObject& Entry = Scene.GetObject(Object);
                Objects.AddValue(Entry.Id);
                for (const FString* Text : { &Entry.Name, &Entry.Class, &Entry.SubClass })
                {
                    Objects.AddValue(static_cast<uint32>(Text->Length()));
                    Objects.Add(**Text, Text->Length());
                }
            }

            FCRC32 Links;
            for (const FFBXConnection& Connection : Scene.GetConnections())
            {
                Links.AddValue(Scene.GetObject(Connection.Child).Id);
                Links.AddValue(Scene.GetObject(Connection.Parent).Id);
                for (const FString* Text : { &Connection.ChildProperty, &Connection.ParentProperty })
                {
                    Links.AddValue(static_cast<uint32>(Text->Length()));
                    Links.Add(**Text, Text->Length());
                }
            }

            const bool bTable = Scene.GetNumObjects() - 1 == Reference.Find(TEXT("objects"))->GetInt64Or(-1) && Objects.Get() == static_cast<uint32>(Reference.Find(TEXT("objectsCrc"))->GetInt64Or(0)) &&
                                Scene.GetConnections().Size() == Reference.Find(TEXT("connections"))->GetInt64Or(-1) && Links.Get() == static_cast<uint32>(Reference.Find(TEXT("connectionsCrc"))->GetInt64Or(0));
            if (!bTable)
            {
                LOG_ERROR("%s: %d objects and %d connections differ from Blender's", *File, Scene.GetNumObjects() - 1, Scene.GetConnections().Size());
            }

            TEST_EXPECT(bTable);

            // Models' local, geometric and world transforms, Blender's computed in floats
            const FJsonValue& Models = *Reference.Find(TEXT("models"));
            int32 NumDifferent = 0;
            for (int32 Model = 0; Model < Models.Num(); ++Model)
            {
                const FJsonValue& Sample = Models[Model];
                const int32 Object = Scene.FindObject(Sample.Find(TEXT("id"))->GetInt64Or(-1));
                if (Object < 0)
                {
                    ++NumDifferent;
                    continue;
                }

                const FFBXTransform Transform = Scene.GetTransform(Scene.GetObject(Object));
                const FJsonValue*   World     = Sample.Find(TEXT("world"));
                const bool bSame = MatchesMatrix(FFBXScene::ComputeLocalTransform(Transform), *Sample.Find(TEXT("local")), 2.0e-5) &&
                                   MatchesMatrix(FFBXScene::ComputeGeometricTransform(Transform), *Sample.Find(TEXT("geometric")), 2.0e-5) &&
                                   (!World || World->IsNull() || MatchesMatrix(Scene.ComputeWorldTransform(Object), *World, 2.0e-5));
                NumDifferent += bSame ? 0 : 1;
            }

            if (NumDifferent > 0)
            {
                LOG_ERROR("%s: %d of %d models' transforms differ from Blender's", *File, NumDifferent, Models.Num());
            }

            TEST_EXPECT(NumDifferent == 0);
        }
    }

    TEST_SECTION(TEXT("Each inherit type, offsets, pivots, pre- and post-rotations, rotation orders and RotationActive as the FBX SDK composes them"));
    {
        FJsonValue   Expected;
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(Json::LoadFromFile(GetFBXFixturePath(TEXT("inherit_types.json")), Expected));
        TEST_EXPECT(ReadFixture(TEXT("inherit_types.fbx"), Document, Error) && Scene.Read(Document, Error));
        for (int32 Index = 0; Index < Expected.NumMembers(); ++Index)
        {
            int32 Object = -1;
            for (int32 Candidate = 1; Candidate < Scene.GetNumObjects(); ++Candidate)
            {
                Object = Scene.GetObject(Candidate).Name == Expected.GetMemberName(Index) ? Candidate : Object;
            }

            const FJsonValue& Reference = Expected.GetMemberValue(Index);
            const bool bSame = Object > 0 && MatchesMatrix(FFBXScene::ComputeLocalTransform(Scene.GetTransform(Scene.GetObject(Object))), *Reference.Find(TEXT("local")), 1.0e-9) &&
                               MatchesMatrix(FFBXScene::ComputeGeometricTransform(Scene.GetTransform(Scene.GetObject(Object))), *Reference.Find(TEXT("geometric")), 1.0e-9) &&
                               MatchesMatrix(Scene.ComputeWorldTransform(Object), *Reference.Find(TEXT("world")), 1.0e-9);
            if (!bSame)
            {
                LOG_ERROR("%s's transforms differ", *Expected.GetMemberName(Index));
            }

            TEST_EXPECT(bSame);
        }
    }

    TEST_SECTION(TEXT("Version 6's named objects, Properties60, and a mesh model's geometry made an object of its own"));
    {
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(ReadFixture(TEXT("ascii_6100.fbx"), Document, Error) && Scene.Read(Document, Error));
        TEST_EXPECT(Scene.GetNumObjects() == 3 && Scene.GetObject(1).Class == TEXT("Model") && Scene.GetObject(1).Name == TEXT("Cube") && Scene.GetObject(1).SubClass == TEXT("Mesh"));
        TArray<int32> Geometries;
        Scene.GetChildren(1, TEXT("Geometry"), nullptr, Geometries);
        TEST_EXPECT(Geometries.Size() == 1 && Scene.GetObject(Geometries[0]).Name == TEXT("Cube") && Scene.GetObject(Geometries[0]).Node == Scene.GetObject(1).Node);
        const FFBXTransform Transform = Scene.GetTransform(Scene.GetObject(1));
        TEST_EXPECT(Transform.Translation[2] == -1.5 && Scene.GetInteger(Scene.GetObject(1), TEXT("QuaternionInterpolate"), 7) == 0);
    }

    TEST_SECTION(TEXT("Definitions templates as properties' defaults, chosen by class, sub-class and shading model, and version 6's connections by name"));
    {
        static constexpr const char* Version7 = R"(; FBX 7.1.0 project file
FBXHeaderExtension:  {
	FBXVersion: 7100
}
Definitions:  {
	ObjectType: "Model" {
		PropertyTemplate: "KFbxNode" {
			Properties70:  {
				P: "GeometricTranslation", "Vector3D", "Vector", "",1,2,3
				P: "Visibility", "Visibility", "", "A",0
			}
		}
	}
	ObjectType: "Material" {
		PropertyTemplate: "FbxSurfaceLambert" {
			Properties70:  {
				P: "DiffuseFactor", "Number", "", "A",0.25
			}
		}
		PropertyTemplate: "FbxSurfacePhong" {
			Properties70:  {
				P: "DiffuseFactor", "Number", "", "A",0.75
			}
		}
	}
}
Objects:  {
	Model: 1, "Model::Hidden", "Null" {
	}
	Model: 2, "Model::Shown", "Null" {
		Properties70:  {
			P: "Visibility", "Visibility", "", "A",1
		}
	}
	Material: 3, "Material::Matte", "" {
		ShadingModel: "Lambert"
	}
	Material: 4, "Material::Shiny", "" {
		ShadingModel: "phong"
		Properties70:  {
			P: "Maya|baseColor", "Color", "", "A",0.1,0.2,0.3
		}
	}
}
Connections:  {
	C: "OO",1,0
	C: "OO",2,1
	C: "OP",3,2, "Material"
	C: "OO",99,0
}
)";
        TArray<uint8> Bytes;
        Bytes.Append(reinterpret_cast<const uint8*>(Version7), static_cast<int32>(std::strlen(Version7)));
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(Document.Read(::Move(Bytes), Error) && Scene.Read(Document, Error) && Scene.GetNumObjects() == 5);
        if (Scene.GetNumObjects() == 5)
        {
            const FFBXTransform Hidden = Scene.GetTransform(Scene.GetObject(1));
            TEST_EXPECT(Hidden.GeometricTranslation[1] == 2.0 && !Scene.IsVisible(1) && !Scene.IsVisible(2) && Scene.GetParentModel(2) == 1);
            TEST_EXPECT(Scene.GetNumber(Scene.GetObject(3), TEXT("DiffuseFactor"), 0.0) == 0.25 && Scene.GetNumber(Scene.GetObject(4), TEXT("DiffuseFactor"), 0.0) == 0.75);
            double Color[3] = {};
            TEST_EXPECT(Scene.GetVector(Scene.GetObject(4), TEXT("Maya|baseColor"), Color) && Color[2] == 0.3);
            TArray<int32> Materials;
            Scene.GetChildren(2, TEXT("Material"), TEXT("Material"), Materials);
            TEST_EXPECT(Materials.Size() == 1 && Materials[0] == 3 && Scene.GetConnections().Size() == 3 && Scene.GetWarnings().Size() == 1);
        }

        static constexpr const char* Version6 = R"(; FBX 6.1.0 project file
Objects:  {
	Model: "Model::Arm", "Null" {
		Properties60:  {
			Property: "Lcl Rotation", "Lcl Rotation", "A+",0,90,0
		}
	}
	Model: "Model::Hand", "Null" {
	}
}
Connections:  {
	Connect: "OO", "Model::Arm", "Model::Scene"
	Connect: "OO", "Model::Hand", "Model::Arm"
}
)";
        TArray<uint8> Bytes6;
        Bytes6.Append(reinterpret_cast<const uint8*>(Version6), static_cast<int32>(std::strlen(Version6)));
        FFBXDocument Document6;
        FFBXScene    Scene6;
        TEST_EXPECT(Document6.Read(::Move(Bytes6), Error) && Scene6.Read(Document6, Error) && Scene6.GetNumObjects() == 3);
        TEST_EXPECT(Scene6.GetNumObjects() == 3 && Scene6.GetParentModel(1) == 0 && Scene6.GetParentModel(2) == 1 && Scene6.GetTransform(Scene6.GetObject(1)).Rotation[1] == 90.0);
    }

    TEST_END();
}
