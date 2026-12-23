#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Compression/Deflate.h>
#include <Core/Containers/Map.h>
#include <Core/Json/Json.h>
#include <Core/Math/Math.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatFBX/FBX.h>
#include <FormatFBX/FBXScene.h>

#include "TestCommon/TestMacros.h"
#include "TestCommon/TestMath.h"

#include <cmath>
#include <cstring>
#include <limits>

// FBX documents checked against Blender's FBX parser (io_scene_fbx/parse_fbx.py) for binary files written by Blender's FBX writer at every
// version (write_fbx_fixtures.py) and for the sample scenes' files (write_fbx_scene_digests.py), against hand-made ASCII files
// (write_fbx_ascii_fixtures.py), and against damaged files built here

static FString GetFBXFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/FBX/") + Name;
}

static bool LoadBytes(const FString& Path, TArray64<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Path);
    return FileHandle && File::ReadFile(FileHandle.Get(), OutBytes);
}

// Whether a file the fixtures name by its path from the engine's directory is in the repository. The others are the sample scenes', which
// not every machine has
static bool IsInRepository(const FString& File)
{
    return File.StartsWith(TEXT("Tests/"));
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
        if (!TestMath::IsNearRelative(Matrix.M[Index / 4][Index % 4], Value, Tolerance))
        {
            return false;
        }
    }

    return true;
}

static bool CompareNumbers(const TArray<double>& Actual, const FJsonValue& Expected, double Tolerance)
{
    if (Actual.Size() != Expected.Num())
    {
        return false;
    }

    for (int32 Index = 0; Index < Actual.Size(); ++Index)
    {
        const double Value = Expected[Index].GetDoubleOr(1.0e300);
        if (!TestMath::IsNearRelative(Actual[Index], Value, Tolerance))
        {
            return false;
        }
    }

    return true;
}

// Whether Blender reads a layer element of this mapping and reference into a polygon vertex attribute; it leaves the others empty
static bool BlenderReadsPerCorner(const FFBXLayerElement& Element)
{
    return Element.Mapping == EFBXMapping::ByPolygonVertex || (Element.Mapping == EFBXMapping::ByControlPoint && Element.Reference == EFBXReference::Direct) ||
           (Element.Mapping == EFBXMapping::AllSame && Element.Reference == EFBXReference::IndexToDirect);
}

static const FFBXLayerElement* FindElement(const FFBXMesh& Mesh, const CHAR_T* Type, int32 Nth)
{
    for (const FFBXLayerElement& Element : Mesh.Elements)
    {
        if (Element.Type == Type && Nth-- == 0)
        {
            return &Element;
        }
    }

    return nullptr;
}

// Edges as unordered pairs of control points, with a value for each, from a ByEdge element
static void CollectEdges(const FFBXMesh& Mesh, const FFBXLayerElement* Element, TMap<uint64, double>& OutEdges)
{
    TArray<double> Values;
    FString        Error;
    if (!Element || Element->Mapping != EFBXMapping::ByEdge || !FFBXScene::ResolveElement(Mesh, *Element, EFBXMapping::ByEdge, Values, Error))
    {
        return;
    }

    for (int32 Edge = 0; Edge < Mesh.Edges.Size(); ++Edge)
    {
        int32 First = 0;
        int32 Second = 0;
        FFBXScene::GetEdgePoints(Mesh, Edge, First, Second);
        OutEdges.Add((static_cast<uint64>(Math::Min(First, Second)) << 32) | static_cast<uint64>(Math::Max(First, Second)), Values[Edge]);
    }
}

static bool MatchesBlenderMesh(const FFBXMesh& Mesh, const FJsonValue& Reference, FString& OutDifference)
{
    TArray<double> Starts;
    TArray<double> Vertices;
    for (int32 Start : Mesh.PolygonStarts)
    {
        Starts.Add(Start);
    }

    for (int32 Vertex : Mesh.PolygonVertices)
    {
        Vertices.Add(Vertex);
    }

    if (!CompareNumbers(Mesh.Points, *Reference.Find(TEXT("points")), 1.0e-6) || !CompareNumbers(Starts, *Reference.Find(TEXT("polygonStarts")), 0.0) ||
        !CompareNumbers(Vertices, *Reference.Find(TEXT("polygonVertices")), 0.0))
    {
        OutDifference = FString(TEXT("its control points or polygons differ"));
        return false;
    }

    FString Error;
    TArray<double> Values;
    if (const FJsonValue* Normals = Reference.Find(TEXT("normals")))
    {
        const FFBXLayerElement* Element = FindElement(Mesh, TEXT("LayerElementNormal"), 0);
        if (!Element || !FFBXScene::ResolveElement(Mesh, *Element, EFBXMapping::ByPolygonVertex, Values, Error))
        {
            OutDifference = FString(TEXT("its normals can't be resolved"));
            return false;
        }

        if (!CompareNumbers(Values, *Normals, 1.0e-6))
        {
            OutDifference = FString(TEXT("its normals differ"));
            return false;
        }
    }

    for (const CHAR_T* Kind : { TEXT("uvs"), TEXT("colors") })
    {
        const FJsonValue& Layers = *Reference.Find(Kind);
        for (int32 Layer = 0; Layer < Layers.Num(); ++Layer)
        {
            const FFBXLayerElement* Element = FindElement(Mesh, Kind[0] == 'u' ? TEXT("LayerElementUV") : TEXT("LayerElementColor"), Layer);
            if (!Element)
            {
                OutDifference = FString::Printf(TEXT("its %s layer %d isn't read"), Kind, Layer);
                return false;
            }

            if (!BlenderReadsPerCorner(*Element))
            {
                continue;
            }

            if (!FFBXScene::ResolveElement(Mesh, *Element, EFBXMapping::ByPolygonVertex, Values, Error) || !CompareNumbers(Values, Layers[Layer], 1.0e-6))
            {
                OutDifference = FString::Printf(TEXT("its %s layer %d differs"), Kind, Layer);
                return false;
            }
        }
    }

    const FFBXLayerElement* Material = FindElement(Mesh, TEXT("LayerElementMaterial"), 0);
    const FJsonValue*       Wanted   = Reference.Find(TEXT("materials"));
    if (Wanted && !Material)
    {
        OutDifference = FString(TEXT("its materials aren't read"));
        return false;
    }

    if (Material && Wanted && (Material->Mapping == EFBXMapping::ByPolygon || Material->Mapping == EFBXMapping::AllSame))
    {
        if (!FFBXScene::ResolveElement(Mesh, *Material, EFBXMapping::ByPolygon, Values, Error) || !CompareNumbers(Values, *Wanted, 0.0))
        {
            OutDifference = FString(TEXT("its materials differ"));
            return false;
        }
    }

    // Smoothing of 0 is a sharp face or edge, and a crease reaches Blender as its square root
    const FFBXLayerElement* Smoothing = FindElement(Mesh, TEXT("LayerElementSmoothing"), 0);
    if (const FJsonValue* SharpFaces = Reference.Find(TEXT("sharpFaces")))
    {
        if (!Smoothing || !FFBXScene::ResolveElement(Mesh, *Smoothing, EFBXMapping::ByPolygon, Values, Error))
        {
            OutDifference = FString(TEXT("its smoothing can't be resolved"));
            return false;
        }

        if (Values.Size() != SharpFaces->Num())
        {
            OutDifference = FString::Printf(TEXT("it has smoothing for %d polygons where Blender has %d"), Values.Size(), SharpFaces->Num());
            return false;
        }

        for (int32 Polygon = 0; Polygon < Values.Size(); ++Polygon)
        {
            if ((Values[Polygon] == 0.0) != (*SharpFaces)[Polygon].GetBoolOr(Values[Polygon] != 0.0))
            {
                OutDifference = FString::Printf(TEXT("its polygon %d's smoothing differs"), Polygon);
                return false;
            }
        }
    }

    TMap<uint64, double> Edges;
    CollectEdges(Mesh, Smoothing, Edges);
    int32 NumSharp = 0;
    for (const TPair<const uint64&, double&> Edge : Edges)
    {
        NumSharp += Edge.Second == 0.0 ? 1 : 0;
    }

    const FJsonValue* SharpEdges = Reference.Find(TEXT("sharpEdges"));
    const int32 NumWanted = SharpEdges ? SharpEdges->Num() : 0;
    for (int32 Index = 0; Index < NumWanted; ++Index)
    {
        const uint64 Key = (static_cast<uint64>((*SharpEdges)[Index][0].GetInt64Or(0)) << 32) | static_cast<uint64>((*SharpEdges)[Index][1].GetInt64Or(0));
        const double* Value = Edges.Find(Key);
        if (!Value || *Value != 0.0)
        {
            OutDifference = FString::Printf(TEXT("its sharp edge %d differs"), Index);
            return false;
        }
    }

    if (NumSharp != NumWanted)
    {
        OutDifference = FString::Printf(TEXT("it has %d sharp edges where Blender has %d"), NumSharp, NumWanted);
        return false;
    }

    TMap<uint64, double> Creases;
    CollectEdges(Mesh, FindElement(Mesh, TEXT("LayerElementEdgeCrease"), 0), Creases);
    const FJsonValue* Creased = Reference.Find(TEXT("creases"));
    for (int32 Index = 0; Creased && Index < Creased->Num(); ++Index)
    {
        const uint64 Key = (static_cast<uint64>((*Creased)[Index][0].GetInt64Or(0)) << 32) | static_cast<uint64>((*Creased)[Index][1].GetInt64Or(0));
        const double* Value = Creases.Find(Key);
        if (!Value || !TestMath::IsNear(std::sqrt(*Value), (*Creased)[Index][2].GetDoubleOr(-1.0), 1.0e-6))
        {
            OutDifference = FString::Printf(TEXT("its crease %d differs"), Index);
            return false;
        }
    }

    // Blender keeps an edge's crease of 0 as no crease
    int32 NumCreases = 0;
    for (const TPair<const uint64&, double&> Crease : Creases)
    {
        NumCreases += Crease.Second != 0.0 ? 1 : 0;
    }

    if (NumCreases != (Creased ? Creased->Num() : 0))
    {
        OutDifference = FString::Printf(TEXT("it has %d creases where Blender has %d"), NumCreases, Creased ? Creased->Num() : 0);
        return false;
    }

    return true;
}

static bool ReadFixture(const FString& Name, FFBXDocument& OutDocument, FString& OutError)
{
    TArray64<uint8> Bytes;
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

// Binary records written by hand for the damaged and the big-endian files, 32-bit counts below version 7500 and 64-bit from it
class FFBXWriter
{
public:
    explicit FFBXWriter(uint32 InVersion, bool bInBigEndian = false)
        : Version(InVersion)
        , bBigEndian(bInBigEndian)
    {
        static constexpr uint8 Magic[22] = { 'K', 'a', 'y', 'd', 'a', 'r', 'a', ' ', 'F', 'B', 'X', ' ', 'B', 'i', 'n', 'a', 'r', 'y', ' ', ' ', 0x00, 0x1A };
        Bytes.Append(Magic, sizeof(Magic));
        Bytes.Add(bBigEndian ? 1 : 0);
        AddValue(Version);
    }

    // Opens a record, its end offset filled in by Close
    int32 Open(const char* Name, uint32 NumProperties)
    {
        const int32 Start = static_cast<int32>(Bytes.Size());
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

        PatchCount(Start, Bytes.Size());
    }

    void PatchCount(int32 Position, uint64 Count)
    {
        const int32 Size = Version >= 7500 ? 8 : 4;
        for (int32 Index = 0; Index < Size; ++Index)
        {
            Bytes[Position + (bBigEndian ? Size - 1 - Index : Index)] = static_cast<uint8>(Count >> (Index * 8));
        }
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
        AddValue(Bytes, Value);
    }

    // A value in the file's byte order after OutBytes, which may be an array's to be stored
    template<typename ValueType>
    void AddValue(TArray64<uint8>& OutBytes, ValueType Value) const
    {
        const uint8* First = reinterpret_cast<const uint8*>(&Value);
        for (int32 Index = 0; Index < static_cast<int32>(sizeof(Value)); ++Index)
        {
            OutBytes.Add(First[bBigEndian ? static_cast<int32>(sizeof(Value)) - 1 - Index : Index]);
        }
    }

    template<typename ValueType>
    void AddProperty(char Type, ValueType Value)
    {
        Bytes.Add(static_cast<uint8>(Type));
        AddValue(Value);
    }

    // A string, which may have zeros in it
    void AddString(const char* Text, uint32 Length)
    {
        AddProperty('S', Length);
        Bytes.Append(reinterpret_cast<const uint8*>(Text), static_cast<int32>(Length));
    }

    // An array of values, raw or deflated
    template<typename ValueType>
    void AddValues(char Type, std::initializer_list<ValueType> Values, bool bDeflated)
    {
        TArray64<uint8> Raw;
        for (ValueType Value : Values)
        {
            AddValue(Raw, Value);
        }

        TArray64<uint8> Stored;
        if (bDeflated)
        {
            Deflate::CompressZlib(Raw.Data(), Raw.Size(), Stored);
        }

        AddArray(Type, static_cast<uint32>(Values.size()), bDeflated ? 1 : 0, bDeflated ? Stored : Raw);
    }

    void AddCount(uint64 Value)
    {
        Version >= 7500 ? AddValue(Value) : AddValue(static_cast<uint32>(Value));
    }

    void AddArray(char Type, uint32 Count, uint32 Encoding, const TArray64<uint8>& Stored)
    {
        Bytes.Add(static_cast<uint8>(Type));
        AddValue(Count);
        AddValue(Encoding);
        AddValue(static_cast<uint32>(Stored.Size()));
        Bytes.Append(Stored);
    }

    TArray64<uint8> Bytes;
    uint32          Version;
    bool            bBigEndian;
};

// A file of every property type, its arrays raw and deflated, nested nodes and a footer, in either byte order
static TArray64<uint8> MakeEveryType(uint32 Version, bool bBigEndian)
{
    FFBXWriter Writer(Version, bBigEndian);
    const int32 Outer = Writer.Open("Outer", 1);
    Writer.AddString("Box\0\1Model", 10);
    const int32 Scalars = Writer.Open("Scalars", 8);
    Writer.AddProperty('Y', static_cast<int16>(-12345));
    Writer.AddProperty('C', static_cast<uint8>(1));
    Writer.AddProperty('B', static_cast<uint8>(1));
    Writer.AddProperty('I', static_cast<int32>(-123456789));
    Writer.AddProperty('L', static_cast<int64>(-1234567890123456789LL));
    Writer.AddProperty('F', 3.25f);
    Writer.AddProperty('D', -1.0e300);
    Writer.AddProperty('R', static_cast<uint32>(2));
    Writer.Bytes.Add(7);
    Writer.Bytes.Add(9);
    Writer.Close(Scalars, false);
    for (const bool bDeflated : { false, true })
    {
        const int32 Arrays = Writer.Open("Arrays", 5);
        Writer.AddValues<int32>('i', { 1, -2, 300000 }, bDeflated);
        Writer.AddValues<int64>('l', { 1, -5000000000LL }, bDeflated);
        Writer.AddValues<float>('f', { 0.5f, -8.0f, 1.0e30f }, bDeflated);
        Writer.AddValues<double>('d', { 0.1, 1.0e-300 }, bDeflated);
        Writer.AddValues<uint8>('b', { 1, 0, 1 }, bDeflated);
        Writer.Close(Arrays, false);
    }

    Writer.Close(Outer, true);
    Writer.AddNull();
    return Writer.Bytes;
}

static bool RefusesWith(TArray64<uint8> Bytes, const CHAR_T* Expected, FString& OutError)
{
    FFBXDocument Document;
    OutError = FString();
    return !Document.Read(::Move(Bytes), OutError) && OutError.Contains(Expected);
}

static bool RefusesText(const char* Text, const CHAR_T* Expected, FString& OutError)
{
    TArray64<uint8> Bytes;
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

    TEST_SECTION(TEXT("A big-endian file reads as the little-endian one of the same tree does, every property type, raw and deflated arrays alike"));
    {
        for (const uint32 Version : { 7400u, 7500u })
        {
            FFBXDocument Little;
            FFBXDocument Big;
            FString      Error;
            TEST_EXPECT(Little.Read(MakeEveryType(Version, false), Error) && Big.Read(MakeEveryType(Version, true), Error) && Big.GetVersion() == Version && Big.IsBinaryFile());
            FCRC32 Digests[2];
            int64  NumNodes[2]      = {};
            int64  NumProperties[2] = {};
            for (int32 Index = 0; Index < 2; ++Index)
            {
                const FFBXDocument& Document = Index == 0 ? Little : Big;
                const int32         Outer    = Document.FindChild(0, TEXT("Outer"));
                if (Outer >= 0)
                {
                    DigestNode(Document, Outer, Digests[Index], NumNodes[Index], NumProperties[Index]);
                }
            }

            TEST_EXPECT(NumNodes[0] == 4 && NumNodes[1] == 4 && NumProperties[0] == 19 && NumProperties[1] == 19 && Digests[0].Get() == Digests[1].Get());

            const int32 Outer   = Big.FindChild(0, TEXT("Outer"));
            const int32 Scalars = Outer >= 0 ? Big.FindChild(Outer, TEXT("Scalars")) : -1;
            const int32 Arrays  = Outer >= 0 ? Big.FindChild(Outer, TEXT("Arrays")) : -1;
            TArray<double> Values;
            TEST_EXPECT(Scalars >= 0 && Big.GetInteger(Big.GetProperty(Big.GetNode(Scalars), 0)) == -12345 && Big.GetInteger(Big.GetProperty(Big.GetNode(Scalars), 4)) == -1234567890123456789LL &&
                        Big.GetNumber(Big.GetProperty(Big.GetNode(Scalars), 5)) == 3.25);
            TEST_EXPECT(Arrays >= 0 && Big.GetArray(Big.GetProperty(Big.GetNode(Arrays), 3), Values) && Values.Size() == 2 && Values[0] == 0.1 && Values[1] == 1.0e-300);
        }

        // Neither byte order
        TArray64<uint8> Bytes = MakeEveryType(7400, false);
        Bytes[22] = 2;
        TEST_EXPECT(!FFBXDocument::IsBinary(Bytes.Data(), Bytes.Size()));
    }

    TEST_SECTION(TEXT("Maya's nodes with an end of zero end after their properties, and binary version 6's root is reached by its name"));
    {
        for (const uint32 Version : { 7400u, 7500u })
        {
            FFBXWriter Writer(Version);
            const int32 Outer = Writer.Open("Outer", 0);
            const int32 Zero  = Writer.Open("Zero", 1);
            Writer.AddProperty('I', static_cast<int32>(42));
            Writer.PatchCount(Zero + (Version >= 7500 ? 16 : 8), 5);
            const int32 After = Writer.Open("After", 1);
            Writer.AddProperty('I', static_cast<int32>(43));
            Writer.Close(After, false);
            Writer.Close(Outer, true);
            Writer.AddNull();
            FFBXDocument Document;
            FString      Error;
            TEST_EXPECT(Document.Read(::Move(Writer.Bytes), Error));
            const int32 Parent = Document.FindChild(0, TEXT("Outer"));
            const int32 First  = Parent >= 0 ? Document.FindChild(Parent, TEXT("Zero")) : -1;
            const int32 Second = Parent >= 0 ? Document.FindChild(Parent, TEXT("After")) : -1;
            TEST_EXPECT(First >= 0 && Document.GetInteger(Document.GetProperty(Document.GetNode(First), 0)) == 42);
            TEST_EXPECT(Second >= 0 && Document.GetInteger(Document.GetProperty(Document.GetNode(Second), 0)) == 43);
        }

        FFBXWriter Writer(6100);
        const int32 Objects = Writer.Open("Objects", 0);
        const int32 Model   = Writer.Open("Model", 2);
        Writer.AddString("Box\0\1Model", 10);
        Writer.AddString("Null", 4);
        Writer.Close(Model, false);
        Writer.Close(Objects, true);
        const int32 Connections = Writer.Open("Connections", 0);
        const int32 Connect     = Writer.Open("Connect", 3);
        Writer.AddString("OO", 2);
        Writer.AddString("Box\0\1Model", 10);
        Writer.AddString("Scene\0\1Model", 12);
        Writer.Close(Connect, false);
        Writer.Close(Connections, true);
        Writer.AddNull();
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(Document.Read(::Move(Writer.Bytes), Error) && Scene.Read(Document, Error) && Scene.GetConnections().Size() == 1 && Scene.GetWarnings().IsEmpty());
    }

    TEST_SECTION(TEXT("ASCII names in quotes, values starting on the next line, and infinity and what isn't a number in every spelling, held to an integer's range"));
    {
        static constexpr const char* Text = "; FBX 7.4.0 project file\n\"My Take\": 5 {\n\t\"Channel\": \"X\"\n}\nKey: \n\t1,2,\n\t3\nEmpty: \nWords: \n\tY\n"
            "Special: inf,-inf,+Infinity,nan,-nan(ind),NaN(snan),1.#INF,-1.#INF00,1.#QNAN,-1.#IND,1.#SNAN,nan()\nLarge: 1e300,-1e300,nan,9223372036854775807.0,2.75\n"
            "Values: *5 {\n\ta: 1e300,-1e300,nan,-3.75,inf\n}\n";
        TArray64<uint8> Bytes;
        Bytes.Append(reinterpret_cast<const uint8*>(Text), static_cast<int32>(std::strlen(Text)));
        FFBXDocument Document;
        FString      Error;
        TEST_EXPECT(Document.Read(::Move(Bytes), Error));
        const int32 Take    = Document.FindChild(0, TEXT("My Take"));
        const int32 Key     = Document.FindChild(0, TEXT("Key"));
        const int32 Empty   = Document.FindChild(0, TEXT("Empty"));
        const int32 Words   = Document.FindChild(0, TEXT("Words"));
        const int32 Special = Document.FindChild(0, TEXT("Special"));
        const int32 Large   = Document.FindChild(0, TEXT("Large"));
        const int32 Values  = Document.FindChild(0, TEXT("Values"));
        TEST_EXPECT(Take >= 0 && Document.FindChild(Take, TEXT("Channel")) >= 0 && Key >= 0 && Document.GetNode(Key).NumProperties == 3);
        TEST_EXPECT(Empty >= 0 && Document.GetNode(Empty).NumProperties == 0 && Words >= 0 && Document.GetNode(Words).NumProperties == 1);

        // 1 and -1 for the infinities, 0 for the others
        static constexpr int32 Expected[] = { 1, -1, 1, 0, 0, 0, 1, -1, 0, 0, 0, 0 };
        TEST_EXPECT(Special >= 0 && Document.GetNode(Special).NumProperties == 12);
        for (int32 Index = 0; Special >= 0 && Index < 12 && Index < Document.GetNode(Special).NumProperties; ++Index)
        {
            const FFBXProperty& Property = Document.GetProperty(Document.GetNode(Special), Index);
            const double        Number   = Document.GetNumber(Property);
            const int64         Integer  = Document.GetInteger(Property);
            const bool bSame = Expected[Index] == 0 ? Math::IsNaN(Number) && Integer == 0
                                                    : Number == Expected[Index] * std::numeric_limits<double>::infinity() &&
                                                      Integer == (Expected[Index] > 0 ? std::numeric_limits<int64>::max() : std::numeric_limits<int64>::min());
            if (!bSame)
            {
                LOG_ERROR("special number %d reads as %f and %lld", Index, Number, Integer);
            }

            TEST_EXPECT(bSame);
        }

        TEST_EXPECT(Large >= 0 && Document.GetNode(Large).NumProperties == 5);
        if (Large >= 0 && Document.GetNode(Large).NumProperties == 5)
        {
            const FFBXNode& Node = Document.GetNode(Large);
            TEST_EXPECT(Document.GetInteger(Document.GetProperty(Node, 0)) == std::numeric_limits<int64>::max() && Document.GetInteger(Document.GetProperty(Node, 1)) == std::numeric_limits<int64>::min());
            TEST_EXPECT(Document.GetInteger(Document.GetProperty(Node, 2)) == 0 && Document.GetInteger(Document.GetProperty(Node, 3)) == std::numeric_limits<int64>::max() &&
                        Document.GetInteger(Document.GetProperty(Node, 4)) == 2);
        }

        TArray<int32> Integers;
        TEST_EXPECT(Values >= 0 && Document.GetArray(Document.GetProperty(Document.GetNode(Values), 0), Integers) && Integers.Size() == 5);
        TEST_EXPECT(Integers.Size() == 5 && Integers[0] == std::numeric_limits<int32>::max() && Integers[1] == std::numeric_limits<int32>::min() && Integers[2] == 0 && Integers[3] == -3 &&
                    Integers[4] == std::numeric_limits<int32>::max());
    }

    TEST_SECTION(TEXT("Damaged binary files refused with the offset and the node where they fail"));
    {
        FString Error;
        TArray64<uint8> Valid;
        TEST_EXPECT(LoadBytes(GetFBXFixturePath(TEXT("types_7400.fbx")), Valid));

        // Every cut short before the end of the last node fails, none of them crashing
        FFBXDocument Whole;
        TArray64<uint8> Copy = Valid;
        TEST_EXPECT(Whole.Read(::Move(Copy), Error));
        int32 Accepted = 0;
        for (int32 Length = 27; Length < Valid.Size() - 200; Length += 7)
        {
            TArray64<uint8> Cut(Valid.Data(), Length);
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
            const auto ArrayFile = [Version](uint32 Count, uint32 Encoding, const TArray64<uint8>& Stored)
            {
                FFBXWriter Writer(Version);
                const int32 Start = Writer.Open("Values", 1);
                Writer.AddArray('i', Count, Encoding, Stored);
                Writer.Close(Start, false);
                Writer.AddNull();
                return Writer.Bytes;
            };

            const TArray64<uint8> Twelve = { 1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0 };
            TEST_EXPECT(RefusesWith(ArrayFile(4, 0, Twelve), TEXT("stored in 12 bytes, which should be 16"), Error));
            TEST_EXPECT(RefusesWith(ArrayFile(3, 2, Twelve), TEXT("unknown encoding 2"), Error));
            TEST_EXPECT(RefusesWith(ArrayFile(3, 1, Twelve), TEXT("don't inflate"), Error));
            TEST_EXPECT(RefusesWith(ArrayFile(100000000, 1, Twelve), TEXT("more than its 12 deflated bytes"), Error));

            // Arrays and strings past 2 GB, which the reader can't hold
            TEST_EXPECT(RefusesWith(ArrayFile(0x40000000u, 0, Twelve), TEXT("1073741824 elements, more than the reader can hold"), Error));
            FFBXWriter Long(Version);
            const int32 Named = Long.Open("Named", 1);
            Long.AddProperty('S', 0x80000000u);
            Long.Close(Named, false);
            Long.AddNull();
            TEST_EXPECT(RefusesWith(Long.Bytes, TEXT("a string of 2147483648 bytes, more than the reader can hold"), Error));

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
        TEST_EXPECT(RefusesText("; FBX 7.3.0 project file\nKey: 1, @\n", TEXT("can't start a token ('@')"), Error));
        TEST_EXPECT(RefusesText("; FBX 7.3.0 project file\nKey: 1 (\n", TEXT("can't start a token ('(')"), Error));
        TEST_EXPECT(RefusesText("; FBX 7.3.0 project file\nCreator: \"abc", TEXT("a string without its closing quote"), Error) && Error.Contains(TEXT("line 2")));
        TEST_EXPECT(RefusesText("; FBX 7.3.0 project file\nKey: 1.#NOPE\n", TEXT("isn't a number"), Error));
        TEST_EXPECT(RefusesText("; FBX 7.3.0 project file\nKey: 1.#INFx\n", TEXT("isn't a number"), Error));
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
            TArray64<uint8> Bytes;
            if (!LoadBytes(Path, Bytes))
            {
                TEST_EXPECT(!IsInRepository(Scenes.GetMemberName(Index)));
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
            TArray64<uint8> Bytes;
            if (!LoadBytes(Paths::GetEngineDir() + TEXT("/") + File, Bytes))
            {
                TEST_EXPECT(!IsInRepository(File));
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
                const FFBXObject& Entry = Scene.GetObjectAt(Object);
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
                Links.AddValue(Scene.GetObjectAt(Connection.Child).Id);
                Links.AddValue(Scene.GetObjectAt(Connection.Parent).Id);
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

                const FFBXTransform Transform = Scene.GetTransform(Scene.GetObjectAt(Object));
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
                Object = Scene.GetObjectAt(Candidate).Name == Expected.GetMemberName(Index) ? Candidate : Object;
            }

            const FJsonValue& Reference = Expected.GetMemberValue(Index);
            const bool bSame = Object > 0 && MatchesMatrix(FFBXScene::ComputeLocalTransform(Scene.GetTransform(Scene.GetObjectAt(Object))), *Reference.Find(TEXT("local")), 1.0e-9) &&
                               MatchesMatrix(FFBXScene::ComputeGeometricTransform(Scene.GetTransform(Scene.GetObjectAt(Object))), *Reference.Find(TEXT("geometric")), 1.0e-9) &&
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
        TEST_EXPECT(Scene.GetNumObjects() >= 3 && Scene.GetObjectAt(1).Class == TEXT("Model") && Scene.GetObjectAt(1).Name == TEXT("Cube") && Scene.GetObjectAt(1).SubClass == TEXT("Mesh"));
        TArray<int32> Geometries;
        Scene.GetChildren(1, TEXT("Geometry"), nullptr, Geometries);
        TEST_EXPECT(Geometries.Size() == 1 && Scene.GetObjectAt(Geometries[0]).Name == TEXT("Cube") && Scene.GetObjectAt(Geometries[0]).Node == Scene.GetObjectAt(1).Node);
        const FFBXTransform Transform = Scene.GetTransform(Scene.GetObjectAt(1));
        TEST_EXPECT(Transform.Translation[2] == -1.5 && Scene.GetInteger(Scene.GetObjectAt(1), TEXT("QuaternionInterpolate"), 7) == 0);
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
        TArray64<uint8> Bytes;
        Bytes.Append(reinterpret_cast<const uint8*>(Version7), static_cast<int32>(std::strlen(Version7)));
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(Document.Read(::Move(Bytes), Error) && Scene.Read(Document, Error) && Scene.GetNumObjects() == 5);
        if (Scene.GetNumObjects() == 5)
        {
            const FFBXTransform Hidden = Scene.GetTransform(Scene.GetObjectAt(1));
            TEST_EXPECT(Hidden.GeometricTranslation[1] == 2.0 && !Scene.IsVisible(1) && !Scene.IsVisible(2) && Scene.GetParentModel(2) == 1);
            TEST_EXPECT(Scene.GetNumber(Scene.GetObjectAt(3), TEXT("DiffuseFactor"), 0.0) == 0.25 && Scene.GetNumber(Scene.GetObjectAt(4), TEXT("DiffuseFactor"), 0.0) == 0.75);
            double Color[3] = {};
            TEST_EXPECT(Scene.GetVector(Scene.GetObjectAt(4), TEXT("Maya|baseColor"), Color) && Color[2] == 0.3);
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
        TArray64<uint8> Bytes6;
        Bytes6.Append(reinterpret_cast<const uint8*>(Version6), static_cast<int32>(std::strlen(Version6)));
        FFBXDocument Document6;
        FFBXScene    Scene6;
        TEST_EXPECT(Document6.Read(::Move(Bytes6), Error) && Scene6.Read(Document6, Error) && Scene6.GetNumObjects() == 3);
        TEST_EXPECT(Scene6.GetNumObjects() == 3 && Scene6.GetParentModel(1) == 0 && Scene6.GetParentModel(2) == 1 && Scene6.GetTransform(Scene6.GetObjectAt(1)).Rotation[1] == 90.0);
    }

    TEST_SECTION(TEXT("Layer elements in every mapping and reference resolved by FBX's rules, edges, Layer nodes, a shape, a line and NURBS"));
    {
        FJsonValue   Expected;
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(Json::LoadFromFile(GetFBXFixturePath(TEXT("layers.json")), Expected));
        TEST_EXPECT(ReadFixture(TEXT("layers.fbx"), Document, Error) && Scene.Read(Document, Error));
        FFBXMesh Mesh;
        TEST_EXPECT(Scene.FindObject(10) > 0 && Scene.ReadMesh(Scene.FindObject(10), Mesh, Error) && Mesh.PolygonStarts.Size() == 4 && Mesh.PolygonVertices.Size() == 11);
        TEST_EXPECT(Mesh.Layers.Size() == 2 && Mesh.Layers[0].Elements.Size() == 3 && Mesh.Layers[1].Elements[0].Type == TEXT("LayerElementUV") && Mesh.Layers[1].Elements[0].TypedIndex == 1);

        const FJsonValue& Elements = *Expected.Find(TEXT("elements"));
        TEST_EXPECT(Mesh.Elements.Size() == Elements.Num());
        for (int32 Index = 0; Index < Elements.Num() && Index < Mesh.Elements.Size(); ++Index)
        {
            const FJsonValue&       Reference = Elements[Index];
            const FFBXLayerElement& Element   = Mesh.Elements[Index];
            const EFBXMapping       Target    = Reference.Find(TEXT("target"))->GetStringOr(TEXT("")) == TEXT("edge") ? EFBXMapping::ByEdge : EFBXMapping::ByPolygonVertex;
            TArray<double> Values;
            const bool bSame = Element.Type == Reference.Find(TEXT("type"))->GetStringOr(TEXT("")) && Element.TypedIndex == Reference.Find(TEXT("typedIndex"))->GetInt64Or(-1) &&
                               Element.Name == Reference.Find(TEXT("name"))->GetStringOr(TEXT("-")) && FFBXScene::ResolveElement(Mesh, Element, Target, Values, Error) &&
                               CompareNumbers(Values, *Reference.Find(TEXT("values")), 0.0);
            if (!bSame)
            {
                LOG_ERROR("layers.fbx: %s %d differs: %s", *Element.Type, Element.TypedIndex, *Error);
            }

            TEST_EXPECT(bSame);
        }

        const FJsonValue& EdgePoints = *Expected.Find(TEXT("edgePoints"));
        bool bEdges = Mesh.Edges.Size() * 2 == EdgePoints.Num();
        for (int32 Edge = 0; bEdges && Edge < Mesh.Edges.Size(); ++Edge)
        {
            int32 First = 0;
            int32 Second = 0;
            FFBXScene::GetEdgePoints(Mesh, Edge, First, Second);
            bEdges = First == EdgePoints[Edge * 2].GetInt64Or(-1) && Second == EdgePoints[Edge * 2 + 1].GetInt64Or(-1);
        }

        TEST_EXPECT(bEdges);

        // A polygon given value can't reach the control points, and an edge's can't reach polygon vertices
        TArray<double> Values;
        TEST_CHECK(Mesh.Elements.Size() > 6);
        TEST_EXPECT(!FFBXScene::ResolveElement(Mesh, Mesh.Elements[4], EFBXMapping::ByControlPoint, Values, Error) && Error.Contains(TEXT("can't give values by control point")));
        TEST_EXPECT(!FFBXScene::ResolveElement(Mesh, Mesh.Elements[6], EFBXMapping::ByPolygonVertex, Values, Error));

        FFBXShape        Shape;
        FFBXLine         Line;
        FFBXNurbsCurve   Curve;
        FFBXNurbsSurface Surface;
        TEST_EXPECT(Scene.ReadShape(Scene.FindObject(11), Shape, Error) && Shape.Indices.Size() == 2 && Shape.Indices[1] == 4 && Shape.Offsets[1] == 0.5 && Shape.Normals[4] == 0.1);
        TEST_EXPECT(Scene.ReadLine(Scene.FindObject(12), Line, Error) && Line.PointIndices.Size() == 5 && Line.RunStarts.Size() == 3 && Line.RunStarts[1] == 3 && Line.PointIndices[4] == 3);
        TEST_EXPECT(Scene.ReadNurbsCurve(Scene.FindObject(13), Curve, Error) && Curve.Order == 3 && Curve.bRational && Curve.Form == TEXT("Open") && Curve.Points.Size() == 12 && Curve.Points[7] == 0.7);
        TEST_EXPECT(Scene.ReadNurbsSurface(Scene.FindObject(14), Surface, Error) && Surface.CountU == 2 && Surface.CountV == 3 && Surface.StepV == 5 && Surface.FormV == TEXT("Periodic") &&
                    Surface.bFlipNormals && Surface.KnotsV.Size() == 5 && Surface.Points.Size() == 24);
    }

    TEST_SECTION(TEXT("Meshes as Blender's own geometry reader makes them: control points, polygons, normals, UVs, colours, materials, smoothing and creases"));
    {
        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(GetFBXFixturePath(TEXT("fbx_meshes.json")), Expected));
        for (int32 FileIndex = 0; FileIndex < Expected.NumMembers(); ++FileIndex)
        {
            const FString& File = Expected.GetMemberName(FileIndex);
            TArray64<uint8> Bytes;
            if (!LoadBytes(Paths::GetEngineDir() + TEXT("/") + File, Bytes))
            {
                TEST_EXPECT(!IsInRepository(File));
                LOG_INFO("%s isn't on this machine, so it's skipped", *File);
                continue;
            }

            FFBXDocument Document;
            FFBXScene    Scene;
            FString      Error;
            TEST_EXPECT(Document.Read(::Move(Bytes), Error) && Scene.Read(Document, Error));
            const FJsonValue& Meshes = Expected.GetMemberValue(FileIndex);
            for (int32 MeshIndex = 0; MeshIndex < Meshes.Num(); ++MeshIndex)
            {
                const FJsonValue& Reference = Meshes[MeshIndex];
                FFBXMesh Mesh;
                FString  Difference;
                const int32 Object = Scene.FindObject(Reference.Find(TEXT("id"))->GetInt64Or(-1));
                if (Object < 0 || !Scene.ReadMesh(Object, Mesh, Error) || !MatchesBlenderMesh(Mesh, Reference, Difference))
                {
                    LOG_ERROR("%s mesh %lld: %s%s", *File, Reference.Find(TEXT("id"))->GetInt64Or(-1), *Error, *Difference);
                    TEST_EXPECT(false);
                }
            }
        }
    }


    TEST_SECTION(TEXT("Materials, textures and videos as Blender's FBX importer reads them, embedded images included"));
    {
        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(GetFBXFixturePath(TEXT("fbx_materials.json")), Expected));
        for (int32 FileIndex = 0; FileIndex < Expected.NumMembers(); ++FileIndex)
        {
            const FString& File = Expected.GetMemberName(FileIndex);
            TArray64<uint8> Bytes;
            if (!LoadBytes(Paths::GetEngineDir() + TEXT("/") + File, Bytes))
            {
                TEST_EXPECT(!IsInRepository(File));
                LOG_INFO("%s isn't on this machine, so it's skipped", *File);
                continue;
            }

            FFBXDocument Document;
            FFBXScene    Scene;
            FString      Error;
            TEST_EXPECT(Document.Read(::Move(Bytes), Error) && Scene.Read(Document, Error));
            const FJsonValue& Reference = Expected.GetMemberValue(FileIndex);
            int32 NumDifferent = 0;

            const FJsonValue& Materials = *Reference.Find(TEXT("materials"));
            for (int32 Index = 0; Index < Materials.Num(); ++Index)
            {
                const FJsonValue& Wanted   = Materials[Index];
                const int32       Material = Scene.FindObject(Wanted.Find(TEXT("id"))->GetInt64Or(-1));
                bool bSame = Material > 0 && Scene.GetShadingModel(Material) == Wanted.Find(TEXT("shading"))->GetStringOr(TEXT("-"));

                // A Phong material's properties fall back on the Phong template as Blender's do; another's are compared where it has them
                const bool        bPhong = bSame && Scene.GetShadingModel(Material) == TEXT("phong");
                const FJsonValue& Values = *Wanted.Find(bPhong ? TEXT("templated") : TEXT("own"));
                for (int32 Property = 0; bSame && Property < Values.NumMembers(); ++Property)
                {
                    const FFBXObject&        Object = Scene.GetObjectAt(Material);
                    const FString&           Name   = Values.GetMemberName(Property);
                    const FJsonValue&        Value  = Values.GetMemberValue(Property);
                    const FFBXPropertyValue* Found  = nullptr;
                    if (bPhong)
                    {
                        Found = Scene.FindProperty(Object, *Name);
                    }
                    else
                    {
                        for (const FFBXPropertyValue& Own : Object.Properties)
                        {
                            Found = Own.Name == Name ? &Own : Found;
                        }
                    }

                    if (Value.IsNull() || (Value.IsArray() && Value.Num() == 0))
                    {
                        bSame = !Found;
                        continue;
                    }

                    const int32 Count = Value.IsArray() ? Value.Num() : 1;
                    bSame = Found && Found->NumValues >= Count;
                    for (int32 Component = 0; bSame && Component < Count; ++Component)
                    {
                        const double Number = Value.IsArray() ? Value[Component].GetDoubleOr(1.0e300) : Value.GetDoubleOr(1.0e300);
                        bSame = TestMath::IsNearRelative(Scene.GetValueNumber(*Found, Component), Number, 1.0e-6);
                    }
                }

                TArray<FFBXTextureLink> Links;
                const FJsonValue& WantedLinks = *Wanted.Find(TEXT("links"));
                if (bSame)
                {
                    Scene.GetTextureLinks(Material, Links);
                }

                bSame = bSame && Links.Size() == WantedLinks.Num();
                for (int32 Link = 0; bSame && Link < Links.Size(); ++Link)
                {
                    bSame = Scene.GetObjectAt(Links[Link].Texture).Id == WantedLinks[Link][0].GetInt64Or(-1) && Links[Link].Property == WantedLinks[Link][1].GetStringOr(TEXT(""));
                }

                NumDifferent += bSame ? 0 : 1;
            }

            const FJsonValue& Textures = *Reference.Find(TEXT("textures"));
            for (int32 Index = 0; Index < Textures.Num(); ++Index)
            {
                const FJsonValue& Wanted  = Textures[Index];
                const int32       Texture = Scene.FindObject(Wanted.Find(TEXT("id"))->GetInt64Or(-1));
                if (Texture <= 0)
                {
                    ++NumDifferent;
                    continue;
                }

                const FFBXTexture Read = Scene.ReadTexture(Texture);
                const FJsonValue* UVSet = Wanted.Find(TEXT("uvSet"));
                bool bSame = Read.FileName == Wanted.Find(TEXT("fileName"))->GetStringOr(TEXT("-")) && Read.RelativeFileName == Wanted.Find(TEXT("relativeFileName"))->GetStringOr(TEXT("-")) &&
                             Read.UVSet == (UVSet && UVSet->IsString() ? UVSet->GetStringOr(TEXT("")) : FString()) && Read.WrapU == Wanted.Find(TEXT("wrapU"))->GetInt64Or(-1) &&
                             Read.WrapV == Wanted.Find(TEXT("wrapV"))->GetInt64Or(-1) && (Read.Video >= 0 ? Scene.GetObjectAt(Read.Video).Id : 0) == Wanted.Find(TEXT("video"))->GetInt64Or(-1);
                const double* Parts[3] = { Read.Translation, Read.Rotation, Read.Scaling };
                const CHAR_T* Names[3] = { TEXT("translation"), TEXT("rotation"), TEXT("scaling") };
                for (int32 Part = 0; bSame && Part < 3; ++Part)
                {
                    for (int32 Axis = 0; Axis < 3; ++Axis)
                    {
                        bSame = bSame && std::fabs(Parts[Part][Axis] - (*Wanted.Find(Names[Part]))[Axis].GetDoubleOr(1.0e300)) <= 1.0e-9;
                    }
                }

                NumDifferent += bSame ? 0 : 1;
            }

            const FJsonValue& Videos = *Reference.Find(TEXT("videos"));
            for (int32 Index = 0; Index < Videos.Num(); ++Index)
            {
                const int32 Video = Scene.FindObject(Videos[Index].Find(TEXT("id"))->GetInt64Or(-1));
                TArray64<uint8> Content;
                FCRC32 CRC;
                if (Video > 0)
                {
                    Scene.ReadVideoContent(Video, Content);
                    CRC.Add(Content.Data(), Content.Size());
                }

                NumDifferent += Video > 0 && Content.Size() == Videos[Index].Find(TEXT("contentSize"))->GetInt64Or(-1) &&
                                CRC.Get() == static_cast<uint32>(Videos[Index].Find(TEXT("contentCrc"))->GetInt64Or(0)) ? 0 : 1;
            }

            if (NumDifferent > 0)
            {
                LOG_ERROR("%s: %d materials, textures or videos differ from Blender's", *File, NumDifferent);
            }

            TEST_EXPECT(NumDifferent == 0);
        }
    }

    TEST_SECTION(TEXT("Compound properties, layered textures, a texture's cropping, and base64 content in ASCII"));
    {
        static constexpr const char* Text = R"(; FBX 7.4.0 project file
FBXHeaderExtension:  {
	FBXVersion: 7400
}
Objects:  {
	Material: 1, "Material::Mat", "" {
		ShadingModel: "Phong"
		Properties70:  {
			P: "Maya", "Compound", "", ""
			P: "Maya|baseColor", "Color", "", "A",0.5,0.5,0.5
			P: "Maya|metalness", "Number", "", "A",0.25
		}
	}
	LayeredTexture: 2, "LayeredTexture::Stack", "" {
		BlendModes: 0,1
		Alphas: 1,0.5
	}
	Texture: 3, "Texture::Base", "" {
		FileName: "C:/base.png"
		RelativeFilename: "base.png"
		Cropping: 1,2,3,4
		Properties70:  {
			P: "UVSet", "KString", "", "", "Second"
			P: "WrapModeU", "enum", "", "",1
		}
	}
	Texture: 4, "Texture::Detail", "" {
	}
	Video: 5, "Video::BaseImage", "Clip" {
		Type: "Clip"
		Content: , 
"aGVsbG8gd29y", "bGQ="
	}
}
Connections:  {
	C: "OP",2,1, "Maya|baseColor"
	C: "OO",3,2
	C: "OO",4,2
	C: "OO",5,3
}
)";
        TArray64<uint8> Bytes;
        Bytes.Append(reinterpret_cast<const uint8*>(Text), static_cast<int32>(std::strlen(Text)));
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(Document.Read(::Move(Bytes), Error) && Scene.Read(Document, Error) && Scene.GetNumObjects() == 6);
        if (Scene.GetNumObjects() == 6)
        {
            TArray<const FFBXPropertyValue*> Compound;
            Scene.GetCompoundProperties(Scene.GetObjectAt(1), FString(TEXT("Maya")), Compound);
            TEST_EXPECT(Compound.Size() == 2 && Compound[1]->Name == TEXT("Maya|metalness") && Scene.GetShadingModel(1) == TEXT("phong"));

            TArray<FFBXTextureLink> Links;
            Scene.GetTextureLinks(1, Links);
            const FFBXLayeredTexture Layered = Scene.ReadLayeredTexture(2);
            TEST_EXPECT(Links.Size() == 1 && Links[0].Texture == 2 && Links[0].Property == TEXT("Maya|baseColor"));
            TEST_EXPECT(Layered.Layers.Size() == 2 && Layered.Layers[1] == 4 && Layered.BlendModes[1] == 1 && Layered.Alphas[1] == 0.5);

            const FFBXTexture Texture = Scene.ReadTexture(3);
            TEST_EXPECT(Texture.FileName == TEXT("C:/base.png") && Texture.RelativeFileName == TEXT("base.png") && Texture.Cropping[3] == 4 && Texture.UVSet == TEXT("Second") &&
                        Texture.WrapU == 1 && Texture.Video == 5);

            TArray64<uint8> Content;
            TEST_EXPECT(Scene.ReadVideoContent(5, Content) && Content.Size() == 11 && std::memcmp(Content.Data(), "hello world", 11) == 0 && Scene.ReadVideo(5).bHasContent);
        }
    }

    TEST_SECTION(TEXT("Skins, blend shapes, bind poses and animation of Blender's rig as Blender's parser and importer read them"));
    {
        FJsonValue   Expected;
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(Json::LoadFromFile(GetFBXFixturePath(TEXT("fbx_animation.json")), Expected));
        TEST_EXPECT(ReadFixture(TEXT("blender_rig.fbx"), Document, Error) && Scene.Read(Document, Error));
        const auto IdOf = [&Scene](int32 Object) { return Object >= 0 ? Scene.GetObjectAt(Object).Id : -1; };
        int32 NumDifferent = 0;

        const FJsonValue& Skins = *Expected.Find(TEXT("skins"));
        for (int32 Index = 0; Index < Skins.Num(); ++Index)
        {
            const FJsonValue& Wanted = Skins[Index];
            const int32 Skin = Scene.FindObject(Wanted.Find(TEXT("id"))->GetInt64Or(-1));
            TArray<int32> Deformers;
            FFBXSkin Read;
            Scene.GetDeformers(Scene.FindObject(Wanted.Find(TEXT("geometry"))->GetInt64Or(-1)), TEXT("Skin"), Deformers);
            const FJsonValue& Clusters = *Wanted.Find(TEXT("clusters"));
            bool bSame = Deformers.Size() == 1 && Deformers[0] == Skin && Scene.ReadSkin(Skin, Read, Error) && Read.Clusters.Size() == Clusters.Num();
            for (int32 Cluster = 0; bSame && Cluster < Clusters.Num(); ++Cluster)
            {
                FFBXCluster Data;
                TArray<double> Indices;
                for (int32 Point : (Scene.ReadCluster(Read.Clusters[Cluster], Data, Error), Data.Indices))
                {
                    Indices.Add(Point);
                }

                bSame = IdOf(Read.Clusters[Cluster]) == Clusters[Cluster].Find(TEXT("id"))->GetInt64Or(-1) && IdOf(Data.Model) == Clusters[Cluster].Find(TEXT("model"))->GetInt64Or(-1) &&
                        CompareNumbers(Indices, *Clusters[Cluster].Find(TEXT("indices")), 0.0) && CompareNumbers(Data.Weights, *Clusters[Cluster].Find(TEXT("weights")), 0.0) &&
                        MatchesMatrix(Data.Transform, *Clusters[Cluster].Find(TEXT("transform")), 0.0) && MatchesMatrix(Data.TransformLink, *Clusters[Cluster].Find(TEXT("transformLink")), 0.0);
            }

            NumDifferent += bSame ? 0 : 1;
        }

        const FJsonValue& BlendShapes = *Expected.Find(TEXT("blendShapes"));
        for (int32 Index = 0; Index < BlendShapes.Num(); ++Index)
        {
            const FJsonValue& Channels = *BlendShapes[Index].Find(TEXT("channels"));
            TArray<int32> Read;
            Scene.GetBlendShapeChannels(Scene.FindObject(BlendShapes[Index].Find(TEXT("id"))->GetInt64Or(-1)), Read);
            bool bSame = Read.Size() == Channels.Num();
            for (int32 Channel = 0; bSame && Channel < Channels.Num(); ++Channel)
            {
                const FFBXBlendShapeChannel Data   = Scene.ReadBlendShapeChannel(Read[Channel]);
                const FJsonValue&           Shapes = *Channels[Channel].Find(TEXT("shapes"));
                bSame = IdOf(Read[Channel]) == Channels[Channel].Find(TEXT("id"))->GetInt64Or(-1) &&
                        Data.DeformPercent == Channels[Channel].Find(TEXT("deformPercent"))->GetDoubleOr(-1.0) && CompareNumbers(Data.FullWeights, *Channels[Channel].Find(TEXT("fullWeights")), 0.0) &&
                        Data.Shapes.Size() == Shapes.Num();
                for (int32 Shape = 0; bSame && Shape < Shapes.Num(); ++Shape)
                {
                    bSame = IdOf(Data.Shapes[Shape]) == Shapes[Shape].GetInt64Or(-1);
                }
            }

            NumDifferent += bSame ? 0 : 1;
        }

        const FJsonValue& Poses = *Expected.Find(TEXT("poses"));
        for (int32 Index = 0; Index < Poses.Num(); ++Index)
        {
            FFBXPose Read;
            const FJsonValue& Nodes = *Poses[Index].Find(TEXT("nodes"));
            bool bSame = Scene.ReadPose(Scene.FindObject(Poses[Index].Find(TEXT("id"))->GetInt64Or(-1)), Read, Error) && Read.Type == Poses[Index].Find(TEXT("type"))->GetStringOr(TEXT("")) &&
                         Read.Nodes.Size() == Nodes.Num();
            for (int32 Node = 0; bSame && Node < Nodes.Num(); ++Node)
            {
                bSame = IdOf(Read.Nodes[Node].Model) == Nodes[Node].Find(TEXT("model"))->GetInt64Or(-1) && MatchesMatrix(Read.Nodes[Node].Matrix, *Nodes[Node].Find(TEXT("matrix")), 0.0);
            }

            NumDifferent += bSame ? 0 : 1;
        }

        const FJsonValue& Stacks = *Expected.Find(TEXT("stacks"));
        TArray<int32> AllStacks;
        Scene.GetAnimationStacks(AllStacks);
        TEST_EXPECT(AllStacks.Size() == Stacks.Num());
        for (int32 Index = 0; Index < Stacks.Num(); ++Index)
        {
            const FJsonValue&        Wanted = Stacks[Index];
            const FFBXAnimationStack Stack  = Scene.ReadAnimationStack(Scene.FindObject(Wanted.Find(TEXT("id"))->GetInt64Or(-1)));
            const FJsonValue&        Layers = *Wanted.Find(TEXT("layers"));
            bool bSame = Stack.LocalStart == Wanted.Find(TEXT("localStart"))->GetInt64Or(-1) && Stack.LocalStop == Wanted.Find(TEXT("localStop"))->GetInt64Or(-1) && Stack.Layers.Size() == Layers.Num();
            for (int32 Layer = 0; bSame && Layer < Layers.Num(); ++Layer)
            {
                const FFBXAnimationLayer Read  = Scene.ReadAnimationLayer(Stack.Layers[Layer]);
                const FJsonValue&        Nodes = *Layers[Layer].Find(TEXT("nodes"));
                bSame = IdOf(Stack.Layers[Layer]) == Layers[Layer].Find(TEXT("id"))->GetInt64Or(-1) && Read.CurveNodes.Size() == Nodes.Num();
                for (int32 Node = 0; bSame && Node < Nodes.Num(); ++Node)
                {
                    const FFBXCurveNode CurveNode = Scene.ReadCurveNode(Read.CurveNodes[Node]);
                    const FJsonValue&   Channels  = *Nodes[Node].Find(TEXT("channels"));
                    bSame = IdOf(Read.CurveNodes[Node]) == Nodes[Node].Find(TEXT("id"))->GetInt64Or(-1) && IdOf(CurveNode.Target) == Nodes[Node].Find(TEXT("target"))->GetInt64Or(-1) &&
                            CurveNode.Property == Nodes[Node].Find(TEXT("property"))->GetStringOr(TEXT("-")) && CurveNode.Channels.Size() == Channels.Num();
                    for (int32 Channel = 0; bSame && Channel < Channels.Num(); ++Channel)
                    {
                        const FFBXCurveChannel& Read2 = CurveNode.Channels[Channel];
                        const FJsonValue&       Want  = Channels[Channel];
                        bSame = Read2.Name == Want.Find(TEXT("name"))->GetStringOr(TEXT("-")) && Read2.Default == Want.Find(TEXT("default"))->GetDoubleOr(1.0e300) &&
                                (Read2.Curve >= 0 ? IdOf(Read2.Curve) : 0) == Want.Find(TEXT("curve"))->GetInt64Or(-1);
                        FFBXCurve Curve;
                        if (bSame && Read2.Curve >= 0)
                        {
                            bSame = Scene.ReadCurve(Read2.Curve, Curve, Error);

                            TArray<double> Times;
                            TArray<double> Values;
                            for (const FFBXCurveKey& Key : Curve.Keys)
                            {
                                Times.Add(static_cast<double>(Key.Time));
                                Values.Add(Key.Value);
                            }

                            bSame = bSame && CompareNumbers(Times, *Want.Find(TEXT("times")), 0.0) && CompareNumbers(Values, *Want.Find(TEXT("values")), 0.0);
                        }
                    }
                }
            }

            NumDifferent += bSame ? 0 : 1;
        }

        if (NumDifferent > 0)
        {
            LOG_ERROR("blender_rig.fbx: %d skins, blend shapes, poses or stacks differ: %s", NumDifferent, *Error);
        }

        TEST_EXPECT(NumDifferent == 0);
    }

    TEST_SECTION(TEXT("Curves of every interpolation, weights and extrapolation evaluated as FBX documents them"));
    {
        FJsonValue   Expected;
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(Json::LoadFromFile(GetFBXFixturePath(TEXT("curves.json")), Expected));
        TEST_EXPECT(ReadFixture(TEXT("curves.fbx"), Document, Error) && Scene.Read(Document, Error));
        for (int32 Index = 0; Index < Expected.NumMembers(); ++Index)
        {
            FFBXCurve Curve;
            const bool bRead = Scene.FindObject(1000 + Index) > 0 && Scene.ReadCurve(Scene.FindObject(1000 + Index), Curve, Error);
            const FJsonValue& Samples = Expected.GetMemberValue(Index);
            int32 NumDifferent = bRead ? 0 : 1;
            for (int32 Sample = 0; bRead && Sample < Samples.Num(); ++Sample)
            {
                const double Value  = FFBXScene::EvaluateCurve(Curve, Samples[Sample][0].GetInt64Or(0), Scene.GetTimeUnitsPerSecond());
                const double Wanted = Samples[Sample][1].GetDoubleOr(1.0e300);
                NumDifferent += std::fabs(Value - Wanted) <= 1.0e-9 * std::fmax(1.0, std::fabs(Wanted)) ? 0 : 1;
            }

            if (NumDifferent > 0)
            {
                LOG_ERROR("the %s curve differs at %d of %d times: %s", *Expected.GetMemberName(Index), NumDifferent, Samples.Num(), *Error);
            }

            TEST_EXPECT(NumDifferent == 0);
        }
    }

    TEST_SECTION(TEXT("Version 6's takes as stacks, layers, curve nodes and curves; constraints, display layers and selection sets"));
    {
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(ReadFixture(TEXT("ascii_6100.fbx"), Document, Error) && Scene.Read(Document, Error));
        TArray<int32> Stacks;
        Scene.GetAnimationStacks(Stacks);
        TEST_EXPECT(Stacks.Size() == 1 && Scene.GetObjectAt(Stacks[0]).Name == TEXT("Take 001"));
        if (Stacks.Size() == 1)
        {
            const FFBXAnimationStack Stack = Scene.ReadAnimationStack(Stacks[0]);
            TEST_EXPECT(Stack.LocalStart == 0 && Stack.LocalStop == 46186158000 && Stack.Layers.Size() == 1);
            const FFBXAnimationLayer Layer = Scene.ReadAnimationLayer(Stack.Layers.IsEmpty() ? 0 : Stack.Layers[0]);
            const FFBXCurveNode Node = Scene.ReadCurveNode(Layer.CurveNodes.IsEmpty() ? 0 : Layer.CurveNodes[0]);
            FFBXCurve Curve;
            TEST_EXPECT(Layer.CurveNodes.Size() == 1 && Node.Target == 1 && Node.Property == TEXT("Lcl Translation") && Node.Channels.Size() == 1 && Node.Channels[0].Name == TEXT("d|X"));
            TEST_EXPECT(Node.Channels.Size() == 1 && Scene.ReadCurve(Node.Channels[0].Curve, Curve, Error) && Curve.Keys.Size() == 2 && Curve.Keys[1].Value == 1.5 &&
                        FFBXScene::EvaluateCurve(Curve, 46186158000 / 2, Scene.GetTimeUnitsPerSecond()) == 0.75);
        }

        static constexpr const char* Text = R"(; FBX 7.4.0 project file
FBXHeaderExtension:  {
	FBXVersion: 7400
}
Objects:  {
	Model: 1, "Model::A", "Null" {
	}
	Model: 2, "Model::B", "Null" {
	}
	Constraint: 3, "Constraint::Follow", "Position From Positions" {
		Properties70:  {
			P: "Weight", "Number", "", "A",50
			P: "Active", "bool", "", "",0
		}
	}
	CollectionExclusive: 4, "DisplayLayer::Layer1", "DisplayLayer" {
	}
	SelectionNode: 5, "SelectionNode::", "" {
		VertexIndexArray: *2 {
			a: 1,2
		}
		PolygonIndexArray: *1 {
			a: 0
		}
	}
	SelectionSet: 6, "SelectionSet::Set", "" {
	}
}
Connections:  {
	C: "OP",1,3, "Constrained Object"
	C: "OP",2,3, "Source"
	C: "OO",1,4
	C: "OO",2,4
	C: "OO",1,5
	C: "OO",5,6
}
)";
        TArray64<uint8> Bytes;
        Bytes.Append(reinterpret_cast<const uint8*>(Text), static_cast<int32>(std::strlen(Text)));
        FFBXDocument Inline;
        FFBXScene    InlineScene;
        TEST_EXPECT(Inline.Read(::Move(Bytes), Error) && InlineScene.Read(Inline, Error) && InlineScene.GetNumObjects() == 7);
        if (InlineScene.GetNumObjects() == 7)
        {
            const FFBXConstraint Constraint = InlineScene.ReadConstraint(3);
            TEST_EXPECT(Constraint.Type == TEXT("Position From Positions") && Constraint.Constrained == 1 && Constraint.Sources.Size() == 1 && Constraint.Sources[0] == 2 &&
                        Constraint.Weight == 50.0 && !Constraint.bActive);
            TArray<int32> Members;
            InlineScene.GetCollectionMembers(4, Members);
            TArray<FFBXSelectionNode> Selection;
            InlineScene.ReadSelectionSet(6, Selection);
            TEST_EXPECT(Members.Size() == 2 && Members[1] == 2);
            TEST_EXPECT(Selection.Size() == 1 && Selection[0].Object == 1 && Selection[0].Vertices.Size() == 2 && Selection[0].Vertices[1] == 2 && Selection[0].Polygons.Size() == 1);
        }
    }

    TEST_END();
}
