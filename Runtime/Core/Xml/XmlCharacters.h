#pragma once
#include "Core/Containers/String.h"

// Which characters XML 1.0 has where, names as its fifth edition has them
struct FXmlCharacters
{
    /** @return Returns true for a character allowed in a document */
    NODISCARD static bool IsAllowed(uint32 CodePoint);

    /**
     * @brief Read the character text starts with
     * @return Returns false if it isn't one or isn't one XML allows
     */
    NODISCARD static bool ReadCharacter(const CHAR_T* Text, int32 Length, uint32& OutCodePoint, int32& OutNumUnits);

    /** @return Returns true for text an element, an attribute or a processing instruction can be named */
    NODISCARD static bool IsName(const FString& Text);

    NODISCARD static bool IsNameStartPastAscii(uint32 CodePoint);
    NODISCARD static bool IsNameCharacterPastAscii(uint32 CodePoint);

    NODISCARD static FORCEINLINE bool IsDigit(uint32 CodePoint)
    {
        return (CodePoint >= '0') && (CodePoint <= '9');
    }

    NODISCARD static FORCEINLINE bool IsLetter(uint32 CodePoint)
    {
        return ((CodePoint >= 'a') && (CodePoint <= 'z')) || ((CodePoint >= 'A') && (CodePoint <= 'Z'));
    }

    NODISCARD static FORCEINLINE bool IsNameStart(uint32 CodePoint)
    {
        return (CodePoint < 0x80) ? (IsLetter(CodePoint) || (CodePoint == '_') || (CodePoint == ':')) : IsNameStartPastAscii(CodePoint);
    }

    NODISCARD static FORCEINLINE bool IsNameCharacter(uint32 CodePoint)
    {
        return IsNameStart(CodePoint) || ((CodePoint < 0x80) ? (IsDigit(CodePoint) || (CodePoint == '-') || (CodePoint == '.')) : IsNameCharacterPastAscii(CodePoint));
    }
};
