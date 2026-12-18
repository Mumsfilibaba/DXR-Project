#pragma once
#include "Core/Containers/Array.h"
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
    DWAA  = 8,
    DWAB  = 9,
};

enum class EEXRLineOrder : uint8
{
    IncreasingY = 0,
    DecreasingY = 1,
    RandomY     = 2,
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

    /** @brief Every attribute of the header, those above included */
    TArray<FEXRAttribute> Attributes;
};

struct FEXRImage
{
    FEXRHeader Header;

    /** @brief The data window's size */
    int32 Width  = 0;
    int32 Height = 0;

    /**
     * @brief Each channel's samples, row by row over the data window at the channel's sampling, in its pixel type: 16-bit halves, 32-bit floats
     * or 32-bit unsigned integers, in the machine's byte order
     */
    TArray<TArray<uint8>> ChannelData;
};

struct SOURCEFORMATS_API OpenEXR
{
    /** @return Returns true when the bytes start with OpenEXR's magic number */
    NODISCARD static bool IsEXR(const uint8* Data, uint64 Size);

    /**
     * @brief Read a whole single-part scanline image. A file using what the reader doesn't read yet (tiles, several parts, deep data or a
     * compression it lacks) is refused with what it uses named in OutError
     */
    static bool Read(const uint8* Data, uint64 Size, FEXRImage& OutImage, FString& OutError);

    /** @return Returns the channel's index, or -1 when the image has none of that name */
    NODISCARD static int32 FindChannel(const FEXRImage& Image, const FString& Name);

    /** @brief Convert a channel's samples to floats, row by row over its sampled size */
    static void GetChannelFloats(const FEXRImage& Image, int32 ChannelIndex, TArray<float>& OutValues);

    /** @return Returns the name of the compression, such as "PIZ", or "an unknown compression" */
    NODISCARD static const CHAR_T* GetCompressionName(EEXRCompression Compression);
};
