#include "Core/Filesystem/File.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Math/Math.h"
#include "Core/Platform/PlatformFile.h"
#include "SourceFormats/USDValues.h"

#include <cmath>
#include <string>

// Composition as OpenUSD's Pcp does it, flattened as UsdStage::Flatten writes a stage: layer stacks of sublayers, prim indexes of inherit,
// variant, reference and payload nodes in Pcp's strength order (arc type, then deeper namespace first, then authored order), list ops as
// SdfListOp applies them, and names composed weakest first as PcpComposeSiteChildNames does (Apache 2.0 modified, Copyright Pixar)

static constexpr int32 MaxIndexNodes = 4096;

enum class EUSDArc : uint8
{
    Root      = 0,
    Inherit   = 1,
    Variant   = 2,
    Reference = 3,
    Payload   = 4,
};

struct FUSDStackLayer
{
    int32  Layer  = 0;
    double Offset = 0.0;
    double Scale  = 1.0;
};

struct FUSDIndexNode
{
    int32   Stack = 0;
    FString Path;
    EUSDArc Arc     = EUSDArc::Root;
    int32   Depth   = 0;
    int32   Sibling = 0;
    int32   Parent  = -1;
    double  Offset  = 0.0;
    double  Scale   = 1.0;

    /** @brief The arc's namespace mapping: paths at or under MapSource become paths under MapTarget, in the parent node's namespace */
    FString MapSource;
    FString MapTarget;

    /** @brief Inherits and variants map the rest of namespace as it is, a reference only its prim */
    bool bIdentityRest = true;
    bool bArcsDone     = false;

    TArray<FString> VariantSetsDone;
};

// One opinion of a prim or property: a spec in one layer of one node, and how its times become the stage's
struct FUSDOpinion
{
    const FUSDSpec* Spec = nullptr;
    int32  Node   = 0;
    int32  Layer  = 0;
    double Offset = 0.0;
    double Scale  = 1.0;
};

// An item of a composed list op, with the layer that authored it, which anchors its asset path and offsets its times
struct FUSDSite
{
    int32   Stack = 0;
    FString Path;
};

struct FUSDListItem
{
    FString   Key;
    FUSDValue Value;
    int32     Layer = 0;
};

static bool IsNamespacePrefix(const FString& Prefix, const FString& Path)
{
    if (Prefix == TEXT("/"))
    {
        return Path.StartsWith(TEXT("/"));
    }

    if (!Path.StartsWith(Prefix))
    {
        return false;
    }

    if (Path.Length() == Prefix.Length())
    {
        return true;
    }

    const CHAR_T Next = Path[Prefix.Length()];
    return Next == '/' || Next == '.' || Next == '[' || Next == '{' || Prefix.EndsWith(TEXT("}"));
}

// A path moved from under Source to under Target, minding that a variant selection's children follow it without a slash
static FString ReplacePrefix(const FString& Path, const FString& Source, const FString& Target)
{
    FString Rest = Source == TEXT("/") ? Path.SubString(1, Path.Length() - 1) : Path.SubString(Source.Length(), Path.Length() - Source.Length());
    if (Rest.IsEmpty())
    {
        return Target;
    }

    const bool bRestIsName = Rest[0] != '/' && Rest[0] != '.' && Rest[0] != '[' && Rest[0] != '{';
    if (Target.EndsWith(TEXT("}")) || Target == TEXT("/"))
    {
        return Rest[0] == '/' ? Target + Rest.SubString(1, Rest.Length() - 1) : Target + Rest;
    }

    return bRestIsName ? Target + TEXT("/") + Rest : Target + Rest;
}

static FString StripVariantSelections(const FString& Path)
{
    FString Result;
    int32   Nesting = 0;
    for (int32 Index = 0; Index < Path.Length(); ++Index)
    {
        const CHAR_T Character = Path[Index];
        if (Character == '[')
        {
            // A target path is copied whole, its own variant selections included
            const int32 Close = Path.FindChar(']', Index);
            Result += Path.SubString(Index, (Close < 0 ? Path.Length() : Close + 1) - Index);
            Index = Close < 0 ? Path.Length() : Close;
            continue;
        }

        if (Character == '{')
        {
            ++Nesting;
            continue;
        }

        if (Character == '}')
        {
            --Nesting;
            if (Nesting == 0 && Index + 1 < Path.Length() && Path[Index + 1] != '.' && Path[Index + 1] != '{' && Path[Index + 1] != '[')
            {
                Result += TEXT("/");
            }

            continue;
        }

        if (Nesting == 0)
        {
            Result += Character;
        }
    }

    return Result;
}

static FString GetChildPath(const FString& Parent, const FString& Name)
{
    if (Parent == TEXT("/"))
    {
        return FString(TEXT("/")) + Name;
    }

    return Parent.EndsWith(TEXT("}")) ? Parent + Name : Parent + TEXT("/") + Name;
}

static double GetDouble(const FUSDValue& Value, int32 Index)
{
    double Number = 0.0;
    Memory::Memcpy(&Number, Value.Data.Data() + Index * static_cast<int32>(sizeof(double)), sizeof(double));
    return Number;
}

// A list item's identity: its text, or for a reference or payload everything that tells two apart
static FString GetListItemKey(const FUSDValue& Items, int32 Index)
{
    if (Items.Type == EUSDValueType::Reference || Items.Type == EUSDValueType::Payload)
    {
        const FUSDValue& Item = (*Items.Children)[Index];
        return Item.Strings[0] + TEXT("\n") + Item.Strings[1] + FString::Printf(TEXT("\n%.17g\n%.17g"), GetDouble(Item, 0), GetDouble(Item, 1));
    }

    if (!Items.Strings.IsEmpty())
    {
        return Items.Strings[Index];
    }

    const int32 Size = USD::GetComponentSize(Items.Type);
    FString Key;
    for (int32 Byte = 0; Byte < Size; ++Byte)
    {
        Key += FString::Printf(TEXT("%02x"), Items.Data[Index * Size + Byte]);
    }

    return Key;
}

static int32 GetListItemCount(const FUSDValue& Items)
{
    if (Items.Type == EUSDValueType::Reference || Items.Type == EUSDValueType::Payload)
    {
        return Items.Children ? Items.Children->Size() : 0;
    }

    if (!Items.Strings.IsEmpty())
    {
        return Items.Strings.Size();
    }

    const int32 Size = USD::GetComponentSize(Items.Type);
    return Size > 0 ? Items.Data.Size() / Size : 0;
}

static FUSDValue GetListItem(const FUSDValue& Items, int32 Index)
{
    if (Items.Type == EUSDValueType::Reference || Items.Type == EUSDValueType::Payload)
    {
        return (*Items.Children)[Index];
    }

    FUSDValue Item = MakeValue(Items.Type);
    if (!Items.Strings.IsEmpty())
    {
        Item.Strings.Add(Items.Strings[Index]);
    }
    else
    {
        const int32 Size = USD::GetComponentSize(Items.Type);
        Item.Data.Append(Items.Data.Data() + Index * Size, Size);
    }

    return Item;
}

static int32 FindListItem(const TArray<FUSDListItem>& List, const FString& Key)
{
    for (int32 Index = 0; Index < List.Size(); ++Index)
    {
        if (List[Index].Key == Key)
        {
            return Index;
        }
    }

    return -1;
}

// SdfListOp's reordering: each ordered item that's present, with the unordered items after it, in the order's order; unordered items before
// the first of them stay first
static void ApplyOrdering(TArray<FUSDListItem>& InOutList, const TArray<FString>& Order)
{
    TArray<FString> UniqueOrder;
    for (const FString& Key : Order)
    {
        if (!UniqueOrder.Contains(Key))
        {
            UniqueOrder.Add(Key);
        }
    }

    if (UniqueOrder.IsEmpty() || InOutList.IsEmpty())
    {
        return;
    }

    TArray<FUSDListItem> Scratch = ::Move(InOutList);
    InOutList.Clear();
    for (const FString& Key : UniqueOrder)
    {
        const int32 Start = FindListItem(Scratch, Key);
        if (Start < 0)
        {
            continue;
        }

        int32 End = Start + 1;
        while (End < Scratch.Size() && !UniqueOrder.Contains(Scratch[End].Key))
        {
            ++End;
        }

        for (int32 Index = Start; Index < End; ++Index)
        {
            InOutList.Add(::Move(Scratch[Index]));
        }

        Scratch.RemoveAt(Start, End - Start);
    }

    for (int32 Index = Scratch.Size() - 1; Index >= 0; --Index)
    {
        InOutList.Insert(0, ::Move(Scratch[Index]));
    }
}

// SdfListOp::ApplyOperations: an explicit list replaces the list, and otherwise deletes, adds, prepends, appends and reorders in turn
static void ApplyListOp(TArray<FUSDListItem>& InOutList, const FUSDValue& ListOp, int32 Layer)
{
    const TArray<FUSDValue>& Parts = *ListOp.Children;
    const auto ItemsOf = [&Parts](EUSDListOpPart Part) -> const FUSDValue& { return Parts[static_cast<int32>(Part)]; };
    const auto MakeItem = [Layer](const FUSDValue& Items, int32 Index)
    {
        FUSDListItem Item;
        Item.Key   = GetListItemKey(Items, Index);
        Item.Value = GetListItem(Items, Index);
        Item.Layer = Layer;
        return Item;
    };

    if (ListOp.Data[0] != 0)
    {
        InOutList.Clear();
        const FUSDValue& Explicit = ItemsOf(EUSDListOpPart::Explicit);
        for (int32 Index = 0; Index < GetListItemCount(Explicit); ++Index)
        {
            if (FindListItem(InOutList, GetListItemKey(Explicit, Index)) < 0)
            {
                InOutList.Add(MakeItem(Explicit, Index));
            }
        }

        return;
    }

    const FUSDValue& Deleted = ItemsOf(EUSDListOpPart::Deleted);
    for (int32 Index = 0; Index < GetListItemCount(Deleted); ++Index)
    {
        const int32 Found = FindListItem(InOutList, GetListItemKey(Deleted, Index));
        if (Found >= 0)
        {
            InOutList.RemoveAt(Found);
        }
    }

    const FUSDValue& Added = ItemsOf(EUSDListOpPart::Added);
    for (int32 Index = 0; Index < GetListItemCount(Added); ++Index)
    {
        if (FindListItem(InOutList, GetListItemKey(Added, Index)) < 0)
        {
            InOutList.Add(MakeItem(Added, Index));
        }
    }

    const FUSDValue& Prepended = ItemsOf(EUSDListOpPart::Prepended);
    for (int32 Index = GetListItemCount(Prepended) - 1; Index >= 0; --Index)
    {
        const int32 Found = FindListItem(InOutList, GetListItemKey(Prepended, Index));
        FUSDListItem Item = Found >= 0 ? ::Move(InOutList[Found]) : MakeItem(Prepended, Index);
        if (Found >= 0)
        {
            InOutList.RemoveAt(Found);
        }

        InOutList.Insert(0, ::Move(Item));
    }

    const FUSDValue& Appended = ItemsOf(EUSDListOpPart::Appended);
    for (int32 Index = 0; Index < GetListItemCount(Appended); ++Index)
    {
        const int32 Found = FindListItem(InOutList, GetListItemKey(Appended, Index));
        FUSDListItem Item = Found >= 0 ? ::Move(InOutList[Found]) : MakeItem(Appended, Index);
        if (Found >= 0)
        {
            InOutList.RemoveAt(Found);
        }

        InOutList.Add(::Move(Item));
    }

    const FUSDValue& Ordered = ItemsOf(EUSDListOpPart::Ordered);
    TArray<FString> Order;
    for (int32 Index = 0; Index < GetListItemCount(Ordered); ++Index)
    {
        Order.Add(GetListItemKey(Ordered, Index));
    }

    ApplyOrdering(InOutList, Order);
}

// A composed list as an explicit list op of its type
static FUSDValue MakeExplicitListOp(EUSDValueType ListOpType, const TArray<FUSDListItem>& List)
{
    FUSDValue ListOp = MakeListOp(ListOpType);
    ListOp.Data[0] = 1;
    FUSDValue& Explicit = (*ListOp.Children)[static_cast<int32>(EUSDListOpPart::Explicit)];
    for (const FUSDListItem& Item : List)
    {
        if (Item.Value.Type == EUSDValueType::Reference || Item.Value.Type == EUSDValueType::Payload)
        {
            GetChildren(Explicit).Add(Item.Value);
        }
        else if (!Item.Value.Strings.IsEmpty())
        {
            Explicit.Strings.Add(Item.Value.Strings[0]);
        }
        else
        {
            Explicit.Data.Append(Item.Value.Data);
        }
    }

    return ListOp;
}

static bool IsListOpType(EUSDValueType Type)
{
    return GetListOpItemType(Type) != EUSDValueType::Invalid;
}

// Dictionaries compose key by key, a stronger value replacing a weaker one unless both are dictionaries, which compose in turn
static void MergeDictionary(FUSDValue& InOutWeaker, const FUSDValue& Stronger)
{
    TArray<FUSDValue>& Values = GetChildren(InOutWeaker);
    for (int32 Index = 0; Index < Stronger.Strings.Size(); ++Index)
    {
        const FUSDValue& Value    = (*Stronger.Children)[Index];
        const int32      Existing = InOutWeaker.Strings.Find(Stronger.Strings[Index]);
        if (Existing < 0)
        {
            InOutWeaker.Strings.Add(Stronger.Strings[Index]);
            Values.Add(Value);
        }
        else if (Values[Existing].Type == EUSDValueType::Dictionary && Value.Type == EUSDValueType::Dictionary)
        {
            DetachChildren(Values[Existing]);
            MergeDictionary(Values[Existing], Value);
        }
        else
        {
            Values[Existing] = Value;
        }
    }
}

// The fields composition uses up, which a flattened stage doesn't keep
static bool IsCompositionField(const FString& Name)
{
    static const CHAR_T* const Names[] =
    {
        TEXT("specifier"), TEXT("typeName"), TEXT("inheritPaths"), TEXT("references"), TEXT("payload"), TEXT("specializes"), TEXT("variantSetNames"),
        TEXT("variantSelection"), TEXT("variantSetChildren"), TEXT("variantChildren"), TEXT("primChildren"), TEXT("properties"), TEXT("relocates"),
        TEXT("default"), TEXT("timeSamples"), TEXT("spline"), TEXT("connectionPaths"), TEXT("targetPaths"),
        TEXT("connectionChildren"), TEXT("targetChildren"),
    };

    for (const CHAR_T* Composition : Names)
    {
        if (Name == Composition)
        {
            return true;
        }
    }

    return false;
}

static bool IsDigit(char Character)
{
    return Character >= '0' && Character <= '9';
}

static bool IsAlpha(char Character)
{
    return (Character >= 'a' && Character <= 'z') || (Character >= 'A' && Character <= 'Z');
}

// TfDictionaryLessThan: letters compared ignoring case with '_' before them, runs of digits by their value, and then case and leading zeros
static bool IsDictionaryLess(const std::string& Left, const std::string& Right)
{
    const char* LeftCurrent  = Left.c_str();
    const char* RightCurrent = Right.c_str();
    const char* LeftEnd      = LeftCurrent + Left.size();
    const char* RightEnd     = RightCurrent + Right.size();
    const char* CommonEnd    = LeftCurrent + Math::Min(Left.size(), Right.size());
    const auto Mismatch = [&]()
    {
        while (LeftCurrent != CommonEnd && *LeftCurrent == *RightCurrent)
        {
            ++LeftCurrent;
            ++RightCurrent;
        }
    };

    Mismatch();
    if (LeftCurrent == CommonEnd && Left.size() == Right.size())
    {
        return false;
    }

    while (LeftCurrent != CommonEnd)
    {
        const uint8 L = static_cast<uint8>(*LeftCurrent);
        const uint8 R = static_cast<uint8>(*RightCurrent);
        const bool bBothAscii     = L < 0x80 && R < 0x80;
        const bool bDiffersInCase = (L & ~0x20) != (R & ~0x20);
        const bool bLetterZone    = L >= 0x40 && R >= 0x40;
        if (bBothAscii && bDiffersInCase && bLetterZone)
        {
            return ((L + 5) & 31) < ((R + 5) & 31);
        }

        if (IsDigit(static_cast<char>(L)) || IsDigit(static_cast<char>(R)))
        {
            if (IsDigit(static_cast<char>(L)) && IsDigit(static_cast<char>(R)))
            {
                const char* LeftStart  = LeftCurrent;
                const char* RightStart = RightCurrent;
                const char* LeftStop   = LeftCurrent;
                const char* RightStop  = RightCurrent;
                while (LeftStart != Left.c_str() && IsDigit(LeftStart[-1]))
                {
                    --LeftStart;
                }

                while (RightStart != Right.c_str() && IsDigit(RightStart[-1]))
                {
                    --RightStart;
                }

                while (LeftStop != LeftEnd && IsDigit(*LeftStop))
                {
                    ++LeftStop;
                }

                while (RightStop != RightEnd && IsDigit(*RightStop))
                {
                    ++RightStop;
                }

                while (LeftStart != LeftStop && *LeftStart == '0')
                {
                    ++LeftStart;
                }

                while (RightStart != RightStop && *RightStart == '0')
                {
                    ++RightStart;
                }

                while (LeftStart != LeftStop && RightStart != RightStop && *LeftStart == *RightStart)
                {
                    ++LeftStart;
                    ++RightStart;
                }

                if ((LeftStart == LeftStop) != (RightStart == RightStop))
                {
                    return LeftStart == LeftStop;
                }

                if (LeftStart != LeftStop)
                {
                    const int64 LeftDigits  = LeftStop - LeftStart;
                    const int64 RightDigits = RightStop - RightStart;
                    return LeftDigits != RightDigits ? LeftDigits < RightDigits : *LeftStart < *RightStart;
                }

                LeftCurrent  = LeftStop;
                RightCurrent = RightStop;
                CommonEnd    = LeftCurrent + Math::Min(LeftEnd - LeftCurrent, RightEnd - RightCurrent);
            }
            else
            {
                if (LeftCurrent == Left.c_str())
                {
                    return L < R;
                }

                return IsDigit(LeftCurrent[-1]) ? IsDigit(static_cast<char>(R)) : IsDigit(static_cast<char>(L));
            }
        }
        else if (!IsAlpha(static_cast<char>(L)) || !IsAlpha(static_cast<char>(R)))
        {
            return L < R;
        }
        else
        {
            ++LeftCurrent;
            ++RightCurrent;
        }

        Mismatch();
    }

    if (LeftCurrent != LeftEnd || RightCurrent != RightEnd)
    {
        return LeftCurrent == LeftEnd;
    }

    LeftCurrent  = Left.c_str();
    RightCurrent = Right.c_str();
    CommonEnd    = LeftCurrent + Math::Min(Left.size(), Right.size());
    Mismatch();
    const char L = *LeftCurrent;
    const char R = *RightCurrent;
    return R == '0' || (L != '0' && L < R);
}

// An asset path made absolute against the layer that authored it, as OpenUSD anchors them when it flattens: one starting ./ or ../ always,
// another relative one only when the file is there, and absolute paths and URIs as they are
static FString AnchorAssetPath(const FString& Path, const FString& LayerPath)
{
    if (Path.IsEmpty() || File::IsAbsolutePath(Path) || Path.Contains(TEXT("://")))
    {
        return Path;
    }

    const FString Anchored = File::NormalizePath(File::CombinePath(File::GetDirectoryOf(LayerPath), Path));
    return Path.StartsWith(TEXT("./")) || Path.StartsWith(TEXT("../")) || FPlatformFile::IsFile(*Anchored) ? Anchored : Path;
}

static void AnchorAssetPaths(FUSDValue& Value, const FString& LayerPath)
{
    if (Value.Type == EUSDValueType::AssetPath)
    {
        for (FString& Path : Value.Strings)
        {
            Path = AnchorAssetPath(Path, LayerPath);
        }

        return;
    }

    if (Value.Children && (Value.Type == EUSDValueType::Dictionary || Value.Type == EUSDValueType::TimeSamples || Value.Type == EUSDValueType::Value))
    {
        DetachChildren(Value);
        for (FUSDValue& Child : *Value.Children)
        {
            AnchorAssetPaths(Child, LayerPath);
        }
    }
}

static bool IsTimeCodeType(const FString& TypeName)
{
    return TypeName == TEXT("timecode") || TypeName == TEXT("timecode[]");
}

// A value's time codes moved by a layer offset, as OpenUSD moves time-code-valued attributes with the layers they come from
static void OffsetTimeCodes(FUSDValue& InOutValue, double Offset, double Scale)
{
    if (InOutValue.Type != EUSDValueType::TimeCode)
    {
        return;
    }

    for (int32 Index = 0; Index < InOutValue.Data.Size() / static_cast<int32>(sizeof(double)); ++Index)
    {
        const double Time = Offset + Scale * GetDouble(InOutValue, Index);
        Memory::Memcpy(InOutValue.Data.Data() + Index * static_cast<int32>(sizeof(double)), &Time, sizeof(double));
    }
}

static FUSDValue OffsetTimeSamples(const FUSDValue& Samples, double Offset, double Scale, bool bTimeCodes)
{
    TArray<double>    Times;
    TArray<FUSDValue> Values;
    for (int32 Index = 0; Index < Samples.Children->Size(); ++Index)
    {
        const double Time = Offset + Scale * GetDouble(Samples, Index);
        FUSDValue    Value = (*Samples.Children)[Index];
        if (bTimeCodes)
        {
            OffsetTimeCodes(Value, Offset, Scale);
        }

        int32 At = 0;
        while (At < Times.Size() && Times[At] < Time)
        {
            ++At;
        }

        Times.Insert(At, Time);
        Values.Insert(At, ::Move(Value));
    }

    FUSDValue Result = MakeValue(EUSDValueType::TimeSamples);
    for (double Time : Times)
    {
        AppendBytes(Result.Data, Time);
    }

    GetChildren(Result) = ::Move(Values);
    return Result;
}

// A spline moved by a layer offset: times offset and scaled, tangent widths scaled with them and slopes divided by the scale
static FUSDValue OffsetSpline(const FUSDValue& Spline, double Offset, double Scale)
{
    FUSDValue Result = Spline;
    DetachChildren(Result);
    const auto MoveTime = [&](FUSDValue& Value, int32 Index)
    {
        const double Time = GetDouble(Value, Index);
        if (!std::isnan(Time))
        {
            SetSplineNumber(Value, Index, Offset + Scale * Time);
        }
    };

    MoveTime(Result, static_cast<int32>(EUSDSplineNumber::PreLoopBoundary));
    MoveTime(Result, static_cast<int32>(EUSDSplineNumber::PostLoopBoundary));
    MoveTime(Result, static_cast<int32>(EUSDSplineNumber::ProtoStart));
    MoveTime(Result, static_cast<int32>(EUSDSplineNumber::ProtoEnd));
    SetSplineNumber(Result, static_cast<int32>(EUSDSplineNumber::PreSlope), GetDouble(Result, static_cast<int32>(EUSDSplineNumber::PreSlope)) / Scale);
    SetSplineNumber(Result, static_cast<int32>(EUSDSplineNumber::PostSlope), GetDouble(Result, static_cast<int32>(EUSDSplineNumber::PostSlope)) / Scale);
    for (FUSDValue& Knot : *Result.Children)
    {
        MoveTime(Knot, static_cast<int32>(EUSDKnotNumber::Time));
        for (EUSDKnotNumber Width : { EUSDKnotNumber::PreTanWidth, EUSDKnotNumber::PostTanWidth })
        {
            SetSplineNumber(Knot, static_cast<int32>(Width), GetDouble(Knot, static_cast<int32>(Width)) * Scale);
        }

        for (EUSDKnotNumber Slope : { EUSDKnotNumber::PreTanSlope, EUSDKnotNumber::PostTanSlope })
        {
            SetSplineNumber(Knot, static_cast<int32>(Slope), GetDouble(Knot, static_cast<int32>(Slope)) / Scale);
        }
    }

    return Result;
}

class FUSDComposer
{
public:
    FUSDComposer(FUSDLayer& InStage, TArray<FString>& InWarnings)
        : Stage(InStage)
        , Warnings(InWarnings)
    {
    }

    bool Compose(const FString& RootPath, FString& OutError);

private:
    bool Fail(const FString& Message)
    {
        if (Error.IsEmpty())
        {
            Error = Message;
        }

        return false;
    }

    void Warn(const FString& Message)
    {
        if (!Warnings.Contains(Message))
        {
            Warnings.Add(Message);
        }
    }

    // A layer read once and shared by every arc that reaches it, by its normalized absolute path
    int32 LoadLayer(const FString& Path)
    {
        const FString Normalized = File::NormalizePath(File::MakeAbsolute(Path));
        if (const int32* Existing = LayerIndices.Find(Normalized))
        {
            return *Existing;
        }

        TArray<uint8> Bytes;
        TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Normalized);
        FUSDLayer Layer;
        FString   LayerError;
        if (!FileHandle || !File::ReadFile(FileHandle.Get(), Bytes))
        {
            LayerIndices.Add(Normalized, -1);
            Warn(FString::Printf(TEXT("%s can't be opened"), *Normalized));
            return -1;
        }

        if (!USD::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Layer, LayerError))
        {
            LayerIndices.Add(Normalized, -1);
            Warn(FString::Printf(TEXT("%s can't be read: %s"), *Normalized, *LayerError));
            return -1;
        }

        LayerIndices.Add(Normalized, LayerPaths.Size());
        LayerPaths.Add(Normalized);
        Layers.Add(MakeSharedPtr<FUSDLayer>(::Move(Layer)));
        return LayerPaths.Size() - 1;
    }

    FString ResolveAssetPath(int32 AnchorLayer, const FString& Asset) const
    {
        return File::IsAbsolutePath(Asset) ? Asset : File::CombinePath(File::GetDirectoryOf(LayerPaths[AnchorLayer]), Asset);
    }

    // A layer and its sublayers, depth first, each with the offset that takes its times to the root's
    void AddToLayerStack(int32 Layer, double Offset, double Scale, TArray<int32>& Chain, TArray<FUSDStackLayer>& OutStack)
    {
        if (Chain.Contains(Layer))
        {
            Warn(FString::Printf(TEXT("%s is a sublayer of itself"), *LayerPaths[Layer]));
            return;
        }

        OutStack.Add({ Layer, Offset, Scale });
        Chain.Add(Layer);
        const FUSDSpec* Root = USD::FindSpec(*Layers[Layer], FString(TEXT("/")));
        const FUSDValue* SubLayers = Root ? USD::FindField(*Root, TEXT("subLayers")) : nullptr;
        const FUSDValue* Offsets   = Root ? USD::FindField(*Root, TEXT("subLayerOffsets")) : nullptr;
        if (SubLayers)
        {
            const TArray<FString> Paths = SubLayers->Strings;
            for (int32 Index = 0; Index < Paths.Size(); ++Index)
            {
                const bool   bOffset   = Offsets && Offsets->Data.Size() >= (Index + 1) * 16;
                const double SubOffset = bOffset ? GetDouble(*Offsets, Index * 2) : 0.0;
                const double SubScale  = bOffset ? GetDouble(*Offsets, Index * 2 + 1) : 1.0;
                const int32  SubLayer  = LoadLayer(ResolveAssetPath(Layer, Paths[Index]));
                if (SubLayer >= 0)
                {
                    AddToLayerStack(SubLayer, Offset + Scale * SubOffset, Scale * SubScale, Chain, OutStack);
                }
            }
        }

        Chain.Pop();
    }

    int32 GetLayerStack(int32 RootLayer)
    {
        if (const int32* Existing = StackIndices.Find(RootLayer))
        {
            return *Existing;
        }

        TArray<FUSDStackLayer> Stack;
        TArray<int32>          Chain;
        AddToLayerStack(RootLayer, 0.0, 1.0, Chain, Stack);
        StackIndices.Add(RootLayer, Stacks.Size());
        Stacks.Add(::Move(Stack));
        return Stacks.Size() - 1;
    }

    // The specs at a node's site, strongest layer first
    void GetSiteSpecs(const FUSDIndexNode& Node, const FString& Path, TArray<FUSDOpinion>& OutOpinions, int32 NodeIndex) const
    {
        for (const FUSDStackLayer& StackLayer : Stacks[Node.Stack])
        {
            if (const FUSDSpec* Spec = USD::FindSpec(*Layers[StackLayer.Layer], Path))
            {
                FUSDOpinion& Opinion = OutOpinions.Emplace();
                Opinion.Spec   = Spec;
                Opinion.Node   = NodeIndex;
                Opinion.Layer  = StackLayer.Layer;
                Opinion.Offset = Node.Offset + Node.Scale * StackLayer.Offset;
                Opinion.Scale  = Node.Scale * StackLayer.Scale;
            }
        }
    }

    // A list op field composed over opinions, weakest first
    static TArray<FUSDListItem> ComposeList(const TArray<FUSDOpinion>& Opinions, const CHAR_T* FieldName)
    {
        TArray<FUSDListItem> List;
        for (int32 Index = Opinions.Size() - 1; Index >= 0; --Index)
        {
            const FUSDValue* ListOp = USD::FindField(*Opinions[Index].Spec, FieldName);
            if (ListOp && IsListOpType(ListOp->Type))
            {
                ApplyListOp(List, *ListOp, Opinions[Index].Layer);
            }
        }

        return List;
    }

    // Whether an arc to a site would make the prim index reach a site it's already composing, or one above or below it in namespace
    static bool IsCycle(const TArray<FUSDIndexNode>& Nodes, int32 Parent, int32 Stack, const FString& Path)
    {
        for (int32 At = Parent; At >= 0; At = Nodes[At].Parent)
        {
            if (Nodes[At].Stack == Stack && (IsNamespacePrefix(Nodes[At].Path, Path) || IsNamespacePrefix(Path, Nodes[At].Path)))
            {
                return true;
            }
        }

        return false;
    }

    bool AddNode(TArray<FUSDIndexNode>& Nodes, FUSDIndexNode&& Node)
    {
        if (Node.Arc != EUSDArc::Variant && IsCycle(Nodes, Node.Parent, Node.Stack, Node.Path))
        {
            Warn(FString::Printf(TEXT("an arc to %s in %s makes a cycle, so it's skipped"), *Node.Path, *LayerPaths[Stacks[Node.Stack][0].Layer]));
            return false;
        }

        if (Nodes.Size() >= MaxIndexNodes)
        {
            return Fail(FString::Printf(TEXT("a prim's composition has more than %d arcs"), MaxIndexNodes));
        }

        Nodes.Add(::Move(Node));
        return true;
    }

    // A node's inherits, references and payloads, each a node under it
    bool AddDirectArcs(TArray<FUSDIndexNode>& Nodes, int32 NodeIndex, int32 Depth)
    {
        TArray<FUSDOpinion> Opinions;
        GetSiteSpecs(Nodes[NodeIndex], Nodes[NodeIndex].Path, Opinions, NodeIndex);
        if (Opinions.IsEmpty())
        {
            return true;
        }

        for (const FUSDOpinion& Opinion : Opinions)
        {
            const FUSDValue* Specializes = USD::FindField(*Opinion.Spec, TEXT("specializes"));
            if (Specializes && !ComposeList({ Opinion }, TEXT("specializes")).IsEmpty())
            {
                return Fail(FString::Printf(TEXT("%s specializes another prim, which isn't composed yet"), *Opinion.Spec->Path));
            }

            if (USD::FindField(*Opinion.Spec, TEXT("relocates")))
            {
                return Fail(FString::Printf(TEXT("%s relocates prims, which isn't composed yet"), *Opinion.Spec->Path));
            }
        }

        const TArray<FUSDListItem> Inherits = ComposeList(Opinions, TEXT("inheritPaths"));
        for (int32 Index = 0; Index < Inherits.Size(); ++Index)
        {
            FUSDIndexNode Node;
            Node.Stack     = Nodes[NodeIndex].Stack;
            Node.Path      = Inherits[Index].Value.Strings[0];
            Node.Arc       = EUSDArc::Inherit;
            Node.Depth     = Depth;
            Node.Sibling   = Index;
            Node.Parent    = NodeIndex;
            Node.Offset    = Nodes[NodeIndex].Offset;
            Node.Scale     = Nodes[NodeIndex].Scale;
            Node.MapSource = Node.Path;
            Node.MapTarget = Nodes[NodeIndex].Path;
            if (!AddNode(Nodes, ::Move(Node)) && !Error.IsEmpty())
            {
                return false;
            }
        }

        for (EUSDArc Arc : { EUSDArc::Reference, EUSDArc::Payload })
        {
            const TArray<FUSDListItem> Items = ComposeList(Opinions, Arc == EUSDArc::Reference ? TEXT("references") : TEXT("payload"));
            for (int32 Index = 0; Index < Items.Size(); ++Index)
            {
                if (!AddReference(Nodes, NodeIndex, Arc, Items[Index], Index, Depth))
                {
                    return false;
                }
            }
        }

        return true;
    }

    // A reference or payload: its layer stack, external or this node's own for an internal one, and its prim, named or the layer's default
    bool AddReference(TArray<FUSDIndexNode>& Nodes, int32 NodeIndex, EUSDArc Arc, const FUSDListItem& Item, int32 Sibling, int32 Depth)
    {
        const FString& Asset = Item.Value.Strings[0];
        int32 Stack = Nodes[NodeIndex].Stack;
        if (!Asset.IsEmpty())
        {
            const int32 Layer = LoadLayer(ResolveAssetPath(Item.Layer, Asset));
            if (Layer < 0)
            {
                return true;
            }

            Stack = GetLayerStack(Layer);
        }

        FString Prim = Item.Value.Strings[1];
        if (Prim.IsEmpty())
        {
            const FUSDSpec*  Root    = USD::FindSpec(*Layers[Stacks[Stack][0].Layer], FString(TEXT("/")));
            const FUSDValue* Default = Root ? USD::FindField(*Root, TEXT("defaultPrim")) : nullptr;
            if (!Default || Default->Strings.IsEmpty() || Default->Strings[0].IsEmpty())
            {
                Warn(FString::Printf(TEXT("%s has no defaultPrim for the reference from %s"), *LayerPaths[Stacks[Stack][0].Layer], *Nodes[NodeIndex].Path));
                return true;
            }

            Prim = Default->Strings[0].StartsWith(TEXT("/")) ? Default->Strings[0] : FString(TEXT("/")) + Default->Strings[0];
        }

        // The reference's offset, then that of the layer that authored it within this node's stack
        double AuthorOffset = 0.0;
        double AuthorScale  = 1.0;
        for (const FUSDStackLayer& StackLayer : Stacks[Nodes[NodeIndex].Stack])
        {
            if (StackLayer.Layer == Item.Layer)
            {
                AuthorOffset = StackLayer.Offset;
                AuthorScale  = StackLayer.Scale;
                break;
            }
        }

        const double ArcOffset = GetDouble(Item.Value, 0);
        const double ArcScale  = GetDouble(Item.Value, 1);
        const double Offset    = AuthorOffset + AuthorScale * ArcOffset;
        const double Scale     = AuthorScale * ArcScale;

        TArray<FUSDIndexNode> Site;
        if (!BuildSiteIndex(Stack, Prim, Site))
        {
            return Error.IsEmpty();
        }

        FUSDIndexNode& Node = Site[0];
        Node.Arc           = Arc;
        Node.Depth         = Depth;
        Node.Sibling       = Sibling;
        Node.Parent        = NodeIndex;
        Node.MapSource     = Prim;
        Node.MapTarget     = Nodes[NodeIndex].Path;
        Node.bIdentityRest = false;
        return GraftSite(Nodes, ::Move(Site), Nodes[NodeIndex].Offset + Nodes[NodeIndex].Scale * Offset, Nodes[NodeIndex].Scale * Scale) || Error.IsEmpty();
    }

    // The index of a referenced site, as Pcp includes a referenced prim's ancestral opinions: its root prim's arcs expanded and carried down
    // to the parent of the site, whose own level is left for the prim's index to expand with the stronger opinions it has
    bool BuildSiteIndex(int32 Stack, const FString& Path, TArray<FUSDIndexNode>& OutNodes)
    {
        TArray<FString> Names;
        int32 Start = 1;
        for (int32 Index = 1; Index <= Path.Length(); ++Index)
        {
            if (Index == Path.Length() || Path[Index] == '/')
            {
                Names.Add(Path.SubString(Start, Index - Start));
                Start = Index + 1;
            }
        }

        for (const FUSDSite& Building : SitesBuilding)
        {
            if (Building.Stack == Stack && (IsNamespacePrefix(Building.Path, Path) || IsNamespacePrefix(Path, Building.Path)))
            {
                Warn(FString::Printf(TEXT("a reference to %s in %s makes a cycle, so it's skipped"), *Path, *LayerPaths[Stacks[Stack][0].Layer]));
                return false;
            }
        }

        SitesBuilding.Add({ Stack, Path });
        FUSDIndexNode& Root = OutNodes.Emplace();
        Root.Stack = Stack;
        Root.Path  = FString(TEXT("/")) + Names[0];
        for (int32 Level = 1; Level < Names.Size(); ++Level)
        {
            TArray<int32> Order;
            if (!ExpandIndex(OutNodes, Level, Order))
            {
                SitesBuilding.Pop();
                return false;
            }

            for (FUSDIndexNode& Node : OutNodes)
            {
                Node.Path      = GetChildPath(Node.Path, Names[Level]);
                Node.bArcsDone = false;
                Node.VariantSetsDone.Clear();
            }
        }

        SitesBuilding.Pop();
        return true;
    }

    // A site's index put under a node of the prim's, its times moved by the arc's offset
    bool GraftSite(TArray<FUSDIndexNode>& Nodes, TArray<FUSDIndexNode>&& Site, double Offset, double Scale)
    {
        if (IsCycle(Nodes, Site[0].Parent, Site[0].Stack, Site[0].Path))
        {
            Warn(FString::Printf(TEXT("an arc to %s in %s makes a cycle, so it's skipped"), *Site[0].Path, *LayerPaths[Stacks[Site[0].Stack][0].Layer]));
            return false;
        }

        if (Nodes.Size() + Site.Size() > MaxIndexNodes)
        {
            return Fail(FString::Printf(TEXT("a prim's composition has more than %d arcs"), MaxIndexNodes));
        }

        const int32 Base = Nodes.Size();
        for (int32 Index = 0; Index < Site.Size(); ++Index)
        {
            FUSDIndexNode Node = ::Move(Site[Index]);
            if (Index > 0)
            {
                Node.Parent += Base;
            }

            const double NodeOffset = Node.Offset;
            Node.Offset = Offset + Scale * NodeOffset;
            Node.Scale  = Scale * Node.Scale;
            Nodes.Add(::Move(Node));
        }

        return true;
    }

    // The nodes in Pcp's strength order: depth first, each node's children by arc type, then deeper namespace first, then authored order
    static void GetStrengthOrder(const TArray<FUSDIndexNode>& Nodes, int32 NodeIndex, TArray<int32>& OutOrder)
    {
        OutOrder.Add(NodeIndex);
        TArray<int32> Children;
        for (int32 Index = 0; Index < Nodes.Size(); ++Index)
        {
            if (Nodes[Index].Parent == NodeIndex)
            {
                Children.Add(Index);
            }
        }

        Children.SortWithPredicate([&Nodes](int32 Left, int32 Right)
        {
            const FUSDIndexNode& A = Nodes[Left];
            const FUSDIndexNode& B = Nodes[Right];
            if (A.Arc != B.Arc)
            {
                return A.Arc < B.Arc;
            }

            if (A.Depth != B.Depth)
            {
                return A.Depth > B.Depth;
            }

            return A.Sibling < B.Sibling;
        });

        for (int32 Child : Children)
        {
            GetStrengthOrder(Nodes, Child, OutOrder);
        }
    }

    // A variant set's selection: the strongest opinion among the prim's nodes
    FString GetVariantSelection(const TArray<FUSDIndexNode>& Nodes, const TArray<int32>& Order, const FString& SetName) const
    {
        for (int32 NodeIndex : Order)
        {
            TArray<FUSDOpinion> Opinions;
            GetSiteSpecs(Nodes[NodeIndex], Nodes[NodeIndex].Path, Opinions, NodeIndex);
            for (const FUSDOpinion& Opinion : Opinions)
            {
                const FUSDValue* Selections = USD::FindField(*Opinion.Spec, TEXT("variantSelection"));
                for (int32 Index = 0; Selections && Index + 1 < Selections->Strings.Size(); Index += 2)
                {
                    if (Selections->Strings[Index] == SetName)
                    {
                        return Selections->Strings[Index + 1];
                    }
                }
            }
        }

        return FString();
    }

    // A variant node for each of a node's variant sets that has a selection the node's layers define
    bool AddVariantArcs(TArray<FUSDIndexNode>& Nodes, const TArray<int32>& Order, int32 NodeIndex, int32 Depth, bool& bOutAdded)
    {
        TArray<FUSDOpinion> Opinions;
        GetSiteSpecs(Nodes[NodeIndex], Nodes[NodeIndex].Path, Opinions, NodeIndex);
        const TArray<FUSDListItem> Sets = ComposeList(Opinions, TEXT("variantSetNames"));
        for (int32 Index = 0; Index < Sets.Size(); ++Index)
        {
            const FString& SetName = Sets[Index].Value.Strings[0];
            if (Nodes[NodeIndex].VariantSetsDone.Contains(SetName))
            {
                continue;
            }

            Nodes[NodeIndex].VariantSetsDone.Add(SetName);
            const FString Selection = GetVariantSelection(Nodes, Order, SetName);
            if (Selection.IsEmpty())
            {
                continue;
            }

            const FString VariantPath = Nodes[NodeIndex].Path + TEXT("{") + SetName + TEXT("=") + Selection + TEXT("}");
            bool bDefined = false;
            for (const FUSDStackLayer& StackLayer : Stacks[Nodes[NodeIndex].Stack])
            {
                bDefined = bDefined || USD::FindSpec(*Layers[StackLayer.Layer], VariantPath) != nullptr;
            }

            if (!bDefined)
            {
                continue;
            }

            FUSDIndexNode Node;
            Node.Stack     = Nodes[NodeIndex].Stack;
            Node.Path      = VariantPath;
            Node.Arc       = EUSDArc::Variant;
            Node.Depth     = Depth;
            Node.Sibling   = Index;
            Node.Parent    = NodeIndex;
            Node.Offset    = Nodes[NodeIndex].Offset;
            Node.Scale     = Nodes[NodeIndex].Scale;
            Node.MapSource = VariantPath;
            Node.MapTarget = Nodes[NodeIndex].Path;
            if (!AddNode(Nodes, ::Move(Node)))
            {
                if (!Error.IsEmpty())
                {
                    return false;
                }

                continue;
            }

            bOutAdded = true;
        }

        return true;
    }

    // Every arc of a prim's index: direct arcs of each node, then variants, until nothing new is added
    bool ExpandIndex(TArray<FUSDIndexNode>& Nodes, int32 Depth, TArray<int32>& OutOrder)
    {
        bool bProgress = true;
        while (bProgress)
        {
            bProgress = false;
            for (int32 Index = 0; Index < Nodes.Size(); ++Index)
            {
                if (!Nodes[Index].bArcsDone)
                {
                    Nodes[Index].bArcsDone = true;
                    bProgress = true;
                    if (!AddDirectArcs(Nodes, Index, Depth))
                    {
                        return false;
                    }
                }
            }

            OutOrder.Clear();
            GetStrengthOrder(Nodes, 0, OutOrder);
            for (int32 Index = 0; Index < OutOrder.Size(); ++Index)
            {
                bool bAdded = false;
                if (!AddVariantArcs(Nodes, OutOrder, OutOrder[Index], Depth, bAdded))
                {
                    return false;
                }

                bProgress = bProgress || bAdded;
            }
        }

        OutOrder.Clear();
        GetStrengthOrder(Nodes, 0, OutOrder);
        return true;
    }

    // A path a node's layers author, mapped arc by arc into the stage's namespace; false when an arc can't map it
    static bool MapToStage(const TArray<FUSDIndexNode>& Nodes, int32 NodeIndex, const FString& Path, FString& OutPath)
    {
        FString Current = Path;
        for (int32 At = NodeIndex; Nodes[At].Parent >= 0; At = Nodes[At].Parent)
        {
            const FUSDIndexNode& Node = Nodes[At];
            if (IsNamespacePrefix(Node.MapSource, Current))
            {
                Current = ReplacePrefix(Current, Node.MapSource, Node.MapTarget);
            }
            else if (!Node.bIdentityRest)
            {
                return false;
            }
        }

        OutPath = StripVariantSelections(Current);
        return true;
    }

    // Names composed as PcpComposeSiteChildNames does: from the weakest node to the strongest, each node's layers weakest first, new names
    // appended and each layer's order statement applied
    void ComposeNames(const TArray<FUSDIndexNode>& Nodes, const TArray<int32>& Order, const FString& Suffix, const CHAR_T* NamesField, const CHAR_T* OrderField,
                      TArray<FUSDListItem>& OutNames) const
    {
        for (int32 Position = Order.Size() - 1; Position >= 0; --Position)
        {
            const FUSDIndexNode& Node = Nodes[Order[Position]];
            const FString Path = Suffix.IsEmpty() ? Node.Path : Suffix;
            const TArray<FUSDStackLayer>& Stack = Stacks[Node.Stack];
            for (int32 Index = Stack.Size() - 1; Index >= 0; --Index)
            {
                const FUSDSpec* Spec = USD::FindSpec(*Layers[Stack[Index].Layer], Path);
                if (!Spec)
                {
                    continue;
                }

                if (const FUSDValue* Names = USD::FindField(*Spec, NamesField))
                {
                    for (const FString& Name : Names->Strings)
                    {
                        if (FindListItem(OutNames, Name) < 0)
                        {
                            FUSDListItem& Item = OutNames.Emplace();
                            Item.Key = Name;
                        }
                    }
                }

                if (const FUSDValue* NameOrder = USD::FindField(*Spec, OrderField))
                {
                    ApplyOrdering(OutNames, NameOrder->Strings);
                }
            }
        }
    }

    // A field's value over opinions: list ops composed into an explicit list, dictionaries merged, and otherwise the strongest
    bool ComposeField(const TArray<FUSDOpinion>& Opinions, const FString& Name, FUSDValue& OutValue) const
    {
        int32 Strongest = -1;
        for (int32 Index = 0; Index < Opinions.Size() && Strongest < 0; ++Index)
        {
            Strongest = USD::FindField(*Opinions[Index].Spec, *Name) ? Index : -1;
        }

        if (Strongest < 0)
        {
            return false;
        }

        const FUSDValue& Value = *USD::FindField(*Opinions[Strongest].Spec, *Name);
        if (IsListOpType(Value.Type))
        {
            OutValue = MakeExplicitListOp(Value.Type, ComposeList(Opinions, *Name));
            return true;
        }

        if (Value.Type != EUSDValueType::Dictionary)
        {
            OutValue = Value;
            AnchorAssetPaths(OutValue, LayerPaths[Opinions[Strongest].Layer]);
            return true;
        }

        OutValue = MakeValue(EUSDValueType::Dictionary);
        GetChildren(OutValue);
        for (int32 Index = Opinions.Size() - 1; Index >= 0; --Index)
        {
            const FUSDValue* Dictionary = USD::FindField(*Opinions[Index].Spec, *Name);
            if (Dictionary && Dictionary->Type == EUSDValueType::Dictionary)
            {
                FUSDValue Anchored = *Dictionary;
                AnchorAssetPaths(Anchored, LayerPaths[Opinions[Index].Layer]);
                MergeDictionary(OutValue, Anchored);
            }
        }

        return true;
    }

    // The metadata fields of opinions, each composed, in the order they first appear from the strongest
    void ComposeMetadata(const TArray<FUSDOpinion>& Opinions, FUSDSpec& OutSpec) const
    {
        TArray<FString> Names;
        for (const FUSDOpinion& Opinion : Opinions)
        {
            for (const FUSDField& Field : Opinion.Spec->Fields)
            {
                if (!IsCompositionField(Field.Name) && !Names.Contains(Field.Name))
                {
                    Names.Add(Field.Name);
                }
            }
        }

        for (const FString& Name : Names)
        {
            FUSDValue Value;
            if (ComposeField(Opinions, Name, Value))
            {
                FUSDField& Field = OutSpec.Fields.Emplace();
                Field.Name  = Name;
                Field.Value = ::Move(Value);
            }
        }
    }

    // A composed list of paths, each mapped from its node's namespace into the stage's; those an arc can't map are dropped with a warning
    TArray<FString> ComposePaths(const TArray<FUSDIndexNode>& Nodes, const TArray<FUSDOpinion>& Opinions, const CHAR_T* FieldName, const FString& Owner)
    {
        TArray<FUSDListItem> Mapped;
        for (int32 Index = Opinions.Size() - 1; Index >= 0; --Index)
        {
            const FUSDValue* ListOp = USD::FindField(*Opinions[Index].Spec, FieldName);
            if (!ListOp || ListOp->Type != EUSDValueType::PathListOp)
            {
                continue;
            }

            FUSDValue MappedOp = *ListOp;
            DetachChildren(MappedOp);
            for (FUSDValue& Part : *MappedOp.Children)
            {
                TArray<FString> Paths;
                for (const FString& Path : Part.Strings)
                {
                    FString StagePath;
                    if (MapToStage(Nodes, Opinions[Index].Node, Path, StagePath))
                    {
                        Paths.Add(StagePath);
                    }
                    else
                    {
                        Warn(FString::Printf(TEXT("%s names %s, which its reference doesn't reach, so it's dropped"), *Owner, *Path));
                    }
                }

                Part.Strings = ::Move(Paths);
            }

            ApplyListOp(Mapped, MappedOp, Opinions[Index].Layer);
        }

        TArray<FString> Result;
        for (const FUSDListItem& Item : Mapped)
        {
            Result.Add(Item.Key);
        }

        return Result;
    }

    // A property as UsdStage::Flatten writes it: its metadata resolved, a spline or the time samples of the strongest opinion with a value,
    // the strongest default, and connections or targets mapped into the stage
    void ComposeProperty(const TArray<FUSDIndexNode>& Nodes, const TArray<FUSDOpinion>& PrimOpinions, const FString& StagePrimPath, const FString& Name)
    {
        TArray<FUSDOpinion> Opinions;
        for (const FUSDOpinion& PrimOpinion : PrimOpinions)
        {
            const FString Path = PrimOpinion.Spec->Path + TEXT(".") + Name;
            if (const FUSDSpec* Spec = USD::FindSpec(*Layers[PrimOpinion.Layer], Path))
            {
                FUSDOpinion Opinion = PrimOpinion;
                Opinion.Spec = Spec;
                Opinions.Add(Opinion);
            }
        }

        if (Opinions.IsEmpty())
        {
            return;
        }

        const FString     PropertyPath = StagePrimPath + TEXT(".") + Name;
        const EUSDSpecType Type        = Opinions[0].Spec->Type;
        Stage.SpecIndices.Add(PropertyPath, Stage.Specs.Size());
        FUSDSpec& Spec = Stage.Specs.Emplace();
        Spec.Path = PropertyPath;
        Spec.Type = Type;

        FUSDValue TypeName;
        if (ComposeField(Opinions, FString(TEXT("typeName")), TypeName))
        {
            Spec.Fields.Add({ FString(TEXT("typeName")), TypeName });
        }

        ComposeMetadata(Opinions, Spec);
        const bool bTimeCodes = !TypeName.Strings.IsEmpty() && IsTimeCodeType(TypeName.Strings[0]);
        if (Type == EUSDSpecType::Attribute)
        {
            for (const FUSDOpinion& Opinion : Opinions)
            {
                const FUSDValue* Samples = USD::FindField(*Opinion.Spec, TEXT("timeSamples"));
                const FUSDValue* Spline  = USD::FindField(*Opinion.Spec, TEXT("spline"));
                if (Samples)
                {
                    FUSDValue Moved = OffsetTimeSamples(*Samples, Opinion.Offset, Opinion.Scale, bTimeCodes);
                    AnchorAssetPaths(Moved, LayerPaths[Opinion.Layer]);
                    Spec.Fields.Add({ FString(TEXT("timeSamples")), ::Move(Moved) });
                }
                else if (Spline)
                {
                    Spec.Fields.Add({ FString(TEXT("spline")), OffsetSpline(*Spline, Opinion.Offset, Opinion.Scale) });
                }

                if (Samples || Spline || USD::FindField(*Opinion.Spec, TEXT("default")))
                {
                    break;
                }
            }

            for (const FUSDOpinion& Opinion : Opinions)
            {
                if (const FUSDValue* Default = USD::FindField(*Opinion.Spec, TEXT("default")))
                {
                    FUSDValue Value = *Default;
                    AnchorAssetPaths(Value, LayerPaths[Opinion.Layer]);
                    if (bTimeCodes)
                    {
                        OffsetTimeCodes(Value, Opinion.Offset, Opinion.Scale);
                    }

                    Spec.Fields.Add({ FString(TEXT("default")), ::Move(Value) });
                    break;
                }
            }
        }

        const CHAR_T* ListField = Type == EUSDSpecType::Attribute ? TEXT("connectionPaths") : TEXT("targetPaths");
        const TArray<FString> Targets = ComposePaths(Nodes, Opinions, ListField, PropertyPath);
        if (!Targets.IsEmpty())
        {
            FUSDValue ListOp = MakeListOp(EUSDValueType::PathListOp);
            ListOp.Data[0] = 1;
            (*ListOp.Children)[static_cast<int32>(EUSDListOpPart::Explicit)].Strings = Targets;
            Stage.Specs.Last().Fields.Add({ FString(ListField), ::Move(ListOp) });
            for (const FString& Target : Targets)
            {
                const FString TargetPath = PropertyPath + TEXT("[") + Target + TEXT("]");
                if (!Stage.SpecIndices.Find(TargetPath))
                {
                    Stage.SpecIndices.Add(TargetPath, Stage.Specs.Size());
                    FUSDSpec& TargetSpec = Stage.Specs.Emplace();
                    TargetSpec.Path = TargetPath;
                    TargetSpec.Type = Type == EUSDSpecType::Attribute ? EUSDSpecType::Connection : EUSDSpecType::RelationshipTarget;
                }
            }
        }
    }

    // A prim at its place in the stage from its index: its fields, properties and children, the children's indexes derived from its own
    bool ComposePrim(TArray<FUSDIndexNode>&& Nodes, const FString& StagePath, int32 Depth)
    {
        TArray<int32> Order;
        if (!ExpandIndex(Nodes, Depth, Order))
        {
            return false;
        }

        TArray<FUSDOpinion> Opinions;
        for (int32 NodeIndex : Order)
        {
            GetSiteSpecs(Nodes[NodeIndex], Nodes[NodeIndex].Path, Opinions, NodeIndex);
        }

        if (Opinions.IsEmpty())
        {
            return true;
        }

        const int32 SpecIndex = Stage.Specs.Size();
        Stage.SpecIndices.Add(StagePath, SpecIndex);
        {
            FUSDSpec& Spec = Stage.Specs.Emplace();
            Spec.Path = StagePath;
            Spec.Type = EUSDSpecType::Prim;

            uint8 Specifier = static_cast<uint8>(EUSDSpecifier::Over);
            for (const FUSDOpinion& Opinion : Opinions)
            {
                const FUSDValue* Value = USD::FindField(*Opinion.Spec, TEXT("specifier"));
                if (Value && !Value->Data.IsEmpty() && Value->Data[0] != static_cast<uint8>(EUSDSpecifier::Over))
                {
                    Specifier = Value->Data[0];
                    break;
                }
            }

            Spec.Fields.Add({ FString(TEXT("specifier")), MakeEnum(EUSDValueType::Specifier, Specifier) });
            for (const FUSDOpinion& Opinion : Opinions)
            {
                const FUSDValue* TypeName = USD::FindField(*Opinion.Spec, TEXT("typeName"));
                if (TypeName && !TypeName->Strings.IsEmpty() && !TypeName->Strings[0].IsEmpty())
                {
                    Spec.Fields.Add({ FString(TEXT("typeName")), *TypeName });
                    break;
                }
            }

            ComposeMetadata(Opinions, Spec);
        }

        // Properties as UsdPrim lists them: in dictionary order, then moved by the prim's property order
        TArray<FUSDListItem> PropertyNames;
        ComposeNames(Nodes, Order, FString(), TEXT("properties"), TEXT("propertyOrder"), PropertyNames);
        PropertyNames.SortWithPredicate([](const FUSDListItem& Left, const FUSDListItem& Right)
        {
            return IsDictionaryLess(std::string(StringCast<char>(*Left.Key).Get()), std::string(StringCast<char>(*Right.Key).Get()));
        });

        if (const FUSDValue* PropertyOrder = USD::FindField(Stage.Specs[SpecIndex], TEXT("propertyOrder")))
        {
            int32 Rest = 0;
            for (const FString& Name : PropertyOrder->Strings)
            {
                const int32 Found = FindListItem(PropertyNames, Name);
                if (Found >= Rest)
                {
                    FUSDListItem Item = ::Move(PropertyNames[Found]);
                    PropertyNames.RemoveAt(Found);
                    PropertyNames.Insert(Rest++, ::Move(Item));
                }
            }
        }

        if (!PropertyNames.IsEmpty())
        {
            FUSDValue Names = MakeValue(EUSDValueType::TokenVector);
            for (const FUSDListItem& Name : PropertyNames)
            {
                Names.Strings.Add(Name.Key);
            }

            Stage.Specs[SpecIndex].Fields.Add({ FString(TEXT("properties")), ::Move(Names) });
            for (const FUSDListItem& Name : PropertyNames)
            {
                ComposeProperty(Nodes, Opinions, StagePath, Name.Key);
            }
        }

        // An inactive prim's children aren't composed, as OpenUSD doesn't compose them
        const FUSDSpec*  Composed = &Stage.Specs[SpecIndex];
        const FUSDValue* Active   = USD::FindField(*Composed, TEXT("active"));
        if (Active && !Active->Data.IsEmpty() && Active->Data[0] == 0)
        {
            return true;
        }

        return ComposeChildren(Nodes, Order, SpecIndex, StagePath, Depth);
    }

    bool ComposeChildren(const TArray<FUSDIndexNode>& Nodes, const TArray<int32>& Order, int32 SpecIndex, const FString& StagePath, int32 Depth)
    {
        TArray<FUSDListItem> ChildNames;
        ComposeNames(Nodes, Order, FString(), TEXT("primChildren"), TEXT("primOrder"), ChildNames);
        if (ChildNames.IsEmpty())
        {
            return true;
        }

        FUSDValue Names = MakeValue(EUSDValueType::TokenVector);
        for (const FUSDListItem& Name : ChildNames)
        {
            Names.Strings.Add(Name.Key);
        }

        Stage.Specs[SpecIndex].Fields.Add({ FString(TEXT("primChildren")), ::Move(Names) });
        for (const FUSDListItem& Name : ChildNames)
        {
            TArray<FUSDIndexNode> ChildNodes;
            for (const FUSDIndexNode& Node : Nodes)
            {
                FUSDIndexNode& Child = ChildNodes.Emplace();
                Child = Node;
                Child.Path = GetChildPath(Node.Path, Name.Key);
                Child.bArcsDone = false;
                Child.VariantSetsDone.Clear();
            }

            if (!ComposePrim(::Move(ChildNodes), GetChildPath(StagePath, Name.Key), Depth + 1))
            {
                return false;
            }
        }

        return true;
    }

    FUSDLayer&       Stage;
    TArray<FString>& Warnings;
    FString          Error;

    TArray<FUSDSite>               SitesBuilding;
    TArray<FString>                LayerPaths;
    TArray<TSharedPtr<FUSDLayer>>  Layers;
    TMap<FString, int32>           LayerIndices;
    TArray<TArray<FUSDStackLayer>> Stacks;
    TMap<int32, int32>             StackIndices;
};

bool FUSDComposer::Compose(const FString& RootPath, FString& OutError)
{
    Stage = FUSDLayer();
    const int32 RootLayer = LoadLayer(RootPath);
    if (RootLayer < 0)
    {
        OutError = Warnings.IsEmpty() ? FString(TEXT("the root layer can't be read")) : Warnings.Last();
        return false;
    }

    // The stage's metadata is the root layer's, without what composition uses up
    Stage.SpecIndices.Add(FString(TEXT("/")), 0);
    FUSDSpec& PseudoRoot = Stage.Specs.Emplace();
    PseudoRoot.Path = FString(TEXT("/"));
    PseudoRoot.Type = EUSDSpecType::PseudoRoot;
    if (const FUSDSpec* RootSpec = USD::FindSpec(*Layers[RootLayer], FString(TEXT("/"))))
    {
        for (const FUSDField& Field : RootSpec->Fields)
        {
            if (!IsCompositionField(Field.Name) && Field.Name != TEXT("subLayers") && Field.Name != TEXT("subLayerOffsets"))
            {
                PseudoRoot.Fields.Add(Field);
            }
        }
    }

    TArray<FUSDIndexNode> Nodes;
    FUSDIndexNode& Root = Nodes.Emplace();
    Root.Stack     = GetLayerStack(RootLayer);
    Root.Path      = FString(TEXT("/"));
    Root.bArcsDone = true;

    TArray<int32> Order = { 0 };
    if (!ComposeChildren(Nodes, Order, 0, FString(TEXT("/")), 1))
    {
        OutError = Error;
        return false;
    }

    AddRequiredFields(Stage);
    return true;
}

bool USD::Compose(const FString& RootPath, FUSDLayer& OutStage, TArray<FString>& OutWarnings, FString& OutError)
{
    FUSDComposer Composer(OutStage, OutWarnings);
    return Composer.Compose(RootPath, OutError);
}
