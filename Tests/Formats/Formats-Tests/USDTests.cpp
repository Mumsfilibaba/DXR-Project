#include "FormatsTests.h"

#include <Core/Containers/StringConversion.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatMaterialX/MaterialX.h>
#include <FormatUSD/USD.h>
#include <FormatUSD/USDPathExpression.h>
#include <FormatUSD/USDVariableExpression.h>

#include "TestCommon/TestMacros.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <string>

// The canonical JSON dump_usd_layer.py writes from OpenUSD's reading of a layer, written here from ours: each spec by path with its type
// and fields, numbers as doubles, quaternions real first, and the structures tagged by kind

static FString GetFixturePath(const CHAR_T* Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD/") + Name;
}

static FJsonValue MakeTagged(const CHAR_T* Tag, FJsonValue&& Value)
{
    FJsonValue Object = FJsonValue::MakeObject();
    Object.AddMember(Tag, ::Move(Value));
    return Object;
}

static FJsonValue MakeNumber(double Value)
{
    if (std::isnan(Value))
    {
        return FJsonValue(TEXT("nan"));
    }

    if (std::isinf(Value))
    {
        return FJsonValue(Value > 0.0 ? TEXT("inf") : TEXT("-inf"));
    }

    return FJsonValue(Value);
}

static double GetDouble(const TArray<uint8>& Data, int32 Index)
{
    double Value = 0.0;
    Memory::Memcpy(&Value, Data.Data() + Index * static_cast<int32>(sizeof(double)), sizeof(double));
    return Value;
}

static bool IsQuaternion(EUSDValueType Type)
{
    return Type == EUSDValueType::Quatd || Type == EUSDValueType::Quatf || Type == EUSDValueType::Quath;
}

static bool IsMatrix(EUSDValueType Type)
{
    return Type == EUSDValueType::Matrix2d || Type == EUSDValueType::Matrix3d || Type == EUSDValueType::Matrix4d;
}

// One element of a numeric value: a number, a boolean, a tuple, a quaternion real first or a matrix's rows
static FJsonValue MakeNumericElement(const FUSDValue& Value, int32 Element)
{
    const int32 NumComponents = USD::GetNumComponents(Value.Type);
    const int32 First         = Element * NumComponents;
    if (NumComponents == 1)
    {
        const double Number = USD::GetComponent(Value, First);
        return Value.Type == EUSDValueType::Bool ? FJsonValue(Number != 0.0) : MakeNumber(Number);
    }

    FJsonValue Result = FJsonValue::MakeArray();
    if (IsQuaternion(Value.Type))
    {
        Result.Add(MakeNumber(USD::GetComponent(Value, First + 3)));
        for (int32 Index = 0; Index < 3; ++Index)
        {
            Result.Add(MakeNumber(USD::GetComponent(Value, First + Index)));
        }
    }
    else if (IsMatrix(Value.Type))
    {
        const int32 Rows = NumComponents == 4 ? 2 : (NumComponents == 9 ? 3 : 4);
        for (int32 Row = 0; Row < Rows; ++Row)
        {
            FJsonValue RowValue = FJsonValue::MakeArray();
            for (int32 Column = 0; Column < Rows; ++Column)
            {
                RowValue.Add(MakeNumber(USD::GetComponent(Value, First + Row * Rows + Column)));
            }

            Result.Add(::Move(RowValue));
        }
    }
    else
    {
        for (int32 Index = 0; Index < NumComponents; ++Index)
        {
            Result.Add(MakeNumber(USD::GetComponent(Value, First + Index)));
        }
    }

    return Result;
}

static FJsonValue MakeCanonical(const FUSDValue& Value);

static FJsonValue MakeLayerOffset(double Offset, double Scale)
{
    FJsonValue Result = FJsonValue::MakeObject();
    Result.AddMember(TEXT("offset"), MakeNumber(Offset));
    Result.AddMember(TEXT("scale"), MakeNumber(Scale));
    return Result;
}

// A reference or payload: its asset, prim and layer offset, and a reference's custom data when it has any
static FJsonValue MakeReference(const FUSDValue& Value)
{
    FJsonValue Result = MakeLayerOffset(GetDouble(Value.Data, 0), GetDouble(Value.Data, 1));
    Result.AddMember(TEXT("asset"), FJsonValue(Value.Strings[0]));
    Result.AddMember(TEXT("prim"), FJsonValue(Value.Strings[1]));
    if (Value.Type == EUSDValueType::Reference && Value.Children && !Value.Children->IsEmpty() && (*Value.Children)[0].Children &&
        !(*Value.Children)[0].Children->IsEmpty())
    {
        Result.AddMember(TEXT("customData"), MakeCanonical((*Value.Children)[0]));
    }

    return MakeTagged(Value.Type == EUSDValueType::Reference ? TEXT("reference") : TEXT("payload"), ::Move(Result));
}

// The items of one of a list op's lists
static FJsonValue MakeListOpItems(const FUSDValue& Items)
{
    FJsonValue Result = FJsonValue::MakeArray();
    switch (Items.Type)
    {
        case EUSDValueType::Reference:
        case EUSDValueType::Payload:
            for (const FUSDValue& Item : *Items.Children)
            {
                Result.Add(MakeReference(Item));
            }

            break;

        case EUSDValueType::Path:
            for (const FString& Path : Items.Strings)
            {
                Result.Add(MakeTagged(TEXT("path"), FJsonValue(Path)));
            }

            break;

        case EUSDValueType::Token:
        case EUSDValueType::String:
            for (const FString& Text : Items.Strings)
            {
                Result.Add(FJsonValue(Text));
            }

            break;

        default:
            for (int32 Index = 0; Index < USD::GetNumElements(Items); ++Index)
            {
                Result.Add(MakeNumericElement(Items, Index));
            }

            break;
    }

    return Result;
}

static bool HasListOpItems(const FUSDValue& Items)
{
    return !Items.Strings.IsEmpty() || !Items.Data.IsEmpty() || (Items.Children && !Items.Children->IsEmpty());
}

static FJsonValue MakeListOp(const FUSDValue& Value)
{
    static const CHAR_T* const PartNames[] = { TEXT("explicitItems"), TEXT("addedItems"), TEXT("prependedItems"), TEXT("appendedItems"), TEXT("deletedItems"), TEXT("orderedItems") };

    FJsonValue Result = FJsonValue::MakeObject();
    Result.AddMember(TEXT("explicit"), FJsonValue(Value.Data[0] != 0));
    for (int32 Part = 0; Part < 6; ++Part)
    {
        const FUSDValue& Items = (*Value.Children)[Part];
        if (HasListOpItems(Items))
        {
            Result.AddMember(PartNames[Part], MakeListOpItems(Items));
        }
    }

    return MakeTagged(TEXT("listOp"), ::Move(Result));
}

static FJsonValue MakeEnum(const FUSDValue& Value)
{
    static const CHAR_T* const Specifiers[]    = { TEXT("SpecifierDef"), TEXT("SpecifierOver"), TEXT("SpecifierClass") };
    static const CHAR_T* const Variabilities[] = { TEXT("VariabilityVarying"), TEXT("VariabilityUniform") };
    static const CHAR_T* const Permissions[]   = { TEXT("PermissionPublic"), TEXT("PermissionPrivate") };

    const uint8 Index = Value.Data[0];
    switch (Value.Type)
    {
        case EUSDValueType::Specifier:   return MakeTagged(TEXT("enum"), FJsonValue(Specifiers[Index]));
        case EUSDValueType::Variability: return MakeTagged(TEXT("enum"), FJsonValue(Variabilities[Index]));
        default:                         return MakeTagged(TEXT("enum"), FJsonValue(Permissions[Index]));
    }
}

static FJsonValue MakeStrings(const FUSDValue& Value, const CHAR_T* Tag)
{
    FJsonValue Result = FJsonValue::MakeArray();
    for (const FString& Text : Value.Strings)
    {
        Result.Add(Tag ? MakeTagged(Tag, FJsonValue(Text)) : FJsonValue(Text));
    }

    return Result;
}

static FJsonValue MakeCanonical(const FUSDValue& Value)
{
    switch (Value.Type)
    {
        case EUSDValueType::ValueBlock:
            return MakeTagged(TEXT("block"), FJsonValue(true));

        case EUSDValueType::Dictionary:
        {
            FJsonValue Entries = FJsonValue::MakeObject();
            for (int32 Index = 0; Index < Value.Strings.Size(); ++Index)
            {
                Entries.AddMember(*Value.Strings[Index], MakeCanonical((*Value.Children)[Index]));
            }

            return MakeTagged(TEXT("dict"), ::Move(Entries));
        }

        case EUSDValueType::VariantSelectionMap:
        {
            FJsonValue Entries = FJsonValue::MakeObject();
            for (int32 Index = 0; Index + 1 < Value.Strings.Size(); Index += 2)
            {
                Entries.AddMember(*Value.Strings[Index], FJsonValue(Value.Strings[Index + 1]));
            }

            return MakeTagged(TEXT("dict"), ::Move(Entries));
        }

        case EUSDValueType::Relocates:
        {
            TArray<int32> Order;
            for (int32 Index = 0; Index + 1 < Value.Strings.Size(); Index += 2)
            {
                Order.Add(Index);
            }

            Order.SortWithPredicate([&](int32 Left, int32 Right) { return Value.Strings[Left] < Value.Strings[Right]; });
            FJsonValue Pairs = FJsonValue::MakeArray();
            for (int32 Index : Order)
            {
                FJsonValue Pair = FJsonValue::MakeArray();
                Pair.Add(FJsonValue(Value.Strings[Index]));
                Pair.Add(FJsonValue(Value.Strings[Index + 1]));
                Pairs.Add(::Move(Pair));
            }

            return MakeTagged(TEXT("relocates"), ::Move(Pairs));
        }

        case EUSDValueType::Reference:
        case EUSDValueType::Payload:
            return MakeReference(Value);

        case EUSDValueType::TokenListOp:
        case EUSDValueType::StringListOp:
        case EUSDValueType::PathListOp:
        case EUSDValueType::ReferenceListOp:
        case EUSDValueType::PayloadListOp:
        case EUSDValueType::IntListOp:
        case EUSDValueType::Int64ListOp:
        case EUSDValueType::UIntListOp:
        case EUSDValueType::UInt64ListOp:
        case EUSDValueType::UnregisteredListOp:
            return MakeListOp(Value);

        case EUSDValueType::TokenVector:
        case EUSDValueType::StringVector:
            return MakeStrings(Value, nullptr);

        case EUSDValueType::PathVector:
            return MakeStrings(Value, TEXT("path"));

        case EUSDValueType::LayerOffsetVector:
        {
            FJsonValue Offsets = FJsonValue::MakeArray();
            for (int32 Index = 0; Index + 1 < Value.Data.Size() / static_cast<int32>(sizeof(double)); Index += 2)
            {
                Offsets.Add(MakeLayerOffset(GetDouble(Value.Data, Index), GetDouble(Value.Data, Index + 1)));
            }

            return Offsets;
        }

        case EUSDValueType::TimeSamples:
        {
            FJsonValue Samples = FJsonValue::MakeArray();
            for (int32 Index = 0; Index < Value.Children->Size(); ++Index)
            {
                FJsonValue Sample = FJsonValue::MakeArray();
                Sample.Add(MakeNumber(GetDouble(Value.Data, Index)));
                Sample.Add(MakeCanonical((*Value.Children)[Index]));
                Samples.Add(::Move(Sample));
            }

            return MakeTagged(TEXT("samples"), ::Move(Samples));
        }

        case EUSDValueType::Unit:
            return MakeTagged(TEXT("unit"), FJsonValue(Value.Strings[0]));

        case EUSDValueType::Specifier:
        case EUSDValueType::Variability:
        case EUSDValueType::Permission:
            return MakeEnum(Value);

        case EUSDValueType::Spline:
        {
            FJsonValue Spline = FJsonValue::MakeObject();
            Spline.AddMember(TEXT("text"), MakeStrings(Value, nullptr));
            FJsonValue Numbers = FJsonValue::MakeArray();
            for (int32 Index = 0; Index < static_cast<int32>(EUSDSplineNumber::Count); ++Index)
            {
                Numbers.Add(MakeNumber(USD::GetComponent(Value, Index)));
            }

            FJsonValue Knots = FJsonValue::MakeArray();
            for (const FUSDValue& Knot : *Value.Children)
            {
                FJsonValue KnotValue = FJsonValue::MakeObject();
                KnotValue.AddMember(TEXT("text"), MakeStrings(Knot, nullptr));
                FJsonValue KnotNumbers = FJsonValue::MakeArray();
                for (int32 Index = 0; Index < static_cast<int32>(EUSDKnotNumber::Count); ++Index)
                {
                    KnotNumbers.Add(MakeNumber(USD::GetComponent(Knot, Index)));
                }

                KnotValue.AddMember(TEXT("numbers"), ::Move(KnotNumbers));
                if (Knot.Children && !Knot.Children->IsEmpty())
                {
                    KnotValue.AddMember(TEXT("customData"), MakeCanonical((*Knot.Children)[0]));
                }

                Knots.Add(::Move(KnotValue));
            }

            Spline.AddMember(TEXT("numbers"), ::Move(Numbers));
            Spline.AddMember(TEXT("knots"), ::Move(Knots));
            return MakeTagged(TEXT("spline"), ::Move(Spline));
        }

        case EUSDValueType::ArrayEdit:
        {
            FJsonValue Instructions = FJsonValue::MakeArray();
            for (const FUSDValue& Instruction : *Value.Children)
            {
                FJsonValue Entry = FJsonValue::MakeArray();
                Entry.Add(FJsonValue(Instruction.Strings[0]));
                for (const FUSDValue& Operand : *Instruction.Children)
                {
                    Entry.Add(Operand.bArray ? MakeTagged(TEXT("index"), MakeNumber(USD::GetComponent(Operand, 0))) : MakeCanonical(Operand));
                }

                Instructions.Add(::Move(Entry));
            }

            return MakeTagged(TEXT("arrayEdit"), ::Move(Instructions));
        }

        case EUSDValueType::UnregisteredValue:
            return MakeTagged(TEXT("unregistered"), MakeCanonical((*Value.Children)[0]));

        case EUSDValueType::Value:
        {
            FJsonValue Items = FJsonValue::MakeArray();
            for (const FUSDValue& Item : *Value.Children)
            {
                Items.Add(MakeCanonical(Item));
            }

            return Items;
        }

        case EUSDValueType::AssetPath:
            return Value.bArray ? MakeStrings(Value, TEXT("asset")) : MakeTagged(TEXT("asset"), FJsonValue(Value.Strings[0]));

        case EUSDValueType::Path:
            return Value.bArray ? MakeStrings(Value, TEXT("path")) : MakeTagged(TEXT("path"), FJsonValue(Value.Strings[0]));

        case EUSDValueType::String:
        case EUSDValueType::Token:
        case EUSDValueType::PathExpression:
            return Value.bArray ? MakeStrings(Value, nullptr) : FJsonValue(Value.Strings[0]);

        default:
        {
            if (!Value.bArray)
            {
                return MakeNumericElement(Value, 0);
            }

            FJsonValue Elements = FJsonValue::MakeArray();
            for (int32 Index = 0; Index < USD::GetNumElements(Value); ++Index)
            {
                Elements.Add(MakeNumericElement(Value, Index));
            }

            return Elements;
        }
    }
}

static const CHAR_T* GetSpecTypeName(EUSDSpecType Type)
{
    switch (Type)
    {
        case EUSDSpecType::PseudoRoot:         return TEXT("pseudoRoot");
        case EUSDSpecType::Prim:               return TEXT("prim");
        case EUSDSpecType::Variant:            return TEXT("variant");
        case EUSDSpecType::VariantSet:         return TEXT("variantSet");
        case EUSDSpecType::Attribute:          return TEXT("attribute");
        case EUSDSpecType::Relationship:       return TEXT("relationship");
        case EUSDSpecType::Connection:
        case EUSDSpecType::RelationshipTarget: return TEXT("target");
        default:                               return TEXT("unknown");
    }
}

static FJsonValue MakeCanonicalLayer(const FUSDLayer& Layer)
{
    FJsonValue Document = FJsonValue::MakeObject();
    for (const FUSDSpec& Spec : Layer.Specs)
    {
        FJsonValue Fields = FJsonValue::MakeObject();
        for (const FUSDField& Field : Spec.Fields)
        {
            Fields.AddMember(*Field.Name, MakeCanonical(Field.Value));
        }

        FJsonValue Entry = FJsonValue::MakeObject();
        Entry.AddMember(TEXT("type"), FJsonValue(GetSpecTypeName(Spec.Type)));
        Entry.AddMember(TEXT("fields"), ::Move(Fields));
        Document.AddMember(*Spec.Path, ::Move(Entry));
    }

    return Document;
}

// Whether two canonical values match: objects by member name in any order, arrays in order, numbers as doubles exactly
static bool MatchesCanonical(const FJsonValue& Expected, const FJsonValue& Actual, const FString& Where, FString& OutDifference)
{
    // OpenUSD keeps a value of a type it doesn't know as text, where this reader reads it by its shape
    if (Expected.Find(TEXT("unregistered")))
    {
        return true;
    }

    bool bMatches = Expected.GetType() == Actual.GetType();
    if (bMatches)
    {
        switch (Expected.GetType())
        {
            case EJsonType::Number:
                bMatches = Expected.GetDoubleOr(0.0) == Actual.GetDoubleOr(1.0);
                break;

            case EJsonType::Array:
                bMatches = Expected.Num() == Actual.Num();
                for (int32 Index = 0; bMatches && Index < Expected.Num(); ++Index)
                {
                    if (!MatchesCanonical(Expected[Index], Actual[Index], FString::Printf(TEXT("%s[%d]"), *Where, Index), OutDifference))
                    {
                        return false;
                    }
                }

                break;

            case EJsonType::Object:
                for (int32 Index = 0; Index < Expected.NumMembers(); ++Index)
                {
                    const FString&    Name   = Expected.GetMemberName(Index);
                    const FJsonValue* Member = Actual.Find(*Name);
                    if (!Member)
                    {
                        OutDifference = FString::Printf(TEXT("%s: %s is missing"), *Where, *Name);
                        return false;
                    }

                    if (!MatchesCanonical(Expected.GetMemberValue(Index), *Member, Where + TEXT(".") + Name, OutDifference))
                    {
                        return false;
                    }
                }

                for (int32 Index = 0; Index < Actual.NumMembers(); ++Index)
                {
                    if (!Expected.Find(*Actual.GetMemberName(Index)))
                    {
                        OutDifference = FString::Printf(TEXT("%s: %s isn't expected"), *Where, *Actual.GetMemberName(Index));
                        return false;
                    }
                }

                break;

            default:
                bMatches = Expected.Equals(Actual);
                break;
        }
    }

    if (!bMatches)
    {
        OutDifference = FString::Printf(TEXT("%s: expected %s, read %s"), *Where, *Json::ToString(Expected, EJsonWriteFlags::Compact), *Json::ToString(Actual, EJsonWriteFlags::Compact));
    }

    return bMatches;
}

static bool ReadText(const CHAR_T* Name, FUSDLayer& OutLayer, FString& OutError)
{
    TArray<uint8> Bytes;
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(GetFixturePath(Name));
    if (!FileHandle || !File::ReadFile(FileHandle.Get(), Bytes))
    {
        OutError = FString(TEXT("the fixture can't be read"));
        return false;
    }

    return USD::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), OutLayer, OutError);
}

static bool ReadString(const char* Text, FUSDLayer& OutLayer, FString& OutError)
{
    return USD::ReadUSDA(reinterpret_cast<const uint8*>(Text), std::strlen(Text), OutLayer, OutError);
}

// A fixture, text or crate, read as OpenUSD reads it, compared with its dump, the first difference logged
static bool MatchesDump(const CHAR_T* Name)
{
    FUSDLayer Layer;
    FString   Error;
    if (!ReadText(Name, Layer, Error))
    {
        LOG_ERROR("%s: %s", Name, *Error);
        return false;
    }

    FJsonValue Expected;
    if (!Json::LoadFromFile(GetFixturePath(Name) + TEXT(".json"), Expected))
    {
        LOG_ERROR("%s: its dump can't be read", Name);
        return false;
    }

    FString Difference;
    if (!MatchesCanonical(Expected, MakeCanonicalLayer(Layer), FString(Name), Difference))
    {
        LOG_ERROR("%s", *Difference);
        return false;
    }

    return true;
}

// A crate file OpenUSD wrote from a text fixture: read as OpenUSD reads the fixture, when it has a dump, and as this reader reads the fixture
static bool MatchesCrate(const CHAR_T* CrateName, const CHAR_T* TextName, bool bDump)
{
    FUSDLayer Crate;
    FUSDLayer Text;
    FString   Error;
    if (!ReadText(CrateName, Crate, Error) || !ReadText(TextName, Text, Error))
    {
        LOG_ERROR("%s: %s", CrateName, *Error);
        return false;
    }

    FString Difference;
    if (bDump)
    {
        FJsonValue Expected;
        if (!Json::LoadFromFile(GetFixturePath(TextName) + TEXT(".json"), Expected) || !MatchesCanonical(Expected, MakeCanonicalLayer(Crate), FString(CrateName), Difference))
        {
            LOG_ERROR("%s", *Difference);
            return false;
        }
    }

    if (!MatchesCanonical(MakeCanonicalLayer(Text), MakeCanonicalLayer(Crate), FString(CrateName), Difference))
    {
        LOG_ERROR("%s against %s: %s", CrateName, TextName, *Difference);
        return false;
    }

    return true;
}

// A dump read with each Placeholder in it as Value, the path here of what it names
static bool ReadDump(const FString& Path, const FString& Placeholder, const FString& Value, FJsonValue& OutDump)
{
    TArray<CHAR_T>          Characters;
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Path);
    if (!Handle || !File::ReadTextFile(Handle.Get(), Characters))
    {
        return false;
    }

    const FString Text(Characters.Data());
    FString       Dump;
    int32         Position = 0;
    for (int32 Found = Text.Find(Placeholder); Found != FString::InvalidIndex; Found = Text.Find(Placeholder, Position))
    {
        Dump    += Text.SubString(Position, Found - Position) + Value;
        Position = Found + Placeholder.Length();
    }

    Dump += Text.SubString(Position, Text.Length() - Position);
    return Json::Parse(FStringView(Dump), OutDump);
}

// A composition fixture, a .usda unless Name says otherwise, composed and flattened, compared with UsdStage::Flatten's layer of it
static bool MatchesComposition(const CHAR_T* Name, const FUSDComposeOptions& Options, TArray<FString>& OutWarnings)
{
    const FString Folder   = GetFixturePath(TEXT("Compose"));
    const FString File     = Folder + TEXT("/") + Name;
    const bool    bNamed   = File.EndsWith(TEXT(".usdz")) || File.EndsWith(TEXT(".usdc"));
    const FString Root     = bNamed ? File.SubString(0, File.Length() - 5) : File;
    FUSDLayer     Stage;
    FString       Error;
    if (!USD::Compose(bNamed ? File : File + TEXT(".usda"), Options, Stage, OutWarnings, Error))
    {
        LOG_ERROR("%s: %s", Name, *Error);
        return false;
    }

    FJsonValue Expected;
    FString    Difference;
    if (!ReadDump(Root + TEXT(".flattened.json"), FString(TEXT("{FOLDER}")), Folder, Expected) || !MatchesCanonical(Expected, MakeCanonicalLayer(Stage), FString(Name), Difference))
    {
        LOG_ERROR("%s", *Difference);
        return false;
    }

    return true;
}

static bool MatchesComposition(const CHAR_T* Name, TArray<FString>& OutWarnings)
{
    return MatchesComposition(Name, FUSDComposeOptions(), OutWarnings);
}

static bool HasWarning(const TArray<FString>& Warnings, const CHAR_T* Text)
{
    for (const FString& Warning : Warnings)
    {
        if (Warning.Contains(Text))
        {
            return true;
        }
    }

    return false;
}

static double GetNumber(const FUSDValue& Value, EUSDSplineNumber Number)
{
    return USD::GetComponent(Value, static_cast<int32>(Number));
}

static double GetNumber(const FUSDValue& Value, EUSDKnotNumber Number)
{
    return USD::GetComponent(Value, static_cast<int32>(Number));
}

static const FUSDValue* FindValue(const FUSDLayer& Layer, const CHAR_T* Path, const CHAR_T* Field)
{
    const FUSDSpec* Spec = USD::FindSpec(Layer, FString(Path));
    return Spec ? USD::FindField(*Spec, Field) : nullptr;
}

static bool IsToken(const FUSDValue& Value, const CHAR_T* Text)
{
    return Value.Type == EUSDValueType::Token && Value.Strings.Size() == 1 && Value.Strings[0] == Text;
}

// An array edit's instruction: its name, and its operands' kinds, I for an index and L for a literal
static bool IsInstruction(const FUSDValue& Instruction, const CHAR_T* Name, const CHAR_T* Kinds)
{
    if (!IsToken(Instruction, Name) || !Instruction.Children || Instruction.Children->Size() != FString(Kinds).Length())
    {
        return false;
    }

    for (int32 Index = 0; Index < Instruction.Children->Size(); ++Index)
    {
        if ((*Instruction.Children)[Index].bArray != (Kinds[Index] == 'I'))
        {
            return false;
        }
    }

    return true;
}

// A value as write_animation_fixtures.py writes OpenUSD's: numbers as doubles, quaternions imaginary first, a block as null
static bool MatchesAnimatedValue(const FJsonValue& Expected, bool bHasValue, const FUSDValue& Value)
{
    if (Expected.IsNull() || !bHasValue)
    {
        return Expected.IsNull() && !bHasValue;
    }

    if (Expected.IsString())
    {
        return !Value.Strings.IsEmpty() && Value.Strings[0] == Expected.GetStringOr(TEXT(""));
    }

    TArray<double> Numbers;
    const auto Gather = [&Numbers](const FJsonValue& Item, const auto& Self) -> void
    {
        if (Item.IsArray())
        {
            for (int32 Index = 0; Index < Item.Num(); ++Index)
            {
                Self(Item[Index], Self);
            }
        }
        else
        {
            bool bBool = false;
            Numbers.Add(Item.IsBool() && Item.TryGetBool(bBool) ? (bBool ? 1.0 : 0.0) : Item.GetDoubleOr(0.0));
        }
    };

    Gather(Expected, Gather);
    const int32 Count = USD::GetNumElements(Value) * USD::GetNumComponents(Value.Type);
    if (Count != Numbers.Size())
    {
        return false;
    }

    for (int32 Index = 0; Index < Count; ++Index)
    {
        const double Component = USD::GetComponent(Value, Index);
        if (std::abs(Component - Numbers[Index]) > 1e-5 * Math::Max(1.0, std::abs(Numbers[Index])))
        {
            return false;
        }
    }

    return true;
}

// Every attribute of an animation fixture at every time, linear and held, against OpenUSD's values for it
static bool MatchesAnimation(const CHAR_T* Name, const CHAR_T* ValuesName, bool bCompose, FString& OutDifference)
{
    FJsonValue      Expected;
    FUSDLayer       Layer;
    TArray<FString> Warnings;
    FString         Error;
    const bool bRead = bCompose ? USD::Compose(GetFixturePath(Name), FUSDComposeOptions(), Layer, Warnings, Error) : ReadText(Name, Layer, Error);
    if (!bRead || !Json::LoadFromFile(GetFixturePath(ValuesName), Expected))
    {
        OutDifference = FString::Printf(TEXT("%s or its values couldn't be read: %s"), Name, *Error);
        return false;
    }

    const FJsonValue& Times      = *Expected.Find(TEXT("times"));
    const FJsonValue& Attributes = *Expected.Find(TEXT("attributes"));
    OutDifference.Clear();
    for (int32 Member = 0; Member < Attributes.NumMembers(); ++Member)
    {
        const FString&  Path = Attributes.GetMemberName(Member);
        const FUSDSpec* Spec = USD::FindSpec(Layer, Path);
        if (!Spec)
        {
            OutDifference = FString::Printf(TEXT("%s has no %s"), Name, *Path);
            return false;
        }

        for (int32 Mode = 0; Mode < 2; ++Mode)
        {
            const FJsonValue& Values = *Attributes.GetMemberValue(Member).Find(Mode == 0 ? TEXT("linear") : TEXT("held"));
            for (int32 Index = 0; Index < Times.Num(); ++Index)
            {
                const double Time = Times[Index].GetDoubleOr(0.0);
                FUSDValue    Value;
                const bool   bHasValue = USD::GetValueAtTime(*Spec, Time, Value, Mode == 1);
                if (!MatchesAnimatedValue(Values[Index], bHasValue, Value))
                {
                    FString Found = bHasValue ? FString() : FString(TEXT("nothing"));
                    for (int32 Component = 0; bHasValue && Component < USD::GetNumElements(Value) * USD::GetNumComponents(Value.Type); ++Component)
                    {
                        Found += FString::Printf(TEXT("%g "), USD::GetComponent(Value, Component));
                    }

                    OutDifference += FString::Printf(TEXT("\n%s: %s %s at %g is %s"), Name, *Path, Mode == 0 ? TEXT("linear") : TEXT("held"), Time, *Found);
                    break;
                }
            }
        }
    }

    return OutDifference.IsEmpty();
}

// Every layer of text_checks.json read or refused as OpenUSD does, and read into the same specs and fields
static bool MatchesTextChecks()
{
    FJsonValue Checks;
    if (!Json::LoadFromFile(GetFixturePath(TEXT("text_checks.json")), Checks) || !Checks.Find(TEXT("cases")))
    {
        LOG_ERROR("text_checks.json can't be read");
        return false;
    }

    const FJsonValue& Cases = *Checks.Find(TEXT("cases"));
    int32 NumDifferences = 0;
    for (int32 Index = 0; Index < Cases.Num(); ++Index)
    {
        const FString     Text     = Cases[Index].Find(TEXT("text"))->GetStringOr(TEXT(""));
        const FJsonValue& Expected = *Cases[Index].Find(TEXT("layer"));
        FUSDLayer Layer;
        FString   Error;
        FString   Difference;
        const bool bRead = ReadString((std::string("#usda 1.0\n") + StringCast<char>(*Text).Get()).c_str(), Layer, Error);
        if (bRead == Expected.IsNull())
        {
            Difference = bRead ? FString(TEXT("OpenUSD refuses it")) : FString(TEXT("OpenUSD reads it: ")) + Error;
        }
        else if (!bRead || MatchesCanonical(Expected, MakeCanonicalLayer(Layer), FString(), Difference))
        {
            continue;
        }

        LOG_ERROR("%s\n%s", *Text, *Difference);
        ++NumDifferences;
    }

    return Cases.Num() > 0 && NumDifferences == 0;
}

// Every expression of variable_expressions.json given the text OpenUSD gives it, or refused where OpenUSD has an error or a value that isn't a string
static bool MatchesVariableExpressions()
{
    FJsonValue Expected;
    FUSDLayer  Layer;
    FString    Error;
    if (!Json::LoadFromFile(GetFixturePath(TEXT("variable_expressions.json")), Expected) || !Expected.Find(TEXT("cases")) ||
        !ReadString(StringCast<char>(*Expected.Find(TEXT("layer"))->GetStringOr(TEXT(""))).Get(), Layer, Error))
    {
        LOG_ERROR("variable_expressions.json can't be read: %s", *Error);
        return false;
    }

    const FUSDValue*  Variables = FindValue(Layer, TEXT("/"), TEXT("expressionVariables"));
    const FJsonValue& Cases     = *Expected.Find(TEXT("cases"));
    int32 NumDifferences = 0;
    for (int32 Index = 0; Variables && Index < Cases.Num(); ++Index)
    {
        const FString     Expression = Cases[Index].Find(TEXT("expression"))->GetStringOr(TEXT(""));
        const FJsonValue* Text       = Cases[Index].Find(TEXT("text"));
        FString Found;
        bool    bMatches = USDVariableExpression::IsExpression(Expression) == (Text != nullptr);
        if (bMatches && Text)
        {
            const bool bEvaluated = USDVariableExpression::Evaluate(Expression, *Variables, Found, Error);
            bMatches = Text->IsString() ? bEvaluated && Found == Text->GetStringOr(TEXT("")) : !bEvaluated && !Error.IsEmpty();
        }

        if (!bMatches)
        {
            LOG_ERROR("Variable expression %s gives '%s' (%s)", *Expression, *Found, *Error);
            ++NumDifferences;
        }

        Error.Clear();
    }

    return Variables && Cases.Num() == 315 && NumDifferences == 0;
}

bool USD_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A layer using every construct of the text format's grammar, read as OpenUSD 26.03 reads it"));
    {
        TEST_EXPECT(MatchesDump(TEXT("grammar.usda")));
    }

    TEST_SECTION(TEXT("Numbers, lists, types, names, paths and metadata, right and wrong, each read or refused as OpenUSD does"));
    {
        TEST_EXPECT(MatchesTextChecks());
    }

    TEST_SECTION(TEXT("Every remaining value type, comments and escapes, relative paths, unsorted samples and nested variant sets"));
    {
        TEST_EXPECT(MatchesDump(TEXT("extras.usda")));
    }

    TEST_SECTION(TEXT("Splines in OpenUSD's model, animation blocks, and array edits by instruction, prepends and appends as inserts"));
    {
        FUSDLayer Layer;
        FString   Error;
        TEST_EXPECT(ReadText(TEXT("newer.usda"), Layer, Error));

        const FUSDValue* Spline = FindValue(Layer, TEXT("/A.s"), TEXT("spline"));
        TEST_EXPECT(Spline && Spline->Type == EUSDValueType::Spline && Spline->Children && Spline->Children->Size() == 3);
        if (Spline && Spline->Children && Spline->Children->Size() == 3)
        {
            TEST_EXPECT(Spline->Strings[static_cast<int32>(EUSDSplineText::ValueType)] == TEXT("double") && Spline->Strings[static_cast<int32>(EUSDSplineText::CurveType)] == TEXT("bezier"));
            TEST_EXPECT(Spline->Strings[static_cast<int32>(EUSDSplineText::PreExtrapolation)] == TEXT("held") && Spline->Strings[static_cast<int32>(EUSDSplineText::PostExtrapolation)] == TEXT("sloped"));
            TEST_EXPECT(GetNumber(*Spline, EUSDSplineNumber::PostSlope) == 0.5 && GetNumber(*Spline, EUSDSplineNumber::HasInnerLoops) == 1.0);
            TEST_EXPECT(GetNumber(*Spline, EUSDSplineNumber::ProtoEnd) == 10.0 && GetNumber(*Spline, EUSDSplineNumber::NumPostLoops) == 2.0 && GetNumber(*Spline, EUSDSplineNumber::ValueOffset) == 3.5);
            TEST_EXPECT(std::isnan(GetNumber(*Spline, EUSDSplineNumber::PreLoopBoundary)));

            const FUSDValue& Held  = (*Spline->Children)[0];
            const FUSDValue& Dual  = (*Spline->Children)[1];
            const FUSDValue& Final = (*Spline->Children)[2];
            TEST_EXPECT(GetNumber(Held, EUSDKnotNumber::Time) == 1.0 && GetNumber(Held, EUSDKnotNumber::Value) == 5.0 && Held.Strings[0] == TEXT("held"));
            TEST_EXPECT(GetNumber(Dual, EUSDKnotNumber::DualValued) == 1.0 && GetNumber(Dual, EUSDKnotNumber::PreValue) == 7.0 && GetNumber(Dual, EUSDKnotNumber::Value) == 8.0);
            TEST_EXPECT(GetNumber(Dual, EUSDKnotNumber::PreTanWidth) == 0.5 && GetNumber(Dual, EUSDKnotNumber::PreTanSlope) == 1.0 && Dual.Strings[0] == TEXT("curve"));
            TEST_EXPECT(Dual.Strings[static_cast<int32>(EUSDKnotText::PostTanAlgorithm)] == TEXT("autoEase") && Dual.Children && (*Dual.Children)[0].Type == EUSDValueType::Dictionary);
            TEST_EXPECT(GetNumber(Final, EUSDKnotNumber::Time) == 3.0 && Final.Strings[0] == TEXT("linear"));
        }

        const FUSDValue* Block = FindValue(Layer, TEXT("/A.b"), TEXT("default"));
        TEST_EXPECT(Block && Block->Type == EUSDValueType::AnimationBlock);

        const FUSDValue* Edit = FindValue(Layer, TEXT("/A.c"), TEXT("default"));
        TEST_EXPECT(Edit && Edit->Type == EUSDValueType::ArrayEdit && Edit->Children && Edit->Children->Size() == 8);
        if (Edit && Edit->Children && Edit->Children->Size() == 8)
        {
            const TArray<FUSDValue>& Instructions = *Edit->Children;
            TEST_EXPECT(IsInstruction(Instructions[0], TEXT("insert"), TEXT("LI")) && IsInstruction(Instructions[1], TEXT("insert"), TEXT("II")));
            TEST_EXPECT(USD::GetComponent((*Instructions[0].Children)[1], 0) == static_cast<double>(std::numeric_limits<int64>::min()) && USD::GetComponent((*Instructions[1].Children)[1], 0) == 0.0);
            TEST_EXPECT(IsInstruction(Instructions[2], TEXT("write"), TEXT("LI")) && IsInstruction(Instructions[3], TEXT("erase"), TEXT("I")));
            TEST_EXPECT(IsInstruction(Instructions[4], TEXT("insert"), TEXT("LI")) && IsInstruction(Instructions[5], TEXT("minsize"), TEXT("L")));
            TEST_EXPECT(IsInstruction(Instructions[6], TEXT("resize"), TEXT("LL")) && IsInstruction(Instructions[7], TEXT("maxsize"), TEXT("L")));
            TEST_EXPECT(USD::GetComponent((*Instructions[2].Children)[0], 0) == 9.0 && USD::GetComponent((*Instructions[4].Children)[1], 0) == 2.0);
        }

        const FUSDValue* Tuples = FindValue(Layer, TEXT("/A.d"), TEXT("default"));
        TEST_EXPECT(Tuples && Tuples->Children && Tuples->Children->Size() == 1 && IsInstruction((*Tuples->Children)[0], TEXT("insert"), TEXT("LI")) &&
                    (*(*Tuples->Children)[0].Children)[0].Type == EUSDValueType::Vec3f && USD::GetComponent((*(*Tuples->Children)[0].Children)[0], 2) == 3.0);

        TEST_EXPECT(!ReadString("#usda 1.0\ndef \"A\" {\n    int[] c = edit [ shuffle 1 ]\n}\n", Layer, Error) && Error.Contains(TEXT("array edit instruction")));
    }

    TEST_SECTION(TEXT("A loop's boundary time, newer than the OpenUSD 26.03 that checks the fixtures"));
    {
        FUSDLayer Layer;
        FString   Error;
        TEST_EXPECT(ReadString("#usda 1.0\ndef \"A\" {\n    double s.spline = {\n        post: loop reset (5),\n        1: 2,\n    }\n}\n", Layer, Error));
        const FUSDValue* Spline = FindValue(Layer, TEXT("/A.s"), TEXT("spline"));
        TEST_EXPECT(Spline && Spline->Strings[static_cast<int32>(EUSDSplineText::PostExtrapolation)] == TEXT("loopReset") && GetNumber(*Spline, EUSDSplineNumber::PostLoopBoundary) == 5.0);
    }

    TEST_SECTION(TEXT("Values at any time as OpenUSD resolves them: time samples of every type, linear and held, and splines of every kind"));
    {
        for (const CHAR_T* Name : { TEXT("animation.usda"), TEXT("animation.usdc") })
        {
            FString Difference;
            const bool bMatches = MatchesAnimation(Name, TEXT("animation_values.json"), false, Difference);
            if (!bMatches)
            {
                LOG_ERROR("%s", *Difference);
            }

            TEST_EXPECT(bMatches);
        }
    }

    TEST_SECTION(TEXT("Loops that start or end at a boundary time, as OpenUSD 26.08 writes them in text and crate 0.15 and resolves them, and moved by a layer offset"));
    {
        TEST_EXPECT(MatchesCrate(TEXT("loop_boundaries.usdc"), TEXT("loop_boundaries.usda"), false));
        for (const CHAR_T* Name : { TEXT("loop_boundaries.usda"), TEXT("loop_boundaries.usdc"), TEXT("loop_boundaries_offset.usda") })
        {
            const bool bOffset = CString::Strcmp(Name, TEXT("loop_boundaries_offset.usda")) == 0;
            FString Difference;
            const bool bMatches = MatchesAnimation(Name, bOffset ? TEXT("loop_boundaries_offset_values.json") : TEXT("loop_boundaries_values.json"), bOffset, Difference);
            if (!bMatches)
            {
                LOG_ERROR("%s", *Difference);
            }

            TEST_EXPECT(bMatches);
        }
    }

    TEST_SECTION(TEXT("Crate files OpenUSD wrote at every version from 0.0.1 to 0.14.0, read as OpenUSD and the text reader read their sources"));
    {
        TEST_EXPECT(MatchesDump(TEXT("basic.usda")));
        static const CHAR_T* const Versions[] = { TEXT("0_0_1"), TEXT("0_1_0"), TEXT("0_2_0"), TEXT("0_4_0"), TEXT("0_5_0"), TEXT("0_6_0"), TEXT("0_7_0"), TEXT("0_8_0") };
        for (const CHAR_T* Version : Versions)
        {
            TEST_EXPECT(MatchesCrate(*(FString(TEXT("basic_")) + Version + TEXT(".usdc")), TEXT("basic.usda"), true));
        }

        TEST_EXPECT(MatchesCrate(TEXT("extras.usdc"), TEXT("extras.usda"), true));
        TEST_EXPECT(MatchesCrate(TEXT("edits.usdc"), TEXT("edits.usda"), false));
    }

    TEST_SECTION(TEXT("Blender's default scene exported as USDA and as USDC, each read as OpenUSD reads it (the text file's properties are sorted)"));
    {
        TEST_EXPECT(MatchesDump(TEXT("blender_scene.usda")));
        TEST_EXPECT(MatchesDump(TEXT("blender_scene.usdc")));
    }

    TEST_SECTION(TEXT("Crate refusals: a newer version, a cut-short file and one that isn't a crate file"));
    {
        TArray<uint8> Bytes;
        TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(GetFixturePath(TEXT("basic_0_8_0.usdc")));
        TEST_EXPECT(FileHandle && File::ReadFile(FileHandle.Get(), Bytes) && USD::IsUSDC(Bytes.Data(), static_cast<uint64>(Bytes.Size())));

        FUSDLayer Layer;
        FString   Error;
        TArray<uint8> Newer = Bytes;
        Newer[9] = 16;
        TEST_EXPECT(!USD::ReadUSDC(Newer.Data(), static_cast<uint64>(Newer.Size()), Layer, Error) && Error.Contains(TEXT("0.16.0")));

        TEST_EXPECT(!USD::ReadUSDC(Bytes.Data(), static_cast<uint64>(Bytes.Size() / 2), Layer, Error) && Error.Contains(TEXT("past the end")));
        TEST_EXPECT(!USD::Read(reinterpret_cast<const uint8*>("PLY format"), 10, Layer, Error) && Error.Contains(TEXT("neither")));
    }

    TEST_SECTION(TEXT("Damaged crates are refused with why, at once and without memory for what they say they hold, and a field of another type is left out"));
    {
        const auto RefusesCrate = [](const CHAR_T* Name, const CHAR_T* Expected)
        {
            FUSDLayer Layer;
            FString   Error;
            if (ReadText(*(FString(TEXT("Crates/")) + Name), Layer, Error) || !Error.Contains(Expected))
            {
                LOG_ERROR("%s: %s", Name, *Error);
                return false;
            }

            return true;
        };

        TEST_EXPECT(RefusesCrate(TEXT("overflow.usdc"), TEXT("claims more than it can hold")));
        TEST_EXPECT(RefusesCrate(TEXT("lie.usdc"), TEXT("claims more than it can hold")));
        TEST_EXPECT(RefusesCrate(TEXT("path_explosion.usdc"), TEXT("path")));
        TEST_EXPECT(RefusesCrate(TEXT("path_loop.usdc"), TEXT("path")));
        TEST_EXPECT(RefusesCrate(TEXT("deep.usdc"), TEXT("more than 256 elements deep")));
        TEST_EXPECT(RefusesCrate(TEXT("deep_siblings.usdc"), TEXT("more than 256 elements deep")));
        TEST_EXPECT(RefusesCrate(TEXT("deep_siblings_compressed.usdc"), TEXT("more than 256 elements deep")));
        TEST_EXPECT(RefusesCrate(TEXT("short_tokens.usdc"), TEXT("a compressed block is cut short")));
        TEST_EXPECT(RefusesCrate(TEXT("short_codes.usdc"), TEXT("compressed integers are cut short")));
        TEST_EXPECT(RefusesCrate(TEXT("short_numbers.usdc"), TEXT("compressed integers are cut short")));
        TEST_EXPECT(RefusesCrate(TEXT("path_name.usdc"), TEXT("/B}C isn't a path")));
        TEST_EXPECT(RefusesCrate(TEXT("dictionary_bomb.usdc"), TEXT("/A's customData")));
        TEST_EXPECT(RefusesCrate(TEXT("child_name.usdc"), TEXT("/A's primChildren has a name that can't be in a path")));

        FUSDLayer Layer;
        FString   Error;
        TEST_EXPECT(ReadText(TEXT("Crates/mistyped.usdc"), Layer, Error) && Layer.Warnings.Size() == 1 && Layer.Warnings[0].Contains(TEXT("11 fields")) && Layer.Warnings[0].Contains(TEXT("/A's timeSamples")));
        const FUSDSpec*  Prim = USD::FindSpec(Layer, FString(TEXT("/A")));
        const FUSDValue* Kind = FindValue(Layer, TEXT("/A"), TEXT("kind"));
        TEST_EXPECT(Prim && Prim->Fields.Size() == 2 && Kind && IsToken(*Kind, TEXT("model")));

        // Knots in time order, the last of two at one time kept, each with its own data; and the same spline as text
        FUSDLayer Knots;
        FUSDLayer Text;
        TEST_EXPECT(ReadText(TEXT("Crates/knots.usdc"), Knots, Error));
        TEST_EXPECT(ReadString("#usda 1.0\ndef \"A\"\n{\n    double x.spline = {\n3: 30,\n1: 10; { int at = 1 },\n3: 31; { int at = 3 },\n2: 20,\n}\n}\n", Text, Error));
        for (const FUSDLayer* Source : { &Knots, &Text })
        {
            const FUSDValue* Spline = FindValue(*Source, TEXT("/A.x"), TEXT("spline"));
            const bool bKnots = Spline && Spline->Children && Spline->Children->Size() == 3;
            TEST_EXPECT(bKnots);
            for (int32 Index = 0; bKnots && Index < 3; ++Index)
            {
                const FUSDValue& Knot  = (*Spline->Children)[Index];
                const double     Value = USD::GetComponent(Knot, static_cast<int32>(EUSDKnotNumber::Value));
                TEST_EXPECT(USD::GetComponent(Knot, static_cast<int32>(EUSDKnotNumber::Time)) == Index + 1 && Value == (Index == 2 ? 31.0 : (Index + 1) * 10.0));
                const FUSDValue* Data = Knot.Children && Knot.Children->Size() == 1 ? &(*Knot.Children)[0] : nullptr;
                TEST_EXPECT((Data != nullptr) == (Index != 1) && (!Data || (Data->Children && !Data->Children->IsEmpty() && USD::GetComponent((*Data->Children)[0], 0) == Index + 1)));
            }
        }

        FUSDLayer       Stage;
        TArray<FString> Warnings;
        TEST_EXPECT(USD::Compose(GetFixturePath(TEXT("Crates/twice.usdc")), Stage, Warnings, Error) && Warnings.IsEmpty() && Stage.Specs.Size() == 71);
        TEST_EXPECT(USD::Compose(GetFixturePath(TEXT("Crates/mistyped.usdc")), Stage, Warnings, Error) && Warnings.Size() == 1 && HasWarning(Warnings, TEXT("mistyped.usdc: 11 fields")));
    }

    TEST_SECTION(TEXT("Composition flattened as UsdStage::Flatten writes it: sublayers, references and payloads, inherits and variants"));
    {
        TArray<FString> Warnings;
        TEST_EXPECT(MatchesComposition(TEXT("sublayers"), Warnings) && Warnings.IsEmpty());
        TEST_EXPECT(MatchesComposition(TEXT("animation_blocks"), Warnings) && Warnings.IsEmpty());
        TEST_EXPECT(MatchesComposition(TEXT("clips"), Warnings) && Warnings.IsEmpty());

        TArray<FString> ReferenceWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("references"), ReferenceWarnings) && HasWarning(ReferenceWarnings, TEXT("/Elsewhere")));

        TArray<FString> InheritWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("inherits"), InheritWarnings) && InheritWarnings.IsEmpty());

        TArray<FString> VariantWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("variants"), VariantWarnings) && VariantWarnings.IsEmpty());

        TArray<FString> PayloadWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("payloads"), PayloadWarnings) && PayloadWarnings.IsEmpty());

        // Time codes in metadata move with a layer's offset, a root layer's own asset paths are anchored, and empty samples are no opinion
        TArray<FString> MetadataWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("metadata"), MetadataWarnings) && MatchesComposition(TEXT("empty_samples"), MetadataWarnings) && MetadataWarnings.IsEmpty());

        // A crate from before 0.8 has one payload rather than a list of them
        TEST_EXPECT(MatchesComposition(TEXT("old_payload.usdc"), PayloadWarnings) && PayloadWarnings.IsEmpty());

        // A stage opened without its payloads, which aren't read either
        FUSDComposeOptions Unloaded;
        Unloaded.bLoadPayloads = false;
        TEST_EXPECT(MatchesComposition(TEXT("payloads_unloaded"), Unloaded, PayloadWarnings) && PayloadWarnings.IsEmpty());

        // A layer in itself, offsets that can't be inverted, which OpenUSD uses none instead of, and relocates it ignores
        TArray<FString> WrongWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("wrong"), WrongWarnings));
        for (const CHAR_T* Text : { TEXT("wrong.usda is a sublayer of itself"), TEXT("wrong_weak.usda is sublayered with an offset"), TEXT("/Char has an arc offset"), TEXT("/Char/Rig/Child/Deeper"),
                                    TEXT("/Char/Rig/Up to /Char"), TEXT("/Char/Rig/Same to /Char/Rig/Same"), TEXT("conflicts with another relocate") })
        {
            TEST_EXPECT(HasWarning(WrongWarnings, Text));
        }

        TArray<FString> ClipWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("clip_expressions"), ClipWarnings) && ClipWarnings.Size() == 1 && HasWarning(ClipWarnings, TEXT("clip_expressions_${CLIP}")));

        TArray<FString> CycleWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("cycle"), CycleWarnings) && HasWarning(CycleWarnings, TEXT("cycle")) && HasWarning(CycleWarnings, TEXT("nope.usda")));

        // Every construct of the grammar composes; prims' own relocates are the legacy form a stage ignores, and the layers it names that
        // don't exist are warnings
        FUSDLayer       Stage;
        FString         Error;
        TArray<FString> GrammarWarnings;
        TEST_EXPECT(USD::Compose(GetFixturePath(TEXT("grammar.usda")), Stage, GrammarWarnings, Error) && HasWarning(GrammarWarnings, TEXT("heavy.usdc")));
    }

    TEST_SECTION(TEXT("USDZ packages: their files in the archive's order, the first the root layer, layers and assets inside them anchored there"));
    {
        FUSDZPackage Package;
        FString      Error;
        TEST_EXPECT(Package.Open(GetFixturePath(TEXT("package.usdz")), Error) && Package.GetEntries().Size() == 3);
        TEST_EXPECT(Package.GetRootLayer() && Package.GetRootLayer()->Name == TEXT("model.usda"));

        const FUSDZEntry* Texture = Package.Find(FString(TEXT("Textures/Checker.png")));
        TArray<uint8>     Bytes;
        TEST_EXPECT(Texture && Texture->Size == 75 && Package.Read(*Texture, Bytes) && Bytes.Size() == 75 && Bytes[1] == 'P' && Bytes[2] == 'N' && Bytes[3] == 'G');

        FString PackagePath;
        FString Inner;
        TEST_EXPECT(USD::SplitPackagePath(FString(TEXT("C:/Cars/Car.usdz[Textures/Paint.png]")), PackagePath, Inner) && PackagePath == TEXT("C:/Cars/Car.usdz") && Inner == TEXT("Textures/Paint.png"));
        TEST_EXPECT(USD::SplitPackagePath(FString(TEXT("C:/Cars/Car.usdz")), PackagePath, Inner) && Inner.IsEmpty() && !USD::SplitPackagePath(FString(TEXT("C:/Cars/Car.usda")), PackagePath, Inner));

        // The package composes from its root layer, the layer it references in a folder of its own included
        FUSDLayer       Stage;
        TArray<FString> Warnings;
        TEST_EXPECT(USD::Compose(GetFixturePath(TEXT("package.usdz")), Stage, Warnings, Error) && Warnings.IsEmpty());
        TEST_EXPECT(USD::FindSpec(Stage, FString(TEXT("/Model/Quad"))) && FindValue(Stage, TEXT("/Model/Attached.xformOp:translate"), TEXT("default")));
        const FUSDValue* File = FindValue(Stage, TEXT("/Model/Looks/Checker/Image.inputs:file"), TEXT("default"));
        TEST_EXPECT(File && !File->Strings.IsEmpty() && File->Strings[0].EndsWith(TEXT("package.usdz[textures/checker.png]")));

        // A package inside a package, its layers and files named through both, one of them only there beside the outer package
        TArray<FString> NestedWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("nested/outer.usdz"), NestedWarnings) && NestedWarnings.Size() == 1 && HasWarning(NestedWarnings, TEXT("nope.usdz")));

        // A package whose files are compressed isn't one USDZ allows
        FUSDZPackage Compressed;
        TEST_EXPECT(!Compressed.Open(GetFixturePath(TEXT("compressed.usdz")), Error) && Error.Contains(TEXT("model.usda")) && Error.Contains(TEXT("compressed")));
    }

    TEST_SECTION(TEXT("Composition as Pcp indexes it: specializes, classes implied across references, local classes, internal references, rates, relocates"));
    {
        // A referenced asset's own opinions beat the stage's on a class it specializes, but not on one it inherits; a target the
        // inherited class names outside the rig's scope is dropped, as OpenUSD drops it
        TArray<FString> ClassWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("classes"), ClassWarnings) && HasWarning(ClassWarnings, TEXT("/Asset/Prop")));

        TArray<FString> RateWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("rates"), RateWarnings) && RateWarnings.IsEmpty());

        // A layer's relocates move a rig's animation interface out of it, targets following, and remove a prim
        TArray<FString> RelocateWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("relocates"), RelocateWarnings) && RelocateWarnings.IsEmpty());

        // Fallbacks in order, the first a set offers winning; a reference to a prim under one with a selected variant carries it
        FUSDComposeOptions Fallbacks;
        Fallbacks.VariantFallbacks.Add(FString(TEXT("size")), TArray<FString>({ FString(TEXT("small")), FString(TEXT("large")) }));
        Fallbacks.VariantFallbacks.Add(FString(TEXT("finish")), TArray<FString>({ FString(TEXT("glossy")), FString(TEXT("matte")) }));
        TArray<FString> FallbackWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("fallbacks"), Fallbacks, FallbackWarnings) && FallbackWarnings.IsEmpty());

        // Expressions in sublayers, arcs, selections and asset values, with the variables of the layer stacks that reach them; what can't be
        // evaluated is a warning that says what and why, and None is silent
        FUSDComposeOptions VariableFallbacks;
        VariableFallbacks.VariantFallbacks.Add(FString(TEXT("v")), TArray<FString>({ FString(TEXT("missing")), FString(TEXT("two")) }));
        TArray<FString> VariableWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("variables"), VariableFallbacks, VariableWarnings));
        for (const CHAR_T* Text : { TEXT("MISSING"), TEXT("TOKEN"), TEXT("NUMBER") })
        {
            TEST_EXPECT(HasWarning(VariableWarnings, Text));
        }

        TEST_EXPECT(!HasWarning(VariableWarnings, TEXT("NOTHING")));

        // The import's own selection wins over the stage's
        FUSDComposeOptions Chosen;
        Chosen.VariantSelections.Add(FString(TEXT("look")), FString(TEXT("blue")));
        FUSDLayer       Stage;
        FString         Error;
        TArray<FString> ChosenWarnings;
        TEST_EXPECT(USD::Compose(GetFixturePath(TEXT("Compose/fallbacks.usda")), Chosen, Stage, ChosenWarnings, Error));
        const FUSDValue* Color = FindValue(Stage, TEXT("/Inherited.color"), TEXT("default"));
        TEST_EXPECT(Color && USD::GetComponent(*Color, 0) == 0.0 && USD::GetComponent(*Color, 2) == 1.0);
    }

    TEST_SECTION(TEXT("Path expressions as Sdf parses and writes them, made absolute, composed over weaker ones and mapped through references"));
    {
        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(GetFixturePath(TEXT("path_expressions.json")), Expected));
        const FJsonValue* Cases = Expected.Find(TEXT("cases"));
        TEST_EXPECT(Cases && Cases->Num() == 97);
        for (int32 Index = 0; Cases && Index < Cases->Num(); ++Index)
        {
            const FJsonValue& Case     = (*Cases)[Index];
            const FString     Input    = Case.Find(TEXT("input"))->GetStringOr(TEXT(""));
            const FJsonValue* Text     = Case.Find(TEXT("text"));
            const FJsonValue* Absolute = Case.Find(TEXT("absolute"));

            FUSDPathExpression Expression;
            FString            Error;
            const bool bParsed = FUSDPathExpression::Parse(Input, Expression, Error);
            const bool bMatches = Text && Text->IsString() ? bParsed && Expression.GetText() == Text->GetStringOr(TEXT("")) &&
                Expression.MakeAbsolute(FString(TEXT("/World/Anchor"))).GetText() == Absolute->GetStringOr(TEXT("")) : !bParsed;
            if (!bMatches)
            {
                LOG_ERROR("Path expression '%s' reads as '%s' (%s)", *Input, *Expression.GetText(), *Error);
            }

            TEST_EXPECT(bMatches);
        }

        const FJsonValue* Compositions = Expected.Find(TEXT("compositions"));
        TEST_EXPECT(Compositions && Compositions->Num() == 8);
        for (int32 Index = 0; Compositions && Index < Compositions->Num(); ++Index)
        {
            const FJsonValue&  Case = (*Compositions)[Index];
            FUSDPathExpression Strong;
            FUSDPathExpression Weak;
            FString            Error;
            TEST_EXPECT(FUSDPathExpression::Parse(Case.Find(TEXT("strong"))->GetStringOr(TEXT("")), Strong, Error));
            TEST_EXPECT(FUSDPathExpression::Parse(Case.Find(TEXT("weak"))->GetStringOr(TEXT("")), Weak, Error));
            TEST_EXPECT(Strong.ComposeOver(Weak).GetText() == Case.Find(TEXT("text"))->GetStringOr(TEXT("?")));
        }

        // An opinion's expression maps through its reference, a prefix outside it meaning nothing, and composes over a sublayer's with %_
        TArray<FString> ExpressionWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("expressions"), ExpressionWarnings) && ExpressionWarnings.IsEmpty());
    }

    TEST_SECTION(TEXT("Variable expressions as Sdf evaluates them: strings, variables, numbers, lists and functions, right and wrong"));
    {
        TEST_EXPECT(MatchesVariableExpressions());
    }

    TEST_SECTION(TEXT("Instances share a prototype as Pcp's instance key says: the same arcs and variant selections, whatever their own transforms"));
    {
        FUSDLayer           Stage;
        FUSDCompositionInfo Info;
        TArray<FString>     Warnings;
        FString             Error;
        TEST_EXPECT(USD::Compose(GetFixturePath(TEXT("native_instances.usda")), FUSDComposeOptions(), Stage, Info, Warnings, Error));

        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(GetFixturePath(TEXT("native_instances.results.json")), Expected) && Expected.NumMembers() == 4);
        TEST_EXPECT(Info.InstancePrototypes.Size() == 4 && Info.NumPrototypes == 2);
        for (int32 Member = 0; Member < Expected.NumMembers(); ++Member)
        {
            const int32* Prototype = Info.InstancePrototypes.Find(Expected.GetMemberName(Member));
            TEST_EXPECT(Prototype && *Prototype == Expected.GetMemberValue(Member).GetInt64Or(-1));
        }
    }

    TEST_SECTION(TEXT("Properties a prim's schemas define take the definition's value type and variability and aren't custom, as Flatten writes them"));
    {
        TArray<FString> SchemaWarnings;
        TEST_EXPECT(MatchesComposition(TEXT("schemas"), SchemaWarnings) && SchemaWarnings.IsEmpty());
    }

    TEST_SECTION(TEXT("Refusals, by line"));
    {
        FUSDLayer Layer;
        FString   Error;
        TEST_EXPECT(!ReadString("#sdf 1.4.32\n", Layer, Error) && Error.Contains(TEXT("#usda")));
        TEST_EXPECT(!ReadString("#usda 1.0\ndef \"A\" {\n", Layer, Error) && Error.Contains(TEXT("isn't closed")));
        TEST_EXPECT(!ReadString("#usda 1.0\ndef \"A\" {\n    float x = (1, 2)\n}\n", Layer, Error) && Error.Contains(TEXT("line 3")));
        TEST_EXPECT(!ReadString("#usda 1.0\ndef \"A\" {\n    prepend rel r = None\n}\n", Layer, Error) && Error.Contains(TEXT("explicit")));
        TEST_EXPECT(!ReadString("#usda 1.0\ndef \"A\" (\n    customData = {blob x = 1}\n) {\n}\n", Layer, Error) && Error.Contains(TEXT("type name")));
        TEST_EXPECT(!ReadString("#usda 1.0\ndef \"A\" {\n}\nover \"A\" {\n}\n", Layer, Error) && Error.Contains(TEXT("declared twice")));
        TEST_EXPECT(!ReadString("#usda 1.0\ndef \"A\" {\n    string s = \"open\n\"\n}\n", Layer, Error) && Error.Contains(TEXT("string")));
    }

    TEST_SECTION(TEXT("Lookups and values"));
    {
        FUSDLayer Layer;
        FString   Error;
        TEST_EXPECT(ReadString("#usda 1.0\ndef Xform \"A\" { double3 t = (1, 2, 3); quatf q = (0.5, 1, 2, 3) }\n", Layer, Error));
        const FUSDSpec*  Spec    = USD::FindSpec(Layer, FString(TEXT("/A.t")));
        const FUSDValue* Default = Spec ? USD::FindField(*Spec, TEXT("default")) : nullptr;
        TEST_EXPECT(Default && Default->Type == EUSDValueType::Vec3d && USD::GetNumElements(*Default) == 1 && USD::GetComponent(*Default, 2) == 3.0);

        const FUSDSpec*  Quaternion = USD::FindSpec(Layer, FString(TEXT("/A.q")));
        const FUSDValue* Rotation   = Quaternion ? USD::FindField(*Quaternion, TEXT("default")) : nullptr;
        TEST_EXPECT(Rotation && USD::GetComponent(*Rotation, 0) == 1.0 && USD::GetComponent(*Rotation, 3) == 0.5);
        TEST_EXPECT(USD::FindSpec(Layer, FString(TEXT("/B"))) == nullptr);

        // A copied value shares its bytes until one of the two changes them
        FUSDValue Copy = *Default;
        TEST_EXPECT(Copy.Data.Size() == Default->Data.Size() && static_cast<const FUSDBytes&>(Copy.Data).Data() == Default->Data.Data());
        Copy.Data[0] ^= 1;
        TEST_EXPECT(static_cast<const FUSDBytes&>(Copy.Data).Data() != Default->Data.Data() && USD::GetComponent(*Default, 2) == 3.0);

        // Decimals read exactly, whether short enough for the fast path or not
        TEST_EXPECT(ReadString("#usda 1.0\ndef \"N\" {\n    double[] d = [0.1, 1e-7, -0.0, 123456789012345678901234567890, 9007199254740993, 2.2250738585072014e-308]\n}\n", Layer, Error));
        const FUSDSpec*  Numbers = USD::FindSpec(Layer, FString(TEXT("/N.d")));
        const FUSDValue* Values  = Numbers ? USD::FindField(*Numbers, TEXT("default")) : nullptr;
        TEST_EXPECT(Values && USD::GetNumElements(*Values) == 6);
        if (Values && USD::GetNumElements(*Values) == 6)
        {
            TEST_EXPECT(USD::GetComponent(*Values, 0) == 0.1 && USD::GetComponent(*Values, 1) == 1e-7 && std::signbit(USD::GetComponent(*Values, 2)));
            TEST_EXPECT(USD::GetComponent(*Values, 3) == 123456789012345678901234567890.0 && USD::GetComponent(*Values, 4) == 9007199254740993.0);
            TEST_EXPECT(USD::GetComponent(*Values, 5) == 2.2250738585072014e-308);
        }
    }

    TEST_SECTION(TEXT("A .mtlx file read as a layer as usdMtlx's file format reads one: materials, node graphs, custom nodes, variants and looks"));
    {
        // The standard libraries the engine ships, as the import passes them to composition
        FMaterialXDocument Library;
        TArray<FString> LibraryFiles;
        File::IterateDirectoryTree(Paths::GetEngineDir() + TEXT("/Assets/MaterialX/libraries"), [&LibraryFiles](const FString& Path, bool bIsDirectory)
        {
            if (!bIsDirectory && Path.EndsWith(TEXT(".mtlx")))
            {
                LibraryFiles.Add(Path);
            }

            return true;
        });

        LibraryFiles.Sort();
        FString Error;
        for (const FString& Path : LibraryFiles)
        {
            FMaterialXDocument File;
            TEST_EXPECT(FMaterialXDocument::ReadFile(Path, TArray<FString>(), File, Error) && Library.ImportLibrary(File, Error));
        }

        const auto MatchesMaterialX = [&Library](const CHAR_T* Name, int32 NumSpecs, TArray<FString>& OutWarnings)
        {
            const FString      Source = GetFixturePath(Name);
            FMaterialXDocument Document;
            FString            Difference;
            if (!FMaterialXDocument::ReadFile(Source, TArray<FString>(), Document, Difference))
            {
                LOG_ERROR("%s: %s", Name, *Difference);
                return false;
            }

            Document.FlattenFilenames();
            FUSDLayer Layer;
            USD::ReadMaterialX(Document, &Library, Layer, OutWarnings);

            // The dump holds the fixture's path, which a local custom node's source asset is, as {FIXTURE}; it's the path read, in Windows' form
            FString Escaped;
            for (int32 Index = 0; Index < Source.Length(); ++Index)
            {
                if (Source[Index] == '/' || Source[Index] == '\\')
                {
                    Escaped += TEXT("\\\\");
                }
                else
                {
                    Escaped += Source[Index];
                }
            }

            FJsonValue Expected;
            if (!ReadDump(Source + TEXT(".json"), FString(TEXT("{FIXTURE}")), Escaped, Expected) || !MatchesCanonical(Expected, MakeCanonicalLayer(Layer), FString(Name), Difference) || Layer.Specs.Size() != NumSpecs)
            {
                LOG_ERROR("%s, %d specs: %s", Name, Layer.Specs.Size(), *Difference);
                return false;
            }

            return true;
        };

        TArray<FString> Warnings;
        TEST_EXPECT(MatchesMaterialX(TEXT("materialx_layer.mtlx"), 449, Warnings));

        // Value curves that don't fit their ranges, numbers no float holds, collections in circles, untyped inputs and a collection there isn't
        TArray<FString> OddWarnings;
        TEST_EXPECT(MatchesMaterialX(TEXT("materialx_odd.mtlx"), 533, OddWarnings));
        for (const CHAR_T* Warning : { TEXT("Failed to parse valuecurve ',' on 'curves/amount'"), TEXT("valuerange '1,3' doesn't fit valuecurve on 'wrong/amount'"), TEXT("Found a collection cycle at 'self'"),
                                       TEXT("Unknown collection 'none' in L/five") })
        {
            TEST_EXPECT(HasWarning(OddWarnings, Warning));
        }
    }

    TEST_END();
}

// Little-endian bytes of a value, as a zip archive holds them
static void AppendLittleEndian(TArray64<uint8>& OutBytes, uint64 Value, int32 Size)
{
    for (int32 Byte = 0; Byte < Size; ++Byte)
    {
        OutBytes.Add(static_cast<uint8>(Value >> (Byte * 8)));
    }
}

struct FPackageOptions
{
    bool   bZip64       = false;
    uint16 ExtraLength  = 0;
    uint64 Zip64End     = 0;
    int32  CommentBytes = 0;
};

// A package of one text layer, root.usda. With bZip64 its directory's end and its layer's sizes and offset are zip64's, the layer's field said
// to be ExtraLength bytes and the directory's end to be at Zip64End unless they're 0
static TArray64<uint8> MakePackage(const char* Layer, const FPackageOptions& Options)
{
    static constexpr char NAME[] = "root.usda";
    const uint64 NameBytes  = sizeof(NAME) - 1;
    const uint64 LayerBytes = std::strlen(Layer);

    TArray64<uint8> Bytes;
    AppendLittleEndian(Bytes, 0x04034B50, 4);
    AppendLittleEndian(Bytes, 0, 14);
    AppendLittleEndian(Bytes, LayerBytes, 4);
    AppendLittleEndian(Bytes, LayerBytes, 4);
    AppendLittleEndian(Bytes, NameBytes, 2);
    AppendLittleEndian(Bytes, 0, 2);
    Bytes.Append(reinterpret_cast<const uint8*>(NAME), static_cast<int64>(NameBytes));
    Bytes.Append(reinterpret_cast<const uint8*>(Layer), static_cast<int64>(LayerBytes));

    const uint64 Directory = static_cast<uint64>(Bytes.Size());
    AppendLittleEndian(Bytes, 0x02014B50, 4);
    AppendLittleEndian(Bytes, 0, 16);
    AppendLittleEndian(Bytes, Options.bZip64 ? 0xFFFFFFFF : LayerBytes, 4);
    AppendLittleEndian(Bytes, Options.bZip64 ? 0xFFFFFFFF : LayerBytes, 4);
    AppendLittleEndian(Bytes, NameBytes, 2);
    AppendLittleEndian(Bytes, Options.bZip64 ? 28 : 0, 2);
    AppendLittleEndian(Bytes, 0, 10);
    AppendLittleEndian(Bytes, Options.bZip64 ? 0xFFFFFFFF : 0, 4);
    Bytes.Append(reinterpret_cast<const uint8*>(NAME), static_cast<int64>(NameBytes));
    if (Options.bZip64)
    {
        AppendLittleEndian(Bytes, 1, 2);
        AppendLittleEndian(Bytes, Options.ExtraLength > 0 ? Options.ExtraLength : 24, 2);
        AppendLittleEndian(Bytes, LayerBytes, 8);
        AppendLittleEndian(Bytes, LayerBytes, 8);
        AppendLittleEndian(Bytes, 0, 8);
    }

    const uint64 DirectoryEnd = static_cast<uint64>(Bytes.Size());
    if (Options.bZip64)
    {
        AppendLittleEndian(Bytes, 0x06064B50, 4);
        AppendLittleEndian(Bytes, 44, 8);
        AppendLittleEndian(Bytes, 0, 12);
        AppendLittleEndian(Bytes, 1, 8);
        AppendLittleEndian(Bytes, 1, 8);
        AppendLittleEndian(Bytes, DirectoryEnd - Directory, 8);
        AppendLittleEndian(Bytes, Directory, 8);
        AppendLittleEndian(Bytes, 0x07064B50, 4);
        AppendLittleEndian(Bytes, 0, 4);
        AppendLittleEndian(Bytes, Options.Zip64End > 0 ? Options.Zip64End : DirectoryEnd, 8);
        AppendLittleEndian(Bytes, 1, 4);
    }

    AppendLittleEndian(Bytes, 0x06054B50, 4);
    AppendLittleEndian(Bytes, 0, 4);
    AppendLittleEndian(Bytes, Options.bZip64 ? 0xFFFF : 1, 2);
    AppendLittleEndian(Bytes, Options.bZip64 ? 0xFFFF : 1, 2);
    AppendLittleEndian(Bytes, Options.bZip64 ? 0xFFFFFFFF : DirectoryEnd - Directory, 4);
    AppendLittleEndian(Bytes, Options.bZip64 ? 0xFFFFFFFF : Directory, 4);
    AppendLittleEndian(Bytes, static_cast<uint64>(Options.CommentBytes), 2);
    for (int32 Index = 0; Index < Options.CommentBytes; ++Index)
    {
        Bytes.Add('c');
    }

    return Bytes;
}

// Prims nested Depth deep, each named N, Inner in the deepest
static FString MakeNestedPrims(int32 Depth, const CHAR_T* Inner)
{
    FString Text = TEXT("#usda 1.0\n");
    for (int32 Index = 0; Index < Depth; ++Index)
    {
        Text += TEXT("def \"N\"\n{\n");
    }

    Text += Inner;
    for (int32 Index = 0; Index < Depth; ++Index)
    {
        Text += TEXT("}\n");
    }

    return Text;
}

bool USDLimits_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("USDLimitsTests.Scratch"));
    File::DeleteDirectoryTree(Root);
    File::CreateDirectoryTree(Root);
    const auto WriteBytes = [&Root](const CHAR_T* Name, const uint8* Data, int64 Size)
    {
        TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Root + TEXT("/") + Name);
        return Handle && Handle->Write(Data, static_cast<uint32>(Size)) == Size;
    };

    const auto WriteText = [&WriteBytes](const CHAR_T* Name, const FString& Text)
    {
        const auto Narrow = StringCast<char>(Text.Data(), Text.Length());
        return WriteBytes(Name, reinterpret_cast<const uint8*>(Narrow.Get()), Narrow.Length());
    };

    TEST_SECTION(TEXT("Clip sets whose numbers aren't finite, name no clip or repeat a time are left out with why, and so are templates that would never end"));
    {
        TEST_EXPECT(WriteText(TEXT("clip.usda"), TEXT("#usda 1.0\ndef \"M\"\n{\n    double x.timeSamples = { 0: 5 }\n}\n")));
        TEST_EXPECT(WriteText(TEXT("clip.1.usda"), TEXT("#usda 1.0\ndef \"M\"\n{\n    double x.timeSamples = { 0: 5 }\n}\n")));
        const auto ComposesClips = [&](const CHAR_T* Info, const CHAR_T* Warning)
        {
            const FString Text = FString(TEXT("#usda 1.0\ndef \"P\" (\n    clips = {\n        dictionary default = {\n            string primPath = \"/M\"\n            ")) + Info + TEXT("\n        }\n    }\n)\n{\n    double x\n}\n");
            FUSDLayer       Stage;
            FString         Error;
            TArray<FString> Warnings;
            if (!WriteText(TEXT("clips.usda"), Text) || !USD::Compose(Root + TEXT("/clips.usda"), Stage, Warnings, Error))
            {
                LOG_ERROR("%s: %s", Info, *Error);
                return false;
            }

            const bool bSampled = FindValue(Stage, TEXT("/P.x"), TEXT("timeSamples")) != nullptr;
            return Warning ? !bSampled && Warnings.Size() == 1 && Warnings[0].Contains(TEXT("clip set 'default'")) && Warnings[0].Contains(Warning) : bSampled && Warnings.IsEmpty();
        };

        TEST_EXPECT(ComposesClips(TEXT("asset[] assetPaths = [@./clip.usda@]\n double2[] active = [(0, 0)]"), nullptr));
        TEST_EXPECT(ComposesClips(TEXT("asset[] assetPaths = [@./clip.usda@]\n double2[] active = [(0, nan)]"), TEXT("isn't a time or a clip")));
        TEST_EXPECT(ComposesClips(TEXT("asset[] assetPaths = [@./clip.usda@]\n double2[] active = [(nan, 0)]"), TEXT("isn't a time or a clip")));
        TEST_EXPECT(ComposesClips(TEXT("asset[] assetPaths = [@./clip.usda@]\n double2[] active = [(0, 0)]\n double2[] times = [(0, 0), (inf, 1)]"), TEXT("inf isn't a time or a clip")));
        TEST_EXPECT(ComposesClips(TEXT("asset[] assetPaths = [@./clip.usda@]\n double2[] active = [(0, 1)]"), TEXT("it makes clip 1 active")));
        TEST_EXPECT(ComposesClips(TEXT("asset[] assetPaths = [@./clip.usda@]\n double2[] active = [(0, -1)]"), TEXT("it makes clip -1 active")));
        TEST_EXPECT(ComposesClips(TEXT("asset[] assetPaths = [@./clip.usda@]\n double2[] active = [(5, 0), (2, 0), (5, 0)]"), TEXT("two clips are active at 5")));
        TEST_EXPECT(ComposesClips(TEXT("asset[] assetPaths = [@./clip.usda@]\n double2[] active = [(0, 0)]\n double2[] times = [(3, 0), (1, 0), (3, 1), (3, 2)]"), TEXT("stage time 3 more than twice")));
        TEST_EXPECT(ComposesClips(TEXT("asset[] assetPaths = [@./clip.usda@]\n double2[] active = [(0, 0)]\n double2[] times = [(3, 0), (1, 0), (3, 1)]"), nullptr));

        static const CHAR_T* const Template = TEXT("string templateAssetPath = \"./clip.#.usda\"\n ");
        TEST_EXPECT(ComposesClips(*(FString(Template) + TEXT("double templateStartTime = 1\n double templateEndTime = 1\n double templateStride = 1")), nullptr));
        for (const CHAR_T* Times : { TEXT("double templateStartTime = 1\n double templateEndTime = 1\n double templateStride = 1e-30"), TEXT("double templateStartTime = 1\n double templateEndTime = inf\n double templateStride = 1"),
                                     TEXT("double templateStartTime = nan\n double templateEndTime = 1\n double templateStride = 1"), TEXT("double templateStartTime = 1\n double templateEndTime = 1\n double templateStride = nan"),
                                     TEXT("double templateStartTime = 1\n double templateEndTime = 1000000\n double templateStride = 1"), TEXT("double templateStartTime = 1e10\n double templateEndTime = 1e10\n double templateStride = 1") })
        {
            TEST_EXPECT(ComposesClips(*(FString(Template) + Times), TEXT("has a template it can't expand")));
        }
    }

    TEST_SECTION(TEXT("What OpenUSD reads but means nothing is refused or left out: times that aren't numbers, a name of two kinds, and targets nested without end"));
    {
        const auto Refuses = [](const FString& Body, const CHAR_T* Expected)
        {
            FUSDLayer Layer;
            FString   Error;
            const FString Text = TEXT("#usda 1.0\ndef \"A\"\n{\n    ") + Body + TEXT("\n}\n");
            const auto    Narrow = StringCast<char>(Text.Data(), Text.Length());
            const bool    bRead  = USD::ReadUSDA(reinterpret_cast<const uint8*>(Narrow.Get()), Narrow.Length(), Layer, Error);
            return !bRead && Error.Contains(Expected);
        };

        TEST_EXPECT(Refuses(TEXT("double x.timeSamples = {nan: 1}"), TEXT("a sample's time isn't a number")));
        TEST_EXPECT(Refuses(TEXT("double x.spline = {nan: 1}"), TEXT("a knot's time isn't a number")));
        TEST_EXPECT(Refuses(TEXT("rel x\n    int x"), TEXT("'x' is already a relationship")));
        TEST_EXPECT(Refuses(TEXT("int x\n    rel x"), TEXT("'x' is already an attribute")));

        const auto MakeTarget = [](int32 Depth)
        {
            FString Target = TEXT("rel r = <");
            for (int32 Index = 0; Index < Depth; ++Index)
            {
                Target += TEXT("/B.r[");
            }

            Target += TEXT("/B.x");
            for (int32 Index = 0; Index < Depth; ++Index)
            {
                Target += TEXT("].x");
            }

            return Target + TEXT(">");
        };

        TEST_EXPECT(!Refuses(MakeTarget(16), TEXT("")) && Refuses(MakeTarget(17), TEXT("isn't a path that can be here")) && Refuses(MakeTarget(5000), TEXT("isn't a path that can be here")));
    }

    TEST_SECTION(TEXT("Expressions that nest too deeply, take too long or grow too large are refused instead of evaluated"));
    {
        // Each variable is the next twice over: the last is nothing, a text or a list
        const auto EvaluatesDoubled = [](int32 NumVariables, const std::string& Last, FString& OutError)
        {
            std::string Text = "#usda 1.0\n( expressionVariables = {\n";
            for (int32 Index = 0; Index < NumVariables; ++Index)
            {
                Text += "string V" + std::to_string(Index) + " = \"`'${V" + std::to_string(Index + 1) + "}${V" + std::to_string(Index + 1) + "}'`\"\n";
            }

            Text += "string V" + std::to_string(NumVariables) + " = \"" + Last + "\"\n} )\n";
            FUSDLayer Layer;
            FString   Result;
            const FUSDValue* Variables = ReadString(Text.c_str(), Layer, OutError) ? FindValue(Layer, TEXT("/"), TEXT("expressionVariables")) : nullptr;
            return Variables && USDVariableExpression::Evaluate(FString(TEXT("`'${V0}'`")), *Variables, Result, OutError) && Result.Length() == static_cast<int32>(Last.size()) << NumVariables;
        };

        FString Error;
        TEST_EXPECT(EvaluatesDoubled(10, "abcd", Error));
        TEST_EXPECT(!EvaluatesDoubled(30, "", Error) && Error.Contains(TEXT("takes too long")));
        TEST_EXPECT(!EvaluatesDoubled(12, std::string(10000, 'x'), Error) && Error.Contains(TEXT("too much text")));

        const auto EvaluatesNested = [](int32 Depth)
        {
            FString Expression = TEXT("`");
            for (int32 Index = 0; Index < Depth; ++Index)
            {
                Expression += TEXT("if(True, ");
            }

            Expression += TEXT("'a'");
            for (int32 Index = 0; Index < Depth; ++Index)
            {
                Expression += TEXT(")");
            }

            FString Result;
            FString Reason;
            return USDVariableExpression::Evaluate(Expression + TEXT("`"), FUSDValue(), Result, Reason) && Result == TEXT("a");
        };

        TEST_EXPECT(EvaluatesNested(60) && !EvaluatesNested(70) && !EvaluatesNested(20000));
    }

    TEST_SECTION(TEXT("Layers with a rate of 0, a defaultPrim that isn't a prim, a list with an item twice and a package that isn't one compose with what's right in them"));
    {
        FUSDLayer       Stage;
        FString         Error;
        TArray<FString> Warnings;
        TEST_EXPECT(WriteText(TEXT("still.usda"), TEXT("#usda 1.0\n( timeCodesPerSecond = 0 )\ndef \"A\"\n{\n    double x.timeSamples = { 5: 1 }\n}\n")));
        TEST_EXPECT(WriteText(TEXT("rate.usda"), TEXT("#usda 1.0\n( subLayers = [@./still.usda@] )\n")) && USD::Compose(Root + TEXT("/rate.usda"), Stage, Warnings, Error) && Warnings.IsEmpty());
        const FUSDValue* Samples = FindValue(Stage, TEXT("/A.x"), TEXT("timeSamples"));
        static constexpr double AUTHORED = 5.0;
        TEST_EXPECT(Samples && Samples->Data.Size() == sizeof(double) && Memory::Memcmp(Samples->Data.Data(), &AUTHORED, sizeof(double)) == 0);

        TEST_EXPECT(WriteText(TEXT("property.usda"), TEXT("#usda 1.0\n( defaultPrim = \"A.x\" )\ndef \"A\"\n{\n    double x = 1\n}\n")));
        TEST_EXPECT(WriteText(TEXT("refers.usda"), TEXT("#usda 1.0\ndef \"P\" ( references = @./property.usda@ )\n{\n}\n")) && USD::Compose(Root + TEXT("/refers.usda"), Stage, Warnings, Error));
        TEST_EXPECT(Warnings.Size() == 1 && HasWarning(Warnings, TEXT("defaultPrim /A.x, which isn't a prim")));

        FString Targets;
        for (int32 Index = 0; Index < 100; ++Index)
        {
            Targets += FString::Printf(TEXT("</T%d>, "), Index);
        }

        Warnings.Clear();
        TEST_EXPECT(WriteText(TEXT("twice.usda"), TEXT("#usda 1.0\ndef \"P\"\n{\n    rel r = [") + Targets + TEXT("</T7>, </T99>]\n}\n")) && USD::Compose(Root + TEXT("/twice.usda"), Stage, Warnings, Error));
        const FUSDValue* Composed = FindValue(Stage, TEXT("/P.r"), TEXT("targetPaths"));
        TEST_EXPECT(Composed && Composed->Children && (*Composed->Children)[0].Strings.Size() == 100);

        TEST_EXPECT(WriteText(TEXT("broken.usdz"), TEXT("not a package")));
        TEST_EXPECT(WriteText(TEXT("uses.usda"), TEXT("#usda 1.0\ndef \"P\" ( references = @./broken.usdz@ )\n{\n}\ndef \"Q\" ( references = @./broken.usdz[a.usda]@ )\n{\n}\n")));
        TEST_EXPECT(USD::Compose(Root + TEXT("/uses.usda"), Stage, Warnings, Error) && HasWarning(Warnings, TEXT("broken.usdz can't be read as a USDZ package")));

        // Why a package can't be read is said each time it's asked for
        FUSDZPackageCache   Cache;
        const FUSDZPackage* Package = nullptr;
        FString             Found;
        for (int32 Index = 0; Index < 2; ++Index)
        {
            TEST_EXPECT(!Cache.Find(Root + TEXT("/broken.usdz[a.usda]"), Package, Found, Error) && !Package && Error.Contains(TEXT("can't be read as a USDZ package")));
        }
    }

    TEST_SECTION(TEXT("Stages 256 prims deep compose, and deeper ones, which layers make by naming the next in their deepest prim, are refused"));
    {
        FUSDLayer       Stage;
        FString         Error;
        TArray<FString> Warnings;
        TEST_EXPECT(WriteText(TEXT("deep.usda"), MakeNestedPrims(256, TEXT("double x = 1\n"))) && USD::Compose(Root + TEXT("/deep.usda"), Stage, Warnings, Error) && Stage.Specs.Size() == 258);

        TEST_EXPECT(WriteText(TEXT("half.usda"), MakeNestedPrims(128, TEXT("def \"M\" ( references = @./rest.usda@</N> )\n{\n}\n"))));
        TEST_EXPECT(WriteText(TEXT("rest.usda"), MakeNestedPrims(128, TEXT("double x = 1\n"))) && USD::Compose(Root + TEXT("/half.usda"), Stage, Warnings, Error) && Stage.Specs.Size() == 258);
        TEST_EXPECT(WriteText(TEXT("rest.usda"), MakeNestedPrims(200, TEXT("double x = 1\n"))) && !USD::Compose(Root + TEXT("/half.usda"), Stage, Warnings, Error) &&
                    Error.Contains(TEXT("more than 256 deep")));
        TEST_EXPECT(Warnings.IsEmpty());
    }

    TEST_SECTION(TEXT("Prims with 50,000 children and samples in two layers compose without searching for each among the rest"));
    {
        static constexpr int32 NUM_NAMES = 50000;
        FString Strong = TEXT("#usda 1.0\n( subLayers = [@./many_weak.usda@] )\n");
        FString Weak   = TEXT("#usda 1.0\n");
        FString Moving = TEXT("def \"Moving\"\n{\n    double x.timeSamples = {\n");
        for (int32 Index = 0; Index < NUM_NAMES; ++Index)
        {
            Strong += FString::Printf(TEXT("over \"P%d\" { }\n"), Index);
            Weak   += FString::Printf(TEXT("def \"P%d\" { }\n"), NUM_NAMES - 1 - Index);
            Moving += FString::Printf(TEXT("%d: %d,\n"), NUM_NAMES - 1 - Index, Index);
        }

        Moving += TEXT("    }\n}\n");
        FUSDLayer       Stage;
        FString         Error;
        TArray<FString> Warnings;
        TEST_EXPECT(WriteText(TEXT("many.usda"), Strong) && WriteText(TEXT("many_weak.usda"), Weak + Moving) && USD::Compose(Root + TEXT("/many.usda"), Stage, Warnings, Error) && Warnings.IsEmpty());

        // The weaker layer's order, which the stronger one's names are already in
        const FUSDValue* Children = FindValue(Stage, TEXT("/"), TEXT("primChildren"));
        TEST_EXPECT(Children && Children->Strings.Size() == NUM_NAMES + 1 && Children->Strings[0] == FString::Printf(TEXT("P%d"), NUM_NAMES - 1) && Children->Strings.Last() == TEXT("Moving"));
        const FUSDValue* Samples = FindValue(Stage, TEXT("/Moving.x"), TEXT("timeSamples"));
        TEST_EXPECT(Samples && Samples->Children && Samples->Children->Size() == NUM_NAMES);
    }

    TEST_SECTION(TEXT("Packages with comments, zip64 directories and paths of their own with brackets are read, and what a directory says outside them isn't"));
    {
        static constexpr char LAYER[] = "#usda 1.0\n( defaultPrim = \"A\" )\ndef \"A\"\n{\n    double x = 1\n}\n";
        const auto Opens = [&](const FPackageOptions& Options, FString& OutError)
        {
            FUSDZPackage  Package;
            TArray<uint8> Bytes;
            return Package.Open(MakePackage(LAYER, Options), OutError) && Package.GetEntries().Size() == 1 && Package.GetEntries()[0].Size == sizeof(LAYER) - 1 &&
                   Package.Read(Package.GetEntries()[0], Bytes) && Memory::Memcmp(Bytes.Data(), LAYER, sizeof(LAYER) - 1) == 0;
        };

        FString         Error;
        FPackageOptions Options;
        TEST_EXPECT(Opens(Options, Error));
        Options.CommentBytes = 65535;
        TEST_EXPECT(Opens(Options, Error));
        Options.bZip64 = true;
        TEST_EXPECT(Opens(Options, Error));

        // The layer's field said to be longer than there is, and the directory's end so near 2^64 that its size wraps, or past the file
        Options.ExtraLength = 0xFFFF;
        TEST_EXPECT(Opens(Options, Error));
        Options.ExtraLength = 16;
        TEST_EXPECT(!Opens(Options, Error) && Error.Contains(TEXT("no local header")));
        Options.ExtraLength = 0;
        for (const uint64 Zip64End : { 0 - 56ull, 0 - 1ull, 1ull << 40 })
        {
            Options.Zip64End = Zip64End;
            TEST_EXPECT(!Opens(Options, Error) && Error.Contains(TEXT("outside the file")));
        }

        // An encrypted file, a local header nearly 2^64 or 2^32 in, a directory past the end, and one of more files than it has
        const TArray64<uint8> Plain       = MakePackage(LAYER, FPackageOptions());
        const int64           End         = Plain.Size() - 22;
        const int64           Directory   = End - 46 - 9;
        const auto            RefusesWith = [&Plain](int64 Offset, std::initializer_list<uint8> Values, const CHAR_T* Text)
        {
            TArray64<uint8> Changed = Plain;
            for (const uint8 Value : Values)
            {
                Changed[Offset++] = Value;
            }

            FUSDZPackage Package;
            FString      Reason;
            return !Package.Open(::Move(Changed), Reason) && Reason.Contains(Text);
        };

        TEST_EXPECT(RefusesWith(Directory + 8, { 1 }, TEXT("'root.usda' in it is encrypted")));
        TEST_EXPECT(RefusesWith(Directory + 10, { 8 }, TEXT("'root.usda' in it is compressed")));
        TEST_EXPECT(RefusesWith(Directory + 42, { 0xF0, 0xFF, 0xFF, 0xFF }, TEXT("'root.usda' in it has no local header")));
        TEST_EXPECT(RefusesWith(Directory + 20, { 0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0x7F }, TEXT("'root.usda' in it lies outside the file")));
        TEST_EXPECT(RefusesWith(End + 16, { 0xFF, 0xFF, 0xFF, 0x7F }, TEXT("its zip directory lies outside the file")));
        TEST_EXPECT(RefusesWith(End + 10, { 2 }, TEXT("its zip directory is damaged")));

        // A second file whose entry would be past the end, after the first's comment
        TArray64<uint8> Commented = Plain;
        Commented[Directory + 32] = 0xFF;
        Commented[Directory + 33] = 0xFF;
        Commented[End + 10]       = 2;
        FUSDZPackage Past;
        TEST_EXPECT(!Past.Open(::Move(Commented), Error) && Error.Contains(TEXT("its zip directory is damaged")));

        // Brackets in the folders a package is in and in the names of its files
        const auto Splits = [](const CHAR_T* Path, const CHAR_T* Package, const CHAR_T* Inner)
        {
            FString OutPackage;
            FString OutInner;
            return USD::SplitPackagePath(FString(Path), OutPackage, OutInner) && OutPackage == Package && OutInner == Inner;
        };

        TEST_EXPECT(Splits(TEXT("C:/Cars [old]/Car.usdz"), TEXT("C:/Cars [old]/Car.usdz"), TEXT("")));
        TEST_EXPECT(Splits(TEXT("C:/Cars [old]/Car.usdz[Paint.png]"), TEXT("C:/Cars [old]/Car.usdz"), TEXT("Paint.png")));
        TEST_EXPECT(Splits(TEXT("C:/Cars.usdz[Car.usdz[Paint [red].png]]"), TEXT("C:/Cars.usdz"), TEXT("Car.usdz[Paint [red].png]")));
        FString Package;
        FString Inner;
        TEST_EXPECT(!USD::SplitPackagePath(FString(TEXT("C:/Cars [old]/Car.usda")), Package, Inner) && !USD::SplitPackagePath(FString(TEXT("C:/Cars.usdz [old]")), Package, Inner) &&
                    !USD::SplitPackagePath(FString(TEXT("]")), Package, Inner) && !USD::SplitPackagePath(FString(), Package, Inner));

        FUSDLayer       Stage;
        TArray<FString> Warnings;
        File::CreateDirectoryTree(Root + TEXT("/Cars [old]"));
        TEST_EXPECT(WriteBytes(TEXT("Cars [old]/Car.usdz"), Plain.Data(), Plain.Size()) && WriteText(TEXT("cars.usda"), TEXT("#usda 1.0\ndef \"P\" ( references = [@./Cars [old]/Car.usdz@, @./Cars [old]/Car.usdz[root.usda]@] )\n{\n}\n")));
        TEST_EXPECT(USD::Compose(Root + TEXT("/Cars [old]/Car.usdz"), Stage, Warnings, Error) && FindValue(Stage, TEXT("/A.x"), TEXT("default")));
        TEST_EXPECT(USD::Compose(Root + TEXT("/cars.usda"), Stage, Warnings, Error) && FindValue(Stage, TEXT("/P.x"), TEXT("default")) && Warnings.IsEmpty());
    }

    TEST_SECTION(TEXT("MaterialX documents that name themselves, have names USD can't or nest without end are read for what they mean, with a warning for the rest"));
    {
        const auto ReadLayer = [](const FString& Body, FUSDLayer& OutLayer, TArray<FString>& OutWarnings)
        {
            const FString      Text   = TEXT("<materialx version=\"1.39\">") + Body + TEXT("</materialx>");
            const auto         Narrow = StringCast<char>(Text.Data(), Text.Length());
            FMaterialXDocument Document;
            FString            Error;
            OutLayer = FUSDLayer();
            OutWarnings.Clear();
            if (!FMaterialXDocument::Read(reinterpret_cast<const uint8*>(Narrow.Get()), static_cast<uint64>(Narrow.Length()), TArray<FString>(), Document, Error))
            {
                LOG_ERROR("%s", *Error);
                return false;
            }

            Document.FlattenFilenames();
            USD::ReadMaterialX(Document, nullptr, OutLayer, OutWarnings);
            return true;
        };

        // A material node whose graph holds itself, 40 levels of definitions that each use the next twice, and a chain of 70
        FUSDLayer       Layer;
        TArray<FString> Warnings;
        TEST_EXPECT(ReadLayer(FString(TEXT("<nodedef name=\"ND_m\" node=\"mymat\"><output name=\"out\" type=\"material\"/></nodedef><nodegraph name=\"NG\" nodedef=\"ND_m\">"
            "<mymat name=\"x\" type=\"material\"/><output name=\"out\" type=\"material\" nodename=\"x\"/></nodegraph><mymat name=\"M\" type=\"material\"/>")), Layer, Warnings));
        TEST_EXPECT(USD::FindSpec(Layer, TEXT("/MaterialX/Materials/M")) && !HasWarning(Warnings, TEXT("nested deeper than")));
        const auto MakeNested = [](int32 NumLevels, bool bTwice)
        {
            FString Body = TEXT("<m0 name=\"M\" type=\"material\"/>");
            for (int32 Level = 0; Level < NumLevels; ++Level)
            {
                Body += FString::Printf(TEXT("<nodedef name=\"ND%d\" node=\"m%d\"><output name=\"out\" type=\"material\"/></nodedef><nodegraph name=\"NG%d\" nodedef=\"ND%d\">"), Level, Level, Level, Level);
                Body += FString::Printf(TEXT("<m%d name=\"a\" type=\"material\"/>"), Level + 1);
                Body += bTwice ? FString::Printf(TEXT("<m%d name=\"b\" type=\"material\"/>"), Level + 1) : FString();
                Body += TEXT("<output name=\"out\" type=\"material\" nodename=\"a\"/></nodegraph>");
            }

            return Body;
        };

        TEST_EXPECT(ReadLayer(MakeNested(40, true), Layer, Warnings) && !HasWarning(Warnings, TEXT("nested deeper than")) && USD::FindSpec(Layer, TEXT("/MaterialX/Materials/M")));
        TEST_EXPECT(ReadLayer(MakeNested(70, false), Layer, Warnings) && HasWarning(Warnings, TEXT("nested deeper than 64")) && USD::FindSpec(Layer, TEXT("/MaterialX/Materials/M")));

        // Inputs without a type, one with documentation and one connected, on a shader found by its definition's name
        static const CHAR_T* const SURFACE = TEXT("<nodedef name=\"ND_s\" node=\"surf\"><input name=\"base\" type=\"color3\" value=\"1,1,1\"/><input name=\"amount\" type=\"float\" value=\"1\"/><output name=\"out\" type=\"surfaceshader\"/></nodedef>");
        TEST_EXPECT(ReadLayer(FString(SURFACE) + TEXT("<constant name=\"c\" type=\"color3\"/><surf name=\"s\" type=\"surfaceshader\" nodedef=\"ND_s\"><input name=\"base\" doc=\"d\"/><input name=\"other\" nodename=\"c\"/></surf>"
            "<surfacematerial name=\"M\" type=\"material\"><input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\"/></surfacematerial>"), Layer, Warnings));
        TEST_EXPECT(HasWarning(Warnings, TEXT("'s/base' has no type")) && HasWarning(Warnings, TEXT("'s/other' has no type")));
        TEST_EXPECT(USD::FindSpec(Layer, TEXT("/MaterialX/Materials/M/s")) && !USD::FindSpec(Layer, TEXT("/MaterialX/Materials/M/s.inputs:other")));

        // A shader two materials use is warned of once
        TEST_EXPECT(ReadLayer(FString(SURFACE) + TEXT("<surf name=\"s\" type=\"surfaceshader\" nodedef=\"ND_s\"><input name=\"base\" doc=\"d\"/></surf>"
            "<surfacematerial name=\"M\" type=\"material\"><input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\"/></surfacematerial>"
            "<surfacematerial name=\"N\" type=\"material\"><input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\"/></surfacematerial>"), Layer, Warnings));
        TEST_EXPECT(Warnings.Size() == 1 && HasWarning(Warnings, TEXT("'s/base' has no type")) && USD::FindSpec(Layer, TEXT("/MaterialX/Materials/N/s")));

        // A range that ends at the last integer, and one that starts there
        const auto ReadCurve = [&](const CHAR_T* Curve, const CHAR_T* Range)
        {
            const bool bRead = ReadLayer(FString(SURFACE) + TEXT("<surf name=\"s\" type=\"surfaceshader\"><input name=\"amount\" type=\"float\" value=\"1\" valuecurve=\"") + Curve + TEXT("\" valuerange=\"") + Range +
                TEXT("\"/></surf><surfacematerial name=\"M\" type=\"material\"><input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\"/></surfacematerial>"), Layer, Warnings);
            const FUSDValue* Samples = FindValue(Layer, TEXT("/MaterialX/Materials/M.inputs:amount"), TEXT("timeSamples"));
            return bRead ? Samples ? 1 : 0 : -1;
        };

        TEST_EXPECT(ReadCurve(TEXT("0.5"), TEXT("2147483647,2147483647")) == 1 && Warnings.IsEmpty());
        TEST_EXPECT(ReadCurve(TEXT("0.5"), TEXT("-2147483648,2147483647")) == 0 && HasWarning(Warnings, TEXT("doesn't fit valuecurve")));
        TEST_EXPECT(ReadCurve(TEXT("1,2"), TEXT("2147483647,-2147483648")) == 0 && HasWarning(Warnings, TEXT("doesn't fit valuecurve")));
        TEST_EXPECT(ReadCurve(TEXT(","), TEXT("-2147483648,2147483647")) == 0 && HasWarning(Warnings, TEXT("Failed to parse valuecurve")));
        TEST_EXPECT(ReadCurve(TEXT("1,x,3"), TEXT("1,1")) == 0 && HasWarning(Warnings, TEXT("Failed to parse valuecurve")));

        // Names that aren't prims', one of them 60,000 characters of folders; OpenUSD warns of the first three and leaves them out too
        FString Folders;
        for (int32 Index = 0; Index < 30000; ++Index)
        {
            Folders += TEXT("a/");
        }

        FString Named = FString(SURFACE) + TEXT("<surf name=\"s\" type=\"surfaceshader\"/>");
        for (const FString& Name : { FString(TEXT("a/b")), FString(TEXT("c d")), FString(TEXT("e.f")), Folders, FString(TEXT("g:h")), FString(TEXT("good")) })
        {
            Named += TEXT("<surfacematerial name=\"") + Name + TEXT("\" type=\"material\"><input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\"/></surfacematerial>");
        }

        TEST_EXPECT(ReadLayer(Named, Layer, Warnings) && Warnings.Size() == 4);
        TEST_EXPECT(HasWarning(Warnings, TEXT("'a/b' can't be the name of a prim")) && HasWarning(Warnings, TEXT("'c d' can't be the name of a prim")) && HasWarning(Warnings, TEXT("'e.f' can't be the name of a prim")));
        TEST_EXPECT(USD::FindSpec(Layer, TEXT("/MaterialX/Materials/good")) && USD::FindSpec(Layer, TEXT("/MaterialX/Materials/g__h")));
        TEST_EXPECT(!USD::FindSpec(Layer, TEXT("/MaterialX/Materials/a")) && !USD::FindSpec(Layer, TEXT("/MaterialX/Materials/a/b")) && !USD::FindSpec(Layer, TEXT("/MaterialX/Materials/c d")) &&
                    !USD::FindSpec(Layer, TEXT("/MaterialX/Materials/e.f")));

        // 20,000 collections that each include the next, and a look for them to be read for
        static constexpr int32 NUM_COLLECTIONS = 20000;
        FString Chained;
        for (int32 Index = 0; Index < NUM_COLLECTIONS; ++Index)
        {
            Chained += Index + 1 < NUM_COLLECTIONS ? FString::Printf(TEXT("<collection name=\"c%d\" includecollection=\"c%d\"/>"), Index, Index + 1) : FString::Printf(TEXT("<collection name=\"c%d\" includegeom=\"/a\"/>"), Index);
        }

        TEST_EXPECT(ReadLayer(Chained + TEXT("<look name=\"L\"/>"), Layer, Warnings) && Warnings.IsEmpty());
        TEST_EXPECT(FindValue(Layer, TEXT("/MaterialX/Collections.collection:c0:includes"), TEXT("targetPaths")) && FindValue(Layer, TEXT("/MaterialX/Collections.collection:c19999:includes"), TEXT("targetPaths")));
    }

    TEST_SECTION(TEXT("Path expressions of nested groups parse in one pass, and those nested too deep are refused"));
    {
        const auto Repeat = [](const CHAR_T* Text, int32 Count)
        {
            FString Result;
            for (int32 Index = 0; Index < Count; ++Index)
            {
                Result += Text;
            }

            return Result;
        };

        const auto Parses = [](const FString& Text, FString& OutText)
        {
            FUSDPathExpression Expression;
            FString            Error;
            const bool         bParsed = FUSDPathExpression::Parse(Text, Expression, Error);
            OutText = bParsed ? Expression.GetText() : Error;
            return bParsed;
        };

        // The innermost group is of one path, which is written without its parentheses
        FString Text;
        TEST_EXPECT(Parses(Repeat(TEXT("a ("), 60) + TEXT("a") + Repeat(TEXT(")"), 60), Text) && Text == Repeat(TEXT("a ("), 59) + TEXT("a a") + Repeat(TEXT(")"), 59));
        TEST_EXPECT(Parses(TEXT("a{") + Repeat(TEXT("(b) ("), 60) + TEXT("b") + Repeat(TEXT(")"), 60) + TEXT("}"), Text) && Text == TEXT("a{") + Repeat(TEXT("b ("), 59) + TEXT("b b") + Repeat(TEXT(")"), 59) + TEXT("}"));
        TEST_EXPECT(Parses(Repeat(TEXT("("), 128) + TEXT("a") + Repeat(TEXT(")"), 128), Text) && Text == TEXT("a"));
        TEST_EXPECT(Parses(Repeat(TEXT("(a) "), 300) + TEXT("a"), Text) && Text == Repeat(TEXT("a "), 300) + TEXT("a"));
        TEST_EXPECT(Parses(TEXT("a{") + Repeat(TEXT("(b) "), 300) + TEXT("b}"), Text) && Text == TEXT("a{") + Repeat(TEXT("b "), 300) + TEXT("b}"));
        for (const int32 Depth : { 129, 100000 })
        {
            TEST_EXPECT(!Parses(Repeat(TEXT("("), Depth) + TEXT("a") + Repeat(TEXT(")"), Depth), Text) && Text.Contains(TEXT("groups nested too deep")));
            TEST_EXPECT(!Parses(TEXT("a{") + Repeat(TEXT("("), Depth) + TEXT("b") + Repeat(TEXT(")"), Depth) + TEXT("}"), Text) && Text.Contains(TEXT("groups nested too deep")));
        }
    }

    TEST_SECTION(TEXT("Relationships forward to others' targets as UsdRelationship::GetForwardedTargets gives them, each followed once, and a component past a value's end is 0"));
    {
        FString Text = TEXT("#usda 1.0\ndef \"A\"\n{\n");
        for (int32 Index = 0; Index < 10; ++Index)
        {
            Text += FString::Printf(TEXT("    rel r%d = ["), Index);
            for (int32 Target = 0; Target < 10; ++Target)
            {
                Text += FString::Printf(TEXT("</A.r%d>, "), Target);
            }

            Text += FString::Printf(TEXT("</T%d>%s]\n"), Index, Index > 0 ? TEXT(", </T0>") : TEXT(""));
        }

        Text += TEXT("    rel one = </A.two>\n    rel two = [</A.three>, </A.x>]\n    rel three = [</T1>, </Missing.rel>]\n    rel self = </A.self>\n    rel loop = [</A.back>, </T3>]\n    rel back = [</A.loop>, </T4>]\n");
        for (int32 Index = 0; Index < 5000; ++Index)
        {
            Text += Index < 4999 ? FString::Printf(TEXT("    rel c%d = </A.c%d>\n"), Index, Index + 1) : FString::Printf(TEXT("    rel c%d = </T5>\n"), Index);
        }

        Text += TEXT("    double x = 1\n    float[] y = [1, 2]\n}\n");
        FUSDLayer  Layer;
        FString    Error;
        const auto Narrow = StringCast<char>(Text.Data(), Text.Length());
        TEST_EXPECT(USD::ReadUSDA(reinterpret_cast<const uint8*>(Narrow.Get()), Narrow.Length(), Layer, Error));
        const auto Forwards = [&Layer](const CHAR_T* Path, std::initializer_list<const CHAR_T*> Expected)
        {
            const TArray<FString> Targets = USD::GetForwardedTargets(Layer, FString(Path));
            bool  bMatches = Targets.Size() == static_cast<int32>(Expected.size());
            int32 Index    = 0;
            for (const CHAR_T* Target : Expected)
            {
                bMatches = bMatches && Targets[Index++] == Target;
            }

            return bMatches;
        };

        TEST_EXPECT(Forwards(TEXT("/A.r0"), { TEXT("/T9"), TEXT("/T0"), TEXT("/T8"), TEXT("/T7"), TEXT("/T6"), TEXT("/T5"), TEXT("/T4"), TEXT("/T3"), TEXT("/T2"), TEXT("/T1") }));
        TEST_EXPECT(Forwards(TEXT("/A.one"), { TEXT("/T1"), TEXT("/Missing.rel"), TEXT("/A.x") }));
        TEST_EXPECT(Forwards(TEXT("/A.self"), {}) && Forwards(TEXT("/A.loop"), { TEXT("/T3"), TEXT("/T4") }) && Forwards(TEXT("/A.back"), { TEXT("/T4"), TEXT("/T3") }));
        TEST_EXPECT(Forwards(TEXT("/A.c0"), { TEXT("/T5") }) && Forwards(TEXT("/A.x"), {}) && Forwards(TEXT("/B.r"), {}));

        const FUSDValue* Values = FindValue(Layer, TEXT("/A.y"), TEXT("default"));
        TEST_EXPECT(Values && USD::GetComponent(*Values, 1) == 2.0 && USD::GetComponent(*Values, 2) == 0.0);
        TEST_EXPECT(Values && USD::GetComponent(*Values, 2147483647) == 0.0 && USD::GetComponent(*Values, -1) == 0.0);
        TEST_EXPECT(USD::GetParentPrimPath(TEXT("/A/B")) == TEXT("/A") && USD::GetParentPrimPath(TEXT("/A")) == TEXT("/"));
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
