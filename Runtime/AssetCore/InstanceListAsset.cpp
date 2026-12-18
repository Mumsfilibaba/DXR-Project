#include "Core/Containers/StringConversion.h"
#include "Core/Memory/Memory.h"
#include "AssetCore/AssetFile.h"
#include "AssetCore/InstanceListAsset.h"

struct FInstanceListPayloadHeader
{
    uint32 Magic;
    uint32 Version;
    uint32 NumPrototypes;
    uint32 NumInstances;
};

struct FInstanceListPayloadPrototype
{
    FGuid  Guid;
    uint32 PathSize;
};

static_assert(sizeof(FInstanceListPayloadHeader) == 16, "FInstanceListPayloadHeader is stored in files and must keep its layout");
static_assert(sizeof(FInstanceListPayloadPrototype) == 20, "FInstanceListPayloadPrototype is stored in files and must keep its layout");

static constexpr uint32 InstanceListPayloadMagic   = MakeAssetChunkId("DXIL");
static constexpr uint32 InstanceListPayloadVersion = 1;
static constexpr uint64 MaxPayloadBytes            = 0x7FFFFFFF;

// Each instance's prototype index, position, rotation and scale, in that order
static constexpr uint64 InstanceBytes = sizeof(int32) + sizeof(float) * (3 + 4 + 3);

static void AppendBytes(TArray<uint8>& Bytes, const void* Source, uint64 Size)
{
    const int32 Offset = Bytes.Size();
    Bytes.AppendUninitialized(static_cast<int32>(Size));
    Memory::Memcpy(Bytes.Data() + Offset, Source, Size);
}

bool InstanceListAssets::Write(const FInstanceListAssetData& List, TArray<uint8>& OutPayload, FString& OutError)
{
    const int32 NumInstances = List.ProtoIndices.Size();
    if (List.Positions.Size() != NumInstances || List.Orientations.Size() != NumInstances || List.Scales.Size() != NumInstances)
    {
        OutError = FString(TEXT("the instances' prototypes, positions, rotations and scales differ in number"));
        return false;
    }

    for (int32 Index : List.ProtoIndices)
    {
        if (Index < 0 || Index >= List.Prototypes.Size())
        {
            OutError = FString::Printf(TEXT("an instance places prototype %d of %d"), Index, List.Prototypes.Size());
            return false;
        }
    }

    TArray<uint8> Prototypes;
    for (const FAssetRef& Prototype : List.Prototypes)
    {
        const TStringConversion<ANSICHAR, CHAR_T> Path = StringCast<ANSICHAR>(Prototype.GetPath());
        FInstanceListPayloadPrototype Entry;
        Entry.Guid     = Prototype.GetGuid();
        Entry.PathSize = static_cast<uint32>(Path.Length());
        AppendBytes(Prototypes, &Entry, sizeof(Entry));
        AppendBytes(Prototypes, Path.Get(), static_cast<uint64>(Path.Length()));
    }

    const uint64 Size = sizeof(FInstanceListPayloadHeader) + static_cast<uint64>(Prototypes.Size()) + InstanceBytes * static_cast<uint64>(NumInstances);
    if (Size > MaxPayloadBytes)
    {
        OutError = FString::Printf(TEXT("its %d instances take more than an asset holds"), NumInstances);
        return false;
    }

    FInstanceListPayloadHeader Header;
    Header.Magic         = InstanceListPayloadMagic;
    Header.Version       = InstanceListPayloadVersion;
    Header.NumPrototypes = static_cast<uint32>(List.Prototypes.Size());
    Header.NumInstances  = static_cast<uint32>(NumInstances);

    OutPayload.Clear();
    OutPayload.Reserve(static_cast<int32>(Size));
    AppendBytes(OutPayload, &Header, sizeof(Header));
    OutPayload.Append(Prototypes);
    AppendBytes(OutPayload, List.ProtoIndices.Data(), sizeof(int32) * static_cast<uint64>(NumInstances));
    AppendBytes(OutPayload, List.Positions.Data(), sizeof(FVector3) * static_cast<uint64>(NumInstances));
    AppendBytes(OutPayload, List.Orientations.Data(), sizeof(FVector4) * static_cast<uint64>(NumInstances));
    AppendBytes(OutPayload, List.Scales.Data(), sizeof(FVector3) * static_cast<uint64>(NumInstances));
    return true;
}

bool InstanceListAssets::Read(const TArray<uint8>& Payload, FInstanceListAssetData& OutList, FString& OutError)
{
    OutList = FInstanceListAssetData();
    FInstanceListPayloadHeader Header;
    if (static_cast<uint64>(Payload.Size()) < sizeof(Header))
    {
        OutError = FString(TEXT("the instance list is shorter than its header"));
        return false;
    }

    Memory::Memcpy(&Header, Payload.Data(), sizeof(Header));
    if (Header.Magic != InstanceListPayloadMagic || Header.Version != InstanceListPayloadVersion)
    {
        OutError = FString::Printf(TEXT("the instance list has version %u, and this engine reads %u"), Header.Version, InstanceListPayloadVersion);
        return false;
    }

    uint64 Offset = sizeof(Header);
    const uint64 Size = static_cast<uint64>(Payload.Size());
    for (uint32 Index = 0; Index < Header.NumPrototypes; ++Index)
    {
        FInstanceListPayloadPrototype Entry;
        if (Size - Offset < sizeof(Entry))
        {
            OutError = FString::Printf(TEXT("prototype %u lies past the end of the instance list"), Index);
            return false;
        }

        Memory::Memcpy(&Entry, Payload.Data() + Offset, sizeof(Entry));
        Offset += sizeof(Entry);
        if (Size - Offset < Entry.PathSize)
        {
            OutError = FString::Printf(TEXT("prototype %u lies past the end of the instance list"), Index);
            return false;
        }

        const FString Path = StringCast<CHAR_T>(reinterpret_cast<const ANSICHAR*>(Payload.Data() + Offset), static_cast<int32>(Entry.PathSize)).ToString();
        Offset += Entry.PathSize;
        OutList.Prototypes.Add(Entry.Guid.IsValid() ? FAssetRef(Entry.Guid, Path) : FAssetRef());
    }

    const uint64 NumInstances = Header.NumInstances;
    if ((Size - Offset) / InstanceBytes < NumInstances || Size - Offset != InstanceBytes * NumInstances)
    {
        OutError = FString::Printf(TEXT("the instance list holds %llu bytes for %llu instances"), Size - Offset, NumInstances);
        return false;
    }

    const int32 Count = static_cast<int32>(NumInstances);
    OutList.ProtoIndices.Resize(Count);
    OutList.Positions.Resize(Count);
    OutList.Orientations.Resize(Count);
    OutList.Scales.Resize(Count);
    Memory::Memcpy(OutList.ProtoIndices.Data(), Payload.Data() + Offset, sizeof(int32) * NumInstances);
    Offset += sizeof(int32) * NumInstances;
    Memory::Memcpy(OutList.Positions.Data(), Payload.Data() + Offset, sizeof(FVector3) * NumInstances);
    Offset += sizeof(FVector3) * NumInstances;
    Memory::Memcpy(OutList.Orientations.Data(), Payload.Data() + Offset, sizeof(FVector4) * NumInstances);
    Offset += sizeof(FVector4) * NumInstances;
    Memory::Memcpy(OutList.Scales.Data(), Payload.Data() + Offset, sizeof(FVector3) * NumInstances);

    for (int32 Index : OutList.ProtoIndices)
    {
        if (Index < 0 || Index >= OutList.Prototypes.Size())
        {
            OutError = FString::Printf(TEXT("an instance places prototype %d of %d"), Index, OutList.Prototypes.Size());
            return false;
        }
    }

    return true;
}

TArray<FGuid> InstanceListAssets::GetDependencies(const FInstanceListAssetData& List)
{
    TArray<FGuid> Dependencies;
    for (const FAssetRef& Prototype : List.Prototypes)
    {
        if (Prototype.IsSet())
        {
            Dependencies.AddUnique(Prototype.GetGuid());
        }
    }

    return Dependencies;
}
