#include "Core/Containers/StringConversion.h"
#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Templates/Bits.h"
#include "FormatNanoVDB/NanoVDBWriter.h"

#include <cmath>
#include <limits>

// NanoVDB 32.9's grid buffer, following NanoVDB.h's GridData, TreeData, RootData, InternalData and LeafData, with the offsets within each
// node of each grid type as PNanoVDB.h's pnanovdb_grid_type_constants gives them: a 672-byte grid header, a 64-byte tree header, the root
// and its tiles, then the upper (32x32x32), lower (16x16x16) and leaf (8x8x8) nodes breadth first. Every node starts on 32 bytes; children
// are found by byte offsets from their parent, the root's tiles by a key of their origin's top bits

static constexpr uint64 MAGIC_NUMBER       = 0x304244566f6e614eull;
static constexpr uint64 GRID_HEADER_SIZE   = 672;
static constexpr uint64 TREE_HEADER_SIZE   = 64;
static constexpr int32  MAX_GRID_NAME      = 255;
static constexpr int32  UPPER_VALUES       = 32768;
static constexpr int32  LOWER_VALUES       = 4096;
static constexpr int32  UPPER_LOG2         = 12;
static constexpr int32  LEAF_VALUES        = 512;
static constexpr uint32 FLAG_HAS_BBOX      = 1u << 1;
static constexpr uint32 FLAG_HAS_MIN_MAX   = 1u << 2;
static constexpr uint32 FLAG_HAS_AVERAGE   = 1u << 3;
static constexpr uint32 FLAG_HAS_DEVIATION = 1u << 4;
static constexpr uint32 FLAG_BREADTH_FIRST = 1u << 5;

// Where each part of each node lies for a grid type, as PNanoVDB's table gives them (Apache 2.0, Copyright Contributors to the OpenVDB
// Project, see LICENSE-NanoVDB.md)
struct FNanoVDBLayout
{
    uint32 RootBackground, RootMin, RootMax, RootAverage, RootDeviation, RootSize;
    uint32 ValueBits, TableStride, RootTileValue, RootTileSize;
    uint32 UpperMin, UpperMax, UpperAverage, UpperDeviation, UpperTable, UpperSize;
    uint32 LowerMin, LowerMax, LowerAverage, LowerDeviation, LowerTable, LowerSize;
    uint32 LeafMin, LeafMax, LeafAverage, LeafDeviation, LeafTable, LeafSize;
};

// A bool leaf keeps its values after its value mask at 80, as NanoVDB.h's LeafData<bool> lays it out; PNanoVDB's table puts them at 96
static constexpr FNanoVDBLayout FLOAT_LAYOUT   = { 28, 32, 36, 40, 44, 64, 32, 8, 20, 32, 8224, 8228, 8232, 8236, 8256, 270400, 1056, 1060, 1064, 1068, 1088, 33856, 80, 84, 88, 92, 96, 2144 };
static constexpr FNanoVDBLayout INT64_LAYOUT   = { 32, 40, 48, 56, 64, 96, 64, 8, 24, 32, 8224, 8232, 8240, 8248, 8256, 270400, 1056, 1064, 1072, 1080, 1088, 33856, 80, 88, 96, 104, 128, 4224 };
static constexpr FNanoVDBLayout VEC3F_LAYOUT   = { 28, 40, 52, 64, 68, 96, 96, 16, 20, 32, 8224, 8236, 8248, 8252, 8256, 532544, 1056, 1068, 1080, 1084, 1088, 66624, 80, 92, 104, 108, 128, 6272 };
static constexpr FNanoVDBLayout MASK_LAYOUT    = { 28, 29, 30, 31, 32, 64, 0, 8, 20, 32, 8224, 8225, 8226, 8227, 8256, 270400, 1056, 1057, 1058, 1059, 1088, 33856, 80, 80, 80, 80, 96, 96 };
static constexpr FNanoVDBLayout HALF_LAYOUT    = { 28, 30, 32, 36, 40, 64, 16, 8, 20, 32, 8224, 8226, 8228, 8232, 8256, 270400, 1056, 1058, 1060, 1064, 1088, 33856, 80, 82, 84, 88, 96, 1120 };
static constexpr FNanoVDBLayout BOOLEAN_LAYOUT = { 28, 29, 30, 31, 32, 64, 1, 8, 20, 32, 8224, 8225, 8226, 8227, 8256, 270400, 1056, 1057, 1058, 1059, 1088, 33856, 80, 80, 80, 80, 80, 160 };
static constexpr FNanoVDBLayout FP_LAYOUT      = { 28, 32, 36, 40, 44, 64, 0, 8, 20, 32, 8224, 8228, 8232, 8236, 8256, 270400, 1056, 1060, 1064, 1068, 1088, 33856, 88, 90, 92, 94, 96, 0 };

static const FNanoVDBLayout& GetLayout(uint32 GridType)
{
    switch (GridType)
    {
    case NanoVDB::TypeInt64:   return INT64_LAYOUT;
    case NanoVDB::TypeVec3f:   return VEC3F_LAYOUT;
    case NanoVDB::TypeMask:    return MASK_LAYOUT;
    case NanoVDB::TypeHalf:    return HALF_LAYOUT;
    case NanoVDB::TypeBoolean: return BOOLEAN_LAYOUT;
    case NanoVDB::TypeFp4:
    case NanoVDB::TypeFp8:
    case NanoVDB::TypeFp16:
    case NanoVDB::TypeFpN:     return FP_LAYOUT;
    default:                   return FLOAT_LAYOUT;
    }
}

static bool IsQuantized(uint32 GridType)
{
    return GridType == NanoVDB::TypeFp4 || GridType == NanoVDB::TypeFp8 || GridType == NanoVDB::TypeFp16 || GridType == NanoVDB::TypeFpN;
}

static bool HasStats(uint32 GridType)
{
    return GridType != NanoVDB::TypeMask && GridType != NanoVDB::TypeBoolean;
}

// The bytes a value takes in the nodes' tables and the root: a quantized grid's are floats
static int32 GetValueBytes(uint32 GridType)
{
    switch (GridType)
    {
    case NanoVDB::TypeInt64:   return 8;
    case NanoVDB::TypeVec3f:   return 12;
    case NanoVDB::TypeHalf:    return 2;
    case NanoVDB::TypeMask:
    case NanoVDB::TypeBoolean: return 1;
    default:                   return 4;
    }
}

static uint32 GetFixedLeafSize(uint32 GridType)
{
    switch (GridType)
    {
    case NanoVDB::TypeFp4:  return 352;
    case NanoVDB::TypeFp8:  return 608;
    case NanoVDB::TypeFp16: return 1120;
    case NanoVDB::TypeFpN:  return 96;
    default:                return GetLayout(GridType).LeafSize;
    }
}

// What each component of a source value is, from the tree's value type
enum class ESourceComponent : uint8
{
    Float,
    Double,
    Half,
    Int64,
    Int32,
    Bool,
};

// How a source tree's values read, worked out from its value type once per grid rather than for every value: the components a value has
// (3 for a vector), the bytes each takes, what they are, and whether the type is half, which a half grid keeps as it is
struct FSourceValueLayout
{
    int32            Count     = 1;
    int32            Size      = 0;
    ESourceComponent Kind      = ESourceComponent::Bool;
    bool             bHalfType = false;
};

static FSourceValueLayout GetSourceLayout(const FOpenVDBTree& Tree)
{
    const FString&     Type = Tree.ValueType;
    FSourceValueLayout Layout;
    Layout.Count     = Type.StartsWith(TEXT("vec3")) ? 3 : 1;
    Layout.Size      = Tree.ValueSize / Layout.Count;
    Layout.bHalfType = Type == TEXT("half");
    if (Type == TEXT("float") || Type == TEXT("vec3s"))
    {
        Layout.Kind = ESourceComponent::Float;
    }
    else if (Type == TEXT("double") || Type == TEXT("vec3d"))
    {
        Layout.Kind = ESourceComponent::Double;
    }
    else if (Layout.bHalfType)
    {
        Layout.Kind = ESourceComponent::Half;
    }
    else
    {
        Layout.Kind = Layout.Size == 8 ? ESourceComponent::Int64 : Layout.Size == 4 ? ESourceComponent::Int32 : ESourceComponent::Bool;
    }

    return Layout;
}

// A source value's components as doubles: 1 for a scalar or a bool, 3 for a vector
static int32 GetComponents(const FSourceValueLayout& Layout, const uint8* Value, double (&OutComponents)[3])
{
    for (int32 Index = 0; Index < Layout.Count; ++Index)
    {
        const uint8* Component = Value + Index * Layout.Size;
        switch (Layout.Kind)
        {
            case ESourceComponent::Float:
            {
                float Single = 0.0f;
                Memory::Memcpy(&Single, Component, sizeof(Single));
                OutComponents[Index] = Single;
                break;
            }

            case ESourceComponent::Double:
            {
                Memory::Memcpy(&OutComponents[Index], Component, sizeof(double));
                break;
            }

            case ESourceComponent::Half:
            {
                FFloat16 Half;
                Memory::Memcpy(&Half.Encoded, Component, sizeof(uint16));
                OutComponents[Index] = Half.GetFloat();
                break;
            }

            case ESourceComponent::Int64:
            {
                int64 Integer = 0;
                Memory::Memcpy(&Integer, Component, sizeof(Integer));
                OutComponents[Index] = static_cast<double>(Integer);
                break;
            }

            case ESourceComponent::Int32:
            {
                int32 Integer = 0;
                Memory::Memcpy(&Integer, Component, sizeof(Integer));
                OutComponents[Index] = Integer;
                break;
            }

            default:
            {
                OutComponents[Index] = Component[0] != 0 ? 1.0 : 0.0;
                break;
            }
        }
    }

    return Layout.Count;
}

// A source value as the grid type's value: floats for float, double, half and the quantized types' nodes, halves kept as halves, integers
// as themselves, vectors as float vectors, and a bool as a byte
static void ConvertValue(const FOpenVDBTree& Tree, const FSourceValueLayout& Layout, const uint8* Source, uint32 GridType, uint8* Destination)
{
    if (GridType == NanoVDB::TypeHalf && Layout.bHalfType)
    {
        Memory::Memcpy(Destination, Source, 2);
        return;
    }

    if ((GridType == NanoVDB::TypeInt32 || GridType == NanoVDB::TypeInt64) && Tree.ValueSize == GetValueBytes(GridType))
    {
        Memory::Memcpy(Destination, Source, static_cast<uint64>(Tree.ValueSize));
        return;
    }

    double Components[3] = {};
    const int32 Count = GetComponents(Layout, Source, Components);
    if (GridType == NanoVDB::TypeMask || GridType == NanoVDB::TypeBoolean)
    {
        Destination[0] = Components[0] != 0.0 ? 1 : 0;
    }
    else if (GridType == NanoVDB::TypeHalf)
    {
        FFloat16 Half(static_cast<float>(Components[0]));
        Memory::Memcpy(Destination, &Half.Encoded, sizeof(uint16));
    }
    else if (GridType == NanoVDB::TypeInt32)
    {
        const int32 Value = static_cast<int32>(Components[0]);
        Memory::Memcpy(Destination, &Value, sizeof(Value));
    }
    else if (GridType == NanoVDB::TypeInt64)
    {
        const int64 Value = static_cast<int64>(Components[0]);
        Memory::Memcpy(Destination, &Value, sizeof(Value));
    }
    else
    {
        for (int32 Index = 0; Index < (GridType == NanoVDB::TypeVec3f ? 3 : 1); ++Index)
        {
            const float Value = static_cast<float>(Components[Index < Count ? Index : 0]);
            Memory::Memcpy(Destination + Index * 4, &Value, sizeof(Value));
        }
    }
}

// A value written as NanoVDB stores it, read back as a double for statistics: a vector by its squared length, as NanoVDB's Stats rank it
static double GetWrittenScalar(uint32 GridType, const uint8* Value)
{
    if (GridType == NanoVDB::TypeVec3f)
    {
        float Vector[3];
        Memory::Memcpy(Vector, Value, sizeof(Vector));
        return static_cast<double>(Vector[0] * Vector[0] + Vector[1] * Vector[1] + Vector[2] * Vector[2]);
    }

    if (GridType == NanoVDB::TypeHalf)
    {
        FFloat16 Half;
        Memory::Memcpy(&Half.Encoded, Value, sizeof(uint16));
        return Half.GetFloat();
    }

    if (GridType == NanoVDB::TypeInt32)
    {
        int32 Integer = 0;
        Memory::Memcpy(&Integer, Value, sizeof(Integer));
        return Integer;
    }

    if (GridType == NanoVDB::TypeInt64)
    {
        int64 Integer = 0;
        Memory::Memcpy(&Integer, Value, sizeof(Integer));
        return static_cast<double>(Integer);
    }

    float Single = 0.0f;
    Memory::Memcpy(&Single, Value, sizeof(Single));
    return Single;
}

// Running statistics as NanoVDB's tools::Stats keeps them: the extreme values by their scalar (a vector's squared length), and the mean and
// the sum of squared differences of the scalars, a tile counting as many values as the node below it has
class FNanoVDBStats
{
public:
    void Add(uint32 GridType, const uint8* Value, int32 Bytes, uint64 Weight)
    {
        const double Scalar = GetWrittenScalar(GridType, Value);
        if (Scalar < MinScalar)
        {
            MinScalar = Scalar;
            MinValue  = TArray<uint8>(Value, Bytes);
        }

        if (Scalar > MaxScalar)
        {
            MaxScalar = Scalar;
            MaxValue  = TArray<uint8>(Value, Bytes);
        }

        const double Denominator = 1.0 / static_cast<double>(Count + Weight);
        const double Delta       = Scalar - Mean;
        Mean  += Denominator * Delta * static_cast<double>(Weight);
        Aux   += Denominator * Delta * Delta * static_cast<double>(Count) * static_cast<double>(Weight);
        Count += Weight;
    }

    void Merge(const FNanoVDBStats& Other)
    {
        if (Other.Count == 0)
        {
            return;
        }

        if (Other.MinScalar < MinScalar)
        {
            MinScalar = Other.MinScalar;
            MinValue  = Other.MinValue;
        }

        if (Other.MaxScalar > MaxScalar)
        {
            MaxScalar = Other.MaxScalar;
            MaxValue  = Other.MaxValue;
        }

        const double Denominator = 1.0 / static_cast<double>(Count + Other.Count);
        const double Delta       = Other.Mean - Mean;
        Mean  += Denominator * Delta * static_cast<double>(Other.Count);
        Aux   += Other.Aux + Denominator * Delta * Delta * static_cast<double>(Count) * static_cast<double>(Other.Count);
        Count += Other.Count;
    }

    double GetDeviation() const
    {
        return Count < 2 ? 0.0 : std::sqrt(Aux / static_cast<double>(Count));
    }

    FORCEINLINE uint64 GetCount() const
    {
        return Count;
    }

    FORCEINLINE double GetMean() const
    {
        return Mean;
    }

    FORCEINLINE const TArray<uint8>& GetMinValue() const
    {
        return MinValue;
    }

    FORCEINLINE const TArray<uint8>& GetMaxValue() const
    {
        return MaxValue;
    }

private:
    uint64        Count     = 0;
    double        Mean      = 0.0;
    double        Aux       = 0.0;
    double        MinScalar = std::numeric_limits<double>::max();
    double        MaxScalar = std::numeric_limits<double>::lowest();
    TArray<uint8> MinValue;
    TArray<uint8> MaxValue;
};

// The box of active voxels below a node, inclusive and empty while min exceeds max
class FNanoVDBBox
{
public:
    void Add(const int32 (&First)[3], int32 Width)
    {
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Min[Axis] = Math::Min(Min[Axis], First[Axis]);
            Max[Axis] = Math::Max(Max[Axis], First[Axis] + Width - 1);
        }
    }

    void Merge(const FNanoVDBBox& Other)
    {
        if (!Other.IsEmpty())
        {
            Add(Other.Min, 1);
            Add(Other.Max, 1);
        }
    }

    FORCEINLINE bool IsEmpty() const
    {
        return Min[0] > Max[0];
    }

    FORCEINLINE const int32 (&GetMin() const)[3]
    {
        return Min;
    }

    FORCEINLINE const int32 (&GetMax() const)[3]
    {
        return Max;
    }

private:
    int32 Min[3] = { std::numeric_limits<int32>::max(), std::numeric_limits<int32>::max(), std::numeric_limits<int32>::max() };
    int32 Max[3] = { std::numeric_limits<int32>::min(), std::numeric_limits<int32>::min(), std::numeric_limits<int32>::min() };
};

template<typename ValueType>
static void Put(TArray64<uint8>& Buffer, uint64 Offset, const ValueType& Value)
{
    Memory::Memcpy(Buffer.Data() + Offset, &Value, sizeof(ValueType));
}

// A node's statistics in the grid type's place for them: extremes as values, mean and deviation as floats, or doubles for int64
static void PutStats(TArray64<uint8>& Buffer, uint64 Node, uint32 GridType, const FNanoVDBStats& Stats, uint32 MinOffset, uint32 MaxOffset, uint32 AverageOffset, uint32 DeviationOffset)
{
    if (!HasStats(GridType) || Stats.GetCount() == 0)
    {
        return;
    }

    Memory::Memcpy(Buffer.Data() + Node + MinOffset, Stats.GetMinValue().Data(), static_cast<uint64>(Stats.GetMinValue().Size()));
    Memory::Memcpy(Buffer.Data() + Node + MaxOffset, Stats.GetMaxValue().Data(), static_cast<uint64>(Stats.GetMaxValue().Size()));
    if (GridType == NanoVDB::TypeInt64)
    {
        Put(Buffer, Node + AverageOffset, Stats.GetMean());
        Put(Buffer, Node + DeviationOffset, Stats.GetDeviation());
    }
    else
    {
        Put(Buffer, Node + AverageOffset, static_cast<float>(Stats.GetMean()));
        Put(Buffer, Node + DeviationOffset, static_cast<float>(Stats.GetDeviation()));
    }
}

// A leaf's values as floats for quantizing and their range, which only finite ones no larger than half of a float's range count for, so that
// the range fits a float; the others, whose count is returned, are brought to the nearest end of it, and what isn't a number to the lower
static int32 GetLeafFloats(const FOpenVDBTree& Tree, const FSourceValueLayout& SourceLayout, const FOpenVDBNode& Leaf, TArray<float>& OutValues, float& OutMinimum, float& OutMaximum)
{
    static constexpr float Largest = std::numeric_limits<float>::max() * 0.5f;
    const auto IsKept = [](float Value) { return std::isfinite(Value) && std::fabs(Value) <= Largest; };
    OutValues.Resize(LEAF_VALUES);
    OutMinimum = Largest;
    OutMaximum = -Largest;
    int32 NumKept = 0;
    for (int32 Index = 0; Index < LEAF_VALUES; ++Index)
    {
        double Components[3] = {};
        GetComponents(SourceLayout, Leaf.Values.Data() + Index * Tree.ValueSize, Components);
        OutValues[Index] = static_cast<float>(Components[0]);
        if (IsKept(OutValues[Index]))
        {
            OutMinimum = Math::Min(OutMinimum, OutValues[Index]);
            OutMaximum = Math::Max(OutMaximum, OutValues[Index]);
            ++NumKept;
        }
    }

    if (NumKept == 0)
    {
        OutMinimum = 0.0f;
        OutMaximum = 0.0f;
    }

    for (int32 Index = 0; NumKept < LEAF_VALUES && Index < LEAF_VALUES; ++Index)
    {
        if (!IsKept(OutValues[Index]))
        {
            OutValues[Index] = !Math::IsNaN(OutValues[Index]) && OutValues[Index] > 0.0f ? OutMaximum : OutMinimum;
        }
    }

    return LEAF_VALUES - NumKept;
}

static uint64 GetRootKey(const int32 (&Origin)[3])
{
    return static_cast<uint64>(static_cast<uint32>(Origin[2]) >> 12) | (static_cast<uint64>(static_cast<uint32>(Origin[1]) >> 12) << 21) |
           (static_cast<uint64>(static_cast<uint32>(Origin[0]) >> 12) << 42);
}

uint32 NanoVDB::GetGridType(const FString& ValueType, const FNanoVDBOptions& Options)
{
    if (ValueType == TEXT("float") || ValueType == TEXT("double") || ValueType == TEXT("half"))
    {
        switch (Options.Precision)
        {
        case ENanoVDBPrecision::Fp4:  return TypeFp4;
        case ENanoVDBPrecision::Fp8:  return TypeFp8;
        case ENanoVDBPrecision::Fp16: return TypeFp16;
        case ENanoVDBPrecision::FpN:  return TypeFpN;
        default:                      return ValueType == TEXT("half") ? TypeHalf : TypeFloat;
        }
    }

    if (ValueType == TEXT("int32") || ValueType == TEXT("int64"))
    {
        return ValueType == TEXT("int32") ? TypeInt32 : TypeInt64;
    }

    if (ValueType == TEXT("vec3s") || ValueType == TEXT("vec3d") || ValueType == TEXT("vec3i"))
    {
        return TypeVec3f;
    }

    return ValueType == TEXT("bool") ? TypeBoolean : ValueType == TEXT("mask") ? TypeMask : 0;
}

bool NanoVDB::WriteGrid(const FString& Name, const FString& GridClass, const FOpenVDBTransform& Transform, const FOpenVDBTree& Tree, const FNanoVDBOptions& Options,
                        TArray64<uint8>& OutBuffer, FString& OutError, TArray<FString>* OutWarnings)
{
    TRACE_SCOPE(TEXT("NanoVDB: write grid"));
    OutBuffer.Clear();
    const uint32 GridType = GetGridType(Tree.ValueType, Options);
    if (GridType == 0)
    {
        OutError = FString::Printf(TEXT("grid '%s' of %s values has no NanoVDB grid type"), *Name, *Tree.ValueType);
        return false;
    }

    const FSourceValueLayout SourceLayout = GetSourceLayout(Tree);

    if (Tree.Log2Dims != TArray<int32>({ 5, 4, 3 }))
    {
        OutError = FString::Printf(TEXT("grid '%s''s tree isn't of NanoVDB's node sizes, 32, 16 and 8"), *Name);
        return false;
    }

    if (Transform.bFrustum)
    {
        OutError = FString::Printf(TEXT("grid '%s' has a frustum transform, which NanoVDB can't hold"), *Name);
        return false;
    }

    // The nodes breadth first: the root's entries sorted by key, the upper nodes in that order, then each upper node's children in its
    // child mask's order, then each lower node's
    struct FRootEntry
    {
        uint64 Key;
        int32  Tile;
        int32  Child;
    };

    TArray<FRootEntry> Entries;
    for (int32 Tile = 0; Tile < Tree.Tiles.Size(); ++Tile)
    {
        Entries.Add({ GetRootKey(Tree.Tiles[Tile].Origin), Tile, -1 });
    }

    for (int32 Child : Tree.RootChildren)
    {
        Entries.Add({ GetRootKey(Tree.Nodes[Child].Origin), -1, Child });
    }

    Entries.SortWithPredicate([](const FRootEntry& Left, const FRootEntry& Right) { return Left.Key < Right.Key; });
    TArray<int32> Uppers;
    TArray<int32> Lowers;
    TArray<int32> Leaves;
    for (const FRootEntry& Entry : Entries)
    {
        if (Entry.Child >= 0)
        {
            Uppers.Add(Entry.Child);
        }
    }

    for (int32 Upper : Uppers)
    {
        Lowers.Append(Tree.Nodes[Upper].Children);
    }

    for (int32 Lower : Lowers)
    {
        Leaves.Append(Tree.Nodes[Lower].Children);
    }

    for (int32 Node : Leaves)
    {
        if (Tree.Nodes[Node].Values.IsEmpty())
        {
            OutError = FString::Printf(TEXT("grid '%s''s values haven't been read"), *Name);
            return false;
        }
    }

    // Each leaf's values for quantizing: floats from every value it holds, active or not
    const FNanoVDBLayout& Layout     = GetLayout(GridType);
    const int32           ValueBytes = GetValueBytes(GridType);
    TArray<uint8>         LeafBits;
    TArray<float>         LeafMinimum;
    TArray<float>         LeafMaximum;
    TArray<uint64>        LeafOffsets;
    float Tolerance = Options.Tolerance;
    if (Tolerance < 0.0f)
    {
        double Background[3] = {};
        GetComponents(SourceLayout, Tree.Background.Data(), Background);
        Tolerance = GridClass == TEXT("level set") ? 0.1f * static_cast<float>(Background[0]) / 3.0f : GridClass == TEXT("fog volume") ? 0.01f : 0.0f;
    }

    // Offsets: the grid header, the tree header, the root and its tiles, then the nodes
    const uint64 RootOffset  = GRID_HEADER_SIZE + TREE_HEADER_SIZE;
    const uint64 UpperOffset = RootOffset + Layout.RootSize + static_cast<uint64>(Entries.Size()) * Layout.RootTileSize;
    const uint64 LowerOffset = UpperOffset + static_cast<uint64>(Uppers.Size()) * Layout.UpperSize;
    const uint64 LeafOffset  = LowerOffset + static_cast<uint64>(Lowers.Size()) * Layout.LowerSize;
    uint64        End        = LeafOffset;
    int64         NumClamped = 0;
    TArray<float> Values;
    for (int32 Leaf : Leaves)
    {
        LeafOffsets.Add(End);
        if (IsQuantized(GridType))
        {
            float Minimum = 0.0f;
            float Maximum = 0.0f;
            NumClamped += GetLeafFloats(Tree, SourceLayout, Tree.Nodes[Leaf], Values, Minimum, Maximum);

            // FpN takes the fewest bits that keep every value within the tolerance, as NanoVDB's AbsDiff oracle chooses them
            uint8 LogBits = GridType == TypeFp4 ? 2 : GridType == TypeFp8 ? 3 : GridType == TypeFp16 ? 4 : 0;
            const float Range = Maximum - Minimum;
            while (GridType == TypeFpN && Range > 0.0f && LogBits < 4)
            {
                const uint32 Mask   = (1u << (1u << LogBits)) - 1u;
                const float  Encode = static_cast<float>(Mask) / Range;
                const float  Decode = Range / static_cast<float>(Mask);
                bool bWithin = true;
                for (int32 Index = 0; Index < LEAF_VALUES && bWithin; ++Index)
                {
                    const uint32 Code = static_cast<uint32>(Encode * (Values[Index] - Minimum) + 0.5f);
                    bWithin = std::fabs(static_cast<float>(Code) * Decode + Minimum - Values[Index]) <= Tolerance;
                }

                if (bWithin)
                {
                    break;
                }

                ++LogBits;
            }

            LeafBits.Add(LogBits);
            LeafMinimum.Add(Minimum);
            LeafMaximum.Add(Maximum);
            End += GridType == TypeFpN ? 96u + (1u << LogBits) * 64u : GetFixedLeafSize(GridType);
        }
        else
        {
            End += GetFixedLeafSize(GridType);
        }
    }

    if (NumClamped > 0 && OutWarnings)
    {
        OutWarnings->Add(FString::Printf(TEXT("'%s' has %lld infinite or missing values, which quantized leaves can't hold, so they take the ends of their leaves' ranges"), *Name, NumClamped));
    }

    OutBuffer.Resize(static_cast<int64>(End));
    Memory::Memzero(OutBuffer.Data(), End);

    // The leaves: their active box, value mask and values, and their statistics over their active values
    TArray<FNanoVDBStats> LeafStats;
    TArray<FNanoVDBBox>   LeafBoxes;
    TArray<uint8>         Converted;
    Converted.Resize(ValueBytes);
    for (int32 Index = 0; Index < Leaves.Size(); ++Index)
    {
        const FOpenVDBNode& Node   = Tree.Nodes[Leaves[Index]];
        const uint64        Offset = LeafOffsets[Index];
        FNanoVDBStats&      Stats  = LeafStats.Emplace();
        FNanoVDBBox&        Box    = LeafBoxes.Emplace();
        Memory::Memcpy(OutBuffer.Data() + Offset + 16, Node.ValueMask.Data(), 64);
        float Quantum = 0.0f;
        if (IsQuantized(GridType))
        {
            const uint32 Bits    = 1u << LeafBits[Index];
            const uint32 Mask    = (1u << Bits) - 1u;
            float        Minimum = 0.0f;
            float        Maximum = 0.0f;
            GetLeafFloats(Tree, SourceLayout, Node, Values, Minimum, Maximum);
            Quantum = (LeafMaximum[Index] - LeafMinimum[Index]) / static_cast<float>(Mask);
            Put(OutBuffer, Offset + 80, LeafMinimum[Index]);
            Put(OutBuffer, Offset + 84, Quantum);
            // Codes round to the nearest step, as NanoVDB's encoders do without dithering: 16 bits in doubles, fewer in floats
            const double Encode16 = Quantum > 0.0f ? static_cast<double>(Mask) / (static_cast<double>(LeafMaximum[Index]) - LeafMinimum[Index]) : 0.0;
            const float  Encode   = Quantum > 0.0f ? static_cast<float>(Mask) / (LeafMaximum[Index] - LeafMinimum[Index]) : 0.0f;
            for (int32 Value = 0; Value < LEAF_VALUES; ++Value)
            {
                const float  Exact = Values[Value];
                const uint32 Code  = Bits == 16 ? static_cast<uint32>(Encode16 * (Exact - LeafMinimum[Index]) + 0.5) : static_cast<uint32>(Encode * (Exact - LeafMinimum[Index]) + 0.5f);
                const uint64 Bit   = static_cast<uint64>(Value) * Bits;
                OutBuffer[static_cast<int64>(Offset + 96 + (Bit >> 3))] |= static_cast<uint8>((Code & Mask) << (Bit & 7));
                if (Bits == 16)
                {
                    OutBuffer[static_cast<int64>(Offset + 96 + (Bit >> 3) + 1)] = static_cast<uint8>((Code & Mask) >> 8);
                }
            }
        }

        for (int32 Value = 0; Value < LEAF_VALUES; ++Value)
        {
            const uint8* Source = Node.Values.Data() + Value * Tree.ValueSize;
            if (GridType == TypeBoolean || GridType == TypeMask)
            {
                ConvertValue(Tree, SourceLayout, Source, GridType, Converted.Data());
                if (GridType == TypeBoolean && Converted[0] != 0)
                {
                    OutBuffer[static_cast<int64>(Offset + Layout.LeafTable + (Value >> 3))] |= static_cast<uint8>(1u << (Value & 7));
                }
            }
            else if (IsQuantized(GridType))
            {
                // Statistics come from the values as they decode, as NanoVDB's GridStats reads them from the quantized leaf
                const uint32 Bits = 1u << LeafBits[Index];
                const uint64 Bit  = static_cast<uint64>(Value) * Bits;
                uint32 Code = OutBuffer[static_cast<int64>(Offset + 96 + (Bit >> 3))] >> (Bit & 7);
                Code = Bits == 16 ? Code | static_cast<uint32>(OutBuffer[static_cast<int64>(Offset + 96 + (Bit >> 3) + 1)]) << 8 : Code;
                const float Decoded = static_cast<float>(Code & ((1u << Bits) - 1u)) * Quantum + LeafMinimum[Index];
                Memory::Memcpy(Converted.Data(), &Decoded, sizeof(Decoded));
            }
            else
            {
                ConvertValue(Tree, SourceLayout, Source, GridType, Converted.Data());
                Memory::Memcpy(OutBuffer.Data() + Offset + Layout.LeafTable + static_cast<uint64>(Value) * ValueBytes, Converted.Data(), static_cast<uint64>(ValueBytes));
            }

            if (OpenVDB::IsBitOn(Node.ValueMask, Value))
            {
                const int32 Voxel[3] = { Node.Origin[0] + (Value >> 6), Node.Origin[1] + ((Value >> 3) & 7), Node.Origin[2] + (Value & 7) };
                Box.Add(Voxel, 1);
                if (HasStats(GridType))
                {
                    Stats.Add(GridType, Converted.Data(), ValueBytes, 1);
                }
            }
        }

        Memory::Memcpy(OutBuffer.Data() + Offset, Box.IsEmpty() ? Node.Origin : Box.GetMin(), sizeof(Node.Origin));
        for (int32 Axis = 0; Axis < 3 && !Box.IsEmpty(); ++Axis)
        {
            OutBuffer[static_cast<int64>(Offset + 12 + Axis)] = static_cast<uint8>(Box.GetMax()[Axis] - Box.GetMin()[Axis]);
        }

        uint8 Flags = Box.IsEmpty() ? 0 : 2;
        Flags |= GridType == TypeFpN ? static_cast<uint8>(LeafBits[Index] << 5) : 0;
        OutBuffer[static_cast<int64>(Offset + 15)] = Flags;
        if (IsQuantized(GridType) && Stats.GetCount() > 0)
        {
            // A quantized leaf's statistics are themselves quantized against its minimum and quantum, rounded to the nearest step
            const float Minimum  = LeafMinimum[Index];
            const auto  Quantize = [Quantum, Minimum](double Value, bool bDeviation) { return Quantum > 0.0f ? static_cast<uint16>((static_cast<float>(Value) - (bDeviation ? 0.0f : Minimum)) / Quantum + 0.5f) : static_cast<uint16>(0); };
            float MinValue = 0.0f;
            float MaxValue = 0.0f;
            Memory::Memcpy(&MinValue, Stats.GetMinValue().Data(), sizeof(MinValue));
            Memory::Memcpy(&MaxValue, Stats.GetMaxValue().Data(), sizeof(MaxValue));
            Put(OutBuffer, Offset + 88, Quantize(MinValue, false));
            Put(OutBuffer, Offset + 90, Quantize(MaxValue, false));
            Put(OutBuffer, Offset + 92, Quantize(Stats.GetMean(), false));
            Put(OutBuffer, Offset + 94, Quantize(Stats.GetDeviation(), true));
        }
        else
        {
            PutStats(OutBuffer, Offset, GridType, Stats, Layout.LeafMin, Layout.LeafMax, Layout.LeafAverage, Layout.LeafDeviation);
        }
    }

    // The internal nodes, lower then upper: masks, tiles and child offsets in their tables, and their box and statistics over their tiles
    // and children, a tile weighing as many values as a child node has
    TArray<FNanoVDBStats> LowerStats;
    TArray<FNanoVDBBox>   LowerBoxes;
    TArray<FNanoVDBStats> UpperStats;
    TArray<FNanoVDBBox>   UpperBoxes;
    const auto WriteInternal = [&](const FOpenVDBNode& Node, uint64 Offset, int32 NumValues, int32 Log2Dim, int32 ChildLog2, uint32 MinOffset, uint32 TableOffset,
                                   const TArray<uint64>& ChildOffsets, const TArray<FNanoVDBStats>& ChildStats, const TArray<FNanoVDBBox>& ChildBoxes, int32 FirstChild,
                                   FNanoVDBStats& OutStats, FNanoVDBBox& OutBox)
    {
        const uint64 MaskBytes = static_cast<uint64>(NumValues) / 8;
        Memory::Memcpy(OutBuffer.Data() + Offset + 32, Node.ValueMask.Data(), MaskBytes);
        Memory::Memcpy(OutBuffer.Data() + Offset + 32 + MaskBytes, Node.ChildMask.Data(), MaskBytes);
        const int32 Mask = (1 << Log2Dim) - 1;
        int32 Child = 0;
        for (int32 Bit = 0; Bit < NumValues; ++Bit)
        {
            const uint64 Slot = Offset + TableOffset + static_cast<uint64>(Bit) * Layout.TableStride;
            if (OpenVDB::IsBitOn(Node.ChildMask, Bit))
            {
                const int32 ChildIndex = FirstChild + Child++;
                Put(OutBuffer, Slot, static_cast<int64>(ChildOffsets[ChildIndex] - Offset));
                OutStats.Merge(ChildStats[ChildIndex]);
                OutBox.Merge(ChildBoxes[ChildIndex]);
                continue;
            }

            ConvertValue(Tree, SourceLayout, Node.Values.Data() + static_cast<int64>(Bit) * Tree.ValueSize, GridType, Converted.Data());
            Memory::Memcpy(OutBuffer.Data() + Slot, Converted.Data(), static_cast<uint64>(ValueBytes));
            if (OpenVDB::IsBitOn(Node.ValueMask, Bit))
            {
                const int32 First[3] = { Node.Origin[0] + (((Bit >> (2 * Log2Dim)) & Mask) << ChildLog2), Node.Origin[1] + (((Bit >> Log2Dim) & Mask) << ChildLog2),
                                         Node.Origin[2] + ((Bit & Mask) << ChildLog2) };
                OutBox.Add(First, 1 << ChildLog2);
                if (HasStats(GridType))
                {
                    OutStats.Add(GridType, Converted.Data(), ValueBytes, 1ull << (3 * ChildLog2));
                }
            }
        }

        Memory::Memcpy(OutBuffer.Data() + Offset, OutBox.GetMin(), sizeof(OutBox.GetMin()));
        Memory::Memcpy(OutBuffer.Data() + Offset + 12, OutBox.GetMax(), sizeof(OutBox.GetMax()));
        Put(OutBuffer, Offset + 24, static_cast<uint64>(OutBox.IsEmpty() ? 1 : 2));
        PutStats(OutBuffer, Offset, GridType, OutStats, MinOffset, MinOffset + (Layout.UpperMax - Layout.UpperMin), MinOffset + (Layout.UpperAverage - Layout.UpperMin),
                 MinOffset + (Layout.UpperDeviation - Layout.UpperMin));
    };

    TArray<uint64> LowerOffsets;
    for (int32 Index = 0; Index < Lowers.Size(); ++Index)
    {
        LowerOffsets.Add(LowerOffset + static_cast<uint64>(Index) * Layout.LowerSize);
    }

    int32 FirstLeaf = 0;
    for (int32 Index = 0; Index < Lowers.Size(); ++Index)
    {
        const FOpenVDBNode& Node = Tree.Nodes[Lowers[Index]];
        WriteInternal(Node, LowerOffsets[Index], LOWER_VALUES, 4, 3, Layout.LowerMin, Layout.LowerTable, LeafOffsets, LeafStats, LeafBoxes, FirstLeaf,
                      LowerStats.Emplace(), LowerBoxes.Emplace());
        FirstLeaf += Node.Children.Size();
    }

    int32 FirstLower = 0;
    for (int32 Index = 0; Index < Uppers.Size(); ++Index)
    {
        const FOpenVDBNode& Node = Tree.Nodes[Uppers[Index]];
        WriteInternal(Node, UpperOffset + static_cast<uint64>(Index) * Layout.UpperSize, UPPER_VALUES, 5, 7, Layout.UpperMin, Layout.UpperTable, LowerOffsets, LowerStats,
                      LowerBoxes, FirstLower, UpperStats.Emplace(), UpperBoxes.Emplace());
        FirstLower += Node.Children.Size();
    }

    // The root: its box, tile count, background and statistics, then each tile's key, child offset, active state and value
    FNanoVDBStats RootStats;
    FNanoVDBBox   RootBox;
    int32         UpperIndex      = 0;
    uint32        ActiveRootTiles = 0;
    for (int32 Index = 0; Index < Entries.Size(); ++Index)
    {
        const FRootEntry& Entry = Entries[Index];
        const uint64      Tile  = RootOffset + Layout.RootSize + static_cast<uint64>(Index) * Layout.RootTileSize;
        Put(OutBuffer, Tile, Entry.Key);
        if (Entry.Child >= 0)
        {
            const uint64 Upper = UpperOffset + static_cast<uint64>(UpperIndex) * Layout.UpperSize;
            Put(OutBuffer, Tile + 8, static_cast<int64>(Upper - RootOffset));
            RootStats.Merge(UpperStats[UpperIndex]);
            RootBox.Merge(UpperBoxes[UpperIndex++]);
            continue;
        }

        const FOpenVDBRootTile& Source = Tree.Tiles[Entry.Tile];
        ConvertValue(Tree, SourceLayout, Source.Value.Data(), GridType, Converted.Data());
        Put(OutBuffer, Tile + 16, static_cast<uint32>(Source.bActive ? 1 : 0));
        Memory::Memcpy(OutBuffer.Data() + Tile + Layout.RootTileValue, Converted.Data(), static_cast<uint64>(ValueBytes));
        if (Source.bActive)
        {
            ++ActiveRootTiles;
            RootBox.Add(Source.Origin, 1 << UPPER_LOG2);
            if (HasStats(GridType))
            {
                RootStats.Add(GridType, Converted.Data(), ValueBytes, 1ull << (3 * UPPER_LOG2));
            }
        }
    }

    ConvertValue(Tree, SourceLayout, Tree.Background.Data(), GridType, Converted.Data());
    Memory::Memcpy(OutBuffer.Data() + RootOffset, RootBox.GetMin(), sizeof(RootBox.GetMin()));
    Memory::Memcpy(OutBuffer.Data() + RootOffset + 12, RootBox.GetMax(), sizeof(RootBox.GetMax()));
    Put(OutBuffer, RootOffset + 24, static_cast<uint32>(Entries.Size()));
    Memory::Memcpy(OutBuffer.Data() + RootOffset + Layout.RootBackground, Converted.Data(), static_cast<uint64>(ValueBytes));
    if (Entries.IsEmpty() && HasStats(GridType))
    {
        // An empty root's extremes are its background, as GridStats leaves them
        Memory::Memcpy(OutBuffer.Data() + RootOffset + Layout.RootMin, Converted.Data(), static_cast<uint64>(ValueBytes));
        Memory::Memcpy(OutBuffer.Data() + RootOffset + Layout.RootMax, Converted.Data(), static_cast<uint64>(ValueBytes));
    }
    else
    {
        PutStats(OutBuffer, RootOffset, GridType, RootStats, Layout.RootMin, Layout.RootMax, Layout.RootAverage, Layout.RootDeviation);
    }

    // The tree: offsets from it to the first node of each level, a level without nodes taking the offset of the level above, the node and
    // active tile counts, and every active voxel, a tile counting all it covers
    int64 Offsets[4] = { static_cast<int64>(LeafOffset - GRID_HEADER_SIZE), static_cast<int64>(LowerOffset - GRID_HEADER_SIZE), static_cast<int64>(UpperOffset - GRID_HEADER_SIZE),
                         static_cast<int64>(RootOffset - GRID_HEADER_SIZE) };
    const uint32 NodeCounts[3] = { static_cast<uint32>(Leaves.Size()), static_cast<uint32>(Lowers.Size()), static_cast<uint32>(Uppers.Size()) };
    for (int32 Level = 2; Level >= 0; --Level)
    {
        Offsets[Level] = NodeCounts[Level] == 0 ? Offsets[Level + 1] : Offsets[Level];
    }

    uint32 TileCounts[2] = {};
    uint64 VoxelCount    = static_cast<uint64>(ActiveRootTiles) << 36;
    for (int32 Leaf : Leaves)
    {
        for (uint64 Word : Tree.Nodes[Leaf].ValueMask)
        {
            VoxelCount += Bits::CountAssignedBits(Word);
        }
    }

    for (int32 Level = 0; Level < 2; ++Level)
    {
        for (int32 Node : (Level == 0 ? Lowers : Uppers))
        {
            for (int32 Bit = 0; Bit < (Level == 0 ? LOWER_VALUES : UPPER_VALUES); ++Bit)
            {
                TileCounts[Level] += OpenVDB::IsBitOn(Tree.Nodes[Node].ValueMask, Bit) && !OpenVDB::IsBitOn(Tree.Nodes[Node].ChildMask, Bit) ? 1 : 0;
            }
        }
    }

    VoxelCount += (static_cast<uint64>(TileCounts[0]) << 9) + (static_cast<uint64>(TileCounts[1]) << 21);
    Memory::Memcpy(OutBuffer.Data() + GRID_HEADER_SIZE, Offsets, sizeof(Offsets));
    Memory::Memcpy(OutBuffer.Data() + GRID_HEADER_SIZE + 32, NodeCounts, sizeof(NodeCounts));
    Put(OutBuffer, GRID_HEADER_SIZE + 44, TileCounts[0]);
    Put(OutBuffer, GRID_HEADER_SIZE + 48, TileCounts[1]);
    Put(OutBuffer, GRID_HEADER_SIZE + 52, ActiveRootTiles);
    Put(OutBuffer, GRID_HEADER_SIZE + 56, VoxelCount);

    // The grid: magic, a disabled checksum, version, flags, its index and count, its size, its name, its map in floats and doubles (the
    // OpenVDB matrix transposed for column vectors, and its inverse), its world box, voxel size, class and type, and no blind data
    const double* M = Transform.Matrix;
    const double  Determinant = M[0] * (M[5] * M[10] - M[6] * M[9]) - M[1] * (M[4] * M[10] - M[6] * M[8]) + M[2] * (M[4] * M[9] - M[5] * M[8]);
    if (Determinant == 0.0 || !std::isfinite(Determinant))
    {
        OutError = FString::Printf(TEXT("grid '%s''s transform can't be inverted"), *Name);
        return false;
    }

    const double Inverse[9] = { (M[5] * M[10] - M[6] * M[9]) / Determinant, (M[2] * M[9] - M[1] * M[10]) / Determinant, (M[1] * M[6] - M[2] * M[5]) / Determinant,
                                (M[6] * M[8] - M[4] * M[10]) / Determinant, (M[0] * M[10] - M[2] * M[8]) / Determinant, (M[2] * M[4] - M[0] * M[6]) / Determinant,
                                (M[4] * M[9] - M[5] * M[8]) / Determinant, (M[1] * M[8] - M[0] * M[9]) / Determinant, (M[0] * M[5] - M[1] * M[4]) / Determinant };
    double Forward[9];
    double Backward[9];
    for (int32 Row = 0; Row < 3; ++Row)
    {
        for (int32 Column = 0; Column < 3; ++Column)
        {
            Forward[Row * 3 + Column]  = M[Column * 4 + Row];
            Backward[Row * 3 + Column] = Inverse[Column * 3 + Row];
        }
    }

    const uint64 Map = 296;
    for (int32 Index = 0; Index < 9; ++Index)
    {
        Put(OutBuffer, Map + Index * 4, static_cast<float>(Forward[Index]));
        Put(OutBuffer, Map + 36 + Index * 4, static_cast<float>(Backward[Index]));
        Put(OutBuffer, Map + 88 + Index * 8, Forward[Index]);
        Put(OutBuffer, Map + 160 + Index * 8, Backward[Index]);
    }

    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        Put(OutBuffer, Map + 72 + Axis * 4, static_cast<float>(M[12 + Axis]));
        Put(OutBuffer, Map + 232 + Axis * 8, M[12 + Axis]);
    }

    Put(OutBuffer, Map + 84, 1.0f);
    Put(OutBuffer, Map + 256, 1.0);

    // The world box: the eight corners of the index box, its maximum one past the last voxel, through the map; inverted for an empty grid
    double WorldMin[3] = { std::numeric_limits<double>::max(), std::numeric_limits<double>::max(), std::numeric_limits<double>::max() };
    double WorldMax[3] = { -std::numeric_limits<double>::max(), -std::numeric_limits<double>::max(), -std::numeric_limits<double>::max() };
    for (int32 Corner = 0; Corner < 8 && !RootBox.IsEmpty(); ++Corner)
    {
        const double Index[3] = { (Corner & 4) ? RootBox.GetMax()[0] + 1.0 : RootBox.GetMin()[0], (Corner & 2) ? RootBox.GetMax()[1] + 1.0 : RootBox.GetMin()[1],
                                  (Corner & 1) ? RootBox.GetMax()[2] + 1.0 : RootBox.GetMin()[2] };
        for (int32 Row = 0; Row < 3; ++Row)
        {
            const double World = std::fma(Index[0], Forward[Row * 3], std::fma(Index[1], Forward[Row * 3 + 1], Index[2] * Forward[Row * 3 + 2])) + M[12 + Row];
            WorldMin[Row] = Math::Min(WorldMin[Row], World);
            WorldMax[Row] = Math::Max(WorldMax[Row], World);
        }
    }

    const uint32 StatsFlags = HasStats(GridType) ? FLAG_HAS_MIN_MAX | FLAG_HAS_AVERAGE | FLAG_HAS_DEVIATION : 0u;
    uint32       GridFlags  = FLAG_BREADTH_FIRST | (RootBox.IsEmpty() ? 0u : FLAG_HAS_BBOX) | StatsFlags;
    Put(OutBuffer, 0, MAGIC_NUMBER);
    Put(OutBuffer, 8, ~0ull);
    Put(OutBuffer, 16, PackedVersion);
    Put(OutBuffer, 20, GridFlags);
    Put(OutBuffer, 24, 0u);
    Put(OutBuffer, 28, 1u);
    Put(OutBuffer, 32, End);

    // A name too long for its place is cut where a character ends
    const TStringConversion<ANSICHAR, CHAR_T> Utf8 = StringCast<ANSICHAR>(Name);
    int32 NameLength = Math::Min(Utf8.Length(), MAX_GRID_NAME);
    while (NameLength < Utf8.Length() && NameLength > 0 && (static_cast<uint8>(Utf8.Get()[NameLength]) & 0xC0) == 0x80)
    {
        --NameLength;
    }

    if (NameLength < Utf8.Length() && OutWarnings)
    {
        OutWarnings->Add(FString::Printf(TEXT("'%s''s name is cut to its first %d bytes, as NanoVDB holds %d"), *Name, NameLength, MAX_GRID_NAME));
    }

    Memory::Memcpy(OutBuffer.Data() + 40, Utf8.Get(), static_cast<uint64>(NameLength));
    Memory::Memcpy(OutBuffer.Data() + 560, WorldMin, sizeof(WorldMin));
    Memory::Memcpy(OutBuffer.Data() + 584, WorldMax, sizeof(WorldMax));
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        // NanoVDB's voxel size: where the map takes (1, 1, 1) less where it takes the origin
        Put(OutBuffer, 608 + Axis * 8, Forward[Axis * 3] + Forward[Axis * 3 + 1] + Forward[Axis * 3 + 2]);
    }

    const uint32 Class = GridClass == TEXT("level set") ? 1u : GridClass == TEXT("fog volume") ? 2u : GridClass == TEXT("staggered") ? 3u : 0u;
    Put(OutBuffer, 632, Class);
    Put(OutBuffer, 636, GridType);
    Put(OutBuffer, 640, static_cast<int64>(End));
    return true;
}
