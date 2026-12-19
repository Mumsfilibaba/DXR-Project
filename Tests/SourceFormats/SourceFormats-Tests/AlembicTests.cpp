#include "SourceFormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <SourceFormats/Ogawa.h>

#if PLATFORM_WINDOWS
    #include <Core/Windows/Windows.h>
    #include <winioctl.h>
#endif

#include "TestCommon/TestMacros.h"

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
