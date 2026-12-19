#include "SourceFormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <SourceFormats/Alembic.h>
#include <SourceFormats/Ogawa.h>

#if PLATFORM_WINDOWS
    #include <Core/Windows/Windows.h>
    #include <winioctl.h>
#endif

#include "TestCommon/TestMacros.h"

#include <cmath>
#include <cstring>
#include <limits>

// Ogawa archives checked against Blender's Alembic export walked by the format's rules in Python (write_alembic_fixtures.py), and against
// archives built here, damaged ones and one past 4 GB among them

static constexpr uint64 DataFlag = 0x8000000000000000ull;

static FString GetAlembicFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/Alembic/") + Name;
}

// CRC-32 as zlib computes it
static uint32 ComputeCRC32(const TArray<uint8>& Bytes)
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

static bool WriteBytes(const FString& Filename, const TArray<uint8>& Bytes)
{
    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
    return FileHandle && FileHandle->Write(Bytes.Data(), static_cast<uint32>(Bytes.Size())) == Bytes.Size();
}

static void AppendUInt64(TArray<uint8>& Bytes, uint64 Value)
{
    for (int32 Byte = 0; Byte < 8; ++Byte)
    {
        Bytes.Add(static_cast<uint8>(Value >> (Byte * 8)));
    }
}

// An archive's header with its root at RootOffset, as Alembic's Ogawa library writes it, the version big-endian
static TArray<uint8> MakeHeader(uint64 RootOffset, uint8 FrozenByte = 0xFF, uint16 Version = 1)
{
    TArray<uint8> Bytes = { 'O', 'g', 'a', 'w', 'a', FrozenByte, static_cast<uint8>(Version >> 8), static_cast<uint8>(Version) };
    AppendUInt64(Bytes, RootOffset);
    return Bytes;
}

static void SetRoot(TArray<uint8>& Bytes, uint64 RootOffset)
{
    Memory::Memcpy(Bytes.Data() + 8, &RootOffset, sizeof(RootOffset));
}

// A data block appended to the archive, returned as the entry a group lists it by
static uint64 AppendData(TArray<uint8>& Bytes, const TArray<uint8>& Data)
{
    const uint64 Offset = static_cast<uint64>(Bytes.Size());
    AppendUInt64(Bytes, static_cast<uint64>(Data.Size()));
    Bytes.Append(Data);
    return Offset | DataFlag;
}

static uint64 AppendGroup(TArray<uint8>& Bytes, const TArray<uint64>& Entries)
{
    const uint64 Offset = static_cast<uint64>(Bytes.Size());
    AppendUInt64(Bytes, static_cast<uint64>(Entries.Size()));
    for (uint64 Entry : Entries)
    {
        AppendUInt64(Bytes, Entry);
    }

    return Offset;
}

// Each archive gets a file of its own, since the archive opened before it may still hold the last one
static bool OpenBytes(const FString& Filename, const TArray<uint8>& Bytes, FOgawaArchive& OutArchive, FString& OutError)
{
    static int32  Counter = 0;
    const FString Unique  = FString::Printf(TEXT("%s.%d.abc"), *Filename, Counter++);
    return WriteBytes(Unique, Bytes) && OutArchive.Open(Unique, OutError);
}

// The archive's tree under Child against write_alembic_fixtures.py's walk of it
static bool MatchesTree(const FOgawaArchive& Archive, const FOgawaChild& Child, const FJsonValue& Expected, FString& OutDifference)
{
    FString Error;
    if (const FJsonValue* Size = Expected.Find(TEXT("data")))
    {
        TArray<uint8> Bytes;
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
        TArray<uint8>       Whole;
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
        const uint64  Inner = AppendGroup(Bytes, { Five, DataFlag, 0 });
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
            TEST_EXPECT(!Children[0].bData && Children[0].Offset == Inner && Children[1].bData && Children[2].Offset == Empty && Children[3].bData && Children[3].Offset == (Five & ~DataFlag));

            TArray<FOgawaChild> Nested;
            TEST_EXPECT(Archive.ReadGroup(Children[0], Nested, Error) && Nested.Size() == 3 && Nested[0].bData && Nested[1].bData && Nested[1].Offset == 0 && !Nested[2].bData && Nested[2].Offset == 0);

            TArray<FOgawaChild> NoChildren;
            TEST_EXPECT(Archive.ReadGroup(Children[2], NoChildren, Error) && NoChildren.IsEmpty());
            TEST_EXPECT(Nested.Size() == 3 && Archive.ReadGroup(Nested[2], NoChildren, Error) && NoChildren.IsEmpty());

            TArray<uint8> Data;
            uint64        Size = 1;
            TEST_EXPECT(Archive.ReadData(Children[3], Data, Error) && Data == TArray<uint8>({ 1, 2, 3, 4, 5 }));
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

        const uint64 ChildEntries[] = { 4096, 4, DataFlag | 4096, DataFlag | 9, ~DataFlag };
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
            AppendGroup(Damaged, { 32 | DataFlag });
            TEST_EXPECT(AppendData(Damaged, { 1, 2, 3 }) == (32 | DataFlag));
            Memory::Memcpy(Damaged.Data() + 32, &DataSize, sizeof(DataSize));

            TArray<uint8> Read;
            uint64        Size = 0;
            TEST_EXPECT(OpenBytes(Root + TEXT("/bad_data.abc"), Damaged, Archive, Error) && Archive.ReadGroup(Archive.GetRoot(), Children, Error) && Children.Size() == 1);
            TEST_EXPECT(Children.Size() == 1 && !Archive.GetDataSize(Children[0], Size, Error) && Size == 0 && Error.Contains(TEXT("runs past")));
            TEST_EXPECT(Children.Size() == 1 && !Archive.ReadData(Children[0], Read, Error) && Read.IsEmpty());
        }

        // Blocks a caller names by hand that lie outside the file
        TEST_EXPECT(OpenBytes(Root + TEXT("/empty_root.abc"), MakeHeader(16) + TArray<uint8>({ 0, 0, 0, 0, 0, 0, 0, 0 }), Archive, Error));
        uint64 Size = 0;
        TEST_EXPECT(!Archive.ReadGroup({ ~DataFlag, false }, Children, Error) && !Archive.GetDataSize({ 4096, true }, Size, Error));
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
        AppendUInt64(RootGroup, DataAt | DataFlag);
        TArray<uint8> Nested;
        AppendUInt64(Nested, 1);
        AppendUInt64(Nested, DataAt | DataFlag);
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
        TArray<uint8>       Bytes;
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

static const CHAR_T* const DataTypeNames[] = { TEXT("bool"), TEXT("uint8"), TEXT("int8"), TEXT("uint16"), TEXT("int16"), TEXT("uint32"), TEXT("int32"), TEXT("uint64"),
                                               TEXT("int64"), TEXT("float16"), TEXT("float32"), TEXT("float64"), TEXT("string"), TEXT("wstring") };
static const CHAR_T* const PropertyTypeNames[] = { TEXT("compound"), TEXT("scalar"), TEXT("array") };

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
        OutDifference = FString::Printf(TEXT("a compound of '%s' has %d properties where %d are expected"), *Archive.GetObjectAt(Parent.Object).FullName, Parent.Children.Size(), Expected.Num());
        return false;
    }

    for (int32 Index = 0; Index < Expected.Num(); ++Index)
    {
        const FAlembicProperty& Property = Archive.GetProperty(Parent.Children[Index]);
        const FJsonValue&       Wanted   = Expected[Index];
        bool bMatches = Property.Name == Wanted.Find(TEXT("name"))->GetStringOr(TEXT("")) && Property.Parent == Compound && Property.Object == Parent.Object &&
                        FString(PropertyTypeNames[static_cast<int32>(Property.Type)]) == Wanted.Find(TEXT("type"))->GetStringOr(TEXT("")) &&
                        MatchesMetaData(Property.MetaData, *Wanted.Find(TEXT("metadata")));
        if (bMatches && Property.Type != EAlembicPropertyType::Compound)
        {
            bMatches = FString(DataTypeNames[static_cast<int32>(Property.DataType)]) == Wanted.Find(TEXT("pod"))->GetStringOr(TEXT("")) &&
                       Property.Extent == Wanted.Find(TEXT("extent"))->GetInt64Or(-1) && Property.bScalarLike == Wanted.Find(TEXT("scalar_like"))->GetBoolOr(false) &&
                       Property.bHomogeneous == Wanted.Find(TEXT("homogeneous"))->GetBoolOr(false) && Property.NumSamples == Wanted.Find(TEXT("samples"))->GetInt64Or(-1) &&
                       Property.FirstChangedIndex == static_cast<uint32>(Wanted.Find(TEXT("first_changed"))->GetInt64Or(-1)) &&
                       Property.LastChangedIndex == static_cast<uint32>(Wanted.Find(TEXT("last_changed"))->GetInt64Or(-1)) &&
                       Property.TimeSampling == Wanted.Find(TEXT("time_sampling"))->GetInt64Or(-1);
        }

        if (!bMatches)
        {
            OutDifference = FString::Printf(TEXT("property '%s' of '%s' differs"), *Property.Name, *Archive.GetObjectAt(Parent.Object).FullName);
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
    const bool bMatches = Object.Name == Expected.Find(TEXT("name"))->GetStringOr(TEXT("")) && Object.FullName == Expected.Find(TEXT("full_name"))->GetStringOr(TEXT("")) &&
                          MatchesMetaData(Object.MetaData, *Expected.Find(TEXT("metadata"))) && Object.Children.Size() == Children.Num() && Object.bHashes == (Hash != nullptr) &&
                          (!Hash || (ToHex(Object.PropertiesHash, 16) == Hash->GetStringOr(TEXT("")) && ToHex(Object.ChildrenHash, 16) == Expected.Find(TEXT("children_hash"))->GetStringOr(TEXT(""))));
    if (!bMatches)
    {
        OutDifference = FString::Printf(TEXT("object '%s' differs"), *Object.FullName);
        return false;
    }

    const FAlembicProperty& Top = Archive.GetProperty(Object.Properties);
    if (Top.Object != ObjectIndex || Top.Parent != -1 || !Top.Name.IsEmpty() || Top.Type != EAlembicPropertyType::Compound || !MatchesProperties(Archive, Object.Properties, *Expected.Find(TEXT("properties")), OutDifference))
    {
        OutDifference = OutDifference.IsEmpty() ? FString::Printf(TEXT("the top compound of '%s' differs"), *Object.FullName) : OutDifference;
        return false;
    }

    for (int32 Index = 0; Index < Children.Num(); ++Index)
    {
        if (Archive.GetObjectAt(Object.Children[Index]).Parent != ObjectIndex || !MatchesObject(Archive, Object.Children[Index], Children[Index], OutDifference))
        {
            OutDifference = OutDifference.IsEmpty() ? FString::Printf(TEXT("a child of '%s' differs"), *Object.FullName) : OutDifference;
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

static void AppendUInt32(TArray<uint8>& Bytes, uint32 Value)
{
    for (int32 Byte = 0; Byte < 4; ++Byte)
    {
        Bytes.Add(static_cast<uint8>(Value >> (Byte * 8)));
    }
}

static void AppendDouble(TArray<uint8>& Bytes, double Value)
{
    uint64 Bits = 0;
    Memory::Memcpy(&Bits, &Value, sizeof(Bits));
    AppendUInt64(Bytes, Bits);
}

static void AppendText(TArray<uint8>& Bytes, const FString& Text)
{
    for (int32 Index = 0; Index < Text.Length(); ++Index)
    {
        Bytes.Add(static_cast<uint8>(Text[Index]));
    }
}

// A value 1, 2 or 4 bytes wide as a size hint of 0, 1 or 2 says; 3, which Alembic doesn't have, writes 4
static void AppendSized(TArray<uint8>& Bytes, uint32 Value, uint32 SizeHint)
{
    const int32 Width = SizeHint == 0 ? 1 : (SizeHint == 1 ? 2 : 4);
    for (int32 Byte = 0; Byte < Width; ++Byte)
    {
        Bytes.Add(static_cast<uint8>(Value >> (Byte * 8)));
    }
}

// What the writer below lays out: properties and objects with inline metadata, or indexed metadata by index
struct FTestProperty
{
    FString               Name;
    EAlembicPropertyType  Type            = EAlembicPropertyType::Compound;
    uint32                DataType        = static_cast<uint32>(EAlembicDataType::Float32);
    uint8                 Extent          = 1;
    FString               MetaData;
    int32                 IndexedMetaData = -1;
    uint32                NumSamples      = 0;
    uint32                TimeSampling    = 0;
    uint32                SizeHint        = 0;
    bool                  bNoGroup        = false;
    TArray<FTestProperty> Children;
};

struct FTestObject
{
    FString               Name;
    FString               MetaData;
    int32                 IndexedMetaData = -1;
    TArray<FTestProperty> Properties;
    TArray<FTestObject>   Children;

    /** @brief Children named in the headers that have no group */
    TArray<FString> MissingChildren;
};

struct FTestArchive
{
    FString                MetaData;
    TArray<double>         TimesPerCycle;
    TArray<TArray<double>> Times;
    TArray<uint32>         MaxSamples;
    TArray<FString>        IndexedMetaData;
    FTestObject            Top;
    int32                  FileVersion    = 0;
    int32                  LibraryVersion = 10803;
    bool                   bFrozen        = true;
};

static FTestProperty MakeProperty(const FString& Name, EAlembicPropertyType Type, const FString& MetaData = FString(), uint32 NumSamples = 1, uint32 TimeSampling = 0)
{
    FTestProperty Property;
    Property.Name         = Name;
    Property.Type         = Type;
    Property.MetaData     = MetaData;
    Property.NumSamples   = Type == EAlembicPropertyType::Compound ? 0 : NumSamples;
    Property.TimeSampling = TimeSampling;
    return Property;
}

static FTestObject MakeObject(const FString& Name, const FString& MetaData = FString(), TArray<FTestObject> Children = {})
{
    FTestObject Object;
    Object.Name     = Name;
    Object.MetaData = MetaData;
    Object.Children = ::Move(Children);
    return Object;
}

static uint64 WriteCompound(TArray<uint8>& Bytes, const TArray<FTestProperty>& Properties)
{
    TArray<uint64> Entries;
    for (const FTestProperty& Property : Properties)
    {
        if (!Property.bNoGroup)
        {
            Entries.Add(Property.Type == EAlembicPropertyType::Compound ? WriteCompound(Bytes, Property.Children) : AppendGroup(Bytes, {}));
        }
    }

    TArray<uint8> Headers;
    for (const FTestProperty& Property : Properties)
    {
        const uint32 Index = Property.IndexedMetaData >= 0 ? static_cast<uint32>(Property.IndexedMetaData) : 0xFF;
        uint32       Info  = static_cast<uint32>(Property.Type) | (Property.SizeHint << 2) | (Index << 20);
        if (Property.Type != EAlembicPropertyType::Compound)
        {
            Info |= (Property.DataType << 4) | (static_cast<uint32>(Property.Extent) << 12) | (Property.TimeSampling != 0 ? 0x100 : 0);
        }

        AppendUInt32(Headers, Info);
        if (Property.Type != EAlembicPropertyType::Compound)
        {
            AppendSized(Headers, Property.NumSamples, Property.SizeHint);
            if (Property.TimeSampling != 0)
            {
                AppendSized(Headers, Property.TimeSampling, Property.SizeHint);
            }
        }

        AppendSized(Headers, static_cast<uint32>(Property.Name.Length()), Property.SizeHint);
        AppendText(Headers, Property.Name);
        if (Index == 0xFF)
        {
            AppendSized(Headers, static_cast<uint32>(Property.MetaData.Length()), Property.SizeHint);
            AppendText(Headers, Property.MetaData);
        }
    }

    Entries.Add(AppendData(Bytes, Headers));
    return AppendGroup(Bytes, Entries);
}

static void AppendObjectHeader(TArray<uint8>& Headers, const FString& Name, const FString& MetaData, int32 IndexedMetaData)
{
    AppendUInt32(Headers, static_cast<uint32>(Name.Length()));
    AppendText(Headers, Name);
    Headers.Add(IndexedMetaData >= 0 ? static_cast<uint8>(IndexedMetaData) : 0xFF);
    if (IndexedMetaData < 0)
    {
        AppendUInt32(Headers, static_cast<uint32>(MetaData.Length()));
        AppendText(Headers, MetaData);
    }
}

// An object's group, whose hashes are the bytes from HashSeed on
static uint64 WriteObject(TArray<uint8>& Bytes, const FTestObject& Object, uint8 HashSeed)
{
    TArray<uint64> Entries;
    Entries.Add(WriteCompound(Bytes, Object.Properties));
    for (int32 Index = 0; Index < Object.Children.Size(); ++Index)
    {
        Entries.Add(WriteObject(Bytes, Object.Children[Index], static_cast<uint8>(HashSeed * 3 + Index + 1)));
    }

    TArray<uint8> Headers;
    for (const FTestObject& Child : Object.Children)
    {
        AppendObjectHeader(Headers, Child.Name, Child.MetaData, Child.IndexedMetaData);
    }

    for (const FString& Missing : Object.MissingChildren)
    {
        AppendObjectHeader(Headers, Missing, FString(), -1);
    }

    for (int32 Byte = 0; Byte < 32; ++Byte)
    {
        Headers.Add(static_cast<uint8>(HashSeed + Byte));
    }

    Entries.Add(AppendData(Bytes, Headers));
    return AppendGroup(Bytes, Entries);
}

static TArray<uint8> WriteArchive(const FTestArchive& Archive)
{
    TArray<uint8> Bytes = MakeHeader(0, Archive.bFrozen ? 0xFF : 0x00);
    TArray<uint8> FileVersion;
    TArray<uint8> LibraryVersion;
    TArray<uint8> MetaData;
    TArray<uint8> Samplings;
    TArray<uint8> Indexed;
    AppendUInt32(FileVersion, static_cast<uint32>(Archive.FileVersion));
    AppendUInt32(LibraryVersion, static_cast<uint32>(Archive.LibraryVersion));
    AppendText(MetaData, Archive.MetaData);
    for (int32 Index = 0; Index < Archive.Times.Size(); ++Index)
    {
        AppendUInt32(Samplings, Archive.MaxSamples[Index]);
        AppendDouble(Samplings, Archive.TimesPerCycle[Index]);
        AppendUInt32(Samplings, static_cast<uint32>(Archive.Times[Index].Size()));
        for (double Time : Archive.Times[Index])
        {
            AppendDouble(Samplings, Time);
        }
    }

    for (const FString& Text : Archive.IndexedMetaData)
    {
        Indexed.Add(static_cast<uint8>(Text.Length()));
        AppendText(Indexed, Text);
    }

    const uint64 FileVersionEntry    = AppendData(Bytes, FileVersion);
    const uint64 LibraryVersionEntry = AppendData(Bytes, LibraryVersion);
    const uint64 TopEntry            = WriteObject(Bytes, Archive.Top, 1);
    const uint64 MetaDataEntry       = AppendData(Bytes, MetaData);
    const uint64 SamplingsEntry      = AppendData(Bytes, Samplings);
    const uint64 IndexedEntry        = AppendData(Bytes, Indexed);
    SetRoot(Bytes, AppendGroup(Bytes, { FileVersionEntry, LibraryVersionEntry, TopEntry, MetaDataEntry, SamplingsEntry, IndexedEntry }));
    return Bytes;
}

// An archive with the default time sampling and one of 1/24 s from 1/24 s
static FTestArchive MakeArchive(const FString& MetaData, uint32 MaxSamples)
{
    FTestArchive Archive;
    Archive.MetaData      = MetaData;
    Archive.TimesPerCycle = { 1.0, 1.0 / 24.0 };
    Archive.Times         = { { 0.0 }, { 1.0 / 24.0 } };
    Archive.MaxSamples    = { 1, MaxSamples };
    return Archive;
}

static FString WriteLayer(const FString& Filename, const FTestArchive& Archive)
{
    static int32  Counter = 0;
    const FString Unique  = FString::Printf(TEXT("%s.%d.abc"), *Filename, Counter++);
    WriteBytes(Unique, WriteArchive(Archive));
    return Unique;
}

static bool OpenArchive(const FString& Filename, const FTestArchive& Archive, FAlembicArchive& OutArchive, FString& OutError)
{
    return OutArchive.Open(WriteLayer(Filename, Archive), OutError);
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
        TEST_EXPECT(Archive.GetObjectAt(0).Name == TEXT("ABC") && Archive.GetObjectAt(0).FullName == TEXT("/") && Archive.FindObject(TEXT("/Camera")) >= 0 && Meshes.NumMembers() == 2);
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
        TEST_EXPECT(WriteBytes(Root + TEXT("/ogawa.abc"), Bytes) && !Archive.Open(Root + TEXT("/ogawa.abc"), Error) && Error.Contains(TEXT("not an Alembic one")));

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
        SetRoot(Bytes, AppendGroup(Bytes, { Version, Library, Self, DataFlag, Times, DataFlag }));
        TEST_EXPECT(WriteBytes(Root + TEXT("/loop.abc"), Bytes) && !Archive.Open(Root + TEXT("/loop.abc"), Error) && Error.Contains(TEXT("reached twice")));

        // Two children or two properties of one name: the first is kept, with a warning
        FTestArchive Twice = Good;
        Twice.Top.Children.Add(MakeObject(TEXT("x"), TEXT("second=1")));
        Twice.Top.Children[0].Properties.Add(MakeProperty(TEXT("p"), EAlembicPropertyType::Array));
        TEST_EXPECT(OpenArchive(Root + TEXT("/twice"), Twice, Archive, Error) && Archive.GetWarnings().Size() == 2 && GetChildNames(Archive, 0) == TArray<FString>({ TEXT("x") }));
        TEST_EXPECT(Archive.FindObject(TEXT("/x")) >= 0 && Archive.GetObjectAt(Archive.FindObject(TEXT("/x"))).MetaData.Get(TEXT("second")).IsEmpty());
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
