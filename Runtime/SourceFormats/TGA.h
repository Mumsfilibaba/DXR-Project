#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

struct FTGAImage
{
    int32 Width  = 0;
    int32 Height = 0;

    /** @brief The image type as stored: 1 colour-mapped, 2 true colour, 3 grey, and 9, 10 and 11 the same run-length encoded */
    uint8 ImageType = 0;

    /** @brief The bits a stored pixel takes, or a colour map index */
    int32 PixelDepth = 0;

    /** @brief The bits a colour map entry takes, 0 without a colour map */
    int32 MapEntryDepth = 0;

    /** @brief The alpha bits the image descriptor gives each pixel */
    int32 AlphaBits = 0;

    /** @brief TGA 2.0's extension area's attribute type, or -1 without one: 0, 1 and 2 no alpha, 3 alpha, 4 premultiplied alpha */
    int32 AttributeType = -1;

    /** @brief The channels the image has after its alpha is decided: 1 grey, 2 grey and alpha, 3 colour, 4 colour and alpha */
    int32 NumChannels = 0;

    /** @brief RGBA bytes, row by row from the top, alpha straight (premultiplied images unpremultiplied) and 255 without alpha */
    TArray64<uint8> Pixels;

    /** @brief Damage read past: image data cut short, colour map indices past the map's end */
    TArray<FString> Warnings;
};

struct SOURCEFORMATS_API TGA
{
    /** @return Returns true when the first 18 bytes are a TGA header this reader takes: TGA has no signature, so it's a check that every field is one a TGA can have */
    NODISCARD static bool IsTGA(const uint8* Data, uint64 Size);

    /**
     * @brief Read a TGA: colour-mapped, true colour and grey, raw or run-length encoded, at 8, 15, 16, 24 and 32 bits, every origin,
     * colour maps of 15, 16, 24 and 32-bit entries, and TGA 2.0's extension area for whether there's alpha. A 32-bit pixel's fourth
     * byte is alpha, as every reader takes it, unless the extension area says otherwise or it's zero everywhere while the header gives
     * no alpha bits; a 16-bit pixel's attribute bit is alpha when the header gives one alpha bit, unless it's clear everywhere. 5-bit
     * channels are expanded by repeating their top bits. What isn't a TGA that can be read is refused with the reason in OutError
     * @param bDecode Decode the pixels; without it only the header and the extension area are read
     */
    static bool Read(const uint8* Data, uint64 Size, bool bDecode, FTGAImage& OutImage, FString& OutError);
};
