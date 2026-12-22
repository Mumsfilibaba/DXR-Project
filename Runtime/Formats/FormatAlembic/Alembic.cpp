#include "Core/Containers/Pair.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/BinaryReader.h"
#include "Core/Misc/FrameProfiler.h"
#include "FormatAlembic/Alembic.h"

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

// Lists this long are searched through a set or a map rather than one by one, as a damaged or a very large archive's can be millions long
static constexpr int32 MaxSearchedNames = 32;

// The most warnings kept, as every object of a damaged archive can have one
static constexpr int32 MaxWarnings = 100;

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
    const int32 Found = Text.FindChar(Character, Start);
    return Found < 0 ? Text.Length() : Found;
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
            if (Result.FindKey(Key) < 0)
            {
                Result.Add(Key, Text.SubString(Assign + 1, PairEnd - Assign - 1));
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
    const int32 Index = FindKey(Key);
    return Index >= 0 ? &Values[Index] : nullptr;
}

FString FAlembicMetaData::Get(const FString& Key) const
{
    const FString* Value = Find(Key);
    return Value ? *Value : FString();
}

void FAlembicMetaData::Set(const FString& Key, const FString& Value)
{
    const int32 Index = FindKey(Key);
    if (Index >= 0)
    {
        Values[Index] = Value;
    }
    else
    {
        Add(Key, Value);
    }
}

void FAlembicMetaData::AddMissing(const FAlembicMetaData& Other)
{
    for (int32 Index = 0; Index < Other.Num(); ++Index)
    {
        if (FindKey(Other.Keys[Index]) < 0)
        {
            Add(Other.Keys[Index], Other.Values[Index]);
        }
    }
}

int32 FAlembicMetaData::FindKey(const FString& Key) const
{
    if (!Indices.IsEmpty())
    {
        const int32* Index = Indices.Find(Key);
        return Index ? *Index : -1;
    }

    return Keys.Find(Key);
}

void FAlembicMetaData::Add(const FString& Key, const FString& Value)
{
    Keys.Add(Key);
    Values.Add(Value);
    if (Keys.Size() == MaxSearchedNames + 1)
    {
        for (int32 Index = 0; Index < Keys.Size(); ++Index)
        {
            Indices.Add(Keys[Index], Index);
        }
    }
    else if (Keys.Size() > MaxSearchedNames)
    {
        Indices.Add(Key, Keys.Size() - 1);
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
    TRACE_SCOPE(TEXT("Alembic: open archive"));
    Layers.Clear();
    Objects.Clear();
    Properties.Clear();
    TimeSamplings.Clear();
    MaxSamples.Clear();
    MetaData       = FAlembicMetaData();
    LibraryVersion = 0;
    ChildIndices.Clear();
    Warnings.Clear();
    NumWarnings = 0;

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

    TArray<TSet<uint64>> VisitedGroups;
    VisitedGroups.Resize(Layers.Size());
    if (!ReadObjects(VisitedGroups, OutError))
    {
        return false;
    }

    FindInstances();
    if (NumWarnings > MaxWarnings)
    {
        Warnings.Add(FString::Printf(TEXT("%d more warnings are left out"), NumWarnings - MaxWarnings));
    }

    return true;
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

    TArray64<uint8> Bytes;
    if (!Archive.ReadData(Root[0], Bytes, OutError))
    {
        return false;
    }

    if (Bytes.Size() != sizeof(int32))
    {
        OutError = FString::Printf(TEXT("its format version is %lld bytes, not 4"), Bytes.Size());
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
        OutError = FString::Printf(TEXT("its indexed metadata is %lld bytes, more than 255 strings of 255 bytes can be"), Bytes.Size());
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

// Note a source's group, false when it was reached before
static bool Visit(const FAlembicSource& Source, TArray<TSet<uint64>>& InOutVisitedGroups, FString& OutError)
{
    if (Source.Group.Offset == 0)
    {
        return true;
    }

    TSet<uint64>& Visited = InOutVisitedGroups[Source.Layer];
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

    TArray64<uint8> Bytes;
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

    TArray64<uint8> Bytes;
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

// A child or property merged over layers so far, with where each layer holds it, weakest first, and nowhere once a layer prunes it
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

// An instance's source before it's looked up
static constexpr int32 SourceNotLookedUp = -2;

static bool IsSetTo(const FAlembicMetaData& MetaData, const CHAR_T* Key)
{
    const FString* Value = MetaData.Find(FString(Key));
    return Value && *Value == TEXT("1");
}

void FAlembicArchive::AddWarning(FString&& Warning)
{
    if (NumWarnings++ < MaxWarnings)
    {
        Warnings.Add(::Move(Warning));
    }
}

bool FAlembicArchive::ReadObjects(TArray<TSet<uint64>>& InOutVisitedGroups, FString& OutError)
{
    FAlembicObject& Top = Objects.Emplace();
    Top.Name     = FString(TEXT("ABC"));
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
        TMap<FString, int32>         Places;
        for (const FAlembicSource& Source : Sources)
        {
            if (!Visit(Source, InOutVisitedGroups, OutError))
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

            TSet<FString> Seen;
            for (int32 Index = 0; Index < Headers.Size(); ++Index)
            {
                FAlembicObject& Header = Headers[Index];
                bool            bSeen  = false;
                Seen.Add(Header.Name, &bSeen);
                if (bSeen)
                {
                    AddWarning(FString::Printf(TEXT("'%s' has two children named '%s'; the first is kept"), *GetFullName(ObjectIndex), *Header.Name));
                    continue;
                }

                const FAlembicSource Child    = { Source.Layer, Groups[Index + 1] };
                const bool           bPrune   = IsSetTo(Header.MetaData, TEXT("prune"));
                const bool           bReplace = IsSetTo(Header.MetaData, TEXT("replace"));
                const int32* const   Place    = Places.Find(Header.Name);
                if (!Place)
                {
                    if (!bPrune)
                    {
                        Places.Add(Header.Name, Children.Size());
                        FAlembicMergedObject& Merged = Children.Emplace();
                        Merged.Header = ::Move(Header);
                        Merged.Sources.Add(Child);
                    }
                }
                else if (bPrune)
                {
                    Children[*Place].Sources.Clear();
                    Places.Remove(Header.Name);
                }
                else
                {
                    FAlembicMergedObject& Merged = Children[*Place];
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
        if (!ReadCompound(Compound, CompoundSources, InOutVisitedGroups, OutError))
        {
            return false;
        }

        for (FAlembicMergedObject& Merged : Children)
        {
            if (Merged.Sources.IsEmpty())
            {
                continue;
            }

            const int32 ChildIndex = Objects.Size();
            FAlembicObject& Child = Objects.Emplace();
            Child.Name     = ::Move(Merged.Header.Name);
            Child.MetaData = ::Move(Merged.Header.MetaData);
            Child.Parent   = ObjectIndex;
            Objects[ObjectIndex].Children.Add(ChildIndex);
            PendingSources.Add(::Move(Merged.Sources));
        }

        if (Objects[ObjectIndex].Children.Size() > MaxSearchedNames)
        {
            TMap<FString, int32>& Indices = ChildIndices.Add(ObjectIndex);
            for (int32 Child : Objects[ObjectIndex].Children)
            {
                Indices.Add(Objects[Child].Name, Child);
            }
        }
    }

    return true;
}

// An object marked as an instance reads the object its ".instanceSource" names, by a path that may pass through other instances
void FAlembicArchive::FindInstances()
{
    TArray<int32> Sources;
    Sources.Reset(Objects.Size(), SourceNotLookedUp);
    bool bInstances = false;
    for (int32 Index = 0; Index < Objects.Size(); ++Index)
    {
        if (!IsSetTo(Objects[Index].MetaData, TEXT("isInstance")))
        {
            continue;
        }

        const int32 Source = FindInstanceSource(Index, 0, Sources);
        if (Source < 0 || Source == Index)
        {
            AddWarning(FString::Printf(TEXT("'%s' is an instance whose source can't be found"), *GetFullName(Index)));
            continue;
        }

        Objects[Index].InstanceSource = Source;
        bInstances = true;
    }

    if (bInstances)
    {
        CutInstanceCircles();
    }
}

// An instance of an object that holds it, itself or through other instances, would hold itself without end, so it loses its source. Those
// are the instances whose source leads back to them, through children and sources, which Tarjan's algorithm groups them with
void FAlembicArchive::CutInstanceCircles()
{
    struct FStep
    {
        int32 Object;
        int32 Next;
    };

    TArray<int32> Orders;
    TArray<int32> Lowest;
    TArray<int32> Groups;
    TArray<int32> Ungrouped;
    TArray<FStep> Steps;
    Orders.Reset(Objects.Size(), -1);
    Lowest.Reset(Objects.Size(), 0);
    Groups.Reset(Objects.Size(), -1);

    int32      NumVisited = 0;
    const auto Enter      = [&](int32 Object)
    {
        Orders[Object] = NumVisited;
        Lowest[Object] = NumVisited++;
        Ungrouped.Add(Object);
        Steps.Add({ Object, 0 });
    };

    for (int32 First = 0; First < Objects.Size(); ++First)
    {
        if (Orders[First] >= 0)
        {
            continue;
        }

        Enter(First);
        while (!Steps.IsEmpty())
        {
            const int32           Current = Steps.Last().Object;
            const FAlembicObject& Object  = Objects[Current];
            if (Steps.Last().Next < (Object.InstanceSource >= 0 ? 1 : Object.Children.Size()))
            {
                const int32 Next = Object.InstanceSource >= 0 ? Object.InstanceSource : Object.Children[Steps.Last().Next];
                ++Steps.Last().Next;
                if (Orders[Next] < 0)
                {
                    Enter(Next);
                }
                else if (Groups[Next] < 0)
                {
                    Lowest[Current] = Math::Min(Lowest[Current], Orders[Next]);
                }

                continue;
            }

            Steps.Pop();
            if (!Steps.IsEmpty())
            {
                const int32 Previous = Steps.Last().Object;
                Lowest[Previous] = Math::Min(Lowest[Previous], Lowest[Current]);
            }

            for (bool bMore = Lowest[Current] == Orders[Current]; bMore;)
            {
                bMore = Ungrouped.Last() != Current;
                Groups[Ungrouped.Last()] = Current;
                Ungrouped.Pop();
            }
        }
    }

    for (int32 Index = 0; Index < Objects.Size(); ++Index)
    {
        if (Objects[Index].InstanceSource >= 0 && Groups[Objects[Index].InstanceSource] == Groups[Index])
        {
            AddWarning(FString::Printf(TEXT("'%s' is an instance of '%s', which holds it, so it's left empty"), *GetFullName(Index), *GetFullName(Objects[Index].InstanceSource)));
            Objects[Index].InstanceSource = -1;
        }
    }
}

int32 FAlembicArchive::FindInstanceSource(int32 Object, int32 Depth, TArray<int32>& InOutSources) const
{
    // Each is looked up once, as paths through instances whose paths pass through instances would take exponential time
    if (InOutSources[Object] != SourceNotLookedUp)
    {
        return InOutSources[Object];
    }

    InOutSources[Object] = -1;
    const int32 Property = FindProperty(Objects[Object].Properties, FString(TEXT(".instanceSource")));
    if (Property < 0 || Properties[Property].DataType != EAlembicDataType::String || Properties[Property].NumSamples == 0)
    {
        return -1;
    }

    TArray<FString> Strings;
    TArray<uint64>  Dimensions;
    FString         Error;
    if (!ReadStrings(Property, 0, Strings, Dimensions, Error) || Strings.IsEmpty())
    {
        return -1;
    }

    InOutSources[Object] = FindInstancePath(Strings[0], Depth, InOutSources);
    return InOutSources[Object];
}

int32 FAlembicArchive::FindInstancePath(const FString& Path, int32 Depth, TArray<int32>& InOutSources) const
{
    static constexpr int32 MaxDepth = 64;
    if (Path.IsEmpty() || Depth > MaxDepth)
    {
        return -1;
    }

    int32 Current = 0;
    for (int32 Start = Path[0] == '/' ? 1 : 0;;)
    {
        const int32 End   = FindFrom(Path, '/', Start);
        int32       Child = FindChild(Current, Path.SubString(Start, End - Start));
        if (Child < 0)
        {
            return -1;
        }

        // An instance along the way stands for its source
        if (End < Path.Length() && IsSetTo(Objects[Child].MetaData, TEXT("isInstance")))
        {
            Child = FindInstanceSource(Child, Depth + 1, InOutSources);
            if (Child < 0)
            {
                return -1;
            }
        }

        if (End >= Path.Length())
        {
            return Child;
        }

        Current = Child;
        Start   = End + 1;
    }
}

bool FAlembicArchive::ReadCompound(int32 Compound, const TArray<FAlembicSource>& Sources, TArray<TSet<uint64>>& InOutVisitedGroups, FString& OutError)
{
    // Compounds are read breadth first, each with where every layer that has it holds it, weakest first
    TArray<TPair<int32, TArray<FAlembicSource>>> Pending;
    Pending.Add(TPair<int32, TArray<FAlembicSource>>(Compound, Sources));
    for (int32 Next = 0; Next < Pending.Size(); ++Next)
    {
        const int32                  Parent         = Pending[Next].First;
        const TArray<FAlembicSource> ParentSources  = Pending[Next].Second;

        TArray<FAlembicMergedProperty> Merged;
        TMap<FString, int32>           Places;
        for (const FAlembicSource& Source : ParentSources)
        {
            if (!Visit(Source, InOutVisitedGroups, OutError))
            {
                return false;
            }

            TArray<FOgawaChild>      Groups;
            TArray<FAlembicProperty> Headers;
            if (!ReadPropertyHeaders(Source, Groups, Headers, OutError))
            {
                return false;
            }

            TSet<FString> Seen;
            for (FAlembicProperty& Header : Headers)
            {
                bool bSeen = false;
                Seen.Add(Header.Name, &bSeen);
                if (bSeen)
                {
                    AddWarning(FString::Printf(TEXT("'%s' has two properties named '%s'; the first is kept"), *GetFullName(Properties[Parent].Object), *Header.Name));
                    continue;
                }

                const bool         bPrune   = IsSetTo(Header.MetaData, TEXT("prune"));
                const bool         bReplace = IsSetTo(Header.MetaData, TEXT("replace"));
                const int32* const Place    = Places.Find(Header.Name);
                if (!Place)
                {
                    if (!bPrune)
                    {
                        Places.Add(Header.Name, Merged.Size());
                        FAlembicMergedProperty& Added = Merged.Emplace();
                        Added.Sources.Add(Header.Source);
                        Added.Header = ::Move(Header);
                    }
                }
                else if (bPrune)
                {
                    Merged[*Place].Sources.Clear();
                    Places.Remove(Header.Name);
                }
                else if (Header.Type == EAlembicPropertyType::Compound && Merged[*Place].Header.Type == EAlembicPropertyType::Compound)
                {
                    // Compounds merge, and the stronger header is kept only if it has metadata, so an empty one doesn't hide a weaker's
                    FAlembicMergedProperty& Into = Merged[*Place];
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
                    FAlembicMergedProperty& Into = Merged[*Place];
                    Into.Sources.Clear();
                    Into.Sources.Add(Header.Source);
                    Into.Header = ::Move(Header);
                }
            }
        }

        for (FAlembicMergedProperty& Property : Merged)
        {
            if (Property.Sources.IsEmpty())
            {
                continue;
            }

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

FString FAlembicArchive::GetFullName(int32 Object) const
{
    if (Object < 0 || Object >= Objects.Size())
    {
        return FString();
    }

    TArray<int32> Path;
    for (int32 Current = Object; Current > 0; Current = Objects[Current].Parent)
    {
        Path.Add(Current);
    }

    FString FullName(Path.IsEmpty() ? TEXT("/") : TEXT(""));
    for (int32 Index = Path.Size() - 1; Index >= 0; --Index)
    {
        FullName += TEXT("/");
        FullName += Objects[Path[Index]].Name;
    }

    return FullName;
}

int32 FAlembicArchive::FindObject(const FString& FullName) const
{
    if (Objects.IsEmpty() || FullName.IsEmpty() || FullName[0] != '/')
    {
        return -1;
    }

    int32 Current = 0;
    for (int32 Start = 1; Current >= 0 && FullName.Length() > 1 && Start <= FullName.Length();)
    {
        const int32 End = FindFrom(FullName, '/', Start);
        Current = FindChild(Current, FullName.SubString(Start, End - Start));
        Start   = End + 1;
    }

    return Current;
}

int32 FAlembicArchive::FindChild(int32 Object, const FString& Name) const
{
    if (Object < 0 || Object >= Objects.Size())
    {
        return -1;
    }

    if (const TMap<FString, int32>* Indices = ChildIndices.Find(Object))
    {
        const int32* Child = Indices->Find(Name);
        return Child ? *Child : -1;
    }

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
    if (Compound < 0 || Compound >= Properties.Size())
    {
        return -1;
    }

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

// Samples. A scalar property's group holds a data block per stored sample; an array property's a data block and then a dimensions block
// per stored sample. A data block is the sample's 16-byte key and then its values; an empty block is a sample of no values. A dimensions
// block is a 64-bit size per rank, or empty for one rank whose size the data's size gives. Strings are written each ending in a zero
// byte, wide strings as 32-bit code points each ending in a zero
static constexpr uint64 KeySize = 16;

uint32 FAlembicArchive::GetDataTypeSize(EAlembicDataType Type)
{
    switch (Type)
    {
        case EAlembicDataType::Bool:
        case EAlembicDataType::UInt8:
        case EAlembicDataType::Int8:    return 1;
        case EAlembicDataType::UInt16:
        case EAlembicDataType::Int16:
        case EAlembicDataType::Float16: return 2;
        case EAlembicDataType::UInt32:
        case EAlembicDataType::Int32:
        case EAlembicDataType::Float32: return 4;
        case EAlembicDataType::UInt64:
        case EAlembicDataType::Int64:
        case EAlembicDataType::Float64: return 8;
        default:                        return 0;
    }
}

EAlembicGeometryScope FAlembicArchive::GetGeometryScope(const FAlembicMetaData& MetaData)
{
    const FString Scope = MetaData.Get(FString(TEXT("geoScope")));
    if (Scope.IsEmpty() || Scope == TEXT("con"))
    {
        return EAlembicGeometryScope::Constant;
    }

    if (Scope == TEXT("uni"))
    {
        return EAlembicGeometryScope::Uniform;
    }

    if (Scope == TEXT("var"))
    {
        return EAlembicGeometryScope::Varying;
    }

    if (Scope == TEXT("vtx"))
    {
        return EAlembicGeometryScope::Vertex;
    }

    return Scope == TEXT("fvr") ? EAlembicGeometryScope::FaceVarying : EAlembicGeometryScope::Unknown;
}

// A value of any numeric type held exactly: integers as 64-bit signed or unsigned, floats as double
struct FAlembicNumber
{
    enum class EKind : uint8
    {
        Signed,
        Unsigned,
        Float,
    };

    EKind  Kind     = EKind::Unsigned;
    int64  Signed   = 0;
    uint64 Unsigned = 0;
    double Float    = 0.0;
};

template<typename ValueType>
static ValueType LoadValue(const uint8* From)
{
    ValueType Value;
    Memory::Memcpy(&Value, From, sizeof(ValueType));
    return Value;
}

static FAlembicNumber LoadNumber(const uint8* From, EAlembicDataType Type)
{
    FAlembicNumber Number;
    switch (Type)
    {
        case EAlembicDataType::Bool:    Number.Unsigned = From[0] != 0 ? 1 : 0; break;
        case EAlembicDataType::UInt8:   Number.Unsigned = From[0]; break;
        case EAlembicDataType::UInt16:  Number.Unsigned = LoadValue<uint16>(From); break;
        case EAlembicDataType::UInt32:  Number.Unsigned = LoadValue<uint32>(From); break;
        case EAlembicDataType::UInt64:  Number.Unsigned = LoadValue<uint64>(From); break;
        case EAlembicDataType::Int8:    Number.Kind = FAlembicNumber::EKind::Signed; Number.Signed = static_cast<int8>(From[0]); break;
        case EAlembicDataType::Int16:   Number.Kind = FAlembicNumber::EKind::Signed; Number.Signed = LoadValue<int16>(From); break;
        case EAlembicDataType::Int32:   Number.Kind = FAlembicNumber::EKind::Signed; Number.Signed = LoadValue<int32>(From); break;
        case EAlembicDataType::Int64:   Number.Kind = FAlembicNumber::EKind::Signed; Number.Signed = LoadValue<int64>(From); break;
        case EAlembicDataType::Float32: Number.Kind = FAlembicNumber::EKind::Float; Number.Float = LoadValue<float>(From); break;
        case EAlembicDataType::Float64: Number.Kind = FAlembicNumber::EKind::Float; Number.Float = LoadValue<double>(From); break;
        default:
        {
            FFloat16 Half;
            Half.Encoded = LoadValue<uint16>(From);
            Number.Kind  = FAlembicNumber::EKind::Float;
            Number.Float = Half.GetFloat();
            break;
        }
    }

    return Number;
}

template<typename IntegerType>
static IntegerType ClampToInteger(const FAlembicNumber& Number)
{
    using FLimits = std::numeric_limits<IntegerType>;
    switch (Number.Kind)
    {
        case FAlembicNumber::EKind::Float:
        {
            if (std::isnan(Number.Float))
            {
                return 0;
            }

            if (Number.Float <= static_cast<double>(FLimits::min()))
            {
                return FLimits::min();
            }

            return Number.Float >= static_cast<double>(FLimits::max()) ? FLimits::max() : static_cast<IntegerType>(Number.Float);
        }

        case FAlembicNumber::EKind::Signed:
        {
            if (Number.Signed < 0)
            {
                return (FLimits::is_signed && Number.Signed >= static_cast<int64>(FLimits::min())) ? static_cast<IntegerType>(Number.Signed) : FLimits::min();
            }

            return static_cast<uint64>(Number.Signed) > static_cast<uint64>(FLimits::max()) ? FLimits::max() : static_cast<IntegerType>(Number.Signed);
        }

        default:
        {
            return Number.Unsigned > static_cast<uint64>(FLimits::max()) ? FLimits::max() : static_cast<IntegerType>(Number.Unsigned);
        }
    }
}

static double ToDouble(const FAlembicNumber& Number)
{
    switch (Number.Kind)
    {
        case FAlembicNumber::EKind::Float:  return Number.Float;
        case FAlembicNumber::EKind::Signed: return static_cast<double>(Number.Signed);
        default:                            return static_cast<double>(Number.Unsigned);
    }
}

// A double clamped to plus or minus Limit, leaving a value that isn't a number as it is
static double ClampFloat(double Value, double Limit)
{
    if (std::isnan(Value))
    {
        return Value;
    }

    return Value < -Limit ? -Limit : (Value > Limit ? Limit : Value);
}

template<typename ValueType>
static void StoreValue(uint8* To, ValueType Value)
{
    Memory::Memcpy(To, &Value, sizeof(ValueType));
}

static void StoreNumber(uint8* To, EAlembicDataType Type, const FAlembicNumber& Number)
{
    switch (Type)
    {
        case EAlembicDataType::Bool:
        {
            const bool bSet = Number.Kind == FAlembicNumber::EKind::Float ? (std::isnan(Number.Float) || Number.Float != 0.0) : (Number.Signed != 0 || Number.Unsigned != 0);
            To[0] = bSet ? 1 : 0;
            break;
        }

        case EAlembicDataType::UInt8:   StoreValue(To, ClampToInteger<uint8>(Number)); break;
        case EAlembicDataType::Int8:    StoreValue(To, ClampToInteger<int8>(Number)); break;
        case EAlembicDataType::UInt16:  StoreValue(To, ClampToInteger<uint16>(Number)); break;
        case EAlembicDataType::Int16:   StoreValue(To, ClampToInteger<int16>(Number)); break;
        case EAlembicDataType::UInt32:  StoreValue(To, ClampToInteger<uint32>(Number)); break;
        case EAlembicDataType::Int32:   StoreValue(To, ClampToInteger<int32>(Number)); break;
        case EAlembicDataType::UInt64:  StoreValue(To, ClampToInteger<uint64>(Number)); break;
        case EAlembicDataType::Int64:   StoreValue(To, ClampToInteger<int64>(Number)); break;
        case EAlembicDataType::Float32: StoreValue(To, static_cast<float>(ClampFloat(ToDouble(Number), std::numeric_limits<float>::max()))); break;
        case EAlembicDataType::Float64: StoreValue(To, ToDouble(Number)); break;
        default:
        {
            // Half's largest finite value
            const FFloat16 Half(static_cast<float>(ClampFloat(ToDouble(Number), 65504.0)));
            StoreValue(To, Half.Encoded);
            break;
        }
    }
}

void FAlembicArchive::ConvertValues(const uint8* From, EAlembicDataType FromType, uint8* To, EAlembicDataType ToType, uint64 Count)
{
    const uint64 FromSize = GetDataTypeSize(FromType);
    const uint64 ToSize   = GetDataTypeSize(ToType);
    if (FromType == ToType)
    {
        Memory::Memcpy(To, From, Count * FromSize);
        return;
    }

    for (uint64 Index = 0; Index < Count; ++Index)
    {
        StoreNumber(To + Index * ToSize, ToType, LoadNumber(From + Index * FromSize, FromType));
    }
}

FString FAlembicArchive::GetPropertyPath(int32 Property) const
{
    FString Path = Properties[Property].Name;
    for (int32 Parent = Properties[Property].Parent; Parent >= 0 && Properties[Parent].Parent >= 0; Parent = Properties[Parent].Parent)
    {
        Path = Properties[Parent].Name + TEXT("/") + Path;
    }

    return GetFullName(Properties[Property].Object) + TEXT(":") + Path;
}

uint32 FAlembicArchive::GetSampleAt(int32 Property, double Time, EAlembicSampleSelect Select) const
{
    if (Property < 0 || Property >= Properties.Size())
    {
        return 0;
    }

    const FAlembicProperty& Header = Properties[Property];
    if (Header.Type == EAlembicPropertyType::Compound || Header.NumSamples == 0)
    {
        return 0;
    }

    const FAlembicTimeSampling& Sampling = TimeSamplings[Header.TimeSampling];
    FAlembicSampleTime          Found;
    switch (Select)
    {
        case EAlembicSampleSelect::Floor: Found = Sampling.GetFloorSample(Time, Header.NumSamples); break;
        case EAlembicSampleSelect::Ceil:  Found = Sampling.GetCeilSample(Time, Header.NumSamples); break;
        default:                          Found = Sampling.GetNearSample(Time, Header.NumSamples); break;
    }

    return Math::Min(Found.Index, Header.NumSamples - 1);
}

bool FAlembicArchive::FindSampleBlocks(int32 Property, uint32 Sample, FOgawaChild& OutData, FOgawaChild& OutDimensions, FString& OutError) const
{
    if (Property < 0 || Property >= Properties.Size())
    {
        OutError = FString::Printf(TEXT("there's no property %d"), Property);
        return false;
    }

    const FAlembicProperty& Header = Properties[Property];
    if (Header.Type == EAlembicPropertyType::Compound)
    {
        OutError = FString::Printf(TEXT("'%s' is a compound property, which has no samples"), *GetPropertyPath(Property));
        return false;
    }

    if (Header.NumSamples == 0)
    {
        OutError = FString::Printf(TEXT("'%s' has no samples"), *GetPropertyPath(Property));
        return false;
    }

    TArray<FOgawaChild> Blocks;
    if (!Layers[Header.Source.Layer].Archive->ReadGroup(Header.Source.Group, Blocks, OutError))
    {
        return false;
    }

    const bool   bArray = Header.Type == EAlembicPropertyType::Array;
    const uint32 Stored = GetStoredSample(Header, Math::Min(Sample, Header.NumSamples - 1));
    const uint64 First  = static_cast<uint64>(Stored) * (bArray ? 2 : 1);
    if (First + (bArray ? 2 : 1) > static_cast<uint64>(Blocks.Size()) || !Blocks[static_cast<int32>(First)].bData || (bArray && !Blocks[static_cast<int32>(First) + 1].bData))
    {
        OutError = FString::Printf(TEXT("'%s' has no stored sample %u, of %d blocks"), *GetPropertyPath(Property), Stored, Blocks.Size());
        return false;
    }

    OutData       = Blocks[static_cast<int32>(First)];
    OutDimensions = bArray ? Blocks[static_cast<int32>(First) + 1] : FOgawaChild{ 0, true };
    return true;
}

bool FAlembicArchive::ReadSampleKey(int32 Property, uint32 Sample, FAlembicSampleKey& OutKey, FString& OutError) const
{
    OutKey = FAlembicSampleKey();
    FOgawaChild Data;
    FOgawaChild Dimensions;
    uint64      Size = 0;
    if (!FindSampleBlocks(Property, Sample, Data, Dimensions, OutError) || !Layers[Properties[Property].Source.Layer].Archive->GetDataSize(Data, Size, OutError))
    {
        return false;
    }

    OutKey.Layer  = Properties[Property].Source.Layer;
    OutKey.Offset = Data.Offset;
    if (Size == 0)
    {
        return true;
    }

    if (Size < KeySize)
    {
        OutError = FString::Printf(TEXT("a sample of '%s' is %llu bytes, too few for its key"), *GetPropertyPath(Property), Size);
        return false;
    }

    OutKey.Size = Size - KeySize;
    return Layers[OutKey.Layer].Archive->ReadData(Data, 0, KeySize, OutKey.Digest, OutError);
}

// An array sample's dimensions: one rank of the values the data holds when none are written, else a size per rank whose product must be
// the number of values
bool FAlembicArchive::ReadDimensions(int32 Property, const FOgawaChild& Dimensions, uint64 NumValues, TArray<uint64>& OutDimensions, FString& OutError) const
{
    OutDimensions.Clear();
    const FOgawaArchive& Archive = *Layers[Properties[Property].Source.Layer].Archive;
    uint64               Size    = 0;
    if (!Archive.GetDataSize(Dimensions, Size, OutError))
    {
        return false;
    }

    if (Size == 0)
    {
        OutDimensions.Add(NumValues);
        return true;
    }

    if (Size % sizeof(uint64) != 0 || Size / sizeof(uint64) > 64)
    {
        OutError = FString::Printf(TEXT("a sample of '%s' has dimensions of %llu bytes, not a whole number of ranks"), *GetPropertyPath(Property), Size);
        return false;
    }

    OutDimensions.Resize(static_cast<int32>(Size / sizeof(uint64)));
    if (!Archive.ReadData(Dimensions, 0, Size, OutDimensions.Data(), OutError))
    {
        return false;
    }

    uint64 Product = 1;
    for (uint64 Dimension : OutDimensions)
    {
        Product = (Dimension != 0 && Product > ~0ull / Dimension) ? ~0ull : Product * Dimension;
    }

    if (Product != NumValues)
    {
        OutError = FString::Printf(TEXT("a sample of '%s' has dimensions of %llu values but holds %llu"), *GetPropertyPath(Property), Product, NumValues);
        return false;
    }

    return true;
}

bool FAlembicArchive::ReadSample(int32 Property, uint32 Sample, TArray64<uint8>& OutBytes, TArray<uint64>& OutDimensions, FString& OutError) const
{
    OutBytes.Clear();
    OutDimensions.Clear();
    FOgawaChild Data;
    FOgawaChild Dimensions;
    if (!FindSampleBlocks(Property, Sample, Data, Dimensions, OutError))
    {
        return false;
    }

    const FAlembicProperty& Header    = Properties[Property];
    const uint64            ValueSize = static_cast<uint64>(GetDataTypeSize(Header.DataType)) * Header.Extent;
    if (ValueSize == 0)
    {
        OutError = Header.Extent == 0 ? FString::Printf(TEXT("'%s' has an extent of 0"), *GetPropertyPath(Property)) : FString::Printf(TEXT("'%s' holds strings, which ReadStrings reads"), *GetPropertyPath(Property));
        return false;
    }

    const FOgawaArchive& Archive = *Layers[Header.Source.Layer].Archive;
    uint64               Size    = 0;
    if (!Archive.GetDataSize(Data, Size, OutError))
    {
        return false;
    }

    const bool bScalar = Header.Type == EAlembicPropertyType::Scalar;
    if (Size == 0 && !bScalar)
    {
        return ReadDimensions(Property, Dimensions, 0, OutDimensions, OutError);
    }

    if (Size < KeySize || (bScalar && Size != ValueSize + KeySize) || (Size - KeySize) % ValueSize != 0)
    {
        OutError = FString::Printf(TEXT("a sample of '%s' is %llu bytes, not its key and whole values of %llu bytes%s"), *GetPropertyPath(Property), Size, ValueSize, bScalar ? TEXT(", one for a scalar") : TEXT(""));
        return false;
    }

    const uint64 Bytes = Size - KeySize;
    if (Bytes > static_cast<uint64>(std::numeric_limits<int32>::max()))
    {
        OutError = FString::Printf(TEXT("a sample of '%s' is %llu bytes, more than can be read at once"), *GetPropertyPath(Property), Bytes);
        return false;
    }

    if (bScalar)
    {
        OutDimensions.Add(1);
    }
    else if (!ReadDimensions(Property, Dimensions, Bytes / ValueSize, OutDimensions, OutError))
    {
        return false;
    }

    OutBytes.Resize(static_cast<int64>(Bytes));
    return Archive.ReadData(Data, KeySize, Bytes, OutBytes.Data(), OutError);
}

bool FAlembicArchive::ReadSampleAs(int32 Property, uint32 Sample, EAlembicDataType Type, TArray64<uint8>& OutBytes, TArray<uint64>& OutDimensions, FString& OutError) const
{
    if (GetDataTypeSize(Type) == 0)
    {
        OutError = FString(TEXT("samples can't be converted to strings"));
        return false;
    }

    TArray64<uint8> Stored;
    if (!ReadSample(Property, Sample, Stored, OutDimensions, OutError))
    {
        return false;
    }

    const EAlembicDataType StoredType = Properties[Property].DataType;
    if (StoredType == Type)
    {
        OutBytes = ::Move(Stored);
        return true;
    }

    const uint64 Count = static_cast<uint64>(Stored.Size()) / GetDataTypeSize(StoredType);
    const uint64 Size  = Count * GetDataTypeSize(Type);
    OutBytes.Resize(static_cast<int64>(Size));
    ConvertValues(Stored.Data(), StoredType, OutBytes.Data(), Type, Count);
    return true;
}

// A code point added to a string, as UTF-8 for narrow strings and UTF-16 for wide ones
static void AppendCodePoint(FString& String, uint32 CodePoint)
{
    if constexpr (sizeof(CHAR_T) == 1)
    {
        if (CodePoint < 0x80)
        {
            String.Append(static_cast<CHAR_T>(CodePoint));
        }
        else if (CodePoint < 0x800)
        {
            String.Append(static_cast<CHAR_T>(0xC0 | (CodePoint >> 6)));
            String.Append(static_cast<CHAR_T>(0x80 | (CodePoint & 0x3F)));
        }
        else if (CodePoint < 0x10000)
        {
            String.Append(static_cast<CHAR_T>(0xE0 | (CodePoint >> 12)));
            String.Append(static_cast<CHAR_T>(0x80 | ((CodePoint >> 6) & 0x3F)));
            String.Append(static_cast<CHAR_T>(0x80 | (CodePoint & 0x3F)));
        }
        else
        {
            String.Append(static_cast<CHAR_T>(0xF0 | (CodePoint >> 18)));
            String.Append(static_cast<CHAR_T>(0x80 | ((CodePoint >> 12) & 0x3F)));
            String.Append(static_cast<CHAR_T>(0x80 | ((CodePoint >> 6) & 0x3F)));
            String.Append(static_cast<CHAR_T>(0x80 | (CodePoint & 0x3F)));
        }
    }
    else if (CodePoint < 0x10000)
    {
        String.Append(static_cast<CHAR_T>(CodePoint));
    }
    else
    {
        String.Append(static_cast<CHAR_T>(0xD800 + ((CodePoint - 0x10000) >> 10)));
        String.Append(static_cast<CHAR_T>(0xDC00 + ((CodePoint - 0x10000) & 0x3FF)));
    }
}

bool FAlembicArchive::ReadStrings(int32 Property, uint32 Sample, TArray<FString>& OutStrings, TArray<uint64>& OutDimensions, FString& OutError) const
{
    OutStrings.Clear();
    OutDimensions.Clear();
    FOgawaChild Data;
    FOgawaChild Dimensions;
    if (!FindSampleBlocks(Property, Sample, Data, Dimensions, OutError))
    {
        return false;
    }

    const FAlembicProperty& Header = Properties[Property];
    const bool              bWide  = Header.DataType == EAlembicDataType::WideString;
    if (Header.DataType != EAlembicDataType::String && !bWide)
    {
        OutError = FString::Printf(TEXT("'%s' doesn't hold strings"), *GetPropertyPath(Property));
        return false;
    }

    const FOgawaArchive& Archive = *Layers[Header.Source.Layer].Archive;
    uint64               Size    = 0;
    TArray64<uint8>      Bytes;
    if (!Archive.GetDataSize(Data, Size, OutError))
    {
        return false;
    }

    if (Size != 0 && (Size < KeySize || Size - KeySize > static_cast<uint64>(std::numeric_limits<int32>::max())))
    {
        OutError = FString::Printf(TEXT("a sample of '%s' is %llu bytes, not its key and strings"), *GetPropertyPath(Property), Size);
        return false;
    }

    if (Size > KeySize)
    {
        Bytes.Resize(static_cast<int32>(Size - KeySize));
        if (!Archive.ReadData(Data, KeySize, Size - KeySize, Bytes.Data(), OutError))
        {
            return false;
        }
    }

    // Every string ends in a zero, so the last byte or code point must be one
    const int32 UnitSize = bWide ? 4 : 1;
    if (Bytes.Size() % UnitSize != 0 || (!Bytes.IsEmpty() && (bWide ? LoadValue<uint32>(Bytes.Data() + Bytes.Size() - 4) : Bytes.Last()) != 0))
    {
        OutError = FString::Printf(TEXT("a sample of '%s' doesn't end its last string"), *GetPropertyPath(Property));
        return false;
    }

    int32 Start = 0;
    for (int32 Offset = 0; Offset < Bytes.Size(); Offset += UnitSize)
    {
        const uint32 Unit = bWide ? LoadValue<uint32>(Bytes.Data() + Offset) : Bytes[Offset];
        if (Unit != 0)
        {
            continue;
        }

        FString& String = OutStrings.Emplace();
        if (bWide)
        {
            // Windows' writers keep UTF-16 in the 32 bits each, so a pair of surrogates is one code point; what isn't one is U+FFFD
            for (int32 Code = Start; Code < Offset; Code += 4)
            {
                uint32       CodePoint = LoadValue<uint32>(Bytes.Data() + Code);
                const uint32 Low       = Code + 4 < Offset ? LoadValue<uint32>(Bytes.Data() + Code + 4) : 0;
                if (CodePoint >= 0xD800 && CodePoint < 0xDC00 && Low >= 0xDC00 && Low < 0xE000)
                {
                    CodePoint = 0x10000 + ((CodePoint - 0xD800) << 10) + (Low - 0xDC00);
                    Code += 4;
                }

                AppendCodePoint(String, CodePoint > 0x10FFFF || (CodePoint >= 0xD800 && CodePoint < 0xE000) ? 0xFFFD : CodePoint);
            }
        }
        else
        {
            String = ToString(Bytes.Data() + Start, static_cast<uint64>(Offset - Start));
        }

        Start = Offset + UnitSize;
    }

    // Each value is the property's extent of strings
    const uint64 Extent = Math::Max<uint64>(Header.Extent, 1);
    if (static_cast<uint64>(OutStrings.Size()) % Extent != 0)
    {
        OutError = FString::Printf(TEXT("a sample of '%s' holds %d strings, not whole values of %llu"), *GetPropertyPath(Property), OutStrings.Size(), Extent);
        return false;
    }

    if (Header.Type == EAlembicPropertyType::Scalar)
    {
        if (static_cast<uint64>(OutStrings.Size()) != Extent)
        {
            OutError = FString::Printf(TEXT("a sample of '%s' holds %d strings where its value has %llu"), *GetPropertyPath(Property), OutStrings.Size(), Extent);
            return false;
        }

        OutDimensions.Add(1);
        return true;
    }

    return ReadDimensions(Property, Dimensions, static_cast<uint64>(OutStrings.Size()) / Extent, OutDimensions, OutError);
}

bool FAlembicArchive::GetGeomParam(int32 Property, FAlembicGeomParam& OutParam) const
{
    OutParam = FAlembicGeomParam();
    if (Property < 0 || Property >= Properties.Size())
    {
        return false;
    }

    const FAlembicProperty& Header = Properties[Property];
    if (Header.Type == EAlembicPropertyType::Array)
    {
        OutParam.Values = Property;
    }
    else if (Header.Type == EAlembicPropertyType::Compound)
    {
        // An indexed parameter needs both, the indices as uint32, as Alembic reads them
        const int32 Values  = FindProperty(Property, FString(TEXT(".vals")));
        const int32 Indices = FindProperty(Property, FString(TEXT(".indices")));
        if (Values < 0 || Indices < 0 || Properties[Values].Type != EAlembicPropertyType::Array || Properties[Indices].Type != EAlembicPropertyType::Array ||
            Properties[Indices].DataType != EAlembicDataType::UInt32 || Properties[Indices].Extent != 1)
        {
            return false;
        }

        OutParam.Values  = Values;
        OutParam.Indices = Indices;
    }
    else
    {
        return false;
    }

    OutParam.Property = Property;
    OutParam.Scope    = GetGeometryScope(Properties[OutParam.Values].MetaData);

    const FString ArrayExtent = Properties[OutParam.Values].MetaData.Get(FString(TEXT("arrayExtent")));
    OutParam.ArrayExtent = ArrayExtent.IsEmpty() ? 1 : static_cast<uint32>(std::strtoul(StringCast<ANSICHAR>(*ArrayExtent).Get(), nullptr, 10));
    return true;
}

uint32 FAlembicArchive::GetNumSamples(const FAlembicGeomParam& Param) const
{
    const uint32 Values = Param.Values >= 0 ? Properties[Param.Values].NumSamples : 0;
    return Param.Indices >= 0 ? Math::Max(Values, Properties[Param.Indices].NumSamples) : Values;
}

bool FAlembicArchive::ReadGeomParam(const FAlembicGeomParam& Param, uint32 Sample, EAlembicDataType Type, TArray64<uint8>& OutValues, TArray<uint32>& OutIndices, FString& OutError) const
{
    OutIndices.Clear();
    TArray<uint64> Dimensions;
    if (Param.Values < 0 || !ReadSampleAs(Param.Values, Sample, Type, OutValues, Dimensions, OutError))
    {
        OutError = Param.Values < 0 ? FString(TEXT("the geometry parameter has no values")) : OutError;
        return false;
    }

    if (Param.Indices >= 0)
    {
        return ReadValues(Param.Indices, Sample, OutIndices, Dimensions, OutError);
    }

    const uint64 Count = static_cast<uint64>(OutValues.Size()) / (static_cast<uint64>(GetDataTypeSize(Type)) * Math::Max<uint64>(Properties[Param.Values].Extent, 1));
    OutIndices.Resize(static_cast<int32>(Count));
    for (int32 Index = 0; Index < OutIndices.Size(); ++Index)
    {
        OutIndices[Index] = static_cast<uint32>(Index);
    }

    return true;
}

bool FAlembicArchive::ReadExpandedGeomParam(const FAlembicGeomParam& Param, uint32 Sample, EAlembicDataType Type, TArray64<uint8>& OutValues, FString& OutError) const
{
    TArray64<uint8> Values;
    TArray<uint32> Indices;
    if (!ReadGeomParam(Param, Sample, Type, Values, Indices, OutError))
    {
        return false;
    }

    if (Param.Indices < 0 || Indices.IsEmpty())
    {
        OutValues = ::Move(Values);
        return true;
    }

    const uint64 ValueSize = static_cast<uint64>(GetDataTypeSize(Type)) * Math::Max<uint64>(Properties[Param.Values].Extent, 1);
    const uint64 Count     = static_cast<uint64>(Values.Size()) / ValueSize;
    OutValues.Resize(static_cast<int64>(static_cast<uint64>(Indices.Size()) * ValueSize));
    for (int32 Index = 0; Index < Indices.Size(); ++Index)
    {
        if (Indices[Index] >= Count)
        {
            OutError = FString::Printf(TEXT("'%s' has index %u at %d, past its %llu values"), *GetPropertyPath(Param.Property), Indices[Index], Index, Count);
            OutValues.Clear();
            return false;
        }

        Memory::Memcpy(OutValues.Data() + static_cast<uint64>(Index) * ValueSize, Values.Data() + static_cast<uint64>(Indices[Index]) * ValueSize, ValueSize);
    }

    return true;
}
