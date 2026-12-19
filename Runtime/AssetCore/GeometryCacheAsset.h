#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"
#include "Core/Containers/UniquePtr.h"
#include "Core/Json/JsonValue.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Templates/Utility/NonCopyable.h"
#include "AssetCore/AssetFile.h"

// A frame of a deforming mesh as its source gives it: points, faces as counts and the points of their corners, a material slot per face,
// and normals and UVs as values with an index into them for each corner, each empty when it doesn't have them
struct FGeometryCacheSourceFrame
{
    double        Time = 0.0;
    TArray<float> Positions;
    TArray<int32> FaceCounts;
    TArray<int32> FaceIndices;
    TArray<int32> FaceSlots;
    TArray<float> Normals;
    TArray<int32> NormalIndices;
    TArray<float> UVs;
    TArray<int32> UVIndices;

    /** @brief Linear RGBA, four floats per value, and a value per corner; empty without colours, which a mesh keeps and a cache doesn't */
    TArray<float> Colors;
    TArray<int32> ColorIndices;

    /** @brief Three floats per point, in units per second */
    TArray<float> Velocities;
};

// The triangles of one material slot, as a run of the frame's indices
struct FGeometryCacheSubMesh
{
    uint32 FirstIndex = 0;
    uint32 NumIndices = 0;
    uint32 Slot       = 0;
};

// A frame as the cache holds it: its time and bounds, triangles over vertices by slot, and per vertex a position and, as the cache has
// them, a normal, a UV and a velocity
struct FGeometryCacheFrame
{
    double                        Time         = 0.0;
    float                         BoundsMin[3] = { 0.0f, 0.0f, 0.0f };
    float                         BoundsMax[3] = { 0.0f, 0.0f, 0.0f };
    TArray<float>                 Positions;
    TArray<float>                 Normals;
    TArray<float>                 UVs;
    TArray<float>                 Velocities;
    TArray<uint32>                Indices;
    TArray<FGeometryCacheSubMesh> SubMeshes;
};

// What a cache holds: its frames, whether they keep the first frame's topology, whether positions are quantized against each frame's
// bounds, which vertex data it has, and its material slots by name
struct FGeometryCacheDesc
{
    uint32          NumFrames          = 0;
    bool            bConstantTopology  = false;
    bool            bQuantizePositions = false;
    bool            bNormals           = false;
    bool            bUVs               = false;
    bool            bVelocities        = false;
    TArray<FString> SlotNames;
};

struct ASSETCORE_API GeometryCacheAssets
{
    /** @brief The payload's flags */
    static constexpr uint32 ConstantTopologyFlag   = 1u << 0;
    static constexpr uint32 QuantizedPositionsFlag = 1u << 1;
    static constexpr uint32 NormalsFlag            = 1u << 2;
    static constexpr uint32 UVsFlag                = 1u << 3;
    static constexpr uint32 VelocitiesFlag         = 1u << 4;
};

// Writes a geometry cache's payload to a file a frame at a time, so a cache of any size is written without holding it: each frame
// triangulated fanwise, its face corners made into vertices wherever their point, normal or UV differ
class ASSETCORE_API FGeometryCacheWriter : public FNonCopyable
{
public:
    FGeometryCacheWriter();
    ~FGeometryCacheWriter();

    bool Begin(const FString& Filename, const FGeometryCacheDesc& InDesc, FString& OutError);

    /** @brief Add the next frame; false with the reason for one whose faces, normals, UVs, slots or velocities don't fit its points, or whose
     *  topology differs from the first frame's in a cache that keeps it */
    bool AddFrame(const FGeometryCacheSourceFrame& Frame, FString& OutError);

    /** @brief Write the frame table and header once every frame is added */
    bool End(FString& OutError);

    /** @brief The cache as an asset's metadata Details record it: frames, time range, topology, bounds, and each frame's vertices and
     *  triangles */
    NODISCARD FJsonValue GetDetails() const;

private:
    struct FTopology;

    bool BuildTopology(const FGeometryCacheSourceFrame& Frame, FTopology& OutTopology, FString& OutError) const;
    bool WriteBytes(const void* Data, uint64 Size);
    bool PadTo16();

    TFileRef<IPlatformFile> File;
    FGeometryCacheDesc      Desc;

    /** @brief The frame table as it's written, an entry per frame added, and the slot names as written */
    TArray<uint8>           FrameTable;
    TArray<uint8>           SlotBytes;
    int32                   NumFrames = 0;

    TUniquePtr<FTopology>   FirstTopology;
    uint64                  Position       = 0;
    uint64                  SlotsOffset    = 0;
    uint64                  TopologyOffset = 0;
    uint64                  TopologySize   = 0;
    uint32                  TopologyCRC    = 0;
};

// Which normals and UVs of a cache that keeps one topology are equal in every frame, found in a pass over every frame before the cache is
// written, so corners that share a point and whose normals and UVs never differ become one vertex rather than one each, as they do when a
// source writes a normal or UV per corner
class ASSETCORE_API FGeometryCacheWelder
{
public:
    /** @brief Split the normals and UVs this frame tells apart; a frame with another number of either keeps all of that kind apart */
    void AddFrame(const FGeometryCacheSourceFrame& Frame);

    /** @brief Point each corner at the first normal and the first UV of its kind that are equal to its own in every frame */
    void Apply(FGeometryCacheSourceFrame& InOutFrame) const;

private:
    // Values a frame tells apart: each value's class, the first value of each class, the number of values, or -1 before the first frame,
    // and the last frame's values, which a frame repeating them leaves as they are
    struct FValueClasses
    {
        TArray<int32> Classes;
        TArray<int32> Firsts;
        TArray<float> Last;
        int32         NumValues = -1;
        bool          bApart    = false;
    };

    static void Split(FValueClasses& InOutClasses, const TArray<float>& Values, int32 NumComponents);
    static void Remap(const FValueClasses& Classes, TArray<int32>& InOutIndices);

    FValueClasses Normals;
    FValueClasses UVs;
};

// Reads a geometry cache asset a frame at a time from its DATA chunk, checking each frame against its CRC, so a cache of any size is
// played without loading it whole
class ASSETCORE_API FGeometryCacheReader : public FNonCopyable
{
public:
    FGeometryCacheReader();
    ~FGeometryCacheReader();

    /** @brief Open a .dxrasset geometry cache and read its header, slots, frame table and, when it keeps one, its topology */
    bool OpenAsset(const FString& Filename, FString& OutError);

    bool ReadFrame(int32 Index, FGeometryCacheFrame& OutFrame, FString& OutError);

    NODISCARD FORCEINLINE int32 GetNumFrames() const
    {
        return NumFrames;
    }

    NODISCARD FORCEINLINE uint32 GetFlags() const
    {
        return Flags;
    }

    NODISCARD FORCEINLINE const TArray<FString>& GetSlotNames() const
    {
        return SlotNames;
    }

    NODISCARD double GetFrameTime(int32 Index) const;
    NODISCARD uint32 GetNumVertices(int32 Index) const;
    NODISCARD uint32 GetNumIndices(int32 Index) const;

private:
    bool ReadPayload(uint64 Offset, void* Destination, uint64 Size, FString& OutError);

    FAssetFileReader       Reader;
    uint64                 PayloadSize = 0;
    uint32                 Flags       = 0;
    int32                  NumFrames   = 0;
    TArray<FString>        SlotNames;
    TArray<uint8>          FrameTable;
    TArray<uint32>         TopologyIndices;
    TArray<FGeometryCacheSubMesh> TopologySubMeshes;
};
