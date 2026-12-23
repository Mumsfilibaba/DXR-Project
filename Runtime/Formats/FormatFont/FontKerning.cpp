#include "Core/Math/Math.h"
#include "FormatFont/FontKerning.h"

#include <bit>

static constexpr uint32 TAG_KERN           = MakeFontTag('k', 'e', 'r', 'n');
static constexpr uint32 TAG_DEFAULT_SCRIPT = MakeFontTag('D', 'F', 'L', 'T');
static constexpr uint32 TAG_LATIN          = MakeFontTag('l', 'a', 't', 'n');

static constexpr uint16 LOOKUP_PAIRS     = 2;
static constexpr uint16 LOOKUP_EXTENSION = 9;

// A value record has a 16-bit number for each of these bits its format sets, in this order
static constexpr uint32 VALUE_PLACEMENT = 0x0003;
static constexpr uint32 VALUE_ADVANCE_X = 0x0004;

static constexpr uint16 NOT_COVERED = 0xFFFF;

// Limits of our own, for tables whose parts share one another: the features and lookups gone through for all scripts, and the subtables for a pair
static constexpr uint32 MAX_LAYOUT_STEPS = 1 << 20;
static constexpr uint32 MAX_PAIR_STEPS   = 1 << 14;

// A kern subtable's coverage: OpenType's low bits, whose format is in the high ones, and Apple's high bits, whose format is in the low ones
static constexpr uint16 KERN_HORIZONTAL         = 0x0001;
static constexpr uint16 KERN_MINIMUM            = 0x0002;
static constexpr uint16 KERN_CROSS_STREAM       = 0x0004;
static constexpr uint16 KERN_OVERRIDE           = 0x0008;
static constexpr uint16 APPLE_KERN_VERTICAL     = 0x8000;
static constexpr uint16 APPLE_KERN_CROSS_STREAM = 0x4000;
static constexpr uint16 APPLE_KERN_VARIATION    = 0x2000;
static constexpr uint32 APPLE_KERN_VERSION      = 0x00010000;
static constexpr uint32 KERN_HEADER_SIZE        = 6;
static constexpr uint32 APPLE_KERN_HEADER_SIZE  = 8;

// A table's 16-bit count of the entries from EntriesAt on, or as many as it has room for when that's fewer
static uint32 GetCount(const FFontSpan& Table, uint64 CountAt, uint64 EntriesAt, uint32 Stride)
{
    const uint64 Room = Table.GetSize() > EntriesAt ? (Table.GetSize() - EntriesAt) / Stride : 0;
    return static_cast<uint32>(Math::Min<uint64>(Table.GetUInt16(CountAt), Room));
}

// The first of Count sorted entries whose last key, 16 bits that LastOffset bytes into it, isn't below Key, or Count without one
static uint32 FindRange(const FFontSpan& Table, uint64 Offset, uint32 Count, uint32 Stride, uint32 LastOffset, uint32 Key)
{
    uint32 First = 0;
    while (Count > 0)
    {
        const uint32 Half = Count / 2;
        if (Table.GetUInt16(Offset + uint64(First + Half) * Stride + LastOffset) < Key)
        {
            First += Half + 1;
            Count -= Half + 1;
        }
        else
        {
            Count = Half;
        }
    }

    return First;
}

// A glyph's place in a coverage table, a list of glyphs or of ranges of them
static uint16 FindCoverage(const FFontSpan& Table, uint32 Glyph)
{
    const uint16 Format = Table.GetUInt16(0);
    const uint32 Count  = Table.GetUInt16(2);
    if (Format == 1)
    {
        const uint32 Index = FindRange(Table, 4, Count, 2, 0, Glyph);
        return Index < Count && Table.GetUInt16(4 + uint64(Index) * 2) == Glyph ? static_cast<uint16>(Index) : NOT_COVERED;
    }

    if (Format == 2)
    {
        const uint32 Index = FindRange(Table, 4, Count, 6, 2, Glyph);
        const uint64 Range = 4 + uint64(Index) * 6;
        if (Index < Count && Table.GetUInt16(Range) <= Glyph)
        {
            return static_cast<uint16>(Table.GetUInt16(Range + 4) + (Glyph - Table.GetUInt16(Range)));
        }
    }

    return NOT_COVERED;
}

// A glyph's class, 0 for one a class definition doesn't name
static uint32 FindClass(const FFontSpan& Table, uint32 Glyph)
{
    const uint16 Format = Table.GetUInt16(0);
    if (Format == 1)
    {
        const uint32 First = Table.GetUInt16(2);
        const uint32 Count = Table.GetUInt16(4);
        return Glyph >= First && Glyph - First < Count ? Table.GetUInt16(6 + uint64(Glyph - First) * 2) : 0;
    }

    if (Format == 2)
    {
        const uint32 Count = Table.GetUInt16(2);
        const uint32 Index = FindRange(Table, 4, Count, 6, 2, Glyph);
        const uint64 Range = 4 + uint64(Index) * 6;
        return Index < Count && Table.GetUInt16(Range) <= Glyph ? Table.GetUInt16(Range + 4) : 0;
    }

    return 0;
}

// The advance a pair adjustment subtable adds to the pair's first glyph. False when it doesn't have the pair
static bool FindPairAdjustment(const FFontSpan& Table, uint32 Left, uint32 Right, int32& OutValue)
{
    const uint16 Coverage = FindCoverage(Table.GetPart(Table.GetUInt16(2)), Left);
    if (Coverage == NOT_COVERED)
    {
        return false;
    }

    const uint16 Format       = Table.GetUInt16(0);
    const uint32 FirstValues  = Table.GetUInt16(4);
    const uint32 SecondValues = Table.GetUInt16(6);
    const uint32 RecordSize   = static_cast<uint32>(std::popcount(FirstValues) + std::popcount(SecondValues)) * 2;
    const uint64 AdvanceAt    = static_cast<uint64>(std::popcount(FirstValues & VALUE_PLACEMENT)) * 2;
    if (Format == 1)
    {
        if (Coverage >= Table.GetUInt16(8))
        {
            return false;
        }

        const FFontSpan Pairs  = Table.GetPart(Table.GetUInt16(10 + uint64(Coverage) * 2));
        const uint32    Count  = Pairs.GetUInt16(0);
        const uint32    Stride = 2 + RecordSize;
        const uint32    Index  = FindRange(Pairs, 2, Count, Stride, 0, Right);
        const uint64    Record = 2 + uint64(Index) * Stride;
        if (Index >= Count || Pairs.GetUInt16(Record) != Right)
        {
            return false;
        }

        OutValue = (FirstValues & VALUE_ADVANCE_X) ? Pairs.GetInt16(Record + 2 + AdvanceAt) : 0;
        return true;
    }

    if (Format == 2)
    {
        // Every pair whose first glyph is covered is in one of these, which ends the lookup, even where its classes are moved by 0
        const uint32 LeftClass  = FindClass(Table.GetPart(Table.GetUInt16(8)), Left);
        const uint32 RightClass = FindClass(Table.GetPart(Table.GetUInt16(10)), Right);
        const uint32 NumLeft    = Table.GetUInt16(12);
        const uint32 NumRight   = Table.GetUInt16(14);
        if (LeftClass >= NumLeft || RightClass >= NumRight)
        {
            return false;
        }

        const uint64 Record = 16 + (uint64(LeftClass) * NumRight + RightClass) * RecordSize;
        OutValue = (FirstValues & VALUE_ADVANCE_X) ? Table.GetInt16(Record + AdvanceAt) : 0;
        return true;
    }

    return false;
}

// A pair's value in a kern subtable of pairs (format 0), which should be sorted, though some old fonts' aren't
static bool FindListedPair(const FFontSpan& Table, uint32 HeaderSize, bool bSorted, uint32 Left, uint32 Right, int32& OutValue)
{
    const uint32 Key   = (Left << 16) | Right;
    const uint64 Pairs = uint64(HeaderSize) + 8;
    uint32       First = 0;
    uint32       Count = Table.GetUInt16(HeaderSize);
    for (uint32 Index = 0; !bSorted && Index < Count; ++Index)
    {
        const uint64 Pair = Pairs + uint64(Index) * 6;
        if (Table.GetUInt32(Pair) == Key)
        {
            OutValue = Table.GetInt16(Pair + 4);
            return Pair + 6 <= Table.GetSize();
        }
    }

    while (bSorted && Count > 0)
    {
        const uint32 Half  = Count / 2;
        const uint64 Pair  = Pairs + uint64(First + Half) * 6;
        const uint32 Value = Table.GetUInt32(Pair);
        if (Value == Key)
        {
            OutValue = Table.GetInt16(Pair + 4);
            return Pair + 6 <= Table.GetSize();
        }

        if (Value < Key)
        {
            First += Half + 1;
            Count -= Half + 1;
        }
        else
        {
            Count = Half;
        }
    }

    return false;
}

// A pair's value in a kern subtable of classes (format 2), which are already the offsets of their row and column
static bool FindClassPair(const FFontSpan& Table, uint32 HeaderSize, uint32 Left, uint32 Right, int32& OutValue)
{
    const auto FindOffset = [&Table](uint32 ClassTable, uint32 Glyph)
    {
        const uint32 First = Table.GetUInt16(ClassTable);
        const uint32 Count = Table.GetUInt16(uint64(ClassTable) + 2);
        return Glyph >= First && Glyph - First < Count ? uint32(Table.GetUInt16(uint64(ClassTable) + 4 + uint64(Glyph - First) * 2)) : 0u;
    };

    const uint32 Array = Table.GetUInt16(HeaderSize + 6);
    const uint32 Value = FindOffset(Table.GetUInt16(HeaderSize + 2), Left) + FindOffset(Table.GetUInt16(HeaderSize + 4), Right);
    if (Value < Array || uint64(Value) + 2 > Table.GetSize())
    {
        return false;
    }

    OutValue = Table.GetInt16(Value);
    return OutValue != 0;
}

// A pair's value in one of Apple's subtables of byte-sized classes (format 3)
static bool FindIndexedPair(const FFontSpan& Table, uint32 HeaderSize, uint32 Left, uint32 Right, int32& OutValue)
{
    const uint32 NumGlyphs = Table.GetUInt16(HeaderSize);
    const uint32 NumValues = Table.GetUInt8(HeaderSize + 2);
    const uint32 NumLeft   = Table.GetUInt8(HeaderSize + 3);
    const uint32 NumRight  = Table.GetUInt8(HeaderSize + 4);
    if (Left >= NumGlyphs || Right >= NumGlyphs)
    {
        return false;
    }

    const uint64 Values       = uint64(HeaderSize) + 6;
    const uint64 LeftClasses  = Values + uint64(NumValues) * 2;
    const uint64 RightClasses = LeftClasses + NumGlyphs;
    const uint64 Indices      = RightClasses + NumGlyphs;
    const uint32 LeftClass    = Table.GetUInt8(LeftClasses + Left);
    const uint32 RightClass   = Table.GetUInt8(RightClasses + Right);
    if (LeftClass >= NumLeft || RightClass >= NumRight)
    {
        return false;
    }

    const uint32 Index = Table.GetUInt8(Indices + uint64(LeftClass) * NumRight + RightClass);
    if (Index >= NumValues)
    {
        return false;
    }

    OutValue = Table.GetInt16(Values + uint64(Index) * 2);
    return OutValue != 0;
}

void FFontKerning::LoadPositioning(const FFontSpan& Table)
{
    if (Table.GetUInt16(0) != 1)
    {
        return;
    }

    const FFontSpan ScriptList  = Table.GetPart(Table.GetUInt16(4));
    const FFontSpan FeatureList = Table.GetPart(Table.GetUInt16(6));
    LookupList = Table.GetPart(Table.GetUInt16(8));

    const uint32 NumScripts  = GetCount(ScriptList, 0, 2, 6);
    const uint32 NumFeatures = GetCount(FeatureList, 0, 2, 6);
    uint32       NumSteps    = 0;
    for (uint32 ScriptIndex = 0; ScriptIndex < NumScripts && NumSteps < MAX_LAYOUT_STEPS; ++ScriptIndex)
    {
        const uint64    Record = 2 + uint64(ScriptIndex) * 6;
        const FFontSpan Script = ScriptList.GetPart(ScriptList.GetUInt16(Record + 4));

        // The default language's features, or the first one's for a script that has only named ones
        const uint32 Default  = Script.GetUInt16(0);
        const uint32 Language = Default != 0 ? Default : Script.GetUInt16(2) > 0 ? Script.GetUInt16(8) : 0;
        if (Language == 0)
        {
            continue;
        }

        const FFontSpan LanguageSystem = Script.GetPart(Language);
        const uint32    NumIndices     = GetCount(LanguageSystem, 4, 6, 2);

        FScriptLookups Entry;
        Entry.Script = ScriptList.GetUInt32(Record);
        for (uint32 Index = 0; Index < NumIndices && NumSteps < MAX_LAYOUT_STEPS; ++Index)
        {
            ++NumSteps;

            const uint32 FeatureIndex = LanguageSystem.GetUInt16(6 + uint64(Index) * 2);
            const uint64 Feature      = 2 + uint64(FeatureIndex) * 6;
            if (FeatureIndex >= NumFeatures || FeatureList.GetUInt32(Feature) != TAG_KERN)
            {
                continue;
            }

            const FFontSpan FeatureTable = FeatureList.GetPart(FeatureList.GetUInt16(Feature + 4));
            const uint32    NumLookups   = GetCount(FeatureTable, 2, 4, 2);
            for (uint32 Lookup = 0; Lookup < NumLookups && NumSteps < MAX_LAYOUT_STEPS; ++Lookup)
            {
                ++NumSteps;
                Entry.Lookups.Add(FeatureTable.GetUInt16(4 + uint64(Lookup) * 2));
            }
        }

        // They apply once each, in the order the font lists them, not a feature
        Entry.Lookups.Sort();
        int32 NumKept = 0;
        for (int32 Index = 0; Index < Entry.Lookups.Size(); ++Index)
        {
            if (NumKept == 0 || Entry.Lookups[NumKept - 1] != Entry.Lookups[Index])
            {
                Entry.Lookups[NumKept++] = Entry.Lookups[Index];
            }
        }

        Entry.Lookups.Resize(NumKept);
        Scripts.Add(::Move(Entry));
    }
}

void FFontKerning::LoadKernTable(const FFontSpan& Table)
{
    const bool   bApple     = Table.GetUInt32(0) == APPLE_KERN_VERSION;
    const uint32 NumTables  = bApple ? Table.GetUInt32(4) : Table.GetUInt16(2);
    const uint32 HeaderSize = bApple ? APPLE_KERN_HEADER_SIZE : KERN_HEADER_SIZE;
    uint64       Offset     = bApple ? 8 : 4;
    if (!bApple && Table.GetUInt16(0) != 0)
    {
        return;
    }

    for (uint32 Index = 0; Index < NumTables && Offset + HeaderSize < Table.GetSize(); ++Index)
    {
        FPairTable PairTable;
        PairTable.Data       = Table.GetPart(Offset);
        PairTable.HeaderSize = HeaderSize;

        uint64 Size  = 0;
        bool   bUsed = false;
        if (bApple)
        {
            const uint16 Coverage = PairTable.Data.GetUInt16(4);
            Size             = PairTable.Data.GetUInt32(0);
            PairTable.Format = static_cast<uint8>(Coverage & 0xFF);
            bUsed            = (Coverage & (APPLE_KERN_VERTICAL | APPLE_KERN_CROSS_STREAM | APPLE_KERN_VARIATION)) == 0 && (PairTable.Format == 0 || PairTable.Format == 2 || PairTable.Format == 3);
        }
        else
        {
            const uint16 Coverage = PairTable.Data.GetUInt16(4);
            Size                = PairTable.Data.GetUInt16(2);
            PairTable.Format    = static_cast<uint8>(Coverage >> 8);
            PairTable.bOverride = (Coverage & KERN_OVERRIDE) != 0;
            bUsed               = (Coverage & (KERN_HORIZONTAL | KERN_MINIMUM | KERN_CROSS_STREAM)) == KERN_HORIZONTAL &&
                                  (PairTable.Format == 0 || PairTable.Format == 2);
        }

        // Sorted pairs count themselves, as more than 10,920 of them take more bytes than a 16-bit size can say
        if (PairTable.Format == 0)
        {
            const uint32 NumPairs = PairTable.Data.GetUInt16(HeaderSize);
            const uint64 PairsAt  = uint64(HeaderSize) + 8;
            Size = Math::Max<uint64>(Size, PairsAt + uint64(NumPairs) * 6);
            for (uint32 Pair = 1; Pair < NumPairs && PairTable.bSorted; ++Pair)
            {
                PairTable.bSorted = PairTable.Data.GetUInt32(PairsAt + uint64(Pair - 1) * 6) < PairTable.Data.GetUInt32(PairsAt + uint64(Pair) * 6);
            }
        }

        if (Size < HeaderSize)
        {
            return;
        }

        if (bUsed)
        {
            PairTable.Data = PairTable.Data.GetPart(0, Size);
            PairTables.Add(PairTable);
        }

        Offset += Size;
    }
}

const FFontKerning::FScriptLookups* FFontKerning::FindLookups(uint32 Script) const
{
    for (const uint32 Tag : { Script, TAG_DEFAULT_SCRIPT, TAG_LATIN })
    {
        for (const FScriptLookups& Candidate : Scripts)
        {
            if (Candidate.Script == Tag)
            {
                return &Candidate;
            }
        }
    }

    return Scripts.IsEmpty() ? nullptr : &Scripts[0];
}

int32 FFontKerning::Find(int32 LeftGlyph, int32 RightGlyph, uint32 Script) const
{
    const uint32 Left       = static_cast<uint32>(LeftGlyph);
    const uint32 Right      = static_cast<uint32>(RightGlyph);
    int32        Kerning    = 0;
    const uint32 NumLookups = GetCount(LookupList, 0, 2, 2);
    uint32       NumSteps   = 0;
    const FScriptLookups* ScriptLookups = FindLookups(Script);
    if (ScriptLookups && !ScriptLookups->Lookups.IsEmpty())
    {
        for (const uint16 LookupIndex : ScriptLookups->Lookups)
        {
            if (LookupIndex >= NumLookups)
            {
                continue;
            }

            const FFontSpan Lookup       = LookupList.GetPart(LookupList.GetUInt16(2 + uint64(LookupIndex) * 2));
            const uint16    Type         = Lookup.GetUInt16(0);
            const uint32    NumSubtables = GetCount(Lookup, 4, 6, 2);
            if (Type != LOOKUP_PAIRS && Type != LOOKUP_EXTENSION)
            {
                continue;
            }

            // The first subtable that has the pair is the only one of a lookup that applies to it
            for (uint32 Index = 0; Index < NumSubtables && NumSteps < MAX_PAIR_STEPS; ++Index)
            {
                ++NumSteps;

                FFontSpan Subtable = Lookup.GetPart(Lookup.GetUInt16(6 + uint64(Index) * 2));
                if (Type == LOOKUP_EXTENSION)
                {
                    if (Subtable.GetUInt16(2) != LOOKUP_PAIRS)
                    {
                        break;
                    }

                    Subtable = Subtable.GetPart(Subtable.GetUInt32(4));
                }

                int32 Value = 0;
                if (FindPairAdjustment(Subtable, Left, Right, Value))
                {
                    Kerning += Value;
                    break;
                }
            }
        }

        return Kerning;
    }

    for (const FPairTable& PairTable : PairTables)
    {
        int32      Value  = 0;
        const bool bFound = PairTable.Format == 0 ? FindListedPair(PairTable.Data, PairTable.HeaderSize, PairTable.bSorted, Left, Right, Value)
                          : PairTable.Format == 2 ? FindClassPair(PairTable.Data, PairTable.HeaderSize, Left, Right, Value)
                                                  : FindIndexedPair(PairTable.Data, PairTable.HeaderSize, Left, Right, Value);
        if (bFound)
        {
            Kerning = PairTable.bOverride ? Value : Kerning + Value;
        }
    }

    return Kerning;
}
