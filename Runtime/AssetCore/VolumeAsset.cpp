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

static constexpr uint32 PAYLOAD_MAGIC   = MakeAssetChunkId("DXVL");
static constexpr uint32 PAYLOAD_VERSION = 1;
static constexpr uint32 HALF_FLAG       = 1u << 0;

static FJsonValue MakeBounds(const int32 (&Values)[3])
{
    FJsonValue Array = FJsonValue::MakeArray();
    for (int32 Value : Values)
    {
        Array.Add(FJsonValue(static_cast<int64>(Value)));
    }

    return Array;
}

bool VolumeAssets::FitsTable(const FVolumeGridDesc& Desc)
{
    return FAssetFile::FitsText(Desc.Name) && FAssetFile::FitsText(Desc.GridClass) && FAssetFile::FitsText(Desc.ValueType) && FAssetFile::FitsText(Desc.SharedWith) &&
           FAssetFile::FitsText(Desc.VectorType);
}

FVolumeWriter::FVolumeWriter() = default;

FVolumeWriter::~FVolumeWriter() = default;

bool FVolumeWriter::Begin(const FString& Filename, FString& OutError)
{
    Grids.Clear();
    BufferSizes.Clear();
    Table.Clear();
    return Payload.Begin(Filename, sizeof(FVolumePayloadHeader), OutError);
}

bool FVolumeWriter::AddGrid(const FVolumeGridDesc& Desc, const uint8* Buffer, uint64 Size, FString& OutError)
{
    if (!Payload.IsOpen())
    {
        OutError = FString(TEXT("the volume's file isn't open"));
        return false;
    }

    if (!VolumeAssets::FitsTable(Desc))
    {
        OutError = FString::Printf(TEXT("one of a grid's names takes more than %u bytes"), FAssetFile::MaxTextSize);
        return false;
    }

    if (!Payload.PadTo(VolumeAssets::BufferAlignment))
    {
        OutError = FString::Printf(TEXT("Could not write grid '%s'"), *Desc.Name);
        return false;
    }

    FVolumeGridEntry Entry = {};
    Entry.BufferOffset = Size > 0 ? Payload.GetPosition() : 0;
    Entry.BufferSize   = Size;
    Entry.BufferCRC    = CRC32::Generate(Buffer, Size);
    Entry.Flags        = Desc.bHalf ? HALF_FLAG : 0;
    Entry.NumVoxels    = Desc.NumVoxels;
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        Entry.BoundsMin[Axis] = Desc.BoundsMin[Axis];
        Entry.BoundsMax[Axis] = Desc.BoundsMax[Axis];
    }

    if (!Payload.Write(Buffer, Size))
    {
        OutError = FString::Printf(TEXT("Could not write grid '%s'"), *Desc.Name);
        return false;
    }

    FAssetFile::AppendBytes(Table, &Entry, sizeof(Entry));
    FAssetFile::AppendText(Table, Desc.Name);
    FAssetFile::AppendText(Table, Desc.GridClass);
    FAssetFile::AppendText(Table, Desc.ValueType);
    FAssetFile::AppendText(Table, Desc.SharedWith);
    FAssetFile::AppendText(Table, Desc.VectorType);
    Grids.Add(Desc);
    BufferSizes.Add(Size);
    return true;
}

bool FVolumeWriter::End(FString& OutError)
{
    if (!Payload.IsOpen())
    {
        OutError = FString(TEXT("the volume's file isn't open"));
        return false;
    }

    Payload.PadTo(VolumeAssets::BufferAlignment);
    FVolumePayloadHeader Header = {};
    Header.Magic       = PAYLOAD_MAGIC;
    Header.Version     = PAYLOAD_VERSION;
    Header.NumGrids    = static_cast<uint32>(Grids.Size());
    Header.TableOffset = Payload.GetPosition();
    Header.TableSize   = static_cast<uint64>(Table.Size());
    Payload.Write(Table.Data(), Header.TableSize);
    Header.TableCRC = CRC32::Generate(&Header, sizeof(Header));
    Header.TableCRC = CRC32::Generate(Table.Data(), Header.TableSize, Header.TableCRC);
    if (!Payload.End(&Header, sizeof(Header)))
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
    if (PayloadSize < sizeof(Header) || !Reader.ReadChunkRange(AssetChunk::Data, 0, &Header, sizeof(Header), OutError))
    {
        OutError = FString::Printf(TEXT("the volume's payload of %llu bytes is too short for its header"), PayloadSize);
        return false;
    }

    if (Header.Magic != PAYLOAD_MAGIC || Header.Version != PAYLOAD_VERSION)
    {
        OutError = FString::Printf(TEXT("the payload isn't a version %u DXVL volume"), PAYLOAD_VERSION);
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
    if (!Reader.ReadChunkRange(AssetChunk::Data, Header.TableOffset, Table.Data(), Header.TableSize, OutError))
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
        if (!FAssetFile::ReadText(Table, Position, Desc.Name) || !FAssetFile::ReadText(Table, Position, Desc.GridClass) || !FAssetFile::ReadText(Table, Position, Desc.ValueType) ||
            !FAssetFile::ReadText(Table, Position, Desc.SharedWith) || !FAssetFile::ReadText(Table, Position, Desc.VectorType))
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
        Desc.bHalf     = (Entry.Flags & HALF_FLAG) != 0;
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

bool FVolumeReader::ReadGrid(int32 Index, TArray64<uint8>& OutBuffer, FString& OutError)
{
    OutBuffer.Clear();
    if (Index < 0 || Index >= Grids.Size())
    {
        OutError = FString::Printf(TEXT("the volume has no grid %d"), Index);
        return false;
    }

    OutBuffer.ResizeUninitialized(static_cast<int64>(BufferSizes[Index]));
    if (!Reader.ReadChunkRange(AssetChunk::Data, BufferOffsets[Index], OutBuffer.Data(), BufferSizes[Index], OutError))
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
    Archive.Field(TEXT("Volume"), Volume, FAssetRef());
    Archive.Field(TEXT("Points"), Points, FAssetRef());
    if (Archive.IsLoading() && !Volume.IsSet() && !Points.IsSet())
    {
        Archive.AddError(TEXT("the frame has neither a volume nor a point cloud"));
    }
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
            for (const FAssetRef* Ref : { &Frame.Volume, &Frame.Points })
            {
                if (Ref->IsSet())
                {
                    Dependencies.AddUnique(Ref->GetGuid());
                }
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
