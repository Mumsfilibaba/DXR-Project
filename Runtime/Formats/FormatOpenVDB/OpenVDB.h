#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/Map.h"
#include "Core/Containers/String.h"
#include "Core/Filesystem/FileBlockReader.h"
#include "Core/Templates/Utility/NonCopyable.h"

// A metadata value's type as OpenVDB names it, or Unknown for one this reader doesn't know, whose bytes are kept as they are
enum class EOpenVDBMetadataType : uint8
{
    Unknown,
    Bool,
    Int32,
    Int64,
    Float,
    Double,
    Half,
    String,
    Vec2i,
    Vec2s,
    Vec2d,
    Vec3i,
    Vec3s,
    Vec3d,
    Vec4i,
    Vec4s,
    Vec4d,
    Mat4s,
    Mat4d,
};

// One metadata value of a file or a grid: its name, its type as written and as known, and its bytes as stored, little-endian
struct FOpenVDBMetadata
{
    FString              Name;
    FString              TypeName;
    EOpenVDBMetadataType Type = EOpenVDBMetadataType::Unknown;
    TArray<uint8>        Bytes;
};

// A grid as the file describes it: its unique name, which tells grids of one name apart, and its name; its type, with whether its floats
// are stored as halves; the grid whose tree it shares, if any; where its data, its buffers and its end lie; and, read from its data, its
// compression flags, its metadata and where its transform starts
struct FOpenVDBGridInfo
{
    FString                  UniqueName;
    FString                  Name;
    FString                  GridType;
    bool                     bSaveFloatAsHalf = false;
    FString                  InstanceParent;
    int64                    GridOffset  = 0;
    int64                    BlockOffset = 0;
    int64                    EndOffset   = 0;
    uint32                   Compression = 0;
    TArray<FOpenVDBMetadata> Metadata;
    uint64                   TransformOffset = 0;
};

// A grid's transform: OpenVDB's map type and the matrix taking index coordinates, as row vectors, to world space, its translation in the last
// row, for the linear maps: affine, unitary, scale, uniform scale, translation, scale-translate and uniform scale-translate. A frustum map
// keeps its bounds in index space (minimum, then maximum), its taper and depth, and its matrix is the linear map that follows the frustum
struct FOpenVDBTransform
{
    FString MapType;
    double  Matrix[16] = { 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0 };
    bool    bFrustum          = false;
    double  FrustumBounds[6]  = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
    double  Taper             = 1.0;
    double  Depth             = 1.0;
};

// A tile of a grid's root: its origin, its value as stored and whether it's active
struct FOpenVDBRootTile
{
    int32         Origin[3] = { 0, 0, 0 };
    TArray<uint8> Value;
    bool          bActive = false;
};

// A node below a grid's root: its level, 0 for a leaf; its origin; its masks as 64-bit words, the child mask empty for a leaf, a bit per
// child or value with x the slowest and z the fastest; an internal node's children by node index in its child mask's order; where in the
// file an internal node's values lie, within the topology; and once they're read, every value at full precision, a tile's where a child
// isn't, in the order of the masks' bits
struct FOpenVDBNode
{
    int32          Level     = 0;
    int32          Origin[3] = { 0, 0, 0 };
    TArray<uint64> ChildMask;
    TArray<uint64> ValueMask;
    TArray<int32>  Children;
    uint64         ValuesOffset = 0;
    TArray<uint8>  Values;
};

// A grid's tree as its topology describes it: its value type and the bytes a value takes, its nodes' log2 sizes below the root top first, the
// root's background, tiles and children by node index, and every node below the root
struct FOpenVDBTree
{
    FString                  ValueType;
    int32                    ValueSize = 0;
    TArray<int32>            Log2Dims;
    TArray<uint8>            Background;
    TArray<FOpenVDBRootTile> Tiles;
    TArray<int32>            RootChildren;
    TArray<FOpenVDBNode>     Nodes;
};

// The type a point attribute's values decode to, each value its components of it: strings decode to their indices and group arrays to their
// bits
enum class EOpenVDBPointValueType : uint8
{
    Unknown,
    Bool,
    Int8,
    Int16,
    Int32,
    Int64,
    UInt8,
    UInt32,
    Float,
    Double,
};

// An attribute of a point data grid: its name, and its value type and codec as OpenVDB names them, such as vec3s and fxpt16, uint32 and str
// for strings, or uint8 and grp for an array of eight groups' bits
struct FOpenVDBPointAttribute
{
    FString Name;
    FString ValueType;
    FString Codec;
};

// A group of a point data grid: its name and its bit among the grid's group arrays, bit Offset % 8 of the (Offset / 8)th in attribute order
struct FOpenVDBPointGroup
{
    FString Name;
    uint64  Offset = 0;
};

// The attributes of a point data grid's leaves as AttributeSet::Descriptor reads them, in their arrays' order, its groups, and its metadata,
// which holds its strings ("string:N" for the string value N + 1 stands for) and attributes' defaults ("default:name")
struct FOpenVDBPointDescriptor
{
    TArray<FOpenVDBPointAttribute> Attributes;
    TArray<FOpenVDBPointGroup>     Groups;
    TArray<FOpenVDBMetadata>       Metadata;
};

// A leaf's array of an attribute: its flags as written, the points it covers, its values per point or, without a constant stride, its values in
// all, whether it holds one value for every point, and its values in the codec's storage, decompressed
struct FOpenVDBPointArray
{
    uint8         Flags             = 0;
    uint32        Size              = 0;
    uint32        StrideOrTotalSize = 1;
    bool          bUniform          = false;
    TArray<uint8> Storage;
};

// A leaf of a point data grid: its node in the tree, the descriptor of its attributes, and its array of each
struct FOpenVDBPointLeaf
{
    int32                      Node       = -1;
    int32                      Descriptor = -1;
    TArray<FOpenVDBPointArray> Arrays;
};

// A point data grid's points: its descriptors, one every leaf shares or one per leaf, and its leaves in the order their buffers are written,
// the points of each in the order of their voxels, which the leaf node's values end: each voxel's value is where its points end in the leaf
struct FOpenVDBPoints
{
    TArray<FOpenVDBPointDescriptor> Descriptors;
    TArray<FOpenVDBPointLeaf>       Leaves;
};

struct FORMATOPENVDB_API OpenVDB
{
    /** @brief The first and last file versions read: 222 brought the node mask compression every later file uses, and OpenVDB itself reads
     *  nothing older; 225 is OpenVDB 12's and 13's */
    static constexpr uint32 FirstFileVersion = 222;
    static constexpr uint32 LastFileVersion  = 225;

    /** @brief A grid's compression flags: zlib, the active mask's compression of inactive values, and Blosc */
    static constexpr uint32 CompressZip        = 0x1;
    static constexpr uint32 CompressActiveMask = 0x2;
    static constexpr uint32 CompressBlosc      = 0x4;

    /** @brief The separator OpenVDB puts between a grid's name and its number among grids of that name in a unique name */
    static constexpr CHAR_T UniqueNameSeparator = 0x1E;

    /** @brief An array's flags: a transient array isn't written, a hidden one is, and one without a constant stride counts its values in all */
    static constexpr uint8 PointArrayTransient      = 0x1;
    static constexpr uint8 PointArrayHidden         = 0x2;
    static constexpr uint8 PointArrayConstantStride = 0x8;

    /** @return Returns the type OpenVDB's name for a metadata type stands for, or Unknown */
    NODISCARD static EOpenVDBMetadataType GetMetadataType(const FString& TypeName);

    /** @return Returns the bytes a value of a known type takes, 0 for a string, whose bytes are its length, or -1 for an unknown type */
    NODISCARD static int32 GetMetadataSize(EOpenVDBMetadataType Type);

    /** @return Returns the metadata named Name, or null */
    NODISCARD static const FOpenVDBMetadata* FindMetadata(const TArray<FOpenVDBMetadata>& Metadata, const FString& Name);

    /** @brief A numeric value's components as doubles: one for a bool or a scalar, two to four for a vector, sixteen for a matrix row by row */
    static bool GetNumbers(const FOpenVDBMetadata& Metadata, TArray<double>& OutNumbers);

    /** @return Returns an integer value, or a bool as 0 or 1, exactly; Fallback for any other type */
    NODISCARD static int64 GetInteger(const FOpenVDBMetadata* Metadata, int64 Fallback);

    /** @return Returns a string value, or Fallback for any other type */
    NODISCARD static FString GetString(const FOpenVDBMetadata* Metadata, const FString& Fallback);

    /** @brief A grid type such as Tree_float_5_4_3 as its value type and the log2 sizes of its nodes below the root, top first; false for a
     *  type that doesn't name a tree */
    static bool ParseGridType(const FString& GridType, FString& OutValueType, TArray<int32>& OutLog2Dims);

    /** @return Returns the bytes a value of a grid's value type takes, as OpenVDB registers them, or 0 for a type it doesn't */
    NODISCARD static int32 GetValueSize(const FString& ValueType);

    /** @return Returns whether a value type holds floating-point numbers, which a grid saved as half floats stores at half precision */
    NODISCARD static bool IsRealValueType(const FString& ValueType);

    /**
     * @brief The bytes of a grid's topology and buffers read from the file at a time, 16 MB unless a test sets fewer to read across many
     * windows; set it only while no file is being read
     */
    static void SetReadWindowSize(uint64 Size);
    NODISCARD static uint64 GetReadWindowSize();

    /** @return Returns the log2 size of what a node at Level covers in voxels along an axis, a leaf's its own */
    NODISCARD static int32 GetTotalLog2Dim(const FOpenVDBTree& Tree, int32 Level);

    /** @brief The tree's active voxels, an active tile counted for every voxel it covers, up to as many as 64 bits count, and their bounds,
     *  inclusive and inverted for none, as OpenVDB's activeVoxelCount and evalActiveVoxelBoundingBox give them */
    static void CountActiveVoxels(const FOpenVDBTree& Tree, int64& OutCount, int32 (&OutMin)[3], int32 (&OutMax)[3]);

    /** @return Returns the value at an index coordinate, from the leaf or tile that holds it or else the background, with whether it's
     *  active; null where a node's values haven't been read */
    NODISCARD static const uint8* GetValue(const FOpenVDBTree& Tree, const int32 (&Coord)[3], bool& bOutActive);

    /** @brief A position in index space in world space, through a linear map's matrix or a frustum map's taper and depth and then its linear
     *  map, as OpenVDB's Transform::indexToWorld maps it */
    static void IndexToWorld(const FOpenVDBTransform& Transform, const double (&Index)[3], double (&OutWorld)[3]);

    /** @brief The type and count of the components an attribute's values decode to: three for a vector, whatever its codec, nine and sixteen
     *  for matrices and four for a quaternion; false for a value type and codec OpenVDB doesn't register */
    static bool GetPointValueType(const FOpenVDBPointAttribute& Attribute, EOpenVDBPointValueType& OutType, int32& OutComponents);

    /** @return Returns the bytes a component of the type takes, 0 for Unknown */
    NODISCARD static int32 GetPointValueTypeSize(EOpenVDBPointValueType Type);

    /** @brief A leaf array's values decoded as OpenVDB's codecs decode them, its values per point for each point in turn, a uniform array's
     *  one value for every point: fixed point to floats (positions from -0.5 to 0.5 within their voxel), halves and unit vectors to floats,
     *  everything else as stored. An array without a constant stride decodes its values in all */
    static bool DecodePointArray(const FOpenVDBPointAttribute& Attribute, const FOpenVDBPointArray& Array, TArray64<uint8>& OutValues, FString& OutError);

    /** @return Returns the strings a descriptor holds, by the string attributes' values that stand for them; any other value, such as 0, stands
     *  for "" */
    NODISCARD static TMap<uint32, FString> GetPointStrings(const FOpenVDBPointDescriptor& Descriptor);

    /** @return Returns whether a node's mask has a bit set */
    NODISCARD static FORCEINLINE bool IsBitOn(const TArray<uint64>& Mask, int32 Bit)
    {
        return (Mask[Bit >> 6] >> (Bit & 63) & 1) != 0;
    }
};

// An OpenVDB file: its header, its metadata and its grids' descriptors and metadata, read without the grids' trees
class FORMATOPENVDB_API FOpenVDBFile : public FNonCopyable
{
public:
    /** @brief Read the header, the file's metadata, and each grid's descriptor and metadata, a file written to a stream walked grid by
     *  grid to find each; false, saying why, for a file that isn't OpenVDB's, one of a version outside those read, or one cut short */
    bool Open(const FString& Filename, FString& OutError);

    /** @brief Read a grid's transform and its tree's topology, a grid that shares another's tree reading that grid's; false for a map or
     *  value type OpenVDB doesn't register, or a tree that runs past the grid's data */
    bool ReadGrid(int32 Index, FOpenVDBTransform& OutTransform, FOpenVDBTree& OutTree, FString& OutError) const;

    /** @brief Read the values of a tree ReadGrid read: its internal nodes' tiles and its leaves' buffers, in OpenVDB's order, each decoded
     *  and put back at full precision; false for point grids, whose buffers hold points */
    bool ReadValues(int32 Index, FOpenVDBTree& InOutTree, FString& OutError) const;

    /** @brief Read the points of a point data grid ReadGrid read, over the passes OpenVDB writes them in: each leaf's voxel offsets, as its
     *  node's values, its descriptor and its attribute arrays decompressed; false for a grid of another type */
    bool ReadPoints(int32 Index, FOpenVDBTree& InOutTree, FOpenVDBPoints& OutPoints, FString& OutError) const;

    NODISCARD FORCEINLINE uint32 GetFileVersion() const
    {
        return FileVersion;
    }

    NODISCARD FORCEINLINE uint32 GetLibraryMajorVersion() const
    {
        return LibraryMajorVersion;
    }

    NODISCARD FORCEINLINE uint32 GetLibraryMinorVersion() const
    {
        return LibraryMinorVersion;
    }

    /** @return Returns the file's UUID as written, 36 characters with its hyphens */
    NODISCARD FORCEINLINE const FString& GetUuid() const
    {
        return Uuid;
    }

    NODISCARD FORCEINLINE const TArray<FOpenVDBMetadata>& GetMetadata() const
    {
        return Metadata;
    }

    NODISCARD FORCEINLINE const TArray<FOpenVDBGridInfo>& GetGrids() const
    {
        return Grids;
    }

    NODISCARD FORCEINLINE uint64 GetSize() const
    {
        return Reader.GetSize();
    }

private:
    /** @return Returns the grid whose tree a grid reads: itself, or the one its instance parents lead to; null, saying why, where they lead
     *  nowhere */
    NODISCARD const FOpenVDBGridInfo* FindTreeOwner(int32 Index, FString& OutError) const;

    bool ReadGridInfo(FOpenVDBGridInfo& InOutGrid, FString& OutError);

    /** @brief Find where a grid written to a stream has its buffers and ends, by reading its transform, topology and buffers */
    bool WalkStreamGrid(FOpenVDBGridInfo& InOutGrid, FString& OutError);

    mutable FFileBlockReader Reader;
    uint32                   FileVersion         = 0;
    uint32                   LibraryMajorVersion = 0;
    uint32                   LibraryMinorVersion = 0;
    FString                  Uuid;
    TArray<FOpenVDBMetadata> Metadata;
    TArray<FOpenVDBGridInfo> Grids;
};
