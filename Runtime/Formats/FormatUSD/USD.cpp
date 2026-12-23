#include "Core/Containers/Set.h"
#include "Core/Math/Float.h"
#include "Core/Memory/Memory.h"
#include "FormatUSD/USDValues.h"

// The metadata fields Sdf and the plugins of OpenUSD's own schemas register, and the types they're read as
struct FUSDFieldType
{
    const CHAR_T* Name;
    EUSDValueType Type;
};

static constexpr FUSDFieldType FIELD_TYPES[] =
{
    { TEXT("active"), EUSDValueType::Bool }, { TEXT("allowedTokens"), EUSDValueType::TokenVector }, { TEXT("assetInfo"), EUSDValueType::Dictionary },
    { TEXT("colorConfiguration"), EUSDValueType::AssetPath }, { TEXT("colorManagementSystem"), EUSDValueType::Token },
    { TEXT("colorSpace"), EUSDValueType::Token }, { TEXT("comment"), EUSDValueType::String }, { TEXT("customData"), EUSDValueType::Dictionary },
    { TEXT("customLayerData"), EUSDValueType::Dictionary }, { TEXT("defaultPrim"), EUSDValueType::Token }, { TEXT("displayGroup"), EUSDValueType::String },
    { TEXT("displayGroupOrder"), EUSDValueType::StringVector }, { TEXT("displayName"), EUSDValueType::String },
    { TEXT("documentation"), EUSDValueType::String }, { TEXT("endFrame"), EUSDValueType::Double }, { TEXT("endTimeCode"), EUSDValueType::Double },
    { TEXT("expressionVariables"), EUSDValueType::Dictionary }, { TEXT("framePrecision"), EUSDValueType::Int },
    { TEXT("framesPerSecond"), EUSDValueType::Double }, { TEXT("hasOwnedSubLayers"), EUSDValueType::Bool }, { TEXT("hidden"), EUSDValueType::Bool },
    { TEXT("instanceable"), EUSDValueType::Bool }, { TEXT("kind"), EUSDValueType::Token }, { TEXT("noLoadHint"), EUSDValueType::Bool },
    { TEXT("owner"), EUSDValueType::String }, { TEXT("prefix"), EUSDValueType::String }, { TEXT("prefixSubstitutions"), EUSDValueType::Dictionary },
    { TEXT("sessionOwner"), EUSDValueType::String }, { TEXT("startFrame"), EUSDValueType::Double }, { TEXT("startTimeCode"), EUSDValueType::Double },
    { TEXT("suffix"), EUSDValueType::String }, { TEXT("suffixSubstitutions"), EUSDValueType::Dictionary }, { TEXT("symmetricPeer"), EUSDValueType::String },
    { TEXT("symmetryArguments"), EUSDValueType::Dictionary }, { TEXT("timeCodesPerSecond"), EUSDValueType::Double },
    { TEXT("apiSchemas"), EUSDValueType::TokenListOp }, { TEXT("clips"), EUSDValueType::Dictionary }, { TEXT("clipSets"), EUSDValueType::StringListOp },
    { TEXT("fallbackPrimTypes"), EUSDValueType::Dictionary }, { TEXT("elementSize"), EUSDValueType::Int }, { TEXT("interpolation"), EUSDValueType::Token },
    { TEXT("unauthoredValuesIndex"), EUSDValueType::Int }, { TEXT("upAxis"), EUSDValueType::Token }, { TEXT("metersPerUnit"), EUSDValueType::Double },
    { TEXT("kilogramsPerUnit"), EUSDValueType::Double }, { TEXT("bindMaterialAs"), EUSDValueType::Token }, { TEXT("connectability"), EUSDValueType::Token },
    { TEXT("renderType"), EUSDValueType::Token }, { TEXT("outputName"), EUSDValueType::Token }, { TEXT("sdrMetadata"), EUSDValueType::Dictionary },
    { TEXT("constraintTargetIdentifier"), EUSDValueType::Token }, { TEXT("inactiveIds"), EUSDValueType::Int64ListOp },
    { TEXT("subLayers"), EUSDValueType::StringVector }, { TEXT("renderSettingsPrimPath"), EUSDValueType::String },
    { TEXT("arraySizeConstraint"), EUSDValueType::Int64 }, { TEXT("limits"), EUSDValueType::Dictionary }, { TEXT("uiHints"), EUSDValueType::Dictionary },
};

EUSDValueType GetMetadataType(const FString& Name)
{
    for (const FUSDFieldType& Field : FIELD_TYPES)
    {
        if (Name == Field.Name)
        {
            return Field.Type;
        }
    }

    return EUSDValueType::Invalid;
}

bool USD::IsUSDA(const uint8* Data, uint64 Size)
{
    return Size >= 5 && Memory::Memcmp(Data, "#usda", 5) == 0;
}

bool USD::IsUSDC(const uint8* Data, uint64 Size)
{
    return Size >= 8 && Memory::Memcmp(Data, "PXR-USDC", 8) == 0;
}

bool USD::Read(const uint8* Data, uint64 Size, FUSDLayer& OutLayer, FString& OutError)
{
    if (IsUSDC(Data, Size))
    {
        return ReadUSDC(Data, Size, OutLayer, OutError);
    }

    if (IsUSDA(Data, Size))
    {
        return ReadUSDA(Data, Size, OutLayer, OutError);
    }

    OutError = FString(TEXT("it's neither a USDA text layer nor a USDC crate file"));
    return false;
}

const FUSDSpec* USD::FindSpec(const FUSDLayer& Layer, const FString& Path)
{
    const int32* Index = Layer.SpecIndices.Find(Path);
    return Index ? &Layer.Specs[*Index] : nullptr;
}

const FUSDValue* USD::FindField(const FUSDSpec& Spec, const CHAR_T* Name)
{
    for (const FUSDField& Field : Spec.Fields)
    {
        if (Field.Name == Name)
        {
            return &Field.Value;
        }
    }

    return nullptr;
}

FString USD::GetParentPrimPath(const FString& Path)
{
    const int32 Slash = Path.FindLast(TEXT("/"));
    return Slash <= 0 ? FString(TEXT("/")) : Path.SubString(0, Slash);
}

TArray<FString> USD::GetForwardedTargets(const FUSDLayer& Stage, const FString& RelationshipPath)
{
    TArray<FString> Result;
    TSet<FString>   Seen;
    TArray<FString> Stack;
    const auto AddTargets = [&Stage, &Stack](const FString& Path)
    {
        const FUSDSpec* Spec = FindSpec(Stage, Path);
        if (!Spec || Spec->Type != EUSDSpecType::Relationship)
        {
            return false;
        }

        // Onto the stack last first, so that they're taken in their order, each before the ones after it
        const FUSDValue* ListOp = FindField(*Spec, TEXT("targetPaths"));
        for (int32 Index = ListOp && ListOp->Children && !ListOp->Children->IsEmpty() ? (*ListOp->Children)[0].Strings.Size() - 1 : -1; Index >= 0; --Index)
        {
            Stack.Add((*ListOp->Children)[0].Strings[Index]);
        }

        return true;
    };

    // The one it starts at isn't marked as followed: one that forwards back to it follows it again, as OpenUSD does
    AddTargets(RelationshipPath);
    while (!Stack.IsEmpty())
    {
        const FString Path = Stack.Last();
        Stack.Pop();
        bool bSeen = false;
        Seen.Add(Path, &bSeen);
        if (!bSeen && !AddTargets(Path))
        {
            Result.Add(Path);
        }
    }

    return Result;
}

int32 USD::GetComponentSize(EUSDValueType Type)
{
    switch (Type)
    {
        case EUSDValueType::Bool:
        case EUSDValueType::UChar:
        case EUSDValueType::Specifier:
        case EUSDValueType::Permission:
        case EUSDValueType::Variability:
            return 1;

        case EUSDValueType::Half: case EUSDValueType::Vec2h: case EUSDValueType::Vec3h: case EUSDValueType::Vec4h: case EUSDValueType::Quath:
            return 2;

        case EUSDValueType::Int: case EUSDValueType::UInt: case EUSDValueType::Float: case EUSDValueType::Vec2f: case EUSDValueType::Vec3f:
        case EUSDValueType::Vec4f: case EUSDValueType::Quatf: case EUSDValueType::Vec2i: case EUSDValueType::Vec3i: case EUSDValueType::Vec4i:
            return 4;

        case EUSDValueType::Int64: case EUSDValueType::UInt64: case EUSDValueType::Double: case EUSDValueType::TimeCode: case EUSDValueType::Vec2d:
        case EUSDValueType::Vec3d: case EUSDValueType::Vec4d: case EUSDValueType::Quatd: case EUSDValueType::Matrix2d: case EUSDValueType::Matrix3d:
        case EUSDValueType::Matrix4d: case EUSDValueType::DoubleVector: case EUSDValueType::LayerOffsetVector: case EUSDValueType::Spline:
            return 8;

        default:
            return 0;
    }
}

int32 USD::GetNumComponents(EUSDValueType Type)
{
    switch (Type)
    {
        case EUSDValueType::Vec2d: case EUSDValueType::Vec2f: case EUSDValueType::Vec2h: case EUSDValueType::Vec2i: return 2;
        case EUSDValueType::Vec3d: case EUSDValueType::Vec3f: case EUSDValueType::Vec3h: case EUSDValueType::Vec3i: return 3;
        case EUSDValueType::Vec4d: case EUSDValueType::Vec4f: case EUSDValueType::Vec4h: case EUSDValueType::Vec4i:
        case EUSDValueType::Quatd: case EUSDValueType::Quatf: case EUSDValueType::Quath: case EUSDValueType::Matrix2d: return 4;
        case EUSDValueType::Matrix3d:                                                                                  return 9;
        case EUSDValueType::Matrix4d:                                                                                  return 16;
        default:                                                                                                       return 1;
    }
}

int32 USD::GetNumElements(const FUSDValue& Value)
{
    const int32 Size = GetComponentSize(Value.Type) * GetNumComponents(Value.Type);
    return Size > 0 ? Value.Data.Size() / Size : 0;
}

// Count components of SourceType from Bytes as doubles
template<typename SourceType>
static void ConvertComponents(const uint8* Bytes, int32 Count, double* OutValues)
{
    for (int32 Index = 0; Index < Count; ++Index)
    {
        SourceType Number{};
        Memory::Memcpy(&Number, Bytes + int64(Index) * sizeof(SourceType), sizeof(SourceType));
        OutValues[Index] = double(Number);
    }
}

void USD::GetComponents(const FUSDValue& Value, TArray<double>& OutValues)
{
    const int32 Count = GetNumElements(Value) * GetNumComponents(Value.Type);
    OutValues.Resize(Count);
    const uint8* Bytes = Value.Data.Data();
    switch (Value.Type)
    {
        case EUSDValueType::Bool:
        case EUSDValueType::UChar:
        case EUSDValueType::Specifier:
        case EUSDValueType::Permission:
        case EUSDValueType::Variability:
            ConvertComponents<uint8>(Bytes, Count, OutValues.Data());
            break;

        case EUSDValueType::Int: case EUSDValueType::Vec2i: case EUSDValueType::Vec3i: case EUSDValueType::Vec4i:
            ConvertComponents<int32>(Bytes, Count, OutValues.Data());
            break;

        case EUSDValueType::UInt:
            ConvertComponents<uint32>(Bytes, Count, OutValues.Data());
            break;

        case EUSDValueType::Int64:
            ConvertComponents<int64>(Bytes, Count, OutValues.Data());
            break;

        case EUSDValueType::UInt64:
            ConvertComponents<uint64>(Bytes, Count, OutValues.Data());
            break;

        case EUSDValueType::Half: case EUSDValueType::Vec2h: case EUSDValueType::Vec3h: case EUSDValueType::Vec4h: case EUSDValueType::Quath:
        {
            for (int32 Index = 0; Index < Count; ++Index)
            {
                FFloat16 Half;
                Memory::Memcpy(&Half.Encoded, Bytes + int64(Index) * sizeof(uint16), sizeof(uint16));
                OutValues[Index] = double(Half.GetFloat());
            }

            break;
        }

        case EUSDValueType::Float: case EUSDValueType::Vec2f: case EUSDValueType::Vec3f: case EUSDValueType::Vec4f: case EUSDValueType::Quatf:
            ConvertComponents<float>(Bytes, Count, OutValues.Data());
            break;

        default:
            ConvertComponents<double>(Bytes, Count, OutValues.Data());
            break;
    }
}

double USD::GetComponent(const FUSDValue& Value, int32 Index)
{
    const int32 Size = GetComponentSize(Value.Type);
    if (Size == 0 || Index < 0 || (static_cast<int64>(Index) + 1) * Size > Value.Data.Size())
    {
        return 0.0;
    }

    const uint8* At = Value.Data.Data() + int64(Index) * Size;
    switch (Value.Type)
    {
        case EUSDValueType::Bool:
        case EUSDValueType::UChar:
        case EUSDValueType::Specifier:
        case EUSDValueType::Permission:
        case EUSDValueType::Variability:
            return double(*At);

        case EUSDValueType::Int: case EUSDValueType::Vec2i: case EUSDValueType::Vec3i: case EUSDValueType::Vec4i:
        {
            int32 Number = 0;
            Memory::Memcpy(&Number, At, sizeof(Number));
            return double(Number);
        }

        case EUSDValueType::UInt:
        {
            uint32 Number = 0;
            Memory::Memcpy(&Number, At, sizeof(Number));
            return double(Number);
        }

        case EUSDValueType::Int64:
        {
            int64 Number = 0;
            Memory::Memcpy(&Number, At, sizeof(Number));
            return double(Number);
        }

        case EUSDValueType::UInt64:
        {
            uint64 Number = 0;
            Memory::Memcpy(&Number, At, sizeof(Number));
            return double(Number);
        }

        case EUSDValueType::Half: case EUSDValueType::Vec2h: case EUSDValueType::Vec3h: case EUSDValueType::Vec4h: case EUSDValueType::Quath:
        {
            FFloat16 Half;
            Memory::Memcpy(&Half.Encoded, At, sizeof(uint16));
            return double(Half.GetFloat());
        }

        case EUSDValueType::Float: case EUSDValueType::Vec2f: case EUSDValueType::Vec3f: case EUSDValueType::Vec4f: case EUSDValueType::Quatf:
        {
            float Number = 0.0f;
            Memory::Memcpy(&Number, At, sizeof(Number));
            return double(Number);
        }

        default:
        {
            double Number = 0.0;
            Memory::Memcpy(&Number, At, sizeof(Number));
            return Number;
        }
    }
}
