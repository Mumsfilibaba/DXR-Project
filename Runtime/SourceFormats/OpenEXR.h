#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/Optional.h"
#include "Core/Containers/String.h"
#include "Core/Math/Matrix3.h"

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

enum class EEXRPartType : uint8
{
    Scanline     = 0,
    Tiled        = 1,
    DeepScanline = 2,
    DeepTiled    = 3,
};

enum class EEXREnvMap : uint8
{
    LatLong = 0,
    Cube    = 1,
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

// A CIE xy chromaticity
struct FEXRChromaticity
{
    float X = 0.0f;
    float Y = 0.0f;
};

// The chromaticities of an image's primaries and of the white R, G and B equal to each other make, Rec. 709's when a header names none
struct FEXRChromaticities
{
    FEXRChromaticity Red   = { 0.6400f, 0.3300f };
    FEXRChromaticity Green = { 0.3000f, 0.6000f };
    FEXRChromaticity Blue  = { 0.1500f, 0.0600f };
    FEXRChromaticity White = { 0.3127f, 0.3290f };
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

    /** @brief The part's name, which a single-part file can leave out */
    FString      Name;
    EEXRPartType Type = EEXRPartType::Scanline;

    /** @brief Set when the image is stored in tiles */
    TOptional<FEXRTileDesc> Tiles;

    /** @brief The view the part holds, in a file with one part per view */
    FString View;

    /** @brief The views a multi-view part holds, the default first; channels of the others carry their view's name (see FindLayers) */
    TArray<FString> Views;

    TOptional<FEXRChromaticities> Chromaticities;

    /** @brief The white the colours are relative to, when the header names one; converting them to other primaries adapts it */
    TOptional<FEXRChromaticity> AdoptedNeutral;

    /** @brief Set for an environment map: a latitude-longitude panorama, or a cube's faces stacked +X, -X, +Y, -Y, +Z, -Z down the image */
    TOptional<EEXREnvMap> EnvMap;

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
     * 32-bit unsigned integers, in the machine's byte order. A deep part's hold every pixel's samples in turn, row by row
     */
    TArray<TArray64<uint8>> ChannelData;

    /** @brief A deep part's number of samples at each pixel, row by row; empty for other parts */
    TArray<uint32> SampleCounts;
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

struct FEXRFile
{
    /** @brief A single-part file's one part, or every part of a multi-part file in its order */
    TArray<FEXRImage> Parts;
};

// One picture in the default view of one part: R, G, B and A, or Y with RY and BY, under a layer name such as "diffuse"
struct FEXRLayer
{
    int32 PartIndex = 0;

    /** @brief The layer's name, empty for channels named only R, G, B and so on, as "diffuse" names diffuse.R */
    FString Name;

    /** @brief Each channel's index in the part, or -1 when the layer lacks it */
    int32 Red        = -1;
    int32 Green      = -1;
    int32 Blue       = -1;
    int32 Alpha      = -1;
    int32 Luminance  = -1;
    int32 RedChroma  = -1;
    int32 BlueChroma = -1;
};

struct SOURCEFORMATS_API OpenEXR
{
    /** @return Returns true when the bytes start with OpenEXR's magic number */
    NODISCARD static bool IsEXR(const uint8* Data, uint64 Size);

    /**
     * @brief Read a whole file, every part and every level of each, deep ones included, in any of OpenEXR's compressions. What isn't valid is
     * refused with what is wrong in OutError
     */
    static bool Read(const uint8* Data, uint64 Size, FEXRFile& OutFile, FString& OutError);

    /**
     * @brief Composite a deep part into an ordinary one of float channels, as OpenEXR's CompositeDeepScanLine does: each pixel's samples front
     * to back, sorted by Z and then ZBack, each channel adding its value times what alpha in front of it leaves, until that reaches 1. Without
     * Z the samples keep their order, and without A each is opaque, so the front one shows
     */
    static void Flatten(const FEXRImage& Deep, FEXRImage& OutFlat);

    /**
     * @return Returns the pictures in a view, every part's in order: View, or when it's empty the file's default view, the first view a part
     * lists, or else the first part's own. A part of another view is left out, and one of none is in every view. In a multi-view part a
     * channel whose name has the view second to last, such as right.R or diffuse.right.R, belongs to that view, and one with none, such as R
     * or diffuse.R, to the default view, as OpenEXR names the default view's channels. A layer needs R, G, B or Y, named by letter or word
     * in either case
     */
    NODISCARD static TArray<FEXRLayer> FindLayers(const FEXRFile& File, const FString& View = FString());

    /** @return Returns the views the file has: those its parts list, and the parts' own, the default first, or none in a file of one view */
    NODISCARD static TArray<FString> GetViews(const FEXRFile& File);

    /**
     * @brief Convert a layer in one level to RGBA floats over the level, as OpenEXR's own RGBA reader does: Y alone becomes grey, Y with RY
     * and BY becomes RGB through the part's chromaticities with OpenEXR's chroma filters, a missing alpha is 1, and channels sampled more
     * coarsely cover the pixels they span. Colour stays as stored, premultiplied by alpha
     */
    static void GetLayerColors(const FEXRFile& File, const FEXRLayer& Layer, int32 LevelIndex, TArray64<float>& OutColors);

    /**
     * @return Returns the matrix that turns a part's colours, as row vectors, into Rec. 709's primaries and white, OpenEXR's default:
     * colorimetrically, or adapting the header's adopted neutral to D65 with the Bradford transform when it names one
     */
    NODISCARD static FMatrix3 GetRec709Matrix(const FEXRHeader& Header);

    /** @return Returns the matrix that turns colours in these primaries, as row vectors, into CIE XYZ with Y 1 for their white */
    NODISCARD static FMatrix3 GetRGBToXYZ(const FEXRChromaticities& Chromaticities);

    /** @return Returns the channel's index, or -1 when the image has none of that name */
    NODISCARD static int32 FindChannel(const FEXRImage& Image, const FString& Name);

    /** @return Returns the index in Levels of the level numbered LevelX across and LevelY down, or -1 when the image doesn't store it */
    NODISCARD static int32 FindLevel(const FEXRImage& Image, int32 LevelX, int32 LevelY);

    /** @brief Convert Count samples of a channel's data from its First on to floats */
    static void ConvertSamples(EEXRPixelType Type, const uint8* Samples, int64 First, int64 Count, float* OutValues);

    /** @brief Convert a channel's samples in one level to floats, row by row over its sampled size */
    static void GetChannelFloats(const FEXRImage& Image, int32 ChannelIndex, TArray64<float>& OutValues, int32 LevelIndex = 0);

    /** @return Returns the name of the compression, such as "PIZ", or "an unknown compression" */
    NODISCARD static const CHAR_T* GetCompressionName(EEXRCompression Compression);
};
