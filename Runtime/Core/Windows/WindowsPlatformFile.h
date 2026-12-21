#pragma once
#include "Core/Windows/Windows.h"
#include "Core/Containers/StringConversion.h"
#include "Core/PlatformInterface/IPlatformFileSystem.h"
#include "Core/Platform/CriticalSection.h"
#include "Core/Threading/ScopedLock.h"

class CORE_API FWindowsFileHandle : public IPlatformFile
{
public:
    FWindowsFileHandle(HANDLE InFileHandle);
    virtual ~FWindowsFileHandle();

    virtual bool SeekFromStart(int64 InOffset) override final;
    virtual bool SeekFromCurrent(int64 InOffset) override final;
    virtual bool SeekFromEnd(int64 InOffset) override final;;
    virtual int64 Size() const override final;
    virtual int64 Tell() const override final;
    virtual int32 Read(uint8* Dst, uint32 BytesToRead) override final;
    virtual int32 Write(const uint8* Src, uint32 BytesToWrite) override final;
    virtual bool Truncate(int64 NewSize) override final;
    virtual bool IsValid() const override final;
    virtual void Close() override final;

private:
    bool Seek(int64 InOffset, DWORD MoveMethod);
    void UpdateFileSize();

    HANDLE FileHandle;
    int64  FilePointer;
    int64  FileSize;
};

class CORE_API FWindowsAsyncFileHandle : public IPlatformAsyncFile
{
public:
    FWindowsAsyncFileHandle(HANDLE InFileHandle);
    virtual ~FWindowsAsyncFileHandle();

    virtual bool WriteAsync(const uint8* Src, uint32 BytesToWrite) override final;
    virtual void WaitForPendingWrites() override final;
    virtual bool HasPendingWrites() const override final;
    virtual bool HasWriteError() const override final;
    virtual bool IsValid() const override final;
    virtual void Close() override final;

private:
    struct FPendingWrite
    {
        OVERLAPPED Overlapped;
        HANDLE     CompletionEvent;
        uint8*     Buffer;
    };

    void GarbageCollectCompleted();
    void FreePendingWrite(FPendingWrite* PendingWrite);
    bool WriteBlockingAtOffset(const uint8* Src, uint32 BytesToWrite, int64 Offset);
    void CollectWriteResult(FPendingWrite* PendingWrite, bool bWait);
    void ReportWriteFailure(const CHAR_T* What, uint32 ErrorCode);

    HANDLE                   FileHandle;
    int64                    WriteOffset;
    TArray<FPendingWrite*>   PendingWrites;
    mutable FCriticalSection PendingWritesCS;
    bool                     bHasWriteError;
};

struct CORE_API FWindowsPlatformFile : public IPlatformFileSystem
{
    /**
     * @brief A path as the Win32 file functions take it: as it is when it's short, and from MAX_PATH less an 8.3 name on in its \\?\ form,
     * which reaches past MAX_PATH whatever the system's long path setting, made absolute with its separators turned and its . and ..
     * resolved, as that form leaves them to the caller
     */
    NODISCARD static FWideString MakeWin32Path(const CHAR_T* Path);

    static IPlatformFile* OpenForRead(const FString& Filename);
    static IPlatformFile* OpenForWrite(const FString& Filename, bool bTruncate = true);
    static IPlatformAsyncFile* OpenForAsyncWrite(const FString& Filename, bool bTruncate = true);
    static FString GetCurrentWorkingDirectory();
    static const CHAR_T* GetExecutablePath();
    static FString GetUserSettingsDirectory();

    static FORCEINLINE bool IsDirectory(const CHAR_T* Path)
    {
        const DWORD Attributes = ::GetFileAttributesW(*MakeWin32Path(Path));
        return (Attributes != INVALID_FILE_ATTRIBUTES) && ((Attributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
    }

    static FORCEINLINE bool IsFile(const CHAR_T* Path)
    {
        const DWORD Attributes = ::GetFileAttributesW(*MakeWin32Path(Path));
        return (Attributes != INVALID_FILE_ATTRIBUTES) && ((Attributes & FILE_ATTRIBUTE_DIRECTORY) == 0);
    }

    static FFileInfo GetFileInfo(const CHAR_T* Path);

    static FORCEINLINE bool CreateDirectory(const CHAR_T* Path)
    {
        // Success if the directory was created now or already existed.
        return ::CreateDirectoryW(*MakeWin32Path(Path), nullptr) || (::GetLastError() == ERROR_ALREADY_EXISTS);
    }

    static FORCEINLINE bool RemoveDirectory(const CHAR_T* Path)
    {
        // Success if the directory is gone now or was never there.
        return ::RemoveDirectoryW(*MakeWin32Path(Path)) || (::GetLastError() == ERROR_FILE_NOT_FOUND) || (::GetLastError() == ERROR_PATH_NOT_FOUND);
    }

    static FORCEINLINE bool DeleteFile(const CHAR_T* Path)
    {
        // Success if the file is gone now or was never there.
        return ::DeleteFileW(*MakeWin32Path(Path)) || (::GetLastError() == ERROR_FILE_NOT_FOUND) || (::GetLastError() == ERROR_PATH_NOT_FOUND);
    }

    static FORCEINLINE bool MoveFile(const CHAR_T* FromFilename, const CHAR_T* ToFilename)
    {
        // MOVEFILE_REPLACE_EXISTING is what makes this usable when swapping a file.
        return ::MoveFileExW(*MakeWin32Path(FromFilename), *MakeWin32Path(ToFilename), MOVEFILE_REPLACE_EXISTING) != FALSE;
    }

    static FORCEINLINE bool CopyFile(const CHAR_T* FromFilename, const CHAR_T* ToFilename, bool bReplaceExisting = false)
    {
        return ::CopyFileW(*MakeWin32Path(FromFilename), *MakeWin32Path(ToFilename), bReplaceExisting ? FALSE : TRUE) != FALSE;
    }

    static FORCEINLINE bool MoveDirectory(const CHAR_T* FromPath, const CHAR_T* ToPath)
    {
        // MOVEFILE_REPLACE_EXISTING does not work for directories, so an existing ToPath makes this fail
        return ::MoveFileExW(*MakeWin32Path(FromPath), *MakeWin32Path(ToPath), 0) != FALSE;
    }

    static FORCEINLINE bool IsPathRelative(const CHAR_T* Filepath)
    {
        // A drive or a root starts an absolute path, as PathIsRelativeW reads it, which takes no path past MAX_PATH
        const bool bDrive = (Filepath[0] != 0) && (Filepath[1] == ':');
        const bool bRoot  = (Filepath[0] == '\\') || (Filepath[0] == '/');
        return !bDrive && !bRoot;
    }

    static bool IterateDirectory(const CHAR_T* Path, TArray<FDirectoryEntry>& OutEntries);
};
