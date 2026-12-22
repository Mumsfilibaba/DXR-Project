#pragma once
#include "Core/Xml/XmlTypes.h"
#include "Core/Xml/XmlDocument.h"
#include "Core/Xml/XmlReader.h"

struct CORE_API Xml
{
    // Parses a document's bytes, as what they're encoded in is part of the document
    static bool Parse(const uint8* Data, uint64 Size, FXmlDocument& OutDocument, FXmlError* OutError = nullptr, EXmlParseFlags Flags = EXmlParseFlags::None);
    static bool LoadFromFile(const FString& Filename, FXmlDocument& OutDocument, FXmlError* OutError = nullptr, EXmlParseFlags Flags = EXmlParseFlags::None);
};
