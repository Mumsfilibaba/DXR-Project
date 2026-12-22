#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

// Which header the bitmap has, by its size
enum class EBMPHeader : uint8
{
    OS2V1,
    OS2V2,
    Info,
    V2,
    V3,
    V4,
    V5,
};

struct FBMPImage
{
    int32      Width  = 0;
    int32      Height = 0;
    EBMPHeader Header = EBMPHeader::Info;

    /** @brief The bits a pixel takes: 1, 2, 4, 8, 16, 24 or 32, or 0 for an embedded PNG or JPEG */
    int32 BitsPerPixel = 0;

    /** @brief The compression as stored: 0 none, 1 RLE8, 2 RLE4, 3 bitfields (RLE24's 4 for OS/2), 4 JPEG, 5 PNG, 6 bitfields with alpha */
    uint32 Compression = 0;

    /** @brief Rows stored top first, by a negative height */
    bool bTopDown = false;

    /** @brief The channels the image has, counted as stb_image counts them: 3 for colour, 4 when it has alpha */
    int32 NumChannels = 0;

    /** @brief RGBA bytes, row by row from the top, 255 without alpha */
    TArray64<uint8> Pixels;

    /** @brief A V5 header's embedded ICC profile, or an embedded PNG or JPEG's; empty without one */
    TArray<uint8> ICCProfile;

    /** @brief An embedded PNG or JPEG's Exif orientation, 1 to 8, or 0 without one */
    uint16 Orientation = 0;

    /** @brief Damage read past: pixel data cut short, palette indices past the palette's end */
    TArray<FString> Warnings;
};

struct FORMATBMP_API BMP
{
    /** @return Returns true when the bytes start with "BM" and a header size BMP has */
    NODISCARD static bool IsBMP(const uint8* Data, uint64 Size);

    /**
     * @brief Read a BMP: OS/2 1.x and 2.x headers and Windows' from BITMAPINFOHEADER to V5, at 1, 2, 4, 8, 16, 24 and 32 bits, RLE8, RLE4
     * and OS/2's RLE24 with their deltas and ends of line, bitfields with alpha, rows either way up, and a PNG or JPEG inside handed to
     * those readers. A field of a bitfield is expanded to 8 bits by repeating its bits, or cut to its top 8; pixels RLE skips take palette
     * entry 0; a 32-bit pixel's unused fourth byte is alpha, unless it's zero everywhere. What isn't a BMP that can be read, such as an
     * OS/2 bitmap array or a CMYK bitmap, is refused with the reason in OutError
     * @param bDecode Decode the pixels; without it only the headers are read
     */
    static bool Read(const uint8* Data, uint64 Size, bool bDecode, FBMPImage& OutImage, FString& OutError);
};
