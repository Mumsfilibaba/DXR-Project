#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

// Which member of the family the file is, by its magic
enum class EPNMKind : uint8
{
    BitmapASCII,
    GreyASCII,
    ColorASCII,
    Bitmap,
    Grey,
    Color,
    Arbitrary,
    FloatGrey,
    FloatColor,
};

struct FPNMImage
{
    int32    Width  = 0;
    int32    Height = 0;
    EPNMKind Kind   = EPNMKind::Grey;

    /** @brief The largest sample value, 1 for a bitmap; 0 for PFM's floats */
    int32 MaxValue = 0;

    /** @brief The channels the image has: 1 grey, 2 grey and alpha, 3 colour, 4 colour and alpha */
    int32 NumChannels = 0;

    /** @brief RGBA bytes, row by row from the top, for a largest value of 255 or less, samples scaled to 0 to 255 */
    TArray64<uint8> Pixels;

    /** @brief RGBA 16-bit samples instead, scaled to 0 to 65535, for a largest value past 255 */
    TArray64<uint16> Samples;

    /** @brief RGBA floats instead, for PFM, as stored; the size of PFM's scale isn't applied, as most readers don't apply it */
    TArray64<float> Colors;

    /** @brief Damage read past: samples cut short, values past the largest */
    TArray<FString> Warnings;
};

struct SOURCEFORMATS_API PNM
{
    /** @return Returns true when the bytes start with a PNM magic: P1 to P7, PF or Pf, followed by white space */
    NODISCARD static bool IsPNM(const uint8* Data, uint64 Size);

    /**
     * @brief Read a Netpbm image: PBM, PGM and PPM in their ASCII and binary forms at any largest value up to 65535, PAM with its tuple
     * types (black and white, greyscale and RGB, each with or without alpha), and PFM's grey and colour floats in either byte order, rows
     * bottom first as PFM stores them. Samples are scaled from the largest value to 8 or 16 bits; a bitmap's 1 is black. Only the first
     * image of a file holding several is read. What isn't one that can be read is refused with the reason in OutError
     * @param bDecode Decode the samples; without it only the header is read
     */
    static bool Read(const uint8* Data, uint64 Size, bool bDecode, FPNMImage& OutImage, FString& OutError);
};
