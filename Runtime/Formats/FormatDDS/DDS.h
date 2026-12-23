#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

enum class EDDSDimension : uint8
{
    Texture1D = 2,
    Texture2D = 3,
    Texture3D = 4,
};

enum class EDDSAlphaMode : uint8
{
    Unknown       = 0,
    Straight      = 1,
    Premultiplied = 2,
    Opaque        = 3,
    Custom        = 4,
};

// The header a file with a DXGI format is written with; a legacy layout, which has none, and a swizzled DXT5, whose channels only its FourCC
// names, always have the legacy one
enum class EDDSHeader : uint8
{
    /** @brief The DX10 header, which says everything about any format */
    DX10 = 0,

    /** @brief The legacy header, which older programs read too, for what it can say and the DX10 one for the rest */
    LegacyWherePossible = 1,
};

// How a legacy header without a DXGI format lays out a pixel: its size and the bits each channel takes
enum class EDDSMaskKind : uint8
{
    /** @brief Red, green, blue and alpha as the masks give them */
    RGB = 0,

    /** @brief Luminance in the red mask, as grey, with alpha */
    Luminance = 1,

    /** @brief Alpha alone */
    Alpha = 2,

    /** @brief Signed bump data: every channel signed, but for an alpha of two bits */
    BumpDuDv = 3,

    /** @brief Signed bump data with luminance: red and green signed, blue not */
    BumpLuminance = 4,

    /** @brief 8-bit indices into the palette after the header, with alpha in the next byte when AlphaMask says so */
    Palette = 5,
};

struct FDDSMasks
{
    EDDSMaskKind Kind     = EDDSMaskKind::RGB;
    uint32       BitCount = 0;

    /** @brief Red, green, blue and alpha */
    uint32 Masks[4] = {};
};

// One mip of one array item or cube face, as the file stores it
struct FDDSSurface
{
    int32 Width  = 0;
    int32 Height = 0;
    int32 Depth  = 1;

    /** @brief Where it starts in FDDSFile::Data, the bytes of a row of pixels or blocks, and the bytes of a depth slice */
    int64 Offset     = 0;
    int64 RowPitch   = 0;
    int64 SlicePitch = 0;
};

struct FDDSFile
{
    EDDSDimension Dimension = EDDSDimension::Texture2D;
    int32         Width     = 0;
    int32         Height    = 0;
    int32         Depth     = 1;
    int32         NumMips   = 1;

    /** @brief The array's items: a cube map's are cubes, of six faces each */
    int32 ArraySize = 1;
    bool  bCube     = false;

    /** @brief The DXGI_FORMAT, or 0 for a legacy layout that Masks describes */
    uint32    Format = 0;
    FDDSMasks Masks;

    /** @brief The colour is stored as sRGB: an _SRGB format, or NVIDIA's sRGB flag on a legacy one */
    bool bSRGB = false;

    /** @brief NVIDIA's tools marked it a normal map, X and Y in red and green */
    bool bNormalMap = false;

    /** @brief A legacy header's FourCC as stored, such as 'DXT5' or a swizzled DXT5's 'xGxR', its first character in the low byte; 0 otherwise */
    uint32 FourCC = 0;

    EDDSAlphaMode AlphaMode = EDDSAlphaMode::Unknown;

    /** @brief A legacy palette's 256 entries, red, green, blue and alpha bytes */
    TArray<uint32> Palette;

    /** @brief Each array item's, or cube face's, mips in turn, as the file stores them; a volume's mips each hold their depth slices */
    TArray<FDDSSurface> Surfaces;
    TArray64<uint8>     Data;
};

struct FORMATDDS_API DDS
{
    /** @return Returns a legacy FourCC as a DDS stores it, its first character in the low byte */
    NODISCARD static constexpr uint32 MakeFourCC(char A, char B, char C, char D)
    {
        return static_cast<uint32>(static_cast<uint8>(A)) | (static_cast<uint32>(static_cast<uint8>(B)) << 8) |
               (static_cast<uint32>(static_cast<uint8>(C)) << 16) | (static_cast<uint32>(static_cast<uint8>(D)) << 24);
    }

    /** @return Returns true when the bytes start with the DDS magic number */
    NODISCARD static bool IsDDS(const uint8* Data, uint64 Size);

    /**
     * @brief Read a DDS file: the DX10 header with any DXGI format a texture can have, and legacy headers by FourCC or by bit masks, as
     * DirectXTex reads them. Video (YUV) formats, and DXGI palette formats, which a DDS can't hold the palette of, are refused by name in
     * OutError, as are cube maps without all six faces
     */
    static bool Read(const uint8* Data, uint64 Size, FDDSFile& OutFile, FString& OutError);

    /**
     * @brief Write a DDS file that Read reads back as the same file: any DXGI format it reads, and a legacy layout with its masks, FourCC or
     * palette. A row of the source may be longer than the pixels in it. NVIDIA's normal map mark goes in a legacy header alone
     * @param OutBytes Receives the file, replacing what it held
     */
    static bool Write(const FDDSFile& File, TArray64<uint8>& OutBytes, FString& OutError, EDDSHeader Header = EDDSHeader::DX10);

    /** @brief Write a DDS to a file, creating the directories its path names */
    static bool WriteFile(const FString& Filename, const FDDSFile& File, FString& OutError, EDDSHeader Header = EDDSHeader::DX10);

    /**
     * @brief Lay out a file to be written, whose format, dimension and sizes are set: Surfaces as the file stores them, and Data of the size
     * they take, for the caller to fill
     */
    static bool LayOutSurfaces(FDDSFile& File, FString& OutError);

    /** @return Returns the surface of a layer, an array item or a cube face counted across the array, and a mip */
    NODISCARD static int32 GetSurfaceIndex(const FDDSFile& File, int32 Layer, int32 Mip);

    /** @return Returns the layers, six for each cube */
    NODISCARD static int32 GetNumLayers(const FDDSFile& File);

    /**
     * @brief Decode a surface to RGBA floats, a depth slice after another: UNORM values in [0, 1], SNORM ones in [-1, 1], integers as their
     * values, floats as they are and sRGB colour as stored; channels the format lacks are 0, and alpha 1
     * @return Returns false with the reason in OutError when there isn't memory for it
     */
    static bool DecodeSurface(const FDDSFile& File, int32 SurfaceIndex, TArray64<float>& OutColors, FString& OutError);

    /** @return Returns the format's name, such as "BC7_UNORM_SRGB", or the legacy layout's, such as "legacy 24-bit RGB" */
    NODISCARD static FString GetFormatName(const FDDSFile& File);

    /** @return Returns true for a block-compressed format, BC1 to BC7 */
    NODISCARD static bool IsBlockCompressed(uint32 Format);

    /** @return Returns true when the format holds values outside [0, 1]: floats, shared exponents and BC6H */
    NODISCARD static bool IsHDR(const FDDSFile& File);

    /** @return Returns true when the format's channels are signed normalized, in [-1, 1]: SNORM formats and legacy bump data */
    NODISCARD static bool IsSigned(const FDDSFile& File);

    /** @return Returns how many of red, green, blue and alpha the format holds, grey and alpha counting as two */
    NODISCARD static int32 GetNumChannels(const FDDSFile& File);
};
