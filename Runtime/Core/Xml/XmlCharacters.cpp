#include "Core/Xml/XmlCharacters.h"
#include "Core/Containers/StringConversion.h"

struct FCharacterRange
{
    uint32 First;
    uint32 Last;
};

// The characters past ASCII a name can start with, and the ones that can only follow
static constexpr FCharacterRange NAME_START_RANGES[] =
{
    { 0xC0, 0xD6 }, { 0xD8, 0xF6 }, { 0xF8, 0x2FF }, { 0x370, 0x37D }, { 0x37F, 0x1FFF }, { 0x200C, 0x200D }, { 0x2070, 0x218F },
    { 0x2C00, 0x2FEF }, { 0x3001, 0xD7FF }, { 0xF900, 0xFDCF }, { 0xFDF0, 0xFFFD }, { 0x10000, 0xEFFFF },
};

static constexpr FCharacterRange NAME_RANGES[] = { { 0xB7, 0xB7 }, { 0x300, 0x36F }, { 0x203F, 0x2040 } };

template<uint32 NUM_RANGES>
static bool IsInRanges(uint32 CodePoint, const FCharacterRange (&Ranges)[NUM_RANGES])
{
    for (const FCharacterRange& Range : Ranges)
    {
        if ((CodePoint >= Range.First) && (CodePoint <= Range.Last))
        {
            return true;
        }
    }

    return false;
}

bool FXmlCharacters::IsAllowed(uint32 CodePoint)
{
    return (CodePoint == 0x9) || (CodePoint == 0xA) || (CodePoint == 0xD) || ((CodePoint >= 0x20) && (CodePoint <= 0xD7FF)) ||
           ((CodePoint >= 0xE000) && (CodePoint <= 0xFFFD)) || ((CodePoint >= 0x10000) && (CodePoint <= 0x10FFFF));
}

bool FXmlCharacters::ReadCharacter(const CHAR_T* Text, int32 Length, uint32& OutCodePoint, int32& OutNumUnits)
{
    OutCodePoint = FStringConversion::DecodeCodePoint(Text, Length, OutNumUnits);
    if (OutCodePoint == FStringConversion::ReplacementCharacter)
    {
        // It's also what anything that isn't a character decodes to, so it has to be there itself
        CHAR_T      Encoded[FStringConversion::MaxCodeUnitsPerCodePoint];
        const int32 NumUnits = FStringConversion::EncodeCodePoint(OutCodePoint, Encoded);
        for (int32 Index = 0; Index < NumUnits; ++Index)
        {
            if ((Index >= Length) || (Text[Index] != Encoded[Index]))
            {
                return false;
            }
        }
    }

    return IsAllowed(OutCodePoint);
}

bool FXmlCharacters::IsName(const FString& Text)
{
    for (int32 Index = 0; Index < Text.Length();)
    {
        uint32 CodePoint = 0;
        int32  NumUnits  = 0;
        if (!ReadCharacter(Text.Data() + Index, Text.Length() - Index, CodePoint, NumUnits) || !((Index == 0) ? IsNameStart(CodePoint) : IsNameCharacter(CodePoint)))
        {
            return false;
        }

        Index += NumUnits;
    }

    return !Text.IsEmpty();
}

bool FXmlCharacters::IsNameStartPastAscii(uint32 CodePoint)
{
    return IsInRanges(CodePoint, NAME_START_RANGES);
}

bool FXmlCharacters::IsNameCharacterPastAscii(uint32 CodePoint)
{
    return IsInRanges(CodePoint, NAME_RANGES);
}
