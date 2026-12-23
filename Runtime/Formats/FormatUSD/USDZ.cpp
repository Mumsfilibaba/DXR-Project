#include "Core/Filesystem/File.h"
#include "Core/Math/Math.h"
#include "Core/Misc/ByteOrder.h"
#include "Core/Platform/PlatformFile.h"
#include "FormatUSD/USD.h"

// USDZ packages as OpenUSD's UsdZipFile reads them: a zip archive whose files are stored uncompressed, with zip64 sizes and offsets read
// where the archive needs them

static constexpr uint32 LOCAL_HEADER_SIGNATURE     = 0x04034b50;
static constexpr uint32 DIRECTORY_ENTRY_SIGNATURE  = 0x02014b50;
static constexpr uint32 END_OF_DIRECTORY_SIGNATURE = 0x06054b50;
static constexpr uint32 ZIP64_END_SIGNATURE        = 0x06064b50;
static constexpr uint32 ZIP64_LOCATOR_SIGNATURE    = 0x07064b50;
static constexpr uint32 ZIP64_EXTRA_FIELD          = 0x0001;
static constexpr uint32 UNKNOWN32                  = 0xFFFFFFFF;
static constexpr uint64 MAX_COMMENT_SIZE           = 65535;
static constexpr uint64 END_OF_DIRECTORY_SIZE      = 22;
static constexpr uint64 DIRECTORY_ENTRY_SIZE       = 46;
static constexpr uint64 LOCAL_HEADER_SIZE          = 30;
static constexpr uint64 ZIP64_LOCATOR_SIZE         = 20;
static constexpr uint64 ZIP64_END_SIZE             = 56;

static bool IsInside(uint64 Offset, uint64 Bytes, uint64 Size)
{
    return Offset <= Size && Bytes <= Size - Offset;
}

// A path inside a package with its "." and ".." steps resolved
static FString NormalizeInnerPath(const FString& Path)
{
    TArray<FString> Parts;
    int32 Start = 0;
    for (int32 Index = 0; Index <= Path.Length(); ++Index)
    {
        if (Index == Path.Length() || Path[Index] == '/' || Path[Index] == '\\')
        {
            const FString Part = Path.SubString(Start, Index - Start);
            if (Part == TEXT(".."))
            {
                if (!Parts.IsEmpty())
                {
                    Parts.Pop();
                }
            }
            else if (!Part.IsEmpty() && Part != TEXT("."))
            {
                Parts.Add(Part);
            }

            Start = Index + 1;
        }
    }

    FString Result;
    for (const FString& Part : Parts)
    {
        Result += (Result.IsEmpty() ? FString() : FString(TEXT("/"))) + Part;
    }

    return Result;
}

// The path of a file in a package, whose own path can be one inside a package: Cars.usdz[Car.usdz] and Paint.png make Cars.usdz[Car.usdz[Paint.png]]
static FString JoinPackagePath(const FString& Package, const FString& Inner)
{
    int32 End = Package.Length();
    while (End > 0 && Package[End - 1] == ']')
    {
        --End;
    }

    return Package.SubString(0, End) + TEXT("[") + Inner + TEXT("]") + Package.SubString(End, Package.Length() - End);
}

// A file's path split at the innermost package it's in
static bool SplitInnermostPackage(const FString& Path, FString& OutPackage, FString& OutInner)
{
    if (!USD::SplitPackagePath(Path, OutPackage, OutInner) || OutInner.IsEmpty())
    {
        return false;
    }

    FString Package;
    FString Inner;
    while (USD::SplitPackagePath(OutInner, Package, Inner) && !Inner.IsEmpty())
    {
        OutPackage = JoinPackagePath(OutPackage, Package);
        OutInner   = Inner;
    }

    return true;
}

static FString GetInnerDirectory(const FString& Inner)
{
    const int32 Slash = Inner.FindLast(TEXT("/"));
    return Slash >= 0 ? Inner.SubString(0, Slash + 1) : FString();
}

bool USD::IsUSDZ(const uint8* Data, uint64 Size)
{
    return Size >= 4 && ByteOrder::ReadLittleEndian<uint32>(Data) == LOCAL_HEADER_SIGNATURE;
}

bool USD::SplitPackagePath(const FString& Path, FString& OutPackage, FString& OutInner)
{
    // The inner path is between the last bracket and the one it closes, as a folder's name can have brackets of its own
    int32 Open = -1;
    if (Path.EndsWith(TEXT("]")))
    {
        int32 Nesting = 0;
        for (int32 Index = Path.Length() - 1; Index >= 0 && Open < 0; --Index)
        {
            Nesting += Path[Index] == ']' ? 1 : (Path[Index] == '[' ? -1 : 0);
            Open     = Nesting == 0 ? Index : -1;
        }
    }

    if (Open < 0)
    {
        OutPackage = Path;
        OutInner   = FString();
        return File::ExtractExtension(Path).Equals(TEXT(".usdz"), EStringCaseType::NoCase);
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
    if (!USD::IsUSDZ(Data, Size) || Size < END_OF_DIRECTORY_SIZE)
    {
        OutError = FString(TEXT("it isn't a zip archive"));
        return false;
    }

    // The directory's end record: the last 22 bytes, or before a comment of up to 64 KiB
    int64 End = -1;
    for (uint64 Position = Size - END_OF_DIRECTORY_SIZE; End < 0; --Position)
    {
        if (ByteOrder::ReadLittleEndian<uint32>(Data + Position) == END_OF_DIRECTORY_SIGNATURE)
        {
            End = static_cast<int64>(Position);
        }

        if (Position == 0 || Size - Position >= END_OF_DIRECTORY_SIZE + MAX_COMMENT_SIZE)
        {
            break;
        }
    }

    if (End < 0)
    {
        OutError = FString(TEXT("its zip directory can't be found"));
        return false;
    }

    uint64 Count           = ByteOrder::ReadLittleEndian<uint16>(Data + End + 10);
    uint64 DirectorySize   = ByteOrder::ReadLittleEndian<uint32>(Data + End + 12);
    uint64 DirectoryOffset = ByteOrder::ReadLittleEndian<uint32>(Data + End + 16);
    if (static_cast<uint64>(End) >= ZIP64_LOCATOR_SIZE && ByteOrder::ReadLittleEndian<uint32>(Data + End - ZIP64_LOCATOR_SIZE) == ZIP64_LOCATOR_SIGNATURE)
    {
        const uint64 Zip64End = ByteOrder::ReadLittleEndian<uint64>(Data + End - ZIP64_LOCATOR_SIZE + 8);
        if (IsInside(Zip64End, ZIP64_END_SIZE, Size) && ByteOrder::ReadLittleEndian<uint32>(Data + Zip64End) == ZIP64_END_SIGNATURE)
        {
            Count           = ByteOrder::ReadLittleEndian<uint64>(Data + Zip64End + 32);
            DirectorySize   = ByteOrder::ReadLittleEndian<uint64>(Data + Zip64End + 40);
            DirectoryOffset = ByteOrder::ReadLittleEndian<uint64>(Data + Zip64End + 48);
        }
    }

    if (!IsInside(DirectoryOffset, DirectorySize, Size))
    {
        OutError = FString(TEXT("its zip directory lies outside the file"));
        return false;
    }

    uint64 Position = DirectoryOffset;
    for (uint64 Index = 0; Index < Count; ++Index)
    {
        if (!IsInside(Position, DIRECTORY_ENTRY_SIZE, Size) || ByteOrder::ReadLittleEndian<uint32>(Data + Position) != DIRECTORY_ENTRY_SIGNATURE)
        {
            OutError = FString(TEXT("its zip directory is damaged"));
            return false;
        }

        const uint16 Flags         = ByteOrder::ReadLittleEndian<uint16>(Data + Position + 8);
        const uint16 Method        = ByteOrder::ReadLittleEndian<uint16>(Data + Position + 10);
        uint64       Compressed    = ByteOrder::ReadLittleEndian<uint32>(Data + Position + 20);
        uint64       Uncompressed  = ByteOrder::ReadLittleEndian<uint32>(Data + Position + 24);
        const uint16 NameLength    = ByteOrder::ReadLittleEndian<uint16>(Data + Position + 28);
        const uint16 ExtraLength   = ByteOrder::ReadLittleEndian<uint16>(Data + Position + 30);
        const uint16 CommentLength = ByteOrder::ReadLittleEndian<uint16>(Data + Position + 32);
        uint64       LocalOffset   = ByteOrder::ReadLittleEndian<uint32>(Data + Position + 42);
        if (Position + DIRECTORY_ENTRY_SIZE + NameLength + ExtraLength + CommentLength > Size)
        {
            OutError = FString(TEXT("its zip directory is damaged"));
            return false;
        }

        const char*   NameBytes = reinterpret_cast<const char*>(Data + Position + DIRECTORY_ENTRY_SIZE);
        const FString Name      = StringCast<CHAR_T>(NameBytes, NameLength).ToString();

        // Sizes and the offset too large for 32 bits are in the zip64 field, in that order, each only when its own field says so
        const uint8* Extra = Data + Position + DIRECTORY_ENTRY_SIZE + NameLength;
        for (uint64 At = 0; At + 4 <= ExtraLength;)
        {
            const uint16 Id     = ByteOrder::ReadLittleEndian<uint16>(Extra + At);
            const uint16 Length = ByteOrder::ReadLittleEndian<uint16>(Extra + At + 2);
            if (Id == ZIP64_EXTRA_FIELD)
            {
                uint64       Field    = At + 4;
                const uint64 FieldEnd = Math::Min<uint64>(Field + Length, ExtraLength);
                for (uint64* Value : { &Uncompressed, &Compressed, &LocalOffset })
                {
                    if (*Value == UNKNOWN32 && Field + 8 <= FieldEnd)
                    {
                        *Value = ByteOrder::ReadLittleEndian<uint64>(Extra + Field);
                        Field += 8;
                    }
                }
            }

            At += 4 + Length;
        }

        Position += DIRECTORY_ENTRY_SIZE + NameLength + ExtraLength + CommentLength;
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
        if (!IsInside(LocalOffset, LOCAL_HEADER_SIZE, Size) || ByteOrder::ReadLittleEndian<uint32>(Data + LocalOffset) != LOCAL_HEADER_SIGNATURE)
        {
            OutError = FString::Printf(TEXT("'%s' in it has no local header"), *Name);
            return false;
        }

        const uint64 LocalNameLength  = ByteOrder::ReadLittleEndian<uint16>(Data + LocalOffset + 26);
        const uint64 LocalExtraLength = ByteOrder::ReadLittleEndian<uint16>(Data + LocalOffset + 28);
        const uint64 DataOffset       = LocalOffset + LOCAL_HEADER_SIZE + LocalNameLength + LocalExtraLength;
        if (!IsInside(DataOffset, Uncompressed, Size))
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

const FUSDZEntry* FUSDZPackageCache::Find(const FString& Path, const FUSDZPackage*& OutPackage, FString& OutPath, FString& OutError)
{
    OutPackage = nullptr;
    OutPath    = Path;
    OutError   = FString();

    FString PackagePath;
    FString Inner;
    if (!USD::SplitPackagePath(Path, PackagePath, Inner))
    {
        OutError = FString::Printf(TEXT("%s isn't in a USDZ package"), *Path);
        return nullptr;
    }

    PackagePath = File::NormalizePath(File::MakeAbsolute(PackagePath));
    OutPackage  = Open(PackagePath, nullptr, nullptr, OutError);
    while (OutPackage)
    {
        if (Inner.IsEmpty())
        {
            const FUSDZEntry* Root = OutPackage->GetRootLayer();
            OutPath = Root ? JoinPackagePath(PackagePath, Root->Name) : PackagePath;
            if (!Root)
            {
                OutError = FString::Printf(TEXT("%s doesn't start with a USD layer, so it has no root layer"), *PackagePath);
            }

            return Root;
        }

        FString Nested;
        FString Rest;
        const bool        bNested = USD::SplitPackagePath(Inner, Nested, Rest);
        const FString     Name    = NormalizeInnerPath(bNested ? Nested : Inner);
        const FUSDZEntry* Entry   = OutPackage->Find(Name);
        if (!Entry || !bNested)
        {
            const FString Missing = bNested && !Rest.IsEmpty() ? JoinPackagePath(Name, Rest) : Name;
            OutPath = JoinPackagePath(PackagePath, Entry ? Entry->Name : Missing);
            return Entry;
        }

        PackagePath = JoinPackagePath(PackagePath, Entry->Name);
        OutPackage  = Open(PackagePath, OutPackage, Entry, OutError);
        Inner       = Rest;
    }

    OutPath = Inner.IsEmpty() ? PackagePath : JoinPackagePath(PackagePath, Inner);
    return nullptr;
}

FString FUSDZPackageCache::Anchor(const FString& Path, const FString& LayerPath)
{
    FString PackagePath;
    FString Inner;
    if (!SplitInnermostPackage(LayerPath, PackagePath, Inner))
    {
        return Path;
    }

    const FUSDZPackage* Package = nullptr;
    FString             Found;
    FString             Error;
    const FString Beside = JoinPackagePath(PackagePath, NormalizeInnerPath(GetInnerDirectory(Inner) + Path));
    if (Path.StartsWith(TEXT(".")) || Find(Beside, Package, Found, Error))
    {
        return Beside;
    }

    if (Find(PackagePath, Package, Found, Error) && SplitInnermostPackage(Found, PackagePath, Inner))
    {
        const FString FromRoot = JoinPackagePath(PackagePath, NormalizeInnerPath(GetInnerDirectory(Inner) + Path));
        if (Find(FromRoot, Package, Found, Error))
        {
            return FromRoot;
        }
    }

    USD::SplitPackagePath(LayerPath, PackagePath, Inner);
    const FString OnDisk = File::NormalizePath(File::CombinePath(File::GetDirectoryOf(PackagePath), Path));
    return FPlatformFile::IsFile(*OnDisk) ? OnDisk : Path;
}

const FUSDZPackage* FUSDZPackageCache::Open(const FString& Path, const FUSDZPackage* Outer, const FUSDZEntry* Entry, FString& OutError)
{
    if (const TSharedPtr<FUSDZPackage>* Existing = Packages.Find(Path))
    {
        if (const FString* Error = Errors.Find(Path))
        {
            OutError = *Error;
        }

        return Existing->Get();
    }

    TSharedPtr<FUSDZPackage> Package = MakeSharedPtr<FUSDZPackage>();
    FString         Error;
    TArray64<uint8> Bytes;
    if (Outer ? !(Outer->Read(*Entry, Bytes) && Package->Open(::Move(Bytes), Error)) : !Package->Open(Path, Error))
    {
        OutError = FString::Printf(TEXT("%s can't be read as a USDZ package: %s"), *Path, *Error);
        Errors.Add(Path, OutError);
        Package = nullptr;
    }

    Packages.Add(Path, Package);
    return Package.Get();
}
