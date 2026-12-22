#pragma once
#include "Core/Core.h"
#include "Core/Containers/String.h"
#include "Core/Templates/Utility/EnumOperators.h"
#include "Core/Templates/Utility/UnderlyingTypeValue.h"

enum class EXmlParseFlags : uint8
{
    None = 0,

    // Read what pugixml reads as it reads it, for formats whose own readers use it: an & that starts no reference XML defines kept as
    // written, < in attribute values, an attribute given twice kept twice, and -- in comments and ]]> in character data passed over
    AsPugiXML = FLAG(1),
};

ENUM_CLASS_OPERATORS(EXmlParseFlags);

struct FXmlError
{
    FXmlError()
        : Line(0)
        , Column(0)
        , Offset(0)
        , Message()
    {
    }

    // Formats as "line 3, column 12: an attribute is given twice"
    NODISCARD CORE_API FString ToString() const;

    int32   Line;
    int32   Column; // In bytes, from 1
    int32   Offset;
    FString Message;
};

// Elements nested deeper than this are refused, as whoever walks the document may do so by calling itself
#ifndef XML_DEFAULT_MAX_DEPTH
    #define XML_DEFAULT_MAX_DEPTH (256)
#endif
