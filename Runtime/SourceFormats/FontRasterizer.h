#pragma once
#include "SourceFormats/Font.h"

/** @brief The pixels a glyph covers, from the pen on its baseline, right and down being positive, Right and Bottom just past them */
struct FFontPixelBounds
{
    NODISCARD FORCEINLINE int32 GetWidth()  const { return Right - Left; }
    NODISCARD FORCEINLINE int32 GetHeight() const { return Bottom - Top; }

    int32 Left   = 0;
    int32 Top    = 0;
    int32 Right  = 0;
    int32 Bottom = 0;
};

struct SOURCEFORMATS_API FontRasterizer
{
    /** @brief How far from a line, in pixels, the middle of a curve can be for a line to be drawn instead */
    static constexpr float DefaultFlatness = 0.35f;

    /** @return Returns the pixels an outline's points are in, those its curves only bend towards too, at a scale from font units to pixels */
    NODISCARD static FFontPixelBounds GetPixelBounds(const FFontOutline& Outline, float Scale);

    /**
     * @brief Draw an outline as how much of each pixel it covers, 0 to 255, the exact area of the lines its curves are split into. Where contours
     * overlap the areas they cover add up to at most a whole pixel
     * @param Bounds The pixels to draw, the outline being cut off at their edges
     * @param Output Bounds' rows from the top, RowPitch bytes apart, every pixel of which is written
     */
    static void Rasterize(const FFontOutline& Outline, float Scale, const FFontPixelBounds& Bounds, uint8* Output, int32 RowPitch, float Flatness = DefaultFlatness);
};
