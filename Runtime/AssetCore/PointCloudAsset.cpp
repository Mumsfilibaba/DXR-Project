#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/CRC.h"
#include "AssetCore/AssetType.h"
#include "AssetCore/PointCloudAsset.h"

#include <limits>

// The DXPC payload, a point cloud asset's DATA chunk: a header; each attribute's values, starting on 32 bytes; and last the table: per cloud
// an entry with its point count, bounds and attribute count, then its name, then per attribute an entry with its values' place, size and CRC,
// its type, flags, components, stride and string count, then its name, source type and strings. Text is a 32-bit length and UTF-8 bytes.
// The header's CRC covers the header, zeroed where the CRC goes, and the table

struct FPointCloudPayloadHeader
{
    uint32 Magic;
    uint32 Version;
    uint32 NumClouds;
    uint32 TableCRC;
    uint64 TableOffset;
    uint64 TableSize;
};

static_assert(sizeof(FPointCloudPayloadHeader) == 32, "The DXPC header is 32 bytes");

struct FPointCloudEntry
{
    int64  NumPoints;
    float  BoundsMin[3];
    float  BoundsMax[3];
    uint32 NumAttributes;
    uint32 Reserved;
};

static_assert(sizeof(FPointCloudEntry) == 40, "A DXPC cloud entry is 40 bytes");

struct FPointAttributeEntry
{
    uint64 Offset;
    uint64 Size;
    uint32 CRC;
    uint8  Type;
    uint8  Flags;
    uint16 Components;
    uint32 Stride;
    uint32 NumStrings;
};

static_assert(sizeof(FPointAttributeEntry) == 32, "A DXPC attribute entry is 32 bytes");

static constexpr uint32 PAYLOAD_MAGIC   = MakeAssetChunkId("DXPC");
static constexpr uint32 PAYLOAD_VERSION = 1;
static constexpr uint8  GROUP_FLAG      = 1u << 0;

static constexpr int32  MAX_ATTRIBUTE_COMPONENTS = 16;

static FJsonValue MakeBounds(const float (&Values)[3])
{
    FJsonValue Array = FJsonValue::MakeArray();
    for (float Value : Values)
    {
        Array.Add(FJsonValue(static_cast<double>(Value)));
    }

    return Array;
}

int32 PointCloudAssets::GetTypeSize(EPointAttributeType Type)
{
    switch (Type)
    {
        case EPointAttributeType::Bool:
        case EPointAttributeType::Int8:   return 1;
        case EPointAttributeType::Int16:  return 2;
        case EPointAttributeType::Int32:
        case EPointAttributeType::Float:
        case EPointAttributeType::String: return 4;
        case EPointAttributeType::Int64:
        case EPointAttributeType::Double: return 8;
        default:                          return 0;
    }
}

const CHAR_T* PointCloudAssets::GetTypeName(EPointAttributeType Type)
{
    switch (Type)
    {
        case EPointAttributeType::Bool:   return TEXT("Bool");
        case EPointAttributeType::Int8:   return TEXT("Int8");
        case EPointAttributeType::Int16:  return TEXT("Int16");
        case EPointAttributeType::Int32:  return TEXT("Int32");
        case EPointAttributeType::Int64:  return TEXT("Int64");
        case EPointAttributeType::Float:  return TEXT("Float");
        case EPointAttributeType::Double: return TEXT("Double");
        case EPointAttributeType::String: return TEXT("String");
        default:                          return TEXT("Unknown");
    }
}

uint64 PointCloudAssets::GetValuesSize(const FPointAttributeDesc& Desc, int64 NumPoints)
{
    const uint64 PointSize = static_cast<uint64>(Desc.Stride) * static_cast<uint64>(Desc.Components) * static_cast<uint64>(GetTypeSize(Desc.Type));
    return PointSize > 0 && static_cast<uint64>(NumPoints) > TNumericLimits<uint64>::Max() / PointSize ? TNumericLimits<uint64>::Max() : static_cast<uint64>(NumPoints) * PointSize;
}

bool PointCloudAssets::FitsTable(const FPointAttributeDesc& Desc)
{
    return FAssetFile::FitsText(Desc.Name) && FAssetFile::FitsText(Desc.SourceType) && !Desc.Strings.ContainsWithPredicate([](const FString& String) { return !FAssetFile::FitsText(String); });
}

FPointCloudWriter::FPointCloudWriter() = default;

FPointCloudWriter::~FPointCloudWriter() = default;

bool FPointCloudWriter::Begin(const FString& Filename, FString& OutError)
{
    Clouds.Clear();
    Offsets.Clear();
    Sizes.Clear();
    CRCs.Clear();
    return Payload.Begin(Filename, sizeof(FPointCloudPayloadHeader), OutError);
}

bool FPointCloudWriter::AddCloud(const FPointCloudDesc& Desc, FString& OutError)
{
    if (!Payload.IsOpen() || Desc.NumPoints < 0 || !FAssetFile::FitsText(Desc.Name))
    {
        OutError = FString::Printf(TEXT("a cloud can't be added: the file isn't open, it has %lld points, or its name of %d characters takes more than %u bytes"), Desc.NumPoints, Desc.Name.Length(),
                                   FAssetFile::MaxTextSize);
        return false;
    }

    FPointCloudDesc& Added = Clouds.Add(Desc);
    Added.Attributes.Clear();
    Offsets.Emplace();
    Sizes.Emplace();
    CRCs.Emplace();
    return true;
}

bool FPointCloudWriter::AddAttribute(const FPointAttributeDesc& Desc, const uint8* Values, uint64 Size, FString& OutError)
{
    if (!Payload.IsOpen() || Clouds.IsEmpty())
    {
        OutError = FString::Printf(TEXT("attribute '%s' can't be added: no cloud has been added"), *Desc.Name);
        return false;
    }

    FPointCloudDesc& Cloud = Clouds.Last();
    if (!PointCloudAssets::FitsTable(Desc) || Cloud.Attributes.Size() >= PointCloudAssets::MaxAttributes)
    {
        OutError = FString::Printf(TEXT("an attribute can't be added: the cloud has %d of the %d it can, or its name, type or strings take more than %u bytes"), Cloud.Attributes.Size(),
                                   PointCloudAssets::MaxAttributes, FAssetFile::MaxTextSize);
        return false;
    }

    if (Desc.Components < 1 || Desc.Components > MAX_ATTRIBUTE_COMPONENTS || Desc.Stride < 1 || Size != PointCloudAssets::GetValuesSize(Desc, Cloud.NumPoints))
    {
        OutError = FString::Printf(TEXT("attribute '%s' of %d components and %d per point has %llu bytes where %lld points need %llu"), *Desc.Name, Desc.Components, Desc.Stride, Size, Cloud.NumPoints,
                                   PointCloudAssets::GetValuesSize(Desc, Cloud.NumPoints));
        return false;
    }

    if (!Payload.PadTo(PointCloudAssets::BufferAlignment) || !Payload.Write(Values, Size))
    {
        OutError = FString::Printf(TEXT("Could not write attribute '%s'"), *Desc.Name);
        return false;
    }

    Offsets.Last().Add(Size > 0 ? Payload.GetPosition() - Size : 0);
    Sizes.Last().Add(Size);
    CRCs.Last().Add(CRC32::Generate(Values, Size));
    Cloud.Attributes.Add(Desc);
    return true;
}

bool FPointCloudWriter::End(FString& OutError)
{
    if (!Payload.IsOpen())
    {
        OutError = FString(TEXT("the point cloud's file isn't open"));
        return false;
    }

    TArray<uint8> Table;
    for (int32 CloudIndex = 0; CloudIndex < Clouds.Size(); ++CloudIndex)
    {
        const FPointCloudDesc& Cloud = Clouds[CloudIndex];
        FPointCloudEntry       Entry = {};
        Entry.NumPoints     = Cloud.NumPoints;
        Entry.NumAttributes = static_cast<uint32>(Cloud.Attributes.Size());
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Entry.BoundsMin[Axis] = Cloud.BoundsMin[Axis];
            Entry.BoundsMax[Axis] = Cloud.BoundsMax[Axis];
        }

        FAssetFile::AppendBytes(Table, &Entry, sizeof(Entry));
        FAssetFile::AppendText(Table, Cloud.Name);
        for (int32 Index = 0; Index < Cloud.Attributes.Size(); ++Index)
        {
            const FPointAttributeDesc& Desc      = Cloud.Attributes[Index];
            FPointAttributeEntry       Attribute = {};
            Attribute.Offset     = Offsets[CloudIndex][Index];
            Attribute.Size       = Sizes[CloudIndex][Index];
            Attribute.CRC        = CRCs[CloudIndex][Index];
            Attribute.Type       = static_cast<uint8>(Desc.Type);
            Attribute.Flags      = Desc.bGroup ? GROUP_FLAG : 0;
            Attribute.Components = static_cast<uint16>(Desc.Components);
            Attribute.Stride     = static_cast<uint32>(Desc.Stride);
            Attribute.NumStrings = static_cast<uint32>(Desc.Strings.Size());
            FAssetFile::AppendBytes(Table, &Attribute, sizeof(Attribute));
            FAssetFile::AppendText(Table, Desc.Name);
            FAssetFile::AppendText(Table, Desc.SourceType);
            for (const FString& String : Desc.Strings)
            {
                FAssetFile::AppendText(Table, String);
            }
        }
    }

    Payload.PadTo(PointCloudAssets::BufferAlignment);
    FPointCloudPayloadHeader Header = {};
    Header.Magic       = PAYLOAD_MAGIC;
    Header.Version     = PAYLOAD_VERSION;
    Header.NumClouds   = static_cast<uint32>(Clouds.Size());
    Header.TableOffset = Payload.GetPosition();
    Header.TableSize   = static_cast<uint64>(Table.Size());
    Payload.Write(Table.Data(), Header.TableSize);
    Header.TableCRC = CRC32::Generate(&Header, sizeof(Header));
    Header.TableCRC = CRC32::Generate(Table.Data(), Header.TableSize, Header.TableCRC);
    if (!Payload.End(&Header, sizeof(Header)))
    {
        OutError = FString(TEXT("Could not write the point cloud's header and table"));
        return false;
    }

    return true;
}

FJsonValue FPointCloudWriter::GetDetails() const
{
    FJsonValue List = FJsonValue::MakeArray();
    for (const FPointCloudDesc& Cloud : Clouds)
    {
        FJsonValue Attributes = FJsonValue::MakeArray();
        for (const FPointAttributeDesc& Desc : Cloud.Attributes)
        {
            FJsonValue Attribute = FJsonValue::MakeObject();
            Attribute.AddMember(TEXT("Name"), FJsonValue(Desc.Name));
            Attribute.AddMember(TEXT("Type"), FJsonValue(FString(PointCloudAssets::GetTypeName(Desc.Type))));
            Attribute.AddMember(TEXT("Components"), FJsonValue(static_cast<int64>(Desc.Components)));
            Attribute.AddMember(TEXT("Stride"), FJsonValue(static_cast<int64>(Desc.Stride)));
            Attribute.AddMember(TEXT("Source"), FJsonValue(Desc.SourceType));
            if (Desc.bGroup)
            {
                Attribute.AddMember(TEXT("Group"), FJsonValue(true));
            }

            if (Desc.Type == EPointAttributeType::String)
            {
                Attribute.AddMember(TEXT("Strings"), FJsonValue(static_cast<int64>(Desc.Strings.Size())));
            }

            Attributes.Add(::Move(Attribute));
        }

        FJsonValue Entry = FJsonValue::MakeObject();
        Entry.AddMember(TEXT("Name"), FJsonValue(Cloud.Name));
        Entry.AddMember(TEXT("Points"), FJsonValue(Cloud.NumPoints));
        Entry.AddMember(TEXT("BoundsMin"), MakeBounds(Cloud.BoundsMin));
        Entry.AddMember(TEXT("BoundsMax"), MakeBounds(Cloud.BoundsMax));
        Entry.AddMember(TEXT("Attributes"), ::Move(Attributes));
        List.Add(::Move(Entry));
    }

    FJsonValue Details = FJsonValue::MakeObject();
    Details.AddMember(TEXT("Clouds"), ::Move(List));
    return Details;
}

FPointCloudReader::FPointCloudReader() = default;

FPointCloudReader::~FPointCloudReader() = default;

bool FPointCloudReader::OpenAsset(const FString& Filename, FString& OutError)
{
    Clouds.Clear();
    Offsets.Clear();
    Sizes.Clear();
    CRCs.Clear();
    if (!Reader.Open(Filename, OutError))
    {
        return false;
    }

    const FAssetChunkEntry* Data = Reader.FindChunk(AssetChunk::Data);
    if (Reader.GetType() != EAssetType::PointCloud || !Data)
    {
        OutError = FString::Printf(TEXT("'%s' isn't a point cloud asset with a payload"), *Filename);
        return false;
    }

    PayloadSize = Data->Size;
    FPointCloudPayloadHeader Header = {};
    if (PayloadSize < sizeof(Header) || !Reader.ReadChunkRange(AssetChunk::Data, 0, &Header, sizeof(Header), OutError))
    {
        OutError = FString::Printf(TEXT("the point cloud's payload of %llu bytes is too short for its header"), PayloadSize);
        return false;
    }

    if (Header.Magic != PAYLOAD_MAGIC || Header.Version != PAYLOAD_VERSION)
    {
        OutError = FString::Printf(TEXT("the payload isn't a version %u DXPC point cloud"), PAYLOAD_VERSION);
        return false;
    }

    if (Header.TableOffset > PayloadSize || Header.TableSize > PayloadSize - Header.TableOffset || Header.TableSize > static_cast<uint64>(std::numeric_limits<int32>::max()))
    {
        OutError = FString::Printf(TEXT("the point cloud's table of %llu bytes lies past its %llu"), Header.TableSize, PayloadSize);
        return false;
    }

    // The table, checked against the header's CRC before anything in it is trusted
    TArray<uint8> Table;
    Table.Resize(static_cast<int32>(Header.TableSize));
    if (!Reader.ReadChunkRange(AssetChunk::Data, Header.TableOffset, Table.Data(), Header.TableSize, OutError))
    {
        return false;
    }

    FPointCloudPayloadHeader Zeroed = Header;
    Zeroed.TableCRC = 0;
    if (CRC32::Generate(Table.Data(), Header.TableSize, CRC32::Generate(&Zeroed, sizeof(Zeroed))) != Header.TableCRC)
    {
        OutError = FString(TEXT("the point cloud's table doesn't match its CRC"));
        return false;
    }

    uint64 Position = 0;
    for (uint32 CloudIndex = 0; CloudIndex < Header.NumClouds; ++CloudIndex)
    {
        FPointCloudEntry Entry = {};
        FPointCloudDesc  Cloud;
        if (Position + sizeof(Entry) > Header.TableSize)
        {
            OutError = FString::Printf(TEXT("the point cloud's table is cut short at cloud %u of %u"), CloudIndex + 1, Header.NumClouds);
            return false;
        }

        Memory::Memcpy(&Entry, Table.Data() + Position, sizeof(Entry));
        Position += sizeof(Entry);
        if (!FAssetFile::ReadText(Table, Position, Cloud.Name) || Entry.NumPoints < 0 || Entry.NumAttributes > static_cast<uint32>(PointCloudAssets::MaxAttributes))
        {
            OutError = FString::Printf(TEXT("the point cloud's table is cut short or wrong at cloud %u of %u"), CloudIndex + 1, Header.NumClouds);
            return false;
        }

        Cloud.NumPoints = Entry.NumPoints;
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Cloud.BoundsMin[Axis] = Entry.BoundsMin[Axis];
            Cloud.BoundsMax[Axis] = Entry.BoundsMax[Axis];
        }

        TArray<uint64> CloudOffsets;
        TArray<uint64> CloudSizes;
        TArray<uint32> CloudCRCs;
        for (uint32 Index = 0; Index < Entry.NumAttributes; ++Index)
        {
            FPointAttributeEntry Attribute = {};
            FPointAttributeDesc  Desc;
            if (Position + sizeof(Attribute) > Header.TableSize)
            {
                OutError = FString::Printf(TEXT("cloud '%s''s attributes are cut short"), *Cloud.Name);
                return false;
            }

            Memory::Memcpy(&Attribute, Table.Data() + Position, sizeof(Attribute));
            Position += sizeof(Attribute);
            bool bRead = FAssetFile::ReadText(Table, Position, Desc.Name) && FAssetFile::ReadText(Table, Position, Desc.SourceType) && Attribute.NumStrings <= Header.TableSize;
            for (uint32 String = 0; bRead && String < Attribute.NumStrings; ++String)
            {
                bRead = FAssetFile::ReadText(Table, Position, Desc.Strings.Emplace());
            }

            Desc.Type       = static_cast<EPointAttributeType>(Attribute.Type);
            Desc.Components = Attribute.Components;
            Desc.Stride     = static_cast<int32>(Attribute.Stride);
            Desc.bGroup     = (Attribute.Flags & GROUP_FLAG) != 0;
            if (!bRead || Attribute.Type > static_cast<uint8>(EPointAttributeType::String) || Desc.Components < 1 || Desc.Components > MAX_ATTRIBUTE_COMPONENTS || Attribute.Stride < 1 ||
                Attribute.Stride > static_cast<uint32>(std::numeric_limits<int32>::max()) || Attribute.Size != PointCloudAssets::GetValuesSize(Desc, Cloud.NumPoints) ||
                (Attribute.Size > 0 && Attribute.Offset % PointCloudAssets::BufferAlignment != 0) || Attribute.Offset > PayloadSize || Attribute.Size > PayloadSize - Attribute.Offset)
            {
                OutError = FString::Printf(TEXT("cloud '%s''s attribute %u is cut short, of a type or size its points don't take, or lies past the payload"), *Cloud.Name, Index);
                return false;
            }

            Cloud.Attributes.Add(::Move(Desc));
            CloudOffsets.Add(Attribute.Offset);
            CloudSizes.Add(Attribute.Size);
            CloudCRCs.Add(Attribute.CRC);
        }

        Clouds.Add(::Move(Cloud));
        Offsets.Add(::Move(CloudOffsets));
        Sizes.Add(::Move(CloudSizes));
        CRCs.Add(::Move(CloudCRCs));
    }

    return true;
}

bool FPointCloudReader::ReadAttribute(int32 Cloud, int32 Attribute, TArray<uint8>& OutValues, FString& OutError)
{
    OutValues.Clear();
    if (Cloud < 0 || Cloud >= Clouds.Size() || Attribute < 0 || Attribute >= Clouds[Cloud].Attributes.Size())
    {
        OutError = FString::Printf(TEXT("the point cloud has no attribute %d of cloud %d"), Attribute, Cloud);
        return false;
    }

    const FString& Name = Clouds[Cloud].Attributes[Attribute].Name;
    const uint64   Size = Sizes[Cloud][Attribute];
    if (Size > static_cast<uint64>(std::numeric_limits<int32>::max()))
    {
        OutError = FString::Printf(TEXT("attribute '%s' of %llu bytes is more than can be read whole"), *Name, Size);
        return false;
    }

    OutValues.Resize(static_cast<int32>(Size));
    if (!Reader.ReadChunkRange(AssetChunk::Data, Offsets[Cloud][Attribute], OutValues.Data(), Size, OutError))
    {
        return false;
    }

    if (CRC32::Generate(OutValues.Data(), Size) != CRCs[Cloud][Attribute])
    {
        OutError = FString::Printf(TEXT("attribute '%s''s values don't match their CRC"), *Name);
        return false;
    }

    return true;
}
