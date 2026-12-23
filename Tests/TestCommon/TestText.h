#pragma once
#include <Core/Containers/String.h>
#include <Core/Containers/StringConversion.h>

// Text spelled in UTF-8, as the build's own characters
struct TestText
{
    static FORCEINLINE FString FromUTF8(const ANSICHAR* Text)
    {
        return StringCast<CHAR_T>(Text).ToString();
    }

    static FORCEINLINE FString FromUTF8(const char8_t* Text)
    {
        return FromUTF8(reinterpret_cast<const ANSICHAR*>(Text));
    }
};
