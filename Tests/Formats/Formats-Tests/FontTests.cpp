#include "FormatsTests.h"

#include <Core/Containers/String.h>
#include <Core/Containers/StringConversion.h>
#include <Core/Filesystem/File.h>
#include <Core/Math/Math.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatFont/Font.h>
#include <FormatFont/FontRasterizer.h>
#include <FormatFont/FontTables.h>
#include <FormatFont/RectanglePacker.h>

#include "TestCommon/TestMacros.h"

#include <cmath>
#include <cstdlib>

static bool ReadBytes(const FString& Filename, TArray<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Filename);
    return Handle && File::ReadFile(Handle.Get(), OutBytes);
}

static FString GetFixture(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/Font/") + Name;
}

// A line's words, taken one at a time
class FWords
{
public:
    explicit FWords(const ANSICHAR* InNext)
        : Next(InNext)
    {
    }

    ~FWords() = default;

    // The word at hand, whose last character is before the next space or the line's end
    FString Take()
    {
        const ANSICHAR* const Start = Next;
        while (*Next != ' ' && *Next != '\0')
        {
            ++Next;
        }

        const FString Word = MakeString(Start, static_cast<int32>(Next - Start));
        Next += *Next == ' ' ? 1 : 0;
        return Word;
    }

    FString TakeRest()
    {
        const ANSICHAR* const Start = Next;
        while (*Next != '\0')
        {
            ++Next;
        }

        return MakeString(Start, static_cast<int32>(Next - Start));
    }

    double TakeNumber()
    {
        ANSICHAR*    End   = nullptr;
        const double Value = std::strtod(Next, &End);
        Next = *End == ' ' ? End + 1 : End;
        return Value;
    }

    int32 TakeInteger()
    {
        return static_cast<int32>(TakeNumber());
    }

    // A script's tag, or 0 for none of them
    uint32 TakeScript()
    {
        const ANSICHAR* const Start = Next;
        return Take().Length() == 4 ? MakeFontTag(Start[0], Start[1], Start[2], Start[3]) : 0;
    }

    bool IsAtEnd() const
    {
        return *Next == '\0';
    }

private:
    static FString MakeString(const ANSICHAR* Start, int32 Length)
    {
        FString Result;
        for (int32 Index = 0; Index < Length;)
        {
            int32        NumUnits  = 1;
            const uint32 Codepoint = FStringConversion::DecodeCodePoint(reinterpret_cast<const UTF8CHAR*>(Start) + Index, Length - Index, NumUnits);
            CHAR_T       Encoded[FStringConversion::MaxCodeUnitsPerCodePoint];
            Result.Append(Encoded, FStringConversion::EncodeCodePoint(Codepoint, Encoded));
            Index += Math::Max(NumUnits, 1);
        }

        return Result;
    }

    const ANSICHAR* Next;
};

// Whether an outline is the one written as M x y, L x y, Q cx cy x y and C x0 y0 x1 y1 x y. Lines without a length aren't written
static bool MatchesPath(const FFontOutline& Outline, FWords& Words)
{
    const auto TakePoint = [&Words](const FVector2& Point)
    {
        const double X = Words.TakeNumber();
        const double Y = Words.TakeNumber();
        return std::abs(X - Point.X) < 0.01 && std::abs(Y - Point.Y) < 0.01;
    };

    for (const FFontContour& Contour : Outline.Contours)
    {
        if (Words.Take() != TEXT("M") || !TakePoint(Contour.Start) || Contour.FirstSegment < 0 || Contour.FirstSegment + Contour.NumSegments > Outline.Segments.Size())
        {
            return false;
        }

        FVector2 Last = Contour.Start;
        for (int32 Index = Contour.FirstSegment; Index < Contour.FirstSegment + Contour.NumSegments; ++Index)
        {
            const FFontSegment& Segment = Outline.Segments[Index];
            if (Segment.Type == EFontSegment::Line && Segment.End.X == Last.X && Segment.End.Y == Last.Y)
            {
                continue;
            }

            const FString Expected = Segment.Type == EFontSegment::Line ? TEXT("L") : Segment.Type == EFontSegment::Quadratic ? TEXT("Q") : TEXT("C");
            if (Words.Take() != Expected || (Segment.Type != EFontSegment::Line && !TakePoint(Segment.Control0)) || (Segment.Type == EFontSegment::Cubic && !TakePoint(Segment.Control1)) || !TakePoint(Segment.End))
            {
                return false;
            }

            Last = Segment.End;
        }

        // Every contour ends where it starts
        if (Last.X != Contour.Start.X || Last.Y != Contour.Start.Y)
        {
            return false;
        }
    }

    return Words.IsAtEnd();
}

// Checks what a line of fonts.txt says of a face
static bool MatchesLine(const FFontFace& Face, const ANSICHAR* Line)
{
    FWords        Words(Line);
    const FString Kind = Words.Take();
    if (Kind == TEXT("metrics"))
    {
        for (const FFontVerticalMetrics& Metrics : { Face.GetVerticalMetrics(), Face.GetTypographicMetrics() })
        {
            const int32 Ascent  = Words.TakeInteger();
            const int32 Descent = Words.TakeInteger();
            const int32 LineGap = Words.TakeInteger();
            if (Metrics.Ascent != Ascent || Metrics.Descent != Descent || Metrics.LineGap != LineGap)
            {
                return false;
            }
        }

        return true;
    }

    if (Kind == TEXT("style"))
    {
        const int32 Weight    = Words.TakeInteger();
        const bool  bItalic   = Words.TakeInteger() != 0;
        const int32 CapHeight = Words.TakeInteger();
        const int32 XHeight   = Words.TakeInteger();
        return Face.GetWeight() == Weight && Face.IsItalic() == bItalic && Face.GetCapHeight() == CapHeight && Face.GetXHeight() == XHeight;
    }

    if (Kind == TEXT("name"))
    {
        const EFontName Name = static_cast<EFontName>(Words.TakeInteger());
        return Face.GetName(Name) == Words.TakeRest();
    }

    const int32 First = Words.TakeInteger();
    if (Kind == TEXT("map"))
    {
        return Face.FindGlyph(First) == Words.TakeInteger();
    }

    if (Kind == TEXT("variant"))
    {
        const int32 Selector = Words.TakeInteger();
        return Face.FindGlyph(First, Selector) == Words.TakeInteger();
    }

    if (Kind == TEXT("advance"))
    {
        const int32 Advance = Words.TakeInteger();
        return Face.GetAdvance(First) == Advance && Face.GetLeftSideBearing(First) == Words.TakeInteger();
    }

    if (Kind == TEXT("kern"))
    {
        const int32  Right  = Words.TakeInteger();
        const uint32 Script = Words.TakeScript();
        return Face.GetKerning(First, Right, Script) == Words.TakeInteger();
    }

    if (Kind == TEXT("glyph"))
    {
        FFontOutline Outline;
        const bool   bRead = Face.ReadOutline(First, Outline);
        FWords       Path(Words);
        return Path.TakeRest() == TEXT("damaged") ? !bRead : bRead && MatchesPath(Outline, Words);
    }

    return false;
}

// Reads all there is of a face, which with a damaged one mustn't leave the font's bytes nor take forever
static int32 ReadEverything(const FFontFace& Face)
{
    int32 Sum = 0;
    for (int32 Glyph = -1; Glyph <= Math::Min(Face.GetNumGlyphs(), 300); ++Glyph)
    {
        FFontOutline Outline;
        Face.ReadOutline(Glyph, Outline);
        Sum += Outline.Segments.Size() + Face.GetAdvance(Glyph) + Face.GetLeftSideBearing(Glyph) + Face.GetKerning(Glyph, 2) + Face.GetKerning(1, Glyph, MakeFontTag('l', 'a', 't', 'n'));

        // Drawn where it's of a size to draw
        const float            Scale  = Face.GetScaleForLineHeight(16.0f);
        const FFontPixelBounds Bounds = FontRasterizer::GetPixelBounds(Outline, Scale);
        if (Bounds.GetWidth() > 0 && Bounds.GetWidth() < 200 && Bounds.GetHeight() > 0 && Bounds.GetHeight() < 200)
        {
            TArray<uint8> Pixels;
            Pixels.Resize(Bounds.GetWidth() * Bounds.GetHeight());
            FontRasterizer::Rasterize(Outline, Scale, Bounds, Pixels.Data(), Bounds.GetWidth());
            Sum += Pixels[0];
        }
    }

    for (const int32 Codepoint : { -1, 0x20, 0x41, 0x53, 0xC1, 0xF041, 0x1F600, 0x10FFFF, 0x7FFFFFFF })
    {
        Sum += Face.FindGlyph(Codepoint) + Face.FindGlyph(Codepoint, 0xFE0F);
    }

    for (const EFontName Name : { EFontName::Family, EFontName::FullName, EFontName::PostScriptName })
    {
        Sum += Face.GetName(Name).Length();
    }

    return Sum;
}

static uint32 GetTag(const TArray<uint8>& Bytes, int32 Offset)
{
    return MakeFontTag(static_cast<char>(Bytes[Offset]), static_cast<char>(Bytes[Offset + 1]), static_cast<char>(Bytes[Offset + 2]), static_cast<char>(Bytes[Offset + 3]));
}

// Where a font's table is, which has to be one of its own
static int32 FindTable(const TArray<uint8>& Font, uint32 Tag)
{
    for (int32 Entry = 12; Entry < 12 + Font[5] * 16; Entry += 16)
    {
        if (GetTag(Font, Entry) == Tag)
        {
            return static_cast<int32>(GetTag(Font, Entry + 8));
        }
    }

    return -1;
}

// A contour of lines through points
static void AddPolygon(FFontOutline& Outline, std::initializer_list<FVector2> Points)
{
    FFontContour& Contour = Outline.Contours.AddDefault();
    Contour.Start         = *(Points.end() - 1);
    Contour.FirstSegment  = Outline.Segments.Size();
    Contour.NumSegments   = static_cast<int32>(Points.size());
    for (const FVector2& Point : Points)
    {
        FFontSegment& Segment = Outline.Segments.AddDefault();
        Segment.Type = EFontSegment::Line;
        Segment.End  = Point;
    }
}

static TArray<int32> Draw(const FFontOutline& Outline, float Scale, const FFontPixelBounds& Bounds, float Flatness = FontRasterizer::DefaultFlatness)
{
    // A row's bytes past its pixels stay as they are
    const int32   RowPitch = Bounds.GetWidth() + 3;
    TArray<uint8> Pixels;
    Pixels.Reset(RowPitch * Bounds.GetHeight(), uint8(0xC7));
    FontRasterizer::Rasterize(Outline, Scale, Bounds, Pixels.Data(), RowPitch, Flatness);

    TArray<int32> Values;
    for (int32 Index = 0; Index < Pixels.Size(); ++Index)
    {
        if (Index % RowPitch < Bounds.GetWidth())
        {
            Values.Add(Pixels[Index]);
        }
        else if (Pixels[Index] != 0xC7)
        {
            return TArray<int32>();
        }
    }

    return Values;
}

bool Font_Test()
{
    TEST_BEGIN();

    TArray<TArray<uint8>> Fonts;
    TArray<FString>       FontNames;
    TEST_SECTION(TEXT("Every fixture font reads as what it was made from: metrics, names, character maps, variants, kerning and outlines"));
    {
        TArray<uint8> Text;
        TEST_EXPECT(ReadBytes(GetFixture(TEXT("fonts.txt")), Text) && Text.Size() > 1000);

        FFontFace Face;
        int32     NumLines = 0;
        for (int32 Start = 0, End = 0; Start < Text.Size(); Start = End + 1)
        {
            End = Start;
            while (End + 1 < Text.Size() && Text[End] != '\n')
            {
                ++End;
            }

            // Git may have given its lines returns when it checked the file out
            Text[End] = 0;
            if (End > Start && Text[End - 1] == '\r')
            {
                Text[End - 1] = 0;
            }

            const ANSICHAR* const Line = reinterpret_cast<const ANSICHAR*>(Text.Data() + Start);

            FWords Words(Line);
            if (Words.Take() == TEXT("font"))
            {
                const FString Name  = Words.Take();
                const int32   Index = Words.TakeInteger();
                FString       Error;
                if (FontNames.IsEmpty() || FontNames.Last() != Name)
                {
                    FontNames.Add(Name);
                    TEST_EXPECT(ReadBytes(GetFixture(Name), Fonts.AddDefault()));
                }

                const bool bLoaded = Face.Load(Fonts.Last().Data(), static_cast<uint64>(Fonts.Last().Size()), Index, Error);
                if (!bLoaded)
                {
                    LOG_ERROR("'%s' doesn't load: %s", *Name, *Error);
                }

                TEST_EXPECT(bLoaded);
                continue;
            }

            const bool bMatches = MatchesLine(Face, Line);
            if (!bMatches)
            {
                LOG_ERROR("'%s' isn't so: %s", *FontNames.Last(), *FWords(Line).TakeRest());
            }

            TEST_EXPECT(bMatches);
            ++NumLines;
        }

        TEST_EXPECT(Fonts.Size() == 23 && NumLines > 330);
    }

    if (Fonts.Size() != 23)
    {
        TEST_END();
    }

    const TArray<uint8>& Quadratic = Fonts[0];
    const TArray<uint8>& Cubic     = Fonts[FontNames.Find(TEXT("cff.otf"))];
    TEST_SECTION(TEXT("What isn't a font is told from one, and a font that can't be read is refused with why, leaving a face that has nothing"));
    {
        FFontFace  Face;
        const auto Refuses = [&Face](const TArray<uint8>& Bytes, int32 Index, const CHAR_T* Reason)
        {
            FString    Error;
            const bool bLoaded = Face.Load(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Index, Error);
            if (bLoaded || !Error.Contains(Reason))
            {
                LOG_ERROR("It %s: %s", bLoaded ? TEXT("loads") : TEXT("is refused for another reason"), *Error);
            }

            FFontOutline Outline;
            return !bLoaded && Error.Contains(Reason) && Face.FindGlyph('A') == 0 && Face.FindGlyph('A', 0xFE0F) == 0 && Face.GetAdvance(1) == 0 && Face.GetLeftSideBearing(1) == 0 && Face.GetKerning(1, 2) == 0 &&
                !Face.ReadOutline(1, Outline) && Face.GetName(EFontName::Family).IsEmpty() && Face.GetNumGlyphs() == 0 && Face.GetUnitsPerEm() == 0 && Face.GetCapHeight() == 0 &&
                Face.GetXHeight() == 0 && Face.GetWeight() == 400 && !Face.IsItalic() && Face.GetVerticalMetrics().Ascent == 0 && Face.GetTypographicMetrics().Ascent == 0;
        };

        const auto WithIn = [](const TArray<uint8>& Font, int32 Offset, std::initializer_list<uint8> Bytes)
        {
            TArray<uint8> Changed = Font;
            for (const uint8 Byte : Bytes)
            {
                Changed[Offset++] = Byte;
            }

            return Changed;
        };

        const auto With      = [&](int32 Offset, std::initializer_list<uint8> Bytes) { return WithIn(Quadratic, Offset, Bytes); };
        const auto FindEntry = [&Quadratic](uint32 Tag)
        {
            int32 Entry = 12;
            while (GetTag(Quadratic, Entry) != Tag)
            {
                Entry += 16;
            }

            return Entry;
        };

        TEST_EXPECT(FFontFace::IsFont(Quadratic.Data(), static_cast<uint64>(Quadratic.Size())) && FFontFace::GetNumFaces(Quadratic.Data(), static_cast<uint64>(Quadratic.Size())) == 1);
        TEST_EXPECT(!FFontFace::IsFont(Quadratic.Data(), 11) && !FFontFace::IsFont(nullptr, 100) && FFontFace::GetNumFaces(Fonts.Last().Data(), static_cast<uint64>(Fonts.Last().Size())) == 2);
        TEST_EXPECT(Refuses(With(0, { 'w', 'O', 'F', 'F' }), 0, TEXT("a WOFF,")) && Refuses(With(0, { 'w', 'O', 'F', '2' }), 0, TEXT("a WOFF2,")) && Refuses(With(0, { 'n', 'o' }), 0, TEXT("doesn't start as")));
        TEST_EXPECT(Refuses(TArray<uint8>(), 0, TEXT("doesn't start as")) && Refuses(Quadratic, 1, TEXT("no face 1, only 1")) && Refuses(Quadratic, -1, TEXT("no face -1")) && Refuses(Fonts.Last(), 2, TEXT("no face 2, only 2")));
        for (const uint32 Tag : { MakeFontTag('h', 'e', 'a', 'd'), MakeFontTag('h', 'h', 'e', 'a'), MakeFontTag('m', 'a', 'x', 'p'), MakeFontTag('h', 'm', 't', 'x') })
        {
            // Once without the table and once with none of it left
            TEST_EXPECT(Refuses(With(FindEntry(Tag), { 'n', 'o', 'n', 'e' }), 0, TEXT("lacks a whole head")) && Refuses(With(FindEntry(Tag) + 12, { 0, 0, 0, 0 }), 0, TEXT("lacks a whole head")));
        }

        TEST_EXPECT(Refuses(With(FindTable(Quadratic, MakeFontTag('h', 'e', 'a', 'd')) + 18, { 0, 0 }), 0, TEXT("0 units per em")) && Refuses(With(FindTable(Quadratic, MakeFontTag('m', 'a', 'x', 'p')) + 4, { 0, 0 }), 0, TEXT("0 glyphs")));
        TEST_EXPECT(Refuses(With(FindEntry(MakeFontTag('c', 'm', 'a', 'p')), { 'n', 'o', 'n', 'e' }), 0, TEXT("no character map")) && Refuses(With(FindEntry(MakeFontTag('g', 'l', 'y', 'f')), { 'n', 'o', 'n', 'e' }), 0, TEXT("no outlines")));

        // A CFF table of a version there isn't, names whose offsets are of no size or too large a one, and one that ends in its subroutines
        const TArray<uint8>& Variable = Fonts[FontNames.Find(TEXT("cff2.otf"))];
        const int32          Table    = FindTable(Cubic, MakeFontTag('C', 'F', 'F', ' '));
        TEST_EXPECT(Refuses(WithIn(Cubic, Table, { 7 }), 0, TEXT("CFF table's version is 7")) && Refuses(WithIn(Variable, FindTable(Variable, MakeFontTag('C', 'F', 'F', '2')), { 1 }), 0, TEXT("CFF2 table's version is 1")));
        TArray<uint8> LongOffsets;
        TEST_EXPECT(ReadBytes(GetFixture(TEXT("refused_offsets.otf")), LongOffsets) && Refuses(LongOffsets, 0, TEXT("dictionaries are damaged")) && Refuses(WithIn(Cubic, Table + 7, { 0 }), 0, TEXT("dictionaries are damaged")));
        TEST_EXPECT(GetTag(Cubic, 12) == MakeFontTag('C', 'F', 'F', ' ') && Refuses(WithIn(Cubic, 26, { static_cast<uint8>(Cubic[26] - 1) }), 0, TEXT("subroutines are damaged")));

        // The version's name in its dictionary turned into a type of 1 for its charstrings
        int32 Version = Table;
        while (Version + 3 < Cubic.Size() && !(Cubic[Version] == 0xF8 && Cubic[Version + 1] == 0x1B && Cubic[Version + 2] == 0))
        {
            ++Version;
        }

        TEST_EXPECT(Refuses(WithIn(Cubic, Version, { 0x8C, 0x0C, 0x06 }), 0, TEXT("charstrings are of type 1")));

        // A face that has read one font reads another as if it hadn't
        FString Error;
        TEST_EXPECT(Face.Load(Quadratic.Data(), static_cast<uint64>(Quadratic.Size()), 0, Error) && Face.GetCapHeight() == 690);
        TEST_EXPECT(Face.Load(Fonts[1].Data(), static_cast<uint64>(Fonts[1].Size()), 0, Error) && Face.GetCapHeight() == 0 && Face.GetXHeight() == 0 && Face.GetUnitsPerEm() == 2048);

        // An OS/2 table of a version without the heights, and a GPOS one there isn't of, for which there's the kern table
        const TArray<uint8> Older = With(FindTable(Quadratic, MakeFontTag('O', 'S', '/', '2')), { 0, 1 });
        TEST_EXPECT(Face.Load(Older.Data(), static_cast<uint64>(Older.Size()), 0, Error) && Face.GetWeight() == 650 && Face.GetCapHeight() == 0 && Face.GetXHeight() == 0);
        const TArray<uint8>& Positioned = Fonts[FontNames.Find(TEXT("gpos.ttf"))];
        const TArray<uint8>  Newer      = WithIn(Positioned, FindTable(Positioned, MakeFontTag('G', 'P', 'O', 'S')), { 0, 2 });
        TEST_EXPECT(Face.Load(Newer.Data(), static_cast<uint64>(Newer.Size()), 0, Error) && Face.GetKerning(1, 1, MakeFontTag('l', 'a', 't', 'n')) == 0 && Face.GetKerning(1, 2) == -77);

        // Counts of what there's no room for, the features of a language and then the lookups of a feature, are of none, which leaves the kern table
        const auto WithPositioning = [&Positioned](const TArray<uint8>& Table)
        {
            int32 Entry = 12;
            while (GetTag(Positioned, Entry) != MakeFontTag('G', 'P', 'O', 'S'))
            {
                Entry += 16;
            }

            TArray<uint8> Changed = Positioned;
            for (int32 Byte = 0; Byte < 4; ++Byte)
            {
                Changed[Entry + 8 + Byte]  = static_cast<uint8>(Positioned.Size() >> (24 - Byte * 8));
                Changed[Entry + 12 + Byte] = static_cast<uint8>(Table.Size() >> (24 - Byte * 8));
            }

            Changed.Append(Table);
            return Changed;
        };

        const TArray<uint8> NoFeatures = WithPositioning({ 0, 1, 0, 0, 0, 10, 0, 18, 0, 0, 0, 1, 'l', 'a', 't', 'n', 0, 20, 0, 1, 'k', 'e', 'r', 'n', 0, 8, 0, 0, 0xFF, 0xFF, 0, 4, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF });
        TEST_EXPECT(Face.Load(NoFeatures.Data(), static_cast<uint64>(NoFeatures.Size()), 0, Error) && Face.GetKerning(1, 2) == -77);
        const TArray<uint8> NoLookups = WithPositioning({ 0, 1, 0, 0, 0, 10, 0, 30, 0, 0, 0, 1, 'l', 'a', 't', 'n', 0, 8, 0, 4, 0, 0, 0, 0, 0xFF, 0xFF, 0, 1, 0, 0, 0, 1, 'k', 'e', 'r', 'n', 0, 8, 0, 0, 0xFF, 0xFF });
        TEST_EXPECT(Face.Load(NoLookups.Data(), static_cast<uint64>(NoLookups.Size()), 0, Error) && Face.GetKerning(1, 2) == -77);

        // 2,000 scripts that share a language of 5,000 times a feature of 10,000 lookups, which but for the last are the same one, of 10,000 times the same subtable. Gone
        // through one by one that's a hundred billion lookups to load, and a hundred million subtables for a pair they don't have
        TArray<uint8> Shared;
        const auto    Append = [&Shared](std::initializer_list<int32> Values, int32 Times = 1)
        {
            for (int32 Time = 0; Time < Times; ++Time)
            {
                for (const int32 Value : Values)
                {
                    Shared.Add(static_cast<uint8>(Value >> 8));
                    Shared.Add(static_cast<uint8>(Value));
                }
            }
        };

        static constexpr int32 NumScripts  = 2000;
        static constexpr int32 NumFeatures = 5000;
        static constexpr int32 NumLookups  = 10000;
        const int32            FeaturesAt  = 10 + 2 + NumScripts * 6 + 4 + 6 + NumFeatures * 2;
        const int32            LookupsAt   = FeaturesAt + 2 + 6 + 4 + NumLookups * 2;
        Append({ 1, 0, 10, FeaturesAt, LookupsAt, NumScripts });
        Append({ 0x6C61, 0x746E, 2 + NumScripts * 6 }, NumScripts);
        Append({ 4, 0, 0, 0xFFFF, NumFeatures });
        Append({ 0 }, NumFeatures);
        Append({ 1, 0x6B65, 0x726E, 8, 0, NumLookups });
        for (int32 Lookup = 0; Lookup < NumLookups; ++Lookup)
        {
            Append({ Lookup });
        }

        // A subtable of the pair of glyphs 1 and 3, moved by -13, and the last lookup's of 2 and 3, moved by 5
        Append({ NumLookups });
        Append({ 2 + NumLookups * 2 }, NumLookups - 1);
        Append({ 2 + NumLookups * 2 + 6 + NumLookups * 2 + 24 });
        Append({ 2, 0, NumLookups });
        Append({ 6 + NumLookups * 2 }, NumLookups);
        Append({ 1, 18, 4, 0, 1, 12, 1, 3, 0xFFF3, 1, 1, 1 });
        Append({ 2, 0, 1, 8 });
        Append({ 1, 18, 4, 0, 1, 12, 1, 3, 5, 1, 1, 2 });

        const TArray<uint8> Repeated = WithPositioning(Shared);
        TEST_EXPECT(Face.Load(Repeated.Data(), static_cast<uint64>(Repeated.Size()), 0, Error) && Face.GetKerning(1, 3) == -13 * (NumLookups - 1));

        // The last lookup is past the subtables gone through for a pair, so 2 and 3 are left as they are
        TEST_EXPECT(Face.GetKerning(2, 3) == 0);

        TEST_EXPECT(Face.Load(Fonts[1].Data(), static_cast<uint64>(Fonts[1].Size()), 0, Error));
        TEST_EXPECT(Math::Abs(Face.GetScaleForEm(16.0f) - 16.0f / 2048.0f) < 1.0e-9f && Math::Abs(Face.GetScaleForLineHeight(16.0f) - 0.016f) < 1.0e-9f);
    }

    TEST_SECTION(TEXT("Fonts cut short anywhere, or with bytes changed, are refused or read as something, without leaving their bytes"));
    {
        uint32 Seed   = 5;
        int32  Loaded = 0;
        for (const TArray<uint8>& Font : Fonts)
        {
            // Those take as long as any glyph can already
            if (FontNames[static_cast<int32>(&Font - Fonts.Data())].StartsWith(TEXT("limits")))
            {
                continue;
            }

            const auto Survives = [&Loaded](const TArray<uint8>& Bytes)
            {
                // From the heap at its own size, so that a reader checking memory sees what's read past it
                const TArray<uint8> Exact(Bytes.Data(), Bytes.Size());
                for (int32 Index = 0; Index < 2; ++Index)
                {
                    FFontFace Face;
                    FString   Error;
                    if (Face.Load(Exact.Data(), static_cast<uint64>(Exact.Size()), Index, Error))
                    {
                        ReadEverything(Face);
                        ++Loaded;
                    }
                }
            };

            for (int32 Size = 0; Size < Font.Size(); Size += 1 + Font.Size() / 60)
            {
                Survives(TArray<uint8>(Font.Data(), Size));
            }

            for (int32 Index = 0; Index < 150; ++Index)
            {
                TArray<uint8> Changed = Font;
                for (int32 Change = 0; Change <= Index % 4; ++Change)
                {
                    Seed = Seed * 1664525u + 1013904223u;
                    Changed[static_cast<int32>((Seed >> 8) % static_cast<uint32>(Font.Size()))] = static_cast<uint8>(Seed >> 24);
                }

                Survives(Changed);
            }
        }

        TEST_EXPECT(Loaded > 1000);
    }

    TEST_SECTION(TEXT("The editor's Segoe UI kerns as Windows does, by its kern feature and not by its kern table too, which has more pairs"));
    {
        TArray<uint8> Bytes;
        FFontFace     Face;
        FString       Error;
        TEST_EXPECT(ReadBytes(Paths::GetAssetDir() + TEXT("/Editor/Fonts/segoeui.ttf"), Bytes) && Face.Load(Bytes.Data(), static_cast<uint64>(Bytes.Size()), 0, Error));
        const auto GetKerning = [&Face](int32 Left, int32 Right)
        {
            return Face.GetKerning(Face.FindGlyph(Left), Face.FindGlyph(Right), FFontFace::FindScript(Left));
        };

        TEST_EXPECT(GetKerning('A', 'C') == -40 && GetKerning('T', 'o') == -200 && GetKerning(0x162, 0xD6) == -95 && GetKerning(0x162, 0x16F) == 0);
        TEST_EXPECT(Face.GetName(EFontName::FullName) == TEXT("Segoe UI") && Face.GetUnitsPerEm() == 2048);
    }

    TEST_SECTION(TEXT("Code points are of the script Unicode has their block for, and those that scripts share of none"));
    {
        TEST_EXPECT(FFontFace::FindScript('A') == MakeFontTag('l', 'a', 't', 'n') && FFontFace::FindScript('z') == MakeFontTag('l', 'a', 't', 'n') && FFontFace::FindScript(0xD6) == MakeFontTag('l', 'a', 't', 'n'));
        TEST_EXPECT(FFontFace::FindScript('@') == 0 && FFontFace::FindScript('1') == 0 && FFontFace::FindScript(0xD7) == 0 && FFontFace::FindScript(0x2014) == 0 && FFontFace::FindScript(-1) == 0 && FFontFace::FindScript(0x1F600) == 0);
        TEST_EXPECT(FFontFace::FindScript(0x3B1) == MakeFontTag('g', 'r', 'e', 'k') && FFontFace::FindScript(0x416) == MakeFontTag('c', 'y', 'r', 'l') && FFontFace::FindScript(0x3042) == MakeFontTag('k', 'a', 'n', 'a'));
        TEST_EXPECT(FFontFace::FindScript(0x4E00) == MakeFontTag('h', 'a', 'n', 'i') && FFontFace::FindScript(0xAC00) == MakeFontTag('h', 'a', 'n', 'g') && FFontFace::FindScript(0x20000) == MakeFontTag('h', 'a', 'n', 'i'));
    }

    TEST_SECTION(TEXT("An outline's pixels are the area it covers of each, up being up, cut off at the bounds and with holes where contours turn the other way"));
    {
        // From half into the first pixel to a quarter into the third, and from the baseline to one and a half pixels up
        FFontOutline Box;
        AddPolygon(Box, { FVector2(5.0f, 0.0f), FVector2(5.0f, 15.0f), FVector2(22.5f, 15.0f), FVector2(22.5f, 0.0f) });
        const FFontPixelBounds Bounds = FontRasterizer::GetPixelBounds(Box, 0.1f);
        TEST_EXPECT(Bounds.Left == 0 && Bounds.Top == -2 && Bounds.Right == 3 && Bounds.Bottom == 0);
        TEST_EXPECT(Draw(Box, 0.1f, Bounds) == TArray<int32>({ 64, 128, 32, 128, 255, 64 }));

        // One pixel more all around it, only its middle, and none of it
        TEST_EXPECT(Draw(Box, 0.1f, FFontPixelBounds{ -1, -3, 4, 1 }) == TArray<int32>({ 0, 0, 0, 0, 0, 0, 64, 128, 32, 0, 0, 128, 255, 64, 0, 0, 0, 0, 0, 0 }));
        TEST_EXPECT(Draw(Box, 0.1f, FFontPixelBounds{ 1, -1, 2, 0 }) == TArray<int32>({ 255 }) && Draw(Box, 0.1f, FFontPixelBounds{ 5, -2, 7, 0 }) == TArray<int32>({ 0, 0, 0, 0 }));
        TEST_EXPECT(Draw(Box, 0.1f, FFontPixelBounds{ 2, -2, 4, -1 }) == TArray<int32>({ 32, 0 }) && Draw(Box, 0.1f, FFontPixelBounds{ -4, -2, -2, 0 }) == TArray<int32>({ 0, 0, 0, 0 }));
        TEST_EXPECT(Draw(Box, 0.1f, FFontPixelBounds{ 1, -2, 1, 0 }).IsEmpty());

        // A slope through four pixels, either way it's drawn
        FFontOutline Slope;
        AddPolygon(Slope, { FVector2(0.0f, 0.0f), FVector2(4.0f, 1.0f), FVector2(4.0f, 0.0f) });
        FFontOutline Turned;
        AddPolygon(Turned, { FVector2(4.0f, 0.0f), FVector2(4.0f, 1.0f), FVector2(0.0f, 0.0f) });
        TEST_EXPECT(Draw(Slope, 1.0f, FFontPixelBounds{ 0, -1, 4, 0 }) == TArray<int32>({ 32, 96, 159, 223 }) && Draw(Turned, 1.0f, FFontPixelBounds{ 0, -1, 4, 0 }) == TArray<int32>({ 32, 96, 159, 223 }));

        // It starts left of the bounds, and the pixels keep what's right of it
        TEST_EXPECT(Draw(Slope, 1.0f, FFontPixelBounds{ 2, -1, 5, 0 }) == TArray<int32>({ 159, 223, 0 }) && Draw(Slope, 1.0f, FFontPixelBounds{ 0, -1, 2, 0 }) == TArray<int32>({ 32, 96 }));

        // A steep one over three rows
        FFontOutline Steep;
        AddPolygon(Steep, { FVector2(0.0f, 0.0f), FVector2(0.0f, 3.0f), FVector2(1.0f, 0.0f) });
        TEST_EXPECT(Draw(Steep, 1.0f, FFontPixelBounds{ 0, -3, 1, 0 }) == TArray<int32>({ 43, 128, 213 }));
        TEST_EXPECT(Draw(Steep, 1.0f, FFontPixelBounds{ 0, -1, 1, 0 }) == TArray<int32>({ 213 }) && Draw(Steep, 1.0f, FFontPixelBounds{ 0, -3, 1, -2 }) == TArray<int32>({ 43 }));
        TEST_EXPECT(Draw(Steep, 1.0f, FFontPixelBounds{ 0, 2, 1, 3 }) == TArray<int32>({ 0 }) && Draw(Steep, 1.0f, FFontPixelBounds{ 0, -9, 1, -8 }) == TArray<int32>({ 0 }));

        // A hole, and the same contour twice, which covers no more than once
        FFontOutline Ring = Box;
        AddPolygon(Ring, { FVector2(20.0f, 0.0f), FVector2(20.0f, 10.0f), FVector2(10.0f, 10.0f), FVector2(10.0f, 0.0f) });
        TEST_EXPECT(Draw(Ring, 0.1f, Bounds) == TArray<int32>({ 64, 128, 32, 128, 0, 64 }));
        FFontOutline Twice = Box;
        AddPolygon(Twice, { FVector2(5.0f, 0.0f), FVector2(5.0f, 15.0f), FVector2(22.5f, 15.0f), FVector2(22.5f, 0.0f) });
        TEST_EXPECT(Draw(Twice, 0.1f, Bounds) == TArray<int32>({ 128, 255, 64, 255, 255, 128 }));
    }

    TEST_SECTION(TEXT("Curves cover the area their equation has, the nearer the flatter they're split, and their bounds have their control points"));
    {
        // The area under y = 4 x (1 - x) from 0 to 1 is 2 / 3, here at 30 pixels wide and 10 high, and of a cubic with both controls up 1, 3 / 4 of a height
        FFontOutline Quadratics;
        FFontOutline Cubics;
        for (FFontOutline* Outline : { &Quadratics, &Cubics })
        {
            FFontContour& Contour = Outline->Contours.AddDefault();
            Contour.NumSegments   = 2;
            Outline->Segments.Resize(2);
            FFontSegment& Curve = Outline->Segments[0];
            Curve.Type     = Outline == &Quadratics ? EFontSegment::Quadratic : EFontSegment::Cubic;
            Curve.Control0 = Outline == &Quadratics ? FVector2(15.0f, 20.0f) : FVector2(0.0f, 10.0f);
            Curve.Control1 = FVector2(30.0f, 10.0f);
            Curve.End      = FVector2(30.0f, 0.0f);
            Outline->Segments[1].End = FVector2(0.0f, 0.0f);

            const FFontPixelBounds Bounds = FontRasterizer::GetPixelBounds(*Outline, 1.0f);
            TEST_EXPECT(Bounds.Left == 0 && Bounds.Right == 30 && Bounds.Bottom == 0 && Bounds.Top == (Outline == &Quadratics ? -20 : -10));

            const double Area = Outline == &Quadratics ? 200.0 : 180.0;
            double       Errors[3];
            for (int32 Index = 0; Index < 3; ++Index)
            {
                const float Flatness = Index == 0 ? 2.0f : Index == 1 ? FontRasterizer::DefaultFlatness : 0.001f;
                double      Sum      = 0.0;
                for (const int32 Value : Draw(*Outline, 1.0f, Bounds, Flatness))
                {
                    Sum += Value / 255.0;
                }

                Errors[Index] = std::abs(Sum - Area);
            }

            TEST_EXPECT(Errors[0] < 25.0 && Errors[1] < 4.0 && Errors[2] < 0.1 && Errors[1] < Errors[0] && Errors[2] < Errors[1]);
        }

        TEST_EXPECT(FontRasterizer::GetPixelBounds(FFontOutline(), 1.0f).GetWidth() == 0);
        Cubics.Segments[0].Control0 = FVector2(-5.0f, 3.0f);
        Cubics.Segments[0].Control1 = FVector2(40.0f, 12.0f);
        const FFontPixelBounds Bounds = FontRasterizer::GetPixelBounds(Cubics, 0.5f);
        TEST_EXPECT(Bounds.Left == -3 && Bounds.Right == 20 && Bounds.Top == -6 && Bounds.Bottom == 0);

        // A damaged glyph can reach anywhere
        Cubics.Segments[0].Control1 = FVector2(1.0e20f, 12.0f);
        TEST_EXPECT(FontRasterizer::GetPixelBounds(Cubics, 1.0f).Right == 1000000);
    }

    TEST_SECTION(TEXT("Rectangles are packed inside the atlas and off each other, as low and then as far left as they go, and one without room leaves the others"));
    {
        FRectanglePacker Packer(16, 16);
        int32            X = -1;
        int32            Y = -1;
        TEST_EXPECT(!Packer.Insert(17, 1, X, Y) && !Packer.Insert(1, 17, X, Y) && !Packer.Insert(0, 4, X, Y) && !Packer.Insert(4, 0, X, Y) && !Packer.Insert(-1, 4, X, Y) && X == -1);
        TEST_EXPECT(Packer.Insert(6, 4, X, Y) && X == 0 && Y == 0);
        TEST_EXPECT(Packer.Insert(6, 2, X, Y) && X == 6 && Y == 0);

        // Not where only part of it would fit, then on the lower of the two, across them both, and in the last corner
        TEST_EXPECT(Packer.Insert(5, 3, X, Y) && X == 6 && Y == 2);
        TEST_EXPECT(Packer.Insert(4, 16, X, Y) && X == 12 && Y == 0);
        TEST_EXPECT(Packer.Insert(12, 11, X, Y) && X == 0 && Y == 5);
        TEST_EXPECT(!Packer.Insert(1, 1, X, Y) && X == 0 && Y == 5);

        // Under a wide one across two steps, the rest of the lower one stays as low as it was
        FRectanglePacker Uneven(16, 16);
        TEST_EXPECT(Uneven.Insert(8, 6, X, Y) && Uneven.Insert(8, 2, X, Y) && X == 8 && Y == 0);
        TEST_EXPECT(Uneven.Insert(10, 1, X, Y) && X == 0 && Y == 6 && Uneven.Insert(6, 3, X, Y) && X == 10 && Y == 2);

        // Squares that fill it, then many of all sizes
        FRectanglePacker Filled(64, 64);
        bool             bFills = true;
        for (int32 Index = 0; Index < 64; ++Index)
        {
            bFills &= Filled.Insert(8, 8, X, Y) && X == (Index % 8) * 8 && Y == (Index / 8) * 8;
        }

        TEST_EXPECT(bFills && !Filled.Insert(1, 1, X, Y));

        FRectanglePacker Many(256, 256);
        TArray<uint8>    Taken;
        Taken.Reset(256 * 256, uint8(0));
        uint32 Seed   = 11;
        int32  Area   = 0;
        bool   bApart = true;
        for (int32 Index = 0; Index < 2000; ++Index)
        {
            Seed = Seed * 1664525u + 1013904223u;
            const int32 Width  = 1 + static_cast<int32>((Seed >> 8) % 20);
            const int32 Height = 1 + static_cast<int32>((Seed >> 16) % 24);
            if (!Many.Insert(Width, Height, X, Y))
            {
                continue;
            }

            bApart &= X >= 0 && Y >= 0 && X + Width <= 256 && Y + Height <= 256;
            for (int32 Row = Y; bApart && Row < Y + Height; ++Row)
            {
                for (int32 Column = X; Column < X + Width; ++Column)
                {
                    bApart &= Taken[Row * 256 + Column]++ == 0;
                }
            }

            Area += Width * Height;
        }

        TEST_EXPECT(bApart && Area > 256 * 256 * 85 / 100);
    }

    TEST_END();
}
