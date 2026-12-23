#include "FileBlockReaderTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Filesystem/FileBlockReader.h>
#include <Core/Platform/PlatformFile.h>

#if PLATFORM_WINDOWS
    #include <Core/Windows/Windows.h>
    #include <winioctl.h>
#endif

#include "TestCommon/TestMacros.h"

static constexpr uint64 GIGA_BYTE = 1024ull * 1024ull * 1024ull;

static uint8 GetPatternByte(uint64 Offset)
{
    return static_cast<uint8>((Offset * 2654435761ull) >> 13);
}

// A 6 GB file that exists only in memory, each byte computed from its offset, which reads at most ReadLimit bytes at a time as a slow device might
class FPatternFile final : public IPlatformFile
{
public:
    static constexpr int64  FileSize  = int64(6 * GIGA_BYTE);
    static constexpr uint32 ReadLimit = 4096;

    virtual bool SeekFromStart(int64 NewPosition) override final
    {
        if (NewPosition < 0 || NewPosition > FileSize)
        {
            return false;
        }

        Position = NewPosition;
        return true;
    }

    virtual bool SeekFromCurrent(int64 Offset) override final
    {
        return SeekFromStart(Position + Offset);
    }

    virtual bool SeekFromEnd(int64 Offset) override final
    {
        return SeekFromStart(FileSize + Offset);
    }

    virtual int64 Size() const override final
    {
        return FileSize;
    }

    virtual int64 Tell() const override final
    {
        return Position;
    }

    virtual int32 Read(uint8* Destination, uint32 BytesToRead) override final
    {
        const int64 Count = Math::Min<int64>(Math::Min<int64>(BytesToRead, ReadLimit), FileSize - Position);
        for (int64 Index = 0; Index < Count; ++Index)
        {
            Destination[Index] = GetPatternByte(static_cast<uint64>(Position + Index));
        }

        Position += Count;
        return static_cast<int32>(Count);
    }

    virtual int32 Write(const uint8*, uint32) override final
    {
        return -1;
    }

    virtual bool Truncate(int64) override final
    {
        return false;
    }

    virtual bool IsValid() const override final
    {
        return true;
    }

    virtual void Close() override final
    {
        delete this;
    }

private:
    int64 Position = 0;
};

static bool MatchesPattern(const TArray64<uint8>& Bytes, uint64 Offset, int64 Size)
{
    if (Bytes.Size() != Size)
    {
        return false;
    }

    for (int32 Index = 0; Index < Bytes.Size(); ++Index)
    {
        if (Bytes[Index] != GetPatternByte(Offset + uint64(Index)))
        {
            return false;
        }
    }

    return true;
}

#if PLATFORM_WINDOWS
// A sparse file of Size bytes with Marker written at each of Offsets, which takes no disk space for what lies between them
static bool WriteSparseFile(const FString& Filename, uint64 Size, const TArray<uint64>& Offsets, const uint8 (&Marker)[8])
{
    HANDLE Handle = ::CreateFileW(StringCast<WIDECHAR>(*Filename).Get(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (Handle == INVALID_HANDLE_VALUE)
    {
        return false;
    }

    DWORD Returned = 0;
    bool  bWritten = ::DeviceIoControl(Handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &Returned, nullptr) != FALSE;

    for (uint64 Offset : Offsets)
    {
        LARGE_INTEGER Position;
        Position.QuadPart = static_cast<LONGLONG>(Offset);

        DWORD Written = 0;
        bWritten = bWritten && ::SetFilePointerEx(Handle, Position, nullptr, FILE_BEGIN) && ::WriteFile(Handle, Marker, sizeof(Marker), &Written, nullptr) && Written == sizeof(Marker);
    }

    LARGE_INTEGER End;
    End.QuadPart = static_cast<LONGLONG>(Size);
    bWritten = bWritten && ::SetFilePointerEx(Handle, End, nullptr, FILE_BEGIN) && ::SetEndOfFile(Handle);

    ::CloseHandle(Handle);
    return bWritten;
}
#endif

bool FileBlockReader_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Blocks anywhere in a file over 4 GB are read whole, across the 4 GB boundary and in many platform reads"));
    {
        FFileBlockReader Reader(new FPatternFile());
        TEST_EXPECT(Reader.IsOpen() && Reader.GetSize() == 6 * GIGA_BYTE);

        TArray64<uint8> Bytes;
        TEST_EXPECT(Reader.Read(0, 100, Bytes) && MatchesPattern(Bytes, 0, 100));
        TEST_EXPECT(Reader.Read(4 * GIGA_BYTE - 5000, 10000, Bytes) && MatchesPattern(Bytes, 4 * GIGA_BYTE - 5000, 10000));
        TEST_EXPECT(Reader.Read(5 * GIGA_BYTE + 12345, 20000, Bytes) && MatchesPattern(Bytes, 5 * GIGA_BYTE + 12345, 20000));
        TEST_EXPECT(Reader.Read(6 * GIGA_BYTE - 16, 16, Bytes) && MatchesPattern(Bytes, 6 * GIGA_BYTE - 16, 16));
        TEST_EXPECT(Reader.Read(6 * GIGA_BYTE, 0, Bytes) && Bytes.IsEmpty());
    }

    TEST_SECTION(TEXT("A block past the end of the file isn't read"));
    {
        FFileBlockReader Reader(new FPatternFile());

        TArray64<uint8> Bytes;
        TEST_EXPECT(!Reader.Read(6 * GIGA_BYTE - 16, 17, Bytes) && Bytes.IsEmpty());
        TEST_EXPECT(!Reader.Read(6 * GIGA_BYTE + 1, 0, Bytes));
        TEST_EXPECT(!Reader.Read(~0ull, 2, Bytes));

        // Refused before there's room made for it
        TArray64<uint8> Empty;
        TEST_EXPECT(!Reader.Read(5 * GIGA_BYTE, 2 * GIGA_BYTE - 1, Empty) && Empty.Capacity() == 0);

        FFileBlockReader Closed;
        TEST_EXPECT(!Closed.IsOpen() && !Closed.Read(0, 1, Bytes) && !Closed.Open(TEXT("FileBlockReaderTests.Missing/none.bin")));
    }

    TEST_SECTION(TEXT("The rest of a file, or some of it, is read whole however little the platform reads at once"));
    {
        FPatternFile    Pattern;
        TArray64<uint8> Bytes;
        TEST_EXPECT(Pattern.SeekFromStart(int64(6 * GIGA_BYTE) - 10000) && File::ReadFile(&Pattern, Bytes) && MatchesPattern(Bytes, 6 * GIGA_BYTE - 10000, 10000));

        Bytes.Resize(9000);
        TEST_EXPECT(Pattern.SeekFromStart(77) && File::ReadBytes(&Pattern, Bytes.Data(), 9000) && MatchesPattern(Bytes, 77, 9000) && Pattern.Tell() == 9077);
        TEST_EXPECT(Pattern.SeekFromEnd(-8999) && !File::ReadBytes(&Pattern, Bytes.Data(), 9000) && File::ReadBytes(&Pattern, nullptr, 0));
    }

#if PLATFORM_WINDOWS
    TEST_SECTION(TEXT("A real sparse file of 5 GB is read past 4 GB through the platform's file"));
    {
        const FString Filename = File::MakeAbsolute(TEXT("FileBlockReaderTests.sparse"));
        const uint8   Marker[8] = { 'D', 'X', 'R', 'B', 'L', 'O', 'C', 'K' };
        const TArray<uint64> Offsets = { 16, 4 * GIGA_BYTE + 7, 5 * GIGA_BYTE - 8 };

        TEST_EXPECT(WriteSparseFile(Filename, 5 * GIGA_BYTE, Offsets, Marker));

        FFileBlockReader Reader;
        TEST_EXPECT(Reader.Open(Filename) && Reader.GetSize() == 5 * GIGA_BYTE);

        for (uint64 Offset : Offsets)
        {
            uint8 Read[8] = {};
            TEST_EXPECT(Reader.Read(Offset, Read, sizeof(Read)) && Memory::Memcmp(Read, Marker, sizeof(Marker)) == 0);
        }

        uint8 Hole[4] = { 1, 1, 1, 1 };
        TEST_EXPECT(Reader.Read(4 * GIGA_BYTE + 2, Hole, sizeof(Hole)) && Hole[0] == 0 && Hole[3] == 0);

        Reader.Close();
        FPlatformFile::DeleteFile(*Filename);
    }
#endif

    TEST_END();
}
