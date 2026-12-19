#include "Core/Containers/StringConversion.h"
#include "Core/Math/Float.h"
#include "Core/Memory/Memory.h"
#include "SourceFormats/OpenVDB.h"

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
