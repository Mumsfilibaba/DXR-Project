#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/Optional.h"
#include "Core/Containers/String.h"
#include "Core/Image/Chromaticities.h"
#include "Core/Image/ImageView.h"

enum class EPNGColorType : uint8
{
    Grey      = 0,
    RGB       = 2,
    Palette   = 3,
    GreyAlpha = 4,
    RGBA      = 6,
};

// cICP: the colour space by ITU-T H.273's code points, sRGB being primaries 1 and transfer 13
struct FPNGCodingPoints
{
    uint8 Primaries  = 0;
    uint8 Transfer   = 0;
    uint8 Matrix     = 0;
    bool  bFullRange = false;
};

struct FPNGImage
{
    int32         Width     = 0;
    int32         Height    = 0;
    EPNGColorType ColorType = EPNGColorType::Grey;

    /** @brief The bits a sample holds as stored: 1, 2, 4, 8 or 16 */
    int32 BitDepth = 0;

    /** @brief Stored in Adam7's seven passes rather than row by row */
    bool bInterlaced = false;

    /**
     * @brief The channels the file stores, counted as stb_image counts them: 1 grey, 2 grey and alpha, 3 RGB, 4 RGBA, and a palette 3, or
     * 4 when tRNS gives it transparency; a grey or RGB key colour in tRNS doesn't count, though the pixels have its alpha
     */
    int32 NumChannels = 0;

    /** @brief RGBA bytes, row by row from the top, for samples of 8 bits or fewer: palettes looked up, grey of fewer bits scaled to 8 */
    TArray64<uint8> Pixels;

    /** @brief RGBA 16-bit samples instead, for 16-bit images */
    TArray64<uint16> Samples;

    /** @brief gAMA: the gamma the samples were encoded with, 1/2.2 as 0.45455 for sRGB-like images */
    TOptional<float> Gamma;

    /** @brief cHRM */
    TOptional<FChromaticities> Chromaticities;

    /** @brief sRGB: its rendering intent, 0 to 3 */
    TOptional<uint8> SRGBIntent;

    /** @brief cICP, which overrides every other colour chunk */
    TOptional<FPNGCodingPoints> CodingPoints;

    /** @brief iCCP: the embedded ICC profile's name, and the profile inflated; empty without one */
    FString       ICCProfileName;
    TArray<uint8> ICCProfile;

    /** @brief eXIf: the Exif block as stored; empty without one */
    TArray<uint8> Exif;

    /** @brief The Exif block's orientation, 1 to 8, or 0 without one; read for the importer to warn of, not applied */
    uint16 Orientation = 0;

    /** @brief An APNG: acTL says it's animated. Its default image, the IDAT one, is what's decoded */
    bool bAnimated = false;

    /** @brief Damage read past: an ICC profile that doesn't inflate */
    TArray<FString> Warnings;
};

// What a written PNG says about its colours, each chunk only when it's set
struct FPNGWriteOptions
{
    /** @brief gAMA: the gamma the samples were encoded with, 1/2.2 as 0.45455 for sRGB-like images */
    TOptional<float> Gamma;

    /** @brief sRGB: its rendering intent, 0 to 3; not beside an ICC profile */
    TOptional<uint8> SRGBIntent;

    /** @brief iCCP: an ICC profile and its name, 1 to 79 printable ASCII characters; without a profile there's no chunk */
    FString       ICCProfileName;
    TArray<uint8> ICCProfile;
};

struct FORMATPNG_API PNG
{
    /** @return Returns true when the bytes start with the PNG signature */
    NODISCARD static bool IsPNG(const uint8* Data, uint64 Size);

    /**
     * @brief Read a PNG: every colour type and bit depth, palettes and tRNS, Adam7 and every filter, each chunk's CRC checked, the colour
     * and metadata chunks kept. What isn't a PNG that can be read, such as an unknown critical chunk or Apple's CgBI, is refused with the
     * reason in OutError
     * @param bDecode Decode the pixels; without it only the header and the chunks before the image data are read
     */
    static bool Read(const uint8* Data, uint64 Size, bool bDecode, FPNGImage& OutImage, FString& OutError);

    /**
     * @brief Write a PNG: 8 or 16 bits a sample, of grey, grey and alpha, RGB or RGBA by the image's channels
     * @param OutBytes Receives the file, replacing what it held
     */
    static bool Write(const FImageView& Image, TArray64<uint8>& OutBytes, FString& OutError, const FPNGWriteOptions& Options = FPNGWriteOptions());

    /** @brief Write a PNG to a file, creating the directories its path names */
    static bool WriteFile(const FString& Filename, const FImageView& Image, FString& OutError, const FPNGWriteOptions& Options = FPNGWriteOptions());
};
