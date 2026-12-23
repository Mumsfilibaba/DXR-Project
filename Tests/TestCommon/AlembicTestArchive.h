#pragma once

#include <Core/Containers/Array.h>
#include <Core/Containers/String.h>
#include <Core/Memory/Memory.h>
#include <FormatAlembic/Alembic.h>

// Builds Ogawa files and the Alembic archives in them as Alembic's own back end lays them out, damaged ones among them, for the tests of the
// reader and of the importer

static constexpr uint64 DATA_FLAG = 0x8000000000000000ull;

inline void AppendUInt64(TArray<uint8>& Bytes, uint64 Value)
{
    for (int32 Byte = 0; Byte < 8; ++Byte)
    {
        Bytes.Add(static_cast<uint8>(Value >> (Byte * 8)));
    }
}

// An archive's header with its root at RootOffset, as Alembic's Ogawa library writes it, the version big-endian
inline TArray<uint8> MakeHeader(uint64 RootOffset, uint8 FrozenByte = 0xFF, uint16 Version = 1)
{
    TArray<uint8> Bytes = { 'O', 'g', 'a', 'w', 'a', FrozenByte, static_cast<uint8>(Version >> 8), static_cast<uint8>(Version) };
    AppendUInt64(Bytes, RootOffset);
    return Bytes;
}

inline void SetRoot(TArray<uint8>& Bytes, uint64 RootOffset)
{
    Memory::Memcpy(Bytes.Data() + 8, &RootOffset, sizeof(RootOffset));
}

// A data block appended to the archive, returned as the entry a group lists it by
inline uint64 AppendData(TArray<uint8>& Bytes, const TArray<uint8>& Data)
{
    const uint64 Offset = static_cast<uint64>(Bytes.Size());
    AppendUInt64(Bytes, static_cast<uint64>(Data.Size()));
    Bytes.Append(Data);
    return Offset | DATA_FLAG;
}

inline uint64 AppendGroup(TArray<uint8>& Bytes, const TArray<uint64>& Entries)
{
    const uint64 Offset = static_cast<uint64>(Bytes.Size());
    AppendUInt64(Bytes, static_cast<uint64>(Entries.Size()));
    for (uint64 Entry : Entries)
    {
        AppendUInt64(Bytes, Entry);
    }

    return Offset;
}

inline void AppendUInt32(TArray<uint8>& Bytes, uint32 Value)
{
    for (int32 Byte = 0; Byte < 4; ++Byte)
    {
        Bytes.Add(static_cast<uint8>(Value >> (Byte * 8)));
    }
}

inline void AppendDouble(TArray<uint8>& Bytes, double Value)
{
    uint64 Bits = 0;
    Memory::Memcpy(&Bits, &Value, sizeof(Bits));
    AppendUInt64(Bytes, Bits);
}

inline void AppendText(TArray<uint8>& Bytes, const FString& Text)
{
    for (int32 Index = 0; Index < Text.Length(); ++Index)
    {
        Bytes.Add(static_cast<uint8>(Text[Index]));
    }
}

// A value 1, 2 or 4 bytes wide as a size hint of 0, 1 or 2 says; 3, which Alembic doesn't have, writes 4
inline void AppendSized(TArray<uint8>& Bytes, uint32 Value, uint32 SizeHint)
{
    const int32 Width = SizeHint == 0 ? 1 : (SizeHint == 1 ? 2 : 4);
    for (int32 Byte = 0; Byte < Width; ++Byte)
    {
        Bytes.Add(static_cast<uint8>(Value >> (Byte * 8)));
    }
}

// What the writer below lays out: properties and objects with inline metadata, or indexed metadata by index
struct FTestProperty
{
    FString               Name;
    EAlembicPropertyType  Type            = EAlembicPropertyType::Compound;
    uint32                DataType        = static_cast<uint32>(EAlembicDataType::Float32);
    uint8                 Extent          = 1;
    FString               MetaData;
    int32                 IndexedMetaData = -1;
    uint32                NumSamples      = 0;
    uint32                TimeSampling    = 0;
    uint32                SizeHint        = 0;
    bool                  bNoGroup        = false;
    TArray<FTestProperty> Children;

    /** @brief The first and last changed samples, written when not negative */
    int32 FirstChanged = -1;
    int32 LastChanged  = -1;

    /** @brief The data blocks of a scalar or array property's group, keys included */
    TArray<TArray<uint8>> Blocks;
};

struct FTestObject
{
    FString               Name;
    FString               MetaData;
    int32                 IndexedMetaData = -1;
    TArray<FTestProperty> Properties;
    TArray<FTestObject>   Children;

    /** @brief Children named in the headers that have no group */
    TArray<FString> MissingChildren;
};

struct FTestArchive
{
    FString                MetaData;
    TArray<double>         TimesPerCycle;
    TArray<TArray<double>> Times;
    TArray<uint32>         MaxSamples;
    TArray<FString>        IndexedMetaData;
    FTestObject            Top;
    int32                  FileVersion    = 0;
    int32                  LibraryVersion = 10803;
    bool                   bFrozen        = true;
};

inline FTestProperty MakeProperty(const FString& Name, EAlembicPropertyType Type, const FString& MetaData = FString(), uint32 NumSamples = 1, uint32 TimeSampling = 0)
{
    FTestProperty Property;
    Property.Name         = Name;
    Property.Type         = Type;
    Property.MetaData     = MetaData;
    Property.NumSamples   = Type == EAlembicPropertyType::Compound ? 0 : NumSamples;
    Property.TimeSampling = TimeSampling;
    return Property;
}

inline FTestObject MakeObject(const FString& Name, const FString& MetaData = FString(), TArray<FTestObject> Children = {})
{
    FTestObject Object;
    Object.Name     = Name;
    Object.MetaData = MetaData;
    Object.Children = ::Move(Children);
    return Object;
}

inline uint64 WriteCompound(TArray<uint8>& Bytes, const TArray<FTestProperty>& Properties)
{
    TArray<uint64> Entries;
    for (const FTestProperty& Property : Properties)
    {
        if (!Property.bNoGroup)
        {
            TArray<uint64> Blocks;
            for (const TArray<uint8>& Block : Property.Blocks)
            {
                Blocks.Add(AppendData(Bytes, Block));
            }

            Entries.Add(Property.Type == EAlembicPropertyType::Compound ? WriteCompound(Bytes, Property.Children) : AppendGroup(Bytes, Blocks));
        }
    }

    TArray<uint8> Headers;
    for (const FTestProperty& Property : Properties)
    {
        const uint32 Index = Property.IndexedMetaData >= 0 ? static_cast<uint32>(Property.IndexedMetaData) : 0xFF;
        uint32       Info  = static_cast<uint32>(Property.Type) | (Property.SizeHint << 2) | (Index << 20);
        if (Property.Type != EAlembicPropertyType::Compound)
        {
            Info |= (Property.DataType << 4) | (static_cast<uint32>(Property.Extent) << 12) | (Property.TimeSampling != 0 ? 0x100 : 0) | (Property.FirstChanged >= 0 ? 0x200 : 0);
        }

        AppendUInt32(Headers, Info);
        if (Property.Type != EAlembicPropertyType::Compound)
        {
            AppendSized(Headers, Property.NumSamples, Property.SizeHint);
            if (Property.FirstChanged >= 0)
            {
                AppendSized(Headers, static_cast<uint32>(Property.FirstChanged), Property.SizeHint);
                AppendSized(Headers, static_cast<uint32>(Property.LastChanged), Property.SizeHint);
            }

            if (Property.TimeSampling != 0)
            {
                AppendSized(Headers, Property.TimeSampling, Property.SizeHint);
            }
        }

        AppendSized(Headers, static_cast<uint32>(Property.Name.Length()), Property.SizeHint);
        AppendText(Headers, Property.Name);
        if (Index == 0xFF)
        {
            AppendSized(Headers, static_cast<uint32>(Property.MetaData.Length()), Property.SizeHint);
            AppendText(Headers, Property.MetaData);
        }
    }

    Entries.Add(AppendData(Bytes, Headers));
    return AppendGroup(Bytes, Entries);
}

inline void AppendObjectHeader(TArray<uint8>& Headers, const FString& Name, const FString& MetaData, int32 IndexedMetaData)
{
    AppendUInt32(Headers, static_cast<uint32>(Name.Length()));
    AppendText(Headers, Name);
    Headers.Add(IndexedMetaData >= 0 ? static_cast<uint8>(IndexedMetaData) : 0xFF);
    if (IndexedMetaData < 0)
    {
        AppendUInt32(Headers, static_cast<uint32>(MetaData.Length()));
        AppendText(Headers, MetaData);
    }
}

// An object's group, whose hashes are the bytes from HashSeed on
inline uint64 WriteObject(TArray<uint8>& Bytes, const FTestObject& Object, uint8 HashSeed)
{
    TArray<uint64> Entries;
    Entries.Add(WriteCompound(Bytes, Object.Properties));
    for (int32 Index = 0; Index < Object.Children.Size(); ++Index)
    {
        Entries.Add(WriteObject(Bytes, Object.Children[Index], static_cast<uint8>(HashSeed * 3 + Index + 1)));
    }

    TArray<uint8> Headers;
    for (const FTestObject& Child : Object.Children)
    {
        AppendObjectHeader(Headers, Child.Name, Child.MetaData, Child.IndexedMetaData);
    }

    for (const FString& Missing : Object.MissingChildren)
    {
        AppendObjectHeader(Headers, Missing, FString(), -1);
    }

    for (int32 Byte = 0; Byte < 32; ++Byte)
    {
        Headers.Add(static_cast<uint8>(HashSeed + Byte));
    }

    Entries.Add(AppendData(Bytes, Headers));
    return AppendGroup(Bytes, Entries);
}

inline TArray<uint8> WriteArchive(const FTestArchive& Archive)
{
    TArray<uint8> Bytes = MakeHeader(0, Archive.bFrozen ? 0xFF : 0x00);
    TArray<uint8> FileVersion;
    TArray<uint8> LibraryVersion;
    TArray<uint8> MetaData;
    TArray<uint8> Samplings;
    TArray<uint8> Indexed;
    AppendUInt32(FileVersion, static_cast<uint32>(Archive.FileVersion));
    AppendUInt32(LibraryVersion, static_cast<uint32>(Archive.LibraryVersion));
    AppendText(MetaData, Archive.MetaData);
    for (int32 Index = 0; Index < Archive.Times.Size(); ++Index)
    {
        AppendUInt32(Samplings, Archive.MaxSamples[Index]);
        AppendDouble(Samplings, Archive.TimesPerCycle[Index]);
        AppendUInt32(Samplings, static_cast<uint32>(Archive.Times[Index].Size()));
        for (double Time : Archive.Times[Index])
        {
            AppendDouble(Samplings, Time);
        }
    }

    for (const FString& Text : Archive.IndexedMetaData)
    {
        Indexed.Add(static_cast<uint8>(Text.Length()));
        AppendText(Indexed, Text);
    }

    const uint64 FileVersionEntry    = AppendData(Bytes, FileVersion);
    const uint64 LibraryVersionEntry = AppendData(Bytes, LibraryVersion);
    const uint64 TopEntry            = WriteObject(Bytes, Archive.Top, 1);
    const uint64 MetaDataEntry       = AppendData(Bytes, MetaData);
    const uint64 SamplingsEntry      = AppendData(Bytes, Samplings);
    const uint64 IndexedEntry        = AppendData(Bytes, Indexed);
    SetRoot(Bytes, AppendGroup(Bytes, { FileVersionEntry, LibraryVersionEntry, TopEntry, MetaDataEntry, SamplingsEntry, IndexedEntry }));
    return Bytes;
}

// An archive with the default time sampling and one of 1/24 s from 1/24 s
inline FTestArchive MakeArchive(const FString& MetaData, uint32 MaxSamples)
{
    FTestArchive Archive;
    Archive.MetaData      = MetaData;
    Archive.TimesPerCycle = { 1.0, 1.0 / 24.0 };
    Archive.Times         = { { 0.0 }, { 1.0 / 24.0 } };
    Archive.MaxSamples    = { 1, MaxSamples };
    return Archive;
}

// A data block of a sample: a key of KeyByte repeated, then the values
inline TArray<uint8> MakeBlock(uint8 KeyByte, const TArray<uint8>& Values)
{
    TArray<uint8> Block;
    for (int32 Byte = 0; Byte < 16; ++Byte)
    {
        Block.Add(KeyByte);
    }

    Block.Append(Values);
    return Block;
}

template<typename ValueType>
inline TArray<uint8> ToBytes(const TArray<ValueType>& Values)
{
    TArray<uint8> Bytes;
    Bytes.Resize(Values.Size() * static_cast<int32>(sizeof(ValueType)));
    if (!Values.IsEmpty())
    {
        Memory::Memcpy(Bytes.Data(), Values.Data(), static_cast<uint64>(Bytes.Size()));
    }

    return Bytes;
}

inline FTestProperty MakeSampled(const FString& Name, EAlembicPropertyType Type, EAlembicDataType DataType, uint8 Extent, uint32 NumSamples, TArray<TArray<uint8>> Blocks, const FString& MetaData = FString())
{
    FTestProperty Property = MakeProperty(Name, Type, MetaData, NumSamples);
    Property.DataType = static_cast<uint32>(DataType);
    Property.Extent   = Extent;
    Property.Blocks   = ::Move(Blocks);
    return Property;
}

// A PolyMesh object of points, face indices and counts
inline FTestObject MakeMesh(const FString& Name, const TArray<float>& Points, const TArray<int32>& Indices, const TArray<int32>& Counts, uint8 PointExtent = 3)
{
    FTestObject   Object = MakeObject(Name, TEXT("schema=AbcGeom_PolyMesh_v1;schemaBaseType=AbcGeom_GeomBase_v1"));
    FTestProperty Geom   = MakeProperty(TEXT(".geom"), EAlembicPropertyType::Compound, TEXT("schema=AbcGeom_PolyMesh_v1"));
    Geom.Children = { MakeSampled(TEXT("P"), EAlembicPropertyType::Array, EAlembicDataType::Float32, PointExtent, 1, { MakeBlock(5, ToBytes(Points)), {} }),
                      MakeSampled(TEXT(".faceIndices"), EAlembicPropertyType::Array, EAlembicDataType::Int32, 1, 1, { MakeBlock(6, ToBytes(Indices)), {} }),
                      MakeSampled(TEXT(".faceCounts"), EAlembicPropertyType::Array, EAlembicDataType::Int32, 1, 1, { MakeBlock(7, ToBytes(Counts)), {} }) };
    Object.Properties.Add(Geom);
    return Object;
}

// An object marked as an instance of Source
inline FTestObject MakeInstance(const FString& Name, const char* Source)
{
    FTestObject   Object = MakeObject(Name, TEXT("isInstance=1"));
    TArray<uint8> Path;
    for (const char* Character = Source; *Character; ++Character)
    {
        Path.Add(static_cast<uint8>(*Character));
    }

    Path.Add(0);
    Object.Properties.Add(MakeSampled(TEXT(".instanceSource"), EAlembicPropertyType::Scalar, EAlembicDataType::String, 1, 1, { MakeBlock(8, Path) }));
    return Object;
}
