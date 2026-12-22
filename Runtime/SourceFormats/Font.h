#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"
#include "Core/Containers/UniquePtr.h"
#include "Core/Math/Vector2.h"
#include "Core/Templates/Utility/NonCopyable.h"

enum class EFontSegment : uint8
{
    Line = 0,
    Quadratic,
    Cubic,
};

struct FFontSegment
{
    EFontSegment Type = EFontSegment::Line;

    /** @brief A curve's control points, a quadratic one's only the first */
    FVector2 Control0;
    FVector2 Control1;

    FVector2 End;
};

struct FFontContour
{
    FVector2 Start;

    /** @brief Its segments in the outline's Segments, the last of which ends at its start */
    int32 FirstSegment = 0;
    int32 NumSegments  = 0;
};

/** @brief A glyph's contours in font units, up being positive, filled where they wind around a point other than zero times */
struct FFontOutline
{
    TArray<FFontContour> Contours;
    TArray<FFontSegment> Segments;
};

struct FFontVerticalMetrics
{
    /** @brief How far the line reaches over the baseline and under it, the second one negative, and the space to the next line, in font units */
    int32 Ascent  = 0;
    int32 Descent = 0;
    int32 LineGap = 0;
};

/** @brief The names a font has for itself, as its name table numbers them */
enum class EFontName : uint16
{
    Copyright            = 0,
    Family               = 1,
    Subfamily            = 2,
    FullName             = 4,
    Version              = 5,
    PostScriptName       = 6,
    TypographicFamily    = 16,
    TypographicSubfamily = 17,
};

// A face of a TrueType or OpenType font. It reads from the bytes it was loaded from, which have to stay as they are for as long as it's used
class SOURCEFORMATS_API FFontFace : public FNonCopyable
{
public:

    /** @return Returns true when the bytes start as a font or a collection of them does */
    NODISCARD static bool IsFont(const uint8* Data, uint64 Size);

    /** @return Returns how many faces the file has: 1 for a font, a collection's for one (.ttc, .otc), and 0 for anything else */
    NODISCARD static int32 GetNumFaces(const uint8* Data, uint64 Size);

    /** @return Returns the OpenType tag of the script a code point is written in, such as 'latn', or 0 for one that several share */
    NODISCARD static uint32 FindScript(int32 Codepoint);

public:
    FFontFace();
    ~FFontFace();

    /**
     * @brief Load a face: its directory, metrics, character map, kerning and what its outlines need, glyf or CFF or CFF2. A variable font is
     * its default instance. WOFF and WOFF2, a font packed for the web, are refused by name, as is a face without outlines
     * @param FaceIndex The face of a collection, 0 for a font
     * @return Returns false for a font that can't be read, with why in OutError, and the face then has nothing
     */
    bool Load(const uint8* InData, uint64 InSize, int32 FaceIndex, FString& OutError);

    /** @return Returns the glyph of a code point, or 0, which is the font's missing glyph, when it has none for it */
    NODISCARD int32 FindGlyph(int32 Codepoint) const;

    /** @return Returns the glyph of a code point with a variation selector after it, or that of the code point when the font has none for both */
    NODISCARD int32 FindGlyph(int32 Codepoint, int32 VariationSelector) const;

    /** @return Returns how far the pen moves after a glyph, in font units */
    NODISCARD int32 GetAdvance(int32 Glyph) const;

    /** @return Returns how far right of the pen a glyph starts, in font units */
    NODISCARD int32 GetLeftSideBearing(int32 Glyph) const;

    /**
     * @brief Get what a pair of glyphs corrects the first one's advance by, from the font's kern feature (GPOS), or from its kern table when
     * the script has no such feature, as Windows takes them
     * @param Script The script's tag, whose lookups are used, or the font's default ones without one or when it has none for it
     * @return Returns the correction in font units, negative where the pair moves closer
     */
    NODISCARD int32 GetKerning(int32 LeftGlyph, int32 RightGlyph, uint32 Script = 0) const;

    /** @brief Read a glyph's outline, which is empty for one without any, such as a space. False when it's damaged, with what was read of it */
    bool ReadOutline(int32 Glyph, FFontOutline& OutOutline) const;

    /** @return Returns one of the font's names, in English when it has it so, or an empty one when it doesn't have it */
    NODISCARD FString GetName(EFontName Name) const;

    /** @return Returns the scale from font units that makes a line, from its ascent to its descent, this many pixels tall */
    NODISCARD float GetScaleForLineHeight(float Pixels) const;

    /** @return Returns the scale from font units that makes the em, which a font's size is given as, this many pixels */
    NODISCARD float GetScaleForEm(float Pixels) const;

    NODISCARD FORCEINLINE int32 GetNumGlyphs()  const { return NumGlyphs; }
    NODISCARD FORCEINLINE int32 GetUnitsPerEm() const { return UnitsPerEm; }

    /** @brief The line's metrics from hhea, which text is laid out with, and the ones OS/2 has for typography, the same without that table */
    NODISCARD FORCEINLINE const FFontVerticalMetrics& GetVerticalMetrics()    const { return VerticalMetrics; }
    NODISCARD FORCEINLINE const FFontVerticalMetrics& GetTypographicMetrics() const { return TypographicMetrics; }

    /** @brief The height of a capital and of a small letter without an ascender, in font units, 0 when the font doesn't say */
    NODISCARD FORCEINLINE int32 GetCapHeight() const { return CapHeight; }
    NODISCARD FORCEINLINE int32 GetXHeight()   const { return XHeight; }

    /** @brief The weight, 400 being regular and 700 bold */
    NODISCARD FORCEINLINE int32 GetWeight() const { return Weight; }

    NODISCARD FORCEINLINE bool IsItalic() const { return bItalic; }

private:
    struct FTables;

    bool LoadTables(const uint8* InData, uint64 InSize, int32 FaceIndex, FString& OutError);

    // Where the tables read as they're needed are, and what was made of the others
    TUniquePtr<FTables>  Tables;
    FFontVerticalMetrics VerticalMetrics;
    FFontVerticalMetrics TypographicMetrics;
    int32                NumGlyphs;
    int32                UnitsPerEm;
    int32                CapHeight;
    int32                XHeight;
    int32                Weight;
    bool                 bItalic;
};
