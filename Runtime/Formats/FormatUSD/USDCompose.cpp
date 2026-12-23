#include "Core/Filesystem/File.h"
#include "Core/Containers/Set.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Math/Math.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Tasks/TaskGraph.h"
#include "Core/Tasks/Tasks.h"
#include "FormatMaterialX/MaterialX.h"
#include "FormatUSD/USDPathExpression.h"
#include "FormatUSD/USDSchemas.h"
#include "FormatUSD/USDValues.h"
#include "FormatUSD/USDVariableExpression.h"

#include <cmath>
#include <limits>
#include <string>

// Composition as OpenUSD's Pcp does it, flattened as UsdStage::Flatten writes a stage: layer stacks of sublayers, prim indexes built by
// Pcp's tasks (references, payloads, inherits, specializes, implied classes and variants with their fallbacks) into node graphs in Pcp's
// strength order, namespace mapped by Pcp's map functions, list ops as SdfListOp applies them, and names composed weakest first as
// PcpComposeSiteChildNames does (Apache 2.0 modified, Copyright Pixar, see LICENSE-OpenUSD.md)

static constexpr int32 MAX_INDEX_NODES = 4096;

// More clips than a clip template can reasonably mean, each of which is looked for on disk
static constexpr double MAX_TEMPLATE_CLIPS = 100000;

// Lists longer than this are searched through a set, as a prim can have a hundred thousand children
static constexpr int32 MAX_SEARCHED_ITEMS = 64;

// In Pcp's strength order, which sibling nodes are sorted by first
enum class EUSDArc : uint8
{
    Root       = 0,
    Inherit    = 1,
    Variant    = 2,
    Relocate   = 3,
    Reference  = 4,
    Payload    = 5,
    Specialize = 6,
};

struct FUSDStackLayer
{
    int32  Layer  = 0;
    double Offset = 0.0;
    double Scale  = 1.0;
};

// One opinion of a prim or property: a spec in one layer of one node, and how its times become the stage's
struct FUSDOpinion
{
    const FUSDSpec* Spec = nullptr;
    int32  Node       = 0;
    int32  Stack      = 0;
    int32  Layer      = 0;
    int32  StackLayer = 0;
    double Offset = 0.0;
    double Scale  = 1.0;
};

// An item of a composed list op, with the layer that authored it, which anchors its asset path and offsets its times
struct FUSDListItem
{
    FString   Key;
    FUSDValue Value;
    int32     Layer = 0;
};

// A value clip set's mapping from stage time to the time inside its clips, the first of two mappings at one stage time moved just
// before it and marked as a jump
struct FUSDTimeMapping
{
    double External = 0.0;
    double Internal = 0.0;
    bool   bJump    = false;
};

// One clip of a set: its layer, or -1 when it can't be read, and the stage times it's active over
struct FUSDClip
{
    int32  Layer             = -1;
    double AuthoredStartTime = 0.0;
    double StartTime         = 0.0;
    double EndTime           = 0.0;
};

// A clip set as Usd_ClipSet holds it: where it's anchored (a layer of a layer stack, at a prim whose descendants it reaches too), the
// prim in its clips that stands for that prim, its clips in time order, its time mapping and its manifest of the attributes it gives
struct FUSDClipSet
{
    int32   SourceStack      = 0;
    FString SourcePrimPath;
    int32   AnchorStackLayer = 0;
    FString ClipPrimPath;

    TArray<FUSDClip>        Clips;
    TArray<FUSDTimeMapping> Times;
    int32                   ManifestLayer = -1;
    TSharedPtr<FUSDLayer>   GeneratedManifest;
    bool                    bInterpolateMissing = false;
};

static bool IsClassBasedArc(EUSDArc Arc)
{
    return Arc == EUSDArc::Inherit || Arc == EUSDArc::Specialize;
}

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

// A path's elements as SdfPath counts them: prim names, variant selections, properties and targets each one element
static int32 CountPathElements(const FString& Path, bool bVariants = true)
{
    int32 Count     = 0;
    bool  bInName   = false;
    for (int32 Index = 1; Index < Path.Length(); ++Index)
    {
        const CHAR_T Character = Path[Index];
        if (Character == '/')
        {
            bInName = false;
        }
        else if (Character == '{')
        {
            Count  += bVariants ? 1 : 0;
            bInName = false;
            const int32 Close = Path.FindChar('}', Index);
            Index = Close < 0 ? Path.Length() : Close;
        }
        else if (Character == '[')
        {
            ++Count;
            bInName = false;
            int32 Depth = 0;
            for (; Index < Path.Length(); ++Index)
            {
                Depth += Path[Index] == '[' ? 1 : Path[Index] == ']' ? -1 : 0;
                if (Depth == 0)
                {
                    break;
                }
            }
        }
        else if (Character == '.')
        {
            ++Count;
            bInName = true;
        }
        else if (!bInName)
        {
            ++Count;
            bInName = true;
        }
    }

    return Count;
}

static int32 CountNonVariantElements(const FString& Path)
{
    return CountPathElements(Path, false);
}

static bool HasPathPrefix(const FString& Path, const FString& Prefix)
{
    return !Path.IsEmpty() && !Prefix.IsEmpty() && IsNamespacePrefix(Prefix, Path);
}

static bool IsVariantSelectionPath(const FString& Path)
{
    return Path.EndsWith(TEXT("}"));
}

static bool ContainsVariantSelection(const FString& Path)
{
    return Path.FindChar('{') >= 0;
}

// Whether a reference, a payload or a class arc can name a path: a prim's, outside every variant
static bool IsClassOrArcTarget(const FString& Path)
{
    return Path != TEXT("/") && !ContainsVariantSelection(Path) && IsValidPath(Path, true);
}

static bool IsRootPrimPath(const FString& Path)
{
    if (Path.Length() < 2 || Path[0] != '/')
    {
        return false;
    }

    for (int32 Index = 1; Index < Path.Length(); ++Index)
    {
        if (Path[Index] == '/' || Path[Index] == '{' || Path[Index] == '.' || Path[Index] == '[')
        {
            return false;
        }
    }

    return true;
}

// SdfPath::GetParentPath: a variant selection's parent is its prim, a variant selection's child's parent the variant selection
static FString GetParentPath(const FString& Path)
{
    if (Path.Length() < 2)
    {
        return FString();
    }

    const int32 Last = Path.Length() - 1;
    if (Path[Last] == '}' || Path[Last] == ']')
    {
        const CHAR_T Open  = Path[Last] == '}' ? '{' : '[';
        const CHAR_T Close = Path[Last];
        int32 Depth = 0;
        for (int32 Index = Last; Index >= 0; --Index)
        {
            Depth += Path[Index] == Close ? 1 : Path[Index] == Open ? -1 : 0;
            if (Depth == 0)
            {
                return Path.SubString(0, Index);
            }
        }

        return FString();
    }

    for (int32 Index = Last; Index >= 0; --Index)
    {
        const CHAR_T Character = Path[Index];
        if (Character == '/')
        {
            return Index == 0 ? FString(TEXT("/")) : Path.SubString(0, Index);
        }

        if (Character == '}' || Character == ']')
        {
            return Path.SubString(0, Index + 1);
        }

        if (Character == '.')
        {
            return Path.SubString(0, Index);
        }
    }

    return FString();
}

// The last element's name, empty for the absolute root and for a variant selection
static FString GetPathName(const FString& Path)
{
    for (int32 Index = Path.Length() - 1; Index >= 0; --Index)
    {
        const CHAR_T Character = Path[Index];
        if (Character == '/' || Character == '.' || Character == '}' || Character == ']')
        {
            return Character == '}' && Index == Path.Length() - 1 ? FString() : Path.SubString(Index + 1, Path.Length() - Index - 1);
        }
    }

    return FString();
}

// SdfPath::GetPrimPath for a prim or variant selection path: the variant selections at its end stripped
static FString GetPrimPath(const FString& Path)
{
    FString Result = Path;
    while (IsVariantSelectionPath(Result))
    {
        Result = GetParentPath(Result);
    }

    return Result;
}

static FString AppendVariantSelection(const FString& Path, const FString& SetName, const FString& Selection)
{
    return Path + TEXT("{") + SetName + TEXT("=") + Selection + TEXT("}");
}

// A variant selection path's set and selection
static void GetVariantSelection(const FString& Path, FString& OutSet, FString& OutSelection)
{
    const int32 Open   = Path.FindLast(TEXT("{"));
    const int32 Equals = Open >= 0 ? Path.FindChar('=', Open) : -1;
    OutSet       = Open >= 0 && Equals > Open ? Path.SubString(Open + 1, Equals - Open - 1) : FString();
    OutSelection = Equals >= 0 ? Path.SubString(Equals + 1, Path.Length() - Equals - 2) : FString();
}

// A source path and the target it maps to, or none for a block that keeps it from mapping
struct FUSDPathPair
{
    FString Source;
    FString Target;
    int32   SourceCount = 0;
    int32   TargetCount = 0;
};

static FUSDPathPair MakePathPair(const FString& Source, const FString& Target)
{
    return { Source, Target, CountPathElements(Source), Target.IsEmpty() ? 0 : CountPathElements(Target) };
}

static bool IsPathPairLess(const FUSDPathPair& Left, const FUSDPathPair& Right)
{
    if (Left.SourceCount != Right.SourceCount)
    {
        return Left.SourceCount < Right.SourceCount;
    }

    const int32 Order = Left.Source.Compare(Right.Source);
    return Order < 0 || (Order == 0 && Left.Target.Compare(Right.Target) < 0);
}

// PcpMapFunction: paths mapped from a node's namespace to its parent's by the longest matching source, refused where the mapping
// wouldn't map back one to one, with the root identity mapping every other path to itself
class FUSDMapFunction
{
public:
    static FUSDMapFunction Identity()
    {
        FUSDMapFunction Function;
        Function.bRootIdentity = true;
        return Function;
    }

    // As PcpMapFunction::Create makes one: sorted by source length, redundant pairs removed and the root identity kept apart
    static FUSDMapFunction Create(TArray<FUSDPathPair>&& InPairs)
    {
        FUSDMapFunction Function;
        Function.Pairs = ::Move(InPairs);
        Function.Pairs.SortWithPredicate(IsPathPairLess);
        Function.Canonicalize();
        return Function;
    }

    static FUSDMapFunction Create(const FString& Source, const FString& Target)
    {
        TArray<FUSDPathPair> Pairs;
        Pairs.Add(MakePathPair(Source, Target));
        return Create(::Move(Pairs));
    }

    // PcpMapFunction::ImpliedClass: the class arc carried across the transfer, both its source and its target, and the paths under its
    // target the transfer maps elsewhere
    static FUSDMapFunction ImpliedClass(const FUSDMapFunction& InTransfer, const FUSDMapFunction& InClassArc)
    {
        if (InTransfer.IsIdentity() || InClassArc.IsIdentity())
        {
            return InClassArc;
        }

        const FUSDMapFunction Transfer = InTransfer.Normalized();
        const FUSDMapFunction ClassArc = InClassArc.Normalized();
        TArray<FUSDPathPair> Result;
        Result.Add(MakePathPair(FString(TEXT("/")), FString(TEXT("/"))));
        for (const FUSDPathPair& Pair : ClassArc.Pairs)
        {
            const FString Source = Transfer.Map(Pair.Source, false);
            if (!Source.IsEmpty())
            {
                Result.Add(MakePathPair(Source, Transfer.Map(Pair.Target, false)));
            }
        }

        for (const FUSDPathPair& TransferPair : Transfer.Pairs)
        {
            for (const FUSDPathPair& ClassPair : ClassArc.Pairs)
            {
                if (ClassPair.Target.IsEmpty() || TransferPair.Source == ClassPair.Target || !HasPathPrefix(TransferPair.Source, ClassPair.Target))
                {
                    continue;
                }

                const FString NewSource = ReplacePrefix(TransferPair.Source, ClassPair.Target, ClassPair.Source);
                if (ClassArc.Map(NewSource, false) != TransferPair.Source)
                {
                    continue;
                }

                const FString ResultSource = Transfer.Map(NewSource, false);
                if (!ResultSource.IsEmpty())
                {
                    Result.Add(MakePathPair(ResultSource, TransferPair.Target));
                }
            }
        }

        FUSDMapFunction Function = Create(::Move(Result));
        Function.bRootIdentity = true;
        return Function;
    }

    // PcpMapFunction::DeferredComposition: a function whose compositions apply it in turn rather than merging its pairs, as relocates are
    static FUSDMapFunction Deferred(const FUSDMapFunction& Function)
    {
        if (Function.IsIdentity())
        {
            return Function;
        }

        FUSDMapFunction Result;
        Result.Parts.Add(MakeSharedPtr<FUSDMapFunction>(Function));
        return Result;
    }

    bool IsIdentity() const
    {
        if (!Parts.IsEmpty())
        {
            for (const TSharedPtr<FUSDMapFunction>& Part : Parts)
            {
                if (!Part->IsIdentity())
                {
                    return false;
                }
            }

            return true;
        }

        return bRootIdentity && Pairs.IsEmpty();
    }

    bool HasRootIdentity() const
    {
        if (!Parts.IsEmpty())
        {
            for (const TSharedPtr<FUSDMapFunction>& Part : Parts)
            {
                if (!Part->HasRootIdentity())
                {
                    return false;
                }
            }

            return true;
        }

        return bRootIdentity;
    }

    // The parts of a deferred composition merged into one function, outermost applied last
    FUSDMapFunction Normalized() const
    {
        if (Parts.IsEmpty())
        {
            return *this;
        }

        FUSDMapFunction Result = Parts.Last()->Normalized();
        for (int32 Index = Parts.Size() - 2; Index >= 0; --Index)
        {
            Result = Parts[Index]->Normalized().ComposePairs(Result);
        }

        return Result;
    }

    FString MapSourceToTarget(const FString& Path) const
    {
        return Map(Path, false);
    }

    FString MapTargetToSource(const FString& Path) const
    {
        return Map(Path, true);
    }

    FUSDMapFunction AddRootIdentity() const
    {
        if (HasRootIdentity())
        {
            return *this;
        }

        TArray<FUSDPathPair> All = Normalized().Pairs;
        All.Add(MakePathPair(FString(TEXT("/")), FString(TEXT("/"))));
        return Create(::Move(All));
    }

    // This function applied after Inner, merged into one, or kept apart when either is deferred
    FUSDMapFunction Compose(const FUSDMapFunction& Inner) const
    {
        if (IsIdentity())
        {
            return Inner;
        }

        if (Inner.IsIdentity())
        {
            return *this;
        }

        if (Parts.IsEmpty() && Inner.Parts.IsEmpty())
        {
            return ComposePairs(Inner);
        }

        FUSDMapFunction Result;
        for (const FUSDMapFunction* Function : { this, &Inner })
        {
            if (Function->Parts.IsEmpty())
            {
                Result.Parts.Add(MakeSharedPtr<FUSDMapFunction>(*Function));
            }
            else
            {
                Result.Parts.Append(Function->Parts);
            }
        }

        return Result;
    }

    FUSDMapFunction GetInverse() const
    {
        if (!Parts.IsEmpty())
        {
            FUSDMapFunction Inverse;
            for (int32 Index = Parts.Size() - 1; Index >= 0; --Index)
            {
                Inverse.Parts.Add(MakeSharedPtr<FUSDMapFunction>(Parts[Index]->GetInverse()));
            }

            return Inverse;
        }

        FUSDMapFunction Inverse;
        Inverse.bRootIdentity = bRootIdentity;
        for (const FUSDPathPair& Pair : Pairs)
        {
            Inverse.Pairs.Add(MakePathPair(Pair.Target, Pair.Source));
        }

        Inverse.Pairs.SortWithPredicate(IsPathPairLess);
        return Inverse;
    }

    bool operator==(const FUSDMapFunction& Other) const
    {
        const FUSDMapFunction A = Normalized();
        const FUSDMapFunction B = Other.Normalized();
        if (A.bRootIdentity != B.bRootIdentity || A.Pairs.Size() != B.Pairs.Size())
        {
            return false;
        }

        for (int32 Index = 0; Index < A.Pairs.Size(); ++Index)
        {
            if (A.Pairs[Index].Source != B.Pairs[Index].Source || A.Pairs[Index].Target != B.Pairs[Index].Target)
            {
                return false;
            }
        }

        return true;
    }

private:
    // _ComposePathPairs: Inner's targets mapped on by this one, and this one's sources mapped back through Inner
    FUSDMapFunction ComposePairs(const FUSDMapFunction& Inner) const
    {
        TArray<FUSDPathPair> Result;
        if (bRootIdentity && Inner.bRootIdentity)
        {
            Result.Add(MakePathPair(FString(TEXT("/")), FString(TEXT("/"))));
        }

        for (const FUSDPathPair& Pair : Inner.Pairs)
        {
            Result.Add(MakePathPair(Pair.Source, Map(Pair.Target, false)));
        }

        for (const FUSDPathPair& Pair : Pairs)
        {
            const FString Source = Inner.Map(Pair.Source, true);
            if (Source.IsEmpty())
            {
                continue;
            }

            bool bMapped = false;
            for (const FUSDPathPair& InnerPair : Inner.Pairs)
            {
                bMapped = bMapped || InnerPair.Source == Source;
            }

            if (!bMapped)
            {
                Result.Add(MakePathPair(Source, Pair.Target));
            }
        }

        return Create(::Move(Result));
    }

    // A deferred composition maps through its parts in turn, the innermost first, or the outermost first going back
    FString Map(const FString& Path, bool bInvert) const
    {
        if (Path.IsEmpty())
        {
            return FString();
        }

        if (!Parts.IsEmpty())
        {
            FString Result = Path;
            for (int32 Step = 0; Step < Parts.Size() && !Result.IsEmpty(); ++Step)
            {
                Result = Parts[bInvert ? Step : Parts.Size() - 1 - Step]->Map(Result, bInvert);
            }

            return Result;
        }

        const int32 Best = bInvert ? FindBestTarget(Path, 0) : FindBestSource(Path, CountPathElements(Path), 0);
        FString Result;
        if (Best < 0)
        {
            Result = bRootIdentity ? Path : FString();
        }
        else if (bInvert)
        {
            Result = ReplacePrefix(Path, Pairs[Best].Target, Pairs[Best].Source);
        }
        else if (!Pairs[Best].Target.IsEmpty())
        {
            Result = ReplacePrefix(Path, Pairs[Best].Source, Pairs[Best].Target);
        }

        if (Result.IsEmpty() || HasBetterTargetMatch(Result, Best, bInvert))
        {
            return FString();
        }

        return Result;
    }

    // The pair with the longest source that's a prefix of Path, among those at least MinCount long
    int32 FindBestSource(const FString& Path, int32 PathCount, int32 MinCount) const
    {
        for (int32 Index = Pairs.Size() - 1; Index >= 0; --Index)
        {
            const FUSDPathPair& Pair = Pairs[Index];
            if (Pair.SourceCount > PathCount)
            {
                continue;
            }

            if (Pair.SourceCount < MinCount)
            {
                return -1;
            }

            if (HasPathPrefix(Path, Pair.Source))
            {
                return Index;
            }
        }

        return -1;
    }

    int32 FindBestTarget(const FString& Path, int32 MinCount) const
    {
        int32 Best      = -1;
        int32 BestCount = MinCount;
        for (int32 Index = 0; Index < Pairs.Size(); ++Index)
        {
            const FUSDPathPair& Pair = Pairs[Index];
            if (!Pair.Target.IsEmpty() && Pair.TargetCount >= BestCount && HasPathPrefix(Path, Pair.Target))
            {
                BestCount = Pair.TargetCount;
                Best      = Index;
            }
        }

        return Best;
    }

    // Another pair would map the result back somewhere else, so the mapping isn't one to one
    bool HasBetterTargetMatch(const FString& TargetPath, int32 BestSource, bool bInvert) const
    {
        const int32 MinCount = BestSource < 0 ? 0 : bInvert ? Pairs[BestSource].SourceCount : Pairs[BestSource].TargetCount;
        const int32 Better   = bInvert ? FindBestSource(TargetPath, CountPathElements(TargetPath), MinCount) : FindBestTarget(TargetPath, MinCount);
        return Better >= 0 && Better != BestSource;
    }

    bool IsRedundant(int32 EntryIndex) const
    {
        const FUSDPathPair& Entry        = Pairs[EntryIndex];
        const FString       SourceParent = GetParentPath(Entry.Source);
        const int32         Best         = FindBestSource(SourceParent, CountPathElements(SourceParent), 0);

        // A block is redundant when the path wouldn't map without it
        if (Entry.Target.IsEmpty())
        {
            if (Best < 0 || Pairs[Best].Target.IsEmpty())
            {
                return true;
            }

            return HasBetterTargetMatch(ReplacePrefix(Entry.Source, Pairs[Best].Source, Pairs[Best].Target), Best, false);
        }

        if (GetPathName(Entry.Source) != GetPathName(Entry.Target) || Best < 0 || Pairs[Best].Target.IsEmpty())
        {
            return false;
        }

        const FUSDPathPair& Ancestor = Pairs[Best];
        if (Ancestor.Source == TEXT("/") && Ancestor.Target == TEXT("/") && Entry.Source == Entry.Target)
        {
            return true;
        }

        if (Entry.TargetCount - Ancestor.TargetCount != Entry.SourceCount - Ancestor.SourceCount)
        {
            return false;
        }

        FString SourcePath = SourceParent;
        FString TargetPath = GetParentPath(Entry.Target);
        while (SourcePath != Ancestor.Source)
        {
            if (SourcePath.IsEmpty() || GetPathName(SourcePath) != GetPathName(TargetPath))
            {
                return false;
            }

            SourcePath = GetParentPath(SourcePath);
            TargetPath = GetParentPath(TargetPath);
        }

        return Ancestor.Target == TargetPath && !HasBetterTargetMatch(GetParentPath(Entry.Target), Best, false);
    }

    void Canonicalize()
    {
        for (int32 Index = 0; Index < Pairs.Size();)
        {
            if (IsRedundant(Index))
            {
                Pairs.RemoveAt(Index);
            }
            else
            {
                ++Index;
            }
        }

        bRootIdentity = !Pairs.IsEmpty() && Pairs[0].Source == TEXT("/") && Pairs[0].Target == TEXT("/");
        if (bRootIdentity)
        {
            Pairs.RemoveAt(0);
        }
    }

    TArray<FUSDPathPair>                Pairs;
    bool                                bRootIdentity = false;
    TArray<TSharedPtr<FUSDMapFunction>> Parts;
};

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
    if (Order.IsEmpty() || InOutList.IsEmpty())
    {
        return;
    }

    // Where each ordered item is in the list and where the unordered ones after it end, both 0 for one that isn't there
    TMap<FString, TPair<int32, int32>> Runs;
    for (const FString& Key : Order)
    {
        Runs.Add(Key, TPair<int32, int32>(0, 0));
    }

    TArray<FUSDListItem> Items = ::Move(InOutList);
    InOutList.Clear();
    TPair<int32, int32>* Last = nullptr;
    for (int32 Index = 0; Index < Items.Size(); ++Index)
    {
        if (TPair<int32, int32>* Run = Runs.Find(Items[Index].Key))
        {
            Last        = Run;
            Last->First = Index;
        }

        if (Last)
        {
            Last->Second = Index + 1;
        }
        else
        {
            InOutList.Add(::Move(Items[Index]));
        }
    }

    for (const FString& Key : Order)
    {
        TPair<int32, int32>& Run = *Runs.Find(Key);
        for (int32 Index = Run.First; Index < Run.Second; ++Index)
        {
            InOutList.Add(::Move(Items[Index]));
        }

        // An item ordered twice goes where it's first
        Run.Second = Run.First;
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
        const int32      Count    = GetListItemCount(Explicit);
        TSet<FString>    Seen;
        for (int32 Index = 0; Index < Count; ++Index)
        {
            const FString Key = GetListItemKey(Explicit, Index);
            if (Count > MAX_SEARCHED_ITEMS ? !Seen.Contains(Key) : FindListItem(InOutList, Key) < 0)
            {
                InOutList.Add(MakeItem(Explicit, Index));
                if (Count > MAX_SEARCHED_ITEMS)
                {
                    Seen.Add(Key);
                }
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

    // An item a layer mentions again is credited to that layer, as Pcp's arc info is
    const FUSDValue& Added = ItemsOf(EUSDListOpPart::Added);
    for (int32 Index = 0; Index < GetListItemCount(Added); ++Index)
    {
        const int32 Found = FindListItem(InOutList, GetListItemKey(Added, Index));
        if (Found < 0)
        {
            InOutList.Add(MakeItem(Added, Index));
        }
        else
        {
            InOutList[Found].Layer = Layer;
        }
    }

    const FUSDValue& Prepended = ItemsOf(EUSDListOpPart::Prepended);
    for (int32 Index = GetListItemCount(Prepended) - 1; Index >= 0; --Index)
    {
        const int32 Found = FindListItem(InOutList, GetListItemKey(Prepended, Index));
        FUSDListItem Item = Found >= 0 ? ::Move(InOutList[Found]) : MakeItem(Prepended, Index);
        Item.Layer = Layer;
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
        Item.Layer = Layer;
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
        TEXT("connectionChildren"), TEXT("targetChildren"), TEXT("layerRelocates"), TEXT("clips"), TEXT("clipSets"),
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

// Value clips' ends of time and UsdTimeCode::SafeStep, which moves the first of two mappings at one stage time just before it
static constexpr double CLIP_TIMES_EARLIEST = -std::numeric_limits<double>::max();
static constexpr double CLIP_TIMES_LATEST   = std::numeric_limits<double>::max();
static constexpr double TIME_CODE_SAFE_STEP = std::numeric_limits<double>::epsilon() * 1e6 * 10.0 * 2.0;

// A clip set's definition as one node and then all of a prim's nodes compose it: where its asset paths are anchored, its order among the
// sets that layer stack names, and its info dictionary, stronger opinions over weaker
struct FUSDClipSetDefinition
{
    FString Name;
    bool    bAnchored  = false;
    int32   Stack      = 0;
    FString PrimPath;
    int32   StackLayer = 0;
    int32   Layer      = 0;
    int32   Order      = 0;
    TMap<FString, FUSDValue> Info;
};

static const FUSDValue* FindClipInfo(const FUSDClipSetDefinition& Definition, const CHAR_T* Key, EUSDValueType Type, bool bArray)
{
    const FUSDValue* Value = Definition.Info.Find(FString(Key));
    return Value && Value->Type == Type && Value->bArray == bArray ? Value : nullptr;
}

// A time between two mappings carried from one side of them to the other, as Usd_Clip translates times both ways
static double MapClipTime(double Time, double FromFirst, double FromSecond, double ToFirst, double ToSecond)
{
    if (FromFirst == FromSecond || Time == FromFirst)
    {
        return ToFirst;
    }

    if (Time == FromSecond)
    {
        return ToSecond;
    }

    return (ToSecond - ToFirst) / (FromSecond - FromFirst) * (Time - FromFirst) + ToFirst;
}

// The first of each pair of numbers, in order
static TArray<double> GetSortedTimes(const TArray<double>& Pairs)
{
    TArray<double> Times;
    Times.Reserve(Pairs.Size() / 2);
    for (int32 Index = 0; Index + 1 < Pairs.Size(); Index += 2)
    {
        Times.Add(Pairs[Index]);
    }

    Times.Sort();
    return Times;
}

static bool GetBracketingMappings(const TArray<FUSDTimeMapping>& Times, double Time, int32& OutFirst, int32& OutSecond)
{
    if (Times.Size() < 2)
    {
        return false;
    }

    if (Time <= Times[0].External)
    {
        OutFirst  = 0;
        OutSecond = 1;
    }
    else if (Time >= Times.Last().External)
    {
        OutFirst  = Times.Size() - 2;
        OutSecond = Times.Size() - 1;
    }
    else
    {
        OutSecond = 0;
        while (Times[OutSecond].External < Time)
        {
            ++OutSecond;
        }

        OutFirst = OutSecond - 1;
    }

    return true;
}

// A mapping's far end: after a jump, the stage time the jump moved its first mapping before
static double GetMappingEnd(const FUSDClipSet& Set, int32 Second)
{
    return Set.Times[Second].bJump && Second + 1 < Set.Times.Size() ? Set.Times[Second + 1].External : Set.Times[Second].External;
}

static double ToClipTime(const FUSDClipSet& Set, double Time)
{
    int32 First  = 0;
    int32 Second = 0;
    if (!GetBracketingMappings(Set.Times, Time, First, Second))
    {
        return Time;
    }

    return MapClipTime(Time, Set.Times[First].External, GetMappingEnd(Set, Second), Set.Times[First].Internal, Set.Times[Second].Internal);
}

static double ToStageTime(const FUSDClipSet& Set, double Time, int32 First, int32 Second)
{
    return MapClipTime(Time, Set.Times[First].Internal, Set.Times[Second].Internal, Set.Times[First].External, GetMappingEnd(Set, Second));
}

static FString ToClipPath(const FUSDClipSet& Set, const FString& Path)
{
    return Set.ClipPrimPath + Path.SubString(Set.SourcePrimPath.Length(), Path.Length() - Set.SourcePrimPath.Length());
}

// An attribute's time samples; a map of them that's empty is no opinion
static const FUSDValue* GetSpecSamples(const FUSDSpec& Spec)
{
    const FUSDValue* Samples = USD::FindField(Spec, TEXT("timeSamples"));
    return Samples && Samples->Type == EUSDValueType::TimeSamples && Samples->Children && !Samples->Children->IsEmpty() ? Samples : nullptr;
}

static const FUSDValue* GetLayerSamples(const FUSDLayer* Layer, const FString& Path)
{
    const FUSDSpec* Spec = Layer ? USD::FindSpec(*Layer, Path) : nullptr;
    return Spec ? GetSpecSamples(*Spec) : nullptr;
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

// Time samples moved by a layer offset, in time order, the last of those at one time kept as in SdfTimeSampleMap
static FUSDValue OffsetTimeSamples(const FUSDValue& Samples, double Offset, double Scale)
{
    TArray<double>    Times;
    TArray<FUSDValue> Values;
    Times.Reserve(Samples.Children->Size());
    Values.Reserve(Samples.Children->Size());
    for (int32 Index = 0; Index < Samples.Children->Size(); ++Index)
    {
        Times.Add(Offset + Scale * GetDouble(Samples, Index));
        Values.Add((*Samples.Children)[Index]);
    }

    SortByTime(Times, Values);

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

// A node of a prim index: a site, a prim's path in one layer stack, reached by an arc from its parent node
struct FUSDNode
{
    int32   Stack = 0;
    FString Path;
    EUSDArc Arc            = EUSDArc::Root;
    int32   Parent         = -1;
    int32   Origin         = -1;
    int32   NamespaceDepth = 0;
    int32   SiblingNum     = 0;

    /** @brief How paths, and with ParentOffset and Offset times, map into the parent's namespace and the root's */
    FUSDMapFunction MapToParent = FUSDMapFunction::Identity();
    FUSDMapFunction MapToRoot   = FUSDMapFunction::Identity();
    double ParentOffset = 0.0;
    double ParentScale  = 1.0;
    double Offset       = 0.0;
    double Scale        = 1.0;

    /** @brief In strength order */
    TArray<int32> Children;

    /** @brief The namespace depth from which the node can't contribute opinions, 0 for none */
    int32 RestrictionDepth = 0;
    bool  bInert           = false;
    bool  bCulled          = false;
    bool  bHasSpecs        = false;
    bool  bDueToAncestor   = false;

    /** @brief The node, or one above it, was added for this prim rather than carried down from an ancestor's index */
    bool  bDirect          = false;
};

struct FUSDGraph
{
    TArray<FUSDNode> Nodes;

    /** @brief The prim is an instance, so its descendants see only what its arcs bring */
    bool bInstanceable = false;
};

// The arc a new node is added with
struct FUSDArcDesc
{
    EUSDArc         Type = EUSDArc::Root;
    int32           Parent = -1;
    int32           Origin = -1;
    FUSDMapFunction MapToParent = FUSDMapFunction::Identity();
    double          Offset = 0.0;
    double          Scale  = 1.0;
    int32           NamespaceDepth = 0;
    int32           SiblingNum = 0;
};

// A prim index being built for a site that an arc of another one reaches, to carry the site's ancestral opinions
struct FUSDFrame
{
    FUSDFrame* Previous = nullptr;
    FString    RequestedPath;
    FUSDGraph* ParentGraph = nullptr;
    int32      ParentNode = -1;
    EUSDArc    ArcType = EUSDArc::Root;
    bool       bSkipDuplicateNodes = false;
};

// Walks from a node to its root and on through the frames that built its graph
class FUSDFrameIterator
{
public:
    FUSDFrameIterator(const FUSDGraph* InGraph, int32 InNode, const FUSDFrame* InFrame)
        : Graph(InGraph)
        , Node(InNode)
        , Frame(InFrame)
    {
    }

    void Next()
    {
        if (Graph->Nodes[Node].Arc != EUSDArc::Root)
        {
            Node = Graph->Nodes[Node].Parent;
        }
        else
        {
            NextFrame();
        }
    }

    void NextFrame()
    {
        if (Frame)
        {
            Graph = Frame->ParentGraph;
            Node  = Frame->ParentNode;
            Frame = Frame->Previous;
        }
        else
        {
            Node = -1;
        }
    }

    EUSDArc GetArcType() const
    {
        if (Graph->Nodes[Node].Arc != EUSDArc::Root)
        {
            return Graph->Nodes[Node].Arc;
        }

        return Frame ? Frame->ArcType : EUSDArc::Root;
    }

    bool IsValid() const
    {
        return Node >= 0;
    }

    int32 GetNode() const
    {
        return Node;
    }

    const FUSDGraph& GetGraph() const
    {
        return *Graph;
    }

    const FUSDFrame* GetFrame() const
    {
        return Frame;
    }

private:
    const FUSDGraph* Graph;
    int32            Node;
    const FUSDFrame* Frame;
};

static bool CanContributeSpecs(const FUSDNode& Node)
{
    return !Node.bInert && !Node.bCulled;
}

// Pcp records the depth a node stops contributing at when it's made inert or culled
static void RecordRestrictionDepth(FUSDNode& Node, bool bRestricted)
{
    if (!bRestricted && CanContributeSpecs(Node))
    {
        Node.RestrictionDepth = 0;
    }
    else if ((bRestricted || !CanContributeSpecs(Node)) && Node.RestrictionDepth == 0)
    {
        Node.RestrictionDepth = CountPathElements(Node.Path);
    }
}

static void SetInert(FUSDGraph& Graph, int32 NodeIndex, bool bInert)
{
    FUSDNode& Node = Graph.Nodes[NodeIndex];
    if (Node.bInert != bInert)
    {
        Node.bInert = bInert;
        RecordRestrictionDepth(Node, bInert);
    }
}

static void SetCulled(FUSDGraph& Graph, int32 NodeIndex, bool bCulled)
{
    FUSDNode& Node = Graph.Nodes[NodeIndex];
    if (Node.bCulled != bCulled)
    {
        Node.bCulled = bCulled;
        RecordRestrictionDepth(Node, bCulled);
    }
}

static void InertSubtree(FUSDGraph& Graph, int32 NodeIndex)
{
    SetInert(Graph, NodeIndex, true);
    const TArray<int32> Children = Graph.Nodes[NodeIndex].Children;
    for (int32 Child : Children)
    {
        InertSubtree(Graph, Child);
    }
}

static bool CanContributeAncestralOpinions(const FUSDNode& Node, const FString& AncestralPath)
{
    return Node.RestrictionDepth == 0 || Node.RestrictionDepth > CountPathElements(AncestralPath);
}

static int32 GetDepthBelowIntroduction(const FUSDGraph& Graph, int32 NodeIndex)
{
    const FUSDNode& Node = Graph.Nodes[NodeIndex];
    return Node.Parent < 0 ? 0 : CountNonVariantElements(Graph.Nodes[Node.Parent].Path) - Node.NamespaceDepth;
}

static FString GetPathAtIntroduction(const FUSDGraph& Graph, int32 NodeIndex)
{
    FString Path = Graph.Nodes[NodeIndex].Path;
    for (int32 Depth = GetDepthBelowIntroduction(Graph, NodeIndex); Depth > 0; --Depth)
    {
        Path = GetParentPath(GetPrimPath(Path));
    }

    return Path;
}

static bool IsPropagatedSpecializes(const FUSDGraph& Graph, int32 NodeIndex)
{
    const FUSDNode& Node = Graph.Nodes[NodeIndex];
    return Node.Arc == EUSDArc::Specialize && Node.Parent == 0 && Node.Origin >= 0 && Graph.Nodes[Node.Origin].Stack == Node.Stack &&
           Graph.Nodes[Node.Origin].Path == Node.Path;
}

// The copy of a specializes node at the root, which its implied classes hang under
static int32 GetPropagatedSpecializes(const FUSDGraph& Graph, int32 NodeIndex)
{
    if (Graph.Nodes[NodeIndex].Arc != EUSDArc::Specialize)
    {
        return -1;
    }

    const TArray<int32>& RootChildren = Graph.Nodes[0].Children;
    for (int32 Index = RootChildren.Size() - 1; Index >= 0; --Index)
    {
        const int32 Child = RootChildren[Index];
        if (Graph.Nodes[Child].Arc < EUSDArc::Specialize)
        {
            break;
        }

        if (Graph.Nodes[Child].Origin == NodeIndex && IsPropagatedSpecializes(Graph, Child))
        {
            return Child;
        }
    }

    return -1;
}

static bool HasClassBasedChild(const FUSDGraph& Graph, int32 NodeIndex)
{
    const int32 Propagated = GetPropagatedSpecializes(Graph, NodeIndex);
    for (int32 Child : Graph.Nodes[Propagated >= 0 ? Propagated : NodeIndex].Children)
    {
        if (IsClassBasedArc(Graph.Nodes[Child].Arc))
        {
            return true;
        }
    }

    return false;
}

static bool HasSpecializesInSubtree(const FUSDGraph& Graph, int32 NodeIndex)
{
    if (Graph.Nodes[NodeIndex].Arc == EUSDArc::Specialize)
    {
        return true;
    }

    for (int32 Child : Graph.Nodes[NodeIndex].Children)
    {
        if (HasSpecializesInSubtree(Graph, Child))
        {
            return true;
        }
    }

    return false;
}

// Pcp_FindStartingNodeOfClassHierarchy: the instance that inherits or specializes the class hierarchy a class-based node belongs to
static void FindClassHierarchyStart(const FUSDGraph& Graph, int32 NodeIndex, int32& OutInstance, int32& OutClass)
{
    OutInstance = NodeIndex;
    OutClass    = -1;
    if (IsPropagatedSpecializes(Graph, OutInstance))
    {
        OutInstance = Graph.Nodes[OutInstance].Origin;
    }

    const int32 Depth = GetDepthBelowIntroduction(Graph, OutInstance);
    while (IsClassBasedArc(Graph.Nodes[OutInstance].Arc) && GetDepthBelowIntroduction(Graph, OutInstance) == Depth)
    {
        OutClass    = OutInstance;
        OutInstance = Graph.Nodes[OutInstance].Parent;
        if (IsPropagatedSpecializes(Graph, OutInstance))
        {
            OutInstance = Graph.Nodes[OutInstance].Origin;
        }
    }
}

// The node implied classes are propagated from so a whole class hierarchy, ancestral ones included, moves as one
static int32 FindStartingNodeForImpliedClasses(const FUSDGraph& Graph, int32 NodeIndex)
{
    int32 Start = NodeIndex;
    while (IsClassBasedArc(Graph.Nodes[Start].Arc))
    {
        int32 Instance = -1;
        int32 Class    = -1;
        FindClassHierarchyStart(Graph, Start, Instance, Class);
        Start = Instance;
        if (IsClassBasedArc(Graph.Nodes[Instance].Arc) && Class >= 0 && HasPathPrefix(Graph.Nodes[Class].Path, GetPathAtIntroduction(Graph, Instance)))
        {
            break;
        }
    }

    return Start;
}

// Which of two origins comes first in strength order: -1 for A, 1 for B
static int32 OriginIsStronger(const FUSDGraph& Graph, int32 NodeIndex, int32 A, int32 B)
{
    if (NodeIndex == A)
    {
        return -1;
    }

    if (NodeIndex == B)
    {
        return 1;
    }

    for (int32 Child : Graph.Nodes[NodeIndex].Children)
    {
        const int32 Result = OriginIsStronger(Graph, Child, A, B);
        if (Result != 0)
        {
            return Result;
        }
    }

    return 0;
}

// The node an implied or propagated node's chain of origins starts from, and how long the chain is
static int32 GetOriginRoot(const FUSDGraph& Graph, int32 NodeIndex, int32& OutDistance)
{
    OutDistance = 0;
    int32 Node = NodeIndex;
    while (Graph.Nodes[Node].Origin != Graph.Nodes[Node].Parent)
    {
        Node = Graph.Nodes[Node].Origin;
        ++OutDistance;
    }

    return Node;
}

static bool AreOriginsNested(const FUSDGraph& Graph, int32 A, int32 B)
{
    const auto IsNestedUnder = [&Graph](int32 X, int32 Y)
    {
        for (int32 Node = X; Node >= 0; Node = IsPropagatedSpecializes(Graph, Node) ? Graph.Nodes[Node].Origin : Graph.Nodes[Node].Parent)
        {
            if (Node == Y)
            {
                return true;
            }
        }

        return false;
    };

    return IsNestedUnder(A, B) || IsNestedUnder(B, A);
}

static int32 GetClassHierarchyNamespaceDepth(const FUSDGraph& Graph, int32 NodeIndex)
{
    int32 Instance = -1;
    int32 Class    = -1;
    FindClassHierarchyStart(Graph, NodeIndex, Instance, Class);
    while (Graph.Nodes[Instance].Arc == EUSDArc::Relocate)
    {
        Instance = Graph.Nodes[Instance].Parent;
    }

    return Graph.Nodes[Instance].NamespaceDepth;
}

// PcpCompareSiblingNodeStrength: arc type, then for specializes their origins, otherwise deeper namespace, then origin strength, then the
// order the arcs were authored in; -1 when A is stronger
static int32 CompareSiblings(const FUSDGraph& Graph, int32 A, int32 B)
{
    const FUSDNode& NodeA = Graph.Nodes[A];
    const FUSDNode& NodeB = Graph.Nodes[B];
    if (A == B)
    {
        return 0;
    }

    if (NodeA.Arc != NodeB.Arc)
    {
        return NodeA.Arc < NodeB.Arc ? -1 : 1;
    }

    if (NodeA.Arc == EUSDArc::Specialize)
    {
        int32 DistanceA = 0;
        int32 DistanceB = 0;
        const int32 OriginRootA = GetOriginRoot(Graph, A, DistanceA);
        const int32 OriginRootB = GetOriginRoot(Graph, B, DistanceB);
        if (!AreOriginsNested(Graph, OriginRootA, OriginRootB) && NodeA.NamespaceDepth != NodeB.NamespaceDepth)
        {
            return NodeA.NamespaceDepth > NodeB.NamespaceDepth ? -1 : 1;
        }

        const bool bAuthoredA = NodeA.Origin == NodeA.Parent;
        const bool bAuthoredB = NodeB.Origin == NodeB.Parent;
        if (NodeA.Origin == NodeB.Origin)
        {
            if (!bAuthoredA && !bAuthoredB)
            {
                const FUSDNode& Origin    = Graph.Nodes[NodeA.Origin];
                const bool      bImpliedA = NodeA.Stack != Origin.Stack || NodeA.Path != Origin.Path;
                const bool      bImpliedB = NodeB.Stack != Origin.Stack || NodeB.Path != Origin.Path;
                return bImpliedA == bImpliedB ? 0 : bImpliedA ? -1 : 1;
            }
        }
        else
        {
            if (OriginRootA != OriginRootB)
            {
                return OriginIsStronger(Graph, 0, OriginRootA, OriginRootB);
            }

            const int32 DepthA = bAuthoredA ? 0 : GetClassHierarchyNamespaceDepth(Graph, NodeA.Origin);
            const int32 DepthB = bAuthoredB ? 0 : GetClassHierarchyNamespaceDepth(Graph, NodeB.Origin);
            if (DepthA != DepthB)
            {
                return DepthA < DepthB ? -1 : 1;
            }

            if (DistanceA != DistanceB)
            {
                return DistanceA > DistanceB ? -1 : 1;
            }

            if (NodeA.Stack == Graph.Nodes[0].Stack && NodeB.Stack == Graph.Nodes[0].Stack && !bAuthoredA && !bAuthoredB)
            {
                const FUSDNode& OriginA   = Graph.Nodes[NodeA.Origin];
                const FUSDNode& OriginB   = Graph.Nodes[NodeB.Origin];
                const bool      bImpliedA = NodeA.Stack != OriginA.Stack || NodeA.Path != OriginA.Path;
                const bool      bImpliedB = NodeB.Stack != OriginB.Stack || NodeB.Path != OriginB.Path;
                if (bImpliedA != bImpliedB)
                {
                    return bImpliedA ? -1 : 1;
                }
            }

            return OriginIsStronger(Graph, 0, NodeA.Origin, NodeB.Origin);
        }
    }
    else
    {
        if (NodeA.NamespaceDepth != NodeB.NamespaceDepth)
        {
            return NodeA.NamespaceDepth > NodeB.NamespaceDepth ? -1 : 1;
        }

        if (NodeA.Origin != NodeB.Origin)
        {
            const int32 Result = OriginIsStronger(Graph, 0, NodeA.Origin, NodeB.Origin);
            if (Result != 0)
            {
                return Result;
            }
        }
    }

    if (NodeA.SiblingNum != NodeB.SiblingNum)
    {
        return NodeA.SiblingNum < NodeB.SiblingNum ? -1 : 1;
    }

    return 0;
}

// PcpCompareNodeStrength: the sibling arcs the two nodes descend from under their closest common ancestor, an ancestor being stronger
static int32 CompareNodeStrength(const FUSDGraph& Graph, int32 A, int32 B)
{
    if (A == B)
    {
        return 0;
    }

    TArray<int32> PathA;
    TArray<int32> PathB;
    for (int32 Node = A; Node >= 0; Node = Graph.Nodes[Node].Parent)
    {
        PathA.Insert(0, Node);
    }

    for (int32 Node = B; Node >= 0; Node = Graph.Nodes[Node].Parent)
    {
        PathB.Insert(0, Node);
    }

    int32 Common = 0;
    while (Common < PathA.Size() && Common < PathB.Size() && PathA[Common] == PathB[Common])
    {
        ++Common;
    }

    if (Common == PathA.Size())
    {
        return -1;
    }

    if (Common == PathB.Size())
    {
        return 1;
    }

    return CompareSiblings(Graph, PathA[Common], PathB[Common]);
}

static void InsertInStrengthOrder(FUSDGraph& Graph, int32 Parent, int32 Child)
{
    const auto IsStronger = [&Graph](int32 A, int32 B)
    {
        const int32 Result = CompareSiblings(Graph, A, B);
        return Result == 0 ? A < B : Result < 0;
    };

    TArray<int32>& Children = Graph.Nodes[Parent].Children;
    int32 Position = Children.Size();
    if (!Children.IsEmpty() && IsStronger(Child, Children[0]))
    {
        Position = 0;
    }
    else if (!Children.IsEmpty() && IsStronger(Child, Children.Last()))
    {
        for (Position = 1; Position < Children.Size() && !IsStronger(Child, Children[Position]); ++Position)
        {
        }
    }

    Graph.Nodes[Parent].Children.Insert(Position, Child);
}

static int32 FindNodeUsingSite(const FUSDGraph& Graph, int32 Stack, const FString& Path)
{
    for (int32 Index = 0; Index < Graph.Nodes.Size(); ++Index)
    {
        const FUSDNode& Node = Graph.Nodes[Index];
        if (!Node.bInert && !Node.bCulled && Node.Stack == Stack && Node.Path == Path)
        {
            return Index;
        }
    }

    return -1;
}

static int32 FindMatchingChild(const FUSDGraph& Graph, int32 Parent, int32 Stack, const FString& Path)
{
    for (int32 Child : Graph.Nodes[Parent].Children)
    {
        if (Graph.Nodes[Child].Stack == Stack && Graph.Nodes[Child].Path == Path)
        {
            return Child;
        }
    }

    return -1;
}

static void AppendStrengthOrder(const FUSDGraph& Graph, int32 NodeIndex, TArray<int32>& OutOrder)
{
    OutOrder.Add(NodeIndex);
    for (int32 Child : Graph.Nodes[NodeIndex].Children)
    {
        AppendStrengthOrder(Graph, Child, OutOrder);
    }
}

// The graph renumbered in strength order and its culled nodes erased, as PcpPrimIndex_Graph::Finalize leaves it: a culled node another
// node's chain of origins still needs is kept, culled
static void FinalizeGraph(FUSDGraph& Graph)
{
    TArray<bool> Erase;
    for (const FUSDNode& Node : Graph.Nodes)
    {
        Erase.Add(Node.bCulled);
    }

    const auto KeepOrigins = [&Graph, &Erase](int32 Start, const auto& Self) -> void
    {
        bool bLaterKept = false;
        for (int32 Node = Start;; Node = Graph.Nodes[Node].Origin)
        {
            if (!Erase[Node])
            {
                bLaterKept = true;
            }
            else if (bLaterKept)
            {
                for (int32 Parent = Node; Parent >= 0 && Erase[Parent]; Parent = Graph.Nodes[Parent].Parent)
                {
                    Erase[Parent] = false;
                    if (Parent != Node)
                    {
                        Self(Parent, Self);
                    }
                }
            }

            if (Graph.Nodes[Node].Origin == Graph.Nodes[Node].Parent)
            {
                break;
            }
        }
    };

    for (int32 Index = 0; Index < Graph.Nodes.Size(); ++Index)
    {
        if (Graph.Nodes[Index].Origin >= 0)
        {
            KeepOrigins(Index, KeepOrigins);
        }
    }

    TArray<int32> Order;
    AppendStrengthOrder(Graph, 0, Order);

    TArray<int32> NewIndices;
    NewIndices.Resize(Graph.Nodes.Size());
    for (int32& Index : NewIndices)
    {
        Index = -1;
    }

    int32 Kept = 0;
    for (int32 Node : Order)
    {
        if (!Erase[Node])
        {
            NewIndices[Node] = Kept++;
        }
    }

    FUSDGraph Result;
    for (int32 Node : Order)
    {
        if (NewIndices[Node] < 0)
        {
            continue;
        }

        FUSDNode Copy = ::Move(Graph.Nodes[Node]);
        Copy.Parent = Copy.Parent >= 0 ? NewIndices[Copy.Parent] : -1;
        Copy.Origin = Copy.Origin >= 0 ? NewIndices[Copy.Origin] : -1;
        TArray<int32> Children;
        for (int32 Child : Copy.Children)
        {
            if (NewIndices[Child] >= 0)
            {
                Children.Add(NewIndices[Child]);
            }
        }

        Copy.Children = ::Move(Children);
        Result.Nodes.Add(::Move(Copy));
    }

    Result.bInstanceable = Graph.bInstanceable;
    Graph = ::Move(Result);
}

// Pcp's indexing tasks, in the order they're evaluated in
namespace USDTask
{
    static constexpr uint32 EvalNodeRelocations          = 1u << 0;
    static constexpr uint32 EvalImpliedRelocations       = 1u << 1;
    static constexpr uint32 EvalNodeReferences           = 1u << 2;
    static constexpr uint32 EvalNodePayloads             = 1u << 3;
    static constexpr uint32 EvalNodeInherits             = 1u << 4;
    static constexpr uint32 EvalNodeSpecializes          = 1u << 5;
    static constexpr uint32 EvalImpliedSpecializes       = 1u << 6;
    static constexpr uint32 EvalImpliedClasses           = 1u << 7;
    static constexpr uint32 EvalAncestralVariantSets     = 1u << 8;
    static constexpr uint32 EvalAncestralVariantAuthored = 1u << 9;
    static constexpr uint32 EvalAncestralVariantFallback = 1u << 10;
    static constexpr uint32 EvalAncestralVariantNone     = 1u << 11;
    static constexpr uint32 EvalNodeVariantSets          = 1u << 13;
    static constexpr uint32 EvalNodeVariantAuthored      = 1u << 14;
    static constexpr uint32 EvalNodeVariantFallback      = 1u << 15;
    static constexpr uint32 EvalNodeVariantNone          = 1u << 16;
    static constexpr uint32 None                         = 0;
    static constexpr uint32 All                          = ~0u;

    static constexpr uint32 Variants          = EvalNodeVariantSets;
    static constexpr uint32 AncestralVariants = EvalAncestralVariantSets;
    static constexpr uint32 ExpressedArcs     = EvalNodeSpecializes | EvalNodeInherits | EvalNodePayloads | EvalNodeReferences | EvalNodeRelocations;
}

struct FUSDTask
{
    uint32  Type = USDTask::None;
    int32   Node = -1;
    FString VariantSetPath;
    FString VariantSetName;
    int32   VariantSetNum = 0;
};

// The state of building one prim index
struct FUSDIndexer
{
    FUSDGraph*       Graph = nullptr;
    FUSDFrame*       PreviousFrame = nullptr;
    bool             bEvalImpliedSpecializes = true;
    bool             bEvalVariants = true;
    TArray<FUSDTask> Tasks;
};

struct FUSDArcOptions
{
    bool   bContributes      = true;
    bool   bIncludeAncestral = false;
    bool   bSkipDuplicates   = false;
    bool   bCopyAncestorFlag = false;
    uint32 Tasks             = USDTask::All;
};

// A layer stack: its layers with their offsets, its rate, its expression variables, and its relocates as Pcp keeps them, each table keyed by
// its pairs' sources: the relocates as authored, both ways, and from the path each target's content first came from
struct FUSDLayerStack
{
    TArray<FUSDStackLayer> Layers;
    double                 TimeCodesPerSecond = 24.0;

    // The variables of the stack that refers to this one over its root layer's own, and the stack they come from: the referring stack's source
    // when the root layer adds none, so stacks that see the same variables are one stack
    FUSDValue Variables      = MakeValue(EUSDValueType::Dictionary);
    int32     VariableSource = 0;

    TArray<FUSDPathPair>            IncrementalSourceToTarget;
    TArray<FUSDPathPair>            IncrementalTargetToSource;
    TArray<FUSDPathPair>            RelocatesSourceToTarget;
    TMap<FString, FUSDMapFunction> RelocatesExpressions;

    bool HasRelocates() const
    {
        return !IncrementalSourceToTarget.IsEmpty();
    }
};

static int32 FindRelocate(const TArray<FUSDPathPair>& Table, const FString& Key)
{
    for (int32 Index = 0; Index < Table.Size(); ++Index)
    {
        if (Table[Index].Source == Key)
        {
            return Index;
        }
    }

    return -1;
}

// Pcp_IsValidRelocatesEntry, with the rule composition adds that a root prim can't be relocated
static bool IsValidRelocate(const FString& Source, const FString& Target, FString& OutReason)
{
    const auto IsPrimPath = [](const FString& Path)
    {
        return Path.StartsWith(TEXT("/")) && Path != TEXT("/") && Path.FindChar('.') < 0 && Path.FindChar('[') < 0 && !ContainsVariantSelection(Path);
    };

    if (Source.IsEmpty() || !IsPrimPath(Source) || (!Target.IsEmpty() && !IsPrimPath(Target)))
    {
        OutReason = TEXT("only prims without variant selections can be relocated");
        return false;
    }

    if (Source == Target || (!Target.IsEmpty() && (HasPathPrefix(Target, Source) || HasPathPrefix(Source, Target))))
    {
        OutReason = TEXT("a relocate's target can't be its source, nor above or below it");
        return false;
    }

    if (IsRootPrimPath(Source))
    {
        OutReason = TEXT("root prims can't be the source of a relocate");
        return false;
    }

    return true;
}

class FUSDComposer
{
public:
    FUSDComposer(FUSDLayer& InStage, const FUSDComposeOptions& InOptions, FUSDCompositionInfo* InInfo, TArray<FString>& InWarnings)
        : Stage(InStage)
        , Options(InOptions)
        , Info(InInfo)
        , Warnings(InWarnings)
    {
    }

    bool Compose(const FString& RootPath, FString& OutError);

private:
    static bool IsImpliedTask(uint32 Type)
    {
        return Type == USDTask::EvalImpliedClasses || Type == USDTask::EvalImpliedSpecializes;
    }

    // Task::PriorityOrder: whether A is evaluated after B
    static bool IsLowerPriority(const FUSDIndexer& Indexer, const FUSDTask& A, const FUSDTask& B)
    {
        if (A.Type != B.Type)
        {
            return A.Type > B.Type;
        }

        const FUSDGraph& Graph = *Indexer.Graph;
        switch (A.Type)
        {
        case USDTask::EvalAncestralVariantAuthored:
        case USDTask::EvalAncestralVariantFallback:
        case USDTask::EvalNodeVariantAuthored:
        case USDTask::EvalNodeVariantFallback:
            if (A.Node != B.Node)
            {
                return CompareNodeStrength(Graph, A.Node, B.Node) == 1;
            }

            if (A.VariantSetPath != B.VariantSetPath)
            {
                return A.VariantSetPath.Compare(B.VariantSetPath) > 0;
            }

            return A.VariantSetNum > B.VariantSetNum;

        case USDTask::EvalAncestralVariantNone:
        case USDTask::EvalNodeVariantNone:
            if (A.Node != B.Node)
            {
                return A.Node > B.Node;
            }

            if (A.VariantSetPath != B.VariantSetPath)
            {
                return A.VariantSetPath.Compare(B.VariantSetPath) > 0;
            }

            return A.VariantSetNum > B.VariantSetNum;

        case USDTask::EvalImpliedClasses:
        {
            // Descendants before their ancestors, and otherwise the stronger first
            const auto IsAncestor = [&Graph](int32 X, int32 Y)
            {
                for (; Graph.Nodes[Y].Arc != EUSDArc::Root; Y = Graph.Nodes[Y].Parent)
                {
                    if (X == Y)
                    {
                        return true;
                    }
                }

                return false;
            };

            if (B.Node > A.Node && IsAncestor(A.Node, B.Node))
            {
                return true;
            }

            if (A.Node > B.Node && IsAncestor(B.Node, A.Node))
            {
                return false;
            }

            return CompareNodeStrength(Graph, A.Node, B.Node) == 1;
        }

        default:
            return A.Node > B.Node;
        }
    }

    static void AddTask(FUSDIndexer& Indexer, FUSDTask&& Task)
    {
        if (IsImpliedTask(Task.Type))
        {
            for (const FUSDTask& Queued : Indexer.Tasks)
            {
                if (Queued.Type == Task.Type && Queued.Node == Task.Node)
                {
                    return;
                }
            }
        }

        Indexer.Tasks.Add(::Move(Task));
    }

    static FUSDTask PopTask(FUSDIndexer& Indexer)
    {
        if (Indexer.Tasks.IsEmpty())
        {
            return FUSDTask();
        }

        int32 Best = 0;
        for (int32 Index = 1; Index < Indexer.Tasks.Size(); ++Index)
        {
            if (IsLowerPriority(Indexer, Indexer.Tasks[Best], Indexer.Tasks[Index]))
            {
                Best = Index;
            }
        }

        FUSDTask Task = ::Move(Indexer.Tasks[Best]);
        Indexer.Tasks.RemoveAt(Best);
        return Task;
    }

    // A new variant may author selections that settle sets which fell back, so those are tried again
    static void RetryVariantTasks(FUSDIndexer& Indexer)
    {
        for (FUSDTask& Task : Indexer.Tasks)
        {
            if (Task.Type == USDTask::EvalNodeVariantFallback || Task.Type == USDTask::EvalNodeVariantNone)
            {
                Task.Type = USDTask::EvalNodeVariantAuthored;
            }
            else if (Task.Type == USDTask::EvalAncestralVariantFallback || Task.Type == USDTask::EvalAncestralVariantNone)
            {
                Task.Type = USDTask::EvalAncestralVariantAuthored;
            }
        }
    }

    // A non-inert node for the site already in the index, or in those of the frames above it
    static bool IsDuplicate(const FUSDIndexer& Indexer, int32 Parent, int32 Stack, const FString& Path)
    {
        FString SitePath = Path;
        for (FUSDFrameIterator It(Indexer.Graph, Parent, Indexer.PreviousFrame); It.IsValid(); It.NextFrame())
        {
            if (FindNodeUsingSite(It.GetGraph(), Stack, SitePath) >= 0)
            {
                return true;
            }

            if (const FUSDFrame* Frame = It.GetFrame())
            {
                SitePath = ReplacePrefix(Frame->RequestedPath, It.GetGraph().Nodes[0].Path, SitePath);
            }
        }

        return false;
    }

    static void SetArc(FUSDGraph& Graph, FUSDNode& Node, const FUSDArcDesc& Arc)
    {
        const FUSDNode& Parent = Graph.Nodes[Arc.Parent];
        Node.Arc            = Arc.Type;
        Node.Parent         = Arc.Parent;
        Node.Origin         = Arc.Origin;
        Node.NamespaceDepth = Arc.NamespaceDepth;
        Node.SiblingNum     = Arc.SiblingNum;
        Node.MapToParent    = Arc.MapToParent;
        Node.ParentOffset   = Arc.Offset;
        Node.ParentScale    = Arc.Scale;
        Node.MapToRoot      = Parent.MapToRoot.Compose(Arc.MapToParent);
        Node.Offset         = Parent.Offset + Parent.Scale * Arc.Offset;
        Node.Scale          = Parent.Scale * Arc.Scale;
    }

    static int32 InsertChildNode(FUSDGraph& Graph, int32 Stack, const FString& Path, const FUSDArcDesc& Arc)
    {
        FUSDNode Node;
        Node.Stack = Stack;
        Node.Path  = Path;
        SetArc(Graph, Node, Arc);
        Graph.Nodes.Add(::Move(Node));
        const int32 NodeIndex = Graph.Nodes.Size() - 1;
        InsertInStrengthOrder(Graph, Arc.Parent, NodeIndex);
        return NodeIndex;
    }

    // A site's index put under a node: its root takes the arc and everything under it maps on through it
    static int32 InsertChildSubgraph(FUSDGraph& Graph, FUSDGraph&& Subgraph, const FUSDArcDesc& Arc)
    {
        const int32 Base = Graph.Nodes.Size();
        for (int32 Index = 0; Index < Subgraph.Nodes.Size(); ++Index)
        {
            FUSDNode Node = ::Move(Subgraph.Nodes[Index]);
            for (int32& Child : Node.Children)
            {
                Child += Base;
            }

            if (Index == 0)
            {
                SetArc(Graph, Node, Arc);
            }
            else
            {
                const FUSDNode& Root = Graph.Nodes[Base];
                Node.Parent   += Base;
                Node.Origin    = Node.Origin >= 0 ? Node.Origin + Base : -1;
                Node.MapToRoot = Root.MapToRoot.Compose(Node.MapToRoot);
                Node.Offset    = Root.Offset + Root.Scale * Node.Offset;
                Node.Scale     = Root.Scale * Node.Scale;
            }

            Graph.Nodes.Add(::Move(Node));
        }

        InsertInStrengthOrder(Graph, Arc.Parent, Base);
        return Base;
    }

    // _ElideSubtree: a node and everything under it culled, so none of it contributes
    static void ElideSubtree(FUSDGraph& Graph, int32 NodeIndex)
    {
        SetCulled(Graph, NodeIndex, true);
        Graph.Nodes[NodeIndex].RestrictionDepth = 1;
        const TArray<int32> Children = Graph.Nodes[NodeIndex].Children;
        for (int32 Child : Children)
        {
            ElideSubtree(Graph, Child);
        }
    }

    // _IsRelocatesPlaceholderImpliedArc: an implied class under a relocate node at the same site, which only carries the class on
    static bool IsRelocatesPlaceholder(const FUSDGraph& Graph, int32 NodeIndex)
    {
        const FUSDNode& Node = Graph.Nodes[NodeIndex];
        if (Node.Parent < 0)
        {
            return false;
        }

        const FUSDNode& Parent = Graph.Nodes[Node.Parent];
        return Node.Origin != Node.Parent && Parent.Arc == EUSDArc::Relocate && Parent.Stack == Node.Stack && Parent.Path == Node.Path;
    }

    // _DetermineInheritPath: the class's path carried across to the destination, with the destination's variant selections put back
    static FString DetermineInheritPath(const FString& DestinationParentPath, const FString& SourceChildPath, const FUSDMapFunction& Transfer)
    {
        const FString Mapped = Transfer.MapSourceToTarget(StripVariantSelections(SourceChildPath));
        if (Mapped.IsEmpty() || !ContainsVariantSelection(DestinationParentPath))
        {
            return Mapped;
        }

        FString VariantPath = DestinationParentPath;
        while (!VariantPath.IsEmpty() && !IsVariantSelectionPath(VariantPath))
        {
            VariantPath = GetParentPath(VariantPath);
        }

        const FString Stripped = StripVariantSelections(VariantPath);
        return HasPathPrefix(Mapped, Stripped) ? ReplacePrefix(Mapped, Stripped, VariantPath) : Mapped;
    }

    // Pcp_TranslatePathFromNodeToRootOrClosestNode: a path carried up toward the root as far as the arcs map it
    static void TranslateToRootOrClosest(const FUSDGraph& Graph, int32 NodeIndex, const FString& Path, int32& OutNode, FString& OutPath)
    {
        OutNode = NodeIndex;
        OutPath = Path;
        if (Graph.Nodes[NodeIndex].Parent < 0)
        {
            return;
        }

        OutPath = StripVariantSelections(Path);
        const FString AtRoot = Graph.Nodes[NodeIndex].MapToRoot.MapSourceToTarget(OutPath);
        if (!AtRoot.IsEmpty())
        {
            OutNode = 0;
            OutPath = AtRoot;
        }
        else
        {
            while (Graph.Nodes[OutNode].Parent >= 0)
            {
                const FString InParent = Graph.Nodes[OutNode].MapToParent.MapSourceToTarget(OutPath);
                if (InParent.IsEmpty())
                {
                    break;
                }

                OutNode = Graph.Nodes[OutNode].Parent;
                OutPath = InParent;
            }
        }

        const FString Introduction = GetPathAtIntroduction(Graph, OutNode);
        if (ContainsVariantSelection(Introduction))
        {
            OutPath = ReplacePrefix(OutPath, StripVariantSelections(Introduction), Introduction);
        }
    }

    // Each node under Start in strength order with the path carried into its namespace, as Pcp_TraversalCache walks them; Visit returns
    // false to stop, and a node the path doesn't reach is passed over with its subtree
    template <typename VisitorType>
    static bool TraverseWithPaths(const FUSDGraph& Graph, int32 NodeIndex, const FString& PathInNode, VisitorType&& Visit)
    {
        if (PathInNode.IsEmpty())
        {
            return true;
        }

        if (!Visit(NodeIndex, PathInNode))
        {
            return false;
        }

        for (int32 Child : Graph.Nodes[NodeIndex].Children)
        {
            if (!TraverseWithPaths(Graph, Child, Graph.Nodes[Child].MapToParent.MapTargetToSource(PathInNode), Visit))
            {
                return false;
            }
        }

        return true;
    }

    // Pcp_ChildNodeIsInstanceable: a node this prim's own arcs brought, with opinions it can give
    static bool IsInstanceableNode(const FUSDNode& Node)
    {
        return Node.bDirect && CanContributeSpecs(Node) && Node.bHasSpecs;
    }

    // Pcp_DisableNonInstanceableNodesVisitor: under an instance only what the instance's arcs bring counts, its own and its
    // ancestors' local opinions made inert
    static void DisableNonInstanceableNodes(FUSDGraph& Graph, int32 NodeIndex)
    {
        if (Graph.Nodes[NodeIndex].bCulled)
        {
            return;
        }

        if (NodeIndex != 0 && IsInstanceableNode(Graph.Nodes[NodeIndex]))
        {
            return;
        }

        SetInert(Graph, NodeIndex, true);
        const TArray<int32> Children = Graph.Nodes[NodeIndex].Children;
        for (int32 Child : Children)
        {
            DisableNonInstanceableNodes(Graph, Child);
        }
    }

    static bool IsUnderCulled(const FUSDGraph& Graph, int32 NodeIndex)
    {
        for (int32 Node = NodeIndex; Node >= 0; Node = Graph.Nodes[Node].Parent)
        {
            if (Graph.Nodes[Node].bCulled)
            {
                return true;
            }
        }

        return false;
    }

    // A path a node's layers author, mapped into the stage's namespace; empty when an arc can't map it
    static FString MapToStage(const FUSDGraph& Graph, int32 NodeIndex, const FString& Path)
    {
        return Graph.Nodes[NodeIndex].MapToRoot.MapSourceToTarget(StripVariantSelections(Path));
    }

    // A path expression moved into the stage's namespace as UsdStage moves an opinion's, through its node's map to the root
    static void MapPathExpression(const FUSDGraph& Graph, int32 NodeIndex, FUSDValue& InOutValue)
    {
        if (InOutValue.Type != EUSDValueType::PathExpression)
        {
            return;
        }

        for (FString& Text : InOutValue.Strings)
        {
            FUSDPathExpression Expression;
            FString            ExpressionError;
            if (FUSDPathExpression::Parse(Text, Expression, ExpressionError))
            {
                Text = Expression.MapPaths([&Graph, NodeIndex](const FString& Path) { return MapToStage(Graph, NodeIndex, Path); }).GetText();
            }
        }
    }

    // A path expression's default as UsdAttribute::Get resolves it: each opinion's moved into the stage's namespace, and while the result
    // refers to a weaker opinion with %_ it's composed over the next weaker one; a block below ends it blocked, and %_ left over is nothing
    static FUSDValue ComposePathExpression(const FUSDGraph& Graph, const TArray<FUSDOpinion>& Opinions, int32 Strongest)
    {
        FUSDPathExpression Composed;
        bool               bStarted = false;
        for (int32 Index = Strongest; Index < Opinions.Size(); ++Index)
        {
            const FUSDValue* Default = USD::FindField(*Opinions[Index].Spec, TEXT("default"));
            if (!Default)
            {
                continue;
            }

            if (Default->Type == EUSDValueType::ValueBlock)
            {
                return *Default;
            }

            if (Default->Type != EUSDValueType::PathExpression || Default->bArray || Default->Strings.IsEmpty())
            {
                continue;
            }

            FUSDPathExpression Expression;
            FString            ExpressionError;
            FUSDPathExpression::Parse(Default->Strings[0], Expression, ExpressionError);
            const int32 Node = Opinions[Index].Node;
            Expression = Expression.MapPaths([&Graph, Node](const FString& Path) { return MapToStage(Graph, Node, Path); });
            Composed   = bStarted ? Composed.ComposeOver(Expression) : Expression;
            bStarted   = true;
            if (!Composed.ContainsWeakerReference())
            {
                break;
            }
        }

        if (Composed.ContainsWeakerReference())
        {
            Composed = Composed.ComposeOver(FUSDPathExpression());
        }

        FUSDValue Result = MakeValue(EUSDValueType::PathExpression);
        Result.Strings.Add(Composed.GetText());
        return Result;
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

    bool Fail(const FString& Message)
    {
        if (Error.IsEmpty())
        {
            Error = Message;
        }

        return false;
    }

    void Warn(const FString& Message) const
    {
        if (!Warnings.Contains(Message))
        {
            Warnings.Add(Message);
        }
    }

    // A layer read once and shared by every arc that reaches it, by its normalized absolute path; a package's path names its root layer,
    // and a package-relative path a layer inside it
    int32 LoadLayer(const FString& Path)
    {
        FString    Package;
        FString    Inner;
        const bool bPackaged  = USD::SplitPackagePath(Path, Package, Inner);
        FString    Normalized = bPackaged ? Path : File::NormalizePath(File::MakeAbsolute(Path));
        const FUSDZPackage* Opened = nullptr;
        const FUSDZEntry*   Entry  = nullptr;
        if (bPackaged)
        {
            FString PackageError;
            Entry = Packages.Find(Path, Opened, Normalized, PackageError);
            if (!PackageError.IsEmpty())
            {
                Warn(PackageError);
            }
        }

        if (const int32* Existing = LayerIndices.Find(Normalized))
        {
            return *Existing;
        }

        TArray64<uint8> Bytes;
        FUSDLayer       Layer;
        FString         LayerError;
        if (bPackaged)
        {
            if (!Entry)
            {
                LayerIndices.Add(Normalized, -1);
                Warn(FString::Printf(TEXT("%s can't be opened"), *Normalized));
                return -1;
            }

            Opened->Read(*Entry, Bytes);
        }
        else
        {
            TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Normalized);
            if (!FileHandle || !File::ReadFile(FileHandle.Get(), Bytes))
            {
                LayerIndices.Add(Normalized, -1);
                Warn(FString::Printf(TEXT("%s can't be opened"), *Normalized));
                return -1;
            }
        }

        // A .mtlx file is a layer through usdMtlx's file format
        const bool bMaterialX = File::ExtractExtension(bPackaged ? Entry->Name : Normalized).Equals(TEXT(".mtlx"), EStringCaseType::NoCase);
        bool bRead = false;
        if (bMaterialX)
        {
            FMaterialXDocument Document;
            bRead = bPackaged ? FMaterialXDocument::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), TArray<FString>(), Document, LayerError)
                              : FMaterialXDocument::ReadFile(Normalized, TArray<FString>(), Document, LayerError);
            for (const FString& Included : Document.GetIncludedFiles())
            {
                IncludedFiles.AddUnique(File::NormalizePath(File::MakeAbsolute(Included)));
            }

            if (bRead)
            {
                Document.FlattenFilenames();
                TArray<FString> MaterialXWarnings;
                USD::ReadMaterialX(Document, Options.MaterialXLibrary, Layer, MaterialXWarnings);
                for (const FString& Warning : MaterialXWarnings)
                {
                    Warn(FString::Printf(TEXT("%s: %s"), *Normalized, *Warning));
                }
            }
        }
        else
        {
            bRead = USD::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Layer, LayerError);
        }

        if (!bRead)
        {
            LayerIndices.Add(Normalized, -1);
            Warn(FString::Printf(TEXT("%s can't be read: %s"), *Normalized, *LayerError));
            return -1;
        }

        return AddLayer(Normalized, MakeSharedPtr<FUSDLayer>(::Move(Layer)));
    }

    int32 AddLayer(const FString& Path, TSharedPtr<FUSDLayer>&& Layer)
    {
        for (const FString& Warning : Layer->Warnings)
        {
            Warn(FString::Printf(TEXT("%s: %s"), *Path, *Warning));
        }

        const int32 Index = LayerPaths.Size();
        LayerIndices.Add(Path, Index);
        LayerPaths.Add(Path);
        Layers.Add(::Move(Layer));
        return Index;
    }

    // Every layer the root reaches through sublayers, references and payloads, read in parallel a wave at a time so composing finds them
    // read; one inside a package, or that can't be read, is left for composing to read and report. Layers only an unselected variant
    // reaches are read too, as nothing knows the selections yet
    void PrefetchLayers(int32 RootLayer)
    {
        TArray<int32> Wave = { RootLayer };
        while (!Wave.IsEmpty())
        {
            TArray<FString> Paths;
            const auto Add = [this, &Paths](int32 AnchorLayer, const FString& Asset)
            {
                FString Package;
                FString Inner;
                if (Asset.IsEmpty() || USDVariableExpression::IsExpression(Asset) || USD::SplitPackagePath(Asset, Package, Inner) || USD::SplitPackagePath(LayerPaths[AnchorLayer], Package, Inner))
                {
                    return;
                }

                const FString Normalized = File::NormalizePath(File::MakeAbsolute(ResolveAssetPath(AnchorLayer, Asset)));
                if (!LayerIndices.Find(Normalized) && !Paths.Contains(Normalized) && !Normalized.EndsWith(TEXT(".usdz"), EStringCaseType::NoCase))
                {
                    Paths.Add(Normalized);
                }
            };

            for (int32 Layer : Wave)
            {
                for (const FUSDSpec& Spec : Layers[Layer]->Specs)
                {
                    for (const FUSDField& Field : Spec.Fields)
                    {
                        if (Field.Name == TEXT("subLayers"))
                        {
                            for (const FString& Asset : Field.Value.Strings)
                            {
                                Add(Layer, Asset);
                            }
                        }
                        else if (Field.Name == TEXT("references") || (Field.Name == TEXT("payload") && Options.bLoadPayloads))
                        {
                            // A list op's parts hold references or payloads, each with its asset path first; an old layer's payload is one.
                            // Payloads that aren't loaded aren't read
                            if (Field.Value.Type == EUSDValueType::Payload && !Field.Value.Strings.IsEmpty())
                            {
                                Add(Layer, Field.Value.Strings[0]);
                            }

                            for (int32 Part = 0; Field.Value.Children && Part < Field.Value.Children->Size(); ++Part)
                            {
                                const FUSDValue& Items = (*Field.Value.Children)[Part];
                                for (int32 Item = 0; Items.Children && Item < Items.Children->Size(); ++Item)
                                {
                                    const FUSDValue& Arc = (*Items.Children)[Item];
                                    if (!Arc.Strings.IsEmpty())
                                    {
                                        Add(Layer, Arc.Strings[0]);
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // A task a file, the largest launched first, so the longest reads start soonest and the rest fill in around them
            TArray<int64> Sizes;
            for (const FString& Path : Paths)
            {
                TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Path);
                Sizes.Add(FileHandle ? FileHandle->Size() : 0);
            }

            TArray<int32> Order;
            for (int32 Index = 0; Index < Paths.Size(); ++Index)
            {
                Order.Add(Index);
            }

            Order.SortWithPredicate([&Sizes](int32 Left, int32 Right) { return Sizes[Left] > Sizes[Right]; });
            TArray<TSharedPtr<FUSDLayer>> Read;
            Read.Resize(Paths.Size());
            const auto ReadLayer = [&Paths, &Read](int32 Index)
            {
                TArray64<uint8> Bytes;
                FUSDLayer       Layer;
                FString         LayerError;
                TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Paths[Index]);
                if (FileHandle && File::ReadFile(FileHandle.Get(), Bytes) && USD::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Layer, LayerError))
                {
                    Read[Index] = MakeSharedPtr<FUSDLayer>(::Move(Layer));
                }
            };

            // Without the task graph, as in a tool that doesn't start one, the layers are read one after another
            TArray<FTaskHandle> Handles;
            for (int32 Index : Order)
            {
                if (FTaskGraph::IsInitialized())
                {
                    Handles.Add(Tasks::Launch(TEXT("USD layer prefetch"), [&ReadLayer, Index]() { ReadLayer(Index); }));
                }
                else
                {
                    ReadLayer(Index);
                }
            }

            Tasks::Wait(Handles);

            Wave.Clear();
            for (int32 Index = 0; Index < Paths.Size(); ++Index)
            {
                if (Read[Index])
                {
                    Wave.Add(AddLayer(Paths[Index], ::Move(Read[Index])));
                }
            }
        }
    }

    // What an asset path or a variant selection says once the variable expression it may be is evaluated: empty when that gives None. One that
    // can't be evaluated is false with a warning
    bool EvaluateExpression(const FString& Text, const FUSDValue& Variables, FString& OutText) const
    {
        FString Reason;
        if (!USDVariableExpression::IsExpression(Text))
        {
            OutText = Text;
            return true;
        }

        if (USDVariableExpression::Evaluate(Text, Variables, OutText, Reason))
        {
            return true;
        }

        Warn(FString::Printf(TEXT("the expression %s is ignored: %s"), *Text, *Reason));
        OutText = FString();
        return false;
    }

    // An asset path made absolute against the layer that authored it, as OpenUSD anchors them when it flattens: one starting ./ or ../ always,
    // another relative one only when the file is there, and absolute paths and URIs as they are
    FString AnchorAssetPath(const FString& Path, int32 Layer) const
    {
        const FString& LayerPath = LayerPaths[Layer];
        if (Path.IsEmpty() || File::IsAbsolutePath(Path) || Path.Contains(TEXT("://")))
        {
            return Path;
        }

        FString Package;
        FString Inner;
        if (USD::SplitPackagePath(LayerPath, Package, Inner) && !Inner.IsEmpty())
        {
            return Packages.Anchor(Path, LayerPath);
        }

        const FString Anchored = File::NormalizePath(File::CombinePath(File::GetDirectoryOf(LayerPath), Path));
        return Path.StartsWith(TEXT("./")) || Path.StartsWith(TEXT("../")) || FPlatformFile::IsFile(*Anchored) ? Anchored : Path;
    }

    // Where the layer an arc, a sublayer or a clip names is: beside the layer naming it when it's nowhere else
    FString ResolveAssetPath(int32 AnchorLayer, const FString& Asset) const
    {
        if (File::IsAbsolutePath(Asset))
        {
            return Asset;
        }

        FString Package;
        FString Inner;
        if (!USD::SplitPackagePath(LayerPaths[AnchorLayer], Package, Inner))
        {
            return File::CombinePath(File::GetDirectoryOf(LayerPaths[AnchorLayer]), Asset);
        }

        const FString Anchored = AnchorAssetPath(Asset, AnchorLayer);
        return File::IsAbsolutePath(Anchored) ? Anchored : File::CombinePath(File::GetDirectoryOf(Package), Asset);
    }

    // A value as the stage has it: asset paths evaluated with their layer stack's variables and made absolute against their layer, and time codes
    // moved by their layer's offset. An asset path whose expression fails or gives nothing stays as it's written
    void ResolveValue(FUSDValue& InOutValue, int32 Layer, int32 Stack, double Offset, double Scale) const
    {
        if (InOutValue.Type == EUSDValueType::AssetPath)
        {
            for (FString& Path : InOutValue.Strings)
            {
                FString Evaluated;
                if (EvaluateExpression(Path, Stacks[Stack].Variables, Evaluated) && !Evaluated.IsEmpty())
                {
                    Path = AnchorAssetPath(Evaluated, Layer);
                }
            }
        }
        else if (InOutValue.Type == EUSDValueType::TimeCode)
        {
            OffsetTimeCodes(InOutValue, Offset, Scale);
        }
        else if (InOutValue.Children && (InOutValue.Type == EUSDValueType::Dictionary || InOutValue.Type == EUSDValueType::Value))
        {
            DetachChildren(InOutValue);
            for (FUSDValue& Child : *InOutValue.Children)
            {
                ResolveValue(Child, Layer, Stack, Offset, Scale);
            }
        }
    }

    void ResolveValue(FUSDValue& InOutValue, const FUSDOpinion& Opinion) const
    {
        ResolveValue(InOutValue, Opinion.Layer, Opinion.Stack, Opinion.Offset, Opinion.Scale);
    }

    // SdfLayer::GetTimeCodesPerSecond: the layer's own rate, or its frame rate, or 24, which a rate that can't be divided by is taken as too
    double GetTimeCodesPerSecond(int32 Layer) const
    {
        const FUSDSpec* Root = USD::FindSpec(*Layers[Layer], FString(TEXT("/")));
        for (const CHAR_T* Name : { TEXT("timeCodesPerSecond"), TEXT("framesPerSecond") })
        {
            const FUSDValue* Value = Root ? USD::FindField(*Root, Name) : nullptr;
            if (Value && USD::GetNumElements(*Value) > 0)
            {
                const double Rate = USD::GetComponent(*Value, 0);
                return Rate > 0.0 && std::isfinite(Rate) ? Rate : 24.0;
            }
        }

        return 24.0;
    }

    // A layer and its sublayers, depth first, each with the offset that takes its times to the root's, scaled between their rates
    void AddToLayerStack(int32 Layer, double Offset, double Scale, const FUSDValue& Variables, TArray<int32>& Chain, TArray<FUSDStackLayer>& OutStack)
    {
        OutStack.Add({ Layer, Offset, Scale });
        Chain.Add(Layer);
        const double     LayerRate = GetTimeCodesPerSecond(Layer);
        const FUSDSpec*  Root      = USD::FindSpec(*Layers[Layer], FString(TEXT("/")));
        const FUSDValue* SubLayers = Root ? USD::FindField(*Root, TEXT("subLayers")) : nullptr;
        const FUSDValue* Offsets   = Root ? USD::FindField(*Root, TEXT("subLayerOffsets")) : nullptr;
        if (SubLayers)
        {
            const TArray<FString> Paths = SubLayers->Strings;
            for (int32 Index = 0; Index < Paths.Size(); ++Index)
            {
                FString Asset;
                if (!EvaluateExpression(Paths[Index], Variables, Asset) || Asset.IsEmpty())
                {
                    continue;
                }

                const int32 SubLayer = LoadLayer(ResolveAssetPath(Layer, Asset));
                if (SubLayer < 0)
                {
                    continue;
                }

                if (Chain.Contains(SubLayer))
                {
                    Warn(FString::Printf(TEXT("%s is a sublayer of itself"), *LayerPaths[SubLayer]));
                    continue;
                }

                const bool bOffset  = Offsets && Offsets->Data.Size() >= (Index + 1) * 16;
                double     SubOffset = bOffset ? GetDouble(*Offsets, Index * 2) : 0.0;
                double     SubScale  = bOffset ? GetDouble(*Offsets, Index * 2 + 1) : 1.0;
                if (SubScale <= 0.0 || !std::isfinite(SubScale) || !std::isfinite(SubOffset))
                {
                    Warn(FString::Printf(TEXT("%s is sublayered with an offset that can't be inverted, so it's ignored"), *LayerPaths[SubLayer]));
                    SubOffset = 0.0;
                    SubScale  = 1.0;
                }

                const double SubRate = GetTimeCodesPerSecond(SubLayer);
                SubScale *= LayerRate != SubRate ? LayerRate / SubRate : 1.0;
                AddToLayerStack(SubLayer, Offset + Scale * SubOffset, Scale * SubScale, Variables, Chain, OutStack);
            }
        }

        Chain.Pop();
    }

    // A layer stack per root layer and source of the variables over its own, shared by every arc to it with the same; the stage's own, which
    // no stack refers to, is apart from them, as OpenUSD's has the session layer, so a reference back to the stage's root layer reaches another
    int32 GetLayerStack(int32 RootLayer, int32 ReferringStack)
    {
        const bool  bStage = ReferringStack < 0;
        const int32 Source = bStage ? 0 : Stacks[ReferringStack].VariableSource;
        const int64 Key    = (static_cast<int64>(RootLayer) << 32) | Source;
        if (const int32* Existing = bStage ? nullptr : StackIndices.Find(Key))
        {
            return *Existing;
        }

        FUSDLayerStack Stack;
        Stack.VariableSource = Source;
        if (!bStage)
        {
            Stack.Variables = Stacks[Source].Variables;
            DetachChildren(Stack.Variables);
        }

        const FUSDSpec*  Root = USD::FindSpec(*Layers[RootLayer], FString(TEXT("/")));
        const FUSDValue* Own  = Root ? USD::FindField(*Root, TEXT("expressionVariables")) : nullptr;
        for (int32 Index = 0; Own && Own->Type == EUSDValueType::Dictionary && Index < Own->Strings.Size(); ++Index)
        {
            if (!Stack.Variables.Strings.Contains(Own->Strings[Index]))
            {
                Stack.Variables.Strings.Add(Own->Strings[Index]);
                GetChildren(Stack.Variables).Add((*Own->Children)[Index]);
                Stack.VariableSource = Stacks.Size();
            }
        }

        TArray<int32> Chain;
        AddToLayerStack(RootLayer, 0.0, 1.0, Stack.Variables, Chain, Stack.Layers);
        ComputeRelocates(Stack);

        Stack.TimeCodesPerSecond = GetTimeCodesPerSecond(RootLayer);
        if (!bStage)
        {
            StackIndices.Add(Key, Stacks.Size());
        }

        Stacks.Add(::Move(Stack));
        return Stacks.Size() - 1;
    }

    // Pcp_ComputeRelocationsForLayerStack: the layers' relocates, the strongest for each source, those that conflict dropped with a warning,
    // and each target's origin traced back through the relocates that moved its ancestors. A stage only takes a layer's relocates, as prims'
    // own relocates are Pcp's legacy form, which it ignores for USD
    void ComputeRelocates(FUSDLayerStack& Stack)
    {
        TArray<FUSDPathPair> Entries;
        for (const FUSDStackLayer& StackLayer : Stack.Layers)
        {
            const FUSDSpec*  Root      = USD::FindSpec(*Layers[StackLayer.Layer], FString(TEXT("/")));
            const FUSDValue* Relocates = Root ? USD::FindField(*Root, TEXT("layerRelocates")) : nullptr;
            for (int32 Index = 0; Relocates && Index + 1 < Relocates->Strings.Size(); Index += 2)
            {
                const auto MakeAbsolute = [](const FString& Path)
                {
                    return Path.IsEmpty() || Path.StartsWith(TEXT("/")) ? Path : FString(TEXT("/")) + Path;
                };

                const FString Source = MakeAbsolute(Relocates->Strings[Index]);
                const FString Target = MakeAbsolute(Relocates->Strings[Index + 1]);
                FString       Reason;
                if (!IsValidRelocate(Source, Target, Reason))
                {
                    Warn(FString::Printf(TEXT("%s relocates %s to %s, which is ignored: %s"), *LayerPaths[StackLayer.Layer], *Source, *Target, *Reason));
                    continue;
                }

                if (FindRelocate(Entries, Source) < 0)
                {
                    Entries.Add(MakePathPair(Source, Target));
                }
            }
        }

        // Relocates that share a target, move a prim to another's source or below it, or move one below another's source all conflict
        TArray<bool> Invalid;
        Invalid.Resize(Entries.Size());
        for (int32 Index = 0; Index < Entries.Size(); ++Index)
        {
            Invalid[Index] = false;
        }

        for (int32 Index = 0; Index < Entries.Size(); ++Index)
        {
            const FUSDPathPair& Entry = Entries[Index];
            for (int32 Other = 0; Other < Entries.Size(); ++Other)
            {
                if (Other != Index && !Entry.Target.IsEmpty() && Entries[Other].Target == Entry.Target)
                {
                    Invalid[Index] = true;
                }
            }

            if (!Entry.Target.IsEmpty())
            {
                const int32 AtTarget = FindRelocate(Entries, Entry.Target);
                if (AtTarget >= 0)
                {
                    Invalid[Index]    = true;
                    Invalid[AtTarget] = true;
                }

                for (FString Path = GetParentPath(Entry.Target); !Path.IsEmpty() && Path != TEXT("/"); Path = GetParentPath(Path))
                {
                    Invalid[Index] = Invalid[Index] || FindRelocate(Entries, Path) >= 0;
                }
            }

            for (FString Path = GetParentPath(Entry.Source); !Path.IsEmpty() && Path != TEXT("/") && !IsRootPrimPath(Path); Path = GetParentPath(Path))
            {
                Invalid[Index] = Invalid[Index] || FindRelocate(Entries, Path) >= 0;
            }
        }

        TArray<FUSDPathPair> Valid;
        for (int32 Index = 0; Index < Entries.Size(); ++Index)
        {
            if (Invalid[Index])
            {
                Warn(FString::Printf(TEXT("%s relocates %s to %s, which conflicts with another relocate, so it's ignored"), *LayerPaths[Stack.Layers[0].Layer], *Entries[Index].Source,
                                     *Entries[Index].Target));
            }
            else
            {
                Valid.Add(Entries[Index]);
            }
        }

        // A source a relocate moved there itself first came from where that relocate's source did
        TArray<FString> Origins;
        Origins.Resize(Valid.Size());
        const auto ComputeOrigin = [&Valid, &Origins](int32 Index, const auto& Self) -> void
        {
            if (!Origins[Index].IsEmpty())
            {
                return;
            }

            Origins[Index] = Valid[Index].Source;
            for (FString Ancestor = Valid[Index].Source; !Ancestor.IsEmpty() && Ancestor != TEXT("/"); Ancestor = GetParentPath(Ancestor))
            {
                for (int32 Other = 0; Other < Valid.Size(); ++Other)
                {
                    if (Valid[Other].Target == Ancestor)
                    {
                        Self(Other, Self);
                        Origins[Index] = ReplacePrefix(Valid[Index].Source, Valid[Other].Target, Origins[Other]);
                        return;
                    }
                }
            }
        };

        for (int32 Index = 0; Index < Valid.Size(); ++Index)
        {
            ComputeOrigin(Index, ComputeOrigin);
            Stack.IncrementalSourceToTarget.Add(MakePathPair(Valid[Index].Source, Valid[Index].Target));
            if (FindRelocate(Stack.IncrementalTargetToSource, Valid[Index].Target) < 0)
            {
                Stack.IncrementalTargetToSource.Add(MakePathPair(Valid[Index].Target, Valid[Index].Source));
            }

            if (FindRelocate(Stack.RelocatesSourceToTarget, Origins[Index]) < 0)
            {
                Stack.RelocatesSourceToTarget.Add(MakePathPair(Origins[Index], Valid[Index].Target));
            }
        }
    }

    // _FilterRelocationsForPath: the relocates at and under a path, as a deferred function with the root identity, which an arc's mapping
    // goes through so what it brings lands where the relocates put it
    FUSDMapFunction GetRelocatesExpression(int32 StackIndex, const FString& Path)
    {
        FUSDLayerStack& Stack = Stacks[StackIndex];
        if (const FUSDMapFunction* Existing = Stack.RelocatesExpressions.Find(Path))
        {
            return *Existing;
        }

        TArray<FUSDPathPair> Pairs;
        TArray<FString>      SeenTargets;
        for (const FUSDPathPair& Relocate : Stack.RelocatesSourceToTarget)
        {
            if (HasPathPrefix(Relocate.Source, Path) && !Relocate.Target.IsEmpty())
            {
                Pairs.Add(Relocate);
                SeenTargets.Add(Relocate.Target);
            }
        }

        for (const FUSDPathPair& Relocate : Stack.IncrementalSourceToTarget)
        {
            if (HasPathPrefix(Relocate.Source, Path) && !Relocate.Target.IsEmpty() && !SeenTargets.Contains(Relocate.Target) && FindRelocate(Pairs, Relocate.Source) < 0)
            {
                Pairs.Add(Relocate);
                SeenTargets.Add(Relocate.Target);
            }
        }

        Pairs.Add(MakePathPair(FString(TEXT("/")), FString(TEXT("/"))));
        const FUSDMapFunction Expression = FUSDMapFunction::Deferred(FUSDMapFunction::Create(::Move(Pairs)));
        Stack.RelocatesExpressions.Add(Path, Expression);
        return Expression;
    }

    // _CreateMapExpressionForArc: the arc's source mapped to the node's path, and on through the relocates its layer stack makes there
    FUSDMapFunction CreateArcMap(const FString& Source, const FString& NodePath, int32 Stack)
    {
        const FString         Target = StripVariantSelections(NodePath);
        const FUSDMapFunction Arc    = FUSDMapFunction::Create(Source, Target);
        return Stacks[Stack].HasRelocates() ? GetRelocatesExpression(Stack, Target).Compose(Arc) : Arc;
    }

    const FUSDSpec* FindStackSpec(int32 Stack, int32 StackLayer, const FString& Path) const
    {
        return USD::FindSpec(*Layers[Stacks[Stack].Layers[StackLayer].Layer], Path);
    }

    bool HasSpecs(int32 Stack, const FString& Path) const
    {
        for (int32 Index = 0; Index < Stacks[Stack].Layers.Size(); ++Index)
        {
            if (FindStackSpec(Stack, Index, Path))
            {
                return true;
            }
        }

        return false;
    }

    bool HasField(int32 Stack, const FString& Path, const CHAR_T* Field) const
    {
        for (int32 Index = 0; Index < Stacks[Stack].Layers.Size(); ++Index)
        {
            const FUSDSpec* Spec = FindStackSpec(Stack, Index, Path);
            if (Spec && USD::FindField(*Spec, Field))
            {
                return true;
            }
        }

        return false;
    }

    // A list op field composed across a site's layers, weakest first; a reference's or payload's asset path is evaluated and anchored to its layer
    // first, so the same path written in two places is two arcs, and one whose expression fails or gives nothing isn't there
    TArray<FUSDListItem> ComposeSiteList(int32 Stack, const FString& Path, const CHAR_T* Field, EUSDValueType ListOpType) const
    {
        TArray<FUSDListItem> List;
        for (int32 Index = Stacks[Stack].Layers.Size() - 1; Index >= 0; --Index)
        {
            const FUSDSpec*  Spec   = FindStackSpec(Stack, Index, Path);
            const FUSDValue* ListOp = Spec ? USD::FindField(*Spec, Field) : nullptr;
            if (!ListOp || ListOp->Type != ListOpType)
            {
                continue;
            }

            const int32 Layer = Stacks[Stack].Layers[Index].Layer;
            if (ListOp->Type != EUSDValueType::ReferenceListOp && ListOp->Type != EUSDValueType::PayloadListOp)
            {
                ApplyListOp(List, *ListOp, Layer);
                continue;
            }

            FUSDValue Anchored = *ListOp;
            DetachChildren(Anchored);
            for (FUSDValue& Part : *Anchored.Children)
            {
                if (!Part.Children)
                {
                    continue;
                }

                DetachChildren(Part);
                for (int32 Item = 0; Item < Part.Children->Size();)
                {
                    FString& Asset = (*Part.Children)[Item].Strings[0];
                    FString  Evaluated;
                    if (!EvaluateExpression(Asset, Stacks[Stack].Variables, Evaluated) || (Evaluated.IsEmpty() && !Asset.IsEmpty()))
                    {
                        Part.Children->RemoveAt(Item);
                        continue;
                    }

                    Asset = AnchorAssetPath(Evaluated, Layer);
                    ++Item;
                }
            }

            ApplyListOp(List, Anchored, Layer);
        }

        return List;
    }

    // The specs at a node's site, strongest layer first
    void GetSiteSpecs(const FUSDGraph& Graph, int32 NodeIndex, const FString& Path, TArray<FUSDOpinion>& OutOpinions) const
    {
        const FUSDNode& Node = Graph.Nodes[NodeIndex];
        for (int32 Index = 0; Index < Stacks[Node.Stack].Layers.Size(); ++Index)
        {
            if (const FUSDSpec* Spec = FindStackSpec(Node.Stack, Index, Path))
            {
                const FUSDStackLayer& StackLayer = Stacks[Node.Stack].Layers[Index];
                FUSDOpinion& Opinion = OutOpinions.Emplace();
                Opinion.Spec       = Spec;
                Opinion.Node       = NodeIndex;
                Opinion.Stack      = Node.Stack;
                Opinion.Layer      = StackLayer.Layer;
                Opinion.StackLayer = Index;
                Opinion.Offset     = Node.Offset + Node.Scale * StackLayer.Offset;
                Opinion.Scale      = Node.Scale * StackLayer.Scale;
            }
        }
    }

    // ---- Tasks ----------------------------------------------------------------------------------------------------------------------

    // _ScanArcs: the arc tasks a node's site has fields for
    uint32 ScanArcs(const FUSDIndexer& Indexer, int32 NodeIndex) const
    {
        uint32 Tasks = USDTask::All & ~(USDTask::EvalNodeRelocations | USDTask::EvalNodeInherits | USDTask::EvalNodeVariantSets | USDTask::EvalNodeReferences |
                                        USDTask::EvalNodePayloads | USDTask::EvalNodeSpecializes);
        const FUSDNode& Node = Indexer.Graph->Nodes[NodeIndex];
        if (!CanContributeSpecs(Node))
        {
            return Tasks;
        }

        // Relocates are the layer stack's, so any node there may be a relocate's target
        Tasks |= Stacks[Node.Stack].HasRelocates() ? USDTask::EvalNodeRelocations : USDTask::None;
        if (!Node.bHasSpecs)
        {
            return Tasks;
        }

        for (int32 Index = 0; Index < Stacks[Node.Stack].Layers.Size(); ++Index)
        {
            const FUSDSpec* Spec = FindStackSpec(Node.Stack, Index, Node.Path);
            if (!Spec)
            {
                continue;
            }

            Tasks |= USD::FindField(*Spec, TEXT("inheritPaths")) ? USDTask::EvalNodeInherits : USDTask::None;
            Tasks |= USD::FindField(*Spec, TEXT("variantSetNames")) ? USDTask::EvalNodeVariantSets : USDTask::None;
            Tasks |= USD::FindField(*Spec, TEXT("references")) ? USDTask::EvalNodeReferences : USDTask::None;
            Tasks |= USD::FindField(*Spec, TEXT("payload")) ? USDTask::EvalNodePayloads : USDTask::None;
            Tasks |= USD::FindField(*Spec, TEXT("specializes")) ? USDTask::EvalNodeSpecializes : USDTask::None;
        }

        return Tasks;
    }

    // _ScanAncestralArcs: whether a site's ancestors, those the node still contributes at, author variant sets
    uint32 ScanAncestralArcs(const FUSDIndexer& Indexer, int32 NodeIndex) const
    {
        uint32 Tasks = USDTask::All & ~USDTask::EvalAncestralVariantSets;
        const FUSDNode& Node = Indexer.Graph->Nodes[NodeIndex];
        if (Node.Path == TEXT("/"))
        {
            return Tasks;
        }

        FString Path = GetParentPath(Node.Path);
        if (Node.RestrictionDepth != 0)
        {
            for (int32 Count = CountPathElements(Path); Count >= Node.RestrictionDepth && Path != TEXT("/"); --Count)
            {
                Path = GetParentPath(Path);
            }
        }

        for (; !Path.IsEmpty() && Path != TEXT("/"); Path = GetParentPath(Path))
        {
            if (HasField(Node.Stack, Path, TEXT("variantSetNames")))
            {
                Tasks |= USDTask::EvalAncestralVariantSets;
            }
        }

        return Tasks;
    }

    void AddTasksForNodeRecursively(FUSDIndexer& Indexer, int32 NodeIndex, uint32 Tasks) const
    {
        const TArray<int32> Children = Indexer.Graph->Nodes[NodeIndex].Children;
        for (int32 Child : Children)
        {
            AddTasksForNodeRecursively(Indexer, Child, Tasks);
        }

        if ((Tasks & USDTask::EvalImpliedRelocations) && Indexer.Graph->Nodes[NodeIndex].Arc != EUSDArc::Relocate)
        {
            Tasks &= ~USDTask::EvalImpliedRelocations;
        }

        Tasks &= ScanArcs(Indexer, NodeIndex);
        if (Tasks & USDTask::AncestralVariants)
        {
            Tasks &= ScanAncestralArcs(Indexer, NodeIndex);
        }

        for (uint32 Type : { USDTask::EvalNodeVariantSets, USDTask::EvalAncestralVariantSets, USDTask::EvalNodeSpecializes, USDTask::EvalNodeInherits,
                             USDTask::EvalNodePayloads, USDTask::EvalNodeReferences, USDTask::EvalNodeRelocations, USDTask::EvalImpliedRelocations })
        {
            if (Tasks & Type)
            {
                FUSDTask Task;
                Task.Type = Type;
                Task.Node = NodeIndex;
                AddTask(Indexer, ::Move(Task));
            }
        }
    }

    void AddTasksForRootNode(FUSDIndexer& Indexer) const
    {
        uint32 Tasks = USDTask::All & ~USDTask::AncestralVariants;
        if (!Indexer.bEvalVariants)
        {
            Tasks &= ~USDTask::Variants;
        }

        AddTasksForNodeRecursively(Indexer, 0, Tasks);
    }

    void AddTasksForNode(FUSDIndexer& Indexer, int32 NodeIndex, uint32 Tasks) const
    {
        const FUSDGraph& Graph = *Indexer.Graph;
        if (Tasks & USDTask::EvalImpliedClasses)
        {
            if (IsClassBasedArc(Graph.Nodes[NodeIndex].Arc))
            {
                const int32 Start = FindStartingNodeForImpliedClasses(Graph, NodeIndex);
                if (Start >= 0)
                {
                    FUSDTask Task;
                    Task.Type = USDTask::EvalImpliedClasses;
                    Task.Node = Start;
                    AddTask(Indexer, ::Move(Task));
                }
            }
            else if (HasClassBasedChild(Graph, NodeIndex))
            {
                FUSDTask Task;
                Task.Type = USDTask::EvalImpliedClasses;
                Task.Node = NodeIndex;
                AddTask(Indexer, ::Move(Task));
            }
        }

        if ((Tasks & USDTask::EvalImpliedSpecializes) && Indexer.bEvalImpliedSpecializes && HasSpecializesInSubtree(Graph, NodeIndex))
        {
            FUSDTask Task;
            Task.Type = USDTask::EvalImpliedSpecializes;
            Task.Node = NodeIndex;
            AddTask(Indexer, ::Move(Task));
        }

        if (!Indexer.bEvalVariants)
        {
            Tasks &= ~USDTask::Variants;
        }

        AddTasksForNodeRecursively(Indexer, NodeIndex, Tasks);
    }

    bool RunTasks(FUSDIndexer& Indexer)
    {
        for (FUSDTask Task = PopTask(Indexer); Task.Type != USDTask::None; Task = PopTask(Indexer))
        {
            if (!Error.IsEmpty())
            {
                return false;
            }

            switch (Task.Type)
            {
            case USDTask::EvalNodeRelocations:
                EvalNodeRelocations(Indexer, Task.Node);
                break;
            case USDTask::EvalImpliedRelocations:
                EvalImpliedRelocations(Indexer, Task.Node);
                break;
            case USDTask::EvalNodeReferences:
                EvalRefOrPayloadArcs(Indexer, Task.Node, EUSDArc::Reference);
                break;
            case USDTask::EvalNodePayloads:
                EvalRefOrPayloadArcs(Indexer, Task.Node, EUSDArc::Payload);
                break;
            case USDTask::EvalNodeInherits:
                EvalClassBasedArcs(Indexer, Task.Node, EUSDArc::Inherit);
                break;
            case USDTask::EvalNodeSpecializes:
                EvalClassBasedArcs(Indexer, Task.Node, EUSDArc::Specialize);
                break;
            case USDTask::EvalImpliedClasses:
                EvalImpliedClasses(Indexer, Task.Node);
                break;
            case USDTask::EvalImpliedSpecializes:
                if (Indexer.Graph->Nodes[Task.Node].Parent >= 0)
                {
                    PropagateSpecializesToRoot(Indexer, Task.Node);
                }

                break;
            case USDTask::EvalNodeVariantSets:
                if (CanContributeSpecs(Indexer.Graph->Nodes[Task.Node]))
                {
                    EvalVariantSetsAtSite(Indexer, Task.Node, Indexer.Graph->Nodes[Task.Node].Path, false);
                }

                break;
            case USDTask::EvalAncestralVariantSets:
                EvalAncestralVariantSets(Indexer, Task.Node);
                break;
            case USDTask::EvalNodeVariantAuthored:
            case USDTask::EvalAncestralVariantAuthored:
                EvalAuthoredVariant(Indexer, Task, Task.Type == USDTask::EvalAncestralVariantAuthored);
                break;
            case USDTask::EvalNodeVariantFallback:
            case USDTask::EvalAncestralVariantFallback:
                EvalFallbackVariant(Indexer, Task, Task.Type == USDTask::EvalAncestralVariantFallback);
                break;
            default:
                break;
            }
        }

        return Error.IsEmpty();
    }

    // ---- Arcs -----------------------------------------------------------------------------------------------------------------------

    // _CheckForCycle: an arc to a site at, above or below one the index already reaches through the chain of nodes and frames above
    // the new node's parent; variants never make one, and nor do implied classes under a relocation
    bool IsCycle(const FUSDIndexer& Indexer, int32 Parent, int32 Origin, EUSDArc Arc, int32 Stack, const FString& Path) const
    {
        if (IsClassBasedArc(Arc) && Parent != Origin)
        {
            FUSDFrameIterator It(Indexer.Graph, Parent, Indexer.PreviousFrame);
            while (It.IsValid() && IsClassBasedArc(It.GetArcType()))
            {
                It.Next();
            }

            if (It.IsValid() && It.GetArcType() == EUSDArc::Relocate)
            {
                return false;
            }
        }

        if (Arc == EUSDArc::Variant)
        {
            return false;
        }

        FString ChildPath = Path;
        for (FUSDFrameIterator It(Indexer.Graph, Parent, Indexer.PreviousFrame); It.IsValid(); It.NextFrame())
        {
            for (int32 Node = It.GetNode(); Node >= 0; Node = It.GetGraph().Nodes[Node].Parent)
            {
                const FUSDNode& Ancestor = It.GetGraph().Nodes[Node];
                if (Ancestor.Stack == Stack && (HasPathPrefix(Ancestor.Path, ChildPath) || HasPathPrefix(ChildPath, Ancestor.Path)))
                {
                    return true;
                }
            }

            if (const FUSDFrame* Frame = It.GetFrame())
            {
                const FString& Current = It.GetGraph().Nodes[0].Path;
                ChildPath = Current == ChildPath ? Frame->RequestedPath : ReplacePrefix(Frame->RequestedPath, Current, ChildPath);
            }
        }

        return false;
    }

    // _AddArc: a new node under Parent for the site, with its ancestral opinions built in a prim index of their own when asked, and tasks
    // queued for everything it brings
    int32 AddArc(FUSDIndexer& Indexer, EUSDArc Type, int32 Parent, int32 Origin, int32 Stack, const FString& Path, const FUSDMapFunction& Map, double Offset, double Scale,
                 int32 SiblingNum, int32 NamespaceDepth, FUSDArcOptions ArcOptions)
    {
        FUSDGraph& Graph = *Indexer.Graph;
        if (IsCycle(Indexer, Parent, Origin, Type, Stack, Path))
        {
            Warn(FString::Printf(TEXT("an arc to %s in %s makes a cycle, so it's skipped"), *Path, *LayerPaths[Stacks[Stack].Layers[0].Layer]));
            return -1;
        }

        ArcOptions.bSkipDuplicates = ArcOptions.bSkipDuplicates || (Indexer.PreviousFrame && Indexer.PreviousFrame->bSkipDuplicateNodes);
        if (ArcOptions.bSkipDuplicates && IsDuplicate(Indexer, Parent, Stack, Path))
        {
            return -1;
        }

        if (Graph.Nodes.Size() >= MAX_INDEX_NODES)
        {
            Fail(FString::Printf(TEXT("a prim's composition has more than %d arcs"), MAX_INDEX_NODES));
            return -1;
        }

        FUSDArcDesc Arc;
        Arc.Type           = Type;
        Arc.Parent         = Parent;
        Arc.Origin         = Origin;
        Arc.MapToParent    = Map;
        Arc.Offset         = Offset;
        Arc.Scale          = Scale;
        Arc.NamespaceDepth = NamespaceDepth;
        Arc.SiblingNum     = SiblingNum;

        int32 NodeIndex = -1;
        if (!ArcOptions.bIncludeAncestral)
        {
            NodeIndex = InsertChildNode(Graph, Stack, Path, Arc);
            if (!ArcOptions.bContributes)
            {
                SetInert(Graph, NodeIndex, true);
                Graph.Nodes[NodeIndex].RestrictionDepth = 1;
            }

            Graph.Nodes[NodeIndex].bHasSpecs = HasSpecs(Stack, Path);
        }
        else
        {
            FUSDFrame Frame;
            Frame.Previous            = Indexer.PreviousFrame;
            Frame.RequestedPath       = Path;
            Frame.ParentGraph         = &Graph;
            Frame.ParentNode          = Parent;
            Frame.ArcType             = Type;
            Frame.bSkipDuplicateNodes = ArcOptions.bSkipDuplicates;

            FUSDGraph Subgraph;
            if (!BuildPrimIndex(Stack, Path, &Frame, false, false, ArcOptions.bContributes, Subgraph))
            {
                return -1;
            }

            if (Graph.Nodes.Size() + Subgraph.Nodes.Size() > MAX_INDEX_NODES)
            {
                Fail(FString::Printf(TEXT("a prim's composition has more than %d arcs"), MAX_INDEX_NODES));
                return -1;
            }

            NodeIndex = InsertChildSubgraph(Graph, ::Move(Subgraph), Arc);
        }

        if (ArcOptions.bCopyAncestorFlag)
        {
            Graph.Nodes[NodeIndex].bDueToAncestor = Graph.Nodes[Origin].bDueToAncestor;
            Graph.Nodes[NodeIndex].bDirect        = Graph.Nodes[Origin].bDirect;
        }
        else
        {
            Graph.Nodes[NodeIndex].bDirect = true;
        }

        // A subtree built for the arc's ancestral opinions depends directly on this prim as a whole
        if (ArcOptions.bIncludeAncestral && !Indexer.PreviousFrame)
        {
            TArray<int32> Subtree;
            AppendStrengthOrder(Graph, NodeIndex, Subtree);
            for (int32 Node : Subtree)
            {
                Graph.Nodes[Node].bDirect = Graph.Nodes[NodeIndex].bDirect || Graph.Nodes[Node].bDirect;
            }
        }

        uint32 Tasks = ArcOptions.Tasks;
        if (ArcOptions.bIncludeAncestral)
        {
            Tasks &= ~USDTask::ExpressedArcs;
        }

        if (!(Indexer.bEvalVariants && ArcOptions.bIncludeAncestral))
        {
            Tasks &= ~USDTask::AncestralVariants;
        }

        if (!ArcOptions.bIncludeAncestral)
        {
            Tasks &= ~USDTask::EvalImpliedSpecializes;
        }

        AddTasksForNode(Indexer, NodeIndex, Tasks);
        if (Graph.Nodes[NodeIndex].Path == TEXT("/"))
        {
            InertSubtree(Graph, NodeIndex);
        }

        return NodeIndex;
    }

    int32 AddArc(FUSDIndexer& Indexer, EUSDArc Type, int32 Parent, int32 Origin, int32 Stack, const FString& Path, const FUSDMapFunction& Map, int32 SiblingNum,
                 FUSDArcOptions ArcOptions = FUSDArcOptions())
    {
        const int32 NamespaceDepth = CountNonVariantElements(Indexer.Graph->Nodes[Parent].Path);
        return AddArc(Indexer, Type, Parent, Origin, Stack, Path, Map, 0.0, 1.0, SiblingNum, NamespaceDepth, ArcOptions);
    }

    // Pcp_BuildPrimIndex for a site an arc reaches: its ancestors' index first, carried down to it, then its own arcs, without the
    // variants and implied specializes the index it joins evaluates
    bool BuildPrimIndex(int32 Stack, const FString& Path, FUSDFrame* Frame, bool bEvalImpliedSpecializes, bool bEvalVariants, bool bRootContributes, FUSDGraph& OutGraph)
    {
        if (Path == TEXT("/") || IsVariantSelectionPath(Path))
        {
            OutGraph = FUSDGraph();
            FUSDNode& Root = OutGraph.Nodes.Emplace();
            Root.Stack     = Stack;
            Root.Path      = Path;
            Root.bHasSpecs = HasSpecs(Stack, Path);
            if (Path == TEXT("/"))
            {
                return true;
            }

            SetInert(OutGraph, 0, !bRootContributes);
        }
        else
        {
            if (!BuildPrimIndex(Stack, GetParentPath(Path), Frame, bEvalImpliedSpecializes, bEvalVariants, true, OutGraph))
            {
                return false;
            }

            // A site under an instance sees what the instance's arcs bring, as the instance's own descendants do
            if (IsInstanceableIndex(OutGraph))
            {
                DisableNonInstanceableNodes(OutGraph, 0);
            }

            AppendChildName(OutGraph, Path);
            if (!bRootContributes)
            {
                SetInert(OutGraph, 0, true);
            }

            if (ElideIfProhibited(OutGraph))
            {
                return true;
            }
        }

        FUSDIndexer Indexer;
        Indexer.Graph                   = &OutGraph;
        Indexer.PreviousFrame           = Frame;
        Indexer.bEvalImpliedSpecializes = bEvalImpliedSpecializes;
        Indexer.bEvalVariants           = bEvalVariants;
        AddTasksForRootNode(Indexer);
        return RunTasks(Indexer);
    }

    // The graph of a prim's parent moved down to the prim: every site gets the child's name, and only nodes with specs keep looking for them
    void AppendChildName(FUSDGraph& Graph, const FString& ChildPath) const
    {
        const FString ParentPath = GetParentPath(ChildPath);
        const FString Name       = GetPathName(ChildPath);
        for (int32 Index = 0; Index < Graph.Nodes.Size(); ++Index)
        {
            FUSDNode& Node = Graph.Nodes[Index];
            Node.Path = Node.Path == ParentPath ? ChildPath : GetChildPath(Node.Path, Name);
            if (Node.bHasSpecs)
            {
                Node.bHasSpecs = HasSpecs(Node.Stack, Node.Path);
            }

            if (Index != 0)
            {
                Node.bDueToAncestor = true;
                Node.bDirect        = false;
            }
        }
    }

    // ---- References and payloads ----------------------------------------------------------------------------------------------------

    // _EvalRefOrPayloadArcs: each reference or payload a node's site composes, to its prim or the layer's default prim, with its offset, that
    // of the layer authoring it and the ratio of their rates
    void EvalRefOrPayloadArcs(FUSDIndexer& Indexer, int32 NodeIndex, EUSDArc Arc)
    {
        // A payload that isn't loaded isn't composed, as Pcp leaves out a payload whose prim isn't in the stage's load set
        const FUSDNode Node = Indexer.Graph->Nodes[NodeIndex];
        if (!CanContributeSpecs(Node) || (Arc == EUSDArc::Payload && !Options.bLoadPayloads))
        {
            return;
        }

        const TArray<FUSDListItem> Items = Arc == EUSDArc::Reference ? ComposeSiteList(Node.Stack, Node.Path, TEXT("references"), EUSDValueType::ReferenceListOp)
                                                                      : ComposeSiteList(Node.Stack, Node.Path, TEXT("payload"), EUSDValueType::PayloadListOp);
        for (int32 Index = 0; Index < Items.Size(); ++Index)
        {
            const FUSDValue& Item  = Items[Index].Value;
            const FString&   Asset = Item.Strings[0];
            FString          Prim  = Item.Strings[1];
            if (!Prim.IsEmpty() && !IsClassOrArcTarget(Prim))
            {
                Warn(FString::Printf(TEXT("%s names %s, which isn't a prim path, so it's skipped"), *Node.Path, *Prim));
                continue;
            }

            double Offset = GetDouble(Item, 0);
            double Scale  = GetDouble(Item, 1);
            const bool bInternal = Asset.IsEmpty();
            if (Scale <= 0.0 || !std::isfinite(Scale) || !std::isfinite(Offset))
            {
                Warn(FString::Printf(TEXT("%s has an arc offset that can't be inverted, so it's ignored"), *Node.Path));
                Offset = 0.0;
                Scale  = 1.0;
            }
            else if (!bInternal)
            {
                for (const FUSDStackLayer& StackLayer : Stacks[Node.Stack].Layers)
                {
                    if (StackLayer.Layer == Items[Index].Layer)
                    {
                        Offset = StackLayer.Offset + StackLayer.Scale * Offset;
                        Scale  = StackLayer.Scale * Scale;
                        break;
                    }
                }
            }

            int32 Stack = Node.Stack;
            if (!bInternal)
            {
                const int32 Layer = LoadLayer(ResolveAssetPath(Items[Index].Layer, Asset));
                if (Layer < 0)
                {
                    continue;
                }

                Stack = GetLayerStack(Layer, Node.Stack);
                const double SourceRate = GetTimeCodesPerSecond(Items[Index].Layer);
                const double TargetRate = Stacks[Stack].TimeCodesPerSecond;
                Scale *= SourceRate != TargetRate ? SourceRate / TargetRate : 1.0;
            }

            if (Prim.IsEmpty())
            {
                const FUSDSpec*  Root    = USD::FindSpec(*Layers[Stacks[Stack].Layers[0].Layer], FString(TEXT("/")));
                const FUSDValue* Default = Root ? USD::FindField(*Root, TEXT("defaultPrim")) : nullptr;
                if (!Default || Default->Strings.IsEmpty() || Default->Strings[0].IsEmpty())
                {
                    Warn(FString::Printf(TEXT("%s has no defaultPrim for the reference from %s"), *LayerPaths[Stacks[Stack].Layers[0].Layer], *Node.Path));
                    continue;
                }

                Prim = Default->Strings[0].StartsWith(TEXT("/")) ? Default->Strings[0] : FString(TEXT("/")) + Default->Strings[0];
                if (!IsClassOrArcTarget(Prim))
                {
                    Warn(FString::Printf(TEXT("%s has the defaultPrim %s, which isn't a prim, for the reference from %s"), *LayerPaths[Stacks[Stack].Layers[0].Layer], *Prim, *Node.Path));
                    continue;
                }
            }

            // A reference maps only its prim, an internal one the rest of namespace too
            FUSDMapFunction Map = CreateArcMap(Prim, Node.Path, Node.Stack);
            if (bInternal)
            {
                Map = Map.AddRootIdentity();
            }

            FUSDArcOptions ArcOptions;
            ArcOptions.bIncludeAncestral = !IsRootPrimPath(Prim);
            AddArc(Indexer, Arc, NodeIndex, NodeIndex, Stack, Prim, Map, Offset, Scale, Index, CountNonVariantElements(Node.Path), ArcOptions);
            if (!Error.IsEmpty())
            {
                return;
            }
        }
    }

    // ---- Relocates ------------------------------------------------------------------------------------------------------------------

    // _ElideRelocatedSubtrees: under a relocate node, the sites another relocate moves elsewhere
    void ElideRelocatedSubtrees(FUSDGraph& Graph, int32 NodeIndex) const
    {
        const TArray<int32> Children = Graph.Nodes[NodeIndex].Children;
        for (int32 Child : Children)
        {
            const FUSDNode& Node = Graph.Nodes[Child];
            if (Node.Arc == EUSDArc::Relocate)
            {
                continue;
            }

            if (CanContributeSpecs(Node) && FindRelocate(Stacks[Node.Stack].IncrementalSourceToTarget, Node.Path) >= 0)
            {
                ElideSubtree(Graph, Child);
                continue;
            }

            ElideRelocatedSubtrees(Graph, Child);
        }
    }

    // _EvalNodeRelocations: at a relocate's target the prim's content comes from its source, by a relocate arc with the source's
    // ancestral opinions, and what the node's other arcs brought from before the relocate is dropped
    void EvalNodeRelocations(FUSDIndexer& Indexer, int32 NodeIndex)
    {
        const FUSDNode Node = Indexer.Graph->Nodes[NodeIndex];
        if (!CanContributeSpecs(Node))
        {
            return;
        }

        const int32 Found = FindRelocate(Stacks[Node.Stack].IncrementalTargetToSource, Node.Path);
        if (Found < 0)
        {
            return;
        }

        const FString Source = Stacks[Node.Stack].IncrementalTargetToSource[Found].Target;
        for (int32 Child : Node.Children)
        {
            if (Indexer.Graph->Nodes[Child].Arc != EUSDArc::Variant)
            {
                ElideSubtree(*Indexer.Graph, Child);
            }
        }

        FUSDArcOptions ArcOptions;
        ArcOptions.bContributes      = false;
        ArcOptions.bIncludeAncestral = true;
        const int32 Relocated = AddArc(Indexer, EUSDArc::Relocate, NodeIndex, NodeIndex, Node.Stack, Source, FUSDMapFunction::Identity(), 0, ArcOptions);
        if (Relocated >= 0)
        {
            if (HasSpecs(Node.Stack, Source))
            {
                Warn(FString::Printf(TEXT("%s has opinions at %s, which is relocated, so they're ignored"), *LayerPaths[Stacks[Node.Stack].Layers[0].Layer], *Source));
            }

            ElideRelocatedSubtrees(*Indexer.Graph, Relocated);
        }
    }

    // _EvalImpliedRelocations: a relocate under an arc implied on the arc's parent, so its layer stack sees the source too
    void EvalImpliedRelocations(FUSDIndexer& Indexer, int32 NodeIndex)
    {
        const FUSDNode Node = Indexer.Graph->Nodes[NodeIndex];
        if (Node.Arc != EUSDArc::Relocate || Node.bDueToAncestor || Node.Parent < 0)
        {
            return;
        }

        const FUSDNode Parent      = Indexer.Graph->Nodes[Node.Parent];
        const int32    Grandparent = Parent.Parent;
        if (Grandparent < 0)
        {
            return;
        }

        const FString Source = Parent.MapToParent.MapSourceToTarget(Node.Path);
        if (Source.IsEmpty())
        {
            return;
        }

        for (int32 Child : Indexer.Graph->Nodes[Grandparent].Children)
        {
            if (Indexer.Graph->Nodes[Child].Path == Source && Indexer.Graph->Nodes[Child].Arc == EUSDArc::Relocate)
            {
                return;
            }
        }

        FUSDArcOptions ArcOptions;
        ArcOptions.bContributes = false;
        AddArc(Indexer, EUSDArc::Relocate, Grandparent, NodeIndex, Indexer.Graph->Nodes[Grandparent].Stack, Source, FUSDMapFunction::Identity(), 0, ArcOptions);
    }

    // _ElidePrimIndexIfProhibited: a relocate's source is no longer a prim, so its index contributes nothing
    bool ElideIfProhibited(FUSDGraph& Graph) const
    {
        TArray<int32> Order;
        AppendStrengthOrder(Graph, 0, Order);
        bool bProhibited = false;
        for (int32 Node : Order)
        {
            const FUSDNode& Site = Graph.Nodes[Node];
            bProhibited = bProhibited || (!Site.bInert && !Site.bCulled && !IsUnderCulled(Graph, Node) && Stacks[Site.Stack].HasRelocates() &&
                                          FindRelocate(Stacks[Site.Stack].IncrementalSourceToTarget, Site.Path) >= 0);
        }

        if (!bProhibited)
        {
            return false;
        }

        SetInert(Graph, 0, true);
        const TArray<int32> Children = Graph.Nodes[0].Children;
        for (int32 Child : Children)
        {
            ElideSubtree(Graph, Child);
        }

        return true;
    }

    // ---- Inherits, specializes and implied classes ----------------------------------------------------------------------------------

    void EvalClassBasedArcs(FUSDIndexer& Indexer, int32 NodeIndex, EUSDArc Arc)
    {
        const FUSDNode Node = Indexer.Graph->Nodes[NodeIndex];
        if (!CanContributeSpecs(Node))
        {
            return;
        }

        const TArray<FUSDListItem> Items = ComposeSiteList(Node.Stack, Node.Path, Arc == EUSDArc::Inherit ? TEXT("inheritPaths") : TEXT("specializes"), EUSDValueType::PathListOp);
        for (int32 Index = 0; Index < Items.Size(); ++Index)
        {
            const FString& Path = Items[Index].Value.Strings[0];
            if (!IsClassOrArcTarget(Path))
            {
                Warn(FString::Printf(TEXT("%s names %s, which isn't a prim path, so it's skipped"), *Node.Path, *Path));
                continue;
            }

            // A class arc maps the class to the instance, and every other path to itself
            const FUSDMapFunction Map = CreateArcMap(Path, Node.Path, Node.Stack).AddRootIdentity();
            AddClassBasedArc(Indexer, Path, Arc, NodeIndex, NodeIndex, Map, Index, -1, FString());
            if (!Error.IsEmpty())
            {
                return;
            }
        }
    }

    // _AddClassBasedArc: an inherit or specializes arc, unless the parent already has one to the site; a specializes arc below the root
    // is an inert placeholder whose copy at the root carries its opinions, as specializes are weaker than everything else
    int32 AddClassBasedArc(FUSDIndexer& Indexer, const FString& InheritPath, EUSDArc Arc, int32 Parent, int32 Origin, const FUSDMapFunction& Map, int32 SiblingNum,
                           int32 IgnoreStack, const FString& IgnorePath)
    {
        FUSDGraph& Graph = *Indexer.Graph;
        if (InheritPath.IsEmpty())
        {
            return -1;
        }

        // Under a relocate node an implied arc is told apart by its kind, its origin's depth and its mapping, as the sites there needn't mean
        // anything
        const int32             ParentStack = Graph.Nodes[Parent].Stack;
        const FUSDFrameIterator ParentFrame(Indexer.Graph, Parent, Indexer.PreviousFrame);
        int32 Existing = -1;
        if (ParentFrame.GetArcType() != EUSDArc::Relocate)
        {
            Existing = FindMatchingChild(Graph, Parent, ParentStack, InheritPath);
        }
        else
        {
            for (int32 Child : Graph.Nodes[Parent].Children)
            {
                const FUSDNode& Node = Graph.Nodes[Child];
                if (Existing < 0 && Node.Arc == Arc && Node.Origin >= 0 && GetDepthBelowIntroduction(Graph, Node.Origin) == GetDepthBelowIntroduction(Graph, Origin) &&
                    Node.MapToParent == Map)
                {
                    Existing = Child;
                }
            }
        }

        if (Existing >= 0)
        {
            // For a specializes arc implied to the root, the one with the stronger origin is kept
            const bool bImpliedToRoot = Arc == EUSDArc::Specialize && Parent == 0 && Graph.Nodes[0].Arc == EUSDArc::Root && Parent != Origin;
            if (!bImpliedToRoot || CompareNodeStrength(Graph, Origin, Graph.Nodes[Existing].Origin) != -1)
            {
                return Existing;
            }

            InertSubtree(Graph, Existing);
        }

        FUSDArcOptions ArcOptions;
        if (Arc == EUSDArc::Specialize && (Parent != 0 || Indexer.PreviousFrame))
        {
            ArcOptions.bContributes      = false;
            ArcOptions.bIncludeAncestral = false;
            ArcOptions.Tasks             = USDTask::None;
            const int32 Placeholder = AddArc(Indexer, Arc, Parent, Origin, ParentStack, InheritPath, Map, SiblingNum, ArcOptions);
            if (!Indexer.PreviousFrame && Placeholder >= 0 && !IsRelocatesPlaceholder(Graph, Placeholder))
            {
                const int32 Propagated = PropagateNodeToRoot(Indexer, Placeholder);
                if (Propagated >= 0 && Graph.Nodes[Propagated].Origin != Placeholder)
                {
                    AddTasksForNode(Indexer, Placeholder, USDTask::EvalImpliedClasses);
                }

                return Propagated;
            }

            return Placeholder;
        }

        // An implied arc that maps back to its parent, or to the site it's implied from, only carries the class on up
        ArcOptions.bContributes      = InheritPath != Graph.Nodes[Parent].Path && !(ParentStack == IgnoreStack && InheritPath == IgnorePath);
        ArcOptions.bSkipDuplicates   = ArcOptions.bContributes;
        ArcOptions.bIncludeAncestral = ArcOptions.bContributes && !IsRootPrimPath(InheritPath);
        return AddArc(Indexer, Arc, Parent, Origin, ParentStack, InheritPath, Map, SiblingNum, ArcOptions);
    }

    // _PropagateNodeToRoot: a copy of a specializes node under the root, mapped there directly
    int32 PropagateNodeToRoot(FUSDIndexer& Indexer, int32 Source)
    {
        const FUSDNode Node     = Indexer.Graph->Nodes[Source];
        const int32    Existing = FindMatchingChild(*Indexer.Graph, 0, Node.Stack, Node.Path);
        if (Existing >= 0)
        {
            return Existing;
        }

        FUSDArcOptions ArcOptions;
        ArcOptions.bSkipDuplicates   = true;
        ArcOptions.bIncludeAncestral = !IsRootPrimPath(Node.Path);
        ArcOptions.bCopyAncestorFlag = true;
        const int32 NamespaceDepth = CountNonVariantElements(Indexer.Graph->Nodes[0].Path);
        return AddArc(Indexer, Node.Arc, 0, Source, Node.Stack, Node.Path, Node.MapToRoot, Node.Offset, Node.Scale, Node.SiblingNum, NamespaceDepth, ArcOptions);
    }

    // _EvalImpliedSpecializes: every specializes node under a node copied to the root
    void PropagateSpecializesToRoot(FUSDIndexer& Indexer, int32 NodeIndex)
    {
        if (IsRelocatesPlaceholder(*Indexer.Graph, NodeIndex))
        {
            return;
        }

        if (Indexer.Graph->Nodes[NodeIndex].Arc == EUSDArc::Specialize)
        {
            PropagateNodeToRoot(Indexer, NodeIndex);
        }

        const TArray<int32> Children = Indexer.Graph->Nodes[NodeIndex].Children;
        for (int32 Child : Children)
        {
            PropagateSpecializesToRoot(Indexer, Child);
        }
    }

    // _EvalImpliedClasses: the class arcs under a node implied on its parent, across the arc between them with the root identity added, so
    // the parent's layer stack can override the classes the node's inherits
    void EvalImpliedClasses(FUSDIndexer& Indexer, int32 NodeIndex)
    {
        const FUSDGraph& Graph = *Indexer.Graph;
        if (Graph.Nodes[NodeIndex].Parent < 0 || !HasClassBasedChild(Graph, NodeIndex))
        {
            return;
        }

        const FUSDMapFunction Transfer = Graph.Nodes[NodeIndex].MapToParent.AddRootIdentity();
        EvalImpliedClassTree(Indexer, Graph.Nodes[NodeIndex].Parent, NodeIndex, Transfer, true);
    }

    void EvalImpliedClassTree(FUSDIndexer& Indexer, int32 Destination, int32 Source, const FUSDMapFunction& Transfer, bool bSourceIsStartOfTree)
    {
        FUSDGraph& Graph = *Indexer.Graph;
        if (Graph.Nodes[Destination].Arc == EUSDArc::Relocate)
        {
            const FUSDMapFunction Composed = Graph.Nodes[Destination].MapToParent.AddRootIdentity().Compose(Transfer);
            EvalImpliedClassTree(Indexer, Graph.Nodes[Destination].Parent, Source, Composed, bSourceIsStartOfTree);
            FUSDTask Task;
            Task.Type = USDTask::EvalImpliedClasses;
            Task.Node = Destination;
            AddTask(Indexer, ::Move(Task));
            return;
        }

        const int32         Propagated     = GetPropagatedSpecializes(Graph, Source);
        const TArray<int32> SourceChildren = Graph.Nodes[Propagated >= 0 ? Propagated : Source].Children;
        for (int32 SourceChild : SourceChildren)
        {
            const FUSDNode Child = Graph.Nodes[SourceChild];
            if (!IsClassBasedArc(Child.Arc))
            {
                continue;
            }

            // The class the source itself inherits continues the chain the destination already has
            if (bSourceIsStartOfTree && IsClassBasedArc(Graph.Nodes[Source].Arc) &&
                GetDepthBelowIntroduction(Graph, Source) == GetDepthBelowIntroduction(Graph, SourceChild))
            {
                continue;
            }

            const FUSDMapFunction ClassMap = FUSDMapFunction::ImpliedClass(Transfer, Child.MapToParent);
            int32 DestinationChild = -1;
            for (int32 Existing : Graph.Nodes[Destination].Children)
            {
                if (Graph.Nodes[Existing].Origin == SourceChild && !IsPropagatedSpecializes(Graph, Existing))
                {
                    DestinationChild = Existing;
                    break;
                }
            }

            if (DestinationChild < 0)
            {
                const FString InheritPath = DetermineInheritPath(Graph.Nodes[Destination].Path, Child.Path, Transfer);
                DestinationChild = AddClassBasedArc(Indexer, InheritPath, Child.Arc, Destination, SourceChild, ClassMap, Child.SiblingNum, Child.Stack, Child.Path);
                if (!Error.IsEmpty())
                {
                    return;
                }
            }

            if (DestinationChild >= 0 && HasClassBasedChild(Graph, SourceChild))
            {
                const int32 PropagatedChild = GetPropagatedSpecializes(Graph, DestinationChild);
                EvalImpliedClassTree(Indexer, PropagatedChild >= 0 ? PropagatedChild : DestinationChild, SourceChild, Transfer, false);
            }
        }
    }

    // ---- Variants -------------------------------------------------------------------------------------------------------------------

    void EvalVariantSetsAtSite(FUSDIndexer& Indexer, int32 NodeIndex, const FString& SitePath, bool bAncestral)
    {
        const TArray<FUSDListItem> Sets = ComposeSiteList(Indexer.Graph->Nodes[NodeIndex].Stack, SitePath, TEXT("variantSetNames"), EUSDValueType::StringListOp);
        for (int32 Index = 0; Index < Sets.Size(); ++Index)
        {
            FUSDTask Task;
            Task.Type           = bAncestral ? USDTask::EvalAncestralVariantAuthored : USDTask::EvalNodeVariantAuthored;
            Task.Node           = NodeIndex;
            Task.VariantSetPath = SitePath;
            Task.VariantSetName = Sets[Index].Value.Strings[0];
            Task.VariantSetNum  = Index;
            AddTask(Indexer, ::Move(Task));
        }
    }

    void EvalAncestralVariantSets(FUSDIndexer& Indexer, int32 NodeIndex)
    {
        const FUSDNode Node = Indexer.Graph->Nodes[NodeIndex];
        for (FString Path = GetParentPath(Node.Path); !Path.IsEmpty() && Path != TEXT("/"); Path = GetParentPath(Path))
        {
            if (!CanContributeAncestralOpinions(Node, Path))
            {
                continue;
            }

            EvalVariantSetsAtSite(Indexer, NodeIndex, Path, true);
            if (IsVariantSelectionPath(Path))
            {
                break;
            }
        }
    }

    // The selection that wins for a variant set at a node's site: the import's own, a variant node already chosen for it, or the strongest
    // authored one across the nodes the path reaches
    FString ComposeVariantSelection(const FUSDGraph& Graph, int32 NodeIndex, const FString& PathInNode, const FString& SetName) const
    {
        if (const FString* Chosen = Options.VariantSelections.Find(SetName))
        {
            return *Chosen;
        }

        int32   Start     = 0;
        FString StartPath;
        TranslateToRootOrClosest(Graph, NodeIndex, PathInNode, Start, StartPath);

        FString Selection;
        bool    bFound = false;
        TraverseWithPaths(Graph, Start, StartPath, [&](int32 Node, const FString& Path)
        {
            if (Graph.Nodes[Node].Arc == EUSDArc::Variant)
            {
                const FString Introduction = GetPathAtIntroduction(Graph, Node);
                FString Set;
                FString Chosen;
                GetVariantSelection(Introduction, Set, Chosen);
                if (Set == SetName && GetPrimPath(Introduction) == Path)
                {
                    Selection = Chosen;
                    bFound    = true;
                    return false;
                }
            }

            return true;
        });

        if (bFound)
        {
            return Selection;
        }

        TraverseWithPaths(Graph, Start, StartPath, [&](int32 Node, const FString& Path)
        {
            const FUSDNode& Site = Graph.Nodes[Node];
            if (!CanContributeAncestralOpinions(Site, Path))
            {
                return true;
            }

            FString SitePath = Path;
            if (Site.Arc == EUSDArc::Variant)
            {
                const FString Introduction = GetPathAtIntroduction(Graph, Node);
                SitePath = ReplacePrefix(Path, StripVariantSelections(Introduction), Introduction);
            }

            for (int32 Index = 0; Index < Stacks[Site.Stack].Layers.Size(); ++Index)
            {
                const FUSDSpec*  Spec       = FindStackSpec(Site.Stack, Index, SitePath);
                const FUSDValue* Selections = Spec ? USD::FindField(*Spec, TEXT("variantSelection")) : nullptr;
                for (int32 Item = 0; Selections && Item + 1 < Selections->Strings.Size(); Item += 2)
                {
                    // A selection whose expression can't be evaluated leaves the set to weaker ones
                    if (Selections->Strings[Item] == SetName && EvaluateExpression(Selections->Strings[Item + 1], Stacks[Site.Stack].Variables, Selection))
                    {
                        bFound = true;
                        return false;
                    }
                }
            }

            return true;
        });

        return Selection;
    }

    void EvalAuthoredVariant(FUSDIndexer& Indexer, const FUSDTask& Task, bool bAncestral)
    {
        if (!CanContributeAncestralOpinions(Indexer.Graph->Nodes[Task.Node], Task.VariantSetPath))
        {
            return;
        }

        const FString Selection = ComposeVariantSelection(*Indexer.Graph, Task.Node, StripVariantSelections(Task.VariantSetPath), Task.VariantSetName);
        if (Selection.IsEmpty())
        {
            FUSDTask Fallback = Task;
            Fallback.Type = bAncestral ? USDTask::EvalAncestralVariantFallback : USDTask::EvalNodeVariantFallback;
            AddTask(Indexer, ::Move(Fallback));
            return;
        }

        AddVariantArc(Indexer, Task, Selection, bAncestral);
    }

    // The first of the import's fallbacks for the set that the site offers
    void EvalFallbackVariant(FUSDIndexer& Indexer, const FUSDTask& Task, bool bAncestral)
    {
        const FUSDNode Node = Indexer.Graph->Nodes[Task.Node];
        if (!CanContributeAncestralOpinions(Node, Task.VariantSetPath))
        {
            return;
        }

        TArray<FString> Offered;
        const FString SetPath = AppendVariantSelection(Task.VariantSetPath, Task.VariantSetName, FString());
        for (int32 Index = 0; Index < Stacks[Node.Stack].Layers.Size(); ++Index)
        {
            const FUSDSpec*  Spec     = FindStackSpec(Node.Stack, Index, SetPath);
            const FUSDValue* Children = Spec ? USD::FindField(*Spec, TEXT("variantChildren")) : nullptr;
            for (int32 Name = 0; Children && Name < Children->Strings.Size(); ++Name)
            {
                if (!Offered.Contains(Children->Strings[Name]))
                {
                    Offered.Add(Children->Strings[Name]);
                }
            }
        }

        FString Selection;
        if (const TArray<FString>* Fallbacks = Options.VariantFallbacks.Find(Task.VariantSetName))
        {
            for (const FString& Fallback : *Fallbacks)
            {
                if (Offered.Contains(Fallback))
                {
                    Selection = Fallback;
                    break;
                }
            }
        }

        if (Selection.IsEmpty())
        {
            FUSDTask None = Task;
            None.Type = bAncestral ? USDTask::EvalAncestralVariantNone : USDTask::EvalNodeVariantNone;
            AddTask(Indexer, ::Move(None));
            return;
        }

        AddVariantArc(Indexer, Task, Selection, bAncestral);
    }

    // A variant arc, identity mapped, and for one at an ancestor its ancestral opinions; a variant that authors selections or arcs may
    // settle sets that fell back, so those are tried again
    void AddVariantArc(FUSDIndexer& Indexer, const FUSDTask& Task, const FString& Selection, bool bAncestral)
    {
        const FUSDNode Node = Indexer.Graph->Nodes[Task.Node];
        FString        VariantPath;
        FString        SitePath;
        int32          Added = -1;
        if (!bAncestral)
        {
            VariantPath = AppendVariantSelection(Node.Path, Task.VariantSetName, Selection);
            SitePath    = VariantPath;
            Added = AddArc(Indexer, EUSDArc::Variant, Task.Node, Task.Node, Node.Stack, VariantPath, FUSDMapFunction::Identity(), Task.VariantSetNum);
        }
        else
        {
            SitePath    = AppendVariantSelection(Task.VariantSetPath, Task.VariantSetName, Selection);
            VariantPath = ReplacePrefix(Node.Path, Task.VariantSetPath, SitePath);

            FUSDArcOptions ArcOptions;
            ArcOptions.bIncludeAncestral = true;
            for (int32 At = Task.Node; Indexer.Graph->Nodes[At].Arc != EUSDArc::Root; At = Indexer.Graph->Nodes[At].Parent)
            {
                const FUSDNode& Ancestor = Indexer.Graph->Nodes[At];
                ArcOptions.bSkipDuplicates = ArcOptions.bSkipDuplicates || (IsClassBasedArc(Ancestor.Arc) && GetDepthBelowIntroduction(*Indexer.Graph, At) == 0 && !Ancestor.bInert &&
                                                                            !Ancestor.bCulled);
            }

            Added = AddArc(Indexer, EUSDArc::Variant, Task.Node, Task.Node, Node.Stack, VariantPath, FUSDMapFunction::Identity(), 0.0, 1.0, Task.VariantSetNum,
                           CountNonVariantElements(Task.VariantSetPath), ArcOptions);
        }

        if (Added >= 0)
        {
            for (const CHAR_T* Field : { TEXT("variantSelection"), TEXT("references"), TEXT("inheritPaths"), TEXT("specializes"), TEXT("payload") })
            {
                if (HasField(Node.Stack, SitePath, Field))
                {
                    RetryVariantTasks(Indexer);
                    break;
                }
            }
        }
    }

    // ---- The stage --------------------------------------------------------------------------------------------------------------------

    // _NodeCanBeCulled: a node an ancestor's arc brought that has no opinions here, nor anything under it that does
    bool CanBeCulled(const FUSDGraph& Graph, int32 NodeIndex) const
    {
        const FUSDNode& Node = Graph.Nodes[NodeIndex];
        if (Node.bCulled)
        {
            return true;
        }

        if (Node.Parent < 0 || GetDepthBelowIntroduction(Graph, NodeIndex) == 0)
        {
            return false;
        }

        if (CanContributeSpecs(Node) && Node.bHasSpecs && HasField(Node.Stack, Node.Path, TEXT("clips")))
        {
            return false;
        }

        // A local class's inherit is kept, as the prim's descendants may still imply it
        if (Node.Arc == EUSDArc::Inherit && Node.Stack == Graph.Nodes[0].Stack)
        {
            int32 OriginRoot = NodeIndex;
            if (Node.Origin != Node.Parent)
            {
                while (Graph.Nodes[OriginRoot].Origin >= 0 && Graph.Nodes[OriginRoot].Origin != Graph.Nodes[OriginRoot].Parent)
                {
                    OriginRoot = Graph.Nodes[OriginRoot].Origin;
                }
            }

            if (!IsRootPrimPath(GetPathAtIntroduction(Graph, OriginRoot)))
            {
                return false;
            }
        }

        for (int32 Child : Node.Children)
        {
            if (!Graph.Nodes[Child].bCulled)
            {
                return false;
            }
        }

        return !(Node.bHasSpecs && CanContributeSpecs(Node));
    }

    void CullSubtree(FUSDGraph& Graph, int32 NodeIndex) const
    {
        const TArray<int32> Children = Graph.Nodes[NodeIndex].Children;
        for (int32 Child : Children)
        {
            CullSubtree(Graph, Child);
        }

        if (CanBeCulled(Graph, NodeIndex))
        {
            SetCulled(Graph, NodeIndex, true);
        }
    }

    // Pcp_PrimIndexIsInstanceable: some node holds what an instance would share, and the strongest opinion says instanceable
    bool IsInstanceableIndex(const FUSDGraph& Graph) const
    {
        bool bShared = false;
        TArray<int32> Order;
        AppendStrengthOrder(Graph, 0, Order);
        for (int32 Node : Order)
        {
            bShared = bShared || (Node != 0 && IsInstanceableNode(Graph.Nodes[Node]) && !IsUnderCulled(Graph, Node));
        }

        if (!bShared)
        {
            return false;
        }

        for (int32 Node : Order)
        {
            if (!CanContributeSpecs(Graph.Nodes[Node]))
            {
                continue;
            }

            for (int32 Index = 0; Index < Stacks[Graph.Nodes[Node].Stack].Layers.Size(); ++Index)
            {
                const FUSDSpec*  Spec  = FindStackSpec(Graph.Nodes[Node].Stack, Index, Graph.Nodes[Node].Path);
                const FUSDValue* Value = Spec ? USD::FindField(*Spec, TEXT("instanceable")) : nullptr;
                if (Value)
                {
                    return !Value->Data.IsEmpty() && Value->Data[0] != 0;
                }
            }
        }

        return false;
    }

    // A stage prim's index: its parent's carried down to it, then every task its sites bring, culled and put in strength order
    bool BuildStageIndex(const FUSDGraph& ParentGraph, const FString& StagePath, FUSDGraph& OutGraph)
    {
        OutGraph = ParentGraph;
        OutGraph.bInstanceable = false;
        if (ParentGraph.bInstanceable)
        {
            DisableNonInstanceableNodes(OutGraph, 0);
        }

        AppendChildName(OutGraph, StagePath);

        if (!ElideIfProhibited(OutGraph))
        {
            FUSDIndexer Indexer;
            Indexer.Graph = &OutGraph;
            AddTasksForRootNode(Indexer);
            if (!RunTasks(Indexer))
            {
                return false;
            }
        }

        const TArray<int32> Children = OutGraph.Nodes[0].Children;
        for (int32 Child : Children)
        {
            CullSubtree(OutGraph, Child);
        }

        OutGraph.bInstanceable = IsInstanceableIndex(OutGraph);
        FinalizeGraph(OutGraph);
        return true;
    }

    // Names composed as PcpPrimIndex::ComputePrimChildNames does: the weakest node first, each node's layers weakest first, new names
    // appended and each layer's order statement applied; children a relocate moves away are renamed or removed and those it brings
    // added, and every relocate source is prohibited as a name, which the caller removes at the end
    void ComposeNames(const FUSDGraph& Graph, int32 NodeIndex, const CHAR_T* NamesField, const CHAR_T* OrderField, TArray<FUSDListItem>& OutNames,
                      TArray<FString>* OutProhibited = nullptr) const
    {
        const FUSDNode& Node = Graph.Nodes[NodeIndex];
        if (Node.bCulled)
        {
            return;
        }

        for (int32 Index = Node.Children.Size() - 1; Index >= 0; --Index)
        {
            ComposeNames(Graph, Node.Children[Index], NamesField, OrderField, OutNames, OutProhibited);
        }

        if (!CanContributeSpecs(Node))
        {
            return;
        }

        const FUSDLayerStack& LayerStack = Stacks[Node.Stack];
        if (OutProhibited && LayerStack.HasRelocates())
        {
            TArray<FString> ToAdd;
            TArray<FString> ToRemove;
            TArray<FString> ReplaceFrom;
            TArray<FString> ReplaceTo;
            for (const FUSDPathPair& Relocate : LayerStack.IncrementalSourceToTarget)
            {
                if (GetParentPath(Relocate.Source) == Node.Path)
                {
                    if (!Relocate.Target.IsEmpty() && GetParentPath(Relocate.Target) == Node.Path)
                    {
                        ReplaceFrom.Add(GetPathName(Relocate.Source));
                        ReplaceTo.Add(GetPathName(Relocate.Target));
                    }
                    else
                    {
                        ToRemove.Add(GetPathName(Relocate.Source));
                    }

                    if (!OutProhibited->Contains(GetPathName(Relocate.Source)))
                    {
                        OutProhibited->Add(GetPathName(Relocate.Source));
                    }
                }
            }

            for (const FUSDPathPair& Relocate : LayerStack.IncrementalTargetToSource)
            {
                if (!Relocate.Source.IsEmpty() && GetParentPath(Relocate.Source) == Node.Path && GetParentPath(Relocate.Target) != Node.Path &&
                    FindListItem(OutNames, GetPathName(Relocate.Source)) < 0 && !ToAdd.Contains(GetPathName(Relocate.Source)))
                {
                    ToAdd.Add(GetPathName(Relocate.Source));
                }
            }

            if (!ReplaceFrom.IsEmpty() || !ToRemove.IsEmpty())
            {
                TArray<FString> NameSet;
                for (const FUSDListItem& Item : OutNames)
                {
                    NameSet.Add(Item.Key);
                }

                TArray<FUSDListItem> Retained;
                for (FUSDListItem& Item : OutNames)
                {
                    const int32 Replaced = ReplaceFrom.Find(Item.Key);
                    if (Replaced >= 0)
                    {
                        NameSet.Remove(Item.Key);
                        if (!NameSet.Contains(ReplaceTo[Replaced]))
                        {
                            NameSet.Add(ReplaceTo[Replaced]);
                            FUSDListItem& Renamed = Retained.Emplace();
                            Renamed.Key = ReplaceTo[Replaced];
                        }
                    }
                    else if (!ToRemove.Contains(Item.Key))
                    {
                        Retained.Add(::Move(Item));
                    }
                    else
                    {
                        NameSet.Remove(Item.Key);
                    }
                }

                OutNames = ::Move(Retained);
            }

            ToAdd.SortWithPredicate([](const FString& Left, const FString& Right) { return Left.Compare(Right) < 0; });
            for (const FString& Name : ToAdd)
            {
                FUSDListItem& Item = OutNames.Emplace();
                Item.Key = Name;
            }
        }

        const TArray<FUSDStackLayer>& Stack = Stacks[Node.Stack].Layers;
        for (int32 Index = Stack.Size() - 1; Index >= 0; --Index)
        {
            const FUSDSpec* Spec = USD::FindSpec(*Layers[Stack[Index].Layer], Node.Path);
            if (!Spec)
            {
                continue;
            }

            if (const FUSDValue* Names = USD::FindField(*Spec, NamesField))
            {
                const bool    bMany = OutNames.Size() + Names->Strings.Size() > MAX_SEARCHED_ITEMS;
                TSet<FString> Known;
                for (int32 Name = 0; bMany && Name < OutNames.Size(); ++Name)
                {
                    Known.Add(OutNames[Name].Key);
                }

                for (const FString& Name : Names->Strings)
                {
                    if (bMany ? !Known.Contains(Name) : FindListItem(OutNames, Name) < 0)
                    {
                        FUSDListItem& Item = OutNames.Emplace();
                        Item.Key = Name;
                        if (bMany)
                        {
                            Known.Add(Name);
                        }
                    }
                }
            }

            const FUSDValue* NameOrder = OrderField ? USD::FindField(*Spec, OrderField) : nullptr;
            if (NameOrder)
            {
                ApplyOrdering(OutNames, NameOrder->Strings);
            }
        }
    }

    // The selections a prim's variant arcs make, in strength order and the strongest for each set, as UsdVariantSet::GetVariantSelection
    // finds them; an ancestor's arc, whose path goes on past its selection, isn't the prim's own
    void RecordVariantSelections(const FUSDGraph& Graph, const TArray<int32>& Order, const FString& StagePath)
    {
        TArray<FString> Selections;
        for (int32 NodeIndex : Order)
        {
            const FUSDNode& Node = Graph.Nodes[NodeIndex];
            if (Node.Arc != EUSDArc::Variant || Node.bCulled || Node.Path.IsEmpty() || Node.Path.Last() != '}')
            {
                continue;
            }

            FString Set;
            FString Selection;
            GetVariantSelection(Node.Path, Set, Selection);
            bool bSeen = false;
            for (int32 Index = 0; Index < Selections.Size() && !bSeen; Index += 2)
            {
                bSeen = Selections[Index] == Set;
            }

            if (!bSeen)
            {
                Selections.Add(Set);
                Selections.Add(Selection);
            }
        }

        if (!Selections.IsEmpty())
        {
            Info->VariantSelections.Add(StagePath, ::Move(Selections));
        }
    }

    // PcpInstanceKey: the arcs an instance shares, each node its own arcs brought with opinions (and, once one is found, nothing below it
    // unless the index has a payload), as arc, layer stack, site and time offset, strongest first, then the variant selections its nodes
    // author, the strongest for each set, the import's own over them, in set order; instances with the same key share a prototype
    void RecordInstance(const FUSDGraph& Graph, const TArray<int32>& Order, const FString& StagePath)
    {
        bool bHasPayload = false;
        for (const FUSDNode& Node : Graph.Nodes)
        {
            bHasPayload = bHasPayload || Node.Arc == EUSDArc::Payload;
        }

        FString Key;
        const auto Visit = [&](int32 NodeIndex, const auto& Self) -> void
        {
            const FUSDNode& Node = Graph.Nodes[NodeIndex];
            if (Node.bCulled)
            {
                return;
            }

            if (NodeIndex != 0 && IsInstanceableNode(Node))
            {
                Key += FString::Printf(TEXT("%d %d %s %.17g %.17g\n"), static_cast<int32>(Node.Arc), Node.Stack, *Node.Path, Node.Offset, Node.Scale);
                if (!bHasPayload)
                {
                    return;
                }
            }

            for (int32 Child : Node.Children)
            {
                Self(Child, Self);
            }
        };

        Visit(0, Visit);

        TArray<FString> Sets;
        TArray<FString> Selections;
        for (int32 NodeIndex : Order)
        {
            const FUSDNode& Node = Graph.Nodes[NodeIndex];
            if (!CanContributeSpecs(Node))
            {
                continue;
            }

            for (int32 Layer = 0; Layer < Stacks[Node.Stack].Layers.Size(); ++Layer)
            {
                const FUSDSpec*  Spec  = FindStackSpec(Node.Stack, Layer, Node.Path);
                const FUSDValue* Value = Spec ? USD::FindField(*Spec, TEXT("variantSelection")) : nullptr;
                for (int32 Item = 0; Value && Item + 1 < Value->Strings.Size(); Item += 2)
                {
                    FString Selection;
                    if (!Sets.Contains(Value->Strings[Item]) && EvaluateExpression(Value->Strings[Item + 1], Stacks[Node.Stack].Variables, Selection))
                    {
                        Sets.Add(Value->Strings[Item]);
                        Selections.Add(Selection);
                    }
                }
            }
        }

        // The import's own selections count as the strongest opinions, as a session layer's would
        for (const TPair<const FString&, const FString&>& Chosen : Options.VariantSelections)
        {
            const int32 Existing = Sets.Find(Chosen.First);
            if (Existing >= 0)
            {
                Selections[Existing] = Chosen.Second;
            }
            else
            {
                Sets.Add(Chosen.First);
                Selections.Add(Chosen.Second);
            }
        }

        TArray<int32> SetOrder;
        for (int32 Index = 0; Index < Sets.Size(); ++Index)
        {
            SetOrder.Add(Index);
        }

        SetOrder.SortWithPredicate([&Sets](int32 Left, int32 Right) { return Sets[Left].Compare(Sets[Right]) < 0; });
        for (int32 Index : SetOrder)
        {
            Key += FString::Printf(TEXT("%s=%s\n"), *Sets[Index], *Selections[Index]);
        }

        int32 Prototype = Info->NumPrototypes;
        if (const int32* Existing = PrototypeKeys.Find(Key))
        {
            Prototype = *Existing;
        }
        else
        {
            PrototypeKeys.Add(Key, Prototype);
            ++Info->NumPrototypes;
        }

        Info->InstancePrototypes.Add(StagePath, Prototype);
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
            ResolveValue(OutValue, Opinions[Strongest]);
            return true;
        }

        OutValue = MakeValue(EUSDValueType::Dictionary);
        GetChildren(OutValue);
        for (int32 Index = Opinions.Size() - 1; Index >= 0; --Index)
        {
            const FUSDValue* Dictionary = USD::FindField(*Opinions[Index].Spec, *Name);
            if (Dictionary && Dictionary->Type == EUSDValueType::Dictionary)
            {
                FUSDValue Resolved = *Dictionary;
                ResolveValue(Resolved, Opinions[Index]);
                MergeDictionary(OutValue, Resolved);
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
    TArray<FString> ComposePaths(const FUSDGraph& Graph, const TArray<FUSDOpinion>& Opinions, const CHAR_T* FieldName, const FString& Owner)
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
                    const FString StagePath = MapToStage(Graph, Opinions[Index].Node, Path);
                    if (!StagePath.IsEmpty())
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

    // ---- Value clips ------------------------------------------------------------------------------------------------------------------

    const FUSDLayer* GetClipLayer(int32 Layer) const
    {
        return Layer >= 0 ? Layers[Layer].Get() : nullptr;
    }

    const FUSDLayer* GetManifest(const FUSDClipSet& Set) const
    {
        return Set.GeneratedManifest ? Set.GeneratedManifest.Get() : GetClipLayer(Set.ManifestLayer);
    }

    // Whether the manifest lists an attribute as varying, the attributes a clip set gives values for
    bool ClipSetHasAttribute(const FUSDClipSet& Set, const FString& Path) const
    {
        const FUSDLayer* Manifest    = GetManifest(Set);
        const FUSDSpec*  Spec        = Manifest ? USD::FindSpec(*Manifest, ToClipPath(Set, Path)) : nullptr;
        const FUSDValue* Variability = Spec && Spec->Type == EUSDSpecType::Attribute ? USD::FindField(*Spec, TEXT("variability")) : nullptr;
        return Variability && !Variability->Data.IsEmpty() && Variability->Data[0] == static_cast<uint8>(EUSDVariability::Varying);
    }

    // The manifest's default for an attribute: 0 for none, 1 for a value, 2 for a block
    int32 GetManifestDefault(const FUSDClipSet& Set, const FString& Path, FUSDValue* OutValue) const
    {
        const FUSDLayer* Manifest = GetManifest(Set);
        const FUSDSpec*  Spec     = Manifest ? USD::FindSpec(*Manifest, ToClipPath(Set, Path)) : nullptr;
        const FUSDValue* Default  = Spec ? USD::FindField(*Spec, TEXT("default")) : nullptr;
        if (!Default || Default->Type == EUSDValueType::AnimationBlock)
        {
            return 0;
        }

        if (Default->Type == EUSDValueType::ValueBlock)
        {
            return 2;
        }

        if (OutValue)
        {
            *OutValue = *Default;
        }

        return 1;
    }

    bool IsManifestBlockedAt(const FUSDClipSet& Set, const FString& Path, double Time) const
    {
        const FUSDValue* Samples = GetLayerSamples(GetManifest(Set), ToClipPath(Set, Path));
        for (int32 Index = 0; Samples && Index < Samples->Children->Size(); ++Index)
        {
            if (GetDouble(*Samples, Index) == Time)
            {
                return (*Samples->Children)[Index].Type == EUSDValueType::ValueBlock;
            }
        }

        return false;
    }

    // Usd_ClipSet::_ClipContributesValue: with missing values interpolated, a clip without samples or a default leaves its time to its neighbours
    bool ClipContributes(const FUSDClipSet& Set, const FUSDClip& Clip, const FString& Path) const
    {
        if (!Set.bInterpolateMissing)
        {
            return true;
        }

        if (!IsManifestBlockedAt(Set, Path, Clip.AuthoredStartTime) && GetLayerSamples(GetClipLayer(Clip.Layer), ToClipPath(Set, Path)))
        {
            return true;
        }

        return GetManifestDefault(Set, Path, nullptr) != 0;
    }

    // Usd_Clip::ListTimeSamplesForPath: the clip's own samples where the mapping reaches them, the mapping's times and the clip's start
    void ListClipTimes(const FUSDClipSet& Set, const FUSDClip& Clip, const FString& Path, TArray<double>& InOutTimes) const
    {
        const auto InClip = [&Clip](double Time) { return Time >= Clip.StartTime && Time < Clip.EndTime; };
        if (const FUSDValue* Samples = GetLayerSamples(GetClipLayer(Clip.Layer), ToClipPath(Set, Path)))
        {
            for (int32 Index = 0; Index < Samples->Children->Size(); ++Index)
            {
                const double Time = GetDouble(*Samples, Index);
                if (Set.Times.IsEmpty())
                {
                    if (InClip(Time))
                    {
                        InOutTimes.Add(Time);
                    }

                    continue;
                }

                for (int32 Mapping = 0; Mapping + 1 < Set.Times.Size(); ++Mapping)
                {
                    const FUSDTimeMapping& First  = Set.Times[Mapping];
                    const FUSDTimeMapping& Second = Set.Times[Mapping + 1];
                    if (First.bJump || !(First.External < Clip.EndTime && Second.External >= Clip.StartTime))
                    {
                        continue;
                    }

                    if (Math::Min(First.Internal, Second.Internal) <= Time && Time <= Math::Max(First.Internal, Second.Internal))
                    {
                        if (First.Internal == Second.Internal)
                        {
                            if (InClip(First.External))
                            {
                                InOutTimes.Add(First.External);
                            }

                            if (InClip(Second.External))
                            {
                                InOutTimes.Add(Second.External);
                            }
                        }
                        else if (InClip(ToStageTime(Set, Time, Mapping, Mapping + 1)))
                        {
                            InOutTimes.Add(ToStageTime(Set, Time, Mapping, Mapping + 1));
                        }
                    }
                }
            }
        }

        for (const FUSDTimeMapping& Mapping : Set.Times)
        {
            if (InClip(Mapping.External))
            {
                InOutTimes.Add(Mapping.External);
            }
        }

        InOutTimes.Add(Clip.AuthoredStartTime);
    }

    // The samples a clip set gives an attribute, at each time it lists: the active clip's value, else the manifest's default, else a block
    FUSDValue GetClipSetSamples(const FUSDClipSet& Set, const FString& Path) const
    {
        TArray<double> Times;
        for (const FUSDClip& Clip : Set.Clips)
        {
            if (ClipContributes(Set, Clip, Path))
            {
                ListClipTimes(Set, Clip, Path, Times);
            }
        }

        if (Times.IsEmpty())
        {
            Times.Add(Set.Clips[0].AuthoredStartTime);
        }

        Times.SortWithPredicate([](double Left, double Right) { return Left < Right; });
        FUSDValue Samples = MakeValue(EUSDValueType::TimeSamples);
        TArray<FUSDValue>& Values = GetChildren(Samples);
        int32 Index = 0;
        for (int32 Position = 0; Position < Times.Size(); ++Position)
        {
            const double Time = Times[Position];
            if (Position > 0 && Time == Times[Position - 1])
            {
                continue;
            }

            AppendBytes(Samples.Data, Time);
            while (Index + 1 < Set.Clips.Size() && Set.Clips[Index + 1].StartTime <= Time)
            {
                ++Index;
            }

            const FUSDClip&  Clip        = Set.Clips[Index];
            const double     ClipTime    = ToClipTime(Set, Time);
            const FUSDValue* ClipSamples = GetLayerSamples(GetClipLayer(Clip.Layer), ToClipPath(Set, Path));
            FUSDValue Value;
            if (ClipSamples)
            {
                if (!USD::EvaluateTimeSamples(*ClipSamples, ClipTime, false, Value))
                {
                    Value = MakeValue(EUSDValueType::ValueBlock);
                }
                else if (Value.Type == EUSDValueType::TimeCode)
                {
                    // A time code moves with the clip's time, so it names the same moment on the stage
                    for (int32 Element = 0; Element < USD::GetNumElements(Value); ++Element)
                    {
                        const double Moved = GetDouble(Value, Element) + (Time - ClipTime);
                        Memory::Memcpy(Value.Data.Data() + Element * static_cast<int32>(sizeof(double)), &Moved, sizeof(double));
                    }
                }
                else
                {
                    ResolveValue(Value, Clip.Layer, Set.SourceStack, 0.0, 1.0);
                }
            }
            else if (GetManifestDefault(Set, Path, &Value) != 1)
            {
                Value = MakeValue(EUSDValueType::ValueBlock);
            }

            Values.Add(::Move(Value));
        }

        return Samples;
    }

    // Usd_GenerateClipManifest: every attribute under the clip prim that has samples in some clip, with its type and variability
    TSharedPtr<FUSDLayer> GenerateManifest(const FUSDClipSet& Set) const
    {
        TSharedPtr<FUSDLayer> Manifest = MakeSharedPtr<FUSDLayer>();
        for (const FUSDClip& Clip : Set.Clips)
        {
            const FUSDLayer* Layer = GetClipLayer(Clip.Layer);
            for (int32 Index = 0; Layer && Index < Layer->Specs.Size(); ++Index)
            {
                const FUSDSpec&  Spec        = Layer->Specs[Index];
                const FUSDValue* TypeName    = USD::FindField(Spec, TEXT("typeName"));
                const FUSDValue* Variability = USD::FindField(Spec, TEXT("variability"));
                if (Spec.Type != EUSDSpecType::Attribute || !HasPathPrefix(Spec.Path, Set.ClipPrimPath) || !TypeName || !Variability ||
                    !GetLayerSamples(Layer, Spec.Path) || Manifest->SpecIndices.Contains(Spec.Path))
                {
                    continue;
                }

                Manifest->SpecIndices.Add(Spec.Path, Manifest->Specs.Size());
                FUSDSpec& Added = Manifest->Specs.Emplace();
                Added.Path = Spec.Path;
                Added.Type = EUSDSpecType::Attribute;
                Added.Fields.Add({ FString(TEXT("typeName")), *TypeName });
                Added.Fields.Add({ FString(TEXT("variability")), *Variability });
            }
        }

        return Manifest;
    }

    // _DeriveClipInfo: a template's clips, one each stride from its start time to its end that exists beside the anchor layer
    bool DeriveTemplateClips(const FUSDClipSetDefinition& Definition, const FString& Template, double Stride, const double* ActiveOffset, double StartTime,
                             double EndTime, TArray<FString>& OutAssets, TArray<double>& OutActive, TArray<double>& OutTimes)
    {
        // The clips' times are counted up in steps of the stride, which has to move them
        const bool bFinite = std::isfinite(Stride) && std::isfinite(StartTime) && std::isfinite(EndTime) && (!ActiveOffset || std::isfinite(*ActiveOffset));
        if (!bFinite || Stride <= 0 || (ActiveOffset && std::abs(*ActiveOffset) > Stride) || StartTime > EndTime || (EndTime - StartTime) / Stride > MAX_TEMPLATE_CLIPS ||
            StartTime + Stride == StartTime || EndTime + Stride == EndTime || std::abs(StartTime) > TNumericLimits<int32>::Max() || std::abs(EndTime) > TNumericLimits<int32>::Max())
        {
            Warn(FString::Printf(TEXT("%s's clip set '%s' has a template it can't expand"), *Definition.PrimPath, *Definition.Name));
            return false;
        }

        const int32   Slash    = Template.FindLast(TEXT("/"));
        const FString Folder   = Slash >= 0 ? Template.SubString(0, Slash + 1) : FString();
        const FString BaseName = Slash >= 0 ? Template.SubString(Slash + 1, Template.Length() - Slash - 1) : Template;
        TArray<FString> Tokens;
        for (int32 Index = 0, Start = 0; Index <= BaseName.Length(); ++Index)
        {
            if (Index == BaseName.Length() || BaseName[Index] == '.')
            {
                Tokens.Add(BaseName.SubString(Start, Index - Start));
                Start = Index + 1;
            }
        }

        int32 IntegerToken = -1;
        int32 DecimalToken = -1;
        int32 Groups       = 0;
        for (int32 Index = 0; Index < Tokens.Size(); ++Index)
        {
            bool bHashes = true;
            for (int32 Character = 0; Character < Tokens[Index].Length(); ++Character)
            {
                bHashes = bHashes && Tokens[Index][Character] == '#';
            }

            if (bHashes)
            {
                (IntegerToken < 0 ? IntegerToken : DecimalToken) = Index;
                ++Groups;
            }
        }

        if ((Groups != 1 && Groups != 2) || (Groups == 2 && IntegerToken != DecimalToken - 1))
        {
            Warn(FString::Printf(TEXT("%s's clip set '%s' has the template '%s', which isn't of the form name.###.usd or name.###.###.usd"), *Definition.PrimPath, *Definition.Name, *Template));
            return false;
        }

        const int32 IntegerDigits = Tokens[IntegerToken].Length();
        const int32 DecimalDigits = DecimalToken >= 0 ? Tokens[DecimalToken].Length() : 0;
        constexpr double Promotion = 10000;
        if (ActiveOffset)
        {
            const double ClipTime = (StartTime * Promotion - std::abs(*ActiveOffset) * Promotion) / Promotion;
            OutTimes.Append({ ClipTime, ClipTime });
        }

        int32 ActiveIndex = 0;
        for (double Time = StartTime * Promotion; Time <= EndTime * Promotion; Time += Stride * Promotion)
        {
            const double ClipTime = Time / Promotion;
            Tokens[IntegerToken] = FString::Printf(TEXT("%0*d"), IntegerDigits, static_cast<int32>(ClipTime));
            if (DecimalToken >= 0)
            {
                const FString Decimal = FString::Printf(TEXT("%.*f"), DecimalDigits, ClipTime);
                const int32   Dot     = Decimal.FindChar('.');
                Tokens[DecimalToken] = Dot >= 0 ? Decimal.SubString(Dot + 1, Decimal.Length() - Dot - 1) : FString();
            }

            FString Name = Tokens[0];
            for (int32 Index = 1; Index < Tokens.Size(); ++Index)
            {
                Name += TEXT(".") + Tokens[Index];
            }

            const FString Path = File::NormalizePath(File::MakeAbsolute(ResolveAssetPath(Definition.Layer, Folder + Name)));
            if (!FPlatformFile::IsFile(*Path))
            {
                continue;
            }

            OutAssets.Add(Path);
            OutTimes.Append({ ClipTime, ClipTime });
            OutActive.Append({ ActiveOffset ? (Time + *ActiveOffset * Promotion) / Promotion : ClipTime, static_cast<double>(ActiveIndex++) });
        }

        if (ActiveOffset)
        {
            const double ClipTime = (EndTime * Promotion + std::abs(*ActiveOffset) * Promotion) / Promotion;
            OutTimes.Append({ ClipTime, ClipTime });
        }

        return true;
    }

    // Usd_ComputeClipSetDefinitionsForPrimIndex: each node's clip sets from its layers, weakest first, kept when the layers' clipSets
    // name them; then across the nodes, strongest first, each set anchored where its asset paths come from
    void ComputeClipSets(const FUSDGraph& Graph, const TArray<int32>& Order, TArray<FUSDClipSet>& OutClipSets)
    {
        TArray<FUSDClipSetDefinition> Composed;
        for (int32 NodeIndex : Order)
        {
            const FUSDNode& Node = Graph.Nodes[NodeIndex];
            if (!CanContributeSpecs(Node) || !Node.bHasSpecs)
            {
                continue;
            }

            TArray<FUSDClipSetDefinition> InNode;
            TArray<FUSDListItem>          Added;
            const FUSDLayerStack&         Stack = Stacks[Node.Stack];
            for (int32 Index = Stack.Layers.Size() - 1; Index >= 0; --Index)
            {
                const FUSDSpec* Spec = FindStackSpec(Node.Stack, Index, Node.Path);
                if (!Spec)
                {
                    continue;
                }

                const FUSDStackLayer& StackLayer = Stack.Layers[Index];
                const double Offset = Node.Offset + Node.Scale * StackLayer.Offset;
                const double Scale  = Node.Scale * StackLayer.Scale;
                const FUSDValue* Clips = USD::FindField(*Spec, TEXT("clips"));
                if (Clips && Clips->Type == EUSDValueType::Dictionary && Clips->Children)
                {
                    TArray<FString> InLayer;
                    for (int32 Entry = 0; Entry < Clips->Strings.Size() && Entry < Clips->Children->Size(); ++Entry)
                    {
                        const FString&   Name = Clips->Strings[Entry];
                        const FUSDValue& ClipInfo = (*Clips->Children)[Entry];
                        if (Name.IsEmpty() || ClipInfo.Type != EUSDValueType::Dictionary || !ClipInfo.Children)
                        {
                            Warn(FString::Printf(TEXT("%s has a clip set without a name or a dictionary of its info, so it's left out"), *Node.Path));
                            continue;
                        }

                        int32 Found = InNode.FindWithPredicate([&Name](const FUSDClipSetDefinition& Definition) { return Definition.Name == Name; });
                        if (Found < 0)
                        {
                            Found = InNode.Size();
                            InNode.AddDefault().Name = Name;
                        }

                        FUSDClipSetDefinition&   Definition = InNode[Found];
                        TMap<FString, FUSDValue> LayerInfo;
                        for (int32 Key = 0; Key < ClipInfo.Strings.Size() && Key < ClipInfo.Children->Size(); ++Key)
                        {
                            FUSDValue Value = (*ClipInfo.Children)[Key];
                            if ((ClipInfo.Strings[Key] == TEXT("active") || ClipInfo.Strings[Key] == TEXT("times")) && Value.Type == EUSDValueType::Vec2d && Value.bArray)
                            {
                                for (int32 Element = 0; Element < USD::GetNumElements(Value); ++Element)
                                {
                                    const double Moved = Offset + Scale * GetDouble(Value, Element * 2);
                                    Memory::Memcpy(Value.Data.Data() + Element * 2 * static_cast<int32>(sizeof(double)), &Moved, sizeof(double));
                                }
                            }

                            LayerInfo.Add(ClipInfo.Strings[Key], ::Move(Value));
                        }

                        const FUSDValue* AssetPaths = LayerInfo.Find(FString(TEXT("assetPaths")));
                        const FUSDValue* Template   = LayerInfo.Find(FString(TEXT("templateAssetPath")));
                        if ((AssetPaths && AssetPaths->Type == EUSDValueType::AssetPath && AssetPaths->bArray) || (Template && Template->Type == EUSDValueType::String && !Template->bArray))
                        {
                            Definition.bAnchored  = true;
                            Definition.Stack      = Node.Stack;
                            Definition.PrimPath   = Node.Path;
                            Definition.StackLayer = Index;
                            Definition.Layer      = StackLayer.Layer;
                        }

                        for (const TPair<const FString&, FUSDValue&>& Weaker : Definition.Info)
                        {
                            if (!LayerInfo.Contains(Weaker.First))
                            {
                                LayerInfo.Add(Weaker.First, Weaker.Second);
                            }
                        }

                        Definition.Info = ::Move(LayerInfo);
                        InLayer.Add(Name);
                    }

                    InLayer.SortWithPredicate([](const FString& Left, const FString& Right) { return Left.Compare(Right) < 0; });
                    for (const FString& Name : InLayer)
                    {
                        if (FindListItem(Added, Name) < 0)
                        {
                            Added.Add({ Name, MakeText(EUSDValueType::String, Name), StackLayer.Layer });
                        }
                    }
                }

                const FUSDValue* ClipSets = USD::FindField(*Spec, TEXT("clipSets"));
                if (ClipSets && ClipSets->Type == EUSDValueType::StringListOp && ClipSets->Children)
                {
                    ApplyListOp(Added, *ClipSets, StackLayer.Layer);
                }
            }

            for (FUSDClipSetDefinition& Definition : InNode)
            {
                const int32 Position = FindListItem(Added, Definition.Name);
                if (Position < 0)
                {
                    continue;
                }

                Definition.Order = Position;
                int32 Found = Composed.FindWithPredicate([&Definition](const FUSDClipSetDefinition& Other) { return Other.Name == Definition.Name; });
                if (Found < 0)
                {
                    Found = Composed.Size();
                    Composed.AddDefault().Name = Definition.Name;
                }

                FUSDClipSetDefinition& Target = Composed[Found];
                if (!Target.bAnchored && Definition.bAnchored)
                {
                    Target.bAnchored  = true;
                    Target.Stack      = Definition.Stack;
                    Target.PrimPath   = Definition.PrimPath;
                    Target.StackLayer = Definition.StackLayer;
                    Target.Layer      = Definition.Layer;
                    Target.Order      = Definition.Order;
                }

                for (const TPair<const FString&, FUSDValue&>& Weaker : Definition.Info)
                {
                    if (!Target.Info.Contains(Weaker.First))
                    {
                        Target.Info.Add(Weaker.First, Weaker.Second);
                    }
                }
            }
        }

        Composed.SortWithPredicate([](const FUSDClipSetDefinition& Left, const FUSDClipSetDefinition& Right)
        {
            if (Left.Stack != Right.Stack)
            {
                return Left.Stack < Right.Stack;
            }

            const int32 Paths = Left.PrimPath.Compare(Right.PrimPath);
            return Paths != 0 ? Paths < 0 : Left.Order < Right.Order;
        });

        for (const FUSDClipSetDefinition& Definition : Composed)
        {
            if (Definition.bAnchored)
            {
                BuildClipSet(Definition, OutClipSets);
            }
        }
    }

    // Usd_ClipSet::New: a set needs its asset paths, its prim path and when each clip is active, all valid, and makes a manifest of its
    // clips' attributes when it names none
    void BuildClipSet(const FUSDClipSetDefinition& Definition, TArray<FUSDClipSet>& OutClipSets)
    {
        TArray<FString> Assets;
        TArray<double>  Active;
        TArray<double>  Times;
        if (const FUSDValue* AssetPaths = FindClipInfo(Definition, TEXT("assetPaths"), EUSDValueType::AssetPath, true))
        {
            for (const FString& Asset : AssetPaths->Strings)
            {
                Assets.Add(Asset.IsEmpty() ? Asset : File::NormalizePath(File::MakeAbsolute(ResolveAssetPath(Definition.Layer, Asset))));
            }

            const FUSDValue* ActiveValue = FindClipInfo(Definition, TEXT("active"), EUSDValueType::Vec2d, true);
            if (!ActiveValue)
            {
                return;
            }

            for (int32 Index = 0; Index < USD::GetNumElements(*ActiveValue) * 2; ++Index)
            {
                Active.Add(GetDouble(*ActiveValue, Index));
            }

            if (const FUSDValue* TimesValue = FindClipInfo(Definition, TEXT("times"), EUSDValueType::Vec2d, true))
            {
                for (int32 Index = 0; Index < USD::GetNumElements(*TimesValue) * 2; ++Index)
                {
                    Times.Add(GetDouble(*TimesValue, Index));
                }
            }
        }
        else if (const FUSDValue* Template = FindClipInfo(Definition, TEXT("templateAssetPath"), EUSDValueType::String, false))
        {
            const FUSDValue* Stride       = FindClipInfo(Definition, TEXT("templateStride"), EUSDValueType::Double, false);
            const FUSDValue* StartTime    = FindClipInfo(Definition, TEXT("templateStartTime"), EUSDValueType::Double, false);
            const FUSDValue* EndTime      = FindClipInfo(Definition, TEXT("templateEndTime"), EUSDValueType::Double, false);
            const FUSDValue* ActiveOffset = FindClipInfo(Definition, TEXT("templateActiveOffset"), EUSDValueType::Double, false);
            const double     Offset       = ActiveOffset ? GetDouble(*ActiveOffset, 0) : 0.0;
            if (!Stride || !StartTime || !EndTime || Template->Strings.IsEmpty() ||
                !DeriveTemplateClips(Definition, Template->Strings[0], GetDouble(*Stride, 0), ActiveOffset ? &Offset : nullptr, GetDouble(*StartTime, 0), GetDouble(*EndTime, 0), Assets, Active, Times))
            {
                return;
            }
        }
        else
        {
            return;
        }

        const FUSDValue* PrimPath = FindClipInfo(Definition, TEXT("primPath"), EUSDValueType::String, false);
        if (!PrimPath || PrimPath->Strings.IsEmpty())
        {
            return;
        }

        // _ValidateClipFields
        const FString ClipPrimPath = PrimPath->Strings[0];
        FString Reason;
        if (ClipPrimPath.IsEmpty() || !ClipPrimPath.StartsWith(TEXT("/")) || ClipPrimPath == TEXT("/") || ClipPrimPath.FindChar('.') >= 0)
        {
            Reason = FString::Printf(TEXT("its prim path '%s' isn't an absolute prim path"), *ClipPrimPath);
        }

        for (const FString& Asset : Assets)
        {
            Reason = Asset.IsEmpty() && Reason.IsEmpty() ? FString(TEXT("an asset path is empty")) : Reason;
        }

        for (const TArray<double>* Numbers : { &Active, &Times })
        {
            for (double Number : *Numbers)
            {
                Reason = !std::isfinite(Number) && Reason.IsEmpty() ? FString::Printf(TEXT("%g isn't a time or a clip"), Number) : Reason;
            }
        }

        for (int32 Index = 0; Index + 1 < Active.Size() && Reason.IsEmpty(); Index += 2)
        {
            if (Active[Index + 1] < 0 || Active[Index + 1] >= Assets.Size())
            {
                Reason = FString::Printf(TEXT("it makes clip %g active, which it doesn't have"), Active[Index + 1]);
            }
        }

        const TArray<double> ActiveAt = Reason.IsEmpty() ? GetSortedTimes(Active) : TArray<double>();
        for (int32 Index = 0; Index + 1 < ActiveAt.Size() && Reason.IsEmpty(); ++Index)
        {
            Reason = ActiveAt[Index] == ActiveAt[Index + 1] ? FString::Printf(TEXT("two clips are active at %g"), ActiveAt[Index]) : Reason;
        }

        const TArray<double> MappedAt = Reason.IsEmpty() ? GetSortedTimes(Times) : TArray<double>();
        for (int32 Index = 0; Index + 2 < MappedAt.Size() && Reason.IsEmpty(); ++Index)
        {
            Reason = MappedAt[Index] == MappedAt[Index + 2] ? FString::Printf(TEXT("its times map stage time %g more than twice"), MappedAt[Index]) : Reason;
        }

        if (!Reason.IsEmpty())
        {
            Warn(FString::Printf(TEXT("%s's clip set '%s' is left out: %s"), *Definition.PrimPath, *Definition.Name, *Reason));
            return;
        }

        FUSDClipSet Set;
        Set.SourceStack      = Definition.Stack;
        Set.SourcePrimPath   = Definition.PrimPath;
        Set.AnchorStackLayer = Definition.StackLayer;
        Set.ClipPrimPath     = ClipPrimPath;
        if (const FUSDValue* Interpolate = FindClipInfo(Definition, TEXT("interpolateMissingClipValues"), EUSDValueType::Bool, false))
        {
            Set.bInterpolateMissing = !Interpolate->Data.IsEmpty() && Interpolate->Data[0] != 0;
        }

        // The mapping in stage time order, two at one stage time making a jump, its ends held before the first and after the last
        for (int32 Index = 0; Index + 1 < Times.Size(); Index += 2)
        {
            Set.Times.Add({ Times[Index], Times[Index + 1], false });
        }

        for (int32 Index = 1; Index < Set.Times.Size(); ++Index)
        {
            for (int32 Moving = Index; Moving > 0 && Set.Times[Moving].External < Set.Times[Moving - 1].External; --Moving)
            {
                Swap(Set.Times[Moving], Set.Times[Moving - 1]);
            }
        }
        for (int32 Index = 0; Index + 1 < Set.Times.Size(); ++Index)
        {
            if (Set.Times[Index].External == Set.Times[Index + 1].External)
            {
                Set.Times[Index].External -= TIME_CODE_SAFE_STEP;
                Set.Times[Index].bJump     = true;
            }
        }

        if (!Set.Times.IsEmpty())
        {
            const FUSDTimeMapping First = Set.Times[0];
            const FUSDTimeMapping Last  = Set.Times.Last();
            Set.Times.Insert(0, First);
            Set.Times.Add(Last);
        }

        // Clips by the time they become active, each until the next does, the first from the beginning of time and the last to its end
        TArray<int32> ActiveOrder;
        for (int32 Index = 0; Index + 1 < Active.Size(); Index += 2)
        {
            ActiveOrder.Add(Index);
        }

        ActiveOrder.SortWithPredicate([&Active](int32 Left, int32 Right) { return Active[Left] < Active[Right]; });
        for (int32 Position = 0; Position < ActiveOrder.Size(); ++Position)
        {
            const int32 Index = ActiveOrder[Position];
            FUSDClip& Clip = Set.Clips.AddDefault();
            Clip.Layer             = LoadLayer(Assets[static_cast<int32>(Active[Index + 1])]);
            Clip.AuthoredStartTime = Active[Index];
            Clip.StartTime         = Position == 0 ? CLIP_TIMES_EARLIEST : Active[Index];
            Clip.EndTime           = Position + 1 == ActiveOrder.Size() ? CLIP_TIMES_LATEST : Active[ActiveOrder[Position + 1]];
        }

        if (Set.Clips.IsEmpty())
        {
            return;
        }

        const FUSDValue* Manifest = FindClipInfo(Definition, TEXT("manifestAssetPath"), EUSDValueType::AssetPath, false);
        if (Manifest && !Manifest->Strings.IsEmpty() && !Manifest->Strings[0].IsEmpty())
        {
            Set.ManifestLayer = LoadLayer(File::NormalizePath(File::MakeAbsolute(ResolveAssetPath(Definition.Layer, Manifest->Strings[0]))));
        }
        else
        {
            Set.GeneratedManifest = GenerateManifest(Set);
        }

        OutClipSets.Add(::Move(Set));
    }

    // Whether an attribute takes its samples from a clip set ahead of every weaker opinion: walking the nodes and their layers in strength
    // order, a set anchored at a layer with no value of its own for the attribute, applying to that node and listing the attribute
    bool ResolveClipSamples(const FUSDGraph& Graph, const TArray<int32>& Order, const TArray<FUSDOpinion>& Opinions, const TArray<FUSDClipSet>& ClipSets,
                            const FString& Name, FUSDValue& OutSamples) const
    {
        for (int32 NodeIndex : Order)
        {
            const FUSDNode& Node = Graph.Nodes[NodeIndex];
            if (!CanContributeSpecs(Node))
            {
                continue;
            }

            const FString SpecPath = Node.Path + TEXT(".") + Name;
            for (int32 Index = 0; Index < Stacks[Node.Stack].Layers.Size(); ++Index)
            {
                for (const FUSDOpinion& Opinion : Opinions)
                {
                    const bool bHasValue = Opinion.Node == NodeIndex && Opinion.StackLayer == Index &&
                                           (GetSpecSamples(*Opinion.Spec) || USD::FindField(*Opinion.Spec, TEXT("spline")) || USD::FindField(*Opinion.Spec, TEXT("default")));
                    if (bHasValue)
                    {
                        return false;
                    }
                }

                for (const FUSDClipSet& Set : ClipSets)
                {
                    if (Set.SourceStack == Node.Stack && Set.AnchorStackLayer == Index && HasPathPrefix(Node.Path, Set.SourcePrimPath) && ClipSetHasAttribute(Set, SpecPath))
                    {
                        OutSamples = GetClipSetSamples(Set, SpecPath);
                        return true;
                    }
                }
            }
        }

        return false;
    }

    // A property as UsdStage::Flatten writes it: its metadata resolved, a spline or the time samples of the strongest opinion with a value,
    // the strongest default, and connections or targets mapped into the stage. One the prim's definition gives takes the definition's value
    // type and variability and isn't custom
    void ComposeProperty(const FUSDGraph& Graph, const TArray<FUSDOpinion>& PrimOpinions, const FString& StagePrimPath, const FString& Name,
                         const FString& PrimTypeName, const TArray<FString>& AppliedSchemas, const TArray<int32>& Order, const TArray<FUSDClipSet>& ClipSets)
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

        // Whether a property is custom, and an attribute's variability, come from its weakest opinion
        for (FUSDField& Field : Spec.Fields)
        {
            if (Field.Name == TEXT("custom") || Field.Name == TEXT("variability"))
            {
                for (int32 Index = Opinions.Size() - 1; Index >= 0; --Index)
                {
                    if (const FUSDValue* Weakest = USD::FindField(*Opinions[Index].Spec, *Field.Name))
                    {
                        Field.Value = *Weakest;
                        break;
                    }
                }
            }
        }

        if (const FUSDSchemaProperty* Defined = USDSchemas::FindProperty(PrimTypeName, AppliedSchemas, Name))
        {
            const auto SetField = [&Spec](const CHAR_T* FieldName, FUSDValue&& Value)
            {
                for (FUSDField& Field : Spec.Fields)
                {
                    if (Field.Name == FieldName)
                    {
                        Field.Value = ::Move(Value);
                        return;
                    }
                }

                Spec.Fields.Add({ FString(FieldName), ::Move(Value) });
            };

            SetField(TEXT("custom"), MakeBool(false));
            if (Type == EUSDSpecType::Attribute && !Defined->bRelationship)
            {
                TypeName = MakeText(EUSDValueType::Token, FString(Defined->TypeName));
                SetField(TEXT("typeName"), FUSDValue(TypeName));
                SetField(TEXT("variability"), MakeEnum(EUSDValueType::Variability, static_cast<uint8>(Defined->bUniform ? EUSDVariability::Uniform : EUSDVariability::Varying)));
            }
        }

        FUSDValue  ClipSamples;
        const bool bFromClips = Type == EUSDSpecType::Attribute && !ClipSets.IsEmpty() && ResolveClipSamples(Graph, Order, Opinions, ClipSets, Name, ClipSamples);
        if (bFromClips)
        {
            Spec.Fields.Add({ FString(TEXT("timeSamples")), ::Move(ClipSamples) });
        }

        if (Type == EUSDSpecType::Attribute)
        {
            for (int32 Index = 0; !bFromClips && Index < Opinions.Size(); ++Index)
            {
                const FUSDOpinion& Opinion = Opinions[Index];
                const FUSDValue* Samples = GetSpecSamples(*Opinion.Spec);
                const FUSDValue* Spline  = USD::FindField(*Opinion.Spec, TEXT("spline"));
                if (Samples)
                {
                    FUSDValue Moved = OffsetTimeSamples(*Samples, Opinion.Offset, Opinion.Scale);
                    for (FUSDValue& Sample : GetChildren(Moved))
                    {
                        ResolveValue(Sample, Opinion);
                        MapPathExpression(Graph, Opinion.Node, Sample);
                    }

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

            // An animation block hides weaker samples and splines but lets the next default through, a block when there's none
            bool bAnimationBlocked = false;
            bool bHasDefault       = false;
            for (int32 Index = 0; Index < Opinions.Size(); ++Index)
            {
                const FUSDOpinion& Opinion = Opinions[Index];
                if (const FUSDValue* Default = USD::FindField(*Opinion.Spec, TEXT("default")))
                {
                    if (Default->Type == EUSDValueType::AnimationBlock)
                    {
                        bAnimationBlocked = true;
                        continue;
                    }

                    bHasDefault = true;
                    FUSDValue Value = Default->Type == EUSDValueType::PathExpression && !Default->bArray ? ComposePathExpression(Graph, Opinions, Index) : *Default;
                    if (Value.Type == EUSDValueType::PathExpression && Value.bArray)
                    {
                        MapPathExpression(Graph, Opinion.Node, Value);
                    }

                    ResolveValue(Value, Opinion);

                    Spec.Fields.Add({ FString(TEXT("default")), ::Move(Value) });
                    break;
                }
            }

            if (bAnimationBlocked && !bHasDefault)
            {
                Spec.Fields.Add({ FString(TEXT("default")), MakeValue(EUSDValueType::ValueBlock) });
            }
        }

        const CHAR_T* ListField = Type == EUSDSpecType::Attribute ? TEXT("connectionPaths") : TEXT("targetPaths");
        const TArray<FString> Targets = ComposePaths(Graph, Opinions, ListField, PropertyPath);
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

    // A prim at its place in the stage from its index: its fields, properties and children, the children's indexes derived from its own;
    // an inactive prim is left out with everything under it, as UsdStage::Flatten leaves it out
    bool ComposePrim(const FUSDGraph& ParentGraph, const FString& StagePath, bool& bOutComposed)
    {
        bOutComposed = false;
        FUSDGraph Graph;
        if (!BuildStageIndex(ParentGraph, StagePath, Graph))
        {
            return false;
        }

        TArray<int32> Order;
        AppendStrengthOrder(Graph, 0, Order);
        if (Info)
        {
            RecordVariantSelections(Graph, Order, StagePath);
            if (Graph.bInstanceable)
            {
                RecordInstance(Graph, Order, StagePath);
            }
        }

        TArray<FUSDOpinion> Opinions;
        for (int32 NodeIndex : Order)
        {
            const FUSDNode& Node = Graph.Nodes[NodeIndex];
            if (CanContributeSpecs(Node) && Node.bHasSpecs)
            {
                GetSiteSpecs(Graph, NodeIndex, Node.Path, Opinions);
            }
        }

        // The prim's own clip sets, then those of its nearest ancestor with any, which reach down to it
        TArray<FUSDClipSet> ClipSets;
        ComputeClipSets(Graph, Order, ClipSets);
        for (FString Ancestor = GetParentPath(StagePath); !Ancestor.IsEmpty() && Ancestor != TEXT("/"); Ancestor = GetParentPath(Ancestor))
        {
            if (const TArray<FUSDClipSet>* Inherited = PrimClipSets.Find(Ancestor))
            {
                ClipSets.Append(*Inherited);
                break;
            }
        }

        if (!ClipSets.IsEmpty())
        {
            PrimClipSets.Add(StagePath, ClipSets);
        }

        // A child name is a prim even when every opinion about it was elided, as a relocate can leave it, and it's written as an over
        const int32 SpecIndex = Stage.Specs.Size();
        Stage.SpecIndices.Add(StagePath, SpecIndex);
        {
            FUSDSpec& Spec = Stage.Specs.Emplace();
            Spec.Path = StagePath;
            Spec.Type = EUSDSpecType::Prim;

            // A defining specifier beats an over, and a class through a direct inherit is weaker than any other, as classness isn't inherited
            uint8 Specifier = static_cast<uint8>(EUSDSpecifier::Over);
            for (const FUSDOpinion& Opinion : Opinions)
            {
                const FUSDValue* Value = USD::FindField(*Opinion.Spec, TEXT("specifier"));
                if (!Value || Value->Data.IsEmpty() || Value->Data[0] == static_cast<uint8>(EUSDSpecifier::Over))
                {
                    continue;
                }

                Specifier = Value->Data[0];
                if (Specifier == static_cast<uint8>(EUSDSpecifier::Def))
                {
                    break;
                }

                bool bDirectInherit = false;
                for (int32 Node = Opinion.Node; Node >= 0 && !bDirectInherit; Node = Graph.Nodes[Node].Parent)
                {
                    bDirectInherit = Graph.Nodes[Node].Arc == EUSDArc::Inherit && !Graph.Nodes[Node].bDueToAncestor;
                }

                if (!bDirectInherit)
                {
                    break;
                }
            }

            Spec.Fields.Add({ FString(TEXT("specifier")), MakeEnum(EUSDValueType::Specifier, Specifier) });
            for (const FUSDOpinion& Opinion : Opinions)
            {
                const FUSDValue* TypeName = USD::FindField(*Opinion.Spec, TEXT("typeName"));
                if (TypeName && !TypeName->Strings.IsEmpty() && !TypeName->Strings[0].IsEmpty() && TypeName->Strings[0] != TEXT("__AnyType__"))
                {
                    Spec.Fields.Add({ FString(TEXT("typeName")), *TypeName });
                    break;
                }
            }

            ComposeMetadata(Opinions, Spec);
        }

        const FUSDValue* Active = USD::FindField(Stage.Specs[SpecIndex], TEXT("active"));
        if (Active && !Active->Data.IsEmpty() && Active->Data[0] == 0)
        {
            Stage.Specs.Pop();
            Stage.SpecIndices.Remove(StagePath);
            return true;
        }

        bOutComposed = true;

        // Properties as UsdPrim lists them: in dictionary order, then moved by the prim's property order
        TArray<FUSDListItem> PropertyNames;
        ComposeNames(Graph, 0, TEXT("properties"), nullptr, PropertyNames);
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
            // The prim's definition, which properties its schemas give are resolved by
            const FUSDValue* PrimType = USD::FindField(Stage.Specs[SpecIndex], TEXT("typeName"));
            const FUSDValue* Schemas  = USD::FindField(Stage.Specs[SpecIndex], TEXT("apiSchemas"));
            const FString    PrimTypeName = PrimType && !PrimType->Strings.IsEmpty() ? PrimType->Strings[0] : FString();
            TArray<FString>  AppliedSchemas;
            USDSchemas::GetAppliedSchemas(PrimTypeName, Schemas && Schemas->Children && !Schemas->Children->IsEmpty() ? (*Schemas->Children)[0].Strings : TArray<FString>(), AppliedSchemas);

            FUSDValue Names = MakeValue(EUSDValueType::TokenVector);
            for (const FUSDListItem& Name : PropertyNames)
            {
                Names.Strings.Add(Name.Key);
            }

            Stage.Specs[SpecIndex].Fields.Add({ FString(TEXT("properties")), ::Move(Names) });
            for (const FUSDListItem& Name : PropertyNames)
            {
                ComposeProperty(Graph, Opinions, StagePath, Name.Key, PrimTypeName, AppliedSchemas, Order, ClipSets);
            }
        }

        return ComposeChildren(Graph, SpecIndex, StagePath);
    }

    bool ComposeChildren(const FUSDGraph& Graph, int32 SpecIndex, const FString& StagePath)
    {
        // A layer's prims are no deeper than this, but layers that refer to the next from their deepest prim add up
        if (CountPathElements(StagePath) > MAX_PATH_DEPTH)
        {
            return Fail(FString::Printf(TEXT("its prims are more than %d deep"), MAX_PATH_DEPTH));
        }

        TArray<FUSDListItem> ChildNames;
        TArray<FString>      Prohibited;
        ComposeNames(Graph, 0, TEXT("primChildren"), TEXT("primOrder"), ChildNames, &Prohibited);
        for (int32 Index = ChildNames.Size() - 1; Index >= 0; --Index)
        {
            if (Prohibited.Contains(ChildNames[Index].Key))
            {
                ChildNames.RemoveAt(Index);
            }
        }

        FUSDValue Names = MakeValue(EUSDValueType::TokenVector);
        for (const FUSDListItem& Name : ChildNames)
        {
            bool bComposed = false;
            if (!ComposePrim(Graph, GetChildPath(StagePath, Name.Key), bComposed))
            {
                return false;
            }

            if (bComposed)
            {
                Names.Strings.Add(Name.Key);
            }
        }

        if (!Names.Strings.IsEmpty())
        {
            Stage.Specs[SpecIndex].Fields.Add({ FString(TEXT("primChildren")), ::Move(Names) });
        }

        return true;
    }

    FUSDLayer&                Stage;
    const FUSDComposeOptions& Options;
    FUSDCompositionInfo*      Info;
    TArray<FString>&          Warnings;
    TMap<FString, int32>      PrototypeKeys;
    FString                   Error;

    TArray<FString>                         LayerPaths;
    TArray<FString>                         IncludedFiles;
    TArray<TSharedPtr<FUSDLayer>>           Layers;
    TMap<FString, int32>                    LayerIndices;
    TArray<FUSDLayerStack>                  Stacks;

    /** @brief The packages layers and assets are in, opened as they're reached */
    mutable FUSDZPackageCache               Packages;

    /** @brief Each prim's clip sets, its own and those it takes from its nearest ancestor with any */
    TMap<FString, TArray<FUSDClipSet>>      PrimClipSets;
    TMap<int64, int32>                      StackIndices;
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

    PrefetchLayers(RootLayer);
    const int32 RootStack = GetLayerStack(RootLayer, -1);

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
                ResolveValue(PseudoRoot.Fields.Last().Value, RootLayer, RootStack, 0.0, 1.0);
            }
        }
    }

    FUSDGraph RootGraph;
    FUSDNode& Root = RootGraph.Nodes.Emplace();
    Root.Stack     = RootStack;
    Root.Path      = FString(TEXT("/"));
    Root.bHasSpecs = true;

    if (!ComposeChildren(RootGraph, 0, FString(TEXT("/"))))
    {
        OutError = Error;
        return false;
    }

    AddRequiredFields(Stage);

    // A layer in a package is read from the package's file
    if (Info)
    {
        for (const FString& LayerPath : LayerPaths)
        {
            FString Package;
            FString Inner;
            Info->Files.AddUnique(USD::SplitPackagePath(LayerPath, Package, Inner) ? Package : LayerPath);
        }

        for (const FString& Included : IncludedFiles)
        {
            Info->Files.AddUnique(Included);
        }
    }

    return true;
}

bool USD::Compose(const FString& RootPath, const FUSDComposeOptions& Options, FUSDLayer& OutStage, FUSDCompositionInfo& OutInfo, TArray<FString>& OutWarnings,
                  FString& OutError)
{
    TRACE_SCOPE(TEXT("USD: compose"));
    OutInfo = FUSDCompositionInfo();
    FUSDComposer Composer(OutStage, Options, &OutInfo, OutWarnings);
    return Composer.Compose(RootPath, OutError);
}

bool USD::Compose(const FString& RootPath, const FUSDComposeOptions& Options, FUSDLayer& OutStage, TArray<FString>& OutWarnings, FString& OutError)
{
    FUSDComposer Composer(OutStage, Options, nullptr, OutWarnings);
    return Composer.Compose(RootPath, OutError);
}

bool USD::Compose(const FString& RootPath, FUSDLayer& OutStage, TArray<FString>& OutWarnings, FString& OutError)
{
    return Compose(RootPath, FUSDComposeOptions(), OutStage, OutWarnings, OutError);
}
