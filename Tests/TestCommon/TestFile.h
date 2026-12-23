#pragma once
#include <Core/Containers/Array.h>
#include <Core/Containers/String.h>
#include <Core/Filesystem/File.h>
#include <Core/Platform/PlatformFile.h>

// Whole files written and read by tests. The directory a written one goes in is made first
struct TestFile
{
    static FORCEINLINE bool WriteBytes(const FString& Filename, const TArray<uint8>& Bytes)
    {
        File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
        TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
        return FileHandle && FileHandle->Write(Bytes.Data(), static_cast<uint32>(Bytes.Size())) == Bytes.Size();
    }

    static FORCEINLINE bool WriteText(const FString& Filename, const FString& Text)
    {
        File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
        TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
        return FileHandle && File::WriteTextFile(FileHandle.Get(), Text);
    }

    template<typename ArrayType>
    static FORCEINLINE bool ReadBytes(const FString& Filename, ArrayType& OutBytes)
    {
        TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
        return FileHandle && File::ReadFile(FileHandle.Get(), OutBytes);
    }
};
