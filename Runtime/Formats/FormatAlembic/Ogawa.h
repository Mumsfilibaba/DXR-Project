#pragma once
#include "Core/Filesystem/FileBlockReader.h"

// A child of an Ogawa group, a group or a data block at an offset in the file, where offset 0 is an empty one of either kind
struct FOgawaChild
{
    uint64 Offset = 0;
    bool   bData  = false;
};

// An Ogawa archive, the container Alembic writes since 2013: a header, then groups whose children are groups or data blocks, read from
// the file as they're asked for so an archive of any size can be read
class FORMATALEMBIC_API FOgawaArchive : public FNonCopyable
{
public:
    NODISCARD static bool IsOgawa(const uint8* Data, uint64 Size);

    /** @return Returns whether the bytes start as an HDF5 file does, which Alembic archives from before 2013 are */
    NODISCARD static bool IsHDF5(const uint8* Data, uint64 Size);

    FOgawaArchive();
    ~FOgawaArchive();

    /** @brief Open an archive and read its header; false with the reason for a file that isn't Ogawa version 1, an HDF5 archive among them */
    bool Open(const FString& Filename, FString& OutError);

    /** @brief A group's children in order; false with the reason when the group or its child table lies outside the file */
    bool ReadGroup(const FOgawaChild& Group, TArray<FOgawaChild>& OutChildren, FString& OutError) const;

    /** @brief A data block's size; false with the reason when the block lies outside the file */
    bool GetDataSize(const FOgawaChild& Data, uint64& OutSize, FString& OutError) const;

    /** @brief A whole data block, or Count bytes of it from Offset; false with the reason when they aren't all in it */
    bool ReadData(const FOgawaChild& Data, TArray64<uint8>& OutBytes, FString& OutError) const;
    bool ReadData(const FOgawaChild& Data, uint64 Offset, uint64 Count, void* Destination, FString& OutError) const;

    /** @brief The root group, which the header points at */
    NODISCARD FORCEINLINE const FOgawaChild& GetRoot() const
    {
        return Root;
    }

    /** @brief Whether the writer finished the archive, which it marks only once it closes it, and the format's version, which is 1 */
    NODISCARD FORCEINLINE bool IsFrozen() const
    {
        return bFrozen;
    }

    NODISCARD FORCEINLINE uint16 GetVersion() const
    {
        return Version;
    }

    NODISCARD FORCEINLINE uint64 GetSize() const
    {
        return Reader.GetSize();
    }

private:
    mutable FFileBlockReader Reader;
    FOgawaChild              Root;
    bool                     bFrozen = false;
    uint16                   Version = 0;
};
