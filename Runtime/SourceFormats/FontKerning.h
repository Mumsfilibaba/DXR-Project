#pragma once
#include "Core/Containers/Array.h"
#include "SourceFormats/FontTables.h"

// A font's kerning of pairs, from its GPOS table's kern feature and its kern table, OpenType's or Apple's
class FFontKerning
{
public:
    void LoadPositioning(const FFontSpan& Table);
    void LoadKernTable(const FFontSpan& Table);

    /** @return Returns a pair's correction from the lookups the script's kern feature has, or from the kern table for a script without one */
    NODISCARD int32 Find(int32 LeftGlyph, int32 RightGlyph, uint32 Script) const;

private:

    // A script's lookups, by where they are in the lookup list, in the order they apply
    struct FScriptLookups
    {
        uint32         Script = 0;
        TArray<uint16> Lookups;
    };

    // A kern table's subtable, its bytes from its header on
    struct FPairTable
    {
        FFontSpan Data;
        uint32    HeaderSize = 0;
        uint8     Format     = 0;
        bool      bOverride  = false;
        bool      bSorted    = true;
    };

    NODISCARD const FScriptLookups* FindLookups(uint32 Script) const;

    FFontSpan              LookupList;
    TArray<FScriptLookups> Scripts;
    TArray<FPairTable>     PairTables;
};
