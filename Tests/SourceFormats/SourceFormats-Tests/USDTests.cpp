#include "SourceFormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <SourceFormats/USD.h>

#include "TestCommon/TestMacros.h"

#include <cmath>
#include <cstring>

// The canonical JSON dump_usd_layer.py writes from OpenUSD's reading of a layer, written here from ours: each spec by path with its type
// and fields, numbers as doubles, quaternions real first, and the structures tagged by kind

static FString GetFixturePath(const CHAR_T* Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/USD/") + Name;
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

    return USD::ReadUSDA(Bytes.Data(), static_cast<uint64>(Bytes.Size()), OutLayer, OutError);
}

static bool ReadString(const char* Text, FUSDLayer& OutLayer, FString& OutError)
{
    return USD::ReadUSDA(reinterpret_cast<const uint8*>(Text), std::strlen(Text), OutLayer, OutError);
}

// A fixture read as OpenUSD reads it, compared with its dump, the first difference logged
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

    TEST_SECTION(TEXT("Splines kept item by item as written, animation blocks and array edits by instruction"));
    {
        FUSDLayer Layer;
        FString   Error;
        TEST_EXPECT(ReadText(TEXT("newer.usda"), Layer, Error));

        const FUSDValue* Spline = FindValue(Layer, TEXT("/A.s"), TEXT("spline"));
        TEST_EXPECT(Spline && Spline->Type == EUSDValueType::Spline && Spline->Children && Spline->Children->Size() == 7);
        if (Spline && Spline->Children && Spline->Children->Size() == 7)
        {
            const TArray<FUSDValue>& Curve = *(*Spline->Children)[0].Children;
            const TArray<FUSDValue>& Loop  = *(*Spline->Children)[3].Children;
            const TArray<FUSDValue>& Knot  = *(*Spline->Children)[5].Children;
            TEST_EXPECT(Curve.Size() == 1 && IsToken(Curve[0], TEXT("bezier")));
            TEST_EXPECT(Loop.Size() == 13 && IsToken(Loop[0], TEXT("loop")) && IsToken(Loop[1], TEXT(":")) && IsToken(Loop[2], TEXT("(")) &&
                        USD::GetComponent(Loop[11], 0) == 3.5 && IsToken(Loop[12], TEXT(")")));
            TEST_EXPECT(Knot.Size() > 0 && USD::GetComponent(Knot[0], 0) == 2.0 && IsToken(Knot[3], TEXT("&")) && Knot.Last().Type == EUSDValueType::Dictionary);
        }

        const FUSDValue* Block = FindValue(Layer, TEXT("/A.b"), TEXT("default"));
        TEST_EXPECT(Block && Block->Type == EUSDValueType::AnimationBlock);

        const FUSDValue* Edit = FindValue(Layer, TEXT("/A.c"), TEXT("default"));
        TEST_EXPECT(Edit && Edit->Type == EUSDValueType::ArrayEdit && Edit->Children && Edit->Children->Size() == 8);
        if (Edit && Edit->Children && Edit->Children->Size() == 8)
        {
            const TArray<FUSDValue>& Instructions = *Edit->Children;
            TEST_EXPECT(IsInstruction(Instructions[0], TEXT("append"), TEXT("L")) && IsInstruction(Instructions[1], TEXT("prepend"), TEXT("I")));
            TEST_EXPECT(IsInstruction(Instructions[2], TEXT("write"), TEXT("LI")) && IsInstruction(Instructions[3], TEXT("erase"), TEXT("I")));
            TEST_EXPECT(IsInstruction(Instructions[4], TEXT("insert"), TEXT("LI")) && IsInstruction(Instructions[5], TEXT("minsize"), TEXT("L")));
            TEST_EXPECT(IsInstruction(Instructions[6], TEXT("resize"), TEXT("LL")) && IsInstruction(Instructions[7], TEXT("maxsize"), TEXT("L")));
            TEST_EXPECT(USD::GetComponent((*Instructions[2].Children)[0], 0) == 9.0 && USD::GetComponent((*Instructions[4].Children)[1], 0) == 2.0);
        }

        const FUSDValue* Tuples = FindValue(Layer, TEXT("/A.d"), TEXT("default"));
        TEST_EXPECT(Tuples && Tuples->Children && Tuples->Children->Size() == 1 && IsInstruction((*Tuples->Children)[0], TEXT("append"), TEXT("L")) &&
                    (*(*Tuples->Children)[0].Children)[0].Type == EUSDValueType::Vec3f && USD::GetComponent((*(*Tuples->Children)[0].Children)[0], 2) == 3.0);

        TEST_EXPECT(!ReadString("#usda 1.0\ndef \"A\" {\n    int[] c = edit [ shuffle 1 ]\n}\n", Layer, Error) && Error.Contains(TEXT("array edit instruction")));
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
    }

    TEST_END();
}
