#include "Core/Containers/StringConversion.h"
#include "Core/Math/Math.h"
#include "FormatFont/Font.h"
#include "FormatFont/FontCFF.h"
#include "FormatFont/FontKerning.h"
#include "FormatFont/FontTables.h"

#include <cmath>

// After the OpenType specification 1.9 and, for what it leaves to it, Apple's TrueType Reference Manual

static constexpr uint32 TAG_TRUE_TYPE  = 0x00010000;
static constexpr uint32 TAG_APPLE_TRUE = MakeFontTag('t', 'r', 'u', 'e');
static constexpr uint32 TAG_OPEN_TYPE  = MakeFontTag('O', 'T', 'T', 'O');
static constexpr uint32 TAG_COLLECTION = MakeFontTag('t', 't', 'c', 'f');
static constexpr uint32 TAG_WOFF       = MakeFontTag('w', 'O', 'F', 'F');
static constexpr uint32 TAG_WOFF2      = MakeFontTag('w', 'O', 'F', '2');

static constexpr uint64 DIRECTORY_SIZE       = 12;
static constexpr uint64 DIRECTORY_ENTRY_SIZE = 16;
static constexpr uint64 HEAD_TABLE_SIZE      = 54;
static constexpr uint64 HHEA_TABLE_SIZE      = 36;
static constexpr int32  MAX_FACES            = 65535;

static constexpr uint16 FONT_PLATFORM_UNICODE    = 0;
static constexpr uint16 FONT_PLATFORM_MACINTOSH  = 1;
static constexpr uint16 FONT_PLATFORM_WINDOWS    = 3;
static constexpr uint16 FONT_LANGUAGE_ENGLISH_US = 0x0409;
static constexpr uint16 FONT_LANGUAGE_PRIMARY    = 0x03FF;
static constexpr uint16 FONT_LANGUAGE_ENGLISH    = 0x0009;

// Where Windows' symbol fonts have their 256 characters
static constexpr uint32 SYMBOL_PAGE = 0xF000;

static constexpr int32 REGULAR_WEIGHT = 400;
static constexpr int32 BOLD_WEIGHT    = 700;

// A simple glyph's points
static constexpr uint8 POINT_ON_CURVE = 0x01;
static constexpr uint8 POINT_SHORT_X  = 0x02;
static constexpr uint8 POINT_SHORT_Y  = 0x04;
static constexpr uint8 POINT_REPEATS  = 0x08;
static constexpr uint8 POINT_SAME_X   = 0x10;
static constexpr uint8 POINT_SAME_Y   = 0x20;

// A composite glyph's components
static constexpr uint16 COMPONENT_WORDS         = 0x0001;
static constexpr uint16 COMPONENT_OFFSETS       = 0x0002;
static constexpr uint16 COMPONENT_SCALE         = 0x0008;
static constexpr uint16 COMPONENT_MORE          = 0x0020;
static constexpr uint16 COMPONENT_SCALE_XY      = 0x0040;
static constexpr uint16 COMPONENT_MATRIX        = 0x0080;
static constexpr uint16 COMPONENT_SCALED_OFFSET = 0x0800;

// Our own limits, which end glyphs made of each other over and over
static constexpr int32 MAX_COMPONENT_DEPTH  = 32;
static constexpr int32 MAX_GLYPH_COMPONENTS = 4096;
static constexpr int32 MAX_GLYPH_POINTS     = 1 << 20;

// The code points of Mac OS Roman's upper half
static constexpr uint16 MAC_ROMAN_CODEPOINTS[128] =
{
    0x00C4, 0x00C5, 0x00C7, 0x00C9, 0x00D1, 0x00D6, 0x00DC, 0x00E1, 0x00E0, 0x00E2, 0x00E4, 0x00E3, 0x00E5, 0x00E7, 0x00E9, 0x00E8,
    0x00EA, 0x00EB, 0x00ED, 0x00EC, 0x00EE, 0x00EF, 0x00F1, 0x00F3, 0x00F2, 0x00F4, 0x00F6, 0x00F5, 0x00FA, 0x00F9, 0x00FB, 0x00FC,
    0x2020, 0x00B0, 0x00A2, 0x00A3, 0x00A7, 0x2022, 0x00B6, 0x00DF, 0x00AE, 0x00A9, 0x2122, 0x00B4, 0x00A8, 0x2260, 0x00C6, 0x00D8,
    0x221E, 0x00B1, 0x2264, 0x2265, 0x00A5, 0x00B5, 0x2202, 0x2211, 0x220F, 0x03C0, 0x222B, 0x00AA, 0x00BA, 0x03A9, 0x00E6, 0x00F8,
    0x00BF, 0x00A1, 0x00AC, 0x221A, 0x0192, 0x2248, 0x2206, 0x00AB, 0x00BB, 0x2026, 0x00A0, 0x00C0, 0x00C3, 0x00D5, 0x0152, 0x0153,
    0x2013, 0x2014, 0x201C, 0x201D, 0x2018, 0x2019, 0x00F7, 0x25CA, 0x00FF, 0x0178, 0x2044, 0x20AC, 0x2039, 0x203A, 0xFB01, 0xFB02,
    0x2021, 0x00B7, 0x201A, 0x201E, 0x2030, 0x00C2, 0x00CA, 0x00C1, 0x00CB, 0x00C8, 0x00CD, 0x00CE, 0x00CF, 0x00CC, 0x00D3, 0x00D4,
    0xF8FF, 0x00D2, 0x00DA, 0x00DB, 0x00D9, 0x0131, 0x02C6, 0x02DC, 0x00AF, 0x02D8, 0x02D9, 0x02DA, 0x00B8, 0x02DD, 0x02DB, 0x02C7,
};

struct FScriptRange
{
    uint32 First;
    uint32 Last;
    uint32 Script;
};

// The blocks of Unicode that belong to one script, in order, with the script's OpenType tag
static constexpr FScriptRange SCRIPT_RANGES[] =
{
    { 0x00041, 0x0005A, MakeFontTag('l', 'a', 't', 'n') }, { 0x00061, 0x0007A, MakeFontTag('l', 'a', 't', 'n') },
    { 0x000AA, 0x000AA, MakeFontTag('l', 'a', 't', 'n') }, { 0x000BA, 0x000BA, MakeFontTag('l', 'a', 't', 'n') },
    { 0x000C0, 0x000D6, MakeFontTag('l', 'a', 't', 'n') }, { 0x000D8, 0x000F6, MakeFontTag('l', 'a', 't', 'n') },
    { 0x000F8, 0x002AF, MakeFontTag('l', 'a', 't', 'n') }, { 0x00370, 0x003FF, MakeFontTag('g', 'r', 'e', 'k') },
    { 0x00400, 0x0052F, MakeFontTag('c', 'y', 'r', 'l') }, { 0x00530, 0x0058F, MakeFontTag('a', 'r', 'm', 'n') },
    { 0x00590, 0x005FF, MakeFontTag('h', 'e', 'b', 'r') }, { 0x00600, 0x006FF, MakeFontTag('a', 'r', 'a', 'b') },
    { 0x00700, 0x0074F, MakeFontTag('s', 'y', 'r', 'c') }, { 0x00750, 0x0077F, MakeFontTag('a', 'r', 'a', 'b') },
    { 0x00780, 0x007BF, MakeFontTag('t', 'h', 'a', 'a') }, { 0x007C0, 0x007FF, MakeFontTag('n', 'k', 'o', ' ') },
    { 0x00870, 0x008FF, MakeFontTag('a', 'r', 'a', 'b') }, { 0x00900, 0x0097F, MakeFontTag('d', 'e', 'v', 'a') },
    { 0x00980, 0x009FF, MakeFontTag('b', 'e', 'n', 'g') }, { 0x00A00, 0x00A7F, MakeFontTag('g', 'u', 'r', 'u') },
    { 0x00A80, 0x00AFF, MakeFontTag('g', 'u', 'j', 'r') }, { 0x00B00, 0x00B7F, MakeFontTag('o', 'r', 'y', 'a') },
    { 0x00B80, 0x00BFF, MakeFontTag('t', 'a', 'm', 'l') }, { 0x00C00, 0x00C7F, MakeFontTag('t', 'e', 'l', 'u') },
    { 0x00C80, 0x00CFF, MakeFontTag('k', 'n', 'd', 'a') }, { 0x00D00, 0x00D7F, MakeFontTag('m', 'l', 'y', 'm') },
    { 0x00D80, 0x00DFF, MakeFontTag('s', 'i', 'n', 'h') }, { 0x00E00, 0x00E7F, MakeFontTag('t', 'h', 'a', 'i') },
    { 0x00E80, 0x00EFF, MakeFontTag('l', 'a', 'o', ' ') }, { 0x00F00, 0x00FFF, MakeFontTag('t', 'i', 'b', 't') },
    { 0x01000, 0x0109F, MakeFontTag('m', 'y', 'm', 'r') }, { 0x010A0, 0x010FF, MakeFontTag('g', 'e', 'o', 'r') },
    { 0x01100, 0x011FF, MakeFontTag('h', 'a', 'n', 'g') }, { 0x01200, 0x0139F, MakeFontTag('e', 't', 'h', 'i') },
    { 0x013A0, 0x013FF, MakeFontTag('c', 'h', 'e', 'r') }, { 0x01400, 0x0167F, MakeFontTag('c', 'a', 'n', 's') },
    { 0x01680, 0x0169F, MakeFontTag('o', 'g', 'a', 'm') }, { 0x016A0, 0x016FF, MakeFontTag('r', 'u', 'n', 'r') },
    { 0x01780, 0x017FF, MakeFontTag('k', 'h', 'm', 'r') }, { 0x01800, 0x018AF, MakeFontTag('m', 'o', 'n', 'g') },
    { 0x01C80, 0x01C8F, MakeFontTag('c', 'y', 'r', 'l') }, { 0x01C90, 0x01CBF, MakeFontTag('g', 'e', 'o', 'r') },
    { 0x01E00, 0x01EFF, MakeFontTag('l', 'a', 't', 'n') }, { 0x01F00, 0x01FFF, MakeFontTag('g', 'r', 'e', 'k') },
    { 0x02C60, 0x02C7F, MakeFontTag('l', 'a', 't', 'n') }, { 0x02D00, 0x02D2F, MakeFontTag('g', 'e', 'o', 'r') },
    { 0x02DE0, 0x02DFF, MakeFontTag('c', 'y', 'r', 'l') }, { 0x02E80, 0x02FDF, MakeFontTag('h', 'a', 'n', 'i') },
    { 0x03041, 0x030FF, MakeFontTag('k', 'a', 'n', 'a') }, { 0x03100, 0x0312F, MakeFontTag('b', 'o', 'p', 'o') },
    { 0x03130, 0x0318F, MakeFontTag('h', 'a', 'n', 'g') }, { 0x031F0, 0x031FF, MakeFontTag('k', 'a', 'n', 'a') },
    { 0x03400, 0x04DBF, MakeFontTag('h', 'a', 'n', 'i') }, { 0x04E00, 0x09FFF, MakeFontTag('h', 'a', 'n', 'i') },
    { 0x0A640, 0x0A69F, MakeFontTag('c', 'y', 'r', 'l') }, { 0x0A720, 0x0A7FF, MakeFontTag('l', 'a', 't', 'n') },
    { 0x0A960, 0x0A97F, MakeFontTag('h', 'a', 'n', 'g') }, { 0x0AB30, 0x0AB6F, MakeFontTag('l', 'a', 't', 'n') },
    { 0x0AC00, 0x0D7FF, MakeFontTag('h', 'a', 'n', 'g') }, { 0x0F900, 0x0FAFF, MakeFontTag('h', 'a', 'n', 'i') },
    { 0x0FB00, 0x0FB06, MakeFontTag('l', 'a', 't', 'n') }, { 0x0FB13, 0x0FB17, MakeFontTag('a', 'r', 'm', 'n') },
    { 0x0FB1D, 0x0FB4F, MakeFontTag('h', 'e', 'b', 'r') }, { 0x0FB50, 0x0FDFF, MakeFontTag('a', 'r', 'a', 'b') },
    { 0x0FE70, 0x0FEFE, MakeFontTag('a', 'r', 'a', 'b') }, { 0x0FF21, 0x0FF3A, MakeFontTag('l', 'a', 't', 'n') },
    { 0x0FF41, 0x0FF5A, MakeFontTag('l', 'a', 't', 'n') }, { 0x0FF66, 0x0FF9D, MakeFontTag('k', 'a', 'n', 'a') },
    { 0x0FFA0, 0x0FFDC, MakeFontTag('h', 'a', 'n', 'g') }, { 0x20000, 0x3FFFF, MakeFontTag('h', 'a', 'n', 'i') },
};

// A character map's glyph for a code point, in the formats that map them one at a time, 0 for one it doesn't have
static uint32 FindMappedGlyph(const FFontSpan& Map, uint32 Codepoint)
{
    const uint16 Format = Map.GetUInt16(0);
    switch (Format)
    {
        case 0: return Codepoint < 256 ? Map.GetUInt8(6 + uint64(Codepoint)) : 0;

        // Segments sorted by their ends, each adding a number to the code point, or to what a list has for it
        case 4:
        {
            if (Codepoint > 0xFFFF)
            {
                return 0;
            }

            const uint32 NumSegments = Map.GetUInt16(6) / 2u;
            uint32       Segment     = 0;
            for (uint32 Count = NumSegments; Count > 0;)
            {
                const uint32 Half = Count / 2;
                if (Map.GetUInt16(14 + uint64(Segment + Half) * 2) < Codepoint)
                {
                    Segment += Half + 1;
                    Count   -= Half + 1;
                }
                else
                {
                    Count = Half;
                }
            }

            const uint64 StartsAt = 16 + uint64(NumSegments) * 2;
            const uint32 Start    = Map.GetUInt16(StartsAt + uint64(Segment) * 2);
            if (Segment >= NumSegments || Codepoint < Start)
            {
                return 0;
            }

            const uint64 ListAt = StartsAt + (uint64(NumSegments) * 2 + Segment) * 2;
            const uint32 Delta  = Map.GetUInt16(StartsAt + (uint64(NumSegments) + Segment) * 2);
            const uint32 List   = Map.GetUInt16(ListAt);
            if (List == 0)
            {
                return (Codepoint + Delta) & 0xFFFF;
            }

            // From where the segment's own entry is. Some fonts have 0xFFFF in the last segment, which maps nothing
            const uint32 Glyph = List != 0xFFFF ? Map.GetUInt16(ListAt + List + uint64(Codepoint - Start) * 2) : 0;
            return Glyph != 0 ? (Glyph + Delta) & 0xFFFF : 0;
        }

        case 6:
        {
            const uint32 First = Map.GetUInt16(6);
            return Codepoint >= First && Codepoint - First < Map.GetUInt16(8) ? Map.GetUInt16(10 + uint64(Codepoint - First) * 2) : 0;
        }

        case 10:
        {
            const uint32 First = Map.GetUInt32(12);
            return Codepoint >= First && Codepoint - First < Map.GetUInt32(16) ? Map.GetUInt16(20 + uint64(Codepoint - First) * 2) : 0;
        }

        // Sorted groups of code points, whose glyphs follow one another in 12 and are all the same one in 13
        case 12:
        case 13:
        {
            uint32 Low  = 0;
            uint32 High = Map.GetUInt32(12);
            while (Low < High)
            {
                const uint32 Middle = Low + (High - Low) / 2;
                const uint64 Group  = 16 + uint64(Middle) * 12;
                const uint32 First  = Map.GetUInt32(Group);
                if (Codepoint < First)
                {
                    High = Middle;
                }
                else if (Codepoint > Map.GetUInt32(Group + 4))
                {
                    Low = Middle + 1;
                }
                else
                {
                    return Map.GetUInt32(Group + 8) + (Format == 12 ? Codepoint - First : 0);
                }
            }

            return 0;
        }
    }

    return 0;
}

// How well a character map serves to look code points up in, 0 for one that can't
static int32 RankCharacterMap(uint16 Platform, uint16 Encoding, uint16 Format)
{
    if (Format != 0 && Format != 4 && Format != 6 && Format != 10 && Format != 12 && Format != 13)
    {
        return 0;
    }

    if (Platform == FONT_PLATFORM_WINDOWS)
    {
        return Encoding == 10 ? 6 : Encoding == 1 ? 4 : Encoding == 0 ? 2 : 0;
    }

    if (Platform == FONT_PLATFORM_UNICODE)
    {
        return Encoding == 4 || Encoding == 6 ? 5 : 3;
    }

    return Platform == FONT_PLATFORM_MACINTOSH && Encoding == 0 ? 1 : 0;
}

struct FFontFace::FTables
{
    struct FPoint
    {
        FVector2 Position;
        bool     bOnCurve      = false;
        bool     bEndOfContour = false;
    };

    NODISCARD FFontSpan GetGlyphData(int32 Glyph) const;

    bool ReadPoints(int32 Glyph, int32 Depth, int32& InOutNumComponents, TArray<FPoint>& OutPoints) const;
    bool ReadSimplePoints(const FFontSpan& Data, int32 NumContours, TArray<FPoint>& OutPoints) const;

    FFontSpan    CharacterMap;
    FFontSpan    VariationMap;
    FFontSpan    HorizontalMetrics;
    FFontSpan    Names;
    FFontSpan    Locations;
    FFontSpan    Glyphs;
    FFontKerning Kerning;
    FCFFOutlines CFF;
    int32        NumAdvances    = 0;
    int32        NumGlyphs      = 0;
    bool         bLongLocations = false;
    bool         bSymbolMap     = false;
    bool         bMacRomanMap   = false;
    bool         bCFF           = false;
};

FFontSpan FFontFace::FTables::GetGlyphData(int32 Glyph) const
{
    const uint64 Index = static_cast<uint64>(Glyph);
    const uint64 Start = bLongLocations ? Locations.GetUInt32(Index * 4) : uint64(Locations.GetUInt16(Index * 2)) * 2;
    const uint64 End   = bLongLocations ? Locations.GetUInt32(Index * 4 + 4) : uint64(Locations.GetUInt16(Index * 2 + 2)) * 2;
    return End > Start ? Glyphs.GetPart(Start, End - Start) : FFontSpan();
}

bool FFontFace::FTables::ReadSimplePoints(const FFontSpan& Data, int32 NumContours, TArray<FPoint>& OutPoints) const
{
    if (NumContours == 0)
    {
        return true;
    }

    // Each contour's last point, how many bytes of instructions there are, and them, before the points' flags
    const uint64 ContoursSize = uint64(NumContours) * 2;
    const int32  NumPoints    = Data.GetUInt16(10 + ContoursSize - 2) + 1;
    const int32  FirstPoint   = OutPoints.Size();
    uint64       Offset       = 10 + ContoursSize + 2 + Data.GetUInt16(10 + ContoursSize);
    if (Offset > Data.GetSize() || FirstPoint + NumPoints > MAX_GLYPH_POINTS)
    {
        return false;
    }

    OutPoints.Resize(FirstPoint + NumPoints);
    FPoint* const Points = OutPoints.Data() + FirstPoint;

    int32 LastEnd = -1;
    for (int32 Contour = 0; Contour < NumContours; ++Contour)
    {
        const int32 End = Data.GetUInt16(10 + uint64(Contour) * 2);
        if (End < LastEnd || End >= NumPoints)
        {
            OutPoints.Resize(FirstPoint);
            return false;
        }

        Points[End].bEndOfContour = true;
        LastEnd                   = End;
    }

    TArray<uint8> Flags;
    Flags.Resize(NumPoints);
    for (int32 Point = 0; Point < NumPoints;)
    {
        const uint8 Flag   = Data.GetUInt8(Offset++);
        const int32 Repeat = (Flag & POINT_REPEATS) ? Data.GetUInt8(Offset++) : 0;
        for (int32 Index = 0; Index <= Repeat && Point < NumPoints; ++Index, ++Point)
        {
            Flags[Point]           = Flag;
            Points[Point].bOnCurve = (Flag & POINT_ON_CURVE) != 0;
        }
    }

    // Each is how far it is from the one before: a byte whose sign its flag has, nothing for the same, or two bytes
    const auto ReadCoordinate = [&Data, &Offset](uint8 Flag, uint8 ShortFlag, uint8 SameFlag)
    {
        int32 Delta = 0;
        if (Flag & ShortFlag)
        {
            Delta = Data.GetUInt8(Offset++);
            Delta = (Flag & SameFlag) ? Delta : -Delta;
        }
        else if (!(Flag & SameFlag))
        {
            Delta   = Data.GetInt16(Offset);
            Offset += 2;
        }

        return Delta;
    };

    int32 X = 0;
    for (int32 Point = 0; Point < NumPoints; ++Point)
    {
        X += ReadCoordinate(Flags[Point], POINT_SHORT_X, POINT_SAME_X);
        Points[Point].Position.X = static_cast<float>(X);
    }

    int32 Y = 0;
    for (int32 Point = 0; Point < NumPoints; ++Point)
    {
        Y += ReadCoordinate(Flags[Point], POINT_SHORT_Y, POINT_SAME_Y);
        Points[Point].Position.Y = static_cast<float>(Y);
    }

    if (Offset > Data.GetSize())
    {
        OutPoints.Resize(FirstPoint);
        return false;
    }

    return true;
}

bool FFontFace::FTables::ReadPoints(int32 Glyph, int32 Depth, int32& InOutNumComponents, TArray<FPoint>& OutPoints) const
{
    if (Glyph >= NumGlyphs)
    {
        return false;
    }

    // A glyph without any bytes has no outline
    const FFontSpan Data = GetGlyphData(Glyph);
    if (Data.GetSize() == 0)
    {
        return true;
    }

    const int32 NumContours = Data.GetInt16(0);
    if (NumContours >= 0)
    {
        return ReadSimplePoints(Data, NumContours, OutPoints);
    }

    // A composite one is others, each scaled and moved
    const int32 FirstPoint = OutPoints.Size();
    uint64      Offset     = 10;
    uint16      Flags      = 0;
    do
    {
        if (Depth >= MAX_COMPONENT_DEPTH || ++InOutNumComponents > MAX_GLYPH_COMPONENTS || Offset + 6 > Data.GetSize())
        {
            return false;
        }

        Flags = Data.GetUInt16(Offset);
        const int32 Component = Data.GetUInt16(Offset + 2);
        Offset += 4;

        // Two numbers, an offset, or a point of the ones so far and one of its own to put on it
        const bool bWords   = (Flags & COMPONENT_WORDS) != 0;
        const bool bOffsets = (Flags & COMPONENT_OFFSETS) != 0;
        int32      Numbers[2];
        for (int32& Number : Numbers)
        {
            const uint16 Word = Data.GetUInt16(Offset);
            const uint8  Byte = Data.GetUInt8(Offset);
            Number  = bWords ? (bOffsets ? int32(static_cast<int16>(Word)) : int32(Word)) : (bOffsets ? int32(static_cast<int8>(Byte)) : int32(Byte));
            Offset += bWords ? 2 : 1;
        }

        const auto ReadScale = [&Data, &Offset]()
        {
            const float Scale = Data.GetInt16(Offset) / 16384.0f;
            Offset += 2;
            return Scale;
        };

        // The x and the y of what x becomes, then of y
        float Matrix[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
        if (Flags & COMPONENT_SCALE)
        {
            Matrix[0] = ReadScale();
            Matrix[3] = Matrix[0];
        }
        else if (Flags & COMPONENT_SCALE_XY)
        {
            Matrix[0] = ReadScale();
            Matrix[3] = ReadScale();
        }
        else if (Flags & COMPONENT_MATRIX)
        {
            for (float& Number : Matrix)
            {
                Number = ReadScale();
            }
        }

        const int32 FirstOfComponent = OutPoints.Size();
        if (!ReadPoints(Component, Depth + 1, InOutNumComponents, OutPoints))
        {
            return false;
        }

        for (int32 Point = FirstOfComponent; Point < OutPoints.Size(); ++Point)
        {
            const FVector2 Position = OutPoints[Point].Position;
            OutPoints[Point].Position = FVector2(Position.X * Matrix[0] + Position.Y * Matrix[2], Position.X * Matrix[1] + Position.Y * Matrix[3]);
        }

        FVector2 Move;
        if (bOffsets)
        {
            Move = FVector2(static_cast<float>(Numbers[0]), static_cast<float>(Numbers[1]));
            if (Flags & COMPONENT_SCALED_OFFSET)
            {
                Move.X *= std::hypot(Matrix[0], Matrix[2]);
                Move.Y *= std::hypot(Matrix[1], Matrix[3]);
            }
        }
        else
        {
            const int32 Anchor = FirstPoint + Numbers[0];
            const int32 Own    = FirstOfComponent + Numbers[1];
            if (Anchor >= FirstOfComponent || Own >= OutPoints.Size())
            {
                return false;
            }

            Move = OutPoints[Anchor].Position - OutPoints[Own].Position;
        }

        for (int32 Point = FirstOfComponent; Point < OutPoints.Size(); ++Point)
        {
            OutPoints[Point].Position += Move;
        }
    } while (Flags & COMPONENT_MORE);

    return true;
}

bool FFontFace::IsFont(const uint8* Data, uint64 Size)
{
    return GetNumFaces(Data, Size) > 0;
}

int32 FFontFace::GetNumFaces(const uint8* Data, uint64 Size)
{
    const FFontSpan File(Data, Data ? Size : 0);
    const uint32    Tag = File.GetUInt32(0);
    if (Size < DIRECTORY_SIZE)
    {
        return 0;
    }

    if (Tag == TAG_COLLECTION)
    {
        return static_cast<int32>(Math::Min<uint32>(File.GetUInt32(8), MAX_FACES));
    }

    return Tag == TAG_TRUE_TYPE || Tag == TAG_APPLE_TRUE || Tag == TAG_OPEN_TYPE ? 1 : 0;
}

uint32 FFontFace::FindScript(int32 Codepoint)
{
    for (const FScriptRange& Range : SCRIPT_RANGES)
    {
        if (static_cast<uint32>(Codepoint) <= Range.Last)
        {
            return static_cast<uint32>(Codepoint) >= Range.First ? Range.Script : 0;
        }
    }

    return 0;
}

FFontFace::FFontFace()
    : Tables()
    , VerticalMetrics()
    , TypographicMetrics()
    , NumGlyphs(0)
    , UnitsPerEm(0)
    , CapHeight(0)
    , XHeight(0)
    , Weight(REGULAR_WEIGHT)
    , bItalic(false)
{
}

FFontFace::~FFontFace() = default;

bool FFontFace::Load(const uint8* InData, uint64 InSize, int32 FaceIndex, FString& OutError)
{
    Reset();
    Tables = MakeUniquePtr<FTables>();
    if (!LoadTables(InData, InSize, FaceIndex, OutError))
    {
        Reset();
        return false;
    }

    return true;
}

void FFontFace::Reset()
{
    Tables.Reset();
    VerticalMetrics    = FFontVerticalMetrics();
    TypographicMetrics = FFontVerticalMetrics();
    NumGlyphs          = 0;
    UnitsPerEm         = 0;
    CapHeight          = 0;
    XHeight            = 0;
    Weight             = REGULAR_WEIGHT;
    bItalic            = false;
}

bool FFontFace::LoadTables(const uint8* InData, uint64 InSize, int32 FaceIndex, FString& OutError)
{
    const FFontSpan File(InData, InData ? InSize : 0);
    const uint32    FileTag = File.GetUInt32(0);
    if (FileTag == TAG_WOFF || FileTag == TAG_WOFF2)
    {
        OutError = FString::Printf(TEXT("it's a %s, a font packed for the web, which has to be unpacked to a .ttf or .otf first"), FileTag == TAG_WOFF ? TEXT("WOFF") : TEXT("WOFF2"));
        return false;
    }

    const int32 NumFaces = GetNumFaces(InData, InSize);
    if (NumFaces == 0)
    {
        OutError = FString(TEXT("it doesn't start as a TrueType or OpenType font does"));
        return false;
    }

    if (FaceIndex < 0 || FaceIndex >= NumFaces)
    {
        OutError = FString::Printf(TEXT("it has no face %d, only %d"), FaceIndex, NumFaces);
        return false;
    }

    // A table's offset is from the start of the file, in a collection too
    const uint64 Directory = FileTag == TAG_COLLECTION ? File.GetUInt32(12 + uint64(FaceIndex) * 4) : 0;
    const uint32 NumTables = File.GetUInt16(Directory + 4);
    const auto   FindTable = [&](const char (&Name)[5])
    {
        const uint32 Tag = MakeFontTag(Name[0], Name[1], Name[2], Name[3]);
        for (uint32 Index = 0; Index < NumTables; ++Index)
        {
            const uint64 Entry = Directory + DIRECTORY_SIZE + uint64(Index) * DIRECTORY_ENTRY_SIZE;
            if (File.GetUInt32(Entry) == Tag)
            {
                return File.GetPart(File.GetUInt32(Entry + 8), File.GetUInt32(Entry + 12));
            }
        }

        return FFontSpan();
    };

    const FFontSpan Head = FindTable("head");
    const FFontSpan Hhea = FindTable("hhea");
    const FFontSpan Maxp = FindTable("maxp");
    Tables->HorizontalMetrics = FindTable("hmtx");
    if (Head.GetSize() < HEAD_TABLE_SIZE || Hhea.GetSize() < HHEA_TABLE_SIZE || Maxp.GetSize() < 6 || Tables->HorizontalMetrics.GetSize() < 4)
    {
        OutError = FString(TEXT("it lacks a whole head, hhea, maxp or hmtx table, which every font has"));
        return false;
    }

    const uint16 Style = Head.GetUInt16(44);
    UnitsPerEm = Head.GetUInt16(18);
    NumGlyphs  = Maxp.GetUInt16(4);
    Weight     = (Style & 1) ? BOLD_WEIGHT : REGULAR_WEIGHT;
    bItalic    = (Style & 2) != 0;
    if (UnitsPerEm == 0 || NumGlyphs == 0)
    {
        OutError = FString::Printf(TEXT("it has %d units per em and %d glyphs"), UnitsPerEm, NumGlyphs);
        return false;
    }

    Tables->NumGlyphs   = NumGlyphs;
    Tables->NumAdvances = Math::Clamp<int32>(Hhea.GetUInt16(34), 1, NumGlyphs);

    VerticalMetrics.Ascent  = Hhea.GetInt16(4);
    VerticalMetrics.Descent = Hhea.GetInt16(6);
    VerticalMetrics.LineGap = Hhea.GetInt16(8);
    TypographicMetrics      = VerticalMetrics;

    if (const FFontSpan OS2 = FindTable("OS/2"); OS2.GetSize() >= 78)
    {
        Weight  = OS2.GetUInt16(4) != 0 ? OS2.GetUInt16(4) : Weight;
        bItalic = bItalic || (OS2.GetUInt16(62) & 1) != 0;

        TypographicMetrics.Ascent  = OS2.GetInt16(68);
        TypographicMetrics.Descent = OS2.GetInt16(70);
        TypographicMetrics.LineGap = OS2.GetInt16(72);

        // Some fonts have only these
        if (VerticalMetrics.Ascent == 0 && VerticalMetrics.Descent == 0)
        {
            VerticalMetrics = TypographicMetrics;
            if (VerticalMetrics.Ascent == 0 && VerticalMetrics.Descent == 0)
            {
                VerticalMetrics.Ascent  = OS2.GetUInt16(74);
                VerticalMetrics.Descent = -static_cast<int32>(OS2.GetUInt16(76));
            }
        }

        if (OS2.GetUInt16(0) >= 2)
        {
            XHeight   = OS2.GetInt16(86);
            CapHeight = OS2.GetInt16(88);
        }
    }

    const FFontSpan Maps    = FindTable("cmap");
    const uint32    NumMaps = Maps.GetUInt16(2);
    int32           Best    = 0;
    for (uint32 Index = 0; Index < NumMaps; ++Index)
    {
        const uint64    Record   = 4 + uint64(Index) * 8;
        const uint16    Platform = Maps.GetUInt16(Record);
        const uint16    Encoding = Maps.GetUInt16(Record + 2);
        const FFontSpan Map      = Maps.GetPart(Maps.GetUInt32(Record + 4));
        const uint16    Format   = Map.GetUInt16(0);
        if (Format == 14)
        {
            Tables->VariationMap = Map;
            continue;
        }

        const int32 Rank = RankCharacterMap(Platform, Encoding, Format);
        if (Rank > Best)
        {
            Best                 = Rank;
            Tables->CharacterMap = Map;
            Tables->bSymbolMap   = Platform == FONT_PLATFORM_WINDOWS && Encoding == 0;
            Tables->bMacRomanMap = Platform == FONT_PLATFORM_MACINTOSH;
        }
    }

    if (Best == 0)
    {
        OutError = FString(TEXT("it has no character map for Unicode, symbols or Mac OS Roman"));
        return false;
    }

    Tables->Names     = FindTable("name");
    Tables->Glyphs    = FindTable("glyf");
    Tables->Locations = FindTable("loca");
    if (Tables->Glyphs.GetSize() > 0 && Tables->Locations.GetSize() > 0)
    {
        Tables->bLongLocations = Head.GetInt16(50) != 0;
    }
    else
    {
        const FFontSpan CFF2 = FindTable("CFF2");
        const FFontSpan CFF  = CFF2.GetSize() > 0 ? CFF2 : FindTable("CFF ");
        if (CFF.GetSize() == 0)
        {
            OutError = FString(TEXT("it has no outlines, neither glyf and loca tables nor a CFF or CFF2 one"));
            return false;
        }

        Tables->bCFF = true;
        if (!Tables->CFF.Load(CFF, CFF2.GetSize() > 0, UnitsPerEm, OutError))
        {
            return false;
        }
    }

    Tables->Kerning.LoadPositioning(FindTable("GPOS"));
    Tables->Kerning.LoadKernTable(FindTable("kern"));
    return true;
}

int32 FFontFace::FindGlyph(int32 Codepoint) const
{
    if (!Tables || Codepoint < 0)
    {
        return 0;
    }

    uint32 Code  = static_cast<uint32>(Codepoint);
    uint32 Glyph = 0;
    if (Tables->bMacRomanMap && Code >= 128)
    {
        uint32 Index = 0;
        while (Index < 128 && MAC_ROMAN_CODEPOINTS[Index] != Code)
        {
            ++Index;
        }

        if (Index == 128)
        {
            return 0;
        }

        Code = 128 + Index;
    }

    Glyph = FindMappedGlyph(Tables->CharacterMap, Code);
    if (Glyph == 0 && Tables->bSymbolMap && Code < 256)
    {
        Glyph = FindMappedGlyph(Tables->CharacterMap, SYMBOL_PAGE + Code);
    }

    return Glyph < static_cast<uint32>(NumGlyphs) ? static_cast<int32>(Glyph) : 0;
}

int32 FFontFace::FindGlyph(int32 Codepoint, int32 VariationSelector) const
{
    if (!Tables || Codepoint < 0)
    {
        return 0;
    }

    // The selectors, each with ranges of the code points it leaves as they are, and with those it gives a glyph of their own, all sorted
    const FFontSpan& Map          = Tables->VariationMap;
    const uint32     Code         = static_cast<uint32>(Codepoint);
    const uint32     NumSelectors = Map.GetUInt32(6);
    uint32           Low          = 0;
    uint32           High         = static_cast<uint32>(Math::Min<uint64>(NumSelectors, Map.GetSize() / 11));
    while (Low < High)
    {
        const uint32 Middle   = Low + (High - Low) / 2;
        const uint64 Record   = 10 + uint64(Middle) * 11;
        const uint32 Selector = Map.GetUInt24(Record);
        if (Selector < static_cast<uint32>(VariationSelector))
        {
            Low = Middle + 1;
            continue;
        }

        if (Selector > static_cast<uint32>(VariationSelector))
        {
            High = Middle;
            continue;
        }

        const uint32    MappingsAt = Map.GetUInt32(Record + 7);
        const FFontSpan Mappings   = Map.GetPart(MappingsAt);
        uint32          First      = 0;
        uint32          Last       = MappingsAt != 0 ? static_cast<uint32>(Math::Min<uint64>(Mappings.GetUInt32(0), Mappings.GetSize() / 5)) : 0;
        while (First < Last)
        {
            const uint32 Mapping = First + (Last - First) / 2;
            const uint32 Mapped  = Mappings.GetUInt24(4 + uint64(Mapping) * 5);
            if (Mapped == Code)
            {
                const int32 Glyph = Mappings.GetUInt16(4 + uint64(Mapping) * 5 + 3);
                return Glyph < NumGlyphs ? Glyph : 0;
            }

            if (Mapped < Code)
            {
                First = Mapping + 1;
            }
            else
            {
                Last = Mapping;
            }
        }

        break;
    }

    return FindGlyph(Codepoint);
}

int32 FFontFace::GetAdvance(int32 Glyph) const
{
    if (!Tables || Glyph < 0 || Glyph >= NumGlyphs)
    {
        return 0;
    }

    return Tables->HorizontalMetrics.GetUInt16(uint64(Math::Min(Glyph, Tables->NumAdvances - 1)) * 4);
}

int32 FFontFace::GetLeftSideBearing(int32 Glyph) const
{
    if (!Tables || Glyph < 0 || Glyph >= NumGlyphs)
    {
        return 0;
    }

    // The glyphs after the last advance have only this
    const int32 NumAdvances = Tables->NumAdvances;
    return Tables->HorizontalMetrics.GetInt16(Glyph < NumAdvances ? uint64(Glyph) * 4 + 2 : uint64(NumAdvances) * 4 + uint64(Glyph - NumAdvances) * 2);
}

int32 FFontFace::GetKerning(int32 LeftGlyph, int32 RightGlyph, uint32 Script) const
{
    return Tables ? Tables->Kerning.Find(LeftGlyph, RightGlyph, Script) : 0;
}

bool FFontFace::ReadOutline(int32 Glyph, FFontOutline& OutOutline) const
{
    OutOutline.Contours.Clear();
    OutOutline.Segments.Clear();
    if (!Tables || Glyph < 0 || Glyph >= NumGlyphs)
    {
        return false;
    }

    if (Tables->bCFF)
    {
        return Tables->CFF.ReadOutline(Glyph, OutOutline);
    }

    TArray<FTables::FPoint> Points;
    int32                   NumComponents = 0;
    const bool              bRead         = Tables->ReadPoints(Glyph, 0, NumComponents, Points);

    // Quadratic curves whose control points are those off the curve, two of which in a row have a point on it halfway between them
    for (int32 First = 0; First < Points.Size();)
    {
        int32 Last = First;
        while (Last + 1 < Points.Size() && !Points[Last].bEndOfContour)
        {
            ++Last;
        }

        const int32 NextContour = Last + 1;
        if (Last == First)
        {
            // A single point only anchors a component
            First = NextContour;
            continue;
        }

        FVector2 Start;
        if (Points[First].bOnCurve)
        {
            Start = Points[First++].Position;
        }
        else if (Points[Last].bOnCurve)
        {
            Start = Points[Last--].Position;
        }
        else
        {
            Start = (Points[First].Position + Points[Last].Position) * 0.5f;
        }

        FFontContour& Contour = OutOutline.Contours.AddDefault();
        Contour.Start         = Start;
        Contour.FirstSegment  = OutOutline.Segments.Size();

        const auto AddSegment = [&OutOutline](EFontSegment Type, const FVector2& Control, const FVector2& End)
        {
            FFontSegment& Segment = OutOutline.Segments.AddDefault();
            Segment.Type     = Type;
            Segment.Control0 = Control;
            Segment.End      = End;
        };

        FVector2 Control;
        FVector2 Previous = Start;
        bool     bControl = false;
        for (int32 Index = First; Index <= Last; ++Index)
        {
            const FVector2 Position = Points[Index].Position;
            if (Points[Index].bOnCurve)
            {
                AddSegment(bControl ? EFontSegment::Quadratic : EFontSegment::Line, Control, Position);
                Previous = Position;
                bControl = false;
                continue;
            }

            if (bControl)
            {
                Previous = (Control + Position) * 0.5f;
                AddSegment(EFontSegment::Quadratic, Control, Previous);
            }

            Control  = Position;
            bControl = true;
        }

        if (bControl || Previous.X != Start.X || Previous.Y != Start.Y)
        {
            AddSegment(bControl ? EFontSegment::Quadratic : EFontSegment::Line, Control, Start);
        }

        Contour.NumSegments = OutOutline.Segments.Size() - Contour.FirstSegment;
        First               = NextContour;
    }

    return bRead;
}

FString FFontFace::GetName(EFontName Name) const
{
    if (!Tables)
    {
        return FString();
    }

    const FFontSpan& Names      = Tables->Names;
    const uint32     NumRecords = Names.GetUInt16(2);
    uint64           Found      = 0;
    int32            Best       = 0;
    for (uint32 Index = 0; Index < NumRecords; ++Index)
    {
        const uint64 Record   = 6 + uint64(Index) * 12;
        const uint16 Platform = Names.GetUInt16(Record);
        const uint16 Encoding = Names.GetUInt16(Record + 2);
        const uint16 Language = Names.GetUInt16(Record + 4);
        if (Names.GetUInt16(Record + 6) != static_cast<uint16>(Name))
        {
            continue;
        }

        int32 Rank = 0;
        if (Platform == FONT_PLATFORM_WINDOWS && (Encoding == 0 || Encoding == 1 || Encoding == 10))
        {
            Rank = Language == FONT_LANGUAGE_ENGLISH_US ? 5 : (Language & FONT_LANGUAGE_PRIMARY) == FONT_LANGUAGE_ENGLISH ? 4 : 1;
        }
        else if (Platform == FONT_PLATFORM_UNICODE)
        {
            Rank = 3;
        }
        else if (Platform == FONT_PLATFORM_MACINTOSH && Encoding == 0 && Language == 0)
        {
            Rank = 2;
        }

        if (Rank > Best)
        {
            Best  = Rank;
            Found = Record;
        }
    }

    FString Result;
    if (Best == 0)
    {
        return Result;
    }

    const FFontSpan Text = Names.GetPart(uint64(Names.GetUInt16(4)) + Names.GetUInt16(Found + 10), Names.GetUInt16(Found + 8));

    if (Names.GetUInt16(Found) == FONT_PLATFORM_MACINTOSH)
    {
        for (uint64 Index = 0; Index < Text.GetSize(); ++Index)
        {
            const uint8 Byte = Text.GetUInt8(Index);
            FStringConversion::AppendCodePoint(Result, Byte < 128 ? Byte : MAC_ROMAN_CODEPOINTS[Byte - 128]);
        }

        return Result;
    }

    TArray<char16_t> Units;
    for (uint64 Offset = 0; Offset + 2 <= Text.GetSize(); Offset += 2)
    {
        Units.Add(static_cast<char16_t>(Text.GetUInt16(Offset)));
    }

    for (int32 Index = 0; Index < Units.Size();)
    {
        int32 NumUnits = 1;
        FStringConversion::AppendCodePoint(Result, FStringConversion::DecodeCodePoint(Units.Data() + Index, Units.Size() - Index, NumUnits));
        Index += Math::Max(NumUnits, 1);
    }

    return Result;
}

float FFontFace::GetScaleForLineHeight(float Pixels) const
{
    const int32 LineHeight = VerticalMetrics.Ascent - VerticalMetrics.Descent;
    return LineHeight > 0 ? Pixels / static_cast<float>(LineHeight) : 0.0f;
}

float FFontFace::GetScaleForEm(float Pixels) const
{
    return UnitsPerEm > 0 ? Pixels / static_cast<float>(UnitsPerEm) : 0.0f;
}
