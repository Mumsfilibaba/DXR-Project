#include "Core/Compression/Inflate.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Templates/Bits.h"
#include "FormatOpenVDB/Blosc.h"
#include "FormatOpenVDB/OpenVDB.h"

#include <cmath>
#include <limits>

// OpenVDB's file layout, following OpenVDB 13's io::Archive, io::File and io::GridDescriptor (Apache 2.0, Copyright Contributors to the
// OpenVDB Project, see LICENSE-OpenVDB.md): a 64-bit magic number, the file version, the library's major and minor versions, a byte saying
// whether grid descriptors carry offsets, and a 36-character UUID; the file's metadata; the grid count; then each grid's descriptor (unique
// name, type, instance parent and the offsets of its data, buffers and end) with its data, the next descriptor at the end of the last
// grid's data. A grid's data starts with its compression flags and its metadata, then its transform, topology and buffers. Strings are a
// 32-bit length and that many bytes; everything is little-endian

static constexpr uint64 MAGIC               = 0x56444220;
static constexpr uint64 UUID_LENGTH         = 36;
static constexpr uint64 HEADER_SIZE         = 8 + 4 + 4 + 4 + 1 + UUID_LENGTH;
static constexpr uint32 MAX_NAME_LENGTH     = 1u << 20;
static constexpr CHAR_T HALF_FLOAT_SUFFIX[] = TEXT("_HalfFloat");

struct FOpenVDBTypeName
{
    const CHAR_T*        Name;
    EOpenVDBMetadataType Type;
};

// OpenVDB's registered metadata types by name; point indices are stored as the integers they wrap
static constexpr FOpenVDBTypeName METADATA_TYPES[] =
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
static constexpr FOpenVDBValueType VALUE_TYPES[] =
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

struct FOpenVDBPointType
{
    const CHAR_T*          ValueType;
    const CHAR_T*          Codec;
    int32                  StorageSize;
    EOpenVDBPointValueType Decoded;
    int32                  Components;
};

// The attribute arrays OpenVDB registers for point data grids, by value type and codec, with the bytes a value takes in the codec's storage
// and what it decodes to: halves (trnc), fixed point within a voxel (fxpt) or the unit range (ufxpt) in 8 or 16 bits, and unit vectors in 16
// bits (uvec); strings (str) are indices into the descriptor's strings and group arrays (grp) eight groups' bits
static constexpr FOpenVDBPointType POINT_TYPES[] =
{
    { TEXT("bool"), TEXT("null"), 1, EOpenVDBPointValueType::Bool, 1 },
    { TEXT("int8"), TEXT("null"), 1, EOpenVDBPointValueType::Int8, 1 },
    { TEXT("int16"), TEXT("null"), 2, EOpenVDBPointValueType::Int16, 1 },
    { TEXT("int32"), TEXT("null"), 4, EOpenVDBPointValueType::Int32, 1 },
    { TEXT("int64"), TEXT("null"), 8, EOpenVDBPointValueType::Int64, 1 },
    { TEXT("float"), TEXT("null"), 4, EOpenVDBPointValueType::Float, 1 },
    { TEXT("double"), TEXT("null"), 8, EOpenVDBPointValueType::Double, 1 },
    { TEXT("float"), TEXT("trnc"), 2, EOpenVDBPointValueType::Float, 1 },
    { TEXT("float"), TEXT("ufxpt8"), 1, EOpenVDBPointValueType::Float, 1 },
    { TEXT("float"), TEXT("ufxpt16"), 2, EOpenVDBPointValueType::Float, 1 },
    { TEXT("vec3i"), TEXT("null"), 12, EOpenVDBPointValueType::Int32, 3 },
    { TEXT("vec3s"), TEXT("null"), 12, EOpenVDBPointValueType::Float, 3 },
    { TEXT("vec3d"), TEXT("null"), 24, EOpenVDBPointValueType::Double, 3 },
    { TEXT("vec3s"), TEXT("trnc"), 6, EOpenVDBPointValueType::Float, 3 },
    { TEXT("vec3s"), TEXT("fxpt8"), 3, EOpenVDBPointValueType::Float, 3 },
    { TEXT("vec3s"), TEXT("fxpt16"), 6, EOpenVDBPointValueType::Float, 3 },
    { TEXT("vec3s"), TEXT("ufxpt8"), 3, EOpenVDBPointValueType::Float, 3 },
    { TEXT("vec3s"), TEXT("ufxpt16"), 6, EOpenVDBPointValueType::Float, 3 },
    { TEXT("vec3s"), TEXT("uvec"), 2, EOpenVDBPointValueType::Float, 3 },
    { TEXT("mat3s"), TEXT("null"), 36, EOpenVDBPointValueType::Float, 9 },
    { TEXT("mat3d"), TEXT("null"), 72, EOpenVDBPointValueType::Double, 9 },
    { TEXT("mat4s"), TEXT("null"), 64, EOpenVDBPointValueType::Float, 16 },
    { TEXT("mat4d"), TEXT("null"), 128, EOpenVDBPointValueType::Double, 16 },
    { TEXT("quats"), TEXT("null"), 16, EOpenVDBPointValueType::Float, 4 },
    { TEXT("quatd"), TEXT("null"), 32, EOpenVDBPointValueType::Double, 4 },
    { TEXT("uint8"), TEXT("grp"), 1, EOpenVDBPointValueType::UInt8, 1 },
    { TEXT("uint32"), TEXT("str"), 4, EOpenVDBPointValueType::UInt32, 1 },
};

// An attribute array's serialization flags: a stride written, one value for every point, compressed in memory (which OpenVDB 13 ignores),
// and values in paged streams; any higher bit is one OpenVDB can't read
static constexpr uint8 WRITE_STRIDED     = 0x1;
static constexpr uint8 WRITE_UNIFORM     = 0x2;
static constexpr uint8 WRITE_PAGED       = 0x8;
static constexpr uint8 MAX_SERIALIZATION = 0x10;

// A leaf's voxel offsets are written whole after a 16-bit size: of their Blosc chunk, or this for the offsets as they are
static constexpr uint16 RAW_VOXEL_BUFFER = 0xFFFF;

// OpenVDB pads what it gives Blosc with zeros to this many bytes, so a chunk of fewer holds this many
static constexpr uint64 BLOSC_PAD_BYTES = 128;

// Bounds on a descriptor's attribute and group counts, far beyond any OpenVDB writes, so a corrupt count is refused before it's allocated
static constexpr uint64 MAX_POINT_ATTRIBUTES = 1u << 16;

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

static constexpr int32 MAX_TREE_DEPTH = 8;

// The widest a root's child can be for its voxels' coordinates to fit 32 bits; OpenVDB's own trees are 12
static constexpr int32 MAX_TOTAL_LOG2_DIM = 30;

// The bytes a stream reads of a loaded range at a time, which a test may make small
static constexpr uint64 DEFAULT_READ_WINDOW_SIZE = 16ull << 20;
static uint64           ReadWindowSize        = DEFAULT_READ_WINDOW_SIZE;

// Reads values in order from a file, each checked against the file's end. Within a range loaded first, such as a grid's buffers, the file
// is read a window at a time and the values then from memory, rather than with a read of the file for each
class FOpenVDBStream
{
public:
    FOpenVDBStream(FFileBlockReader& InReader, uint64 InPosition)
        : Reader(InReader)
        , Position(InPosition)
    {
    }

    // Read [Start, End) through windows of at most WindowSize bytes, each filled from the position it's first needed at
    void Load(uint64 Start, uint64 End)
    {
        Window.Clear();
        WindowStart = 0;
        RangeStart  = Start;
        RangeEnd    = Math::Min(End, Reader.GetSize());
    }

    bool Read(void* Destination, uint64 Count)
    {
        if (Count > Reader.GetSize() || Position > Reader.GetSize() - Count)
        {
            return false;
        }

        if (const uint8* Loaded = GetLoaded(Count))
        {
            Memory::Memcpy(Destination, Loaded, Count);
        }
        else if (Count > 0 && !Reader.Read(Position, Destination, Count))
        {
            return false;
        }

        Position += Count;
        return true;
    }

    // The next Count bytes where they lie in the loaded range, read past, or nullptr outside it
    const uint8* ReadLoaded(uint64 Count)
    {
        const uint8* Loaded = GetLoaded(Count);
        Position += Loaded ? Count : 0;
        return Loaded;
    }

    template<typename ValueType>
    bool Read(ValueType& OutValue)
    {
        return Read(&OutValue, sizeof(ValueType));
    }

    bool ReadBytes(uint64 Count, TArray<uint8>& OutBytes)
    {
        OutBytes.Clear();
        if (Count > static_cast<uint64>(std::numeric_limits<int32>::max()) || Count > Reader.GetSize() || Position > Reader.GetSize() - Count)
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
        if (!Read(Length) || Length > MAX_NAME_LENGTH || !ReadBytes(Length, Bytes))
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
    // The next Count bytes in the window, which is filled again from the position when they're in the loaded range but not in it; nullptr
    // outside the range, or for more than a window holds
    const uint8* GetLoaded(uint64 Count)
    {
        const uint64 Loaded = static_cast<uint64>(Window.Size());
        if (Loaded > 0 && Position >= WindowStart && Count <= Loaded && Position - WindowStart <= Loaded - Count)
        {
            return Window.Data() + (Position - WindowStart);
        }

        const uint64 WindowSize = OpenVDB::GetReadWindowSize();
        if (Count > WindowSize || Position < RangeStart || Position >= RangeEnd || Count > RangeEnd - Position)
        {
            return nullptr;
        }

        const uint64 Size = Math::Min(WindowSize, RangeEnd - Position);
        Window.Resize(static_cast<int32>(Size));
        if (!Reader.Read(Position, Window.Data(), Size))
        {
            Window.Clear();
            return nullptr;
        }

        WindowStart = Position;
        return Window.Data();
    }

    FFileBlockReader& Reader;
    uint64            Position;
    TArray<uint8>     Window;
    uint64            WindowStart = 0;
    uint64            RangeStart  = 0;
    uint64            RangeEnd    = 0;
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
    for (const FOpenVDBTypeName& Entry : METADATA_TYPES)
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
// map's scale, then its voxel size and three derived vectors; a translation; a scale-translate map's translation, then its scale map's; and a
// frustum map's bounds, taper and depth, then the linear map after it
static bool ReadTransform(FOpenVDBStream& Stream, FOpenVDBTransform& OutTransform, const FString& Grid, FString& OutError, bool bInFrustum = false)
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
    else if (Type == TEXT("NonlinearFrustumMap") && !bInFrustum)
    {
        double Frustum[8] = {};
        FOpenVDBTransform Linear;
        if (!Stream.Read(Frustum, sizeof(Frustum)) || !ReadTransform(Stream, Linear, Grid, OutError, true))
        {
            OutError = OutError.IsEmpty() ? FString::Printf(TEXT("grid '%s''s frustum transform is cut short"), *Grid) : OutError;
            return false;
        }

        OutTransform          = Linear;
        OutTransform.MapType  = Type;
        OutTransform.bFrustum = true;
        OutTransform.Taper    = Frustum[6];
        OutTransform.Depth    = Frustum[7];
        Memory::Memcpy(OutTransform.FrustumBounds, Frustum, sizeof(OutTransform.FrustumBounds));
        return true;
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
        Count += static_cast<int32>(Bits::CountAssignedBits(Word));
    }

    return Count;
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

// The bytes a value is written with: a grid saved as half floats writes its real values' components as halves
static int32 GetStoredValueSize(const FOpenVDBTree& Tree, const FOpenVDBGridInfo& Grid)
{
    if (!Grid.bSaveFloatAsHalf || !OpenVDB::IsRealValueType(Tree.ValueType))
    {
        return Tree.ValueSize;
    }

    return Tree.ValueType.StartsWith(TEXT("vec3")) ? 6 : 2;
}

// A value's components as OpenVDB's math::negative negates them: floating-point and integer components by their sign, a bool by its truth
static void NegateValue(const FOpenVDBTree& Tree, uint8* Value)
{
    const FString& Type = Tree.ValueType;
    if (Type == TEXT("bool") || Type == TEXT("mask"))
    {
        Value[0] = Value[0] != 0 ? 0 : 1;
        return;
    }

    const bool  bDouble        = Type == TEXT("double") || Type == TEXT("vec3d");
    const bool  bHalf          = Type == TEXT("half");
    const bool  bFloat         = Type == TEXT("float") || Type == TEXT("vec3s");
    const int32 ComponentSize  = bDouble || Type == TEXT("int64") ? 8 : bHalf ? 2 : 4;
    for (int32 Offset = 0; Offset + ComponentSize <= Tree.ValueSize; Offset += ComponentSize)
    {
        if (bDouble || bFloat || bHalf)
        {
            // A floating-point number negates by its sign bit, so 0 becomes -0 as it does in C++
            Value[Offset + ComponentSize - 1] ^= 0x80;
        }
        else if (ComponentSize == 8)
        {
            int64 Component = 0;
            Memory::Memcpy(&Component, Value + Offset, sizeof(Component));
            Component = static_cast<int64>(0ull - static_cast<uint64>(Component));
            Memory::Memcpy(Value + Offset, &Component, sizeof(Component));
        }
        else
        {
            uint32 Component = 0;
            Memory::Memcpy(&Component, Value + Offset, sizeof(Component));
            Component = 0u - Component;
            Memory::Memcpy(Value + Offset, &Component, sizeof(Component));
        }
    }
}

// Halves to a real type's components: floats for float and vec3s, doubles for double and vec3d
static void ExpandHalves(const FOpenVDBTree& Tree, const uint8* Halves, int32 Count, uint8* OutValues)
{
    const bool  bDouble       = Tree.ValueType == TEXT("double") || Tree.ValueType == TEXT("vec3d");
    const int32 NumComponents = Tree.ValueType.StartsWith(TEXT("vec3")) ? 3 : 1;
    for (int32 Index = 0; Index < Count * NumComponents; ++Index)
    {
        FFloat16 Half;
        Memory::Memcpy(&Half.Encoded, Halves + Index * 2, sizeof(uint16));
        const float Value = Half.GetFloat();
        if (bDouble)
        {
            const double Wide = Value;
            Memory::Memcpy(OutValues + Index * 8, &Wide, sizeof(Wide));
        }
        else
        {
            Memory::Memcpy(OutValues + Index * 4, &Value, sizeof(Value));
        }
    }
}

// A block of values as io::readData reads it: under Blosc or zlib a 64-bit size and then that many bytes of the chunk, or for a negative
// size that many bytes as they are; otherwise the bytes themselves. Stepped over when Output is null
static bool ReadDataBlock(FOpenVDBStream& Stream, uint32 Compression, uint64 Size, uint8* Output, FString& OutError)
{
    const auto ReadStored = [&](uint64 Bytes)
    {
        if (Output ? Stream.Read(Output, Bytes) : Stream.Skip(Bytes))
        {
            return true;
        }

        OutError = FString::Printf(TEXT("a block of %llu bytes is cut short"), Bytes);
        return false;
    };

    if ((Compression & (OpenVDB::CompressBlosc | OpenVDB::CompressZip)) == 0)
    {
        return ReadStored(Size);
    }

    int64 Written = 0;
    if (!Stream.Read(Written) || (Written <= 0 && 0ull - static_cast<uint64>(Written) != Size))
    {
        OutError = FString::Printf(TEXT("a block of %llu bytes is cut short or stored at another size"), Size);
        return false;
    }

    if (Written <= 0 || !Output)
    {
        return ReadStored(Written > 0 ? static_cast<uint64>(Written) : Size);
    }

    // The compressed bytes where they lie in a loaded range, or else read into scratch
    static thread_local TArray<uint8> Scratch;
    const uint8* Chunk = Stream.ReadLoaded(static_cast<uint64>(Written));
    if (!Chunk && !Stream.ReadBytes(static_cast<uint64>(Written), Scratch))
    {
        OutError = FString::Printf(TEXT("a compressed block of %lld bytes is cut short"), Written);
        return false;
    }

    Chunk = Chunk ? Chunk : Scratch.Data();
    if ((Compression & OpenVDB::CompressBlosc) != 0)
    {
        return Blosc::Decompress(Chunk, static_cast<uint64>(Written), Output, Size, OutError);
    }

    if (!Inflate::DecompressZlib(Chunk, static_cast<uint64>(Written), Output, Size))
    {
        OutError = FString::Printf(TEXT("a zlib block doesn't inflate to its %llu bytes"), Size);
        return false;
    }

    return true;
}

// A node's values as OpenVDB's io::readCompressedValues reads them: the mask compression byte, the inactive values and the selection mask
// it calls for, then the values written, the active ones alone under mask compression, halves for a grid saved as half floats, which
// writes nothing at all for none. Every value is put back at full precision, an inactive one as the selection mask chooses: the background
// or its negative, or the values written. Stepped over when OutValues is null
static bool ReadCompressedValues(FOpenVDBStream& Stream, const FOpenVDBTree& Tree, const FOpenVDBGridInfo& Grid, const TArray<uint64>& ValueMask, int32 NumValues, uint8* OutValues, FString& OutError)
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
    const int32 NumActive    = CountBits(ValueMask);
    const int32 Count        = bMaskCompress && Mode != EOpenVDBMaskCompression::NoMaskAndAllValues ? NumActive : NumValues;
    const int32 StoredSize   = GetStoredValueSize(Tree, Grid);
    const int32 Size         = Tree.ValueSize;

    // The inactive values: the background, or its negative but where none differ from the background
    TArray<uint8> Inactive0 = Tree.Background;
    TArray<uint8> Inactive1 = Tree.Background;
    if (Mode != EOpenVDBMaskCompression::NoMaskOrInactiveValues)
    {
        NegateValue(Tree, Inactive0.Data());
    }

    // Each thread's buffers, kept from one node to the next rather than made for each
    static thread_local TArray<uint64> Selection;
    static thread_local TArray<uint8>  Stored;
    static thread_local TArray<uint8>  Expanded;
    Selection.Clear();
    bool bRead = (!bOneInactive || Stream.Read(Inactive0.Data(), static_cast<uint64>(Size))) && (!bTwoInactive || Stream.Read(Inactive1.Data(), static_cast<uint64>(Size)));
    bRead = bRead && (!bSelection || ReadMask(Stream, NumValues, Selection));
    if (!bRead)
    {
        OutError = FString::Printf(TEXT("grid '%s''s inactive values are cut short"), *Grid.Name);
        return false;
    }

    if (OutValues)
    {
        Stored.Resize(Count * StoredSize);
    }

    if (!(bHalf && Count < 1) && !ReadDataBlock(Stream, Grid.Compression, static_cast<uint64>(Count) * static_cast<uint64>(StoredSize), OutValues ? Stored.Data() : nullptr, OutError))
    {
        OutError = FString::Printf(TEXT("grid '%s''s values can't be read: %s"), *Grid.Name, *OutError);
        return false;
    }

    if (!OutValues)
    {
        return true;
    }

    const uint8* Written = Stored.Data();
    if (bHalf)
    {
        Expanded.Resize(Count * Size);
        ExpandHalves(Tree, Stored.Data(), Count, Expanded.Data());
        Written = Expanded.Data();
    }

    if (Count == NumValues)
    {
        Memory::Memcpy(OutValues, Written, static_cast<uint64>(NumValues) * Size);
        return true;
    }

    for (int32 Index = 0, Next = 0; Index < NumValues; ++Index)
    {
        const uint8* Value = OpenVDB::IsBitOn(ValueMask, Index) ? Written + (Next++) * Size : (bSelection && OpenVDB::IsBitOn(Selection, Index) ? Inactive1.Data() : Inactive0.Data());
        Memory::Memcpy(OutValues + static_cast<uint64>(Index) * Size, Value, static_cast<uint64>(Size));
    }

    return true;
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
    if (!ReadCompressedValues(Stream, Tree, Grid, ValueMask, NumValues, nullptr, OutError))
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
        if (!OpenVDB::IsBitOn(ChildMask, Bit))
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

// The leaves in the order OpenVDB writes their buffers: the root's children by origin, x then y then z, as its table sorts them, each
// internal node's children in child mask order, depth first
static void GetLeafOrder(const FOpenVDBTree& Tree, TArray<int32>& OutLeaves)
{
    TArray<int32> Roots = Tree.RootChildren;
    Roots.SortWithPredicate([&Tree](int32 Left, int32 Right)
    {
        const int32* A = Tree.Nodes[Left].Origin;
        const int32* B = Tree.Nodes[Right].Origin;
        return A[0] != B[0] ? A[0] < B[0] : A[1] != B[1] ? A[1] < B[1] : A[2] < B[2];
    });

    TArray<int32> Pending;
    for (int32 Index = Roots.Size() - 1; Index >= 0; --Index)
    {
        Pending.Add(Roots[Index]);
    }

    while (!Pending.IsEmpty())
    {
        const int32 Node = Pending.Last();
        Pending.Pop();
        if (Tree.Nodes[Node].Level == 0)
        {
            OutLeaves.Add(Node);
            continue;
        }

        const TArray<int32>& Children = Tree.Nodes[Node].Children;
        for (int32 Index = Children.Size() - 1; Index >= 0; --Index)
        {
            Pending.Add(Children[Index]);
        }
    }
}

// A leaf's buffer as LeafNode::readBuffers reads it: its value mask again, then its values as a node's are stored; a bool leaf's value mask,
// origin and a mask of its values; a mask leaf's mask, which is its values, and origin. Stepped over without bValues
static bool ReadLeafBuffer(FOpenVDBStream& Stream, FOpenVDBTree& Tree, int32 Leaf, const FOpenVDBGridInfo& Grid, bool bValues, FString& OutError)
{
    FOpenVDBNode& Node      = Tree.Nodes[Leaf];
    const int32   Log2Dim   = Tree.Log2Dims.Last();
    const int32   NumValues = 1 << (3 * Log2Dim);
    const bool    bBool     = Tree.ValueType == TEXT("bool");
    const bool    bMask     = Tree.ValueType == TEXT("mask");
    TArray<uint64> Mask;
    if (!ReadMask(Stream, NumValues, Mask))
    {
        OutError = FString::Printf(TEXT("grid '%s''s leaf buffers are cut short"), *Grid.Name);
        return false;
    }

    if (bBool || bMask)
    {
        int32          Origin[3] = {};
        TArray<uint64> Bits;
        if (!Stream.Read(Origin, sizeof(Origin)) || (bBool && !ReadMask(Stream, NumValues, Bits)))
        {
            OutError = FString::Printf(TEXT("grid '%s''s leaf buffers are cut short"), *Grid.Name);
            return false;
        }

        if (Origin[0] != Node.Origin[0] || Origin[1] != Node.Origin[1] || Origin[2] != Node.Origin[2])
        {
            OutError = FString::Printf(TEXT("grid '%s''s leaf at (%d, %d, %d) has the buffer of one at (%d, %d, %d)"), *Grid.Name, Node.Origin[0], Node.Origin[1], Node.Origin[2], Origin[0], Origin[1], Origin[2]);
            return false;
        }

        if (bValues)
        {
            const TArray<uint64>& Values = bBool ? Bits : Mask;
            Node.Values.Resize(NumValues);
            for (int32 Index = 0; Index < NumValues; ++Index)
            {
                Node.Values[Index] = OpenVDB::IsBitOn(Values, Index) ? 1 : 0;
            }
        }

        return true;
    }

    if (bValues)
    {
        Node.Values.Resize(NumValues * Tree.ValueSize);
    }

    return ReadCompressedValues(Stream, Tree, Grid, Node.ValueMask, NumValues, bValues ? Node.Values.Data() : nullptr, OutError);
}

static const FOpenVDBPointType* FindPointType(const FOpenVDBPointAttribute& Attribute)
{
    for (const FOpenVDBPointType& Entry : POINT_TYPES)
    {
        if (Attribute.ValueType == Entry.ValueType && Attribute.Codec == Entry.Codec)
        {
            return &Entry;
        }
    }

    return nullptr;
}

// A Blosc chunk of Expected bytes as OpenVDB's bloscDecompress takes it: one of 128 bytes holds fewer, padded with zeros
static bool DecompressPadded(const uint8* Chunk, uint64 ChunkSize, uint64 Expected, TArray<uint8>& OutBytes, FString& OutError)
{
    uint64 Size = 0;
    if (!Blosc::GetDecompressedSize(Chunk, ChunkSize, Size) || Expected > static_cast<uint64>(std::numeric_limits<int32>::max()) ||
        (Size != Expected && !(Size == BLOSC_PAD_BYTES && Expected <= BLOSC_PAD_BYTES)))
    {
        OutError = FString::Printf(TEXT("a Blosc chunk holds %llu bytes where %llu are expected"), Size, Expected);
        return false;
    }

    OutBytes.Resize(static_cast<int32>(Size));
    if (!Blosc::Decompress(Chunk, ChunkSize, OutBytes.Data(), Size, OutError))
    {
        return false;
    }

    OutBytes.Resize(static_cast<int32>(Expected));
    return true;
}

// A descriptor as AttributeSet::Descriptor::read reads it: the attribute count, each attribute's value type and codec, each name with its
// attribute's index, the groups' names and offsets, then its metadata
static bool ReadPointDescriptor(FOpenVDBStream& Stream, const FOpenVDBGridInfo& Grid, FOpenVDBPointDescriptor& OutDescriptor, FString& OutError)
{
    uint64 NumAttributes = 0;
    if (!Stream.Read(NumAttributes) || NumAttributes > MAX_POINT_ATTRIBUTES)
    {
        OutError = FString::Printf(TEXT("grid '%s''s point descriptor is cut short or has %llu attributes"), *Grid.Name, NumAttributes);
        return false;
    }

    OutDescriptor.Attributes.Resize(static_cast<int32>(NumAttributes));
    for (FOpenVDBPointAttribute& Attribute : OutDescriptor.Attributes)
    {
        if (!Stream.ReadString(Attribute.ValueType) || !Stream.ReadString(Attribute.Codec))
        {
            OutError = FString::Printf(TEXT("grid '%s''s point descriptor is cut short"), *Grid.Name);
            return false;
        }
    }

    TArray<bool> bNamed;
    bNamed.Resize(static_cast<int32>(NumAttributes));
    for (bool& bFlag : bNamed)
    {
        bFlag = false;
    }

    for (uint64 Count = 0; Count < NumAttributes; ++Count)
    {
        FString Name;
        uint64  Index = 0;
        if (!Stream.ReadString(Name) || !Stream.Read(Index) || Index >= NumAttributes || bNamed[static_cast<int32>(Index)])
        {
            OutError = FString::Printf(TEXT("grid '%s''s point descriptor is cut short or names an attribute twice or past its %llu"), *Grid.Name, NumAttributes);
            return false;
        }

        bNamed[static_cast<int32>(Index)]                  = true;
        OutDescriptor.Attributes[static_cast<int32>(Index)].Name = Name;
    }

    uint64 NumGroups = 0;
    if (!Stream.Read(NumGroups) || NumGroups > MAX_POINT_ATTRIBUTES * 8)
    {
        OutError = FString::Printf(TEXT("grid '%s''s point descriptor is cut short or has %llu groups"), *Grid.Name, NumGroups);
        return false;
    }

    for (uint64 Count = 0; Count < NumGroups; ++Count)
    {
        FOpenVDBPointGroup& Group = OutDescriptor.Groups.Emplace();
        if (!Stream.ReadString(Group.Name) || !Stream.Read(Group.Offset))
        {
            OutError = FString::Printf(TEXT("grid '%s''s point groups are cut short"), *Grid.Name);
            return false;
        }
    }

    const FString Owner = FString::Printf(TEXT("grid '%s''s point descriptor"), *Grid.Name);
    return ReadMetadataMap(Stream, OutDescriptor.Metadata, *Owner, OutError);
}

// The values a leaf's array holds, as TypedAttributeArray::dataSize counts them: one for a uniform array, its points times its stride, or its
// values in all without a constant stride
static uint64 GetPointDataSize(const FOpenVDBPointArray& Array)
{
    if (Array.bUniform)
    {
        return 1;
    }

    return (Array.Flags & OpenVDB::PointArrayConstantStride) != 0 ? static_cast<uint64>(Array.Size) * Array.StrideOrTotalSize : Array.StrideOrTotalSize;
}

// An attribute's paged stream over the leaves, as PagedInputStream reads it: each leaf's bytes are the next of the current page, a page's
// header read where the last is used up; on the second pass each page's bytes are read where the last is used up
struct FOpenVDBPagedStream
{
    TArray<int32> Compressed;
    TArray<int32> Uncompressed;
    TArray<int32> LeafPage;
    TArray<int32> LeafOffset;
};

// A point data grid's buffers over the passes Grid::readBuffers reads them in, each going over the leaves in buffer order as
// PointDataLeafNode::readBuffers reads them, with a pass count first. With A attributes, as the pass count says, pass 0 reads each leaf's
// voxel buffer size; pass 1 its descriptor (only the first leaf's, when that one's header says every leaf shares it, and skipping the bytes
// its header asks to) and its arrays' metadata; passes 2 to A + 1 an attribute's page headers, where its arrays are paged; pass A + 2 each
// leaf's value mask and voxel offsets; passes A + 3 to 2A + 2 an attribute's arrays, paged or each leaf's own; the passes after clean up.
// Without bValues the buffers are stepped over, decompressing nothing, to find where a grid written to a stream ends
static bool ReadPointBuffers(FOpenVDBStream& Stream, FOpenVDBTree& Tree, const FOpenVDBGridInfo& Grid, bool bValues, FOpenVDBPoints& OutPoints, FString& OutError)
{
    OutPoints = FOpenVDBPoints();
    uint16 NumPasses = 0;
    if (!Stream.Read(NumPasses) || NumPasses < 4)
    {
        OutError = FString::Printf(TEXT("grid '%s''s point buffers are cut short or have %u passes, fewer than any point grid writes"), *Grid.Name, NumPasses);
        return false;
    }

    const int32   NumAttributes = (NumPasses - 4) / 2;
    const int32   NumValues     = 1 << (3 * Tree.Log2Dims.Last());
    TArray<int32> Nodes;
    GetLeafOrder(Tree, Nodes);
    OutPoints.Leaves.Resize(Nodes.Size());
    for (int32 Leaf = 0; Leaf < Nodes.Size(); ++Leaf)
    {
        OutPoints.Leaves[Leaf].Node = Nodes[Leaf];
        uint16 Unused = 0;
        if (!Stream.Read(Unused))
        {
            OutError = FString::Printf(TEXT("grid '%s''s voxel buffer sizes are cut short"), *Grid.Name);
            return false;
        }
    }

    // Each array's bytes as its metadata gives them and its serialization flags, by leaf and attribute
    TArray<TArray<uint64>> Bytes;
    TArray<TArray<uint8>>  Serialization;
    Bytes.Resize(Nodes.Size());
    Serialization.Resize(Nodes.Size());
    int32 Shared  = -1;
    int32 NumUsed = 0;
    for (int32 Leaf = 0; Leaf < Nodes.Size(); ++Leaf)
    {
        FOpenVDBPointLeaf& PointLeaf = OutPoints.Leaves[Leaf];
        if (Shared >= 0)
        {
            PointLeaf.Descriptor = Shared;
        }
        else
        {
            uint8 Header = 0;
            if (!Stream.Read(Header) || Header > 3)
            {
                OutError = FString::Printf(TEXT("grid '%s''s point descriptor header is cut short or has flags OpenVDB doesn't know"), *Grid.Name);
                return false;
            }

            PointLeaf.Descriptor = OutPoints.Descriptors.Size();
            if (!ReadPointDescriptor(Stream, Grid, OutPoints.Descriptors.Emplace(), OutError))
            {
                return false;
            }

            Shared = (Header & 1) != 0 ? PointLeaf.Descriptor : -1;
            uint64 Skip = 0;
            if ((Header & 2) != 0 && (!Stream.Read(Skip) || !Stream.Skip(Skip)))
            {
                OutError = FString::Printf(TEXT("grid '%s''s point descriptor is followed by fewer bytes than it says to skip"), *Grid.Name);
                return false;
            }
        }

        const FOpenVDBPointDescriptor& Descriptor = OutPoints.Descriptors[PointLeaf.Descriptor];
        if (Descriptor.Attributes.Size() > NumAttributes)
        {
            OutError = FString::Printf(TEXT("grid '%s' has a leaf of %d attributes, more than its %u passes read"), *Grid.Name, Descriptor.Attributes.Size(), NumPasses);
            return false;
        }

        NumUsed = Math::Max(NumUsed, Descriptor.Attributes.Size());
        for (const FOpenVDBPointAttribute& Attribute : Descriptor.Attributes)
        {
            if (!FindPointType(Attribute))
            {
                OutError = FString::Printf(TEXT("grid '%s''s attribute '%s' is of the type %s in the codec %s, which OpenVDB doesn't register"), *Grid.Name, *Attribute.Name, *Attribute.ValueType, *Attribute.Codec);
                return false;
            }

            FOpenVDBPointArray& Array = PointLeaf.Arrays.Emplace();
            uint64 Size  = 0;
            uint8  Flags = 0;
            if (!Stream.Read(Size) || !Stream.Read(Array.Flags) || !Stream.Read(Flags) || !Stream.Read(Array.Size) || Size < 6 || Flags >= MAX_SERIALIZATION ||
                ((Flags & WRITE_STRIDED) != 0 && !Stream.Read(Array.StrideOrTotalSize)))
            {
                OutError = FString::Printf(TEXT("grid '%s''s attribute '%s''s metadata is cut short or has serialization flags OpenVDB doesn't know"), *Grid.Name, *Attribute.Name);
                return false;
            }

            Array.bUniform = (Flags & WRITE_UNIFORM) != 0;
            Bytes[Leaf].Add(Size - 6);
            Serialization[Leaf].Add(Flags);
        }
    }

    // The page headers of each attribute's paged arrays, the passes for attributes no leaf has reading nothing
    TArray<FOpenVDBPagedStream> Paged;
    Paged.Resize(NumUsed);
    for (int32 Attribute = 0; Attribute < NumUsed; ++Attribute)
    {
        FOpenVDBPagedStream& Pages = Paged[Attribute];
        Pages.LeafPage.Resize(Nodes.Size());
        Pages.LeafOffset.Resize(Nodes.Size());
        int32 Used = 0;
        for (int32 Leaf = 0; Leaf < Nodes.Size(); ++Leaf)
        {
            Pages.LeafPage[Leaf] = -1;
            if (Attribute >= Bytes[Leaf].Size() || (Serialization[Leaf][Attribute] & WRITE_PAGED) == 0)
            {
                continue;
            }

            if (Pages.Uncompressed.IsEmpty() || Used == Pages.Uncompressed.Last())
            {
                int32 Compressed   = 0;
                int32 Uncompressed = 0;
                if (!Stream.Read(Compressed) || Compressed == 0 || (Compressed > 0 && (!Stream.Read(Uncompressed) || Uncompressed <= 0)))
                {
                    OutError = FString::Printf(TEXT("grid '%s''s page headers are cut short or empty"), *Grid.Name);
                    return false;
                }

                Pages.Compressed.Add(Compressed);
                Pages.Uncompressed.Add(Compressed > 0 ? Uncompressed : -Compressed);
                Used = 0;
            }

            if (Bytes[Leaf][Attribute] > static_cast<uint64>(Pages.Uncompressed.Last() - Used))
            {
                OutError = FString::Printf(TEXT("grid '%s''s attribute %d runs past its page of %d bytes"), *Grid.Name, Attribute, Pages.Uncompressed.Last());
                return false;
            }

            Pages.LeafPage[Leaf]   = Pages.Compressed.Size() - 1;
            Pages.LeafOffset[Leaf] = Used;
            Used += static_cast<int32>(Bytes[Leaf][Attribute]);
        }
    }

    // Each leaf's value mask and voxel offsets, the end of each voxel's points
    for (int32 Leaf = 0; Leaf < Nodes.Size(); ++Leaf)
    {
        FOpenVDBNode&  Node = Tree.Nodes[Nodes[Leaf]];
        TArray<uint64> Mask;
        uint16         Size = 0;
        if (!ReadMask(Stream, NumValues, Mask) || !Stream.Read(Size))
        {
            OutError = FString::Printf(TEXT("grid '%s''s voxel offsets are cut short"), *Grid.Name);
            return false;
        }

        const uint64 Expected = static_cast<uint64>(NumValues) * sizeof(uint32);
        if (!bValues)
        {
            if (!Stream.Skip(Size == RAW_VOXEL_BUFFER ? Expected : Size))
            {
                OutError = FString::Printf(TEXT("grid '%s''s voxel offsets are cut short"), *Grid.Name);
                return false;
            }

            continue;
        }

        TArray<uint8> Chunk;
        if (Size == RAW_VOXEL_BUFFER ? !Stream.ReadBytes(Expected, Node.Values) : (!Stream.ReadBytes(Size, Chunk) || !DecompressPadded(Chunk.Data(), Size, Expected, Node.Values, OutError)))
        {
            OutError = FString::Printf(TEXT("grid '%s''s voxel offsets at (%d, %d, %d) can't be read: %s"), *Grid.Name, Node.Origin[0], Node.Origin[1], Node.Origin[2],
                                       OutError.IsEmpty() ? TEXT("they're cut short") : *OutError);
            return false;
        }

        for (int32 Voxel = 1; Voxel < NumValues; ++Voxel)
        {
            uint32 Previous = 0;
            uint32 End      = 0;
            Memory::Memcpy(&Previous, Node.Values.Data() + (Voxel - 1) * 4, sizeof(Previous));
            Memory::Memcpy(&End, Node.Values.Data() + Voxel * 4, sizeof(End));
            if (End < Previous)
            {
                OutError = FString::Printf(TEXT("grid '%s''s voxel offsets at (%d, %d, %d) go backwards"), *Grid.Name, Node.Origin[0], Node.Origin[1], Node.Origin[2]);
                return false;
            }
        }
    }

    // Each attribute's arrays: a paged one from its page, read as the last is used up and decompressed, otherwise each leaf's own, a byte saying
    // whether it's in Blosc before all but a uniform one
    for (int32 Attribute = 0; Attribute < NumUsed; ++Attribute)
    {
        const FOpenVDBPagedStream& Pages = Paged[Attribute];
        TArray<uint8> Page;
        int32 PageIndex = -1;
        for (int32 Leaf = 0; Leaf < Nodes.Size(); ++Leaf)
        {
            FOpenVDBPointLeaf& PointLeaf = OutPoints.Leaves[Leaf];
            if (Attribute >= PointLeaf.Arrays.Size())
            {
                continue;
            }

            FOpenVDBPointArray&           Array      = PointLeaf.Arrays[Attribute];
            const FOpenVDBPointAttribute& Desc       = OutPoints.Descriptors[PointLeaf.Descriptor].Attributes[Attribute];
            const uint64                  Count      = Bytes[Leaf][Attribute];
            const uint64                  Expected   = GetPointDataSize(Array) * static_cast<uint64>(FindPointType(Desc)->StorageSize);
            if ((Serialization[Leaf][Attribute] & WRITE_PAGED) != 0)
            {
                if (Pages.LeafPage[Leaf] != PageIndex)
                {
                    PageIndex = Pages.LeafPage[Leaf];
                    const int32 Compressed = Pages.Compressed[PageIndex];
                    const uint64 Stored    = static_cast<uint64>(Compressed > 0 ? Compressed : -Compressed);
                    TArray<uint8> Chunk;
                    if (!bValues)
                    {
                        if (!Stream.Skip(Stored))
                        {
                            OutError = FString::Printf(TEXT("grid '%s''s attribute '%s''s page is cut short"), *Grid.Name, *Desc.Name);
                            return false;
                        }
                    }
                    else if (Compressed < 0 ? !Stream.ReadBytes(Stored, Page) : (!Stream.ReadBytes(Stored, Chunk) ||
                             !DecompressPadded(Chunk.Data(), Stored, static_cast<uint64>(Pages.Uncompressed[PageIndex]), Page, OutError)))
                    {
                        OutError = FString::Printf(TEXT("grid '%s''s attribute '%s''s page can't be read: %s"), *Grid.Name, *Desc.Name, OutError.IsEmpty() ? TEXT("it's cut short") : *OutError);
                        return false;
                    }
                }

                if (bValues)
                {
                    Array.Storage.Resize(static_cast<int32>(Count));
                    Memory::Memcpy(Array.Storage.Data(), Page.Data() + Pages.LeafOffset[Leaf], Count);
                }
            }
            else
            {
                uint8 bBlosc = 0;
                if ((!Array.bUniform && !Stream.Read(bBlosc)) || (bValues ? !Stream.ReadBytes(Count, Array.Storage) : !Stream.Skip(Count)))
                {
                    OutError = FString::Printf(TEXT("grid '%s''s attribute '%s''s values are cut short"), *Grid.Name, *Desc.Name);
                    return false;
                }

                if (bValues && bBlosc == 1)
                {
                    TArray<uint8> Chunk = ::Move(Array.Storage);
                    if (!DecompressPadded(Chunk.Data(), static_cast<uint64>(Chunk.Size()), Expected, Array.Storage, OutError))
                    {
                        OutError = FString::Printf(TEXT("grid '%s''s attribute '%s''s values can't be read: %s"), *Grid.Name, *Desc.Name, *OutError);
                        return false;
                    }
                }
            }

            if (bValues && static_cast<uint64>(Array.Storage.Size()) != Expected)
            {
                OutError = FString::Printf(TEXT("grid '%s''s attribute '%s' holds %d bytes where its %u points need %llu"), *Grid.Name, *Desc.Name, Array.Storage.Size(), Array.Size, Expected);
                return false;
            }
        }
    }

    // Each array covers its leaf's points, the end of its last voxel's
    for (int32 Leaf = 0; bValues && Leaf < Nodes.Size(); ++Leaf)
    {
        const FOpenVDBNode& Node   = Tree.Nodes[Nodes[Leaf]];
        uint32              Points = 0;
        Memory::Memcpy(&Points, Node.Values.Data() + (NumValues - 1) * 4, sizeof(Points));
        for (int32 Attribute = 0; Attribute < OutPoints.Leaves[Leaf].Arrays.Size(); ++Attribute)
        {
            if (OutPoints.Leaves[Leaf].Arrays[Attribute].Size != Points)
            {
                OutError = FString::Printf(TEXT("grid '%s''s leaf at (%d, %d, %d) has %u points but its attribute '%s' covers %u"), *Grid.Name, Node.Origin[0], Node.Origin[1], Node.Origin[2], Points,
                                           *OutPoints.Descriptors[OutPoints.Leaves[Leaf].Descriptor].Attributes[Attribute].Name, OutPoints.Leaves[Leaf].Arrays[Attribute].Size);
                return false;
            }
        }
    }

    return true;
}

int32 OpenVDB::GetValueSize(const FString& ValueType)
{
    for (const FOpenVDBValueType& Entry : VALUE_TYPES)
    {
        if (ValueType == Entry.Name)
        {
            return Entry.Size;
        }
    }

    return 0;
}

void OpenVDB::SetReadWindowSize(uint64 Size)
{
    ReadWindowSize = Size > 0 ? Size : DEFAULT_READ_WINDOW_SIZE;
}

uint64 OpenVDB::GetReadWindowSize()
{
    return ReadWindowSize;
}

bool OpenVDB::IsRealValueType(const FString& ValueType)
{
    for (const FOpenVDBValueType& Entry : VALUE_TYPES)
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
        static constexpr int64 Most = std::numeric_limits<int64>::max();
        const int64 Width  = static_cast<int64>(1) << Log2Width;
        const int64 Voxels = 3 * Log2Width < 63 ? static_cast<int64>(1) << (3 * Log2Width) : Most;
        OutCount = Voxels < Most - OutCount ? OutCount + Voxels : Most;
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

const uint8* OpenVDB::GetValue(const FOpenVDBTree& Tree, const int32 (&Coord)[3], bool& bOutActive)
{
    bOutActive = false;
    const int32 Levels    = Tree.Log2Dims.Size();
    const int32 RootLog2  = GetTotalLog2Dim(Tree, Levels - 1);
    int32       Origin[3] = {};
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        Origin[Axis] = Coord[Axis] & ~((1 << RootLog2) - 1);
    }

    int32 Node = -1;
    for (int32 Child : Tree.RootChildren)
    {
        const int32* ChildOrigin = Tree.Nodes[Child].Origin;
        Node = ChildOrigin[0] == Origin[0] && ChildOrigin[1] == Origin[1] && ChildOrigin[2] == Origin[2] ? Child : Node;
    }

    if (Node < 0)
    {
        for (const FOpenVDBRootTile& Tile : Tree.Tiles)
        {
            if (Tile.Origin[0] == Origin[0] && Tile.Origin[1] == Origin[1] && Tile.Origin[2] == Origin[2])
            {
                bOutActive = Tile.bActive;
                return Tile.Value.Data();
            }
        }

        return Tree.Background.Data();
    }

    // Down through the nodes: a child where the child mask has one, else the node's value there
    while (true)
    {
        const FOpenVDBNode& Current   = Tree.Nodes[Node];
        const int32         Log2Dim   = Tree.Log2Dims[Levels - 1 - Current.Level];
        const int32         ChildLog2 = Current.Level > 0 ? GetTotalLog2Dim(Tree, Current.Level - 1) : 0;
        const int32         Mask      = (1 << Log2Dim) - 1;
        const int32         Bit       = (((Coord[0] >> ChildLog2) & Mask) << (2 * Log2Dim)) + (((Coord[1] >> ChildLog2) & Mask) << Log2Dim) + ((Coord[2] >> ChildLog2) & Mask);
        if (Current.Level > 0 && IsBitOn(Current.ChildMask, Bit))
        {
            uint64 Position = Bits::CountAssignedBits(Current.ChildMask[Bit >> 6] & ((1ull << (Bit & 63)) - 1));
            for (int32 Word = 0; Word < (Bit >> 6); ++Word)
            {
                Position += Bits::CountAssignedBits(Current.ChildMask[Word]);
            }

            Node = Current.Children[static_cast<int32>(Position)];
            continue;
        }

        bOutActive = IsBitOn(Current.ValueMask, Bit);
        return Current.Values.IsEmpty() ? nullptr : Current.Values.Data() + static_cast<int64>(Bit) * Tree.ValueSize;
    }
}

void OpenVDB::IndexToWorld(const FOpenVDBTransform& Transform, const double (&Index)[3], double (&OutWorld)[3])
{
    double Point[3] = { Index[0], Index[1], Index[2] };
    if (Transform.bFrustum)
    {
        // NonlinearFrustumMap::applyFrustumMap: the bounds' near face centred on the origin, z scaled to the depth, and x and y over the near
        // face's width, widening linearly with depth to the far face's by the taper
        const double* Min   = Transform.FrustumBounds;
        const double* Max   = Transform.FrustumBounds + 3;
        const double  Lx    = Max[0] - Min[0];
        const double  Ly    = Max[1] - Min[1];
        const double  Lz    = Max[2] - Min[2];
        const double  Gamma = (1.0 / Transform.Taper - 1.0) / Transform.Depth;
        const double  Z     = (Point[2] - Min[2]) * (Transform.Depth / Lz);
        const double  Scale = (Gamma * Z + 1.0) / Lx;
        Point[0] = (Point[0] - Min[0] - 0.5 * Lx) * Scale;
        Point[1] = (Point[1] - Min[1] - 0.5 * Ly) * Scale;
        Point[2] = Z;
    }

    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        OutWorld[Axis] = Point[0] * Transform.Matrix[Axis] + Point[1] * Transform.Matrix[4 + Axis] + Point[2] * Transform.Matrix[8 + Axis] + Transform.Matrix[12 + Axis];
    }
}

bool OpenVDB::GetPointValueType(const FOpenVDBPointAttribute& Attribute, EOpenVDBPointValueType& OutType, int32& OutComponents)
{
    const FOpenVDBPointType* Type = FindPointType(Attribute);
    OutType       = Type ? Type->Decoded : EOpenVDBPointValueType::Unknown;
    OutComponents = Type ? Type->Components : 0;
    return Type != nullptr;
}

int32 OpenVDB::GetPointValueTypeSize(EOpenVDBPointValueType Type)
{
    switch (Type)
    {
        case EOpenVDBPointValueType::Bool:
        case EOpenVDBPointValueType::Int8:
        case EOpenVDBPointValueType::UInt8:
            return 1;
        case EOpenVDBPointValueType::Int16:
            return 2;
        case EOpenVDBPointValueType::Int32:
        case EOpenVDBPointValueType::UInt32:
        case EOpenVDBPointValueType::Float:
            return 4;
        case EOpenVDBPointValueType::Int64:
        case EOpenVDBPointValueType::Double:
            return 8;
        default:
            return 0;
    }
}

bool OpenVDB::DecodePointArray(const FOpenVDBPointAttribute& Attribute, const FOpenVDBPointArray& Array, TArray64<uint8>& OutValues, FString& OutError)
{
    OutValues.Clear();
    const FOpenVDBPointType* Type = FindPointType(Attribute);
    if (!Type)
    {
        OutError = FString::Printf(TEXT("attribute '%s' is of the type %s in the codec %s, which OpenVDB doesn't register"), *Attribute.Name, *Attribute.ValueType, *Attribute.Codec);
        return false;
    }

    // A uniform array's one value stands for every value its points have
    const bool   bConstant = (Array.Flags & PointArrayConstantStride) != 0;
    const uint64 Count     = bConstant ? static_cast<uint64>(Array.Size) * Array.StrideOrTotalSize : Array.StrideOrTotalSize;
    const uint64 Stored    = Array.bUniform ? 1 : Count;
    const int32  ValueSize = GetPointValueTypeSize(Type->Decoded) * Type->Components;
    if (static_cast<uint64>(Array.Storage.Size()) != Stored * static_cast<uint64>(Type->StorageSize) || Count > static_cast<uint64>(std::numeric_limits<int32>::max() / ValueSize))
    {
        OutError = FString::Printf(TEXT("attribute '%s' holds %d bytes where its %llu values need %llu, or decodes to more than can be held"), *Attribute.Name, Array.Storage.Size(), Stored,
                                   Stored * static_cast<uint64>(Type->StorageSize));
        return false;
    }

    OutValues.Resize(static_cast<int32>(Count * ValueSize));
    const FString& Codec    = Attribute.Codec;
    const bool     bFixed8  = Codec == TEXT("fxpt8") || Codec == TEXT("ufxpt8");
    const bool     bFixed16 = Codec == TEXT("fxpt16") || Codec == TEXT("ufxpt16");
    const float    Offset   = Codec.StartsWith(TEXT("fxpt")) ? 0.5f : 0.0f;
    for (uint64 Index = 0; Index < Count; ++Index)
    {
        const uint8* Source      = Array.Storage.Data() + (Array.bUniform ? 0 : Index) * Type->StorageSize;
        uint8*       Destination = OutValues.Data() + Index * ValueSize;
        float        Floats[3]   = {};
        if (bFixed8 || bFixed16)
        {
            // FixedPointCodec: the code over the largest code, a position shifted to its voxel's centre. In doubles, as a float's last bit would
            // otherwise depend on how a build rounds the division
            for (int32 Component = 0; Component < Type->Components; ++Component)
            {
                uint16 Code = 0;
                Memory::Memcpy(&Code, Source + Component * (bFixed8 ? 1 : 2), bFixed8 ? 1 : 2);
                Floats[Component] = static_cast<float>(static_cast<double>(Code) / (bFixed8 ? 255.0 : 65535.0) - static_cast<double>(Offset));
            }
        }
        else if (Codec == TEXT("trnc"))
        {
            for (int32 Component = 0; Component < Type->Components; ++Component)
            {
                FFloat16 Half;
                Memory::Memcpy(&Half.Encoded, Source + Component * 2, sizeof(uint16));
                Floats[Component] = Half.GetFloat();
            }
        }
        else if (Codec == TEXT("uvec"))
        {
            // QuantizedUnitVec::unpack: signs in the top three bits, x and y in 7 bits each folded where they sum past 126, z what's left of
            // 126, scaled to unit length by a weight OpenVDB tabulates in double precision
            uint16 Data = 0;
            Memory::Memcpy(&Data, Source, sizeof(Data));
            uint16 XBits = static_cast<uint16>((Data & 0x1F80) >> 7);
            uint16 YBits = static_cast<uint16>(Data & 0x007F);
            if (XBits + YBits > 126)
            {
                XBits = static_cast<uint16>(127 - XBits);
                YBits = static_cast<uint16>(127 - YBits);
            }

            const double X      = XBits;
            const double Y      = YBits;
            const double Z      = 126 - XBits - YBits;
            const float  Weight = static_cast<float>(1.0 / std::sqrt(X * X + Y * Y + Z * Z));
            Floats[0] = static_cast<float>(XBits) * Weight;
            Floats[1] = static_cast<float>(YBits) * Weight;
            Floats[2] = static_cast<float>(126 - XBits - YBits) * Weight;
            for (int32 Component = 0; Component < 3; ++Component)
            {
                Floats[Component] = (Data & (0x8000 >> Component)) != 0 ? -Floats[Component] : Floats[Component];
            }
        }
        else
        {
            Memory::Memcpy(Destination, Source, static_cast<uint64>(ValueSize));
            if (Type->Decoded == EOpenVDBPointValueType::Bool)
            {
                Destination[0] = Destination[0] != 0 ? 1 : 0;
            }

            continue;
        }

        Memory::Memcpy(Destination, Floats, static_cast<uint64>(ValueSize));
    }

    return true;
}

TMap<uint32, FString> OpenVDB::GetPointStrings(const FOpenVDBPointDescriptor& Descriptor)
{
    // The value 1 stands for the string of the metadata "string:0", and so on
    static constexpr int32 MaxDigits = 10;
    const FString         Prefix(TEXT("string:"));
    TMap<uint32, FString> Strings;
    for (const FOpenVDBMetadata& Metadata : Descriptor.Metadata)
    {
        const FString& Name      = Metadata.Name;
        const int32    NumDigits = Name.StartsWith(Prefix) ? Name.Length() - Prefix.Length() : 0;
        bool           bNumber   = NumDigits == 1 || (NumDigits > 1 && NumDigits <= MaxDigits && Name[Prefix.Length()] != TEXT('0'));
        uint64         Number    = 0;
        for (int32 Index = Prefix.Length(); bNumber && Index < Name.Length(); ++Index)
        {
            bNumber = Name[Index] >= TEXT('0') && Name[Index] <= TEXT('9');
            Number  = Number * 10 + static_cast<uint64>(Name[Index] - TEXT('0'));
        }

        if (bNumber && Number < std::numeric_limits<uint32>::max() && !Strings.Contains(static_cast<uint32>(Number + 1)))
        {
            Strings.Add(static_cast<uint32>(Number + 1), GetString(&Metadata, FString()));
        }
    }

    return Strings;
}

// A tree's topology as OpenVDB's Tree and RootNode read it: a buffer count, the background, the tile and child counts, then each tile's
// origin, value and active flag, and each child's origin and topology, none of it past End
static bool ReadTopology(FOpenVDBStream& Stream, const FOpenVDBGridInfo& Owner, uint64 End, FOpenVDBTree& OutTree, FString& OutError)
{
    OutTree = FOpenVDBTree();
    if (!OpenVDB::ParseGridType(Owner.GridType, OutTree.ValueType, OutTree.Log2Dims) || OpenVDB::GetValueSize(OutTree.ValueType) == 0)
    {
        OutError = FString::Printf(TEXT("grid '%s' is of the type %s, which OpenVDB doesn't register"), *Owner.Name, *Owner.GridType);
        return false;
    }

    if (OutTree.Log2Dims.Size() > MAX_TREE_DEPTH || OutTree.Log2Dims.ContainsWithPredicate([](int32 Log2Dim) { return Log2Dim < 1 || Log2Dim > 7; }) ||
        OpenVDB::GetTotalLog2Dim(OutTree, OutTree.Log2Dims.Size() - 1) > MAX_TOTAL_LOG2_DIM)
    {
        OutError = FString::Printf(TEXT("grid '%s''s tree of type %s has nodes of sizes OpenVDB can't build"), *Owner.Name, *Owner.GridType);
        return false;
    }

    OutTree.ValueSize = OpenVDB::GetValueSize(OutTree.ValueType);
    int32  BufferCount = 0;
    uint32 NumTiles    = 0;
    uint32 NumChildren = 0;
    if (!Stream.Read(BufferCount) || !Stream.ReadBytes(static_cast<uint64>(OutTree.ValueSize), OutTree.Background) || !Stream.Read(NumTiles) || !Stream.Read(NumChildren))
    {
        OutError = FString::Printf(TEXT("grid '%s''s topology is cut short"), *Owner.Name);
        return false;
    }

    if (static_cast<uint64>(NumTiles) * static_cast<uint64>(12 + OutTree.ValueSize + 1) > End - Math::Min(End, Stream.GetPosition()))
    {
        OutError = FString::Printf(TEXT("grid '%s''s %u root tiles run past its topology"), *Owner.Name, NumTiles);
        return false;
    }

    for (uint32 Tile = 0; Tile < NumTiles; ++Tile)
    {
        FOpenVDBRootTile& Added = OutTree.Tiles.Emplace();
        uint8 bActive = 0;
        if (!Stream.Read(Added.Origin, sizeof(Added.Origin)) || !Stream.ReadBytes(static_cast<uint64>(OutTree.ValueSize), Added.Value) || !Stream.Read(bActive))
        {
            OutError = FString::Printf(TEXT("grid '%s''s root tiles are cut short"), *Owner.Name);
            return false;
        }

        Added.bActive = bActive != 0;
    }

    for (uint32 Child = 0; Child < NumChildren; ++Child)
    {
        int32 Origin[3] = {};
        int32 Node      = -1;
        if (!Stream.Read(Origin, sizeof(Origin)) || !ReadNode(Stream, OutTree, Owner, OutTree.Log2Dims.Size() - 1, Origin, Node, OutError))
        {
            OutError = OutError.IsEmpty() ? FString::Printf(TEXT("grid '%s''s root children are cut short"), *Owner.Name) : OutError;
            return false;
        }

        OutTree.RootChildren.Add(Node);
        if (Stream.GetPosition() > End)
        {
            OutError = FString::Printf(TEXT("grid '%s''s topology runs past where its buffers start"), *Owner.Name);
            return false;
        }
    }

    return true;
}

bool FOpenVDBFile::Open(const FString& Filename, FString& OutError)
{
    TRACE_SCOPE(TEXT("OpenVDB: open"));
    OutError.Clear();
    Metadata.Clear();
    Grids.Clear();
    if (!Reader.Open(Filename))
    {
        OutError = FString::Printf(TEXT("'%s' can't be opened"), *Filename);
        return false;
    }

    uint8 Header[HEADER_SIZE] = {};
    if (Reader.GetSize() < HEADER_SIZE || !Reader.Read(0, Header, HEADER_SIZE))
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
    Uuid = StringCast<CHAR_T>(reinterpret_cast<const ANSICHAR*>(Header + 21), static_cast<int32>(UUID_LENGTH)).ToString();
    if (FileMagic != MAGIC)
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

    FOpenVDBStream Stream(Reader, HEADER_SIZE);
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
        Grid.bSaveFloatAsHalf = GridType.EndsWith(HALF_FLOAT_SUFFIX);
        Grid.GridType         = Grid.bSaveFloatAsHalf ? GridType.SubString(0, GridType.Length() - (static_cast<int32>(sizeof(HALF_FLOAT_SUFFIX) / sizeof(CHAR_T)) - 1)) : GridType;

        // Each grid's data lies after its descriptor and ends where the next descriptor starts; in a stream, where its buffers and its end lie
        // are found by reading it
        const uint64 Size = Reader.GetSize();
        const bool   bInstance = !Grid.InstanceParent.IsEmpty();
        if (bHasGridOffsets == 0)
        {
            Grid.GridOffset  = static_cast<int64>(Stream.GetPosition());
            Grid.BlockOffset = 0;
            Grid.EndOffset   = static_cast<int64>(Size);
            if (!ReadGridInfo(Grid, OutError) || !WalkStreamGrid(Grid, OutError))
            {
                return false;
            }
        }
        else if (Grid.GridOffset < static_cast<int64>(Stream.GetPosition()) || Grid.EndOffset < Grid.GridOffset || static_cast<uint64>(Grid.EndOffset) > Size ||
                 (!bInstance && (Grid.BlockOffset < Grid.GridOffset || Grid.BlockOffset > Grid.EndOffset)))
        {
            OutError = FString::Printf(TEXT("grid '%s''s offsets lie outside the file or out of order"), *Grid.Name);
            return false;
        }
        else if (!ReadGridInfo(Grid, OutError))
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
    TRACE_SCOPE(TEXT("OpenVDB: read topology"));
    OutError.Clear();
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

    const FOpenVDBGridInfo* Owner = FindTreeOwner(Index, OutError);
    if (!Owner)
    {
        return false;
    }

    if (Owner != &Grid)
    {
        FOpenVDBTransform Unused;
        Stream.Seek(Owner->TransformOffset);
        if (!ReadTransform(Stream, Unused, Owner->Name, OutError))
        {
            return false;
        }
    }

    const uint64 End = static_cast<uint64>(Owner->BlockOffset);
    Stream.Load(Stream.GetPosition(), End);
    if (!ReadTopology(Stream, *Owner, End, OutTree, OutError))
    {
        return false;
    }

    if (Stream.GetPosition() != End)
    {
        OutError = FString::Printf(TEXT("grid '%s''s topology ends at %llu, not where its buffers start at %llu"), *Grid.Name, Stream.GetPosition(), End);
        return false;
    }

    return true;
}

bool FOpenVDBFile::ReadValues(int32 Index, FOpenVDBTree& InOutTree, FString& OutError) const
{
    TRACE_SCOPE(TEXT("OpenVDB: read values"));
    OutError.Clear();
    if (Index < 0 || Index >= Grids.Size())
    {
        OutError = FString::Printf(TEXT("the file has no grid %d"), Index);
        return false;
    }

    const FOpenVDBGridInfo* Owner = FindTreeOwner(Index, OutError);
    if (!Owner)
    {
        return false;
    }

    if (InOutTree.ValueType == TEXT("ptidx32") || InOutTree.ValueType == TEXT("ptdataidx32"))
    {
        OutError = FString::Printf(TEXT("grid '%s' is a point grid, whose buffers hold points rather than values"), *Grids[Index].Name);
        return false;
    }

    // The internal nodes' values, within the topology, then the leaves' buffers from where the grid's buffers start
    FOpenVDBStream Stream(Reader, 0);
    for (FOpenVDBNode& Node : InOutTree.Nodes)
    {
        if (Node.Level == 0)
        {
            continue;
        }

        const int32 NumValues = 1 << (3 * InOutTree.Log2Dims[InOutTree.Log2Dims.Size() - 1 - Node.Level]);
        Node.Values.Resize(NumValues * InOutTree.ValueSize);
        Stream.Seek(Node.ValuesOffset);
        if (!ReadCompressedValues(Stream, InOutTree, *Owner, Node.ValueMask, NumValues, Node.Values.Data(), OutError))
        {
            return false;
        }
    }

    TArray<int32> Leaves;
    GetLeafOrder(InOutTree, Leaves);
    Stream.Seek(static_cast<uint64>(Owner->BlockOffset));
    Stream.Load(static_cast<uint64>(Owner->BlockOffset), static_cast<uint64>(Owner->EndOffset));
    for (int32 Leaf : Leaves)
    {
        if (!ReadLeafBuffer(Stream, InOutTree, Leaf, *Owner, true, OutError))
        {
            return false;
        }
    }

    if (Stream.GetPosition() != static_cast<uint64>(Owner->EndOffset))
    {
        OutError = FString::Printf(TEXT("grid '%s''s buffers end at %llu, not at its end at %lld"), *Grids[Index].Name, Stream.GetPosition(), Owner->EndOffset);
        return false;
    }

    return true;
}

bool FOpenVDBFile::ReadPoints(int32 Index, FOpenVDBTree& InOutTree, FOpenVDBPoints& OutPoints, FString& OutError) const
{
    TRACE_SCOPE(TEXT("OpenVDB: read points"));
    OutError.Clear();
    OutPoints = FOpenVDBPoints();
    if (Index < 0 || Index >= Grids.Size())
    {
        OutError = FString::Printf(TEXT("the file has no grid %d"), Index);
        return false;
    }

    const FOpenVDBGridInfo* Owner = FindTreeOwner(Index, OutError);
    if (!Owner)
    {
        return false;
    }

    if (InOutTree.ValueType != TEXT("ptdataidx32"))
    {
        OutError = FString::Printf(TEXT("grid '%s' of %s values isn't a point data grid"), *Grids[Index].Name, *InOutTree.ValueType);
        return false;
    }

    FOpenVDBStream Stream(Reader, static_cast<uint64>(Owner->BlockOffset));
    Stream.Load(static_cast<uint64>(Owner->BlockOffset), static_cast<uint64>(Owner->EndOffset));
    if (!ReadPointBuffers(Stream, InOutTree, *Owner, true, OutPoints, OutError))
    {
        return false;
    }

    if (Stream.GetPosition() != static_cast<uint64>(Owner->EndOffset))
    {
        OutError = FString::Printf(TEXT("grid '%s''s buffers end at %llu, not at its end at %lld"), *Grids[Index].Name, Stream.GetPosition(), Owner->EndOffset);
        return false;
    }

    return true;
}

const FOpenVDBGridInfo* FOpenVDBFile::FindTreeOwner(int32 Index, FString& OutError) const
{
    const FOpenVDBGridInfo* Owner = &Grids[Index];
    for (int32 Depth = 0; !Owner->InstanceParent.IsEmpty() && Depth < Grids.Size(); ++Depth)
    {
        const int32 Parent = Grids.FindWithPredicate([Owner](const FOpenVDBGridInfo& Other) { return Other.UniqueName == Owner->InstanceParent; });
        if (Parent < 0)
        {
            OutError = FString::Printf(TEXT("grid '%s' shares the tree of '%s', which the file doesn't have"), *Grids[Index].Name, *Owner->InstanceParent);
            return nullptr;
        }

        Owner = &Grids[Parent];
    }

    if (!Owner->InstanceParent.IsEmpty())
    {
        OutError = FString::Printf(TEXT("grid '%s''s instance parents loop"), *Grids[Index].Name);
        return nullptr;
    }

    return Owner;
}

bool FOpenVDBFile::WalkStreamGrid(FOpenVDBGridInfo& InOutGrid, FString& OutError)
{
    FOpenVDBStream    Stream(Reader, InOutGrid.TransformOffset);
    FOpenVDBTransform Transform;
    Stream.Load(InOutGrid.TransformOffset, Reader.GetSize());
    if (!ReadTransform(Stream, Transform, InOutGrid.Name, OutError))
    {
        return false;
    }

    // A grid that shares another's tree writes only its transform
    if (!InOutGrid.InstanceParent.IsEmpty())
    {
        InOutGrid.EndOffset = static_cast<int64>(Stream.GetPosition());
        return true;
    }

    FOpenVDBTree Tree;
    if (!ReadTopology(Stream, InOutGrid, Reader.GetSize(), Tree, OutError))
    {
        return false;
    }

    InOutGrid.BlockOffset = static_cast<int64>(Stream.GetPosition());
    if (Tree.ValueType == TEXT("ptdataidx32"))
    {
        FOpenVDBPoints Points;
        if (!ReadPointBuffers(Stream, Tree, InOutGrid, false, Points, OutError))
        {
            return false;
        }

        InOutGrid.EndOffset = static_cast<int64>(Stream.GetPosition());
        return true;
    }

    if (Tree.ValueType == TEXT("ptidx32"))
    {
        OutError = FString::Printf(TEXT("grid '%s' is a point index grid written to a stream, whose buffers can't be walked to the next grid"), *InOutGrid.Name);
        return false;
    }

    TArray<int32> Leaves;
    GetLeafOrder(Tree, Leaves);
    for (int32 Leaf : Leaves)
    {
        if (!ReadLeafBuffer(Stream, Tree, Leaf, InOutGrid, false, OutError))
        {
            return false;
        }
    }

    InOutGrid.EndOffset = static_cast<int64>(Stream.GetPosition());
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
