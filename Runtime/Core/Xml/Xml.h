#pragma once
#include "Core/Xml/XmlTypes.h"
#include "Core/Xml/XmlDocument.h"
#include "Core/Xml/XmlReader.h"
#include "Core/Xml/XmlWriter.h"

struct CORE_API Xml
{
    // Parses a document's bytes, as what they're encoded in is part of the document
    static bool Parse(const uint8* Data, uint64 Size, FXmlDocument& OutDocument, FXmlError* OutError = nullptr, EXmlParseFlags Flags = EXmlParseFlags::None);
    static bool LoadFromFile(const FString& Filename, FXmlDocument& OutDocument, FXmlError* OutError = nullptr, EXmlParseFlags Flags = EXmlParseFlags::None);

    // Writes the document as text that reads back as the same one. Returns false for one XML can't hold
    static bool ToString(const FXmlDocument& Document, FString& OutText, FString* OutError = nullptr, EXmlWriteFlags Flags = EXmlWriteFlags::Pretty);

    // Writes beside the file and puts it in place whole, so nobody reads half of one and a failed save leaves the last one there
    static bool SaveToFile(const FString& Filename, const FXmlDocument& Document, FString* OutError = nullptr, EXmlWriteFlags Flags = EXmlWriteFlags::Pretty);
};
