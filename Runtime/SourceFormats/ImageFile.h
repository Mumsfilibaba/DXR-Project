#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

// The image formats ImageFile recognises, by their magic or, for TGA, which has none, a header every field of which a TGA can have
enum class EImageFileFormat : uint8
{
    Unknown,
    PNG,
    JPEG,
    BMP,
    GIF,
    PSD,
    PIC,
    PNM,
    Radiance,
    TGA,
};

// How the decoded samples are held
enum class EImageSampleType : uint8
{
    Bytes,
    Shorts,
    Floats,
};

struct FDecodedImage
{
    int32            Width      = 0;
    int32            Height     = 0;
    EImageFileFormat Format     = EImageFileFormat::Unknown;
    EImageSampleType SampleType = EImageSampleType::Bytes;

    /** @brief The channels the image has: 1 grey, 2 grey and alpha, 3 colour, 4 colour and alpha */
    int32 NumChannels = 0;

    /** @brief RGBA, row by row from the top, in whichever of these SampleType names: bytes, 16-bit samples, or floats (Radiance, 32-bit PSD, PFM) */
    TArray64<uint8>  Pixels;
    TArray64<uint16> Samples;
    TArray64<float>  Colors;

    /** @brief What the format's reader read past */
    TArray<FString> Warnings;
};

struct SOURCEFORMATS_API ImageFile
{
    /** @return Returns which format the bytes are, by each reader's magic, TGA last as it has none */
    NODISCARD static EImageFileFormat Identify(const uint8* Data, uint64 Size);

    /**
     * @brief Decode an image of any format Identify names, through its reader, into RGBA at the depth it holds: 12-bit JPEG samples scaled
     * to 16 bits, a GIF's first frame. OpenEXR, DDS and TIFF, which have pages, layers and mips of their own, are read by their readers
     */
    static bool Read(const uint8* Data, uint64 Size, FDecodedImage& OutImage, FString& OutError);
};
