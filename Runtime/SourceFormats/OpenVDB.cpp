#include "Core/Containers/StringConversion.h"
#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "SourceFormats/OpenVDB.h"

#include <limits>

// OpenVDB's file layout, following OpenVDB 13's io::Archive, io::File and io::GridDescriptor: a 64-bit magic number, the file version, the
// library's major and minor versions, a byte saying whether grid descriptors carry offsets, and a 36-character UUID; the file's metadata;
// the grid count; then each grid's descriptor (unique name, type, instance parent and the offsets of its data, buffers and end) with its
// data, the next descriptor at the end of the last grid's data. A grid's data starts with its compression flags and its metadata, then its
// transform, topology and buffers. Strings are a 32-bit length and that many bytes; everything is little-endian

static constexpr uint64 Magic          = 0x56444220;
static constexpr uint64 UuidLength     = 36;
static constexpr uint64 HeaderSize     = 8 + 4 + 4 + 4 + 1 + UuidLength;
static constexpr uint32 MaxNameLength  = 1u << 20;
static constexpr CHAR_T HalfFloatSuffix[] = TEXT("_HalfFloat");

struct FOpenVDBTypeName
{
    const CHAR_T*        Name;
    EOpenVDBMetadataType Type;
};

// OpenVDB's registered metadata types by name; point indices are stored as the integers they wrap
static constexpr FOpenVDBTypeName MetadataTypes[] =
{
    { TEXT("bool"), EOpenVDBMetadataType::Bool },
    { TEXT("int32"), EOpenVDBMetadataType::Int32 },
    { TEXT("int64"), EOpenVDBMetadataType::Int64 },
    { TEXT("float"), EOpenVDBMetadataType::Float },
    { TEXT("double"), EOpenVDBMetadataType::Double },
    { TEXT("half"), EOpenVDBMetadataType::Half },
    { TEXT("string"), EOpenVDBMetadataType::String },
    { TEXT("vec2i"), EOpenVDBMetadataType::Vec2i },
    { TEXT("vec2s"), EOpenVDBMetadataType::Vec2s },
    { TEXT("vec2d"), EOpenVDBMetadataType::Vec2d },
    { TEXT("vec3i"), EOpenVDBMetadataType::Vec3i },
    { TEXT("vec3s"), EOpenVDBMetadataType::Vec3s },
    { TEXT("vec3d"), EOpenVDBMetadataType::Vec3d },
    { TEXT("vec4i"), EOpenVDBMetadataType::Vec4i },
    { TEXT("vec4s"), EOpenVDBMetadataType::Vec4s },
    { TEXT("vec4d"), EOpenVDBMetadataType::Vec4d },
    { TEXT("mat4s"), EOpenVDBMetadataType::Mat4s },
    { TEXT("mat4d"), EOpenVDBMetadataType::Mat4d },
    { TEXT("ptidx32"), EOpenVDBMetadataType::Int32 },
    { TEXT("ptidx64"), EOpenVDBMetadataType::Int64 },
    { TEXT("ptdataidx32"), EOpenVDBMetadataType::Int32 },
    { TEXT("ptdataidx64"), EOpenVDBMetadataType::Int64 },
};

struct FOpenVDBValueType
{
    const CHAR_T* Name;
    int32         Size;
    bool          bReal;
};

// The value types OpenVDB registers grids of, with the bytes a value takes and whether a grid saved as half floats halves it; a mask grid's
// values are bools
static constexpr FOpenVDBValueType ValueTypes[] =
{
    { TEXT("float"), 4, true },
    { TEXT("double"), 8, true },
    { TEXT("half"), 2, false },
    { TEXT("int32"), 4, false },
    { TEXT("int64"), 8, false },
    { TEXT("vec3i"), 12, false },
    { TEXT("vec3s"), 12, true },
    { TEXT("vec3d"), 24, true },
    { TEXT("bool"), 1, false },
    { TEXT("mask"), 1, false },
    { TEXT("ptidx32"), 4, false },
    { TEXT("ptdataidx32"), 4, false },
};

// How a node's values are stored when the active mask compresses them: which inactive values are written and whether a mask chooses between them
enum class EOpenVDBMaskCompression : int8
{
    NoMaskOrInactiveValues   = 0,
    NoMaskAndMinusBackground = 1,
    NoMaskAndOneInactiveValue = 2,
    MaskAndNoInactiveValues  = 3,
    MaskAndOneInactiveValue  = 4,
    MaskAndTwoInactiveValues = 5,
    NoMaskAndAllValues       = 6,
};

static constexpr int32 MaxTreeDepth = 8;

// Reads values in order from a file, each checked against the file's end
class FOpenVDBStream
{
public:
    FOpenVDBStream(FFileBlockReader& InReader, uint64 InPosition)
        : Reader(InReader)
        , Position(InPosition)
    {
    }

    bool Read(void* Destination, uint64 Count)
    {
        if (Count > Reader.GetSize() || Position > Reader.GetSize() - Count || (Count > 0 && !Reader.Read(Position, Destination, Count)))
        {
            return false;
        }

        Position += Count;
        return true;
    }

    template<typename ValueType>
    bool Read(ValueType& OutValue)
    {
        return Read(&OutValue, sizeof(ValueType));
    }

    bool ReadBytes(uint64 Count, TArray<uint8>& OutBytes)
    {
        OutBytes.Clear();
        if (Count > Reader.GetSize() || Position > Reader.GetSize() - Count)
        {
            return false;
        }

        OutBytes.Resize(static_cast<int32>(Count));
        return Read(OutBytes.Data(), Count);
    }

    bool ReadString(FString& OutString)
    {
        uint32        Length = 0;
        TArray<uint8> Bytes;
        if (!Read(Length) || Length > MaxNameLength || !ReadBytes(Length, Bytes))
        {
            return false;
        }

        OutString = StringCast<CHAR_T>(reinterpret_cast<const ANSICHAR*>(Bytes.Data()), static_cast<int32>(Length)).ToString();
        return true;
    }

    FORCEINLINE uint64 GetPosition() const
    {
        return Position;
    }

    FORCEINLINE void Seek(uint64 InPosition)
    {
        Position = InPosition;
    }

    bool Skip(uint64 Count)
    {
        if (Count > Reader.GetSize() || Position > Reader.GetSize() - Count)
        {
            return false;
        }

        Position += Count;
        return true;
    }

private:
    FFileBlockReader& Reader;
    uint64            Position;
};

// A count of metadata values and the values, each a name, a type name, a size and that many bytes
static bool ReadMetadataMap(FOpenVDBStream& Stream, TArray<FOpenVDBMetadata>& OutMetadata, const CHAR_T* Owner, FString& OutError)
{
    OutMetadata.Clear();
    uint32 Count = 0;
    if (!Stream.Read(Count))
    {
        OutError = FString::Printf(TEXT("%s's metadata is cut short"), Owner);
        return false;
    }

    for (uint32 Index = 0; Index < Count; ++Index)
    {
        FOpenVDBMetadata Value;
        uint32           Size = 0;
        if (!Stream.ReadString(Value.Name) || !Stream.ReadString(Value.TypeName) || !Stream.Read(Size) || !Stream.ReadBytes(Size, Value.Bytes))
        {
            OutError = FString::Printf(TEXT("%s's metadata is cut short at its value %u of %u"), Owner, Index + 1, Count);
            return false;
        }

        Value.Type = OpenVDB::GetMetadataType(Value.TypeName);
        const int32 Expected = OpenVDB::GetMetadataSize(Value.Type);
        if (Expected > 0 && static_cast<uint32>(Expected) != Size)
        {
            OutError = FString::Printf(TEXT("%s's metadata '%s' of type %s has %u bytes where it needs %d"), Owner, *Value.Name, *Value.TypeName, Size, Expected);
            return false;
        }

        OutMetadata.Add(::Move(Value));
    }

    return true;
}

EOpenVDBMetadataType OpenVDB::GetMetadataType(const FString& TypeName)
{
    for (const FOpenVDBTypeName& Entry : MetadataTypes)
    {
        if (TypeName == Entry.Name)
        {
            return Entry.Type;
        }
    }

    return EOpenVDBMetadataType::Unknown;
}

int32 OpenVDB::GetMetadataSize(EOpenVDBMetadataType Type)
{
    switch (Type)
    {
    case EOpenVDBMetadataType::Bool:   return 1;
    case EOpenVDBMetadataType::Int32:  return 4;
    case EOpenVDBMetadataType::Int64:  return 8;
    case EOpenVDBMetadataType::Float:  return 4;
    case EOpenVDBMetadataType::Double: return 8;
    case EOpenVDBMetadataType::Half:   return 2;
    case EOpenVDBMetadataType::String: return 0;
    case EOpenVDBMetadataType::Vec2i:  return 8;
    case EOpenVDBMetadataType::Vec2s:  return 8;
    case EOpenVDBMetadataType::Vec2d:  return 16;
    case EOpenVDBMetadataType::Vec3i:  return 12;
    case EOpenVDBMetadataType::Vec3s:  return 12;
    case EOpenVDBMetadataType::Vec3d:  return 24;
    case EOpenVDBMetadataType::Vec4i:  return 16;
    case EOpenVDBMetadataType::Vec4s:  return 16;
    case EOpenVDBMetadataType::Vec4d:  return 32;
    case EOpenVDBMetadataType::Mat4s:  return 64;
    case EOpenVDBMetadataType::Mat4d:  return 128;
    default:                           return -1;
    }
}

const FOpenVDBMetadata* OpenVDB::FindMetadata(const TArray<FOpenVDBMetadata>& Metadata, const FString& Name)
{
    for (const FOpenVDBMetadata& Value : Metadata)
    {
        if (Value.Name == Name)
        {
            return &Value;
        }
    }

    return nullptr;
}

bool OpenVDB::GetNumbers(const FOpenVDBMetadata& Metadata, TArray<double>& OutNumbers)
{
    OutNumbers.Clear();
    const uint8* Bytes = Metadata.Bytes.Data();
    const int32  Size  = GetMetadataSize(Metadata.Type);
    if (Size <= 0 || Metadata.Bytes.Size() != Size)
    {
        return false;
    }

    // Each type's component: a byte for bool, 32-bit integers and floats, 64-bit integers and doubles, and 16-bit halves
    switch (Metadata.Type)
    {
    case EOpenVDBMetadataType::Bool:
        OutNumbers.Add(Bytes[0] != 0 ? 1.0 : 0.0);
        return true;

    case EOpenVDBMetadataType::Half:
    {
        uint16 Bits = 0;
        Memory::Memcpy(&Bits, Bytes, sizeof(Bits));
        FFloat16 Half;
        Half.Encoded = Bits;
        OutNumbers.Add(static_cast<double>(Half.GetFloat()));
        return true;
    }

    case EOpenVDBMetadataType::Int64:
    {
        int64 Value = 0;
        Memory::Memcpy(&Value, Bytes, sizeof(Value));
        OutNumbers.Add(static_cast<double>(Value));
        return true;
    }

    case EOpenVDBMetadataType::Int32:
    case EOpenVDBMetadataType::Vec2i:
    case EOpenVDBMetadataType::Vec3i:
    case EOpenVDBMetadataType::Vec4i:
        for (int32 Offset = 0; Offset < Size; Offset += 4)
        {
            int32 Value = 0;
            Memory::Memcpy(&Value, Bytes + Offset, sizeof(Value));
            OutNumbers.Add(static_cast<double>(Value));
        }

        return true;

    case EOpenVDBMetadataType::Float:
    case EOpenVDBMetadataType::Vec2s:
    case EOpenVDBMetadataType::Vec3s:
    case EOpenVDBMetadataType::Vec4s:
    case EOpenVDBMetadataType::Mat4s:
        for (int32 Offset = 0; Offset < Size; Offset += 4)
        {
            float Value = 0.0f;
            Memory::Memcpy(&Value, Bytes + Offset, sizeof(Value));
            OutNumbers.Add(static_cast<double>(Value));
        }

        return true;

    default:
        for (int32 Offset = 0; Offset < Size; Offset += 8)
        {
            double Value = 0.0;
            Memory::Memcpy(&Value, Bytes + Offset, sizeof(Value));
            OutNumbers.Add(Value);
        }

        return true;
    }
}

int64 OpenVDB::GetInteger(const FOpenVDBMetadata* Metadata, int64 Fallback)
{
    if (!Metadata || Metadata->Bytes.Size() != GetMetadataSize(Metadata->Type))
    {
        return Fallback;
    }

    if (Metadata->Type == EOpenVDBMetadataType::Int64)
    {
        int64 Value = 0;
        Memory::Memcpy(&Value, Metadata->Bytes.Data(), sizeof(Value));
        return Value;
    }

    if (Metadata->Type == EOpenVDBMetadataType::Int32)
    {
        int32 Value = 0;
        Memory::Memcpy(&Value, Metadata->Bytes.Data(), sizeof(Value));
        return Value;
    }

    return Metadata->Type == EOpenVDBMetadataType::Bool ? (Metadata->Bytes[0] != 0 ? 1 : 0) : Fallback;
}

FString OpenVDB::GetString(const FOpenVDBMetadata* Metadata, const FString& Fallback)
{
    if (!Metadata || Metadata->Type != EOpenVDBMetadataType::String)
    {
        return Fallback;
    }

    return StringCast<CHAR_T>(reinterpret_cast<const ANSICHAR*>(Metadata->Bytes.Data()), Metadata->Bytes.Size()).ToString();
}

bool OpenVDB::ParseGridType(const FString& GridType, FString& OutValueType, TArray<int32>& OutLog2Dims)
{
    OutValueType.Clear();
    OutLog2Dims.Clear();
    if (!GridType.StartsWith(TEXT("Tree_")))
    {
        return false;
    }

    // The node sizes are the trailing numbers; what lies between them and "Tree_" is the value type, which may hold underscores itself
    int32 End = GridType.Length();
    while (End > 5)
    {
        int32 Start = End;
        while (Start > 5 && GridType[Start - 1] >= TEXT('0') && GridType[Start - 1] <= TEXT('9'))
        {
            --Start;
        }

        if (Start == End || Start <= 5 || GridType[Start - 1] != TEXT('_'))
        {
            break;
        }

        int32 Log2Dim = 0;
        for (int32 Index = Start; Index < End && Log2Dim < 64; ++Index)
        {
            Log2Dim = Log2Dim * 10 + (GridType[Index] - TEXT('0'));
        }

        OutLog2Dims.Insert(0, Log2Dim);
        End = Start - 1;
    }

    OutValueType = GridType.SubString(5, End - 5);
    return !OutValueType.IsEmpty() && !OutLog2Dims.IsEmpty();
}

// A map's fields as OpenVDB 13's math::Maps write them, as a matrix for row vectors: an affine or unitary map's 4x4 matrix as it is; a scale
// map's scale, then its voxel size and three derived vectors; a translation; and a scale-translate map's translation, then its scale map's
static bool ReadTransform(FOpenVDBStream& Stream, FOpenVDBTransform& OutTransform, const FString& Grid, FString& OutError)
{
    OutTransform = FOpenVDBTransform();
    if (!Stream.ReadString(OutTransform.MapType))
    {
        OutError = FString::Printf(TEXT("grid '%s''s transform is cut short"), *Grid);
        return false;
    }

    const FString& Type = OutTransform.MapType;
    double* const  Matrix = OutTransform.Matrix;
    double         Values[18] = {};
    bool           bRead = false;
    if (Type == TEXT("AffineMap") || Type == TEXT("UnitaryMap"))
    {
        bRead = Stream.Read(Matrix, sizeof(double) * 16);
    }
    else if (Type == TEXT("ScaleMap") || Type == TEXT("UniformScaleMap"))
    {
        bRead = Stream.Read(Values, sizeof(double) * 15);
        Matrix[0]  = Values[0];
        Matrix[5]  = Values[1];
        Matrix[10] = Values[2];
    }
    else if (Type == TEXT("TranslationMap"))
    {
        bRead = Stream.Read(Values, sizeof(double) * 3);
        Matrix[12] = Values[0];
        Matrix[13] = Values[1];
        Matrix[14] = Values[2];
    }
    else if (Type == TEXT("ScaleTranslateMap") || Type == TEXT("UniformScaleTranslateMap"))
    {
        bRead = Stream.Read(Values, sizeof(double) * 18);
        Matrix[12] = Values[0];
        Matrix[13] = Values[1];
        Matrix[14] = Values[2];
        Matrix[0]  = Values[3];
        Matrix[5]  = Values[4];
        Matrix[10] = Values[5];
    }
    else if (Type == TEXT("NonlinearFrustumMap"))
    {
        OutError = FString::Printf(TEXT("grid '%s' has a frustum transform, which maps its voxels nonlinearly, and isn't read"), *Grid);
        return false;
    }
    else
    {
        OutError = FString::Printf(TEXT("grid '%s' has a transform of the map type '%s', which OpenVDB doesn't register"), *Grid, *Type);
        return false;
    }

    if (!bRead)
    {
        OutError = FString::Printf(TEXT("grid '%s''s %s is cut short"), *Grid, *Type);
        return false;
    }

    return true;
}

static int32 CountBits(const TArray<uint64>& Words)
{
    int32 Count = 0;
    for (uint64 Word : Words)
    {
        for (; Word != 0; Word &= Word - 1)
        {
            ++Count;
        }
    }

    return Count;
}

static bool IsBitOn(const TArray<uint64>& Words, int32 Bit)
{
    return (Words[Bit >> 6] >> (Bit & 63) & 1) != 0;
}

static bool ReadMask(FOpenVDBStream& Stream, int32 NumBits, TArray<uint64>& OutWords)
{
    OutWords.Clear();
    OutWords.Resize(Math::Max(NumBits / 64, 1));
    for (uint64& Word : OutWords)
    {
        Word = 0;
    }

    return Stream.Read(OutWords.Data(), static_cast<uint64>(Math::Max(NumBits / 8, 1)));
}

// Steps over a node's values as OpenVDB's io::readCompressedValues reads them: the mask compression byte, the inactive values and selection
// mask it calls for, then the values written, the active ones alone under mask compression, each block of zlib or Blosc after its 64-bit
// size, negative for one stored raw. A grid saved as half floats writes its real values as halves, and nothing at all for none
static bool SkipCompressedValues(FOpenVDBStream& Stream, const FOpenVDBTree& Tree, const FOpenVDBGridInfo& Grid, int32 NumValues, int32 NumActive, FString& OutError)
{
    int8 Metadata = 0;
    if (!Stream.Read(Metadata) || Metadata < 0 || Metadata > static_cast<int8>(EOpenVDBMaskCompression::NoMaskAndAllValues))
    {
        OutError = FString::Printf(TEXT("grid '%s''s values are cut short or have an unknown mask compression"), *Grid.Name);
        return false;
    }

    const EOpenVDBMaskCompression Mode = static_cast<EOpenVDBMaskCompression>(Metadata);
    const bool bOneInactive  = Mode == EOpenVDBMaskCompression::NoMaskAndOneInactiveValue || Mode == EOpenVDBMaskCompression::MaskAndOneInactiveValue ||
                               Mode == EOpenVDBMaskCompression::MaskAndTwoInactiveValues;
    const bool bTwoInactive  = Mode == EOpenVDBMaskCompression::MaskAndTwoInactiveValues;
    const bool bSelection    = Mode == EOpenVDBMaskCompression::MaskAndNoInactiveValues || Mode == EOpenVDBMaskCompression::MaskAndOneInactiveValue ||
                               Mode == EOpenVDBMaskCompression::MaskAndTwoInactiveValues;
    const bool bHalf         = Grid.bSaveFloatAsHalf && OpenVDB::IsRealValueType(Tree.ValueType);
    const bool bMaskCompress = (Grid.Compression & OpenVDB::CompressActiveMask) != 0;
    const int32 Count        = bMaskCompress && Mode != EOpenVDBMaskCompression::NoMaskAndAllValues ? NumActive : NumValues;
    const int32 ElementSize  = bHalf ? (Tree.ValueType.StartsWith(TEXT("vec3")) ? 6 : 2) : Tree.ValueSize;
    const uint64 RawSize     = static_cast<uint64>(Count) * static_cast<uint64>(ElementSize);
    bool bSkipped = Stream.Skip((bOneInactive ? Tree.ValueSize : 0) + (bTwoInactive ? Tree.ValueSize : 0)) && Stream.Skip(bSelection ? static_cast<uint64>(Math::Max(NumValues / 8, 1)) : 0);
    if (bSkipped && (bHalf && Count < 1))
    {
        return true;
    }

    if (bSkipped && (Grid.Compression & (OpenVDB::CompressBlosc | OpenVDB::CompressZip)) != 0)
    {
        int64 Size = 0;
        bSkipped = Stream.Read(Size) && (Size > 0 || static_cast<uint64>(-Size) == RawSize) && Stream.Skip(static_cast<uint64>(Size > 0 ? Size : -Size));
    }
    else if (bSkipped)
    {
        bSkipped = Stream.Skip(RawSize);
    }

    if (!bSkipped)
    {
        OutError = FString::Printf(TEXT("grid '%s''s values are cut short or the wrong size"), *Grid.Name);
    }

    return bSkipped;
}

// A node and those below it, as OpenVDB's InternalNode and LeafNode read their topology: an internal node's child and value masks, its
// values, then its children in child mask order; a leaf's value mask
static bool ReadNode(FOpenVDBStream& Stream, FOpenVDBTree& Tree, const FOpenVDBGridInfo& Grid, int32 Level, const int32 (&Origin)[3], int32& OutIndex, FString& OutError)
{
    const int32 Log2Dim   = Tree.Log2Dims[Tree.Log2Dims.Size() - 1 - Level];
    const int32 NumValues = 1 << (3 * Log2Dim);
    OutIndex = Tree.Nodes.Size();
    FOpenVDBNode& Added = Tree.Nodes.Emplace();
    Added.Level = Level;
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        Added.Origin[Axis] = Origin[Axis];
    }

    if (Level == 0)
    {
        if (!ReadMask(Stream, NumValues, Added.ValueMask))
        {
            OutError = FString::Printf(TEXT("grid '%s''s topology is cut short"), *Grid.Name);
            return false;
        }

        return true;
    }

    TArray<uint64> ChildMask;
    TArray<uint64> ValueMask;
    if (!ReadMask(Stream, NumValues, ChildMask) || !ReadMask(Stream, NumValues, ValueMask))
    {
        OutError = FString::Printf(TEXT("grid '%s''s topology is cut short"), *Grid.Name);
        return false;
    }

    const uint64 ValuesOffset = Stream.GetPosition();
    if (!SkipCompressedValues(Stream, Tree, Grid, NumValues, CountBits(ValueMask), OutError))
    {
        return false;
    }

    // The node may move as children are added, so it's found again by index
    Tree.Nodes[OutIndex].ChildMask    = ChildMask;
    Tree.Nodes[OutIndex].ValueMask    = ValueMask;
    Tree.Nodes[OutIndex].ValuesOffset = ValuesOffset;
    const int32 ChildLog2 = OpenVDB::GetTotalLog2Dim(Tree, Level - 1);
    const int32 Mask      = (1 << Log2Dim) - 1;
    for (int32 Bit = 0; Bit < NumValues; ++Bit)
    {
        if (!IsBitOn(ChildMask, Bit))
        {
            continue;
        }

        const int32 ChildOrigin[3] = { Origin[0] + (((Bit >> (2 * Log2Dim)) & Mask) << ChildLog2), Origin[1] + (((Bit >> Log2Dim) & Mask) << ChildLog2), Origin[2] + ((Bit & Mask) << ChildLog2) };
        int32 Child = -1;
        if (!ReadNode(Stream, Tree, Grid, Level - 1, ChildOrigin, Child, OutError))
        {
            return false;
        }

        Tree.Nodes[OutIndex].Children.Add(Child);
    }

    return true;
}

int32 OpenVDB::GetValueSize(const FString& ValueType)
{
    for (const FOpenVDBValueType& Entry : ValueTypes)
    {
        if (ValueType == Entry.Name)
        {
            return Entry.Size;
        }
    }

    return 0;
}

bool OpenVDB::IsRealValueType(const FString& ValueType)
{
    for (const FOpenVDBValueType& Entry : ValueTypes)
    {
        if (ValueType == Entry.Name)
        {
            return Entry.bReal;
        }
    }

    return false;
}

int32 OpenVDB::GetTotalLog2Dim(const FOpenVDBTree& Tree, int32 Level)
{
    int32 Total = 0;
    for (int32 Below = 0; Below <= Level && Below < Tree.Log2Dims.Size(); ++Below)
    {
        Total += Tree.Log2Dims[Tree.Log2Dims.Size() - 1 - Below];
    }

    return Total;
}

void OpenVDB::CountActiveVoxels(const FOpenVDBTree& Tree, int64& OutCount, int32 (&OutMin)[3], int32 (&OutMax)[3])
{
    OutCount = 0;
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        OutMin[Axis] = std::numeric_limits<int32>::max();
        OutMax[Axis] = std::numeric_limits<int32>::min();
    }

    // A box of active voxels, a voxel or a tile, from its first voxel and the log2 of its width
    const auto AddBox = [&](const int32 (&First)[3], int32 Log2Width)
    {
        const int64 Width = static_cast<int64>(1) << Log2Width;
        OutCount += Width * Width * Width;
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            OutMin[Axis] = Math::Min(OutMin[Axis], First[Axis]);
            OutMax[Axis] = Math::Max(OutMax[Axis], static_cast<int32>(First[Axis] + Width - 1));
        }
    };

    const int32 Levels = Tree.Log2Dims.Size();
    for (const FOpenVDBRootTile& Tile : Tree.Tiles)
    {
        if (Tile.bActive)
        {
            AddBox(Tile.Origin, GetTotalLog2Dim(Tree, Levels - 1));
        }
    }

    for (const FOpenVDBNode& Node : Tree.Nodes)
    {
        const int32 Log2Dim   = Tree.Log2Dims[Levels - 1 - Node.Level];
        const int32 NumValues = 1 << (3 * Log2Dim);
        const int32 Mask      = (1 << Log2Dim) - 1;
        const int32 ChildLog2 = Node.Level > 0 ? GetTotalLog2Dim(Tree, Node.Level - 1) : 0;
        for (int32 Bit = 0; Bit < NumValues; ++Bit)
        {
            if (IsBitOn(Node.ValueMask, Bit) && (Node.ChildMask.IsEmpty() || !IsBitOn(Node.ChildMask, Bit)))
            {
                const int32 First[3] = { Node.Origin[0] + (((Bit >> (2 * Log2Dim)) & Mask) << ChildLog2), Node.Origin[1] + (((Bit >> Log2Dim) & Mask) << ChildLog2),
                                         Node.Origin[2] + ((Bit & Mask) << ChildLog2) };
                AddBox(First, ChildLog2);
            }
        }
    }
}

bool FOpenVDBFile::Open(const FString& Filename, FString& OutError)
{
    Metadata.Clear();
    Grids.Clear();
    if (!Reader.Open(Filename))
    {
        OutError = FString::Printf(TEXT("'%s' can't be opened"), *Filename);
        return false;
    }

    uint8 Header[HeaderSize] = {};
    if (Reader.GetSize() < HeaderSize || !Reader.Read(0, Header, HeaderSize))
    {
        OutError = FString(TEXT("it's too short for an OpenVDB header"));
        return false;
    }

    uint64 FileMagic = 0;
    uint8  bHasGridOffsets = 0;
    Memory::Memcpy(&FileMagic, Header, sizeof(FileMagic));
    Memory::Memcpy(&FileVersion, Header + 8, sizeof(FileVersion));
    Memory::Memcpy(&LibraryMajorVersion, Header + 12, sizeof(LibraryMajorVersion));
    Memory::Memcpy(&LibraryMinorVersion, Header + 16, sizeof(LibraryMinorVersion));
    Memory::Memcpy(&bHasGridOffsets, Header + 20, sizeof(bHasGridOffsets));
    Uuid = StringCast<CHAR_T>(reinterpret_cast<const ANSICHAR*>(Header + 21), static_cast<int32>(UuidLength)).ToString();
    if (FileMagic != Magic)
    {
        OutError = FString(TEXT("it isn't an OpenVDB file"));
        return false;
    }

    if (FileVersion < OpenVDB::FirstFileVersion)
    {
        OutError = FString::Printf(TEXT("it's of OpenVDB file version %u, older than %u, the oldest OpenVDB itself still reads"), FileVersion, OpenVDB::FirstFileVersion);
        return false;
    }

    if (FileVersion > OpenVDB::LastFileVersion)
    {
        OutError = FString::Printf(TEXT("it's of OpenVDB file version %u, newer than %u, the newest this reader knows"), FileVersion, OpenVDB::LastFileVersion);
        return false;
    }

    FOpenVDBStream Stream(Reader, HeaderSize);
    if (!ReadMetadataMap(Stream, Metadata, TEXT("the file"), OutError))
    {
        return false;
    }

    int32 NumGrids = 0;
    if (!Stream.Read(NumGrids) || NumGrids < 0)
    {
        OutError = FString(TEXT("its grid count is cut short or negative"));
        return false;
    }

    if (bHasGridOffsets == 0 && NumGrids > 0)
    {
        OutError = FString(TEXT("it was written to a stream, without the offsets that find each grid, which isn't read yet"));
        return false;
    }

    for (int32 Index = 0; Index < NumGrids; ++Index)
    {
        FOpenVDBGridInfo Grid;
        FString          GridType;
        if (!Stream.ReadString(Grid.UniqueName) || !Stream.ReadString(GridType) || !Stream.ReadString(Grid.InstanceParent) || !Stream.Read(Grid.GridOffset) ||
            !Stream.Read(Grid.BlockOffset) || !Stream.Read(Grid.EndOffset))
        {
            OutError = FString::Printf(TEXT("grid %d of %d's descriptor is cut short"), Index + 1, NumGrids);
            return false;
        }

        const int32 Separator = Grid.UniqueName.IsEmpty() ? -1 : Grid.UniqueName.FindChar(OpenVDB::UniqueNameSeparator);
        Grid.Name             = Separator >= 0 ? Grid.UniqueName.SubString(0, Separator) : Grid.UniqueName;
        Grid.bSaveFloatAsHalf = GridType.EndsWith(HalfFloatSuffix);
        Grid.GridType         = Grid.bSaveFloatAsHalf ? GridType.SubString(0, GridType.Length() - (static_cast<int32>(sizeof(HalfFloatSuffix) / sizeof(CHAR_T)) - 1)) : GridType;

        // Each grid's data lies after its descriptor and ends where the next descriptor starts
        const uint64 Size = Reader.GetSize();
        const bool   bInstance = !Grid.InstanceParent.IsEmpty();
        if (Grid.GridOffset < static_cast<int64>(Stream.GetPosition()) || Grid.EndOffset < Grid.GridOffset || static_cast<uint64>(Grid.EndOffset) > Size ||
            (!bInstance && (Grid.BlockOffset < Grid.GridOffset || Grid.BlockOffset > Grid.EndOffset)))
        {
            OutError = FString::Printf(TEXT("grid '%s''s offsets lie outside the file or out of order"), *Grid.Name);
            return false;
        }

        if (!ReadGridInfo(Grid, OutError))
        {
            return false;
        }

        Stream.Seek(static_cast<uint64>(Grid.EndOffset));
        Grids.Add(::Move(Grid));
    }

    for (const FOpenVDBGridInfo& Grid : Grids)
    {
        if (!Grid.InstanceParent.IsEmpty() && !Grids.ContainsWithPredicate([&Grid](const FOpenVDBGridInfo& Other) { return Other.UniqueName == Grid.InstanceParent; }))
        {
            OutError = FString::Printf(TEXT("grid '%s' shares the tree of '%s', which the file doesn't have"), *Grid.Name, *Grid.InstanceParent);
            return false;
        }
    }

    return true;
}

bool FOpenVDBFile::ReadGrid(int32 Index, FOpenVDBTransform& OutTransform, FOpenVDBTree& OutTree, FString& OutError) const
{
    OutTree = FOpenVDBTree();
    if (Index < 0 || Index >= Grids.Size())
    {
        OutError = FString::Printf(TEXT("the file has no grid %d"), Index);
        return false;
    }

    // A grid that shares another's tree has a transform of its own but reads the tree, and its compression, from that grid
    const FOpenVDBGridInfo& Grid = Grids[Index];
    FOpenVDBStream Stream(Reader, Grid.TransformOffset);
    if (!ReadTransform(Stream, OutTransform, Grid.Name, OutError))
    {
        return false;
    }

    const FOpenVDBGridInfo* Owner = &Grid;
    for (int32 Depth = 0; !Owner->InstanceParent.IsEmpty() && Depth < Grids.Size(); ++Depth)
    {
        const int32 Parent = Grids.FindWithPredicate([Owner](const FOpenVDBGridInfo& Other) { return Other.UniqueName == Owner->InstanceParent; });
        if (Parent < 0)
        {
            OutError = FString::Printf(TEXT("grid '%s' shares the tree of '%s', which the file doesn't have"), *Grid.Name, *Owner->InstanceParent);
            return false;
        }

        FOpenVDBTransform Unused;
        Owner = &Grids[Parent];
        Stream.Seek(Owner->TransformOffset);
        if (!ReadTransform(Stream, Unused, Owner->Name, OutError))
        {
            return false;
        }
    }

    if (!Owner->InstanceParent.IsEmpty())
    {
        OutError = FString::Printf(TEXT("grid '%s''s instance parents loop"), *Grid.Name);
        return false;
    }

    if (!OpenVDB::ParseGridType(Owner->GridType, OutTree.ValueType, OutTree.Log2Dims) || OpenVDB::GetValueSize(OutTree.ValueType) == 0)
    {
        OutError = FString::Printf(TEXT("grid '%s' is of the type %s, which OpenVDB doesn't register"), *Grid.Name, *Owner->GridType);
        return false;
    }

    if (OutTree.Log2Dims.Size() > MaxTreeDepth || OutTree.Log2Dims.ContainsWithPredicate([](int32 Log2Dim) { return Log2Dim < 1 || Log2Dim > 7; }))
    {
        OutError = FString::Printf(TEXT("grid '%s''s tree of type %s has nodes of sizes OpenVDB can't build"), *Grid.Name, *Owner->GridType);
        return false;
    }

    // The root, as OpenVDB's Tree and RootNode read it: a buffer count, the background, the tile and child counts, then each tile's origin,
    // value and active flag, and each child's origin and topology
    OutTree.ValueSize = OpenVDB::GetValueSize(OutTree.ValueType);
    int32  BufferCount = 0;
    uint32 NumTiles    = 0;
    uint32 NumChildren = 0;
    if (!Stream.Read(BufferCount) || !Stream.ReadBytes(static_cast<uint64>(OutTree.ValueSize), OutTree.Background) || !Stream.Read(NumTiles) || !Stream.Read(NumChildren))
    {
        OutError = FString::Printf(TEXT("grid '%s''s topology is cut short"), *Grid.Name);
        return false;
    }

    const uint64 End = static_cast<uint64>(Owner->BlockOffset);
    if (static_cast<uint64>(NumTiles) * static_cast<uint64>(12 + OutTree.ValueSize + 1) > End - Math::Min(End, Stream.GetPosition()))
    {
        OutError = FString::Printf(TEXT("grid '%s''s %u root tiles run past its topology"), *Grid.Name, NumTiles);
        return false;
    }

    for (uint32 Tile = 0; Tile < NumTiles; ++Tile)
    {
        FOpenVDBRootTile& Added = OutTree.Tiles.Emplace();
        uint8 bActive = 0;
        if (!Stream.Read(Added.Origin, sizeof(Added.Origin)) || !Stream.ReadBytes(static_cast<uint64>(OutTree.ValueSize), Added.Value) || !Stream.Read(bActive))
        {
            OutError = FString::Printf(TEXT("grid '%s''s root tiles are cut short"), *Grid.Name);
            return false;
        }

        Added.bActive = bActive != 0;
    }

    for (uint32 Child = 0; Child < NumChildren; ++Child)
    {
        int32 Origin[3] = {};
        int32 Node      = -1;
        if (!Stream.Read(Origin, sizeof(Origin)) || !ReadNode(Stream, OutTree, *Owner, OutTree.Log2Dims.Size() - 1, Origin, Node, OutError))
        {
            OutError = OutError.IsEmpty() ? FString::Printf(TEXT("grid '%s''s root children are cut short"), *Grid.Name) : OutError;
            return false;
        }

        OutTree.RootChildren.Add(Node);
        if (Stream.GetPosition() > End)
        {
            OutError = FString::Printf(TEXT("grid '%s''s topology runs past where its buffers start"), *Grid.Name);
            return false;
        }
    }

    if (Stream.GetPosition() != End)
    {
        OutError = FString::Printf(TEXT("grid '%s''s topology ends at %llu, not where its buffers start at %llu"), *Grid.Name, Stream.GetPosition(), End);
        return false;
    }

    return true;
}

bool FOpenVDBFile::ReadGridInfo(FOpenVDBGridInfo& InOutGrid, FString& OutError)
{
    FOpenVDBStream Stream(Reader, static_cast<uint64>(InOutGrid.GridOffset));
    if (!Stream.Read(InOutGrid.Compression))
    {
        OutError = FString::Printf(TEXT("grid '%s''s data is cut short"), *InOutGrid.Name);
        return false;
    }

    const FString Owner = FString::Printf(TEXT("grid '%s'"), *InOutGrid.Name);
    if (!ReadMetadataMap(Stream, InOutGrid.Metadata, *Owner, OutError))
    {
        return false;
    }

    InOutGrid.TransformOffset = Stream.GetPosition();
    if (InOutGrid.TransformOffset > static_cast<uint64>(InOutGrid.EndOffset))
    {
        OutError = FString::Printf(TEXT("grid '%s''s metadata runs past its end"), *InOutGrid.Name);
        return false;
    }

    return true;
}
