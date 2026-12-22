#include "NanoVDBTests.h"

#include <AssetCore/AssetImporter.h>
#include <AssetCore/AssetMetadata.h>
#include <AssetCore/VolumeAsset.h>
#include <AssetCore/VolumeAssetFactory.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Math/Float.h>
#include <Core/Math/Math.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/Paths.h>
#include <FormatNanoVDB/NanoVDBWriter.h>
#include <FormatOpenVDB/OpenVDB.h>

#include "TestCommon/TestMacros.h"

#include <cmath>

#define PNANOVDB_C
#define PNANOVDB_ADDRESS_64
#include <PNanoVDB.h>

// NanoVDB grids written from Blender's OpenVDB files and read back through PNanoVDB.h, NanoVDB's own portable reader: every voxel of a box
// around each grid's leaves against the tree read, tiles at each level, the index-to-world map, the tree's counts, and the quantized
// encodings within their error bounds

static FString GetVDBFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/OpenVDB/") + Name;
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
// corner, its value and active state; a quantized grid within Bound of the source at the leaves and exactly at tiles
static bool MatchesTree(const TArray64<uint8>& Grid, const FOpenVDBTree& Tree, const FOpenVDBTransform& Transform, uint32 GridType, float Bound, FString& OutDifference)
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
            if (std::fabs(Got[Axis] - Expected) > 1.0e-4 * (1.0 + std::fabs(Expected)))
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
    int32       Corner[3] = { bLeaves ? Min[0] : -4, bLeaves ? Min[1] : -4, bLeaves ? Min[2] : -4 };
    for (const FOpenVDBNode& Node : Tree.Nodes)
    {
        if (Node.Level == 0)
        {
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                Corner[Axis] = Math::Min(Corner[Axis], Node.Origin[Axis]);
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
                if (GridType == NanoVDB::TypeFp4 || GridType == NanoVDB::TypeFp8 || GridType == NanoVDB::TypeFp16 || GridType == NanoVDB::TypeFpN)
                {
                    // The source as a float: a double narrowed, a half widened
                    float Exact = 0.0f;
                    if (Tree.ValueType == TEXT("double"))
                    {
                        double Wide = 0.0;
                        Memory::Memcpy(&Wide, Source, sizeof(Wide));
                        Exact = static_cast<float>(Wide);
                    }
                    else if (Tree.ValueType == TEXT("half"))
                    {
                        FFloat16 Half;
                        Memory::Memcpy(&Half.Encoded, Source, sizeof(uint16));
                        Exact = Half.GetFloat();
                    }
                    else
                    {
                        Memory::Memcpy(&Exact, Source, sizeof(Exact));
                    }
                    const float Value = Level == 0 ? (GridType == NanoVDB::TypeFp4 ? pnanovdb_leaf_fp4_read_float(Buffer, Address, &Ijk) : GridType == NanoVDB::TypeFp8 ? pnanovdb_leaf_fp8_read_float(Buffer, Address, &Ijk) :
                                                      GridType == NanoVDB::TypeFp16 ? pnanovdb_leaf_fp16_read_float(Buffer, Address, &Ijk) : pnanovdb_leaf_fpn_read_float(Buffer, Address, &Ijk))
                                                   : pnanovdb_read_float(Buffer, Address);
                    bSame = bSame && (Level == 0 ? std::fabs(Value - Exact) <= Bound : Value == Exact);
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

// Every grid of a fixture that NanoVDB holds, written at a precision and read back; quantized grids are checked within Bound of each value
static bool MatchesFixture(const FString& Fixture, const FNanoVDBOptions& Options, float Bound, int32& OutGrids, FString& OutDifference)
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
        if (!File.ReadGrid(Index, Transform, Tree, Error) || Transform.bFrustum || Tree.ValueType == TEXT("bool"))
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
            !MatchesTree(Grid, Tree, Transform, GridType, Bound, OutDifference))
        {
            OutDifference = FString::Printf(TEXT("%s grid '%s': %s%s"), *Fixture, *File.GetGrids()[Index].Name, *Error, *OutDifference);
            return false;
        }

        ++OutGrids;
    }

    return true;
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
            TEST_EXPECT(MatchesFixture(Fixture, FNanoVDBOptions(), 0.0f, Grids, Difference));
            if (!Difference.IsEmpty())
            {
                LOG_ERROR("%s", *Difference);
            }
        }

        TEST_EXPECT(Grids >= 25);
    }

    TEST_SECTION(TEXT("Quantized floats within their error bounds through PNanoVDB: Fp4, Fp8 and Fp16 within half a step of each leaf's range, FpN within its tolerance, tiles exact"));
    {
        // A step is the leaf's range over its codes, and every source value lies in [0, 2], the density's largest being 9.5
        const struct
        {
            ENanoVDBPrecision Precision;
            float             Bound;
        } Cases[] = { { ENanoVDBPrecision::Fp4, 10.0f / 15.0f * 0.5001f }, { ENanoVDBPrecision::Fp8, 10.0f / 255.0f * 0.5001f }, { ENanoVDBPrecision::Fp16, 10.0f / 65535.0f * 0.51f },
                      { ENanoVDBPrecision::FpN, 0.001f * 1.0001f } };
        for (const auto& Case : Cases)
        {
            FNanoVDBOptions Options;
            Options.Precision = Case.Precision;
            Options.Tolerance = Case.Precision == ENanoVDBPrecision::FpN ? 0.001f : -1.0f;
            int32 Grids = 0;
            for (const CHAR_T* Fixture : { TEXT("grids"), TEXT("fluid_zip_16"), TEXT("fluid_blosc_32") })
            {
                FString Difference;
                TEST_EXPECT(MatchesFixture(Fixture, Options, Case.Bound, Grids, Difference));
                if (!Difference.IsEmpty())
                {
                    LOG_ERROR("%s", *Difference);
                }
            }

            TEST_EXPECT(Grids >= 10);
        }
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
