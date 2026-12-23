#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Math/Math.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatOpenVDB/OpenVDB.h>

#include "TestCommon/TestFile.h"
#include "TestCommon/TestMacros.h"
#include "TestCommon/TestMath.h"

#include <cmath>
#include <cstring>
#include <limits>

// OpenVDB files read against Blender's OpenVDB 13 (write_openvdb_fixtures.py): the header, the file's metadata and each grid's descriptor
// and metadata as the format's walk in Python reads them and as OpenVDB itself does; and files built here, with metadata of every type and
// damaged ones

static FString GetOpenVDBFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/OpenVDB/") + Name;
}

static bool ReadVDBFixture(const FString& Filename, TArray<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
    return FileHandle && File::ReadFile(FileHandle.Get(), OutBytes);
}

static FString ToVDBHex(const TArray<uint8>& Bytes)
{
    static const CHAR_T Digits[] = TEXT("0123456789abcdef");
    FString Hex;
    for (uint8 Byte : Bytes)
    {
        Hex.Append(Digits[Byte >> 4]);
        Hex.Append(Digits[Byte & 0xF]);
    }

    return Hex;
}

template<typename ValueType>
static void AppendValue(TArray<uint8>& Bytes, ValueType Value)
{
    const int32 Start = Bytes.Size();
    Bytes.Resize(Start + static_cast<int32>(sizeof(ValueType)));
    Memory::Memcpy(Bytes.Data() + Start, &Value, sizeof(ValueType));
}

static void AppendVDBString(TArray<uint8>& Bytes, const char* Text)
{
    const uint32 Length = static_cast<uint32>(std::strlen(Text));
    AppendValue(Bytes, Length);
    for (uint32 Index = 0; Index < Length; ++Index)
    {
        Bytes.Add(static_cast<uint8>(Text[Index]));
    }
}

struct FTestMetadata
{
    const char*   Name;
    const char*   Type;
    TArray<uint8> Bytes;
};

static void AppendMetadata(TArray<uint8>& Bytes, const TArray<FTestMetadata>& Metadata)
{
    AppendValue(Bytes, static_cast<uint32>(Metadata.Size()));
    for (const FTestMetadata& Value : Metadata)
    {
        AppendVDBString(Bytes, Value.Name);
        AppendVDBString(Bytes, Value.Type);
        AppendValue(Bytes, static_cast<uint32>(Value.Bytes.Size()));
        Bytes.Append(Value.Bytes);
    }
}

struct FTestGrid
{
    const char*           UniqueName;
    const char*           Type;
    const char*           InstanceParent = "";
    TArray<FTestMetadata> Metadata;

    /** @brief The transform and topology, which the block offset follows; four bytes stand for them when it's empty */
    TArray<uint8>         Topology;
    uint32                Compression = OpenVDB::CompressBlosc | OpenVDB::CompressActiveMask;

    /** @brief The leaves' buffers; four bytes stand for them when it's empty */
    TArray<uint8>         Buffers;
};

// A file by OpenVDB's layout: the header, the file's metadata, and each grid's descriptor followed by its compression, its metadata and
// four bytes standing for its transform, topology and buffers, which are the block
static TArray<uint8> MakeVDB(const TArray<FTestMetadata>& FileMetadata, const TArray<FTestGrid>& Grids, uint32 Version = 225, uint8 bGridOffsets = 1)
{
    TArray<uint8> Bytes;
    AppendValue(Bytes, static_cast<int64>(0x56444220));
    AppendValue(Bytes, Version);
    AppendValue(Bytes, static_cast<uint32>(13));
    AppendValue(Bytes, static_cast<uint32>(0));
    Bytes.Add(bGridOffsets);
    for (const char* Character = "01234567-89ab-cdef-0123-456789abcdef"; *Character; ++Character)
    {
        Bytes.Add(static_cast<uint8>(*Character));
    }

    AppendMetadata(Bytes, FileMetadata);
    AppendValue(Bytes, static_cast<int32>(Grids.Size()));
    for (const FTestGrid& Grid : Grids)
    {
        AppendVDBString(Bytes, Grid.UniqueName);
        AppendVDBString(Bytes, Grid.Type);
        AppendVDBString(Bytes, Grid.InstanceParent);
        const int32 Offsets = Bytes.Size();
        Bytes.Resize(Offsets + 24);
        const int64 GridOffset = Bytes.Size();
        AppendValue(Bytes, Grid.Compression);
        AppendMetadata(Bytes, Grid.Metadata);
        if (Grid.Topology.IsEmpty())
        {
            AppendValue(Bytes, static_cast<uint32>(0xDEADBEEF));
        }

        Bytes.Append(Grid.Topology);
        const int64 BlockOffset = Bytes.Size();
        if (Grid.Buffers.IsEmpty())
        {
            AppendValue(Bytes, static_cast<uint32>(0xDEADBEEF));
        }

        Bytes.Append(Grid.Buffers);
        const int64 EndOffset = Bytes.Size();
        const int64 Written[3] = { GridOffset, *Grid.InstanceParent ? 0 : BlockOffset, EndOffset };
        Memory::Memcpy(Bytes.Data() + Offsets, Written, sizeof(Written));
    }

    return Bytes;
}

template<typename ValueType>
static TArray<uint8> ToBytes(std::initializer_list<ValueType> Values)
{
    TArray<uint8> Bytes;
    for (ValueType Value : Values)
    {
        AppendValue(Bytes, Value);
    }

    return Bytes;
}

// A metadata value against the walk's: its name, its type's name and its bytes
static bool MatchesWalk(const FOpenVDBMetadata& Metadata, const FJsonValue& Expected)
{
    return Metadata.Name == Expected.Find(TEXT("name"))->GetStringOr(TEXT("")) && Metadata.TypeName == Expected.Find(TEXT("type"))->GetStringOr(TEXT("")) &&
           ToVDBHex(Metadata.Bytes) == Expected.Find(TEXT("bytes"))->GetStringOr(TEXT(""));
}

static bool MatchesWalk(const TArray<FOpenVDBMetadata>& Metadata, const FJsonValue* Expected)
{
    bool bMatches = Expected && Expected->Num() == Metadata.Size();
    for (int32 Index = 0; bMatches && Index < Metadata.Size(); ++Index)
    {
        bMatches = MatchesWalk(Metadata[Index], (*Expected)[Index]);
    }

    return bMatches;
}

// A numeric metadata value against OpenVDB's reading of it, a number or a list of numbers
static bool MatchesOpenVDB(const FOpenVDBMetadata& Metadata, const FJsonValue& Expected)
{
    if (Metadata.Type == EOpenVDBMetadataType::String)
    {
        return OpenVDB::GetString(&Metadata, FString()) == Expected.GetStringOr(TEXT("\x01"));
    }

    TArray<double> Numbers;
    if (!OpenVDB::GetNumbers(Metadata, Numbers))
    {
        return false;
    }

    if (Expected.IsArray())
    {
        bool bMatches = Expected.Num() == Numbers.Size();
        for (int32 Index = 0; bMatches && Index < Numbers.Size(); ++Index)
        {
            bMatches = Expected[Index].GetDoubleOr(-1.0e300) == Numbers[Index];
        }

        return bMatches;
    }

    return Numbers.Size() == 1 && (Expected.IsBool() ? (Expected.GetBoolOr(false) ? 1.0 : 0.0) : Expected.GetDoubleOr(-1.0e300)) == Numbers[0];
}

// A transform of a map type with its fields, then a float tree's topology: one buffer, a background of 0, and a root tile at the origin,
// active, of value 5, or as many root tiles as Tiles says
static TArray<uint8> MakeTopology(const char* MapType, std::initializer_list<double> Fields, uint32 Tiles = 1)
{
    TArray<uint8> Bytes;
    AppendVDBString(Bytes, MapType);
    for (double Field : Fields)
    {
        AppendValue(Bytes, Field);
    }

    AppendValue(Bytes, static_cast<int32>(1));
    AppendValue(Bytes, 0.0f);
    AppendValue(Bytes, Tiles);
    AppendValue(Bytes, static_cast<uint32>(0));
    for (uint32 Tile = 0; Tile < Math::Min(Tiles, 1u); ++Tile)
    {
        AppendValue(Bytes, static_cast<int32>(0));
        AppendValue(Bytes, static_cast<int32>(0));
        AppendValue(Bytes, static_cast<int32>(0));
        AppendValue(Bytes, 5.0f);
        Bytes.Add(1);
    }

    return Bytes;
}

// An uncompressed tree of one 4096-voxel internal node whose first value is an active 128-voxel tile, the only value the active mask keeps,
// stored as a half or as a float
static TArray<uint8> MakeTileTopology(bool bHalf)
{
    TArray<uint8> Bytes;
    AppendVDBString(Bytes, "UniformScaleMap");
    for (int32 Field = 0; Field < 15; ++Field)
    {
        AppendValue(Bytes, 1.0);
    }

    AppendValue(Bytes, static_cast<int32>(1));
    AppendValue(Bytes, 0.0f);
    AppendValue(Bytes, static_cast<uint32>(0));
    AppendValue(Bytes, static_cast<uint32>(1));
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        AppendValue(Bytes, static_cast<int32>(0));
    }

    const int32 MaskBytes = 32768 / 8;
    const int32 Start     = Bytes.Size();
    Bytes.Resize(Start + 2 * MaskBytes);
    Memory::Memzero(Bytes.Data() + Start, 2 * MaskBytes);
    Bytes[Start + MaskBytes] = 1;
    Bytes.Add(0);
    if (bHalf)
    {
        AppendValue(Bytes, static_cast<uint16>(0x4000));
    }
    else
    {
        AppendValue(Bytes, 2.0f);
    }

    return Bytes;
}

// A tree of one leaf at the origin, under the root's one child and a node of each level, each the first child of the one above, with the
// leaf's value mask; the internal nodes have no active values, so under the active mask alone they store none
static TArray<uint8> MakeLeafTopology(const TArray<uint8>& Background, const TArray<uint8>& LeafMask)
{
    TArray<uint8> Bytes;
    AppendVDBString(Bytes, "UniformScaleMap");
    for (int32 Field = 0; Field < 15; ++Field)
    {
        AppendValue(Bytes, 1.0);
    }

    AppendValue(Bytes, static_cast<int32>(1));
    Bytes.Append(Background);
    AppendValue(Bytes, static_cast<uint32>(0));
    AppendValue(Bytes, static_cast<uint32>(1));
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        AppendValue(Bytes, static_cast<int32>(0));
    }

    for (int32 MaskBytes : { 32768 / 8, 4096 / 8 })
    {
        const int32 Start = Bytes.Size();
        Bytes.Resize(Start + 2 * MaskBytes);
        Memory::Memzero(Bytes.Data() + Start, 2 * MaskBytes);
        Bytes[Start] = 1;
        Bytes.Add(0);
    }

    Bytes.Append(LeafMask);
    return Bytes;
}

// A point data grid's tree of 32768 leaves without points, eight nodes of 4096 under one, and its buffers, whose leaves share a descriptor
// without attributes and store no voxel offsets, as many passes said to follow as Passes
static void MakeManyLeaves(uint16 Passes, TArray<uint8>& OutTopology, TArray<uint8>& OutBuffers)
{
    const auto AppendMasks = [&OutTopology](int32 MaskBytes, int32 Filled)
    {
        const int32 Start = OutTopology.Size();
        OutTopology.Resize(Start + 2 * MaskBytes);
        Memory::Memzero(OutTopology.Data() + Start, 2 * MaskBytes);
        Memory::Memset(OutTopology.Data() + Start, 0xFF, Filled);
        OutTopology.Add(0);
    };

    AppendVDBString(OutTopology, "UniformScaleMap");
    for (int32 Field = 0; Field < 15; ++Field)
    {
        AppendValue(OutTopology, 1.0);
    }

    AppendValue(OutTopology, static_cast<int32>(1));
    for (int32 Value : { 0, 0, 1, 0, 0, 0 })
    {
        AppendValue(OutTopology, Value);
    }

    static constexpr int32 NumLeaves = 32768;
    AppendMasks(32768 / 8, 1);
    for (int32 Node = 0; Node < NumLeaves / 4096; ++Node)
    {
        AppendMasks(4096 / 8, 4096 / 8);
        const int32 Start = OutTopology.Size();
        OutTopology.Resize(Start + 4096 * 64);
        Memory::Memzero(OutTopology.Data() + Start, 4096 * 64);
    }

    // The passes, a voxel buffer size for each leaf, a header saying every leaf shares the descriptor, the descriptor's counts of attributes,
    // groups and metadata, then each leaf's mask and the size of its offsets
    AppendValue(OutBuffers, Passes);
    const int32 Start = OutBuffers.Size();
    OutBuffers.Resize(Start + NumLeaves * 2 + 1 + 8 + 8 + 4 + NumLeaves * (64 + 2));
    Memory::Memzero(OutBuffers.Data() + Start, OutBuffers.Size() - Start);
    OutBuffers[Start + NumLeaves * 2] = 1;
}

// Where a transform takes an index point, as a row vector
static void TransformPoint(const FOpenVDBTransform& Transform, const double (&Point)[3], double (&OutWorld)[3])
{
    for (int32 Column = 0; Column < 3; ++Column)
    {
        OutWorld[Column] = Transform.Matrix[12 + Column];
        for (int32 Row = 0; Row < 3; ++Row)
        {
            OutWorld[Column] += Point[Row] * Transform.Matrix[Row * 4 + Column];
        }
    }
}

// Every grid of a fixture read with its transform and topology against OpenVDB's reading: where its transform takes the index points, its
// active voxels and bounds counted from the tree and from its stats metadata, and its leaf and non-leaf node counts
static bool MatchesTrees(const FString& Fixture, FString& OutDifference)
{
    FJsonValue   Expected;
    FOpenVDBFile File;
    FString      Error;
    if (!Json::LoadFromFile(GetOpenVDBFixturePath(Fixture + TEXT(".json")), Expected) || !File.Open(GetOpenVDBFixturePath(Fixture + TEXT(".vdb")), Error))
    {
        OutDifference = FString::Printf(TEXT("%s can't be read: %s"), *Fixture, *Error);
        return false;
    }

    const FJsonValue* Grids = Expected.Find(TEXT("openvdb"))->Find(TEXT("grids"));
    if (File.GetGrids().Size() != Grids->Num())
    {
        OutDifference = FString::Printf(TEXT("%s holds %d grids where OpenVDB reads %d"), *Fixture, File.GetGrids().Size(), Grids->Num());
        return false;
    }

    for (int32 Index = 0; Index < File.GetGrids().Size(); ++Index)
    {
        const FOpenVDBGridInfo& Grid = File.GetGrids()[Index];
        const FJsonValue*       Read = nullptr;
        for (int32 Candidate = 0; Candidate < Grids->Num(); ++Candidate)
        {
            const FString ValueType = (*Grids)[Candidate].Find(TEXT("value_type"))->GetStringOr(TEXT(""));
            if ((*Grids)[Candidate].Find(TEXT("name"))->GetStringOr(TEXT("")) == Grid.Name && Grid.GridType == FString(TEXT("Tree_")) + ValueType + TEXT("_5_4_3"))
            {
                Read = &(*Grids)[Candidate];
            }
        }

        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        if (!Read || !File.ReadGrid(Index, Transform, Tree, Error))
        {
            OutDifference = FString::Printf(TEXT("%s grid '%s' isn't read: %s"), *Fixture, *Grid.Name, *Error);
            return false;
        }

        // Blender's frustum: index bounds (0, 0, 0) to (10, 10, 10), a taper of 0.5 and a depth of 20, which OpenVDB gives no points for
        const bool bFrustum = Grid.Name == TEXT("frustum");
        if (bFrustum != Transform.bFrustum || (bFrustum && (Transform.Taper != 0.5 || Transform.Depth != 20.0 || Transform.FrustumBounds[3] != 10.0 || Transform.FrustumBounds[0] != 0.0)))
        {
            OutDifference = FString::Printf(TEXT("%s grid '%s''s %s isn't read as a frustum should be"), *Fixture, *Grid.Name, *Transform.MapType);
            return false;
        }

        const double Points[5][3] = { { 0, 0, 0 }, { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 }, { 3, -5, 7 } };
        const FJsonValue& World = *Read->Find(TEXT("world_points"));
        for (int32 Point = 0; Point < 5 && !bFrustum; ++Point)
        {
            double Placed[3];
            TransformPoint(Transform, Points[Point], Placed);
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                if (!TestMath::IsNear(Placed[Axis], World[Point][Axis].GetDoubleOr(1.0e300), 1.0e-12))
                {
                    OutDifference = FString::Printf(TEXT("%s grid '%s''s %s takes point %d to %f on axis %d"), *Fixture, *Grid.Name, *Transform.MapType, Point, Placed[Axis], Axis);
                    return false;
                }
            }
        }

        int64 Count = 0;
        int32 Min[3];
        int32 Max[3];
        OpenVDB::CountActiveVoxels(Tree, Count, Min, Max);
        const FJsonValue& Bounds = *Read->Find(TEXT("bbox"));
        bool bMatches = Count == Read->Find(TEXT("active_voxels"))->GetInt64Or(-1);
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            bMatches = bMatches && Min[Axis] == Bounds[0][Axis].GetInt64Or(0) && Max[Axis] == Bounds[1][Axis].GetInt64Or(0);
        }

        // OpenVDB's stats metadata records the same count, except on a grid that shares another's tree
        const FOpenVDBMetadata* Stats = OpenVDB::FindMetadata(Grid.Metadata, TEXT("file_voxel_count"));
        bMatches = bMatches && (!Stats || OpenVDB::GetInteger(Stats, -1) == Count) && (Stats || !Grid.InstanceParent.IsEmpty());

        int32 Leaves = 0;
        for (const FOpenVDBNode& Node : Tree.Nodes)
        {
            Leaves += Node.Level == 0 ? 1 : 0;
        }

        bMatches = bMatches && Leaves == Read->Find(TEXT("leaves"))->GetInt64Or(-1) && Tree.Nodes.Size() - Leaves + 1 == Read->Find(TEXT("non_leaves"))->GetInt64Or(-1);
        if (!bMatches)
        {
            OutDifference = FString::Printf(TEXT("%s grid '%s' counts %lld voxels in %d leaves and %d other nodes"), *Fixture, *Grid.Name, Count, Leaves, Tree.Nodes.Size() - Leaves);
            return false;
        }
    }

    return true;
}

// A value's components as doubles, as the fixture's JSON holds them
static TArray<double> GetComponents(const FOpenVDBTree& Tree, const uint8* Value)
{
    TArray<double> Components;
    const FString& Type = Tree.ValueType;
    const int32    Count = Type.StartsWith(TEXT("vec3")) ? 3 : 1;
    const int32    Size  = Tree.ValueSize / Count;
    for (int32 Index = 0; Value && Index < Count; ++Index)
    {
        const uint8* Component = Value + Index * Size;
        double       Number    = 0.0;
        if (Type == TEXT("float") || Type == TEXT("vec3s"))
        {
            float Single = 0.0f;
            Memory::Memcpy(&Single, Component, sizeof(Single));
            Number = Single;
        }
        else if (Type == TEXT("double") || Type == TEXT("vec3d"))
        {
            Memory::Memcpy(&Number, Component, sizeof(Number));
        }
        else if (Size == 8)
        {
            int64 Integer = 0;
            Memory::Memcpy(&Integer, Component, sizeof(Integer));
            Number = static_cast<double>(Integer);
        }
        else if (Size == 4)
        {
            int32 Integer = 0;
            Memory::Memcpy(&Integer, Component, sizeof(Integer));
            Number = Integer;
        }
        else
        {
            Number = Component[0];
        }

        Components.Add(Number);
    }

    return Components;
}

static bool MatchesJsonValue(const TArray<double>& Components, const FJsonValue& Expected)
{
    if (Expected.IsArray())
    {
        bool bMatches = Expected.Num() == Components.Size();
        for (int32 Index = 0; bMatches && Index < Components.Size(); ++Index)
        {
            bMatches = Expected[Index].GetDoubleOr(-1.0e300) == Components[Index];
        }

        return bMatches;
    }

    return Components.Size() == 1 && (Expected.IsBool() ? (Expected.GetBoolOr(false) ? 1.0 : 0.0) : Expected.GetDoubleOr(-1.0e300)) == Components[0];
}

// Every grid's values read against OpenVDB's: every value and active flag in the fixture's box by their CRC-32, and the values it samples
// on and off, each where OpenVDB found it
static bool MatchesValues(const FString& Fixture, FString& OutDifference)
{
    FJsonValue   Expected;
    FOpenVDBFile File;
    FString      Error;
    if (!Json::LoadFromFile(GetOpenVDBFixturePath(Fixture + TEXT(".json")), Expected) || !File.Open(GetOpenVDBFixturePath(Fixture + TEXT(".vdb")), Error))
    {
        OutDifference = FString::Printf(TEXT("%s can't be read: %s"), *Fixture, *Error);
        return false;
    }

    const FJsonValue* Grids = Expected.Find(TEXT("openvdb"))->Find(TEXT("grids"));
    if (File.GetGrids().Size() != Grids->Num())
    {
        OutDifference = FString::Printf(TEXT("%s holds %d grids where OpenVDB reads %d"), *Fixture, File.GetGrids().Size(), Grids->Num());
        return false;
    }

    for (int32 Index = 0; Index < File.GetGrids().Size(); ++Index)
    {
        const FOpenVDBGridInfo& Grid = File.GetGrids()[Index];
        const FJsonValue*       Read = nullptr;
        for (int32 Candidate = 0; Candidate < Grids->Num(); ++Candidate)
        {
            const FString ValueType = (*Grids)[Candidate].Find(TEXT("value_type"))->GetStringOr(TEXT(""));
            if ((*Grids)[Candidate].Find(TEXT("name"))->GetStringOr(TEXT("")) == Grid.Name && Grid.GridType == FString(TEXT("Tree_")) + ValueType + TEXT("_5_4_3"))
            {
                Read = &(*Grids)[Candidate];
            }
        }

        const FJsonValue* Values = Read ? Read->Find(TEXT("values")) : nullptr;
        if (!Values || Values->IsNull())
        {
            continue;
        }

        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        if (!File.ReadGrid(Index, Transform, Tree, Error) || !File.ReadValues(Index, Tree, Error))
        {
            OutDifference = FString::Printf(TEXT("%s grid '%s''s values can't be read: %s"), *Fixture, *Grid.Name, *Error);
            return false;
        }

        // The box's values and flags, x slowest and z fastest
        const FJsonValue& Box = *Values->Find(TEXT("box"));
        TArray<uint8>     Dense;
        TArray<uint8>     Flags;
        for (int32 X = 0; X < Box[1][0].GetInt64Or(0); ++X)
        {
            for (int32 Y = 0; Y < Box[1][1].GetInt64Or(0); ++Y)
            {
                for (int32 Z = 0; Z < Box[1][2].GetInt64Or(0); ++Z)
                {
                    const int32  Coord[3] = { static_cast<int32>(Box[0][0].GetInt64Or(0)) + X, static_cast<int32>(Box[0][1].GetInt64Or(0)) + Y, static_cast<int32>(Box[0][2].GetInt64Or(0)) + Z };
                    bool         bActive  = false;
                    const uint8* Value    = OpenVDB::GetValue(Tree, Coord, bActive);
                    if (!Value)
                    {
                        OutDifference = FString::Printf(TEXT("%s grid '%s' has no value at (%d, %d, %d)"), *Fixture, *Grid.Name, Coord[0], Coord[1], Coord[2]);
                        return false;
                    }

                    Dense.Append(Value, Tree.ValueSize);
                    Flags.Add(bActive ? 1 : 0);
                }
            }
        }

        const int64 CRC       = Values->Find(TEXT("crc"))->GetInt64Or(-1);
        const int64 ActiveCRC = Values->Find(TEXT("active_crc"))->GetInt64Or(-1);
        if (CRC32::Generate(Dense.Data(), static_cast<uint64>(Dense.Size())) != static_cast<uint32>(CRC) || CRC32::Generate(Flags.Data(), static_cast<uint64>(Flags.Size())) != static_cast<uint32>(ActiveCRC))
        {
            OutDifference = FString::Printf(TEXT("%s grid '%s''s values or active flags in its box differ from OpenVDB's"), *Fixture, *Grid.Name);
            return false;
        }

        for (const CHAR_T* List : { TEXT("on"), TEXT("off") })
        {
            const FJsonValue& Samples = *Values->Find(List);
            for (int32 Sample = 0; Sample < Samples.Num(); ++Sample)
            {
                const FJsonValue& Item     = Samples[Sample];
                const int32       Coord[3] = { static_cast<int32>(Item.Find(TEXT("coord"))->operator[](0).GetInt64Or(0)), static_cast<int32>(Item.Find(TEXT("coord"))->operator[](1).GetInt64Or(0)),
                                               static_cast<int32>(Item.Find(TEXT("coord"))->operator[](2).GetInt64Or(0)) };
                bool              bActive  = false;
                const uint8*      Value    = OpenVDB::GetValue(Tree, Coord, bActive);
                if (bActive != (FString(List) == TEXT("on")) || !MatchesJsonValue(GetComponents(Tree, Value), *Item.Find(TEXT("value"))))
                {
                    OutDifference = FString::Printf(TEXT("%s grid '%s''s value at (%d, %d, %d) differs from OpenVDB's"), *Fixture, *Grid.Name, Coord[0], Coord[1], Coord[2]);
                    return false;
                }
            }
        }
    }

    return true;
}

// A decoded value's components as doubles
static TArray<double> GetPointComponents(EOpenVDBPointValueType Type, int32 Components, const uint8* Value)
{
    TArray<double> Result;
    const int32    Size = OpenVDB::GetPointValueTypeSize(Type);
    for (int32 Index = 0; Index < Components; ++Index)
    {
        const uint8* Component = Value + Index * Size;
        double       Number    = 0.0;
        switch (Type)
        {
            case EOpenVDBPointValueType::Bool:
            case EOpenVDBPointValueType::UInt8:  Number = Component[0]; break;
            case EOpenVDBPointValueType::Int8:   Number = static_cast<int8>(Component[0]); break;
            case EOpenVDBPointValueType::Int16:  { int16 V; Memory::Memcpy(&V, Component, 2); Number = V; break; }
            case EOpenVDBPointValueType::Int32:  { int32 V; Memory::Memcpy(&V, Component, 4); Number = V; break; }
            case EOpenVDBPointValueType::UInt32: { uint32 V; Memory::Memcpy(&V, Component, 4); Number = V; break; }
            case EOpenVDBPointValueType::Int64:  { int64 V; Memory::Memcpy(&V, Component, 8); Number = static_cast<double>(V); break; }
            case EOpenVDBPointValueType::Float:  { float V; Memory::Memcpy(&V, Component, 4); Number = V; break; }
            case EOpenVDBPointValueType::Double: { double V; Memory::Memcpy(&V, Component, 8); Number = V; break; }
            default: break;
        }

        Result.Add(Number);
    }

    return Result;
}

// Every point of a file of points.vdb's grids against what write_points_fixture.py encoded, and each grid's leaves, voxels and voxel offsets
// against OpenVDB's reading: each point's voxel, world position through the grid's transform, attribute values decoded, strings, and groups.
// The grids are taken in the fixture's order by name, so OpenVDB's own writing of them, in its order beside a voxel grid, reads the same
static bool MatchesPoints(const FString& Filename, FString& OutDifference)
{
    FJsonValue   Expected;
    FOpenVDBFile File;
    FString      Error;
    if (!Json::LoadFromFile(GetOpenVDBFixturePath(TEXT("points.json")), Expected) || !File.Open(Filename, Error))
    {
        OutDifference = FString::Printf(TEXT("the point fixture can't be read: %s"), *Error);
        return false;
    }

    const FJsonValue& Points = *Expected.Find(TEXT("points"));
    const FJsonValue& Grids  = *Expected.Find(TEXT("openvdb"));
    TArray<FString>   Order;
    for (int32 Point = 0; Point < Points.Num(); ++Point)
    {
        Order.AddUnique(Points[Point].Find(TEXT("grid"))->GetStringOr(TEXT("")));
    }

    int32 Next = 0;
    for (const FString& Name : Order)
    {
        const int32 Index = File.GetGrids().FindWithPredicate([&Name](const FOpenVDBGridInfo& Grid) { return Grid.Name == Name; });
        if (Index < 0)
        {
            OutDifference = FString::Printf(TEXT("grid '%s' isn't in the file"), *Name);
            return false;
        }

        const FOpenVDBGridInfo& Grid = File.GetGrids()[Index];
        FOpenVDBTransform       Transform;
        FOpenVDBTree            Tree;
        FOpenVDBPoints          Read;
        if (!File.ReadGrid(Index, Transform, Tree, Error) || !File.ReadPoints(Index, Tree, Read, Error))
        {
            OutDifference = FString::Printf(TEXT("grid '%s' isn't read: %s"), *Grid.Name, *Error);
            return false;
        }

        // OpenVDB's leaves, active voxels and each active voxel's end offset
        const FJsonValue* Library = nullptr;
        for (int32 Candidate = 0; Candidate < Grids.Num(); ++Candidate)
        {
            Library = Grids[Candidate].Find(TEXT("name"))->GetStringOr(TEXT("")) == Grid.Name ? &Grids[Candidate] : Library;
        }

        int64 Voxels = 0;
        int32 Min[3];
        int32 Max[3];
        OpenVDB::CountActiveVoxels(Tree, Voxels, Min, Max);
        if (!Library || Read.Leaves.Size() != Library->Find(TEXT("leaves"))->GetInt64Or(-1) || Voxels != Library->Find(TEXT("active_voxels"))->GetInt64Or(-1))
        {
            OutDifference = FString::Printf(TEXT("grid '%s' has %d leaves and %lld voxels"), *Grid.Name, Read.Leaves.Size(), Voxels);
            return false;
        }

        const FJsonValue& Offsets = *Library->Find(TEXT("offsets"));
        for (int32 Offset = 0; Offset < Offsets.Num(); ++Offset)
        {
            const int32  Coord[3] = { static_cast<int32>(Offsets[Offset][0][0].GetInt64Or(0)), static_cast<int32>(Offsets[Offset][0][1].GetInt64Or(0)), static_cast<int32>(Offsets[Offset][0][2].GetInt64Or(0)) };
            bool         bActive  = false;
            const uint8* Value    = OpenVDB::GetValue(Tree, Coord, bActive);
            uint32       End      = 0;
            if (Value)
            {
                Memory::Memcpy(&End, Value, sizeof(End));
            }

            if (!Value || !bActive || End != static_cast<uint32>(Offsets[Offset][1].GetInt64Or(-1)))
            {
                OutDifference = FString::Printf(TEXT("grid '%s''s voxel (%d, %d, %d) ends its points at %u"), *Grid.Name, Coord[0], Coord[1], Coord[2], End);
                return false;
            }
        }

        for (const FOpenVDBPointLeaf& Leaf : Read.Leaves)
        {
            const FOpenVDBPointDescriptor& Descriptor = Read.Descriptors[Leaf.Descriptor];
            const FOpenVDBNode&            Node       = Tree.Nodes[Leaf.Node];
            TArray<TArray64<uint8>>        Decoded;
            for (int32 Attribute = 0; Attribute < Descriptor.Attributes.Size(); ++Attribute)
            {
                if (!OpenVDB::DecodePointArray(Descriptor.Attributes[Attribute], Leaf.Arrays[Attribute], Decoded.Emplace(), Error))
                {
                    OutDifference = FString::Printf(TEXT("grid '%s''s attribute doesn't decode: %s"), *Grid.Name, *Error);
                    return false;
                }
            }

            // The group arrays in attribute order, the nth holding the bits of groups n * 8 to n * 8 + 7
            TArray<int32> GroupArrays;
            for (int32 Attribute = 0; Attribute < Descriptor.Attributes.Size(); ++Attribute)
            {
                if (Descriptor.Attributes[Attribute].Codec == TEXT("grp"))
                {
                    GroupArrays.Add(Attribute);
                }
            }

            uint32 Begin = 0;
            for (int32 Voxel = 0; Voxel < 512; ++Voxel)
            {
                uint32 End = 0;
                Memory::Memcpy(&End, Node.Values.Data() + Voxel * 4, sizeof(End));
                for (uint32 Point = Begin; Point < End; ++Point, ++Next)
                {
                    const FJsonValue& Want    = Points[Next];
                    const int32       Ijk[3]  = { Node.Origin[0] + ((Voxel >> 6) & 7), Node.Origin[1] + ((Voxel >> 3) & 7), Node.Origin[2] + (Voxel & 7) };
                    bool              bSame   = Want.Find(TEXT("grid"))->GetStringOr(TEXT("")) == Grid.Name;
                    for (int32 Axis = 0; Axis < 3; ++Axis)
                    {
                        bSame = bSame && Ijk[Axis] == Want.Find(TEXT("voxel"))->operator[](Axis).GetInt64Or(-1);
                    }

                    // Every attribute the fixture encoded for the point is one its leaf has
                    for (const CHAR_T* Key : { TEXT("N"), TEXT("Cd"), TEXT("id"), TEXT("density"), TEXT("name"), TEXT("weights"), TEXT("temperature"), TEXT("age") })
                    {
                        bSame = bSame && (!Want.Find(Key) || Descriptor.Attributes.ContainsWithPredicate([Key](const FOpenVDBPointAttribute& Attribute) { return Attribute.Name == Key; }));
                    }

                    for (int32 Attribute = 0; bSame && Attribute < Descriptor.Attributes.Size(); ++Attribute)
                    {
                        const FOpenVDBPointAttribute& Desc = Descriptor.Attributes[Attribute];
                        EOpenVDBPointValueType        Type = EOpenVDBPointValueType::Unknown;
                        int32                         Components = 0;
                        OpenVDB::GetPointValueType(Desc, Type, Components);
                        const int32          Stride = static_cast<int32>(Leaf.Arrays[Attribute].StrideOrTotalSize);
                        const int32          Size   = OpenVDB::GetPointValueTypeSize(Type) * Components;
                        const TArray<double> Values = GetPointComponents(Type, Components * Stride, Decoded[Attribute].Data() + static_cast<int64>(Point) * Size * Stride);
                        if (Desc.Name == TEXT("P"))
                        {
                            const double Index3[3] = { Ijk[0] + Values[0], Ijk[1] + Values[1], Ijk[2] + Values[2] };
                            double       World[3];
                            OpenVDB::IndexToWorld(Transform, Index3, World);
                            for (int32 Axis = 0; Axis < 3; ++Axis)
                            {
                                bSame = bSame && TestMath::IsNearRelative(World[Axis], Want.Find(TEXT("world"))->operator[](Axis).GetDoubleOr(1.0e300), 1.0e-6);
                            }
                        }
                        else if (Desc.Codec == TEXT("str"))
                        {
                            const TMap<uint32, FString> Strings = OpenVDB::GetPointStrings(Descriptor);
                            const FString* const        String  = Strings.Find(static_cast<uint32>(Values[0]));
                            bSame = (String ? *String : FString()) == Want.Find(*Desc.Name)->GetStringOr(TEXT("?"));
                        }
                        else if (Desc.Codec != TEXT("grp"))
                        {
                            const FJsonValue* Field = Want.Find(*Desc.Name);
                            bSame = Field != nullptr && (Field->IsArray() ? Field->Num() == Values.Size() : Values.Size() == 1);
                            for (int32 Component = 0; bSame && Component < Values.Size(); ++Component)
                            {
                                bSame = TestMath::IsNearRelative(Values[Component], (Field->IsArray() ? (*Field)[Component] : *Field).GetDoubleOr(1.0e300), 1.0e-6);
                            }
                        }
                    }

                    // Each group's bit: the fixture lists a point's groups, or flags "inside" and "odd"
                    const FJsonValue* Listed = Want.Find(TEXT("groups"));
                    for (const FOpenVDBPointGroup& Group : Descriptor.Groups)
                    {
                        const int32 Array   = static_cast<int32>(Group.Offset / 8);
                        const bool  bMember = Array < GroupArrays.Size() && ((Decoded[GroupArrays[Array]][Point] >> (Group.Offset % 8)) & 1) != 0;
                        bool        bWanted = false;
                        if (Listed)
                        {
                            for (int32 Item = 0; Item < Listed->Num(); ++Item)
                            {
                                bWanted = bWanted || (*Listed)[Item].GetStringOr(TEXT("")) == Group.Name;
                            }
                        }
                        else
                        {
                            bWanted = Want.Find(*Group.Name) && Want.Find(*Group.Name)->GetBoolOr(false);
                        }

                        bSame = bSame && bMember == bWanted;
                    }

                    for (int32 Item = 0; Listed && Item < Listed->Num(); ++Item)
                    {
                        const FString GroupName = (*Listed)[Item].GetStringOr(TEXT(""));
                        bSame = bSame && Descriptor.Groups.ContainsWithPredicate([&GroupName](const FOpenVDBPointGroup& Group) { return Group.Name == GroupName; });
                    }

                    if (!bSame)
                    {
                        OutDifference = FString::Printf(TEXT("grid '%s''s point %u of the leaf at (%d, %d, %d), fixture point %d, isn't what was encoded"), *Grid.Name, Point, Node.Origin[0], Node.Origin[1], Node.Origin[2], Next);
                        return false;
                    }
                }

                Begin = End;
            }
        }
    }

    if (Next != Points.Num())
    {
        OutDifference = FString::Printf(TEXT("%d points read of the %d encoded"), Next, Points.Num());
        return false;
    }

    return true;
}

bool OpenVDB_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("OpenVDBTests.Scratch"));
    File::DeleteDirectoryTree(Root);

    TEST_SECTION(TEXT("Blender's OpenVDB file: the header, the file's metadata and every grid's descriptor and metadata as the format's walk and OpenVDB read them"));
    {
        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(GetOpenVDBFixturePath(TEXT("grids.json")), Expected) && Expected.Find(TEXT("walk")) && Expected.Find(TEXT("openvdb")));
        const FJsonValue& Walk     = *Expected.Find(TEXT("walk"));
        const FJsonValue& Library  = *Expected.Find(TEXT("openvdb"));

        FOpenVDBFile File;
        FString      Error;
        TEST_EXPECT(File.Open(GetOpenVDBFixturePath(TEXT("grids.vdb")), Error));
        TEST_EXPECT(File.GetFileVersion() == static_cast<uint32>(Walk.Find(TEXT("file_version"))->GetInt64Or(0)) && File.GetFileVersion() == 225);
        TEST_EXPECT(File.GetLibraryMajorVersion() == 13 && File.GetLibraryMinorVersion() == 0 && File.GetUuid() == Walk.Find(TEXT("uuid"))->GetStringOr(TEXT("")));
        TEST_EXPECT(File.GetSize() == static_cast<uint64>(Walk.Find(TEXT("size"))->GetInt64Or(0)));

        // The file's metadata, each value as written and as OpenVDB gives it
        TEST_EXPECT(MatchesWalk(File.GetMetadata(), Walk.Find(TEXT("metadata"))));
        const FJsonValue* FileValues = Library.Find(TEXT("metadata"));
        for (const FOpenVDBMetadata& Value : File.GetMetadata())
        {
            const FJsonValue* Read = FileValues ? FileValues->Find(*Value.Name) : nullptr;
            TEST_EXPECT(Read && MatchesOpenVDB(Value, *Read));
        }

        // Each grid's descriptor and metadata as written, two grids named "dup" told apart by their unique names
        const FJsonValue* WalkGrids = Walk.Find(TEXT("grids"));
        TEST_CHECK(WalkGrids && WalkGrids->Num() == File.GetGrids().Size() && File.GetGrids().Size() == 14);
        for (int32 Index = 0; WalkGrids && Index < WalkGrids->Num() && Index < File.GetGrids().Size(); ++Index)
        {
            const FOpenVDBGridInfo& Grid = File.GetGrids()[Index];
            const FJsonValue&       Walked = (*WalkGrids)[Index];
            const FString           Type = Walked.Find(TEXT("type"))->GetStringOr(TEXT(""));
            TEST_EXPECT(Grid.UniqueName == Walked.Find(TEXT("unique_name"))->GetStringOr(TEXT("")) && Grid.InstanceParent == Walked.Find(TEXT("instance_parent"))->GetStringOr(TEXT("")));
            TEST_EXPECT(Grid.GridType + (Grid.bSaveFloatAsHalf ? TEXT("_HalfFloat") : TEXT("")) == Type && Grid.Compression == static_cast<uint32>(Walked.Find(TEXT("compression"))->GetInt64Or(-1)));
            TEST_EXPECT(Grid.GridOffset == Walked.Find(TEXT("grid_offset"))->GetInt64Or(-1) && Grid.BlockOffset == Walked.Find(TEXT("block_offset"))->GetInt64Or(-1) &&
                        Grid.EndOffset == Walked.Find(TEXT("end_offset"))->GetInt64Or(-1));
            TEST_EXPECT(MatchesWalk(Grid.Metadata, Walked.Find(TEXT("metadata"))) && Grid.TransformOffset > static_cast<uint64>(Grid.GridOffset));
        }

        // Against OpenVDB: each grid's name, the grid it shares a tree with, its half-float flag, its metadata, and the voxel count and
        // bounds its stats metadata records, the empty grid's bounds inverted
        const FJsonValue* LibraryGrids = Library.Find(TEXT("grids"));
        for (const FOpenVDBGridInfo& Grid : File.GetGrids())
        {
            const FJsonValue* Read = nullptr;
            for (int32 Index = 0; LibraryGrids && Index < LibraryGrids->Num(); ++Index)
            {
                const FJsonValue& Candidate = (*LibraryGrids)[Index];
                const FString     ValueType = Candidate.Find(TEXT("value_type"))->GetStringOr(TEXT(""));
                if (Candidate.Find(TEXT("name"))->GetStringOr(TEXT("")) == Grid.Name && Grid.GridType == FString(TEXT("Tree_")) + ValueType + TEXT("_5_4_3"))
                {
                    Read = &Candidate;
                }
            }

            TEST_EXPECT(Read != nullptr);
            if (!Read)
            {
                continue;
            }

            const FJsonValue* Shares = Read->Find(TEXT("shares_with"));
            TEST_EXPECT(Grid.bSaveFloatAsHalf == Read->Find(TEXT("half"))->GetBoolOr(false) && (Grid.InstanceParent.IsEmpty() || (Shares->Num() == 1 && (*Shares)[0].GetStringOr(TEXT("")) == Grid.InstanceParent)));
            const FJsonValue* Values = Read->Find(TEXT("metadata"));
            for (const FOpenVDBMetadata& Value : Grid.Metadata)
            {
                const FJsonValue* ReadValue = Values->Find(*Value.Name);
                TEST_EXPECT(Value.Type == EOpenVDBMetadataType::Unknown || (ReadValue && MatchesOpenVDB(Value, *ReadValue)));
            }

            if (!Grid.InstanceParent.IsEmpty())
            {
                TEST_EXPECT(!OpenVDB::FindMetadata(Grid.Metadata, TEXT("file_voxel_count")));
                continue;
            }

            TArray<double> Min;
            TArray<double> Max;
            const FJsonValue& Bounds = *Read->Find(TEXT("bbox"));
            TEST_EXPECT(OpenVDB::GetInteger(OpenVDB::FindMetadata(Grid.Metadata, TEXT("file_voxel_count")), -1) == Read->Find(TEXT("active_voxels"))->GetInt64Or(-2));
            TEST_EXPECT(OpenVDB::GetNumbers(*OpenVDB::FindMetadata(Grid.Metadata, TEXT("file_bbox_min")), Min) && OpenVDB::GetNumbers(*OpenVDB::FindMetadata(Grid.Metadata, TEXT("file_bbox_max")), Max));
            for (int32 Axis = 0; Axis < 3 && Min.Size() == 3 && Max.Size() == 3; ++Axis)
            {
                TEST_EXPECT(Min[Axis] == Bounds[0][Axis].GetDoubleOr(0.5) && Max[Axis] == Bounds[1][Axis].GetDoubleOr(0.5));
            }
        }

        TEST_EXPECT(File.GetGrids()[10].Name == TEXT("dup") && File.GetGrids()[11].Name == TEXT("dup") && File.GetGrids()[10].UniqueName != File.GetGrids()[11].UniqueName);
        TEST_EXPECT(OpenVDB::GetString(OpenVDB::FindMetadata(File.GetGrids()[8].Metadata, TEXT("class")), FString()) == TEXT("staggered"));
        TEST_EXPECT(OpenVDB::GetString(OpenVDB::FindMetadata(File.GetGrids()[1].Metadata, TEXT("vector_type")), FString()) == TEXT("contravariant relative"));
        TEST_EXPECT(OpenVDB::GetString(OpenVDB::FindMetadata(File.GetGrids()[0].Metadata, TEXT("class")), FString()) == TEXT("fog volume"));
    }

    TEST_SECTION(TEXT("Every grid's transform and topology against OpenVDB: where each map takes index points, the voxels and bounds counted from the tree, tiles at the root and internal levels among them, and its node counts"));
    {
        FString Difference;
        TEST_EXPECT(MatchesTrees(TEXT("grids"), Difference));
        if (!Difference.IsEmpty())
        {
            LOG_ERROR("%s", *Difference);
        }

        Difference.Clear();
        TEST_EXPECT(MatchesTrees(TEXT("trees"), Difference));
        if (!Difference.IsEmpty())
        {
            LOG_ERROR("%s", *Difference);
        }

        // The tiles grid's 4096-voxel root tile and 128-voxel internal tile, and the sphere's level set with its background of the half width
        FOpenVDBFile      File;
        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        FString           Error;
        TEST_EXPECT(File.Open(GetOpenVDBFixturePath(TEXT("trees.vdb")), Error));
        const int32 Tiles  = File.GetGrids().FindWithPredicate([](const FOpenVDBGridInfo& Grid) { return Grid.Name == TEXT("tiles"); });
        const int32 Sphere = File.GetGrids().FindWithPredicate([](const FOpenVDBGridInfo& Grid) { return Grid.Name == TEXT("sphere"); });
        TEST_EXPECT(Tiles >= 0 && File.ReadGrid(Tiles, Transform, Tree, Error) && Tree.Tiles.Size() == 1 && Tree.Tiles[0].bActive && Tree.Tiles[0].Origin[0] == 4096);
        TEST_EXPECT(Tree.ValueType == TEXT("float") && Tree.ValueSize == 4 && Tree.Log2Dims == TArray<int32>({ 5, 4, 3 }) && OpenVDB::GetTotalLog2Dim(Tree, 2) == 12);
        TEST_EXPECT(Sphere >= 0 && File.ReadGrid(Sphere, Transform, Tree, Error) && Tree.Background.Size() == 4 && Transform.MapType == TEXT("UniformScaleMap"));
        float Background = 0.0f;
        Memory::Memcpy(&Background, Tree.Background.Data(), sizeof(Background));
        TEST_EXPECT(Background == 1.5f && Transform.Matrix[0] == 0.5 && Transform.Matrix[15] == 1.0);
    }

    TEST_SECTION(TEXT("Every grid's values against OpenVDB's: every value and active flag in a box and its samples, in Blosc with byte shuffle, Blender's smoke cache in zlib with half floats, raw under the active mask, Blosc without it, and uncompressed"));
    {
        // Python's files have tiles, a level set whose mask compression stores inactive values, halves, bools and vectors; the smoke caches
        // each compression and precision Blender's fluid cache offers
        for (const CHAR_T* Fixture : { TEXT("grids"), TEXT("trees"), TEXT("fluid_zip_16"), TEXT("fluid_blosc_32"), TEXT("fluid_none_32") })
        {
            FString Difference;
            TEST_EXPECT(MatchesTrees(Fixture, Difference) && MatchesValues(Fixture, Difference));
            if (!Difference.IsEmpty())
            {
                LOG_ERROR("%s", *Difference);
            }
        }
    }

    TEST_SECTION(TEXT("Read through windows of a few bytes, as a grid larger than a window is, every grid's topology and values still match OpenVDB's and every point grid reads the same"));
    {
        TArray<FOpenVDBPoints> WholeWindows;
        FOpenVDBFile           Points;
        FOpenVDBTransform      Transform;
        FOpenVDBTree           Tree;
        FString                Error;
        TEST_EXPECT(Points.Open(GetOpenVDBFixturePath(TEXT("points.vdb")), Error));
        for (int32 Index = 0; Index < Points.GetGrids().Size(); ++Index)
        {
            TEST_EXPECT(Points.ReadGrid(Index, Transform, Tree, Error) && Points.ReadPoints(Index, Tree, WholeWindows.Emplace(), Error));
        }

        OpenVDB::SetReadWindowSize(61);
        for (const CHAR_T* Fixture : { TEXT("grids"), TEXT("trees"), TEXT("fluid_zip_16"), TEXT("fluid_blosc_32"), TEXT("fluid_none_32") })
        {
            FString Difference;
            TEST_EXPECT(MatchesTrees(Fixture, Difference) && MatchesValues(Fixture, Difference));
            if (!Difference.IsEmpty())
            {
                LOG_ERROR("%s", *Difference);
            }
        }

        for (int32 Index = 0; Index < Points.GetGrids().Size() && Index < WholeWindows.Size(); ++Index)
        {
            FOpenVDBPoints Small;
            TEST_EXPECT(Points.ReadGrid(Index, Transform, Tree, Error) && Points.ReadPoints(Index, Tree, Small, Error) && Small.Leaves.Size() == WholeWindows[Index].Leaves.Size());
            for (int32 Leaf = 0; Leaf < Small.Leaves.Size() && Leaf < WholeWindows[Index].Leaves.Size(); ++Leaf)
            {
                const TArray<FOpenVDBPointArray>& Arrays   = Small.Leaves[Leaf].Arrays;
                const TArray<FOpenVDBPointArray>& Expected = WholeWindows[Index].Leaves[Leaf].Arrays;
                TEST_EXPECT(Arrays.Size() == Expected.Size());
                for (int32 Array = 0; Array < Arrays.Size() && Array < Expected.Size(); ++Array)
                {
                    TEST_EXPECT(Arrays[Array].Storage == Expected[Array].Storage && Arrays[Array].Size == Expected[Array].Size);
                }
            }
        }

        OpenVDB::SetReadWindowSize(0);
        TEST_EXPECT(OpenVDB::GetReadWindowSize() == 16ull << 20);
    }

    TEST_SECTION(TEXT("A file written to a stream, without grid offsets: Blender's trees found by walking each grid's topology and buffers, at the same places with the same values"));
    {
        FOpenVDBFile  Seekable;
        FString       Error;
        TArray<uint8> Bytes;
        TEST_EXPECT(Seekable.Open(GetOpenVDBFixturePath(TEXT("trees.vdb")), Error));
        TFileRef<IPlatformFile> Source = FPlatformFile::OpenForRead(GetOpenVDBFixturePath(TEXT("trees.vdb")));
        TEST_EXPECT(Source && File::ReadFile(Source.Get(), Bytes));

        // A stream writes each descriptor with its offsets zeroed, its grid's data right after it, as the seekable file already places them
        Bytes[20] = 0;
        for (const FOpenVDBGridInfo& Grid : Seekable.GetGrids())
        {
            Memory::Memzero(Bytes.Data() + Grid.GridOffset - 24, 24);
        }

        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/stream.vdb"), Bytes));

        // Versions 222 to 224 lay grids out as 225 does, the multipass buffers of 224 being for point grids alone, so the same bytes read the
        // same as a file of each
        for (uint32 Version : { 222u, 223u, 224u })
        {
            TArray<uint8> Older = Bytes;
            Older[20] = 1;
            Memory::Memcpy(Older.Data() + 8, &Version, sizeof(Version));
            for (const FOpenVDBGridInfo& Grid : Seekable.GetGrids())
            {
                const int64 Offsets[3] = { Grid.GridOffset, Grid.BlockOffset, Grid.EndOffset };
                Memory::Memcpy(Older.Data() + Grid.GridOffset - 24, Offsets, sizeof(Offsets));
            }

            const FString Filename = Root + FString::Printf(TEXT("/version%u.vdb"), Version);
            FOpenVDBFile  File;
            FOpenVDBTransform Transform;
            FOpenVDBTree  Tree;
            TEST_EXPECT(TestFile::WriteBytes(Filename, Older) && File.Open(Filename, Error) && File.GetFileVersion() == Version && File.GetGrids().Size() == Seekable.GetGrids().Size());
            const int32 Sphere = File.GetGrids().FindWithPredicate([](const FOpenVDBGridInfo& Grid) { return Grid.Name == TEXT("sphere"); });
            TEST_EXPECT(Sphere >= 0 && File.ReadGrid(Sphere, Transform, Tree, Error));
            Error = TEXT("an error left from before");
            TEST_EXPECT(Sphere >= 0 && File.ReadValues(Sphere, Tree, Error) && Error.IsEmpty() && Tree.Nodes.Size() == 186);
        }
        FOpenVDBFile Stream;
        TEST_EXPECT(Stream.Open(Root + TEXT("/stream.vdb"), Error) && Stream.GetGrids().Size() == Seekable.GetGrids().Size());
        FOpenVDBFile Windowed;
        OpenVDB::SetReadWindowSize(61);
        TEST_EXPECT(Windowed.Open(Root + TEXT("/stream.vdb"), Error) && Windowed.GetGrids().Size() == Seekable.GetGrids().Size());
        OpenVDB::SetReadWindowSize(0);
        for (int32 Index = 0; Index < Stream.GetGrids().Size() && Index < Seekable.GetGrids().Size(); ++Index)
        {
            const FOpenVDBGridInfo& Walked   = Stream.GetGrids()[Index];
            const FOpenVDBGridInfo& Expected = Seekable.GetGrids()[Index];
            TEST_EXPECT(Walked.GridOffset == Expected.GridOffset && Walked.BlockOffset == Expected.BlockOffset && Walked.EndOffset == Expected.EndOffset);

            // Walked through windows of a few bytes, it ends in the same places
            TEST_EXPECT(Index < Windowed.GetGrids().Size() && Windowed.GetGrids()[Index].BlockOffset == Expected.BlockOffset && Windowed.GetGrids()[Index].EndOffset == Expected.EndOffset);

            FOpenVDBTransform Transform;
            FOpenVDBTree      WalkedTree;
            FOpenVDBTree      ExpectedTree;
            TEST_EXPECT(Stream.ReadGrid(Index, Transform, WalkedTree, Error) && Stream.ReadValues(Index, WalkedTree, Error));
            TEST_EXPECT(Seekable.ReadGrid(Index, Transform, ExpectedTree, Error) && Seekable.ReadValues(Index, ExpectedTree, Error));
            bool bSame = WalkedTree.Nodes.Size() == ExpectedTree.Nodes.Size();
            for (int32 Node = 0; bSame && Node < WalkedTree.Nodes.Size(); ++Node)
            {
                bSame = WalkedTree.Nodes[Node].Values == ExpectedTree.Nodes[Node].Values && !WalkedTree.Nodes[Node].Values.IsEmpty();
            }

            TEST_EXPECT(bSame);
        }
    }

    TEST_SECTION(TEXT("Point data grids (write_points_fixture.py, read back by OpenVDB, and OpenVDB's own writing of them): each grid's leaves, voxels and voxel offsets as OpenVDB reads them, and every point's voxel, world position and attributes as encoded, over shared and per-leaf descriptors, uniform, strided and paged arrays, raw, padded and Blosc pages, strings and ten groups"));
    {
        // The file built by the format, and OpenVDB's own writing of it under Blosc
        for (const CHAR_T* Fixture : { TEXT("points.vdb"), TEXT("points_openvdb.vdb") })
        {
            FString Difference;
            TEST_EXPECT(MatchesPoints(GetOpenVDBFixturePath(Fixture), Difference));
            if (!Difference.IsEmpty())
            {
                LOG_ERROR("%s: %s", Fixture, *Difference);
            }
        }

        // The descriptors: one shared by the points grid's leaves after a header asking for five bytes to be skipped, one per leaf for the
        // mixed grid, whose second leaf adds temperature as doubles
        FOpenVDBFile      File;
        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        FOpenVDBPoints    Points;
        FString           Error;
        TEST_EXPECT(File.Open(GetOpenVDBFixturePath(TEXT("points.vdb")), Error) && File.GetGrids().Size() == 3);
        TEST_EXPECT(File.ReadGrid(0, Transform, Tree, Error) && File.ReadPoints(0, Tree, Points, Error) && Points.Descriptors.Size() == 1 && Points.Leaves.Size() == 2);
        const bool bShared = Points.Descriptors.Size() == 1 && Points.Descriptors[0].Attributes.Size() == 8 && Points.Leaves.Size() == 2 && Points.Leaves[0].Arrays.Size() == 8;
        TEST_EXPECT(bShared && Points.Descriptors[0].Attributes[0].Name == TEXT("P") && Points.Descriptors[0].Attributes[0].Codec == TEXT("fxpt16"));
        const TMap<uint32, FString> Strings = bShared ? OpenVDB::GetPointStrings(Points.Descriptors[0]) : TMap<uint32, FString>();
        TEST_EXPECT(bShared && Points.Descriptors[0].Groups.Size() == 2 && Strings.Find(2) && *Strings.Find(2) == TEXT("fire") && !Strings.Contains(0));

        // Only the names OpenVDB gives them are strings, and the first of a name counts, as a lookup by name finds it
        const auto MakeString = [](const CHAR_T* Name, const ANSICHAR* Value)
        {
            FOpenVDBMetadata Metadata;
            Metadata.Name = Name;
            Metadata.Type = EOpenVDBMetadataType::String;
            Metadata.Bytes.Append(reinterpret_cast<const uint8*>(Value), static_cast<int32>(strlen(Value)));
            return Metadata;
        };

        FOpenVDBPointDescriptor Named;
        Named.Metadata = { MakeString(TEXT("string:0"), "a"), MakeString(TEXT("string:10"), "b"), MakeString(TEXT("string:0"), "c"), MakeString(TEXT("string:01"), "d"),
                           MakeString(TEXT("string:"), "e"), MakeString(TEXT("string:2x"), "f"), MakeString(TEXT("string:4294967295"), "g"), MakeString(TEXT("strings:3"), "h"),
                           MakeString(TEXT("string:4294967294"), "i"), MakeString(TEXT("string:99999999999"), "j") };
        const TMap<uint32, FString> NamedStrings = OpenVDB::GetPointStrings(Named);
        TEST_EXPECT(NamedStrings.Size() == 3 && NamedStrings.Contains(1) && *NamedStrings.Find(1) == TEXT("a") && NamedStrings.Contains(11) && NamedStrings.Contains(4294967295u));
        TEST_EXPECT(bShared && Points.Leaves[0].Arrays[7].StrideOrTotalSize == 3 && (Points.Leaves[0].Arrays[7].Flags & OpenVDB::PointArrayConstantStride) != 0);
        TEST_EXPECT(File.ReadGrid(1, Transform, Tree, Error) && File.ReadPoints(1, Tree, Points, Error) && Points.Descriptors.Size() == 2 && Points.Leaves.Size() == 2 && Points.Leaves[1].Descriptor == 1);
        TEST_EXPECT(Points.Descriptors.Size() == 2 && Points.Descriptors[1].Attributes.Size() == 3 && Points.Descriptors[1].Attributes[2].ValueType == TEXT("double") && Points.Leaves.Size() == 2 &&
                    Points.Leaves[0].Arrays.Size() == 2 && Points.Leaves[0].Arrays[1].bUniform);

        // A point grid's buffers aren't voxel values, and a voxel grid has no points
        TEST_EXPECT(!File.ReadValues(1, Tree, Error) && Error.Contains(TEXT("point grid")));
        FOpenVDBFile Voxels;
        TEST_EXPECT(Voxels.Open(GetOpenVDBFixturePath(TEXT("trees.vdb")), Error) && Voxels.ReadGrid(0, Transform, Tree, Error) && !Voxels.ReadPoints(0, Tree, Points, Error) && Error.Contains(TEXT("isn't a point data grid")));
    }

    TEST_SECTION(TEXT("Point data grids written to a stream, walked over their passes to the same places, with the same points; and an attribute codec OpenVDB doesn't register refused by name"));
    {
        FOpenVDBFile  Seekable;
        FString       Error;
        TArray<uint8> Bytes;
        TEST_EXPECT(Seekable.Open(GetOpenVDBFixturePath(TEXT("points.vdb")), Error));
        TFileRef<IPlatformFile> Source = FPlatformFile::OpenForRead(GetOpenVDBFixturePath(TEXT("points.vdb")));
        TEST_EXPECT(Source && File::ReadFile(Source.Get(), Bytes));
        Source.Close();
        TArray<uint8> Unregistered = Bytes;
        Bytes[20] = 0;
        for (const FOpenVDBGridInfo& Grid : Seekable.GetGrids())
        {
            Memory::Memzero(Bytes.Data() + Grid.GridOffset - 24, 24);
        }

        FOpenVDBFile Stream;
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/points_stream.vdb"), Bytes) && Stream.Open(Root + TEXT("/points_stream.vdb"), Error) && Stream.GetGrids().Size() == 3);
        for (int32 Index = 0; Index < Stream.GetGrids().Size() && Index < Seekable.GetGrids().Size(); ++Index)
        {
            const FOpenVDBGridInfo& Walked   = Stream.GetGrids()[Index];
            const FOpenVDBGridInfo& Expected = Seekable.GetGrids()[Index];
            TEST_EXPECT(Walked.BlockOffset == Expected.BlockOffset && Walked.EndOffset == Expected.EndOffset);
        }

        FString Difference;
        TEST_EXPECT(MatchesPoints(Root + TEXT("/points_stream.vdb"), Difference));
        if (!Difference.IsEmpty())
        {
            LOG_ERROR("%s", *Difference);
        }

        // The points grid's positions in a codec of the same length OpenVDB doesn't know
        for (int32 Index = 0; Index + 6 <= Unregistered.Size(); ++Index)
        {
            if (std::memcmp(Unregistered.Data() + Index, "fxpt16", 6) == 0)
            {
                Unregistered[Index + 4] = '9';
                break;
            }
        }

        FOpenVDBFile      File;
        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        FOpenVDBPoints    Points;
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/points_codec.vdb"), Unregistered) && File.Open(Root + TEXT("/points_codec.vdb"), Error) && File.ReadGrid(0, Transform, Tree, Error));
        TEST_EXPECT(!File.ReadPoints(0, Tree, Points, Error) && Error.Contains(TEXT("fxpt96")) && Error.Contains(TEXT("doesn't register")));

        // The points grid's header no longer saying to skip the five bytes after its descriptor: they're read as the arrays' metadata, which
        // is then refused rather than trusted, and every later byte offset of the grid
        TArray<uint8> Unskipped;
        TEST_CHECK(ReadVDBFixture(GetOpenVDBFixturePath(TEXT("points.vdb")), Unskipped) && Seekable.GetGrids().Size() == 3);
        const uint64 Header = static_cast<uint64>(Seekable.GetGrids()[0].BlockOffset) + 2 + 2 * 2;
        TEST_EXPECT(Unskipped[static_cast<int32>(Header)] == 3);
        Unskipped[static_cast<int32>(Header)] = 1;
        FOpenVDBFile Damaged;
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/points_unskipped.vdb"), Unskipped) && Damaged.Open(Root + TEXT("/points_unskipped.vdb"), Error) && Damaged.ReadGrid(0, Transform, Tree, Error));
        TEST_EXPECT(!Damaged.ReadPoints(0, Tree, Points, Error) && !Error.IsEmpty());
    }

    TEST_SECTION(TEXT("Damaged point grids: a paged array of nearly 2^64 bytes refused, far more passes than the attributes need adding nothing, even over 32768 leaves, and values that would decode to 2^64 bytes refused"));
    {
        FOpenVDBFile      Seekable;
        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        FOpenVDBPoints    Points;
        FString           Error;
        TArray<uint8>     Bytes;
        TEST_EXPECT(ReadVDBFixture(GetOpenVDBFixturePath(TEXT("points.vdb")), Bytes) && Seekable.Open(GetOpenVDBFixturePath(TEXT("points.vdb")), Error));
        TEST_EXPECT(Seekable.GetGrids().Size() == 3 && Seekable.ReadGrid(2, Transform, Tree, Error) && Seekable.ReadPoints(2, Tree, Points, Error) && Points.Leaves.Size() == 3);

        // The first leaf's first paged array: its bytes and the 6 of its metadata, its flags, its serialization flags, 8 for paged among them,
        // and its points
        const auto FindPaged = [&](const FOpenVDBGridInfo& Grid)
        {
            for (int32 Offset = static_cast<int32>(Grid.BlockOffset); Offset + 14 <= static_cast<int32>(Grid.EndOffset); ++Offset)
            {
                for (const FOpenVDBPointArray& Array : Points.Leaves[0].Arrays)
                {
                    const uint64 Size = static_cast<uint64>(Array.Storage.Size()) + 6;
                    if (std::memcmp(Bytes.Data() + Offset, &Size, 8) == 0 && Bytes[Offset + 8] == Array.Flags && (Bytes[Offset + 9] & 0x8) != 0 && std::memcmp(Bytes.Data() + Offset + 10, &Array.Size, 4) == 0)
                    {
                        return Offset;
                    }
                }
            }

            return -1;
        };

        const int32 Paged = Points.Leaves.Size() == 3 && Seekable.GetGrids().Size() == 3 ? FindPaged(Seekable.GetGrids()[2]) : -1;
        TEST_EXPECT(Paged > 0);
        if (Paged > 0)
        {
            for (uint64 Size : { ~0ull, 0x80000000ull + 6 })
            {
                TArray<uint8> Wide = Bytes;
                Memory::Memcpy(Wide.Data() + Paged, &Size, sizeof(Size));
                FOpenVDBFile File;
                TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/points_wide.vdb"), Wide) && File.Open(Root + TEXT("/points_wide.vdb"), Error) && File.ReadGrid(2, Transform, Tree, Error));
                TEST_EXPECT(!File.ReadPoints(2, Tree, Points, Error) && Error.Contains(TEXT("runs past its page")));
            }
        }

        const uint16  Passes = 65534;
        TArray<uint8> Longer = Bytes;
        for (const FOpenVDBGridInfo& Grid : Seekable.GetGrids())
        {
            Memory::Memcpy(Longer.Data() + Grid.BlockOffset, &Passes, sizeof(Passes));
        }

        FString Difference;
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/points_passes.vdb"), Longer) && MatchesPoints(Root + TEXT("/points_passes.vdb"), Difference));
        if (!Difference.IsEmpty())
        {
            LOG_ERROR("%s", *Difference);
        }

        // Walked as a stream, which reads no offsets
        FTestGrid Many = { "many", "Tree_ptdataidx32_5_4_3", "", {}, {}, OpenVDB::CompressActiveMask };
        MakeManyLeaves(Passes, Many.Topology, Many.Buffers);
        FOpenVDBFile File;
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/points_many.vdb"), MakeVDB({}, { Many }, 225, 0)) && File.Open(Root + TEXT("/points_many.vdb"), Error));
        TEST_EXPECT(File.GetGrids().Size() == 1 && File.GetGrids()[0].EndOffset - File.GetGrids()[0].BlockOffset == Many.Buffers.Size());

        FOpenVDBPointArray Matrices;
        Matrices.Flags             = OpenVDB::PointArrayConstantStride;
        Matrices.Size              = 1u << 26;
        Matrices.StrideOrTotalSize = 1u << 31;
        Matrices.bUniform          = true;
        Matrices.Storage.Resize(128);
        Memory::Memzero(Matrices.Storage.Data(), 128);
        TArray64<uint8> Values;
        TEST_EXPECT(!OpenVDB::DecodePointArray({ TEXT("m"), TEXT("mat4d"), TEXT("null") }, Matrices, Values, Error) && Error.Contains(TEXT("more than can be held")));
        Matrices.Size              = 3;
        Matrices.StrideOrTotalSize = 1;
        TEST_EXPECT(OpenVDB::DecodePointArray({ TEXT("m"), TEXT("mat4d"), TEXT("null") }, Matrices, Values, Error) && Values.Size() == 3 * 128);
    }

    TEST_SECTION(TEXT("Index to world through a frustum map, as Blender's OpenVDB 13 maps grid 'frustum' of trees.vdb: bounds (0, 0, 0) to (10, 10, 10), a taper of 0.5 and a depth of 20"));
    {
        FOpenVDBFile      File;
        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        FString           Error;
        TEST_EXPECT(File.Open(GetOpenVDBFixturePath(TEXT("trees.vdb")), Error));
        const int32 Frustum = File.GetGrids().FindWithPredicate([](const FOpenVDBGridInfo& Grid) { return Grid.Name == TEXT("frustum"); });
        TEST_EXPECT(Frustum >= 0 && File.ReadGrid(Frustum, Transform, Tree, Error) && Transform.bFrustum);
        const double Index[4][3] = { { 0, 0, 0 }, { 10, 10, 10 }, { 5, 5, 5 }, { 3, -5, 7 } };
        const double World[4][3] = { { -0.5, -0.5, 0.0 }, { 1.0, 1.0, 20.0 }, { 0.0, 0.0, 10.0 }, { -0.34, -1.7000000000000002, 14.0 } };
        for (int32 Point = 0; Point < 4; ++Point)
        {
            double Mapped[3];
            OpenVDB::IndexToWorld(Transform, Index[Point], Mapped);
            TEST_EXPECT(std::fabs(Mapped[0] - World[Point][0]) < 1.0e-12 && std::fabs(Mapped[1] - World[Point][1]) < 1.0e-12 && std::fabs(Mapped[2] - World[Point][2]) < 1.0e-12);
        }
    }

    TEST_SECTION(TEXT("Maps Python can't make built here, a translation and a unitary map; a root tile counted; and refused by name: a map type and a grid type OpenVDB doesn't register, and a topology that runs past the buffers"));
    {
        FTestGrid Translated = { "translated", "Tree_float_5_4_3", "", {}, MakeTopology("TranslationMap", { 1.0, 2.0, 3.0 }) };
        FTestGrid Unitary    = { "unitary", "Tree_float_5_4_3", "", {}, MakeTopology("UnitaryMap", { 0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 }) };
        FTestGrid Unknown    = { "unknown", "Tree_float_5_4_3", "", {}, MakeTopology("CurvedMap", {}) };
        FTestGrid Strings    = { "strings", "Tree_string_5_4_3", "", {}, MakeTopology("TranslationMap", { 0.0, 0.0, 0.0 }) };
        FTestGrid Overrun    = { "overrun", "Tree_float_5_4_3", "", {}, MakeTopology("TranslationMap", { 0.0, 0.0, 0.0 }, 1000) };
        FTestGrid Instance   = { "instance", "Tree_float_5_4_3", "translated", {}, MakeTopology("TranslationMap", { 9.0, 9.0, 9.0 }, 0) };
        Instance.Topology.Resize(Instance.Topology.Size() - 16);
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/maps.vdb"), MakeVDB({}, { Translated, Unitary, Unknown, Strings, Overrun, Instance })));

        FOpenVDBFile      File;
        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        FString           Error;
        TEST_EXPECT(File.Open(Root + TEXT("/maps.vdb"), Error));

        double World[3];
        TEST_EXPECT(File.ReadGrid(0, Transform, Tree, Error) && Transform.MapType == TEXT("TranslationMap"));
        TransformPoint(Transform, { 1.0, 1.0, 1.0 }, World);
        TEST_EXPECT(World[0] == 2.0 && World[1] == 3.0 && World[2] == 4.0);

        int64 Count = 0;
        int32 Min[3];
        int32 Max[3];
        OpenVDB::CountActiveVoxels(Tree, Count, Min, Max);
        TEST_EXPECT(Count == 4096ll * 4096ll * 4096ll && Min[0] == 0 && Max[2] == 4095 && Tree.Nodes.IsEmpty());

        TEST_EXPECT(File.ReadGrid(1, Transform, Tree, Error) && Transform.MapType == TEXT("UnitaryMap"));
        TransformPoint(Transform, { 1.0, 0.0, 0.0 }, World);
        TEST_EXPECT(World[0] == 0.0 && World[1] == 1.0 && World[2] == 0.0);

        TEST_EXPECT(!File.ReadGrid(2, Transform, Tree, Error) && Error.Contains(TEXT("map type 'CurvedMap'")));
        TEST_EXPECT(!File.ReadGrid(3, Transform, Tree, Error) && Error.Contains(TEXT("Tree_string_5_4_3")));
        TEST_EXPECT(!File.ReadGrid(4, Transform, Tree, Error) && Error.Contains(TEXT("run past")));

        // A grid sharing another's tree reads that grid's tree under its own transform
        TEST_EXPECT(File.ReadGrid(5, Transform, Tree, Error) && Transform.Matrix[12] == 9.0 && Tree.Tiles.Size() == 1 && Tree.Tiles[0].bActive);

        // Uncompressed values are stepped over by their size: a half float takes 2 bytes, a float 4
        FTestGrid HalfTile  = { "half", "Tree_float_5_4_3_HalfFloat", "", {}, MakeTileTopology(true), OpenVDB::CompressActiveMask };
        FTestGrid FloatTile = { "float", "Tree_float_5_4_3", "", {}, MakeTileTopology(false), OpenVDB::CompressActiveMask };
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/raw.vdb"), MakeVDB({}, { HalfTile, FloatTile })));
        FOpenVDBFile Raw;
        TEST_EXPECT(Raw.Open(Root + TEXT("/raw.vdb"), Error));
        for (int32 Index = 0; Index < 2; ++Index)
        {
            TEST_EXPECT(Raw.ReadGrid(Index, Transform, Tree, Error) && Tree.Nodes.Size() == 1 && Tree.Nodes[0].Level == 2);
            OpenVDB::CountActiveVoxels(Tree, Count, Min, Max);
            TEST_EXPECT(Count == 128 * 128 * 128 && Max[0] == 127 && Max[2] == 127);
        }
    }

    TEST_SECTION(TEXT("Grid types Python can't write, built here: a half grid of half values, and a mask grid whose leaves' masks are their values"));
    {
        // Voxels (0, 0, 0) and (0, 0, 1) of the leaf are active
        TArray<uint8> LeafMask;
        LeafMask.Resize(64);
        Memory::Memzero(LeafMask.Data(), 64);
        LeafMask[0] = 0x3;

        FTestGrid Half = { "half", "Tree_half_5_4_3", "", {}, MakeLeafTopology(ToBytes<uint16>({ 0xBC00 }), LeafMask), OpenVDB::CompressActiveMask };
        Half.Buffers = LeafMask;
        Half.Buffers.Add(0);
        Half.Buffers.Append(ToBytes<uint16>({ 0x4000, 0x3E00 }));
        FTestGrid Mask = { "mask", "Tree_mask_5_4_3", "", {}, MakeLeafTopology({ 0 }, LeafMask), OpenVDB::CompressActiveMask };
        Mask.Buffers = LeafMask;
        Mask.Buffers.Append(ToBytes<int32>({ 0, 0, 0 }));
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/types_built.vdb"), MakeVDB({}, { Half, Mask })));

        FOpenVDBFile      File;
        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        FString           Error;
        bool              bActive = false;
        TEST_EXPECT(File.Open(Root + TEXT("/types_built.vdb"), Error) && File.ReadGrid(0, Transform, Tree, Error) && File.ReadValues(0, Tree, Error));
        TEST_EXPECT(Tree.ValueType == TEXT("half") && Tree.ValueSize == 2 && Tree.Nodes.Size() == 3);
        const uint8* Value = OpenVDB::GetValue(Tree, { 0, 0, 1 }, bActive);
        TEST_EXPECT(Value && bActive && Value[0] == 0x00 && Value[1] == 0x3E);
        Value = OpenVDB::GetValue(Tree, { 0, 1, 0 }, bActive);
        TEST_EXPECT(Value && !bActive && Value[0] == 0x00 && Value[1] == 0xBC);
        Value = OpenVDB::GetValue(Tree, { 300, 0, 0 }, bActive);
        TEST_EXPECT(Value && !bActive && Value[1] == 0xBC);

        int64 Count = 0;
        int32 Min[3];
        int32 Max[3];
        TEST_EXPECT(File.ReadGrid(1, Transform, Tree, Error) && File.ReadValues(1, Tree, Error) && Tree.ValueType == TEXT("mask") && Tree.ValueSize == 1);
        Value = OpenVDB::GetValue(Tree, { 0, 0, 0 }, bActive);
        TEST_EXPECT(Value && bActive && Value[0] == 1);
        Value = OpenVDB::GetValue(Tree, { 0, 0, 2 }, bActive);
        TEST_EXPECT(Value && !bActive && Value[0] == 0);
        OpenVDB::CountActiveVoxels(Tree, Count, Min, Max);
        TEST_EXPECT(Count == 2 && Max[2] == 1 && Min[2] == 0);
    }

    TEST_SECTION(TEXT("Metadata of every type OpenVDB registers, point indices as their integers, an unknown type kept by its size, and a grid without a name"));
    {
        TArray<FTestMetadata> Values;
        Values.Add({ "b", "bool", { 1 } });
        Values.Add({ "i", "int32", ToBytes<int32>({ -5 }) });
        Values.Add({ "l", "int64", ToBytes<int64>({ (1ll << 40) + 3 }) });
        Values.Add({ "f", "float", ToBytes<float>({ 0.25f }) });
        Values.Add({ "d", "double", ToBytes<double>({ 1.0 / 3.0 }) });
        Values.Add({ "h", "half", ToBytes<uint16>({ 0x3C00 }) });
        Values.Add({ "s", "string", { 'a', 'b' } });
        Values.Add({ "v2i", "vec2i", ToBytes<int32>({ 1, -2 }) });
        Values.Add({ "v2s", "vec2s", ToBytes<float>({ 0.5f, 1.5f }) });
        Values.Add({ "v2d", "vec2d", ToBytes<double>({ 2.5, -3.5 }) });
        Values.Add({ "v3i", "vec3i", ToBytes<int32>({ 1, 2, 3 }) });
        Values.Add({ "v3s", "vec3s", ToBytes<float>({ 1.0f, 2.0f, 3.0f }) });
        Values.Add({ "v3d", "vec3d", ToBytes<double>({ 4.0, 5.0, 6.0 }) });
        Values.Add({ "v4i", "vec4i", ToBytes<int32>({ 1, 2, 3, 4 }) });
        Values.Add({ "v4s", "vec4s", ToBytes<float>({ 1.0f, 2.0f, 3.0f, 4.0f }) });
        Values.Add({ "v4d", "vec4d", ToBytes<double>({ 5.0, 6.0, 7.0, 8.0 }) });
        TArray<float>  SingleMatrix;
        TArray<double> DoubleMatrix;
        for (int32 Element = 0; Element < 16; ++Element)
        {
            SingleMatrix.Add(static_cast<float>(Element));
            DoubleMatrix.Add(Element * 0.5);
        }

        FTestMetadata Single = { "m4s", "mat4s", {} };
        FTestMetadata Double = { "m4d", "mat4d", {} };
        for (int32 Element = 0; Element < 16; ++Element)
        {
            AppendValue(Single.Bytes, SingleMatrix[Element]);
            AppendValue(Double.Bytes, DoubleMatrix[Element]);
        }

        Values.Add(Single);
        Values.Add(Double);
        Values.Add({ "p32", "ptidx32", ToBytes<int32>({ 9 }) });
        Values.Add({ "p64", "ptdataidx64", ToBytes<int64>({ 10 }) });
        Values.Add({ "future", "quatd", { 1, 2, 3, 4, 5 } });

        FTestGrid Unnamed = { "", "Tree_float_5_4_3", "", { { "class", "string", { 'f', 'o', 'g' } } } };
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/types.vdb"), MakeVDB(Values, { Unnamed })));
        FOpenVDBFile File;
        FString      Error;
        TEST_EXPECT(File.Open(Root + TEXT("/types.vdb"), Error) && File.GetMetadata().Size() == Values.Size() && File.GetUuid() == TEXT("01234567-89ab-cdef-0123-456789abcdef"));

        const TArray<TArray<double>> Expected = {
            { 1.0 }, { -5.0 }, { 1099511627779.0 }, { 0.25 }, { 1.0 / 3.0 }, { 1.0 }, {}, { 1.0, -2.0 }, { 0.5, 1.5 }, { 2.5, -3.5 }, { 1.0, 2.0, 3.0 }, { 1.0, 2.0, 3.0 },
            { 4.0, 5.0, 6.0 }, { 1.0, 2.0, 3.0, 4.0 }, { 1.0, 2.0, 3.0, 4.0 }, { 5.0, 6.0, 7.0, 8.0 },
        };

        for (int32 Index = 0; Index < Expected.Size() && Index < File.GetMetadata().Size(); ++Index)
        {
            TArray<double> Numbers;
            const FOpenVDBMetadata& Value = File.GetMetadata()[Index];
            TEST_EXPECT(Value.Type == EOpenVDBMetadataType::String || (OpenVDB::GetNumbers(Value, Numbers) && Numbers == Expected[Index]));
        }

        TArray<double> Numbers;
        TEST_EXPECT(OpenVDB::GetNumbers(*OpenVDB::FindMetadata(File.GetMetadata(), TEXT("m4s")), Numbers) && Numbers.Size() == 16 && Numbers[15] == 15.0);
        TEST_EXPECT(OpenVDB::GetNumbers(*OpenVDB::FindMetadata(File.GetMetadata(), TEXT("m4d")), Numbers) && Numbers.Size() == 16 && Numbers[15] == 7.5);
        TEST_EXPECT(OpenVDB::GetInteger(OpenVDB::FindMetadata(File.GetMetadata(), TEXT("l")), 0) == (1ll << 40) + 3 && OpenVDB::GetInteger(OpenVDB::FindMetadata(File.GetMetadata(), TEXT("p32")), 0) == 9);
        TEST_EXPECT(OpenVDB::GetInteger(OpenVDB::FindMetadata(File.GetMetadata(), TEXT("p64")), 0) == 10 && OpenVDB::GetInteger(OpenVDB::FindMetadata(File.GetMetadata(), TEXT("b")), 0) == 1);
        TEST_EXPECT(OpenVDB::GetString(OpenVDB::FindMetadata(File.GetMetadata(), TEXT("s")), FString()) == TEXT("ab"));

        const FOpenVDBMetadata* Future = OpenVDB::FindMetadata(File.GetMetadata(), TEXT("future"));
        TEST_EXPECT(Future && Future->Type == EOpenVDBMetadataType::Unknown && Future->Bytes.Size() == 5 && !OpenVDB::GetNumbers(*Future, Numbers));
        TEST_EXPECT(File.GetGrids().Size() == 1 && File.GetGrids()[0].Name.IsEmpty() && File.GetGrids()[0].Compression == (OpenVDB::CompressBlosc | OpenVDB::CompressActiveMask));
    }

    TEST_SECTION(TEXT("Refused by name: not OpenVDB, versions outside 222 to 225, a stream without grid offsets, a known type of the wrong size, a cut-short file, offsets outside it and a missing instance parent"));
    {
        const auto Refuses = [&Root](const TArray<uint8>& Bytes, const CHAR_T* Reason)
        {
            static int32 Case = 0;
            const FString Filename = Root + FString::Printf(TEXT("/refused%d.vdb"), Case++);
            FOpenVDBFile  File;
            FString       Error;
            const bool    bRefused = TestFile::WriteBytes(Filename, Bytes) && !File.Open(Filename, Error) && Error.Contains(Reason);
            if (!bRefused)
            {
                LOG_ERROR("Expected a refusal naming '%s', got '%s'", Reason, *Error);
            }

            return bRefused;
        };

        const FTestGrid Grid = { "density", "Tree_float_5_4_3", "", { { "class", "string", { 'f', 'o', 'g' } } } };
        TArray<uint8> Bytes = MakeVDB({}, { Grid });
        Bytes[0] = 'X';
        TEST_EXPECT(Refuses(Bytes, TEXT("isn't an OpenVDB file")));
        TEST_EXPECT(Refuses(MakeVDB({}, { Grid }, 221), TEXT("older than 222")));
        TEST_EXPECT(Refuses(MakeVDB({}, { Grid }, 226), TEXT("newer than 225")));
        TEST_EXPECT(Refuses(MakeVDB({}, { Grid }, 225, 0), TEXT("transform is cut short")));
        TEST_EXPECT(Refuses(MakeVDB({ { "v", "vec3i", ToBytes<int32>({ 1, 2 }) } }, {}), TEXT("has 8 bytes where it needs 12")));
        TEST_EXPECT(Refuses({ 'x' }, TEXT("too short")));

        Bytes = MakeVDB({ { "note", "string", { 'h', 'i' } } }, { Grid });
        Bytes.Resize(70);
        TEST_EXPECT(Refuses(Bytes, TEXT("cut short")));

        // The grid's end offset: after the header, an empty file metadata, the grid count, the name, the type, the parent, and two offsets
        Bytes = MakeVDB({}, { Grid });
        const int32 EndOffsetAt = 57 + 4 + 4 + (4 + 7) + (4 + 16) + 4 + 16;
        const int64 Outside     = 1 << 20;
        Memory::Memcpy(Bytes.Data() + EndOffsetAt, &Outside, sizeof(Outside));
        TEST_EXPECT(Refuses(Bytes, TEXT("outside the file")));

        const FTestGrid Orphan = { "copy", "Tree_float_5_4_3", "missing", {} };
        TEST_EXPECT(Refuses(MakeVDB({}, { Grid, Orphan }), TEXT("which the file doesn't have")));
    }

    TEST_SECTION(TEXT("Refused while reading: grids that share each other's trees, for a tree, values and points; nodes wider than 32 bits' coordinates; a buffer cut short, named over an error left from before; and a value of 2 GB"));
    {
        // A grid that shares another's tree has only its transform
        TArray<uint8> Shared = MakeTopology("TranslationMap", { 0.0, 0.0, 0.0 }, 0);
        Shared.Resize(Shared.Size() - 16);
        const FTestGrid First  = { "first", "Tree_float_5_4_3", "second", {}, Shared };
        const FTestGrid Second = { "second", "Tree_float_5_4_3", "first", {}, Shared };
        FTestGrid       Wide   = { "wide", "Tree_float_7_7_7_7_7", "", {}, MakeTopology("TranslationMap", { 0.0, 0.0, 0.0 }) };
        FTestGrid       Widest = { "widest", "Tree_float_7_7_7_7_2", "", {}, MakeTopology("TranslationMap", { 0.0, 0.0, 0.0 }) };
        TArray<uint8>   LeafMask;
        LeafMask.Resize(64);
        Memory::Memzero(LeafMask.Data(), 64);
        LeafMask[0] = 0x3;

        // Two active halves, one of them missing, at the end of the file
        FTestGrid Short = { "short", "Tree_half_5_4_3", "", {}, MakeLeafTopology(ToBytes<uint16>({ 0 }), LeafMask), OpenVDB::CompressActiveMask, LeafMask };
        Short.Buffers.Add(0);
        Short.Buffers.Append(ToBytes<uint16>({ 0x4000 }));

        FOpenVDBFile      File;
        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        FOpenVDBPoints    Points;
        FString           Error;
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/reading.vdb"), MakeVDB({}, { First, Second, Wide, Widest, Short })) && File.Open(Root + TEXT("/reading.vdb"), Error));
        TEST_EXPECT(!File.ReadGrid(0, Transform, Tree, Error) && Error.Contains(TEXT("grid 'first''s instance parents loop")));
        TEST_EXPECT(File.ReadGrid(4, Transform, Tree, Error));
        TEST_EXPECT(!File.ReadValues(1, Tree, Error) && Error.Contains(TEXT("grid 'second''s instance parents loop")));
        Tree.ValueType = TEXT("ptdataidx32");
        TEST_EXPECT(!File.ReadPoints(1, Tree, Points, Error) && Error.Contains(TEXT("instance parents loop")));
        TEST_EXPECT(!File.ReadGrid(2, Transform, Tree, Error) && Error.Contains(TEXT("nodes of sizes OpenVDB can't build")));

        // A tile of 2^30 voxels a side, more in all than 64 bits count
        int64 Count = 0;
        int32 Min[3];
        int32 Max[3];
        TEST_EXPECT(File.ReadGrid(3, Transform, Tree, Error) && Tree.Tiles.Size() == 1);
        OpenVDB::CountActiveVoxels(Tree, Count, Min, Max);
        TEST_EXPECT(Count == std::numeric_limits<int64>::max() && Min[0] == 0 && Max[0] == (1 << 30) - 1);

        TEST_EXPECT(File.ReadGrid(4, Transform, Tree, Error));
        Error = TEXT("an error left from before");
        TEST_EXPECT(!File.ReadValues(4, Tree, Error) && Error.Contains(TEXT("a block of 4 bytes is cut short")) && !Error.Contains(TEXT("left from before")));

        // A file larger than the value it holds, whose size a 32-bit integer would take for negative; its bytes past the header are never
        // written
        TArray<uint8> Large = MakeVDB({ { "note", "unregistered", {} } }, {});
        const int32   SizeAt = Large.Size() - 8;
        const uint32  Size   = 1u << 31;
        Memory::Memcpy(Large.Data() + SizeAt, &Size, sizeof(Size));
        const FString LargeName = Root + TEXT("/large.vdb");
        TEST_EXPECT(TestFile::WriteBytes(LargeName, Large));
        {
            TFileRef<IPlatformFile> LargeFile = FPlatformFile::OpenForWrite(LargeName, false);
            TEST_EXPECT(LargeFile && LargeFile->Truncate((1ll << 31) + 65536));
        }

        TEST_EXPECT(!File.Open(LargeName, Error) && Error.Contains(TEXT("cut short at its value 1 of 1")));
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
