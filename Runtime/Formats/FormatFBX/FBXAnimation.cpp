#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "FormatFBX/FBXScene.h"

#include <cmath>

// Deformers, poses, animation, constraints and selections as the FBX SDK writes them. A skin's clusters each follow a bone model with
// weighted control points and the matrices that bind them; a blend shape's channels each blend shapes in turn up to their full weights.
// Animation runs stack, layer, curve node (the object property it animates, with a channel per component) and curve, whose keys share
// FbxAnimCurveDef flags and data four numbers at a time: right and next left slopes, and two weights packed as 16-bit fractions of 9999.
// Version 6's takes become the same objects

static constexpr uint32 INTERPOLATION_CONSTANT = 0x00000002;
static constexpr uint32 INTERPOLATION_LINEAR   = 0x00000004;
static constexpr uint32 INTERPOLATION_CUBIC    = 0x00000008;
static constexpr uint32 CONSTANT_NEXT          = 0x00000100;
static constexpr uint32 WEIGHTED_RIGHT         = 0x01000000;
static constexpr uint32 WEIGHTED_NEXT_LEFT     = 0x02000000;
static constexpr double DEFAULT_TANGENT_WEIGHT = 1.0 / 3.0;
static constexpr double WEIGHT_SCALE           = 9999.0;
static constexpr int32  BEZIER_ITERATIONS      = 64;

// Version 6's channel names and the properties they animate
static constexpr const CHAR_T* TAKE_CHANNELS[][2] = { { TEXT("T"), TEXT("Lcl Translation") }, { TEXT("R"), TEXT("Lcl Rotation") }, { TEXT("S"), TEXT("Lcl Scaling") } };

// Where a version 6 key's cubic segment gives its slopes: the letter after its U, and how many numbers follow it, of which only s and b
// have the two slopes; the others are the FBX SDK's automatic, TCB and unexplained modes, whose slopes come from the keys around
struct FFBXTangentMode
{
    CHAR_T Letter;
    int32  NumNumbers;
    bool   bSlopes;
};

static constexpr FFBXTangentMode TANGENT_MODES[] =
{
    { 's', 2, true }, { 'b', 2, true }, { 'a', 0, false }, { 'p', 2, false }, { 'q', 2, false }, { 't', 3, false }, { 'd', 1, false },
};

static double EvaluateBezier(double P0, double P1, double P2, double P3, double U)
{
    const double V = 1.0 - U;
    return V * V * V * P0 + 3.0 * V * V * U * P1 + 3.0 * V * U * U * P2 + U * U * U * P3;
}

// The value of one segment from a key to the next at Time
static double EvaluateSegment(const FFBXCurveKey& Key, const FFBXCurveKey& Next, int64 Time, int64 TimeUnitsPerSecond)
{
    const uint32 Interpolation = Key.Flags & (INTERPOLATION_CONSTANT | INTERPOLATION_LINEAR | INTERPOLATION_CUBIC);
    const double Span          = static_cast<double>(Next.Time - Key.Time);
    const double Fraction      = Span > 0.0 ? static_cast<double>(Time - Key.Time) / Span : 0.0;
    if (Interpolation == INTERPOLATION_CONSTANT)
    {
        return (Key.Flags & CONSTANT_NEXT) != 0 ? Next.Value : Key.Value;
    }

    if (Interpolation == INTERPOLATION_LINEAR)
    {
        return Key.Value + (Next.Value - Key.Value) * Fraction;
    }

    // A Bezier whose handles reach a weight's share of the segment along the slopes, slopes being per second
    const double Seconds     = Span / static_cast<double>(TimeUnitsPerSecond);
    const double RightWeight = (Key.Flags & WEIGHTED_RIGHT) != 0 ? Key.RightWeight : DEFAULT_TANGENT_WEIGHT;
    const double LeftWeight  = (Key.Flags & WEIGHTED_NEXT_LEFT) != 0 ? Key.NextLeftWeight : DEFAULT_TANGENT_WEIGHT;
    const double Y1 = Key.Value + Key.RightSlope * RightWeight * Seconds;
    const double Y2 = Next.Value - Key.NextLeftSlope * LeftWeight * Seconds;

    // With both weights a third the curve's time runs evenly; otherwise its parameter is found by bisection
    double U = Fraction;
    if (std::fabs(RightWeight - DEFAULT_TANGENT_WEIGHT) > 1.0e-9 || std::fabs(LeftWeight - DEFAULT_TANGENT_WEIGHT) > 1.0e-9)
    {
        double Low  = 0.0;
        double High = 1.0;
        for (int32 Iteration = 0; Iteration < BEZIER_ITERATIONS; ++Iteration)
        {
            U = 0.5 * (Low + High);
            if (EvaluateBezier(0.0, RightWeight, 1.0 - LeftWeight, 1.0, U) < Fraction)
            {
                Low = U;
            }
            else
            {
                High = U;
            }
        }
    }

    return EvaluateBezier(Key.Value, Y1, Y2, Next.Value, U);
}

// The slope a curve leaves its first key with, or reaches its last with, for extrapolation that keeps it
static double GetEndSlope(const FFBXCurve& Curve, bool bEnd, int64 TimeUnitsPerSecond)
{
    const int32 Count = Curve.Keys.Size();
    if (Count < 2)
    {
        return 0.0;
    }

    const FFBXCurveKey& Key  = Curve.Keys[bEnd ? Count - 2 : 0];
    const FFBXCurveKey& Next = Curve.Keys[bEnd ? Count - 1 : 1];
    const uint32 Interpolation = Key.Flags & (INTERPOLATION_CONSTANT | INTERPOLATION_LINEAR | INTERPOLATION_CUBIC);
    if (Interpolation == INTERPOLATION_CONSTANT)
    {
        return 0.0;
    }

    if (Interpolation == INTERPOLATION_LINEAR)
    {
        return Next.Time > Key.Time ? (Next.Value - Key.Value) * static_cast<double>(TimeUnitsPerSecond) / static_cast<double>(Next.Time - Key.Time) : 0.0;
    }

    return bEnd ? Key.NextLeftSlope : Key.RightSlope;
}

// The slope FbxAnimCurve gives an automatic key: along its neighbours, but no steeper than keeps the curve within their values, and flat at
// the first and last keys and where the curve turns
static double GetAutomaticSlope(const TArray<FFBXCurveKey>& Keys, int32 Index, int64 TimeUnitsPerSecond)
{
    if (Index == 0 || Index + 1 >= Keys.Size() || Keys[Index].Time <= Keys[Index - 1].Time || Keys[Index + 1].Time <= Keys[Index].Time)
    {
        return 0.0;
    }

    const double Before = (Keys[Index].Value - Keys[Index - 1].Value) / (static_cast<double>(Keys[Index].Time - Keys[Index - 1].Time) / static_cast<double>(TimeUnitsPerSecond));
    const double After  = (Keys[Index + 1].Value - Keys[Index].Value) / (static_cast<double>(Keys[Index + 1].Time - Keys[Index].Time) / static_cast<double>(TimeUnitsPerSecond));
    if (Before * After <= 0.0)
    {
        return 0.0;
    }

    const double Along = (Keys[Index + 1].Value - Keys[Index - 1].Value) / (static_cast<double>(Keys[Index + 1].Time - Keys[Index - 1].Time) / static_cast<double>(TimeUnitsPerSecond));
    const double Limit = Math::Min(std::fabs(Before), std::fabs(After)) / DEFAULT_TANGENT_WEIGHT;
    return Math::Clamp(Along, -Limit, Limit);
}

double FFBXScene::EvaluateCurve(const FFBXCurve& Curve, int64 Time, int64 TimeUnitsPerSecond)
{
    const int32 Count = Curve.Keys.Size();
    if (Count == 0)
    {
        return Curve.Default;
    }

    const FFBXCurveKey& First = Curve.Keys[0];
    const FFBXCurveKey& Last  = Curve.Keys[Count - 1];
    const int64         Span  = Last.Time - First.Time;
    if (Time < First.Time || Time > Last.Time)
    {
        const bool               bAfter = Time > Last.Time;
        const FFBXExtrapolation& Rule   = bAfter ? Curve.PostExtrapolation : Curve.PreExtrapolation;
        const int64              Beyond = bAfter ? Time - Last.Time : First.Time - Time;
        const int64              Cycles = Span > 0 ? Beyond / Span : 0;
        if (Rule.Type == 'K')
        {
            const double Seconds = static_cast<double>(Beyond) / static_cast<double>(TimeUnitsPerSecond);
            return bAfter ? Last.Value + GetEndSlope(Curve, true, TimeUnitsPerSecond) * Seconds : First.Value - GetEndSlope(Curve, false, TimeUnitsPerSecond) * Seconds;
        }

        if ((Rule.Type == 'R' || Rule.Type == 'M') && Span > 0 && (Rule.Repetition < 0 || Cycles < Rule.Repetition))
        {
            // Repeating maps the time back into the keys; mirroring runs every other repeat backwards
            const int64 Offset   = Beyond % Span;
            const bool  bForward = Rule.Type == 'R' || (Cycles % 2) == 1;
            const int64 Mapped   = bAfter ? (bForward ? First.Time + Offset : Last.Time - Offset) : (bForward ? Last.Time - Offset : First.Time + Offset);
            return EvaluateCurve(Curve, Mapped, TimeUnitsPerSecond);
        }

        return bAfter ? Last.Value : First.Value;
    }

    int32 Low  = 0;
    int32 High = Count - 1;
    while (Low < High)
    {
        const int32 Middle = (Low + High + 1) / 2;
        if (Curve.Keys[Middle].Time <= Time)
        {
            Low = Middle;
        }
        else
        {
            High = Middle - 1;
        }
    }

    return Low >= Count - 1 ? Last.Value : EvaluateSegment(Curve.Keys[Low], Curve.Keys[Low + 1], Time, TimeUnitsPerSecond);
}

void FFBXScene::GetDeformers(int32 Geometry, const CHAR_T* SubClass, TArray<int32>& OutDeformers) const
{
    OutDeformers.Clear();
    TArray<int32> Children;
    GetChildren(Geometry, TEXT("Deformer"), nullptr, Children);
    for (int32 Child : Children)
    {
        if (Objects[Child].SubClass == SubClass)
        {
            OutDeformers.Add(Child);
        }
    }
}

bool FFBXScene::ReadMatrix(int32 Node, const CHAR_T* Name, FDoubleMatrix& OutMatrix) const
{
    // FBX stores a matrix with its translation in the 13th to 15th numbers, as a matrix for row vectors lays it out
    TArray<double> Values;
    OutMatrix = DoubleMatrix::MakeIdentity();
    if (!ReadDoubles(Node, Name, Values) || Values.Size() != 16)
    {
        return false;
    }

    for (int32 Index = 0; Index < 16; ++Index)
    {
        OutMatrix.M[Index / 4][Index % 4] = Values[Index];
    }

    return true;
}

bool FFBXScene::ReadSkin(int32 Skin, FFBXSkin& OutSkin, FString& OutError) const
{
    OutSkin = FFBXSkin();
    const FFBXObject& Object = Objects[Skin];
    OutSkin.SkinningType = ReadText(Object.Node, TEXT("SkinningType"), 0);
    TArray<double> Accuracy;
    if (ReadDoubles(Object.Node, TEXT("Link_DeformAcuracy"), Accuracy) && !Accuracy.IsEmpty())
    {
        OutSkin.Accuracy = Accuracy[0];
    }

    ReadInts(Object.Node, TEXT("BlendIndexes"), OutSkin.BlendIndices);
    ReadDoubles(Object.Node, TEXT("BlendWeights"), OutSkin.BlendWeights);

    // Weights without indices are the control points' in order
    const bool bInOrder = OutSkin.BlendIndices.IsEmpty();
    for (int32 Point = 0; bInOrder && Point < OutSkin.BlendWeights.Size(); ++Point)
    {
        OutSkin.BlendIndices.Add(Point);
    }

    if (OutSkin.BlendIndices.Size() != OutSkin.BlendWeights.Size())
    {
        OutError = FString::Printf(TEXT("the skin '%s' has %d blend indices for %d blend weights"), *Object.Name, OutSkin.BlendIndices.Size(), OutSkin.BlendWeights.Size());
        return false;
    }

    // Version 7's clusters are sub-deformers; version 6's are deformers of the Cluster sub-class
    for (int32 Connection : Object.ChildConnections)
    {
        const FFBXObject& Child = Objects[Connections[Connection].Child];
        if (Connections[Connection].ParentProperty.IsEmpty() && (Child.Class == TEXT("SubDeformer") || Child.Class == TEXT("Deformer")) && Child.SubClass == TEXT("Cluster"))
        {
            OutSkin.Clusters.Add(Connections[Connection].Child);
        }
    }

    return true;
}

bool FFBXScene::ReadCluster(int32 Cluster, FFBXCluster& OutCluster, FString& OutError) const
{
    OutCluster = FFBXCluster();
    const FFBXObject& Object = Objects[Cluster];
    ReadInts(Object.Node, TEXT("Indexes"), OutCluster.Indices);
    ReadDoubles(Object.Node, TEXT("Weights"), OutCluster.Weights);
    ReadMatrix(Object.Node, TEXT("Transform"), OutCluster.Transform);
    ReadMatrix(Object.Node, TEXT("TransformLink"), OutCluster.TransformLink);
    OutCluster.bAssociateModel = ReadMatrix(Object.Node, TEXT("TransformAssociateModel"), OutCluster.TransformAssociateModel);
    const FString Mode = ReadText(Object.Node, TEXT("Mode"), 0);
    OutCluster.Mode = Mode == TEXT("Additive") ? EFBXLinkMode::Additive : (Mode == TEXT("Total1") || Mode == TEXT("TotalOne")) ? EFBXLinkMode::TotalOne : EFBXLinkMode::Normalize;

    TArray<int32> Models;
    GetChildren(Cluster, TEXT("Model"), nullptr, Models);
    OutCluster.Model = Models.IsEmpty() ? -1 : Models[0];
    if (OutCluster.Indices.Size() != OutCluster.Weights.Size())
    {
        OutError = FString::Printf(TEXT("the cluster '%s' has %d indices for %d weights"), *Object.Name, OutCluster.Indices.Size(), OutCluster.Weights.Size());
        return false;
    }

    return true;
}

void FFBXScene::GetBlendShapeChannels(int32 BlendShape, TArray<int32>& OutChannels) const
{
    OutChannels.Clear();
    for (int32 Connection : Objects[BlendShape].ChildConnections)
    {
        const FFBXObject& Child = Objects[Connections[Connection].Child];
        if (Connections[Connection].ParentProperty.IsEmpty() && Child.SubClass == TEXT("BlendShapeChannel"))
        {
            OutChannels.Add(Connections[Connection].Child);
        }
    }
}

FFBXBlendShapeChannel FFBXScene::ReadBlendShapeChannel(int32 Channel) const
{
    const FFBXObject& Object = Objects[Channel];
    FFBXBlendShapeChannel Result;
    TArray<double> Percent;
    Result.DeformPercent = FindProperty(Object, TEXT("DeformPercent")) ? GetNumber(Object, TEXT("DeformPercent"), 0.0)
                                                                        : ReadDoubles(Object.Node, TEXT("DeformPercent"), Percent) && !Percent.IsEmpty() ? Percent[0] : 0.0;
    ReadDoubles(Object.Node, TEXT("FullWeights"), Result.FullWeights);
    GetChildren(Channel, TEXT("Geometry"), nullptr, Result.Shapes);
    return Result;
}

void FFBXScene::GetPoses(TArray<int32>& OutPoses) const
{
    OutPoses.Clear();
    for (int32 Index = 1; Index < Objects.Size(); ++Index)
    {
        if (Objects[Index].Class == TEXT("Pose"))
        {
            OutPoses.Add(Index);
        }
    }
}

bool FFBXScene::ReadPose(int32 Pose, FFBXPose& OutPose, FString& OutError) const
{
    OutPose = FFBXPose();
    const FFBXObject& Object = Objects[Pose];
    OutPose.Type = Object.SubClass.IsEmpty() ? ReadText(Object.Node, TEXT("Type"), 0) : Object.SubClass;
    for (int32 Child = Object.Node >= 0 ? Document->GetNode(Object.Node).FirstChild : -1; Child >= 0; Child = Document->GetNode(Child).NextSibling)
    {
        if (Document->GetNode(Child).Name != TEXT("PoseNode"))
        {
            continue;
        }

        // Version 7 names the model by its identifier, version 6 by its name
        const int32 NodeName = Document->FindChild(Child, TEXT("Node"));
        const FFBXProperty* Reference = NodeName >= 0 && Document->GetNode(NodeName).NumProperties > 0 ? &Document->GetProperty(Document->GetNode(NodeName), 0) : nullptr;
        FFBXPoseNode& Entry = OutPose.Nodes.Emplace();
        Entry.Model = !Reference ? -1 : Reference->Type == EFBXPropertyType::String ? FindObjectByName(Document->GetString(*Reference)) : FindObject(Document->GetInteger(*Reference));
        TArray<int32> Local;
        Entry.bLocal = ReadInts(Child, TEXT("Local"), Local) && !Local.IsEmpty() && Local[0] != 0;
        if (!ReadMatrix(Child, TEXT("Matrix"), Entry.Matrix) || Entry.Model < 0)
        {
            OutError = FString::Printf(TEXT("the pose '%s' has a node without a model or a matrix of 16 numbers"), *Object.Name);
            return false;
        }
    }

    return true;
}

void FFBXScene::GetAnimationStacks(TArray<int32>& OutStacks) const
{
    OutStacks.Clear();
    for (int32 Index = 1; Index < Objects.Size(); ++Index)
    {
        if (Objects[Index].Class == TEXT("AnimationStack"))
        {
            OutStacks.Add(Index);
        }
    }
}

FFBXAnimationStack FFBXScene::ReadAnimationStack(int32 Stack) const
{
    const FFBXObject& Object = Objects[Stack];
    FFBXAnimationStack Result;
    Result.LocalStart     = GetInteger(Object, TEXT("LocalStart"), 0);
    Result.LocalStop      = GetInteger(Object, TEXT("LocalStop"), 0);
    Result.ReferenceStart = GetInteger(Object, TEXT("ReferenceStart"), 0);
    Result.ReferenceStop  = GetInteger(Object, TEXT("ReferenceStop"), 0);

    // A version 6 take gives its spans as LocalTime and ReferenceTime pairs
    TArray<double> Span;
    if (Object.Properties.IsEmpty() && ReadDoubles(Object.Node, TEXT("LocalTime"), Span) && Span.Size() >= 2)
    {
        Result.LocalStart = static_cast<int64>(Span[0]);
        Result.LocalStop  = static_cast<int64>(Span[1]);
    }

    if (Object.Properties.IsEmpty() && ReadDoubles(Object.Node, TEXT("ReferenceTime"), Span) && Span.Size() >= 2)
    {
        Result.ReferenceStart = static_cast<int64>(Span[0]);
        Result.ReferenceStop  = static_cast<int64>(Span[1]);
    }

    GetChildren(Stack, TEXT("AnimationLayer"), nullptr, Result.Layers);
    return Result;
}

FFBXAnimationLayer FFBXScene::ReadAnimationLayer(int32 Layer) const
{
    const FFBXObject& Object = Objects[Layer];
    FFBXAnimationLayer Result;
    Result.Weight               = GetNumber(Object, TEXT("Weight"), Result.Weight);
    Result.bMute                = GetInteger(Object, TEXT("Mute"), 0) != 0;
    Result.bSolo                = GetInteger(Object, TEXT("Solo"), 0) != 0;
    Result.bLock                = GetInteger(Object, TEXT("Lock"), 0) != 0;
    Result.BlendMode            = static_cast<int32>(GetInteger(Object, TEXT("BlendMode"), 0));
    Result.RotationAccumulation = static_cast<int32>(GetInteger(Object, TEXT("RotationAccumulationMode"), 0));
    Result.ScaleAccumulation    = static_cast<int32>(GetInteger(Object, TEXT("ScaleAccumulationMode"), 0));
    GetChildren(Layer, TEXT("AnimationCurveNode"), nullptr, Result.CurveNodes);
    return Result;
}

FFBXCurveNode FFBXScene::ReadCurveNode(int32 CurveNode) const
{
    const FFBXObject& Object = Objects[CurveNode];
    FFBXCurveNode Result;
    for (int32 Connection : Object.ParentConnections)
    {
        if (!Connections[Connection].ParentProperty.IsEmpty() && Result.Target < 0)
        {
            Result.Target   = Connections[Connection].Parent;
            Result.Property = Connections[Connection].ParentProperty;
        }
    }

    // Its channels are its "d|" properties, and any curve connected to a channel it doesn't list, with the curve's default
    for (const FFBXPropertyValue& Property : Object.Properties)
    {
        if (Property.Name.StartsWith(TEXT("d|")))
        {
            FFBXCurveChannel& Channel = Result.Channels.Emplace();
            Channel.Name    = Property.Name;
            Channel.Default = Property.NumValues > 0 ? GetValueNumber(Property, 0) : 0.0;
        }
    }

    for (int32 Connection : Object.ChildConnections)
    {
        const FFBXConnection& Link = Connections[Connection];
        if (Link.ParentProperty.IsEmpty() || Objects[Link.Child].Class != TEXT("AnimationCurve"))
        {
            continue;
        }

        FFBXCurveChannel* Channel = nullptr;
        for (FFBXCurveChannel& Candidate : Result.Channels)
        {
            Channel = Candidate.Name == Link.ParentProperty ? &Candidate : Channel;
        }

        if (!Channel)
        {
            Channel = &Result.Channels.Emplace();
            Channel->Name = Link.ParentProperty;
            TArray<double> Default;
            Channel->Default = ReadDoubles(Objects[Link.Child].Node, TEXT("Default"), Default) && !Default.IsEmpty() ? Default[0] : 0.0;
        }

        Channel->Curve = Link.Child;
    }

    // A held shape's curve node names its one channel after the shape
    if (Result.Property == TEXT("DeformPercent") && Result.Channels.Size() == 1)
    {
        Result.Channels[0].Name = FString(TEXT("d|DeformPercent"));
    }

    return Result;
}

bool FFBXScene::ReadCurve(int32 Curve, FFBXCurve& OutCurve, FString& OutError) const
{
    OutCurve = FFBXCurve();
    const FFBXObject& Object = Objects[Curve];
    const int32       Node   = Object.Node;
    TArray<double> Default;
    OutCurve.Default = ReadDoubles(Node, TEXT("Default"), Default) && !Default.IsEmpty() ? Default[0] : 0.0;

    for (int32 Side = 0; Side < 2; ++Side)
    {
        const int32 Extrapolation = Node >= 0 ? Document->FindChild(Node, Side == 0 ? TEXT("Pre-Extrapolation") : TEXT("Post-Extrapolation")) : -1;
        FFBXExtrapolation& Target   = Side == 0 ? OutCurve.PreExtrapolation : OutCurve.PostExtrapolation;
        const int32        TypeNode = Extrapolation >= 0 ? Document->FindChild(Extrapolation, TEXT("Type")) : -1;
        if (TypeNode >= 0 && Document->GetNode(TypeNode).NumProperties > 0)
        {
            const FFBXProperty& Value = Document->GetProperty(Document->GetNode(TypeNode), 0);
            const FString       Text  = Document->GetString(Value);
            Target.Type = Value.Type == EFBXPropertyType::Char ? static_cast<CHAR_T>(Value.Integer) : (Text.IsEmpty() ? CHAR_T('C') : Text[0]);
        }

        TArray<int32> Repetition;
        Target.Repetition = Extrapolation >= 0 && ReadInts(Extrapolation, TEXT("Repetition"), Repetition) && !Repetition.IsEmpty() ? Repetition[0] : -1;
    }

    // Version 6's channels list their keys as one run of times, values, interpolations and their tangents and weights
    const int32 KeyList = Node >= 0 ? Document->FindChild(Node, TEXT("Key")) : -1;
    if (KeyList >= 0 && Document->FindChild(Node, TEXT("KeyTime")) < 0)
    {
        const FFBXNode& Keys = Document->GetNode(KeyList);
        int32 Cursor = 0;
        const auto IsNumber = [this, &Keys](int32 Index)
        {
            const EFBXPropertyType Type = Index < Keys.NumProperties ? Document->GetProperty(Keys, Index).Type : EFBXPropertyType::String;
            return Type != EFBXPropertyType::String && Type != EFBXPropertyType::Char;
        };

        const auto Letter = [this, &Keys](int32 Index)
        {
            return Index < Keys.NumProperties && Document->GetProperty(Keys, Index).Type == EFBXPropertyType::Char ? static_cast<CHAR_T>(Document->GetProperty(Keys, Index).Integer) : CHAR_T(0);
        };

        const auto Number = [this, &Keys](int32 Index) { return Document->GetNumber(Document->GetProperty(Keys, Index)); };

        // Each key's time, value and interpolation: C and maybe a letter, n for the next key's value; L; or U with a tangent mode and its
        // numbers, then weight modes, n and c without a number, a with two, r and l with one
        TArray<int32> Automatic;
        bool bKnown = true;
        while (bKnown && Cursor < Keys.NumProperties)
        {
            bKnown = IsNumber(Cursor) && IsNumber(Cursor + 1);
            if (!bKnown)
            {
                break;
            }

            const int32   Index = OutCurve.Keys.Size();
            FFBXCurveKey& Key   = OutCurve.Keys.Emplace();
            Key.Time  = Document->GetInteger(Document->GetProperty(Keys, Cursor));
            Key.Value = Number(Cursor + 1);
            const CHAR_T Mode = Letter(Cursor + 2);
            Cursor += 3;
            if (Mode == 'C')
            {
                Key.Flags = INTERPOLATION_CONSTANT | (Letter(Cursor) == 'n' ? CONSTANT_NEXT : 0);
                Cursor   += Letter(Cursor) ? 1 : 0;
                continue;
            }

            if (Mode == 'L')
            {
                Key.Flags = INTERPOLATION_LINEAR;
                continue;
            }

            const FFBXTangentMode* Tangent = nullptr;
            for (const FFBXTangentMode& Candidate : TANGENT_MODES)
            {
                Tangent = Mode == 'U' && Letter(Cursor) == Candidate.Letter ? &Candidate : Tangent;
            }

            bKnown = Tangent != nullptr;
            for (int32 Value = 0; bKnown && Value < Tangent->NumNumbers; ++Value)
            {
                bKnown = IsNumber(Cursor + 1 + Value);
            }

            if (!bKnown)
            {
                break;
            }

            Key.Flags = INTERPOLATION_CUBIC;
            if (Tangent->bSlopes)
            {
                Key.RightSlope    = Number(Cursor + 1);
                Key.NextLeftSlope = Number(Cursor + 2);
            }
            else
            {
                Automatic.Add(Index);
            }

            Cursor += 1 + Tangent->NumNumbers;
            for (CHAR_T Weights = Letter(Cursor); bKnown && Weights; Weights = Letter(Cursor))
            {
                const int32 NumWeights = Weights == 'a' ? 2 : (Weights == 'r' || Weights == 'l') ? 1 : 0;
                bKnown = (NumWeights > 0 || Weights == 'n' || Weights == 'c') && (NumWeights < 1 || IsNumber(Cursor + 1)) && (NumWeights < 2 || IsNumber(Cursor + 2));
                if (bKnown && NumWeights > 0)
                {
                    Key.Flags         |= Weights == 'a' ? WEIGHTED_RIGHT | WEIGHTED_NEXT_LEFT : Weights == 'r' ? WEIGHTED_RIGHT : WEIGHTED_NEXT_LEFT;
                    Key.RightWeight    = Weights != 'l' ? Number(Cursor + 1) : Key.RightWeight;
                    Key.NextLeftWeight = Weights != 'r' ? Number(Cursor + NumWeights) : Key.NextLeftWeight;
                }

                Cursor += 1 + NumWeights;
            }
        }

        if (!bKnown)
        {
            OutError = FString::Printf(TEXT("the curve '%s' has a key %d written in a way that isn't known"), *Object.Name, Math::Max(OutCurve.Keys.Size() - 1, 0));
            return false;
        }

        // An automatic key's slope is the one it's left with, and the one the segment before it comes in with
        for (int32 Index : Automatic)
        {
            OutCurve.Keys[Index].RightSlope    = GetAutomaticSlope(OutCurve.Keys, Index, TimeUnitsPerSecond);
            OutCurve.Keys[Index].NextLeftSlope = Index + 1 < OutCurve.Keys.Size() ? GetAutomaticSlope(OutCurve.Keys, Index + 1, TimeUnitsPerSecond) : 0.0;
        }

        return true;
    }

    TArray<int64>  Times;
    TArray<double> Values;
    TArray<int32>  Flags;
    TArray<int32>  RefCounts;
    ReadDoubles(Node, TEXT("KeyValueFloat"), Values);
    ReadInts(Node, TEXT("KeyAttrFlags"), Flags);
    ReadInts(Node, TEXT("KeyAttrRefCount"), RefCounts);
    const int32 TimeNode = Node >= 0 ? Document->FindChild(Node, TEXT("KeyTime")) : -1;
    if (TimeNode >= 0)
    {
        const FFBXNode& TimeData = Document->GetNode(TimeNode);
        if (!(TimeData.NumProperties == 1 && Document->GetArray(Document->GetProperty(TimeData, 0), Times)))
        {
            for (int32 Index = 0; Index < TimeData.NumProperties; ++Index)
            {
                Times.Add(Document->GetInteger(Document->GetProperty(TimeData, Index)));
            }
        }
    }

    if (Times.Size() != Values.Size())
    {
        OutError = FString::Printf(TEXT("the curve '%s' has %d key times for %d values"), *Object.Name, Times.Size(), Values.Size());
        return false;
    }

    // The attributes' data four numbers each; the weights are two 16-bit integers whose bits a float carries, or in ASCII the integer
    const int32 DataNode = Node >= 0 ? Document->FindChild(Node, TEXT("KeyAttrDataFloat")) : -1;
    const FFBXProperty* Data = DataNode >= 0 && Document->GetNode(DataNode).NumProperties == 1 ? &Document->GetProperty(Document->GetNode(DataNode), 0) : nullptr;
    TArray<double> DataValues;
    if (Data)
    {
        Document->GetArray(*Data, DataValues);
    }

    const auto GetBits = [this, Data, &DataValues](int32 Index)
    {
        uint32 Bits = 0;
        if (Data->Type == EFBXPropertyType::FloatArray)
        {
            Memory::Memcpy(&Bits, Document->GetBytes(*Data) + Index * 4, sizeof(Bits));
        }
        else
        {
            Bits = static_cast<uint32>(static_cast<int64>(DataValues[Index]));
        }

        return Bits;
    };

    int32 Attribute = 0;
    int32 Shared    = 0;
    for (int32 Index = 0; Index < Times.Size(); ++Index)
    {
        while (Attribute < RefCounts.Size() && Shared >= RefCounts[Attribute])
        {
            ++Attribute;
            Shared = 0;
        }

        FFBXCurveKey& Key = OutCurve.Keys.Emplace();
        Key.Time  = Times[Index];
        Key.Value = Values[Index];
        Key.Flags = Attribute < Flags.Size() ? static_cast<uint32>(Flags[Attribute]) : INTERPOLATION_CUBIC;
        if (Data && (Attribute + 1) * 4 <= DataValues.Size())
        {
            Key.RightSlope    = DataValues[Attribute * 4];
            Key.NextLeftSlope = DataValues[Attribute * 4 + 1];
            const uint32 Packed = GetBits(Attribute * 4 + 2);
            if ((Key.Flags & (WEIGHTED_RIGHT | WEIGHTED_NEXT_LEFT)) != 0)
            {
                Key.RightWeight    = static_cast<double>(Packed & 0xFFFF) / WEIGHT_SCALE;
                Key.NextLeftWeight = static_cast<double>(Packed >> 16) / WEIGHT_SCALE;
            }
        }

        ++Shared;
    }

    return true;
}

FFBXConstraint FFBXScene::ReadConstraint(int32 Constraint) const
{
    const FFBXObject& Object = Objects[Constraint];
    FFBXConstraint Result;
    Result.Type    = Object.SubClass;
    Result.Weight  = GetNumber(Object, TEXT("Weight"), Result.Weight);
    Result.bActive = GetInteger(Object, TEXT("Active"), 1) != 0;
    for (int32 Connection : Object.ChildConnections)
    {
        const FFBXConnection& Link = Connections[Connection];
        if (Link.ParentProperty == TEXT("Constrained Object"))
        {
            Result.Constrained = Link.Child;
        }
        else if (Link.ParentProperty == TEXT("Source"))
        {
            Result.Sources.Add(Link.Child);
        }
        else if (Link.ParentProperty == TEXT("World Up Object"))
        {
            Result.WorldUpObject = Link.Child;
        }
    }

    return Result;
}

void FFBXScene::GetCollectionMembers(int32 Collection, TArray<int32>& OutMembers) const
{
    GetChildren(Collection, nullptr, nullptr, OutMembers);
}

void FFBXScene::ReadSelectionSet(int32 SelectionSet, TArray<FFBXSelectionNode>& OutNodes) const
{
    OutNodes.Clear();
    TArray<int32> Nodes;
    GetChildren(SelectionSet, TEXT("SelectionNode"), nullptr, Nodes);
    for (int32 Node : Nodes)
    {
        FFBXSelectionNode& Entry = OutNodes.Emplace();
        TArray<int32> Members;
        GetChildren(Node, nullptr, nullptr, Members);
        Entry.Object = Members.IsEmpty() ? -1 : Members[0];
        ReadInts(Objects[Node].Node, TEXT("VertexIndexArray"), Entry.Vertices);
        ReadInts(Objects[Node].Node, TEXT("EdgeIndexArray"), Entry.Edges);
        ReadInts(Objects[Node].Node, TEXT("PolygonIndexArray"), Entry.Polygons);
    }
}

void FFBXScene::ReadTakes()
{
    // Each take becomes a stack with one layer; a model's T, R and S channels become curve nodes on its transform properties, and
    // its other channels curve nodes on the properties they name, or on the weight of the shape they name, each leaf channel a curve
    // Version 7 files may keep a Takes section beside their stacks, which it only repeats
    const int32 Takes = Document->GetVersion() < 7000 ? Document->FindChild(0, TEXT("Takes")) : -1;
    for (int32 Take = Takes >= 0 ? Document->GetNode(Takes).FirstChild : -1; Take >= 0; Take = Document->GetNode(Take).NextSibling)
    {
        const FFBXNode& TakeNode = Document->GetNode(Take);
        if (TakeNode.Name != TEXT("Take") || TakeNode.NumProperties < 1)
        {
            continue;
        }

        const int32 Stack = AddHeldObject(Document->GetString(Document->GetProperty(TakeNode, 0)), FString(), TEXT("AnimationStack"), Take);
        const int32 Layer = AddHeldObject(FString(TEXT("BaseLayer")), FString(), TEXT("AnimationLayer"), -1);
        Connect(Layer, Stack, FString(), FString());

        for (int32 ModelNode = TakeNode.FirstChild; ModelNode >= 0; ModelNode = Document->GetNode(ModelNode).NextSibling)
        {
            const FFBXNode& Entry = Document->GetNode(ModelNode);
            const int32 Target = Entry.Name == TEXT("Model") && Entry.NumProperties > 0 ? FindObjectByName(Document->GetString(Document->GetProperty(Entry, 0))) : -1;
            if (Target < 0)
            {
                continue;
            }

            // A property's curve, from the channel itself where it has keys or a value, or else a curve for each channel under it
            const auto AddChannel = [this, Layer, Target](int32 Node, const FString& Name)
            {
                const int32   Shape     = FindShapeChannel(Target, Name);
                const FString Property  = Shape >= 0 ? FString(TEXT("DeformPercent")) : Name;
                const int32   CurveNode = AddHeldObject(Property, FString(), TEXT("AnimationCurveNode"), Node);
                Connect(CurveNode, Layer, FString(), FString());
                Connect(CurveNode, Shape >= 0 ? Shape : Target, FString(), Property);
                if (Document->FindChild(Node, TEXT("Key")) >= 0 || Document->FindChild(Node, TEXT("Default")) >= 0)
                {
                    Connect(AddHeldObject(FString(), FString(), TEXT("AnimationCurve"), Node), CurveNode, FString(), FString(TEXT("d|")) + Property);
                    return;
                }

                for (int32 Leaf = Document->GetNode(Node).FirstChild; Leaf >= 0; Leaf = Document->GetNode(Leaf).NextSibling)
                {
                    const FFBXNode& LeafNode = Document->GetNode(Leaf);
                    if (LeafNode.Name == TEXT("Channel") && LeafNode.NumProperties > 0)
                    {
                        const FString Channel = Document->GetString(Document->GetProperty(LeafNode, 0));
                        Connect(AddHeldObject(FString(), FString(), TEXT("AnimationCurve"), Leaf), CurveNode, FString(), FString(TEXT("d|")) + Channel);
                    }
                }
            };

            for (int32 Top = Entry.FirstChild; Top >= 0; Top = Document->GetNode(Top).NextSibling)
            {
                const FFBXNode& TopNode = Document->GetNode(Top);
                if (TopNode.Name != TEXT("Channel") || TopNode.NumProperties < 1)
                {
                    continue;
                }

                const FString TopName = Document->GetString(Document->GetProperty(TopNode, 0));
                if (TopName != TEXT("Transform"))
                {
                    AddChannel(Top, TopName);
                    continue;
                }

                for (int32 Group = TopNode.FirstChild; Group >= 0; Group = Document->GetNode(Group).NextSibling)
                {
                    const FFBXNode& GroupNode = Document->GetNode(Group);
                    const FString   GroupName = GroupNode.Name == TEXT("Channel") && GroupNode.NumProperties > 0 ? Document->GetString(Document->GetProperty(GroupNode, 0)) : FString();
                    const CHAR_T*   Property  = nullptr;
                    for (int32 Pair = 0; Pair < 3; ++Pair)
                    {
                        Property = GroupName == TAKE_CHANNELS[Pair][0] ? TAKE_CHANNELS[Pair][1] : Property;
                    }

                    if (Property)
                    {
                        AddChannel(Group, FString(Property));
                    }
                }
            }
        }
    }
}
