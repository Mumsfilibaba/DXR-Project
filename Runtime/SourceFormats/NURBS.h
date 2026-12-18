#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

struct FNURBSTrimCurve
{
    int32          Order = 0;
    TArray<double> Knots;

    /** @brief The part of the knots' range the curve covers; an empty range means all of it */
    double         Range[2] = { 0.0, 0.0 };

    /** @brief Control points as (u, v, weight), u and v not multiplied by the weight */
    TArray<double> Points;
};

struct FNURBSTrimLoop
{
    /** @brief The curves that join to close the loop, in order */
    TArray<FNURBSTrimCurve> Curves;
};

struct FNURBSSurface
{
    int32          UCount = 0;
    int32          VCount = 0;
    int32          UOrder = 0;
    int32          VOrder = 0;
    TArray<double> UKnots;
    TArray<double> VKnots;

    /** @brief The part of each knot range the surface covers; an empty range means all of it */
    double         URange[2] = { 0.0, 0.0 };
    double         VRange[2] = { 0.0, 0.0 };

    /** @brief Control points as x, y and z, u varying fastest, and their weights, empty for a polynomial surface; not multiplied by the weights */
    TArray<double> Points;
    TArray<double> Weights;

    /** @brief Loops in parameter space; a point is kept where it's inside an odd number of them, so outer boundaries hold holes */
    TArray<FNURBSTrimLoop> TrimLoops;
};

struct FNURBSTessellation
{
    /** @brief Per vertex: its position, its unit normal, the cross product of the u and v tangents, and its parameters (u, v) */
    TArray<double> Positions;
    TArray<double> Normals;
    TArray<double> Parameters;

    /** @brief Triangles counterclockwise in parameter space, so facing along their normals */
    TArray<int32>  Triangles;
};

struct SOURCEFORMATS_API NURBS
{
    /**
     * @brief Tessellate a rational or polynomial B-spline surface over its range: a grid of SegmentsPerSpan steps across each knot span
     * (one where the surface is linear), cut along its trim loops exactly in parameter space. False with the reason in OutError for a
     * surface whose counts, orders, knots or weights don't fit together
     */
    static bool Tessellate(const FNURBSSurface& Surface, int32 SegmentsPerSpan, FNURBSTessellation& OutTessellation, FString& OutError);

    /** @return Returns the surface's position at (U, V), and in OutNormal the cross product of its tangents there, normalized when it isn't zero */
    static void Evaluate(const FNURBSSurface& Surface, double U, double V, double* OutPosition, double* OutNormal);

    /** @brief Blend data given per control point, Dimension values each, at (U, V) with the surface's basis and weights, as its points blend */
    static void EvaluateControlData(const FNURBSSurface& Surface, const TArray<double>& Data, int32 Dimension, double U, double V, double* OutValues);

    /** @brief The span a parameter falls in along one direction, counted from the first of the Count - Order + 1 spans, and where in it */
    static int32 FindSpan(const TArray<double>& Knots, int32 Count, int32 Order, double Parameter, double& OutFraction);

    /** @brief The full range of a surface direction's knots: from knot Order - 1 to knot Count, or the authored range when there is one */
    static void GetRange(const TArray<double>& Knots, int32 Count, int32 Order, const double* Authored, double& OutMin, double& OutMax);
};
