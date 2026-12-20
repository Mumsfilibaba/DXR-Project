#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Templates/Utility/NonCopyable.h"

// Reads blocks from anywhere in a file of any size, such as the chunks an offset table points at, in pieces the platform file reads at once.
// It seeks and reads, so one reader is used from one thread at a time
class SOURCEFORMATS_API FFileBlockReader : public FNonCopyable
{
public:
    FFileBlockReader();

    /** @brief Read from InFile, which the reader closes when it's done */
    explicit FFileBlockReader(IPlatformFile* InFile);
    ~FFileBlockReader();

    bool Open(const FString& Filename);
    void Close();

    /** @brief Read Count bytes from Offset into Destination; false, leaving it partly written, when they aren't all in the file */
    bool Read(uint64 Offset, void* Destination, uint64 Count);

    /** @brief Read Count bytes from Offset into OutBytes, which is emptied when they aren't all in the file */
    bool Read(uint64 Offset, uint64 Count, TArray64<uint8>& OutBytes);

    FORCEINLINE bool IsOpen() const
    {
        return File.IsValid();
    }

    FORCEINLINE uint64 GetSize() const
    {
        return Size;
    }

private:
    TFileRef<IPlatformFile> File;
    uint64                  Size;
};
