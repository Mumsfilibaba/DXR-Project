#pragma once
#include "Core/Containers/String.h"

// What an embedded ICC profile says about itself, enough to tell an importer what the colours were meant as
struct FICCProfile
{
    /** @brief The profile's version, such as 2 or 4 */
    uint8 MajorVersion = 0;

    /** @brief The data colour space's signature, such as 'RGB ', 'GRAY' or 'CMYK', as four characters, big-endian */
    uint32 ColorSpace = 0;

    /** @brief The profile description tag, from a version 2 textDescriptionType or a version 4 multiLocalizedUnicodeType; empty without one */
    FString Description;
};

struct SOURCEFORMATS_API ICC
{
    /**
     * @brief Read an ICC profile's header and description, after the ICC.1 specification (versions 2 and 4)
     * @return Returns false with the reason in OutError when the bytes aren't an ICC profile
     */
    static bool Read(const uint8* Data, uint64 Size, FICCProfile& OutProfile, FString& OutError);

    /** @return Returns true for an RGB profile describing itself as sRGB, such as "sRGB IEC61966-2.1" or "sRGB built-in" */
    NODISCARD static bool IsSRGB(const FICCProfile& Profile);
};
