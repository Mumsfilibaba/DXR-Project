#include "Core/Containers/Map.h"
#include "Core/Containers/Pair.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Filesystem/File.h"
#include "Core/Json/Json.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Tasks/ParallelFor.h"
#include "Core/Tasks/TaskGraph.h"
#include "Core/Threading/Atomic/AtomicInt.h"
#include "FormatNanoVDB/NanoVDBWriter.h"
#include "AssetCore/PointCloudAsset.h"
#include "AssetCore/VolumeAsset.h"
#include "AssetCore/VolumeAssetFactory.h"
#include "FormatOpenVDB/OpenVDB.h"

#include <limits>

// How much memory a sequence's frames in flight may take, each counted at four times its file's bytes: the trees it's read into and the
// NanoVDB buffers written from them
static constexpr int64 SEQUENCE_MEMORY_BUDGET    = int64(4) << 30;
static constexpr int64 FRAME_BYTES_PER_FILE_BYTE = 4;

static constexpr const CHAR_T* PRECISION_NAMES[] = { TEXT("Float"), TEXT("Fp4"), TEXT("Fp8"), TEXT("Fp16"), TEXT("FpN") };

// The import's settings: how floats are stored, as floats or quantized, and FpN's tolerance, below 0 for NanoVDB's default by grid class
static bool ReadSettings(const FJsonValue& Settings, FNanoVDBOptions& OutOptions, FString& OutError)
{
    OutOptions = FNanoVDBOptions();
    const FJsonValue* Precision = Settings.IsObject() ? Settings.Find(TEXT("Precision")) : nullptr;
    const FJsonValue* Tolerance = Settings.IsObject() ? Settings.Find(TEXT("Tolerance")) : nullptr;
    if (Precision)
    {
        const FString Name  = Precision->GetStringOr(TEXT(""));
        int32         Found = -1;
        for (int32 Index = 0; Index < static_cast<int32>(sizeof(PRECISION_NAMES) / sizeof(PRECISION_NAMES[0])); ++Index)
        {
            Found = Name == PRECISION_NAMES[Index] ? Index : Found;
        }

        if (Found < 0)
        {
            OutError = FString::Printf(TEXT("the precision '%s' isn't one of Float, Fp4, Fp8, Fp16 and FpN"), *Name);
            return false;
        }

        OutOptions.Precision = static_cast<ENanoVDBPrecision>(Found);
    }

    OutOptions.Tolerance = Tolerance ? static_cast<float>(Tolerance->GetDoubleOr(-1.0)) : -1.0f;
    return true;
}

// A grid's unique name as OpenVDB shows it, a second grid of a name as "name[1]"
static FString GetDisplayName(const FString& UniqueName)
{
    const int32 Separator = UniqueName.IsEmpty() ? -1 : UniqueName.FindChar(OpenVDB::UniqueNameSeparator);
    if (Separator < 0)
    {
        return UniqueName;
    }

    return UniqueName.SubString(0, Separator) + TEXT("[") + UniqueName.SubString(Separator + 1, UniqueName.Length() - Separator - 1) + TEXT("]");
}

// The Grids setting's names, the grids an import takes, none for every grid
static bool ReadGridNames(const FJsonValue& Settings, TArray<FString>& OutNames, FString& OutError)
{
    OutNames.Clear();
    const FJsonValue* Grids  = Settings.IsObject() ? Settings.Find(TEXT("Grids")) : nullptr;
    bool              bNames = !Grids || Grids->IsArray();
    for (int32 Index = 0; bNames && Grids && Index < Grids->Num(); ++Index)
    {
        FString Name;
        bNames = (*Grids)[Index].TryGetString(Name) && !Name.IsEmpty();
        OutNames.AddUnique(Name);
    }

    if (!bNames)
    {
        OutError = FString(TEXT("Grids isn't a list of grid names"));
    }

    return bNames;
}

// A grid the Grids setting takes: every grid when it names none, else each it names, by its name or, one of several of a name, as "name[1]"
static bool IsGridTaken(const FOpenVDBGridInfo& Grid, const TArray<FString>& Names)
{
    return Names.IsEmpty() || Names.Contains(Grid.Name) || Names.Contains(GetDisplayName(Grid.UniqueName));
}

// A grid as the volume asset records it: its class, value type and vector type, and its active voxels and their bounds counted from its
// tree, a grid that shares another's tree counting that one
static FVolumeGridDesc MakeGridDesc(const FOpenVDBGridInfo& Grid, const FOpenVDBTree& Tree)
{
    FVolumeGridDesc Desc;
    Desc.Name      = GetDisplayName(Grid.UniqueName);
    Desc.GridClass = OpenVDB::GetString(OpenVDB::FindMetadata(Grid.Metadata, TEXT("class")), FString(TEXT("unknown")));
    Desc.ValueType = Tree.ValueType;
    Desc.VectorType = OpenVDB::GetString(OpenVDB::FindMetadata(Grid.Metadata, TEXT("vector_type")), FString(TEXT("invariant")));
    Desc.bHalf     = Grid.bSaveFloatAsHalf;
    OpenVDB::CountActiveVoxels(Tree, Desc.NumVoxels, Desc.BoundsMin, Desc.BoundsMax);
    return Desc;
}

// What a grid holds: voxels, which a volume holds as NanoVDB; points, which a point cloud holds; or a point index grid's indices into points
// kept elsewhere, which neither holds
enum class EVolumeGridKind : uint8
{
    Voxels,
    Points,
    PointIndices,
};

static EVolumeGridKind GetGridKind(const FOpenVDBGridInfo& Grid)
{
    FString       ValueType;
    TArray<int32> Log2Dims;
    OpenVDB::ParseGridType(Grid.GridType, ValueType, Log2Dims);
    return ValueType == TEXT("ptdataidx32") ? EVolumeGridKind::Points : ValueType == TEXT("ptidx32") ? EVolumeGridKind::PointIndices : EVolumeGridKind::Voxels;
}

// The assets a file imports as: a volume for the voxel grids it takes, or for a file of none, and a point cloud for its point grids; which
// of the Grids setting's names a grid of it has, and the grids it has, for a name none has to be said of; false for a file that can't be
// opened
static bool FindAssetKinds(const FString& SourcePath, const TArray<FString>& Names, bool& bOutVolume, bool& bOutPoints, TArray<bool>& OutFound, FString& OutGrids)
{
    FOpenVDBFile Source;
    FString      Error;
    bOutVolume = false;
    bOutPoints = false;
    OutFound.Reset(Names.Size(), false);
    OutGrids.Clear();
    if (!Source.Open(SourcePath, Error))
    {
        return false;
    }

    for (const FOpenVDBGridInfo& Grid : Source.GetGrids())
    {
        const FString Display = GetDisplayName(Grid.UniqueName);
        OutGrids += (OutGrids.IsEmpty() ? TEXT("'") : TEXT(", '")) + Display + TEXT("'");
        for (int32 Index = 0; Index < Names.Size(); ++Index)
        {
            OutFound[Index] = OutFound[Index] || Names[Index] == Grid.Name || Names[Index] == Display;
        }

        bOutVolume = bOutVolume || (IsGridTaken(Grid, Names) && GetGridKind(Grid) == EVolumeGridKind::Voxels);
        bOutPoints = bOutPoints || (IsGridTaken(Grid, Names) && GetGridKind(Grid) == EVolumeGridKind::Points);
    }

    bOutVolume = bOutVolume || !bOutPoints;
    return true;
}

// A component of a value set from a number, as the type stores it
static void SetComponent(EPointAttributeType Type, double Number, uint8* OutComponent)
{
    switch (Type)
    {
        case EPointAttributeType::Bool:   OutComponent[0] = Number != 0.0 ? 1 : 0; break;
        case EPointAttributeType::Int8:   { const int8 Value = static_cast<int8>(Number); Memory::Memcpy(OutComponent, &Value, sizeof(Value)); break; }
        case EPointAttributeType::Int16:  { const int16 Value = static_cast<int16>(Number); Memory::Memcpy(OutComponent, &Value, sizeof(Value)); break; }
        case EPointAttributeType::Int32:  { const int32 Value = static_cast<int32>(Number); Memory::Memcpy(OutComponent, &Value, sizeof(Value)); break; }
        case EPointAttributeType::String: { const uint32 Value = static_cast<uint32>(Number); Memory::Memcpy(OutComponent, &Value, sizeof(Value)); break; }
        case EPointAttributeType::Int64:  { const int64 Value = static_cast<int64>(Number); Memory::Memcpy(OutComponent, &Value, sizeof(Value)); break; }
        case EPointAttributeType::Float:  { const float Value = static_cast<float>(Number); Memory::Memcpy(OutComponent, &Value, sizeof(Value)); break; }
        case EPointAttributeType::Double: Memory::Memcpy(OutComponent, &Number, sizeof(Number)); break;
        default: break;
    }
}

// An attribute of a point grid as the cloud gathers it over the leaves: its name, its type and codec, its values per point, and the type and
// components it decodes to, from the first leaf that has it, and whether it's left out
struct FPointGridAttribute
{
    FOpenVDBPointAttribute Attribute;
    int32                  Stride     = 1;
    EPointAttributeType    Type       = EPointAttributeType::Float;
    int32                  Components = 1;
    bool                   bDropped   = false;
};

// What a descriptor's names and numbers stand for, the first of a name counting: its attributes and its groups by index, the attributes that
// hold groups, eight each, in order, and its strings by the values that stand for them
struct FPointGridNames
{
    TMap<FString, int32>  Attributes;
    TMap<FString, int32>  Groups;
    TArray<int32>         GroupArrays;
    TMap<uint32, FString> Strings;
};

static FPointGridNames GetPointGridNames(const FOpenVDBPointDescriptor& Descriptor)
{
    FPointGridNames Names;
    for (int32 Index = 0; Index < Descriptor.Attributes.Size(); ++Index)
    {
        const FOpenVDBPointAttribute& Attribute = Descriptor.Attributes[Index];
        if (!Names.Attributes.Contains(Attribute.Name))
        {
            Names.Attributes.Add(Attribute.Name, Index);
        }

        if (Attribute.Codec == TEXT("grp"))
        {
            Names.GroupArrays.Add(Index);
        }
    }

    for (int32 Index = 0; Index < Descriptor.Groups.Size(); ++Index)
    {
        if (!Names.Groups.Contains(Descriptor.Groups[Index].Name))
        {
            Names.Groups.Add(Descriptor.Groups[Index].Name, Index);
        }
    }

    Names.Strings = OpenVDB::GetPointStrings(Descriptor);
    return Names;
}

// A point data grid as a cloud of a point cloud asset: its leaves' points in buffer order, P in world space through the grid's transform as
// floats, then each attribute any leaf has, a leaf without one taking its descriptor's default for it or else 0, every leaf's strings
// gathered into one list, then each group as a bool per point. An attribute whose type, codec or stride differs between leaves, that has no
// constant stride, or whose stride or names no cloud holds is left out with a warning
static bool WritePointCloud(const FOpenVDBFile& Source, int32 Index, FPointCloudWriter& Writer, bool& bOutStarted, TArray<FString>& OutWarnings, FString& OutError)
{
    TRACE_SCOPE(TEXT("Volume: point grid"));
    bOutStarted = false;
    OutError.Clear();
    const FString     Name = GetDisplayName(Source.GetGrids()[Index].UniqueName);
    FOpenVDBTransform Transform;
    FOpenVDBTree      Tree;
    FOpenVDBPoints    Points;
    if (!FAssetFile::FitsText(Name))
    {
        OutError = FString::Printf(TEXT("its name takes more than %u bytes"), FAssetFile::MaxTextSize);
        return false;
    }

    if (!Source.ReadGrid(Index, Transform, Tree, OutError) || !Source.ReadPoints(Index, Tree, Points, OutError))
    {
        return false;
    }

    // Where each leaf's points start among the cloud's
    const int32   Log2Dim   = Tree.Log2Dims.Last();
    const int32   NumValues = 1 << (3 * Log2Dim);
    TArray<int64> LeafStart;
    int64         NumPoints = 0;
    for (const FOpenVDBPointLeaf& Leaf : Points.Leaves)
    {
        uint32 Count = 0;
        Memory::Memcpy(&Count, Tree.Nodes[Leaf.Node].Values.Data() + (NumValues - 1) * 4, sizeof(Count));
        LeafStart.Add(NumPoints);
        NumPoints += Count;
    }

    // The attributes by name in the order the leaves first have them, but P, which is read a leaf at a time however each stores it, and the
    // groups by name
    TArray<FPointGridAttribute> Attributes;
    TMap<FString, int32>        AttributeIndices;
    for (const FOpenVDBPointLeaf& Leaf : Points.Leaves)
    {
        const FOpenVDBPointDescriptor& Descriptor = Points.Descriptors[Leaf.Descriptor];
        for (int32 Attribute = 0; Attribute < Descriptor.Attributes.Size(); ++Attribute)
        {
            const FOpenVDBPointAttribute& Desc  = Descriptor.Attributes[Attribute];
            const FOpenVDBPointArray&     Array = Leaf.Arrays[Attribute];
            if (Desc.Codec == TEXT("grp") || Desc.Name == TEXT("P"))
            {
                continue;
            }

            const int32* const   Known    = AttributeIndices.Find(Desc.Name);
            const bool           bFirst   = Known == nullptr;
            FPointGridAttribute& Gathered = bFirst ? Attributes.Emplace() : Attributes[*Known];
            if (bFirst)
            {
                AttributeIndices.Add(Desc.Name, Attributes.Size() - 1);
                Gathered.Attribute = Desc;
                Gathered.Stride    = static_cast<int32>(Math::Min(Array.StrideOrTotalSize, static_cast<uint32>(std::numeric_limits<int32>::max())));
            }
            else if (Gathered.bDropped)
            {
                continue;
            }

            const bool bVaries  = (Array.Flags & OpenVDB::PointArrayConstantStride) == 0;
            const bool bHeld    = Array.StrideOrTotalSize > 0 && Array.StrideOrTotalSize <= static_cast<uint32>(std::numeric_limits<int32>::max());
            const bool bDiffers = Gathered.Attribute.ValueType != Desc.ValueType || Gathered.Attribute.Codec != Desc.Codec || Gathered.Stride != static_cast<int32>(Array.StrideOrTotalSize);
            if (!bVaries && !bDiffers && bHeld)
            {
                if (bFirst)
                {
                    EOpenVDBPointValueType Type = EOpenVDBPointValueType::Unknown;
                    OpenVDB::GetPointValueType(Desc, Type, Gathered.Components);
                    Gathered.Type = Type == EOpenVDBPointValueType::Bool ? EPointAttributeType::Bool : Type == EOpenVDBPointValueType::Int8 ? EPointAttributeType::Int8 :
                                 Type == EOpenVDBPointValueType::Int16 ? EPointAttributeType::Int16 : Type == EOpenVDBPointValueType::Int32 ? EPointAttributeType::Int32 :
                                 Type == EOpenVDBPointValueType::Int64 ? EPointAttributeType::Int64 : Type == EOpenVDBPointValueType::Double ? EPointAttributeType::Double :
                                 Type == EOpenVDBPointValueType::UInt32 ? EPointAttributeType::String : EPointAttributeType::Float;
                }

                continue;
            }

            OutWarnings.Add(bVaries ? FString::Printf(TEXT("'%s''s attribute '%s' is left out: its values per point vary, and nothing says which are whose"), *Name, *Desc.Name) :
                            !bHeld  ? FString::Printf(TEXT("'%s''s attribute '%s' is left out: it has %u values per point"), *Name, *Desc.Name, Array.StrideOrTotalSize) :
                                      FString::Printf(TEXT("'%s''s attribute '%s' is left out: its leaves store it as different types"), *Name, *Desc.Name));
            Gathered.bDropped = true;
        }
    }

    // A descriptor is listed as the first leaf of it is read, so the groups are in the order the leaves first have them too
    TArray<FPointGridNames> Names;
    TArray<FString>         Groups;
    TMap<FString, int32>    GroupIndices;
    for (const FOpenVDBPointDescriptor& Descriptor : Points.Descriptors)
    {
        Names.Add(GetPointGridNames(Descriptor));
        for (const FOpenVDBPointGroup& Group : Descriptor.Groups)
        {
            if (!GroupIndices.Contains(Group.Name))
            {
                GroupIndices.Add(Group.Name, Groups.Size());
                Groups.Add(Group.Name);
            }
        }
    }

    FPointCloudDesc Cloud;
    Cloud.Name      = Name;
    Cloud.NumPoints = NumPoints;
    if (NumPoints * 3 * static_cast<int64>(sizeof(double)) > static_cast<int64>(std::numeric_limits<int32>::max()))
    {
        OutError = FString::Printf(TEXT("its %lld points are more than a cloud holds"), NumPoints);
        return false;
    }

    // Each point in world space, its voxel's index coordinate and P, the offset within it, through the transform; a grid without P has its
    // points at their voxels' centres
    TArray<float> Positions;
    FString       PSource;
    Positions.Resize(static_cast<int32>(NumPoints * 3));
    const int32 Mask = (1 << Log2Dim) - 1;
    for (int32 LeafIndex = 0; LeafIndex < Points.Leaves.Size(); ++LeafIndex)
    {
        const FOpenVDBPointLeaf&       Leaf       = Points.Leaves[LeafIndex];
        const FOpenVDBPointDescriptor& Descriptor = Points.Descriptors[Leaf.Descriptor];
        const FOpenVDBNode&            Node       = Tree.Nodes[Leaf.Node];
        const int32* const             PIndex     = Names[Leaf.Descriptor].Attributes.Find(TEXT("P"));
        const int32                    P          = PIndex ? *PIndex : -1;
        TArray64<uint8>                Offsets;
        EOpenVDBPointValueType         Type       = EOpenVDBPointValueType::Unknown;
        int32                          Components = 0;
        if (P >= 0 && ((Leaf.Arrays[P].Flags & OpenVDB::PointArrayConstantStride) == 0 || Leaf.Arrays[P].StrideOrTotalSize != 1))
        {
            OutError = FString(TEXT("its P isn't one position a point"));
            return false;
        }

        if (P >= 0 && (!OpenVDB::GetPointValueType(Descriptor.Attributes[P], Type, Components) || Type != EOpenVDBPointValueType::Float || Components != 3 ||
                       !OpenVDB::DecodePointArray(Descriptor.Attributes[P], Leaf.Arrays[P], Offsets, OutError)))
        {
            OutError = OutError.IsEmpty() ? FString::Printf(TEXT("its P is of the type %s, not three floats a point"), *Descriptor.Attributes[P].ValueType) : OutError;
            return false;
        }

        PSource = P >= 0 && PSource.IsEmpty() ? Descriptor.Attributes[P].ValueType + TEXT(" ") + Descriptor.Attributes[P].Codec : PSource;

        uint32 Begin = 0;
        for (int32 Voxel = 0; Voxel < NumValues; ++Voxel)
        {
            uint32 End = 0;
            Memory::Memcpy(&End, Node.Values.Data() + Voxel * 4, sizeof(End));
            for (uint32 Point = Begin; Point < End; ++Point)
            {
                float Offset[3] = { 0.0f, 0.0f, 0.0f };
                if (P >= 0)
                {
                    Memory::Memcpy(Offset, Offsets.Data() + static_cast<int64>(Point) * sizeof(Offset), sizeof(Offset));
                }

                const double IndexSpace[3] = { Node.Origin[0] + ((Voxel >> (2 * Log2Dim)) & Mask) + static_cast<double>(Offset[0]),
                                               Node.Origin[1] + ((Voxel >> Log2Dim) & Mask) + static_cast<double>(Offset[1]),
                                               Node.Origin[2] + (Voxel & Mask) + static_cast<double>(Offset[2]) };
                double World[3];
                OpenVDB::IndexToWorld(Transform, IndexSpace, World);
                float* Position = Positions.Data() + (LeafStart[LeafIndex] + Point) * 3;
                for (int32 Axis = 0; Axis < 3; ++Axis)
                {
                    Position[Axis] = static_cast<float>(World[Axis]);
                    const bool bFirst = LeafStart[LeafIndex] + Point == 0;
                    Cloud.BoundsMin[Axis] = bFirst ? Position[Axis] : Math::Min(Cloud.BoundsMin[Axis], Position[Axis]);
                    Cloud.BoundsMax[Axis] = bFirst ? Position[Axis] : Math::Max(Cloud.BoundsMax[Axis], Position[Axis]);
                }
            }

            Begin = End;
        }
    }

    FPointAttributeDesc PDesc;
    PDesc.Name       = TEXT("P");
    PDesc.Type       = EPointAttributeType::Float;
    PDesc.Components = 3;
    PDesc.SourceType = PSource.IsEmpty() ? FString(TEXT("voxel centres")) : PSource;
    bOutStarted = true;
    if (!Writer.AddCloud(Cloud, OutError) || !Writer.AddAttribute(PDesc, reinterpret_cast<const uint8*>(Positions.Data()), static_cast<uint64>(Positions.Size()) * sizeof(float), OutError))
    {
        return false;
    }

    // Whether the cloud can take one more attribute, which would fail the file otherwise. A name too long is said by its start
    Positions.Clear();
    int32      NumAdded = 1;
    const auto CanAdd   = [&](const FPointAttributeDesc& Desc)
    {
        const bool bFits = PointCloudAssets::FitsTable(Desc);
        if (!bFits)
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s''s attribute or group '%s' is left out: its name or one of its strings takes more than %u bytes"), *Name,
                                            *Desc.Name.SubString(0, Math::Min(Desc.Name.Length(), 64)), FAssetFile::MaxTextSize));
        }
        else if (NumAdded == PointCloudAssets::MaxAttributes)
        {
            OutWarnings.AddUnique(FString::Printf(TEXT("'%s' has more attributes and groups than the %d a cloud holds, so the last ones are left out"), *Name, PointCloudAssets::MaxAttributes));
        }

        const bool bCan = bFits && NumAdded < PointCloudAssets::MaxAttributes;
        NumAdded += bCan ? 1 : 0;
        return bCan;
    };

    for (const FPointGridAttribute& Gathered : Attributes)
    {
        if (Gathered.bDropped)
        {
            continue;
        }

        FPointAttributeDesc Desc;
        Desc.Name       = Gathered.Attribute.Name;
        Desc.Type       = Gathered.Type;
        Desc.Components = Gathered.Components;
        Desc.Stride     = Gathered.Stride;
        Desc.SourceType = Gathered.Attribute.ValueType + TEXT(" ") + Gathered.Attribute.Codec;
        if (Desc.Type == EPointAttributeType::String)
        {
            Desc.Strings.Add(FString());
        }

        const uint64 Size = PointCloudAssets::GetValuesSize(Desc, NumPoints);
        if (Size > static_cast<uint64>(std::numeric_limits<int32>::max()))
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s''s attribute '%s' is left out: its %llu bytes are more than an attribute holds"), *Name, *Desc.Name, Size));
            continue;
        }

        const int32           ComponentSize = PointCloudAssets::GetTypeSize(Desc.Type);
        const int64           PointSize     = static_cast<int64>(ComponentSize) * Desc.Components * Desc.Stride;
        TMap<FString, uint32> StringIndices;
        const auto            AddString     = [&Desc, &StringIndices](const FString& String)
        {
            if (const uint32* Known = StringIndices.Find(String))
            {
                return *Known;
            }

            const uint32 Added = static_cast<uint32>(Desc.Strings.Size());
            Desc.Strings.Add(String);
            StringIndices.Add(String, Added);
            return Added;
        };

        StringIndices.Add(FString(), 0);
        TArray<uint8> Values;
        Values.Resize(static_cast<int32>(Size));
        Memory::Memzero(Values.Data(), Size);
        for (int32 LeafIndex = 0; LeafIndex < Points.Leaves.Size(); ++LeafIndex)
        {
            const FOpenVDBPointLeaf&       Leaf       = Points.Leaves[LeafIndex];
            const FOpenVDBPointDescriptor& Descriptor = Points.Descriptors[Leaf.Descriptor];
            const int32* const             Attribute  = Names[Leaf.Descriptor].Attributes.Find(Desc.Name);
            const int64                    Count      = (LeafIndex + 1 < LeafStart.Size() ? LeafStart[LeafIndex + 1] : NumPoints) - LeafStart[LeafIndex];
            uint8*                         Leaf0      = Values.Data() + LeafStart[LeafIndex] * PointSize;
            if (!Attribute)
            {
                // The descriptor's default, a number per component or, for strings, the string
                const FOpenVDBMetadata* Default = OpenVDB::FindMetadata(Descriptor.Metadata, TEXT("default:") + Desc.Name);
                TArray<double>          Numbers;
                if (Default && Desc.Type == EPointAttributeType::String && Default->Type == EOpenVDBMetadataType::String)
                {
                    Numbers.Add(static_cast<double>(AddString(OpenVDB::GetString(Default, FString()))));
                }
                else if (!Default || !OpenVDB::GetNumbers(*Default, Numbers) || Numbers.Size() != Desc.Components)
                {
                    OutWarnings.AddUnique(FString::Printf(TEXT("'%s''s attribute '%s' is missing from some leaves, and has no default, so their points take 0"), *Name, *Desc.Name));
                    continue;
                }

                for (int64 Value = 0; Value < Count * Desc.Stride; ++Value)
                {
                    for (int32 Component = 0; Component < Desc.Components; ++Component)
                    {
                        SetComponent(Desc.Type, Numbers[Component], Leaf0 + (Value * Desc.Components + Component) * ComponentSize);
                    }
                }

                continue;
            }

            TArray64<uint8> Decoded;
            if (!OpenVDB::DecodePointArray(Descriptor.Attributes[*Attribute], Leaf.Arrays[*Attribute], Decoded, OutError) || static_cast<int64>(Decoded.Size()) != Count * PointSize)
            {
                OutError = FString::Printf(TEXT("its attribute '%s' can't be decoded: %s"), *Desc.Name, *OutError);
                return false;
            }

            Memory::Memcpy(Leaf0, Decoded.Data(), static_cast<uint64>(Decoded.Size()));
            if (Desc.Type != EPointAttributeType::String)
            {
                continue;
            }

            // Each leaf's string indices as indices into the cloud's strings, each of the leaf's looked up once
            TMap<uint32, uint32> LeafIndices;
            for (int64 Value = 0; Value < Count * Desc.Stride; ++Value)
            {
                uint32 String = 0;
                Memory::Memcpy(&String, Leaf0 + Value * 4, sizeof(String));
                if (const uint32* Known = LeafIndices.Find(String))
                {
                    String = *Known;
                }
                else
                {
                    const FString* const Found  = Names[Leaf.Descriptor].Strings.Find(String);
                    const uint32         Global = AddString(Found ? *Found : FString());
                    LeafIndices.Add(String, Global);
                    String = Global;
                }

                Memory::Memcpy(Leaf0 + Value * 4, &String, sizeof(String));
            }
        }

        if (CanAdd(Desc) && !Writer.AddAttribute(Desc, Values.Data(), Size, OutError))
        {
            return false;
        }
    }

    // Each group a bool per point: bit Offset % 8 of the (Offset / 8)th group array, in attribute order. A leaf's group array is decoded
    // once for the eight groups it can hold, by leaf and attribute
    TMap<uint64, TArray64<uint8>> DecodedGroups;
    for (const FString& Group : Groups)
    {
        FPointAttributeDesc Desc;
        Desc.Name       = Group;
        Desc.Type       = EPointAttributeType::Bool;
        Desc.bGroup     = true;
        Desc.SourceType = TEXT("uint8 grp");
        if (!CanAdd(Desc))
        {
            continue;
        }

        TArray<uint8> Members;
        Members.Resize(static_cast<int32>(NumPoints));
        Memory::Memzero(Members.Data(), static_cast<uint64>(NumPoints));
        for (int32 LeafIndex = 0; LeafIndex < Points.Leaves.Size(); ++LeafIndex)
        {
            const FOpenVDBPointLeaf&       Leaf       = Points.Leaves[LeafIndex];
            const FOpenVDBPointDescriptor& Descriptor = Points.Descriptors[Leaf.Descriptor];
            const FPointGridNames&         LeafNames  = Names[Leaf.Descriptor];
            const int32* const             Found      = LeafNames.Groups.Find(Group);
            const int64                    Count      = (LeafIndex + 1 < LeafStart.Size() ? LeafStart[LeafIndex + 1] : NumPoints) - LeafStart[LeafIndex];
            if (!Found)
            {
                continue;
            }

            const uint64 Offset = Descriptor.Groups[*Found].Offset;
            if (Offset / 8 >= static_cast<uint64>(LeafNames.GroupArrays.Size()))
            {
                OutWarnings.AddUnique(FString::Printf(TEXT("'%s''s group '%s' is in an array some leaves don't have, so their points are left out of it"), *Name, *Group));
                continue;
            }

            const int32  Array = LeafNames.GroupArrays[static_cast<int32>(Offset / 8)];
            const uint64 Key = (static_cast<uint64>(LeafIndex) << 32) | static_cast<uint32>(Array);
            TArray64<uint8>* Decoded = DecodedGroups.Find(Key);
            if (!Decoded)
            {
                Decoded = &DecodedGroups.Add(Key, TArray64<uint8>());
                FString GroupError;
                bool    bDecoded = OpenVDB::DecodePointArray(Descriptor.Attributes[Array], Leaf.Arrays[Array], *Decoded, GroupError);
                if (bDecoded && Decoded->Size() != Count)
                {
                    GroupError = FString::Printf(TEXT("it has %lld values for %lld points"), static_cast<int64>(Decoded->Size()), Count);
                    bDecoded   = false;
                }

                if (!bDecoded)
                {
                    OutWarnings.AddUnique(FString::Printf(TEXT("'%s''s group '%s' can't be decoded in some leaves, so their points are left out of it: %s"), *Name,
                                                          *Group, *GroupError));
                    Decoded->Clear();
                }
            }

            const TArray64<uint8>& Bits = *Decoded;
            if (Bits.IsEmpty())
            {
                continue;
            }

            const uint32 Bit = static_cast<uint32>(Offset % 8);
            for (int32 Point = 0; Point < Count; ++Point)
            {
                Members[static_cast<int32>(LeafStart[LeafIndex] + Point)] = (Bits[Point] >> Bit) & 1;
            }
        }

        if (!Writer.AddAttribute(Desc, Members.Data(), static_cast<uint64>(Members.Size()), OutError))
        {
            return false;
        }
    }

    return true;
}

// An OpenVDB file written as a volume asset's payload to VolumeFile and a point cloud asset's to PointsFile, either left out when empty: each
// voxel grid the Grids setting's Names take read whole and written as a NanoVDB grid, and each point grid as a cloud, one at a time, so only
// one grid's values are held. A grid that can't be read, or that its asset can't hold, such as a voxel grid with a frustum transform, is
// left out with the reason in OutWarnings. It touches nothing shared, so frames of a sequence import at once
static bool ImportFile(const FString& SourcePath, const FString& VolumeFile, const FString& PointsFile, const FNanoVDBOptions& Options, const TArray<FString>& Names,
                       FJsonValue& OutVolumeDetails, FJsonValue& OutPointsDetails, TArray<FString>& OutWarnings, FString& OutError)
{
    TRACE_SCOPE(TEXT("Volume: file"));
    FOpenVDBFile Source;
    FString      Error;
    if (!Source.Open(SourcePath, Error))
    {
        OutError = FString::Printf(TEXT("'%s' can't be imported: %s"), *SourcePath, *Error);
        return false;
    }

    const TArray<FOpenVDBGridInfo>& Grids = Source.GetGrids();
    FVolumeWriter Writer;
    bool          bWritten = VolumeFile.IsEmpty() || (File::CreateDirectoryTree(File::GetDirectoryOf(VolumeFile)) && Writer.Begin(VolumeFile, Error));
    for (int32 Index = 0; bWritten && !VolumeFile.IsEmpty() && Index < Grids.Size(); ++Index)
    {
        TRACE_SCOPE(TEXT("Volume: grid"));
        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        TArray64<uint8>   Buffer;
        const EVolumeGridKind Kind = GetGridKind(Grids[Index]);
        if ((Kind == EVolumeGridKind::Points && !PointsFile.IsEmpty()) || !IsGridTaken(Grids[Index], Names))
        {
            continue;
        }

        if (Kind == EVolumeGridKind::PointIndices)
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s' is left out: it's a point index grid, indices into points kept elsewhere"), *GetDisplayName(Grids[Index].UniqueName)));
            continue;
        }

        if (!Source.ReadGrid(Index, Transform, Tree, Error))
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s' is left out: %s"), *GetDisplayName(Grids[Index].UniqueName), *Error));
            continue;
        }

        if (Transform.bFrustum)
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s' is left out: it has a frustum transform, which maps its voxels nonlinearly and which NanoVDB can't hold"),
                                            *GetDisplayName(Grids[Index].UniqueName)));
            continue;
        }

        // The grid it shares a tree with, when the import takes that one too
        const FString& Parent = Grids[Index].InstanceParent;
        const bool     bTaken = Names.IsEmpty() || Grids.ContainsWithPredicate([&](const FOpenVDBGridInfo& Other) { return Other.UniqueName == Parent && IsGridTaken(Other, Names); });
        FVolumeGridDesc Desc  = MakeGridDesc(Grids[Index], Tree);
        Desc.SharedWith = Parent.IsEmpty() || !bTaken ? FString() : GetDisplayName(Parent);
        if (!VolumeAssets::FitsTable(Desc))
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s' is left out: its name, class or vector type takes more than %u bytes"), *Desc.Name.SubString(0, Math::Min(Desc.Name.Length(), 64)),
                                            FAssetFile::MaxTextSize));
            continue;
        }

        if (!Source.ReadValues(Index, Tree, Error) || !NanoVDB::WriteGrid(Desc.Name, Desc.GridClass, Transform, Tree, Options, Buffer, Error, &OutWarnings))
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s' is left out: %s"), *GetDisplayName(Grids[Index].UniqueName), *Error));
            continue;
        }

        bWritten = Writer.AddGrid(Desc, Buffer.Data(), static_cast<uint64>(Buffer.Size()), Error);
    }

    if (!VolumeFile.IsEmpty() && (!bWritten || !Writer.End(Error)))
    {
        OutError = FString::Printf(TEXT("'%s''s volume can't be written: %s"), *SourcePath, *Error);
        return false;
    }

    if (!VolumeFile.IsEmpty())
    {
        OutVolumeDetails = Writer.GetDetails();
        OutVolumeDetails.AddMember(TEXT("FileVersion"), FJsonValue(static_cast<int64>(Source.GetFileVersion())));
        OutVolumeDetails.AddMember(TEXT("Library"), FJsonValue(FString::Printf(TEXT("%u.%u"), Source.GetLibraryMajorVersion(), Source.GetLibraryMinorVersion())));
        OutVolumeDetails.AddMember(TEXT("NanoVDB"), FJsonValue(FString::Printf(TEXT("%u.%u.%u"), NanoVDB::MajorVersion, NanoVDB::MinorVersion, NanoVDB::PatchVersion)));
    }

    if (PointsFile.IsEmpty())
    {
        return true;
    }

    FPointCloudWriter Clouds;
    bWritten = File::CreateDirectoryTree(File::GetDirectoryOf(PointsFile)) && Clouds.Begin(PointsFile, Error);
    for (int32 Index = 0; bWritten && Index < Grids.Size(); ++Index)
    {
        if (GetGridKind(Grids[Index]) != EVolumeGridKind::Points || !IsGridTaken(Grids[Index], Names))
        {
            continue;
        }

        // A grid that can't be read is left out; once its cloud is begun, a failure leaves the payload part written, so the file fails
        bool bStarted = false;
        if (WritePointCloud(Source, Index, Clouds, bStarted, OutWarnings, Error))
        {
            continue;
        }

        if (bStarted)
        {
            OutError = FString::Printf(TEXT("'%s''s point grid '%s' can't be written: %s"), *SourcePath, *GetDisplayName(Grids[Index].UniqueName), *Error);
            return false;
        }

        OutWarnings.Add(FString::Printf(TEXT("'%s' is left out: %s"), *GetDisplayName(Grids[Index].UniqueName), *Error));
    }

    if (!bWritten || !Clouds.End(Error))
    {
        OutError = FString::Printf(TEXT("'%s''s point clouds can't be written: %s"), *SourcePath, *Error);
        return false;
    }

    OutPointsDetails = Clouds.GetDetails();
    OutPointsDetails.AddMember(TEXT("FileVersion"), FJsonValue(static_cast<int64>(Source.GetFileVersion())));
    OutPointsDetails.AddMember(TEXT("Library"), FJsonValue(FString::Printf(TEXT("%u.%u"), Source.GetLibraryMajorVersion(), Source.GetLibraryMinorVersion())));
    return true;
}

// A numbered file's sequence: its name up to the number, the separator before the number (a dot or an underscore), and every file of its
// folder with that name, a number after the same separator and the same extension, in the numbers' order. False for a file without a
// number, or the only one with its name
static bool FindSequence(const FString& SourcePath, FString& OutPrefix, TArray<FString>& OutFiles, TArray<int32>& OutFrames)
{
    OutFiles.Clear();
    OutFrames.Clear();
    const FString Directory = File::GetDirectoryOf(SourcePath);
    const FString Extension = File::ExtractExtension(SourcePath);
    const FString Stem      = File::ExtractFilenameWithoutExtension(SourcePath);
    const auto    Split     = [](const FString& Name, FString& OutName, int32& OutFrame)
    {
        int32 Start = Name.Length();
        while (Start > 0 && Name[Start - 1] >= TEXT('0') && Name[Start - 1] <= TEXT('9'))
        {
            --Start;
        }

        if (Start == Name.Length() || Start < 2 || (Name[Start - 1] != TEXT('.') && Name[Start - 1] != TEXT('_')) || Name.Length() - Start > 9)
        {
            return false;
        }

        OutName  = Name.SubString(0, Start);
        OutFrame = 0;
        for (int32 Index = Start; Index < Name.Length(); ++Index)
        {
            OutFrame = OutFrame * 10 + (Name[Index] - TEXT('0'));
        }

        return true;
    };

    int32 Frame = 0;
    if (!Split(Stem, OutPrefix, Frame))
    {
        return false;
    }

    TArray<FDirectoryEntry> Entries;
    if (!FPlatformFile::IterateDirectory(*Directory, Entries))
    {
        return false;
    }

    TArray<TPair<int32, FString>> Found;
    for (const FDirectoryEntry& Entry : Entries)
    {
        FString Name;
        if (!Entry.bIsDirectory && File::ExtractExtension(Entry.Name).Equals(Extension, EStringCaseType::NoCase) &&
            Split(File::ExtractFilenameWithoutExtension(Entry.Name), Name, Frame) && Name == OutPrefix)
        {
            Found.Add(TPair<int32, FString>(Frame, File::CombinePath(Directory, Entry.Name)));
        }
    }

    Found.SortWithPredicate([](const TPair<int32, FString>& Left, const TPair<int32, FString>& Right) { return Left.First < Right.First; });
    for (const TPair<int32, FString>& Entry : Found)
    {
        OutFrames.Add(Entry.First);
        OutFiles.Add(Entry.Second);
    }

    OutPrefix = OutPrefix.SubString(0, OutPrefix.Length() - 1);
    return OutFiles.Size() > 1;
}

const CHAR_T* FVolumeAssetFactory::GetName() const
{
    return TEXT("Volume");
}

TArray<FString> FVolumeAssetFactory::GetExtensions() const
{
    return { TEXT(".vdb") };
}

TArray<EAssetType> FVolumeAssetFactory::GetAssetTypes() const
{
    return { EAssetType::Volume, EAssetType::VolumeSequence, EAssetType::PointCloud };
}

void FVolumeAssetFactory::GetCompanionFiles(const FString& SourcePath, TArray<FString>& OutFiles) const
{
    FString        Prefix;
    TArray<FString> Files;
    TArray<int32>  Frames;
    if (FindSequence(SourcePath, Prefix, Files, Frames))
    {
        for (const FString& Frame : Files)
        {
            if (!File::NormalizePath(Frame).Equals(File::NormalizePath(SourcePath), EStringCaseType::NoCase))
            {
                OutFiles.Add(Frame);
            }
        }
    }
}

bool FVolumeAssetFactory::Import(FAssetImportContext& Context, TArray<FImportedAsset>& OutAssets, FJsonValue& OutSettings, FString& OutError)
{
    FNanoVDBOptions Options;
    TArray<FString> Names;
    FString         Error;
    if (!ReadSettings(Context.GetSettings(), Options, Error) || !ReadGridNames(Context.GetSettings(), Names, Error))
    {
        OutError = FString::Printf(TEXT("'%s' can't be imported: %s"), *Context.GetSourcePath(), *Error);
        return false;
    }

    // Settings for a numbered file: whether its sequence imports with it, and the rate its frames play at, which OpenVDB doesn't record
    const FJsonValue& Settings  = Context.GetSettings();
    const FJsonValue* Sequence  = Settings.IsObject() ? Settings.Find(TEXT("Sequence")) : nullptr;
    const FJsonValue* Rate      = Settings.IsObject() ? Settings.Find(TEXT("FrameRate")) : nullptr;
    const bool        bSequence = Sequence ? Sequence->GetBoolOr(true) : true;
    const double      FrameRate = Rate ? Rate->GetDoubleOr(24.0) : 24.0;
    if (!(FrameRate > 0.0))
    {
        OutError = FString::Printf(TEXT("'%s' can't be imported: the frame rate %g isn't above 0"), *Context.GetSourcePath(), FrameRate);
        return false;
    }

    OutSettings = FJsonValue::MakeObject();
    OutSettings.AddMember(TEXT("Precision"), FJsonValue(FString(PRECISION_NAMES[static_cast<int32>(Options.Precision)])));
    OutSettings.AddMember(TEXT("Tolerance"), FJsonValue(static_cast<double>(Options.Tolerance)));
    OutSettings.AddMember(TEXT("Sequence"), FJsonValue(bSequence));
    OutSettings.AddMember(TEXT("FrameRate"), FJsonValue(FrameRate));
    if (!Names.IsEmpty())
    {
        FJsonValue Grids = FJsonValue::MakeArray();
        for (const FString& Name : Names)
        {
            Grids.Add(FJsonValue(Name));
        }

        OutSettings.AddMember(TEXT("Grids"), ::Move(Grids));
    }

    FString         Prefix;
    TArray<FString> Files;
    TArray<int32>   Frames;
    // A file imports as a volume for its voxel grids and a point cloud for its point grids, named after the file, the point cloud with
    // "_points" after it when there's a volume too. A file that can't be opened imports as a volume, which reports why
    const auto AddAssets = [&Context, &OutAssets](const FString& Name, bool bVolume, bool bPoints, int32& OutVolume, int32& OutPoints)
    {
        OutVolume = -1;
        OutPoints = -1;
        for (int32 Kind = 0; Kind < 2; ++Kind)
        {
            if (!(Kind == 0 ? bVolume : bPoints))
            {
                continue;
            }

            (Kind == 0 ? OutVolume : OutPoints) = OutAssets.Size();
            FImportedAsset& Asset = OutAssets.Emplace();
            Asset.Name     = Kind == 1 && bVolume ? Name + TEXT("_points") : Name;
            Asset.Type     = Kind == 0 ? EAssetType::Volume : EAssetType::PointCloud;
            Asset.Guid     = Context.GetGuid(Asset.Name, Asset.Type);
            Asset.DataFile = File::CombinePath(Context.GetDestinationDirectory(), Asset.Name + (Kind == 0 ? TEXT(".dxvl.tmp") : TEXT(".dxpc.tmp")));
        }
    };

    // Unused is never written, as a file left out writes no details
    FJsonValue Unused;
    const auto ImportInto = [&OutAssets, &Options, &Names, &Unused](const FString& SourcePath, int32 Volume, int32 Points, TArray<FString>& OutWarnings, FString& OutFileError)
    {
        return ImportFile(SourcePath, Volume >= 0 ? OutAssets[Volume].DataFile : FString(), Points >= 0 ? OutAssets[Points].DataFile : FString(), Options, Names,
                          Volume >= 0 ? OutAssets[Volume].Details : Unused, Points >= 0 ? OutAssets[Points].Details : Unused, OutWarnings, OutFileError);
    };

    if (!bSequence || !FindSequence(Context.GetSourcePath(), Prefix, Files, Frames))
    {
        bool         bVolume = false;
        bool         bPoints = false;
        int32        Volume  = -1;
        int32        Points  = -1;
        TArray<bool> Found;
        FString      Available;
        const bool   bOpened = FindAssetKinds(Context.GetSourcePath(), Names, bVolume, bPoints, Found, Available);
        bVolume = !bOpened || bVolume;
        for (int32 Index = 0; bOpened && Index < Names.Size(); ++Index)
        {
            if (!Found[Index])
            {
                Context.AddWarning(Available.IsEmpty() ? FString::Printf(TEXT("'%s' has no grids, so none named '%s' for the Grids setting to take"), *Context.GetSourcePath(), *Names[Index])
                                                       : FString::Printf(TEXT("'%s' has no grid named '%s' for the Grids setting to take, only %s"), *Context.GetSourcePath(), *Names[Index], *Available));
            }
        }

        AddAssets(Context.GetImportName(), bVolume, bPoints, Volume, Points);
        TArray<FString> Warnings;
        const bool      bImported = ImportInto(Context.GetSourcePath(), Volume, Points, Warnings, OutError);
        for (const FString& Warning : Warnings)
        {
            Context.AddWarning(Warning);
        }

        return bImported;
    }

    // A sequence: each frame a volume asset, a point cloud or both, as any frame has voxel or point grids, in a folder named after the
    // sequence and imported at once, then the sequence listing them in order. The names and GUIDs come first, as the context isn't shared
    // between threads. Every frame is a file the import reads, which a reimport watches
    for (const FString& Frame : Files)
    {
        Context.AddCompanionFile(Frame);
    }

    TArray<int32>        Kinds;
    TArray<TArray<bool>> FoundByFrame;
    Kinds.Resize(Files.Size());
    FoundByFrame.Resize(Files.Size());
    Tasks::ParallelFor(Files.Size(), [&](int32 Index)
    {
        bool    bFrameVolume = false;
        bool    bFramePoints = false;
        FString Available;
        bFrameVolume = !FindAssetKinds(Files[Index], Names, bFrameVolume, bFramePoints, FoundByFrame[Index], Available) || bFrameVolume;
        Kinds[Index] = (bFrameVolume ? 1 : 0) | (bFramePoints ? 2 : 0);
    });

    // A grid may come and go over a sequence, so only a name no frame has is said of
    for (int32 Name = 0; Name < Names.Size(); ++Name)
    {
        if (!FoundByFrame.ContainsWithPredicate([Name](const TArray<bool>& Found) { return Found.Size() > Name && Found[Name]; }))
        {
            Context.AddWarning(FString::Printf(TEXT("No frame of '%s' has a grid named '%s' for the Grids setting to take"), *Prefix, *Names[Name]));
        }
    }

    bool bVolume = false;
    bool bPoints = false;
    for (int32 Kind : Kinds)
    {
        bVolume = bVolume || (Kind & 1) != 0;
        bPoints = bPoints || (Kind & 2) != 0;
    }

    FVolumeSequenceAssetData SequenceData;
    SequenceData.FrameRate = FrameRate;
    TArray<int32> VolumeAssets;
    TArray<int32> PointAssets;
    for (int32 Index = 0; Index < Files.Size(); ++Index)
    {
        int32 Volume = -1;
        int32 Points = -1;
        AddAssets(Prefix + TEXT("/") + File::ExtractFilenameWithoutExtension(Files[Index]), bVolume, bPoints, Volume, Points);
        VolumeAssets.Add(Volume);
        PointAssets.Add(Points);
        FVolumeSequenceFrame& Frame = SequenceData.Frames.Emplace();
        Frame.Frame  = Frames[Index];
        Frame.Time   = Frames[Index] / FrameRate;
        Frame.Volume = Volume >= 0 ? FAssetRef(OutAssets[Volume].Guid, Context.GetAssetPath(OutAssets[Volume].Name, EAssetType::Volume)) : FAssetRef();
        Frame.Points = Points >= 0 ? FAssetRef(OutAssets[Points].Guid, Context.GetAssetPath(OutAssets[Points].Name, EAssetType::PointCloud)) : FAssetRef();
    }

    TArray<TArray<FString>> Warnings;
    TArray<FString>         Errors;
    Warnings.Resize(Files.Size());
    Errors.Resize(Files.Size());
    // Each worker takes the next frame as it finishes one, so a slow frame doesn't hold up a fixed share of the rest; as many work at once
    // as the budget holds of the largest frame
    int64 LargestFile = 1;
    for (const FString& FrameFile : Files)
    {
        TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(FrameFile);
        LargestFile = Math::Max<int64>(LargestFile, Handle ? Handle->Size() : 0);
    }

    const int32 NumThreads  = FTaskGraph::IsInitialized() ? FTaskGraph::Get().GetNumAnyThreadWorkers() + 1 : 1;
    const int32 NumByMemory = static_cast<int32>(Math::Max<int64>(SEQUENCE_MEMORY_BUDGET / (LargestFile * FRAME_BYTES_PER_FILE_BYTE), 1));
    const int32 NumWorkers  = Math::Min(Math::Min(NumThreads, NumByMemory), Files.Size());
    TAtomicInt<int32> NextFrame(0);
    Tasks::ParallelFor(NumWorkers, [&](int32)
    {
        for (int32 Index = NextFrame.Increment() - 1; Index < Files.Size(); Index = NextFrame.Increment() - 1)
        {
            ImportInto(Files[Index], VolumeAssets[Index], PointAssets[Index], Warnings[Index], Errors[Index]);
        }
    });

    for (int32 Index = 0; Index < Files.Size(); ++Index)
    {
        for (const FString& Warning : Warnings[Index])
        {
            Context.AddWarning(FString::Printf(TEXT("%s: %s"), *File::ExtractFilename(Files[Index]), *Warning));
        }

        if (!Errors[Index].IsEmpty())
        {
            OutError = Errors[Index];
            return false;
        }
    }

    FImportedAsset& Asset = OutAssets.Emplace();
    Asset.Name = Prefix;
    Asset.Type = EAssetType::VolumeSequence;
    Asset.Guid = Context.GetGuid(Asset.Name, Asset.Type);
    SequenceData.Guid = Asset.Guid;
    const FString                             Text = Json::ToString(VolumeSequenceAssets::ToJson(SequenceData));
    const TStringConversion<ANSICHAR, CHAR_T> Utf8 = StringCast<ANSICHAR>(Text);
    Asset.Data.Append(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length());
    for (const FVolumeSequenceFrame& Frame : SequenceData.Frames)
    {
        for (const FAssetRef* Ref : { &Frame.Volume, &Frame.Points })
        {
            if (Ref->IsSet())
            {
                Asset.Dependencies.Add(Ref->GetGuid());
            }
        }
    }

    return true;
}
