#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

enum class EPSDColorMode : uint8
{
    Bitmap       = 0,
    Grey         = 1,
    Indexed      = 2,
    RGB          = 3,
    CMYK         = 4,
    Multichannel = 7,
    Duotone      = 8,
    Lab          = 9,
};

struct FPSDLayer
{
    /** @brief Its Unicode name when it has one, else the one its record holds */
    FString Name;

    /** @brief Its bounds on the canvas, which they can run past: top and left in it, bottom and right just past it */
    int32 Top    = 0;
    int32 Left   = 0;
    int32 Bottom = 0;
    int32 Right  = 0;

    /** @brief Its opacity, 0 to 255, which reading it doesn't apply */
    uint8 Opacity = 255;

    /** @brief It's shown, not hidden */
    bool bVisible = true;

    /** @brief The start or end of a group, which has no pixels of its own */
    bool bGroup = false;

    /** @brief It has a transparency channel */
    bool bTransparent = false;
};

struct FPSDImage
{
    int32         Width     = 0;
    int32         Height    = 0;
    EPSDColorMode ColorMode = EPSDColorMode::RGB;

    /** @brief A large document (PSB, version 2) rather than a PSD */
    bool bLargeDocument = false;

    /** @brief The bits a sample holds: 1, 8, 16 or 32 */
    int32 Depth = 8;

    /** @brief The channels the composite stores, colour and extra ones */
    int32 NumStoredChannels = 0;

    /** @brief The composite's compression: 0 raw, 1 PackBits, 2 ZIP, 3 ZIP with prediction */
    uint16 Compression = 0;

    /** @brief The layer count, negative when the composite's first extra channel is its transparency, as Photoshop marks it */
    int32 LayerCount = 0;

    /** @brief The image read has alpha: the composite's transparency channel or an indexed image's transparent index, or a layer's */
    bool bTransparent = false;

    /** @brief The layers, bottom first as the document has them, groups' starts and ends among them */
    TArray<FPSDLayer> Layers;

    /** @brief The channels the image has, counted as stb_image counts them: 1 grey, 2 grey and alpha, 3 colour, 4 colour and alpha */
    int32 NumChannels = 0;

    /** @brief RGBA bytes, row by row from the top, for 1 and 8-bit documents, alpha straight */
    TArray64<uint8> Pixels;

    /** @brief RGBA 16-bit samples instead, for 16-bit documents */
    TArray64<uint16> Samples;

    /** @brief RGBA floats instead, for 32-bit documents, which Photoshop keeps linear */
    TArray64<float> Colors;

    /** @brief The ICC profile from the image resources, empty without one */
    TArray<uint8> ICCProfile;

    /** @brief Damage read past: compressed rows cut short, data ending early */
    TArray<FString> Warnings;
};

struct SOURCEFORMATS_API PSD
{
    /** @return Returns true when the bytes start with "8BPS" and version 1 (PSD) or 2 (PSB) */
    NODISCARD static bool IsPSD(const uint8* Data, uint64 Size);

    /**
     * @brief Read a PSD or PSB's composite image: bitmap, grey, indexed, RGB, CMYK, Lab, duotone and multichannel documents at every depth
     * each takes (1, 8, 16 and 32 bits), raw, PackBits (16-bit rows too) and ZIP with or without prediction. The first channel past the
     * colour ones is transparency only when the layer count is negative, from the layer section or 16 and 32-bit documents' Lr16 and Lr32
     * blocks, as Photoshop marks it; Photoshop mattes a transparent composite against white, which is undone. CMYK is inverted ink as
     * Photoshop stores it, Lab is taken from D50 to sRGB, duotone is its grey image, and multichannel is its first channel as grey or its
     * first three as RGB. A document saved without a composite, "Maximize Compatibility" off, is refused naming it, as are others that can't
     * be read, with the reason in OutError. The layer records are read into Layers, from the layer section or a 16 or 32-bit document's
     * Lr16 or Lr32 block
     * @param bDecode Decode the image; without it only the header and sections before the composite are read
     * @param LayerIndex A layer to read instead of the composite, by its place in Layers: its colour and transparency on the canvas, raw,
     * PackBits or ZIP with or without prediction, transparent black where it doesn't reach; its opacity, masks and blending aren't applied
     */
    static bool Read(const uint8* Data, uint64 Size, bool bDecode, FPSDImage& OutImage, FString& OutError, int32 LayerIndex = -1);

    /**
     * @brief Read as above, a layer picked by its name instead: the topmost of the layers that aren't groups' starts or ends, a warning
     * added when others have the name too, refused listing the names when none has it; an empty name reads the composite
     */
    static bool Read(const uint8* Data, uint64 Size, bool bDecode, FPSDImage& OutImage, FString& OutError, const FString& LayerName);
};
