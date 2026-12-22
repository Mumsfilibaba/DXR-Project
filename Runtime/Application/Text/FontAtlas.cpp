#include "Application/Text/FontAtlas.h"
#include "Core/Filesystem/File.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/OutputDeviceManager.h"
#include "Core/Platform/CriticalSection.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Platform/PlatformMisc.h"
#include "Core/Threading/ScopedLock.h"
#include "SourceFormats/Font.h"
#include "SourceFormats/FontRasterizer.h"
#include "SourceFormats/RectanglePacker.h"

// The atlas is square and doubles until every glyph fits, so a large pixel height still packs
static constexpr int32 MIN_ATLAS_SIZE = 128;
static constexpr int32 MAX_ATLAS_SIZE = 4096;

// The empty texels around every glyph, so that sampling one never picks up its neighbour
static constexpr int32 GLYPH_PADDING = 1;

// Code points below this are controls when the font lacks them, and not worth loading a fallback font for
static constexpr int32 FIRST_FALLBACK_CODEPOINT = 0xA0;

static const FGlyph GEmptyGlyph;

struct FFallbackFont
{
    FFallbackFont(const FString& InFilename)
        : Filename(InFilename)
        , FontData()
        , Face()
        , bIsLoaded(false)
        , bIsValid(false)
    {
    }

    FString       Filename;
    TArray<uint8> FontData;
    FFontFace     Face;
    bool          bIsLoaded;
    bool          bIsValid;
};

class FFallbackFonts
{
public:
    static FFallbackFonts& Get()
    {
        static FFallbackFonts Instance;
        return Instance;
    }

public:
    const FFontFace* FindFaceFor(int32 Codepoint)
    {
        SCOPED_LOCK(Section);

        for (TUniquePtr<FFallbackFont>& Font : Fonts)
        {
            if (!Font->bIsLoaded)
            {
                Load(*Font);
            }

            if (Font->bIsValid && Font->Face.FindGlyph(Codepoint) != 0)
            {
                return &Font->Face;
            }
        }

        return nullptr;
    }

private:
    static void Load(FFallbackFont& Font)
    {
        Font.bIsLoaded = true;

        TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Font.Filename);
        if (!FileHandle || !File::ReadFile(FileHandle.Get(), Font.FontData) || Font.FontData.IsEmpty())
        {
            Font.FontData.Clear(true);
            return;
        }

        FString ErrorMessage;
        if (!Font.Face.Load(Font.FontData.Data(), static_cast<uint64>(Font.FontData.Size()), 0, ErrorMessage))
        {
            LOG_WARNING("[FFontAtlas]: Failed to read the fallback font '%s': %s", *Font.Filename, *ErrorMessage);
            Font.FontData.Clear(true);
            return;
        }

        Font.bIsValid = true;
        LOG_INFO("[FFontAtlas]: Loaded the fallback font '%s'", *Font.Filename);
    }

    FFallbackFonts()
    {
    #if PLATFORM_WINDOWS
        FString WindowsDirectory;
        if (!FPlatformMisc::GetEnvironmentVariable(TEXT("WINDIR"), WindowsDirectory) || WindowsDirectory.IsEmpty())
        {
            WindowsDirectory = TEXT("C:\\Windows");
        }

        // Japanese first, since Yu Gothic also covers the ideographs Chinese shares, then Chinese and Korean
        const FString FontDirectory = WindowsDirectory + TEXT("\\Fonts\\");
        Fonts.Add(MakeUniquePtr<FFallbackFont>(FontDirectory + TEXT("YuGothM.ttc")));
        Fonts.Add(MakeUniquePtr<FFallbackFont>(FontDirectory + TEXT("msyh.ttc")));
        Fonts.Add(MakeUniquePtr<FFallbackFont>(FontDirectory + TEXT("malgun.ttf")));
    #elif PLATFORM_MACOS
        // Hiragino Kaku Gothic W3, whose file name is Japanese
        Fonts.Add(MakeUniquePtr<FFallbackFont>(FString(TEXT("/System/Library/Fonts/\u30D2\u30E9\u30AE\u30CE\u89D2\u30B4\u30B7\u30C3\u30AF W3.ttc"))));
        Fonts.Add(MakeUniquePtr<FFallbackFont>(FString(TEXT("/System/Library/Fonts/PingFang.ttc"))));
        Fonts.Add(MakeUniquePtr<FFallbackFont>(FString(TEXT("/System/Library/Fonts/Hiragino Sans GB.ttc"))));
        Fonts.Add(MakeUniquePtr<FFallbackFont>(FString(TEXT("/System/Library/Fonts/AppleSDGothicNeo.ttc"))));
    #endif
    }

    FCriticalSection                  Section;
    TArray<TUniquePtr<FFallbackFont>> Fonts;
};

struct FFontAtlas::FPage
{
    FPage()
        : Glyphs()
    {
        Glyphs.Resize(CodepointsPerPage);
    }

    TArray<FGlyph> Glyphs;
};

struct FFontAtlas::FPackState
{
    FPackState()
        : Face()
        , Packer()
        , ScaleFactor(0.0f)
        , EmSize(0.0f)
    {
    }

    FFontFace Face;

    // Where the next page's glyphs go, null while there's no sheet to put them on
    TUniquePtr<FRectanglePacker> Packer;

    float ScaleFactor;
    float EmSize;
};

FFontAtlas::FFontAtlas()
    : Pixels()
    , FontData()
    , PixelHeight(0)
    , Width(0)
    , Height(0)
    , LineHeight(0)
    , Ascent(0)
    , Descent(0)
    , CapHeight(0)
    , Coverage()
    , Pages()
    , PackedPages()
    , UnpackablePages()
    , PackState()
    , FirstPage(nullptr)
    , Revision(0)
    , LayoutRevision(0)
    , ChangedSinceLayout()
{
}

FFontAtlas::~FFontAtlas() = default;

void FFontAtlas::ClearPages() const
{
    Pages.Clear();
    PackedPages.Clear();
    FirstPage = nullptr;
}

void FFontAtlas::MarkLayoutChanged() const
{
    ++Revision;
    LayoutRevision     = Revision;
    ChangedSinceLayout = FRectangle();
}

void FFontAtlas::Reset()
{
    PackState.Reset();
    ClearPages();
    UnpackablePages.Clear();
    Pixels.Clear(true);
    Coverage.Clear(true);

    Width      = 0;
    Height     = 0;
    LineHeight = 0;
    Ascent     = 0;
    Descent    = 0;
    CapHeight  = 0;
}

bool FFontAtlas::Build(const TArray<uint8>& InFontData, int32 InPixelHeight)
{
    Reset();

    FontData    = InFontData;
    PixelHeight = InPixelHeight;

    if (FontData.IsEmpty() || PixelHeight <= 0)
    {
        return false;
    }

    TUniquePtr<FPackState> NewPackState = MakeUniquePtr<FPackState>();

    FString ErrorMessage;
    if (!NewPackState->Face.Load(FontData.Data(), static_cast<uint64>(FontData.Size()), 0, ErrorMessage))
    {
        LOG_ERROR("[FFontAtlas]: Failed to read the font: %s", *ErrorMessage);
        return false;
    }

    NewPackState->ScaleFactor = NewPackState->Face.GetScaleForLineHeight(static_cast<float>(PixelHeight));
    NewPackState->EmSize      = NewPackState->ScaleFactor / NewPackState->Face.GetScaleForEm(1.0f);

    PackState = ::Move(NewPackState);

    const FFontVerticalMetrics& Metrics = PackState->Face.GetVerticalMetrics();
    Ascent     = Math::CeilToInt(static_cast<float>(Metrics.Ascent) * PackState->ScaleFactor);
    Descent    = Math::CeilToInt(static_cast<float>(-Metrics.Descent) * PackState->ScaleFactor);
    LineHeight = Math::CeilToInt(static_cast<float>(Metrics.Ascent - Metrics.Descent + Metrics.LineGap) * PackState->ScaleFactor);

    const TArray<int32> BuiltPages = { 0 };
    for (int32 AtlasSize = MIN_ATLAS_SIZE; AtlasSize <= MAX_ATLAS_SIZE; AtlasSize *= 2)
    {
        if (PackAtSize(AtlasSize, AtlasSize, BuiltPages))
        {
            const int32 MeasuredCapHeight = -GetGlyph('H').BearingY;
            CapHeight = (MeasuredCapHeight > 0 && MeasuredCapHeight <= Ascent) ? MeasuredCapHeight : Ascent;

            MarkLayoutChanged();
            return true;
        }
    }

    LOG_ERROR("[FFontAtlas]: Failed to pack the font at %d pixels into an atlas of at most %d texels", PixelHeight, MAX_ATLAS_SIZE);

    Reset();
    return false;
}

bool FFontAtlas::PackPage(int32 PageIndex, FRectangle& OutPackedRegion) const
{
    // Code points with the same glyph share its texels, as all those without one do the missing glyph's
    struct FPageGlyph
    {
        const FFontFace* Face       = nullptr;
        float            Scale      = 0.0f;
        int32            GlyphIndex = 0;
        FFontOutline     Outline;
        FFontPixelBounds Bounds;
        TArray<int32>    Codepoints;
    };

    const int32 FirstOfPage = PageIndex * CodepointsPerPage;
    const int32 RangeStart  = Math::Max(FirstOfPage, FirstCodepoint);
    const int32 RangeEnd    = FirstOfPage + CodepointsPerPage;

    TArray<FPageGlyph> PageGlyphs;
    for (int32 Codepoint = RangeStart; Codepoint < RangeEnd; ++Codepoint)
    {
        const FFontFace* Face       = &PackState->Face;
        float            Scale      = PackState->ScaleFactor;
        int32            GlyphIndex = Face->FindGlyph(Codepoint);

        if (GlyphIndex == 0 && Codepoint >= FIRST_FALLBACK_CODEPOINT)
        {
            if (const FFontFace* FallbackFace = FFallbackFonts::Get().FindFaceFor(Codepoint))
            {
                Face       = FallbackFace;
                Scale      = Face->GetScaleForEm(PackState->EmSize);
                GlyphIndex = Face->FindGlyph(Codepoint);
            }
        }

        int32 PageGlyphIndex = PageGlyphs.FindWithPredicate([Face, GlyphIndex](const FPageGlyph& Other)
        {
            return Other.Face == Face && Other.GlyphIndex == GlyphIndex;
        });

        if (PageGlyphIndex == TArray<FPageGlyph>::InvalidIndex)
        {
            FPageGlyph& NewGlyph = PageGlyphs.Emplace();
            NewGlyph.Face       = Face;
            NewGlyph.Scale      = Scale;
            NewGlyph.GlyphIndex = GlyphIndex;

            // What a damaged glyph has up to the damage is still drawn
            Face->ReadOutline(GlyphIndex, NewGlyph.Outline);
            NewGlyph.Bounds = FontRasterizer::GetPixelBounds(NewGlyph.Outline, Scale);

            PageGlyphIndex = PageGlyphs.Size() - 1;
        }

        PageGlyphs[PageGlyphIndex].Codepoints.Add(Codepoint);
    }

    // The tallest first, which leaves the least room unused above the shorter ones
    PageGlyphs.SortWithPredicate([](const FPageGlyph& First, const FPageGlyph& Second)
    {
        if (First.Bounds.GetHeight() != Second.Bounds.GetHeight())
        {
            return First.Bounds.GetHeight() > Second.Bounds.GetHeight();
        }

        return First.Codepoints[0] < Second.Codepoints[0];
    });

    TUniquePtr<FPage> NewPage = MakeUniquePtr<FPage>();

    for (const FPageGlyph& PageGlyph : PageGlyphs)
    {
        const int32 GlyphWidth  = PageGlyph.Bounds.GetWidth();
        const int32 GlyphHeight = PageGlyph.Bounds.GetHeight();

        FGlyph Glyph;
        Glyph.BearingX = PageGlyph.Bounds.Left;
        Glyph.BearingY = PageGlyph.Bounds.Top;
        Glyph.Advance  = Math::RoundToInt(static_cast<float>(PageGlyph.Face->GetAdvance(PageGlyph.GlyphIndex)) * PageGlyph.Scale);

        if (GlyphWidth > 0 && GlyphHeight > 0)
        {
            FIntVector2 Position;
            if (!PackState->Packer->Insert(GlyphWidth + GLYPH_PADDING, GlyphHeight + GLYPH_PADDING, Position.X, Position.Y))
            {
                return false;
            }

            Position.X += GLYPH_PADDING;
            Position.Y += GLYPH_PADDING;

            uint8* Destination = Coverage.Data() + (Position.Y * Width) + Position.X;
            FontRasterizer::Rasterize(PageGlyph.Outline, PageGlyph.Scale, PageGlyph.Bounds, Destination, Width);

            Glyph.AtlasRectangle = FRectangle(Position, GlyphWidth, GlyphHeight);
            OutPackedRegion      = OutPackedRegion.Union(Glyph.AtlasRectangle);
        }

        for (int32 Codepoint : PageGlyph.Codepoints)
        {
            NewPage->Glyphs[Codepoint - FirstOfPage] = Glyph;
        }
    }

    if (PageIndex == 0)
    {
        FirstPage = NewPage.Get();
    }

    Pages.Add(PageIndex, ::Move(NewPage));
    PackedPages.Add(PageIndex);
    return true;
}

bool FFontAtlas::PackAtSize(int32 InWidth, int32 InHeight, const TArray<int32>& PageIndices)
{
    ClearPages();

    const int32 TexelCount = InWidth * InHeight;

    Coverage.Resize(TexelCount);
    Memory::Memzero(Coverage.Data(), static_cast<uint64>(TexelCount));

    // Each glyph brings the padding left of it and above it, the sheet's far edges have their own
    PackState->Packer = MakeUniquePtr<FRectanglePacker>(InWidth - GLYPH_PADDING, InHeight - GLYPH_PADDING);

    Width  = InWidth;
    Height = InHeight;

    FRectangle PackedRegion;
    for (int32 PageIndex : PageIndices)
    {
        if (!PackPage(PageIndex, PackedRegion))
        {
            PackState->Packer.Reset();
            ClearPages();
            return false;
        }
    }

    Pixels.Resize(TexelCount * 4);
    ExpandCoverage(FRectangle(FIntVector2(0, 0), Width, Height));
    return true;
}

bool FFontAtlas::RasterizePage(int32 PageIndex) const
{
    if (UnpackablePages.Contains(PageIndex))
    {
        return false;
    }

    FFontAtlas* MutableThis  = const_cast<FFontAtlas*>(this);
    FRectangle  PackedRegion;
    if (PackPage(PageIndex, PackedRegion))
    {
        ExpandCoverage(PackedRegion);
        ChangedSinceLayout = ChangedSinceLayout.Union(PackedRegion);

        ++Revision;
        return true;
    }

    // In the order they came, which puts them where they are now if they have to go back on a sheet this size
    const TArray<int32> PreviousPages = PackedPages;
    const int32         PreviousSize  = Width;

    TArray<int32> GrownPages = PreviousPages;
    GrownPages.Add(PageIndex);

    for (int32 AtlasSize = PreviousSize * 2; AtlasSize <= MAX_ATLAS_SIZE; AtlasSize *= 2)
    {
        if (MutableThis->PackAtSize(AtlasSize, AtlasSize, GrownPages))
        {
            MarkLayoutChanged();
            return true;
        }
    }

    LOG_ERROR("[FFontAtlas]: Failed to grow past %d texels for codepoint page %d, which will draw as spaces", MAX_ATLAS_SIZE, PageIndex);

    UnpackablePages.Add(PageIndex);
    MutableThis->PackAtSize(PreviousSize, PreviousSize, PreviousPages);

    MarkLayoutChanged();
    return false;
}

void FFontAtlas::ExpandCoverage(const FRectangle& Region) const
{
    const FRectangle Clamped = Region.Intersect(FRectangle(FIntVector2(0, 0), Width, Height));
    if (Clamped.IsEmpty() || Pixels.Size() < Width * Height * 4)
    {
        return;
    }

    for (int32 Row = Clamped.Position.Y; Row < Clamped.GetBottom(); ++Row)
    {
        const int32     RowStart = (Row * Width) + Clamped.Position.X;
        const uint8*    SrcTexel = Coverage.Data() + RowStart;
        uint8* RESTRICT DstTexel = Pixels.Data() + (RowStart * 4);

        for (int32 Column = 0; Column < Clamped.Width; ++Column)
        {
            DstTexel[0] = 255;
            DstTexel[1] = 255;
            DstTexel[2] = 255;
            DstTexel[3] = SrcTexel[Column];
            DstTexel += 4;
        }
    }
}

const FGlyph* FFontAtlas::FindGlyph(int32 Codepoint) const
{
    if (static_cast<uint32>(Codepoint) < static_cast<uint32>(CodepointsPerPage) && FirstPage)
    {
        const FGlyph& Glyph = FirstPage->Glyphs[Codepoint];
        return (Glyph.Advance > 0 || !Glyph.AtlasRectangle.IsEmpty()) ? &Glyph : nullptr;
    }

    if (Codepoint < FirstCodepoint || Codepoint >= MaxCodepoint || !PackState || !PackState->Packer)
    {
        return nullptr;
    }

    const int32 PageIndex = Codepoint / CodepointsPerPage;
    if (!Pages.Contains(PageIndex) && !RasterizePage(PageIndex))
    {
        return nullptr;
    }

    const TUniquePtr<FPage>* Page = Pages.Find(PageIndex);
    if (!Page)
    {
        return nullptr;
    }

    const FGlyph& Glyph = (*Page)->Glyphs[Codepoint % CodepointsPerPage];
    return (Glyph.Advance > 0 || !Glyph.AtlasRectangle.IsEmpty()) ? &Glyph : nullptr;
}

const FGlyph& FFontAtlas::GetGlyph(int32 Codepoint) const
{
    if (const FGlyph* Glyph = FindGlyph(Codepoint))
    {
        return *Glyph;
    }

    if (Codepoint != ' ')
    {
        if (const FGlyph* Space = FindGlyph(' '))
        {
            return *Space;
        }
    }

    return GEmptyGlyph;
}

int32 FFontAtlas::GetKerning(int32 Codepoint, int32 NextCodepoint) const
{
    if (!PackState || !PackState->Packer)
    {
        return 0;
    }

    const FFontFace& Face = PackState->Face;

    // One drawn from a fallback font has no correction, as fonts only have them for their own glyphs
    const int32 LeftGlyph  = Face.FindGlyph(Codepoint);
    const int32 RightGlyph = Face.FindGlyph(NextCodepoint);
    if (LeftGlyph == 0 || RightGlyph == 0)
    {
        return 0;
    }

    // Punctuation is in no script of its own, so it goes with the character beside it
    const uint32 LeftScript = FFontFace::FindScript(Codepoint);
    const uint32 Script     = (LeftScript != 0) ? LeftScript : FFontFace::FindScript(NextCodepoint);
    return Math::RoundToInt(static_cast<float>(Face.GetKerning(LeftGlyph, RightGlyph, Script)) * PackState->ScaleFactor);
}
