#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

// How the frame header says the image was coded: its SOF marker
enum class EJPEGProcess : uint8
{
    Baseline,
    ExtendedHuffman,
    ProgressiveHuffman,
    LosslessHuffman,
    ExtendedArithmetic,
    ProgressiveArithmetic,
};

// What the components hold, from the JFIF and Adobe markers and the component IDs, or as a caller says
enum class EJPEGColorSpace : uint8
{
    Unknown,
    Grey,
    YCbCr,
    RGB,
    CMYK,
    YCCK,
};

// For a stream that isn't a whole file on its own, such as a TIFF's JPEG strips
struct FJPEGDecodeOptions
{
    /** @brief An abbreviated stream of tables (DQT, DHT, DAC, DRI) read before the image's own, as a TIFF's JPEGTables holds */
    const uint8* Tables     = nullptr;
    uint64       TablesSize = 0;

    /** @brief What the components hold when the caller knows, as a TIFF's photometric interpretation says; Unknown takes it from the file */
    EJPEGColorSpace ColorSpace = EJPEGColorSpace::Unknown;
};

struct FJPEGImage
{
    int32        Width   = 0;
    int32        Height  = 0;
    EJPEGProcess Process = EJPEGProcess::Baseline;

    /** @brief The bits a sample holds: 8 or 12 for a DCT process, 2 to 16 for a lossless one */
    int32 Precision = 8;

    /** @brief The components the frame holds: 1, 3 or 4 */
    int32 NumComponents = 0;

    /** @brief What the components hold, as decoded into RGB */
    EJPEGColorSpace ColorSpace = EJPEGColorSpace::Unknown;

    /** @brief The channels the image has, counted as stb_image counts them: 1 for grey, 3 for anything in colour */
    int32 NumChannels = 0;

    /** @brief RGBA bytes, row by row from the top, for samples of 8 bits or fewer, scaled to 8; alpha is always opaque */
    TArray64<uint8> Pixels;

    /** @brief RGBA samples at the image's own precision instead, 0 to 2^Precision - 1, for samples of more than 8 bits */
    TArray64<uint16> Samples;

    /** @brief The APP0 JFIF marker was there */
    bool bJFIF = false;

    /** @brief The APP14 Adobe marker was there, and its colour transform: 0 none, 1 YCbCr, 2 YCCK */
    bool  bAdobe         = false;
    uint8 AdobeTransform = 0;

    /** @brief Exif's orientation, 1 to 8, or 0 without one; read for the importer to warn of, not applied */
    uint16 Orientation = 0;

    /** @brief The ICC profile from its APP2 markers, put back together in order; empty without one */
    TArray<uint8> ICCProfile;

    /** @brief The Exif block from APP1 as stored, after its "Exif" header; empty without one */
    TArray<uint8> Exif;

    /** @brief Damage the decoder read past, as libjpeg warns of it: entropy-coded data cut short, a missing restart marker */
    TArray<FString> Warnings;
};

struct FORMATJPEG_API JPEG
{
    /** @return Returns true when the bytes start with the SOI marker and another marker after it */
    NODISCARD static bool IsJPEG(const uint8* Data, uint64 Size);

    /**
     * @brief Read a JPEG: baseline, extended and progressive, Huffman or arithmetic coded, at 8 or 12 bits, and lossless (Huffman) at
     * 2 to 16; every sampling factor, restart markers, the Adobe colour transforms (YCbCr, YCCK and CMYK, as inverted CMYK), and the
     * Exif orientation and ICC profile kept. Decoded as libjpeg-turbo does by default: its integer IDCT, its "fancy" upsampling and its
     * YCbCr conversion, so the pixels are libjpeg-turbo's. Hierarchical and lossless arithmetic frames, which libjpeg doesn't read
     * either, are refused with the reason in OutError
     * @param bDecode Decode the pixels; without it only the markers up to the frame header are read
     */
    static bool Read(const uint8* Data, uint64 Size, bool bDecode, FJPEGImage& OutImage, FString& OutError, const FJPEGDecodeOptions& Options = FJPEGDecodeOptions());
};
