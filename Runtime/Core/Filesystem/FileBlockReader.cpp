#include "Core/Filesystem/FileBlockReader.h"
#include "Core/Filesystem/File.h"
#include "Core/Math/Math.h"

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

    return Count == 0 || (File->SeekFromStart(static_cast<int64>(Offset)) && ::File::ReadBytes(File.Get(), Destination, Count));
}

bool FFileBlockReader::Read(uint64 Offset, uint64 Count, TArray64<uint8>& OutBytes)
{
    // Checked before there's memory for it, as a damaged file may say anything
    OutBytes.Clear();
    if (Offset > Size || Count > Size - Offset || !OutBytes.TryResizeUninitialized(static_cast<int64>(Count)))
    {
        return false;
    }

    if (!Read(Offset, OutBytes.Data(), Count))
    {
        OutBytes.Clear();
        return false;
    }

    return true;
}
