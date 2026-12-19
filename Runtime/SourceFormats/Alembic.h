#pragma once
#include "Core/Containers/Set.h"
#include "Core/Containers/UniquePtr.h"
#include "SourceFormats/Ogawa.h"

#include <limits>

// Alembic's plain data types, numbered as property headers write them
enum class EAlembicDataType : uint8
{
    Bool       = 0,
    UInt8      = 1,
    Int8       = 2,
    UInt16     = 3,
    Int16      = 4,
    UInt32     = 5,
    Int32      = 6,
    UInt64     = 7,
    Int64      = 8,
    Float16    = 9,
    Float32    = 10,
    Float64    = 11,
    String     = 12,
    WideString = 13,
};

enum class EAlembicPropertyType : uint8
{
    /** @brief A property that holds other properties */
    Compound = 0,

    /** @brief A property whose samples are one value of Extent elements each */
    Scalar   = 1,

    /** @brief A property whose samples are arrays of any length of values of Extent elements each */
    Array    = 2,
};

enum class EAlembicTimeSamplingType : uint8
{
    /** @brief One sample every time per cycle from the first time */
    Uniform = 0,

    /** @brief The stored times repeated every time per cycle */
    Cyclic  = 1,

    /** @brief Every sample's time written out */
    Acyclic = 2,
};

// An object's or a property's metadata, Alembic's "key=value;key=value" string as its keys and values in the order written
class SOURCEFORMATS_API FAlembicMetaData
{
public:
    /** @brief Parse a metadata string as Alembic does: pairs split at ';' and each at its first '=', the first value of a repeated key
     *  kept, and the rest of the string ignored from a pair without '=' on */
    NODISCARD static FAlembicMetaData Parse(const uint8* Bytes, uint64 Size);

    /** @brief The value of Key, or nullptr when it's missing */
    NODISCARD const FString* Find(const FString& Key) const;

    /** @brief The value of Key, empty when it's missing, as Alembic reads a missing key */
    NODISCARD FString Get(const FString& Key) const;

    void Set(const FString& Key, const FString& Value);

    /** @brief Add the keys of Other this doesn't have, as layering merges an object's metadata */
    void AddMissing(const FAlembicMetaData& Other);

    NODISCARD FORCEINLINE int32 Num() const
    {
        return Keys.Size();
    }

    NODISCARD FORCEINLINE bool IsEmpty() const
    {
        return Keys.IsEmpty();
    }

    NODISCARD FORCEINLINE const FString& GetKey(int32 Index) const
    {
        return Keys[Index];
    }

    NODISCARD FORCEINLINE const FString& GetValue(int32 Index) const
    {
        return Values[Index];
    }

private:
    TArray<FString> Keys;
    TArray<FString> Values;
};

// A sample of a time sampling, by its index and its time in seconds
struct FAlembicSampleTime
{
    uint32 Index = 0;
    double Time  = 0.0;
};

// When a property's samples fall: uniform, cyclic or acyclic, with the stored times and the time per cycle, all in seconds
class SOURCEFORMATS_API FAlembicTimeSampling
{
public:
    /** @brief The time per cycle Alembic writes for an acyclic time sampling */
    static constexpr double AcyclicTimePerCycle = std::numeric_limits<double>::max() / 32.0;

    /** @brief How close a time must be to a sample's to count as that sample, and how close two times per cycle must be to be equal */
    static constexpr double TimeTolerance  = 1.0e-5;
    static constexpr double CycleTolerance = 1.0e-9;

    /** @brief One sample a second from 0, the time sampling every archive has at index 0 */
    FAlembicTimeSampling();

    /** @brief Set a time sampling as written: acyclic for AcyclicTimePerCycle, else uniform for one stored time and cyclic for more;
     *  false with the reason for one Alembic refuses, such as times that don't increase or a cycle shorter than its times */
    bool Set(double InTimePerCycle, TArray<double>&& InTimes, FString& OutError);

    /** @brief The time of a sample; an acyclic sampling's samples past its stored times take its last time */
    NODISCARD double GetSampleTime(uint32 Index) const;

    /** @brief The last sample at or before Time, the first at or after it, and the nearest to it, of NumSamples samples, as Alembic
     *  finds them: a time within TimeTolerance of a sample's counts as that sample, and times outside the samples take the first or
     *  the last */
    NODISCARD FAlembicSampleTime GetFloorSample(double Time, uint32 NumSamples) const;
    NODISCARD FAlembicSampleTime GetCeilSample(double Time, uint32 NumSamples) const;
    NODISCARD FAlembicSampleTime GetNearSample(double Time, uint32 NumSamples) const;

    /** @brief Whether two time samplings are the same, as layering compares them: the type, the times per cycle within CycleTolerance
     *  and the stored times exactly */
    NODISCARD bool operator==(const FAlembicTimeSampling& Other) const;

    NODISCARD FORCEINLINE EAlembicTimeSamplingType GetType() const
    {
        return Type;
    }

    /** @brief The time per cycle, which is AcyclicTimePerCycle for an acyclic sampling */
    NODISCARD FORCEINLINE double GetTimePerCycle() const
    {
        return TimePerCycle;
    }

    /** @brief The stored times: the first sample's for uniform, one cycle's for cyclic, every sample's for acyclic */
    NODISCARD FORCEINLINE const TArray<double>& GetTimes() const
    {
        return Times;
    }

private:
    EAlembicTimeSamplingType Type         = EAlembicTimeSamplingType::Uniform;
    double                   TimePerCycle = 1.0;
    TArray<double>           Times;
};

// Where a layer holds an object, a compound property or a property's samples
struct FAlembicSource
{
    int32       Layer = 0;
    FOgawaChild Group;
};

// A property as its header describes it, merged over the layers that have it
struct FAlembicProperty
{
    FString              Name;
    EAlembicPropertyType Type = EAlembicPropertyType::Compound;

    /** @brief A scalar or array property's values: their type and how many of it each holds, such as 3 for a point */
    EAlembicDataType DataType = EAlembicDataType::Bool;
    uint8            Extent   = 0;

    /** @brief Whether every sample holds exactly one value, which every scalar property and some array properties do */
    bool bScalarLike = false;

    /** @brief Whether every sample of an array property holds the same number of values */
    bool bHomogeneous = false;

    /** @brief The number of samples, the first that differs from sample 0 and the last that differs from the one before it, which
     *  are both 0 for a property whose samples are all the same */
    uint32 NumSamples        = 0;
    uint32 FirstChangedIndex = 0;
    uint32 LastChangedIndex  = 0;

    /** @brief The archive's time sampling its samples fall on */
    int32 TimeSampling = 0;

    FAlembicMetaData MetaData;

    /** @brief The object it belongs to, its compound property, -1 for an object's top compound, and a compound's properties */
    int32         Object = -1;
    int32         Parent = -1;
    TArray<int32> Children;

    /** @brief Where a scalar or array property's samples are, in the strongest layer that has it */
    FAlembicSource Source;
};

// An object of the archive, merged over the layers that have it
struct FAlembicObject
{
    FString          Name;
    FString          FullName;
    FAlembicMetaData MetaData;

    /** @brief Its parent, -1 for the archive's top object, its children, and its top compound property */
    int32         Parent = -1;
    TArray<int32> Children;
    int32         Properties = -1;

    /** @brief The hashes the writer keeps of its properties and of its children, which only an object one layer has keeps */
    bool  bHashes            = false;
    uint8 PropertiesHash[16] = {};
    uint8 ChildrenHash[16]   = {};
};

// One file of an archive: its Ogawa archive and what its root group holds
struct FAlembicLayer
{
    FString                      Filename;
    TUniquePtr<FOgawaArchive>    Archive;
    int32                        FileVersion    = 0;
    int32                        LibraryVersion = 0;
    FAlembicMetaData             MetaData;
    TArray<FAlembicTimeSampling> TimeSamplings;
    TArray<uint32>               MaxSamples;
    TArray<FAlembicMetaData>     IndexedMetaData;
    FOgawaChild                  Top;

    /** @brief Each of its time samplings' index among the archive's */
    TArray<int32> ArchiveTimeSamplings;
};

// The archive information Alembic's writers record in its metadata
struct FAlembicArchiveInfo
{
    FString Application;
    FString AlembicVersion;
    FString DateWritten;
    FString Description;

    /** @brief The frame rate the writing application ran at, 0 when it isn't recorded */
    double FramesPerSecond = 0.0;

    /** @brief The Alembic library version that wrote it, such as 10803 for 1.8.3 */
    int32 LibraryVersion = 0;
};

// An Alembic archive of the Ogawa back end, or several layered as Alembic 1.7 layers them, read to its objects, their properties'
// headers and its time samplings; samples are read from the files when they're asked for, so archives of any size can be read
class SOURCEFORMATS_API FAlembicArchive : public FNonCopyable
{
public:
    /** @brief The stored sample a sample reads, as the first and last changed samples share samples that repeat, and the number stored */
    NODISCARD static uint32 GetStoredSample(const FAlembicProperty& Property, uint32 Sample);
    NODISCARD static uint32 GetNumStoredSamples(const FAlembicProperty& Property);

    FAlembicArchive();
    ~FAlembicArchive();

    /** @brief Open an archive; false with the reason for a file that isn't an Alembic archive or that's damaged */
    bool Open(const FString& Filename, FString& OutError);

    /** @brief Open archives as layers of one, the strongest first: objects and compound properties of the same name merge, a scalar or
     *  array property is the strongest layer's, and "prune" and "replace" metadata of "1" remove or replace what weaker layers hold */
    bool Open(const TArray<FString>& Filenames, FString& OutError);

    /** @brief An object by its full name, such as "/Cube/CubeShape", a child of an object by name, or a property of a compound by name;
     *  -1 when there's none */
    NODISCARD int32 FindObject(const FString& FullName) const;
    NODISCARD int32 FindChild(int32 Object, const FString& Name) const;
    NODISCARD int32 FindProperty(int32 Compound, const FString& Name) const;

    /** @brief The time of the archive's first and last samples, as Alembic finds them from its time samplings and their sample counts;
     *  false for an archive without samples */
    bool GetStartAndEndTime(double& OutStart, double& OutEnd) const;

    NODISCARD FAlembicArchiveInfo GetInfo() const;

    /** @brief The archive's metadata, its layers' joined with " , " where they share a key */
    NODISCARD FORCEINLINE const FAlembicMetaData& GetMetaData() const
    {
        return MetaData;
    }

    /** @brief The objects, the top one first, and the properties */
    NODISCARD FORCEINLINE int32 GetNumObjects() const
    {
        return Objects.Size();
    }

    NODISCARD FORCEINLINE const FAlembicObject& GetObjectAt(int32 Index) const
    {
        return Objects[Index];
    }

    NODISCARD FORCEINLINE int32 GetNumProperties() const
    {
        return Properties.Size();
    }

    NODISCARD FORCEINLINE const FAlembicProperty& GetProperty(int32 Index) const
    {
        return Properties[Index];
    }

    /** @brief The time samplings, with the most samples any property has on each */
    NODISCARD FORCEINLINE int32 GetNumTimeSamplings() const
    {
        return TimeSamplings.Size();
    }

    NODISCARD FORCEINLINE const FAlembicTimeSampling& GetTimeSampling(int32 Index) const
    {
        return TimeSamplings[Index];
    }

    NODISCARD FORCEINLINE uint32 GetMaxSamples(int32 Index) const
    {
        return MaxSamples[Index];
    }

    NODISCARD FORCEINLINE int32 GetNumLayers() const
    {
        return Layers.Size();
    }

    NODISCARD FORCEINLINE const FAlembicLayer& GetLayer(int32 Index) const
    {
        return Layers[Index];
    }

    /** @brief The newest Alembic library version among the layers */
    NODISCARD FORCEINLINE int32 GetLibraryVersion() const
    {
        return LibraryVersion;
    }

    NODISCARD FORCEINLINE const TArray<FString>& GetWarnings() const
    {
        return Warnings;
    }

private:
    bool ReadLayer(FAlembicLayer& Layer, FString& OutError);
    void MergeLayers();
    bool ReadObjects(FString& OutError);
    bool ReadCompound(int32 Compound, const TArray<FAlembicSource>& Sources, FString& OutError);
    bool ReadObjectHeaders(const FAlembicSource& Source, TArray<FOgawaChild>& OutGroups, TArray<FAlembicObject>& OutHeaders, FAlembicObject& InOutObject, FString& OutError);
    bool ReadPropertyHeaders(const FAlembicSource& Source, TArray<FOgawaChild>& OutGroups, TArray<FAlembicProperty>& OutHeaders, FString& OutError);
    bool Visit(const FAlembicSource& Source, FString& OutError);

    TArray<FAlembicLayer>        Layers;
    TArray<FAlembicObject>       Objects;
    TArray<FAlembicProperty>     Properties;
    TArray<FAlembicTimeSampling> TimeSamplings;
    TArray<uint32>               MaxSamples;
    FAlembicMetaData             MetaData;
    int32                        LibraryVersion = 0;
    TArray<TSet<uint64>>         VisitedGroups;
    TArray<FString>              Warnings;
};
