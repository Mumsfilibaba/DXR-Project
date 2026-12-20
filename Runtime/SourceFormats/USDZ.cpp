#include "Core/Filesystem/File.h"
#include "Core/Memory/Memory.h"
#include "Core/Platform/PlatformFile.h"
#include "SourceFormats/USD.h"

// USDZ packages as OpenUSD's UsdZipFile reads them: a zip archive whose files are stored uncompressed, with zip64 sizes and offsets read
// where the archive needs them

static uint16 ReadU16(const uint8* Data)
{
    return static_cast<uint16>(Data[0] | (Data[1] << 8));
}

static uint32 ReadU32(const uint8* Data)
{
    return static_cast<uint32>(Data[0]) | (static_cast<uint32>(Data[1]) << 8) | (static_cast<uint32>(Data[2]) << 16) | (static_cast<uint32>(Data[3]) << 24);
}

static uint64 ReadU64(const uint8* Data)
{
    return static_cast<uint64>(ReadU32(Data)) | (static_cast<uint64>(ReadU32(Data + 4)) << 32);
}

static constexpr uint32 LocalHeaderSignature     = 0x04034b50;
static constexpr uint32 DirectoryEntrySignature  = 0x02014b50;
static constexpr uint32 EndOfDirectorySignature  = 0x06054b50;
static constexpr uint32 Zip64EndSignature        = 0x06064b50;
static constexpr uint32 Zip64LocatorSignature    = 0x07064b50;
static constexpr uint32 Zip64ExtraField          = 0x0001;
static constexpr uint32 Unknown32                = 0xFFFFFFFF;
static constexpr uint64 MaxCommentSize           = 65535;
static constexpr uint64 EndOfDirectorySize       = 22;
static constexpr uint64 DirectoryEntrySize       = 46;
static constexpr uint64 LocalHeaderSize          = 30;
static constexpr uint64 Zip64LocatorSize         = 20;
static constexpr uint64 Zip64EndSize             = 56;

bool USD::IsUSDZ(const uint8* Data, uint64 Size)
{
    return Size >= 4 && ReadU32(Data) == LocalHeaderSignature;
}

bool USD::SplitPackagePath(const FString& Path, FString& OutPackage, FString& OutInner)
{
    const int32 Open = Path.FindChar('[');
    if (Open < 0)
    {
        OutPackage = Path;
        OutInner   = FString();
        return File::ExtractExtension(Path).Equals(TEXT(".usdz"), EStringCaseType::NoCase);
    }

    if (!Path.EndsWith(TEXT("]")))
    {
        return false;
    }

    OutPackage = Path.SubString(0, Open);
    OutInner   = Path.SubString(Open + 1, Path.Length() - Open - 2);
    return File::ExtractExtension(OutPackage).Equals(TEXT(".usdz"), EStringCaseType::NoCase);
}

bool FUSDZPackage::Open(const FString& Path, FString& OutError)
{
    TArray64<uint8>         Data;
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Path);
    if (!FileHandle || !File::ReadFile(FileHandle.Get(), Data))
    {
        OutError = FString::Printf(TEXT("%s can't be opened"), *Path);
        return false;
    }

    return Open(::Move(Data), OutError);
}

bool FUSDZPackage::Open(TArray64<uint8>&& InBytes, FString& OutError)
{
    Bytes = ::Move(InBytes);
    Entries.Clear();

    const uint8* Data = Bytes.Data();
    const uint64 Size = static_cast<uint64>(Bytes.Size());
    if (!USD::IsUSDZ(Data, Size) || Size < EndOfDirectorySize)
    {
        OutError = FString(TEXT("it isn't a zip archive"));
        return false;
    }

    // The directory's end record: the last 22 bytes, or before a comment of up to 64 KiB
    int64 End = -1;
    for (uint64 Position = Size - EndOfDirectorySize; End < 0; --Position)
    {
        if (ReadU32(Data + Position) == EndOfDirectorySignature)
        {
            End = static_cast<int64>(Position);
        }

        if (Position == 0 || Size - Position >= EndOfDirectorySize + MaxCommentSize)
        {
            break;
        }
    }

    if (End < 0)
    {
        OutError = FString(TEXT("its zip directory can't be found"));
        return false;
    }

    uint64 Count           = ReadU16(Data + End + 10);
    uint64 DirectorySize   = ReadU32(Data + End + 12);
    uint64 DirectoryOffset = ReadU32(Data + End + 16);
    if (static_cast<uint64>(End) >= Zip64LocatorSize && ReadU32(Data + End - Zip64LocatorSize) == Zip64LocatorSignature)
    {
        const uint64 Zip64End = ReadU64(Data + End - Zip64LocatorSize + 8);
        if (Zip64End + Zip64EndSize <= Size && ReadU32(Data + Zip64End) == Zip64EndSignature)
        {
            Count           = ReadU64(Data + Zip64End + 32);
            DirectorySize   = ReadU64(Data + Zip64End + 40);
            DirectoryOffset = ReadU64(Data + Zip64End + 48);
        }
    }

    if (DirectoryOffset > Size || DirectorySize > Size - DirectoryOffset)
    {
        OutError = FString(TEXT("its zip directory lies outside the file"));
        return false;
    }

    uint64 Position = DirectoryOffset;
    for (uint64 Index = 0; Index < Count; ++Index)
    {
        if (Position + DirectoryEntrySize > Size || ReadU32(Data + Position) != DirectoryEntrySignature)
        {
            OutError = FString(TEXT("its zip directory is damaged"));
            return false;
        }

        const uint16 Flags         = ReadU16(Data + Position + 8);
        const uint16 Method        = ReadU16(Data + Position + 10);
        uint64       Compressed    = ReadU32(Data + Position + 20);
        uint64       Uncompressed  = ReadU32(Data + Position + 24);
        const uint16 NameLength    = ReadU16(Data + Position + 28);
        const uint16 ExtraLength   = ReadU16(Data + Position + 30);
        const uint16 CommentLength = ReadU16(Data + Position + 32);
        uint64       LocalOffset   = ReadU32(Data + Position + 42);
        if (Position + DirectoryEntrySize + NameLength + ExtraLength + CommentLength > Size)
        {
            OutError = FString(TEXT("its zip directory is damaged"));
            return false;
        }

        const char*   NameBytes = reinterpret_cast<const char*>(Data + Position + DirectoryEntrySize);
        const FString Name      = StringCast<CHAR_T>(NameBytes, NameLength).ToString();

        // Sizes and the offset too large for 32 bits are in the zip64 field, in that order, each only when its own field says so
        const uint8* Extra = Data + Position + DirectoryEntrySize + NameLength;
        for (uint64 At = 0; At + 4 <= ExtraLength;)
        {
            const uint16 Id     = ReadU16(Extra + At);
            const uint16 Length = ReadU16(Extra + At + 2);
            if (Id == Zip64ExtraField)
            {
                uint64 Field = At + 4;
                for (uint64* Value : { &Uncompressed, &Compressed, &LocalOffset })
                {
                    if (*Value == Unknown32 && Field + 8 <= At + 4 + Length)
                    {
                        *Value = ReadU64(Extra + Field);
                        Field += 8;
                    }
                }
            }

            At += 4 + Length;
        }

        Position += DirectoryEntrySize + NameLength + ExtraLength + CommentLength;
        if (Name.EndsWith(TEXT("/")))
        {
            continue;
        }

        if ((Flags & 1) != 0)
        {
            OutError = FString::Printf(TEXT("'%s' in it is encrypted, which USDZ doesn't allow"), *Name);
            return false;
        }

        if (Method != 0 || Compressed != Uncompressed)
        {
            OutError = FString::Printf(TEXT("'%s' in it is compressed, which USDZ doesn't allow"), *Name);
            return false;
        }

        // The data follows the local header, whose name and extra field can differ in length from the directory's
        if (LocalOffset + LocalHeaderSize > Size || ReadU32(Data + LocalOffset) != LocalHeaderSignature)
        {
            OutError = FString::Printf(TEXT("'%s' in it has no local header"), *Name);
            return false;
        }

        const uint64 DataOffset = LocalOffset + LocalHeaderSize + ReadU16(Data + LocalOffset + 26) + ReadU16(Data + LocalOffset + 28);
        if (DataOffset > Size || Uncompressed > Size - DataOffset)
        {
            OutError = FString::Printf(TEXT("'%s' in it lies outside the file"), *Name);
            return false;
        }

        FUSDZEntry& Entry = Entries.Emplace();
        Entry.Name   = Name;
        Entry.Offset = DataOffset;
        Entry.Size   = Uncompressed;
    }

    Entries.SortWithPredicate([](const FUSDZEntry& Left, const FUSDZEntry& Right) { return Left.Offset < Right.Offset; });
    return true;
}

const FUSDZEntry* FUSDZPackage::Find(const FString& Name) const
{
    for (const FUSDZEntry& Entry : Entries)
    {
        if (Entry.Name == Name)
        {
            return &Entry;
        }
    }

    for (const FUSDZEntry& Entry : Entries)
    {
        if (Entry.Name.Equals(Name, EStringCaseType::NoCase))
        {
            return &Entry;
        }
    }

    return nullptr;
}

bool FUSDZPackage::Read(const FUSDZEntry& Entry, TArray<uint8>& OutBytes) const
{
    OutBytes.Clear();
    if (Entry.Size > static_cast<uint64>(TNumericLimits<int32>::Max()))
    {
        return false;
    }

    OutBytes.Append(Bytes.Data() + Entry.Offset, static_cast<int32>(Entry.Size));
    return true;
}

bool FUSDZPackage::Read(const FUSDZEntry& Entry, TArray64<uint8>& OutBytes) const
{
    OutBytes.Reset(Bytes.Data() + Entry.Offset, static_cast<int64>(Entry.Size));
    return true;
}

const FUSDZEntry* FUSDZPackage::GetRootLayer() const
{
    if (Entries.IsEmpty())
    {
        return nullptr;
    }

    const FString Extension = File::ExtractExtension(Entries[0].Name);
    const bool    bLayer    = Extension.Equals(TEXT(".usd"), EStringCaseType::NoCase) || Extension.Equals(TEXT(".usda"), EStringCaseType::NoCase) ||
                              Extension.Equals(TEXT(".usdc"), EStringCaseType::NoCase);
    return bLayer ? &Entries[0] : nullptr;
}
