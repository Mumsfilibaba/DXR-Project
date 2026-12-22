#include "Core/Xml/XmlDocument.h"

FString FXmlError::ToString() const
{
    if (Line <= 0)
    {
        return Message;
    }

    return FString::Printf(TEXT("line %d, column %d: %s"), Line, Column, *Message);
}

FXmlDocument::FXmlDocument()                          = default;
FXmlDocument::~FXmlDocument()                         = default;
FXmlDocument::FXmlDocument(const FXmlDocument& Other) = default;
FXmlDocument::FXmlDocument(FXmlDocument&& Other)      = default;

FXmlDocument& FXmlDocument::operator=(const FXmlDocument& Other) = default;
FXmlDocument& FXmlDocument::operator=(FXmlDocument&& Other)      = default;

const FString* FXmlDocument::FindAttribute(int32 Element, const CHAR_T* Name) const
{
    for (const FXmlAttribute& Attribute : Elements[Element].Attributes)
    {
        if (Attribute.Name == Name)
        {
            return &Attribute.Value;
        }
    }

    return nullptr;
}
