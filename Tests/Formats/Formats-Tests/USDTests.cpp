#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatMaterialX/MaterialX.h>
#include <FormatUSD/USD.h>
#include <FormatUSD/USDPathExpression.h>

#include "TestCommon/TestMacros.h"

#include <cmath>
#include <cstring>
#include <limits>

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

// A composition fixture composed and flattened, compared with UsdStage::Flatten's layer of it
static bool MatchesComposition(const CHAR_T* Name, const FUSDComposeOptions& Options, TArray<FString>& OutWarnings)
{
    const FString Root = GetFixturePath(TEXT("Compose/")) + Name;
    FUSDLayer Stage;
    FString   Error;
    if (!USD::Compose(Root + TEXT(".usda"), Options, Stage, OutWarnings, Error))
    {
        LOG_ERROR("%s: %s", Name, *Error);
        return false;
    }

    FJsonValue Expected;
    FString    Difference;
    if (!Json::LoadFromFile(Root + TEXT(".flattened.json"), Expected) || !MatchesCanonical(Expected, MakeCanonicalLayer(Stage), FString(Name), Difference))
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

bool USD_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A layer using every construct of the text format's grammar, read as OpenUSD 26.03 reads it"));
    {
        TEST_EXPECT(MatchesDump(TEXT("grammar.usda")));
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
        TEST_EXPECT(!ReadString("#usda 1.0\ndef \"A\" {\n    blob x = 1\n}\n", Layer, Error) && Error.Contains(TEXT("type name")));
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

        const FString Source = GetFixturePath(TEXT("materialx_layer.mtlx"));
        FMaterialXDocument Document;
        TEST_EXPECT(FMaterialXDocument::ReadFile(Source, TArray<FString>(), Document, Error));
        Document.FlattenFilenames();
        FUSDLayer Layer;
        TArray<FString> Warnings;
        TEST_EXPECT(USD::ReadMaterialX(Document, &Library, Layer, Warnings));

        // The dump holds the fixture's path, which a local custom node's source asset is, as {FIXTURE}; it's the path read, in Windows' form
        TArray<CHAR_T> Text;
        TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Source + TEXT(".json"));
        TEST_EXPECT(Handle && File::ReadTextFile(Handle.Get(), Text));
        FString Native = Source;
        for (int32 Index = 0; Index < Native.Length(); ++Index)
        {
            Native[Index] = Native[Index] == '/' ? '\\' : Native[Index];
        }

        FString Escaped;
        for (int32 Index = 0; Index < Native.Length(); ++Index)
        {
            if (Native[Index] == '\\')
            {
                Escaped += '\\';
            }

            Escaped += Native[Index];
        }

        const FString Original(Text.Data());
        const FString Placeholder = TEXT("{FIXTURE}");
        FString Dump;
        for (int32 Index = 0; Index < Original.Length(); ++Index)
        {
            if (Index + Placeholder.Length() <= Original.Length() && Original.SubString(Index, Placeholder.Length()) == Placeholder)
            {
                Dump += Escaped;
                Index += Placeholder.Length() - 1;
            }
            else
            {
                Dump += Original[Index];
            }
        }
        FJsonValue Expected;
        FString Difference;
        TEST_EXPECT(Json::Parse(FStringView(Dump), Expected));
        const bool bMatches = MatchesCanonical(Expected, MakeCanonicalLayer(Layer), FString(TEXT("materialx_layer.mtlx")), Difference);
        if (!bMatches)
        {
            LOG_ERROR("%s", *Difference);
        }

        TEST_EXPECT(bMatches && Layer.Specs.Size() == 449);
    }

    TEST_END();
}
