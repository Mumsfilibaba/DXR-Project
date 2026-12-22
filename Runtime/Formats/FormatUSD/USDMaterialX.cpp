#include "FormatMaterialX/MaterialXInternal.h"
#include "FormatUSD/USDValues.h"

#include <cstdlib>
#include <cstring>
#include <string>

// A MaterialX document read into a USD layer as usdMtlx's file format reads one, ported from OpenUSD 26.08's usdMtlx reader.cpp and
// utils.cpp (Apache 2.0 modified, Copyright Pixar, see LICENSE-OpenUSD.md): materials under /MaterialX/Materials with their shaders
// referenced from /MaterialX/Shaders, node graphs under /MaterialX/NodeGraphs referenced where they're connected, collections, material
// variants, and looks as the LookVariant set of /ModelRoot. The specs and fields are those UsdStage authors through UsdShade, so the layer
// composes as OpenUSD's

// A layer authored as UsdStage authors one: prims defined with their ancestors, properties created once, connections and references added
class FUSDLayerAuthor
{
public:
    explicit FUSDLayerAuthor(FUSDLayer& InLayer)
        : Layer(InLayer)
    {
        bool bAdded = false;
        FindOrAddSpec(TEXT("/"), EUSDSpecType::PseudoRoot, bAdded);
    }

    FUSDSpec* Find(const FString& Path)
    {
        const int32* Index = Layer.SpecIndices.Find(Path);
        return Index ? &Layer.Specs[*Index] : nullptr;
    }

    FUSDValue* FindField(const FString& Path, const CHAR_T* Name)
    {
        FUSDSpec* Spec = Find(Path);
        if (!Spec)
        {
            return nullptr;
        }

        for (FUSDField& Field : Spec->Fields)
        {
            if (Field.Name == Name)
            {
                return &Field.Value;
            }
        }

        return nullptr;
    }

    FUSDValue& SetField(const FString& Path, const CHAR_T* Name, FUSDValue&& Value)
    {
        FUSDSpec& Spec = *Find(Path);
        for (FUSDField& Field : Spec.Fields)
        {
            if (Field.Name == Name)
            {
                Field.Value = ::Move(Value);
                return Field.Value;
            }
        }

        FUSDField& Field = Spec.Fields.Emplace();
        Field.Name  = FString(Name);
        Field.Value = ::Move(Value);
        return Field.Value;
    }

    void ClearField(const FString& Path, const CHAR_T* Name)
    {
        FUSDSpec* Spec = Find(Path);
        for (int32 Index = 0; Spec && Index < Spec->Fields.Size(); ++Index)
        {
            if (Spec->Fields[Index].Name == Name)
            {
                Spec->Fields.RemoveAt(Index);
                return;
            }
        }
    }

    // UsdStage::DefinePrim: the prim and any missing ancestors defined, the prim given its type when one is asked for
    void DefinePrim(const FString& Path, const FString& TypeName = FString())
    {
        const FString Parent = GetParentPath(Path);
        if (Parent != TEXT("/") && !Find(Parent))
        {
            DefinePrim(Parent);
        }

        bool bAdded = false;
        FindOrAddSpec(Path, EUSDSpecType::Prim, bAdded);
        if (bAdded)
        {
            AppendName(Parent, TEXT("primChildren"), GetNameOf(Path));
        }

        SetField(Path, TEXT("specifier"), MakeEnum(EUSDValueType::Specifier, static_cast<uint8>(EUSDSpecifier::Def)));
        if (!TypeName.IsEmpty())
        {
            SetField(Path, TEXT("typeName"), MakeText(EUSDValueType::Token, TypeName));
        }
    }

    // SdfCreatePrimInLayer's specs for a path: an over for each prim the layer has no spec for yet
    void EnsureOver(const FString& Path)
    {
        if (Path == TEXT("/") || Find(Path))
        {
            return;
        }

        const FString Parent = GetParentPath(Path);
        EnsureOver(Parent);
        bool bAdded = false;
        FindOrAddSpec(Path, EUSDSpecType::Prim, bAdded);
        AppendName(Parent, TEXT("primChildren"), GetNameOf(Path));
        SetField(Path, TEXT("specifier"), MakeEnum(EUSDValueType::Specifier, static_cast<uint8>(EUSDSpecifier::Over)));
    }

    // A variant of a variant set on a prim, with the set named on the prim, as UsdVariantSet::AddVariant authors one
    // UsdVariantSets::AddVariantSet: the set named on the prim and its spec made
    FString AddVariantSet(const FString& PrimPath, const FString& SetName)
    {
        AddListItem(PrimPath, TEXT("variantSetNames"), EUSDValueType::StringListOp, MakeText(EUSDValueType::String, SetName));
        const FString SetPath = PrimPath + TEXT("{") + SetName + TEXT("=}");
        bool bAdded = false;
        FindOrAddSpec(SetPath, EUSDSpecType::VariantSet, bAdded);
        if (bAdded)
        {
            AppendName(PrimPath, TEXT("variantSetChildren"), SetName);
        }

        return SetPath;
    }

    FString AddVariant(const FString& PrimPath, const FString& SetName, const FString& VariantName)
    {
        const FString SetPath = AddVariantSet(PrimPath, SetName);
        bool bAdded = false;
        const FString VariantPath = PrimPath + TEXT("{") + SetName + TEXT("=") + VariantName + TEXT("}");
        FindOrAddSpec(VariantPath, EUSDSpecType::Variant, bAdded);
        if (bAdded)
        {
            AppendName(SetPath, TEXT("variantChildren"), VariantName);
            SetField(VariantPath, TEXT("specifier"), MakeEnum(EUSDValueType::Specifier, static_cast<uint8>(EUSDSpecifier::Over)));
        }

        return VariantPath;
    }

    void SetVariantSelection(const FString& PrimPath, const FString& SetName, const FString& VariantName)
    {
        FUSDValue* Selection = FindField(PrimPath, TEXT("variantSelection"));
        if (!Selection)
        {
            Selection = &SetField(PrimPath, TEXT("variantSelection"), MakeValue(EUSDValueType::VariantSelectionMap));
        }

        for (int32 Index = 0; Index + 1 < Selection->Strings.Size(); Index += 2)
        {
            if (Selection->Strings[Index] == SetName)
            {
                Selection->Strings[Index + 1] = VariantName;
                return;
            }
        }

        Selection->Strings.Add(SetName);
        Selection->Strings.Add(VariantName);
    }

    // UsdVariantSet::ClearVariantSelection: the set's selection taken out, the field with it when it's left empty
    void ClearVariantSelection(const FString& PrimPath, const FString& SetName)
    {
        FUSDValue* Selection = FindField(PrimPath, TEXT("variantSelection"));
        for (int32 Index = 0; Selection && Index + 1 < Selection->Strings.Size(); Index += 2)
        {
            if (Selection->Strings[Index] == SetName)
            {
                Selection->Strings.RemoveAt(Index);
                Selection->Strings.RemoveAt(Index);
                break;
            }
        }

        if (Selection && Selection->Strings.IsEmpty())
        {
            ClearField(PrimPath, TEXT("variantSelection"));
        }
    }

    // UsdPrim::CreateAttribute: an attribute spec made once, not custom, its type and variability set where it's first made
    FString CreateAttribute(const FString& PrimPath, const FString& Name, const FString& TypeName, bool bUniform = false)
    {
        const FString Path = PrimPath + TEXT(".") + Name;
        bool bAdded = false;
        FindOrAddSpec(Path, EUSDSpecType::Attribute, bAdded);
        if (bAdded)
        {
            AppendName(PrimPath, TEXT("properties"), Name);
            SetField(Path, TEXT("custom"), MakeBool(false));
            SetField(Path, TEXT("typeName"), MakeText(EUSDValueType::Token, TypeName));
            SetField(Path, TEXT("variability"), MakeEnum(EUSDValueType::Variability, bUniform ? 1 : 0));
        }

        return Path;
    }

    FString CreateRelationship(const FString& PrimPath, const FString& Name, bool bUniform)
    {
        const FString Path = PrimPath + TEXT(".") + Name;
        bool bAdded = false;
        FindOrAddSpec(Path, EUSDSpecType::Relationship, bAdded);
        if (bAdded)
        {
            AppendName(PrimPath, TEXT("properties"), Name);
            SetField(Path, TEXT("custom"), MakeBool(false));
            SetField(Path, TEXT("variability"), MakeEnum(EUSDValueType::Variability, bUniform ? 1 : 0));
        }

        return Path;
    }

    // UsdShadeConnectableAPI::ConnectToSource: the attribute's connections replaced by the one source, with its target spec
    void Connect(const FString& AttributePath, const FString& Source)
    {
        if (const FUSDValue* Existing = FindField(AttributePath, TEXT("connectionPaths")))
        {
            for (const FString& Old : (*Existing->Children)[static_cast<int32>(EUSDListOpPart::Explicit)].Strings)
            {
                RemoveSpec(AttributePath + TEXT("[") + Old + TEXT("]"));
            }
        }

        FUSDValue ListOp = MakeListOp(EUSDValueType::PathListOp);
        ListOp.Data[0] = 1;
        GetChildren(ListOp)[static_cast<int32>(EUSDListOpPart::Explicit)].Strings.Add(Source);
        SetField(AttributePath, TEXT("connectionPaths"), ::Move(ListOp));

        bool bAdded = false;
        FindOrAddSpec(AttributePath + TEXT("[") + Source + TEXT("]"), EUSDSpecType::Connection, bAdded);
    }

    // UsdRelationship::AddTarget at the back of the prepended targets, with its target spec
    void AddTarget(const FString& RelationshipPath, const FString& Target)
    {
        AddListItem(RelationshipPath, TEXT("targetPaths"), EUSDValueType::PathListOp, MakeText(EUSDValueType::Path, Target));
        bool bAdded = false;
        FindOrAddSpec(RelationshipPath + TEXT("[") + Target + TEXT("]"), EUSDSpecType::RelationshipTarget, bAdded);
    }

    // UsdRelationship::SetTargets: the targets replaced by these, explicitly, with their target specs
    void SetTargets(const FString& RelationshipPath, const TArray<FString>& Targets)
    {
        if (const FUSDValue* Existing = FindField(RelationshipPath, TEXT("targetPaths")))
        {
            for (int32 Part = 0; Part < NumListOpParts; ++Part)
            {
                for (const FString& Old : (*Existing->Children)[Part].Strings)
                {
                    RemoveSpec(RelationshipPath + TEXT("[") + Old + TEXT("]"));
                }
            }
        }

        FUSDValue ListOp = MakeListOp(EUSDValueType::PathListOp);
        ListOp.Data[0] = 1;
        for (const FString& Target : Targets)
        {
            GetChildren(ListOp)[static_cast<int32>(EUSDListOpPart::Explicit)].Strings.Add(Target);
            bool bAdded = false;
            FindOrAddSpec(RelationshipPath + TEXT("[") + Target + TEXT("]"), EUSDSpecType::RelationshipTarget, bAdded);
        }

        SetField(RelationshipPath, TEXT("targetPaths"), ::Move(ListOp));
    }

    // UsdReferences::AddInternalReference, at the back of the prepended references
    void AddInternalReference(const FString& PrimPath, const FString& Target)
    {
        FUSDValue Item = MakeValue(EUSDValueType::Reference);
        Item.Strings.Add(FString());
        Item.Strings.Add(Target);
        AppendBytes<double>(Item.Data, 0.0);
        AppendBytes<double>(Item.Data, 1.0);
        FUSDValue CustomData = MakeValue(EUSDValueType::Dictionary);
        GetChildren(CustomData);
        GetChildren(Item).Add(::Move(CustomData));
        AddListItem(PrimPath, TEXT("references"), EUSDValueType::ReferenceListOp, ::Move(Item));
    }

    void AddListItem(const FString& Path, const CHAR_T* Name, EUSDValueType ListOpType, FUSDValue&& Item)
    {
        FUSDValue* ListOp = FindField(Path, Name);
        if (!ListOp)
        {
            ListOp = &SetField(Path, Name, MakeListOp(ListOpType));
        }

        FUSDValue& Prepended = GetChildren(*ListOp)[static_cast<int32>(EUSDListOpPart::Prepended)];
        if (ListOpType == EUSDValueType::ReferenceListOp)
        {
            for (const FUSDValue& Existing : GetChildren(Prepended))
            {
                if (Existing.Strings == Item.Strings)
                {
                    return;
                }
            }

            GetChildren(Prepended).Add(::Move(Item));
        }
        else if (!Prepended.Strings.Contains(Item.Strings[0]))
        {
            Prepended.Strings.Add(Item.Strings[0]);
        }
    }

    void AppendName(const FString& Path, const CHAR_T* Name, const FString& Child)
    {
        FUSDValue* List = FindField(Path, Name);
        if (!List)
        {
            List = &SetField(Path, Name, MakeValue(EUSDValueType::TokenVector));
        }

        if (!List->Strings.Contains(Child))
        {
            List->Strings.Add(Child);
        }
    }

    static FString GetParentPath(const FString& Path)
    {
        int32 Slash = Path.Length() - 1;
        while (Slash > 0 && Path[Slash] != '/')
        {
            --Slash;
        }

        return Slash <= 0 ? FString(TEXT("/")) : Path.SubString(0, Slash);
    }

    static FString GetNameOf(const FString& Path)
    {
        int32 Slash = Path.Length() - 1;
        while (Slash >= 0 && Path[Slash] != '/')
        {
            --Slash;
        }

        return Path.SubString(Slash + 1, Path.Length() - Slash - 1);
    }

    static FString AppendChild(const FString& Path, const FString& Name)
    {
        return Path == TEXT("/") ? TEXT("/") + Name : Path + TEXT("/") + Name;
    }

private:
    int32 FindOrAddSpec(const FString& Path, EUSDSpecType Type, bool& bOutAdded)
    {
        if (const int32* Existing = Layer.SpecIndices.Find(Path))
        {
            bOutAdded = false;
            return *Existing;
        }

        bOutAdded = true;
        const int32 Index = Layer.Specs.Size();
        FUSDSpec& Spec = Layer.Specs.Emplace();
        Spec.Path = Path;
        Spec.Type = Type;
        Layer.SpecIndices.Add(Path, Index);
        return Index;
    }

    void RemoveSpec(const FString& Path)
    {
        const int32* Index = Layer.SpecIndices.Find(Path);
        if (!Index)
        {
            return;
        }

        const int32 Removed = *Index;
        Layer.Specs.RemoveAt(Removed);
        Layer.SpecIndices.Clear();
        for (int32 Spec = 0; Spec < Layer.Specs.Size(); ++Spec)
        {
            Layer.SpecIndices.Add(Layer.Specs[Spec].Path, Spec);
        }
    }

    FUSDLayer& Layer;
};

// mx::trimSpaces: spaces at either end taken off
static FString TrimSpaces(const FString& Text)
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

// UsdMtlxGetUsdType: the USD type of a MaterialX type, or none for one USD has no type for
struct FUSDMaterialXType
{
    const CHAR_T* MaterialX;
    const CHAR_T* USD;
    EUSDValueType Value;
    bool          bArray;
};

static const FUSDMaterialXType MaterialXTypes[] =
{
    { TEXT("boolean"),       TEXT("bool"),      EUSDValueType::Bool,        false },
    { TEXT("color3array"),   TEXT("color3f[]"), EUSDValueType::Vec3f,       true },
    { TEXT("color3"),        TEXT("color3f"),   EUSDValueType::Vec3f,       false },
    { TEXT("color4array"),   TEXT("color4f[]"), EUSDValueType::Vec4f,       true },
    { TEXT("color4"),        TEXT("color4f"),   EUSDValueType::Vec4f,       false },
    { TEXT("filename"),      TEXT("asset"),     EUSDValueType::AssetPath,   false },
    { TEXT("floatarray"),    TEXT("float[]"),   EUSDValueType::Float,       true },
    { TEXT("float"),         TEXT("float"),     EUSDValueType::Float,       false },
    { TEXT("geomnamearray"), TEXT("string[]"),  EUSDValueType::String,      true },
    { TEXT("geomname"),      TEXT("string"),    EUSDValueType::String,      false },
    { TEXT("integerarray"),  TEXT("int[]"),     EUSDValueType::Int,         true },
    { TEXT("integer"),       TEXT("int"),       EUSDValueType::Int,         false },
    { TEXT("matrix33"),      TEXT("matrix3d"),  EUSDValueType::Matrix3d,    false },
    { TEXT("matrix44"),      TEXT("matrix4d"),  EUSDValueType::Matrix4d,    false },
    { TEXT("stringarray"),   TEXT("string[]"),  EUSDValueType::String,      true },
    { TEXT("string"),        TEXT("string"),    EUSDValueType::String,      false },
    { TEXT("surfaceshader"), TEXT("token"),     EUSDValueType::Token,       false },
    { TEXT("vector2array"),  TEXT("float2[]"),  EUSDValueType::Vec2f,       true },
    { TEXT("vector2"),       TEXT("float2"),    EUSDValueType::Vec2f,       false },
    { TEXT("vector3array"),  TEXT("float3[]"),  EUSDValueType::Vec3f,       true },
    { TEXT("vector3"),       TEXT("float3"),    EUSDValueType::Vec3f,       false },
    { TEXT("vector4array"),  TEXT("float4[]"),  EUSDValueType::Vec4f,       true },
    { TEXT("vector4"),       TEXT("float4"),    EUSDValueType::Vec4f,       false },
};

static const FUSDMaterialXType* FindMaterialXType(const FString& Type)
{
    for (const FUSDMaterialXType& Entry : MaterialXTypes)
    {
        if (Type == Entry.MaterialX)
        {
            return &Entry;
        }
    }

    return nullptr;
}

// A number as an istream reads one into a float or an int, its longest valid start taken
static bool ParseMaterialXFloat(const FString& Text, float& OutValue)
{
    double Value = 0.0;
    if (!FMaterialXStrings::ParseValue(Text, FString(TEXT("float")), Value))
    {
        return false;
    }

    std::string Narrow;
    for (int32 Index = 0; Index < Text.Length(); ++Index)
    {
        Narrow += static_cast<char>(Text[Index]);
    }

    OutValue = std::strtof(Narrow.c_str(), nullptr);
    return true;
}

// _GetUsdValue: a value string read as MaterialX's Value reads its type and cast to the USD value of the attribute's type; nothing for a
// string that doesn't read, or a value a USD attribute of the type can't hold
static bool MakeMaterialXValue(const FString& ValueString, const FString& Type, FUSDValue& OutValue)
{
    if (ValueString.IsEmpty())
    {
        return false;
    }

    const FUSDMaterialXType* USDType = FindMaterialXType(Type);
    if (!USDType || USDType->Value == EUSDValueType::Token)
    {
        return false;
    }

    OutValue = MakeValue(USDType->Value, USDType->bArray);
    if (USDType->Value == EUSDValueType::AssetPath || USDType->Value == EUSDValueType::String)
    {
        if (!USDType->bArray)
        {
            OutValue.Strings.Add(ValueString);
            return true;
        }

        if (Type != TEXT("stringarray"))
        {
            return false;
        }

        for (const FString& Token : FMaterialXStrings::Split(ValueString, TEXT(",")))
        {
            OutValue.Strings.Add(TrimSpaces(Token));
        }

        return true;
    }

    if (USDType->Value == EUSDValueType::Bool)
    {
        if (ValueString != TEXT("true") && ValueString != TEXT("false"))
        {
            return false;
        }

        OutValue.Data.Add(ValueString == TEXT("true") ? 1 : 0);
        return true;
    }

    if (USDType->Value == EUSDValueType::Int || USDType->Value == EUSDValueType::Float)
    {
        // Arrays of numbers split on commas, each trimmed; a single number taken whole
        TArray<FString> Elements;
        if (USDType->bArray)
        {
            Elements = FMaterialXStrings::Split(ValueString, TEXT(","));
        }
        else
        {
            Elements.Add(ValueString);
        }

        TArray<uint8> Bytes;
        for (const FString& Element : Elements)
        {
            if (USDType->Value == EUSDValueType::Int)
            {
                int32 Number = 0;
                if (!FMaterialXStrings::ParseLeadingInt(Element, Number))
                {
                    return false;
                }

                AppendBytes<int32>(Bytes, Number);
            }
            else
            {
                float Number = 0.0f;
                if (!ParseMaterialXFloat(Element, Number))
                {
                    return false;
                }

                AppendBytes<float>(Bytes, Number);
            }
        }

        OutValue.Data.Append(Bytes.Data(), Bytes.Size());
        return true;
    }

    if (USDType->bArray)
    {
        return false;
    }

    // Vectors, colours and matrices: exactly as many components as the type has
    const bool bMatrix = USDType->Value == EUSDValueType::Matrix3d || USDType->Value == EUSDValueType::Matrix4d;
    const int32 NumComponents = USD::GetNumComponents(USDType->Value);
    const TArray<FString> Tokens = FMaterialXStrings::Split(ValueString, TEXT(", "));
    if (Tokens.Size() != NumComponents)
    {
        return false;
    }

    TArray<uint8> Bytes;
    for (const FString& Token : Tokens)
    {
        float Number = 0.0f;
        if (!ParseMaterialXFloat(Token, Number))
        {
            return false;
        }

        if (bMatrix)
        {
            AppendBytes<double>(Bytes, static_cast<double>(Number));
        }
        else
        {
            AppendBytes<float>(Bytes, Number);
        }
    }

    OutValue.Data.Append(Bytes.Data(), Bytes.Size());
    return true;
}

// SdrVersion as UsdMtlxGetVersion makes one: major and minor numbers, invalid when unset or unread, and whether it's the default
struct FUSDMaterialXVersion
{
    int32 Major    = 0;
    int32 Minor    = 0;
    bool  bValid   = false;
    bool  bDefault = false;

    bool operator==(const FUSDMaterialXVersion& Other) const
    {
        return Major == Other.Major && Minor == Other.Minor && bValid == Other.bValid;
    }
};

static FUSDMaterialXVersion ParseVersion(const FString& Text)
{
    FUSDMaterialXVersion Version;
    const TArray<FString> Parts = FMaterialXStrings::Split(Text, TEXT("."));
    int32 Major = 0;
    int32 Minor = 0;
    const auto IsWholeNumber = [](const FString& Part, int32& OutNumber)
    {
        if (Part.IsEmpty())
        {
            return false;
        }

        for (int32 Index = 0; Index < Part.Length(); ++Index)
        {
            if (Part[Index] < '0' || Part[Index] > '9')
            {
                return false;
            }
        }

        return FMaterialXStrings::ParseLeadingInt(Part, OutNumber);
    };

    if ((Parts.Size() == 1 && IsWholeNumber(Parts[0], Major)) || (Parts.Size() == 2 && IsWholeNumber(Parts[0], Major) && IsWholeNumber(Parts[1], Minor)))
    {
        Version.Major  = Major;
        Version.Minor  = Minor;
        Version.bValid = Major > 0 || Minor > 0;
    }

    return Version;
}

static FUSDMaterialXVersion GetVersion(const FMaterialXElement& Element, bool* bOutImplicitDefault = nullptr)
{
    FUSDMaterialXVersion Version;
    Version.bDefault = true;
    const FString& Text = Element.GetAttribute(TEXT("version"));
    if (!Text.IsEmpty())
    {
        const FUSDMaterialXVersion Parsed = ParseVersion(Text);
        if (Parsed.bValid)
        {
            Version = Parsed;
        }
    }

    if (bOutImplicitDefault)
    {
        const bool bDefault = Element.GetAttribute(TEXT("isdefaultversion")) == TEXT("true");
        *bOutImplicitDefault = !bDefault;
        Version.bDefault = bDefault ? true : Version.bDefault;
    }

    return Version;
}

// usdMtlx's _MakeName: a MaterialX name as a prim or property name, its first namespace colon made two underscores
static FString MakeName(const FString& Name)
{
    for (int32 Index = 0; Index < Name.Length(); ++Index)
    {
        if (Name[Index] == ':')
        {
            return Name.SubString(0, Index) + TEXT("__") + Name.SubString(Index + 1, Name.Length() - Index - 1);
        }
    }

    return Name;
}

static TArray<FMaterialXElement*> GetNodeChildren(const FMaterialXElement& Container)
{
    TArray<FMaterialXElement*> Nodes;
    for (const TUniquePtr<FMaterialXElement>& Child : Container.GetChildren())
    {
        if (Child->GetClass() == EMaterialXElementClass::Node)
        {
            Nodes.Add(Child.Get());
        }
    }

    return Nodes;
}

class FUSDMaterialXReader;

// usdMtlx's _NodeGraphBuilder: a node graph prim with its interface inputs, a shader per node, and its outputs connected
class FUSDMaterialXGraphBuilder
{
public:
    FUSDMaterialXGraphBuilder(FUSDMaterialXReader& InReader, FUSDLayerAuthor& InAuthor)
        : Reader(InReader)
        , Author(InAuthor)
    {
    }

    void SetNodeDefInterface(const FMaterialXElement* InNodeDef)
    {
        NodeDef = InNodeDef;
    }

    void SetContainer(const FMaterialXElement* InContainer)
    {
        Container = InContainer;
    }

    void SetTarget(const FString& InPath)
    {
        Path = InPath;
    }

    // The prim built and the names of the shaders behind its outputs
    bool Build();

private:
    struct FInput
    {
        const FMaterialXElement* Element;
        FString                  Attribute;
    };

    struct FOutput
    {
        FString Name;
        FString Attribute;
    };

    FString AddInputCommon(const FMaterialXElement& Value, const FString& PrimPath, bool bInterface);
    FString AddOutput(const FMaterialXElement& Typed, const FMaterialXElement& Owner, const FString& PrimPath);
    void AddNode(const FMaterialXElement& Node, const FString& ParentPath);
    void ConnectPorts(const FMaterialXElement& Downstream, const FString& DownstreamAttribute);
    void ConnectPorts(const FString& UpstreamAttribute, const FString& DownstreamAttribute);

    FUSDMaterialXReader&     Reader;
    FUSDLayerAuthor&         Author;
    const FMaterialXElement* NodeDef   = nullptr;
    const FMaterialXElement* Container = nullptr;
    FString                  Path;

    TArray<TPair<FString, FString>> InterfaceNames;
    TArray<FInput>                  Inputs;
    TArray<TPair<FString, TArray<FOutput>>> Outputs;
};

class FUSDMaterialXReader
{
public:
    FUSDMaterialXReader(const FMaterialXDocument& InDocument, const FMaterialXDocument* InLibrary, FUSDLayer& InLayer, TArray<FString>& InWarnings)
        : Document(InDocument)
        , Library(InLibrary)
        , Author(InLayer)
        , Warnings(InWarnings)
    {
        if (Library)
        {
            for (FMaterialXTreeWalk Walk(&Library->GetRoot()); FMaterialXElement* Element = Walk.Get(); Walk.Next())
            {
                if (!Element->GetSourceURI().IsEmpty() && !LibrarySources.Contains(Element->GetSourceURI()))
                {
                    LibrarySources.Add(Element->GetSourceURI());
                }
            }
        }
    }

    void Read();

    void Warn(const FString& Warning)
    {
        if (!Warnings.Contains(Warning))
        {
            Warnings.Add(Warning);
        }
    }

    // _GetNodeDef: the node's own definition in its document, or one matched there and then in the standard library
    const FMaterialXElement* GetNodeDef(const FMaterialXElement& Node) const
    {
        if (const FMaterialXElement* Found = Node.GetNodeDef())
        {
            return Found;
        }

        const FString& Type = Node.GetType();
        const bool bShader = Type == TEXT("surfaceshader") || Type == TEXT("displacementshader") || Type == TEXT("volumeshader") || Type == TEXT("lightshader");
        return FindMatchingNodeDef(Node, bShader ? nullptr : &Node);
    }

    const FMaterialXElement* FindMatchingNodeDef(const FMaterialXElement& Node, const FMaterialXElement* Interface) const
    {
        const FUSDMaterialXVersion Version = GetVersion(Node);
        if (const FMaterialXElement* Found = FindMatchingNodeDef(Node.GetDocument(), Interface, Node.GetCategory(), Node.GetType(), Version, Node.GetAttribute(TEXT("target"))))
        {
            return Found;
        }

        if (!Library)
        {
            return nullptr;
        }

        if (Node.HasAttribute(TEXT("nodedef")))
        {
            if (const FMaterialXElement* Named = Library->GetRoot().GetChildOfClass(EMaterialXElementClass::NodeDef, Node.GetAttribute(TEXT("nodedef"))))
            {
                return Named;
            }
        }

        return FindMatchingNodeDef(*Library, Interface, Node.GetCategory(), Node.GetType(), Version, Node.GetAttribute(TEXT("target")));
    }

    static const FMaterialXElement* FindMatchingNodeDef(const FMaterialXDocument& Source, const FMaterialXElement* Interface, const FString& Function, const FString& Type,
                                                        const FUSDMaterialXVersion& Version, const FString& Target)
    {
        const FMaterialXElement* Result = nullptr;
        for (const FMaterialXElement* Candidate : Source.GetMatchingNodeDefs(Function))
        {
            if (!FMaterialXStrings::TargetStringsMatch(Target, Candidate->GetAttribute(TEXT("target"))) || (Interface && !HasExactInputMatch(*Interface, *Candidate))
                || Candidate->GetType() != Type)
            {
                continue;
            }

            bool bImplicitDefault = false;
            const FUSDMaterialXVersion CandidateVersion = GetVersion(*Candidate, &bImplicitDefault);
            if (Version.bDefault)
            {
                if (bImplicitDefault)
                {
                    Result = Candidate;
                }
                else if (CandidateVersion.bDefault)
                {
                    Result = Candidate;
                    break;
                }
            }
            else if (Version == CandidateVersion)
            {
                Result = Candidate;
                break;
            }
        }

        return Result;
    }

    static bool HasExactInputMatch(const FMaterialXElement& Interface, const FMaterialXElement& Declaration)
    {
        for (const FMaterialXElement* Input : Interface.GetActiveInputs())
        {
            const FMaterialXElement* DeclarationInput = Declaration.GetActiveInput(Input->GetName());
            if (!DeclarationInput || DeclarationInput->GetType() != Input->GetType())
            {
                return false;
            }
        }

        return true;
    }

    // _GetInheritanceStack: a definition and the ones it inherits from in its document, the most basic first
    static TArray<const FMaterialXElement*> GetInheritanceStack(const FMaterialXElement& MostDerived)
    {
        TArray<const FMaterialXElement*> Stack;
        const FMaterialXElement& Root = MostDerived.GetDocument().GetRoot();
        for (const FMaterialXElement* Element = &MostDerived; Element && !Stack.Contains(Element);
             Element = Root.GetChild(Element->GetAttribute(TEXT("inherit"))))
        {
            if (Element->GetClass() != MostDerived.GetClass())
            {
                break;
            }

            Stack.Add(Element);
        }

        TArray<const FMaterialXElement*> Reversed;
        for (int32 Index = Stack.Size() - 1; Index >= 0; --Index)
        {
            Reversed.Add(Stack[Index]);
        }

        return Reversed;
    }

    // _IsLocalCustomNode: a definition from outside the standard library implemented as a node graph, which a shader names as its source
    bool IsLocalCustomNode(const FMaterialXElement* NodeDef, FString& OutURI) const
    {
        if (!NodeDef)
        {
            return false;
        }

        // A source relative to its document resolved against the document's folder and normalized, as TfNormPath writes it; an absolute
        // one as MaterialX's FilePath writes it, in the platform's own form
        OutURI = NodeDef->GetActiveSourceURI();
        if (LibrarySources.Contains(OutURI))
        {
            return false;
        }

        const bool bAbsolute = (OutURI.Length() > 1 && OutURI[1] == ':') || OutURI.StartsWith(TEXT("/")) || OutURI.StartsWith(TEXT("\\"));
        if (!bAbsolute && NodeDef->GetParent())
        {
            const FString& DocumentURI = NodeDef->GetParent()->GetActiveSourceURI();
            int32 Separator = DocumentURI.Length() - 1;
            while (Separator >= 0 && DocumentURI[Separator] != '/' && DocumentURI[Separator] != '\\')
            {
                --Separator;
            }

            OutURI = NormalizeURI(DocumentURI.SubString(0, Separator + 1) + OutURI);
        }
#if PLATFORM_WINDOWS
        else
        {
            for (int32 Index = 0; Index < OutURI.Length(); ++Index)
            {
                OutURI[Index] = OutURI[Index] == '/' ? '\\' : OutURI[Index];
            }
        }
#endif

        TArray<FMaterialXElement*> Implementations = NodeDef->GetDocument().GetMatchingImplementations(NodeDef->GetQualifiedName(NodeDef->GetName()));
        Implementations.Append(NodeDef->GetDocument().GetMatchingImplementations(NodeDef->GetName()));
        return !Implementations.IsEmpty() && Implementations[0]->GetClass() == EMaterialXElementClass::NodeGraph;
    }

    // TfNormPath: forward slashes, . and .. taken out
    static FString NormalizeURI(const FString& Path)
    {
        FString Unified = Path;
        for (int32 Index = 0; Index < Unified.Length(); ++Index)
        {
            Unified[Index] = Unified[Index] == '\\' ? '/' : Unified[Index];
        }

        const bool bLeading = Unified.StartsWith(TEXT("/"));
        TArray<FString> Parts;
        for (const FString& Part : FMaterialXStrings::Split(Unified, TEXT("/")))
        {
            if (Part == TEXT(".."))
            {
                if (!Parts.IsEmpty() && Parts.Last() != TEXT(".."))
                {
                    Parts.Pop();
                }
                else if (!bLeading)
                {
                    Parts.Add(Part);
                }
            }
            else if (Part != TEXT("."))
            {
                Parts.Add(Part);
            }
        }

        return (bLeading ? FString(TEXT("/")) : FString()) + FMaterialXStrings::Join(Parts, TEXT("/"));
    }

    void SetSourceAsset(const FString& ShaderPath, const FString& URI, const FMaterialXElement& NodeDef)
    {
        const FString Source = Author.CreateAttribute(ShaderPath, TEXT("info:implementationSource"), TEXT("token"), true);
        Author.SetField(Source, TEXT("default"), MakeText(EUSDValueType::Token, TEXT("sourceAsset")));
        const FString Asset = Author.CreateAttribute(ShaderPath, TEXT("info:mtlx:sourceAsset"), TEXT("asset"), true);
        Author.SetField(Asset, TEXT("default"), MakeText(EUSDValueType::AssetPath, URI));
        const FString SubIdentifier = Author.CreateAttribute(ShaderPath, TEXT("info:mtlx:sourceAsset:subIdentifier"), TEXT("token"), true);
        Author.SetField(SubIdentifier, TEXT("default"), MakeText(EUSDValueType::Token, NodeDef.GetName()));
    }

    // _MakeInput: an input of the value's type, a token with its render type for a type USD has none for; nothing for an untyped value
    FString MakeInput(const FString& PrimPath, const FMaterialXElement& Typed)
    {
        const FString& Type = Typed.GetAttribute(TEXT("type"));
        if (Type.IsEmpty())
        {
            return FString();
        }

        const FUSDMaterialXType* USDType = FindMaterialXType(Type);
        const FString Attribute = Author.CreateAttribute(PrimPath, TEXT("inputs:") + MakeName(Typed.GetName()), USDType ? FString(USDType->USD) : FString(TEXT("token")));
        if (!USDType)
        {
            Author.SetField(Attribute, TEXT("renderType"), MakeText(EUSDValueType::Token, Type));
        }

        return Attribute;
    }

    // _CopyValue: the value, a value curve's samples, and the colour space where it differs from the document's on a colour or colour image
    void CopyValue(const FString& Attribute, const FMaterialXElement& Value)
    {
        if (Attribute.IsEmpty())
        {
            return;
        }

        FUSDValue Converted;
        if (MakeMaterialXValue(Value.GetAttribute(TEXT("value")), Value.GetAttribute(TEXT("type")), Converted) && MatchesAttributeType(Attribute))
        {
            Author.SetField(Attribute, TEXT("default"), ::Move(Converted));
        }

        CopyValueCurve(Attribute, Value);

        const FString& ColorSpace = Value.GetActiveColorSpace();
        if (!ColorSpace.IsEmpty() && ColorSpace != Value.GetDocument().GetRoot().GetActiveColorSpace() && TypeSupportsColorSpace(Value))
        {
            Author.SetField(Attribute, TEXT("colorSpace"), MakeText(EUSDValueType::Token, ColorSpace));
        }
    }

    bool MatchesAttributeType(const FString& Attribute)
    {
        const FUSDValue* TypeName = Author.FindField(Attribute, TEXT("typeName"));
        return !(TypeName && !TypeName->Strings.IsEmpty() && TypeName->Strings[0] == TEXT("token"));
    }

    void CopyValueCurve(const FString& Attribute, const FMaterialXElement& Value)
    {
        const FString& Curve = Value.GetAttribute(TEXT("valuecurve"));
        const FString& Range = Value.GetAttribute(TEXT("valuerange"));
        if (Curve.IsEmpty() || Range.IsEmpty() || Value.GetAttribute(TEXT("type")).EndsWith(TEXT("array")))
        {
            return;
        }

        TArray<FUSDValue> Values;
        for (const FString& Element : FMaterialXStrings::Split(Curve, TEXT(",")))
        {
            FUSDValue Converted;
            if (!MakeMaterialXValue(TrimSpaces(Element), Value.GetAttribute(TEXT("type")), Converted))
            {
                Warn(FString::Printf(TEXT("Failed to parse valuecurve '%s' on '%s';  ignoring"), *Curve, *Value.GetNamePath()));
                return;
            }

            Values.Add(::Move(Converted));
        }

        const TArray<FString> Bounds = FMaterialXStrings::Split(Range, TEXT(","));
        int32 First = 0;
        int32 Last = 0;
        if (Bounds.Size() != 2 || !FMaterialXStrings::ParseLeadingInt(Bounds[0], First) || !FMaterialXStrings::ParseLeadingInt(Bounds[1], Last) || Last < First
            || Values.Size() != Last - First + 1)
        {
            Warn(FString::Printf(TEXT("valuerange '%s' doesn't fit valuecurve on '%s';  ignoring"), *Range, *Value.GetNamePath()));
            return;
        }

        FUSDValue Samples = MakeValue(EUSDValueType::TimeSamples);
        TArray<uint8> Times;
        for (int32 Frame = First; Frame <= Last; ++Frame)
        {
            AppendBytes<double>(Times, static_cast<double>(Frame));
            GetChildren(Samples).Add(::Move(Values[Frame - First]));
        }

        Samples.Data.Append(Times.Data(), Times.Size());

        Author.SetField(Attribute, TEXT("timeSamples"), ::Move(Samples));
    }

    bool TypeSupportsColorSpace(const FMaterialXElement& Value) const
    {
        const FString& Type = Value.GetType();
        if (Type == TEXT("color3") || Type == TEXT("color4"))
        {
            return true;
        }

        if (Type != TEXT("filename") || !Value.GetParent())
        {
            return false;
        }

        const FMaterialXElement* Parent = Value.GetParent();
        const FMaterialXElement* ParentNodeDef = Parent->GetClass() == EMaterialXElementClass::Node ? GetNodeDef(*Parent)
            : Parent->GetClass() == EMaterialXElementClass::NodeDef ? Parent : nullptr;
        for (const FMaterialXElement* Output : ParentNodeDef ? ParentNodeDef->GetOutputs() : TArray<FMaterialXElement*>())
        {
            if (Output->GetType() == TEXT("color3") || Output->GetType() == TEXT("color4"))
            {
                return true;
            }
        }

        return false;
    }

    // _SetCoreUIAttributes: an element's doc as documentation; its UI position needs NodeGraphNodeAPI applied, which usdMtlx never does
    void SetCoreUIAttributes(const FString& Path, const FMaterialXElement& Element)
    {
        const FString& Doc = Element.GetAttribute(TEXT("doc"));
        if (!Doc.IsEmpty())
        {
            Author.SetField(Path, TEXT("documentation"), MakeText(EUSDValueType::String, Doc));
        }
    }

    // _SetUIAttributes: help text, enum values as allowed tokens, folder and name for display, and the doc
    void SetUIAttributes(const FString& Attribute, const FMaterialXElement& Element)
    {
        if (Attribute.IsEmpty())
        {
            return;
        }

        const FString& HelpText = Element.GetAttribute(TEXT("helptext"));
        if (!HelpText.IsEmpty())
        {
            Author.SetField(Attribute, TEXT("documentation"), MakeText(EUSDValueType::String, HelpText));
        }

        const FString& Enum = Element.GetAttribute(TEXT("enum"));
        if (!Enum.IsEmpty())
        {
            FUSDValue Allowed = MakeValue(EUSDValueType::TokenVector);
            for (const FString& Token : FMaterialXStrings::Split(Enum, TEXT(",")))
            {
                Allowed.Strings.Add(TrimSpaces(Token));
            }

            if (!Allowed.Strings.IsEmpty())
            {
                Author.SetField(Attribute, TEXT("allowedTokens"), ::Move(Allowed));
            }
        }

        const FString& Folder = Element.GetAttribute(TEXT("uifolder"));
        if (!Folder.IsEmpty())
        {
            FString Group = Folder;
            for (int32 Index = 0; Index < Group.Length(); ++Index)
            {
                if (Group[Index] == '/')
                {
                    Group[Index] = ':';
                }
            }

            Author.SetField(Attribute, TEXT("displayGroup"), MakeText(EUSDValueType::String, Group));
        }

        const FString& UIName = Element.GetAttribute(TEXT("uiname"));
        if (!UIName.IsEmpty())
        {
            Author.SetField(Attribute, TEXT("displayName"), MakeText(EUSDValueType::String, UIName));
        }

        SetCoreUIAttributes(Attribute, Element);
    }

    // _AddReference: a prim at a path referencing a node graph, unless a node graph is there already
    FString AddReference(const FString& Owner, const FString& ReferencingPath)
    {
        if (const FUSDValue* Type = Author.FindField(ReferencingPath, TEXT("typeName")))
        {
            if (!Type->Strings.IsEmpty() && Type->Strings[0] == TEXT("NodeGraph"))
            {
                return ReferencingPath;
            }

            if (!Type->Strings.IsEmpty() && !Type->Strings[0].IsEmpty())
            {
                Warn(FString::Printf(TEXT("Can't create node graph at <%s>; a '%s' already exists"), *ReferencingPath, *Type->Strings[0]));
                return FString();
            }
        }

        if (IsNodeGraphThroughReferences(ReferencingPath))
        {
            return ReferencingPath;
        }

        Author.DefinePrim(ReferencingPath);
        Author.AddInternalReference(ReferencingPath, Owner);
        return ReferencingPath;
    }

    bool IsNodeGraphThroughReferences(const FString& Path)
    {
        const FUSDValue* References = Author.FindField(Path, TEXT("references"));
        if (!References)
        {
            return false;
        }

        const FUSDValue& Prepended = (*References->Children)[static_cast<int32>(EUSDListOpPart::Prepended)];
        if (!Prepended.Children)
        {
            return false;
        }

        for (const FUSDValue& Item : *Prepended.Children)
        {
            const FUSDValue* Type = Item.Strings.Size() > 1 ? Author.FindField(Item.Strings[1], TEXT("typeName")) : nullptr;
            if (Type && !Type->Strings.IsEmpty() && Type->Strings[0] == TEXT("NodeGraph"))
            {
                return true;
            }
        }

        return false;
    }

    FUSDLayerAuthor& GetAuthor()
    {
        return Author;
    }

    // Whether the stage this layer makes has a defined prim at a path: a def spec here, or one an ancestor's internal reference brings in
    bool IsDefined(const FString& Path, int32 Depth = 0)
    {
        if (Depth > 32)
        {
            return false;
        }

        if (const FUSDValue* Specifier = Author.FindField(Path, TEXT("specifier")))
        {
            if (!Specifier->Data.IsEmpty() && Specifier->Data[0] == static_cast<uint8>(EUSDSpecifier::Def))
            {
                return true;
            }
        }

        for (FString Ancestor = Path; !Ancestor.IsEmpty() && Ancestor != TEXT("/"); Ancestor = FUSDLayerAuthor::GetParentPath(Ancestor))
        {
            const FUSDValue* References = Author.FindField(Ancestor, TEXT("references"));
            const FUSDValue* Prepended = References && References->Children ? &(*References->Children)[static_cast<int32>(EUSDListOpPart::Prepended)] : nullptr;
            for (int32 Index = 0; Prepended && Prepended->Children && Index < Prepended->Children->Size(); ++Index)
            {
                const FUSDValue& Item = (*Prepended->Children)[Index];
                if (Item.Strings.Size() > 1 && IsDefined(Item.Strings[1] + Path.SubString(Ancestor.Length(), Path.Length() - Ancestor.Length()), Depth + 1))
                {
                    return true;
                }
            }
        }

        return false;
    }

    // UsdStage::DefinePrim: nothing authored for a prim the stage defines already; otherwise undefined ancestors defined, specs the layer
    // lacks between them made overs, and the prim defined
    void DefinePrim(const FString& Path)
    {
        if (IsDefined(Path))
        {
            return;
        }

        const FString Parent = FUSDLayerAuthor::GetParentPath(Path);
        if (Parent != TEXT("/") && !IsDefined(Parent))
        {
            DefinePrim(Parent);
        }

        Author.EnsureOver(Parent);
        Author.DefinePrim(Path);
    }

    const FMaterialXDocument& Document;
    const FMaterialXDocument* Library;

private:
    struct FNodeGraph
    {
        const FMaterialXElement* Source = nullptr;
        bool                     bImplicit = false;
        FString                  OwnerPath;
    };

    struct FVariantValue
    {
        FString                  Name;
        const FMaterialXElement* Value;
    };

    struct FVariant
    {
        FString               Name;
        TArray<FVariantValue> Values;
    };

    struct FVariantSet
    {
        FString          Name;
        TArray<FVariant> Variants;
    };

    struct FMaterialAssignVariants
    {
        const FMaterialXElement* Assign;
        TArray<TPair<FString, FString>> Selections;
    };

    FNodeGraph* AddNodeGraph(const FMaterialXElement* Graph, bool bImplicit);
    FNodeGraph* AddNodeGraphWithDef(const FMaterialXElement& Graph);
    void BeginMaterial(const FMaterialXElement& Material);
    bool AddShaderNode(const FMaterialXElement& Shader);
    void BindNodeGraph(const FMaterialXElement& Input, const FString& ShaderPath, const FNodeGraph& Graph);
    FString GetGraphOutput(const FNodeGraph& Graph, const FString& ReferencingPath, const FString& Name);
    void AddShaderOutputs(const FString& ShaderPath, const FMaterialXElement& Typed);
    TArray<const FMaterialXElement*> GetShaderNodes(const FMaterialXElement& Material, const FString& Type) const;
    void ReadMaterials();
    bool ReadCollections();
    FString AddCollection(const FMaterialXElement& Collection, TArray<const FMaterialXElement*>& Visited);
    FString AddGeomExpression(const FMaterialXElement& Element);
    void AddGeom(const FString& Relationship, const FString& Path);
    void ReadVariants();
    void ReadLooks(bool bHasCollections);
    void ReadLook(const FMaterialXElement& Look, const FString& RootPath, bool bHasCollections, const TArray<FMaterialAssignVariants>& Assignments);
    TArray<TPair<FString, FString>> GetVariantAssigns(const FMaterialXElement& Element, TArray<FString>& Seen) const;

    FUSDLayerAuthor  Author;
    TArray<FString>& Warnings;
    TArray<FString>  LibrarySources;

    const FString MaterialXPath   = TEXT("/MaterialX");
    const FString CollectionsPath = TEXT("/MaterialX/Collections");
    const FString LooksPath       = TEXT("/MaterialX/Looks");
    const FString MaterialsPath   = TEXT("/MaterialX/Materials");
    const FString NodeGraphsPath  = TEXT("/MaterialX/NodeGraphs");
    const FString ShadersPath     = TEXT("/MaterialX/Shaders");

    TArray<TUniquePtr<FNodeGraph>>  NodeGraphs;
    TArray<TPair<FString, FString>> Materials;
    TArray<TPair<FString, FString>> Collections;
    TArray<TPair<FString, FString>> GeomSets;
    TArray<TPair<const FMaterialXElement*, FString>> CollectionMapping;
    TArray<FVariantSet> VariantSets;
    TArray<FString>     VariantSetOrder;
    int32 NextGeomIndex = 1;

    const FMaterialXElement* CurrentMaterial = nullptr;
    FString                  CurrentMaterialPath;

    friend class FUSDMaterialXGraphBuilder;
};

bool FUSDMaterialXGraphBuilder::Build()
{
    Author.DefinePrim(Path, TEXT("NodeGraph"));
    const bool bExplicit = Container->GetClass() == EMaterialXElementClass::NodeGraph;
    if (bExplicit)
    {
        Reader.SetCoreUIAttributes(Path, *Container);
        if (NodeDef)
        {
            for (const FMaterialXElement* Definition : FUSDMaterialXReader::GetInheritanceStack(*NodeDef))
            {
                for (const FMaterialXElement* Input : Definition->GetInputs())
                {
                    Inputs.Add({ Input, AddInputCommon(*Input, Path, true) });
                }
            }
        }

        for (const FMaterialXElement* Input : Container->GetInputs())
        {
            Inputs.Add({ Input, AddInputCommon(*Input, Path, true) });
        }
    }

    for (const FMaterialXElement* Node : GetNodeChildren(*Container))
    {
        const FString& Type = Node->GetAttribute(TEXT("type"));
        if (!bExplicit && (Type == TEXT("material") || Type == TEXT("surfaceshader")))
        {
            continue;
        }

        AddNode(*Node, Path);
    }

    for (const FInput& Input : Inputs)
    {
        if (Input.Element->IsPortElement())
        {
            ConnectPorts(*Input.Element, Input.Attribute);
        }
    }

    for (const FMaterialXElement* Output : Container->GetOutputs())
    {
        ConnectPorts(*Output, AddOutput(*Output, *Container, Path));
    }

    return true;
}

FString FUSDMaterialXGraphBuilder::AddInputCommon(const FMaterialXElement& Value, const FString& PrimPath, bool bInterface)
{
    const FString Attribute = Reader.MakeInput(PrimPath, Value);
    Reader.CopyValue(Attribute, Value);
    Reader.SetUIAttributes(Attribute, Value);
    if (bInterface)
    {
        bool bFound = false;
        for (TPair<FString, FString>& Entry : InterfaceNames)
        {
            if (Entry.First == Value.GetName())
            {
                Entry.Second = Attribute;
                bFound = true;
            }
        }

        if (!bFound)
        {
            InterfaceNames.Emplace(Value.GetName(), Attribute);
        }
    }
    else if (!Value.GetAttribute(TEXT("interfacename")).IsEmpty())
    {
        const FString& Name = Value.GetAttribute(TEXT("interfacename"));
        bool bConnected = false;
        for (const TPair<FString, FString>& Entry : InterfaceNames)
        {
            if (Entry.First == Name && !Entry.Second.IsEmpty() && !Attribute.IsEmpty())
            {
                ConnectPorts(Entry.Second, Attribute);
                bConnected = true;
                break;
            }
        }

        if (!bConnected)
        {
            Reader.Warn(FString::Printf(TEXT("No interface name '%s' for node '%s'"), *Name, *Value.GetName()));
        }
    }

    return Attribute;
}

FString FUSDMaterialXGraphBuilder::AddOutput(const FMaterialXElement& Typed, const FMaterialXElement& Owner, const FString& PrimPath)
{
    // A shader type's outputs, and a typedef's with a shader semantic, are tokens
    const FString& Type = Typed.GetAttribute(TEXT("type"));
    FString Context;
    if (const FMaterialXElement* TypeDef = Typed.GetDocument().GetRoot().GetChildOfClass(EMaterialXElementClass::TypeDef, Type))
    {
        if (TypeDef->GetAttribute(TEXT("semantic")) == TEXT("shader"))
        {
            Context = TypeDef->GetAttribute(TEXT("context"));
        }
    }

    FString USDType;
    FString RenderType;
    if (Context == TEXT("surface") || Context == TEXT("displacement") || Context == TEXT("volume") || Context == TEXT("light") || Type == TEXT("surfaceshader")
        || Type == TEXT("displacementshader") || Type == TEXT("volumeshader") || Type == TEXT("lightshader") || !Context.IsEmpty())
    {
        USDType = TEXT("token");
    }
    else if (const FUSDMaterialXType* Found = FindMaterialXType(Type))
    {
        USDType = Found->USD;
    }
    else
    {
        USDType    = TEXT("token");
        RenderType = Type;
    }

    const FString Attribute = Author.CreateAttribute(PrimPath, TEXT("outputs:") + MakeName(Typed.GetName()), USDType);
    bool bFound = false;
    for (TPair<FString, TArray<FOutput>>& Entry : Outputs)
    {
        if (Entry.First == Owner.GetName())
        {
            Entry.Second.Add({ MakeName(Typed.GetName()), Attribute });
            bFound = true;
        }
    }

    if (!bFound)
    {
        TArray<FOutput> Added;
        Added.Add({ MakeName(Typed.GetName()), Attribute });
        Outputs.Emplace(Owner.GetName(), ::Move(Added));
    }

    if (!RenderType.IsEmpty())
    {
        Author.SetField(Attribute, TEXT("renderType"), MakeText(EUSDValueType::Token, RenderType));
    }

    Reader.SetCoreUIAttributes(Attribute, Typed);
    return Attribute;
}

void FUSDMaterialXGraphBuilder::AddNode(const FMaterialXElement& Node, const FString& ParentPath)
{
    const FMaterialXElement* Definition = Reader.GetNodeDef(Node);
    if (!Definition && NodeDef)
    {
        return;
    }

    const FString ShaderPath = FUSDLayerAuthor::AppendChild(ParentPath, MakeName(Node.GetName()));
    Author.DefinePrim(ShaderPath, TEXT("Shader"));
    if (Definition)
    {
        const FString Id = Author.CreateAttribute(ShaderPath, TEXT("info:id"), TEXT("token"), true);
        Author.SetField(Id, TEXT("default"), MakeText(EUSDValueType::Token, Definition->GetName()));
    }

    Reader.SetCoreUIAttributes(ShaderPath, Node);
    FString URI;
    if (Reader.IsLocalCustomNode(Definition, URI))
    {
        Reader.SetSourceAsset(ShaderPath, URI, *Definition);
    }

    for (const FMaterialXElement* Input : Node.GetInputs())
    {
        Inputs.Add({ Input, AddInputCommon(*Input, ShaderPath, false) });
    }

    if (Definition)
    {
        for (const FMaterialXElement* Level : FUSDMaterialXReader::GetInheritanceStack(*Definition))
        {
            for (const FMaterialXElement* Output : Level->GetOutputs())
            {
                AddOutput(*Output, Node, ShaderPath);
            }
        }
    }
    else
    {
        Reader.Warn(FString::Printf(TEXT("Unable to find the nodedef for '%s' node, outputs not added."), *Node.GetName()));
    }
}

void FUSDMaterialXGraphBuilder::ConnectPorts(const FMaterialXElement& Downstream, const FString& DownstreamAttribute)
{
    const FString& NodeName = Downstream.GetAttribute(TEXT("nodename"));
    if (NodeName.IsEmpty() || DownstreamAttribute.IsEmpty())
    {
        return;
    }

    for (const TPair<FString, TArray<FOutput>>& Entry : Outputs)
    {
        if (Entry.First != NodeName)
        {
            continue;
        }

        if (Entry.Second.Size() > 1)
        {
            const FString& OutputName = Downstream.GetAttribute(TEXT("output"));
            for (const FOutput& Output : Entry.Second)
            {
                if (!OutputName.IsEmpty() && Output.Name == OutputName)
                {
                    ConnectPorts(Output.Attribute, DownstreamAttribute);
                    return;
                }
            }

            return;
        }

        ConnectPorts(Entry.Second[0].Attribute, DownstreamAttribute);
        return;
    }

    Reader.Warn(FString::Printf(TEXT("Output for <%s> missing"), *DownstreamAttribute));
}

// A connection; one from a node graph to a shader elsewhere goes through a reference to the graph beside the shader
void FUSDMaterialXGraphBuilder::ConnectPorts(const FString& UpstreamAttribute, const FString& DownstreamAttribute)
{
    FString Source = UpstreamAttribute;
    const int32 UpstreamDot = UpstreamAttribute.FindLastChar('.');
    const int32 DownstreamDot = DownstreamAttribute.FindLastChar('.');
    const FString UpstreamPrim = UpstreamAttribute.SubString(0, UpstreamDot);
    const FString DownstreamPrim = DownstreamAttribute.SubString(0, DownstreamDot);
    const FUSDValue* UpstreamType = Author.FindField(UpstreamPrim, TEXT("typeName"));
    const bool bUpstreamGraph = UpstreamType && !UpstreamType->Strings.IsEmpty() && UpstreamType->Strings[0] == TEXT("NodeGraph");
    if (FUSDLayerAuthor::GetParentPath(DownstreamPrim) != UpstreamPrim && bUpstreamGraph)
    {
        const FUSDValue* DownstreamType = Author.FindField(DownstreamPrim, TEXT("typeName"));
        const bool bShader = DownstreamType && !DownstreamType->Strings.IsEmpty() && DownstreamType->Strings[0] == TEXT("Shader");
        const FString Base = bShader ? FUSDLayerAuthor::GetParentPath(DownstreamPrim) : DownstreamPrim;
        const FString Referenced = Reader.AddReference(UpstreamPrim, FUSDLayerAuthor::AppendChild(Base, FUSDLayerAuthor::GetNameOf(UpstreamPrim)));
        Source = Referenced + UpstreamAttribute.SubString(UpstreamDot, UpstreamAttribute.Length() - UpstreamDot);
    }

    Author.Connect(DownstreamAttribute, Source);
}

FUSDMaterialXReader::FNodeGraph* FUSDMaterialXReader::AddNodeGraph(const FMaterialXElement* Graph, bool bImplicit)
{
    for (const TUniquePtr<FNodeGraph>& Existing : NodeGraphs)
    {
        if (Existing->Source == Graph && Existing->bImplicit == bImplicit)
        {
            return Existing->OwnerPath.IsEmpty() ? nullptr : Existing.Get();
        }
    }

    TUniquePtr<FNodeGraph> Added = MakeUniquePtr<FNodeGraph>();
    Added->Source    = Graph;
    Added->bImplicit = bImplicit;
    FUSDMaterialXGraphBuilder Builder(*this, Author);
    Builder.SetContainer(bImplicit ? &Document.GetRoot() : Graph);
    Builder.SetTarget(bImplicit ? NodeGraphsPath : FUSDLayerAuthor::AppendChild(NodeGraphsPath, MakeName(Graph->GetName())));
    Builder.Build();
    Added->OwnerPath = bImplicit ? NodeGraphsPath : FUSDLayerAuthor::AppendChild(NodeGraphsPath, MakeName(Graph->GetName()));

    NodeGraphs.Add(::Move(Added));
    return NodeGraphs.Last().Get();
}

FUSDMaterialXReader::FNodeGraph* FUSDMaterialXReader::AddNodeGraphWithDef(const FMaterialXElement& Graph)
{
    for (const TUniquePtr<FNodeGraph>& Existing : NodeGraphs)
    {
        if (Existing->Source == &Graph && !Existing->bImplicit)
        {
            return Existing.Get();
        }
    }

    const FMaterialXElement* NodeDef = Graph.GetNodeDef();
    if (!NodeDef)
    {
        return nullptr;
    }

    TUniquePtr<FNodeGraph> Added = MakeUniquePtr<FNodeGraph>();
    Added->Source = &Graph;
    FUSDMaterialXGraphBuilder Builder(*this, Author);
    Builder.SetNodeDefInterface(NodeDef);
    Builder.SetContainer(&Graph);
    Added->OwnerPath = FUSDLayerAuthor::AppendChild(NodeGraphsPath, MakeName(NodeDef->GetName()));
    Builder.SetTarget(Added->OwnerPath);
    Builder.Build();
    NodeGraphs.Add(::Move(Added));
    return NodeGraphs.Last().Get();
}

void FUSDMaterialXReader::BeginMaterial(const FMaterialXElement& Material)
{
    CurrentMaterialPath = FUSDLayerAuthor::AppendChild(MaterialsPath, MakeName(Material.GetName()));
    Author.DefinePrim(CurrentMaterialPath, TEXT("Material"));
    Author.AddListItem(CurrentMaterialPath, TEXT("apiSchemas"), EUSDValueType::TokenListOp, MakeText(EUSDValueType::Token, TEXT("MaterialXConfigAPI")));
    const FString Version = Author.CreateAttribute(CurrentMaterialPath, TEXT("config:mtlx:version"), TEXT("string"));
    Author.SetField(Version, TEXT("default"), MakeText(EUSDValueType::String, Material.GetDocument().GetRoot().GetAttribute(TEXT("version"))));
    SetCoreUIAttributes(CurrentMaterialPath, Material);
    CurrentMaterial = &Material;
}

// _Context::_AddShaderOutput: the output a shader's type makes on its implementation prim, if any
void FUSDMaterialXReader::AddShaderOutputs(const FString& ShaderPath, const FMaterialXElement& Typed)
{
    const FString& Type = Typed.GetAttribute(TEXT("type"));
    FString Context;
    if (const FMaterialXElement* TypeDef = Typed.GetDocument().GetRoot().GetChildOfClass(EMaterialXElementClass::TypeDef, Type))
    {
        if (TypeDef->GetAttribute(TEXT("semantic")) == TEXT("shader"))
        {
            Context = TypeDef->GetAttribute(TEXT("context"));
        }
    }

    FString Name;
    if (Context == TEXT("surface") || Type == TEXT("surfaceshader"))
    {
        Name = TEXT("surface");
    }
    else if (Context == TEXT("displacement") || Type == TEXT("displacementshader"))
    {
        Name = TEXT("displacement");
    }
    else if (Context == TEXT("volume") || Type == TEXT("volumeshader"))
    {
        Name = TEXT("volume");
    }
    else if (Context == TEXT("light") || Type == TEXT("lightshader"))
    {
        Name = TEXT("light");
    }
    else if (!Context.IsEmpty())
    {
        Name = Type;
    }

    if (!Name.IsEmpty())
    {
        Author.CreateAttribute(ShaderPath, TEXT("outputs:") + Name, TEXT("token"));
    }
}

bool FUSDMaterialXReader::AddShaderNode(const FMaterialXElement& Shader)
{
    const FMaterialXElement* NodeDef = Shader.GetNodeDef();
    if (!NodeDef)
    {
        NodeDef = FindMatchingNodeDef(Shader, &Shader);
    }

    if (!NodeDef)
    {
        return false;
    }

    const FString Name = MakeName(Shader.GetName());
    const FString ImplementationPath = FUSDLayerAuthor::AppendChild(ShadersPath, Name);
    if (!Author.Find(ImplementationPath))
    {
        Author.DefinePrim(ImplementationPath, TEXT("Shader"));
        const FString Id = Author.CreateAttribute(ImplementationPath, TEXT("info:id"), TEXT("token"), true);
        Author.SetField(Id, TEXT("default"), MakeText(EUSDValueType::Token, NodeDef->GetName()));
        SetCoreUIAttributes(ImplementationPath, Shader);
        for (const FMaterialXElement* Level : GetInheritanceStack(*NodeDef))
        {
            for (const FMaterialXElement* Output : Level->GetOutputs())
            {
                AddShaderOutputs(ImplementationPath, *Output);
            }
        }
    }

    const FString ShaderPath = FUSDLayerAuthor::AppendChild(CurrentMaterialPath, Name);
    Author.DefinePrim(ShaderPath, TEXT("Shader"));
    Author.AddInternalReference(ShaderPath, ImplementationPath);
    FString URI;
    if (IsLocalCustomNode(NodeDef, URI))
    {
        SetSourceAsset(ShaderPath, URI, *NodeDef);
    }

    // Each of the definition's inputs on the shader connected to one on the material, which takes the node's values
    for (const FMaterialXElement* Level : GetInheritanceStack(*NodeDef))
    {
        for (const FMaterialXElement* Input : Level->GetInputs())
        {
            const FString ShaderInput   = MakeInput(ShaderPath, *Input);
            const FString MaterialInput = MakeInput(CurrentMaterialPath, *Input);
            if (!ShaderInput.IsEmpty() && !MaterialInput.IsEmpty())
            {
                Author.Connect(ShaderInput, MaterialInput);
            }
        }
    }

    for (const FMaterialXElement* Input : Shader.GetInputs())
    {
        const FString MaterialInput = MakeInput(CurrentMaterialPath, *Input);
        SetCoreUIAttributes(MaterialInput, *Input);
        CopyValue(MaterialInput, *Input);
        if (!Input->GetAttribute(TEXT("output")).IsEmpty())
        {
            const FMaterialXElement* Graph = Document.GetRoot().GetChildOfClass(EMaterialXElementClass::NodeGraph, Input->GetAttribute(TEXT("nodegraph")));
            if (const FNodeGraph* Added = Graph ? AddNodeGraph(Graph, false) : AddNodeGraph(nullptr, true))
            {
                BindNodeGraph(*Input, ShaderPath, *Added);
            }
        }

        if (!Input->GetAttribute(TEXT("nodename")).IsEmpty())
        {
            if (const FNodeGraph* Added = AddNodeGraph(nullptr, true))
            {
                BindNodeGraph(*Input, ShaderPath, *Added);
            }
        }
    }

    for (const TUniquePtr<FMaterialXElement>& Child : Shader.GetChildren())
    {
        if (Child->GetCategory() == TEXT("token"))
        {
            const FString Primvar = Author.CreateAttribute(CurrentMaterialPath, TEXT("primvars:") + MakeName(Child->GetName()), TEXT("string"));
            Author.SetField(Primvar, TEXT("default"), MakeText(EUSDValueType::String, Child->GetAttribute(TEXT("value"))));
        }
    }

    // The material's outputs, the mtlx render context's terminals first
    static const CHAR_T* const Terminals[][2] =
    {
        { TEXT("surface"), TEXT("mtlx:surface") }, { TEXT("displacement"), TEXT("mtlx:displacement") }, { TEXT("volume"), TEXT("mtlx:volume") }, { TEXT("light"), TEXT("light") },
    };

    for (const CHAR_T* const (&Terminal)[2] : Terminals)
    {
        const FString Output = ShaderPath + TEXT(".outputs:") + Terminal[0];
        if (Author.Find(ImplementationPath + TEXT(".outputs:") + Terminal[0]))
        {
            Author.Connect(Author.CreateAttribute(CurrentMaterialPath, TEXT("outputs:") + FString(Terminal[1]), TEXT("token")), Output);
        }
    }

    if (const FUSDValue* Properties = Author.FindField(ImplementationPath, TEXT("properties")))
    {
        const TArray<FString> Names = Properties->Strings;
        for (const FString& Property : Names)
        {
            if (!Property.StartsWith(TEXT("outputs:")))
            {
                continue;
            }

            const FString OutputName = Property.SubString(8, Property.Length() - 8);
            if (OutputName != TEXT("surface") && OutputName != TEXT("displacement") && OutputName != TEXT("volume") && OutputName != TEXT("light"))
            {
                Author.Connect(Author.CreateAttribute(CurrentMaterialPath, Property, TEXT("token")), ShaderPath + TEXT(".") + Property);
            }
        }
    }

    return true;
}

// _BindNodeGraph: the graph referenced beside the shader and the shader's input connected to its output, or to a node in it by name
void FUSDMaterialXReader::BindNodeGraph(const FMaterialXElement& Input, const FString& ShaderPath, const FNodeGraph& Graph)
{
    const FString ReferencingPath = AddReference(Graph.OwnerPath, FUSDLayerAuthor::AppendChild(CurrentMaterialPath, FUSDLayerAuthor::GetNameOf(Graph.OwnerPath)));
    if (ReferencingPath.IsEmpty())
    {
        return;
    }

    const FString& OutputName = Input.GetAttribute(TEXT("output"));
    FString Source = GetGraphOutput(Graph, ReferencingPath, OutputName);
    if (Source.IsEmpty() && !Input.GetAttribute(TEXT("nodename")).IsEmpty())
    {
        const FString NodePath = FUSDLayerAuthor::AppendChild(Graph.OwnerPath, Input.GetAttribute(TEXT("nodename")));
        const FString OutputToken = OutputName.IsEmpty() ? FString(TEXT("out")) : OutputName;
        const FUSDValue* Type = Author.FindField(NodePath, TEXT("typeName"));
        if (Type && !Type->Strings.IsEmpty() && Type->Strings[0] == TEXT("Shader"))
        {
            if (Author.Find(NodePath + TEXT(".outputs:") + OutputToken))
            {
                Source = FUSDLayerAuthor::AppendChild(ReferencingPath, Input.GetAttribute(TEXT("nodename"))) + TEXT(".outputs:") + OutputToken;
            }
            else
            {
                Warn(FString::Printf(TEXT("No output \"%s\" for input \"%s\" on <%s>"), *OutputToken, *Input.GetName(), *ShaderPath));
            }
        }
        else
        {
            Warn(FString::Printf(TEXT("Shader not found at <%s> for input \"%s\""), *FUSDLayerAuthor::AppendChild(ReferencingPath, Input.GetAttribute(TEXT("nodename"))), *Input.GetName()));
        }
    }

    if (!Source.IsEmpty())
    {
        const FString ShaderInput = MakeInput(ShaderPath, Input);
        SetCoreUIAttributes(ShaderInput, Input);
        Author.Connect(ShaderInput, Source);
    }
}

// _NodeGraph::GetOutputByName: the referenced graph's own output of the name, as the graph prim it references has it
FString FUSDMaterialXReader::GetGraphOutput(const FNodeGraph& Graph, const FString& ReferencingPath, const FString& Name)
{
    if (Author.Find(Graph.OwnerPath + TEXT(".outputs:") + Name))
    {
        return ReferencingPath + TEXT(".outputs:") + Name;
    }

    return FString();
}

// mx::getShaderNodes: the shader nodes of a type a material's inputs connect to, every node a node graph's outputs lead to, and for a
// material without inputs, the shaders of the material nodes in its definition's implementation graph
TArray<const FMaterialXElement*> FUSDMaterialXReader::GetShaderNodes(const FMaterialXElement& Material, const FString& Type) const
{
    TArray<const FMaterialXElement*> Shaders;
    const TArray<FMaterialXElement*> Inputs = Material.GetActiveInputs();
    for (const FMaterialXElement* Input : Inputs)
    {
        const FMaterialXElement* Shader = Input->GetConnectedNode();
        if (Shader && !Shaders.Contains(Shader))
        {
            if (Type.IsEmpty() || Shader->GetType() == Type)
            {
                Shaders.Add(Shader);
            }

            continue;
        }

        if (!Input->HasAttribute(TEXT("nodegraph")) || !Material.GetParent())
        {
            continue;
        }

        const FMaterialXElement* Graph = Material.GetParent()->GetChildOfClass(EMaterialXElementClass::NodeGraph, Input->GetAttribute(TEXT("nodegraph")));
        if (!Graph)
        {
            continue;
        }

        TArray<FMaterialXElement*> GraphOutputs;
        if (Input->HasAttribute(TEXT("output")))
        {
            if (FMaterialXElement* Output = Graph->GetOutput(Input->GetAttribute(TEXT("output"))))
            {
                GraphOutputs.Add(Output);
            }
        }
        else
        {
            GraphOutputs = Graph->GetOutputs();
        }

        for (const FMaterialXElement* Output : GraphOutputs)
        {
            const FMaterialXElement* Upstream = Output->GetConnectedNode();
            if (Upstream && !Shaders.Contains(Upstream))
            {
                Shaders.Add(Upstream);
            }
        }
    }

    if (!Inputs.IsEmpty())
    {
        return Shaders;
    }

    const FMaterialXElement* NodeDef = Material.GetNodeDef();
    if (!NodeDef)
    {
        return Shaders;
    }

    TArray<FMaterialXElement*> Implementations = NodeDef->GetDocument().GetMatchingImplementations(NodeDef->GetQualifiedName(NodeDef->GetName()));
    Implementations.Append(NodeDef->GetDocument().GetMatchingImplementations(NodeDef->GetName()));
    const FMaterialXElement* Graph = Implementations.IsEmpty() ? nullptr : Implementations[0];
    if (!Graph || Graph->GetClass() != EMaterialXElementClass::NodeGraph)
    {
        return Shaders;
    }

    for (const FMaterialXElement* DefinitionOutput : NodeDef->GetOutputs())
    {
        const FMaterialXElement* GraphOutput = DefinitionOutput->GetType() == TEXT("material") ? Graph->GetOutput(DefinitionOutput->GetName()) : nullptr;
        if (!GraphOutput)
        {
            continue;
        }

        // The graph walked up from the output, its material nodes' shaders gathered
        TArray<const FMaterialXElement*> Stack;
        TArray<const FMaterialXElement*> Visited;
        if (const FMaterialXElement* First = GraphOutput->GetConnectedNode())
        {
            Stack.Add(First);
        }

        while (!Stack.IsEmpty())
        {
            const FMaterialXElement* Node = Stack.Last();
            Stack.Pop();
            if (Visited.Contains(Node))
            {
                continue;
            }

            Visited.Add(Node);
            if (Node->GetType() == TEXT("material"))
            {
                for (const FMaterialXElement* Nested : GetShaderNodes(*Node, Type))
                {
                    if (!Shaders.Contains(Nested))
                    {
                        Shaders.Add(Nested);
                    }
                }
            }

            const TArray<FMaterialXElement*> NodeInputs = Node->GetInputs();
            for (int32 Index = NodeInputs.Size() - 1; Index >= 0; --Index)
            {
                if (const FMaterialXElement* Upstream = NodeInputs[Index]->GetConnectedNode())
                {
                    Stack.Add(Upstream);
                }
            }
        }
    }

    return Shaders;
}

void FUSDMaterialXReader::ReadMaterials()
{
    TArray<const FMaterialXElement*> MaterialNodes;
    for (const FMaterialXElement* Node : GetNodeChildren(Document.GetRoot()))
    {
        if (Node->GetType() == TEXT("material"))
        {
            MaterialNodes.Add(Node);
        }
    }

    for (const FMaterialXElement* Material : MaterialNodes)
    {
        BeginMaterial(*Material);
        for (const CHAR_T* Type : { TEXT("surfaceshader"), TEXT("volumeshader"), TEXT("displacementshader"), TEXT("lightshader") })
        {
            for (const FMaterialXElement* Shader : GetShaderNodes(*Material, Type))
            {
                if (!AddShaderNode(*Shader))
                {
                    if (Shader->HasAttribute(TEXT("nodedef")))
                    {
                        Warn(FString::Printf(TEXT("Failed to create shaderNode '%s' with nodedef '%s'"), *Shader->GetName(), *Shader->GetAttribute(TEXT("nodedef"))));
                    }
                    else if (Shader->HasAttribute(TEXT("node")))
                    {
                        Warn(FString::Printf(TEXT("Failed to create shaderNode '%s' with node '%s'"), *Shader->GetName(), *Shader->GetAttribute(TEXT("node"))));
                    }
                }
            }
        }

        Materials.Emplace(Material->GetName(), CurrentMaterialPath);
        CurrentMaterial = nullptr;
    }

    // A material inheriting another specializes it
    for (const FMaterialXElement* Material : MaterialNodes)
    {
        const FString& Inherit = Material->GetAttribute(TEXT("inherit"));
        if (Inherit.IsEmpty())
        {
            continue;
        }

        FString MaterialPath;
        FString InheritedPath;
        for (const TPair<FString, FString>& Entry : Materials)
        {
            MaterialPath  = Entry.First == Material->GetName() ? Entry.Second : MaterialPath;
            InheritedPath = Entry.First == Inherit ? Entry.Second : InheritedPath;
        }

        if (InheritedPath.IsEmpty())
        {
            Warn(FString::Printf(TEXT("Material '%s' attempted to inherit from unknown material '%s'"), *Material->GetName(), *Inherit));
            continue;
        }

        Author.AddListItem(MaterialPath, TEXT("specializes"), EUSDValueType::PathListOp, MakeText(EUSDValueType::Path, InheritedPath));
    }
}

// A geometry path as a target under the collections prim: an absolute one moved under it, a relative one anchored at it, as UsdRelationship
// anchors relative targets
void FUSDMaterialXReader::AddGeom(const FString& Relationship, const FString& Path)
{
    bool bValid = !Path.IsEmpty();
    const TArray<FString> Elements = FMaterialXStrings::Split(Path, TEXT("/"));
    for (const FString& Element : Elements)
    {
        const bool bParent = Element == TEXT("..");
        bool bIdentifier = !Element.IsEmpty() && !(Element[0] >= '0' && Element[0] <= '9');
        for (int32 Index = 0; Index < Element.Length(); ++Index)
        {
            const CHAR_T Character = Element[Index];
            bIdentifier = bIdentifier && ((Character >= 'a' && Character <= 'z') || (Character >= 'A' && Character <= 'Z') || (Character >= '0' && Character <= '9') || Character == '_');
        }

        bValid = bValid && (bIdentifier || bParent);
    }

    if (!bValid || Path.Contains(TEXT("//")) || (Path.Length() > 1 && Path[Path.Length() - 1] == '/'))
    {
        Warn(FString::Printf(TEXT("Ignored non-path '%s' on collection relationship <%s>"), *Path, *Relationship));
        return;
    }

    Author.AddTarget(Relationship, Path == TEXT("/") ? CollectionsPath : Path[0] == '/' ? CollectionsPath + Path : CollectionsPath + TEXT("/") + Path);
}

FString FUSDMaterialXReader::AddCollection(const FMaterialXElement& Collection, TArray<const FMaterialXElement*>& Visited)
{
    if (Visited.Contains(&Collection))
    {
        Warn(FString::Printf(TEXT("Found a collection cycle at '%s'"), *Collection.GetName()));
        return FString();
    }

    Visited.Add(&Collection);
    Author.DefinePrim(CollectionsPath);
    const FString Name = MakeName(Collection.GetName());
    Author.AddListItem(CollectionsPath, TEXT("apiSchemas"), EUSDValueType::TokenListOp, MakeText(EUSDValueType::Token, TEXT("CollectionAPI:") + Name));
    const FString CollectionPath = CollectionsPath + TEXT(".collection:") + Name;
    Collections.Emplace(Collection.GetName(), CollectionPath);

    const FString Includes = Author.CreateRelationship(CollectionsPath, TEXT("collection:") + Name + TEXT(":includes"), true);
    SetCoreUIAttributes(Includes, Collection);
    const FString& IncludeCollection = Collection.GetAttribute(TEXT("includecollection"));
    for (const FString& Part : FMaterialXStrings::Split(IncludeCollection, TEXT(",")))
    {
        const FString ChildName = TrimSpaces(Part);
        if (const FMaterialXElement* Child = Document.GetRoot().GetChildOfClass(EMaterialXElementClass::Collection, ChildName))
        {
            const FString ChildPath = AddCollection(*Child, Visited);
            if (!ChildPath.IsEmpty())
            {
                Author.AddTarget(Includes, ChildPath);
            }
        }
    }

    const FString& Prefix = Collection.GetActiveGeomPrefix();
    for (const FString& Part : FMaterialXStrings::Split(Collection.GetAttribute(TEXT("includegeom")), TEXT(",")))
    {
        AddGeom(Includes, Prefix + TrimSpaces(Part));
    }

    if (Collection.HasAttribute(TEXT("excludegeom")))
    {
        const FString Excludes = Author.CreateRelationship(CollectionsPath, TEXT("collection:") + Name + TEXT(":excludes"), true);
        for (const FString& Part : FMaterialXStrings::Split(Collection.GetAttribute(TEXT("excludegeom")), TEXT(",")))
        {
            AddGeom(Excludes, Prefix + TrimSpaces(Part));
        }
    }

    return CollectionPath;
}

// _AddGeomExpr: a material assignment's geometry as a collection of its own, one per distinct set of paths
FString FUSDMaterialXReader::AddGeomExpression(const FMaterialXElement& Element)
{
    const FString& Geom = Element.GetAttribute(TEXT("geom"));
    if (Geom.IsEmpty())
    {
        return FString();
    }

    TArray<FString> Paths;
    for (const FString& Part : FMaterialXStrings::Split(Geom, TEXT(",")))
    {
        const FString Trimmed = TrimSpaces(Part);
        if (!Paths.Contains(Trimmed))
        {
            Paths.Add(Trimmed);
        }
    }

    Paths.Sort();
    FString Key;
    for (const FString& Path : Paths)
    {
        Key += (Key.IsEmpty() ? FString() : FString(TEXT(","))) + Path;
    }

    for (const TPair<FString, FString>& Entry : GeomSets)
    {
        if (Entry.First == Key)
        {
            return Entry.Second;
        }
    }

    Author.DefinePrim(CollectionsPath);
    while (Author.Find(CollectionsPath + FString::Printf(TEXT(".collection:geom_%d:includes"), NextGeomIndex)))
    {
        ++NextGeomIndex;
    }

    const FString Name = FString::Printf(TEXT("geom_%d"), NextGeomIndex);
    Author.AddListItem(CollectionsPath, TEXT("apiSchemas"), EUSDValueType::TokenListOp, MakeText(EUSDValueType::Token, TEXT("CollectionAPI:") + Name));
    const FString CollectionPath = CollectionsPath + TEXT(".collection:") + Name;
    GeomSets.Emplace(Key, CollectionPath);
    const FString Includes = Author.CreateRelationship(CollectionsPath, TEXT("collection:") + Name + TEXT(":includes"), true);
    const FString& Prefix = Element.GetActiveGeomPrefix();
    for (const FString& Path : Paths)
    {
        AddGeom(Includes, Prefix + Path);
    }

    return CollectionPath;
}

bool FUSDMaterialXReader::ReadCollections()
{
    bool bHasAny = false;
    for (const FMaterialXElement* Collection : Document.GetRoot().GetChildrenOfClass(EMaterialXElementClass::Collection))
    {
        TArray<const FMaterialXElement*> Visited;
        AddCollection(*Collection, Visited);
        bHasAny = true;
    }

    for (const FMaterialXElement* Look : Document.GetRoot().GetChildrenOfClass(EMaterialXElementClass::Look))
    {
        for (const FMaterialXElement* Assign : Look->GetChildrenOfClass(EMaterialXElementClass::MaterialAssign))
        {
            FString Collection;
            const FString& CollectionName = Assign->GetAttribute(TEXT("collection"));
            if (!CollectionName.IsEmpty())
            {
                for (const TPair<FString, FString>& Entry : Collections)
                {
                    Collection = Entry.First == CollectionName ? Entry.Second : Collection;
                }

                if (Collection.IsEmpty())
                {
                    Warn(FString::Printf(TEXT("Unknown collection '%s' in %s"), *CollectionName, *Assign->GetNamePath()));
                }
            }
            else
            {
                Collection = AddGeomExpression(*Assign);
            }

            CollectionMapping.Emplace(Assign, Collection);
        }
    }

    return bHasAny;
}

// _Context::AddVariants: each set by name, a later one of the same name replacing it, with every set's name in the order the document has them
void FUSDMaterialXReader::ReadVariants()
{
    for (const FMaterialXElement* Set : Document.GetRoot().GetAllChildren(TEXT("variantset")))
    {
        FVariantSet VariantSet;
        VariantSet.Name = Set->GetName();
        for (const FMaterialXElement* Variant : Set->GetAllChildren(TEXT("variant")))
        {
            FVariant Entry;
            Entry.Name = Variant->GetName();
            for (const FMaterialXElement* Value : Variant->GetValueElements())
            {
                Entry.Values.Add({ Value->GetName(), Value });
            }

            if (!Entry.Values.IsEmpty())
            {
                Entry.Values.SortWithPredicate([](const FVariantValue& A, const FVariantValue& B) { return A.Name < B.Name; });
                VariantSet.Variants.Add(::Move(Entry));
            }
        }

        if (!VariantSet.Variants.IsEmpty())
        {
            VariantSet.Variants.SortWithPredicate([](const FVariant& A, const FVariant& B) { return A.Name < B.Name; });
            VariantSetOrder.Add(VariantSet.Name);
            bool bReplaced = false;
            for (FVariantSet& Existing : VariantSets)
            {
                if (Existing.Name == VariantSet.Name)
                {
                    Existing = VariantSet;
                    bReplaced = true;
                }
            }

            if (!bReplaced)
            {
                VariantSets.Add(::Move(VariantSet));
            }
        }
    }
}

// VariantAssignments::_Get: an element's variant assignments, the last of each set winning, in their order
TArray<TPair<FString, FString>> FUSDMaterialXReader::GetVariantAssigns(const FMaterialXElement& Element, TArray<FString>& Seen) const
{
    TArray<TPair<FString, FString>> Result;
    const TArray<FMaterialXElement*> Assigns = Element.GetAllChildren(TEXT("variantassign"));
    for (int32 Index = Assigns.Size() - 1; Index >= 0; --Index)
    {
        const FString& Set = Assigns[Index]->GetAttribute(TEXT("variantset"));
        if (!Seen.Contains(Set))
        {
            Seen.Add(Set);
            Result.Insert(0, TPair<FString, FString>(Set, Assigns[Index]->GetAttribute(TEXT("variant"))));
        }
    }

    return Result;
}

void FUSDMaterialXReader::ReadLook(const FMaterialXElement& Look, const FString& RootPath, bool bHasCollections, const TArray<FMaterialAssignVariants>& Assignments)
{
    SetCoreUIAttributes(RootPath, Look);
    const FString& Inherit = Look.GetAttribute(TEXT("inherit"));
    if (!Inherit.IsEmpty())
    {
        Author.AddInternalReference(RootPath, FUSDLayerAuthor::AppendChild(FUSDLayerAuthor::GetParentPath(RootPath), MakeName(Inherit)));
    }

    if (bHasCollections)
    {
        Author.AddInternalReference(RootPath, CollectionsPath);
    }

    const FString LookMaterialsPath = FUSDLayerAuthor::AppendChild(RootPath, TEXT("Materials"));
    DefinePrim(LookMaterialsPath);

    // What the look has through the look it inherits, as its references compose it
    const FString InheritedPath = Inherit.IsEmpty() ? FString() : FUSDLayerAuthor::AppendChild(FUSDLayerAuthor::GetParentPath(RootPath), MakeName(Inherit));
    const FUSDValue* InheritedChildren = InheritedPath.IsEmpty() ? nullptr : Author.FindField(FUSDLayerAuthor::AppendChild(InheritedPath, TEXT("Materials")), TEXT("primChildren"));
    const TArray<FString> InheritedMaterials = InheritedChildren ? InheritedChildren->Strings : TArray<FString>();

    TArray<TPair<FString, int32>> MaterialNames;
    const TArray<FMaterialXElement*> Assigns = Look.GetChildrenOfClass(EMaterialXElementClass::MaterialAssign);
    for (const FMaterialXElement* Assign : Assigns)
    {
        MaterialNames.Emplace(MakeName(Assign->GetName()), 0);
    }

    for (const FString& Child : InheritedMaterials)
    {
        bool bFound = false;
        for (TPair<FString, int32>& Entry : MaterialNames)
        {
            if (Entry.First == Child)
            {
                Entry.Second = 1;
                bFound = true;
            }
        }

        if (!bFound)
        {
            MaterialNames.Emplace(Child, 1);
        }
    }

    Author.AddListItem(RootPath, TEXT("apiSchemas"), EUSDValueType::TokenListOp, MakeText(EUSDValueType::Token, TEXT("MaterialBindingAPI")));
    const FUSDValue* InheritedOrder = InheritedPath.IsEmpty() ? nullptr : Author.FindField(InheritedPath, TEXT("propertyOrder"));
    const TArray<FString> Inherited = InheritedOrder ? InheritedOrder->Strings : TArray<FString>();
    TArray<FString> Order;
    for (const FMaterialXElement* Assign : Assigns)
    {
        FString MaterialPath;
        for (const TPair<FString, FString>& Entry : Materials)
        {
            MaterialPath = Entry.First == Assign->GetAttribute(TEXT("material")) ? Entry.Second : MaterialPath;
        }

        if (MaterialPath.IsEmpty())
        {
            continue;
        }

        FString MaterialName = MakeName(Assign->GetName());
        int32* Count = nullptr;
        for (TPair<FString, int32>& Entry : MaterialNames)
        {
            Count = Entry.First == MaterialName ? &Entry.Second : Count;
        }

        if (*Count)
        {
            const FString Prefix = MaterialName + TEXT("_");
            do
            {
                MaterialName = Prefix + FString::Printf(TEXT("%d"), (*Count)++);
            } while (Author.Find(FUSDLayerAuthor::AppendChild(LookMaterialsPath, MaterialName)) || InheritedMaterials.Contains(MaterialName));
        }
        else
        {
            *Count = 1;
        }

        const FString LookMaterialPath = FUSDLayerAuthor::AppendChild(LookMaterialsPath, MaterialName);
        DefinePrim(LookMaterialPath);
        SetCoreUIAttributes(LookMaterialPath, *Assign);
        Author.AddInternalReference(LookMaterialPath, MaterialPath);
        for (const FMaterialAssignVariants& Variants : Assignments)
        {
            if (Variants.Assign == Assign)
            {
                for (const TPair<FString, FString>& Selection : Variants.Selections)
                {
                    Author.SetVariantSelection(LookMaterialPath, Selection.First, Selection.Second);
                }
            }
        }

        FString Collection;
        for (const TPair<const FMaterialXElement*, FString>& Entry : CollectionMapping)
        {
            Collection = Entry.First == Assign ? Entry.Second : Collection;
        }

        if (!Collection.IsEmpty() && bHasCollections)
        {
            // The collection as the look sees it through its reference to the collections
            const FString Name = Collection.SubString(Collection.FindLastChar('.') + 1, Collection.Length() - Collection.FindLastChar('.') - 1);
            const FString Binding = Author.CreateRelationship(RootPath, TEXT("material:binding:collection:") + MaterialName, true);
            Author.SetTargets(Binding, { RootPath + TEXT(".") + Name, LookMaterialPath });
            Order.Add(TEXT("material:binding:collection:") + MaterialName);
        }
        else
        {
            const FString Binding = Author.CreateRelationship(RootPath, TEXT("material:binding"), true);
            Author.SetTargets(Binding, { LookMaterialPath });
            Order.Add(TEXT("material:binding"));
        }
    }

    if (!Order.IsEmpty())
    {
        FUSDValue Value = MakeValue(EUSDValueType::TokenVector);
        Value.Strings = Order;
        Value.Strings.Append(Inherited);
        Author.SetField(RootPath, TEXT("propertyOrder"), ::Move(Value));
    }
}

void FUSDMaterialXReader::ReadLooks(bool bHasCollections)
{
    // The variant assignments each material assignment takes: its own, then its look's and the looks that look inherits from
    // A look's own variant assignments are taken into the set VariantAssignments::_Get marks as seen before _Compose adds them, so it adds
    // none of them: only a material assignment's own count
    TArray<FMaterialAssignVariants> Assignments;
    for (const FMaterialXElement* Look : Document.GetRoot().GetChildrenOfClass(EMaterialXElementClass::Look))
    {
        for (const FMaterialXElement* Assign : Look->GetChildrenOfClass(EMaterialXElementClass::MaterialAssign))
        {
            TArray<FString> Seen;
            FMaterialAssignVariants Variants;
            Variants.Assign = Assign;
            Variants.Selections = GetVariantAssigns(*Assign, Seen);

            Variants.Selections.SortWithPredicate([](const TPair<FString, FString>& A, const TPair<FString, FString>& B)
            {
                return A.First < B.First || (A.First == B.First && A.Second < B.Second);
            });

            Assignments.Add(::Move(Variants));
        }
    }

    // Material variants: each set in the document's order, each selection an assignment makes, the variant's values on the material
    for (const FMaterialAssignVariants& Variants : Assignments)
    {
        const FString& MaterialName = Variants.Assign->GetAttribute(TEXT("material"));
        FString MaterialPath;
        for (const TPair<FString, FString>& Entry : Materials)
        {
            MaterialPath = Entry.First == MaterialName ? Entry.Second : MaterialPath;
        }

        if (MaterialPath.IsEmpty())
        {
            continue;
        }

        for (const FString& SetName : VariantSetOrder)
        {
            for (const TPair<FString, FString>& Selection : Variants.Selections)
            {
                const FVariant* Variant = nullptr;
                for (const FVariantSet& Candidate : VariantSets)
                {
                    for (const FVariant& Entry : Candidate.Variants)
                    {
                        Variant = Candidate.Name == SetName && Entry.Name == Selection.Second ? &Entry : Variant;
                    }
                }

                if (!Variant)
                {
                    continue;
                }

                const FString VariantPath = Author.AddVariant(MaterialPath, SetName, Selection.Second);
                Author.SetVariantSelection(MaterialPath, SetName, Selection.Second);
                for (const FVariantValue& Value : Variant->Values)
                {
                    CopyValue(MakeInput(VariantPath, *Value.Value), *Value.Value);
                }

                Author.ClearVariantSelection(MaterialPath, SetName);
            }
        }
    }

    const FString RootPath = TEXT("/ModelRoot");
    Author.DefinePrim(RootPath);
    Author.AddVariantSet(RootPath, TEXT("LookVariant"));

    for (const FMaterialXElement* MostDerived : Document.GetRoot().GetChildrenOfClass(EMaterialXElementClass::Look))
    {
        for (const FMaterialXElement* Look : GetInheritanceStack(*MostDerived))
        {
            const FString LookPath = FUSDLayerAuthor::AppendChild(LooksPath, Look->GetName());
            const bool bReferenced = Author.FindField(LookPath, TEXT("references")) != nullptr;
            Author.DefinePrim(LookPath);
            if (bReferenced)
            {
                continue;
            }

            ReadLook(*Look, LookPath, bHasCollections, Assignments);
            const FString VariantPath = Author.AddVariant(RootPath, TEXT("LookVariant"), Look->GetName());
            Author.SetVariantSelection(RootPath, TEXT("LookVariant"), Look->GetName());
            Author.AddInternalReference(VariantPath, LookPath);
        }
    }

    Author.ClearVariantSelection(RootPath, TEXT("LookVariant"));
}

void FUSDMaterialXReader::Read()
{
    const FMaterialXElement& Root = Document.GetRoot();
    if (Root.HasAttribute(TEXT("cms")) && !Root.GetAttribute(TEXT("cms")).IsEmpty())
    {
        Author.SetField(TEXT("/"), TEXT("colorManagementSystem"), MakeText(EUSDValueType::Token, Root.GetAttribute(TEXT("cms"))));
    }

    if (!Root.GetAttribute(TEXT("cmsconfig")).IsEmpty())
    {
        Author.SetField(TEXT("/"), TEXT("colorConfiguration"), MakeText(EUSDValueType::AssetPath, Root.GetAttribute(TEXT("cmsconfig"))));
    }

    const FString& ColorSpace = Root.GetActiveColorSpace();
    if (!ColorSpace.IsEmpty())
    {
        FUSDValue Dictionary = MakeValue(EUSDValueType::Dictionary);
        Dictionary.Strings.Add(TEXT("colorSpace"));
        GetChildren(Dictionary).Add(MakeText(EUSDValueType::String, ColorSpace));
        Author.SetField(TEXT("/"), TEXT("customLayerData"), ::Move(Dictionary));
    }

    for (const FMaterialXElement* Graph : Root.GetChildrenOfClass(EMaterialXElementClass::NodeGraph))
    {
        AddNodeGraphWithDef(*Graph);
    }

    ReadMaterials();
    if (Root.GetChildrenOfClass(EMaterialXElementClass::Look).IsEmpty())
    {
        return;
    }

    ReadVariants();
    const bool bHasCollections = ReadCollections();
    ReadLooks(bHasCollections);
}

bool USD::ReadMaterialX(const FMaterialXDocument& Document, const FMaterialXDocument* StandardLibrary, FUSDLayer& OutLayer, TArray<FString>& OutWarnings)
{
    OutLayer = FUSDLayer();
    FUSDMaterialXReader Reader(Document, StandardLibrary, OutLayer, OutWarnings);
    Reader.Read();
    return true;
}
