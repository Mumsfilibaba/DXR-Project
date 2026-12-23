#include "Core/Containers/Map.h"
#include "Core/Geometry/NURBS.h"
#include "Core/Math/Math.h"
#include "Core/Templates/TypeHash.h"

#include <cmath>

// B-spline evaluation as Piegl and Tiller's The NURBS Book writes it: the knot span by search, the basis functions and their first
// derivatives by the Cox-de Boor recurrence, and rational points as weighted sums divided by the summed weights

static constexpr int32 MAX_ORDER = 32;

// The trim curves' polylines take this many steps across each knot span of a curve that isn't linear
static constexpr int32 TRIM_SEGMENTS_PER_SPAN = 16;

struct FParameterKey
{
    double U = 0.0;
    double V = 0.0;

    bool operator==(const FParameterKey& Other) const
    {
        return U == Other.U && V == Other.V;
    }
};

template<>
struct THash<FParameterKey>
{
    static uint64 GetHash(const FParameterKey& Key)
    {
        uint64 Result = THash<double>::GetHash(Key.U);
        HashCombine<double>(Result, Key.V);
        return Result;
    }
};

struct FTrimSegment
{
    double U0, V0, U1, V1;
};

// The knot index i with Knots[i] <= Parameter < Knots[i + 1] among those the curve's points span, the last span closed at its end
static int32 FindKnotIndex(const TArray<double>& Knots, int32 Count, int32 Order, double Parameter)
{
    const int32 Low  = Order - 1;
    const int32 High = Count - 1;
    if (Parameter >= Knots[High + 1])
    {
        // A range ending inside repeated knots still takes the last span of nonzero width
        int32 Index = High;
        while (Index > Low && Knots[Index] >= Knots[High + 1])
        {
            --Index;
        }

        return Index;
    }

    if (Parameter <= Knots[Low])
    {
        int32 Index = Low;
        while (Index < High && Knots[Index + 1] <= Knots[Low])
        {
            ++Index;
        }

        return Index;
    }

    int32 Index = Low;
    while (Index < High && Knots[Index + 1] <= Parameter)
    {
        ++Index;
    }

    return Index;
}

// The Order basis functions nonzero in span Index at Parameter, and their first derivatives when OutDerivatives isn't null
static void ComputeBasis(const TArray<double>& Knots, int32 Index, int32 Order, double Parameter, double* OutBasis, double* OutDerivatives)
{
    const int32 Degree = Order - 1;
    double Table[MAX_ORDER][MAX_ORDER] = {};
    double Left[MAX_ORDER]  = {};
    double Right[MAX_ORDER] = {};
    Table[0][0] = 1.0;
    for (int32 Level = 1; Level <= Degree; ++Level)
    {
        Left[Level]  = Parameter - Knots[Index + 1 - Level];
        Right[Level] = Knots[Index + Level] - Parameter;
        double Saved = 0.0;
        for (int32 Step = 0; Step < Level; ++Step)
        {
            // The lower triangle keeps the knot differences, the upper the basis functions
            Table[Level][Step] = Right[Step + 1] + Left[Level - Step];
            const double Term  = Table[Level][Step] != 0.0 ? Table[Step][Level - 1] / Table[Level][Step] : 0.0;
            Table[Step][Level] = Saved + Right[Step + 1] * Term;
            Saved = Left[Level - Step] * Term;
        }

        Table[Level][Level] = Saved;
    }

    for (int32 Step = 0; Step <= Degree; ++Step)
    {
        OutBasis[Step] = Table[Step][Degree];
    }

    if (!OutDerivatives)
    {
        return;
    }

    for (int32 Step = 0; Step <= Degree; ++Step)
    {
        double Derivative = 0.0;
        if (Step >= 1 && Table[Degree][Step - 1] != 0.0)
        {
            Derivative += Table[Step - 1][Degree - 1] / Table[Degree][Step - 1];
        }

        if (Step <= Degree - 1 && Table[Degree][Step] != 0.0)
        {
            Derivative -= Table[Step][Degree - 1] / Table[Degree][Step];
        }

        OutDerivatives[Step] = Degree * Derivative;
    }
}

static bool AreKnotsValid(const TArray<double>& Knots, int32 Count, int32 Order)
{
    if (Order < 1 || Order > MAX_ORDER || Count < Order || Knots.Size() != Count + Order)
    {
        return false;
    }

    for (int32 Index = 1; Index < Knots.Size(); ++Index)
    {
        if (!(Knots[Index] >= Knots[Index - 1]))
        {
            return false;
        }
    }

    return Knots[Count] > Knots[Order - 1];
}

// The surface's weighted sums at (U, V), their u and v derivatives too when OutDerivativeU isn't null, over Dimension values per point
static void SumSurface(const FNURBSSurface& Surface, const double* Data, int32 Dimension, double U, double V, double* OutValues, double& OutWeight,
                       double* OutDerivativeU, double& OutWeightU, double* OutDerivativeV, double& OutWeightV)
{
    double BasisU[MAX_ORDER], DerivativeU[MAX_ORDER], BasisV[MAX_ORDER], DerivativeV[MAX_ORDER];
    const int32 SpanU = FindKnotIndex(Surface.UKnots, Surface.UCount, Surface.UOrder, U);
    const int32 SpanV = FindKnotIndex(Surface.VKnots, Surface.VCount, Surface.VOrder, V);
    ComputeBasis(Surface.UKnots, SpanU, Surface.UOrder, U, BasisU, OutDerivativeU ? DerivativeU : nullptr);
    ComputeBasis(Surface.VKnots, SpanV, Surface.VOrder, V, BasisV, OutDerivativeU ? DerivativeV : nullptr);

    for (int32 Component = 0; Component < Dimension; ++Component)
    {
        OutValues[Component] = 0.0;
        if (OutDerivativeU)
        {
            OutDerivativeU[Component] = 0.0;
            OutDerivativeV[Component] = 0.0;
        }
    }

    OutWeight = OutWeightU = OutWeightV = 0.0;
    for (int32 StepV = 0; StepV < Surface.VOrder; ++StepV)
    {
        const int32 Row = SpanV - (Surface.VOrder - 1) + StepV;
        for (int32 StepU = 0; StepU < Surface.UOrder; ++StepU)
        {
            const int32  Point  = Row * Surface.UCount + SpanU - (Surface.UOrder - 1) + StepU;
            const double Weight = Surface.Weights.IsEmpty() ? 1.0 : Surface.Weights[Point];
            const double Blend  = BasisU[StepU] * BasisV[StepV] * Weight;
            OutWeight += Blend;
            for (int32 Component = 0; Component < Dimension; ++Component)
            {
                OutValues[Component] += Blend * Data[Point * Dimension + Component];
            }

            if (OutDerivativeU)
            {
                const double BlendU = DerivativeU[StepU] * BasisV[StepV] * Weight;
                const double BlendV = BasisU[StepU] * DerivativeV[StepV] * Weight;
                OutWeightU += BlendU;
                OutWeightV += BlendV;
                for (int32 Component = 0; Component < Dimension; ++Component)
                {
                    OutDerivativeU[Component] += BlendU * Data[Point * Dimension + Component];
                    OutDerivativeV[Component] += BlendV * Data[Point * Dimension + Component];
                }
            }
        }
    }
}

static void EvaluateWithTangents(const FNURBSSurface& Surface, double U, double V, double* OutPosition, double* OutCross)
{
    double Sum[3], SumU[3], SumV[3];
    double Weight = 0.0, WeightU = 0.0, WeightV = 0.0;
    SumSurface(Surface, Surface.Points.Data(), 3, U, V, Sum, Weight, SumU, WeightU, SumV, WeightV);

    double TangentU[3], TangentV[3];
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        OutPosition[Axis] = Weight != 0.0 ? Sum[Axis] / Weight : 0.0;
        TangentU[Axis]    = Weight != 0.0 ? (SumU[Axis] - WeightU * OutPosition[Axis]) / Weight : 0.0;
        TangentV[Axis]    = Weight != 0.0 ? (SumV[Axis] - WeightV * OutPosition[Axis]) / Weight : 0.0;
    }

    OutCross[0] = TangentU[1] * TangentV[2] - TangentU[2] * TangentV[1];
    OutCross[1] = TangentU[2] * TangentV[0] - TangentU[0] * TangentV[2];
    OutCross[2] = TangentU[0] * TangentV[1] - TangentU[1] * TangentV[0];
}

static double GetLength(const double* Vector)
{
    return std::sqrt(Vector[0] * Vector[0] + Vector[1] * Vector[1] + Vector[2] * Vector[2]);
}

void NURBS::GetRange(const TArray<double>& Knots, int32 Count, int32 Order, const double* Authored, double& OutMin, double& OutMax)
{
    OutMin = Knots[Order - 1];
    OutMax = Knots[Count];
    if (Authored && Authored[1] > Authored[0])
    {
        OutMin = Math::Max(OutMin, Authored[0]);
        OutMax = Math::Min(OutMax, Authored[1]);
    }
}

int32 NURBS::FindSpan(const TArray<double>& Knots, int32 Count, int32 Order, double Parameter, double& OutFraction)
{
    const int32  Index = FindKnotIndex(Knots, Count, Order, Parameter);
    const double Width = Knots[Index + 1] - Knots[Index];
    OutFraction = Width > 0.0 ? Math::Clamp((Parameter - Knots[Index]) / Width, 0.0, 1.0) : 0.0;
    return Index - (Order - 1);
}

void NURBS::Evaluate(const FNURBSSurface& Surface, double U, double V, double* OutPosition, double* OutNormal)
{
    EvaluateWithTangents(Surface, U, V, OutPosition, OutNormal);
    double Length = GetLength(OutNormal);

    // Where a tangent vanishes, as at a sphere's pole, the normal is the limit from just inside the range
    double MinU, MaxU, MinV, MaxV;
    GetRange(Surface.UKnots, Surface.UCount, Surface.UOrder, Surface.URange, MinU, MaxU);
    GetRange(Surface.VKnots, Surface.VCount, Surface.VOrder, Surface.VRange, MinV, MaxV);
    for (double Offset = 1e-6; Length < 1e-12 && Offset < 0.02; Offset *= 4.0)
    {
        const double NearU = U + (U < 0.5 * (MinU + MaxU) ? 1.0 : -1.0) * Offset * (MaxU - MinU);
        const double NearV = V + (V < 0.5 * (MinV + MaxV) ? 1.0 : -1.0) * Offset * (MaxV - MinV);
        double Unused[3];
        EvaluateWithTangents(Surface, NearU, NearV, Unused, OutNormal);
        Length = GetLength(OutNormal);
    }

    for (int32 Axis = 0; Axis < 3 && Length > 0.0; ++Axis)
    {
        OutNormal[Axis] /= Length;
    }
}

void NURBS::EvaluateControlData(const FNURBSSurface& Surface, const TArray<double>& Data, int32 Dimension, double U, double V, double* OutValues)
{
    double Weight = 0.0, Unused = 0.0;
    SumSurface(Surface, Data.Data(), Dimension, U, V, OutValues, Weight, nullptr, Unused, nullptr, Unused);
    for (int32 Component = 0; Component < Dimension; ++Component)
    {
        OutValues[Component] = Weight != 0.0 ? OutValues[Component] / Weight : 0.0;
    }
}

// The parameters a direction is sampled at: its range's ends and every knot inside it, with Segments steps across each span between
static void BuildSteps(const TArray<double>& Knots, int32 Count, int32 Order, double Min, double Max, int32 Segments, TArray<double>& OutSteps)
{
    const int32 Steps = Order <= 2 ? 1 : Segments;
    OutSteps.Add(Min);
    for (int32 Index = Order - 1; Index < Count; ++Index)
    {
        const double Start = Math::Max(Knots[Index], Min);
        const double End   = Math::Min(Knots[Index + 1], Max);
        if (End <= Start)
        {
            continue;
        }

        for (int32 Step = 1; Step <= Steps; ++Step)
        {
            const double Parameter = Step == Steps ? End : Start + (End - Start) * double(Step) / double(Steps);
            if (Parameter > OutSteps.Last())
            {
                OutSteps.Add(Parameter);
            }
        }
    }
}

// A trim curve as a polyline in parameter space over its range, appended to a loop's points
static bool AppendTrimCurve(const FNURBSTrimCurve& Curve, TArray<double>& InOutPoints)
{
    const int32 Count = Curve.Points.Size() / 3;
    if (Curve.Points.Size() != Count * 3 || !AreKnotsValid(Curve.Knots, Count, Curve.Order))
    {
        return false;
    }

    double Min, Max;
    NURBS::GetRange(Curve.Knots, Count, Curve.Order, Curve.Range, Min, Max);
    TArray<double> Steps;
    BuildSteps(Curve.Knots, Count, Curve.Order, Min, Max, TRIM_SEGMENTS_PER_SPAN, Steps);

    double Basis[MAX_ORDER];
    for (double Parameter : Steps)
    {
        const int32 Span = FindKnotIndex(Curve.Knots, Count, Curve.Order, Parameter);
        ComputeBasis(Curve.Knots, Span, Curve.Order, Parameter, Basis, nullptr);
        double Sum[2] = {};
        double Weight = 0.0;
        for (int32 Step = 0; Step < Curve.Order; ++Step)
        {
            const int32  Point = Span - (Curve.Order - 1) + Step;
            const double Blend = Basis[Step] * Curve.Points[Point * 3 + 2];
            Sum[0] += Blend * Curve.Points[Point * 3];
            Sum[1] += Blend * Curve.Points[Point * 3 + 1];
            Weight += Blend;
        }

        if (Weight == 0.0)
        {
            return false;
        }

        const double U = Sum[0] / Weight;
        const double V = Sum[1] / Weight;
        const int32  Last = InOutPoints.Size();
        if (Last < 2 || InOutPoints[Last - 2] != U || InOutPoints[Last - 1] != V)
        {
            InOutPoints.Append({ U, V });
        }
    }

    return true;
}

// Even-odd: a point is kept when a ray from it toward +u crosses the trim segments an odd number of times
static bool IsKept(const TArray<FTrimSegment>& Segments, double U, double V)
{
    bool bInside = false;
    for (const FTrimSegment& Segment : Segments)
    {
        if ((Segment.V0 > V) != (Segment.V1 > V))
        {
            const double Crossing = Segment.U0 + (V - Segment.V0) * (Segment.U1 - Segment.U0) / (Segment.V1 - Segment.V0);
            bInside ^= U < Crossing;
        }
    }

    return bInside;
}

// A segment clipped to a cell by Liang and Barsky's method; false when none of it is inside
static bool ClipSegment(const FTrimSegment& Segment, double MinU, double MaxU, double MinV, double MaxV, FTrimSegment& OutClipped)
{
    const double DeltaU = Segment.U1 - Segment.U0;
    const double DeltaV = Segment.V1 - Segment.V0;
    const double P[4] = { -DeltaU, DeltaU, -DeltaV, DeltaV };
    const double Q[4] = { Segment.U0 - MinU, MaxU - Segment.U0, Segment.V0 - MinV, MaxV - Segment.V0 };
    double Enter = 0.0;
    double Leave = 1.0;
    for (int32 Edge = 0; Edge < 4; ++Edge)
    {
        if (P[Edge] == 0.0)
        {
            if (Q[Edge] < 0.0)
            {
                return false;
            }

            continue;
        }

        const double Ratio = Q[Edge] / P[Edge];
        if (P[Edge] < 0.0)
        {
            Enter = Math::Max(Enter, Ratio);
        }
        else
        {
            Leave = Math::Min(Leave, Ratio);
        }
    }

    if (Enter > Leave)
    {
        return false;
    }

    OutClipped = { Segment.U0 + Enter * DeltaU, Segment.V0 + Enter * DeltaV, Segment.U0 + Leave * DeltaU, Segment.V0 + Leave * DeltaV };
    return true;
}

class FTessellator
{
public:
    FTessellator(const FNURBSSurface& InSurface, FNURBSTessellation& InOut)
        : Surface(InSurface)
        , Out(InOut)
    {
    }

    int32 GetVertex(double U, double V)
    {
        const FParameterKey Key = { U, V };
        if (const int32* Existing = Vertices.Find(Key))
        {
            return *Existing;
        }

        double Position[3], Normal[3];
        NURBS::Evaluate(Surface, U, V, Position, Normal);
        const int32 Index = Out.Positions.Size() / 3;
        Out.Positions.Append({ Position[0], Position[1], Position[2] });
        Out.Normals.Append({ Normal[0], Normal[1], Normal[2] });
        Out.Parameters.Append({ U, V });
        Vertices.Add(Key, Index);
        return Index;
    }

    // A quadrilateral counterclockwise in parameter space, as two triangles, the degenerate one of a triangle left out
    void AddQuad(double U0, double V00, double V01, double U1, double V10, double V11)
    {
        const int32 A = GetVertex(U0, V00);
        const int32 B = GetVertex(U1, V10);
        const int32 C = GetVertex(U1, V11);
        const int32 D = GetVertex(U0, V01);
        if (A != B && B != C && A != C)
        {
            Out.Triangles.Append({ A, B, C });
        }

        if (A != C && C != D && A != D)
        {
            Out.Triangles.Append({ A, C, D });
        }
    }

    // A cell crossed by trim segments, cut into vertical slabs at their ends; within a slab the segments don't cross, so the spans between
    // them alternate and each kept span is a trapezoid
    void AddTrimmedCell(double MinU, double MaxU, double MinV, double MaxV, const TArray<FTrimSegment>& Segments, const TArray<FTrimSegment>& Clipped)
    {
        TArray<double> Cuts = { MinU, MaxU };
        for (const FTrimSegment& Segment : Clipped)
        {
            Cuts.Append({ Segment.U0, Segment.U1 });
        }

        Cuts.Sort();
        for (int32 Index = 0; Index + 1 < Cuts.Size(); ++Index)
        {
            const double SlabMin = Cuts[Index];
            const double SlabMax = Cuts[Index + 1];
            if (SlabMax - SlabMin <= (MaxU - MinU) * 1e-9)
            {
                continue;
            }

            // The boundaries crossing the slab, bottom to top: the cell's edges and each segment spanning it, as v at the slab's two sides
            struct FBoundary
            {
                double VMin, VMax, VMiddle;
            };

            TArray<FBoundary> Boundaries = { { MinV, MinV, MinV }, { MaxV, MaxV, MaxV } };
            const double Middle = 0.5 * (SlabMin + SlabMax);
            for (const FTrimSegment& Segment : Clipped)
            {
                const double Low  = Math::Min(Segment.U0, Segment.U1);
                const double High = Math::Max(Segment.U0, Segment.U1);
                if (Low > SlabMin || High < SlabMax || High - Low <= 0.0)
                {
                    continue;
                }

                const auto At = [&Segment](double U) { return Segment.V0 + (U - Segment.U0) * (Segment.V1 - Segment.V0) / (Segment.U1 - Segment.U0); };
                Boundaries.Add({ At(SlabMin), At(SlabMax), At(Middle) });
            }

            Boundaries.SortWithPredicate([](const FBoundary& Left, const FBoundary& Right) { return Left.VMiddle < Right.VMiddle; });
            for (int32 Span = 0; Span + 1 < Boundaries.Size(); ++Span)
            {
                const FBoundary& Bottom = Boundaries[Span];
                const FBoundary& Top    = Boundaries[Span + 1];
                if (Top.VMiddle - Bottom.VMiddle <= (MaxV - MinV) * 1e-9 || !IsKept(Segments, Middle, 0.5 * (Bottom.VMiddle + Top.VMiddle)))
                {
                    continue;
                }

                AddQuad(SlabMin, Bottom.VMin, Top.VMin, SlabMax, Bottom.VMax, Top.VMax);
            }
        }
    }

private:
    const FNURBSSurface&        Surface;
    FNURBSTessellation&         Out;
    TMap<FParameterKey, int32>  Vertices;
};

bool NURBS::Tessellate(const FNURBSSurface& Surface, int32 SegmentsPerSpan, FNURBSTessellation& OutTessellation, FString& OutError)
{
    OutTessellation = FNURBSTessellation();
    if (!AreKnotsValid(Surface.UKnots, Surface.UCount, Surface.UOrder) || !AreKnotsValid(Surface.VKnots, Surface.VCount, Surface.VOrder))
    {
        OutError = FString(TEXT("its orders, vertex counts and knots don't fit together"));
        return false;
    }

    const int64 NumPoints = static_cast<int64>(Surface.UCount) * Surface.VCount;
    if (Surface.Points.Size() != NumPoints * 3 || (!Surface.Weights.IsEmpty() && Surface.Weights.Size() != NumPoints))
    {
        OutError = FString::Printf(TEXT("it has %d points and %d weights for %d by %d control points"), Surface.Points.Size() / 3, Surface.Weights.Size(), Surface.UCount, Surface.VCount);
        return false;
    }

    TArray<FTrimSegment> Segments;
    for (const FNURBSTrimLoop& Loop : Surface.TrimLoops)
    {
        TArray<double> Points;
        for (const FNURBSTrimCurve& Curve : Loop.Curves)
        {
            if (!AppendTrimCurve(Curve, Points))
            {
                OutError = FString(TEXT("a trim curve's order, knots and points don't fit together"));
                return false;
            }
        }

        const int32 Count = Points.Size() / 2;
        for (int32 Index = 0; Index < Count && Count >= 3; ++Index)
        {
            const int32 Next = (Index + 1) % Count;
            if (Points[Index * 2] != Points[Next * 2] || Points[Index * 2 + 1] != Points[Next * 2 + 1])
            {
                Segments.Add({ Points[Index * 2], Points[Index * 2 + 1], Points[Next * 2], Points[Next * 2 + 1] });
            }
        }
    }

    double MinU, MaxU, MinV, MaxV;
    GetRange(Surface.UKnots, Surface.UCount, Surface.UOrder, Surface.URange, MinU, MaxU);
    GetRange(Surface.VKnots, Surface.VCount, Surface.VOrder, Surface.VRange, MinV, MaxV);
    if (!(MaxU > MinU) || !(MaxV > MinV))
    {
        OutError = FString(TEXT("its range is empty"));
        return false;
    }

    TArray<double> StepsU;
    TArray<double> StepsV;
    BuildSteps(Surface.UKnots, Surface.UCount, Surface.UOrder, MinU, MaxU, Math::Max(SegmentsPerSpan, 1), StepsU);
    BuildSteps(Surface.VKnots, Surface.VCount, Surface.VOrder, MinV, MaxV, Math::Max(SegmentsPerSpan, 1), StepsV);

    FTessellator Tessellator(Surface, OutTessellation);
    TArray<FTrimSegment> Clipped;
    for (int32 Row = 0; Row + 1 < StepsV.Size(); ++Row)
    {
        for (int32 Column = 0; Column + 1 < StepsU.Size(); ++Column)
        {
            const double U0 = StepsU[Column];
            const double U1 = StepsU[Column + 1];
            const double V0 = StepsV[Row];
            const double V1 = StepsV[Row + 1];

            Clipped.Clear();
            for (const FTrimSegment& Segment : Segments)
            {
                FTrimSegment Inside;
                if (Math::Max(Segment.U0, Segment.U1) >= U0 && Math::Min(Segment.U0, Segment.U1) <= U1 && Math::Max(Segment.V0, Segment.V1) >= V0 &&
                    Math::Min(Segment.V0, Segment.V1) <= V1 && ClipSegment(Segment, U0, U1, V0, V1, Inside))
                {
                    Clipped.Add(Inside);
                }
            }

            if (!Clipped.IsEmpty())
            {
                Tessellator.AddTrimmedCell(U0, U1, V0, V1, Segments, Clipped);
            }
            else if (Segments.IsEmpty() || IsKept(Segments, 0.5 * (U0 + U1), 0.5 * (V0 + V1)))
            {
                Tessellator.AddQuad(U0, V0, V1, U1, V0, V1);
            }
        }
    }

    return true;
}
