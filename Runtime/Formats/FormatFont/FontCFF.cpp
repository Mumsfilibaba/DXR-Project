#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "FormatFont/Font.h"
#include "FormatFont/FontCFF.h"

#include <cmath>

// Dictionary operators, those of two bytes with their first, 12, in the high one
static constexpr uint32 OPERATOR_ESCAPE           = 12;
static constexpr uint32 OPERATOR_CHARACTER_SET    = 15;
static constexpr uint32 OPERATOR_CHAR_STRINGS     = 17;
static constexpr uint32 OPERATOR_PRIVATE          = 18;
static constexpr uint32 OPERATOR_SUBROUTINES      = 19;
static constexpr uint32 OPERATOR_VARIATION_INDEX  = 22;
static constexpr uint32 OPERATOR_VARIATION_STORE  = 24;
static constexpr uint32 OPERATOR_CHAR_STRING_TYPE = 0x0C06;
static constexpr uint32 OPERATOR_FONT_MATRIX      = 0x0C07;
static constexpr uint32 OPERATOR_FONT_ARRAY       = 0x0C24;
static constexpr uint32 OPERATOR_FONT_SELECTION   = 0x0C25;

static constexpr int32 MAX_OPERANDS        = 513;
static constexpr int32 NUM_MATRIX_NUMBERS  = 6;
static constexpr int32 NUM_PREDEFINED_SETS = 3;

// A charstring's limits, CFF2's stack being the larger one, and a limit of our own that ends a program calling itself over and over
static constexpr int32 MAX_STACK      = 513;
static constexpr int32 MAX_CALL_DEPTH = 10;
static constexpr int32 MAX_OPERATORS  = 1 << 20;
static constexpr int32 MAX_SEGMENTS   = 1 << 20;
static constexpr int32 NUM_TRANSIENTS = 32;

// Numbers are 16 bits and a fraction, which ones computed have to fit too
static constexpr double MAX_NUMBER = 32768.0;

// Codes of Adobe's standard encoding that follow one another, whose glyphs' name numbers do too
struct FStandardCodes
{
    uint8 First;
    uint8 Last;
    uint8 FirstName;
};

static constexpr FStandardCodes STANDARD_ENCODING[] =
{
    { 32, 126, 1 },    { 161, 175, 96 },  { 177, 180, 111 }, { 182, 189, 115 }, { 191, 191, 123 }, { 193, 200, 124 }, { 202, 203, 132 },
    { 205, 208, 134 }, { 225, 225, 138 }, { 227, 227, 139 }, { 232, 235, 140 }, { 241, 241, 144 }, { 245, 245, 145 }, { 248, 251, 146 },
};

// A real number in a dictionary: digits, a point, an exponent and a sign of 4 bits each, until 0xF
static double ReadReal(const FFontSpan& Data, uint64& InOutOffset)
{
    double Mantissa          = 0.0;
    int32  Exponent          = 0;
    int32  NumDecimals       = 0;
    bool   bNegative         = false;
    bool   bNegativeExponent = false;
    bool   bInExponent       = false;
    bool   bInFraction       = false;
    while (InOutOffset < Data.GetSize())
    {
        const uint32 Pair = Data.GetUInt8(InOutOffset++);
        for (const uint32 Nibble : { Pair >> 4, Pair & 0xF })
        {
            if (Nibble == 0xF)
            {
                const double Value = Mantissa * std::pow(10.0, (bNegativeExponent ? -Exponent : Exponent) - NumDecimals);
                return bNegative ? -Value : Value;
            }

            if (Nibble <= 9 && bInExponent)
            {
                Exponent = Math::Min(Exponent * 10 + static_cast<int32>(Nibble), 1000);
            }
            else if (Nibble <= 9)
            {
                Mantissa     = Mantissa * 10.0 + Nibble;
                NumDecimals += bInFraction ? 1 : 0;
            }
            else if (Nibble == 0xA)
            {
                bInFraction = true;
            }
            else if (Nibble == 0xB || Nibble == 0xC)
            {
                bInExponent       = true;
                bNegativeExponent = Nibble == 0xC;
            }
            else if (Nibble == 0xE)
            {
                bNegative = true;
            }
        }
    }

    return 0.0;
}

// The numbers a dictionary has for an operator, up to MaxNumbers of them. Returns how many it has, 0 when the operator isn't there
static int32 FindNumbers(const FFontSpan& Dictionary, uint32 Operator, double* OutNumbers, int32 MaxNumbers)
{
    double Operands[MAX_OPERANDS];
    int32  Count = 0;
    for (uint64 Offset = 0; Offset < Dictionary.GetSize();)
    {
        const uint32 Byte = Dictionary.GetUInt8(Offset++);
        if (Byte <= 27)
        {
            const uint32 Found = Byte == OPERATOR_ESCAPE ? (Byte << 8) | Dictionary.GetUInt8(Offset++) : Byte;
            if (Found == Operator)
            {
                for (int32 Index = 0; Index < Math::Min(Count, MaxNumbers); ++Index)
                {
                    OutNumbers[Index] = Operands[Index];
                }

                return Count;
            }

            Count = 0;
            continue;
        }

        double Value = 0.0;
        if (Byte == 28)
        {
            Value   = Dictionary.GetInt16(Offset);
            Offset += 2;
        }
        else if (Byte == 29)
        {
            Value   = Dictionary.GetInt32(Offset);
            Offset += 4;
        }
        else if (Byte == 30)
        {
            Value = ReadReal(Dictionary, Offset);
        }
        else if (Byte >= 32 && Byte <= 246)
        {
            Value = static_cast<int32>(Byte) - 139;
        }
        else if (Byte >= 247 && Byte <= 250)
        {
            Value = static_cast<int32>((Byte - 247) * 256 + Dictionary.GetUInt8(Offset++)) + 108;
        }
        else if (Byte >= 251 && Byte <= 254)
        {
            Value = -static_cast<int32>((Byte - 251) * 256 + Dictionary.GetUInt8(Offset++)) - 108;
        }

        if (Count < MAX_OPERANDS)
        {
            Operands[Count++] = Value;
        }
    }

    return 0;
}

static uint64 ToOffset(double Number)
{
    return Number > 0.0 && Number < 4294967296.0 ? static_cast<uint64>(Number) : 0;
}

// An offset a dictionary has for an operator, or 0 without it
static uint64 FindOffset(const FFontSpan& Dictionary, uint32 Operator)
{
    double Number = 0.0;
    return FindNumbers(Dictionary, Operator, &Number, 1) > 0 ? ToOffset(Number) : 0;
}

FFontSpan FCFFOutlines::FIndex::GetItem(uint32 Item) const
{
    if (Item >= Count)
    {
        return FFontSpan();
    }

    const auto ReadOffset = [this](uint64 Offset)
    {
        uint32 Value = 0;
        for (uint32 Byte = 0; Byte < OffsetSize; ++Byte)
        {
            Value = (Value << 8) | Data.GetUInt8(Offset + Byte);
        }

        return Value;
    };

    const uint32 Start = ReadOffset(OffsetsAt + uint64(Item) * OffsetSize);
    const uint32 Stop  = ReadOffset(OffsetsAt + (uint64(Item) + 1) * OffsetSize);
    return Start > 0 && Stop > Start ? Data.GetPart(ItemsAt + Start, Stop - Start) : FFontSpan();
}

bool FCFFOutlines::ReadIndex(const FFontSpan& Data, uint64 Offset, bool bLongCount, FIndex& OutIndex)
{
    const uint64 CountSize = bLongCount ? 4 : 2;
    OutIndex       = FIndex();
    OutIndex.Data  = Data;
    OutIndex.Count = bLongCount ? Data.GetUInt32(Offset) : Data.GetUInt16(Offset);
    OutIndex.End   = Offset + CountSize;
    if (OutIndex.End > Data.GetSize())
    {
        return false;
    }

    if (OutIndex.Count == 0)
    {
        return true;
    }

    OutIndex.OffsetSize = Data.GetUInt8(OutIndex.End);
    OutIndex.OffsetsAt  = OutIndex.End + 1;

    const uint64 OffsetsSize = (uint64(OutIndex.Count) + 1) * OutIndex.OffsetSize;
    if (OutIndex.OffsetSize < 1 || OutIndex.OffsetSize > 4 || OutIndex.OffsetsAt + OffsetsSize > Data.GetSize())
    {
        return false;
    }

    // Offsets start at 1
    OutIndex.ItemsAt = OutIndex.OffsetsAt + OffsetsSize - 1;

    uint32 Last = 0;
    for (uint32 Byte = 0; Byte < OutIndex.OffsetSize; ++Byte)
    {
        Last = (Last << 8) | Data.GetUInt8(OutIndex.ItemsAt + 1 - OutIndex.OffsetSize + Byte);
    }

    OutIndex.End = OutIndex.ItemsAt + Last;
    return Last > 0 && OutIndex.End <= Data.GetSize();
}

bool FCFFOutlines::LoadFont(const FFontSpan& Dictionary, const FFontSpan& TopDictionary, int32 UnitsPerEm, FFont& OutFont) const
{
    // A font dictionary's matrix goes to the top one's space, and the top one's to the em. Without any, charstrings are in font units
    double     Outer[NUM_MATRIX_NUMBERS] = {};
    double     Inner[NUM_MATRIX_NUMBERS] = {};
    const bool bOuter = FindNumbers(TopDictionary, OPERATOR_FONT_MATRIX, Outer, NUM_MATRIX_NUMBERS) == NUM_MATRIX_NUMBERS;
    const bool bInner = Dictionary.GetData() != TopDictionary.GetData() && FindNumbers(Dictionary, OPERATOR_FONT_MATRIX, Inner, NUM_MATRIX_NUMBERS) == NUM_MATRIX_NUMBERS;
    if (bOuter || bInner)
    {
        double* const Matrix = OutFont.Matrix;
        if (bOuter && bInner)
        {
            Matrix[0] = Inner[0] * Outer[0] + Inner[1] * Outer[2];
            Matrix[1] = Inner[0] * Outer[1] + Inner[1] * Outer[3];
            Matrix[2] = Inner[2] * Outer[0] + Inner[3] * Outer[2];
            Matrix[3] = Inner[2] * Outer[1] + Inner[3] * Outer[3];
            Matrix[4] = Inner[4] * Outer[0] + Inner[5] * Outer[2] + Outer[4];
            Matrix[5] = Inner[4] * Outer[1] + Inner[5] * Outer[3] + Outer[5];
        }
        else
        {
            Memory::Memcpy(Matrix, bOuter ? Outer : Inner, sizeof(Outer));
        }

        for (int32 Index = 0; Index < NUM_MATRIX_NUMBERS; ++Index)
        {
            Matrix[Index]       *= UnitsPerEm;
            OutFont.bTransformed = OutFont.bTransformed || std::abs(Matrix[Index] - (Index == 0 || Index == 3 ? 1.0 : 0.0)) > 1.0e-6;
        }
    }

    double Private[2] = {};
    if (FindNumbers(Dictionary, OPERATOR_PRIVATE, Private, 2) != 2)
    {
        return true;
    }

    const uint64    PrivateAt         = ToOffset(Private[1]);
    const FFontSpan PrivateDictionary = Table.GetPart(PrivateAt, ToOffset(Private[0]));
    const uint64    SubroutinesAt     = FindOffset(PrivateDictionary, OPERATOR_SUBROUTINES);
    OutFont.VariationDataIndex        = static_cast<int32>(FindOffset(PrivateDictionary, OPERATOR_VARIATION_INDEX));
    return SubroutinesAt == 0 || ReadIndex(Table, PrivateAt + SubroutinesAt, bVersion2, OutFont.Subroutines);
}

bool FCFFOutlines::Load(const FFontSpan& InTable, bool bInVersion2, int32 UnitsPerEm, FString& OutError)
{
    Table     = InTable;
    bVersion2 = bInVersion2;
    if (Table.GetUInt8(0) != (bVersion2 ? 2u : 1u))
    {
        OutError = FString::Printf(TEXT("its %s table's version is %u"), bVersion2 ? TEXT("CFF2") : TEXT("CFF"), uint32(Table.GetUInt8(0)));
        return false;
    }

    const uint32 HeaderSize = Table.GetUInt8(2);
    FFontSpan    Top;
    uint64       GlobalsAt = 0;
    if (bVersion2)
    {
        const uint32 TopSize = Table.GetUInt16(3);
        Top       = Table.GetPart(HeaderSize, TopSize);
        GlobalsAt = uint64(HeaderSize) + TopSize;
    }
    else
    {
        FIndex Names;
        FIndex Dictionaries;
        FIndex Strings;
        if (!ReadIndex(Table, HeaderSize, false, Names) || !ReadIndex(Table, Names.End, false, Dictionaries) || Dictionaries.Count == 0 || !ReadIndex(Table, Dictionaries.End, false, Strings))
        {
            OutError = FString(TEXT("its CFF table's dictionaries are damaged"));
            return false;
        }

        Top       = Dictionaries.GetItem(0);
        GlobalsAt = Strings.End;
    }

    double Type = 2.0;
    if (!bVersion2 && FindNumbers(Top, OPERATOR_CHAR_STRING_TYPE, &Type, 1) > 0 && Type != 2.0)
    {
        OutError = FString::Printf(TEXT("its charstrings are of type %d, where OpenType has type 2"), static_cast<int32>(Type));
        return false;
    }

    const uint64 CharStringsAt = FindOffset(Top, OPERATOR_CHAR_STRINGS);
    if (!ReadIndex(Table, GlobalsAt, bVersion2, GlobalSubroutines) || CharStringsAt == 0 || !ReadIndex(Table, CharStringsAt, bVersion2, CharStrings) || CharStrings.Count == 0)
    {
        OutError = FString(TEXT("its CFF table's charstrings or subroutines are damaged"));
        return false;
    }

    // The character set tells which glyph has a name, which only a glyph made of two others by their standard codes needs
    const uint64 CharacterSetAt = FindOffset(Top, OPERATOR_CHARACTER_SET);
    bPredefinedSet = CharacterSetAt < NUM_PREDEFINED_SETS;
    CharacterSet   = Table.GetPart(CharacterSetAt);

    if (bVersion2)
    {
        // The store follows its size
        const uint64 VariationsAt = FindOffset(Top, OPERATOR_VARIATION_STORE);
        VariationStore = VariationsAt != 0 ? Table.GetPart(VariationsAt + 2) : FFontSpan();
    }

    const uint64 FontArrayAt = FindOffset(Top, OPERATOR_FONT_ARRAY);
    if (FontArrayAt == 0)
    {
        Fonts.Resize(1);
        if (!LoadFont(Top, Top, UnitsPerEm, Fonts[0]))
        {
            OutError = FString(TEXT("its CFF table's subroutines are damaged"));
            return false;
        }

        return true;
    }

    FIndex FontArray;
    if (!ReadIndex(Table, FontArrayAt, bVersion2, FontArray) || FontArray.Count == 0)
    {
        OutError = FString(TEXT("its CFF table's font dictionaries are damaged"));
        return false;
    }

    Fonts.Resize(static_cast<int32>(FontArray.Count));
    for (int32 Index = 0; Index < Fonts.Size(); ++Index)
    {
        if (!LoadFont(FontArray.GetItem(static_cast<uint32>(Index)), Top, UnitsPerEm, Fonts[Index]))
        {
            OutError = FString::Printf(TEXT("the subroutines of its CFF table's font dictionary %d are damaged"), Index);
            return false;
        }
    }

    const uint64 SelectionAt = FindOffset(Top, OPERATOR_FONT_SELECTION);
    FontSelection = SelectionAt != 0 ? Table.GetPart(SelectionAt) : FFontSpan();
    return true;
}

int32 FCFFOutlines::FindFont(int32 Glyph) const
{
    if (Fonts.Size() == 1 || FontSelection.GetSize() == 0)
    {
        return 0;
    }

    const uint32 Format = FontSelection.GetUInt8(0);
    if (Format == 0)
    {
        return FontSelection.GetUInt8(1 + uint64(Glyph));
    }

    if (Format != 3 && Format != 4)
    {
        return -1;
    }

    // Ranges of glyphs, each up to the next one's first: 16-bit glyphs and 8-bit fonts, or 32 and 16
    const bool   bLong    = Format == 4;
    const uint64 RangesAt = bLong ? 5 : 3;
    const uint64 Stride   = bLong ? 6 : 3;
    uint32       Low      = 0;
    uint32       High     = bLong ? FontSelection.GetUInt32(1) : FontSelection.GetUInt16(1);
    while (Low + 1 < High)
    {
        const uint32 Middle = Low + (High - Low) / 2;
        const uint64 Range  = RangesAt + Middle * Stride;
        if ((bLong ? FontSelection.GetUInt32(Range) : FontSelection.GetUInt16(Range)) <= static_cast<uint32>(Glyph))
        {
            Low = Middle;
        }
        else
        {
            High = Middle;
        }
    }

    const uint64 Range = RangesAt + Low * Stride;
    return bLong ? FontSelection.GetUInt16(Range + 4) : FontSelection.GetUInt8(Range + 2);
}

int32 FCFFOutlines::FindStandardGlyph(int32 Code) const
{
    uint32 Name = 0;
    for (const FStandardCodes& Codes : STANDARD_ENCODING)
    {
        if (Code >= Codes.First && Code <= Codes.Last)
        {
            Name = static_cast<uint32>(Codes.FirstName + Code - Codes.First);
        }
    }

    // The first predefined set has every standard name in order, and the others are of fonts without accented letters
    const uint32 NumGlyphs = CharStrings.Count;
    if (Name == 0 || bPredefinedSet)
    {
        return Name < NumGlyphs ? static_cast<int32>(Name) : -1;
    }

    const uint32 Format = CharacterSet.GetUInt8(0);
    if (Format == 0)
    {
        for (uint32 Glyph = 1; Glyph < NumGlyphs; ++Glyph)
        {
            if (CharacterSet.GetUInt16(1 + uint64(Glyph - 1) * 2) == Name)
            {
                return static_cast<int32>(Glyph);
            }
        }

        return -1;
    }

    // Ranges of names, how many follow the first being a byte, or two in format 2
    const uint64 Stride = Format == 2 ? 4 : 3;
    uint64       Offset = 1;
    for (uint32 Glyph = 1; Glyph < NumGlyphs && Offset < CharacterSet.GetSize(); Offset += Stride)
    {
        const uint32 First = CharacterSet.GetUInt16(Offset);
        const uint32 Count = (Format == 2 ? CharacterSet.GetUInt16(Offset + 2) : CharacterSet.GetUInt8(Offset + 2)) + 1u;
        if (Name >= First && Name - First < Count && Glyph + (Name - First) < NumGlyphs)
        {
            return static_cast<int32>(Glyph + (Name - First));
        }

        Glyph += Count;
    }

    return -1;
}

uint32 FCFFOutlines::GetNumRegions(int32 VariationDataIndex) const
{
    // The data's offset, then in it how many items it has, how many of their deltas take 16 bits, and how many regions
    if (VariationDataIndex < 0 || VariationDataIndex >= VariationStore.GetUInt16(6))
    {
        return 0;
    }

    return VariationStore.GetPart(VariationStore.GetUInt32(8 + uint64(VariationDataIndex) * 4)).GetUInt16(4);
}

// Runs a glyph's charstring and the subroutines it calls. The numbers it reads stay on a stack until an operator takes them
class FCFFOutlines::FInterpreter
{
public:
    FInterpreter(const FCFFOutlines& InOutlines, FFontOutline& InOutline)
        : Outlines(InOutlines)
        , Outline(InOutline)
    {
    }

    bool RunGlyph(int32 Glyph)
    {
        const int32 FontIndex = Outlines.FindFont(Glyph);
        if (FontIndex < 0 || FontIndex >= Outlines.Fonts.Size())
        {
            return false;
        }

        Font       = &Outlines.Fonts[FontIndex];
        NumRegions = Outlines.bVersion2 ? Outlines.GetNumRegions(Font->VariationDataIndex) : 0;
        NumStack   = 0;
        NumStems   = 0;
        bEnded     = false;

        const bool bRan = Run(Outlines.CharStrings.GetItem(static_cast<uint32>(Glyph)), 0);
        CloseContour();
        return bRan;
    }

private:
    NODISCARD FVector2 ToFontUnits(double PointX, double PointY) const
    {
        if (!Font->bTransformed)
        {
            return FVector2(static_cast<float>(PointX), static_cast<float>(PointY));
        }

        const double* const Matrix = Font->Matrix;
        return FVector2(static_cast<float>(PointX * Matrix[0] + PointY * Matrix[2] + Matrix[4]), static_cast<float>(PointX * Matrix[1] + PointY * Matrix[3] + Matrix[5]));
    }

    void MoveTo(double DeltaX, double DeltaY)
    {
        CloseContour();
        X += DeltaX;
        Y += DeltaY;
    }

    void OpenContour()
    {
        if (!bContourOpen)
        {
            FFontContour& Contour = Outline.Contours.AddDefault();
            Contour.Start         = ToFontUnits(X, Y);
            Contour.FirstSegment  = Outline.Segments.Size();
            StartX                = X;
            StartY                = Y;
            bContourOpen          = true;
        }
    }

    // The next contour's start is from where this one's last line or curve ended, not from where closing it goes
    void CloseContour()
    {
        if (bContourOpen)
        {
            if (X != StartX || Y != StartY)
            {
                AddLine(StartX, StartY);
            }

            FFontContour& Contour = Outline.Contours.Last();
            Contour.NumSegments   = Outline.Segments.Size() - Contour.FirstSegment;
            bContourOpen          = false;
        }
    }

    void AddLine(double EndX, double EndY)
    {
        FFontSegment& Segment = Outline.Segments.AddDefault();
        Segment.Type = EFontSegment::Line;
        Segment.End  = ToFontUnits(EndX, EndY);
    }

    void LineTo(double DeltaX, double DeltaY)
    {
        OpenContour();
        X += DeltaX;
        Y += DeltaY;
        AddLine(X, Y);
    }

    void CurveTo(double DeltaX0, double DeltaY0, double DeltaX1, double DeltaY1, double DeltaX2, double DeltaY2)
    {
        OpenContour();

        const double X0 = X + DeltaX0;
        const double Y0 = Y + DeltaY0;
        const double X1 = X0 + DeltaX1;
        const double Y1 = Y0 + DeltaY1;
        X = X1 + DeltaX2;
        Y = Y1 + DeltaY2;

        FFontSegment& Segment = Outline.Segments.AddDefault();
        Segment.Type     = EFontSegment::Cubic;
        Segment.Control0 = ToFontUnits(X0, Y0);
        Segment.Control1 = ToFontUnits(X1, Y1);
        Segment.End      = ToFontUnits(X, Y);
    }

    bool Push(double Value)
    {
        if (NumStack == MAX_STACK || std::abs(Value) > MAX_NUMBER)
        {
            return false;
        }

        Stack[NumStack++] = Value;
        return true;
    }

    // Curves that start one way and end the other by turns, the last one ending off it where a number is left for that
    void RunAlternatingCurves(bool bHorizontal)
    {
        for (int32 Index = 0; Index + 4 <= NumStack; Index += 4, bHorizontal = !bHorizontal)
        {
            const double Off = NumStack - Index == 5 ? Stack[Index + 4] : 0.0;
            if (bHorizontal)
            {
                CurveTo(Stack[Index], 0.0, Stack[Index + 1], Stack[Index + 2], Off, Stack[Index + 3]);
            }
            else
            {
                CurveTo(0.0, Stack[Index], Stack[Index + 1], Stack[Index + 2], Stack[Index + 3], Off);
            }
        }
    }

    // The two-byte operators that compute rather than draw. False for one with too few numbers, or that there isn't
    bool RunArithmetic(uint32 Operator)
    {
        const auto GetNumTaken = [Operator]()
        {
            switch (Operator)
            {
                case 23:                                                                         return 0;
                case 5:  case 9:  case 14: case 18: case 21: case 26: case 27:                   return 1;
                case 3:  case 4:  case 10: case 11: case 12: case 15: case 20: case 24: case 28:
                case 29: case 30:                                                                return 2;
                case 22:                                                                         return 4;
            }

            return MAX_STACK + 1;
        };

        const int32 NumTaken = GetNumTaken();
        if (NumStack < NumTaken)
        {
            return false;
        }

        // What it takes is off the stack, and what it gives is put back
        NumStack -= NumTaken;

        const double* const Taken  = Stack + NumStack;
        const double        First  = NumTaken > 0 ? Taken[0] : 0.0;
        const double        Second = NumTaken > 1 ? Taken[1] : 0.0;
        switch (Operator)
        {
            case 3:  return Push(First != 0.0 && Second != 0.0 ? 1.0 : 0.0);
            case 4:  return Push(First != 0.0 || Second != 0.0 ? 1.0 : 0.0);
            case 5:  return Push(First == 0.0 ? 1.0 : 0.0);
            case 9:  return Push(std::abs(First));
            case 10: return Push(First + Second);
            case 11: return Push(First - Second);
            case 12: return Second != 0.0 && Push(First / Second);
            case 14: return Push(-First);
            case 15: return Push(First == Second ? 1.0 : 0.0);
            case 18: return true;
            case 24: return Push(First * Second);
            case 26: return First >= 0.0 && Push(std::sqrt(First));
            case 27: return Push(First) && Push(First);
            case 28: return Push(Second) && Push(First);

            // The first two, chosen by whether the third is at most the fourth
            case 22: return Push(Taken[2] <= Taken[3] ? First : Second);

            // Random, which a glyph drawn the same every time can't be
            case 23: return Push(0.5);

            case 20:
            case 21:
            {
                const double Place = Operator == 20 ? Second : First;
                if (Place < 0.0 || Place >= NUM_TRANSIENTS)
                {
                    return false;
                }

                double& Transient = Transients[static_cast<int32>(Place)];
                if (Operator == 21)
                {
                    return Push(Transient);
                }

                Transient = First;
                return true;
            }

            // A copy of the number so far under the top, which stays where the other was
            case 29:
            {
                const int32 Under = static_cast<int32>(Math::Clamp(Second, 0.0, double(MAX_STACK)));
                if (Under > NumStack)
                {
                    return false;
                }

                const double Value = Under == 0 ? First : Stack[NumStack - Under];
                return Push(First) && Push(Value);
            }

            // The last so many numbers turned by so many places, towards the top when that's positive
            case 30:
            {
                if (First < 0.0 || First > NumStack || std::abs(Second) > MAX_STACK)
                {
                    return false;
                }

                const int32 Count = static_cast<int32>(First);
                if (Count > 1)
                {
                    const int32 Shift = ((static_cast<int32>(Second) % Count) + Count) % Count;
                    double      Turned[MAX_STACK];
                    for (int32 Index = 0; Index < Count; ++Index)
                    {
                        Turned[(Index + Shift) % Count] = Stack[NumStack - Count + Index];
                    }

                    Memory::Memcpy(Stack + NumStack - Count, Turned, static_cast<uint64>(Count) * sizeof(double));
                }

                return true;
            }
        }

        return false;
    }

    // Two curves that a small size may flatten to a line, in the four ways to write them. False for one with too few numbers
    bool RunFlex(uint32 Operator)
    {
        const double* const S = Stack;
        if (Operator == 34 && NumStack >= 7)
        {
            CurveTo(S[0], 0.0, S[1], S[2], S[3], 0.0);
            CurveTo(S[4], 0.0, S[5], -S[2], S[6], 0.0);
            return true;
        }

        if (Operator == 35 && NumStack >= 12)
        {
            CurveTo(S[0], S[1], S[2], S[3], S[4], S[5]);
            CurveTo(S[6], S[7], S[8], S[9], S[10], S[11]);
            return true;
        }

        if (Operator == 36 && NumStack >= 9)
        {
            CurveTo(S[0], S[1], S[2], S[3], S[4], 0.0);
            CurveTo(S[5], 0.0, S[6], S[7], S[8], -(S[1] + S[3] + S[7]));
            return true;
        }

        if (Operator == 37 && NumStack >= 11)
        {
            // The last number is along the way the curves go the farthest, and the other way they end where they started
            const double SumX        = S[0] + S[2] + S[4] + S[6] + S[8];
            const double SumY        = S[1] + S[3] + S[5] + S[7] + S[9];
            const bool   bHorizontal = std::abs(SumX) > std::abs(SumY);
            CurveTo(S[0], S[1], S[2], S[3], S[4], S[5]);
            CurveTo(S[6], S[7], S[8], S[9], bHorizontal ? S[10] : -SumX, bHorizontal ? -SumY : S[10]);
            return true;
        }

        return false;
    }

    bool Call(const FIndex& Subroutines, int32 Depth)
    {
        if (NumStack < 1 || Depth >= MAX_CALL_DEPTH)
        {
            return false;
        }

        // Numbered from the middle, so that most take a byte
        const int32 Bias   = Subroutines.Count < 1240 ? 107 : Subroutines.Count < 33900 ? 1131 : 32768;
        const int32 Number = static_cast<int32>(Stack[--NumStack]) + Bias;
        return Number >= 0 && static_cast<uint32>(Number) < Subroutines.Count && Run(Subroutines.GetItem(static_cast<uint32>(Number)), Depth + 1);
    }

    // Numbers that vary, then for each its deltas in every region, which the default instance leaves out
    bool Blend()
    {
        const double Count = NumStack >= 1 ? Stack[NumStack - 1] : -1.0;
        const double Taken = Count * (NumRegions + 1.0) + 1.0;
        if (Count < 0.0 || Taken > NumStack)
        {
            return false;
        }

        NumStack -= static_cast<int32>(Taken) - static_cast<int32>(Count);
        return true;
    }

    // Ends a glyph, which may be another with an accent over it, both by their standard codes
    bool EndGlyph()
    {
        bEnded = true;
        if (NumStack < 4 || Outlines.bVersion2 || bComposing)
        {
            return true;
        }

        const double AccentX = Stack[NumStack - 4];
        const double AccentY = Stack[NumStack - 3];
        const int32  Base    = Outlines.FindStandardGlyph(static_cast<int32>(Stack[NumStack - 2]));
        const int32  Accent  = Outlines.FindStandardGlyph(static_cast<int32>(Stack[NumStack - 1]));
        if (Base < 0 || Accent < 0)
        {
            return false;
        }

        CloseContour();
        bComposing = true;
        X          = 0.0;
        Y          = 0.0;

        const bool bBaseRan = RunGlyph(Base);
        X = AccentX;
        Y = AccentY;

        const bool bAccentRan = RunGlyph(Accent);
        bEnded = true;
        return bBaseRan && bAccentRan;
    }

    bool Run(const FFontSpan& Code, int32 Depth)
    {
        for (uint64 Offset = 0; Offset < Code.GetSize();)
        {
            const uint32 Byte = Code.GetUInt8(Offset++);
            if (Byte >= 32 || Byte == 28)
            {
                double Value = 0.0;
                if (Byte == 28)
                {
                    Value   = Code.GetInt16(Offset);
                    Offset += 2;
                }
                else if (Byte <= 246)
                {
                    Value = static_cast<int32>(Byte) - 139;
                }
                else if (Byte <= 250)
                {
                    Value = static_cast<int32>((Byte - 247) * 256 + Code.GetUInt8(Offset++)) + 108;
                }
                else if (Byte <= 254)
                {
                    Value = -static_cast<int32>((Byte - 251) * 256 + Code.GetUInt8(Offset++)) - 108;
                }
                else
                {
                    Value   = Code.GetInt32(Offset) / 65536.0;
                    Offset += 4;
                }

                if (!Push(Value))
                {
                    return false;
                }

                continue;
            }

            // An operator draws no more than its numbers, so the segments are only a little past their limit when it ends the glyph
            if (++NumOperators > MAX_OPERATORS || Outline.Segments.Size() > MAX_SEGMENTS)
            {
                return false;
            }

            bool bKeepStack = false;
            switch (Byte)
            {
                // Stems, which only hinting uses, though how many there are says how long a mask of them is
                case 1:
                case 3:
                case 18:
                case 23:
                {
                    NumStems += NumStack / 2;
                    break;
                }

                case 19:
                case 20:
                {
                    NumStems += NumStack / 2;
                    Offset   += static_cast<uint64>((NumStems + 7) / 8);
                    break;
                }

                // Moves take the last numbers, as a glyph's first operator may have its width before them
                case 21:
                {
                    if (NumStack < 2)
                    {
                        return false;
                    }

                    MoveTo(Stack[NumStack - 2], Stack[NumStack - 1]);
                    break;
                }

                case 4:
                case 22:
                {
                    if (NumStack < 1)
                    {
                        return false;
                    }

                    const double Delta = Stack[NumStack - 1];
                    MoveTo(Byte == 22 ? Delta : 0.0, Byte == 22 ? 0.0 : Delta);
                    break;
                }

                case 5:
                {
                    for (int32 Index = 0; Index + 2 <= NumStack; Index += 2)
                    {
                        LineTo(Stack[Index], Stack[Index + 1]);
                    }

                    break;
                }

                case 6:
                case 7:
                {
                    bool bHorizontal = Byte == 6;
                    for (int32 Index = 0; Index < NumStack; ++Index, bHorizontal = !bHorizontal)
                    {
                        LineTo(bHorizontal ? Stack[Index] : 0.0, bHorizontal ? 0.0 : Stack[Index]);
                    }

                    break;
                }

                // Curves, then a line in 24, and in 25 lines, then a curve
                case 8:
                case 24:
                case 25:
                {
                    int32 Index = 0;
                    for (; Byte == 25 && Index + 8 <= NumStack; Index += 2)
                    {
                        LineTo(Stack[Index], Stack[Index + 1]);
                    }

                    for (; Index + 6 <= NumStack; Index += 6)
                    {
                        CurveTo(Stack[Index], Stack[Index + 1], Stack[Index + 2], Stack[Index + 3], Stack[Index + 4], Stack[Index + 5]);
                    }

                    if (Byte == 24 && Index + 2 <= NumStack)
                    {
                        LineTo(Stack[Index], Stack[Index + 1]);
                    }

                    break;
                }

                // Curves that start and end vertically, or horizontally in 27, the first one starting off it where there's a number for that
                case 26:
                case 27:
                {
                    int32  Index = NumStack & 1;
                    double Off   = Index != 0 ? Stack[0] : 0.0;
                    for (; Index + 4 <= NumStack; Index += 4, Off = 0.0)
                    {
                        if (Byte == 26)
                        {
                            CurveTo(Off, Stack[Index], Stack[Index + 1], Stack[Index + 2], 0.0, Stack[Index + 3]);
                        }
                        else
                        {
                            CurveTo(Stack[Index], Off, Stack[Index + 1], Stack[Index + 2], Stack[Index + 3], 0.0);
                        }
                    }

                    break;
                }

                case 30:
                case 31:
                {
                    RunAlternatingCurves(Byte == 31);
                    break;
                }

                case 10:
                case 29:
                {
                    if (!Call(Byte == 10 ? Font->Subroutines : Outlines.GlobalSubroutines, Depth))
                    {
                        return false;
                    }

                    if (bEnded)
                    {
                        return true;
                    }

                    bKeepStack = true;
                    break;
                }

                case 11: return true;
                case 14: return EndGlyph();

                case 12:
                {
                    // An old hint for the dot of an i, which draws nothing
                    const uint32 Operator = Code.GetUInt8(Offset++);
                    if (Operator == 0)
                    {
                        break;
                    }

                    const bool bFlex = Operator >= 34 && Operator <= 37;
                    if (bFlex ? !RunFlex(Operator) : !RunArithmetic(Operator))
                    {
                        return false;
                    }

                    bKeepStack = !bFlex;
                    break;
                }

                // Which of the variation store's data the blends after it use
                case 15:
                {
                    if (!Outlines.bVersion2 || NumStack < 1)
                    {
                        return false;
                    }

                    NumRegions = Outlines.GetNumRegions(static_cast<int32>(Stack[NumStack - 1]));
                    break;
                }

                case 16:
                {
                    if (!Outlines.bVersion2 || !Blend())
                    {
                        return false;
                    }

                    bKeepStack = true;
                    break;
                }

                default: return false;
            }

            if (!bKeepStack)
            {
                NumStack = 0;
            }
        }

        return true;
    }

    const FCFFOutlines& Outlines;
    FFontOutline&       Outline;
    const FFont*        Font                      = nullptr;
    double              Stack[MAX_STACK]           = {};
    double              Transients[NUM_TRANSIENTS] = {};
    double              X                         = 0.0;
    double              Y                         = 0.0;
    double              StartX                    = 0.0;
    double              StartY                    = 0.0;
    uint32              NumRegions                = 0;
    int32               NumStack                  = 0;
    int32               NumStems                  = 0;
    int32               NumOperators              = 0;
    bool                bContourOpen              = false;
    bool                bComposing                = false;
    bool                bEnded                    = false;
};

bool FCFFOutlines::ReadOutline(int32 Glyph, FFontOutline& OutOutline) const
{
    if (Glyph < 0 || static_cast<uint32>(Glyph) >= CharStrings.Count)
    {
        return false;
    }

    FInterpreter Interpreter(*this, OutOutline);
    return Interpreter.RunGlyph(Glyph);
}
