#include "NanoVDBTests.h"

#include <AssetCore/AssetImporter.h>
#include <AssetCore/AssetMetadata.h>
#include <AssetCore/VolumeAsset.h>
#include <AssetCore/VolumeAssetFactory.h>
#include <Core/Containers/Map.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Math/Float.h>
#include <Core/Math/Math.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformMisc.h>
#include <FormatNanoVDB/NanoVDBWriter.h>
#include <FormatOpenVDB/OpenVDB.h>

#include "TestCommon/TestMacros.h"
#include "TestCommon/TestMath.h"

#include <cmath>
#include <limits>

#define PNANOVDB_C
#define PNANOVDB_ADDRESS_64
#include <PNanoVDB.h>

// NanoVDB grids written from Blender's OpenVDB files and read back through PNanoVDB.h, NanoVDB's own portable reader: every voxel of a box
// around each grid's leaves against the tree read, tiles at each level, the index-to-world map, the tree's counts, and the quantized
// encodings within their error bounds

static FString GetVDBFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/OpenVDB/") + Name;
}

// A floating-point tree's value as a float: a double narrowed, a half widened
static float ReadSourceFloat(const FOpenVDBTree& Tree, const uint8* Source)
{
    if (Tree.ValueType == TEXT("double"))
    {
        double Wide = 0.0;
        Memory::Memcpy(&Wide, Source, sizeof(Wide));
        return static_cast<float>(Wide);
    }
    else if (Tree.ValueType == TEXT("half"))
    {
        FFloat16 Half;
        Memory::Memcpy(&Half.Encoded, Source, sizeof(uint16));
        return Half.GetFloat();
    }

    float Single = 0.0f;
    Memory::Memcpy(&Single, Source, sizeof(Single));
    return Single;
}

// The leaf a voxel is in, as the key of a map of them
static uint64 GetLeafKey(const int32 (&Coord)[3])
{
    return (static_cast<uint64>(Coord[0] >> 3 & 0x1FFFFF) << 42) | (static_cast<uint64>(Coord[1] >> 3 & 0x1FFFFF) << 21) | static_cast<uint64>(Coord[2] >> 3 & 0x1FFFFF);
}

// A value as the NanoVDB grid type holds it, from the tree's own value: floats for float-like and vector values, halves kept, integers kept
static bool SameValue(uint32 GridType, const FOpenVDBTree& Tree, const uint8* Source, pnanovdb_buf_t Buffer, pnanovdb_address_t Address)
{
    double Components[3] = {};
    const int32 Count = Tree.ValueType.StartsWith(TEXT("vec3")) ? 3 : 1;
    const int32 Size  = Tree.ValueSize / Count;
    for (int32 Index = 0; Index < Count; ++Index)
    {
        const uint8* Component = Source + Index * Size;
        if (Tree.ValueType == TEXT("float") || Tree.ValueType == TEXT("vec3s"))
        {
            float Single = 0.0f;
            Memory::Memcpy(&Single, Component, sizeof(Single));
            Components[Index] = Single;
        }
        else if (Tree.ValueType == TEXT("double") || Tree.ValueType == TEXT("vec3d"))
        {
            Memory::Memcpy(&Components[Index], Component, sizeof(double));
        }
        else if (Tree.ValueType == TEXT("half"))
        {
            FFloat16 Half;
            Memory::Memcpy(&Half.Encoded, Component, sizeof(uint16));
            Components[Index] = Half.GetFloat();
        }
        else if (Size == 8)
        {
            int64 Integer = 0;
            Memory::Memcpy(&Integer, Component, sizeof(Integer));
            Components[Index] = static_cast<double>(Integer);
        }
        else
        {
            int32 Integer = 0;
            Memory::Memcpy(&Integer, Component, sizeof(Integer));
            Components[Index] = Integer;
        }
    }

    switch (GridType)
    {
    case NanoVDB::TypeFloat: return pnanovdb_read_float(Buffer, Address) == static_cast<float>(Components[0]);
    case NanoVDB::TypeInt32: return pnanovdb_read_int32(Buffer, Address) == static_cast<int32>(Components[0]);
    case NanoVDB::TypeInt64: return pnanovdb_read_int64(Buffer, Address) == static_cast<int64>(Components[0]);
    case NanoVDB::TypeHalf:
    {
        uint16 Bits = 0;
        Memory::Memcpy(&Bits, Source, sizeof(Bits));
        return static_cast<uint16>(pnanovdb_read_half(Buffer, Address)) == Bits;
    }
    case NanoVDB::TypeVec3f:
    {
        const pnanovdb_vec3_t Vector = pnanovdb_read_vec3(Buffer, Address);
        return Vector.x == static_cast<float>(Components[0]) && Vector.y == static_cast<float>(Components[1]) && Vector.z == static_cast<float>(Components[2]);
    }
    default: return true;
    }
}

// A NanoVDB grid read through PNanoVDB against the tree it was written from: every voxel of a box of up to 40 a side from the leaves' first
// corner, its value and active state. A quantized grid is within half a step of the source at the leaves, a step being the range of the leaf's
// values over its codes, or within Tolerance for FpN, and exact at tiles
static bool MatchesTree(const TArray64<uint8>& Grid, const FOpenVDBTree& Tree, const FOpenVDBTransform& Transform, uint32 GridType, float Tolerance, FString& OutDifference)
{
    pnanovdb_buf_t         Buffer = pnanovdb_make_buf(reinterpret_cast<uint32_t*>(const_cast<uint8*>(Grid.Data())), static_cast<uint64_t>(Grid.Size()) / 4);
    pnanovdb_grid_handle_t Handle = { pnanovdb_address_null() };
    if (pnanovdb_grid_get_magic(Buffer, Handle) != 0x304244566f6e614eull || pnanovdb_grid_get_version(Buffer, Handle) != NanoVDB::PackedVersion ||
        pnanovdb_grid_get_grid_type(Buffer, Handle) != GridType)
    {
        OutDifference = TEXT("the grid's magic, version or type aren't NanoVDB's");
        return false;
    }

    // The tree's active voxels, tiles counting all they cover
    int64 Count = 0;
    int32 Min[3];
    int32 Max[3];
    OpenVDB::CountActiveVoxels(Tree, Count, Min, Max);
    pnanovdb_tree_handle_t TreeHandle = pnanovdb_grid_get_tree(Buffer, Handle);
    if (pnanovdb_tree_get_voxel_count(Buffer, TreeHandle) != static_cast<uint64>(Count))
    {
        OutDifference = FString::Printf(TEXT("the tree counts %llu voxels where the source has %lld"), pnanovdb_tree_get_voxel_count(Buffer, TreeHandle), Count);
        return false;
    }

    const pnanovdb_root_handle_t Top    = pnanovdb_tree_get_root(Buffer, TreeHandle);
    const pnanovdb_coord_t       BoxMin = pnanovdb_root_get_bbox_min(Buffer, Top);
    const pnanovdb_coord_t       BoxMax = pnanovdb_root_get_bbox_max(Buffer, Top);
    if (Count > 0 && (BoxMin.x != Min[0] || BoxMin.y != Min[1] || BoxMin.z != Min[2] || BoxMax.x != Max[0] || BoxMax.y != Max[1] || BoxMax.z != Max[2]))
    {
        OutDifference = FString::Printf(TEXT("the root's box is (%d, %d, %d) to (%d, %d, %d)"), BoxMin.x, BoxMin.y, BoxMin.z, BoxMax.x, BoxMax.y, BoxMax.z);
        return false;
    }

    // The map against the transform's matrix for row vectors
    const double Points[3][3] = { { 0.0, 0.0, 0.0 }, { 1.0, 2.0, 3.0 }, { -7.0, 5.0, 11.0 } };
    for (const double (&Point)[3] : Points)
    {
        pnanovdb_vec3_t       In    = { static_cast<float>(Point[0]), static_cast<float>(Point[1]), static_cast<float>(Point[2]) };
        const pnanovdb_vec3_t World = pnanovdb_grid_index_to_worldf(Buffer, Handle, &In);
        const float           Got[3] = { World.x, World.y, World.z };
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            const double Expected = Point[0] * Transform.Matrix[Axis] + Point[1] * Transform.Matrix[4 + Axis] + Point[2] * Transform.Matrix[8 + Axis] + Transform.Matrix[12 + Axis];
            if (!TestMath::IsNear(Got[Axis], Expected, 1.0e-4 * (1.0 + std::fabs(Expected))))
            {
                OutDifference = FString::Printf(TEXT("the map takes an index point to %f where the transform gives %f"), Got[Axis], Expected);
                return false;
            }
        }
    }

    pnanovdb_root_handle_t   Root = pnanovdb_tree_get_root(Buffer, TreeHandle);
    pnanovdb_readaccessor_t  Accessor;
    pnanovdb_readaccessor_init(&Accessor, Root);
    const bool  bLeaves  = Count > 0 && !Tree.Nodes.IsEmpty();
    const bool  bQuantized = GridType == NanoVDB::TypeFp4 || GridType == NanoVDB::TypeFp8 || GridType == NanoVDB::TypeFp16 || GridType == NanoVDB::TypeFpN;
    TMap<uint64, float> Bounds;
    int32       Corner[3] = { bLeaves ? Min[0] : -4, bLeaves ? Min[1] : -4, bLeaves ? Min[2] : -4 };
    for (const FOpenVDBNode& Node : Tree.Nodes)
    {
        if (Node.Level == 0)
        {
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                Corner[Axis] = Math::Min(Corner[Axis], Node.Origin[Axis]);
            }

            // How far a code of the leaf's can be from its value, float rounding of its largest included
            if (bQuantized)
            {
                float Least    = ReadSourceFloat(Tree, Node.Values.Data());
                float Greatest = Least;
                for (int32 Voxel = 1; Voxel < 512; ++Voxel)
                {
                    const float Value = ReadSourceFloat(Tree, Node.Values.Data() + Voxel * Tree.ValueSize);
                    Least    = Math::Min(Least, Value);
                    Greatest = Math::Max(Greatest, Value);
                }

                const float Codes = GridType == NanoVDB::TypeFp4 ? 15.0f : GridType == NanoVDB::TypeFp8 ? 255.0f : 65535.0f;
                Bounds.Add(GetLeafKey(Node.Origin), GridType == NanoVDB::TypeFpN ? Tolerance * 1.0001f : (Greatest - Least) / Codes * 0.5001f + Math::Max(Math::Abs(Least), Math::Abs(Greatest)) * 2.5e-7f);
            }

            // The box around the leaf's active voxels: its first corner, its extents and the flag saying there is one
            int32 Lowest[3]  = { 8, 8, 8 };
            int32 Highest[3] = { 0, 0, 0 };
            bool  bActive    = false;
            for (int32 Voxel = 0; Voxel < 512; ++Voxel)
            {
                const int32 Place[3] = { Voxel >> 6, (Voxel >> 3) & 7, Voxel & 7 };
                for (int32 Axis = 0; Axis < 3 && OpenVDB::IsBitOn(Node.ValueMask, Voxel); ++Axis)
                {
                    Lowest[Axis]  = Math::Min(Lowest[Axis], Place[Axis]);
                    Highest[Axis] = Math::Max(Highest[Axis], Place[Axis]);
                    bActive       = true;
                }
            }

            pnanovdb_coord_t First = { Node.Origin[0], Node.Origin[1], Node.Origin[2] };
            pnanovdb_readaccessor_get_value_address(GridType, Buffer, &Accessor, &First);
            const uint8* const Leaf = Grid.Data() + static_cast<int64>(Accessor.leaf.address.byte_offset);
            int32              Box[3];
            Memory::Memcpy(Box, Leaf, sizeof(Box));
            bool bSameBox = ((Leaf[15] & 2) != 0) == bActive;
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                bSameBox = bSameBox && Box[Axis] == Node.Origin[Axis] + (bActive ? Lowest[Axis] : 0) && Leaf[12 + Axis] == (bActive ? Highest[Axis] - Lowest[Axis] : 0);
            }

            if (!bSameBox)
            {
                OutDifference = FString::Printf(TEXT("the leaf at (%d, %d, %d) has another box than its active voxels"), Node.Origin[0], Node.Origin[1], Node.Origin[2]);
                return false;
            }
        }
    }

    for (int32 X = 0; X < 40; ++X)
    {
        for (int32 Y = 0; Y < 40; ++Y)
        {
            for (int32 Z = 0; Z < 40; ++Z)
            {
                const int32      Coord[3] = { Corner[0] + X, Corner[1] + Y, Corner[2] + Z };
                pnanovdb_coord_t Ijk      = { Coord[0], Coord[1], Coord[2] };
                bool             bActive  = false;
                const uint8*     Source   = OpenVDB::GetValue(Tree, Coord, bActive);
                pnanovdb_uint32_t Level   = 0;
                const pnanovdb_address_t Address = pnanovdb_readaccessor_get_value_address_and_level(GridType, Buffer, &Accessor, &Ijk, &Level);
                const bool bNanoActive = pnanovdb_readaccessor_is_active(GridType, Buffer, &Accessor, &Ijk) != 0;
                bool bSame = bNanoActive == bActive;
                if (bQuantized)
                {
                    const float Exact = ReadSourceFloat(Tree, Source);
                    const float Value = Level == 0 ? (GridType == NanoVDB::TypeFp4 ? pnanovdb_leaf_fp4_read_float(Buffer, Address, &Ijk) : GridType == NanoVDB::TypeFp8 ? pnanovdb_leaf_fp8_read_float(Buffer, Address, &Ijk) :
                                                      GridType == NanoVDB::TypeFp16 ? pnanovdb_leaf_fp16_read_float(Buffer, Address, &Ijk) : pnanovdb_leaf_fpn_read_float(Buffer, Address, &Ijk))
                                                   : pnanovdb_read_float(Buffer, Address);
                    const float* const Bound = Bounds.Find(GetLeafKey(Coord));
                    bSame = bSame && (Level == 0 ? Bound && TestMath::IsNear(Value, Exact, *Bound) : Value == Exact);
                }
                else
                {
                    bSame = bSame && SameValue(GridType, Tree, Source, Buffer, Address);
                }

                if (!bSame)
                {
                    OutDifference = FString::Printf(TEXT("the voxel at (%d, %d, %d) reads otherwise through PNanoVDB (level %u)"), Coord[0], Coord[1], Coord[2], Level);
                    return false;
                }
            }
        }
    }

    return true;
}

// Every grid of a fixture that NanoVDB holds, written at a precision and read back
static bool MatchesFixture(const FString& Fixture, const FNanoVDBOptions& Options, int32& OutGrids, FString& OutDifference)
{
    FOpenVDBFile File;
    FString      Error;
    if (!File.Open(GetVDBFixturePath(Fixture + TEXT(".vdb")), Error))
    {
        OutDifference = Error;
        return false;
    }

    for (int32 Index = 0; Index < File.GetGrids().Size(); ++Index)
    {
        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        TArray64<uint8>   Grid;
        const FString     Class    = OpenVDB::GetString(OpenVDB::FindMetadata(File.GetGrids()[Index].Metadata, TEXT("class")), FString(TEXT("unknown")));
        if (!File.ReadGrid(Index, Transform, Tree, Error))
        {
            OutDifference = FString::Printf(TEXT("%s grid '%s' can't be read: %s"), *Fixture, *File.GetGrids()[Index].Name, *Error);
            return false;
        }

        if (Transform.bFrustum || Tree.ValueType == TEXT("bool"))
        {
            continue;
        }

        const uint32 GridType = NanoVDB::GetGridType(Tree.ValueType, Options);
        const bool   bQuantizable = Tree.ValueType == TEXT("float") || Tree.ValueType == TEXT("double") || Tree.ValueType == TEXT("half");
        if (Options.Precision != ENanoVDBPrecision::Float && !bQuantizable)
        {
            continue;
        }

        if (!File.ReadValues(Index, Tree, Error) || !NanoVDB::WriteGrid(File.GetGrids()[Index].Name, Class, Transform, Tree, Options, Grid, Error) ||
            !MatchesTree(Grid, Tree, Transform, GridType, Options.Tolerance, OutDifference))
        {
            OutDifference = FString::Printf(TEXT("%s grid '%s': %s%s"), *Fixture, *File.GetGrids()[Index].Name, *Error, *OutDifference);
            return false;
        }

        ++OutGrids;
    }

    return true;
}

// A float tree of whole leaves, NumLeaves of them, each of 512 active zeros, along z and then y and x below as few nodes as hold them
static void MakeLeafTree(int32 NumLeaves, FOpenVDBTree& OutTree)
{
    static constexpr int32 LowerLeaves = 4096;
    static constexpr int32 UpperNodes  = 32768;
    OutTree = FOpenVDBTree();
    OutTree.ValueType = TEXT("float");
    OutTree.ValueSize = 4;
    OutTree.Log2Dims  = { 5, 4, 3 };
    const auto AddNode = [&OutTree](int32 Level, int32 NumValues) -> FOpenVDBNode&
    {
        FOpenVDBNode& Node = OutTree.Nodes.Emplace();
        Node.Level = Level;
        Node.ValueMask.Resize(NumValues / 64);
        Memory::Memset(Node.ValueMask.Data(), Level == 0 ? 0xFF : 0, NumValues / 8);
        if (Level > 0)
        {
            Node.ChildMask.Resize(NumValues / 64);
            Memory::Memzero(Node.ChildMask.Data(), NumValues / 8);
        }

        Node.Values.Resize(NumValues * 4);
        Memory::Memzero(Node.Values.Data(), NumValues * 4);
        return Node;
    };

    OutTree.Background.Resize(4);
    Memory::Memzero(OutTree.Background.Data(), 4);
    OutTree.RootChildren.Add(0);
    AddNode(2, UpperNodes);
    for (int32 Leaf = 0; Leaf < NumLeaves; ++Leaf)
    {
        const int32 Lower = Leaf / LowerLeaves;
        if (Leaf % LowerLeaves == 0)
        {
            const int32 Index = OutTree.Nodes.Size();
            OutTree.Nodes[0].ChildMask[Lower >> 6] |= 1ull << (Lower & 63);
            OutTree.Nodes[0].Children.Add(Index);
            FOpenVDBNode& Node = AddNode(1, LowerLeaves);
            Node.Origin[0] = (Lower >> 10) * 128;
            Node.Origin[1] = ((Lower >> 5) & 31) * 128;
            Node.Origin[2] = (Lower & 31) * 128;
        }

        const int32 Slot  = Leaf % LowerLeaves;
        const int32 Index = OutTree.Nodes.Size();
        FOpenVDBNode& Parent = OutTree.Nodes[OutTree.Nodes[0].Children.Last()];
        Parent.ChildMask[Slot >> 6] |= 1ull << (Slot & 63);
        Parent.Children.Add(Index);
        const int32 Origin[3] = { Parent.Origin[0] + (Slot >> 8) * 8, Parent.Origin[1] + ((Slot >> 4) & 15) * 8, Parent.Origin[2] + (Slot & 15) * 8 };
        Memory::Memcpy(AddNode(0, 512).Origin, Origin, sizeof(Origin));
    }
}

static void SetValue(FOpenVDBNode& Leaf, int32 Voxel, float Value)
{
    Memory::Memcpy(Leaf.Values.Data() + Voxel * 4, &Value, sizeof(Value));
}

// A node's box and statistics of a float grid through PNanoVDB: the least and greatest of its active values, their mean and deviation
static bool HasBoxAndStats(pnanovdb_buf_t Buffer, pnanovdb_coord_t Min, pnanovdb_coord_t Max, const pnanovdb_address_t (&Stats)[4], const int32 (&ExpectedBox)[6], const double (&Expected)[4], const CHAR_T* Node)
{
    const int32 Box[6] = { Min.x, Min.y, Min.z, Max.x, Max.y, Max.z };
    bool bSame = Memory::Memcmp(Box, ExpectedBox, sizeof(Box)) == 0;
    for (int32 Index = 0; Index < 4; ++Index)
    {
        const float Value = pnanovdb_read_float(Buffer, Stats[Index]);
        bSame = bSame && std::fabs(Value - Expected[Index]) <= 1.0e-6 * (1.0 + std::fabs(Expected[Index]));
    }

    if (!bSame)
    {
        LOG_ERROR("%s: box (%d, %d, %d) to (%d, %d, %d), from %f to %f, mean %f, deviation %f", Node, Box[0], Box[1], Box[2], Box[3], Box[4], Box[5], pnanovdb_read_float(Buffer, Stats[0]),
                  pnanovdb_read_float(Buffer, Stats[1]), pnanovdb_read_float(Buffer, Stats[2]), pnanovdb_read_float(Buffer, Stats[3]));
    }

    return bSame;
}

bool NanoVDB_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("NanoVDBTests.Scratch"));
    File::DeleteDirectoryTree(Root);
    File::CreateDirectoryTree(Root);

    TEST_SECTION(TEXT("Every grid NanoVDB holds read back through PNanoVDB: every voxel of a box and its active state, tiles at the root and inner levels, the map, and the tree's voxel count, from Python's files and Blender's smoke caches"));
    {
        int32 Grids = 0;
        for (const CHAR_T* Fixture : { TEXT("grids"), TEXT("trees"), TEXT("fluid_zip_16"), TEXT("fluid_blosc_32"), TEXT("fluid_none_32") })
        {
            FString Difference;
            TEST_EXPECT(MatchesFixture(Fixture, FNanoVDBOptions(), Grids, Difference));
            if (!Difference.IsEmpty())
            {
                LOG_ERROR("%s", *Difference);
            }
        }

        TEST_EXPECT(Grids == 36);
    }

    TEST_SECTION(TEXT("Quantized floats within their error bounds through PNanoVDB: Fp4, Fp8 and Fp16 within half a step of each leaf's range, FpN within its tolerance, tiles exact"));
    {
        for (ENanoVDBPrecision Precision : { ENanoVDBPrecision::Fp4, ENanoVDBPrecision::Fp8, ENanoVDBPrecision::Fp16, ENanoVDBPrecision::FpN })
        {
            FNanoVDBOptions Options;
            Options.Precision = Precision;
            Options.Tolerance = Precision == ENanoVDBPrecision::FpN ? 0.001f : -1.0f;
            int32 Grids = 0;
            for (const CHAR_T* Fixture : { TEXT("grids"), TEXT("fluid_zip_16"), TEXT("fluid_blosc_32") })
            {
                FString Difference;
                TEST_EXPECT(MatchesFixture(Fixture, Options, Grids, Difference));
                if (!Difference.IsEmpty())
                {
                    LOG_ERROR("%s", *Difference);
                }
            }

            TEST_EXPECT(Grids == 14);
        }
    }

    TEST_SECTION(TEXT("Infinite, missing and huge values in quantized leaves take the ends of the range of the leaf's others, which keep their precision, with a warning; a leaf of nothing else is zeros; floats keep them as they are"));
    {
        // A leaf of values from 0 to 1 but for five, and a leaf of infinities
        const float  Infinity = std::numeric_limits<float>::infinity();
        const struct
        {
            int32 Voxel;
            float Value;
            float Expected;
        } Odd[] = { { 3, Infinity, 1.0f }, { 70, -Infinity, 0.0f }, { 200, std::numeric_limits<float>::quiet_NaN(), 0.0f }, { 300, 3.0e38f, 1.0f }, { 511, -3.0e38f, 0.0f } };
        FOpenVDBTree Tree;
        MakeLeafTree(2, Tree);
        TArray<float> Expected;
        for (int32 Voxel = 0; Voxel < 512; ++Voxel)
        {
            Expected.Add(static_cast<float>(Voxel % 11) / 10.0f);
            SetValue(Tree.Nodes[2], Voxel, Expected.Last());
            SetValue(Tree.Nodes[3], Voxel, Infinity);
        }

        for (const auto& Case : Odd)
        {
            SetValue(Tree.Nodes[2], Case.Voxel, Case.Value);
            Expected[Case.Voxel] = Case.Expected;
        }

        const struct
        {
            ENanoVDBPrecision Precision;
            float             Bound;
        } Cases[] = { { ENanoVDBPrecision::Fp4, 0.5001f / 15.0f }, { ENanoVDBPrecision::Fp8, 0.5001f / 255.0f }, { ENanoVDBPrecision::Fp16, 0.51f / 65535.0f }, { ENanoVDBPrecision::FpN, 0.01001f } };
        for (const auto& Case : Cases)
        {
            FNanoVDBOptions Options;
            Options.Precision = Case.Precision;
            Options.Tolerance = 0.01f;
            TArray64<uint8> Grid;
            TArray<FString> Warnings;
            FString         Error;
            TEST_EXPECT(NanoVDB::WriteGrid(TEXT("odd"), TEXT("fog volume"), FOpenVDBTransform(), Tree, Options, Grid, Error, &Warnings));
            TEST_EXPECT(Warnings.Size() == 1 && Warnings[0].Contains(TEXT("'odd' has 517 infinite or missing values")));

            pnanovdb_buf_t          Buffer = pnanovdb_make_buf(reinterpret_cast<uint32_t*>(Grid.Data()), static_cast<uint64_t>(Grid.Size()) / 4);
            pnanovdb_grid_handle_t  Handle = { pnanovdb_address_null() };
            pnanovdb_readaccessor_t Accessor;
            pnanovdb_readaccessor_init(&Accessor, pnanovdb_tree_get_root(Buffer, pnanovdb_grid_get_tree(Buffer, Handle)));
            const uint32 Type = NanoVDB::GetGridType(TEXT("float"), Options);
            const auto   Read = [&](int32 X, int32 Y, int32 Z)
            {
                pnanovdb_coord_t         Ijk     = { X, Y, Z };
                pnanovdb_uint32_t        Level   = 0;
                const pnanovdb_address_t Address = pnanovdb_readaccessor_get_value_address_and_level(Type, Buffer, &Accessor, &Ijk, &Level);
                return Type == NanoVDB::TypeFp4 ? pnanovdb_leaf_fp4_read_float(Buffer, Address, &Ijk) : Type == NanoVDB::TypeFp8 ? pnanovdb_leaf_fp8_read_float(Buffer, Address, &Ijk) :
                       Type == NanoVDB::TypeFp16 ? pnanovdb_leaf_fp16_read_float(Buffer, Address, &Ijk) : pnanovdb_leaf_fpn_read_float(Buffer, Address, &Ijk);
            };

            bool bWithin = true;
            bool bZeros  = true;
            for (int32 Voxel = 0; Voxel < 512; ++Voxel)
            {
                const float Value = Read(Voxel >> 6, (Voxel >> 3) & 7, Voxel & 7);
                bWithin = bWithin && !Math::IsNaN(Value) && std::fabs(Value - Expected[Voxel]) <= Case.Bound;
                bZeros  = bZeros && Read(Voxel >> 6, (Voxel >> 3) & 7, 8 + (Voxel & 7)) == 0.0f;
            }

            TEST_EXPECT(bWithin);
            TEST_EXPECT(bZeros);
        }

        FString         Error;
        TArray64<uint8> Grid;
        TArray<FString> Warnings;
        TEST_EXPECT(NanoVDB::WriteGrid(TEXT("odd"), TEXT("fog volume"), FOpenVDBTransform(), Tree, FNanoVDBOptions(), Grid, Error, &Warnings) && Warnings.IsEmpty());
        pnanovdb_buf_t          Buffer = pnanovdb_make_buf(reinterpret_cast<uint32_t*>(Grid.Data()), static_cast<uint64_t>(Grid.Size()) / 4);
        pnanovdb_grid_handle_t  Handle = { pnanovdb_address_null() };
        pnanovdb_readaccessor_t Accessor;
        pnanovdb_readaccessor_init(&Accessor, pnanovdb_tree_get_root(Buffer, pnanovdb_grid_get_tree(Buffer, Handle)));
        pnanovdb_coord_t Ijk = { 0, 0, 3 };
        TEST_EXPECT(pnanovdb_read_float(Buffer, pnanovdb_readaccessor_get_value_address(NanoVDB::TypeFloat, Buffer, &Accessor, &Ijk)) == Infinity);
    }

    TEST_SECTION(TEXT("Every node's box, least and greatest value, mean and deviation over its active voxels, tiles counting all they cover, and the grid's box in the world"));
    {
        // Three active voxels in the first leaf, two in the second, lower and higher than any other, and none in the third, a tile of 8 voxels
        // a side beside them, one of 128 at the far end and one of 4096 past it, at the root
        FOpenVDBTree Tree;
        MakeLeafTree(3, Tree);
        for (int32 Leaf = 2; Leaf < 5; ++Leaf)
        {
            Memory::Memzero(Tree.Nodes[Leaf].ValueMask.Data(), 64);
        }

        const auto Activate = [&Tree](int32 Node, int32 Index, float Value)
        {
            SetValue(Tree.Nodes[Node], Index, Value);
            Tree.Nodes[Node].ValueMask[Index >> 6] |= 1ull << (Index & 63);
        };

        Activate(2, 5, 4.0f);
        Activate(2, 73, 1.78125f);
        Activate(2, 500, -2.0f);
        Activate(3, 8, 7.0f);
        Activate(3, 9, -3.0f);
        Activate(1, 4095, 6.0f);
        Activate(0, 32767, -1.0f);
        FOpenVDBRootTile& Far      = Tree.Tiles.Emplace();
        const float       FarValue = 0.5f;
        Far.Origin[0] = 4096;
        Far.bActive   = true;
        Far.Value     = TArray<uint8>(reinterpret_cast<const uint8*>(&FarValue), sizeof(FarValue));

        FOpenVDBTransform Transform;
        Transform.Matrix[0]  = 0.5;
        Transform.Matrix[5]  = -2.0;
        Transform.Matrix[12] = 10.0;
        Transform.Matrix[13] = 20.0;
        Transform.Matrix[14] = 30.0;
        TArray64<uint8> Grid;
        FString         Error;
        TEST_EXPECT(NanoVDB::WriteGrid(TEXT("stats"), TEXT(""), Transform, Tree, FNanoVDBOptions(), Grid, Error));

        // What the values and their voxels come to
        const double Values[8]  = { 4.0, 1.78125, -2.0, 7.0, -3.0, 6.0, -1.0, 0.5 };
        const double Weights[8] = { 1.0, 1.0, 1.0, 1.0, 1.0, 512.0, 2097152.0, 68719476736.0 };
        const auto   GetStats   = [&](int32 First, int32 Num, double (&OutStats)[4])
        {
            double Sum   = 0.0;
            double Total = 0.0;
            OutStats[0] = Values[First];
            OutStats[1] = Values[First];
            for (int32 Index = First; Index < First + Num; ++Index)
            {
                OutStats[0] = Math::Min(OutStats[0], Values[Index]);
                OutStats[1] = Math::Max(OutStats[1], Values[Index]);
                Sum   += Values[Index] * Weights[Index];
                Total += Weights[Index];
            }

            double Squares = 0.0;
            OutStats[2] = Sum / Total;
            for (int32 Index = First; Index < First + Num; ++Index)
            {
                Squares += (Values[Index] - OutStats[2]) * (Values[Index] - OutStats[2]) * Weights[Index];
            }

            OutStats[3] = std::sqrt(Squares / Total);
        };

        double FirstStats[4];
        double SecondStats[4];
        double LowerStats[4];
        double UpperStats[4];
        double RootStats[4];
        GetStats(0, 3, FirstStats);
        GetStats(3, 2, SecondStats);
        GetStats(0, 6, LowerStats);
        GetStats(0, 7, UpperStats);
        GetStats(0, 8, RootStats);

        pnanovdb_buf_t          Buffer = pnanovdb_make_buf(reinterpret_cast<uint32_t*>(Grid.Data()), static_cast<uint64_t>(Grid.Size()) / 4);
        pnanovdb_grid_handle_t  Handle = { pnanovdb_address_null() };
        pnanovdb_readaccessor_t Accessor;
        pnanovdb_readaccessor_init(&Accessor, pnanovdb_tree_get_root(Buffer, pnanovdb_grid_get_tree(Buffer, Handle)));
        pnanovdb_coord_t Ijk = { 0, 0, 0 };
        pnanovdb_readaccessor_get_value_address(NanoVDB::TypeFloat, Buffer, &Accessor, &Ijk);
        const auto GetLeaf = [&](pnanovdb_leaf_handle_t Leaf, const int32 (&Box)[6], const double (&Stats)[4], const CHAR_T* Node)
        {
            const pnanovdb_address_t Addresses[4] = { pnanovdb_leaf_get_min_address(NanoVDB::TypeFloat, Buffer, Leaf), pnanovdb_leaf_get_max_address(NanoVDB::TypeFloat, Buffer, Leaf),
                                                      pnanovdb_leaf_get_ave_address(NanoVDB::TypeFloat, Buffer, Leaf), pnanovdb_leaf_get_stddev_address(NanoVDB::TypeFloat, Buffer, Leaf) };
            const pnanovdb_coord_t Min = pnanovdb_leaf_get_bbox_min(Buffer, Leaf);
            const uint8* const     Dif = Grid.Data() + static_cast<int64>(Leaf.address.byte_offset) + 12;
            return HasBoxAndStats(Buffer, Min, { Min.x + Dif[0], Min.y + Dif[1], Min.z + Dif[2] }, Addresses, Box, Stats, Node);
        };

        TEST_EXPECT(GetLeaf(Accessor.leaf, { 0, 0, 1, 7, 6, 5 }, FirstStats, TEXT("first leaf")));
        const pnanovdb_lower_handle_t Lower = Accessor.lower;
        const pnanovdb_upper_handle_t Upper = Accessor.upper;
        const pnanovdb_root_handle_t  Top   = Accessor.root;
        Ijk = { 0, 0, 8 };
        pnanovdb_readaccessor_get_value_address(NanoVDB::TypeFloat, Buffer, &Accessor, &Ijk);
        TEST_EXPECT(GetLeaf(Accessor.leaf, { 0, 1, 8, 0, 1, 9 }, SecondStats, TEXT("second leaf")));

        const pnanovdb_address_t LowerAddresses[4] = { pnanovdb_lower_get_min_address(NanoVDB::TypeFloat, Buffer, Lower), pnanovdb_lower_get_max_address(NanoVDB::TypeFloat, Buffer, Lower),
                                                       pnanovdb_lower_get_ave_address(NanoVDB::TypeFloat, Buffer, Lower), pnanovdb_lower_get_stddev_address(NanoVDB::TypeFloat, Buffer, Lower) };
        const pnanovdb_address_t UpperAddresses[4] = { pnanovdb_upper_get_min_address(NanoVDB::TypeFloat, Buffer, Upper), pnanovdb_upper_get_max_address(NanoVDB::TypeFloat, Buffer, Upper),
                                                       pnanovdb_upper_get_ave_address(NanoVDB::TypeFloat, Buffer, Upper), pnanovdb_upper_get_stddev_address(NanoVDB::TypeFloat, Buffer, Upper) };
        const pnanovdb_address_t RootAddresses[4]  = { pnanovdb_root_get_min_address(NanoVDB::TypeFloat, Buffer, Top), pnanovdb_root_get_max_address(NanoVDB::TypeFloat, Buffer, Top),
                                                       pnanovdb_root_get_ave_address(NanoVDB::TypeFloat, Buffer, Top), pnanovdb_root_get_stddev_address(NanoVDB::TypeFloat, Buffer, Top) };
        TEST_EXPECT(HasBoxAndStats(Buffer, pnanovdb_lower_get_bbox_min(Buffer, Lower), pnanovdb_lower_get_bbox_max(Buffer, Lower), LowerAddresses, { 0, 0, 1, 127, 127, 127 }, LowerStats, TEXT("lower node")));
        TEST_EXPECT(HasBoxAndStats(Buffer, pnanovdb_upper_get_bbox_min(Buffer, Upper), pnanovdb_upper_get_bbox_max(Buffer, Upper), UpperAddresses, { 0, 0, 1, 4095, 4095, 4095 }, UpperStats, TEXT("upper node")));
        TEST_EXPECT(HasBoxAndStats(Buffer, pnanovdb_root_get_bbox_min(Buffer, Top), pnanovdb_root_get_bbox_max(Buffer, Top), RootAddresses, { 0, 0, 0, 8191, 4095, 4095 }, RootStats, TEXT("root")));

        // In the world the box ends past its last voxel, and y runs backwards
        const double World[6] = { 10.0, -8172.0, 30.0, 4106.0, 20.0, 4126.0 };
        for (int32 Index = 0; Index < 6; ++Index)
        {
            TEST_EXPECT(pnanovdb_grid_get_world_bbox(Buffer, Handle, static_cast<uint32>(Index)) == World[Index]);
        }

        // A quantized leaf's statistics are steps of its range from -2 to 4 above its least value, the deviation's from 0
        FNanoVDBOptions Quantized;
        Quantized.Precision = ENanoVDBPrecision::Fp8;
        TEST_EXPECT(NanoVDB::WriteGrid(TEXT("stats"), TEXT(""), Transform, Tree, Quantized, Grid, Error));
        Buffer = pnanovdb_make_buf(reinterpret_cast<uint32_t*>(Grid.Data()), static_cast<uint64_t>(Grid.Size()) / 4);
        pnanovdb_readaccessor_init(&Accessor, pnanovdb_tree_get_root(Buffer, pnanovdb_grid_get_tree(Buffer, Handle)));
        Ijk = { 0, 0, 0 };
        pnanovdb_readaccessor_get_value_address(NanoVDB::TypeFp8, Buffer, &Accessor, &Ijk);
        uint16 Steps[4] = {};
        Memory::Memcpy(Steps, Grid.Data() + static_cast<int64>(Accessor.leaf.address.byte_offset) + 88, sizeof(Steps));
        TEST_EXPECT(Steps[0] == 0 && Steps[1] == 255 && Steps[2] == 139 && Steps[3] == 105);
    }

    TEST_SECTION(TEXT("Names in the grid's 256 bytes: one of 255 whole, one longer cut before the character that doesn't fit, with a warning"));
    {
        FOpenVDBTree Tree;
        MakeLeafTree(1, Tree);
        FString Whole;
        for (int32 Index = 0; Index < 254; ++Index)
        {
            Whole.Append(TEXT('a'));
        }

        TArray64<uint8> Grid;
        TArray<FString> Warnings;
        FString         Error;
        TEST_EXPECT(NanoVDB::WriteGrid(Whole + TEXT("b"), TEXT(""), FOpenVDBTransform(), Tree, FNanoVDBOptions(), Grid, Error, &Warnings) && Warnings.IsEmpty() && Grid[40 + 254] == 'b' && Grid[40 + 255] == 0);
        TEST_EXPECT(NanoVDB::WriteGrid(Whole + TEXT("\u00E9"), TEXT(""), FOpenVDBTransform(), Tree, FNanoVDBOptions(), Grid, Error, &Warnings) && Warnings.Size() == 1 && Warnings[0].Contains(TEXT("first 254 bytes")));
        TEST_EXPECT(Grid[40 + 253] == 'a' && Grid[40 + 254] == 0 && Grid[40 + 255] == 0);
    }

    // It needs 5 GB of memory, so it runs only when asked for
    FString Large;
    if (FPlatformMisc::GetEnvironmentVariable(TEXT("DXR_NANOVDB_LARGE"), Large) && !Large.IsEmpty())
    {
        TEST_SECTION(TEXT("A grid of 1010000 leaves, larger than 2 GB: its last leaf's value, flags and box read back"));
        FOpenVDBTree Tree;
        MakeLeafTree(1010000, Tree);
        SetValue(Tree.Nodes.Last(), 511, 7.0f);
        TArray64<uint8> Grid;
        FString         Error;
        TEST_EXPECT(NanoVDB::WriteGrid(TEXT("large"), TEXT(""), FOpenVDBTransform(), Tree, FNanoVDBOptions(), Grid, Error) && Grid.Size() > (1ll << 31));

        const FOpenVDBNode&     Leaf   = Tree.Nodes.Last();
        pnanovdb_buf_t          Buffer = pnanovdb_make_buf(reinterpret_cast<uint32_t*>(Grid.Data()), static_cast<uint64_t>(Grid.Size()) / 4);
        pnanovdb_grid_handle_t  Handle = { pnanovdb_address_null() };
        pnanovdb_readaccessor_t Accessor;
        pnanovdb_readaccessor_init(&Accessor, pnanovdb_tree_get_root(Buffer, pnanovdb_grid_get_tree(Buffer, Handle)));
        pnanovdb_coord_t         Ijk     = { Leaf.Origin[0] + 7, Leaf.Origin[1] + 7, Leaf.Origin[2] + 7 };
        const pnanovdb_address_t Address = pnanovdb_readaccessor_get_value_address(NanoVDB::TypeFloat, Buffer, &Accessor, &Ijk);
        TEST_EXPECT(pnanovdb_read_float(Buffer, Address) == 7.0f && pnanovdb_readaccessor_is_active(NanoVDB::TypeFloat, Buffer, &Accessor, &Ijk) != 0);

        // The leaf ends the grid: its box's first corner, its three extents and its flags, saying it has a box
        const int64 LeafOffset = Grid.Size() - 2144;
        int32       First[3]   = {};
        Memory::Memcpy(First, Grid.Data() + LeafOffset, sizeof(First));
        TEST_EXPECT(First[0] == Leaf.Origin[0] && First[1] == Leaf.Origin[1] && First[2] == Leaf.Origin[2]);
        TEST_EXPECT(Grid[LeafOffset + 12] == 7 && Grid[LeafOffset + 13] == 7 && Grid[LeafOffset + 14] == 7 && Grid[LeafOffset + 15] == 2);
    }

    TEST_SECTION(TEXT("Through the factory: each grid's NanoVDB buffer in the volume asset, its name and version, the precision chosen recorded, and a bool grid's values where NanoVDB's struct keeps them"));
    {
        const FString Content = Root + TEXT("/Game/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(MakeSharedPtr<FVolumeAssetFactory>());

        FAssetImportOptions Options;
        Options.Settings = FJsonValue::MakeObject();
        Options.Settings.AddMember(TEXT("Precision"), FJsonValue(TEXT("FpN")));
        const FAssetImportResult Result = AssetImporter.ImportFile(GetVDBFixturePath(TEXT("grids.vdb")), TEXT("/Project/Volumes"), Options);
        TEST_EXPECT(Result.Error == EAssetImportError::None);

        FVolumeReader  Reader;
        FAssetMetadata Metadata;
        FString        Error;
        TEST_EXPECT(Reader.OpenAsset(Content + TEXT("/Volumes/grids.dxrasset"), Error) && Reader.GetGrids().Size() == 14);
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Volumes/grids.dxrasset"), Metadata, Error) && Metadata.Details.Find(TEXT("NanoVDB"))->GetStringOr(TEXT("")) == TEXT("32.9.0"));
        TEST_EXPECT(Metadata.ImportSettings.Find(TEXT("Precision")) && Metadata.ImportSettings.Find(TEXT("Precision"))->GetStringOr(TEXT("")) == TEXT("FpN"));
        for (int32 Index = 0; Index < Reader.GetGrids().Size(); ++Index)
        {
            TArray64<uint8> Grid;
            TEST_EXPECT(Reader.ReadGrid(Index, Grid, Error) && Grid.Size() > 736);
            if (Grid.Size() <= 736)
            {
                continue;
            }

            pnanovdb_buf_t         Buffer = pnanovdb_make_buf(reinterpret_cast<uint32_t*>(Grid.Data()), static_cast<uint64_t>(Grid.Size()) / 4);
            pnanovdb_grid_handle_t Handle = { pnanovdb_address_null() };
            FString Name;
            for (uint32 Character = 0; Character < 64; ++Character)
            {
                const uint8 Byte = Grid[40 + Character];
                if (Byte == 0)
                {
                    break;
                }

                Name.Append(static_cast<CHAR_T>(Byte));
            }

            const uint32 Type = pnanovdb_grid_get_grid_type(Buffer, Handle);
            TEST_EXPECT(Name == Reader.GetGrids()[Index].Name && pnanovdb_grid_get_grid_size(Buffer, Handle) == static_cast<uint64>(Grid.Size()));
            const FString& ValueType = Reader.GetGrids()[Index].ValueType;
            TEST_EXPECT(Type == (ValueType == TEXT("float") || ValueType == TEXT("double") ? NanoVDB::TypeFpN : NanoVDB::GetGridType(ValueType, FNanoVDBOptions())));

            // The flags grid's bools: its true voxels (0, 0, 0) and (8, 8, 8), its false one at (100, -100, 50), found down the nodes
            if (Reader.GetGrids()[Index].Name != TEXT("flags"))
            {
                continue;
            }

            const int32 Voxels[3][4] = { { 0, 0, 0, 1 }, { 8, 8, 8, 1 }, { 100, -100, 50, 0 } };
            for (const int32 (&Voxel)[4] : Voxels)
            {
                pnanovdb_coord_t           Ijk   = { Voxel[0], Voxel[1], Voxel[2] };
                pnanovdb_root_handle_t     Top   = pnanovdb_tree_get_root(Buffer, pnanovdb_grid_get_tree(Buffer, Handle));
                pnanovdb_root_tile_handle_t Tile = pnanovdb_root_find_tile(Type, Buffer, Top, &Ijk);
                pnanovdb_upper_handle_t    Upper = pnanovdb_root_get_child(Type, Buffer, Top, Tile);
                pnanovdb_lower_handle_t    Lower = pnanovdb_upper_get_child(Type, Buffer, Upper, pnanovdb_upper_coord_to_offset(&Ijk));
                pnanovdb_leaf_handle_t     Leaf  = pnanovdb_lower_get_child(Type, Buffer, Lower, pnanovdb_lower_coord_to_offset(&Ijk));
                const pnanovdb_uint32_t    Bit   = pnanovdb_leaf_coord_to_offset(&Ijk);
                const bool bActive = pnanovdb_leaf_get_value_mask(Buffer, Leaf, Bit) != 0;
                const bool bValue  = (Grid[static_cast<int32>(Leaf.address.byte_offset + 80 + (Bit >> 3))] >> (Bit & 7) & 1) != 0;
                TEST_EXPECT(bActive && bValue == (Voxel[3] != 0));
            }
        }
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
