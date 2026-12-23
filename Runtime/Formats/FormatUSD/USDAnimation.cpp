#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "FormatUSD/USD.h"
#include "FormatUSD/USDValues.h"

#include <cmath>
#include <limits>

// Values over time as OpenUSD 26.08 resolves them, following its interpolators.cpp and Ts's eval.cpp, knotData.cpp and
// regressionPreventer.cpp (Apache 2.0 modified, Copyright Pixar, see LICENSE-OpenUSD.md). Time samples interpolate as UsdStage does:
// linearly for the floating-point types, quaternions by slerp, arrays only between arrays of one size, everything else held. Splines
// evaluate as Ts does: their tangents first rebuilt as TsSpline rebuilds them when a layer is read (automatic ease tangents, Hermite widths
// a third of each segment, and Bezier segments shortened out of regression keeping their ratio), then inner loops and looping extrapolation
// mapped back onto the authored knots, and each segment Bezier, Hermite, linear, held or blocked

static constexpr double REGRESSION_WRITE_PADDING = 1.0e-5;
static constexpr double REGRESSION_READ_PADDING  = 1.0e-6;
static constexpr double SAMPLES_CLOSE_EPSILON    = 1.0e-6;
static constexpr double PI                       = 3.14159265358979323846;

enum class EUSDInterp : uint8
{
    Block  = 0,
    Held   = 1,
    Linear = 2,
    Curve  = 3,
};

enum class EUSDExtrapolation : uint8
{
    Block         = 0,
    Held          = 1,
    Linear        = 2,
    Sloped        = 3,
    LoopRepeat    = 4,
    LoopReset     = 5,
    LoopOscillate = 6,
};

struct FUSDKnot
{
    double     Time         = 0.0;
    double     Value        = 0.0;
    double     PreValue     = 0.0;
    bool       bDualValued  = false;
    EUSDInterp NextInterp   = EUSDInterp::Held;
    double     PreTanWidth  = 0.0;
    double     PreTanSlope  = 0.0;
    double     PostTanWidth = 0.0;
    double     PostTanSlope = 0.0;
    bool       bPreAutoEase  = false;
    bool       bPostAutoEase = false;
};

struct FUSDSplineData
{
    FString           ValueType;
    bool              bHermite  = false;
    EUSDExtrapolation PreMode   = EUSDExtrapolation::Held;
    EUSDExtrapolation PostMode  = EUSDExtrapolation::Held;
    double            PreSlope  = 0.0;
    double            PostSlope = 0.0;

    // The time a looping extrapolation's loop ends at before the first knot, or starts at after the last one; NaN for every knot
    double PreLoopBoundary  = std::numeric_limits<double>::quiet_NaN();
    double PostLoopBoundary = std::numeric_limits<double>::quiet_NaN();

    double ProtoStart   = 0.0;
    double ProtoEnd     = 0.0;
    int32  NumPreLoops  = 0;
    int32  NumPostLoops = 0;
    double ValueOffset  = 0.0;

    TArray<FUSDKnot> Knots;
};

static double GetNumber(const FUSDValue& Value, int32 Index)
{
    double Number = 0.0;
    Memory::Memcpy(&Number, Value.Data.Data() + Index * static_cast<int32>(sizeof(double)), sizeof(double));
    return Number;
}

static EUSDExtrapolation ParseExtrapolation(const FString& Name)
{
    static const CHAR_T* const Names[] = { TEXT("none"), TEXT("held"), TEXT("linear"), TEXT("sloped"), TEXT("loopRepeat"), TEXT("loopReset"), TEXT("loopOscillate") };
    for (int32 Index = 0; Index < 7; ++Index)
    {
        if (Name == Names[Index])
        {
            return static_cast<EUSDExtrapolation>(Index);
        }
    }

    return EUSDExtrapolation::Held;
}

static bool IsLooping(EUSDExtrapolation Mode)
{
    return Mode >= EUSDExtrapolation::LoopRepeat;
}

static double GetPreValue(const FUSDKnot& Knot)
{
    return Knot.bDualValued ? Knot.PreValue : Knot.Value;
}

// Shortens a Bezier segment's tangents, keeping their ratio, where its time curve would turn back on itself, as Ts does with KeepRatio
static void ProcessRegressiveSegment(FUSDKnot& Start, FUSDKnot& End)
{
    if (Start.NextInterp != EUSDInterp::Curve)
    {
        return;
    }

    const double Span = End.Time - Start.Time;
    if (!(Span > 0.0))
    {
        return;
    }

    const double StartWidth = Start.PostTanWidth / Span;
    const double EndWidth   = End.PreTanWidth / Span;
    if (StartWidth <= 1.0 && EndWidth <= 1.0)
    {
        return;
    }

    const double PaddedStart = StartWidth + REGRESSION_READ_PADDING;
    const double PaddedEnd   = EndWidth + REGRESSION_READ_PADDING;
    if (!((PaddedStart * PaddedStart) + (PaddedEnd * PaddedEnd) - 2 * (PaddedStart + PaddedEnd) + (PaddedStart * PaddedEnd) + 1 > 0.0))
    {
        return;
    }

    if (StartWidth < REGRESSION_READ_PADDING)
    {
        End.PreTanWidth = (1.0 - REGRESSION_WRITE_PADDING) * Span;
    }
    else if (EndWidth < REGRESSION_READ_PADDING)
    {
        Start.PostTanWidth = (1.0 - REGRESSION_WRITE_PADDING) * Span;
    }
    else
    {
        // Where the line of the widths' ratio meets the ellipse of single verticals, the longer solution
        const double Ratio            = StartWidth / EndWidth;
        const double AdjustedEndWidth = (std::sqrt(Ratio) + Ratio + 1) / (Ratio * Ratio + Ratio + 1);
        Start.PostTanWidth = (Ratio * AdjustedEndWidth - REGRESSION_WRITE_PADDING) * Span;
        End.PreTanWidth    = (AdjustedEndWidth - REGRESSION_WRITE_PADDING) * Span;
    }
}

static void UpdateAutoEaseTangent(FUSDKnot& Knot, const FUSDKnot* Previous, const FUSDKnot* Next, bool bPre, const FString& ValueType)
{
    if ((bPre && !Previous) || (!bPre && !Next))
    {
        return;
    }

    const double PreviousTime = Previous ? Previous->Time : 0.0;
    const double NextTime     = Next ? Next->Time : 0.0;
    const bool bDiscontinuity = !Previous || !Next || Knot.bDualValued || Knot.NextInterp == EUSDInterp::Block || Previous->NextInterp == EUSDInterp::Block;
    if (bDiscontinuity)
    {
        (bPre ? Knot.PreTanSlope : Knot.PostTanSlope) = 0.0;
        (bPre ? Knot.PreTanWidth : Knot.PostTanWidth) = (bPre ? Knot.Time - PreviousTime : NextTime - Knot.Time) / 3;
        return;
    }

    const double PreviousSlope = (Knot.Value - Previous->Value) / (Knot.Time - PreviousTime);
    const double NextSlope     = (GetPreValue(*Next) - Knot.Value) / (NextTime - Knot.Time);
    double Slope = 0.0;
    if (PreviousSlope * NextSlope > 0)
    {
        const double Fraction = (Knot.Time - PreviousTime) / (NextTime - PreviousTime);
        const double Centered = Fraction - 0.5;
        const double Blend    = 0.5 + Centered * (0.5 + 2 * Centered * Centered);
        Slope = PreviousSlope + Blend * (NextSlope - PreviousSlope);
        Slope = NextSlope > 0 ? Math::Min(Slope, Math::Min(3 * NextSlope, 3 * PreviousSlope)) : Math::Max(Slope, Math::Max(3 * NextSlope, 3 * PreviousSlope));
    }

    (bPre ? Knot.PreTanSlope : Knot.PostTanSlope) = RoundSplineValue(ValueType, Slope);
    (bPre ? Knot.PreTanWidth : Knot.PostTanWidth) = (bPre ? Knot.Time - PreviousTime : NextTime - Knot.Time) / 3.0;
}

// The spline as TsSpline holds it once a layer is read, its tangents rebuilt
static bool ReadSplineData(const FUSDValue& Spline, FUSDSplineData& OutData)
{
    if (Spline.Type != EUSDValueType::Spline || Spline.Strings.Size() < static_cast<int32>(EUSDSplineText::Count) || Spline.Data.Size() < static_cast<int32>(EUSDSplineNumber::Count) * static_cast<int32>(sizeof(double)))
    {
        return false;
    }

    OutData.ValueType = Spline.Strings[static_cast<int32>(EUSDSplineText::ValueType)];
    OutData.bHermite  = Spline.Strings[static_cast<int32>(EUSDSplineText::CurveType)] == TEXT("hermite");
    OutData.PreMode   = ParseExtrapolation(Spline.Strings[static_cast<int32>(EUSDSplineText::PreExtrapolation)]);
    OutData.PostMode  = ParseExtrapolation(Spline.Strings[static_cast<int32>(EUSDSplineText::PostExtrapolation)]);
    OutData.PreSlope  = GetNumber(Spline, static_cast<int32>(EUSDSplineNumber::PreSlope));
    OutData.PostSlope = GetNumber(Spline, static_cast<int32>(EUSDSplineNumber::PostSlope));

    OutData.PreLoopBoundary  = GetNumber(Spline, static_cast<int32>(EUSDSplineNumber::PreLoopBoundary));
    OutData.PostLoopBoundary = GetNumber(Spline, static_cast<int32>(EUSDSplineNumber::PostLoopBoundary));
    if (GetNumber(Spline, static_cast<int32>(EUSDSplineNumber::HasInnerLoops)) != 0.0)
    {
        OutData.ProtoStart   = GetNumber(Spline, static_cast<int32>(EUSDSplineNumber::ProtoStart));
        OutData.ProtoEnd     = GetNumber(Spline, static_cast<int32>(EUSDSplineNumber::ProtoEnd));
        OutData.NumPreLoops  = static_cast<int32>(GetNumber(Spline, static_cast<int32>(EUSDSplineNumber::NumPreLoops)));
        OutData.NumPostLoops = static_cast<int32>(GetNumber(Spline, static_cast<int32>(EUSDSplineNumber::NumPostLoops)));
        OutData.ValueOffset  = GetNumber(Spline, static_cast<int32>(EUSDSplineNumber::ValueOffset));
    }

    if (Spline.Children)
    {
        for (const FUSDValue& Value : *Spline.Children)
        {
            if (Value.Strings.Size() < static_cast<int32>(EUSDKnotText::Count) || Value.Data.Size() < static_cast<int32>(EUSDKnotNumber::Count) * static_cast<int32>(sizeof(double)))
            {
                continue;
            }

            const FString& Interp = Value.Strings[static_cast<int32>(EUSDKnotText::NextInterpolation)];
            FUSDKnot& Knot = OutData.Knots.AddDefault();
            Knot.Time          = GetNumber(Value, static_cast<int32>(EUSDKnotNumber::Time));
            Knot.Value         = GetNumber(Value, static_cast<int32>(EUSDKnotNumber::Value));
            Knot.bDualValued   = GetNumber(Value, static_cast<int32>(EUSDKnotNumber::DualValued)) != 0.0;
            Knot.PreValue      = GetNumber(Value, static_cast<int32>(EUSDKnotNumber::PreValue));
            Knot.PreTanWidth   = GetNumber(Value, static_cast<int32>(EUSDKnotNumber::PreTanWidth));
            Knot.PreTanSlope   = GetNumber(Value, static_cast<int32>(EUSDKnotNumber::PreTanSlope));
            Knot.PostTanWidth  = GetNumber(Value, static_cast<int32>(EUSDKnotNumber::PostTanWidth));
            Knot.PostTanSlope  = GetNumber(Value, static_cast<int32>(EUSDKnotNumber::PostTanSlope));
            Knot.NextInterp    = Interp == TEXT("none") ? EUSDInterp::Block : Interp == TEXT("linear") ? EUSDInterp::Linear : Interp == TEXT("curve") ? EUSDInterp::Curve : EUSDInterp::Held;
            Knot.bPreAutoEase  = Value.Strings[static_cast<int32>(EUSDKnotText::PreTanAlgorithm)] == TEXT("autoEase");
            Knot.bPostAutoEase = Value.Strings[static_cast<int32>(EUSDKnotText::PostTanAlgorithm)] == TEXT("autoEase");
        }
    }

    TArray<FUSDKnot>& Knots = OutData.Knots;
    for (int32 Index = 0; Index < Knots.Size(); ++Index)
    {
        const FUSDKnot* Previous = Index > 0 ? &Knots[Index - 1] : nullptr;
        const FUSDKnot* Next     = Index + 1 < Knots.Size() ? &Knots[Index + 1] : nullptr;
        FUSDKnot&       Knot     = Knots[Index];
        for (int32 Side = 0; Side < 2; ++Side)
        {
            const bool bPre = Side == 0;
            if (bPre ? Knot.bPreAutoEase : Knot.bPostAutoEase)
            {
                UpdateAutoEaseTangent(Knot, Previous, Next, bPre, OutData.ValueType);
            }
            else if (OutData.bHermite && bPre && Previous)
            {
                Knot.PreTanWidth = (Knot.Time - Previous->Time) / 3;
            }
            else if (OutData.bHermite && !bPre && Next)
            {
                Knot.PostTanWidth = (Next->Time - Knot.Time) / 3;
            }
        }
    }

    for (int32 Index = 0; !OutData.bHermite && Index + 1 < Knots.Size(); ++Index)
    {
        ProcessRegressiveSegment(Knots[Index], Knots[Index + 1]);
    }

    return true;
}

// The parameter in [0, 1] where a Bezier segment's time cubic reaches Time, solved as Ts solves it
static double FilterZeros(double Zero0, double Zero1, double Zero2, int32 Count)
{
    double Result   = Zero0;
    double MinError = std::abs(Zero0 - 0.5);
    const double Others[2] = { Zero1, Zero2 };
    for (int32 Index = 0; Index < Count - 1; ++Index)
    {
        const double Error = std::abs(Others[Index] - 0.5);
        if (Error < MinError)
        {
            Result   = Others[Index];
            MinError = Error;
        }
    }

    return Result;
}

static double FindMonotonicZero(double A, double B, double C, double D)
{
    const auto IsZero = [](double Value) { return std::abs(Value) < 1e-10; };
    if (IsZero(A) && IsZero(B))
    {
        return IsZero(C) ? 0.0 : -D / C;
    }

    if (IsZero(A))
    {
        const double Discriminant = std::sqrt(std::pow(C, 2) - 4 * B * D);
        return FilterZeros((-C - Discriminant) / (2 * B), (-C + Discriminant) / (2 * B), 0.0, 2);
    }

    // Cardano's method on t^3 + bt^2 + ct + d
    const double LowB = B / A;
    const double LowC = C / A;
    const double LowD = D / A;
    const double P    = (3 * LowC - LowB * LowB) / 3;
    const double P3   = P / 3;
    const double P33  = P3 * P3 * P3;
    const double Q    = (2 * LowB * LowB * LowB - 9 * LowB * LowC + 27 * LowD) / 27;
    const double Q2   = Q / 2;
    const double Discriminant = Q2 * Q2 + P33;
    const double B3   = LowB / 3;
    if (Discriminant < 0)
    {
        const double R   = std::sqrt(-P33);
        const double T   = -Q / (2 * R);
        const double Phi = std::acos(Math::Clamp(T, -1.0, 1.0));
        const double T1  = 2 * std::cbrt(R);
        return FilterZeros(T1 * std::cos(Phi / 3) - B3, T1 * std::cos((Phi + 2 * PI) / 3) - B3, T1 * std::cos((Phi + 4 * PI) / 3) - B3, 3);
    }

    if (Discriminant == 0)
    {
        const double U1 = -std::cbrt(Q2);
        return FilterZeros(2 * U1 - B3, -U1 - B3, 0.0, 2);
    }

    const double Root = std::sqrt(Discriminant);
    return std::cbrt(Root - Q2) - std::cbrt(Root + Q2) - B3;
}

static void GetCubic(double P0, double P1, double P2, double P3, double (&OutCoefficients)[4])
{
    OutCoefficients[0] = -P0 + 3 * P1 - 3 * P2 + P3;
    OutCoefficients[1] = 3 * P0 - 6 * P1 + 3 * P2;
    OutCoefficients[2] = -3 * P0 + 3 * P1;
    OutCoefficients[3] = P0;
}

static double EvaluateBezier(const FUSDKnot& BeginIn, const FUSDKnot& EndIn, double Time)
{
    FUSDKnot Begin = BeginIn;
    FUSDKnot End   = EndIn;
    ProcessRegressiveSegment(Begin, End);

    double TimeCubic[4];
    GetCubic(Begin.Time - Time, Begin.Time + Begin.PostTanWidth - Time, End.Time - End.PreTanWidth - Time, End.Time - Time, TimeCubic);
    const double Parameter = Math::Clamp(FindMonotonicZero(TimeCubic[0], TimeCubic[1], TimeCubic[2], TimeCubic[3]), 0.0, 1.0);

    double ValueCubic[4];
    GetCubic(Begin.Value, Begin.Value + Begin.PostTanWidth * Begin.PostTanSlope, GetPreValue(End) - End.PreTanWidth * End.PreTanSlope, GetPreValue(End), ValueCubic);
    return Parameter * (Parameter * (Parameter * ValueCubic[0] + ValueCubic[1]) + ValueCubic[2]) + ValueCubic[3];
}

static double EvaluateHermite(const FUSDKnot& Begin, const FUSDKnot& End, double Time)
{
    const double Span = End.Time - Begin.Time;
    if (!(Span > 0.0))
    {
        return Begin.Value;
    }

    const double Delta = GetPreValue(End) - Begin.Value;
    const double U     = (Time - Begin.Time) / Span;
    const double M0    = Begin.PostTanSlope * Span;
    const double M1    = End.PreTanSlope * Span;
    const double A     = -2 * Delta + M0 + M1;
    const double B     = 3 * Delta - 2 * M0 - M1;
    return U * (U * (U * A + B) + M0) + Begin.Value;
}

static double GetSegmentSlope(const FUSDKnot& Begin, const FUSDKnot& End)
{
    return (GetPreValue(End) - Begin.Value) / (End.Time - Begin.Time);
}

// The slope a spline extrapolates with beyond an end knot, or false for a blocked extrapolation
static bool GetExtrapolationSlope(EUSDExtrapolation Mode, double Slope, bool bMultipleKnots, const FUSDKnot& EndKnot, const FUSDKnot& Adjacent, bool bPre, double& OutSlope)
{
    OutSlope = 0.0;
    if (Mode == EUSDExtrapolation::Block)
    {
        return false;
    }

    if (Mode == EUSDExtrapolation::Sloped)
    {
        OutSlope = Slope;
    }
    else if (Mode == EUSDExtrapolation::Linear && bMultipleKnots && !EndKnot.bDualValued)
    {
        const FUSDKnot& Segment = bPre ? EndKnot : Adjacent;
        if (Segment.NextInterp == EUSDInterp::Linear)
        {
            OutSlope = bPre ? GetSegmentSlope(EndKnot, Adjacent) : GetSegmentSlope(Adjacent, EndKnot);
        }
        else if (Segment.NextInterp == EUSDInterp::Curve)
        {
            OutSlope = bPre ? EndKnot.PostTanSlope : EndKnot.PreTanSlope;
        }
    }

    return true;
}

// Moves an evaluation time inside the authored knots, through looping extrapolation and inner loops, as Ts's loop resolver does: the
// shifted time, a value offset to add, the side of a knot to read, and the knots that stand in where loops copy authored ones
class FUSDLoopResolver
{
public:
    FUSDLoopResolver(const FUSDSplineData& InData, double Time)
        : Data(InData)
        , EvalTime(Time)
    {
        bInnerLoops = FindInnerLoops(FirstProtoIndex);
        const bool bMultipleKnots = bInnerLoops || Data.Knots.Size() > 1;
        bPreExtrapLoops  = bMultipleKnots && IsLooping(Data.PreMode);
        bPostExtrapLoops = bMultipleKnots && IsLooping(Data.PostMode);
        if (!bInnerLoops && !bPreExtrapLoops && !bPostExtrapLoops)
        {
            return;
        }

        FirstTime = Data.Knots[0].Time;
        LastTime  = Data.Knots.Last().Time;
        if (bInnerLoops)
        {
            const double Span      = Data.ProtoEnd - Data.ProtoStart;
            const double LoopedMin = Data.ProtoStart - Data.NumPreLoops * Span;
            const double LoopedMax = Data.ProtoEnd + Data.NumPostLoops * Span;
            if (LoopedMin < FirstTime)
            {
                FirstTime        = LoopedMin;
                bFirstTimeLooped = true;
            }

            if (LoopedMax > LastTime)
            {
                LastTime        = LoopedMax;
                bLastTimeLooped = true;
            }
        }

        if (bPreExtrapLoops || bPostExtrapLoops)
        {
            ResolveExtrapolation();
        }

        if (bInnerLoops)
        {
            ResolveInnerLoops();
        }
    }

    double GetEvalTime() const { return EvalTime; }
    bool   IsPre() const { return bPre; }
    double GetValueOffset() const { return ValueOffset; }
    bool   HasNoValue() const { return bNoValue; }
    bool   IsBetweenLastProtoAndEnd() const { return bBetweenLastProtoAndEnd; }

    void ReplaceBoundaryKnots(FUSDKnot& Previous, FUSDKnot& Next) const
    {
        if (bBetweenLastProtoAndEnd)
        {
            Next = CopyProtoKnot(FirstProtoIndex, 1);
        }
        else if (bBetweenPreUnloopedAndLooped)
        {
            Next = CopyProtoKnot(FirstProtoIndex, -Data.NumPreLoops);
        }
        else if (bBetweenLoopedAndPostUnlooped)
        {
            Previous = CopyProtoKnot(FirstProtoIndex, Data.NumPostLoops + 1);
        }
    }

    void ReplacePreExtrapolationKnots(FUSDKnot& Next, FUSDKnot& Next2) const
    {
        if (bFirstTimeLooped)
        {
            Next  = ExtrapKnot1;
            Next2 = ExtrapKnot2;
        }
    }

    void ReplacePostExtrapolationKnots(FUSDKnot& Previous, FUSDKnot& Previous2) const
    {
        if (bLastTimeLooped)
        {
            Previous  = ExtrapKnot1;
            Previous2 = ExtrapKnot2;
        }
    }

private:
    // Inner loops need a prototype of positive length, a loop in at least one direction and a knot at the prototype's start
    bool FindInnerLoops(int32& OutFirstProtoIndex) const
    {
        if (Data.ProtoEnd <= Data.ProtoStart || (Data.NumPreLoops == 0 && Data.NumPostLoops == 0))
        {
            return false;
        }

        OutFirstProtoIndex = LowerBound(Data.ProtoStart, 0, Data.Knots.Size());
        return OutFirstProtoIndex < Data.Knots.Size() && Data.Knots[OutFirstProtoIndex].Time == Data.ProtoStart;
    }

    int32 LowerBound(double Time, int32 Begin, int32 End) const
    {
        while (Begin < End && Data.Knots[Begin].Time < Time)
        {
            ++Begin;
        }

        return Begin;
    }

    int32 UpperBound(double Time, int32 Begin, int32 End) const
    {
        while (Begin < End && Data.Knots[Begin].Time <= Time)
        {
            ++Begin;
        }

        return Begin;
    }

    FUSDKnot CopyProtoKnot(int32 Index, int32 ShiftIterations) const
    {
        FUSDKnot Copy = Data.Knots[Index];
        Copy.Time += ShiftIterations * (Data.ProtoEnd - Data.ProtoStart);
        const double Offset = ShiftIterations * Data.ValueOffset;
        Copy.Value += Offset;
        if (Copy.bDualValued)
        {
            Copy.PreValue += Offset;
        }

        return Copy;
    }

    void ResolveInnerLoops()
    {
        const double Span      = Data.ProtoEnd - Data.ProtoStart;
        const double LoopedMin = Data.ProtoStart - Data.NumPreLoops * Span;
        const double LoopedMax = Data.ProtoEnd + Data.NumPostLoops * Span;
        const auto InProto = [&](double Time) { return Time >= Data.ProtoStart && Time < Data.ProtoEnd; };
        if (EvalTime >= LoopedMin && EvalTime <= LoopedMax && !InProto(EvalTime))
        {
            if (EvalTime < Data.ProtoStart)
            {
                const int32 Iterations = static_cast<int32>(std::ceil((Data.ProtoStart - EvalTime) / Span));
                EvalTime    += Iterations * Span;
                ValueOffset -= Iterations * Data.ValueOffset;
            }
            else
            {
                const int32 Iterations = static_cast<int32>((EvalTime - Data.ProtoEnd) / Span) + 1;
                EvalTime    -= Iterations * Span;
                ValueOffset += Iterations * Data.ValueOffset;
            }
        }

        const int32 KnotCount = Data.Knots.Size();
        if (InProto(EvalTime))
        {
            const int32 End = LowerBound(Data.ProtoEnd, FirstProtoIndex, KnotCount);
            bBetweenLastProtoAndEnd = EvalTime > Data.Knots[End - 1].Time;
        }
        else if (EvalTime < FirstTime)
        {
            if (bFirstTimeLooped)
            {
                ExtrapKnot1 = CopyProtoKnot(FirstProtoIndex, -Data.NumPreLoops);
                const bool bSecondInProto = KnotCount > FirstProtoIndex + 1 && InProto(Data.Knots[FirstProtoIndex + 1].Time);
                ExtrapKnot2 = bSecondInProto ? CopyProtoKnot(FirstProtoIndex + 1, -Data.NumPreLoops) : CopyProtoKnot(FirstProtoIndex, -Data.NumPreLoops + 1);
            }
        }
        else if (EvalTime > LastTime)
        {
            if (bLastTimeLooped)
            {
                ExtrapKnot1 = CopyProtoKnot(FirstProtoIndex, Data.NumPostLoops + 1);
                ExtrapKnot2 = CopyProtoKnot(LowerBound(Data.ProtoEnd, FirstProtoIndex, KnotCount) - 1, Data.NumPostLoops);
            }
        }
        else if (EvalTime < LoopedMin)
        {
            const int32 Bound = LowerBound(LoopedMin, 0, FirstProtoIndex);
            bBetweenPreUnloopedAndLooped = Bound > 0 && EvalTime > Data.Knots[Bound - 1].Time;
        }
        else if (EvalTime > LoopedMax)
        {
            const int32 Bound = UpperBound(LoopedMax, FirstProtoIndex + 1, KnotCount);
            bBetweenLoopedAndPostUnlooped = Bound < KnotCount && EvalTime < Data.Knots[Bound].Time;
        }
    }

    void ResolveExtrapolation()
    {
        const bool bInside = (bPre ? EvalTime > FirstTime : EvalTime >= FirstTime) && (bPre ? EvalTime <= LastTime : EvalTime < LastTime);
        if (bInside)
        {
            return;
        }

        const bool bDoPre  = bPreExtrapLoops && EvalTime < LastTime;
        const bool bDoPost = bPostExtrapLoops && EvalTime > FirstTime;
        if (bDoPre)
        {
            Extrapolate(Data.PreMode, Data.PreLoopBoundary, FirstTime - EvalTime, true);
        }
        else if (bDoPost)
        {
            Extrapolate(Data.PostMode, Data.PostLoopBoundary, EvalTime - LastTime, false);
        }
    }

    void Extrapolate(EUSDExtrapolation Mode, double Boundary, double Offset, bool bIsPre)
    {
        double LoopStart = FirstTime;
        double LoopEnd   = LastTime;
        if (!Math::IsNaN(Boundary))
        {
            // A boundary that isn't at a knot leaves the extrapolated side without a value
            const int32 Index = LowerBound(Boundary, 0, Data.Knots.Size());
            if (Index == Data.Knots.Size() || Data.Knots[Index].Time != Boundary)
            {
                bNoValue = true;
                return;
            }

            (bIsPre ? LoopEnd : LoopStart) = Boundary;
        }

        // A loop of no length holds the value at its end
        const double Span = LoopEnd - LoopStart;
        if (Span == 0.0)
        {
            EvalTime = bIsPre ? FirstTime : LastTime;
            bPre     = bIsPre;
            return;
        }

        const double Fraction      = Offset / Span;
        const int32  Truncated     = static_cast<int32>(Fraction);
        const bool   bBoundary     = Truncated == Fraction;
        const bool   bShortOffset  = bBoundary && ((bIsPre && !bPre) || (!bIsPre && bPre));
        const int32  Iterations    = bShortOffset ? Truncated : Truncated + 1;
        const int32  Hop           = bIsPre ? Iterations : -Iterations;
        EvalTime += Hop * Span;
        if (Mode == EUSDExtrapolation::LoopRepeat)
        {
            ValueOffset -= Hop * (GetLoopValue(LoopEnd, bIsPre) - GetLoopValue(LoopStart, bIsPre));
        }
        else if (Mode == EUSDExtrapolation::LoopOscillate && Hop % 2 != 0)
        {
            EvalTime = LoopStart + (Span - (EvalTime - LoopStart));
            bPre     = !bPre;
        }
    }

    // The value at an end of an extrapolation's loop, a knot's or its copy's where inner loops reach past the authored knots. OpenUSD 26.08
    // takes the values before both knots when extrapolating backwards and the ones after both forwards, where older versions mixed them.
    double GetLoopValue(double Time, bool bIsPre) const
    {
        FUSDKnot Knot;
        if (bFirstTimeLooped && Time == FirstTime)
        {
            Knot = CopyProtoKnot(FirstProtoIndex, -Data.NumPreLoops);
        }
        else if (bLastTimeLooped && Time == LastTime)
        {
            Knot = CopyProtoKnot(FirstProtoIndex, Data.NumPostLoops + 1);
        }
        else
        {
            Knot = Data.Knots[LowerBound(Time, 0, Data.Knots.Size())];
        }

        return bIsPre ? GetPreValue(Knot) : Knot.Value;
    }

    const FUSDSplineData& Data;
    double EvalTime;
    bool   bPre        = false;
    bool   bNoValue    = false;
    double ValueOffset = 0.0;

    bool   bInnerLoops      = false;
    int32  FirstProtoIndex  = 0;
    bool   bPreExtrapLoops  = false;
    bool   bPostExtrapLoops = false;
    double FirstTime        = 0.0;
    double LastTime         = 0.0;
    bool   bFirstTimeLooped = false;
    bool   bLastTimeLooped  = false;

    bool bBetweenLastProtoAndEnd       = false;
    bool bBetweenPreUnloopedAndLooped  = false;
    bool bBetweenLoopedAndPostUnlooped = false;

    FUSDKnot ExtrapKnot1;
    FUSDKnot ExtrapKnot2;
};

static bool Interpolate(const FUSDKnot& Begin, const FUSDKnot& End, double Time, bool bHermite, double& OutValue)
{
    switch (Begin.NextInterp)
    {
        case EUSDInterp::Block:
            return false;

        case EUSDInterp::Curve:
            OutValue = bHermite ? EvaluateHermite(Begin, End, Time) : EvaluateBezier(Begin, End, Time);
            return true;

        case EUSDInterp::Linear:
            OutValue = Begin.Value + GetSegmentSlope(Begin, End) * (Time - Begin.Time);
            return true;

        default:
            OutValue = Begin.Value;
            return true;
    }
}

static bool EvaluateMain(const FUSDSplineData& Data, const FUSDLoopResolver& Loops, double& OutValue)
{
    const TArray<FUSDKnot>& Knots = Data.Knots;
    const double Time  = Loops.GetEvalTime();
    const bool   bPre  = Loops.IsPre();
    const int32  Count = Knots.Size();

    const int32 Lower = CountTimesBefore(Count, Time, [&Knots](int32 Index) { return Knots[Index].Time; });
    const bool  bAtKnot      = Lower < Count && Knots[Lower].Time == Time;
    const int32 Previous     = Lower > 0 ? Lower - 1 : -1;
    const int32 Next         = bAtKnot ? Lower + 1 : Lower;
    const bool  bBeforeStart = Next == 0;
    const bool  bAfterEnd    = !Loops.IsBetweenLastProtoAndEnd() && Previous == Count - 1;
    const bool  bMultiple    = Count > 1;

    FUSDKnot PreviousKnot;
    FUSDKnot NextKnot;
    if (Previous >= 0)
    {
        PreviousKnot = Knots[Previous];
    }

    if (Next < Count)
    {
        NextKnot = Knots[Next];
    }

    if (bAtKnot)
    {
        const FUSDKnot& Knot = Knots[Lower];
        if (bPre)
        {
            if (Lower == 0 && Data.PreMode == EUSDExtrapolation::Block)
            {
                return false;
            }

            if (Lower > 0 && PreviousKnot.NextInterp == EUSDInterp::Block)
            {
                return false;
            }

            if (Lower > 0 && PreviousKnot.NextInterp == EUSDInterp::Held)
            {
                OutValue = PreviousKnot.Value;
                return true;
            }
        }
        else
        {
            if (Lower == Count - 1 && Data.PostMode == EUSDExtrapolation::Block)
            {
                return false;
            }

            if (Lower < Count - 1 && Knot.NextInterp == EUSDInterp::Block)
            {
                return false;
            }
        }

        OutValue = bPre ? GetPreValue(Knot) : Knot.Value;
        return true;
    }

    double Slope = 0.0;
    if (bBeforeStart)
    {
        FUSDKnot NextKnot2;
        if (Next + 1 < Count)
        {
            NextKnot2 = Knots[Next + 1];
        }

        Loops.ReplacePreExtrapolationKnots(NextKnot, NextKnot2);
        if (!GetExtrapolationSlope(Data.PreMode, Data.PreSlope, bMultiple, NextKnot, NextKnot2, true, Slope))
        {
            return false;
        }

        OutValue = GetPreValue(NextKnot) - Slope * (NextKnot.Time - Time);
        return true;
    }

    if (bAfterEnd)
    {
        FUSDKnot PreviousKnot2;
        if (Previous > 0)
        {
            PreviousKnot2 = Knots[Previous - 1];
        }

        Loops.ReplacePostExtrapolationKnots(PreviousKnot, PreviousKnot2);
        if (!GetExtrapolationSlope(Data.PostMode, Data.PostSlope, bMultiple, PreviousKnot, PreviousKnot2, false, Slope))
        {
            return false;
        }

        OutValue = PreviousKnot.Value + Slope * (Time - PreviousKnot.Time);
        return true;
    }

    Loops.ReplaceBoundaryKnots(PreviousKnot, NextKnot);
    return Interpolate(PreviousKnot, NextKnot, Time, Data.bHermite, OutValue);
}

bool USD::EvaluateSpline(const FUSDValue& Spline, double Time, double& OutValue)
{
    FUSDSplineData Data;
    if (!ReadSplineData(Spline, Data) || Data.Knots.IsEmpty())
    {
        return false;
    }

    const FUSDLoopResolver Loops(Data, Time);
    double Value = 0.0;
    if (Loops.HasNoValue() || !EvaluateMain(Data, Loops, Value))
    {
        return false;
    }

    OutValue = RoundSplineValue(Data.ValueType, Value + Loops.GetValueOffset());
    return true;
}

// Whether UsdStage interpolates a type's time samples linearly; the rest it holds
static bool IsInterpolatable(EUSDValueType Type)
{
    switch (Type)
    {
        case EUSDValueType::Half: case EUSDValueType::Float: case EUSDValueType::Double: case EUSDValueType::TimeCode:
        case EUSDValueType::Matrix2d: case EUSDValueType::Matrix3d: case EUSDValueType::Matrix4d:
        case EUSDValueType::Vec2d: case EUSDValueType::Vec2f: case EUSDValueType::Vec2h:
        case EUSDValueType::Vec3d: case EUSDValueType::Vec3f: case EUSDValueType::Vec3h:
        case EUSDValueType::Vec4d: case EUSDValueType::Vec4f: case EUSDValueType::Vec4h:
        case EUSDValueType::Quatd: case EUSDValueType::Quatf: case EUSDValueType::Quath:
            return true;

        default:
            return false;
    }
}

static void WriteComponent(FUSDValue& Value, int32 Index, double Number)
{
    const int32 Size = USD::GetComponentSize(Value.Type);
    uint8*      At   = Value.Data.Data() + Index * Size;
    if (Size == 2)
    {
        const uint16 Encoded = FFloat16(static_cast<float>(Number)).Encoded;
        Memory::Memcpy(At, &Encoded, sizeof(Encoded));
    }
    else if (Size == 4)
    {
        const float Single = static_cast<float>(Number);
        Memory::Memcpy(At, &Single, sizeof(Single));
    }
    else
    {
        Memory::Memcpy(At, &Number, sizeof(Number));
    }
}

static double RoundComponent(EUSDValueType Type, double Number)
{
    const int32 Size = USD::GetComponentSize(Type);
    return Size == 2 ? static_cast<double>(FFloat16(static_cast<float>(Number)).GetFloat()) : Size == 4 ? static_cast<double>(static_cast<float>(Number)) : Number;
}

// Lower and Upper blended by Alpha as Gf does: scalars in double, vectors and quaternions component by component in their own precision
static FUSDValue Lerp(const FUSDValue& Lower, const FUSDValue& Upper, double Alpha)
{
    FUSDValue Result = Lower;
    const int32 NumElements   = USD::GetNumElements(Lower);
    const int32 NumComponents = USD::GetNumComponents(Lower.Type);
    const bool  bQuaternion   = Lower.Type == EUSDValueType::Quatd || Lower.Type == EUSDValueType::Quatf || Lower.Type == EUSDValueType::Quath;
    const bool  bScalar       = NumComponents == 1;
    for (int32 Element = 0; Element < NumElements; ++Element)
    {
        const int32 Base = Element * NumComponents;
        double LowerWeight = 1.0 - Alpha;
        double UpperWeight = Alpha;
        if (bQuaternion)
        {
            // Slerp along the shorter arc, or a blend when the two are nearly the same, its angle in the quaternion's own precision
            double ImaginaryDot = 0.0;
            for (int32 Component = 0; Component < 3; ++Component)
            {
                ImaginaryDot += USD::GetComponent(Lower, Base + Component) * USD::GetComponent(Upper, Base + Component);
            }

            const double RealProduct = USD::GetComponent(Lower, Base + 3) * USD::GetComponent(Upper, Base + 3);
            double CosTheta = RoundComponent(Lower.Type, RoundComponent(Lower.Type, ImaginaryDot) + RoundComponent(Lower.Type, RealProduct));
            const bool bFlip = CosTheta < 0.0;
            CosTheta = bFlip ? -CosTheta : CosTheta;
            if (1.0 - CosTheta > 0.00001)
            {
                const double Theta    = RoundComponent(Lower.Type, std::acos(CosTheta));
                const double SinTheta = RoundComponent(Lower.Type, std::sin(Theta));
                LowerWeight = std::sin((1.0 - Alpha) * Theta) / SinTheta;
                UpperWeight = std::sin(Alpha * Theta) / SinTheta;
            }

            UpperWeight = bFlip ? -UpperWeight : UpperWeight;
        }

        for (int32 Component = 0; Component < NumComponents; ++Component)
        {
            const double LowerValue = USD::GetComponent(Lower, Base + Component);
            const double UpperValue = USD::GetComponent(Upper, Base + Component);
            const double Blended    = bScalar ? LowerWeight * LowerValue + UpperWeight * UpperValue
                                              : RoundComponent(Lower.Type, RoundComponent(Lower.Type, LowerValue * LowerWeight) + RoundComponent(Lower.Type, UpperValue * UpperWeight));
            WriteComponent(Result, Base + Component, Blended);
        }
    }

    return Result;
}

bool USD::EvaluateTimeSamples(const FUSDValue& Samples, double Time, bool bHeld, FUSDValue& OutValue)
{
    const int32 NumSamples = Samples.Type == EUSDValueType::TimeSamples && Samples.Children ? Math::Min(Samples.Children->Size(), Samples.Data.Size() / static_cast<int32>(sizeof(double))) : 0;
    if (NumSamples == 0)
    {
        return false;
    }

    // The samples bracketing Time, both the first before the first sample and the last after the last
    int32 Lower = CountTimesBefore(NumSamples, Time, [&Samples](int32 Index) { return GetNumber(Samples, Index); });
    if (Lower == NumSamples || (Lower > 0 && GetNumber(Samples, Lower) > Time))
    {
        --Lower;
    }

    int32 Upper = Lower;
    if (GetNumber(Samples, Lower) < Time && Lower + 1 < NumSamples)
    {
        Upper = Lower + 1;
    }

    const TArray<FUSDValue>& Values     = *Samples.Children;
    const FUSDValue&         LowerValue = Values[Lower];
    if (LowerValue.Type == EUSDValueType::ValueBlock)
    {
        return false;
    }

    const double LowerTime = GetNumber(Samples, Lower);
    const double UpperTime = GetNumber(Samples, Upper);
    const FUSDValue& UpperValue = Values[Upper];
    OutValue = LowerValue;
    if (bHeld || std::abs(LowerTime - UpperTime) <= SAMPLES_CLOSE_EPSILON || LowerTime >= UpperTime || UpperValue.Type != LowerValue.Type || UpperValue.bArray != LowerValue.bArray)
    {
        return true;
    }

    const double Alpha = (Time - LowerTime) / (UpperTime - LowerTime);
    if (Alpha == 0.0 || !IsInterpolatable(LowerValue.Type) || USD::GetNumElements(LowerValue) != USD::GetNumElements(UpperValue))
    {
        return true;
    }

    OutValue = Alpha == 1.0 ? UpperValue : Lerp(LowerValue, UpperValue, Alpha);
    return true;
}

bool USD::GetValueAtTime(const FUSDSpec& Attribute, double Time, FUSDValue& OutValue, bool bHeld)
{
    if (const FUSDValue* Samples = FindField(Attribute, TEXT("timeSamples")))
    {
        if (Samples->Children && !Samples->Children->IsEmpty())
        {
            return EvaluateTimeSamples(*Samples, Time, bHeld, OutValue);
        }
    }

    if (const FUSDValue* Spline = FindField(Attribute, TEXT("spline")))
    {
        double Number = 0.0;
        if (!EvaluateSpline(*Spline, Time, Number))
        {
            return false;
        }

        const FString& ValueType = Spline->Strings.IsEmpty() ? FString() : Spline->Strings[0];
        OutValue = MakeValue(ValueType == TEXT("float") ? EUSDValueType::Float : ValueType == TEXT("half") ? EUSDValueType::Half : ValueType == TEXT("timecode") ? EUSDValueType::TimeCode : EUSDValueType::Double);
        OutValue.Data.Resize(GetComponentSize(OutValue.Type));
        WriteComponent(OutValue, 0, Number);
        return true;
    }

    const FUSDValue* Default = FindField(Attribute, TEXT("default"));
    if (!Default || Default->Type == EUSDValueType::ValueBlock || Default->Type == EUSDValueType::AnimationBlock)
    {
        return false;
    }

    OutValue = *Default;
    return true;
}
