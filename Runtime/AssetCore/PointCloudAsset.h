#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"
#include "Core/Json/JsonValue.h"
#include "Core/Templates/Utility/NonCopyable.h"
#include "AssetCore/AssetFile.h"

// The type of a point attribute's components; a string attribute's are indices into its strings
enum class EPointAttributeType : uint8
{
    Bool,
    Int8,
    Int16,
    Int32,
    Int64,
    Float,
    Double,
    String,
};

// An attribute of a point cloud: its name; the type and count of its components, three for a vector, nine and sixteen for matrices and four
// for a quaternion; its values per point; the type and codec its source stored it in, such as "vec3s fxpt16"; whether it's a group's
// membership, a bool per point; and a string attribute's strings, the first the empty string its value 0 stands for
struct FPointAttributeDesc
{
    FString             Name;
    EPointAttributeType Type       = EPointAttributeType::Float;
    int32               Components = 1;
    int32               Stride     = 1;
    FString             SourceType;
    bool                bGroup     = false;
    TArray<FString>     Strings;
};

// A cloud of a point cloud asset, such as one of an OpenVDB file's point grids: its name, its points, their bounds in world space, inverted
// for none, and its attributes, the first P, the points' positions in world space as three floats
struct FPointCloudDesc
{
    FString                     Name;
    int64                       NumPoints    = 0;
    float                       BoundsMin[3] = { 0.0f, 0.0f, 0.0f };
    float                       BoundsMax[3] = { -1.0f, -1.0f, -1.0f };
    TArray<FPointAttributeDesc> Attributes;
};

struct ASSETCORE_API PointCloudAssets
{
    /** @brief Every attribute's values start on 32 bytes, so a buffer can be read straight into GPU memory */
    static constexpr uint64 BufferAlignment = 32;

    /** @brief The most attributes a cloud has, so a damaged count is refused before anything is allocated for it */
    static constexpr int32  MaxAttributes   = 1 << 16;

    /** @return Returns the bytes a component of the type takes */
    NODISCARD static int32 GetTypeSize(EPointAttributeType Type);

    /** @return Returns the type's name, such as "Float" */
    NODISCARD static const CHAR_T* GetTypeName(EPointAttributeType Type);

    /** @return Returns the bytes an attribute's values take for NumPoints points, or the greatest uint64 when they take more than it holds */
    NODISCARD static uint64 GetValuesSize(const FPointAttributeDesc& Desc, int64 NumPoints);

    /** @return Returns whether the table can hold an attribute's name, source type and strings, as FAssetFile::FitsText says of each */
    NODISCARD static bool FitsTable(const FPointAttributeDesc& Desc);
};

// Writes a point cloud asset's payload to a file a cloud and an attribute at a time, so only one attribute's values are held: a header, each
// attribute's values, and last a table of the clouds and their attributes
class ASSETCORE_API FPointCloudWriter : public FNonCopyable
{
public:
    FPointCloudWriter();
    ~FPointCloudWriter();

    bool Begin(const FString& Filename, FString& OutError);

    /** @brief Start the next cloud, whose attributes AddAttribute adds; the attributes Desc lists are ignored */
    bool AddCloud(const FPointCloudDesc& Desc, FString& OutError);

    /** @brief Add an attribute to the last cloud added: its values for each point in turn, Stride values of Components each per point */
    bool AddAttribute(const FPointAttributeDesc& Desc, const uint8* Values, uint64 Size, FString& OutError);

    /** @brief Write the table and the header once every cloud is added */
    bool End(FString& OutError);

    /** @brief The clouds as an asset's metadata Details record them: each cloud's name, points and bounds, and each attribute's name, type,
     *  components, stride, source type and strings */
    NODISCARD FJsonValue GetDetails() const;

private:
    FAssetPayloadWriter     Payload;
    TArray<FPointCloudDesc> Clouds;

    /** @brief Each attribute's place, size and CRC, by cloud then attribute */
    TArray<TArray<uint64>>  Offsets;
    TArray<TArray<uint64>>  Sizes;
    TArray<TArray<uint32>>  CRCs;
};

// Reads a point cloud asset's clouds from its DATA chunk, its table checked against its CRC as it opens and each attribute as it's read
class ASSETCORE_API FPointCloudReader : public FNonCopyable
{
public:
    FPointCloudReader();
    ~FPointCloudReader();

    bool OpenAsset(const FString& Filename, FString& OutError);

    /** @brief Read an attribute's values, checking them against their CRC */
    bool ReadAttribute(int32 Cloud, int32 Attribute, TArray<uint8>& OutValues, FString& OutError);

    NODISCARD FORCEINLINE const TArray<FPointCloudDesc>& GetClouds() const
    {
        return Clouds;
    }

private:
    FAssetFileReader        Reader;
    uint64                  PayloadSize = 0;
    TArray<FPointCloudDesc> Clouds;
    TArray<TArray<uint64>>  Offsets;
    TArray<TArray<uint64>>  Sizes;
    TArray<TArray<uint32>>  CRCs;
};
