#include "Core/Containers/Pair.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "SourceFormats/Alembic.h"
#include "SourceFormats/BinaryReader.h"

#include <cmath>
#include <cstdlib>

// Alembic over Ogawa, as its Ogawa back end lays an archive out. The root group holds the file format version (an int32, 0), the version
// of the Alembic library that wrote it (an int32 such as 10803), the top object's group, the archive's metadata, its time samplings and
// its indexed metadata, in that order. An object's group holds its top compound property's group, a group for each child object and a
// data block of the children's headers ending in two 16-byte hashes. A compound property's group holds a group for each property and a
// data block of their headers. Metadata strings of up to 255 bytes are written once, in the indexed metadata, and headers point at them

static constexpr int32  RootChildren         = 6;
static constexpr int32  FileFormatVersion    = 0;
static constexpr int32  OldestLibraryVersion = 9999;
static constexpr uint64 MaxIndexedMetaData   = 65536;
static constexpr uint8  InlineMetaData       = 0xFF;
static constexpr uint64 HashSize             = 16;

// A property header starts with 32 bits of these fields, then the sample counts, the time sampling, the name and inline metadata, each
// as wide as the size hint says
static constexpr uint32 PropertyKindMask       = 0x3;
static constexpr uint32 SizeHintShift          = 2;
static constexpr uint32 DataTypeShift          = 4;
static constexpr uint32 HasTimeSamplingFlag    = 0x100;
static constexpr uint32 HasChangedSamplesFlag  = 0x200;
static constexpr uint32 HomogeneousFlag        = 0x400;
static constexpr uint32 ConstantFlag           = 0x800;
static constexpr uint32 ExtentShift            = 12;
static constexpr uint32 MetaDataShift          = 20;

static FString ToString(const uint8* Bytes, uint64 Count)
{
    FString Result;
    if (Count == 0)
    {
        return Result;
    }

    if constexpr (sizeof(CHAR_T) == 1)
    {
        Result.Resize(static_cast<int32>(Count));
        Memory::Memcpy(Result.Data(), Bytes, Count);
    }
    else
    {
        Result = StringCast<CHAR_T>(reinterpret_cast<const ANSICHAR*>(Bytes), static_cast<int32>(Count)).ToString();
    }

    return Result;
}

// The first of Character in Text from Start on, or the text's length when there's none
static int32 FindFrom(const FString& Text, CHAR_T Character, int32 Start)
{
    for (int32 Index = Start; Index < Text.Length(); ++Index)
    {
        if (Text[Index] == Character)
        {
            return Index;
        }
    }

    return Text.Length();
}

FAlembicMetaData FAlembicMetaData::Parse(const uint8* Bytes, uint64 Size)
{
    FAlembicMetaData Result;
    const FString    Text   = ToString(Bytes, Size);
    const int32      Length = Text.Length();
    for (int32 Start = 0;;)
    {
        const int32 PairEnd = FindFrom(Text, ';', Start);
        const int32 Assign  = FindFrom(Text, '=', Start);

        // The next '=' must lie in this pair: a pair without one ends the string, though a last pair without one is just ignored
        if (Assign > PairEnd)
        {
            break;
        }

        if (Assign < Length)
        {
            const FString Key = Text.SubString(Start, Assign - Start);
            if (!Result.Find(Key))
            {
                Result.Keys.Add(Key);
                Result.Values.Add(Text.SubString(Assign + 1, PairEnd - Assign - 1));
            }
        }

        if (PairEnd == Length)
        {
            break;
        }

        Start = PairEnd + 1;
    }

    return Result;
}

const FString* FAlembicMetaData::Find(const FString& Key) const
{
    for (int32 Index = 0; Index < Keys.Size(); ++Index)
    {
        if (Keys[Index] == Key)
        {
            return &Values[Index];
        }
    }

    return nullptr;
}

FString FAlembicMetaData::Get(const FString& Key) const
{
    const FString* Value = Find(Key);
    return Value ? *Value : FString();
}

void FAlembicMetaData::Set(const FString& Key, const FString& Value)
{
    for (int32 Index = 0; Index < Keys.Size(); ++Index)
    {
        if (Keys[Index] == Key)
        {
            Values[Index] = Value;
            return;
        }
    }

    Keys.Add(Key);
    Values.Add(Value);
}

void FAlembicMetaData::AddMissing(const FAlembicMetaData& Other)
{
    for (int32 Index = 0; Index < Other.Num(); ++Index)
    {
        if (!Find(Other.Keys[Index]))
        {
            Keys.Add(Other.Keys[Index]);
            Values.Add(Other.Values[Index]);
        }
    }
}

FAlembicTimeSampling::FAlembicTimeSampling()
{
    Times.Add(0.0);
}

bool FAlembicTimeSampling::Set(double InTimePerCycle, TArray<double>&& InTimes, FString& OutError)
{
    if (InTimes.IsEmpty())
    {
        OutError = FString(TEXT("a time sampling has no times"));
        return false;
    }

    // Checked for a number before any comparison, as fast floating point compares NaN equal to anything
    if (!std::isfinite(InTimePerCycle))
    {
        OutError = FString(TEXT("a time sampling's time per cycle isn't a number"));
        return false;
    }

    EAlembicTimeSamplingType NewType = EAlembicTimeSamplingType::Acyclic;
    if (InTimePerCycle != AcyclicTimePerCycle)
    {
        if (InTimePerCycle <= 0.0 || InTimePerCycle >= AcyclicTimePerCycle)
        {
            OutError = FString::Printf(TEXT("a time sampling has a time per cycle of %g, which isn't positive"), InTimePerCycle);
            return false;
        }

        NewType = InTimes.Size() == 1 ? EAlembicTimeSamplingType::Uniform : EAlembicTimeSamplingType::Cyclic;
    }

    for (int32 Index = 0; Index < InTimes.Size(); ++Index)
    {
        if (!std::isfinite(InTimes[Index]) || (Index > 0 && !(InTimes[Index - 1] < InTimes[Index])))
        {
            OutError = FString::Printf(TEXT("a time sampling's time %d, %g, isn't a number after the one before it"), Index, InTimes[Index]);
            return false;
        }
    }

    if (NewType == EAlembicTimeSamplingType::Cyclic && InTimes.Last() - InTimes[0] > InTimePerCycle)
    {
        OutError = FString::Printf(TEXT("a cyclic time sampling's times span %g, more than its cycle of %g"), InTimes.Last() - InTimes[0], InTimePerCycle);
        return false;
    }

    Type         = NewType;
    TimePerCycle = InTimePerCycle;
    Times        = ::Move(InTimes);
    return true;
}

double FAlembicTimeSampling::GetSampleTime(uint32 Index) const
{
    switch (Type)
    {
        case EAlembicTimeSamplingType::Uniform:
        {
            return Times[0] + TimePerCycle * static_cast<double>(Index);
        }

        case EAlembicTimeSamplingType::Cyclic:
        {
            const uint32 PerCycle = static_cast<uint32>(Times.Size());
            return Times[static_cast<int32>(Index % PerCycle)] + TimePerCycle * static_cast<double>(Index / PerCycle);
        }

        default:
        {
            return Times[static_cast<int32>(Math::Min<uint32>(Index, static_cast<uint32>(Times.Size() - 1)))];
        }
    }
}

FAlembicSampleTime FAlembicTimeSampling::GetFloorSample(double Time, uint32 NumSamples) const
{
    if (Type == EAlembicTimeSamplingType::Acyclic)
    {
        NumSamples = Math::Min<uint32>(NumSamples, static_cast<uint32>(Times.Size()));
    }

    if (NumSamples == 0)
    {
        return FAlembicSampleTime();
    }

    const double FirstTime = GetSampleTime(0);
    if (std::isnan(Time) || Time <= FirstTime)
    {
        return { 0, FirstTime };
    }

    const uint32 Last     = NumSamples - 1;
    const double LastTime = GetSampleTime(Last);
    if (Time >= LastTime)
    {
        return { Last, LastTime };
    }

    // Time lies strictly between the first and last samples, so there are at least two
    if (Type == EAlembicTimeSamplingType::Acyclic)
    {
        uint32 Low  = 0;
        uint32 High = Last;
        while (High - Low > 1)
        {
            const uint32 Middle = Low + (High - Low) / 2;
            if (Times[static_cast<int32>(Middle)] <= Time)
            {
                Low = Middle;
            }
            else
            {
                High = Middle;
            }
        }

        // A sample a hair after Time counts as Time's, unless one falls on it exactly
        const double LowTime  = Times[static_cast<int32>(Low)];
        const double HighTime = Times[static_cast<int32>(High)];
        if (LowTime != Time && HighTime - Time <= TimeTolerance)
        {
            return { High, HighTime };
        }

        return { Low, LowTime };
    }

    if (Type == EAlembicTimeSamplingType::Uniform)
    {
        const double Steps     = std::floor((Time - FirstTime) / TimePerCycle);
        uint32       Index     = Steps >= static_cast<double>(Last) ? Last : static_cast<uint32>(Steps);
        double       IndexTime = FirstTime + TimePerCycle * static_cast<double>(Index);
        if (Index > 0 && IndexTime - Time > TimeTolerance)
        {
            --Index;
            IndexTime = FirstTime + TimePerCycle * static_cast<double>(Index);
        }
        else if (Index < Last && std::fabs(FirstTime + TimePerCycle * static_cast<double>(Index + 1) - Time) <= TimeTolerance)
        {
            ++Index;
            IndexTime = FirstTime + TimePerCycle * static_cast<double>(Index);
        }

        return { Index, IndexTime };
    }

    // Cyclic: find the cycle, rounding up a time a hair before the next cycle starts, then the stored time in it
    const uint32 PerCycle = static_cast<uint32>(Times.Size());
    const double Cycles   = (Time - FirstTime) / TimePerCycle;
    double       Cycle    = std::floor(Cycles);
    if (std::fabs(Cycles - Cycle - 1.0) <= TimeTolerance)
    {
        Cycle += 1.0;
    }

    const double CycleStart = Cycle * TimePerCycle;
    const double InCycle    = Time - CycleStart;
    uint32       Slot       = 0;
    while (Slot + 1 < PerCycle && Times[static_cast<int32>(Slot)] < InCycle)
    {
        ++Slot;
    }

    double SlotTime = CycleStart + Times[static_cast<int32>(Slot)];
    if (Slot > 0 && SlotTime - Time > TimeTolerance)
    {
        --Slot;
        SlotTime = CycleStart + Times[static_cast<int32>(Slot)];
    }

    const uint64 Index = static_cast<uint64>(Cycle) * PerCycle + Slot;
    if (Index > Last)
    {
        return { Last, LastTime };
    }

    return { static_cast<uint32>(Index), SlotTime };
}

FAlembicSampleTime FAlembicTimeSampling::GetCeilSample(double Time, uint32 NumSamples) const
{
    if (Type == EAlembicTimeSamplingType::Acyclic)
    {
        NumSamples = Math::Min<uint32>(NumSamples, static_cast<uint32>(Times.Size()));
    }

    if (NumSamples == 0)
    {
        return FAlembicSampleTime();
    }

    const double FirstTime = GetSampleTime(0);
    if (std::isnan(Time) || Time <= FirstTime)
    {
        return { 0, FirstTime };
    }

    const uint32 Last     = NumSamples - 1;
    const double LastTime = GetSampleTime(Last);
    if (Time >= LastTime)
    {
        return { Last, LastTime };
    }

    const FAlembicSampleTime Floor = GetFloorSample(Time, NumSamples);
    if (Floor.Index == Last || std::fabs(Time - Floor.Time) <= TimeTolerance)
    {
        return Floor;
    }

    return { Floor.Index + 1, GetSampleTime(Floor.Index + 1) };
}

FAlembicSampleTime FAlembicTimeSampling::GetNearSample(double Time, uint32 NumSamples) const
{
    if (Type == EAlembicTimeSamplingType::Acyclic)
    {
        NumSamples = Math::Min<uint32>(NumSamples, static_cast<uint32>(Times.Size()));
    }

    if (NumSamples == 0)
    {
        return FAlembicSampleTime();
    }

    const FAlembicSampleTime Floor = GetFloorSample(Time, NumSamples);
    if (Floor.Index == NumSamples - 1 || std::isnan(Time))
    {
        return Floor;
    }

    const FAlembicSampleTime Next = { Floor.Index + 1, GetSampleTime(Floor.Index + 1) };
    return std::fabs(Time - Floor.Time) <= std::fabs(Next.Time - Time) ? Floor : Next;
}

bool FAlembicTimeSampling::operator==(const FAlembicTimeSampling& Other) const
{
    if (Type != Other.Type || std::fabs(TimePerCycle - Other.TimePerCycle) > CycleTolerance || Times.Size() != Other.Times.Size())
    {
        return false;
    }

    for (int32 Index = 0; Index < Times.Size(); ++Index)
    {
        if (Times[Index] != Other.Times[Index])
        {
            return false;
        }
    }

    return true;
}

uint32 FAlembicArchive::GetStoredSample(const FAlembicProperty& Property, uint32 Sample)
{
    // Samples before the first change repeat sample 0, and samples from the last change on repeat it
    if (Sample < Property.FirstChangedIndex || (Property.FirstChangedIndex == 0 && Property.LastChangedIndex == 0))
    {
        return 0;
    }

    if (Sample >= Property.LastChangedIndex)
    {
        return Property.LastChangedIndex - Property.FirstChangedIndex + 1;
    }

    return Sample - Property.FirstChangedIndex + 1;
}

uint32 FAlembicArchive::GetNumStoredSamples(const FAlembicProperty& Property)
{
    if (Property.NumSamples == 0)
    {
        return 0;
    }

    if (Property.LastChangedIndex < Property.FirstChangedIndex || (Property.FirstChangedIndex == 0 && Property.LastChangedIndex == 0))
    {
        return 1;
    }

    return Property.LastChangedIndex - Property.FirstChangedIndex + 2;
}

FAlembicArchive::FAlembicArchive() = default;

FAlembicArchive::~FAlembicArchive() = default;

bool FAlembicArchive::Open(const FString& Filename, FString& OutError)
{
    TArray<FString> Filenames;
    Filenames.Add(Filename);
    return Open(Filenames, OutError);
}

bool FAlembicArchive::Open(const TArray<FString>& Filenames, FString& OutError)
{
    Layers.Clear();
    Objects.Clear();
    Properties.Clear();
    TimeSamplings.Clear();
    MaxSamples.Clear();
    MetaData       = FAlembicMetaData();
    LibraryVersion = 0;
    VisitedGroups.Clear();
    Warnings.Clear();

    if (Filenames.IsEmpty())
    {
        OutError = FString(TEXT("no files were given"));
        return false;
    }

    for (int32 Index = 0; Index < Filenames.Size(); ++Index)
    {
        FAlembicLayer& Layer = Layers.Emplace();
        Layer.Filename = Filenames[Index];

        FString Error;
        if (!ReadLayer(Layer, Error))
        {
            OutError = Filenames.Size() == 1 ? Error : FString::Printf(TEXT("layer %d, '%s': %s"), Index, *Filenames[Index], *Error);
            return false;
        }
    }

    MergeLayers();
    return ReadObjects(OutError);
}

bool FAlembicArchive::ReadLayer(FAlembicLayer& Layer, FString& OutError)
{
    Layer.Archive = MakeUniquePtr<FOgawaArchive>();
    const FOgawaArchive& Archive = *Layer.Archive;
    if (!Layer.Archive->Open(Layer.Filename, OutError))
    {
        return false;
    }

    if (!Archive.IsFrozen())
    {
        OutError = FString(TEXT("its writer didn't finish it, so its root group can't be trusted, and Alembic refuses it"));
        return false;
    }

    TArray<FOgawaChild> Root;
    if (!Archive.ReadGroup(Archive.GetRoot(), Root, OutError))
    {
        return false;
    }

    static constexpr bool RootData[RootChildren] = { true, true, false, true, true, true };
    bool bAlembic = Root.Size() >= RootChildren;
    for (int32 Index = 0; bAlembic && Index < RootChildren; ++Index)
    {
        bAlembic = Root[Index].bData == RootData[Index];
    }

    if (!bAlembic)
    {
        OutError = FString(TEXT("it's an Ogawa archive but not an Alembic one: its root group doesn't hold Alembic's versions, top object, metadata and time samplings"));
        return false;
    }

    TArray<uint8> Bytes;
    if (!Archive.ReadData(Root[0], Bytes, OutError))
    {
        return false;
    }

    if (Bytes.Size() != sizeof(int32))
    {
        OutError = FString::Printf(TEXT("its format version is %d bytes, not 4"), Bytes.Size());
        return false;
    }

    Memory::Memcpy(&Layer.FileVersion, Bytes.Data(), sizeof(int32));
    if (Layer.FileVersion != FileFormatVersion)
    {
        OutError = FString::Printf(TEXT("it's Alembic file format version %d, where only version %d exists"), Layer.FileVersion, FileFormatVersion);
        return false;
    }

    if (!Archive.ReadData(Root[1], Bytes, OutError))
    {
        return false;
    }

    if (Bytes.Size() == sizeof(int32))
    {
        Memory::Memcpy(&Layer.LibraryVersion, Bytes.Data(), sizeof(int32));
    }

    if (Layer.LibraryVersion < OldestLibraryVersion)
    {
        OutError = FString::Printf(TEXT("its Alembic library version is %d, older than any Alembic library"), Layer.LibraryVersion);
        return false;
    }

    if (!Archive.ReadData(Root[3], Bytes, OutError))
    {
        return false;
    }

    Layer.MetaData = FAlembicMetaData::Parse(Bytes.Data(), static_cast<uint64>(Bytes.Size()));

    // Each time sampling is the most samples any property has on it, its time per cycle, the number of stored times and the times
    if (!Archive.ReadData(Root[4], Bytes, OutError))
    {
        return false;
    }

    FBinaryReader Reader(Bytes.Data(), static_cast<uint64>(Bytes.Size()));
    while (!Reader.IsAtEnd())
    {
        const uint32 Max          = Reader.ReadUInt32();
        const double TimePerCycle = Reader.ReadDouble();
        const uint32 Count        = Reader.ReadUInt32();
        if (Reader.HasError() || Count == 0 || Count > Reader.GetRemaining() / sizeof(double))
        {
            OutError = FString::Printf(TEXT("its time sampling %d is cut short"), Layer.TimeSamplings.Size());
            return false;
        }

        TArray<double> Times;
        Times.Resize(static_cast<int32>(Count));
        Reader.ReadBytes(Times.Data(), Count * sizeof(double));

        FString Error;
        if (!Layer.TimeSamplings.Emplace().Set(TimePerCycle, ::Move(Times), Error))
        {
            OutError = FString::Printf(TEXT("its time sampling %d is invalid: %s"), Layer.TimeSamplings.Size() - 1, *Error);
            return false;
        }

        Layer.MaxSamples.Add(Max);
    }

    // The indexed metadata: index 0 is empty, and the rest are each a byte of size and the string
    if (!Archive.ReadData(Root[5], Bytes, OutError))
    {
        return false;
    }

    if (static_cast<uint64>(Bytes.Size()) > MaxIndexedMetaData)
    {
        OutError = FString::Printf(TEXT("its indexed metadata is %d bytes, more than 255 strings of 255 bytes can be"), Bytes.Size());
        return false;
    }

    Layer.IndexedMetaData.Emplace();
    Reader = FBinaryReader(Bytes.Data(), static_cast<uint64>(Bytes.Size()));
    while (!Reader.IsAtEnd())
    {
        const uint8  Size = Reader.ReadUInt8();
        const uint8* Text = Size > 0 ? Reader.ReadView(Size) : nullptr;
        if (Reader.HasError())
        {
            OutError = FString::Printf(TEXT("its indexed metadata %d is cut short"), Layer.IndexedMetaData.Size());
            return false;
        }

        Layer.IndexedMetaData.Add(FAlembicMetaData::Parse(Text, Size));
    }

    Layer.Top = Root[2];
    return true;
}

void FAlembicArchive::MergeLayers()
{
    if (Layers.Size() == 1)
    {
        FAlembicLayer& Layer = Layers[0];
        TimeSamplings  = Layer.TimeSamplings;
        MaxSamples     = Layer.MaxSamples;
        MetaData       = Layer.MetaData;
        LibraryVersion = Layer.LibraryVersion;
        for (int32 Index = 0; Index < Layer.TimeSamplings.Size(); ++Index)
        {
            Layer.ArchiveTimeSamplings.Add(Index);
        }

        return;
    }

    // Weakest layer first, as Alembic merges them: equal time samplings are shared with the most samples of any layer's, and a key in
    // several layers' metadata has their values joined
    for (int32 LayerIndex = Layers.Size() - 1; LayerIndex >= 0; --LayerIndex)
    {
        FAlembicLayer& Layer = Layers[LayerIndex];
        for (int32 Index = 0; Index < Layer.TimeSamplings.Size(); ++Index)
        {
            int32 Shared = 0;
            while (Shared < TimeSamplings.Size() && !(TimeSamplings[Shared] == Layer.TimeSamplings[Index]))
            {
                ++Shared;
            }

            if (Shared == TimeSamplings.Size())
            {
                TimeSamplings.Add(Layer.TimeSamplings[Index]);
                MaxSamples.Add(Layer.MaxSamples[Index]);
            }
            else
            {
                MaxSamples[Shared] = Math::Max(MaxSamples[Shared], Layer.MaxSamples[Index]);
            }

            Layer.ArchiveTimeSamplings.Add(Shared);
        }

        for (int32 Index = 0; Index < Layer.MetaData.Num(); ++Index)
        {
            const FString Joined = MetaData.Get(Layer.MetaData.GetKey(Index));
            MetaData.Set(Layer.MetaData.GetKey(Index), Joined.IsEmpty() ? Layer.MetaData.GetValue(Index) : Joined + TEXT(" , ") + Layer.MetaData.GetValue(Index));
        }

        LibraryVersion = Math::Max(LibraryVersion, Layer.LibraryVersion);
    }
}

bool FAlembicArchive::Visit(const FAlembicSource& Source, FString& OutError)
{
    if (Source.Group.Offset == 0)
    {
        return true;
    }

    TSet<uint64>& Visited = VisitedGroups[Source.Layer];
    if (Visited.Contains(Source.Group.Offset))
    {
        OutError = FString::Printf(TEXT("the group at offset %llu is reached twice, as only a damaged archive's can be"), Source.Group.Offset);
        return false;
    }

    Visited.Add(Source.Group.Offset);
    return true;
}

bool FAlembicArchive::ReadObjectHeaders(const FAlembicSource& Source, TArray<FOgawaChild>& OutGroups, TArray<FAlembicObject>& OutHeaders, FAlembicObject& InOutObject, FString& OutError)
{
    OutHeaders.Clear();
    const FAlembicLayer& Layer = Layers[Source.Layer];
    if (!Layer.Archive->ReadGroup(Source.Group, OutGroups, OutError))
    {
        return false;
    }

    if (OutGroups.IsEmpty() || !OutGroups.Last().bData)
    {
        return true;
    }

    TArray<uint8> Bytes;
    if (!Layer.Archive->ReadData(OutGroups.Last(), Bytes, OutError))
    {
        return false;
    }

    // The block ends in the hashes of the object's properties and of its children
    const uint64 Size = static_cast<uint64>(Bytes.Size());
    if (Size >= 2 * HashSize)
    {
        InOutObject.bHashes = true;
        Memory::Memcpy(InOutObject.PropertiesHash, Bytes.Data() + Size - 2 * HashSize, HashSize);
        Memory::Memcpy(InOutObject.ChildrenHash, Bytes.Data() + Size - HashSize, HashSize);
    }

    if (Size <= 2 * HashSize)
    {
        return true;
    }

    FBinaryReader Reader(Bytes.Data(), Size - 2 * HashSize);
    while (!Reader.IsAtEnd())
    {
        const uint32 NameSize = Reader.ReadUInt32();
        const uint8* Name     = NameSize > 0 ? Reader.ReadView(NameSize) : nullptr;
        const uint8  Index    = Reader.ReadUInt8();
        if (Reader.HasError() || NameSize == 0)
        {
            OutError = FString::Printf(TEXT("the object headers at offset %llu are cut short or name an object without a name"), OutGroups.Last().Offset);
            return false;
        }

        FAlembicObject& Header = OutHeaders.Emplace();
        Header.Name = ToString(Name, NameSize);
        if (Index == InlineMetaData)
        {
            const uint32 TextSize = Reader.ReadUInt32();
            const uint8* Text     = TextSize > 0 ? Reader.ReadView(TextSize) : nullptr;
            if (Reader.HasError())
            {
                OutError = FString::Printf(TEXT("object '%s''s metadata is cut short"), *Header.Name);
                return false;
            }

            Header.MetaData = FAlembicMetaData::Parse(Text, TextSize);
        }
        else if (Index < Layer.IndexedMetaData.Size())
        {
            Header.MetaData = Layer.IndexedMetaData[Index];
        }
        else
        {
            OutError = FString::Printf(TEXT("object '%s' uses indexed metadata %u of %d"), *Header.Name, static_cast<uint32>(Index), Layer.IndexedMetaData.Size());
            return false;
        }

        // Child object N's group is the object group's child N + 1, after the properties' group
        const int32 Group = OutHeaders.Size();
        if (Group >= OutGroups.Size() - 1 || OutGroups[Group].bData)
        {
            OutError = FString::Printf(TEXT("object '%s' has no group of its own"), *Header.Name);
            return false;
        }
    }

    return true;
}

bool FAlembicArchive::ReadPropertyHeaders(const FAlembicSource& Source, TArray<FOgawaChild>& OutGroups, TArray<FAlembicProperty>& OutHeaders, FString& OutError)
{
    OutHeaders.Clear();
    const FAlembicLayer& Layer = Layers[Source.Layer];
    if (!Layer.Archive->ReadGroup(Source.Group, OutGroups, OutError))
    {
        return false;
    }

    if (OutGroups.IsEmpty() || !OutGroups.Last().bData)
    {
        return true;
    }

    TArray<uint8> Bytes;
    if (!Layer.Archive->ReadData(OutGroups.Last(), Bytes, OutError))
    {
        return false;
    }

    FBinaryReader Reader(Bytes.Data(), static_cast<uint64>(Bytes.Size()));
    while (!Reader.IsAtEnd())
    {
        const uint32 Info     = Reader.ReadUInt32();
        const uint32 Kind     = Info & PropertyKindMask;
        const uint32 SizeHint = (Info >> SizeHintShift) & 0x3;
        if (SizeHint == 3)
        {
            OutError = FString::Printf(TEXT("property %d of the compound at offset %llu has a size hint of 3, which Alembic doesn't have"), OutHeaders.Size(), Source.Group.Offset);
            return false;
        }

        // Sizes after the first 32 bits are 1, 2 or 4 bytes, as the size hint says
        const auto ReadSized = [&Reader, SizeHint]() -> uint32
        {
            switch (SizeHint)
            {
                case 0:  return Reader.ReadUInt8();
                case 1:  return Reader.ReadUInt16();
                case 2:  return Reader.ReadUInt32();
                default: Reader.Fail(); return 0;
            }
        };

        FAlembicProperty& Header = OutHeaders.Emplace();
        Header.Type        = Kind == 0 ? EAlembicPropertyType::Compound : (Kind == 1 ? EAlembicPropertyType::Scalar : EAlembicPropertyType::Array);
        Header.bScalarLike = (Kind & 1) != 0;
        if (Kind != 0)
        {
            const uint32 DataType = (Info >> DataTypeShift) & 0xF;
            if (DataType > static_cast<uint32>(EAlembicDataType::WideString))
            {
                OutError = FString::Printf(TEXT("property %d of the compound at offset %llu has data type %u, which Alembic doesn't have"), OutHeaders.Size() - 1, Source.Group.Offset, DataType);
                return false;
            }

            Header.DataType     = static_cast<EAlembicDataType>(DataType);
            Header.Extent       = static_cast<uint8>((Info >> ExtentShift) & 0xFF);
            Header.bHomogeneous = (Info & HomogeneousFlag) != 0;
            Header.NumSamples   = ReadSized();
            if (Info & HasChangedSamplesFlag)
            {
                Header.FirstChangedIndex = ReadSized();
                Header.LastChangedIndex  = ReadSized();
            }
            else if (Info & ConstantFlag)
            {
                Header.FirstChangedIndex = 0;
                Header.LastChangedIndex  = 0;
            }
            else
            {
                Header.FirstChangedIndex = 1;
                Header.LastChangedIndex  = Header.NumSamples - 1;
            }

            const uint32 TimeSampling = (Info & HasTimeSamplingFlag) ? ReadSized() : 0;
            if (!Reader.HasError() && TimeSampling >= static_cast<uint32>(Layer.TimeSamplings.Size()))
            {
                OutError = FString::Printf(TEXT("property %d of the compound at offset %llu uses time sampling %u of %d"), OutHeaders.Size() - 1, Source.Group.Offset, TimeSampling, Layer.TimeSamplings.Size());
                return false;
            }

            Header.TimeSampling = Reader.HasError() ? 0 : Layer.ArchiveTimeSamplings[static_cast<int32>(TimeSampling)];
        }

        const uint32 NameSize = ReadSized();
        const uint8* Name     = NameSize > 0 ? Reader.ReadView(NameSize) : nullptr;
        const uint32 Index    = (Info >> MetaDataShift) & 0xFF;
        const uint32 TextSize = Index == InlineMetaData ? ReadSized() : 0;
        const uint8* Text     = TextSize > 0 ? Reader.ReadView(TextSize) : nullptr;
        if (Reader.HasError() || NameSize == 0)
        {
            OutError = FString::Printf(TEXT("the property headers at offset %llu are cut short or name a property without a name"), OutGroups.Last().Offset);
            return false;
        }

        Header.Name = ToString(Name, NameSize);
        if (Index == InlineMetaData)
        {
            Header.MetaData = FAlembicMetaData::Parse(Text, TextSize);
        }
        else if (Index < static_cast<uint32>(Layer.IndexedMetaData.Size()))
        {
            Header.MetaData = Layer.IndexedMetaData[static_cast<int32>(Index)];
        }
        else
        {
            OutError = FString::Printf(TEXT("property '%s' uses indexed metadata %u of %d"), *Header.Name, Index, Layer.IndexedMetaData.Size());
            return false;
        }

        // Property N's group is the compound group's child N
        const int32 Group = OutHeaders.Size() - 1;
        if (Group >= OutGroups.Size() - 1 || OutGroups[Group].bData)
        {
            OutError = FString::Printf(TEXT("property '%s' has no group of its own"), *Header.Name);
            return false;
        }

        Header.Source.Layer = Source.Layer;
        Header.Source.Group = OutGroups[Group];
    }

    return true;
}

// A child or property merged over layers so far, with where each layer holds it, weakest first
struct FAlembicMergedObject
{
    FAlembicObject         Header;
    TArray<FAlembicSource> Sources;
};

struct FAlembicMergedProperty
{
    FAlembicProperty       Header;
    TArray<FAlembicSource> Sources;
};

static bool IsSetTo(const FAlembicMetaData& MetaData, const CHAR_T* Key)
{
    const FString* Value = MetaData.Find(FString(Key));
    return Value && *Value == TEXT("1");
}

bool FAlembicArchive::ReadObjects(FString& OutError)
{
    VisitedGroups.Resize(Layers.Size());

    FAlembicObject& Top = Objects.Emplace();
    Top.Name     = FString(TEXT("ABC"));
    Top.FullName = FString(TEXT("/"));
    Top.MetaData = MetaData;

    // Objects are read breadth first, each with where every layer that has it holds it, weakest first
    TArray<TArray<FAlembicSource>> PendingSources;
    PendingSources.Emplace();
    for (int32 LayerIndex = Layers.Size() - 1; LayerIndex >= 0; --LayerIndex)
    {
        PendingSources[0].Add({ LayerIndex, Layers[LayerIndex].Top });
    }

    for (int32 ObjectIndex = 0; ObjectIndex < Objects.Size(); ++ObjectIndex)
    {
        const TArray<FAlembicSource> Sources = PendingSources[ObjectIndex];

        TArray<FAlembicSource>       CompoundSources;
        TArray<FAlembicMergedObject> Children;
        for (const FAlembicSource& Source : Sources)
        {
            if (!Visit(Source, OutError))
            {
                return false;
            }

            TArray<FOgawaChild>    Groups;
            TArray<FAlembicObject> Headers;
            FAlembicObject         Hashes;
            if (!ReadObjectHeaders(Source, Groups, Headers, Hashes, OutError))
            {
                return false;
            }

            // Only an object a single layer holds keeps its hashes, as merging makes them stale
            if (Sources.Size() == 1)
            {
                FAlembicObject& Object = Objects[ObjectIndex];
                Object.bHashes = Hashes.bHashes;
                Memory::Memcpy(Object.PropertiesHash, Hashes.PropertiesHash, HashSize);
                Memory::Memcpy(Object.ChildrenHash, Hashes.ChildrenHash, HashSize);
            }

            if (!Groups.IsEmpty() && !Groups[0].bData)
            {
                CompoundSources.Add({ Source.Layer, Groups[0] });
            }

            TArray<FString> Seen;
            for (int32 Index = 0; Index < Headers.Size(); ++Index)
            {
                FAlembicObject& Header = Headers[Index];
                if (Seen.Contains(Header.Name))
                {
                    Warnings.Add(FString::Printf(TEXT("'%s' has two children named '%s'; the first is kept"), *Objects[ObjectIndex].FullName, *Header.Name));
                    continue;
                }

                Seen.Add(Header.Name);
                const FAlembicSource Child    = { Source.Layer, Groups[Index + 1] };
                const bool           bPrune   = IsSetTo(Header.MetaData, TEXT("prune"));
                const bool           bReplace = IsSetTo(Header.MetaData, TEXT("replace"));

                int32 Existing = 0;
                while (Existing < Children.Size() && Children[Existing].Header.Name != Header.Name)
                {
                    ++Existing;
                }

                if (Existing == Children.Size())
                {
                    if (!bPrune)
                    {
                        FAlembicMergedObject& Merged = Children.Emplace();
                        Merged.Header = ::Move(Header);
                        Merged.Sources.Add(Child);
                    }
                }
                else if (bPrune)
                {
                    Children.RemoveAt(Existing);
                }
                else
                {
                    FAlembicMergedObject& Merged = Children[Existing];
                    if (bReplace)
                    {
                        Merged.Sources.Clear();
                        Merged.Header.MetaData = FAlembicMetaData();
                    }

                    Merged.Sources.Add(Child);
                    Merged.Header.MetaData.AddMissing(Header.MetaData);
                }
            }
        }

        // Its top compound property, which has no name and the object's metadata
        const int32 Compound = Properties.Size();
        FAlembicProperty& TopProperty = Properties.Emplace();
        TopProperty.Object   = ObjectIndex;
        TopProperty.MetaData = Objects[ObjectIndex].MetaData;
        Objects[ObjectIndex].Properties = Compound;
        if (!ReadCompound(Compound, CompoundSources, OutError))
        {
            return false;
        }

        for (FAlembicMergedObject& Merged : Children)
        {
            const int32 ChildIndex = Objects.Size();
            FAlembicObject& Child = Objects.Emplace();
            Child.Name     = ::Move(Merged.Header.Name);
            Child.MetaData = ::Move(Merged.Header.MetaData);
            Child.Parent   = ObjectIndex;
            Child.FullName = (ObjectIndex == 0 ? FString() : Objects[ObjectIndex].FullName) + TEXT("/") + Child.Name;
            Objects[ObjectIndex].Children.Add(ChildIndex);
            PendingSources.Add(::Move(Merged.Sources));
        }
    }

    return true;
}

bool FAlembicArchive::ReadCompound(int32 Compound, const TArray<FAlembicSource>& Sources, FString& OutError)
{
    // Compounds are read breadth first, each with where every layer that has it holds it, weakest first
    TArray<TPair<int32, TArray<FAlembicSource>>> Pending;
    Pending.Add(TPair<int32, TArray<FAlembicSource>>(Compound, Sources));
    for (int32 Next = 0; Next < Pending.Size(); ++Next)
    {
        const int32                  Parent         = Pending[Next].First;
        const TArray<FAlembicSource> ParentSources  = Pending[Next].Second;

        TArray<FAlembicMergedProperty> Merged;
        for (const FAlembicSource& Source : ParentSources)
        {
            if (!Visit(Source, OutError))
            {
                return false;
            }

            TArray<FOgawaChild>      Groups;
            TArray<FAlembicProperty> Headers;
            if (!ReadPropertyHeaders(Source, Groups, Headers, OutError))
            {
                return false;
            }

            TArray<FString> Seen;
            for (FAlembicProperty& Header : Headers)
            {
                if (Seen.Contains(Header.Name))
                {
                    Warnings.Add(FString::Printf(TEXT("'%s' has two properties named '%s'; the first is kept"), *Objects[Properties[Parent].Object].FullName, *Header.Name));
                    continue;
                }

                Seen.Add(Header.Name);
                const bool bPrune   = IsSetTo(Header.MetaData, TEXT("prune"));
                const bool bReplace = IsSetTo(Header.MetaData, TEXT("replace"));

                int32 Existing = 0;
                while (Existing < Merged.Size() && Merged[Existing].Header.Name != Header.Name)
                {
                    ++Existing;
                }

                if (Existing == Merged.Size())
                {
                    if (!bPrune)
                    {
                        FAlembicMergedProperty& Added = Merged.Emplace();
                        Added.Sources.Add(Header.Source);
                        Added.Header = ::Move(Header);
                    }
                }
                else if (bPrune)
                {
                    Merged.RemoveAt(Existing);
                }
                else if (Header.Type == EAlembicPropertyType::Compound && Merged[Existing].Header.Type == EAlembicPropertyType::Compound)
                {
                    // Compounds merge, and the stronger header is kept only if it has metadata, so an empty one doesn't hide a weaker's
                    FAlembicMergedProperty& Into = Merged[Existing];
                    if (bReplace)
                    {
                        Into.Sources.Clear();
                    }

                    Into.Sources.Add(Header.Source);
                    if (!Header.MetaData.IsEmpty())
                    {
                        Into.Header = ::Move(Header);
                    }
                }
                else
                {
                    // A scalar or array property, or one whose type changes, is the stronger layer's alone
                    FAlembicMergedProperty& Into = Merged[Existing];
                    Into.Sources.Clear();
                    Into.Sources.Add(Header.Source);
                    Into.Header = ::Move(Header);
                }
            }
        }

        for (FAlembicMergedProperty& Property : Merged)
        {
            const int32 Index = Properties.Size();
            FAlembicProperty& Added = Properties.Emplace(::Move(Property.Header));
            Added.Object = Properties[Parent].Object;
            Added.Parent = Parent;
            Added.Source = Property.Sources.Last();
            Properties[Parent].Children.Add(Index);
            if (Added.Type == EAlembicPropertyType::Compound)
            {
                Pending.Add(TPair<int32, TArray<FAlembicSource>>(Index, ::Move(Property.Sources)));
            }
        }
    }

    return true;
}

int32 FAlembicArchive::FindObject(const FString& FullName) const
{
    for (int32 Index = 0; Index < Objects.Size(); ++Index)
    {
        if (Objects[Index].FullName == FullName)
        {
            return Index;
        }
    }

    return -1;
}

int32 FAlembicArchive::FindChild(int32 Object, const FString& Name) const
{
    for (int32 Child : Objects[Object].Children)
    {
        if (Objects[Child].Name == Name)
        {
            return Child;
        }
    }

    return -1;
}

int32 FAlembicArchive::FindProperty(int32 Compound, const FString& Name) const
{
    for (int32 Child : Properties[Compound].Children)
    {
        if (Properties[Child].Name == Name)
        {
            return Child;
        }
    }

    return -1;
}

bool FAlembicArchive::GetStartAndEndTime(double& OutStart, double& OutEnd) const
{
    // Samplings that animate decide the range; failing those, ones with a single sample; failing those, the default sampling's samples
    double Range[3][2];
    bool   bFound[3] = { false, false, false };
    for (int32 Index = 0; Index < TimeSamplings.Size(); ++Index)
    {
        const uint32 Count = MaxSamples[Index];
        const int32  Kind  = Index == 0 ? 2 : (Count > 1 ? 0 : 1);
        if (Count == 0)
        {
            continue;
        }

        const double Start = TimeSamplings[Index].GetSampleTime(0);
        const double End   = TimeSamplings[Index].GetSampleTime(Count - 1);
        Range[Kind][0] = bFound[Kind] ? Math::Min(Range[Kind][0], Start) : Start;
        Range[Kind][1] = bFound[Kind] ? Math::Max(Range[Kind][1], End) : End;
        bFound[Kind]   = true;
    }

    for (int32 Kind = 0; Kind < 3; ++Kind)
    {
        if (bFound[Kind])
        {
            OutStart = Range[Kind][0];
            OutEnd   = Range[Kind][1];
            return true;
        }
    }

    OutStart = 0.0;
    OutEnd   = 0.0;
    return false;
}

FAlembicArchiveInfo FAlembicArchive::GetInfo() const
{
    FAlembicArchiveInfo Info;
    Info.Application    = MetaData.Get(FString(TEXT("_ai_Application")));
    Info.AlembicVersion = MetaData.Get(FString(TEXT("_ai_AlembicVersion")));
    Info.DateWritten    = MetaData.Get(FString(TEXT("_ai_DateWritten")));
    Info.Description    = MetaData.Get(FString(TEXT("_ai_Description")));
    Info.LibraryVersion = LibraryVersion;

    const FString FramesPerSecond = MetaData.Get(FString(TEXT("_ai_DCC_FPS")));
    if (!FramesPerSecond.IsEmpty())
    {
        Info.FramesPerSecond = std::strtod(StringCast<ANSICHAR>(*FramesPerSecond).Get(), nullptr);
    }

    return Info;
}
