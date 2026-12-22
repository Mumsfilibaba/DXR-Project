#include "Core/Xml/XmlDocument.h"
#include "Core/Templates/CString.h"

FString FXmlError::ToString() const
{
    if (Line <= 0)
    {
        return Message;
    }

    return FString::Printf(TEXT("line %d, column %d: %s"), Line, Column, *Message);
}

FStringView FXmlDocument::GetLocalName(const FString& Name)
{
    const int32 Colon = Name.IsEmpty() ? FString::InvalidIndex : Name.FindChar(':');
    const int32 First = (Colon == FString::InvalidIndex) ? 0 : (Colon + 1);
    return FStringView(Name.Data() + First, Name.Length() - First);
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

const FString* FXmlDocument::FindAttribute(int32 Element, const CHAR_T* NamespaceName, const CHAR_T* LocalName) const
{
    for (const FXmlAttribute& Attribute : Elements[Element].Attributes)
    {
        if (IsNamed(Attribute.Name, Attribute.Namespace, NamespaceName, LocalName))
        {
            return &Attribute.Value;
        }
    }

    return nullptr;
}

bool FXmlDocument::IsElement(int32 Element, const CHAR_T* NamespaceName, const CHAR_T* LocalName) const
{
    return IsNamed(Elements[Element].Name, Elements[Element].Namespace, NamespaceName, LocalName);
}

bool FXmlDocument::IsNamed(const FString& Name, int32 Namespace, const CHAR_T* NamespaceName, const CHAR_T* LocalName) const
{
    const bool bIsInNamespace = (Namespace >= 0) ? (Namespaces[Namespace] == NamespaceName) : (NamespaceName[0] == 0);
    return bIsInNamespace && GetLocalName(Name).Equals(LocalName, CString::Strlen(LocalName));
}
