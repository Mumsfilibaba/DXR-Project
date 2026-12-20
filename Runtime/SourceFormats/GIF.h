#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

struct FGIFImage
{
    /** @brief The logical screen, which every frame is drawn onto */
    int32 Width  = 0;
    int32 Height = 0;

    /** @brief The images the file holds */
    int32 NumFrames = 0;

    /** @brief The frame Pixels holds the canvas as of */
    int32 Frame = 0;

    /** @brief The channels the image has: 4 when the canvas has transparent pixels (or, read without decoding, may have), 3 otherwise */
    int32 NumChannels = 0;

    /** @brief The canvas as RGBA bytes, row by row from the top: transparent where no frame has drawn */
    TArray64<uint8> Pixels;

    /** @brief Damage read past: LZW data cut short or holding a code it can't have, indices past the colour table's end */
    TArray<FString> Warnings;
};

struct SOURCEFORMATS_API GIF
{
    /** @return Returns true when the bytes start with "GIF87a" or "GIF89a" */
    NODISCARD static bool IsGIF(const uint8* Data, uint64 Size);

    /**
     * @brief Read a GIF: GIF87a and GIF89a, LZW at every code width with clear codes and a full table kept, interlaced images, global and
     * local colour tables, and transparency and disposal from the graphic control extension. Frame picks the frame: the canvas starts
     * transparent, each frame up to it is drawn over it where its pixels aren't transparent, and before the next, its area is cleared
     * (disposal 2) or put back as it was (disposal 3), as browsers compose animations. What isn't a GIF that can be read is refused with the
     * reason in OutError
     * @param bDecode Decode the pixels; without it only the frames are counted
     */
    static bool Read(const uint8* Data, uint64 Size, bool bDecode, int32 Frame, FGIFImage& OutImage, FString& OutError);
};
