#include "Core/Xml/XmlDocument.h"
#include "Core/Math/Math.h"
#include "Core/Templates/CString.h"

static constexpr const CHAR_T* GNamespaceAttribute = TEXT("xmlns");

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

FXmlDocument::FXmlDocument()
    : Elements()
    , Nodes()
    , Namespaces()
    , bKeepsNodes(true)
    , bResolvesNamespaces(true)
    , bIsStandalone(false)
{
}

FXmlDocument::~FXmlDocument()                         = default;
FXmlDocument::FXmlDocument(const FXmlDocument& Other) = default;
FXmlDocument::FXmlDocument(FXmlDocument&& Other)      = default;

FXmlDocument& FXmlDocument::operator=(const FXmlDocument& Other) = default;
FXmlDocument& FXmlDocument::operator=(FXmlDocument&& Other)      = default;

int32 FXmlDocument::CreateRoot(const FString& Name)
{
    CHECK(Elements.IsEmpty());

    Elements.Emplace().Name = Name;
    if (bKeepsNodes)
    {
        InsertNode(Nodes, 0, -1);
    }

    return 0;
}

int32 FXmlDocument::AddElement(int32 Parent, const FString& Name, int32 Before)
{
    CHECK((Before < 0) || (Elements[Before].Parent == Parent));

    // Added whole, as the name may be another element's
    FXmlElement Element;
    Element.Name      = Name;
    Element.Parent    = Parent;
    Element.Namespace = FindNamespace(Parent, Name, false);

    const int32 Index = Elements.Size();
    Elements.Add(::Move(Element));

    TArray<int32>& Children = Elements[Parent].Children;
    Children.Insert((Before < 0) ? Children.Size() : Children.Find(Before), Index);
    if (bKeepsNodes)
    {
        InsertNode(Elements[Parent].Nodes, Index, Before);
    }

    return Index;
}

void FXmlDocument::RemoveElement(int32 Element)
{
    const int32 Parent = Elements[Element].Parent;
    CHECK(Parent >= 0);

    Elements[Element].Parent = -1;
    Elements[Parent].Children.Remove(Element);
    Elements[Parent].Nodes.RemoveAll([Element](const FXmlNode& Node)
    {
        return Node.Element == Element;
    });
}

void FXmlDocument::AddComment(int32 Parent, const FString& Text)
{
    if (bKeepsNodes)
    {
        FXmlNode Node;
        Node.Type = EXmlNodeType::Comment;
        Node.Text = Text;

        TArray<FXmlNode>& Siblings = (Parent >= 0) ? Elements[Parent].Nodes : Nodes;
        Siblings.Add(::Move(Node));
    }
}

void FXmlDocument::AddText(int32 Element, const FString& Text)
{
    const FString Added   = Text;
    FXmlElement&  Changed = Elements[Element];
    Changed.Text.Append(Added);
    if (!bKeepsNodes || Added.IsEmpty())
    {
        return;
    }

    // It reads back joined to the text before it
    if (Changed.Nodes.IsEmpty() || (Changed.Nodes.Last().Type != EXmlNodeType::Text))
    {
        Changed.Nodes.Emplace();
    }

    Changed.Nodes.Last().Text.Append(Added);
}

void FXmlDocument::SetText(int32 Element, const FString& Text)
{
    FXmlNode Node;
    Node.Text = Text;

    FXmlElement& Changed = Elements[Element];
    Changed.Text         = Node.Text;
    Changed.Nodes.RemoveAll([](const FXmlNode& Existing)
    {
        return (Existing.Type == EXmlNodeType::Text) || (Existing.Type == EXmlNodeType::CDATA);
    });

    if (bKeepsNodes && !Node.Text.IsEmpty())
    {
        Changed.Nodes.Insert(0, ::Move(Node));
    }
}

void FXmlDocument::SetAttribute(int32 Element, const FString& Name, const FString& Value)
{
    for (FXmlAttribute& Attribute : Elements[Element].Attributes)
    {
        if (Attribute.Name == Name)
        {
            Attribute.Value      = Value;
            Attribute.bIsDefault = false;
            UpdateNamespaces(Element, Name);
            return;
        }
    }

    FXmlAttribute Attribute;
    Attribute.Name      = Name;
    Attribute.Value     = Value;
    Attribute.Namespace = FindNamespace(Element, Name, true);
    Elements[Element].Attributes.Add(::Move(Attribute));
    UpdateNamespaces(Element, Name);
}

bool FXmlDocument::RemoveAttribute(int32 Element, const FString& Name)
{
    TArray<FXmlAttribute>& Attributes = Elements[Element].Attributes;
    for (int32 Index = 0; Index < Attributes.Size(); ++Index)
    {
        if (Attributes[Index].Name == Name)
        {
            // The name may be the attribute's own
            const FString Removed = Name;
            Attributes.RemoveAt(Index);
            UpdateNamespaces(Element, Removed);
            return true;
        }
    }

    return false;
}

int32 FXmlDocument::FindChild(int32 Parent, const CHAR_T* Name) const
{
    for (const int32 Child : Elements[Parent].Children)
    {
        if (Elements[Child].Name == Name)
        {
            return Child;
        }
    }

    return -1;
}

int32 FXmlDocument::FindChild(int32 Parent, const CHAR_T* NamespaceName, const CHAR_T* LocalName) const
{
    for (const int32 Child : Elements[Parent].Children)
    {
        if (IsElement(Child, NamespaceName, LocalName))
        {
            return Child;
        }
    }

    return -1;
}

TArray<int32> FXmlDocument::FindChildren(int32 Parent, const CHAR_T* Name) const
{
    TArray<int32> Found;
    for (const int32 Child : Elements[Parent].Children)
    {
        if (Elements[Child].Name == Name)
        {
            Found.Add(Child);
        }
    }

    return Found;
}

TArray<int32> FXmlDocument::FindChildren(int32 Parent, const CHAR_T* NamespaceName, const CHAR_T* LocalName) const
{
    TArray<int32> Found;
    for (const int32 Child : Elements[Parent].Children)
    {
        if (IsElement(Child, NamespaceName, LocalName))
        {
            Found.Add(Child);
        }
    }

    return Found;
}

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

bool FXmlDocument::HasDoctype() const
{
    for (const FXmlNode& Node : Nodes)
    {
        if (Node.Type == EXmlNodeType::Doctype)
        {
            return true;
        }
    }

    return false;
}

void FXmlDocument::InsertNode(TArray<FXmlNode>& OutNodes, int32 Element, int32 Before)
{
    FXmlNode Node;
    Node.Type    = EXmlNodeType::Element;
    Node.Element = Element;

    int32 Position = OutNodes.Size();
    for (int32 Index = 0; (Before >= 0) && (Index < OutNodes.Size()); ++Index)
    {
        if (OutNodes[Index].Element == Before)
        {
            Position = Index;
            break;
        }
    }

    OutNodes.Insert(Position, ::Move(Node));
}

int32 FXmlDocument::FindNamespace(int32 Element, const FString& Name, bool bIsAttribute)
{
    const FStringView LocalName    = GetLocalName(Name);
    const int32       PrefixLength = Math::Max(Name.Length() - LocalName.Length() - 1, 0);
    const FString     Prefix       = Name.SubString(0, PrefixLength);
    if (!bResolvesNamespaces || (bIsAttribute && Prefix.IsEmpty() && (Name != GNamespaceAttribute)))
    {
        return -1;
    }

    FString Namespace;
    if ((Prefix == GNamespaceAttribute) || (Name == GNamespaceAttribute))
    {
        Namespace = XmlnsNamespace;
    }
    else if (Prefix == TEXT("xml"))
    {
        Namespace = XmlNamespace;
    }
    else if (Namespaces.IsEmpty())
    {
        // Declaring one adds the namespace declarations are in, so none is
        return -1;
    }
    else
    {
        const FString Declaration = Prefix.IsEmpty() ? FString(GNamespaceAttribute) : (FString(GNamespaceAttribute) + TEXT(":") + Prefix);
        const FString* Declared   = nullptr;
        for (int32 Around = Element; (Around >= 0) && !Declared; Around = Elements[Around].Parent)
        {
            Declared = FindAttribute(Around, *Declaration);
        }

        if (!Declared || Declared->IsEmpty())
        {
            return -1;
        }

        Namespace = *Declared;
    }

    const int32 Existing = Namespaces.Find(Namespace);
    if (Existing != TArray<FString>::InvalidIndex)
    {
        return Existing;
    }

    Namespaces.Add(Namespace);
    return Namespaces.Size() - 1;
}

void FXmlDocument::UpdateNamespaces(int32 Element, const FString& ChangedAttribute)
{
    if (!bResolvesNamespaces || ((ChangedAttribute != GNamespaceAttribute) && !ChangedAttribute.StartsWith(TEXT("xmlns:"))))
    {
        return;
    }

    TArray<int32> Affected = { Element };
    while (!Affected.IsEmpty())
    {
        const int32  Index   = Affected.Last();
        FXmlElement& Changed = Elements[Index];
        Affected.Pop();
        Affected.Append(Changed.Children);

        Changed.Namespace = FindNamespace(Index, Changed.Name, false);
        for (FXmlAttribute& Attribute : Changed.Attributes)
        {
            Attribute.Namespace = FindNamespace(Index, Attribute.Name, true);
        }
    }
}

bool FXmlDocument::IsNamed(const FString& Name, int32 Namespace, const CHAR_T* NamespaceName, const CHAR_T* LocalName) const
{
    const bool bIsInNamespace = (Namespace >= 0) ? (Namespaces[Namespace] == NamespaceName) : (NamespaceName[0] == 0);
    return bIsInNamespace && GetLocalName(Name).Equals(LocalName, CString::Strlen(LocalName));
}
