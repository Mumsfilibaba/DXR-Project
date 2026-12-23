#include "NURBSTests.h"

#include <Core/Geometry/NURBS.h>

#include "TestCommon/TestMacros.h"
#include "TestCommon/TestMath.h"

#include <cmath>

// Surfaces whose shapes are known exactly: a rational quadratic arc lies on its circle wherever it's evaluated, and a trimmed patch keeps
// exactly the parameter area its trim polylines leave

static constexpr double HALF_ROOT2 = 0.70710678118654752440;

// A cylinder of radius 2 around +Z, height 3: a full circle of four rational quadratic arcs along u, a line along v
static FNURBSSurface MakeCylinder()
{
    static constexpr double Circle[9][3] = { { 2, 0, 1 }, { 2, 2, HALF_ROOT2 }, { 0, 2, 1 }, { -2, 2, HALF_ROOT2 }, { -2, 0, 1 }, { -2, -2, HALF_ROOT2 }, { 0, -2, 1 }, { 2, -2, HALF_ROOT2 }, { 2, 0, 1 } };

    FNURBSSurface Surface;
    Surface.UCount = 9;
    Surface.VCount = 2;
    Surface.UOrder = 3;
    Surface.VOrder = 2;
    Surface.UKnots = { 0, 0, 0, 0.25, 0.25, 0.5, 0.5, 0.75, 0.75, 1, 1, 1 };
    Surface.VKnots = { 0, 0, 1, 1 };
    for (int32 Row = 0; Row < 2; ++Row)
    {
        for (const double (&Point)[3] : Circle)
        {
            Surface.Points.Append({ Point[0], Point[1], 3.0 * Row });
            Surface.Weights.Add(Point[2]);
        }
    }

    return Surface;
}

// The upper half of a unit sphere around +Z: the circle along u, and along v a quarter of one from the equator to the pole, where all of u is
// one point
static FNURBSSurface MakeHemisphere()
{
    static constexpr double Quarter[3][3] = { { 1, 0, 1 }, { 1, 1, HALF_ROOT2 }, { 0, 1, 1 } };

    const FNURBSSurface Cylinder = MakeCylinder();

    FNURBSSurface Surface;
    Surface.UCount = 9;
    Surface.VCount = 3;
    Surface.UOrder = 3;
    Surface.VOrder = 3;
    Surface.UKnots = Cylinder.UKnots;
    Surface.VKnots = { 0, 0, 0, 1, 1, 1 };
    for (const double (&Row)[3] : Quarter)
    {
        for (int32 Index = 0; Index < 9; ++Index)
        {
            Surface.Points.Append({ Cylinder.Points[Index * 3] * 0.5 * Row[0], Cylinder.Points[Index * 3 + 1] * 0.5 * Row[0], Row[1] });
            Surface.Weights.Add(Cylinder.Weights[Index] * Row[2]);
        }
    }

    return Surface;
}

// A unit square in the xy plane, with parameters equal to its coordinates
static FNURBSSurface MakeSquare()
{
    FNURBSSurface Surface;
    Surface.UCount = 2;
    Surface.VCount = 2;
    Surface.UOrder = 2;
    Surface.VOrder = 2;
    Surface.UKnots = { 0, 0, 1, 1 };
    Surface.VKnots = { 0, 0, 1, 1 };
    Surface.Points = { 0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 0 };
    return Surface;
}

// A circle of radius Radius around (0.5, 0.5) in parameter space, as one rational quadratic trim curve of four arcs
static FNURBSTrimLoop MakeCircleLoop(double Radius)
{
    static constexpr double Unit[9][3] = { { 1, 0, 1 }, { 1, 1, HALF_ROOT2 }, { 0, 1, 1 }, { -1, 1, HALF_ROOT2 }, { -1, 0, 1 }, { -1, -1, HALF_ROOT2 }, { 0, -1, 1 }, { 1, -1, HALF_ROOT2 }, { 1, 0, 1 } };

    FNURBSTrimLoop  Loop;
    FNURBSTrimCurve& Curve = Loop.Curves.Emplace();
    Curve.Order = 3;
    Curve.Knots = { 0, 0, 0, 0.25, 0.25, 0.5, 0.5, 0.75, 0.75, 1, 1, 1 };
    for (const double (&Point)[3] : Unit)
    {
        Curve.Points.Append({ 0.5 + Radius * Point[0], 0.5 + Radius * Point[1], Point[2] });
    }

    return Loop;
}

// The square's boundary as four linear curves, counterclockwise
static FNURBSTrimLoop MakeSquareLoop()
{
    static constexpr double Corners[5][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 }, { 0, 0 } };

    FNURBSTrimLoop Loop;
    for (int32 Side = 0; Side < 4; ++Side)
    {
        FNURBSTrimCurve& Curve = Loop.Curves.Emplace();
        Curve.Order  = 2;
        Curve.Knots  = { 0, 0, 1, 1 };
        Curve.Points = { Corners[Side][0], Corners[Side][1], 1.0, Corners[Side + 1][0], Corners[Side + 1][1], 1.0 };
    }

    return Loop;
}

// The area of the polygon the circle loop becomes, from the same 16 steps across each of its four arcs the tessellator takes
static double GetCirclePolygonArea(double Radius)
{
    static constexpr double Arcs[4][3][3] = {
        { { 1, 0, 1 }, { 1, 1, HALF_ROOT2 }, { 0, 1, 1 } }, { { 0, 1, 1 }, { -1, 1, HALF_ROOT2 }, { -1, 0, 1 } },
        { { -1, 0, 1 }, { -1, -1, HALF_ROOT2 }, { 0, -1, 1 } }, { { 0, -1, 1 }, { 1, -1, HALF_ROOT2 }, { 1, 0, 1 } } };

    TArray<double> Points;
    for (const double (&Arc)[3][3] : Arcs)
    {
        for (int32 Step = 0; Step < 16; ++Step)
        {
            const double T = Step / 16.0;
            const double B[3] = { (1 - T) * (1 - T) * Arc[0][2], 2 * T * (1 - T) * Arc[1][2], T * T * Arc[2][2] };
            const double W = B[0] + B[1] + B[2];
            Points.Append({ Radius * (B[0] * Arc[0][0] + B[1] * Arc[1][0] + B[2] * Arc[2][0]) / W, Radius * (B[0] * Arc[0][1] + B[1] * Arc[1][1] + B[2] * Arc[2][1]) / W });
        }
    }

    double Area = 0.0;
    for (int32 Index = 0; Index < Points.Size() / 2; ++Index)
    {
        const int32 Next = (Index + 1) % (Points.Size() / 2);
        Area += Points[Index * 2] * Points[Next * 2 + 1] - Points[Next * 2] * Points[Index * 2 + 1];
    }

    return 0.5 * Area;
}

// The tessellation's area in parameter space, its triangles counterclockwise there
static double GetParameterArea(const FNURBSTessellation& Tessellation, bool& OutAllCounterclockwise)
{
    double Area = 0.0;
    OutAllCounterclockwise = true;
    for (int32 Index = 0; Index < Tessellation.Triangles.Size(); Index += 3)
    {
        const double* A = &Tessellation.Parameters[Tessellation.Triangles[Index] * 2];
        const double* B = &Tessellation.Parameters[Tessellation.Triangles[Index + 1] * 2];
        const double* C = &Tessellation.Parameters[Tessellation.Triangles[Index + 2] * 2];
        const double Twice = (B[0] - A[0]) * (C[1] - A[1]) - (C[0] - A[0]) * (B[1] - A[1]);
        OutAllCounterclockwise = OutAllCounterclockwise && Twice > 0.0;
        Area += 0.5 * Twice;
    }

    return Area;
}

bool NURBS_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A rational cylinder evaluates onto its circle, with radial normals, eight steps across each quadratic span and one along the line"));
    {
        FNURBSTessellation Tessellation;
        FString            Error;
        TEST_CHECK(NURBS::Tessellate(MakeCylinder(), 8, Tessellation, Error) && !Tessellation.Positions.IsEmpty() && Tessellation.Normals.Size() == Tessellation.Positions.Size());
        TEST_EXPECT(Tessellation.Triangles.Size() == 4 * 8 * 2 * 3);

        double RadiusError = 0.0;
        double NormalError = 0.0;
        for (int32 Vertex = 0; Vertex < Tessellation.Positions.Size() / 3; ++Vertex)
        {
            const double* Position = &Tessellation.Positions[Vertex * 3];
            const double* Normal   = &Tessellation.Normals[Vertex * 3];
            const double  Radius   = std::sqrt(Position[0] * Position[0] + Position[1] * Position[1]);
            RadiusError = std::fmax(RadiusError, TestMath::GetDifference(Radius, 2.0));
            NormalError = std::fmax(NormalError, TestMath::GetDifference(Normal[0] * Position[0] / Radius + Normal[1] * Position[1] / Radius, 1.0) + TestMath::GetDifference(Normal[2], 0.0));
        }

        TEST_EXPECT(RadiusError < 1e-12 && NormalError < 1e-9);

        bool bCounterclockwise = false;
        TEST_EXPECT(std::fabs(GetParameterArea(Tessellation, bCounterclockwise) - 1.0) < 1e-12 && bCounterclockwise);
    }

    TEST_SECTION(TEXT("A hemisphere's normals point away from its middle, at the pole too, where the tangent along u vanishes"));
    {
        FNURBSTessellation Tessellation;
        FString            Error;
        TEST_CHECK(NURBS::Tessellate(MakeHemisphere(), 8, Tessellation, Error) && !Tessellation.Positions.IsEmpty() && Tessellation.Normals.Size() == Tessellation.Positions.Size());

        double NormalError = 0.0;
        int32  NumAtPole   = 0;
        for (int32 Vertex = 0; Vertex < Tessellation.Positions.Size() / 3; ++Vertex)
        {
            const double* Position = &Tessellation.Positions[Vertex * 3];
            const double* Normal   = &Tessellation.Normals[Vertex * 3];
            NormalError = std::fmax(NormalError, TestMath::GetDifference(Normal[0] * Position[0] + Normal[1] * Position[1] + Normal[2] * Position[2], 1.0));
            NumAtPole  += Position[2] > 1.0 - 1e-12 ? 1 : 0;
        }

        TEST_EXPECT(NumAtPole == 4 * 8 + 1 && NormalError < 1e-9);
    }

    TEST_SECTION(TEXT("Trim loops cut exactly along their polylines: a square boundary with a circular hole, and a hole alone keeping its inside"));
    {
        const double HoleArea = GetCirclePolygonArea(0.25);

        FNURBSSurface Holed = MakeSquare();
        Holed.TrimLoops.Add(MakeSquareLoop());
        Holed.TrimLoops.Add(MakeCircleLoop(0.25));
        FNURBSTessellation Tessellation;
        FString            Error;
        TEST_EXPECT(NURBS::Tessellate(Holed, 8, Tessellation, Error));

        bool bCounterclockwise = false;
        TEST_EXPECT(std::fabs(GetParameterArea(Tessellation, bCounterclockwise) - (1.0 - HoleArea)) < 1e-12 && bCounterclockwise);

        bool bOutsideHole = true;
        for (int32 Vertex = 0; Vertex < Tessellation.Parameters.Size() / 2; ++Vertex)
        {
            const double U = Tessellation.Parameters[Vertex * 2] - 0.5;
            const double V = Tessellation.Parameters[Vertex * 2 + 1] - 0.5;
            bOutsideHole = bOutsideHole && std::sqrt(U * U + V * V) > 0.25 * std::cos(3.14159265358979323846 / 32.0) - 1e-9;
            bOutsideHole = bOutsideHole && Tessellation.Positions[Vertex * 3 + 2] == 0.0;
        }

        TEST_EXPECT(bOutsideHole);

        FNURBSSurface Disc = MakeSquare();
        Disc.TrimLoops.Add(MakeCircleLoop(0.25));
        TEST_EXPECT(NURBS::Tessellate(Disc, 8, Tessellation, Error));
        TEST_EXPECT(std::fabs(GetParameterArea(Tessellation, bCounterclockwise) - HoleArea) < 1e-12 && bCounterclockwise);
    }

    TEST_SECTION(TEXT("Ranges, control data and refusals"));
    {
        // Half the cylinder's range is half its triangles, and data blends as its points do
        FNURBSSurface Half = MakeCylinder();
        Half.URange[0] = 0.0;
        Half.URange[1] = 0.5;
        FNURBSTessellation Tessellation;
        FString            Error;
        TEST_EXPECT(NURBS::Tessellate(Half, 8, Tessellation, Error) && Tessellation.Triangles.Size() == 2 * 8 * 2 * 3);

        double Position[3], Normal[3], Blended[3];
        NURBS::Evaluate(Half, 0.125, 0.5, Position, Normal);
        NURBS::EvaluateControlData(Half, Half.Points, 3, 0.125, 0.5, Blended);
        TEST_EXPECT(std::fabs(Blended[0] - Position[0]) < 1e-12 && std::fabs(Blended[1] - Position[1]) < 1e-12 && std::fabs(Position[0] - std::sqrt(2.0)) < 1e-12);

        double Fraction = 0.0;
        TEST_EXPECT(NURBS::FindSpan(Half.UKnots, Half.UCount, Half.UOrder, 0.3, Fraction) == 2 && std::fabs(Fraction - 0.2) < 1e-12);

        FNURBSSurface Broken = MakeCylinder();
        Broken.UKnots.Pop();
        TEST_EXPECT(!NURBS::Tessellate(Broken, 8, Tessellation, Error) && Error.Contains(TEXT("knots")));

        FNURBSSurface TooFew = MakeCylinder();
        TooFew.Weights.Pop();
        TEST_EXPECT(!NURBS::Tessellate(TooFew, 8, Tessellation, Error) && Error.Contains(TEXT("18 points and 17 weights")));
        TooFew.Weights.Clear();
        TooFew.Points.Pop();
        TEST_EXPECT(!NURBS::Tessellate(TooFew, 8, Tessellation, Error) && Error.Contains(TEXT("points")));

        // 2^32 control points, which 32 bits count as none
        FNURBSSurface Vast;
        Vast.UCount = 1 << 16;
        Vast.VCount = 1 << 16;
        Vast.UOrder = 2;
        Vast.VOrder = 2;
        for (int32 Knot = 0; Knot < (1 << 16) + 2; ++Knot)
        {
            Vast.UKnots.Add(Knot);
            Vast.VKnots.Add(Knot);
        }

        TEST_EXPECT(!NURBS::Tessellate(Vast, 1, Tessellation, Error) && Error.Contains(TEXT("0 points")));

        // A range that ends before it starts says nothing, so it's all of the knots, but there's nothing in one past them
        FNURBSSurface Ranged = MakeCylinder();
        Ranged.URange[0] = 0.75;
        Ranged.URange[1] = 0.25;
        TEST_EXPECT(NURBS::Tessellate(Ranged, 8, Tessellation, Error) && Tessellation.Triangles.Size() == 4 * 8 * 2 * 3);
        Ranged.URange[0] = 2.0;
        Ranged.URange[1] = 3.0;
        TEST_EXPECT(!NURBS::Tessellate(Ranged, 8, Tessellation, Error) && Error.Contains(TEXT("range is empty")));

        FNURBSSurface BadTrim = MakeSquare();
        BadTrim.TrimLoops.Add(MakeCircleLoop(0.25));
        BadTrim.TrimLoops[0].Curves[0].Knots.Pop();
        TEST_EXPECT(!NURBS::Tessellate(BadTrim, 8, Tessellation, Error) && Error.Contains(TEXT("trim")));
    }

    TEST_END();
}
