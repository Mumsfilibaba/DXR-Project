#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"
#include "SourceFormats/FontTables.h"

struct FFontOutline;

// The outlines of a CFF or CFF2 table: a charstring for each glyph, a program that draws its lines and cubic curves
class FCFFOutlines
{
public:

    /** @brief Read the table's dictionaries and where its charstrings and subroutines are. A CFF2 table's glyphs are those of its default instance */
    bool Load(const FFontSpan& InTable, bool bInVersion2, int32 UnitsPerEm, FString& OutError);

    /** @brief Run a glyph's charstring. False when it's damaged, with what it drew until there */
    bool ReadOutline(int32 Glyph, FFontOutline& OutOutline) const;

    NODISCARD FORCEINLINE int32 GetNumGlyphs() const { return static_cast<int32>(CharStrings.Count); }

private:

    // Items one after another, with the offsets of each and of the last one's end, counted from the byte before the first
    struct FIndex
    {
        NODISCARD FFontSpan GetItem(uint32 Item) const;

        FFontSpan Data;
        uint64    OffsetsAt  = 0;
        uint64    ItemsAt    = 0;
        uint64    End        = 0;
        uint32    Count      = 0;
        uint32    OffsetSize = 0;
    };

    // What a font dictionary has for its glyphs. A font has one for all of them, but a CID-keyed one or CFF2 may have several
    struct FFont
    {
        FIndex Subroutines;
        double Matrix[6]          = { 1.0, 0.0, 0.0, 1.0, 0.0, 0.0 };
        int32  VariationDataIndex = 0;
        bool   bTransformed       = false;
    };

    struct FInterpreter;

    static bool ReadIndex(const FFontSpan& Data, uint64 Offset, bool bLongCount, FIndex& OutIndex);

    bool LoadFont(const FFontSpan& Dictionary, const FFontSpan& TopDictionary, int32 UnitsPerEm, FFont& OutFont) const;

    NODISCARD int32  FindFont(int32 Glyph) const;
    NODISCARD int32  FindStandardGlyph(int32 Code) const;
    NODISCARD uint32 GetNumRegions(int32 VariationDataIndex) const;

    FFontSpan     Table;
    FFontSpan     CharacterSet;
    FFontSpan     FontSelection;
    FFontSpan     VariationStore;
    FIndex        CharStrings;
    FIndex        GlobalSubroutines;
    TArray<FFont> Fonts;
    bool          bVersion2      = false;
    bool          bPredefinedSet = true;
};
