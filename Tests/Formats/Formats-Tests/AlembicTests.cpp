#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatAlembic/Alembic.h>
#include <FormatAlembic/AlembicSchemas.h>
#include <FormatAlembic/Ogawa.h>

#if PLATFORM_WINDOWS
    #include <Core/Windows/Windows.h>
    #include <winioctl.h>
#endif

#include "TestCommon/TestFile.h"
#include "TestCommon/AlembicTestArchive.h"
#include "TestCommon/TestMacros.h"
#include "TestCommon/TestText.h"

#include <cmath>
#include <cstring>
#include <limits>

// Ogawa archives checked against Blender's Alembic export walked by the format's rules in Python (write_alembic_fixtures.py), and against
// archives built here, damaged ones and one past 4 GB among them

static FString GetAlembicFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/Alembic/") + Name;
}

// CRC-32 as zlib computes it
template<typename ArrayType>
static uint32 ComputeCRC32(const ArrayType& Bytes)
{
    uint32 Value = ~0u;
    for (uint8 Byte : Bytes)
    {
        Value ^= Byte;
        for (int32 Bit = 0; Bit < 8; ++Bit)
        {
            Value = (Value & 1) ? 0xEDB88320u ^ (Value >> 1) : Value >> 1;
        }
    }

    return ~Value;
}

// Each archive gets a file of its own, since the archive opened before it may still hold the last one
static bool OpenBytes(const FString& Filename, const TArray<uint8>& Bytes, FOgawaArchive& OutArchive, FString& OutError)
{
    static int32  Counter = 0;
    const FString Unique  = FString::Printf(TEXT("%s.%d.abc"), *Filename, Counter++);
    return TestFile::WriteBytes(Unique, Bytes) && OutArchive.Open(Unique, OutError);
}

// The archive's tree under Child against write_alembic_fixtures.py's walk of it
static bool MatchesTree(const FOgawaArchive& Archive, const FOgawaChild& Child, const FJsonValue& Expected, FString& OutDifference)
{
    FString Error;
    if (const FJsonValue* Size = Expected.Find(TEXT("data")))
    {
        TArray64<uint8> Bytes;
        if (!Child.bData || !Archive.ReadData(Child, Bytes, Error) || Bytes.Size() != Size->GetInt64Or(-1) || ComputeCRC32(Bytes) != static_cast<uint32>(Expected.Find(TEXT("crc"))->GetInt64Or(-1)))
        {
            OutDifference = FString::Printf(TEXT("the data at offset %llu differs (%s)"), Child.Offset, *Error);
            return false;
        }

        return true;
    }

    const FJsonValue&    Children = *Expected.Find(TEXT("children"));
    TArray<FOgawaChild> Actual;
    if (Child.bData || Child.Offset != static_cast<uint64>(Expected.Find(TEXT("offset"))->GetInt64Or(-1)) || !Archive.ReadGroup(Child, Actual, Error) || Actual.Size() != Children.Num())
    {
        OutDifference = FString::Printf(TEXT("the group at offset %llu has %d children where %d are expected (%s)"), Child.Offset, Actual.Size(), Children.Num(), *Error);
        return false;
    }

    for (int32 Index = 0; Index < Actual.Size(); ++Index)
    {
        if (!MatchesTree(Archive, Actual[Index], Children[Index], OutDifference))
        {
            return false;
        }
    }

    return true;
}

#if PLATFORM_WINDOWS
// A sparse file of Size bytes with each block written at its offset, which takes no disk space for what lies between them
static bool WriteSparseFile(const FString& Filename, uint64 Size, const TArray<uint64>& Offsets, const TArray<TArray<uint8>>& Blocks)
{
    HANDLE Handle = ::CreateFileW(StringCast<WIDECHAR>(*Filename).Get(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (Handle == INVALID_HANDLE_VALUE)
    {
        return false;
    }

    DWORD Returned = 0;
    bool  bWritten = ::DeviceIoControl(Handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &Returned, nullptr) != FALSE;

    for (int32 Index = 0; Index < Offsets.Size(); ++Index)
    {
        LARGE_INTEGER Position;
        Position.QuadPart = static_cast<LONGLONG>(Offsets[Index]);

        DWORD Written = 0;
        bWritten = bWritten && ::SetFilePointerEx(Handle, Position, nullptr, FILE_BEGIN) && ::WriteFile(Handle, Blocks[Index].Data(), static_cast<DWORD>(Blocks[Index].Size()), &Written, nullptr) &&
                   Written == static_cast<DWORD>(Blocks[Index].Size());
    }

    LARGE_INTEGER End;
    End.QuadPart = static_cast<LONGLONG>(Size);
    bWritten = bWritten && ::SetFilePointerEx(Handle, End, nullptr, FILE_BEGIN) && ::SetEndOfFile(Handle);

    ::CloseHandle(Handle);
    return bWritten;
}
#endif

bool Alembic_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("AlembicTests.Scratch"));
    File::DeleteDirectoryTree(Root);

    TEST_SECTION(TEXT("Blender's Alembic export, its Ogawa tree as write_alembic_fixtures.py walks it: every group's children and every data block's bytes"));
    {
        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(GetAlembicFixturePath(TEXT("blender_scene.json")), Expected));

        FOgawaArchive Archive;
        FString       Error;
        TEST_EXPECT(Archive.Open(GetAlembicFixturePath(TEXT("blender_scene.abc")), Error));
        TEST_EXPECT(Archive.IsFrozen() == Expected.Find(TEXT("frozen"))->GetBoolOr(false) && Archive.GetVersion() == Expected.Find(TEXT("version"))->GetInt64Or(-1));
        TEST_EXPECT(Archive.GetSize() == static_cast<uint64>(Expected.Find(TEXT("size"))->GetInt64Or(-1)));

        FString Difference;
        TEST_EXPECT(MatchesTree(Archive, Archive.GetRoot(), *Expected.Find(TEXT("root")), Difference));
        if (!Difference.IsEmpty())
        {
            LOG_ERROR("%s", *Difference);
        }

        // The root's last child, the archive's indexed metadata, read in part matches the same bytes read whole
        TArray<FOgawaChild> Children;
        TArray64<uint8>     Whole;
        uint8               Piece[16] = {};
        TEST_EXPECT(Archive.ReadGroup(Archive.GetRoot(), Children, Error) && Children.Size() == 6 && Children.Last().bData);
        TEST_EXPECT(Archive.ReadData(Children.Last(), Whole, Error) && Whole.Size() > 40);
        TEST_EXPECT(Archive.ReadData(Children.Last(), 24, sizeof(Piece), Piece, Error) && Memory::Memcmp(Piece, Whole.Data() + 24, sizeof(Piece)) == 0);
    }

    TEST_SECTION(TEXT("Archives built here: nested groups, empty groups and data blocks at offset 0, an empty data block, an unfinished archive and parts of a block"));
    {
        TArray<uint8> Bytes = MakeHeader(0, 0x00);
        const uint64  Five  = AppendData(Bytes, { 1, 2, 3, 4, 5 });
        const uint64  None  = AppendData(Bytes, {});
        const uint64  Inner = AppendGroup(Bytes, { Five, DATA_FLAG, 0 });
        const uint64  Empty = AppendGroup(Bytes, {});
        SetRoot(Bytes, AppendGroup(Bytes, { Inner, None, Empty, Five }));

        FOgawaArchive Archive;
        FString       Error;
        TEST_EXPECT(OpenBytes(Root + TEXT("/built.abc"), Bytes, Archive, Error));
        TEST_EXPECT(!Archive.IsFrozen() && Archive.GetVersion() == 1 && Archive.GetSize() == static_cast<uint64>(Bytes.Size()));

        TArray<FOgawaChild> Children;
        TEST_EXPECT(Archive.ReadGroup(Archive.GetRoot(), Children, Error) && Children.Size() == 4);
        if (Children.Size() == 4)
        {
            TEST_EXPECT(!Children[0].bData && Children[0].Offset == Inner && Children[1].bData && Children[2].Offset == Empty && Children[3].bData && Children[3].Offset == (Five & ~DATA_FLAG));

            TArray<FOgawaChild> Nested;
            TEST_EXPECT(Archive.ReadGroup(Children[0], Nested, Error) && Nested.Size() == 3 && Nested[0].bData && Nested[1].bData && Nested[1].Offset == 0 && !Nested[2].bData && Nested[2].Offset == 0);

            TArray<FOgawaChild> NoChildren;
            TEST_EXPECT(Archive.ReadGroup(Children[2], NoChildren, Error) && NoChildren.IsEmpty());
            TEST_EXPECT(Nested.Size() == 3 && Archive.ReadGroup(Nested[2], NoChildren, Error) && NoChildren.IsEmpty());

            TArray64<uint8> Data;
            uint64        Size = 1;
            TEST_EXPECT(Archive.ReadData(Children[3], Data, Error) && Data == TArray64<uint8>({ 1, 2, 3, 4, 5 }));
            TEST_EXPECT(Archive.GetDataSize(Children[1], Size, Error) && Size == 0 && Archive.ReadData(Children[1], Data, Error) && Data.IsEmpty());
            TEST_EXPECT(Nested.Size() == 3 && Archive.GetDataSize(Nested[1], Size, Error) && Size == 0 && Archive.ReadData(Nested[1], Data, Error) && Data.IsEmpty());

            uint8 Part[3] = {};
            TEST_EXPECT(Archive.ReadData(Children[3], 1, 3, Part, Error) && Part[0] == 2 && Part[1] == 3 && Part[2] == 4);
            TEST_EXPECT(Archive.ReadData(Children[3], 5, 0, Part, Error));
            TEST_EXPECT(!Archive.ReadData(Children[3], 4, 2, Part, Error) && !Error.IsEmpty());
            TEST_EXPECT(!Archive.ReadData(Children[3], 6, 0, Part, Error));
            TEST_EXPECT(!Archive.ReadData(Children[3], 1, ~0ull, Part, Error));
            TEST_EXPECT(!Archive.ReadData(Children[1], 0, 1, Part, Error));

            // A group read as data, or data read as a group, is refused
            TEST_EXPECT(!Archive.ReadGroup(Children[3], NoChildren, Error) && !Archive.GetDataSize(Children[0], Size, Error) && !Archive.ReadData(Children[0], Data, Error));
        }
    }

    TEST_SECTION(TEXT("Files that aren't Ogawa archives: an HDF5 Alembic archive, which is refused by name, other files, short ones and missing ones"));
    {
        FOgawaArchive Archive;
        FString       Error;

        TArray<uint8> HDF5 = { 0x89, 'H', 'D', 'F', '\r', '\n', 0x1A, '\n' };
        HDF5.Resize(512);
        TEST_EXPECT(!OpenBytes(Root + TEXT("/hdf5.abc"), HDF5, Archive, Error) && Error.Contains(TEXT("HDF5")));
        HDF5.Resize(8);
        TEST_EXPECT(!OpenBytes(Root + TEXT("/hdf5_short.abc"), HDF5, Archive, Error) && Error.Contains(TEXT("HDF5")));
        TEST_EXPECT(FOgawaArchive::IsHDF5(HDF5.Data(), 8) && !FOgawaArchive::IsHDF5(HDF5.Data(), 7) && !FOgawaArchive::IsOgawa(HDF5.Data(), 8));

        TArray<uint8> Other = MakeHeader(16);
        Other[4] = 'b';
        AppendUInt64(Other, 0);
        TEST_EXPECT(!OpenBytes(Root + TEXT("/other.abc"), Other, Archive, Error) && Error.Contains(TEXT("isn't an Ogawa")));

        TArray<uint8> Short = MakeHeader(16);
        Short.Resize(12);
        TEST_EXPECT(!OpenBytes(Root + TEXT("/short.abc"), Short, Archive, Error) && Error.Contains(TEXT("too short")));
        TEST_EXPECT(!OpenBytes(Root + TEXT("/empty.abc"), {}, Archive, Error) && Error.Contains(TEXT("too short")));
        TEST_EXPECT(!Archive.Open(Root + TEXT("/missing.abc"), Error) && Error.Contains(TEXT("can't be opened")));

        // Versions other than 1, among them 1 written little-endian
        const uint16 Versions[] = { 0, 2, 256 };
        for (uint16 Version : Versions)
        {
            TArray<uint8> Header = MakeHeader(16, 0xFF, Version);
            AppendUInt64(Header, 0);
            TEST_EXPECT(!OpenBytes(Root + TEXT("/version.abc"), Header, Archive, Error) && Error.Contains(TEXT("only version 1")));
        }

        // Only the header: the root group it points at is missing
        TEST_EXPECT(!OpenBytes(Root + TEXT("/header_only.abc"), MakeHeader(16), Archive, Error) && Error.Contains(TEXT("root group")));
    }

    TEST_SECTION(TEXT("Damaged archives: offsets outside the file or inside the header, a child table or a data block running past the end, and offsets that would wrap around"));
    {
        FOgawaArchive Archive;
        FString       Error;

        TArray<uint8> Bytes = MakeHeader(0);
        SetRoot(Bytes, AppendGroup(Bytes, {}));
        TEST_EXPECT(OpenBytes(Root + TEXT("/empty_root.abc"), Bytes, Archive, Error));

        const uint64 RootOffsets[] = { 8, 4096, ~0ull - 4, 0 };
        for (uint64 RootOffset : RootOffsets)
        {
            TArray<uint8> Damaged = Bytes;
            SetRoot(Damaged, RootOffset);
            TEST_EXPECT(!OpenBytes(Root + TEXT("/bad_root.abc"), Damaged, Archive, Error) && Error.Contains(TEXT("root group")));
        }

        // A child table of more entries than the file holds, then children outside the file, inside the header and wrapping around
        TArray<FOgawaChild> Children;
        Bytes = MakeHeader(0);
        SetRoot(Bytes, AppendGroup(Bytes, { 0 }));
        Bytes[16] = 9;
        TEST_EXPECT(OpenBytes(Root + TEXT("/long_table.abc"), Bytes, Archive, Error) && !Archive.ReadGroup(Archive.GetRoot(), Children, Error) && Error.Contains(TEXT("runs past")));

        const uint64 ChildEntries[] = { 4096, 4, DATA_FLAG | 4096, DATA_FLAG | 9, ~DATA_FLAG };
        for (uint64 Entry : ChildEntries)
        {
            TArray<uint8> Damaged = MakeHeader(0);
            SetRoot(Damaged, AppendGroup(Damaged, { Entry }));
            TEST_EXPECT(OpenBytes(Root + TEXT("/bad_child.abc"), Damaged, Archive, Error) && !Archive.ReadGroup(Archive.GetRoot(), Children, Error) && Error.Contains(TEXT("outside")));
        }

        // The file's last block, a data block whose size runs past its end by one byte and by a size that would wrap around
        const uint64 DataSizes[] = { 4, ~0ull };
        for (uint64 DataSize : DataSizes)
        {
            TArray<uint8> Damaged = MakeHeader(16);
            AppendGroup(Damaged, { 32 | DATA_FLAG });
            TEST_EXPECT(AppendData(Damaged, { 1, 2, 3 }) == (32 | DATA_FLAG));
            Memory::Memcpy(Damaged.Data() + 32, &DataSize, sizeof(DataSize));

            TArray64<uint8> Read;
            uint64        Size = 0;
            TEST_EXPECT(OpenBytes(Root + TEXT("/bad_data.abc"), Damaged, Archive, Error) && Archive.ReadGroup(Archive.GetRoot(), Children, Error) && Children.Size() == 1);
            TEST_EXPECT(Children.Size() == 1 && !Archive.GetDataSize(Children[0], Size, Error) && Size == 0 && Error.Contains(TEXT("runs past")));
            TEST_EXPECT(Children.Size() == 1 && !Archive.ReadData(Children[0], Read, Error) && Read.IsEmpty());
        }

        // Blocks a caller names by hand that lie outside the file
        TEST_EXPECT(OpenBytes(Root + TEXT("/empty_root.abc"), MakeHeader(16) + TArray<uint8>({ 0, 0, 0, 0, 0, 0, 0, 0 }), Archive, Error));
        uint64 Size = 0;
        TEST_EXPECT(!Archive.ReadGroup({ ~DATA_FLAG, false }, Children, Error) && !Archive.GetDataSize({ 4096, true }, Size, Error));
    }

#if PLATFORM_WINDOWS
    TEST_SECTION(TEXT("An archive past 4 GB, in a sparse file: the root group, a nested group and a data block all lie beyond the first 4 GB"));
    {
        static constexpr uint64 GigaByte  = 1024ull * 1024ull * 1024ull;
        static constexpr uint64 FileSize  = 5 * GigaByte;
        static constexpr uint64 RootAt    = 4 * GigaByte + 4096;
        static constexpr uint64 NestedAt  = 4 * GigaByte + 512 * 1024 * 1024;
        static constexpr uint64 DataAt    = FileSize - 64;

        TArray<uint8> Header = MakeHeader(RootAt, 0xFF, 1);
        TArray<uint8> RootGroup;
        AppendUInt64(RootGroup, 2);
        AppendUInt64(RootGroup, NestedAt);
        AppendUInt64(RootGroup, DataAt | DATA_FLAG);
        TArray<uint8> Nested;
        AppendUInt64(Nested, 1);
        AppendUInt64(Nested, DataAt | DATA_FLAG);
        TArray<uint8> Data;
        AppendUInt64(Data, 8);
        Data.Append({ 'p', 'a', 's', 't', ' ', '4', 'G', 'B' });

        const FString Filename = Root + TEXT("/sparse.abc");
        File::CreateDirectoryTree(Root);
        TEST_EXPECT(WriteSparseFile(Filename, FileSize, { 0, RootAt, NestedAt, DataAt }, { Header, RootGroup, Nested, Data }));

        FOgawaArchive Archive;
        FString       Error;
        TEST_EXPECT(Archive.Open(Filename, Error) && Archive.GetSize() == FileSize && Archive.GetRoot().Offset == RootAt);

        TArray<FOgawaChild> Children;
        TArray<FOgawaChild> Inside;
        TArray64<uint8>     Bytes;
        TEST_EXPECT(Archive.ReadGroup(Archive.GetRoot(), Children, Error) && Children.Size() == 2 && Children[0].Offset == NestedAt && Children[1].Offset == DataAt);
        TEST_EXPECT(Children.Size() == 2 && Archive.ReadGroup(Children[0], Inside, Error) && Inside.Size() == 1 && Archive.ReadData(Inside[0], Bytes, Error));
        TEST_EXPECT(Bytes.Size() == 8 && Memory::Memcmp(Bytes.Data(), "past 4GB", 8) == 0);

        // The data block is the last bytes of the file, so one byte more is refused
        TEST_EXPECT(Inside.Size() == 1 && !Archive.ReadData(Inside[0], 1, 8, Bytes.Data(), Error));
    }
#endif

    File::DeleteDirectoryTree(Root);
    TEST_END();
}

// Alembic archives checked against Blender's exports in three ways: what Blender was asked to write (the frame range, frame rate and
// samples a frame, and the objects), the archive as write_alembic_fixtures.py reads Alembic's layout in Python, and Alembic's own time
// sampling tests (AbcCoreAbstract/Tests/TestTimeSampling.cpp), whose samplings are checked here against the same rules. Layered and
// damaged archives are built here, as Alembic's Ogawa back end lays an archive out

static const CHAR_T* const DATA_TYPE_NAMES[] = { TEXT("bool"), TEXT("uint8"), TEXT("int8"), TEXT("uint16"), TEXT("int16"), TEXT("uint32"), TEXT("int32"), TEXT("uint64"),
                                               TEXT("int64"), TEXT("float16"), TEXT("float32"), TEXT("float64"), TEXT("string"), TEXT("wstring") };
static const CHAR_T* const PROPERTY_TYPE_NAMES[] = { TEXT("compound"), TEXT("scalar"), TEXT("array") };

static FString ToHex(const uint8* Bytes, int32 Count)
{
    static constexpr const CHAR_T* Digits = TEXT("0123456789abcdef");
    FString Hex;
    for (int32 Index = 0; Index < Count; ++Index)
    {
        Hex.Append(Digits[Bytes[Index] >> 4]);
        Hex.Append(Digits[Bytes[Index] & 15]);
    }

    return Hex;
}

// Metadata against a JSON object of the same keys, values and order
static bool MatchesMetaData(const FAlembicMetaData& MetaData, const FJsonValue& Expected)
{
    if (MetaData.Num() != Expected.NumMembers())
    {
        return false;
    }

    for (int32 Index = 0; Index < MetaData.Num(); ++Index)
    {
        if (MetaData.GetKey(Index) != Expected.GetMemberName(Index) || MetaData.GetValue(Index) != Expected.GetMemberValue(Index).GetStringOr(TEXT("\x01")))
        {
            return false;
        }
    }

    return true;
}

static bool MatchesProperties(const FAlembicArchive& Archive, int32 Compound, const FJsonValue& Expected, FString& OutDifference)
{
    const FAlembicProperty& Parent = Archive.GetProperty(Compound);
    if (Parent.Children.Size() != Expected.Num())
    {
        OutDifference = FString::Printf(TEXT("a compound of '%s' has %d properties where %d are expected"), *Archive.GetFullName(Parent.Object), Parent.Children.Size(), Expected.Num());
        return false;
    }

    for (int32 Index = 0; Index < Expected.Num(); ++Index)
    {
        const FAlembicProperty& Property = Archive.GetProperty(Parent.Children[Index]);
        const FJsonValue&       Wanted   = Expected[Index];
        bool bMatches = Property.Name == Wanted.Find(TEXT("name"))->GetStringOr(TEXT("")) && Property.Parent == Compound && Property.Object == Parent.Object &&
                        FString(PROPERTY_TYPE_NAMES[static_cast<int32>(Property.Type)]) == Wanted.Find(TEXT("type"))->GetStringOr(TEXT("")) &&
                        MatchesMetaData(Property.MetaData, *Wanted.Find(TEXT("metadata")));
        if (bMatches && Property.Type != EAlembicPropertyType::Compound)
        {
            bMatches = FString(DATA_TYPE_NAMES[static_cast<int32>(Property.DataType)]) == Wanted.Find(TEXT("pod"))->GetStringOr(TEXT("")) &&
                       Property.Extent == Wanted.Find(TEXT("extent"))->GetInt64Or(-1) && Property.bScalarLike == Wanted.Find(TEXT("scalar_like"))->GetBoolOr(false) &&
                       Property.bHomogeneous == Wanted.Find(TEXT("homogeneous"))->GetBoolOr(false) && Property.NumSamples == Wanted.Find(TEXT("samples"))->GetInt64Or(-1) &&
                       Property.FirstChangedIndex == static_cast<uint32>(Wanted.Find(TEXT("first_changed"))->GetInt64Or(-1)) &&
                       Property.LastChangedIndex == static_cast<uint32>(Wanted.Find(TEXT("last_changed"))->GetInt64Or(-1)) &&
                       Property.TimeSampling == Wanted.Find(TEXT("time_sampling"))->GetInt64Or(-1);
        }

        if (!bMatches)
        {
            OutDifference = FString::Printf(TEXT("property '%s' of '%s' differs"), *Property.Name, *Archive.GetFullName(Parent.Object));
            return false;
        }

        if (Property.Type == EAlembicPropertyType::Compound && !MatchesProperties(Archive, Parent.Children[Index], *Wanted.Find(TEXT("properties")), OutDifference))
        {
            return false;
        }
    }

    return true;
}

static bool MatchesObject(const FAlembicArchive& Archive, int32 ObjectIndex, const FJsonValue& Expected, FString& OutDifference)
{
    const FAlembicObject& Object   = Archive.GetObjectAt(ObjectIndex);
    const FJsonValue&     Children = *Expected.Find(TEXT("children"));
    const FJsonValue*     Hash     = Expected.Find(TEXT("properties_hash"));
    const bool bMatches = Object.Name == Expected.Find(TEXT("name"))->GetStringOr(TEXT("")) && Archive.GetFullName(ObjectIndex) == Expected.Find(TEXT("full_name"))->GetStringOr(TEXT("")) &&
                          MatchesMetaData(Object.MetaData, *Expected.Find(TEXT("metadata"))) && Object.Children.Size() == Children.Num() && Object.bHashes == (Hash != nullptr) &&
                          (!Hash || (ToHex(Object.PropertiesHash, 16) == Hash->GetStringOr(TEXT("")) && ToHex(Object.ChildrenHash, 16) == Expected.Find(TEXT("children_hash"))->GetStringOr(TEXT(""))));
    if (!bMatches)
    {
        OutDifference = FString::Printf(TEXT("object '%s' differs"), *Archive.GetFullName(ObjectIndex));
        return false;
    }

    const FAlembicProperty& Top = Archive.GetProperty(Object.Properties);
    if (Top.Object != ObjectIndex || Top.Parent != -1 || !Top.Name.IsEmpty() || Top.Type != EAlembicPropertyType::Compound || !MatchesProperties(Archive, Object.Properties, *Expected.Find(TEXT("properties")), OutDifference))
    {
        OutDifference = OutDifference.IsEmpty() ? FString::Printf(TEXT("the top compound of '%s' differs"), *Archive.GetFullName(ObjectIndex)) : OutDifference;
        return false;
    }

    for (int32 Index = 0; Index < Children.Num(); ++Index)
    {
        if (Archive.GetObjectAt(Object.Children[Index]).Parent != ObjectIndex || !MatchesObject(Archive, Object.Children[Index], Children[Index], OutDifference))
        {
            OutDifference = OutDifference.IsEmpty() ? FString::Printf(TEXT("a child of '%s' differs"), *Archive.GetFullName(ObjectIndex)) : OutDifference;
            return false;
        }
    }

    return true;
}

// The archive against write_alembic_fixtures.py's reading of Alembic's layout
static bool MatchesReading(const FAlembicArchive& Archive, const FJsonValue& Expected, FString& OutDifference)
{
    const FAlembicLayer& Layer     = Archive.GetLayer(0);
    const FJsonValue&    Samplings = *Expected.Find(TEXT("time_samplings"));
    const FJsonValue&    Indexed   = *Expected.Find(TEXT("indexed_metadata"));
    if (Layer.FileVersion != Expected.Find(TEXT("file_version"))->GetInt64Or(-1) || Archive.GetLibraryVersion() != Expected.Find(TEXT("library_version"))->GetInt64Or(-1) ||
        !MatchesMetaData(Archive.GetMetaData(), *Expected.Find(TEXT("metadata"))) || Archive.GetNumTimeSamplings() != Samplings.Num() || Layer.IndexedMetaData.Size() != Indexed.Num())
    {
        OutDifference = FString(TEXT("the versions, metadata or the counts of time samplings or indexed metadata differ"));
        return false;
    }

    for (int32 Index = 0; Index < Samplings.Num(); ++Index)
    {
        const FAlembicTimeSampling& Sampling = Archive.GetTimeSampling(Index);
        const FJsonValue&           Wanted   = Samplings[Index];
        const FJsonValue&           Times    = *Wanted.Find(TEXT("times"));
        const FString               Type     = Wanted.Find(TEXT("type"))->GetStringOr(TEXT(""));
        bool bMatches = Archive.GetMaxSamples(Index) == static_cast<uint32>(Wanted.Find(TEXT("max_samples"))->GetInt64Or(-1)) && Sampling.GetTimes().Size() == Times.Num() &&
                        ((Type == TEXT("uniform") && Sampling.GetType() == EAlembicTimeSamplingType::Uniform) || (Type == TEXT("cyclic") && Sampling.GetType() == EAlembicTimeSamplingType::Cyclic) ||
                         (Type == TEXT("acyclic") && Sampling.GetType() == EAlembicTimeSamplingType::Acyclic)) &&
                        (Type == TEXT("acyclic") || Sampling.GetTimePerCycle() == Wanted.Find(TEXT("time_per_cycle"))->GetDoubleOr(-1.0));
        for (int32 Time = 0; bMatches && Time < Times.Num(); ++Time)
        {
            bMatches = Sampling.GetTimes()[Time] == Times[Time].GetDoubleOr(-1.0);
        }

        if (!bMatches)
        {
            OutDifference = FString::Printf(TEXT("time sampling %d differs"), Index);
            return false;
        }
    }

    for (int32 Index = 0; Index < Indexed.Num(); ++Index)
    {
        if (!MatchesMetaData(Layer.IndexedMetaData[Index], Indexed[Index]))
        {
            OutDifference = FString::Printf(TEXT("indexed metadata %d differs"), Index);
            return false;
        }
    }

    return MatchesObject(Archive, 0, *Expected.Find(TEXT("top")), OutDifference);
}

// Alembic's own checks of a time sampling: every sample's time finds that sample as its floor, ceiling and nearest; a quarter of the way
// to the next sample still floors and rounds to it and ceils to the next; a quarter of the way back floors to the one before and ceils
// and rounds to it; and samples a cycle apart lie a cycle apart
static bool PassesAlembicChecks(const FAlembicTimeSampling& Sampling, uint32 NumSamples, FString& OutDifference)
{
    const uint32 PerCycle = static_cast<uint32>(Sampling.GetTimes().Size());
    for (uint32 Index = 0; Index < NumSamples; ++Index)
    {
        const double Time      = Sampling.GetSampleTime(Index);
        const double Over      = Index + 1 < NumSamples ? (Sampling.GetSampleTime(Index + 1) - Time) / 4.0 : 0.01;
        const double Under     = Index > 0 ? (Time - Sampling.GetSampleTime(Index - 1)) / 4.0 : 0.01;
        const uint32 Before    = Index > 0 ? Index - 1 : Index;
        const uint32 After     = Index + 1 < NumSamples ? Index + 1 : Index;
        const bool   bOnSample = Sampling.GetFloorSample(Time, NumSamples).Index == Index && Sampling.GetCeilSample(Time, NumSamples).Index == Index && Sampling.GetNearSample(Time, NumSamples).Index == Index;
        const bool   bOver     = Sampling.GetFloorSample(Time + Over, NumSamples).Index == Index && Sampling.GetCeilSample(Time + Over, NumSamples).Index == After && Sampling.GetNearSample(Time + Over, NumSamples).Index == Index;
        const bool   bUnder    = Sampling.GetFloorSample(Time - Under, NumSamples).Index == Before && Sampling.GetCeilSample(Time - Under, NumSamples).Index == Index && Sampling.GetNearSample(Time - Under, NumSamples).Index == Index;
        const bool   bCycle    = Sampling.GetType() == EAlembicTimeSamplingType::Acyclic || Index <= PerCycle ||
                                 std::fabs(Time - Sampling.GetSampleTime(Index - PerCycle) - Sampling.GetTimePerCycle()) <= 0.00001;
        if (!bOnSample || !bOver || !bUnder || !bCycle)
        {
            OutDifference = FString::Printf(TEXT("sample %u at %.9g: on %d, over %d, under %d, cycle %d"), Index, Time, bOnSample, bOver, bUnder, bCycle);
            return false;
        }
    }

    return true;
}

static FAlembicTimeSampling MakeSampling(double TimePerCycle, TArray<double> Times)
{
    FAlembicTimeSampling Sampling;
    FString              Error;
    Sampling.Set(TimePerCycle, ::Move(Times), Error);
    return Sampling;
}

static FString WriteLayer(const FString& Filename, const FTestArchive& Archive)
{
    static int32  Counter = 0;
    const FString Unique  = FString::Printf(TEXT("%s.%d.abc"), *Filename, Counter++);
    TestFile::WriteBytes(Unique, WriteArchive(Archive));
    return Unique;
}

static bool OpenArchive(const FString& Filename, const FTestArchive& Archive, FAlembicArchive& OutArchive, FString& OutError)
{
    return OutArchive.Open(WriteLayer(Filename, Archive), OutError);
}

// An archive whose top object holds a chain of Depth objects named "a", each the parent of the next, written from the last on so that any
// depth fits the stack
static TArray<uint8> WriteChain(int32 Depth)
{
    TArray<uint8> Bytes = MakeHeader(0);
    uint64        Entry = 0;
    for (int32 Level = Depth; Level >= 0; --Level)
    {
        TArray<uint8> Headers;
        if (Level < Depth)
        {
            AppendObjectHeader(Headers, TEXT("a"), FString(), -1);
        }

        Headers.Resize(Headers.Size() + 32);
        const uint64 HeadersEntry = AppendData(Bytes, Headers);
        Entry = Level < Depth ? AppendGroup(Bytes, { 0, Entry, HeadersEntry }) : AppendGroup(Bytes, { 0, HeadersEntry });
    }

    TArray<uint8> Samplings;
    AppendUInt32(Samplings, 1);
    AppendDouble(Samplings, 1.0);
    AppendUInt32(Samplings, 1);
    AppendDouble(Samplings, 0.0);
    const uint64 Version = AppendData(Bytes, { 0, 0, 0, 0 });
    const uint64 Library = AppendData(Bytes, { 0x33, 0x2A, 0, 0 });
    const uint64 Times   = AppendData(Bytes, Samplings);
    SetRoot(Bytes, AppendGroup(Bytes, { Version, Library, Entry, DATA_FLAG, Times, DATA_FLAG }));
    return Bytes;
}

static TArray<FString> GetChildNames(const FAlembicArchive& Archive, int32 Object)
{
    TArray<FString> Names;
    for (int32 Child : Archive.GetObjectAt(Object).Children)
    {
        Names.Add(Archive.GetObjectAt(Child).Name);
    }

    return Names;
}

static TArray<FString> GetPropertyNames(const FAlembicArchive& Archive, int32 Compound)
{
    TArray<FString> Names;
    for (int32 Child : Archive.GetProperty(Compound).Children)
    {
        Names.Add(Archive.GetProperty(Child).Name);
    }

    return Names;
}

static int32 FindPath(const FAlembicArchive& Archive, const CHAR_T* Object, const CHAR_T* Compound, const CHAR_T* Property)
{
    const int32 ObjectIndex   = Archive.FindObject(Object);
    const int32 CompoundIndex = ObjectIndex >= 0 ? Archive.FindProperty(Archive.GetObjectAt(ObjectIndex).Properties, Compound) : -1;
    return CompoundIndex >= 0 ? Archive.FindProperty(CompoundIndex, Property) : -1;
}

bool AlembicArchive_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("AlembicArchiveTests.Scratch"));
    File::DeleteDirectoryTree(Root);

    TEST_SECTION(TEXT("Blender's exports as write_alembic_fixtures.py reads Alembic's layout: versions, metadata, time samplings, indexed metadata, and every object and property header"));
    {
        const CHAR_T* const Names[] = { TEXT("blender_scene"), TEXT("blender_subframes"), TEXT("blender_still") };
        for (const CHAR_T* Name : Names)
        {
            FJsonValue      Expected;
            FAlembicArchive Archive;
            FString         Error;
            FString         Difference;
            TEST_EXPECT(Json::LoadFromFile(GetAlembicFixturePath(FString(Name) + TEXT(".json")), Expected));
            TEST_EXPECT(Archive.Open(GetAlembicFixturePath(FString(Name) + TEXT(".abc")), Error) && Archive.GetWarnings().IsEmpty());
            TEST_EXPECT(Archive.GetNumLayers() == 1 && MatchesReading(Archive, *Expected.Find(TEXT("alembic")), Difference));
            if (!Error.IsEmpty() || !Difference.IsEmpty())
            {
                LOG_ERROR("%s: %s%s", Name, *Error, *Difference);
            }
        }
    }

    TEST_SECTION(TEXT("Blender's exports against what Blender was asked to write: objects, frame rates, frame ranges, sub-frame samples as cyclic time samplings, and the time range"));
    {
        FJsonValue      Expected;
        FAlembicArchive Archive;
        FString         Error;
        TEST_EXPECT(Json::LoadFromFile(GetAlembicFixturePath(TEXT("blender_scene.json")), Expected) && Archive.Open(GetAlembicFixturePath(TEXT("blender_scene.abc")), Error));

        // Objects are Blender's objects under their parents, each with its mesh data as a child
        const FJsonValue& Meshes = *Expected.Find(TEXT("scene"))->Find(TEXT("meshes"));
        TEST_EXPECT(Archive.GetObjectAt(0).Name == TEXT("ABC") && Archive.GetFullName(0) == TEXT("/") && Archive.FindObject(TEXT("/Camera")) >= 0 && Meshes.NumMembers() == 2);
        for (int32 Index = 0; Index < Meshes.NumMembers(); ++Index)
        {
            const FString Path  = Meshes.GetMemberName(Index) == TEXT("Sphere") ? FString(TEXT("/Cube/Sphere")) : FString(TEXT("/")) + Meshes.GetMemberName(Index);
            const int32   Xform = Archive.FindObject(Path);
            const int32   Shape = Xform >= 0 ? Archive.FindChild(Xform, Meshes.GetMemberValue(Index).GetStringOr(TEXT(""))) : -1;
            TEST_EXPECT(Xform >= 0 && Archive.GetObjectAt(Xform).MetaData.Get(TEXT("schema")) == TEXT("AbcGeom_Xform_v3"));
            TEST_EXPECT(Shape >= 0 && Archive.GetObjectAt(Shape).MetaData.Get(TEXT("schema")) == TEXT("AbcGeom_PolyMesh_v1") && Archive.GetObjectAt(Shape).Parent == Xform);
        }

        // Frames 1 to 10 at 24 fps: one sample a frame from frame 1, and the moving cube's transform has one a frame, each different
        const FAlembicArchiveInfo Info = Archive.GetInfo();
        TEST_EXPECT(Info.Application == TEXT("Blender") && Archive.GetMetaData().Get(TEXT("FramesPerTimeUnit")) == TEXT("24.000000") && Info.LibraryVersion >= 10800);
        TEST_EXPECT(Archive.GetNumTimeSamplings() == 2 && Archive.GetTimeSampling(0).GetType() == EAlembicTimeSamplingType::Uniform && Archive.GetTimeSampling(0).GetTimes()[0] == 0.0);
        TEST_EXPECT(Archive.GetNumTimeSamplings() == 2 && Archive.GetTimeSampling(1).GetType() == EAlembicTimeSamplingType::Uniform && std::fabs(Archive.GetTimeSampling(1).GetTimePerCycle() - 1.0 / 24.0) < 1.0e-12);
        TEST_EXPECT(Archive.GetNumTimeSamplings() == 2 && std::fabs(Archive.GetTimeSampling(1).GetTimes()[0] - 1.0 / 24.0) < 1.0e-12 && Archive.GetMaxSamples(1) == 10);

        const int32 Vals = FindPath(Archive, TEXT("/Cube"), TEXT(".xform"), TEXT(".vals"));
        TEST_EXPECT(Vals >= 0 && Archive.GetProperty(Vals).NumSamples == 10 && Archive.GetProperty(Vals).TimeSampling == 1 && FAlembicArchive::GetNumStoredSamples(Archive.GetProperty(Vals)) == 10);
        TEST_EXPECT(Vals >= 0 && Archive.GetProperty(Vals).Type == EAlembicPropertyType::Scalar && Archive.GetProperty(Vals).DataType == EAlembicDataType::Float64 && Archive.GetProperty(Vals).Extent == 16);

        double Start = 0.0;
        double End   = 0.0;
        TEST_EXPECT(Archive.GetStartAndEndTime(Start, End) && std::fabs(Start - 1.0 / 24.0) < 1.0e-12 && std::fabs(End - 10.0 / 24.0) < 1.0e-12);

        // Frames 1 to 4 at 30 fps with 3 transform and 2 geometry samples a frame spread over the shutter, -0.25 to 0.25 frames
        FAlembicArchive Subframes;
        TEST_EXPECT(Subframes.Open(GetAlembicFixturePath(TEXT("blender_subframes.abc")), Error) && Subframes.GetNumTimeSamplings() == 3);
        for (int32 Index = 1; Index < Subframes.GetNumTimeSamplings() && Subframes.GetNumTimeSamplings() == 3; ++Index)
        {
            const FAlembicTimeSampling& Sampling = Subframes.GetTimeSampling(Index);
            const int32                 PerFrame = Index == 1 ? 3 : 2;
            bool bTimes = Sampling.GetType() == EAlembicTimeSamplingType::Cyclic && Sampling.GetTimes().Size() == PerFrame && std::fabs(Sampling.GetTimePerCycle() - 1.0 / 30.0) < 1.0e-12;
            for (int32 Sample = 0; bTimes && Sample < PerFrame; ++Sample)
            {
                bTimes = std::fabs(Sampling.GetTimes()[Sample] - (1.0 - 0.25 + Sample * 0.5 / PerFrame) / 30.0) < 1.0e-12;
            }

            TEST_EXPECT(bTimes);
        }

        const int32 SubVals = FindPath(Subframes, TEXT("/Cube"), TEXT(".xform"), TEXT(".vals"));
        TEST_EXPECT(Subframes.GetNumTimeSamplings() == 3 && Subframes.GetMaxSamples(1) == 12);
        TEST_EXPECT(SubVals >= 0 && Subframes.GetProperty(SubVals).NumSamples == 12 && Subframes.GetProperty(SubVals).TimeSampling == 1);
        TEST_EXPECT(Subframes.GetStartAndEndTime(Start, End) && std::fabs(Start - 0.75 / 30.0) < 1.0e-12 && std::fabs(End - (4.0 + 0.25 - 0.5 / 3.0) / 30.0) < 1.0e-12);

        // The cube holds still before frame 1, so its first two transform samples, at frames 0.75 and 0.92, are the same and stored once
        TEST_EXPECT(SubVals >= 0 && Subframes.GetProperty(SubVals).FirstChangedIndex == 2 && FAlembicArchive::GetNumStoredSamples(Subframes.GetProperty(SubVals)) == 11);
        TEST_EXPECT(SubVals >= 0 && FAlembicArchive::GetStoredSample(Subframes.GetProperty(SubVals), 1) == 0 && FAlembicArchive::GetStoredSample(Subframes.GetProperty(SubVals), 2) == 1);

        // A single frame: only the default time sampling, which every property uses
        FAlembicArchive Still;
        TEST_EXPECT(Still.Open(GetAlembicFixturePath(TEXT("blender_still.abc")), Error) && Still.GetNumTimeSamplings() == 1 && Still.GetMetaData().Get(TEXT("FramesPerTimeUnit")) == TEXT("25.000000"));
        bool bDefault = Still.GetNumProperties() > 0;
        for (int32 Index = 0; Index < Still.GetNumProperties(); ++Index)
        {
            bDefault = bDefault && Still.GetProperty(Index).TimeSampling == 0;
        }

        TEST_EXPECT(bDefault && Still.GetStartAndEndTime(Start, End) && Start == 0.0 && End == 0.0);
    }

    TEST_SECTION(TEXT("Time samplings against Alembic's own time sampling tests: cyclic, uniform, the default and acyclic samplings, at, just after and just before every sample"));
    {
        struct FCase
        {
            double         TimePerCycle;
            TArray<double> Times;
            uint32         NumSamples;
        };

        const double  Frame     = 1.0 / 24.0;
        const double  StartTime = 1001.0 * Frame;
        TArray<FCase> Cases;
        Cases.Add({ 1.0, { -0.7, -0.1, 0.2 }, 97 });
        Cases.Add({ 3.0 / 48.0, { -1.0 / 48.0, 1.0 / 48.0 }, 43 });
        Cases.Add({ 2.0, { 0.0, 1.0 }, 70 });
        Cases.Add({ Frame, { StartTime - Frame / 4.0, StartTime, StartTime + Frame / 4.0 }, 20 });
        Cases.Add({ Frame, { 0.0 }, 43 });
        Cases.Add({ Frame, { -10.0 / 24.0 }, 57 });
        Cases.Add({ Frame, { 2.0 / 24.0 }, 49 });
        Cases.Add({ 1.0, { 0.0 }, 100 });

        // Alembic's acyclic cases: one sample a frame, and random steps, here steps from a fixed sequence instead
        TArray<double> EveryFrame;
        TArray<double> Uneven;
        double         Time = 0.0;
        for (int32 Index = 0; Index < 79; ++Index)
        {
            EveryFrame.Add(Index * Frame);
            Time += 0.05 + 0.9 * ((Index * 37) % 23) / 23.0;
            Uneven.Add(Time);
        }

        Cases.Add({ FAlembicTimeSampling::AcyclicTimePerCycle, EveryFrame, 44 });
        Cases.Add({ FAlembicTimeSampling::AcyclicTimePerCycle, Uneven, 79 });

        for (int32 Index = 0; Index < Cases.Size(); ++Index)
        {
            FAlembicTimeSampling Sampling;
            FString              Error;
            FString              Difference;
            TEST_EXPECT(Sampling.Set(Cases[Index].TimePerCycle, TArray<double>(Cases[Index].Times), Error));
            TEST_EXPECT(PassesAlembicChecks(Sampling, Cases[Index].NumSamples, Difference));
            if (!Difference.IsEmpty())
            {
                LOG_ERROR("Time sampling case %d: %s", Index, *Difference);
            }
        }

        TEST_EXPECT(MakeSampling(1.0, { -0.7, -0.1, 0.2 }).GetType() == EAlembicTimeSamplingType::Cyclic && MakeSampling(Frame, { 0.0 }).GetType() == EAlembicTimeSamplingType::Uniform);
        TEST_EXPECT(MakeSampling(FAlembicTimeSampling::AcyclicTimePerCycle, { 0.0 }).GetType() == EAlembicTimeSamplingType::Acyclic && FAlembicTimeSampling().GetType() == EAlembicTimeSamplingType::Uniform);
    }

    TEST_SECTION(TEXT("Time samplings at their edges: times within 1e-5 s of a sample, times outside the samples, an acyclic sampling past its stored times, equality, and samplings Alembic refuses"));
    {
        // Uniform at 0.5 s from 1 s, five samples: 1, 1.5, 2, 2.5, 3
        const FAlembicTimeSampling Uniform = MakeSampling(0.5, { 1.0 });
        TEST_EXPECT(Uniform.GetSampleTime(4) == 3.0 && Uniform.GetFloorSample(0.2, 5).Index == 0 && Uniform.GetFloorSample(9.0, 5).Index == 4 && Uniform.GetCeilSample(9.0, 5).Index == 4);
        TEST_EXPECT(Uniform.GetFloorSample(1.999995, 5).Index == 2 && Uniform.GetFloorSample(1.99998, 5).Index == 1 && Uniform.GetFloorSample(2.000005, 5).Index == 2);
        TEST_EXPECT(Uniform.GetCeilSample(1.500005, 5).Index == 1 && Uniform.GetCeilSample(1.50002, 5).Index == 2);
        TEST_EXPECT(Uniform.GetNearSample(1.7, 5).Index == 1 && Uniform.GetNearSample(1.75, 5).Index == 1 && Uniform.GetNearSample(1.8, 5).Index == 2);
        TEST_EXPECT(Uniform.GetFloorSample(5.0, 0).Index == 0 && Uniform.GetCeilSample(5.0, 0).Index == 0 && Uniform.GetNearSample(5.0, 0).Index == 0);
        TEST_EXPECT(Uniform.GetFloorSample(std::nan(""), 5).Index == 0 && Uniform.GetCeilSample(std::nan(""), 5).Index == 0 && Uniform.GetNearSample(std::nan(""), 5).Index == 0);

        // Cyclic: 0.25, 0.5 and 0.75 s each second; a time a hair before a cycle starts belongs to it
        const FAlembicTimeSampling Cyclic = MakeSampling(1.0, { 0.25, 0.5, 0.75 });
        TEST_EXPECT(Cyclic.GetSampleTime(4) == 1.5 && Cyclic.GetSampleTime(6) == 2.25);
        TEST_EXPECT(Cyclic.GetFloorSample(1.0, 7).Index == 2 && Cyclic.GetFloorSample(1.3, 7).Index == 3 && Cyclic.GetFloorSample(1.249995, 7).Index == 3 && Cyclic.GetFloorSample(2.0, 7).Index == 5);
        TEST_EXPECT(Cyclic.GetCeilSample(1.3, 7).Index == 4 && Cyclic.GetNearSample(1.0, 7).Index == 2 && Cyclic.GetFloorSample(3.0, 7).Index == 6);

        // Acyclic: a sample exactly on the time wins over one within the tolerance after it; past the stored times takes the last
        const FAlembicTimeSampling Acyclic = MakeSampling(FAlembicTimeSampling::AcyclicTimePerCycle, { 0.0, 0.1, 0.35, 0.4, 2.0 });
        TEST_EXPECT(Acyclic.GetFloorSample(0.36, 5).Index == 2 && Acyclic.GetFloorSample(0.399995, 5).Index == 3 && Acyclic.GetFloorSample(0.35, 5).Index == 2);
        TEST_EXPECT(Acyclic.GetFloorSample(1.0, 3).Index == 2 && Acyclic.GetCeilSample(0.36, 5).Index == 3 && Acyclic.GetNearSample(1.0, 5).Index == 3);
        TEST_EXPECT(Acyclic.GetSampleTime(10) == 2.0 && Acyclic.GetFloorSample(9.0, 50).Index == 4);
        const FAlembicTimeSampling Close = MakeSampling(FAlembicTimeSampling::AcyclicTimePerCycle, { 0.0, 1.0, 1.000005, 3.0 });
        TEST_EXPECT(Close.GetFloorSample(1.0, 4).Index == 1 && Close.GetFloorSample(1.000001, 4).Index == 2);

        // Equal within 1e-9 s per cycle, and the times exactly
        TEST_EXPECT(MakeSampling(1.0 / 24.0, { 1.0 / 24.0 }) == MakeSampling(1.0 / 24.0 + 1.0e-10, { 1.0 / 24.0 }));
        TEST_EXPECT(!(MakeSampling(1.0 / 24.0, { 1.0 / 24.0 }) == MakeSampling(1.0 / 24.0 + 1.0e-8, { 1.0 / 24.0 })));
        TEST_EXPECT(!(MakeSampling(1.0, { 0.0 }) == MakeSampling(1.0, { 0.5 })) && !(MakeSampling(1.0, { 0.0, 0.5 }) == MakeSampling(1.0, { 0.0 })));

        FAlembicTimeSampling Refused;
        FString              Error;
        TEST_EXPECT(!Refused.Set(1.0, {}, Error) && !Refused.Set(0.0, { 0.0 }, Error) && !Refused.Set(-1.0, { 0.0 }, Error) && !Refused.Set(std::nan(""), { 0.0 }, Error));
        TEST_EXPECT(!Refused.Set(std::numeric_limits<double>::infinity(), { 0.0 }, Error) && !Refused.Set(std::numeric_limits<double>::max(), { 0.0 }, Error));
        TEST_EXPECT(!Refused.Set(1.0, { 0.5, 0.5 }, Error) && !Refused.Set(1.0, { 0.5, 0.25 }, Error) && !Refused.Set(1.0, { 0.0, 1.5 }, Error) && !Refused.Set(1.0, { std::nan("") }, Error));
        TEST_EXPECT(Refused.Set(1.0, { 0.0, 1.0 }, Error) && Refused.Set(FAlembicTimeSampling::AcyclicTimePerCycle, { 0.0, 100.0 }, Error));
    }

    TEST_SECTION(TEXT("Metadata strings as Alembic parses them, and a property's stored samples from its first and last changed samples"));
    {
        const auto Parse = [](const char* Text)
        {
            return FAlembicMetaData::Parse(reinterpret_cast<const uint8*>(Text), std::strlen(Text));
        };

        const FAlembicMetaData Plain = Parse("a=1;b=2");
        TEST_EXPECT(Plain.Num() == 2 && Plain.Get(TEXT("a")) == TEXT("1") && Plain.Get(TEXT("b")) == TEXT("2") && Plain.Get(TEXT("c")).IsEmpty() && !Plain.Find(TEXT("c")));
        TEST_EXPECT(Parse("a=1;a=2").Get(TEXT("a")) == TEXT("1") && Parse("a=1;a=2").Num() == 1);
        TEST_EXPECT(Parse("a=1;b").Num() == 1 && Parse("a;b=1").IsEmpty() && Parse("").IsEmpty() && Parse("a=1;").Num() == 1);
        TEST_EXPECT(Parse("a=1=2;b=3").Get(TEXT("a")) == TEXT("1=2") && Parse("a=1=2;b=3").Get(TEXT("b")) == TEXT("3"));
        TEST_EXPECT(Parse("=x").Num() == 1 && Parse("=x").GetKey(0).IsEmpty() && Parse("=x").GetValue(0) == TEXT("x") && Parse("a=").Get(TEXT("a")).IsEmpty() && Parse("a=").Num() == 1);
        TEST_EXPECT(Parse("a=1;;b=2").Num() == 1 && Parse("z=1;y=2").GetKey(0) == TEXT("z"));

        FAlembicMetaData Merged = Parse("a=1;b=2");
        Merged.AddMissing(Parse("b=9;c=3"));
        Merged.Set(TEXT("a"), TEXT("7"));
        TEST_EXPECT(Merged.Num() == 3 && Merged.Get(TEXT("a")) == TEXT("7") && Merged.Get(TEXT("b")) == TEXT("2") && Merged.Get(TEXT("c")) == TEXT("3"));

        // Many keys, found through a map past the first few: the first value of a repeated key is kept, set and merged ones find theirs
        FString Many;
        for (int32 Key = 0; Key < 200000; ++Key)
        {
            Many += FString::Printf(TEXT("k%d=%d;"), Key, Key);
        }

        Many += TEXT("k5=x;k199999=x;last=1");
        FAlembicMetaData Large = Parse(reinterpret_cast<const char*>(StringCast<UTF8CHAR>(*Many).Get()));
        TEST_EXPECT(Large.Num() == 200001 && Large.Get(TEXT("k5")) == TEXT("5") && Large.Get(TEXT("k40")) == TEXT("40") && Large.Get(TEXT("k199999")) == TEXT("199999") && Large.GetKey(200000) == TEXT("last"));
        TEST_EXPECT(!Large.Find(TEXT("k200000")) && Large.GetKey(32) == TEXT("k32") && Large.GetValue(33) == TEXT("33"));
        Large.Set(TEXT("k7"), TEXT("seven"));
        Large.Set(TEXT("new"), TEXT("2"));
        Large.AddMissing(Parse("k7=7;more=3"));
        TEST_EXPECT(Large.Num() == 200003 && Large.Get(TEXT("k7")) == TEXT("seven") && Large.Get(TEXT("new")) == TEXT("2") && Large.GetKey(200002) == TEXT("more"));

        // One key more than are searched one by one
        FAlembicMetaData Mapped;
        for (int32 Key = 0; Key < 33; ++Key)
        {
            Mapped.Set(FString::Printf(TEXT("k%d"), Key), TEXT("1"));
        }

        TEST_EXPECT(Mapped.Num() == 33 && Mapped.Find(TEXT("k0")) && Mapped.Find(TEXT("k31")) && Mapped.Find(TEXT("k32")) && !Mapped.Find(TEXT("k33")));

        // Repeated samples: before the first change they're sample 0, after the last change the last stored one
        const auto Stored = [](uint32 NumSamples, uint32 First, uint32 Last)
        {
            FAlembicProperty Property;
            Property.NumSamples        = NumSamples;
            Property.FirstChangedIndex = First;
            Property.LastChangedIndex  = Last;
            TArray<uint32> Samples;
            for (uint32 Sample = 0; Sample < NumSamples; ++Sample)
            {
                Samples.Add(FAlembicArchive::GetStoredSample(Property, Sample));
            }

            Samples.Add(FAlembicArchive::GetNumStoredSamples(Property));
            return Samples;
        };

        TEST_EXPECT(Stored(4, 0, 0) == TArray<uint32>({ 0, 0, 0, 0, 1 }) && Stored(5, 1, 4) == TArray<uint32>({ 0, 1, 2, 3, 4, 5 }));
        TEST_EXPECT(Stored(10, 3, 5) == TArray<uint32>({ 0, 0, 0, 1, 2, 3, 3, 3, 3, 3, 4 }) && Stored(1, 1, 0) == TArray<uint32>({ 0, 1 }) && Stored(0, 1, ~0u) == TArray<uint32>({ 0 }));
    }

    TEST_SECTION(TEXT("Layered archives, the strongest first: objects and compounds merge, simple properties are the strongest layer's, prune and replace, shared time samplings and joined metadata"));
    {
        // The weaker layer: /child with cool/cooler and guy/A, /childA/A and /childB/B, and properties on /child
        FTestArchive Base = MakeArchive(TEXT("_ai_Application=Base;shared=one"), 10);
        Base.LibraryVersion = 10709;
        FTestObject Child = MakeObject(TEXT("child"), TEXT("from=base;kind=old"), { MakeObject(TEXT("cool"), FString(), { MakeObject(TEXT("cooler")) }), MakeObject(TEXT("guy"), FString(), { MakeObject(TEXT("A")) }) });
        FTestProperty Geom = MakeProperty(TEXT(".geom"), EAlembicPropertyType::Compound, TEXT("schema=old;keep=1"));
        Geom.Children = { MakeProperty(TEXT("P"), EAlembicPropertyType::Array, FString(), 10, 1), MakeProperty(TEXT("N"), EAlembicPropertyType::Array) };
        Geom.Children[0].Extent = 3;
        Child.Properties = { Geom, MakeProperty(TEXT("visible"), EAlembicPropertyType::Scalar), MakeProperty(TEXT(".empty"), EAlembicPropertyType::Compound, TEXT("tag=base")) };
        Child.Properties[2].Children = { MakeProperty(TEXT("x"), EAlembicPropertyType::Scalar) };
        Base.Top.Children = { Child, MakeObject(TEXT("childA"), FString(), { MakeObject(TEXT("A")) }), MakeObject(TEXT("childB"), FString(), { MakeObject(TEXT("B")) }) };

        // The stronger layer prunes guy, childB and N, replaces cool, changes P's type and makes visible a compound
        FTestArchive Override = MakeArchive(TEXT("shared=two;extra=x"), 20);
        Override.TimesPerCycle.Add(1.0);
        Override.Times.Add({ 0.25, 0.5 });
        Override.MaxSamples.Add(6);
        FTestObject Strong = MakeObject(TEXT("child"), TEXT("from=override;new=1"), { MakeObject(TEXT("guy"), TEXT("prune=1")), MakeObject(TEXT("cool"), TEXT("replace=1"), { MakeObject(TEXT("A")) }) });
        FTestProperty StrongGeom = MakeProperty(TEXT(".geom"), EAlembicPropertyType::Compound, TEXT("schema=new"));
        StrongGeom.Children = { MakeProperty(TEXT("P"), EAlembicPropertyType::Array, FString(), 6, 2), MakeProperty(TEXT("N"), EAlembicPropertyType::Array, TEXT("prune=1")), MakeProperty(TEXT("uv"), EAlembicPropertyType::Array) };
        StrongGeom.Children[0].DataType = static_cast<uint32>(EAlembicDataType::Float64);
        Strong.Properties = { StrongGeom, MakeProperty(TEXT("visible"), EAlembicPropertyType::Compound), MakeProperty(TEXT(".empty"), EAlembicPropertyType::Compound) };
        Strong.Properties[2].Children = { MakeProperty(TEXT("y"), EAlembicPropertyType::Scalar) };
        Override.Top.Children = { Strong, MakeObject(TEXT("childB"), TEXT("prune=1")), MakeObject(TEXT("childD")) };

        const FString BaseFile     = WriteLayer(Root + TEXT("/base"), Base);
        const FString OverrideFile = WriteLayer(Root + TEXT("/override"), Override);

        FAlembicArchive Archive;
        FString         Error;
        TEST_EXPECT(Archive.Open(TArray<FString>({ OverrideFile, BaseFile }), Error) && Archive.GetNumLayers() == 2);
        if (!Error.IsEmpty())
        {
            LOG_ERROR("Layered: %s", *Error);
        }

        const int32 ChildIndex = Archive.FindObject(TEXT("/child"));
        const int32 Cool       = Archive.FindObject(TEXT("/child/cool"));
        TEST_EXPECT(GetChildNames(Archive, 0) == TArray<FString>({ TEXT("child"), TEXT("childA"), TEXT("childD") }));
        TEST_EXPECT(ChildIndex >= 0 && GetChildNames(Archive, ChildIndex) == TArray<FString>({ TEXT("cool") }));
        TEST_EXPECT(Archive.FindObject(TEXT("/child/cool/A")) >= 0 && Archive.FindObject(TEXT("/child/cool/cooler")) < 0 && Archive.FindObject(TEXT("/childA/A")) >= 0);

        // Merged metadata keeps the weaker layer's keys; a replaced object has only the stronger's
        TEST_EXPECT(ChildIndex >= 0 && Archive.GetObjectAt(ChildIndex).MetaData.Get(TEXT("from")) == TEXT("base") && Archive.GetObjectAt(ChildIndex).MetaData.Get(TEXT("new")) == TEXT("1"));
        TEST_EXPECT(Cool >= 0 && Archive.GetObjectAt(Cool).MetaData.Num() == 1 && Archive.GetObjectAt(Cool).MetaData.Get(TEXT("replace")) == TEXT("1"));

        // Hashes stay only on objects one layer holds
        TEST_EXPECT(ChildIndex >= 0 && Cool >= 0 && !Archive.GetObjectAt(ChildIndex).bHashes && Archive.GetObjectAt(Archive.FindObject(TEXT("/childA"))).bHashes && Archive.GetObjectAt(Cool).bHashes);

        // Properties: .geom merges with the stronger header, P is the stronger's, N is pruned, uv added, visible becomes a compound
        const int32 Top   = ChildIndex >= 0 ? Archive.GetObjectAt(ChildIndex).Properties : -1;
        const int32 Merge = Top >= 0 ? Archive.FindProperty(Top, TEXT(".geom")) : -1;
        const int32 P     = Merge >= 0 ? Archive.FindProperty(Merge, TEXT("P")) : -1;
        TEST_EXPECT(Top >= 0 && GetPropertyNames(Archive, Top) == TArray<FString>({ TEXT(".geom"), TEXT("visible"), TEXT(".empty") }));
        TEST_EXPECT(Merge >= 0 && Archive.GetProperty(Merge).MetaData.Get(TEXT("schema")) == TEXT("new") && GetPropertyNames(Archive, Merge) == TArray<FString>({ TEXT("P"), TEXT("uv") }));
        TEST_EXPECT(P >= 0 && Archive.GetProperty(P).DataType == EAlembicDataType::Float64 && Archive.GetProperty(P).NumSamples == 6 && Archive.GetProperty(P).Source.Layer == 0);
        TEST_EXPECT(Top >= 0 && Archive.FindProperty(Top, TEXT("visible")) >= 0 && Archive.GetProperty(Archive.FindProperty(Top, TEXT("visible"))).Type == EAlembicPropertyType::Compound);

        // A compound whose stronger header has no metadata keeps the weaker header, and its properties merge
        const int32 Empty = Top >= 0 ? Archive.FindProperty(Top, TEXT(".empty")) : -1;
        TEST_EXPECT(Empty >= 0 && Archive.GetProperty(Empty).MetaData.Get(TEXT("tag")) == TEXT("base") && GetPropertyNames(Archive, Empty) == TArray<FString>({ TEXT("x"), TEXT("y") }));

        // Time samplings: the weaker layer's first, equal ones shared with the most samples, and each layer's mapped onto them
        TEST_EXPECT(Archive.GetNumTimeSamplings() == 3 && Archive.GetMaxSamples(1) == 20 && Archive.GetTimeSampling(2).GetType() == EAlembicTimeSamplingType::Cyclic);
        TEST_EXPECT(P >= 0 && Archive.GetProperty(P).TimeSampling == 2 && Archive.GetLayer(0).ArchiveTimeSamplings == TArray<int32>({ 0, 1, 2 }) && Archive.GetLayer(1).ArchiveTimeSamplings == TArray<int32>({ 0, 1 }));

        // Metadata joined weakest first, and the newest library version
        TEST_EXPECT(Archive.GetMetaData().Get(TEXT("shared")) == TEXT("one , two") && Archive.GetMetaData().Get(TEXT("_ai_Application")) == TEXT("Base") && Archive.GetMetaData().Get(TEXT("extra")) == TEXT("x"));
        TEST_EXPECT(Archive.GetObjectAt(0).MetaData.Get(TEXT("shared")) == TEXT("one , two") && Archive.GetLibraryVersion() == 10803);

        // A layer pruning what the weakest has, and the strongest adding it back
        FTestArchive Prune = MakeArchive(FString(), 1);
        Prune.Top.Children = { MakeObject(TEXT("childA"), TEXT("prune=1")) };
        FTestArchive Readd = MakeArchive(FString(), 1);
        Readd.Top.Children = { MakeObject(TEXT("childA"), FString(), { MakeObject(TEXT("Z")) }) };
        FAlembicArchive Three;
        TEST_EXPECT(Three.Open(TArray<FString>({ WriteLayer(Root + TEXT("/readd"), Readd), WriteLayer(Root + TEXT("/prune"), Prune), BaseFile }), Error));
        TEST_EXPECT(Three.FindObject(TEXT("/childA/Z")) >= 0 && Three.FindObject(TEXT("/childA/A")) < 0 && Three.FindObject(TEXT("/child/guy/A")) >= 0);

        // What's added back has nothing of what was pruned
        FTestArchive Old = MakeArchive(FString(), 1);
        Old.Top.Children = { MakeObject(TEXT("gone"), TEXT("old=1")), MakeObject(TEXT("kept")) };
        Old.Top.Children[1].Properties = { MakeProperty(TEXT(".arb"), EAlembicPropertyType::Compound, TEXT("old=1")) };
        FTestArchive Middle = Old;
        Middle.Top.Children[0].MetaData = TEXT("prune=1");
        Middle.Top.Children[1].Properties[0].MetaData = TEXT("prune=1");
        FTestArchive New = Old;
        New.Top.Children[0].MetaData = FString();
        New.Top.Children[1].Properties[0].MetaData = FString();
        TEST_EXPECT(Three.Open(TArray<FString>({ WriteLayer(Root + TEXT("/new"), New), WriteLayer(Root + TEXT("/middle"), Middle), WriteLayer(Root + TEXT("/old"), Old) }), Error));
        const int32 Gone = Three.FindObject(TEXT("/gone"));
        const int32 Kept = Three.FindObject(TEXT("/kept"));
        const int32 Arb  = Kept >= 0 ? Three.FindProperty(Three.GetObjectAt(Kept).Properties, TEXT(".arb")) : -1;
        TEST_EXPECT(Gone >= 0 && Three.GetObjectAt(Gone).MetaData.IsEmpty() && Arb >= 0 && Three.GetProperty(Arb).MetaData.IsEmpty());

        // One file as a layer reads as the file alone, and a layer that can't be read names itself
        FAlembicArchive Single;
        FAlembicArchive Alone;
        TEST_EXPECT(Single.Open(TArray<FString>({ BaseFile }), Error) && Alone.Open(BaseFile, Error) && Single.GetNumObjects() == Alone.GetNumObjects() && Single.GetNumProperties() == Alone.GetNumProperties());
        TEST_EXPECT(!Archive.Open(TArray<FString>({ OverrideFile, Root + TEXT("/missing.abc") }), Error) && Error.Contains(TEXT("layer 1")) && !Archive.Open(TArray<FString>(), Error));
    }

    TEST_SECTION(TEXT("Archives Alembic refuses: unfinished, not Alembic, other versions, damaged time samplings, indexed metadata, object and property headers, and groups reached twice"));
    {
        FAlembicArchive Archive;
        FString         Error;
        const auto Refuses = [&](const FTestArchive& Damaged, const CHAR_T* Reason)
        {
            const bool bRefused = !OpenArchive(Root + TEXT("/damaged"), Damaged, Archive, Error) && Error.Contains(Reason);
            if (!bRefused)
            {
                LOG_ERROR("Expected a refusal naming '%s', got '%s'", Reason, *Error);
            }

            return bRefused;
        };

        FTestArchive Good = MakeArchive(TEXT("a=1"), 3);
        Good.IndexedMetaData = { TEXT("schema=AbcGeom_Xform_v3") };
        Good.Top.Children = { MakeObject(TEXT("x")) };
        Good.Top.Children[0].IndexedMetaData = 1;
        Good.Top.Children[0].Properties = { MakeProperty(TEXT("p"), EAlembicPropertyType::Scalar, FString(), 3, 1) };
        Good.Top.Children[0].Properties[0].SizeHint = 2;
        TEST_EXPECT(OpenArchive(Root + TEXT("/good"), Good, Archive, Error) && Archive.FindObject(TEXT("/x")) >= 0 && Archive.GetObjectAt(Archive.FindObject(TEXT("/x"))).MetaData.Get(TEXT("schema")) == TEXT("AbcGeom_Xform_v3"));
        TEST_EXPECT(Archive.FindObject(TEXT("/x")) >= 0 && Archive.FindProperty(Archive.GetObjectAt(Archive.FindObject(TEXT("/x"))).Properties, TEXT("p")) >= 0);

        FTestArchive Damaged = Good;
        Damaged.bFrozen = false;
        TEST_EXPECT(Refuses(Damaged, TEXT("didn't finish")));

        Damaged = Good;
        Damaged.FileVersion = 1;
        TEST_EXPECT(Refuses(Damaged, TEXT("format version 1")));
        Damaged = Good;
        Damaged.LibraryVersion = 9998;
        TEST_EXPECT(Refuses(Damaged, TEXT("older than")));

        Damaged = Good;
        Damaged.Times[1] = { 0.5, 0.25 };
        Damaged.TimesPerCycle[1] = 1.0;
        TEST_EXPECT(Refuses(Damaged, TEXT("time sampling 1 is invalid")));

        Damaged = Good;
        for (int32 Index = 0; Index < 300; ++Index)
        {
            Damaged.IndexedMetaData.Add(FString::Printf(TEXT("key%03d=%0240d"), Index, Index));
        }

        TEST_EXPECT(Refuses(Damaged, TEXT("indexed metadata is")));

        Damaged = Good;
        Damaged.Top.Children[0].IndexedMetaData = 5;
        TEST_EXPECT(Refuses(Damaged, TEXT("indexed metadata 5")));
        Damaged = Good;
        Damaged.Top.Children[0].Name = FString();
        TEST_EXPECT(Refuses(Damaged, TEXT("without a name")));
        Damaged = Good;
        Damaged.Top.MissingChildren = { TEXT("ghost") };
        TEST_EXPECT(Refuses(Damaged, TEXT("'ghost' has no group")));

        Damaged = Good;
        Damaged.Top.Children[0].Properties[0].SizeHint = 3;
        TEST_EXPECT(Refuses(Damaged, TEXT("size hint")));
        Damaged = Good;
        Damaged.Top.Children[0].Properties[0].DataType = 14;
        TEST_EXPECT(Refuses(Damaged, TEXT("data type 14")));
        Damaged = Good;
        Damaged.Top.Children[0].Properties[0].TimeSampling = 9;
        TEST_EXPECT(Refuses(Damaged, TEXT("time sampling 9 of 2")));
        Damaged = Good;
        Damaged.Top.Children[0].Properties[0].IndexedMetaData = 7;
        TEST_EXPECT(Refuses(Damaged, TEXT("indexed metadata 7")));
        Damaged = Good;
        Damaged.Top.Children[0].Properties[0].bNoGroup = true;
        TEST_EXPECT(Refuses(Damaged, TEXT("'p' has no group")));

        // An Ogawa archive whose root doesn't hold Alembic's six children
        TArray<uint8> Bytes = MakeHeader(0);
        SetRoot(Bytes, AppendGroup(Bytes, { AppendData(Bytes, { 0, 0, 0, 0 }) }));
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/ogawa.abc"), Bytes) && !Archive.Open(Root + TEXT("/ogawa.abc"), Error) && Error.Contains(TEXT("not an Alembic one")));

        // An object group that lists itself as its child
        Bytes = MakeHeader(0);
        TArray<uint8> Headers;
        AppendObjectHeader(Headers, TEXT("loop"), FString(), -1);
        Headers.Resize(Headers.Size() + 32);
        const uint64 HeadersEntry = AppendData(Bytes, Headers);
        const uint64 Self         = static_cast<uint64>(Bytes.Size());
        AppendGroup(Bytes, { 0, Self, HeadersEntry });
        TArray<uint8> Samplings;
        AppendUInt32(Samplings, 1);
        AppendDouble(Samplings, 1.0);
        AppendUInt32(Samplings, 1);
        AppendDouble(Samplings, 0.0);
        const uint64 Version = AppendData(Bytes, { 0, 0, 0, 0 });
        const uint64 Library = AppendData(Bytes, { 0x33, 0x2A, 0, 0 });
        const uint64 Times   = AppendData(Bytes, Samplings);
        SetRoot(Bytes, AppendGroup(Bytes, { Version, Library, Self, DATA_FLAG, Times, DATA_FLAG }));
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/loop.abc"), Bytes) && !Archive.Open(Root + TEXT("/loop.abc"), Error) && Error.Contains(TEXT("reached twice")));

        // Two children or two properties of one name: the first is kept, with a warning
        FTestArchive Twice = Good;
        Twice.Top.Children.Add(MakeObject(TEXT("x"), TEXT("second=1")));
        Twice.Top.Children[0].Properties.Add(MakeProperty(TEXT("p"), EAlembicPropertyType::Array));
        TEST_EXPECT(OpenArchive(Root + TEXT("/twice"), Twice, Archive, Error) && Archive.GetWarnings().Size() == 2 && GetChildNames(Archive, 0) == TArray<FString>({ TEXT("x") }));
        TEST_EXPECT(Archive.FindObject(TEXT("/x")) >= 0 && Archive.GetObjectAt(Archive.FindObject(TEXT("/x"))).MetaData.Get(TEXT("second")).IsEmpty());
    }

    TEST_SECTION(TEXT("Large archives: 50000 children and properties of one object, a chain of 50000 objects, and more warnings than are kept"));
    {
        // Ten names come twice, the first of each kept
        FTestArchive Wide = MakeArchive(FString(), 1);
        Wide.Top.Properties.Reserve(50010);
        Wide.Top.Children.Reserve(50010);
        for (int32 Index = 0; Index < 50010; ++Index)
        {
            const FString Name = FString::Printf(TEXT("n%d"), Index % 50000);
            Wide.Top.Children.Add(MakeObject(Name));
            Wide.Top.Properties.Add(MakeProperty(Name, EAlembicPropertyType::Scalar));
        }

        FAlembicArchive Archive;
        FString         Error;
        TEST_EXPECT(OpenArchive(Root + TEXT("/wide"), Wide, Archive, Error) && Archive.GetNumObjects() == 50001 && Archive.GetWarnings().Size() == 20);
        const int32 Last = Archive.FindObject(TEXT("/n49999"));
        TEST_EXPECT(Last == 50000 && Archive.GetFullName(Last) == TEXT("/n49999") && Archive.FindChild(0, TEXT("n40")) == 41 && Archive.FindChild(0, TEXT("n50000")) == -1);
        TEST_EXPECT(Archive.FindObject(TEXT("/")) == 0 && Archive.FindObject(TEXT("")) == -1 && Archive.FindObject(TEXT("n40")) == -1 && Archive.FindObject(TEXT("xn40")) == -1 && Archive.FindObject(TEXT("/n40/")) == -1 && Archive.FindObject(TEXT("/n40/n41")) == -1);
        TEST_EXPECT(Archive.GetFullName(0) == TEXT("/") && Archive.GetFullName(-1).IsEmpty() && Archive.GetFullName(50001).IsEmpty());

        const FString Deep = Root + TEXT("/deep.abc");
        TEST_EXPECT(TestFile::WriteBytes(Deep, WriteChain(50000)) && Archive.Open(Deep, Error) && Archive.GetNumObjects() == 50001);
        const FString Name = Archive.GetFullName(50000);
        TEST_EXPECT(Name.Length() == 100000 && Name.SubString(99996, 4) == TEXT("/a/a") && Archive.FindObject(Name) == 50000);

        FTestArchive Lost = MakeArchive(FString(), 1);
        for (int32 Index = 0; Index < 150; ++Index)
        {
            Lost.Top.Children.Add(MakeObject(FString::Printf(TEXT("lost%d"), Index), TEXT("isInstance=1")));
        }

        TEST_EXPECT(OpenArchive(Root + TEXT("/lost"), Lost, Archive, Error) && Archive.GetWarnings().Size() == 101 && Archive.GetWarnings()[99].Contains(TEXT("/lost99")) && Archive.GetWarnings()[100] == TEXT("50 more warnings are left out"));
        Lost.Top.Children.Resize(100);
        TEST_EXPECT(OpenArchive(Root + TEXT("/lost"), Lost, Archive, Error) && Archive.GetWarnings().Size() == 100);
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}

// Samples checked against Blender's exports in two ways: the values Blender was given (the cube's corners, faces and custom properties,
// flat normals, the sphere's counts, and transforms of a cube moving out and back whose repeats the writer shares), and every stored
// sample as write_alembic_fixtures.py reads it. Strings, ranks, conversions, geometry parameters and damaged samples are built here

static bool MatchesSamples(const FAlembicArchive& Archive, int32 Compound, const FJsonValue& Expected, FString& OutDifference)
{
    const FAlembicProperty& Parent = Archive.GetProperty(Compound);
    for (int32 Index = 0; Index < Expected.Num() && Index < Parent.Children.Size(); ++Index)
    {
        const int32             PropertyIndex = Parent.Children[Index];
        const FAlembicProperty& Property      = Archive.GetProperty(PropertyIndex);
        const FJsonValue&       Wanted        = Expected[Index];
        if (Property.Type == EAlembicPropertyType::Compound)
        {
            if (!MatchesSamples(Archive, PropertyIndex, *Wanted.Find(TEXT("properties")), OutDifference))
            {
                return false;
            }

            continue;
        }

        const FJsonValue& Stored = *Wanted.Find(TEXT("stored"));
        if (FAlembicArchive::GetNumStoredSamples(Property) != static_cast<uint32>(Stored.Num()))
        {
            OutDifference = FString::Printf(TEXT("'%s' stores %u samples where %d are expected"), *Property.Name, FAlembicArchive::GetNumStoredSamples(Property), Stored.Num());
            return false;
        }

        const bool bStrings = Property.DataType == EAlembicDataType::String || Property.DataType == EAlembicDataType::WideString;
        for (uint32 Sample = 0; Sample < Property.NumSamples; ++Sample)
        {
            const FJsonValue& Block = Stored[static_cast<int32>(FAlembicArchive::GetStoredSample(Property, Sample))];
            const uint64      Size  = static_cast<uint64>(Block.Find(TEXT("size"))->GetInt64Or(-1));
            FAlembicSampleKey Key;
            FString           Error;
            TArray<uint64>    Dimensions;
            bool bMatches = Archive.ReadSampleKey(PropertyIndex, Sample, Key, Error) && Key.Offset == static_cast<uint64>(Block.Find(TEXT("offset"))->GetInt64Or(-1)) &&
                            Key.Size == (Size >= 16 ? Size - 16 : 0) && (Size < 16 || ToHex(Key.Digest, 16) == Block.Find(TEXT("key"))->GetStringOr(TEXT("")));

            uint64 NumValues = 0;
            if (bStrings)
            {
                TArray<FString>   Strings;
                const FJsonValue& WantedStrings = *Block.Find(TEXT("strings"));
                bMatches = bMatches && Archive.ReadStrings(PropertyIndex, Sample, Strings, Dimensions, Error) && Strings.Size() == WantedStrings.Num();
                for (int32 String = 0; bMatches && String < Strings.Size(); ++String)
                {
                    bMatches = Strings[String] == WantedStrings[String].GetStringOr(TEXT("\x01"));
                }

                NumValues = static_cast<uint64>(Strings.Size()) / Math::Max<uint64>(Property.Extent, 1);
            }
            else
            {
                TArray64<uint8> Bytes;
                bMatches  = bMatches && Archive.ReadSample(PropertyIndex, Sample, Bytes, Dimensions, Error) && ComputeCRC32(Bytes) == static_cast<uint32>(Block.Find(TEXT("crc"))->GetInt64Or(-1));
                NumValues = static_cast<uint64>(Bytes.Size()) / (FAlembicArchive::GetDataTypeSize(Property.DataType) * Math::Max<uint64>(Property.Extent, 1));
            }

            // Dimensions as written, or one rank of the values when none are
            const FJsonValue* WantedDimensions = Block.Find(TEXT("dims"));
            if (bMatches && Property.Type == EAlembicPropertyType::Array && WantedDimensions->Num() > 0)
            {
                bMatches = Dimensions.Size() == WantedDimensions->Num();
                for (int32 Rank = 0; bMatches && Rank < Dimensions.Size(); ++Rank)
                {
                    bMatches = Dimensions[Rank] == static_cast<uint64>((*WantedDimensions)[Rank].GetInt64Or(-1));
                }
            }
            else if (bMatches)
            {
                bMatches = Dimensions.Size() == 1 && Dimensions[0] == (Property.Type == EAlembicPropertyType::Scalar ? 1 : NumValues);
            }

            if (!bMatches)
            {
                OutDifference = FString::Printf(TEXT("sample %u of '%s' differs (%s)"), Sample, *Property.Name, *Error);
                return false;
            }
        }
    }

    return true;
}

static bool MatchesObjectSamples(const FAlembicArchive& Archive, int32 ObjectIndex, const FJsonValue& Expected, FString& OutDifference)
{
    const FAlembicObject& Object = Archive.GetObjectAt(ObjectIndex);
    if (!MatchesSamples(Archive, Object.Properties, *Expected.Find(TEXT("properties")), OutDifference))
    {
        return false;
    }

    const FJsonValue& Children = *Expected.Find(TEXT("children"));
    for (int32 Index = 0; Index < Children.Num() && Index < Object.Children.Size(); ++Index)
    {
        if (!MatchesObjectSamples(Archive, Object.Children[Index], Children[Index], OutDifference))
        {
            return false;
        }
    }

    return true;
}

template<typename ValueType, typename ArrayType>
static TArray<ValueType> Convert(const ArrayType& From, EAlembicDataType FromType)
{
    const uint64      Count = static_cast<uint64>(From.Size()) / FAlembicArchive::GetDataTypeSize(FromType);
    TArray<ValueType> Values;
    Values.Resize(static_cast<int32>(Count));
    FAlembicArchive::ConvertValues(From.Data(), FromType, reinterpret_cast<uint8*>(Values.Data()), TAlembicDataType<ValueType>::Value, Count);
    return Values;
}

static int32 FindChildProperty(const FAlembicArchive& Archive, int32 Compound, std::initializer_list<const CHAR_T*> Names)
{
    int32 Found = Compound;
    for (const CHAR_T* Name : Names)
    {
        Found = Found >= 0 ? Archive.FindProperty(Found, Name) : -1;
    }

    return Found;
}

bool AlembicSamples_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("AlembicSamplesTests.Scratch"));
    File::DeleteDirectoryTree(Root);

    TEST_SECTION(TEXT("Every stored sample of Blender's exports as write_alembic_fixtures.py reads it: keys, data blocks, values, strings and dimensions"));
    {
        const CHAR_T* const Names[] = { TEXT("blender_scene"), TEXT("blender_subframes"), TEXT("blender_still"), TEXT("blender_return"), TEXT("blender_changing_sets"), TEXT("blender_painted") };
        for (const CHAR_T* Name : Names)
        {
            FJsonValue      Expected;
            FAlembicArchive Archive;
            FString         Error;
            FString         Difference;
            TEST_EXPECT(Json::LoadFromFile(GetAlembicFixturePath(FString(Name) + TEXT(".json")), Expected) && Archive.Open(GetAlembicFixturePath(FString(Name) + TEXT(".abc")), Error));
            TEST_EXPECT(MatchesReading(Archive, *Expected.Find(TEXT("alembic")), Difference) && MatchesObjectSamples(Archive, 0, *Expected.Find(TEXT("alembic"))->Find(TEXT("top")), Difference));
            if (!Error.IsEmpty() || !Difference.IsEmpty())
            {
                LOG_ERROR("%s: %s%s", Name, *Error, *Difference);
            }
        }
    }

    TEST_SECTION(TEXT("Blender's exports against the values Blender was given: the cube's corners, faces, UVs, normals and custom properties, the sphere's counts, and the cube's path"));
    {
        FAlembicArchive Archive;
        FString         Error;
        TArray<uint64>  Dimensions;
        TEST_EXPECT(Archive.Open(GetAlembicFixturePath(TEXT("blender_scene.abc")), Error));

        // The default cube: eight corners at plus or minus 1 and six quads
        const int32    Shape = Archive.FindObject(TEXT("/Cube/Cube"));
        const int32    Geom  = Shape >= 0 ? Archive.FindProperty(Archive.GetObjectAt(Shape).Properties, TEXT(".geom")) : -1;
        TArray<float>  Points;
        TArray<int32>  Counts;
        TArray<int32>  Indices;
        TEST_EXPECT(Geom >= 0 && Archive.ReadValues(Archive.FindProperty(Geom, TEXT("P")), 0, Points, Dimensions, Error) && Points.Size() == 24 && Dimensions == TArray<uint64>({ 8 }));
        bool bCorners = Points.Size() == 24;
        for (int32 Index = 0; bCorners && Index < Points.Size(); ++Index)
        {
            bCorners = std::fabs(std::fabs(Points[Index]) - 1.0f) < 1.0e-6f;
        }

        TEST_EXPECT(bCorners && Archive.ReadValues(Archive.FindProperty(Geom, TEXT(".faceCounts")), 0, Counts, Dimensions, Error) && Counts == TArray<int32>({ 4, 4, 4, 4, 4, 4 }));
        TEST_EXPECT(Geom >= 0 && Archive.ReadValues(Archive.FindProperty(Geom, TEXT(".faceIndices")), 0, Indices, Dimensions, Error) && Indices.Size() == 24);
        bool bInRange = true;
        for (int32 Index : Indices)
        {
            bInRange = bInRange && Index >= 0 && Index < 8;
        }

        TEST_EXPECT(bInRange);

        // Face-varying normals, not indexed, each along an axis; UVs indexed, one index a corner
        FAlembicGeomParam Normals;
        FAlembicGeomParam UVs;
        TArray64<uint8>   Values;
        TArray<uint32>    UVIndices;
        TEST_EXPECT(Geom >= 0 && Archive.GetGeomParam(Archive.FindProperty(Geom, TEXT("N")), Normals) && Normals.Indices < 0 && Normals.Scope == EAlembicGeometryScope::FaceVarying);
        TEST_EXPECT(Archive.ReadExpandedGeomParam(Normals, 0, EAlembicDataType::Float32, Values, Error) && Values.Size() == 24 * 3 * 4);
        TArray<float> NormalValues = Convert<float>(Values, EAlembicDataType::Float32);
        bool bAxes = NormalValues.Size() == 72;
        for (int32 Index = 0; bAxes && Index < 24; ++Index)
        {
            const float X = std::fabs(NormalValues[Index * 3]);
            const float Y = std::fabs(NormalValues[Index * 3 + 1]);
            const float Z = std::fabs(NormalValues[Index * 3 + 2]);
            bAxes = std::fabs(X + Y + Z - 1.0f) < 1.0e-6f && std::fabs(X * Y + Y * Z + Z * X) < 1.0e-6f;
        }

        TEST_EXPECT(bAxes);
        TEST_EXPECT(Geom >= 0 && Archive.GetGeomParam(Archive.FindProperty(Geom, TEXT("uv")), UVs) && UVs.Indices >= 0 && UVs.Scope == EAlembicGeometryScope::FaceVarying && UVs.ArrayExtent == 1);
        TEST_EXPECT(Archive.ReadGeomParam(UVs, 0, EAlembicDataType::Float32, Values, UVIndices, Error) && UVIndices.Size() == 24 && Values.Size() < 24 * 2 * 4);
        TEST_EXPECT(Archive.ReadExpandedGeomParam(UVs, 0, EAlembicDataType::Float64, Values, Error) && Values.Size() == 24 * 2 * 8 && Archive.GetNumSamples(UVs) == 1);

        // The sphere of 8 segments and 6 rings: 42 points, 16 triangles at the poles and 32 quads
        const int32 Sphere = Archive.FindObject(TEXT("/Cube/Sphere/Sphere"));
        const int32 SphereGeom = Sphere >= 0 ? Archive.FindProperty(Archive.GetObjectAt(Sphere).Properties, TEXT(".geom")) : -1;
        TEST_EXPECT(SphereGeom >= 0 && Archive.ReadValues(Archive.FindProperty(SphereGeom, TEXT("P")), 0, Points, Dimensions, Error) && Points.Size() == 42 * 3);
        TEST_EXPECT(SphereGeom >= 0 && Archive.ReadValues(Archive.FindProperty(SphereGeom, TEXT(".faceCounts")), 0, Counts, Dimensions, Error) && Counts.Size() == 48);
        int32 Triangles = 0;
        for (int32 Count : Counts)
        {
            Triangles += Count == 3 ? 1 : 0;
        }

        TEST_EXPECT(Triangles == 16);

        // Custom properties: 2.5, 7, "box" and (1, 2, 3); visibility as 1, visible
        TEST_CHECK(Archive.FindObject(TEXT("/Cube")) >= 0);
        const int32 User = FindChildProperty(Archive, Archive.GetObjectAt(Archive.FindObject(TEXT("/Cube"))).Properties, { TEXT(".xform"), TEXT(".userProperties") });
        TArray<double>  Doubles;
        TArray<int32>   Ints;
        TArray<FString> Strings;
        TArray<int8>    Visible;
        TEST_EXPECT(User >= 0 && Archive.ReadValues(Archive.FindProperty(User, TEXT("weight")), 3, Doubles, Dimensions, Error) && Doubles == TArray<double>({ 2.5 }));
        TEST_EXPECT(User >= 0 && Archive.ReadValues(Archive.FindProperty(User, TEXT("count")), 0, Ints, Dimensions, Error) && Ints == TArray<int32>({ 7 }));
        TEST_EXPECT(User >= 0 && Archive.ReadStrings(Archive.FindProperty(User, TEXT("label")), 0, Strings, Dimensions, Error) && Strings == TArray<FString>({ TEXT("box") }));
        TEST_EXPECT(User >= 0 && Archive.ReadValues(Archive.FindProperty(User, TEXT("vector")), 0, Doubles, Dimensions, Error) && Doubles == TArray<double>({ 1.0, 2.0, 3.0 }) && Dimensions == TArray<uint64>({ 3 }));
        TEST_EXPECT(Archive.ReadValues(Archive.FindProperty(Archive.GetObjectAt(Archive.FindObject(TEXT("/Cube"))).Properties, TEXT("visible")), 0, Visible, Dimensions, Error) && Visible == TArray<int8>({ 1 }));

        // The cube's translation, the matrix's 13th value, from 0 at frame 1 to 3 at frame 10, rising each frame
        const int32 Vals = FindChildProperty(Archive, Archive.GetObjectAt(Archive.FindObject(TEXT("/Cube"))).Properties, { TEXT(".xform"), TEXT(".vals") });
        double      Previous = -1.0;
        bool        bRising  = Vals >= 0;
        for (uint32 Sample = 0; bRising && Sample < 10; ++Sample)
        {
            bRising = Archive.ReadValues(Vals, Sample, Doubles, Dimensions, Error) && Doubles.Size() == 16 && Doubles[12] > Previous && Doubles[15] == 1.0;
            Previous = bRising ? Doubles[12] : Previous;
            bRising = bRising && (Sample != 0 || Doubles[12] == 0.0) && (Sample != 9 || std::fabs(Doubles[12] - 3.0) < 1.0e-9);
        }

        TEST_EXPECT(bRising);

        // Samples by time: frame f is at f/24 s
        TEST_EXPECT(Vals >= 0 && Archive.GetSampleAt(Vals, 1.0 / 24.0, EAlembicSampleSelect::Floor) == 0 && Archive.GetSampleAt(Vals, 5.5 / 24.0, EAlembicSampleSelect::Floor) == 4);
        TEST_EXPECT(Vals >= 0 && Archive.GetSampleAt(Vals, 5.5 / 24.0, EAlembicSampleSelect::Ceil) == 5 && Archive.GetSampleAt(Vals, 5.4 / 24.0, EAlembicSampleSelect::Near) == 4 && Archive.GetSampleAt(Vals, 5.6 / 24.0, EAlembicSampleSelect::Near) == 5);
        TEST_EXPECT(Vals >= 0 && Archive.GetSampleAt(Vals, 100.0, EAlembicSampleSelect::Near) == 9 && Archive.GetSampleAt(Vals, -1.0, EAlembicSampleSelect::Ceil) == 0);

        // Out and back linearly: 0, 1, 2, 3, 4, 3, 2, 1, 0, the repeats sharing their data blocks and keys
        FAlembicArchive Return;
        TEST_EXPECT(Return.Open(GetAlembicFixturePath(TEXT("blender_return.abc")), Error));
        const int32 ReturnVals = FindChildProperty(Return, Return.GetObjectAt(Return.FindObject(TEXT("/Cube"))).Properties, { TEXT(".xform"), TEXT(".vals") });
        const double Path[] = { 0.0, 1.0, 2.0, 3.0, 4.0, 3.0, 2.0, 1.0, 0.0 };
        bool bPath = ReturnVals >= 0 && Return.GetProperty(ReturnVals).NumSamples == 9;
        for (uint32 Sample = 0; bPath && Sample < 9; ++Sample)
        {
            FAlembicSampleKey Key;
            FAlembicSampleKey Mirror;
            bPath = Return.ReadValues(ReturnVals, Sample, Doubles, Dimensions, Error) && std::fabs(Doubles[12] - Path[Sample]) < 1.0e-9 &&
                    Return.ReadSampleKey(ReturnVals, Sample, Key, Error) && Return.ReadSampleKey(ReturnVals, 8 - Sample, Mirror, Error) &&
                    Key.Offset == Mirror.Offset && Memory::Memcmp(Key.Digest, Mirror.Digest, 16) == 0 && Key.Size == 128;
        }

        // The grid's shape key rises to 1 and falls back over the frames, lifting vertex i by 0.25 (i + 1) at its full weight, along
        // Alembic's y, which is Blender's z
        const int32 Grid = Return.FindObject(TEXT("/Grid/Grid"));
        const int32 GridPoints = Grid >= 0 ? FindChildProperty(Return, Return.GetObjectAt(Grid).Properties, { TEXT(".geom"), TEXT("P") }) : -1;
        bool bRaised = GridPoints >= 0 && Return.GetProperty(GridPoints).NumSamples == 9 && FAlembicArchive::GetNumStoredSamples(Return.GetProperty(GridPoints)) == 9;
        for (uint32 Sample = 0; bRaised && Sample < 9; ++Sample)
        {
            TArray<float>     GridValues;
            FAlembicSampleKey Key;
            FAlembicSampleKey Mirror;
            const double      Weight = (Sample <= 4 ? Sample : 8 - Sample) / 4.0;
            bRaised = Return.ReadValues(GridPoints, Sample, GridValues, Dimensions, Error) && GridValues.Size() >= 12 && Dimensions == TArray<uint64>({ static_cast<uint64>(GridValues.Size() / 3) });
            for (int32 Vertex = 0; bRaised && Vertex < GridValues.Size() / 3; ++Vertex)
            {
                bRaised = std::fabs(GridValues[Vertex * 3 + 1] - Weight * 0.25 * (Vertex + 1)) < 1.0e-5;
            }

            bRaised = bRaised && Return.ReadSampleKey(GridPoints, Sample, Key, Error) && Return.ReadSampleKey(GridPoints, 8 - Sample, Mirror, Error) && Key.Offset == Mirror.Offset;
        }

        TEST_EXPECT(bRaised);

        FAlembicSampleKey First;
        FAlembicSampleKey Middle;
        TEST_EXPECT(bPath && Return.ReadSampleKey(ReturnVals, 0, First, Error) && Return.ReadSampleKey(ReturnVals, 4, Middle, Error) && First.Offset != Middle.Offset && Memory::Memcmp(First.Digest, Middle.Digest, 16) != 0);
    }

    TEST_SECTION(TEXT("Converting between data types: integers clamped to the new type's range, floats truncated, values that aren't numbers, bools, and half floats"));
    {
        TEST_EXPECT(Convert<uint8>(ToBytes(TArray<int32>({ 300, -5, 7 })), EAlembicDataType::Int32) == TArray<uint8>({ 255, 0, 7 }));
        TEST_EXPECT(Convert<int8>(ToBytes(TArray<int32>({ 300, -300, -7 })), EAlembicDataType::Int32) == TArray<int8>({ 127, -128, -7 }));
        TEST_EXPECT(Convert<int32>(ToBytes(TArray<uint32>({ 0xFFFFFFFFu, 5 })), EAlembicDataType::UInt32) == TArray<int32>({ 2147483647, 5 }));
        TEST_EXPECT(Convert<uint32>(ToBytes(TArray<int32>({ -1, 5 })), EAlembicDataType::Int32) == TArray<uint32>({ 0, 5 }));
        TEST_EXPECT(Convert<uint64>(ToBytes(TArray<int8>({ -1, 100 })), EAlembicDataType::Int8) == TArray<uint64>({ 0, 100 }));
        TEST_EXPECT(Convert<int64>(ToBytes(TArray<uint64>({ ~0ull, 3 })), EAlembicDataType::UInt64) == TArray<int64>({ std::numeric_limits<int64>::max(), 3 }));

        const double Special[] = { 1.0e10, -1.0e10, std::nan(""), 2.9, -2.9, std::numeric_limits<double>::infinity() };
        TArray<double> Doubles;
        Doubles.Append(Special, 6);
        TEST_EXPECT(Convert<int32>(ToBytes(Doubles), EAlembicDataType::Float64) == TArray<int32>({ 2147483647, -2147483647 - 1, 0, 2, -2, 2147483647 }));
        TEST_EXPECT(Convert<uint8>(ToBytes(Doubles), EAlembicDataType::Float64) == TArray<uint8>({ 255, 0, 0, 2, 0, 255 }));
        TEST_EXPECT(Convert<bool>(ToBytes(Doubles), EAlembicDataType::Float64) == TArray<bool>({ true, true, true, true, true, true }));
        TEST_EXPECT(Convert<bool>(ToBytes(TArray<double>({ 0.0, -0.0 })), EAlembicDataType::Float64) == TArray<bool>({ false, false }));
        const TArray<float> Floats = Convert<float>(ToBytes(Doubles), EAlembicDataType::Float64);
        TEST_EXPECT(Floats.Size() == 6 && Floats[0] == 1.0e10f && std::isnan(Floats[2]) && Floats[5] == std::numeric_limits<float>::max() && Floats[4] == -2.9f);
        TEST_EXPECT(Convert<int32>(ToBytes(TArray<bool>({ true, false })), EAlembicDataType::Bool) == TArray<int32>({ 1, 0 }));
        TEST_EXPECT(Convert<double>(ToBytes(TArray<int64>({ -3, 4 })), EAlembicDataType::Int64) == TArray<double>({ -3.0, 4.0 }));

        // Half floats: 70000 clamps to 65504, its largest; 1.5 and -2 are exact
        const TArray<uint8>  Halves  = [&]() { TArray<uint8> Bytes; Bytes.Resize(6); FAlembicArchive::ConvertValues(ToBytes(TArray<float>({ 70000.0f, 1.5f, -2.0f })).Data(), EAlembicDataType::Float32, Bytes.Data(), EAlembicDataType::Float16, 3); return Bytes; }();
        TEST_EXPECT(Convert<float>(Halves, EAlembicDataType::Float16) == TArray<float>({ 65504.0f, 1.5f, -2.0f }) && Convert<int16>(Halves, EAlembicDataType::Float16) == TArray<int16>({ 32767, 1, -2 }));
        TEST_EXPECT(FAlembicArchive::GetDataTypeSize(EAlembicDataType::Float16) == 2 && FAlembicArchive::GetDataTypeSize(EAlembicDataType::String) == 0 && FAlembicArchive::GetDataTypeSize(EAlembicDataType::Bool) == 1);
    }

    TEST_SECTION(TEXT("Built samples: strings and wide strings, ranks, empty arrays, repeated samples, samples past the last, geometry parameters and their scopes"));
    {
        TArray<uint8> Wide;
        AppendUInt32(Wide, 0xE9);
        AppendUInt32(Wide, 0);
        AppendUInt32(Wide, 0x1F600);
        AppendUInt32(Wide, 'x');
        AppendUInt32(Wide, 0);

        // As a Windows writer keeps it, in two surrogates, then ones that aren't a pair and a number past Unicode's
        TArray<uint8> Surrogates;
        for (uint32 Unit : { 0xD83Du, 0xDE00u, uint32('x'), 0u, 0xD83Du, uint32('a'), 0xDE00u, 0x110000u, 0xD83Du, 0u })
        {
            AppendUInt32(Surrogates, Unit);
        }

        TArray<uint8> Two;
        AppendUInt64(Two, 2);
        TArray<uint8> TwoByThree;
        AppendUInt64(TwoByThree, 2);
        AppendUInt64(TwoByThree, 3);

        FTestArchive Built = MakeArchive(FString(), 3);
        FTestObject  Object = MakeObject(TEXT("o"));
        Object.Properties = {
            MakeSampled(TEXT("pair"), EAlembicPropertyType::Scalar, EAlembicDataType::String, 2, 1, { MakeBlock(1, { 'a', 'b', 0, 0 }) }),
            MakeSampled(TEXT("wide"), EAlembicPropertyType::Array, EAlembicDataType::WideString, 1, 1, { MakeBlock(2, Wide), Two }),
            MakeSampled(TEXT("pairs"), EAlembicPropertyType::Array, EAlembicDataType::WideString, 1, 1, { MakeBlock(2, Surrogates), Two }),
            MakeSampled(TEXT("grid"), EAlembicPropertyType::Array, EAlembicDataType::Float32, 1, 1, { MakeBlock(3, ToBytes(TArray<float>({ 1, 2, 3, 4, 5, 6 }))), TwoByThree }),
            MakeSampled(TEXT("empty"), EAlembicPropertyType::Array, EAlembicDataType::Int32, 1, 1, { {}, {} }),
            MakeSampled(TEXT("steps"), EAlembicPropertyType::Scalar, EAlembicDataType::Int16, 1, 5, { MakeBlock(4, ToBytes(TArray<int16>({ 10 }))), MakeBlock(5, ToBytes(TArray<int16>({ 20 }))), MakeBlock(6, ToBytes(TArray<int16>({ 30 }))) }),
        };
        Object.Properties.Last().FirstChanged = 2;
        Object.Properties.Last().LastChanged  = 3;

        // UVs indexed per corner, positions per vertex without indices, a parameter whose values and indices have different counts
        FTestProperty Indexed = MakeProperty(TEXT("uv"), EAlembicPropertyType::Compound, TEXT("isGeomParam=true;geoScope=fvr"));
        Indexed.Children = { MakeSampled(TEXT(".vals"), EAlembicPropertyType::Array, EAlembicDataType::Float32, 2, 1, { MakeBlock(7, ToBytes(TArray<float>({ 0, 0, 1, 0, 1, 1, 0, 1 }))), {} }, TEXT("geoScope=fvr;arrayExtent=1")),
                             MakeSampled(TEXT(".indices"), EAlembicPropertyType::Array, EAlembicDataType::UInt32, 1, 3, { MakeBlock(8, ToBytes(TArray<uint32>({ 0, 1, 1, 3, 2 }))), {}, {}, {}, MakeBlock(9, ToBytes(TArray<uint32>({ 0, 4 }))), {} }) };
        FTestProperty BadIndices = Indexed;
        BadIndices.Name = TEXT("bad");
        BadIndices.Children[1].DataType = static_cast<uint32>(EAlembicDataType::Int32);
        FTestProperty NoIndices = Indexed;
        NoIndices.Name = TEXT("lone");
        NoIndices.Children.RemoveAt(1);
        Object.Properties.Add(Indexed);
        Object.Properties.Add(BadIndices);
        Object.Properties.Add(NoIndices);
        Object.Properties.Add(MakeSampled(TEXT("Pv"), EAlembicPropertyType::Array, EAlembicDataType::Float64, 3, 1, { MakeBlock(10, ToBytes(TArray<double>({ 1, 2, 3, 4, 5, 6 }))), {} }, TEXT("geoScope=vtx;arrayExtent=2")));
        Built.Top.Children = { Object };

        FAlembicArchive Archive;
        FString         Error;
        TEST_EXPECT(OpenArchive(Root + TEXT("/built"), Built, Archive, Error));
        const int32 Top = Archive.FindObject(TEXT("/o")) >= 0 ? Archive.GetObjectAt(Archive.FindObject(TEXT("/o"))).Properties : -1;

        TArray<FString> Strings;
        TArray<uint64>  Dimensions;
        TEST_EXPECT(Top >= 0 && Archive.ReadStrings(Archive.FindProperty(Top, TEXT("pair")), 0, Strings, Dimensions, Error) && Strings == TArray<FString>({ TEXT("ab"), TEXT("") }) && Dimensions == TArray<uint64>({ 1 }));
        TEST_EXPECT(Top >= 0 && Archive.ReadStrings(Archive.FindProperty(Top, TEXT("wide")), 0, Strings, Dimensions, Error) && Strings.Size() == 2 && Dimensions == TArray<uint64>({ 2 }));
        TEST_EXPECT(Strings.Size() == 2 && Strings[0] == TestText::FromUTF8(u8"é") && Strings[1] == TestText::FromUTF8(u8"\U0001F600x"));
        TEST_EXPECT(Top >= 0 && Archive.ReadStrings(Archive.FindProperty(Top, TEXT("pairs")), 0, Strings, Dimensions, Error) && Strings.Size() == 2 && Strings[0] == TestText::FromUTF8(u8"\U0001F600x"));
        TEST_EXPECT(Strings.Size() == 2 && Strings[1] == TestText::FromUTF8(u8"\uFFFDa\uFFFD\uFFFD\uFFFD"));

        TArray<float> Grid;
        TEST_EXPECT(Top >= 0 && Archive.ReadValues(Archive.FindProperty(Top, TEXT("grid")), 0, Grid, Dimensions, Error) && Grid.Size() == 6 && Dimensions == TArray<uint64>({ 2, 3 }));
        TArray<int32> Empty;
        TEST_EXPECT(Top >= 0 && Archive.ReadValues(Archive.FindProperty(Top, TEXT("empty")), 0, Empty, Dimensions, Error) && Empty.IsEmpty() && Dimensions == TArray<uint64>({ 0 }));

        // Changed from sample 2 to 3 of 5: samples 0 and 1 read the first, 4 and past the last read the last
        TArray<int16> Step;
        const int32   Steps = Top >= 0 ? Archive.FindProperty(Top, TEXT("steps")) : -1;
        TArray<int16> Read;
        for (uint32 Sample = 0; Steps >= 0 && Sample < 7; ++Sample)
        {
            TEST_EXPECT(Archive.ReadValues(Steps, Sample, Step, Dimensions, Error) && Step.Size() == 1);
            Read.Add(Step.IsEmpty() ? int16(-1) : Step[0]);
        }

        TEST_EXPECT(Read == TArray<int16>({ 10, 10, 20, 30, 30, 30, 30 }));

        // Indexed UVs expand through their indices; the indices' third sample is the values' only sample read through other indices
        FAlembicGeomParam UV;
        TArray64<uint8>   Values;
        TArray<uint32>    Indices;
        TEST_EXPECT(Top >= 0 && Archive.GetGeomParam(Archive.FindProperty(Top, TEXT("uv")), UV) && UV.Scope == EAlembicGeometryScope::FaceVarying && UV.Indices >= 0 && Archive.GetNumSamples(UV) == 3);
        TEST_EXPECT(Archive.ReadGeomParam(UV, 0, EAlembicDataType::Float32, Values, Indices, Error) && Indices == TArray<uint32>({ 0, 1, 1, 3, 2 }) && Values.Size() == 32);
        TEST_EXPECT(Archive.ReadExpandedGeomParam(UV, 0, EAlembicDataType::Float32, Values, Error) && Convert<float>(Values, EAlembicDataType::Float32) == TArray<float>({ 0, 0, 1, 0, 1, 0, 0, 1, 1, 1 }));
        TEST_EXPECT(Archive.ReadExpandedGeomParam(UV, 1, EAlembicDataType::Float32, Values, Error) && Values.Size() == 32);
        TEST_EXPECT(!Archive.ReadExpandedGeomParam(UV, 2, EAlembicDataType::Float32, Values, Error) && Error.Contains(TEXT("index 4")));

        FAlembicGeomParam Param;
        TEST_EXPECT(Top >= 0 && !Archive.GetGeomParam(Archive.FindProperty(Top, TEXT("bad")), Param) && !Archive.GetGeomParam(Archive.FindProperty(Top, TEXT("lone")), Param) && !Archive.GetGeomParam(Archive.FindProperty(Top, TEXT("steps")), Param));
        TEST_EXPECT(Top >= 0 && Archive.GetGeomParam(Archive.FindProperty(Top, TEXT("Pv")), Param) && Param.Indices < 0 && Param.Scope == EAlembicGeometryScope::Vertex && Param.ArrayExtent == 2);
        TEST_EXPECT(Archive.ReadGeomParam(Param, 0, EAlembicDataType::Float32, Values, Indices, Error) && Indices == TArray<uint32>({ 0, 1 }) && Convert<float>(Values, EAlembicDataType::Float32) == TArray<float>({ 1, 2, 3, 4, 5, 6 }));

        FAlembicMetaData Scope;
        const CHAR_T* const Scopes[] = { TEXT("con"), TEXT("uni"), TEXT("var"), TEXT("vtx"), TEXT("fvr"), TEXT("xyz") };
        TEST_EXPECT(FAlembicArchive::GetGeometryScope(Scope) == EAlembicGeometryScope::Constant);
        for (int32 Index = 0; Index < 6; ++Index)
        {
            Scope.Set(TEXT("geoScope"), Scopes[Index]);
            TEST_EXPECT(FAlembicArchive::GetGeometryScope(Scope) == static_cast<EAlembicGeometryScope>(Index));
        }

        // Reading a property the wrong way names why
        TEST_EXPECT(!Archive.ReadSample(Top, 0, Values, Dimensions, Error) && Error.Contains(TEXT("compound")));
        TEST_EXPECT(!Archive.ReadSample(Archive.FindProperty(Top, TEXT("pair")), 0, Values, Dimensions, Error) && Error.Contains(TEXT("ReadStrings")));
        TEST_EXPECT(!Archive.ReadStrings(Archive.FindProperty(Top, TEXT("grid")), 0, Strings, Dimensions, Error) && !Archive.ReadSampleAs(Archive.FindProperty(Top, TEXT("grid")), 0, EAlembicDataType::String, Values, Dimensions, Error));
    }

    TEST_SECTION(TEXT("Damaged samples: values that aren't whole, dimensions that disagree, scalars of the wrong size, blocks too short for their key, missing samples and strings cut short"));
    {
        FAlembicArchive Archive;
        FString         Error;
        TArray64<uint8> Values;
        TArray<uint64>  Dimensions;
        TArray<FString> Strings;
        TArray<uint8>   TwoByTwo;
        AppendUInt64(TwoByTwo, 2);
        AppendUInt64(TwoByTwo, 2);
        TArray<uint8> Three;
        AppendUInt64(Three, 3);

        FTestArchive Damaged = MakeArchive(FString(), 3);
        FTestObject  Object  = MakeObject(TEXT("o"));
        Object.Properties = {
            MakeSampled(TEXT("ragged"), EAlembicPropertyType::Array, EAlembicDataType::Float32, 1, 1, { MakeBlock(1, { 1, 2, 3, 4, 5, 6, 7 }), {} }),
            MakeSampled(TEXT("shape"), EAlembicPropertyType::Array, EAlembicDataType::Float32, 1, 1, { MakeBlock(2, ToBytes(TArray<float>({ 1, 2, 3, 4, 5, 6 }))), TwoByTwo }),
            MakeSampled(TEXT("ranks"), EAlembicPropertyType::Array, EAlembicDataType::Float32, 1, 1, { MakeBlock(3, ToBytes(TArray<float>({ 1, 2 }))), { 1, 2, 3 } }),
            MakeSampled(TEXT("scalar"), EAlembicPropertyType::Scalar, EAlembicDataType::Float32, 3, 1, { MakeBlock(4, ToBytes(TArray<float>({ 1, 2 }))) }),
            MakeSampled(TEXT("short"), EAlembicPropertyType::Array, EAlembicDataType::UInt8, 1, 1, { { 1, 2, 3, 4, 5 }, {} }),
            MakeSampled(TEXT("missing"), EAlembicPropertyType::Scalar, EAlembicDataType::UInt8, 1, 3, { MakeBlock(5, { 1 }) }),
            MakeSampled(TEXT("open"), EAlembicPropertyType::Array, EAlembicDataType::String, 1, 1, { MakeBlock(6, { 'a', 0, 'b' }), {} }),
            MakeSampled(TEXT("count"), EAlembicPropertyType::Array, EAlembicDataType::String, 1, 1, { MakeBlock(7, { 'a', 0, 'b', 0 }), Three }),
            MakeSampled(TEXT("pairs"), EAlembicPropertyType::Scalar, EAlembicDataType::String, 2, 1, { MakeBlock(8, { 'a', 0, 'b', 0, 'c', 0 }) }),
            MakeSampled(TEXT("zero"), EAlembicPropertyType::Array, EAlembicDataType::Float32, 0, 1, { MakeBlock(9, { 1, 2, 3, 4 }), {} }),
            MakeSampled(TEXT("none"), EAlembicPropertyType::Array, EAlembicDataType::Float32, 1, 0, {}),
        };
        Damaged.Top.Children = { Object };
        TEST_EXPECT(OpenArchive(Root + TEXT("/damaged"), Damaged, Archive, Error));
        const int32 Top = Archive.FindObject(TEXT("/o")) >= 0 ? Archive.GetObjectAt(Archive.FindObject(TEXT("/o"))).Properties : -1;
        const auto Refuses = [&](const CHAR_T* Name, const CHAR_T* Reason)
        {
            const int32 Property = Top >= 0 ? Archive.FindProperty(Top, Name) : -1;
            const bool  bStrings = Property >= 0 && Archive.GetProperty(Property).DataType == EAlembicDataType::String;
            const bool  bRefused = Property >= 0 && !(bStrings ? Archive.ReadStrings(Property, 0, Strings, Dimensions, Error) : Archive.ReadSample(Property, 2, Values, Dimensions, Error)) && Error.Contains(Reason);
            if (!bRefused)
            {
                LOG_ERROR("Expected '%s' refused naming '%s', got '%s'", Name, Reason, *Error);
            }

            return bRefused;
        };

        TEST_EXPECT(Refuses(TEXT("ragged"), TEXT("whole values")));
        TEST_EXPECT(Refuses(TEXT("shape"), TEXT("dimensions of 4 values but holds 6")));
        TEST_EXPECT(Refuses(TEXT("ranks"), TEXT("not a whole number of ranks")));
        TEST_EXPECT(Refuses(TEXT("scalar"), TEXT("one for a scalar")));
        TEST_EXPECT(Refuses(TEXT("short"), TEXT("not its key")));
        TEST_EXPECT(Refuses(TEXT("missing"), TEXT("no stored sample 2")));
        TEST_EXPECT(Refuses(TEXT("open"), TEXT("doesn't end its last string")));
        TEST_EXPECT(Refuses(TEXT("count"), TEXT("dimensions of 3 values but holds 2")));
        TEST_EXPECT(Refuses(TEXT("pairs"), TEXT("not whole values of 2")));
        TEST_EXPECT(Refuses(TEXT("zero"), TEXT("extent of 0")));
        TEST_EXPECT(Refuses(TEXT("none"), TEXT("has no samples")));

        FAlembicSampleKey Key;
        TEST_EXPECT(Top >= 0 && !Archive.ReadSampleKey(Archive.FindProperty(Top, TEXT("short")), 0, Key, Error) && Error.Contains(TEXT("too few for its key")));
        TEST_EXPECT(!Archive.ReadSample(-1, 0, Values, Dimensions, Error) && !Archive.ReadSample(Archive.GetNumProperties(), 0, Values, Dimensions, Error));
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}

// Schemas checked against Blender's export of one of each schema it writes, against the values Blender was given, and against transforms,
// visibility, instances and damaged schemas built here with their results worked out by hand

static bool IsNear(double Value, double Expected, double Tolerance = 1.0e-9)
{
    return std::fabs(Value - Expected) <= Tolerance;
}

// A point through a matrix for row vectors
static void TransformPoint(const FDoubleMatrix& Matrix, const double (&Point)[3], double (&OutPoint)[3])
{
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        OutPoint[Axis] = Point[0] * Matrix.M[0][Axis] + Point[1] * Matrix.M[1][Axis] + Point[2] * Matrix.M[2][Axis] + Matrix.M[3][Axis];
    }
}

static bool MovesTo(const FDoubleMatrix& Matrix, double X, double Y, double Z, double ToX, double ToY, double ToZ)
{
    const double Point[3] = { X, Y, Z };
    double       Moved[3];
    TransformPoint(Matrix, Point, Moved);
    return IsNear(Moved[0], ToX, 1.0e-12) && IsNear(Moved[1], ToY, 1.0e-12) && IsNear(Moved[2], ToZ, 1.0e-12);
}

static TArray<uint8> EncodeOps(std::initializer_list<uint8> Ops)
{
    TArray<uint8> Bytes;
    for (uint8 Op : Ops)
    {
        Bytes.Add(Op);
    }

    return Bytes;
}

// An Xform object with operations, their values, an inherits flag and a visibility, any left out when negative or empty
static FTestObject MakeXform(const FString& Name, const TArray<uint8>& Ops, const TArray<double>& Values, int32 Inherits = -1, int32 Visibility = 2, TArray<FTestObject> Children = {})
{
    FTestObject Object = MakeObject(Name, TEXT("schema=AbcGeom_Xform_v3;schemaObjTitle=AbcGeom_Xform_v3:.xform"), ::Move(Children));
    FTestProperty Xform = MakeProperty(TEXT(".xform"), EAlembicPropertyType::Compound, TEXT("schema=AbcGeom_Xform_v3"));
    if (!Ops.IsEmpty())
    {
        Xform.Children.Add(MakeSampled(TEXT(".ops"), EAlembicPropertyType::Scalar, EAlembicDataType::UInt8, static_cast<uint8>(Ops.Size()), 1, { MakeBlock(1, Ops) }));
        Xform.Children.Add(MakeSampled(TEXT(".vals"), EAlembicPropertyType::Scalar, EAlembicDataType::Float64, static_cast<uint8>(Values.Size()), 1, { MakeBlock(2, ToBytes(Values)) }));
    }

    if (Inherits >= 0)
    {
        Xform.Children.Add(MakeSampled(TEXT(".inherits"), EAlembicPropertyType::Scalar, EAlembicDataType::Bool, 1, 1, { MakeBlock(3, { static_cast<uint8>(Inherits) }) }));
    }

    Object.Properties.Add(Xform);
    if (Visibility != 2)
    {
        Object.Properties.Add(MakeSampled(TEXT("visible"), EAlembicPropertyType::Scalar, EAlembicDataType::Int8, 1, 1, { MakeBlock(4, { static_cast<uint8>(static_cast<int8>(Visibility)) }) }));
    }

    return Object;
}

// Curves of points and a point count each
static FTestObject MakeCurves(const FString& Name, const TArray<float>& Points, const TArray<int32>& Counts)
{
    FTestObject   Object = MakeObject(Name, TEXT("schema=AbcGeom_Curve_v2;schemaBaseType=AbcGeom_GeomBase_v1"));
    FTestProperty Geom   = MakeProperty(TEXT(".geom"), EAlembicPropertyType::Compound, TEXT("schema=AbcGeom_Curve_v2"));
    Geom.Children = { MakeSampled(TEXT("P"), EAlembicPropertyType::Array, EAlembicDataType::Float32, 3, 1, { MakeBlock(5, ToBytes(Points)), {} }),
                      MakeSampled(TEXT("nVertices"), EAlembicPropertyType::Array, EAlembicDataType::Int32, 1, 1, { MakeBlock(7, ToBytes(Counts)), {} }) };
    Object.Properties.Add(Geom);
    return Object;
}

bool AlembicSchemas_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("AlembicSchemasTests.Scratch"));
    File::DeleteDirectoryTree(Root);

    TEST_SECTION(TEXT("Blender's export of one of each schema: what each object is, an instance of a collection's cone, transforms, face sets, colours, a SubD, curves, a NURBS patch, points and a camera"));
    {
        FAlembicArchive Archive;
        FString         Error;
        TEST_EXPECT(Archive.Open(GetAlembicFixturePath(TEXT("blender_schemas.abc")), Error) && Archive.GetWarnings().IsEmpty());
        const auto Find = [&](const CHAR_T* Path)
        {
            return Archive.FindObject(Path);
        };

        const int32 CubeShape = Find(TEXT("/Cube/Cube"));
        const int32 Plane     = Find(TEXT("/Plane/Plane"));
        const int32 Smooth    = Find(TEXT("/Smooth/Cube_001"));
        const int32 Curve     = Find(reinterpret_cast<const char*>(u8"/Curve/BézierCurve"));
        const int32 Surface   = Find(TEXT("/Surface/SurfPatch_0"));
        const int32 Particles = Find(TEXT("/Emitter/Particles"));
        const int32 Camera    = Find(TEXT("/Camera/Camera"));
        // Blender writes whichever instance of the collection it reaches first as the cone and the other as an instance of it
        const int32 FirstCone  = Find(TEXT("/First/Cone-0/Cone"));
        const int32 SecondCone = Find(TEXT("/Second/Cone-0/Cone"));
        const bool  bFirstIsInstance = FirstCone >= 0 && Archive.GetObjectAt(FirstCone).InstanceSource >= 0;
        const int32 Instance   = bFirstIsInstance ? FirstCone : SecondCone;
        const int32 Source     = bFirstIsInstance ? SecondCone : FirstCone;
        TEST_EXPECT(AlembicSchemas::GetSchema(Archive, 0) == EAlembicSchema::None && AlembicSchemas::GetSchema(Archive, Find(TEXT("/Cube"))) == EAlembicSchema::Xform);
        TEST_EXPECT(AlembicSchemas::GetSchema(Archive, CubeShape) == EAlembicSchema::PolyMesh && AlembicSchemas::GetSchema(Archive, Find(TEXT("/Cube/Cube/default"))) == EAlembicSchema::FaceSet);
        TEST_EXPECT(AlembicSchemas::GetSchema(Archive, Smooth) == EAlembicSchema::SubD && AlembicSchemas::GetSchema(Archive, Curve) == EAlembicSchema::Curves);
        TEST_EXPECT(AlembicSchemas::GetSchema(Archive, Surface) == EAlembicSchema::NuPatch && AlembicSchemas::GetSchema(Archive, Particles) == EAlembicSchema::Points);
        TEST_EXPECT(AlembicSchemas::GetSchema(Archive, Camera) == EAlembicSchema::Camera && AlembicSchemas::GetSchema(Archive, -1) == EAlembicSchema::None);

        // The second instance of the collection is written as an instance of the first's cone, and reads as it
        FAlembicPolyMesh InstanceMesh;
        FAlembicPolyMesh SourceMesh;
        TEST_EXPECT(Instance >= 0 && Source >= 0 && Archive.GetObjectAt(Instance).InstanceSource == Source && AlembicSchemas::ResolveInstance(Archive, Instance) == Source);
        TEST_EXPECT(AlembicSchemas::GetSchema(Archive, Instance) == EAlembicSchema::PolyMesh && AlembicSchemas::ReadPolyMesh(Archive, Instance, {}, InstanceMesh, Error) && AlembicSchemas::ReadPolyMesh(Archive, Source, {}, SourceMesh, Error));
        TEST_EXPECT(InstanceMesh.Positions == SourceMesh.Positions && InstanceMesh.FaceCounts.Size() == 7 && InstanceMesh.Positions.Size() == 7 * 3);

        // Blender's Z-up placements become Alembic's Y-up: (x, y, z) to (x, z, -y)
        FDoubleMatrix World;
        TEST_EXPECT(AlembicSchemas::ComputeWorldTransform(Archive, Plane, {}, World, Error) && MovesTo(World, 0, 0, 0, 0, 0, -4));
        TEST_EXPECT(AlembicSchemas::ComputeWorldTransform(Archive, FirstCone, {}, World, Error) && MovesTo(World, 0, 0, 0, -4, 0, 0));
        TEST_EXPECT(AlembicSchemas::ComputeWorldTransform(Archive, SecondCone, {}, World, Error) && MovesTo(World, 0, 0, 0, -8, 0, 0));
        TEST_EXPECT(AlembicSchemas::ComputeWorldTransform(Archive, Camera, {}, World, Error) && MovesTo(World, 0, 0, 0, 0, 2, 8));
        FAlembicXform Xform;
        TEST_EXPECT(AlembicSchemas::ReadXform(Archive, Find(TEXT("/Plane")), {}, Xform, Error) && Xform.Ops.Size() == 1 && Xform.Ops[0].Type == EAlembicXformOpType::Matrix && Xform.bInherits);
        TEST_EXPECT(AlembicSchemas::IsVisible(Archive, Plane, {}) && AlembicSchemas::GetVisibility(Archive, Find(TEXT("/Plane")), {}) == EAlembicVisibility::Visible && AlembicSchemas::GetVisibility(Archive, Plane, {}) == EAlembicVisibility::Deferred);
        TEST_EXPECT(!AlembicSchemas::ReadXform(Archive, Plane, {}, Xform, Error) && Error.Contains(TEXT("isn't a transform")));
        Error = FString();

        // The plane cut once each way: 9 points and 4 quads, the two faces on each side a face set of their material
        FAlembicPolyMesh        Mesh;
        TArray<FAlembicFaceSet> FaceSets;
        TEST_EXPECT(AlembicSchemas::ReadPolyMesh(Archive, Plane, {}, Mesh, Error) && Mesh.Positions.Size() == 27 && Mesh.FaceCounts == TArray<int32>({ 4, 4, 4, 4 }) && Mesh.Bounds.bValid);
        TEST_EXPECT(Mesh.UVs.bPresent && Mesh.UVs.bIndexed && Mesh.UVs.Extent == 2 && Mesh.Normals.bPresent && !Mesh.Normals.bIndexed && Mesh.Normals.Scope == EAlembicGeometryScope::FaceVarying);
        TEST_EXPECT(AlembicSchemas::ReadFaceSets(Archive, Plane, {}, FaceSets, Error) && FaceSets.Size() == 2);
        TArray<int32> Covered;
        for (const FAlembicFaceSet& FaceSet : FaceSets)
        {
            TEST_EXPECT((FaceSet.Name == TEXT("Red") || FaceSet.Name == TEXT("Blue")) && FaceSet.Faces.Size() == 2 && !FaceSet.bExclusive);
            Covered.Append(FaceSet.Faces);
        }

        Covered.Sort();
        TEST_EXPECT(Covered == TArray<int32>({ 0, 1, 2, 3 }) && AlembicSchemas::GetTopologyVariance(Archive, Plane) == EAlembicTopologyVariance::Constant);

        // Its colour per corner, written as the attribute stores it, in sRGB: green a half in linear, red and blue adding to 1 in linear,
        // alpha 1
        TArray<FString>           Names;
        TArray<FAlembicGeomParam> Params;
        FAlembicFloatParam        Colours;
        AlembicSchemas::GetArbitraryParams(Archive, Plane, Names, Params);
        TEST_EXPECT(Names == TArray<FString>({ TEXT("Col") }) && AlembicSchemas::ReadFloatParam(Archive, Params.IsEmpty() ? -1 : Params[0].Property, {}, Colours, Error));
        TEST_EXPECT(Colours.bPresent && Colours.Scope == EAlembicGeometryScope::FaceVarying && Colours.Extent == 4 && Colours.Indices.Size() == 16);
        const auto ToLinear = [](double Value)
        {
            return Value <= 0.04045 ? Value / 12.92 : std::pow((Value + 0.055) / 1.055, 2.4);
        };

        bool bColours = Colours.Indices.Size() == 16;
        for (uint32 Index : Colours.Indices)
        {
            const float* Colour = Colours.Values.Data() + Index * 4;
            bColours = bColours && IsNear(ToLinear(Colour[1]), 0.5, 0.005) && IsNear(ToLinear(Colour[0]) + ToLinear(Colour[2]), 1.0, 0.01) && Colour[3] == 1.0f;
        }

        TEST_EXPECT(bColours);

        // The subdivided cube: Catmull-Clark by default, four creased edges of one sharpness
        FAlembicSubD SubD;
        TEST_EXPECT(AlembicSchemas::ReadSubD(Archive, Smooth, {}, SubD, Error) && SubD.Scheme == TEXT("catmull-clark") && SubD.Positions.Size() == 24 && SubD.FaceCounts.Size() == 6);
        TEST_EXPECT(SubD.CreaseLengths == TArray<int32>({ 2, 2, 2, 2 }) && SubD.CreaseIndices.Size() == 8 && SubD.CreaseSharpnesses.Size() == 4 && SubD.CreaseSharpnesses[0] > 0.0f);
        TEST_EXPECT(SubD.CreaseSharpnesses.Size() == 4 && SubD.CreaseSharpnesses[0] == SubD.CreaseSharpnesses[3] && SubD.UVs.bPresent && SubD.Holes.IsEmpty());

        // The Bezier curve primitive: two points with their handles, a cubic Bezier of 4 points, a width per point and no knots; the
        // NURBS surface primitive of 4 by 4 points of order 4, which Blender writes as order 5 with a knot added at each end
        FAlembicCurves Curves;
        TEST_EXPECT(AlembicSchemas::ReadCurves(Archive, Curve, {}, Curves, Error) && Curves.NumVertices == TArray<int32>({ 4 }) && Curves.Type == EAlembicCurveType::Cubic);
        TEST_EXPECT(Curves.Basis == EAlembicCurveBasis::Bezier && Curves.Wrap == EAlembicCurveWrap::NonPeriodic && Curves.Widths.bPresent && Curves.Widths.Values.Size() == 2 && Curves.Knots.IsEmpty());
        FAlembicNuPatch Patch;
        TEST_EXPECT(AlembicSchemas::ReadNuPatch(Archive, Surface, {}, Patch, Error) && Patch.NumU == 4 && Patch.NumV == 4 && Patch.UOrder == 5 && Patch.VOrder == 5 && Patch.UKnots.Size() == 10 && Patch.Weights.Size() == 16);
        FAlembicPoints Points;
        TEST_EXPECT(AlembicSchemas::ReadPoints(Archive, Particles, {}, Points, Error) && Points.Positions.Size() == 24 && Points.Ids.Size() == 8 && Points.Velocities.Size() == 24 && Points.Widths.bPresent);
        FAlembicCamera CameraSample;
        TEST_EXPECT(AlembicSchemas::ReadCamera(Archive, Camera, {}, CameraSample, Error) && IsNear(CameraSample.FocalLength, 35.0) && IsNear(CameraSample.HorizontalAperture, 3.6));
        TEST_EXPECT(IsNear(CameraSample.NearClippingPlane, 0.5) && IsNear(CameraSample.FarClippingPlane, 200.0) && CameraSample.FilmBackOps.IsEmpty());
        if (!Error.IsEmpty())
        {
            LOG_ERROR("blender_schemas: %s", *Error);
        }

        // The moving cube's transform is one matrix op; the grid whose shape key moves keeps its topology
        FAlembicArchive Scene;
        FAlembicArchive Return;
        TEST_EXPECT(Scene.Open(GetAlembicFixturePath(TEXT("blender_scene.abc")), Error) && AlembicSchemas::ReadXform(Scene, Scene.FindObject(TEXT("/Cube")), FAlembicSampleSelector::AtIndex(9), Xform, Error));
        TEST_EXPECT(Xform.Ops.Size() == 1 && Xform.Ops[0].Type == EAlembicXformOpType::Matrix && IsNear(Xform.Matrix.M[3][0], 3.0) && Xform.Matrix.M[3][3] == 1.0);
        TEST_EXPECT(AlembicSchemas::ReadXform(Scene, Scene.FindObject(TEXT("/Cube")), FAlembicSampleSelector::AtTime(1.0 / 24.0), Xform, Error) && Xform.Matrix.M[3][0] == 0.0);
        TEST_EXPECT(Return.Open(GetAlembicFixturePath(TEXT("blender_return.abc")), Error) && AlembicSchemas::GetTopologyVariance(Return, Return.FindObject(TEXT("/Grid/Grid"))) == EAlembicTopologyVariance::Homogeneous);
        TEST_EXPECT(AlembicSchemas::ReadPolyMesh(Return, Return.FindObject(TEXT("/Grid/Grid")), FAlembicSampleSelector::AtTime(5.0 / 24.0, EAlembicSampleSelect::Near), Mesh, Error) && IsNear(Mesh.Positions[1], 0.25, 1.0e-6));
    }

    TEST_SECTION(TEXT("Transform operations of every kind composed as Alembic composes them, inheritance, visibility through the hierarchy, and transforms Alembic can't read"));
    {
        // Translate (1, 2, 3), rotate 90 degrees about Z and scale by 2, the scale applied first: (1, 0, 0) to (2, 0, 0) to (0, 2, 0) to
        // (1, 4, 3); a child that doesn't inherit stands on its own; a hidden parent hides a deferred child but not a visible one
        FTestArchive Built = MakeArchive(FString(), 1);
        FTestObject  Parent = MakeXform(TEXT("parent"), EncodeOps({ 0x10, 0x60, 0x00 }), { 1, 2, 3, 90, 2, 2, 2 }, 1, 0,
                                        { MakeXform(TEXT("child"), EncodeOps({ 0x10 }), { 10, 0, 0 }, 1, -1), MakeXform(TEXT("loose"), EncodeOps({ 0x10 }), { 10, 0, 0 }, 0, 1) });
        Built.Top.Children = { Parent, MakeXform(TEXT("axes"), EncodeOps({ 0x24, 0x40, 0x50, 0x30 }), { 0, 0, 2, 90, 90, 90, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 5, 6, 7, 1 }),
                               MakeXform(TEXT("short"), EncodeOps({ 0x10, 0x30 }), { 1, 2, 3 }), MakeXform(TEXT("strange"), EncodeOps({ 0x70 }), { 1 }), MakeXform(TEXT("bare"), {}, {}) };

        // 16 matrices, whose values are missing
        FTestObject Valueless = MakeXform(TEXT("valueless"), EncodeOps({ 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30 }), { 1 });
        Valueless.Properties[0].Children.Resize(1);
        Built.Top.Children.Add(Valueless);

        FAlembicArchive Archive;
        FString         Error;
        FAlembicXform   Xform;
        FDoubleMatrix   World;
        TEST_EXPECT(OpenArchive(Root + TEXT("/xforms"), Built, Archive, Error));
        TEST_EXPECT(AlembicSchemas::ReadXform(Archive, Archive.FindObject(TEXT("/parent")), {}, Xform, Error) && Xform.Ops.Size() == 3 && Xform.Ops[1].Type == EAlembicXformOpType::RotateZ);
        TEST_EXPECT(MovesTo(Xform.Matrix, 1, 0, 0, 1, 4, 3) && Xform.bInherits && Xform.bConstantIdentity);
        TEST_EXPECT(AlembicSchemas::ComputeWorldTransform(Archive, Archive.FindObject(TEXT("/parent/child")), {}, World, Error) && MovesTo(World, 0, 0, 0, 1, 22, 3));
        TEST_EXPECT(AlembicSchemas::ComputeWorldTransform(Archive, Archive.FindObject(TEXT("/parent/loose")), {}, World, Error) && MovesTo(World, 0, 0, 0, 10, 0, 0));

        // Rotate about (0, 0, 2) by 90, about X and about Y by 90, then a matrix translating by (5, 6, 7); the hint stays with its operation
        TEST_EXPECT(AlembicSchemas::ReadXform(Archive, Archive.FindObject(TEXT("/axes")), {}, Xform, Error) && Xform.Ops.Size() == 4 && Xform.Ops[0].Hint == 4);
        TArray<FAlembicXformOp> Single;
        Single.Add(Xform.Ops.Size() == 4 ? Xform.Ops[0] : FAlembicXformOp());
        TEST_EXPECT(MovesTo(AlembicSchemas::ComposeXformOps(Single), 1, 0, 0, 0, 1, 0));
        Single[0] = Xform.Ops.Size() == 4 ? Xform.Ops[1] : FAlembicXformOp();
        TEST_EXPECT(MovesTo(AlembicSchemas::ComposeXformOps(Single), 0, 1, 0, 0, 0, 1));
        Single[0] = Xform.Ops.Size() == 4 ? Xform.Ops[2] : FAlembicXformOp();
        TEST_EXPECT(MovesTo(AlembicSchemas::ComposeXformOps(Single), 0, 0, 1, 1, 0, 0));
        Single[0] = Xform.Ops.Size() == 4 ? Xform.Ops[3] : FAlembicXformOp();
        TEST_EXPECT(MovesTo(AlembicSchemas::ComposeXformOps(Single), 1, 1, 1, 6, 7, 8) && MovesTo(AlembicSchemas::ComposeXformOps({}), 1, 2, 3, 1, 2, 3));

        TEST_EXPECT(!AlembicSchemas::IsVisible(Archive, Archive.FindObject(TEXT("/parent")), {}) && !AlembicSchemas::IsVisible(Archive, Archive.FindObject(TEXT("/parent/child")), {}));
        TEST_EXPECT(AlembicSchemas::IsVisible(Archive, Archive.FindObject(TEXT("/parent/loose")), {}) && AlembicSchemas::IsVisible(Archive, Archive.FindObject(TEXT("/axes")), {}));
        TEST_EXPECT(AlembicSchemas::GetVisibility(Archive, Archive.FindObject(TEXT("/parent/child")), {}) == EAlembicVisibility::Deferred);

        TEST_EXPECT(!AlembicSchemas::ReadXform(Archive, Archive.FindObject(TEXT("/short")), {}, Xform, Error) && Error.Contains(TEXT("3 transform values for operations of 19")) && Xform.Ops.IsEmpty());
        TEST_EXPECT(!AlembicSchemas::ReadXform(Archive, Archive.FindObject(TEXT("/valueless")), {}, Xform, Error) && Error.Contains(TEXT("0 transform values for operations of 256")));
        TEST_EXPECT(!AlembicSchemas::ReadXform(Archive, Archive.FindObject(TEXT("/strange")), {}, Xform, Error) && Error.Contains(TEXT("operation 7")));
        TEST_EXPECT(AlembicSchemas::ReadXform(Archive, Archive.FindObject(TEXT("/bare")), {}, Xform, Error) && Xform.Ops.IsEmpty() && MovesTo(Xform.Matrix, 1, 2, 3, 1, 2, 3));
    }

    TEST_SECTION(TEXT("Instances of instances, a path through an instance, an instance whose source is missing, and geometry Alembic can't read"));
    {
        FTestArchive Built = MakeArchive(FString(), 1);
        FTestObject  Group = MakeXform(TEXT("group"), {}, {}, -1, 2, { MakeMesh(TEXT("tri"), { 0, 0, 0, 1, 0, 0, 0, 1, 0 }, { 0, 1, 2 }, { 3 }) });
        FTestObject  Holder = MakeXform(TEXT("holder"), {}, {}, -1, 2, { MakeInstance(TEXT("copy"), "/group") });
        Built.Top.Children = { Group, Holder, MakeInstance(TEXT("second"), "/holder/copy/tri"), MakeInstance(TEXT("chain"), "/second"), MakeInstance(TEXT("lost"), "/nowhere/tri"),
                               MakeMesh(TEXT("counts"), { 0, 0, 0, 1, 0, 0, 0, 1, 0 }, { 0, 1, 2 }, { 4 }), MakeMesh(TEXT("range"), { 0, 0, 0, 1, 0, 0, 0, 1, 0 }, { 0, 1, 5 }, { 3 }),
                               MakeMesh(TEXT("flat"), { 0, 0, 1, 0, 0, 1 }, { 0, 1, 2 }, { 3 }, 2), MakeMesh(TEXT("negative"), { 0, 0, 0, 1, 0, 0, 0, 1, 0 }, { 0, 1, 2 }, { 4, -1 }),
                               MakeCurves(TEXT("hair"), { 0, 0, 0, 1, 0, 0, 0, 1, 0 }, { 2, 1 }), MakeCurves(TEXT("undone"), { 0, 0, 0, 1, 0, 0, 0, 1, 0 }, { 3, -7 }) };
        FTestObject Missing = MakeMesh(TEXT("missing"), { 0, 0, 0 }, {}, {});
        Missing.Properties[0].Children.RemoveAt(1);
        Built.Top.Children.Add(Missing);

        FAlembicArchive Archive;
        FString         Error;
        TEST_EXPECT(OpenArchive(Root + TEXT("/instances"), Built, Archive, Error));
        const int32 Triangle = Archive.FindObject(TEXT("/group/tri"));
        TEST_CHECK(Archive.FindObject(TEXT("/holder/copy")) >= 0 && Archive.FindObject(TEXT("/second")) >= 0 && Archive.FindObject(TEXT("/lost")) >= 0);
        TEST_EXPECT(Archive.GetObjectAt(Archive.FindObject(TEXT("/holder/copy"))).InstanceSource == Archive.FindObject(TEXT("/group")));
        TEST_EXPECT(Archive.GetObjectAt(Archive.FindObject(TEXT("/second"))).InstanceSource == Triangle && AlembicSchemas::ResolveInstance(Archive, Archive.FindObject(TEXT("/chain"))) == Triangle);
        TEST_EXPECT(Archive.GetObjectAt(Archive.FindObject(TEXT("/lost"))).InstanceSource == -1 && Archive.GetWarnings().Size() == 1 && Archive.GetWarnings()[0].Contains(TEXT("/lost")));
        FAlembicPolyMesh Mesh;
        TEST_EXPECT(AlembicSchemas::ReadPolyMesh(Archive, Archive.FindObject(TEXT("/chain")), {}, Mesh, Error) && Mesh.FaceCounts == TArray<int32>({ 3 }) && !Mesh.UVs.bPresent && Mesh.Velocities.IsEmpty());

        TEST_EXPECT(!AlembicSchemas::ReadPolyMesh(Archive, Archive.FindObject(TEXT("/counts")), {}, Mesh, Error) && Error.Contains(TEXT("add up to 4 corners where it has 3")));
        TEST_EXPECT(!AlembicSchemas::ReadPolyMesh(Archive, Archive.FindObject(TEXT("/negative")), {}, Mesh, Error) && Error.Contains(TEXT("face 1 has -1 corners")));
        TEST_EXPECT(!AlembicSchemas::ReadPolyMesh(Archive, Archive.FindObject(TEXT("/range")), {}, Mesh, Error) && Error.Contains(TEXT("point 5 of 3")));
        TEST_EXPECT(!AlembicSchemas::ReadPolyMesh(Archive, Archive.FindObject(TEXT("/flat")), {}, Mesh, Error) && Error.Contains(TEXT("not 3")));
        TEST_EXPECT(!AlembicSchemas::ReadPolyMesh(Archive, Archive.FindObject(TEXT("/missing")), {}, Mesh, Error) && Error.Contains(TEXT("has no .faceIndices")));
        TEST_EXPECT(!AlembicSchemas::ReadPolyMesh(Archive, Archive.FindObject(TEXT("/group")), {}, Mesh, Error) && Error.Contains(TEXT("isn't a polygon mesh")));
        FAlembicCurves Curves;
        TEST_EXPECT(!AlembicSchemas::ReadCurves(Archive, Triangle, {}, Curves, Error) && Error.Contains(TEXT("isn't curves")));
        TEST_EXPECT(AlembicSchemas::ReadCurves(Archive, Archive.FindObject(TEXT("/hair")), {}, Curves, Error) && Curves.NumVertices == TArray<int32>({ 2, 1 }));
        TEST_EXPECT(!AlembicSchemas::ReadCurves(Archive, Archive.FindObject(TEXT("/undone")), {}, Curves, Error) && Error.Contains(TEXT("curve 1 has -7 points")));
    }

    TEST_SECTION(TEXT("Instances that would hold themselves, paths through instances whose paths pass through instances, and an instance of a hidden object"));
    {
        // A group holding two instances of itself; two groups each holding an instance of the other; and an instance of a group that holds
        // one of those, which isn't in the circle and stays
        FTestArchive Built = MakeArchive(FString(), 1);
        Built.Top.Children = { MakeObject(TEXT("loop"), FString(), { MakeInstance(TEXT("one"), "/loop"), MakeInstance(TEXT("two"), "/loop"), MakeObject(TEXT("leaf")) }),
                               MakeObject(TEXT("left"), FString(), { MakeInstance(TEXT("toRight"), "/right") }), MakeObject(TEXT("right"), FString(), { MakeInstance(TEXT("toLeft"), "/left") }),
                               MakeInstance(TEXT("outside"), "/left"), MakeInstance(TEXT("sheet"), "/loop/leaf"), MakeInstance(TEXT("ping"), "/pong"), MakeInstance(TEXT("pong"), "/ping") };

        FAlembicArchive Archive;
        FString         Error;
        const auto SourceOf = [&](const CHAR_T* Path)
        {
            const int32 Object = Archive.FindObject(Path);
            return Object >= 0 ? Archive.GetObjectAt(Object).InstanceSource : -2;
        };

        TEST_EXPECT(OpenArchive(Root + TEXT("/circles"), Built, Archive, Error) && Archive.GetWarnings().Size() == 6);
        TEST_EXPECT(SourceOf(TEXT("/loop/one")) == -1 && SourceOf(TEXT("/loop/two")) == -1 && SourceOf(TEXT("/left/toRight")) == -1 && SourceOf(TEXT("/right/toLeft")) == -1 && SourceOf(TEXT("/ping")) == -1 && SourceOf(TEXT("/pong")) == -1);
        TEST_EXPECT(SourceOf(TEXT("/outside")) == Archive.FindObject(TEXT("/left")) && SourceOf(TEXT("/sheet")) == Archive.FindObject(TEXT("/loop/leaf")));
        bool bNamed = false;
        for (const FString& Warning : Archive.GetWarnings())
        {
            bNamed = bNamed || Warning.Contains(TEXT("'/loop/one' is an instance of '/loop', which holds it"));
        }

        TEST_EXPECT(bNamed);

        // Nested groups X8 to X0, each holding an instance of itself by a path that goes 16 times through the instance in the group around it:
        // every source is found, looked up once each, before the circles they make are cut
        FString     Prefix;
        FTestObject Nested;
        TArray<FTestObject> Groups;
        for (int32 Level = 8; Level >= 0; --Level)
        {
            FString Path = Prefix;
            for (int32 Repeat = 0; Level < 8 && Repeat < 16; ++Repeat)
            {
                Path += FString::Printf(TEXT("/a%d"), Level + 1);
            }

            Path   += FString::Printf(TEXT("/X%d"), Level);
            Prefix += FString::Printf(TEXT("/X%d"), Level);
            Groups.Add(MakeObject(FString::Printf(TEXT("X%d"), Level), FString(), { MakeInstance(FString::Printf(TEXT("a%d"), Level), reinterpret_cast<const char*>(StringCast<UTF8CHAR>(*Path).Get())) }));
        }

        for (int32 Index = Groups.Size() - 2; Index >= 0; --Index)
        {
            Groups[Index].Children.Add(Groups[Index + 1]);
        }

        Built.Top.Children = { Groups[0] };
        TEST_EXPECT(OpenArchive(Root + TEXT("/nested"), Built, Archive, Error) && Archive.GetNumObjects() == 19 && Archive.GetWarnings().Size() == 9);
        for (const FString& Warning : Archive.GetWarnings())
        {
            TEST_EXPECT(Warning.Contains(TEXT("which holds it")));
        }

        // An instance is as visible as its source, whatever it says itself, as Alembic reads it
        FTestObject Copy = MakeInstance(TEXT("copy"), "/hidden");
        Copy.Properties.Add(MakeSampled(TEXT("visible"), EAlembicPropertyType::Scalar, EAlembicDataType::Int8, 1, 1, { MakeBlock(4, { 1 }) }));
        Built.Top.Children = { MakeXform(TEXT("hidden"), {}, {}, -1, 0), MakeXform(TEXT("shown"), {}, {}, -1, 1), Copy, MakeInstance(TEXT("other"), "/shown") };
        TEST_EXPECT(OpenArchive(Root + TEXT("/hidden"), Built, Archive, Error));
        TEST_EXPECT(AlembicSchemas::GetVisibility(Archive, Archive.FindObject(TEXT("/copy")), {}) == EAlembicVisibility::Hidden && !AlembicSchemas::IsVisible(Archive, Archive.FindObject(TEXT("/copy")), {}));
        TEST_EXPECT(AlembicSchemas::GetVisibility(Archive, Archive.FindObject(TEXT("/other")), {}) == EAlembicVisibility::Visible && AlembicSchemas::GetVisibility(Archive, -1, {}) == EAlembicVisibility::Deferred);
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}

// SubDs refined and NURBS patches tessellated: Blender's creased cube against Blender's own Subdivision modifier at level 2, Blender's
// NURBS surface against Blender's own evaluation of it, and cages and patches built here against results worked out by hand

// The distance from a point to a triangle
static double DistanceToTriangle(const double* Point, const double* A, const double* B, const double* C)
{
    // Closest point on the triangle by its barycentric region, after Ericson's Real-Time Collision Detection, 5.1.5
    double AB[3];
    double AC[3];
    double AP[3];
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        AB[Axis] = B[Axis] - A[Axis];
        AC[Axis] = C[Axis] - A[Axis];
        AP[Axis] = Point[Axis] - A[Axis];
    }

    const auto Dot = [](const double* X, const double* Y) { return X[0] * Y[0] + X[1] * Y[1] + X[2] * Y[2]; };
    const double D1 = Dot(AB, AP);
    const double D2 = Dot(AC, AP);
    double       Closest[3];
    const auto   Set = [&](double S, double T)
    {
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Closest[Axis] = A[Axis] + S * AB[Axis] + T * AC[Axis];
        }
    };

    double BP[3];
    double CP[3];
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        BP[Axis] = Point[Axis] - B[Axis];
        CP[Axis] = Point[Axis] - C[Axis];
    }

    const double D3 = Dot(AB, BP);
    const double D4 = Dot(AC, BP);
    const double D5 = Dot(AB, CP);
    const double D6 = Dot(AC, CP);
    const double VC = D1 * D4 - D3 * D2;
    const double VB = D5 * D2 - D1 * D6;
    const double VA = D3 * D6 - D5 * D4;
    if (D1 <= 0.0 && D2 <= 0.0)
    {
        Set(0.0, 0.0);
    }
    else if (D3 >= 0.0 && D4 <= D3)
    {
        Set(1.0, 0.0);
    }
    else if (D6 >= 0.0 && D5 <= D6)
    {
        Set(0.0, 1.0);
    }
    else if (VC <= 0.0 && D1 >= 0.0 && D3 <= 0.0)
    {
        Set(D1 / (D1 - D3), 0.0);
    }
    else if (VB <= 0.0 && D2 >= 0.0 && D6 <= 0.0)
    {
        Set(0.0, D2 / (D2 - D6));
    }
    else if (VA <= 0.0 && (D4 - D3) >= 0.0 && (D5 - D6) >= 0.0)
    {
        const double W = (D4 - D3) / ((D4 - D3) + (D5 - D6));
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Closest[Axis] = B[Axis] + W * (C[Axis] - B[Axis]);
        }
    }
    else
    {
        const double Denominator = 1.0 / (VA + VB + VC);
        Set(VB * Denominator, VC * Denominator);
    }

    double Distance = 0.0;
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        Distance += (Point[Axis] - Closest[Axis]) * (Point[Axis] - Closest[Axis]);
    }

    return std::sqrt(Distance);
}

static double GetMeshArea(const FAlembicSurfaceMesh& Mesh)
{
    double Area  = 0.0;
    int32  First = 0;
    for (int32 Count : Mesh.FaceCounts)
    {
        for (int32 Corner = 1; Corner + 1 < Count; ++Corner)
        {
            const float* A = Mesh.Positions.Data() + Mesh.FaceIndices[First] * 3;
            const float* B = Mesh.Positions.Data() + Mesh.FaceIndices[First + Corner] * 3;
            const float* C = Mesh.Positions.Data() + Mesh.FaceIndices[First + Corner + 1] * 3;
            const double X = (B[1] - A[1]) * (C[2] - A[2]) - (B[2] - A[2]) * (C[1] - A[1]);
            const double Y = (B[2] - A[2]) * (C[0] - A[0]) - (B[0] - A[0]) * (C[2] - A[2]);
            const double Z = (B[0] - A[0]) * (C[1] - A[1]) - (B[1] - A[1]) * (C[0] - A[0]);
            Area += 0.5 * std::sqrt(X * X + Y * Y + Z * Z);
        }

        First += Count;
    }

    return Area;
}

// A cage of a W by H grid of unit quads in the XY plane, with UVs per corner from the points' positions
static FAlembicSubD MakeGridCage(int32 Width, int32 Height)
{
    FAlembicSubD SubD;
    SubD.Scheme = TEXT("catmull-clark");
    for (int32 Y = 0; Y <= Height; ++Y)
    {
        for (int32 X = 0; X <= Width; ++X)
        {
            SubD.Positions.Append({ static_cast<float>(X), static_cast<float>(Y), 0.0f });
        }
    }

    for (int32 Y = 0; Y < Height; ++Y)
    {
        for (int32 X = 0; X < Width; ++X)
        {
            const int32 Corner = Y * (Width + 1) + X;
            SubD.FaceIndices.Append({ Corner, Corner + 1, Corner + Width + 2, Corner + Width + 1 });
            SubD.FaceCounts.Add(4);
            for (int32 Index : { Corner, Corner + 1, Corner + Width + 2, Corner + Width + 1 })
            {
                SubD.UVs.Values.Append({ SubD.Positions[Index * 3] / Width, SubD.Positions[Index * 3 + 1] / Height });
            }
        }
    }

    SubD.UVs.bPresent = true;
    SubD.UVs.Scope    = EAlembicGeometryScope::FaceVarying;
    SubD.UVs.Extent   = 2;
    return SubD;
}

bool AlembicSurfaces_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Blender's creased cube refined at level 2 against Blender's Subdivision modifier, and its NURBS surface tessellated against Blender's evaluation of it"));
    {
        FJsonValue      Expected;
        FAlembicArchive Archive;
        FString         Error;
        TEST_EXPECT(Json::LoadFromFile(GetAlembicFixturePath(TEXT("blender_schemas.json")), Expected) && Archive.Open(GetAlembicFixturePath(TEXT("blender_schemas.abc")), Error));
        const FJsonValue& Scene = *Expected.Find(TEXT("scene"));

        // The same points as the modifier's, matched each to its nearest, and the same quads
        FAlembicSubD        SubD;
        FAlembicSurfaceMesh Refined;
        const FJsonValue&   Smooth = *Scene.Find(TEXT("smooth_level_2"));
        const FJsonValue&   SmoothPoints = *Smooth.Find(TEXT("positions"));
        TEST_EXPECT(AlembicSchemas::ReadSubD(Archive, Archive.FindObject(TEXT("/Smooth/Cube_001")), {}, SubD, Error) && AlembicSchemas::RefineSubD(SubD, 2, Refined, Error));
        TEST_EXPECT(Refined.Positions.Size() == SmoothPoints.Num() && Refined.FaceCounts.Size() == Smooth.Find(TEXT("faces"))->GetInt64Or(-1) && Refined.Warnings.IsEmpty());
        TEST_EXPECT(Refined.UVs.Size() == Refined.FaceIndices.Size() * 2 && Refined.BaseFaces.Size() == Refined.FaceCounts.Size() && Refined.Normals.IsEmpty());
        bool         bMatched = Refined.Positions.Size() == SmoothPoints.Num();
        TArray<bool> Taken;
        Taken.Reset(SmoothPoints.Num() / 3, false);
        for (int32 Point = 0; bMatched && Point * 3 < Refined.Positions.Size(); ++Point)
        {
            double Nearest = 1.0e30;
            int32  Match   = -1;
            for (int32 Other = 0; Other < Taken.Size(); ++Other)
            {
                double Distance = 0.0;
                for (int32 Axis = 0; Axis < 3; ++Axis)
                {
                    const double Difference = Refined.Positions[Point * 3 + Axis] - SmoothPoints[Other * 3 + Axis].GetDoubleOr(0.0);
                    Distance += Difference * Difference;
                }

                if (Distance < Nearest)
                {
                    Nearest = Distance;
                    Match   = Other;
                }
            }

            bMatched = Match >= 0 && Nearest < 1.0e-10 && !Taken[Match];
            if (bMatched)
            {
                Taken[Match] = true;
            }
            else
            {
                LOG_ERROR("Refined cube: point %d lies %g from the modifier's nearest, or shares it with another", Point, std::sqrt(Nearest));
            }
        }

        TEST_EXPECT(bMatched);

        // Every point of Blender's evaluation of the surface lies on the tessellation, which keeps the surface's corners
        FAlembicNuPatch     Patch;
        FAlembicSurfaceMesh Tessellated;
        const FJsonValue&   SurfacePoints = *Scene.Find(TEXT("surface_mesh"))->Find(TEXT("positions"));
        TEST_EXPECT(AlembicSchemas::ReadNuPatch(Archive, Archive.FindObject(TEXT("/Surface/SurfPatch_0")), {}, Patch, Error) && AlembicSchemas::TessellateNuPatch(Patch, 64, Tessellated, Error));
        TEST_EXPECT(Tessellated.Warnings.Size() == 1 && Tessellated.Warnings[0].Contains(TEXT("Blender")) && Tessellated.FaceCounts.Size() == 64 * 64 * 2);
        TEST_EXPECT(Tessellated.Normals.Size() == Tessellated.FaceIndices.Size() * 3 && Tessellated.UVs.Size() == Tessellated.FaceIndices.Size() * 2);
        double Off = 0.0;
        for (int32 Point = 0; Point * 3 < SurfacePoints.Num(); ++Point)
        {
            const double Position[3] = { SurfacePoints[Point * 3].GetDoubleOr(0.0), SurfacePoints[Point * 3 + 1].GetDoubleOr(0.0), SurfacePoints[Point * 3 + 2].GetDoubleOr(0.0) };
            double       Nearest     = 1.0e30;
            for (int32 Corner = 0; Corner + 2 < Tessellated.FaceIndices.Size(); Corner += 3)
            {
                double Triangle[3][3];
                for (int32 Vertex = 0; Vertex < 3; ++Vertex)
                {
                    for (int32 Axis = 0; Axis < 3; ++Axis)
                    {
                        Triangle[Vertex][Axis] = Tessellated.Positions[Tessellated.FaceIndices[Corner + Vertex] * 3 + Axis];
                    }
                }

                Nearest = Math::Min(Nearest, DistanceToTriangle(Position, Triangle[0], Triangle[1], Triangle[2]));
            }

            Off = Math::Max(Off, Nearest);
        }

        TEST_EXPECT(SurfacePoints.Num() == 256 * 3 && Off < 1.0e-3);
        if (Off >= 1.0e-3)
        {
            LOG_ERROR("Tessellated surface: a point of Blender's lies %g from it", Off);
        }
    }

    TEST_SECTION(TEXT("Cages built here: crease runs with a sharpness per run or per edge, every boundary rule, linear UVs, holes, per-vertex UVs, and cages the refiner refuses"));
    {
        FAlembicSurfaceMesh Refined;
        FString             Error;

        // One quad: its faces all lie on the boundary, so with no boundary rule none of the surface is left
        FAlembicSubD Quad = MakeGridCage(1, 1);
        const int32 Boundaries[] = { -1, 0, 1, 2, 7 };
        const int32 Faces[]      = { 16, 0, 16, 16, 0 };
        for (int32 Index = 0; Index < 5; ++Index)
        {
            Quad.InterpolateBoundary = Boundaries[Index];
            TEST_EXPECT(AlembicSchemas::RefineSubD(Quad, 2, Refined, Error) && Refined.FaceCounts.Size() == Faces[Index] && Refined.Warnings.Size() == (Index == 4 ? 1 : 0));
        }

        // Under edge-only rules a 2 by 2 grid's corner is smoothed to (1/8, 1/8); linear UVs (0) keep its UV at (0, 0), smooth ones (2)
        // follow it to (1/16, 1/16), as the UVs are the points halved
        FAlembicSubD Grid = MakeGridCage(2, 2);
        Grid.InterpolateBoundary            = 2;
        Grid.FaceVaryingInterpolateBoundary = 0;
        const auto CornerUV = [&](float& OutU, float& OutV)
        {
            for (int32 Corner = 0; Corner < Refined.FaceIndices.Size(); ++Corner)
            {
                const float* Point = Refined.Positions.Data() + Refined.FaceIndices[Corner] * 3;
                if (std::fabs(Point[0] - 0.125f) < 1.0e-6f && std::fabs(Point[1] - 0.125f) < 1.0e-6f)
                {
                    OutU = Refined.UVs[Corner * 2];
                    OutV = Refined.UVs[Corner * 2 + 1];
                    return true;
                }
            }

            return false;
        };

        float U = -1.0f;
        float V = -1.0f;
        TEST_EXPECT(AlembicSchemas::RefineSubD(Grid, 1, Refined, Error) && Refined.FaceCounts.Size() == 16 && Refined.UVs.Size() == 16 * 4 * 2);
        TEST_EXPECT(CornerUV(U, V) && U == 0.0f && V == 0.0f);
        Grid.FaceVaryingInterpolateBoundary = 2;
        TEST_EXPECT(AlembicSchemas::RefineSubD(Grid, 1, Refined, Error) && CornerUV(U, V) && std::fabs(U - 0.0625f) < 1.0e-6f && std::fabs(V - 0.0625f) < 1.0e-6f);

        // A hole on one face of a 2 by 1 grid leaves the other face's four quads
        FAlembicSubD Holed = MakeGridCage(2, 1);
        Holed.Holes = { 1 };
        TEST_EXPECT(AlembicSchemas::RefineSubD(Holed, 1, Refined, Error) && Refined.FaceCounts.Size() == 4 && Refined.BaseFaces == TArray<int32>({ 0, 0, 0, 0 }));

        // A crease along the middle column of a 2 by 2 grid, as one run of three points with one sharpness or two edges with one each, and
        // infinitely sharp it keeps the middle column straight at x = 1
        FAlembicSubD Creased = MakeGridCage(2, 2);
        Creased.CreaseIndices     = { 1, 4, 7 };
        Creased.CreaseLengths     = { 3 };
        Creased.CreaseSharpnesses = { 10.0f };
        TEST_EXPECT(AlembicSchemas::RefineSubD(Creased, 2, Refined, Error));
        const TArray<float> PerRun = Refined.Positions;
        Creased.CreaseSharpnesses = { 10.0f, 10.0f };
        TEST_EXPECT(AlembicSchemas::RefineSubD(Creased, 2, Refined, Error) && Refined.Positions == PerRun);
        int32 OnLine = 0;
        for (int32 Point = 0; Point * 3 < Refined.Positions.Size(); ++Point)
        {
            OnLine += std::fabs(Refined.Positions[Point * 3] - 1.0f) < 1.0e-6f ? 1 : 0;
        }

        TEST_EXPECT(OnLine == 9);
        Creased.CreaseSharpnesses = { 10.0f, 10.0f, 10.0f };
        TEST_EXPECT(!AlembicSchemas::RefineSubD(Creased, 1, Refined, Error) && Error.Contains(TEXT("3 crease sharpnesses for 1 creases of 2 edges")));
        Creased.CreaseSharpnesses = { 10.0f };
        Creased.CreaseLengths     = { 4 };
        TEST_EXPECT(!AlembicSchemas::RefineSubD(Creased, 1, Refined, Error) && Error.Contains(TEXT("runs past")));
        Creased.CreaseSharpnesses = { 10.0f, 10.0f };
        Creased.CreaseLengths     = { 2, 2147483647 };
        TEST_EXPECT(!AlembicSchemas::RefineSubD(Creased, 1, Refined, Error) && Error.Contains(TEXT("runs past")));
        Creased.CreaseSharpnesses = { 10.0f };
        Creased.CreaseLengths     = { 2147483647, 2147483647, 3 };
        TEST_EXPECT(!AlembicSchemas::RefineSubD(Creased, 1, Refined, Error) && Error.Contains(TEXT("1 crease sharpnesses for 3 creases of 4294967294 edges")));

        // UVs per vertex refine with the points; the Loop scheme refuses quads; an unknown scheme refines as Catmull-Clark with a warning
        FAlembicSubD Vertex = MakeGridCage(1, 1);
        Vertex.UVs.Scope  = EAlembicGeometryScope::Vertex;
        Vertex.UVs.Values = { 0, 0, 1, 0, 0, 1, 1, 1 };
        TEST_EXPECT(AlembicSchemas::RefineSubD(Vertex, 1, Refined, Error) && Refined.UVs.Size() == 4 * 4 * 2);
        FAlembicSubD Loop = MakeGridCage(1, 1);
        Loop.Scheme = TEXT("loop");
        TEST_EXPECT(!AlembicSchemas::RefineSubD(Loop, 1, Refined, Error) && !Error.IsEmpty());
        Loop.Scheme = TEXT("butterfly");
        TEST_EXPECT(AlembicSchemas::RefineSubD(Loop, 1, Refined, Error) && Refined.Warnings.Size() == 1 && Refined.Warnings[0].Contains(TEXT("butterfly")) && Refined.FaceCounts.Size() == 4);

        // More faces along one edge than the vertex splitting it can have around it: the cage as it is, and why
        FAlembicSubD Book;
        Book.Scheme    = TEXT("catmull-clark");
        Book.Positions = { 0, 0, 0, 0, 0, 1 };
        for (int32 Page = 0; Page < 32768; ++Page)
        {
            Book.Positions.Append({ 1.0f, static_cast<float>(Page), 0.0f, 1.0f, static_cast<float>(Page), 1.0f });
            Book.FaceCounts.Add(4);
            Book.FaceIndices.Append({ 0, 1, Page * 2 + 3, Page * 2 + 2 });
        }

        TEST_EXPECT(AlembicSchemas::RefineSubD(Book, 2, Refined, Error) && Refined.FaceCounts.Size() == 32768 && Refined.Positions.Size() == Book.Positions.Size());
        TEST_EXPECT(Refined.Warnings.Size() == 1 && Refined.Warnings[0].Contains(TEXT("to level 0 rather than 2: An edge has 32768 faces")));
    }

    TEST_SECTION(TEXT("Patches built here: a flat bilinear patch with UVs per control point, an inner trim loop keeping a quarter of it, and patches whose knots or trims don't fit"));
    {
        // A 2 by 2 square of order 2 with knots 0, 0, 1, 1 each way
        FAlembicNuPatch Patch;
        Patch.NumU      = 2;
        Patch.NumV      = 2;
        Patch.UOrder    = 2;
        Patch.VOrder    = 2;
        Patch.UKnots    = { 0, 0, 1, 1 };
        Patch.VKnots    = { 0, 0, 1, 1 };
        Patch.Positions = { 0, 0, 0, 2, 0, 0, 0, 2, 0, 2, 2, 0 };

        FAlembicSurfaceMesh Mesh;
        FString             Error;
        TEST_EXPECT(AlembicSchemas::TessellateNuPatch(Patch, 4, Mesh, Error) && Mesh.Warnings.IsEmpty() && std::fabs(GetMeshArea(Mesh) - 4.0) < 1.0e-6);
        bool bFlat = !Mesh.Normals.IsEmpty();
        for (int32 Index = 0; Index < Mesh.Normals.Size(); Index += 3)
        {
            bFlat = bFlat && std::fabs(std::fabs(Mesh.Normals[Index + 2]) - 1.0f) < 1.0e-6f;
        }

        // The patch is flat and two wide, so a corner's parameters are half its position
        const auto HasUVs = [&Mesh](float Scale)
        {
            bool bSame = Mesh.UVs.Size() == Mesh.FaceIndices.Size() * 2 && !Mesh.UVs.IsEmpty();
            for (int32 Corner = 0; bSame && Corner < Mesh.FaceIndices.Size(); ++Corner)
            {
                const int32 Point = Mesh.FaceIndices[Corner] * 3;
                bSame = std::fabs(Mesh.UVs[Corner * 2] - Mesh.Positions[Point] * 0.5f * Scale) < 1.0e-6f && std::fabs(Mesh.UVs[Corner * 2 + 1] - Mesh.Positions[Point + 1] * 0.5f * Scale) < 1.0e-6f;
            }

            return bSame;
        };

        TEST_EXPECT(bFlat && HasUVs(1.0f));

        // UVs of 0 and 2 at the control points blend to twice the parameters
        Patch.UVs.bPresent = true;
        Patch.UVs.Extent   = 2;
        Patch.UVs.Scope    = EAlembicGeometryScope::Vertex;
        Patch.UVs.Values   = { 0, 0, 2, 0, 0, 2, 2, 2 };
        TEST_EXPECT(AlembicSchemas::TessellateNuPatch(Patch, 4, Mesh, Error) && HasUVs(2.0f));

        // One loop of four linear curves around (0.25, 0.25)-(0.75, 0.75) in parameter space keeps what's inside it
        Patch.NumTrimLoops    = 1;
        Patch.TrimNumCurves   = { 4 };
        Patch.TrimNumVertices = { 2, 2, 2, 2 };
        Patch.TrimOrders      = { 2, 2, 2, 2 };
        Patch.TrimMin         = { 0, 0, 0, 0 };
        Patch.TrimMax         = { 1, 1, 1, 1 };
        Patch.TrimKnots       = { 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1 };
        Patch.TrimU           = { 0.25f, 0.75f, 0.75f, 0.75f, 0.75f, 0.25f, 0.25f, 0.25f };
        Patch.TrimV           = { 0.25f, 0.25f, 0.25f, 0.75f, 0.75f, 0.75f, 0.75f, 0.25f };
        TEST_EXPECT(AlembicSchemas::TessellateNuPatch(Patch, 4, Mesh, Error) && std::fabs(GetMeshArea(Mesh) - 1.0) < 1.0e-6);
        if (!Error.IsEmpty())
        {
            LOG_ERROR("Trimmed patch: %s", *Error);
        }

        FAlembicNuPatch Damaged = Patch;
        Damaged.TrimKnots.RemoveAt(0);
        TEST_EXPECT(!AlembicSchemas::TessellateNuPatch(Damaged, 4, Mesh, Error) && Error.Contains(TEXT("trim curve 3")));
        Damaged = Patch;
        Damaged.TrimNumVertices[1] = 2147483647;
        TEST_EXPECT(!AlembicSchemas::TessellateNuPatch(Damaged, 4, Mesh, Error) && Error.Contains(TEXT("trim curve 1")));
        Damaged.TrimOrders[1] = 2147483647;
        TEST_EXPECT(!AlembicSchemas::TessellateNuPatch(Damaged, 4, Mesh, Error) && Error.Contains(TEXT("trim curve 1")));
        Damaged.TrimNumVertices[1] = 2;
        TEST_EXPECT(!AlembicSchemas::TessellateNuPatch(Damaged, 4, Mesh, Error) && Error.Contains(TEXT("trim curve 1")));
        Damaged = Patch;
        Damaged.TrimV.RemoveAt(7);
        TEST_EXPECT(!AlembicSchemas::TessellateNuPatch(Damaged, 4, Mesh, Error) && Error.Contains(TEXT("trim curve 3")));
        Damaged = Patch;
        Damaged.TrimNumCurves = {};
        TEST_EXPECT(!AlembicSchemas::TessellateNuPatch(Damaged, 4, Mesh, Error) && Error.Contains(TEXT("1 trim loops but curve counts for 0")));
        Damaged = Patch;
        Damaged.UKnots = { 0, 0, 1 };
        TEST_EXPECT(!AlembicSchemas::TessellateNuPatch(Damaged, 4, Mesh, Error) && Error.Contains(TEXT("neither Alembic's count nor Blender's")));
    }

    TEST_END();
}

// Lights, materials and collections, which Blender doesn't write, built here: materials as Alembic's own material flattening test
// (AbcMaterial/Tests/MaterialAssignAndFlattenTest.cpp) builds them, with the results its README gives, and a shading network

static TArray<uint8> MakeStringBytes(std::initializer_list<const char*> Strings)
{
    TArray<uint8> Bytes;
    for (const char* String : Strings)
    {
        for (const char* Character = String; *Character; ++Character)
        {
            Bytes.Add(static_cast<uint8>(*Character));
        }

        Bytes.Add(0);
    }

    return Bytes;
}

static FTestProperty MakeString(const FString& Name, const char* Value)
{
    return MakeSampled(Name, EAlembicPropertyType::Scalar, EAlembicDataType::String, 1, 1, { MakeBlock(11, MakeStringBytes({ Value })) });
}

static FTestProperty MakeStringArray(const FString& Name, std::initializer_list<const char*> Values)
{
    TArray<uint8> Dimensions;
    AppendUInt64(Dimensions, Values.size());
    return MakeSampled(Name, EAlembicPropertyType::Array, EAlembicDataType::String, 1, 1, { MakeBlock(12, MakeStringBytes(Values)), Dimensions });
}

static FTestProperty MakeFloat(const FString& Name, float Value)
{
    return MakeSampled(Name, EAlembicPropertyType::Scalar, EAlembicDataType::Float32, 1, 1, { MakeBlock(13, ToBytes(TArray<float>({ Value }))) });
}

static FTestProperty MakeCompound(const FString& Name, TArray<FTestProperty> Children, const FString& MetaData = FString())
{
    FTestProperty Compound = MakeProperty(Name, EAlembicPropertyType::Compound, MetaData);
    Compound.Children = ::Move(Children);
    return Compound;
}

static FTestObject MakeMaterial(const FString& Name, TArray<FTestProperty> Schema, TArray<FTestObject> Children = {})
{
    FTestObject Material = MakeObject(Name, TEXT("schema=AbcMaterial_Material_v1;schemaObjTitle=AbcMaterial_Material_v1:.material"), ::Move(Children));
    Material.Properties.Add(MakeCompound(TEXT(".material"), ::Move(Schema), TEXT("schema=AbcMaterial_Material_v1")));
    return Material;
}

// A float parameter's value
static float ReadFloat(const FAlembicArchive& Archive, int32 Property)
{
    TArray<float>  Values;
    TArray<uint64> Dimensions;
    FString        Error;
    return Property >= 0 && Archive.ReadValues(Property, 0, Values, Dimensions, Error) && !Values.IsEmpty() ? Values[0] : -1.0f;
}

bool AlembicMaterials_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("AlembicMaterialsTests.Scratch"));
    File::DeleteDirectoryTree(Root);

    TEST_SECTION(TEXT("Materials as Alembic's flattening test builds them: a material, a child material overriding it, assignments, a local material, and a shading network"));
    {
        // materialA: a prman surface "paintedplastic" of Kd 0.5 and roughness 0.1, and an arnold network of an image into a standard surface
        FTestProperty Image = MakeCompound(TEXT("tex"), { MakeString(TEXT("target"), "arnold"), MakeString(TEXT("type"), "image"), MakeCompound(TEXT("params"), { MakeString(TEXT("filename"), "wood.png") }) });
        FTestProperty Surface = MakeCompound(TEXT("surf"), { MakeString(TEXT("target"), "arnold"), MakeString(TEXT("type"), "standard_surface"),
                                                              MakeCompound(TEXT("params"), { MakeFloat(TEXT("base"), 0.8f), MakeFloat(TEXT("specular"), 0.5f) }), MakeStringArray(TEXT(".connections"), { "base_color", "tex.out" }) });
        FTestObject MaterialA = MakeMaterial(TEXT("materialA"), { MakeStringArray(TEXT(".shaderNames"), { "prman.surface", "paintedplastic" }),
                                                                 MakeCompound(TEXT("prman.surface.params"), { MakeFloat(TEXT("Kd"), 0.5f), MakeFloat(TEXT("roughness"), 0.1f) }),
                                                                 MakeCompound(TEXT(".nodes"), { Image, Surface }), MakeStringArray(TEXT(".terminals"), { "arnold.surface", "surf.out" }),
                                                                 MakeStringArray(TEXT(".interface"), { "diffuse", "surf.base" }), MakeCompound(TEXT(".interfaceParams"), { MakeFloat(TEXT("diffuse"), 0.7f) }) });

        // materialB under it: a prman displacement "knobby", roughness 0.2, and its own base for the network's surface
        FTestProperty Override = MakeCompound(TEXT("surf"), { MakeCompound(TEXT("params"), { MakeFloat(TEXT("base"), 0.9f) }) });
        MaterialA.Children = { MakeMaterial(TEXT("materialB"), { MakeStringArray(TEXT(".shaderNames"), { "prman.displacement", "knobby" }),
                                                                MakeCompound(TEXT("prman.surface.params"), { MakeFloat(TEXT("roughness"), 0.2f) }), MakeCompound(TEXT(".nodes"), { Override }) }) };

        // geoA assigned A, geoB assigned B, geoC assigned B with its own roughness of 0.3, geoD assigned by a path of doubled slashes, and
        // geoE assigned a path that isn't there
        FTestObject GeoA = MakeObject(TEXT("geoA"));
        GeoA.Properties = { MakeString(TEXT(".material.assign"), "/materials/materialA") };
        FTestObject GeoB = MakeObject(TEXT("geoB"));
        GeoB.Properties = { MakeString(TEXT(".material.assign"), "/materials/materialA/materialB") };
        FTestObject GeoC = MakeObject(TEXT("geoC"));
        GeoC.Properties = { MakeString(TEXT(".material.assign"), "/materials/materialA/materialB"), MakeCompound(TEXT(".material"), { MakeCompound(TEXT("prman.surface.params"), { MakeFloat(TEXT("roughness"), 0.3f) }) }) };
        FTestObject GeoD = MakeObject(TEXT("geoD"));
        GeoD.Properties = { MakeString(TEXT(".material.assign"), "//materials//materialA/") };
        FTestObject GeoE = MakeObject(TEXT("geoE"));
        GeoE.Properties = { MakeString(TEXT(".material.assign"), "/materials/missing") };

        FTestArchive Built = MakeArchive(FString(), 1);
        // A material without its compound, assigned to geoF, and a material under it
        FTestObject GeoF = MakeObject(TEXT("geoF"));
        GeoF.Properties = { MakeString(TEXT(".material.assign"), "/materials/bare") };
        FTestObject Bare = MakeMaterial(TEXT("bare"), {}, { MakeMaterial(TEXT("inner"), { MakeStringArray(TEXT(".shaderNames"), { "prman.surface", "plain", "matte", "whole", "prman.surface", "second" }) }) });
        Bare.Properties.Clear();

        // Two terminals, one of which the material under it connects to a node of its own, and parameters of no shader
        FTestObject Outer = MakeMaterial(TEXT("outer"), { MakeStringArray(TEXT(".terminals"), { "arnold.surface", "a.out", "arnold.volume", "v.out" }), MakeCompound(TEXT("loose.params"), { MakeFloat(TEXT("Kd"), 0.5f) }) },
                                                          { MakeMaterial(TEXT("own"), { MakeStringArray(TEXT(".terminals"), { "arnold.surface", "b.out" }) }) });

        Built.Top.Children = { MakeObject(TEXT("materials"), FString(), { MaterialA, Bare, Outer }), MakeObject(TEXT("geometry"), FString(), { GeoA, GeoB, GeoC, GeoD, GeoE, GeoF }) };

        FAlembicArchive Archive;
        FString         Error;
        TEST_EXPECT(OpenArchive(Root + TEXT("/materials"), Built, Archive, Error));
        const auto Shader = [&](const FAlembicMaterial& Material, const CHAR_T* Target, const CHAR_T* Type) -> const FAlembicShader*
        {
            return AlembicSchemas::FindShader(Material, Target, Type);
        };

        // geoA: materialA as it is
        FAlembicMaterial Material;
        TEST_EXPECT(AlembicSchemas::ReadObjectMaterial(Archive, Archive.FindObject(TEXT("/geometry/geoA")), Material, Error) && Material.Compounds.Size() == 1);
        const FAlembicShader* Plastic = Shader(Material, TEXT("prman"), TEXT("surface"));
        TEST_EXPECT(Plastic && Plastic->Name == TEXT("paintedplastic") && ReadFloat(Archive, AlembicSchemas::FindParameter(Archive, *Plastic, TEXT("Kd"))) == 0.5f);
        TEST_EXPECT(Plastic && ReadFloat(Archive, AlembicSchemas::FindParameter(Archive, *Plastic, TEXT("roughness"))) == 0.1f && !Shader(Material, TEXT("prman"), TEXT("displacement")));
        TEST_EXPECT(AlembicSchemas::GetMaterialAssignment(Archive, Archive.FindObject(TEXT("/geometry/geoA"))) == TEXT("/materials/materialA"));

        // geoB: materialB over materialA, the displacement added and the roughness 0.2
        TEST_EXPECT(AlembicSchemas::ReadObjectMaterial(Archive, Archive.FindObject(TEXT("/geometry/geoB")), Material, Error) && Material.Compounds.Size() == 2);
        Plastic = Shader(Material, TEXT("prman"), TEXT("surface"));
        const FAlembicShader* Knobby = Shader(Material, TEXT("prman"), TEXT("displacement"));
        TEST_EXPECT(Plastic && Plastic->Name == TEXT("paintedplastic") && ReadFloat(Archive, AlembicSchemas::FindParameter(Archive, *Plastic, TEXT("roughness"))) == 0.2f);
        TEST_EXPECT(Plastic && ReadFloat(Archive, AlembicSchemas::FindParameter(Archive, *Plastic, TEXT("Kd"))) == 0.5f && Plastic->Parameters.Size() == 2 && Knobby && Knobby->Name == TEXT("knobby"));

        // The network flattened: materialB's base for the surface node over materialA's, the specular and the connection kept from materialA
        TEST_EXPECT(Material.Nodes.Size() == 2 && Material.Terminals == TArray<FString>({ TEXT("arnold.surface") }) && Material.TerminalNodes == TArray<FString>({ TEXT("surf") }));
        const FAlembicMaterialNode* SurfaceNode = Material.Nodes.Size() == 2 ? (Material.Nodes[0].Name == TEXT("surf") ? &Material.Nodes[0] : &Material.Nodes[1]) : nullptr;
        TEST_EXPECT(SurfaceNode && SurfaceNode->Target == TEXT("arnold") && SurfaceNode->Type == TEXT("standard_surface") && SurfaceNode->Parameters.Size() == 2);
        TEST_EXPECT(SurfaceNode && SurfaceNode->Inputs == TArray<FString>({ TEXT("base_color") }) && SurfaceNode->ConnectedNodes == TArray<FString>({ TEXT("tex") }) && SurfaceNode->ConnectedOutputs == TArray<FString>({ TEXT("out") }));
        float Base = -1.0f;
        for (int32 Parameter : SurfaceNode ? SurfaceNode->Parameters : TArray<int32>())
        {
            Base = Archive.GetProperty(Parameter).Name == TEXT("base") ? ReadFloat(Archive, Parameter) : Base;
        }

        TEST_EXPECT(Base == 0.9f && Material.Interface == TArray<FString>({ TEXT("diffuse") }) && Material.InterfaceNodes == TArray<FString>({ TEXT("surf") }) && Material.InterfaceNodeParameters == TArray<FString>({ TEXT("base") }));
        TEST_EXPECT(Material.InterfaceParameters.Size() == 1 && ReadFloat(Archive, Material.InterfaceParameters[0]) == 0.7f);

        // geoC: its own roughness of 0.3 over materialB's, the rest as geoB's
        TEST_EXPECT(AlembicSchemas::ReadObjectMaterial(Archive, Archive.FindObject(TEXT("/geometry/geoC")), Material, Error) && Material.Compounds.Size() == 3);
        Plastic = Shader(Material, TEXT("prman"), TEXT("surface"));
        TEST_EXPECT(Plastic && ReadFloat(Archive, AlembicSchemas::FindParameter(Archive, *Plastic, TEXT("roughness"))) == 0.3f && ReadFloat(Archive, AlembicSchemas::FindParameter(Archive, *Plastic, TEXT("Kd"))) == 0.5f);
        TEST_EXPECT(Plastic && Plastic->Name == TEXT("paintedplastic") && Shader(Material, TEXT("prman"), TEXT("displacement")));

        // A material object read on its own flattens with the materials above it; a path of doubled slashes finds its material, and one that
        // isn't there gives none
        TEST_EXPECT(AlembicSchemas::ReadMaterial(Archive, Archive.FindObject(TEXT("/materials/materialA/materialB")), Material, Error) && Material.Compounds.Size() == 2);
        TEST_EXPECT(AlembicSchemas::ReadObjectMaterial(Archive, Archive.FindObject(TEXT("/geometry/geoD")), Material, Error) && Material.Compounds.Size() == 1);
        TEST_EXPECT(AlembicSchemas::ReadObjectMaterial(Archive, Archive.FindObject(TEXT("/geometry/geoE")), Material, Error) && Material.Compounds.IsEmpty() && Material.Shaders.IsEmpty());
        TEST_EXPECT(AlembicSchemas::ReadObjectMaterial(Archive, Archive.FindObject(TEXT("/materials")), Material, Error) && Material.Compounds.IsEmpty());
        TEST_EXPECT(!AlembicSchemas::ReadMaterial(Archive, Archive.FindObject(TEXT("/geometry/geoA")), Material, Error) && Error.Contains(TEXT("isn't a material")));
        TEST_EXPECT(!AlembicSchemas::ReadMaterial(Archive, Archive.FindObject(TEXT("/materials/bare")), Material, Error) && Error.Contains(TEXT("no schema properties")));
        TEST_EXPECT(AlembicSchemas::ReadObjectMaterial(Archive, Archive.FindObject(TEXT("/geometry/geoF")), Material, Error) && Material.Compounds.IsEmpty() && Material.Shaders.IsEmpty());

        // Of a target and type named twice the first name is kept; a name without a dot is a target without a type
        TEST_EXPECT(AlembicSchemas::ReadMaterial(Archive, Archive.FindObject(TEXT("/materials/bare/inner")), Material, Error) && Material.Compounds.Size() == 1 && Material.Shaders.Size() == 2);
        TEST_EXPECT(Shader(Material, TEXT("prman"), TEXT("surface")) && Shader(Material, TEXT("prman"), TEXT("surface"))->Name == TEXT("plain") && Shader(Material, TEXT("matte"), TEXT("")) && Shader(Material, TEXT("matte"), TEXT(""))->Name == TEXT("whole"));

        TEST_EXPECT(AlembicSchemas::ReadMaterial(Archive, Archive.FindObject(TEXT("/materials/outer/own")), Material, Error) && Material.Compounds.Size() == 2 && Material.Shaders.IsEmpty());
        TEST_EXPECT(Material.Terminals == TArray<FString>({ TEXT("arnold.surface"), TEXT("arnold.volume") }) && Material.TerminalNodes == TArray<FString>({ TEXT("b"), TEXT("v") }));
        TEST_EXPECT(AlembicSchemas::GetSchema(Archive, Archive.FindObject(TEXT("/materials/materialA"))) == EAlembicSchema::Material && AlembicSchemas::GetMaterialAssignment(Archive, Archive.FindObject(TEXT("/materials"))).IsEmpty());
    }

    TEST_SECTION(TEXT("Collections of object paths, a light with and without its camera, and a camera's film back operations"));
    {
        FTestObject Sets = MakeObject(TEXT("sets"), TEXT("schema=AbcCollection_Collections_v1"));
        Sets.Properties = { MakeCompound(TEXT(".collection"), { MakeStringArray(TEXT("lights"), { "/key", "/fill" }), MakeStringArray(TEXT("nothing"), {}), MakeFloat(TEXT("weight"), 1.0f) }) };

        TArray<double> Core = { 50, 3.6, 0.1, 2.4, -0.1, 1, 0, 0, 0, 0, 2.8, 7, 0, 0.5, 0.25, 1000 };
        FTestObject Key = MakeObject(TEXT("key"), TEXT("schema=AbcGeom_Light_v1"));
        Key.Properties = { MakeCompound(TEXT(".geom"), { MakeCompound(TEXT(".camera"), { MakeSampled(TEXT(".core"), EAlembicPropertyType::Scalar, EAlembicDataType::Float64, 16, 1, { MakeBlock(14, ToBytes(Core)) }) }) }) };
        FTestObject Fill = MakeObject(TEXT("fill"), TEXT("schema=AbcGeom_Light_v1"));
        Fill.Properties = { MakeCompound(TEXT(".geom"), {}) };

        // Film back: translate (0.1, 0.2), scale "big" (2, 3), and a 3 by 3 matrix
        TArray<double> Channels = { 0.1, 0.2, 2, 3, 1, 0, 0, 0, 1, 0, 0.5, 0.5, 1 };
        FTestObject Lens = MakeObject(TEXT("lens"), TEXT("schema=AbcGeom_Camera_v1"));
        Lens.Properties = { MakeCompound(TEXT(".geom"), { MakeSampled(TEXT(".core"), EAlembicPropertyType::Scalar, EAlembicDataType::Float64, 16, 1, { MakeBlock(14, ToBytes(Core)) }),
                                                         MakeStringArray(TEXT(".filmBackOps"), { "t", "sbig", "m" }),
                                                         MakeSampled(TEXT(".filmBackChannels"), EAlembicPropertyType::Scalar, EAlembicDataType::Float64, 13, 1, { MakeBlock(15, ToBytes(Channels)) }) }) };
        FTestObject Short = Lens;
        Short.Name = TEXT("short");
        Short.Properties[0].Children[2] = MakeSampled(TEXT(".filmBackChannels"), EAlembicPropertyType::Scalar, EAlembicDataType::Float64, 4, 1, { MakeBlock(15, ToBytes(TArray<double>({ 0.1, 0.2, 2, 3 }))) });

        FTestArchive Built = MakeArchive(FString(), 1);
        Built.Top.Children = { Sets, Key, Fill, Lens, Short };

        FAlembicArchive Archive;
        FString         Error;
        TEST_EXPECT(OpenArchive(Root + TEXT("/others"), Built, Archive, Error));

        TArray<FAlembicCollection> Collections;
        TEST_EXPECT(AlembicSchemas::ReadCollections(Archive, Archive.FindObject(TEXT("/sets")), {}, Collections, Error) && Collections.Size() == 2);
        TEST_EXPECT(Collections.Size() == 2 && Collections[0].Name == TEXT("lights") && Collections[0].Paths == TArray<FString>({ TEXT("/key"), TEXT("/fill") }) && Collections[1].Paths.IsEmpty());

        FAlembicLight Light;
        TEST_EXPECT(AlembicSchemas::ReadLight(Archive, Archive.FindObject(TEXT("/key")), {}, Light, Error) && Light.bHasCamera && Light.Camera.FocalLength == 50.0 && Light.Camera.FarClippingPlane == 1000.0);
        TEST_EXPECT(Light.Camera.FStop == 2.8 && Light.Camera.FocusDistance == 7.0 && Light.Camera.VerticalFilmOffset == -0.1 && Light.Camera.ShutterClose == 0.5);
        TEST_EXPECT(AlembicSchemas::ReadLight(Archive, Archive.FindObject(TEXT("/fill")), {}, Light, Error) && !Light.bHasCamera && AlembicSchemas::GetSchema(Archive, Archive.FindObject(TEXT("/fill"))) == EAlembicSchema::Light);

        FAlembicCamera Camera;
        TEST_EXPECT(AlembicSchemas::ReadCamera(Archive, Archive.FindObject(TEXT("/lens")), {}, Camera, Error) && Camera.FilmBackOps.Size() == 3);
        TEST_EXPECT(Camera.FilmBackOps.Size() == 3 && Camera.FilmBackOps[0].Type == 't' && Camera.FilmBackOps[0].Values[1] == 0.2 && Camera.FilmBackOps[1].Type == 's' && Camera.FilmBackOps[1].Hint == TEXT("big"));
        TEST_EXPECT(Camera.FilmBackOps.Size() == 3 && Camera.FilmBackOps[1].Values[0] == 2.0 && Camera.FilmBackOps[2].Type == 'm' && Camera.FilmBackOps[2].Values[6] == 0.5 && Camera.FilmBackOps[2].Values[8] == 1.0);
        TEST_EXPECT(!AlembicSchemas::ReadCamera(Archive, Archive.FindObject(TEXT("/short")), {}, Camera, Error) && Error.Contains(TEXT("4 values")));
        TEST_EXPECT(!AlembicSchemas::ReadCollections(Archive, Archive.FindObject(TEXT("/key")), {}, Collections, Error) && !AlembicSchemas::ReadLight(Archive, Archive.FindObject(TEXT("/sets")), {}, Light, Error));
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
