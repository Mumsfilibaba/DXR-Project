#include "Core/Filesystem/File.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Templates/NumericLimits.h"
#include "Core/Xml/XmlReader.h"
#include "FormatMaterialX/MaterialXInternal.h"

#include <cmath>
#include <cstdlib>
#include <string>

// The document model of MaterialX 1.39.4's MaterialXCore and the reading of its MaterialXFormat (Apache 2.0, Copyright Contributors to the
// MaterialX Project, see LICENSE-MaterialX.md): the class each category makes, how names, namespaces, inheritance and connections resolve,
// how node definitions are matched, and how xi:include libraries are read and imported

static constexpr int32 MAX_INCLUDE_DEPTH = 256;
static constexpr int32 MAX_TREE_DEPTH    = 256;

// Past this many steps a connection that refers back to itself is given up on, where MaterialX would recurse without end
static constexpr int32 MAX_CONNECTION_DEPTH = 256;

// Tokens in tokens deeper than this, and values longer than this with their tokens replaced, keep the rest of their tokens as written
static constexpr int32 MAX_TOKEN_DEPTH     = 64;
static constexpr int64 MAX_RESOLVED_LENGTH = 65536;

// The least number that rounds to infinity as a float
static constexpr double FLOAT_OVERFLOW = 3.4028235677973366e+38;

static const FString EMPTY_STRING;
static const FString DEFAULT_TYPE_STRING      = TEXT("color3");
static const FString MULTI_OUTPUT_TYPE_STRING = TEXT("multioutput");

struct FMaterialXClassInfo
{
    EMaterialXElementClass Class;
    const CHAR_T*          Category;
    const CHAR_T*          ClassName;
};

// In the order of EMaterialXElementClass
static const FMaterialXClassInfo CLASS_INFOS[] =
{
    { EMaterialXElementClass::Generic,           TEXT("generic"),           TEXT("GenericElement") },
    { EMaterialXElementClass::Document,          TEXT("materialx"),         TEXT("Document") },
    { EMaterialXElementClass::Node,              TEXT("node"),              TEXT("Node") },
    { EMaterialXElementClass::NodeGraph,         TEXT("nodegraph"),         TEXT("NodeGraph") },
    { EMaterialXElementClass::NodeDef,           TEXT("nodedef"),           TEXT("NodeDef") },
    { EMaterialXElementClass::Implementation,    TEXT("implementation"),    TEXT("Implementation") },
    { EMaterialXElementClass::Variant,           TEXT("variant"),           TEXT("Variant") },
    { EMaterialXElementClass::Input,             TEXT("input"),             TEXT("Input") },
    { EMaterialXElementClass::Output,            TEXT("output"),            TEXT("Output") },
    { EMaterialXElementClass::Token,             TEXT("token"),             TEXT("Token") },
    { EMaterialXElementClass::Member,            TEXT("member"),            TEXT("Member") },
    { EMaterialXElementClass::GeomProp,          TEXT("geomprop"),          TEXT("GeomProp") },
    { EMaterialXElementClass::Property,          TEXT("property"),          TEXT("Property") },
    { EMaterialXElementClass::PropertyAssign,    TEXT("propertyassign"),    TEXT("PropertyAssign") },
    { EMaterialXElementClass::TargetDef,         TEXT("targetdef"),         TEXT("TargetDef") },
    { EMaterialXElementClass::AttributeDef,      TEXT("attributedef"),      TEXT("AttributeDef") },
    { EMaterialXElementClass::GeomPropDef,       TEXT("geompropdef"),       TEXT("GeomPropDef") },
    { EMaterialXElementClass::Backdrop,          TEXT("backdrop"),          TEXT("Backdrop") },
    { EMaterialXElementClass::Collection,        TEXT("collection"),        TEXT("Collection") },
    { EMaterialXElementClass::Comment,           TEXT("comment"),           TEXT("CommentElement") },
    { EMaterialXElementClass::Newline,           TEXT("newline"),           TEXT("NewlineElement") },
    { EMaterialXElementClass::GeomInfo,          TEXT("geominfo"),          TEXT("GeomInfo") },
    { EMaterialXElementClass::Look,              TEXT("look"),              TEXT("Look") },
    { EMaterialXElementClass::LookGroup,         TEXT("lookgroup"),         TEXT("LookGroup") },
    { EMaterialXElementClass::MaterialAssign,    TEXT("materialassign"),    TEXT("MaterialAssign") },
    { EMaterialXElementClass::Visibility,        TEXT("visibility"),        TEXT("Visibility") },
    { EMaterialXElementClass::PropertySet,       TEXT("propertyset"),       TEXT("PropertySet") },
    { EMaterialXElementClass::PropertySetAssign, TEXT("propertysetassign"), TEXT("PropertySetAssign") },
    { EMaterialXElementClass::TypeDef,           TEXT("typedef"),           TEXT("TypeDef") },
    { EMaterialXElementClass::Unit,              TEXT("unit"),              TEXT("Unit") },
    { EMaterialXElementClass::UnitDef,           TEXT("unitdef"),           TEXT("UnitDef") },
    { EMaterialXElementClass::UnitTypeDef,       TEXT("unittypedef"),       TEXT("UnitTypeDef") },
    { EMaterialXElementClass::VariantAssign,     TEXT("variantassign"),     TEXT("VariantAssign") },
    { EMaterialXElementClass::VariantSet,        TEXT("variantset"),        TEXT("VariantSet") },
};

static_assert(sizeof(CLASS_INFOS) / sizeof(CLASS_INFOS[0]) == static_cast<uint8>(EMaterialXElementClass::VariantSet) + 1, "One entry per class, in order");

static bool IsOneOf(CHAR_T Character, const CHAR_T* Set)
{
    for (; *Set; ++Set)
    {
        if (*Set == Character)
        {
            return true;
        }
    }

    return false;
}

static bool IsDigit(CHAR_T Character)
{
    return Character >= '0' && Character <= '9';
}

static bool IsSpace(CHAR_T Character)
{
    return Character == ' ' || Character == '\t' || Character == '\n' || Character == '\v' || Character == '\f' || Character == '\r';
}

TArray<FString> FMaterialXStrings::Split(const FString& Text, const CHAR_T* Separators)
{
    TArray<FString> Parts;
    int32 Index = 0;
    while (Index < Text.Length())
    {
        while (Index < Text.Length() && IsOneOf(Text[Index], Separators))
        {
            ++Index;
        }

        const int32 Start = Index;
        while (Index < Text.Length() && !IsOneOf(Text[Index], Separators))
        {
            ++Index;
        }

        if (Index > Start)
        {
            Parts.Add(Text.SubString(Start, Index - Start));
        }
    }

    return Parts;
}

FString FMaterialXStrings::TrimSpaces(const FString& Text)
{
    int32 Start = 0;
    int32 End = Text.Length();
    while (Start < End && Text[Start] == ' ')
    {
        ++Start;
    }

    while (End > Start && Text[End - 1] == ' ')
    {
        --End;
    }

    return Text.SubString(Start, End - Start);
}

FString FMaterialXStrings::Join(const TArray<FString>& Parts, const CHAR_T* Separator)
{
    FString Result;
    for (int32 Index = 0; Index < Parts.Size(); ++Index)
    {
        if (Index > 0)
        {
            Result += Separator;
        }

        Result += Parts[Index];
    }

    return Result;
}

FString FMaterialXStrings::Replace(const FString& Text, const FString& From, const FString& To)
{
    if (From.IsEmpty())
    {
        return Text;
    }

    FString Result;
    int32 Index = 0;
    while (Index < Text.Length())
    {
        if (Index + From.Length() <= Text.Length() && Text.SubString(Index, From.Length()) == From)
        {
            Result += To;
            Index += From.Length();
        }
        else
        {
            Result += Text[Index];
            ++Index;
        }
    }

    return Result;
}

FString FMaterialXStrings::CreateValidName(const FString& Name)
{
    FString Result = Name;
    for (int32 Index = 0; Index < Result.Length(); ++Index)
    {
        const CHAR_T Character = Result[Index];
        const bool bValid = (Character >= 'a' && Character <= 'z') || (Character >= 'A' && Character <= 'Z') || IsDigit(Character) || Character == '_'
            || Character == ':';
        if (!bValid)
        {
            Result[Index] = '_';
        }
    }

    return Result;
}

FString FMaterialXStrings::IncrementName(const FString& Name)
{
    int32 Split = Name.Length();
    while (Split > 0 && IsDigit(Name[Split - 1]))
    {
        --Split;
    }

    if (Split == Name.Length())
    {
        return Name + TEXT("2");
    }

    int32 Number = 0;
    ParseLeadingInt(Name.SubString(Split, Name.Length() - Split), Number);
    return Name.SubString(0, Split) + FString::Printf(TEXT("%lld"), static_cast<int64>(Number) + 1);
}

bool FMaterialXStrings::ParseLeadingInt(const FString& Text, int32& OutValue)
{
    int32 Index = 0;
    while (Index < Text.Length() && IsSpace(Text[Index]))
    {
        ++Index;
    }

    bool bNegative = false;
    if (Index < Text.Length() && (Text[Index] == '+' || Text[Index] == '-'))
    {
        bNegative = Text[Index] == '-';
        ++Index;
    }

    if (Index >= Text.Length() || !IsDigit(Text[Index]))
    {
        return false;
    }

    int64 Value = 0;
    while (Index < Text.Length() && IsDigit(Text[Index]))
    {
        Value = Value * 10 + (Text[Index] - '0');
        if (Value > int64(0x80000000))
        {
            return false;
        }

        ++Index;
    }

    Value = bNegative ? -Value : Value;
    if (Value > int64(0x7FFFFFFF))
    {
        return false;
    }

    OutValue = static_cast<int32>(Value);
    return true;
}

// A float as an istream reads one: a decimal number with an optional exponent, its longest valid start taken, out of range refused
static bool ParseLeadingFloat(const FString& Text, double& OutValue)
{
    std::string Characters;
    for (int32 Index = 0; Index < Text.Length(); ++Index)
    {
        const CHAR_T Character = Text[Index];
        Characters += static_cast<uint32>(Character) < 128 ? static_cast<char>(Character) : '?';
    }

    size_t Index = 0;
    while (Index < Characters.size() && IsSpace(Characters[Index]))
    {
        ++Index;
    }

    const size_t Start = Index;
    if (Index < Characters.size() && (Characters[Index] == '+' || Characters[Index] == '-'))
    {
        ++Index;
    }

    size_t Digits = 0;
    while (Index < Characters.size() && IsDigit(Characters[Index]))
    {
        ++Index;
        ++Digits;
    }

    if (Index < Characters.size() && Characters[Index] == '.')
    {
        ++Index;
        while (Index < Characters.size() && IsDigit(Characters[Index]))
        {
            ++Index;
            ++Digits;
        }
    }

    if (Digits == 0)
    {
        return false;
    }

    if (Index < Characters.size() && (Characters[Index] == 'e' || Characters[Index] == 'E'))
    {
        size_t Exponent = Index + 1;
        if (Exponent < Characters.size() && (Characters[Exponent] == '+' || Characters[Exponent] == '-'))
        {
            ++Exponent;
        }

        if (Exponent < Characters.size() && IsDigit(Characters[Exponent]))
        {
            while (Exponent < Characters.size() && IsDigit(Characters[Exponent]))
            {
                ++Exponent;
            }

            Index = Exponent;
        }
    }

    const std::string Number = Characters.substr(Start, Index - Start);
    const double Value = std::strtod(Number.c_str(), nullptr);
    if (std::fabs(Value) >= FLOAT_OVERFLOW || (Value != 0.0 && std::fabs(Value) < 1.17549435e-38))
    {
        return false;
    }

    OutValue = Value;
    return true;
}

bool FMaterialXStrings::ParseValue(const FString& Text, const FString& Type, double& OutNumber)
{
    OutNumber = 0.0;
    if (Type == TEXT("integer"))
    {
        int32 Value = 0;
        if (!ParseLeadingInt(Text, Value))
        {
            return false;
        }

        OutNumber = Value;
        return true;
    }

    if (Type == TEXT("float"))
    {
        return ParseLeadingFloat(Text, OutNumber);
    }

    if (Type == TEXT("boolean"))
    {
        return Text == TEXT("true") || Text == TEXT("false");
    }

    int32 NumComponents = 0;
    if (Type == TEXT("color3") || Type == TEXT("vector3"))
    {
        NumComponents = 3;
    }
    else if (Type == TEXT("color4") || Type == TEXT("vector4"))
    {
        NumComponents = 4;
    }
    else if (Type == TEXT("vector2"))
    {
        NumComponents = 2;
    }
    else if (Type == TEXT("matrix33"))
    {
        NumComponents = 9;
    }
    else if (Type == TEXT("matrix44"))
    {
        NumComponents = 16;
    }

    if (NumComponents > 0)
    {
        const TArray<FString> Tokens = Split(Text, TEXT(", "));
        if (Tokens.Size() != NumComponents)
        {
            return false;
        }

        for (const FString& Token : Tokens)
        {
            double Component = 0.0;
            if (!ParseLeadingFloat(Token, Component))
            {
                return false;
            }
        }

        return true;
    }

    if (Type == TEXT("integerarray") || Type == TEXT("floatarray") || Type == TEXT("booleanarray"))
    {
        for (const FString& Token : Split(Text, TEXT(",")))
        {
            double Element = 0.0;
            const FString ElementType = Type == TEXT("integerarray") ? FString(TEXT("integer")) : Type == TEXT("floatarray") ? FString(TEXT("float")) : FString(TEXT("boolean"));
            if (!ParseValue(TrimSpaces(Token), ElementType, Element))
            {
                return false;
            }
        }

        return true;
    }

    return true;
}

bool FMaterialXStrings::TargetStringsMatch(const FString& Target1, const FString& Target2)
{
    if (Target1.IsEmpty() || Target2.IsEmpty())
    {
        return true;
    }

    const TArray<FString> Targets1 = Split(Target1, TEXT(", "));
    const TArray<FString> Targets2 = Split(Target2, TEXT(", "));
    for (const FString& Target : Targets1)
    {
        if (Targets2.Contains(Target))
        {
            return true;
        }
    }

    return false;
}

bool FMaterialXStrings::GeomStringsMatch(const FString& Geom1, const FString& Geom2)
{
    TArray<TArray<FString>> Paths1;
    for (const FString& Name : Split(Geom1, TEXT(", ")))
    {
        Paths1.Add(Split(Name, TEXT("/")));
    }

    for (const FString& Name : Split(Geom2, TEXT(", ")))
    {
        const TArray<FString> Path2 = Split(Name, TEXT("/"));
        for (const TArray<FString>& Path1 : Paths1)
        {
            bool bMatching = true;
            for (int32 Index = 0; Index < Path1.Size() && Index < Path2.Size(); ++Index)
            {
                if (Path1[Index] != Path2[Index])
                {
                    bMatching = false;
                    break;
                }
            }

            if (bMatching)
            {
                return true;
            }
        }
    }

    return false;
}

static constexpr uint64 ClassBit(EMaterialXElementClass Class)
{
    return uint64(1) << static_cast<uint8>(Class);
}

static constexpr uint64 ANY_CLASS = ~uint64(0);

static constexpr uint64 VALUE_ELEMENT_CLASSES = ClassBit(EMaterialXElementClass::Input) | ClassBit(EMaterialXElementClass::Output)
    | ClassBit(EMaterialXElementClass::Token) | ClassBit(EMaterialXElementClass::Member) | ClassBit(EMaterialXElementClass::GeomProp) | ClassBit(EMaterialXElementClass::Property)
    | ClassBit(EMaterialXElementClass::PropertyAssign);

bool FMaterialXElement::FindClassOfCategory(const FString& Category, EMaterialXElementClass& OutClass)
{
    for (const FMaterialXClassInfo& Info : CLASS_INFOS)
    {
        if (Category == Info.Category)
        {
            OutClass = Info.Class;
            return true;
        }
    }

    return false;
}

const CHAR_T* FMaterialXElement::GetCategoryOfClass(EMaterialXElementClass Class)
{
    return CLASS_INFOS[static_cast<uint8>(Class)].Category;
}

const CHAR_T* FMaterialXElement::GetClassName(EMaterialXElementClass Class)
{
    return CLASS_INFOS[static_cast<uint8>(Class)].ClassName;
}

FMaterialXElement::FMaterialXElement(FMaterialXDocument& InDocument, FMaterialXElement* InParent, EMaterialXElementClass InClass, const FString& InCategory, const FString& InName)
    : Document(&InDocument)
    , Parent(InParent)
    , Class(InClass)
    , Category(InCategory)
    , Name(InName)
{
}

FMaterialXElement::~FMaterialXElement() = default;

bool FMaterialXElement::SetName(const FString& InName)
{
    const FString NewName = InName;
    if (Parent && Parent->ChildMap.Contains(NewName) && NewName != Name)
    {
        return false;
    }

    InvalidateCache();
    if (Parent)
    {
        Parent->CountedNames.Clear();
        Parent->ChildMap.Remove(Name);
        Parent->ChildMap.Add(NewName, this);
    }

    Name = NewName;
    return true;
}

void FMaterialXElement::SetCategory(const FString& InCategory)
{
    Category = InCategory;
}

const FString& FMaterialXElement::GetActiveSourceURI() const
{
    for (const FMaterialXElement* Element = this; Element; Element = Element->Parent)
    {
        if (!Element->SourceURI.IsEmpty())
        {
            return Element->SourceURI;
        }
    }

    return EMPTY_STRING;
}

bool FMaterialXElement::HasAttribute(const FString& Attribute) const
{
    return AttributeNames.Contains(Attribute);
}

const FString& FMaterialXElement::GetAttribute(const FString& Attribute) const
{
    for (int32 Index = 0; Index < AttributeNames.Size(); ++Index)
    {
        if (AttributeNames[Index] == Attribute)
        {
            return AttributeValues[Index];
        }
    }

    return EMPTY_STRING;
}

void FMaterialXElement::SetAttribute(const FString& Attribute, const FString& Value)
{
    // Copied first, since the value may be one of this element's own attributes
    const FString NewName  = Attribute;
    const FString NewValue = Value;

    InvalidateCache();
    for (int32 Index = 0; Index < AttributeNames.Size(); ++Index)
    {
        if (AttributeNames[Index] == NewName)
        {
            AttributeValues[Index] = NewValue;
            return;
        }
    }

    AttributeNames.Add(NewName);
    AttributeValues.Add(NewValue);
}

void FMaterialXElement::RemoveAttribute(const FString& Attribute)
{
    for (int32 Index = 0; Index < AttributeNames.Size(); ++Index)
    {
        if (AttributeNames[Index] == Attribute)
        {
            InvalidateCache();
            AttributeNames.RemoveAt(Index);
            AttributeValues.RemoveAt(Index);
            return;
        }
    }
}

FMaterialXElement* FMaterialXElement::GetChild(const FString& ChildName) const
{
    FMaterialXElement* const* Child = ChildMap.Find(ChildName);
    return Child ? *Child : nullptr;
}

int32 FMaterialXElement::GetChildIndex(const FString& ChildName) const
{
    const FMaterialXElement* Child = GetChild(ChildName);
    for (int32 Index = 0; Child && Index < Children.Size(); ++Index)
    {
        if (Children[Index].Get() == Child)
        {
            return Index;
        }
    }

    return -1;
}

void FMaterialXElement::SetChildIndex(const FString& ChildName, int32 Index)
{
    const int32 Current = GetChildIndex(ChildName);
    if (Current < 0 || Index < 0 || Index >= Children.Size())
    {
        return;
    }

    TUniquePtr<FMaterialXElement> Child = ::Move(Children[Current]);
    Children.RemoveAt(Current);
    Children.Insert(Index, ::Move(Child));
}

FMaterialXElement* FMaterialXElement::AddChildOfCategory(const FString& ChildCategory, FString ChildName)
{
    if (ChildName.IsEmpty())
    {
        ChildName = CreateValidChildName(ChildCategory + TEXT("1"));
    }

    if (ChildMap.Contains(ChildName))
    {
        return nullptr;
    }

    EMaterialXElementClass ChildClass;
    if (!FindClassOfCategory(ChildCategory, ChildClass))
    {
        ChildClass = IsGraphElement() ? EMaterialXElementClass::Node : EMaterialXElementClass::Generic;
    }

    InvalidateCache();
    TUniquePtr<FMaterialXElement> Child = MakeUniquePtr<FMaterialXElement>(*Document, this, ChildClass, ChildCategory, ChildName);
    FMaterialXElement* Added = Child.Get();
    ChildMap.Add(ChildName, Added);
    Children.Add(::Move(Child));
    return Added;
}

FMaterialXElement* FMaterialXElement::AddChildOfClass(EMaterialXElementClass ChildClass, FString ChildName)
{
    const FString ChildCategory = GetCategoryOfClass(ChildClass);
    if (ChildName.IsEmpty())
    {
        ChildName = CreateValidChildName(ChildCategory + TEXT("1"));
    }

    if (ChildMap.Contains(ChildName))
    {
        return nullptr;
    }

    InvalidateCache();
    TUniquePtr<FMaterialXElement> Child = MakeUniquePtr<FMaterialXElement>(*Document, this, ChildClass, ChildCategory, ChildName);
    FMaterialXElement* Added = Child.Get();
    ChildMap.Add(ChildName, Added);
    Children.Add(::Move(Child));
    return Added;
}

FMaterialXElement* FMaterialXElement::ChangeChildCategory(FMaterialXElement* Child, const FString& ChildCategory)
{
    const FString ChildName = Child->GetName();
    const int32 Index = GetChildIndex(ChildName);
    if (Index < 0)
    {
        return nullptr;
    }

    RemoveChild(ChildName);
    FMaterialXElement* Replacement = AddChildOfCategory(ChildCategory, ChildName);
    SetChildIndex(ChildName, Index);
    Replacement->CopyContentFrom(*Child);
    return Replacement;
}

void FMaterialXElement::RemoveChild(const FString& ChildName)
{
    FMaterialXElement* Child = GetChild(ChildName);
    if (!Child)
    {
        return;
    }

    InvalidateCache();
    CountedNames.Clear();
    ChildMap.Remove(ChildName);
    for (int32 Index = 0; Index < Children.Size(); ++Index)
    {
        if (Children[Index].Get() == Child)
        {
            TUniquePtr<FMaterialXElement> Removed = ::Move(Children[Index]);
            Children.RemoveAt(Index);
            Document->Retire(::Move(Removed));
            break;
        }
    }
}

void FMaterialXElement::CopyContentFrom(const FMaterialXElement& Source)
{
    InvalidateCache();
    SourceURI       = Source.SourceURI;
    AttributeNames  = Source.AttributeNames;
    AttributeValues = Source.AttributeValues;

    // Children are copied by position, so the source may gain children while it's copied into itself without the copy running on
    const int32 NumChildren = Source.Children.Size();
    for (int32 Index = 0; Index < NumChildren; ++Index)
    {
        const FMaterialXElement& Child = *Source.Children[Index];
        if (GetChild(Child.Name))
        {
            continue;
        }

        FMaterialXElement* Copy = AddChildOfCategory(Child.Category, Child.Name);
        Copy->CopyContentFrom(Child);
    }
}

FString FMaterialXElement::CreateValidChildName(FString ChildName) const
{
    ChildName = ChildName.IsEmpty() ? FString(TEXT("_")) : FMaterialXStrings::CreateValidName(ChildName);
    if (!ChildMap.Contains(ChildName))
    {
        return ChildName;
    }

    FString& Counted = CountedNames.FindOrAdd(ChildName, ChildName);
    while (ChildMap.Contains(Counted))
    {
        Counted = FMaterialXStrings::IncrementName(Counted);
    }

    return Counted;
}

FString FMaterialXElement::GetQualifiedName(const FString& InName) const
{
    for (const FMaterialXElement* Element = this; Element; Element = Element->Parent)
    {
        const FString& Namespace = Element->GetAttribute(TEXT("namespace"));
        if (!Namespace.IsEmpty())
        {
            for (int32 Index = 0; Index < InName.Length(); ++Index)
            {
                if (InName[Index] == ':')
                {
                    if (InName.SubString(0, Index) == Namespace)
                    {
                        return InName;
                    }

                    break;
                }
            }

            return Namespace + TEXT(":") + InName;
        }
    }

    return InName;
}

FString FMaterialXElement::GetNamePath() const
{
    const FMaterialXElement* Root = &Document->GetRoot();
    FString Path;
    for (const FMaterialXElement* Element = this; Element && Element != Root; Element = Element->Parent)
    {
        Path = Path.IsEmpty() ? Element->Name : Element->Name + TEXT("/") + Path;
    }

    return Path;
}

const FString& FMaterialXElement::GetActiveFilePrefix() const
{
    for (const FMaterialXElement* Element = this; Element; Element = Element->Parent)
    {
        if (Element->HasAttribute(TEXT("fileprefix")))
        {
            return Element->GetAttribute(TEXT("fileprefix"));
        }
    }

    return EMPTY_STRING;
}

const FString& FMaterialXElement::GetActiveGeomPrefix() const
{
    for (const FMaterialXElement* Element = this; Element; Element = Element->Parent)
    {
        if (Element->HasAttribute(TEXT("geomprefix")))
        {
            return Element->GetAttribute(TEXT("geomprefix"));
        }
    }

    return EMPTY_STRING;
}

const FString& FMaterialXElement::GetActiveColorSpace() const
{
    for (const FMaterialXElement* Element = this; Element; Element = Element->Parent)
    {
        if (Element->HasAttribute(TEXT("colorspace")))
        {
            return Element->GetAttribute(TEXT("colorspace"));
        }
    }

    return EMPTY_STRING;
}

FMaterialXElement* FMaterialXElement::GetInheritsFrom() const
{
    return HasAttribute(TEXT("inherit")) ? ResolveNameReference(ANY_CLASS, GetAttribute(TEXT("inherit"))) : nullptr;
}

bool FMaterialXElement::GetInheritance(TArray<const FMaterialXElement*>& OutElements) const
{
    OutElements.Reset();
    for (const FMaterialXElement* Element = this; Element;)
    {
        OutElements.Add(Element);
        const FMaterialXElement* Super = Element->GetInheritsFrom();
        if (Super && Super->Category != Element->Category)
        {
            Super = nullptr;
        }

        if (Super && OutElements.Contains(Super))
        {
            return false;
        }

        Element = Super;
    }

    return true;
}

FMaterialXElement* FMaterialXElement::GetAncestorGraph() const
{
    for (const FMaterialXElement* Element = this; Element; Element = Element->Parent)
    {
        if (Element->IsGraphElement())
        {
            return const_cast<FMaterialXElement*>(Element);
        }
    }

    return nullptr;
}

FMaterialXElement* FMaterialXElement::GetChildOfClass(EMaterialXElementClass ChildClass, const FString& ChildName) const
{
    return FindChild(ClassBit(ChildClass), ChildName);
}

TArray<FMaterialXElement*> FMaterialXElement::GetChildrenOfClass(EMaterialXElementClass ChildClass, const FString& ChildCategory) const
{
    return FindChildren(ClassBit(ChildClass), ChildCategory);
}

TArray<FMaterialXElement*> FMaterialXElement::GetValueElements() const
{
    return FindChildren(VALUE_ELEMENT_CLASSES, FString());
}

TArray<FMaterialXElement*> FMaterialXElement::GetAllChildren(const FString& ChildCategory) const
{
    return FindChildren(ANY_CLASS, ChildCategory);
}

const FString& FMaterialXElement::GetType() const
{
    if (Class == EMaterialXElementClass::NodeDef)
    {
        const TArray<FMaterialXElement*> Outputs = GetActiveOutputs();
        if (Outputs.Size() > 1)
        {
            return MULTI_OUTPUT_TYPE_STRING;
        }

        return Outputs.Size() == 1 ? Outputs[0]->GetType() : DEFAULT_TYPE_STRING;
    }

    return GetAttribute(TEXT("type"));
}

FString FMaterialXElement::GetResolvedValueString(bool bFilePrefix) const
{
    TMap<const FMaterialXElement*, FString> Tokens;
    return ResolveValueString(bFilePrefix, 0, Tokens);
}

FString FMaterialXElement::ResolveValueString(bool bFilePrefix, int32 Depth, TMap<const FMaterialXElement*, FString>& InOutTokens) const
{
    const FString& Type = GetType();
    const bool bFilename = Type == TEXT("filename");
    if (!bFilename && Type != TEXT("geomname"))
    {
        return GetValueString();
    }

    if (!bFilename)
    {
        return GetActiveGeomPrefix() + GetValueString();
    }

    // Tokens of the interfaces above, nearer ones first, and of a functional node graph's definition, each replaced in what those before it
    // gave as StringResolver does. A token can be a filename itself, among the tokens it's resolved with: until it is, it stands for its key
    FString Value = GetValueString();
    TArray<FString> Keys;
    const auto ReplaceTokens = [&](const TArray<FMaterialXElement*>& Tokens)
    {
        for (const FMaterialXElement* Token : Tokens)
        {
            const FString Key = TEXT("[") + Token->Name + TEXT("]");
            if (Keys.Contains(Key))
            {
                continue;
            }

            Keys.Add(Key);
            int64 NumUses = 0;
            for (int32 Use = Value.Find(Key); Use >= 0; Use = Value.Find(Key, Use + Key.Length()))
            {
                ++NumUses;
            }

            if (NumUses == 0)
            {
                continue;
            }

            if (!InOutTokens.Contains(Token))
            {
                InOutTokens.Add(Token, Key);
                const FString Resolved = Depth < MAX_TOKEN_DEPTH ? Token->ResolveValueString(true, Depth + 1, InOutTokens) : Key;
                InOutTokens[Token] = Resolved;
            }

            const FString& Replacement = InOutTokens[Token];
            if (Value.Length() + NumUses * (Replacement.Length() - Key.Length()) <= MAX_RESOLVED_LENGTH)
            {
                Value = FMaterialXStrings::Replace(Value, Key, Replacement);
            }
        }
    };

    for (const FMaterialXElement* Ancestor = Parent; Ancestor; Ancestor = Ancestor->Parent)
    {
        if (Ancestor->IsInterfaceElement())
        {
            ReplaceTokens(Ancestor->GetActiveTokens());
            if (Ancestor->Class == EMaterialXElementClass::NodeGraph)
            {
                if (const FMaterialXElement* NodeDef = Ancestor->GetNodeDef())
                {
                    ReplaceTokens(NodeDef->GetActiveTokens());
                }
            }
        }
    }

    return bFilePrefix ? GetActiveFilePrefix() + Value : Value;
}

FMaterialXElement* FMaterialXElement::GetConnectedNode() const
{
    return FindConnectedNode(0);
}

void FMaterialXElement::SetConnectedNode(const FMaterialXElement* Node)
{
    if (Node)
    {
        SetAttribute(TEXT("nodename"), Node->Name);
        RemoveAttribute(TEXT("value"));
        RemoveAttribute(TEXT("nodegraph"));
        RemoveAttribute(TEXT("interfacename"));
    }
    else
    {
        RemoveAttribute(TEXT("nodename"));
    }
}

FMaterialXElement* FMaterialXElement::GetConnectedOutput() const
{
    const FString& OutputString = GetAttribute(TEXT("output"));
    const FMaterialXElement* Scope = Parent ? Parent->Parent : nullptr;
    const FMaterialXElement* Connected = nullptr;
    if (HasAttribute(TEXT("nodegraph")))
    {
        const FString& GraphName = GetAttribute(TEXT("nodegraph"));
        Connected = ResolveNameReference(ClassBit(EMaterialXElementClass::NodeGraph), GraphName, Scope);
        if (!Connected)
        {
            Connected = ResolveNameReference(ClassBit(EMaterialXElementClass::NodeGraph), GraphName);
        }
    }
    else if (HasAttribute(TEXT("nodename")))
    {
        const FString& NodeName = GetAttribute(TEXT("nodename"));
        Connected = ResolveNameReference(ClassBit(EMaterialXElementClass::Node), NodeName, Scope);
        if (!Connected)
        {
            Connected = ResolveNameReference(ClassBit(EMaterialXElementClass::Node), NodeName);
        }
    }

    FMaterialXElement* Result = nullptr;
    if (Connected)
    {
        const TArray<FMaterialXElement*> Outputs = Connected->GetOutputs();
        if (!Outputs.IsEmpty())
        {
            Result = OutputString.IsEmpty() ? Outputs[0] : Connected->GetOutput(OutputString);
        }
    }

    return Result ? Result : Document->GetRoot().GetOutput(OutputString);
}

FMaterialXElement* FMaterialXElement::GetInterfaceInput() const
{
    if (HasAttribute(TEXT("interfacename")))
    {
        if (const FMaterialXElement* Graph = GetAncestorGraph())
        {
            return Graph->GetInput(GetAttribute(TEXT("interfacename")));
        }
    }

    return nullptr;
}

TArray<FMaterialXElement*> FMaterialXElement::GetInputs() const
{
    return FindChildren(ClassBit(EMaterialXElementClass::Input), FString());
}

TArray<FMaterialXElement*> FMaterialXElement::GetOutputs() const
{
    return FindChildren(ClassBit(EMaterialXElementClass::Output), FString());
}

TArray<FMaterialXElement*> FMaterialXElement::GetTokens() const
{
    return FindChildren(ClassBit(EMaterialXElementClass::Token), FString());
}

FMaterialXElement* FMaterialXElement::GetInput(const FString& InputName) const
{
    return FindChild(ClassBit(EMaterialXElementClass::Input), InputName);
}

FMaterialXElement* FMaterialXElement::GetOutput(const FString& OutputName) const
{
    return FindChild(ClassBit(EMaterialXElementClass::Output), OutputName);
}

TArray<FMaterialXElement*> FMaterialXElement::GetActiveInputs() const
{
    return GatherActive(ClassBit(EMaterialXElementClass::Input), true);
}

TArray<FMaterialXElement*> FMaterialXElement::GetActiveOutputs() const
{
    return GatherActive(ClassBit(EMaterialXElementClass::Output), true);
}

TArray<FMaterialXElement*> FMaterialXElement::GetActiveTokens() const
{
    return GatherActive(ClassBit(EMaterialXElementClass::Token), false);
}

TArray<FMaterialXElement*> FMaterialXElement::GetActiveValueElements() const
{
    return GatherActive(VALUE_ELEMENT_CLASSES, true);
}

FMaterialXElement* FMaterialXElement::GetActiveInput(const FString& InputName) const
{
    return FindActive(ClassBit(EMaterialXElementClass::Input), InputName);
}

FMaterialXElement* FMaterialXElement::GetActiveOutput(const FString& OutputName) const
{
    return FindActive(ClassBit(EMaterialXElementClass::Output), OutputName);
}

void FMaterialXElement::GetVersionIntegers(int32& OutMajor, int32& OutMinor) const
{
    if (Class == EMaterialXElementClass::Document && !HasAttribute(TEXT("version")))
    {
        OutMajor = 1;
        OutMinor = 39;
        return;
    }

    OutMajor = 0;
    OutMinor = 0;
    const TArray<FString> Parts = FMaterialXStrings::Split(GetAttribute(TEXT("version")), TEXT("."));
    int32 Major = 0;
    int32 Minor = 0;
    if (Parts.Size() == 2 && FMaterialXStrings::ParseLeadingInt(Parts[0], Major) && FMaterialXStrings::ParseLeadingInt(Parts[1], Minor))
    {
        OutMajor = Major;
        OutMinor = Minor;
    }
    else if (Parts.Size() == 1 && FMaterialXStrings::ParseLeadingInt(Parts[0], Major))
    {
        OutMajor = Major;
    }
}

FMaterialXElement* FMaterialXElement::GetNodeDef(const FString& Target, bool bAllowRoughMatch) const
{
    const uint64 NodeDefClass = ClassBit(EMaterialXElementClass::NodeDef);
    if (Class == EMaterialXElementClass::Implementation)
    {
        return ResolveNameReference(NodeDefClass, GetAttribute(TEXT("nodedef")));
    }

    if (Class == EMaterialXElementClass::NodeGraph)
    {
        FMaterialXElement* NodeDef = ResolveNameReference(NodeDefClass, GetAttribute(TEXT("nodedef")));
        if (!NodeDef)
        {
            const FString QualifiedName = GetQualifiedName(Name);
            for (const FMaterialXElement* Implementation : Document->GetRoot().GetChildrenOfClass(EMaterialXElementClass::Implementation))
            {
                if (Implementation->GetAttribute(TEXT("nodegraph")) == QualifiedName)
                {
                    NodeDef = Implementation->GetNodeDef();
                }
            }
        }

        return NodeDef;
    }

    if (Class != EMaterialXElementClass::Node)
    {
        return nullptr;
    }

    if (HasAttribute(TEXT("nodedef")))
    {
        return ResolveNameReference(NodeDefClass, GetAttribute(TEXT("nodedef")));
    }

    TArray<FMaterialXElement*> Candidates = Document->GetMatchingNodeDefs(GetQualifiedName(Category));
    Candidates.Append(Document->GetMatchingNodeDefs(Category));

    FMaterialXElement* RoughMatch = nullptr;
    for (FMaterialXElement* NodeDef : Candidates)
    {
        if (!FMaterialXStrings::TargetStringsMatch(NodeDef->GetAttribute(TEXT("target")), Target) || !NodeDef->IsVersionCompatible(GetAttribute(TEXT("version")))
            || NodeDef->GetType() != GetType())
        {
            continue;
        }

        if (!HasExactInputMatch(*NodeDef))
        {
            if (bAllowRoughMatch && !RoughMatch)
            {
                RoughMatch = NodeDef;
            }

            continue;
        }

        return NodeDef;
    }

    return RoughMatch;
}

bool FMaterialXElement::IsVersionCompatible(const FString& Version) const
{
    if (GetAttribute(TEXT("version")) == Version)
    {
        return true;
    }

    return GetAttribute(TEXT("isdefaultversion")) == TEXT("true") && Version.IsEmpty();
}

TArray<FMaterialXElement*> FMaterialXElement::GetDownstreamPorts() const
{
    TArray<FMaterialXElement*> Ports;
    for (FMaterialXElement* Port : Document->GetMatchingPorts(GetQualifiedName(Name)))
    {
        if (Class == EMaterialXElementClass::NodeGraph)
        {
            const FMaterialXElement* PortParent = Port->Parent;
            const FMaterialXElement* Graph = PortParent ? PortParent->Parent : nullptr;
            if (Graph && Graph->IsGraphElement() && Graph == Parent)
            {
                Ports.Add(Port);
            }
        }
        else if (Port->GetConnectedNode() == this)
        {
            Ports.Add(Port);
        }
    }

    // MaterialX sorts with std::sort, which leaves ports of the same name in no set order; none of its uses depend on that order
    Algorithm::StableSort(Ports, [](const FMaterialXElement* A, const FMaterialXElement* B)
    {
        return A->Name > B->Name;
    });

    return Ports;
}

FMaterialXElement* FMaterialXElement::GetNode(const FString& NodeName) const
{
    return FindChild(ClassBit(EMaterialXElementClass::Node), NodeName);
}

void FMaterialXElement::InvalidateCache() const
{
    Document->InvalidateCache();
}

FMaterialXElement* FMaterialXElement::FindChild(uint64 Classes, const FString& ChildName) const
{
    FMaterialXElement* Child = nullptr;
    if (this == &Document->GetRoot() && Document->GetDataLibrary())
    {
        Child = Document->GetDataLibrary()->GetRoot().GetChild(ChildName);
    }

    if (!Child)
    {
        Child = GetChild(ChildName);
    }

    return Child && (Classes & ClassBit(Child->Class)) ? Child : nullptr;
}

TArray<FMaterialXElement*> FMaterialXElement::FindChildren(uint64 Classes, const FString& ChildCategory) const
{
    TArray<FMaterialXElement*> Found;
    if (this == &Document->GetRoot() && Document->GetDataLibrary())
    {
        Found = Document->GetDataLibrary()->GetRoot().FindChildren(Classes, ChildCategory);
    }

    for (const TUniquePtr<FMaterialXElement>& Child : Children)
    {
        if ((Classes & ClassBit(Child->Class)) && (ChildCategory.IsEmpty() || Child->Category == ChildCategory))
        {
            Found.Add(Child.Get());
        }
    }

    return Found;
}

FMaterialXElement* FMaterialXElement::FindActive(uint64 Classes, const FString& ChildName) const
{
    TArray<const FMaterialXElement*> Inheritance;
    GetInheritance(Inheritance);
    for (const FMaterialXElement* Element : Inheritance)
    {
        if (FMaterialXElement* Child = Element->FindChild(Classes, ChildName))
        {
            return Child;
        }
    }

    return nullptr;
}

TArray<FMaterialXElement*> FMaterialXElement::GatherActive(uint64 Classes, bool bUniqueNames) const
{
    TArray<const FMaterialXElement*> Inheritance;
    GetInheritance(Inheritance);

    TArray<FMaterialXElement*> Gathered;
    TArray<FString> Names;
    for (const FMaterialXElement* Element : Inheritance)
    {
        for (FMaterialXElement* Child : Element->FindChildren(Classes, FString()))
        {
            if (bUniqueNames)
            {
                if (Names.Contains(Child->Name))
                {
                    continue;
                }

                Names.Add(Child->Name);
            }

            Gathered.Add(Child);
        }
    }

    return Gathered;
}

bool FMaterialXElement::HasExactInputMatch(const FMaterialXElement& Declaration) const
{
    for (const FMaterialXElement* Input : GetActiveInputs())
    {
        const FMaterialXElement* DeclarationInput = Declaration.GetActiveInput(Input->Name);
        if (!DeclarationInput || DeclarationInput->GetType() != Input->GetType())
        {
            return false;
        }
    }

    return true;
}

FMaterialXElement* FMaterialXElement::FindConnectedNode(int32 Depth) const
{
    if (Depth > MAX_CONNECTION_DEPTH)
    {
        return nullptr;
    }

    if (Class == EMaterialXElementClass::Input)
    {
        const FMaterialXElement* GraphInput = GetInterfaceInput();
        if (GraphInput && (GraphInput->HasAttribute(TEXT("nodename")) || GraphInput->HasAttribute(TEXT("nodegraph"))))
        {
            return GraphInput->FindConnectedNode(Depth + 1);
        }

        if (Parent && Parent->Class == EMaterialXElementClass::NodeGraph)
        {
            if (FMaterialXElement* RootNode = Document->GetRoot().GetNode(GetAttribute(TEXT("nodename"))))
            {
                return RootNode;
            }
        }

        if (const FMaterialXElement* Output = GetConnectedOutput())
        {
            if (FMaterialXElement* Node = Output->FindConnectedNode(Depth + 1))
            {
                return Node;
            }
        }
    }

    const FMaterialXElement* Graph = GetAncestorGraph();
    return Graph ? Graph->GetNode(GetAttribute(TEXT("nodename"))) : nullptr;
}

FMaterialXElement* FMaterialXElement::ResolveNameReference(uint64 Classes, const FString& Reference, const FMaterialXElement* Scope) const
{
    const FMaterialXElement* SearchScope = Scope ? Scope : &Document->GetRoot();
    FMaterialXElement* Found = SearchScope->FindChild(Classes, GetQualifiedName(Reference));
    return Found ? Found : SearchScope->FindChild(Classes, Reference);
}

FMaterialXDocument::FMaterialXDocument()
{
    Root = MakeUniquePtr<FMaterialXElement>(*this, nullptr, EMaterialXElementClass::Document, FString(TEXT("materialx")), FString());
    Root->SetAttribute(TEXT("version"), TEXT("1.39"));
}

FMaterialXDocument::~FMaterialXDocument() = default;

bool FMaterialXDocument::ImportLibrary(const FMaterialXDocument& Library, FString& OutError)
{
    const FMaterialXElement& LibraryRoot = Library.GetRoot();
    static const CHAR_T* const Scopes[] = { TEXT("fileprefix"), TEXT("geomprefix"), TEXT("colorspace"), TEXT("namespace") };
    for (const TUniquePtr<FMaterialXElement>& Child : LibraryRoot.GetChildren())
    {
        if (Child->GetCategory().IsEmpty())
        {
            OutError = TEXT("Trying to import child without a category: ") + Child->GetName();
            return false;
        }

        const FString ChildName = Child->GetQualifiedName(Child->GetName());
        if (Root->GetChild(ChildName))
        {
            continue;
        }

        FMaterialXElement* Copy = Root->AddChildOfCategory(Child->GetCategory(), ChildName);
        Copy->CopyContentFrom(*Child);
        for (const CHAR_T* Scope : Scopes)
        {
            if (!Copy->HasAttribute(Scope) && LibraryRoot.HasAttribute(Scope))
            {
                Copy->SetAttribute(Scope, LibraryRoot.GetAttribute(Scope));
            }
        }

        if (Copy->GetSourceURI().IsEmpty() && !LibraryRoot.GetSourceURI().IsEmpty())
        {
            Copy->SetSourceURI(LibraryRoot.GetSourceURI());
        }
    }

    return true;
}

void FMaterialXDocument::FlattenFilenames()
{
    for (FMaterialXTreeWalk Walk(Root.Get()); FMaterialXElement* Element = Walk.Get(); Walk.Next())
    {
        const FString Value = Element->GetValueString();
        if (!Element->IsValueElement() || Element->GetType() != TEXT("filename") || Value.IsEmpty())
        {
            continue;
        }

        // FilePath's absolute paths in Windows' format, which MaterialX parses paths in there: a drive or a network share
        const bool bAbsolute = (Value.Length() > 1 && Value[1] == ':') || Value.StartsWith(TEXT("\\\\"));
        Element->SetAttribute(TEXT("value"), Element->GetResolvedValueString(!bAbsolute));
    }

    for (FMaterialXTreeWalk Walk(Root.Get()); FMaterialXElement* Element = Walk.Get(); Walk.Next())
    {
        Element->RemoveAttribute(TEXT("fileprefix"));
    }
}

TArray<FMaterialXElement*> FMaterialXDocument::GetMatchingNodeDefs(const FString& NodeName) const
{
    TArray<FMaterialXElement*> Matching = DataLibrary ? DataLibrary->GetMatchingNodeDefs(NodeName) : TArray<FMaterialXElement*>();
    RefreshCache();
    if (const TArray<FMaterialXElement*>* Cached = NodeDefCache.Find(NodeName))
    {
        Matching.Append(*Cached);
    }

    return Matching;
}

TArray<FMaterialXElement*> FMaterialXDocument::GetMatchingPorts(const FString& NodeName) const
{
    RefreshCache();
    const TArray<FMaterialXElement*>* Cached = PortCache.Find(NodeName);
    return Cached ? *Cached : TArray<FMaterialXElement*>();
}

TArray<FMaterialXElement*> FMaterialXDocument::GetMatchingImplementations(const FString& NodeDefName) const
{
    TArray<FMaterialXElement*> Matching = DataLibrary ? DataLibrary->GetMatchingImplementations(NodeDefName) : TArray<FMaterialXElement*>();
    RefreshCache();
    if (const TArray<FMaterialXElement*>* Cached = ImplementationCache.Find(NodeDefName))
    {
        Matching.Append(*Cached);
    }

    return Matching;
}

void FMaterialXDocument::RefreshCache() const
{
    if (bCacheValid)
    {
        return;
    }

    PortCache.Clear();
    NodeDefCache.Clear();
    ImplementationCache.Clear();
    for (FMaterialXTreeWalk Walk(Root.Get()); FMaterialXElement* Element = Walk.Get(); Walk.Next())
    {
        const FString& NodeName      = Element->GetAttribute(TEXT("nodename"));
        const FString& NodeGraphName = Element->GetAttribute(TEXT("nodegraph"));
        const FString& NodeString    = Element->GetAttribute(TEXT("node"));
        const FString& NodeDefString = Element->GetAttribute(TEXT("nodedef"));
        if (Element->IsPortElement())
        {
            if (!NodeName.IsEmpty())
            {
                PortCache.FindOrAdd(Element->GetQualifiedName(NodeName)).Add(Element);
            }
            else if (!NodeGraphName.IsEmpty())
            {
                PortCache.FindOrAdd(Element->GetQualifiedName(NodeGraphName)).Add(Element);
            }
        }

        if (!NodeString.IsEmpty() && Element->GetClass() == EMaterialXElementClass::NodeDef)
        {
            NodeDefCache.FindOrAdd(Element->GetQualifiedName(NodeString)).Add(Element);
        }

        if (!NodeDefString.IsEmpty() && Element->IsInterfaceElement())
        {
            const FString Key = Element->GetQualifiedName(NodeDefString);
            if (Element->GetClass() == EMaterialXElementClass::NodeGraph)
            {
                ImplementationCache.FindOrAdd(Key).Add(Element);
            }
            else if (Element->GetClass() == EMaterialXElementClass::Implementation)
            {
                const FString& GraphName = Element->GetAttribute(TEXT("nodegraph"));
                if (GraphName.IsEmpty())
                {
                    ImplementationCache.FindOrAdd(Key).Add(Element);
                }
                else if (FMaterialXElement* Graph = Root->GetChildOfClass(EMaterialXElementClass::NodeGraph, GraphName))
                {
                    ImplementationCache.FindOrAdd(Key).Add(Graph);
                }
            }
        }
    }

    bCacheValid = true;
}

// MaterialX's FileSearchPath::find: a relative name is tried under each folder in order, and kept as it is when none has it
static FString FindInSearchPaths(const FString& Filename, const TArray<FString>& SearchPaths)
{
    if (SearchPaths.IsEmpty() || Filename.IsEmpty() || File::IsAbsolutePath(Filename))
    {
        return Filename;
    }

    for (const FString& Folder : SearchPaths)
    {
        const FString Candidate = File::CombinePath(Folder, Filename);
        if (FPlatformFile::IsFile(*Candidate))
        {
            return Candidate;
        }
    }

    return Filename;
}

class FMaterialXReader
{
public:
    static void AddIncludedFile(FMaterialXDocument& Document, const FString& Filename)
    {
        if (!Document.IncludedFiles.Contains(Filename))
        {
            Document.IncludedFiles.Add(Filename);
        }
    }

    static bool ReadFile(FMaterialXDocument& Document, const FString& InFilename, TArray<FString> SearchPaths, const TArray<FString>& ParentIncludes, FString& OutError)
    {
        const FString Filename = FindInSearchPaths(InFilename, SearchPaths);
        TArray<uint8> Bytes;
        TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
        OutError = File::GetTooLargeReason(FileHandle.Get(), Filename);
        if (!OutError.IsEmpty())
        {
            return false;
        }

        if (!FileHandle || !File::ReadFile(FileHandle.Get(), Bytes))
        {
            OutError = TEXT("Failed to open file for reading: ") + Filename;
            return false;
        }

        FXmlDocument XML;
        FXmlError ParseError;
        if (!ParseXML(Bytes.Data(), static_cast<uint64>(Bytes.Size()), XML, ParseError))
        {
            OutError = FString::Printf(TEXT("XML parse error in %s (%s)"), *Filename, *ParseError.ToString());
            return false;
        }

        // An included file's source is the outermost include as written, as MaterialX records it
        FString SourcePath = ParentIncludes.IsEmpty() ? Filename : ParentIncludes[0];
        Document.GetRoot().SetSourceURI(SourcePath);
        if (!File::IsAbsolutePath(SourcePath))
        {
            SourcePath = FindInSearchPaths(SourcePath, SearchPaths);
        }

        SearchPaths.Insert(0, File::GetDirectoryOf(SourcePath));
        return ReadDocument(Document, XML, SearchPaths, ParentIncludes, OutError);
    }

    // Any depth is parsed, as it's MaterialX's own limit that a document nested too deep is refused by
    static bool ParseXML(const uint8* Data, uint64 Size, FXmlDocument& OutXML, FXmlError& OutError)
    {
        FXmlReader Reader(EXmlParseFlags::Lenient, TNumericLimits<int32>::Max());
        return Reader.Parse(Data, Size, OutXML, &OutError);
    }

    static bool ReadDocument(FMaterialXDocument& Document, const FXmlDocument& XML, const TArray<FString>& SearchPaths, const TArray<FString>& ParentIncludes, FString& OutError)
    {
        if (XML.GetElements().IsEmpty() || XML.GetElement(0).Name != TEXT("materialx"))
        {
            OutError = TEXT("No root MaterialX element found.");
            return false;
        }

        for (const int32 Child : XML.GetElement(0).Children)
        {
            if (XML.GetElement(Child).Name != TEXT("xi:include"))
            {
                continue;
            }

            const FString* Reference = XML.FindAttribute(Child, TEXT("href"));
            const FString Filename = Reference ? *Reference : FString();
            if (ParentIncludes.Contains(Filename))
            {
                OutError = TEXT("XInclude cycle detected.");
                return false;
            }

            if (ParentIncludes.Size() >= MAX_INCLUDE_DEPTH)
            {
                OutError = TEXT("Maximum XInclude depth exceeded.");
                return false;
            }

            TArray<FString> Parents = ParentIncludes;
            Parents.Add(Filename);

            FMaterialXDocument Library;
            if (!ReadFile(Library, Filename, SearchPaths, Parents, OutError) || !Document.ImportLibrary(Library, OutError))
            {
                return false;
            }

            AddIncludedFile(Document, FindInSearchPaths(Filename, SearchPaths));
            for (const FString& Nested : Library.GetIncludedFiles())
            {
                AddIncludedFile(Document, Nested);
            }
        }

        if (!ReadElement(XML, 0, Document.GetRoot(), 1, OutError))
        {
            return false;
        }

        return Document.UpgradeVersion(OutError);
    }

private:
    // The element's attributes but its name, then its child elements but xi:include ones, a child named like an earlier one passed over.
    // Character data isn't read: MaterialX keeps none, and only a malformed document has any
    static bool ReadElement(const FXmlDocument& XML, int32 Index, FMaterialXElement& Element, int32 Depth, FString& OutError)
    {
        const FXmlElement& Source = XML.GetElement(Index);
        for (const FXmlAttribute& Attribute : Source.Attributes)
        {
            if (Attribute.Name != TEXT("name"))
            {
                Element.SetAttribute(Attribute.Name, Attribute.Value);
            }
        }

        for (const int32 Child : Source.Children)
        {
            const FXmlElement& ChildSource = XML.GetElement(Child);
            if (ChildSource.Name == TEXT("xi:include"))
            {
                continue;
            }

            const FString* NameAttribute = XML.FindAttribute(Child, TEXT("name"));
            const FString ChildName = NameAttribute ? *NameAttribute : FString();
            if (Element.GetChild(ChildName))
            {
                continue;
            }

            if (Depth >= MAX_TREE_DEPTH)
            {
                OutError = TEXT("Maximum tree depth exceeded.");
                return false;
            }

            FMaterialXElement* Added = Element.AddChildOfCategory(ChildSource.Name, ChildName);
            if (!ReadElement(XML, Child, *Added, Depth + 1, OutError))
            {
                return false;
            }
        }

        return true;
    }
};

bool FMaterialXDocument::ReadFile(const FString& Filename, const TArray<FString>& SearchPaths, FMaterialXDocument& OutDocument, FString& OutError)
{
    return FMaterialXReader::ReadFile(OutDocument, Filename, SearchPaths, TArray<FString>(), OutError);
}

bool FMaterialXDocument::Read(const uint8* Data, uint64 Size, const TArray<FString>& SearchPaths, FMaterialXDocument& OutDocument, FString& OutError)
{
    FXmlDocument XML;
    FXmlError ParseError;
    if (!FMaterialXReader::ParseXML(Data, Size, XML, ParseError))
    {
        OutError = FString::Printf(TEXT("XML parse error (%s)"), *ParseError.ToString());
        return false;
    }

    return FMaterialXReader::ReadDocument(OutDocument, XML, SearchPaths, TArray<FString>(), OutError);
}
