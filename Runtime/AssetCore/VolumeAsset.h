#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"
#include "Core/Json/JsonValue.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Templates/Utility/NonCopyable.h"
#include "AssetCore/AssetFile.h"
#include "AssetCore/AssetRef.h"

class FJsonArchive;

// A grid of a volume: its name, its class (fog volume, level set, staggered or unknown), value type and vector type (invariant, covariant,
// covariant normalize, contravariant relative or contravariant absolute) as OpenVDB names them, its active voxels and their bounds in index
// space, inclusive and inverted for a grid with none, whether its source stored its floats as halves, and the grid whose voxels it shares
struct FVolumeGridDesc
{
    FString Name;
    FString GridClass;
    FString ValueType;
    FString VectorType;
    int64   NumVoxels    = 0;
    int32   BoundsMin[3] = { 0, 0, 0 };
    int32   BoundsMax[3] = { -1, -1, -1 };
    bool    bHalf        = false;
    FString SharedWith;
};

struct ASSETCORE_API VolumeAssets
{
    /** @brief Every grid buffer starts on 32 bytes, the alignment NanoVDB's readers on the GPU need */
    static constexpr uint64 BufferAlignment = 32;
};

// Writes a volume asset's payload to a file a grid at a time, so a volume of any size is written without holding it: a header, each grid's
// NanoVDB buffer, and last a table of the grids
class ASSETCORE_API FVolumeWriter : public FNonCopyable
{
public:
    FVolumeWriter();
    ~FVolumeWriter();

    bool Begin(const FString& Filename, FString& OutError);

    /** @brief Add the next grid with its NanoVDB buffer, which may be empty for a grid whose voxels aren't stored */
    bool AddGrid(const FVolumeGridDesc& Desc, const uint8* Buffer, uint64 Size, FString& OutError);

    /** @brief Write the grid table and the header once every grid is added */
    bool End(FString& OutError);

    /** @brief The volume as an asset's metadata Details record it: each grid's name, class, value type, voxels, bounds and bytes */
    NODISCARD FJsonValue GetDetails() const;

private:
    bool WriteBytes(const void* Data, uint64 Size);
    bool PadTo(uint64 Alignment);

    TFileRef<IPlatformFile> File;
    TArray<FVolumeGridDesc> Grids;
    TArray<uint64>          BufferSizes;

    /** @brief The grid table as it's written, an entry and its names per grid added */
    TArray<uint8>           Table;
    uint64                  Position = 0;
};

// Reads a volume asset's grids from its DATA chunk, its grid table checked against its CRC as it opens and each buffer as it's read
class ASSETCORE_API FVolumeReader : public FNonCopyable
{
public:
    FVolumeReader();
    ~FVolumeReader();

    bool OpenAsset(const FString& Filename, FString& OutError);

    /** @brief Read a grid's NanoVDB buffer, checking it against its CRC */
    bool ReadGrid(int32 Index, TArray64<uint8>& OutBuffer, FString& OutError);

    /** @return Returns the bytes of a grid's NanoVDB buffer */
    NODISCARD uint64 GetBufferSize(int32 Index) const;

    NODISCARD FORCEINLINE const TArray<FVolumeGridDesc>& GetGrids() const
    {
        return Grids;
    }

private:
    bool ReadPayload(uint64 Offset, void* Destination, uint64 Size, FString& OutError);

    FAssetFileReader        Reader;
    uint64                  PayloadSize = 0;
    TArray<FVolumeGridDesc> Grids;
    TArray<uint64>          BufferOffsets;
    TArray<uint64>          BufferSizes;
    TArray<uint32>          BufferCRCs;
};

// A frame of a volume sequence: its number in its file's name, its time in seconds, and the volume asset and point cloud it is, either unset
// for a sequence whose files have no voxel grids or no point grids
struct FVolumeSequenceFrame
{
    int32     Frame = 0;
    double    Time  = 0.0;
    FAssetRef Volume;
    FAssetRef Points;

    void Serialize(FJsonArchive& Archive);
};

// A volume sequence, a text asset: its frames in order, the rate a numbered sequence plays at (OpenVDB records no time), or 0 where a scene
// gave each frame's time, and the grid of each frame it plays, or every grid for none
struct FVolumeSequenceAssetData
{
    FGuid                        Guid;
    double                       FrameRate = 24.0;
    TArray<FVolumeSequenceFrame> Frames;
    FString                      Grid;

    void Serialize(FJsonArchive& Archive);
};

struct ASSETCORE_API VolumeSequenceAssets
{
    /** @brief Version 2 added each frame's point cloud, a frame's volume becoming optional */
    static constexpr int32 CurrentVersion = 2;

    /** @brief Write a sequence in the text format, its frames' volumes and point clouds listed as Dependencies */
    NODISCARD static FJsonValue ToJson(const FVolumeSequenceAssetData& Sequence);

    /** @brief Read a sequence, failing with every error and its field path */
    static bool FromJson(const FJsonValue& Value, FVolumeSequenceAssetData& OutSequence, FString& OutError);
};
