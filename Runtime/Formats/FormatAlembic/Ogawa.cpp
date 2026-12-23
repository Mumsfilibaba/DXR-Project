#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "FormatAlembic/Ogawa.h"

#include <limits>

// Ogawa as Alembic's Ogawa library writes it (BSD-3-Clause, Copyright Sony Pictures Imageworks and Industrial Light & Magic, see
// LICENSE-Alembic.md): a 16-byte header of the magic "Ogawa", a byte that becomes 0xFF once the writer has finished, a 16-bit big-endian
// version, which is 1, and the root group's offset; a group is its child count and then a 64-bit entry per child, the top bit set for a
// data block and clear for a group, the rest its offset, 0 for an empty one; a data block is its 64-bit size and then its bytes. All but
// the version little-endian

static constexpr uint8  OGAWA_MAGIC[5] = { 'O', 'g', 'a', 'w', 'a' };
static constexpr uint8  HDF5_MAGIC[8]  = { 0x89, 'H', 'D', 'F', '\r', '\n', 0x1A, '\n' };
static constexpr uint64 HEADER_SIZE    = 16;
static constexpr uint64 DATA_FLAG      = 0x8000000000000000ull;
static constexpr uint8  FROZEN_MARK    = 0xFF;
static constexpr uint16 OGAWA_VERSION  = 1;

// Whether Count bytes from Offset lie in a file of Size bytes, for any offset, so a damaged one can't wrap around
static bool IsInside(uint64 Offset, uint64 Count, uint64 Size)
{
    return Offset <= Size && Count <= Size - Offset;
}

bool FOgawaArchive::IsOgawa(const uint8* Data, uint64 Size)
{
    return Size >= HEADER_SIZE && Memory::Memcmp(Data, OGAWA_MAGIC, sizeof(OGAWA_MAGIC)) == 0;
}

bool FOgawaArchive::IsHDF5(const uint8* Data, uint64 Size)
{
    return Size >= sizeof(HDF5_MAGIC) && Memory::Memcmp(Data, HDF5_MAGIC, sizeof(HDF5_MAGIC)) == 0;
}

FOgawaArchive::FOgawaArchive() = default;

FOgawaArchive::~FOgawaArchive() = default;

bool FOgawaArchive::Open(const FString& Filename, FString& OutError)
{
    if (!Reader.Open(Filename))
    {
        OutError = FString::Printf(TEXT("'%s' can't be opened"), *Filename);
        return false;
    }

    const uint64 HeaderBytes = Math::Min<uint64>(HEADER_SIZE, Reader.GetSize());
    uint8 Header[HEADER_SIZE] = {};
    if (!Reader.Read(0, Header, HeaderBytes))
    {
        OutError = FString::Printf(TEXT("'%s' can't be read"), *Filename);
        return false;
    }

    if (IsHDF5(Header, HeaderBytes))
    {
        OutError = FString(TEXT("it's an Alembic archive of the HDF5 back end, which Alembic stopped writing in 2013 and which isn't read"));
        return false;
    }

    if (!IsOgawa(Header, HeaderBytes))
    {
        OutError = HeaderBytes < HEADER_SIZE ? FString(TEXT("it's too short for an Ogawa header")) : FString(TEXT("it isn't an Ogawa archive"));
        return false;
    }

    bFrozen = Header[5] == FROZEN_MARK;
    Version = static_cast<uint16>((Header[6] << 8) | Header[7]);
    if (Version != OGAWA_VERSION)
    {
        OutError = FString::Printf(TEXT("it's Ogawa version %u, where only version %u exists"), static_cast<uint32>(Version), static_cast<uint32>(OGAWA_VERSION));
        return false;
    }

    uint64 RootOffset = 0;
    Memory::Memcpy(&RootOffset, Header + 8, sizeof(RootOffset));
    Root.Offset = RootOffset;
    Root.bData  = false;
    if (RootOffset < HEADER_SIZE || !IsInside(RootOffset, sizeof(uint64), Reader.GetSize()))
    {
        OutError = FString::Printf(TEXT("its root group lies at offset %llu, outside its %llu bytes"), RootOffset, Reader.GetSize());
        return false;
    }

    return true;
}

bool FOgawaArchive::ReadGroup(const FOgawaChild& Group, TArray<FOgawaChild>& OutChildren, FString& OutError) const
{
    OutChildren.Clear();
    if (Group.bData)
    {
        OutError = FString::Printf(TEXT("the block at offset %llu is data, not a group"), Group.Offset);
        return false;
    }

    if (Group.Offset == 0)
    {
        return true;
    }

    uint64 Count = 0;
    if (!IsInside(Group.Offset, sizeof(uint64), Reader.GetSize()) || !Reader.Read(Group.Offset, &Count, sizeof(Count)) || Count > (Reader.GetSize() - Group.Offset - sizeof(uint64)) / sizeof(uint64))
    {
        OutError = FString::Printf(TEXT("the group at offset %llu, of %llu children, runs past the archive's %llu bytes"), Group.Offset, Count, Reader.GetSize());
        return false;
    }

    if (Count > static_cast<uint64>(std::numeric_limits<int32>::max()))
    {
        OutError = FString::Printf(TEXT("the group at offset %llu has %llu children, more than can be read"), Group.Offset, Count);
        return false;
    }

    TArray<uint64> Entries;
    Entries.Resize(static_cast<int32>(Count));
    if (Count > 0 && !Reader.Read(Group.Offset + sizeof(uint64), Entries.Data(), Count * sizeof(uint64)))
    {
        OutError = FString::Printf(TEXT("the group at offset %llu can't be read"), Group.Offset);
        return false;
    }

    for (uint64 Entry : Entries)
    {
        FOgawaChild& Child = OutChildren.Emplace();
        Child.bData  = (Entry & DATA_FLAG) != 0;
        Child.Offset = Entry & ~DATA_FLAG;
        if (Child.Offset != 0 && (Child.Offset < HEADER_SIZE || !IsInside(Child.Offset, sizeof(uint64), Reader.GetSize())))
        {
            OutError = FString::Printf(TEXT("the group at offset %llu has a child at offset %llu, outside the archive's %llu bytes"), Group.Offset, Child.Offset, Reader.GetSize());
            return false;
        }
    }

    return true;
}

bool FOgawaArchive::GetDataSize(const FOgawaChild& Data, uint64& OutSize, FString& OutError) const
{
    OutSize = 0;
    if (!Data.bData)
    {
        OutError = FString::Printf(TEXT("the block at offset %llu is a group, not data"), Data.Offset);
        return false;
    }

    if (Data.Offset == 0)
    {
        return true;
    }

    if (!IsInside(Data.Offset, sizeof(uint64), Reader.GetSize()) || !Reader.Read(Data.Offset, &OutSize, sizeof(OutSize)) || OutSize > Reader.GetSize() - Data.Offset - sizeof(uint64))
    {
        OutError = FString::Printf(TEXT("the data at offset %llu, of %llu bytes, runs past the archive's %llu bytes"), Data.Offset, OutSize, Reader.GetSize());
        OutSize = 0;
        return false;
    }

    return true;
}

bool FOgawaArchive::ReadData(const FOgawaChild& Data, TArray64<uint8>& OutBytes, FString& OutError) const
{
    OutBytes.Clear();
    uint64 Size = 0;
    if (!GetDataSize(Data, Size, OutError))
    {
        return false;
    }

    if (Size > static_cast<uint64>(std::numeric_limits<int32>::max()))
    {
        OutError = FString::Printf(TEXT("the data at offset %llu is %llu bytes, more than a block can be read whole"), Data.Offset, Size);
        return false;
    }

    if (Size > 0 && !Reader.Read(Data.Offset + sizeof(uint64), Size, OutBytes))
    {
        OutError = FString::Printf(TEXT("the data at offset %llu can't be read"), Data.Offset);
        return false;
    }

    return true;
}

bool FOgawaArchive::ReadData(const FOgawaChild& Data, uint64 Offset, uint64 Count, void* Destination, FString& OutError) const
{
    uint64 Size = 0;
    if (!GetDataSize(Data, Size, OutError))
    {
        return false;
    }

    if (!IsInside(Offset, Count, Size))
    {
        OutError = FString::Printf(TEXT("the data at offset %llu has %llu bytes, not %llu from %llu"), Data.Offset, Size, Count, Offset);
        return false;
    }

    if (Count > 0 && !Reader.Read(Data.Offset + sizeof(uint64) + Offset, Destination, Count))
    {
        OutError = FString::Printf(TEXT("the data at offset %llu can't be read"), Data.Offset);
        return false;
    }

    return true;
}
