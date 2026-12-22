#pragma once
#include "Core/Containers/Map.h"
#include "Core/Containers/Set.h"
#include "Core/Containers/UniquePtr.h"
#include "Core/Memory/Memory.h"
#include "FormatAlembic/Ogawa.h"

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

// Where a geometry parameter's values apply, as its "geoScope" metadata says: once, per face, per vertex (varying and vertex) or per face
// corner
enum class EAlembicGeometryScope : uint8
{
    Constant    = 0,
    Uniform     = 1,
    Varying     = 2,
    Vertex      = 3,
    FaceVarying = 4,
    Unknown     = 5,
};

// Which sample a time selects: the last at or before it, the first at or after it, or the nearest
enum class EAlembicSampleSelect : uint8
{
    Floor = 0,
    Ceil  = 1,
    Near  = 2,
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
class FORMATALEMBIC_API FAlembicMetaData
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
    NODISCARD int32 FindKey(const FString& Key) const;

    /** @brief Add a key this doesn't have */
    void Add(const FString& Key, const FString& Value);

    TArray<FString> Keys;
    TArray<FString> Values;

    /** @brief Where each key is, once there are too many to search one by one */
    TMap<FString, int32> Indices;
};

// A sample of a time sampling, by its index and its time in seconds
struct FAlembicSampleTime
{
    uint32 Index = 0;
    double Time  = 0.0;
};

// When a property's samples fall: uniform, cyclic or acyclic, with the stored times and the time per cycle, all in seconds
class FORMATALEMBIC_API FAlembicTimeSampling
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
    FAlembicMetaData MetaData;

    /** @brief Its parent, -1 for the archive's top object, its children, and its top compound property */
    int32         Parent = -1;
    TArray<int32> Children;
    int32         Properties = -1;

    /** @brief For an object marked "isInstance", the object its ".instanceSource" names, which it reads in its place; -1 otherwise, when
     *  the source can't be found, and when the source holds the instance */
    int32 InstanceSource = -1;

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

// A stored sample's key: the 16-byte hash its writer stored with it, which equal samples share, the number of bytes of its values, and
// the data block it's read from, which the writer shares between equal samples, so either identifies the sample's contents
struct FAlembicSampleKey
{
    uint8  Digest[16] = {};
    uint64 Size       = 0;
    int32  Layer      = 0;
    uint64 Offset     = 0;
};

// A geometry parameter, such as UVs, normals or an arbitrary attribute: an array property of values, or a compound of ".vals" and
// ".indices" into them, with where its values apply and how many values make an element
struct FAlembicGeomParam
{
    int32                 Property    = -1;
    int32                 Values      = -1;
    int32                 Indices     = -1;
    EAlembicGeometryScope Scope       = EAlembicGeometryScope::Constant;
    uint32                ArrayExtent = 1;
};

// The data type a C++ type reads as
template<typename ValueType>
struct TAlembicDataType;

template<> struct TAlembicDataType<bool>   { static constexpr EAlembicDataType Value = EAlembicDataType::Bool; };
template<> struct TAlembicDataType<uint8>  { static constexpr EAlembicDataType Value = EAlembicDataType::UInt8; };
template<> struct TAlembicDataType<int8>   { static constexpr EAlembicDataType Value = EAlembicDataType::Int8; };
template<> struct TAlembicDataType<uint16> { static constexpr EAlembicDataType Value = EAlembicDataType::UInt16; };
template<> struct TAlembicDataType<int16>  { static constexpr EAlembicDataType Value = EAlembicDataType::Int16; };
template<> struct TAlembicDataType<uint32> { static constexpr EAlembicDataType Value = EAlembicDataType::UInt32; };
template<> struct TAlembicDataType<int32>  { static constexpr EAlembicDataType Value = EAlembicDataType::Int32; };
template<> struct TAlembicDataType<uint64> { static constexpr EAlembicDataType Value = EAlembicDataType::UInt64; };
template<> struct TAlembicDataType<int64>  { static constexpr EAlembicDataType Value = EAlembicDataType::Int64; };
template<> struct TAlembicDataType<float>  { static constexpr EAlembicDataType Value = EAlembicDataType::Float32; };
template<> struct TAlembicDataType<double> { static constexpr EAlembicDataType Value = EAlembicDataType::Float64; };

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
class FORMATALEMBIC_API FAlembicArchive : public FNonCopyable
{
public:
    /** @brief The stored sample a sample reads, as the first and last changed samples share samples that repeat, and the number stored */
    NODISCARD static uint32 GetStoredSample(const FAlembicProperty& Property, uint32 Sample);
    NODISCARD static uint32 GetNumStoredSamples(const FAlembicProperty& Property);

    /** @brief The bytes of one value of a data type, 0 for strings */
    NODISCARD static uint32 GetDataTypeSize(EAlembicDataType Type);

    /** @brief A geometry parameter's scope from its "geoScope" metadata, constant when there's none */
    NODISCARD static EAlembicGeometryScope GetGeometryScope(const FAlembicMetaData& MetaData);

    /** @brief Convert Count values of one numeric data type to another, as Alembic converts them: clamped to the new type's range, a
     *  float truncated to an integer, a value that isn't a number becoming 0 as an integer, and anything not 0 becoming 1 as a bool */
    static void ConvertValues(const uint8* From, EAlembicDataType FromType, uint8* To, EAlembicDataType ToType, uint64 Count);

    FAlembicArchive();
    ~FAlembicArchive();

    /** @brief Open an archive; false with the reason for a file that isn't an Alembic archive or that's damaged */
    bool Open(const FString& Filename, FString& OutError);

    /** @brief Open archives as layers of one, the strongest first: objects and compound properties of the same name merge, a scalar or
     *  array property is the strongest layer's, and "prune" and "replace" metadata of "1" remove or replace what weaker layers hold */
    bool Open(const TArray<FString>& Filenames, FString& OutError);

    /** @brief An object's full name, such as "/Cube/CubeShape", and "/" for the top one */
    NODISCARD FString GetFullName(int32 Object) const;

    /** @brief An object by its full name, a child of an object by name, or a property of a compound by name; -1 when there's none */
    NODISCARD int32 FindObject(const FString& FullName) const;
    NODISCARD int32 FindChild(int32 Object, const FString& Name) const;
    NODISCARD int32 FindProperty(int32 Compound, const FString& Name) const;

    /** @brief The time of the archive's first and last samples, as Alembic finds them from its time samplings and their sample counts;
     *  false for an archive without samples */
    bool GetStartAndEndTime(double& OutStart, double& OutEnd) const;

    NODISCARD FAlembicArchiveInfo GetInfo() const;

    /** @brief The sample of a scalar or array property a time selects through its time sampling, clamped to its samples */
    NODISCARD uint32 GetSampleAt(int32 Property, double Time, EAlembicSampleSelect Select) const;

    /** @brief A sample's key; samples past the last read the last, as samples are clamped everywhere below */
    bool ReadSampleKey(int32 Property, uint32 Sample, FAlembicSampleKey& OutKey, FString& OutError) const;

    /** @brief A numeric sample's values as stored, each of the property's extent of elements, and its dimensions, whose product is the
     *  number of values: 1 for a scalar property, one per rank for an array property; false with the reason for a damaged sample */
    bool ReadSample(int32 Property, uint32 Sample, TArray64<uint8>& OutBytes, TArray<uint64>& OutDimensions, FString& OutError) const;

    /** @brief A numeric sample's values converted to another numeric data type, as ConvertValues converts them */
    bool ReadSampleAs(int32 Property, uint32 Sample, EAlembicDataType Type, TArray64<uint8>& OutBytes, TArray<uint64>& OutDimensions, FString& OutError) const;

    /** @brief A string or wide string sample's strings, the property's extent of them for each value, and its dimensions */
    bool ReadStrings(int32 Property, uint32 Sample, TArray<FString>& OutStrings, TArray<uint64>& OutDimensions, FString& OutError) const;

    /** @brief A property as a geometry parameter: an array property, or a compound of a ".vals" array and a ".indices" array of uint32;
     *  false for anything else */
    bool GetGeomParam(int32 Property, FAlembicGeomParam& OutParam) const;

    /** @brief A geometry parameter's samples, the most of its values' and its indices' */
    NODISCARD uint32 GetNumSamples(const FAlembicGeomParam& Param) const;

    /** @brief A geometry parameter's values converted to Type and its indices into them, which count up from 0 for one that isn't
     *  indexed; its values and indices each clamp the sample to their own samples */
    bool ReadGeomParam(const FAlembicGeomParam& Param, uint32 Sample, EAlembicDataType Type, TArray64<uint8>& OutValues, TArray<uint32>& OutIndices, FString& OutError) const;

    /** @brief A geometry parameter's values converted to Type and expanded through its indices, one value per index, or as stored when
     *  it isn't indexed or its indices are empty; false with the reason for an index past the values */
    bool ReadExpandedGeomParam(const FAlembicGeomParam& Param, uint32 Sample, EAlembicDataType Type, TArray64<uint8>& OutValues, FString& OutError) const;

    /** @brief A numeric sample's values as ValueType, each value's extent of elements in turn */
    template<typename ValueType>
    bool ReadValues(int32 Property, uint32 Sample, TArray<ValueType>& OutValues, TArray<uint64>& OutDimensions, FString& OutError) const
    {
        TArray64<uint8> Bytes;
        OutValues.Clear();
        if (!ReadSampleAs(Property, Sample, TAlembicDataType<ValueType>::Value, Bytes, OutDimensions, OutError))
        {
            return false;
        }

        // A sample of more values than an array of them counts is refused, as no geometry this reads holds one
        const int64 NumValues = Bytes.Size() / static_cast<int64>(sizeof(ValueType));
        if (NumValues > static_cast<int64>(TNumericLimits<int32>::Max()))
        {
            OutError = FString::Printf(TEXT("a sample of %lld values is more than an array of them holds"), NumValues);
            return false;
        }

        OutValues.Resize(static_cast<int32>(NumValues));
        if (!Bytes.IsEmpty())
        {
            Memory::Memcpy(OutValues.Data(), Bytes.Data(), static_cast<uint64>(Bytes.Size()));
        }

        return true;
    }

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
    void AddWarning(FString&& Warning);
    bool ReadLayer(FAlembicLayer& Layer, FString& OutError);
    void MergeLayers();
    bool ReadObjects(TArray<TSet<uint64>>& InOutVisitedGroups, FString& OutError);
    bool ReadCompound(int32 Compound, const TArray<FAlembicSource>& Sources, TArray<TSet<uint64>>& InOutVisitedGroups, FString& OutError);
    bool ReadObjectHeaders(const FAlembicSource& Source, TArray<FOgawaChild>& OutGroups, TArray<FAlembicObject>& OutHeaders, FAlembicObject& InOutObject, FString& OutError);
    bool ReadPropertyHeaders(const FAlembicSource& Source, TArray<FOgawaChild>& OutGroups, TArray<FAlembicProperty>& OutHeaders, FString& OutError);
    void FindInstances();
    void CutInstanceCircles();
    NODISCARD int32 FindInstanceSource(int32 Object, int32 Depth, TArray<int32>& InOutSources) const;
    NODISCARD int32 FindInstancePath(const FString& Path, int32 Depth, TArray<int32>& InOutSources) const;
    bool FindSampleBlocks(int32 Property, uint32 Sample, FOgawaChild& OutData, FOgawaChild& OutDimensions, FString& OutError) const;
    bool ReadDimensions(int32 Property, const FOgawaChild& Dimensions, uint64 NumValues, TArray<uint64>& OutDimensions, FString& OutError) const;
    NODISCARD FString GetPropertyPath(int32 Property) const;

    TArray<FAlembicLayer>        Layers;
    TArray<FAlembicObject>       Objects;
    TArray<FAlembicProperty>     Properties;
    TArray<FAlembicTimeSampling> TimeSamplings;
    TArray<uint32>               MaxSamples;
    FAlembicMetaData             MetaData;
    int32                        LibraryVersion = 0;
    TArray<FString>              Warnings;
    int32                        NumWarnings    = 0;

    /** @brief The children by name of the objects with many */
    TMap<int32, TMap<FString, int32>> ChildIndices;
};
