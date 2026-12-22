#include "Core/Filesystem/FileBlockReader.h"
#include "Core/Math/Math.h"
#include "Core/Templates/NumericLimits.h"

// The most one platform read asks for, which an int32 result can report
static constexpr uint64 MaxReadSize = 1ull << 30;

FFileBlockReader::FFileBlockReader()
    : File()
    , Size(0)
{
}

FFileBlockReader::FFileBlockReader(IPlatformFile* InFile)
    : File(InFile)
    , Size(InFile ? static_cast<uint64>(Math::Max<int64>(InFile->Size(), 0)) : 0)
{
}

FFileBlockReader::~FFileBlockReader()
{
    Close();
}

bool FFileBlockReader::Open(const FString& Filename)
{
    Close();

    File = TFileRef<IPlatformFile>(FPlatformFile::OpenForRead(Filename));
    Size = File ? static_cast<uint64>(Math::Max<int64>(File->Size(), 0)) : 0;
    return File.IsValid();
}

void FFileBlockReader::Close()
{
    File.Close();
    Size = 0;
}

bool FFileBlockReader::Read(uint64 Offset, void* Destination, uint64 Count)
{
    if (!File || Offset > Size || Count > Size - Offset)
    {
        return false;
    }

    if (Count == 0)
    {
        return true;
    }

    if (!File->SeekFromStart(static_cast<int64>(Offset)))
    {
        return false;
    }

    uint8* Bytes = static_cast<uint8*>(Destination);
    while (Count > 0)
    {
        const uint32 Piece = static_cast<uint32>(Math::Min(Count, MaxReadSize));
        const int32  Done  = File->Read(Bytes, Piece);
        if (Done <= 0)
        {
            return false;
        }

        Bytes += Done;
        Count -= static_cast<uint64>(Done);
    }

    return true;
}

bool FFileBlockReader::Read(uint64 Offset, uint64 Count, TArray64<uint8>& OutBytes)
{
    OutBytes.Clear();
    if (Count > static_cast<uint64>(TNumericLimits<int32>::Max()))
    {
        return false;
    }

    OutBytes.Resize(static_cast<int64>(Count));
    if (!Read(Offset, OutBytes.Data(), Count))
    {
        OutBytes.Clear();
        return false;
    }

    return true;
}
