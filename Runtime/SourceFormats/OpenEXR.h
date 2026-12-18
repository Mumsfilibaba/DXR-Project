#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/Optional.h"
#include "Core/Containers/String.h"

enum class EEXRPixelType : uint8
{
    UInt  = 0,
    Half  = 1,
    Float = 2,
};

enum class EEXRCompression : uint8
{
    None  = 0,
    RLE   = 1,
    ZIPS  = 2,
    ZIP   = 3,
    PIZ   = 4,
    PXR24 = 5,
    B44   = 6,
    B44A  = 7,
    DWAA     = 8,
    DWAB     = 9,
    HTJ2K256 = 10,
    HTJ2K32  = 11,
    LJ2K     = 12,
    ZSTD     = 13,
};

enum class EEXRLineOrder : uint8
{
    IncreasingY = 0,
    DecreasingY = 1,
    RandomY     = 2,
};

enum class EEXRLevelMode : uint8
{
    OneLevel = 0,
    Mipmap   = 1,
    Ripmap   = 2,
};

enum class EEXRLevelRounding : uint8
{
    Down = 0,
    Up   = 1,
};

struct FEXRChannel
{
    FString       Name;
    EEXRPixelType Type      = EEXRPixelType::Half;
    bool          bLinear   = false;
    int32         XSampling = 1;
    int32         YSampling = 1;
};

// Inclusive pixel bounds, as EXR's box2i stores them
struct FEXRBox
{
    int32 MinX = 0;
    int32 MinY = 0;
    int32 MaxX = -1;
    int32 MaxY = -1;
};

// How a tiled image is split into tiles and the smaller levels it stores
struct FEXRTileDesc
{
    int32             Width     = 0;
    int32             Height    = 0;
    EEXRLevelMode     LevelMode = EEXRLevelMode::OneLevel;

    /** @brief Whether each level's size is half the one before rounded down or up */
    EEXRLevelRounding Rounding  = EEXRLevelRounding::Down;
};

// An attribute as the file stores it, for those the reader doesn't interpret itself
struct FEXRAttribute
{
    FString       Name;
    FString       Type;
    TArray<uint8> Value;
};

struct FEXRHeader
{
    /** @brief Sorted by name, as the file stores them and their samples */
    TArray<FEXRChannel>   Channels;
    EEXRCompression       Compression      = EEXRCompression::None;
    FEXRBox               DataWindow;
    FEXRBox               DisplayWindow;
    EEXRLineOrder         LineOrder        = EEXRLineOrder::IncreasingY;
    float                 PixelAspectRatio = 1.0f;

    /** @brief Set when the image is stored in tiles */
    TOptional<FEXRTileDesc> Tiles;

    /** @brief Every attribute of the header, those above included */
    TArray<FEXRAttribute> Attributes;
};

struct FEXRLevel
{
    /** @brief The level's number across and down: 0 is the full size, and each one after it half the one before in that direction */
    int32 LevelX = 0;
    int32 LevelY = 0;

    /** @brief The level's size, the data window's at level 0 */
    int32 Width  = 0;
    int32 Height = 0;

    /**
     * @brief Each channel's samples, row by row over the level at the channel's sampling, in its pixel type: 16-bit halves, 32-bit floats or
     * 32-bit unsigned integers, in the machine's byte order
     */
    TArray<TArray<uint8>> ChannelData;
};

struct FEXRImage
{
    FEXRHeader Header;

    /**
     * @brief Every level the file stores, the full-size one first. A scanline file, or a tiled one with one level, stores only that one; a
     * mipmap's levels follow from largest to smallest, and a ripmap's row by row, LevelX counting fastest, as the file orders them
     */
    TArray<FEXRLevel> Levels;
};

struct SOURCEFORMATS_API OpenEXR
{
    /** @return Returns true when the bytes start with OpenEXR's magic number */
    NODISCARD static bool IsEXR(const uint8* Data, uint64 Size);

    /**
     * @brief Read a whole single-part scanline or tiled image, every level of it. A file using what the reader doesn't read yet (several parts,
     * deep data or a compression it lacks) is refused with what it uses named in OutError
     */
    static bool Read(const uint8* Data, uint64 Size, FEXRImage& OutImage, FString& OutError);

    /** @return Returns the channel's index, or -1 when the image has none of that name */
    NODISCARD static int32 FindChannel(const FEXRImage& Image, const FString& Name);

    /** @return Returns the index in Levels of the level numbered LevelX across and LevelY down, or -1 when the image doesn't store it */
    NODISCARD static int32 FindLevel(const FEXRImage& Image, int32 LevelX, int32 LevelY);

    /** @brief Convert a channel's samples in one level to floats, row by row over its sampled size */
    static void GetChannelFloats(const FEXRImage& Image, int32 ChannelIndex, TArray<float>& OutValues, int32 LevelIndex = 0);

    /** @return Returns the name of the compression, such as "PIZ", or "an unknown compression" */
    NODISCARD static const CHAR_T* GetCompressionName(EEXRCompression Compression);
};
