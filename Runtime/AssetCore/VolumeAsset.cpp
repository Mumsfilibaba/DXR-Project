#include "Core/Containers/StringConversion.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Json/JsonArchive.h"
#include "Core/Json/JsonGuid.h"
#include "Core/Json/JsonSerializer.h"
#include "Core/Misc/CRC.h"
#include "AssetCore/AssetType.h"
#include "AssetCore/VolumeAsset.h"

#include <limits>

// The DXVL payload, a volume asset's DATA chunk: a header; each grid's NanoVDB buffer, starting on 32 bytes; and last the grid table, an
// entry per grid with its buffer's place, size and CRC, its flags, voxel count and bounds, then its name, class, value type, the grid it
// shares voxels with and its vector type, each a 32-bit length and UTF-8 bytes. The header's CRC covers the header, zeroed where the CRC goes, and the table

struct FVolumePayloadHeader
{
    uint32 Magic;
    uint32 Version;
    uint32 NumGrids;
    uint32 TableCRC;
    uint64 TableOffset;
    uint64 TableSize;
};

static_assert(sizeof(FVolumePayloadHeader) == 32, "The DXVL header is 32 bytes");

struct FVolumeGridEntry
{
    uint64 BufferOffset;
    uint64 BufferSize;
    uint32 BufferCRC;
    uint32 Flags;
    int64  NumVoxels;
    int32  BoundsMin[3];
    int32  BoundsMax[3];
};

static_assert(sizeof(FVolumeGridEntry) == 56, "A DXVL grid entry is 56 bytes");

static constexpr uint32 PayloadMagic   = MakeAssetChunkId("DXVL");
static constexpr uint32 PayloadVersion = 1;
static constexpr uint32 HalfFlag       = 1u << 0;
static constexpr uint32 MaxTextLength  = 1u << 16;

static void AppendText(TArray<uint8>& Bytes, const FString& Text)
{
    const TStringConversion<ANSICHAR, CHAR_T> Utf8   = StringCast<ANSICHAR>(Text);
    const uint32                              Length = static_cast<uint32>(Utf8.Length());
    const int32                               Start  = Bytes.Size();
    Bytes.Resize(Start + static_cast<int32>(sizeof(Length) + Length));
    Memory::Memcpy(Bytes.Data() + Start, &Length, sizeof(Length));
    Memory::Memcpy(Bytes.Data() + Start + sizeof(Length), Utf8.Get(), Length);
}

static bool ReadText(const TArray<uint8>& Bytes, uint64& InOutPosition, FString& OutText)
{
    uint32 Length = 0;
    if (InOutPosition + sizeof(Length) > static_cast<uint64>(Bytes.Size()))
    {
        return false;
    }

    Memory::Memcpy(&Length, Bytes.Data() + InOutPosition, sizeof(Length));
    InOutPosition += sizeof(Length);
    if (Length > MaxTextLength || InOutPosition + Length > static_cast<uint64>(Bytes.Size()))
    {
        return false;
    }

    OutText = StringCast<CHAR_T>(reinterpret_cast<const ANSICHAR*>(Bytes.Data() + InOutPosition), static_cast<int32>(Length)).ToString();
    InOutPosition += Length;
    return true;
}

static FJsonValue MakeBounds(const int32 (&Values)[3])
{
    FJsonValue Array = FJsonValue::MakeArray();
    for (int32 Value : Values)
    {
        Array.Add(FJsonValue(static_cast<int64>(Value)));
    }

    return Array;
}

FVolumeWriter::FVolumeWriter() = default;

FVolumeWriter::~FVolumeWriter() = default;

bool FVolumeWriter::WriteBytes(const void* Data, uint64 Size)
{
    // Written in pieces a platform write takes at once
    const uint8* Bytes = static_cast<const uint8*>(Data);
    for (uint64 Done = 0; Done < Size;)
    {
        const uint32 Count   = static_cast<uint32>(Math::Min<uint64>(Size - Done, 1u << 30));
        const int32  Written = File->Write(Bytes + Done, Count);
        if (Written <= 0)
        {
            return false;
        }

        Done += static_cast<uint64>(Written);
    }

    Position += Size;
    return true;
}

bool FVolumeWriter::PadTo(uint64 Alignment)
{
    static constexpr uint8 Padding[VolumeAssets::BufferAlignment] = {};
    return WriteBytes(Padding, (Alignment - Position % Alignment) % Alignment);
}

bool FVolumeWriter::Begin(const FString& Filename, FString& OutError)
{
    if (File.IsValid())
    {
        File.Close();
    }

    Grids.Clear();
    BufferSizes.Clear();
    Table.Clear();
    Position = 0;
    File     = FPlatformFile::OpenForWrite(Filename);
    if (!File.IsValid())
    {
        OutError = FString::Printf(TEXT("Could not open '%s' for writing"), *Filename);
        return false;
    }

    // The header is written last, once everything it points at is known
    const FVolumePayloadHeader Empty = {};
    if (!WriteBytes(&Empty, sizeof(Empty)))
    {
        OutError = FString::Printf(TEXT("Could not write '%s'"), *Filename);
        return false;
    }

    return true;
}

bool FVolumeWriter::AddGrid(const FVolumeGridDesc& Desc, const uint8* Buffer, uint64 Size, FString& OutError)
{
    if (!File.IsValid())
    {
        OutError = FString(TEXT("the volume's file isn't open"));
        return false;
    }

    if (!PadTo(VolumeAssets::BufferAlignment))
    {
        OutError = FString::Printf(TEXT("Could not write grid '%s'"), *Desc.Name);
        return false;
    }

    FVolumeGridEntry Entry = {};
    Entry.BufferOffset = Size > 0 ? Position : 0;
    Entry.BufferSize   = Size;
    Entry.BufferCRC    = CRC32::Generate(Buffer, Size);
    Entry.Flags        = Desc.bHalf ? HalfFlag : 0;
    Entry.NumVoxels    = Desc.NumVoxels;
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        Entry.BoundsMin[Axis] = Desc.BoundsMin[Axis];
        Entry.BoundsMax[Axis] = Desc.BoundsMax[Axis];
    }

    if (Size > 0 && !WriteBytes(Buffer, Size))
    {
        OutError = FString::Printf(TEXT("Could not write grid '%s'"), *Desc.Name);
        return false;
    }

    const int32 Start = Table.Size();
    Table.Resize(Start + static_cast<int32>(sizeof(Entry)));
    Memory::Memcpy(Table.Data() + Start, &Entry, sizeof(Entry));
    AppendText(Table, Desc.Name);
    AppendText(Table, Desc.GridClass);
    AppendText(Table, Desc.ValueType);
    AppendText(Table, Desc.SharedWith);
    AppendText(Table, Desc.VectorType);
    Grids.Add(Desc);
    BufferSizes.Add(Size);
    return true;
}

bool FVolumeWriter::End(FString& OutError)
{
    if (!File.IsValid())
    {
        OutError = FString(TEXT("the volume's file isn't open"));
        return false;
    }

    bool bWritten = PadTo(VolumeAssets::BufferAlignment);
    FVolumePayloadHeader Header = {};
    Header.Magic       = PayloadMagic;
    Header.Version     = PayloadVersion;
    Header.NumGrids    = static_cast<uint32>(Grids.Size());
    Header.TableOffset = Position;
    Header.TableSize   = static_cast<uint64>(Table.Size());
    bWritten = bWritten && WriteBytes(Table.Data(), Header.TableSize);
    Header.TableCRC = CRC32::Generate(&Header, sizeof(Header));
    Header.TableCRC = CRC32::Generate(Table.Data(), Header.TableSize, Header.TableCRC);
    bWritten = bWritten && File->SeekFromStart(0) && File->Write(reinterpret_cast<const uint8*>(&Header), sizeof(Header)) == static_cast<int32>(sizeof(Header));
    File.Close();
    if (!bWritten)
    {
        OutError = FString(TEXT("Could not write the volume's header and grid table"));
        return false;
    }

    return true;
}

FJsonValue FVolumeWriter::GetDetails() const
{
    FJsonValue List = FJsonValue::MakeArray();
    for (int32 Index = 0; Index < Grids.Size(); ++Index)
    {
        const FVolumeGridDesc& Desc = Grids[Index];
        FJsonValue Grid = FJsonValue::MakeObject();
        Grid.AddMember(TEXT("Name"), FJsonValue(Desc.Name));
        Grid.AddMember(TEXT("Class"), FJsonValue(Desc.GridClass));
        Grid.AddMember(TEXT("ValueType"), FJsonValue(Desc.ValueType));
        Grid.AddMember(TEXT("VectorType"), FJsonValue(Desc.VectorType));
        Grid.AddMember(TEXT("Voxels"), FJsonValue(Desc.NumVoxels));
        Grid.AddMember(TEXT("BoundsMin"), MakeBounds(Desc.BoundsMin));
        Grid.AddMember(TEXT("BoundsMax"), MakeBounds(Desc.BoundsMax));
        Grid.AddMember(TEXT("Half"), FJsonValue(Desc.bHalf));
        Grid.AddMember(TEXT("Bytes"), FJsonValue(static_cast<int64>(BufferSizes[Index])));
        if (!Desc.SharedWith.IsEmpty())
        {
            Grid.AddMember(TEXT("SharedWith"), FJsonValue(Desc.SharedWith));
        }

        List.Add(::Move(Grid));
    }

    FJsonValue Details = FJsonValue::MakeObject();
    Details.AddMember(TEXT("Grids"), ::Move(List));
    return Details;
}

FVolumeReader::FVolumeReader() = default;

FVolumeReader::~FVolumeReader() = default;

bool FVolumeReader::ReadPayload(uint64 Offset, void* Destination, uint64 Size, FString& OutError)
{
    if (Offset > PayloadSize || Size > PayloadSize - Offset)
    {
        OutError = FString::Printf(TEXT("the volume reads %llu bytes at %llu, past its %llu"), Size, Offset, PayloadSize);
        return false;
    }

    return Size == 0 || Reader.ReadChunkRange(AssetChunk::Data, Offset, Destination, Size, OutError);
}

bool FVolumeReader::OpenAsset(const FString& Filename, FString& OutError)
{
    Grids.Clear();
    BufferOffsets.Clear();
    BufferSizes.Clear();
    BufferCRCs.Clear();
    if (!Reader.Open(Filename, OutError))
    {
        return false;
    }

    const FAssetChunkEntry* Data = Reader.FindChunk(AssetChunk::Data);
    if (Reader.GetType() != EAssetType::Volume || !Data)
    {
        OutError = FString::Printf(TEXT("'%s' isn't a volume asset with a payload"), *Filename);
        return false;
    }

    PayloadSize = Data->Size;
    FVolumePayloadHeader Header = {};
    if (PayloadSize < sizeof(Header) || !ReadPayload(0, &Header, sizeof(Header), OutError))
    {
        OutError = FString::Printf(TEXT("the volume's payload of %llu bytes is too short for its header"), PayloadSize);
        return false;
    }

    if (Header.Magic != PayloadMagic || Header.Version != PayloadVersion)
    {
        OutError = FString::Printf(TEXT("the payload isn't a version %u DXVL volume"), PayloadVersion);
        return false;
    }

    if (Header.TableOffset > PayloadSize || Header.TableSize > PayloadSize - Header.TableOffset || Header.TableSize > static_cast<uint64>(std::numeric_limits<int32>::max()))
    {
        OutError = FString::Printf(TEXT("the volume's grid table of %llu bytes lies past its %llu"), Header.TableSize, PayloadSize);
        return false;
    }

    // The table, checked against the header's CRC before anything in it is trusted
    TArray<uint8> Table;
    Table.Resize(static_cast<int32>(Header.TableSize));
    if (!ReadPayload(Header.TableOffset, Table.Data(), Header.TableSize, OutError))
    {
        return false;
    }

    FVolumePayloadHeader Zeroed = Header;
    Zeroed.TableCRC = 0;
    if (CRC32::Generate(Table.Data(), Header.TableSize, CRC32::Generate(&Zeroed, sizeof(Zeroed))) != Header.TableCRC)
    {
        OutError = FString(TEXT("the volume's grid table doesn't match its CRC"));
        return false;
    }

    uint64 Position = 0;
    for (uint32 Index = 0; Index < Header.NumGrids; ++Index)
    {
        FVolumeGridEntry Entry = {};
        FVolumeGridDesc  Desc;
        if (Position + sizeof(Entry) > Header.TableSize)
        {
            OutError = FString::Printf(TEXT("the volume's grid table is cut short at grid %u of %u"), Index + 1, Header.NumGrids);
            return false;
        }

        Memory::Memcpy(&Entry, Table.Data() + Position, sizeof(Entry));
        Position += sizeof(Entry);
        if (!ReadText(Table, Position, Desc.Name) || !ReadText(Table, Position, Desc.GridClass) || !ReadText(Table, Position, Desc.ValueType) ||
            !ReadText(Table, Position, Desc.SharedWith) || !ReadText(Table, Position, Desc.VectorType))
        {
            OutError = FString::Printf(TEXT("the volume's grid table is cut short at grid %u of %u"), Index + 1, Header.NumGrids);
            return false;
        }

        if ((Entry.BufferSize > 0 && Entry.BufferOffset % VolumeAssets::BufferAlignment != 0) || Entry.BufferOffset > PayloadSize || Entry.BufferSize > PayloadSize - Entry.BufferOffset)
        {
            OutError = FString::Printf(TEXT("grid '%s''s buffer lies past the volume's payload or off its alignment"), *Desc.Name);
            return false;
        }

        Desc.NumVoxels = Entry.NumVoxels;
        Desc.bHalf     = (Entry.Flags & HalfFlag) != 0;
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Desc.BoundsMin[Axis] = Entry.BoundsMin[Axis];
            Desc.BoundsMax[Axis] = Entry.BoundsMax[Axis];
        }

        Grids.Add(::Move(Desc));
        BufferOffsets.Add(Entry.BufferOffset);
        BufferSizes.Add(Entry.BufferSize);
        BufferCRCs.Add(Entry.BufferCRC);
    }

    return true;
}

uint64 FVolumeReader::GetBufferSize(int32 Index) const
{
    return Index >= 0 && Index < BufferSizes.Size() ? BufferSizes[Index] : 0;
}

bool FVolumeReader::ReadGrid(int32 Index, TArray<uint8>& OutBuffer, FString& OutError)
{
    OutBuffer.Clear();
    if (Index < 0 || Index >= Grids.Size())
    {
        OutError = FString::Printf(TEXT("the volume has no grid %d"), Index);
        return false;
    }

    if (BufferSizes[Index] > static_cast<uint64>(std::numeric_limits<int32>::max()))
    {
        OutError = FString::Printf(TEXT("grid '%s''s buffer of %llu bytes is more than can be read whole"), *Grids[Index].Name, BufferSizes[Index]);
        return false;
    }

    OutBuffer.Resize(static_cast<int32>(BufferSizes[Index]));
    if (!ReadPayload(BufferOffsets[Index], OutBuffer.Data(), BufferSizes[Index], OutError))
    {
        return false;
    }

    if (CRC32::Generate(OutBuffer.Data(), BufferSizes[Index]) != BufferCRCs[Index])
    {
        OutError = FString::Printf(TEXT("grid '%s''s buffer doesn't match its CRC"), *Grids[Index].Name);
        return false;
    }

    return true;
}

void FVolumeSequenceFrame::Serialize(FJsonArchive& Archive)
{
    Archive.Field(TEXT("Frame"), Frame);
    Archive.Field(TEXT("Time"), Time);
    Archive.Field(TEXT("Volume"), Volume);
}

void FVolumeSequenceAssetData::Serialize(FJsonArchive& Archive)
{
    if (Archive.IsSaving())
    {
        Archive.SetVersion(VolumeSequenceAssets::CurrentVersion);
    }

    FString Type = AssetTypes::GetName(EAssetType::VolumeSequence);
    Archive.Field(TEXT("Guid"), Guid);
    Archive.Field(TEXT("Type"), Type);
    if (Archive.IsLoading() && !Type.Equals(AssetTypes::GetName(EAssetType::VolumeSequence)))
    {
        Archive.AddError(TEXT("Type is '%s', not VolumeSequence"), Type.Data());
    }

    Archive.Field(TEXT("FrameRate"), FrameRate);
    Archive.Field(TEXT("Grid"), Grid, FString());
    Archive.Field(TEXT("Frames"), Frames);
    if (Archive.IsSaving())
    {
        TArray<FGuid> Dependencies;
        for (const FVolumeSequenceFrame& Frame : Frames)
        {
            if (Frame.Volume.GetGuid().IsValid())
            {
                Dependencies.AddUnique(Frame.Volume.GetGuid());
            }
        }

        Archive.Field(TEXT("Dependencies"), Dependencies, TArray<FGuid>());
    }
}

FJsonValue VolumeSequenceAssets::ToJson(const FVolumeSequenceAssetData& Sequence)
{
    FJsonValue Document;
    TJsonSerializer<FVolumeSequenceAssetData>::Save(Document, Sequence);
    return Document;
}

bool VolumeSequenceAssets::FromJson(const FJsonValue& Value, FVolumeSequenceAssetData& OutSequence, FString& OutError)
{
    if (!Value.IsObject())
    {
        OutError = FString(TEXT("it isn't a JSON object"));
        return false;
    }

    FJsonArchive Loader  = FJsonArchive::Loader(Value);
    const int32  Version = Loader.GetVersion();
    if (Version < 1 || Version > CurrentVersion)
    {
        OutError = FString::Printf(TEXT("it is version %d, but this engine reads versions 1 to %d"), Version, CurrentVersion);
        return false;
    }

    FVolumeSequenceAssetData Sequence;
    Sequence.Serialize(Loader);
    if (Loader.HasErrors())
    {
        OutError = Loader.GetErrorString();
        return false;
    }

    OutSequence = ::Move(Sequence);
    return true;
}
