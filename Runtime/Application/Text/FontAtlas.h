#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/Map.h"
#include "Core/Containers/Set.h"
#include "Core/Containers/UniquePtr.h"
#include "Application/Layout/LayoutTypes.h"
#include "Core/Templates/Utility/NonCopyable.h"

struct FGlyph
{
    FGlyph()
        : AtlasRectangle()
        , BearingX(0)
        , BearingY(0)
        , Advance(0)
    {
    }

    /** @brief The region of the atlas holding this glyph, in pixels. */
    FRectangle AtlasRectangle;

    /** @brief Offset from the pen to the left edge of the glyph, in pixels. */
    int32 BearingX;

    /** @brief Offset from the baseline down to the top edge of the glyph, in pixels. */
    int32 BearingY;

    /** @brief How far the pen moves after this glyph, in pixels. */
    int32 Advance;
};

class APPLICATION_API FFontAtlas : public FNonCopyable
{
public:

    /** @brief The first codepoint packed when the atlas is built. */
    static constexpr int32 FirstCodepoint = 32;

    /** @brief One past the last codepoint packed when the atlas is built. */
    static constexpr int32 LastCodepoint = 127;

    /** @brief The number of glyphs packed when the atlas is built. */
    static constexpr int32 GlyphCount = LastCodepoint - FirstCodepoint;

    /** @brief How many codepoints a page covers, which is the unit anything past the built range arrives in. */
    static constexpr int32 CodepointsPerPage = 128;

    /** @brief One past the highest codepoint that can be asked for, which is one past the last Unicode code point. */
    static constexpr int32 MaxCodepoint = 0x110000;

public:
    FFontAtlas();
    ~FFontAtlas();

    /**
     * @brief Rasterizes the printable ASCII range of a font into the atlas, and keeps the font data so that
     * anything outside that range can be rasterized later. The atlas is grown until every glyph fits, so a
     * large pixel height does not silently drop glyphs.
     *
     * @param InFontData    The contents of a TrueType or OpenType file, a collection's first font being the one used.
     * @param InPixelHeight The height to rasterize at, in pixels.
     * @return True when the font parsed and every glyph was packed.
     */
    bool Build(const TArray<uint8>& InFontData, int32 InPixelHeight);

    /**
     * @brief Looks up a glyph, rasterizing the page holding it when it is asked for the first time. A page
     * that arrives this way bumps the revision, which is how a renderer learns its texture went stale, and
     * where it does not fit it lays every page out again on a bigger sheet. That last case moves the
     * glyphs, so a reference from an earlier call is only good until the next call that packs a page.
     *
     * A codepoint the face lacks is drawn from a font installed with the operating system that has it, sized to
     * the same em, which is how the editor's fonts show Chinese, Japanese and Korean. One that no font has gets the
     * face's missing-glyph box.
     *
     * @param Codepoint The codepoint to look up.
     * @return The glyph, or the glyph for space when the codepoint is out of range or could not be packed.
     */
    NODISCARD const FGlyph& GetGlyph(int32 Codepoint) const;

    /**
     * @brief Gets the kerning between two codepoints, which is the correction a pair carries over the sum
     * of their advances.
     *
     * @param Codepoint     The codepoint on the left.
     * @param NextCodepoint The codepoint on the right.
     * @return The correction in pixels, negative where the pair tucks together and zero where the face
     * has none for the pair or lacks either of its characters.
     */
    NODISCARD int32 GetKerning(int32 Codepoint, int32 NextCodepoint) const;

    NODISCARD FORCEINLINE int32 GetWidth()      const { return Width; }
    NODISCARD FORCEINLINE int32 GetHeight()     const { return Height; }
    NODISCARD FORCEINLINE int32 GetLineHeight() const { return LineHeight; }
    NODISCARD FORCEINLINE int32 GetAscent()     const { return Ascent; }
    NODISCARD FORCEINLINE int32 GetDescent()    const { return Descent; }

    /**
     * @brief Gets the rasterized pixels, in the RGBA8 layout FTextureFactory expects.
     *
     * @return The pixels, white with the glyph coverage in alpha, in tightly packed rows of GetWidth()
     * texels, and only meaningful once IsValid() reports true.
     */
    NODISCARD FORCEINLINE const uint8* GetPixels() const
    {
        return Pixels.Data();
    }

    /**
     * @brief Gets how tall a capital is.
     *
     * @return The distance in pixels from the baseline up to the top of the rasterized 'H', falling back
     * to the ascent when that glyph did not rasterize.
     */
    NODISCARD FORCEINLINE int32 GetCapHeight() const
    {
        return CapHeight;
    }

    /**
     * @brief Gets the counter a renderer watches to tell that its texture went stale.
     *
     * @return The revision, bumped by every Build that succeeded and by every page rasterized since.
     */
    NODISCARD FORCEINLINE uint64 GetRevision() const
    {
        return Revision;
    }

    /**
     * @brief Gets the revision the atlas last changed size or moved its glyphs at.
     *
     * @return The revision, before which a texture has to be made again whole rather than updated.
     */
    NODISCARD FORCEINLINE uint64 GetLayoutRevision() const
    {
        return LayoutRevision;
    }

    /**
     * @brief Gets what a texture made at the layout revision is missing.
     *
     * @return The texels changed since then, empty when nothing was.
     */
    NODISCARD FORCEINLINE const FRectangle& GetChangedSinceLayout() const
    {
        return ChangedSinceLayout;
    }

    /** @return True when a Build succeeded and there are pixels to upload, so the atlas can be drawn from. */
    NODISCARD FORCEINLINE bool IsValid() const
    {
        return !Pixels.IsEmpty();
    }

private:
    struct FPackState;
    struct FPage;

    bool PackAtSize(int32 InWidth, int32 InHeight, const TArray<int32>& PageIndices);
    bool PackPage(int32 PageIndex, FRectangle& OutPackedRegion) const;
    bool RasterizePage(int32 PageIndex) const;
    void ExpandCoverage(const FRectangle& Region) const;
    void ClearPages() const;
    void MarkLayoutChanged() const;
    void Reset();

    NODISCARD const FGlyph* FindGlyph(int32 Codepoint) const;

    mutable TArray<uint8>                  Pixels;
    TArray<uint8>                          FontData;
    int32                                  PixelHeight;
    int32                                  Width;
    int32                                  Height;
    int32                                  LineHeight;
    int32                                  Ascent;
    int32                                  Descent;
    int32                                  CapHeight;
    mutable TArray<uint8>                  Coverage;
    mutable TMap<int32, TUniquePtr<FPage>> Pages;
    mutable TArray<int32>                  PackedPages;
    mutable TSet<int32>                    UnpackablePages;
    mutable TUniquePtr<FPackState>         PackState;
    mutable const FPage*                   FirstPage;
    mutable uint64                         Revision;
    mutable uint64                         LayoutRevision;
    mutable FRectangle                     ChangedSinceLayout;
};
