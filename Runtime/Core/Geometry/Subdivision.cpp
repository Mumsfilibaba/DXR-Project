#include "Core/Containers/Map.h"
#include "Core/Geometry/Subdivision.h"
#include "Core/Math/Math.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Templates/NumericLimits.h"

#include <cmath>

// The rules follow OpenSubdiv's (Modified Apache 2.0, Copyright Pixar and DreamWorks Animation LLC, see LICENSE-OpenSubdiv.md), so a
// surface refines as the applications that author subdivision surfaces show it: how the cage is tagged (boundaries, non-manifold edges and
// vertices, corners and holes), how sharpness decays from level to level, each scheme's masks and the blend between two of them where a
// crease decays, and how face-varying values split along seams under each linear interpolation option. Every level keeps the faces and
// edges around each manifold vertex in order, each edge leaving the vertex in the face after it, which the face-varying rules rely on

static constexpr float SHARPNESS_SMOOTH   = 0.0f;
static constexpr float SHARPNESS_INFINITE = 10.0f;

static constexpr uint8 EDGE_NON_MANIFOLD = 1 << 0;
static constexpr uint8 EDGE_BOUNDARY     = 1 << 1;
static constexpr uint8 EDGE_INF_SHARP    = 1 << 2;
static constexpr uint8 EDGE_SEMI_SHARP   = 1 << 3;

static constexpr uint8 VERTEX_NON_MANIFOLD     = 1 << 0;
static constexpr uint8 VERTEX_BOUNDARY         = 1 << 1;
static constexpr uint8 VERTEX_INF_SHARP        = 1 << 2;
static constexpr uint8 VERTEX_SEMI_SHARP       = 1 << 3;
static constexpr uint8 VERTEX_SEMI_SHARP_EDGES = 1 << 4;

static constexpr uint8 RULE_SMOOTH = 1 << 0;
static constexpr uint8 RULE_DART   = 1 << 1;
static constexpr uint8 RULE_CREASE = 1 << 2;
static constexpr uint8 RULE_CORNER = 1 << 3;

static constexpr uint8 FACE_VARYING_EDGE_MISMATCH = 1 << 0;
static constexpr uint8 FACE_VARYING_EDGE_LINEAR   = 1 << 1;

static constexpr uint8 VALUE_MISMATCH   = 1 << 0;
static constexpr uint8 VALUE_CREASE     = 1 << 1;
static constexpr uint8 VALUE_SEMI_SHARP = 1 << 2;
static constexpr uint8 VALUE_DEP_SHARP  = 1 << 3;

static constexpr float CATMULL_CLARK_SMOOTH_TRIANGLE_WEIGHT = 0.470f;

// What's counted around a vertex, an edge or a face is kept in 16 bits, as OpenSubdiv keeps it
static constexpr int32 VALENCE_LIMIT = TNumericLimits<uint16>::Max();

// The most vertices and face corners a level has between them, so that four floats for each are counted in 32 bits
static constexpr int64 MAX_LEVEL_ELEMENTS = TNumericLimits<int32>::Max() / 4;

struct FSubdivisionFaceVarying
{
    bool  bLinear             = false;
    bool  bLinearBoundaries   = false;
    bool  bDependentSharpness = false;
    int32 NumValues           = 0;

    /** @brief The value of each face vertex, laid out as the level's face vertices */
    TArray<int32> FaceValues;
    TArray<uint8> EdgeFlags;

    /** @brief Each vertex's distinct values, its siblings, which sit one after another from its offset */
    TArray<uint16> SiblingCounts;
    TArray<int32>  SiblingOffsets;

    /** @brief Which sibling each of a vertex's faces holds, laid out as the level's vertex faces */
    TArray<uint16> VertexFaceSiblings;

    /** @brief Per sibling: its value, its flags, and the first and last of the vertex's faces its crease spans */
    TArray<int32>  Values;
    TArray<uint8>  ValueFlags;
    TArray<uint16> CreaseStarts;
    TArray<uint16> CreaseEnds;
};

struct FSubdivisionLevel
{
    int32 NumVertices = 0;
    int32 NumEdges    = 0;
    int32 NumFaces    = 0;
    int32 MaxValence  = 0;

    /** @brief Where the vertices made from the parent's faces and edges start, after those made from its vertices, and the edges made from its edges */
    int32 FirstVertexFromFaces = 0;
    int32 FirstVertexFromEdges = 0;
    int32 FirstEdgeFromEdges   = 0;

    TArray<int32> FaceOffsets;
    TArray<int32> FaceVertices;
    TArray<int32> FaceEdges;
    TArray<int32> ParentFaces;
    TArray<uint8> FaceHoles;

    TArray<int32>  EdgeVertices;
    TArray<int32>  EdgeFaceOffsets;
    TArray<int32>  EdgeFaces;
    TArray<uint16> EdgeFaceLocals;
    TArray<uint8>  EdgeFlags;
    TArray<float>  EdgeSharpness;

    /** @brief Each vertex's faces with where it sits in each, and its edges with which of their ends it is */
    TArray<int32>  VertexFaceOffsets;
    TArray<int32>  VertexFaces;
    TArray<uint16> VertexFaceLocals;
    TArray<int32>  VertexEdgeOffsets;
    TArray<int32>  VertexEdges;
    TArray<uint8>  VertexEdgeLocals;
    TArray<uint8>  VertexFlags;
    TArray<uint8>  VertexRules;
    TArray<float>  VertexSharpness;

    TArray<FSubdivisionFaceVarying> FaceVarying;
};

struct FSubdivisionMask
{
    float  VertexWeights[2] = {};
    float* EdgeWeights      = nullptr;
    float* FaceWeights      = nullptr;
    int32  NumEdgeWeights   = 0;
    int32  NumFaceWeights   = 0;
    bool   bFaceCenters     = false;
};

struct FSubdivisionValueSpan
{
    uint16 Size               = 0;
    uint16 Start              = 0;
    uint16 DisctsEdgeCount    = 0;
    uint16 SemiSharpEdgeCount = 0;
    uint16 InfSharpEdgeCount  = 0;
};

static bool IsSmooth(float Sharpness)
{
    return Sharpness <= SHARPNESS_SMOOTH;
}

static bool IsSharp(float Sharpness)
{
    return Sharpness > SHARPNESS_SMOOTH;
}

static bool IsInfinite(float Sharpness)
{
    return Sharpness >= SHARPNESS_INFINITE;
}

static bool IsSemiSharp(float Sharpness)
{
    return Sharpness > SHARPNESS_SMOOTH && Sharpness < SHARPNESS_INFINITE;
}

static float DecrementSharpness(float Sharpness)
{
    if (IsSmooth(Sharpness))
    {
        return SHARPNESS_SMOOTH;
    }

    if (IsInfinite(Sharpness))
    {
        return SHARPNESS_INFINITE;
    }

    return Sharpness > 1.0f ? Sharpness - 1.0f : SHARPNESS_SMOOTH;
}

static uint8 GetVertexRule(float VertexSharpness, int32 SharpEdgeCount)
{
    if (IsSharp(VertexSharpness))
    {
        return RULE_CORNER;
    }

    return SharpEdgeCount > 2 ? RULE_CORNER : static_cast<uint8>(1 << SharpEdgeCount);
}

static void AverageSemiSharpness(int32 Count, const float* Sharpnesses, float& OutSum, int32& OutCount)
{
    OutSum   = 0.0f;
    OutCount = 0;
    for (int32 Index = 0; Index < Count; ++Index)
    {
        if (IsSemiSharp(Sharpnesses[Index]))
        {
            ++OutCount;
            OutSum += Sharpnesses[Index];
        }
    }
}

// A semi-sharp edge's sharpness a level down at one of its ends, which Chaikin's rule blends with the other semi-sharp edges there
static float SubdivideEdgeSharpnessAtVertex(ESubdivisionCreaseMethod Method, float EdgeSharpness, int32 Count, const float* Sharpnesses)
{
    if (Method == ESubdivisionCreaseMethod::Uniform || Count < 2)
    {
        return DecrementSharpness(EdgeSharpness);
    }

    if (IsSmooth(EdgeSharpness))
    {
        return SHARPNESS_SMOOTH;
    }

    if (IsInfinite(EdgeSharpness))
    {
        return SHARPNESS_INFINITE;
    }

    float Sum        = 0.0f;
    int32 SharpCount = 0;
    AverageSemiSharpness(Count, Sharpnesses, Sum, SharpCount);
    if (SharpCount > 1)
    {
        const float Average = (Sum - EdgeSharpness) / static_cast<float>(SharpCount - 1);
        EdgeSharpness = (0.75f * EdgeSharpness) + (0.25f * Average);
    }

    EdgeSharpness -= 1.0f;
    return IsSharp(EdgeSharpness) ? EdgeSharpness : SHARPNESS_SMOOTH;
}

static void SubdivideEdgeSharpnessesAroundVertex(ESubdivisionCreaseMethod Method, int32 Count, const float* Parent, float* OutChild)
{
    if (Method == ESubdivisionCreaseMethod::Uniform || Count < 2)
    {
        for (int32 Index = 0; Index < Count; ++Index)
        {
            OutChild[Index] = DecrementSharpness(Parent[Index]);
        }

        return;
    }

    float Sum        = 0.0f;
    int32 SharpCount = 0;
    AverageSemiSharpness(Count, Parent, Sum, SharpCount);
    for (int32 Index = 0; Index < Count; ++Index)
    {
        const float Sharpness = Parent[Index];
        if (SharpCount == 0)
        {
            OutChild[Index] = Sharpness;
        }
        else if (IsSmooth(Sharpness))
        {
            OutChild[Index] = SHARPNESS_SMOOTH;
        }
        else if (IsInfinite(Sharpness))
        {
            OutChild[Index] = SHARPNESS_INFINITE;
        }
        else if (SharpCount == 1)
        {
            OutChild[Index] = DecrementSharpness(Sharpness);
        }
        else
        {
            const float OtherAverage = (Sum - Sharpness) / static_cast<float>(SharpCount - 1);
            const float Child        = ((0.75f * Sharpness) + (0.25f * OtherAverage)) - 1.0f;
            OutChild[Index] = IsSmooth(Child) ? SHARPNESS_SMOOTH : Child;
        }
    }
}

// How much of a vertex's sharper rule survives into a level where its sharpness, or that of the edges around it, decays below one
static float ComputeFractionalWeight(ESubdivisionCreaseMethod Method, float ParentVertexSharpness, float ChildVertexSharpness, int32 Count, const float* ParentSharpness, const float* ChildSharpness)
{
    int32 TransitionCount = 0;
    float TransitionSum   = 0.0f;
    if (IsSharp(ParentVertexSharpness) && IsSmooth(ChildVertexSharpness))
    {
        TransitionCount = 1;
        TransitionSum   = ParentVertexSharpness;
    }

    for (int32 Index = 0; Index < Count; ++Index)
    {
        const bool bTransition = Method == ESubdivisionCreaseMethod::Uniform ? IsSharp(ParentSharpness[Index]) && ParentSharpness[Index] <= 1.0f : IsSharp(ParentSharpness[Index]) && IsSmooth(ChildSharpness[Index]);
        if (bTransition)
        {
            TransitionSum += ParentSharpness[Index];
            ++TransitionCount;
        }
    }

    if (TransitionCount == 0)
    {
        return 0.0f;
    }

    const float Weight = TransitionSum / static_cast<float>(TransitionCount);
    return Weight > 1.0f ? 1.0f : Weight;
}

static int32 GetFaceSize(const FSubdivisionLevel& Level, int32 Face)
{
    return Level.FaceOffsets[Face + 1] - Level.FaceOffsets[Face];
}

static int32 GetNumEdgeFaces(const FSubdivisionLevel& Level, int32 Edge)
{
    return Level.EdgeFaceOffsets[Edge + 1] - Level.EdgeFaceOffsets[Edge];
}

static int32 GetNumVertexFaces(const FSubdivisionLevel& Level, int32 Vertex)
{
    return Level.VertexFaceOffsets[Vertex + 1] - Level.VertexFaceOffsets[Vertex];
}

static int32 GetNumVertexEdges(const FSubdivisionLevel& Level, int32 Vertex)
{
    return Level.VertexEdgeOffsets[Vertex + 1] - Level.VertexEdgeOffsets[Vertex];
}

static int32 FindIndex(const int32* Values, int32 Count, int32 Value, int32 Start = 0)
{
    for (int32 Index = Start; Index < Count; ++Index)
    {
        if (Values[Index] == Value)
        {
            return Index;
        }
    }

    return Count;
}

static void AssignCreaseEdgeMask(FSubdivisionMask& Mask)
{
    Mask.VertexWeights[0] = 0.5f;
    Mask.VertexWeights[1] = 0.5f;
    Mask.NumEdgeWeights   = 0;
    Mask.NumFaceWeights   = 0;
    Mask.bFaceCenters     = false;
}

static void AssignSmoothEdgeMask(const FSubdivisionOptions& Options, const FSubdivisionLevel& Level, int32 Edge, FSubdivisionMask& Mask)
{
    const int32 NumFaces = GetNumEdgeFaces(Level, Edge);
    Mask.NumEdgeWeights = 0;
    Mask.NumFaceWeights = NumFaces;
    if (Options.Scheme == ESubdivisionScheme::Loop)
    {
        // Loop's face weights go to the vertex across each triangle from the edge
        Mask.bFaceCenters     = false;
        Mask.VertexWeights[0] = 0.375f;
        Mask.VertexWeights[1] = 0.375f;
        const float FaceWeight = NumFaces == 2 ? 0.125f : 0.125f * (2.0f / static_cast<float>(NumFaces));
        for (int32 Index = 0; Index < NumFaces; ++Index)
        {
            Mask.FaceWeights[Index] = FaceWeight;
        }

        return;
    }

    Mask.bFaceCenters = true;
    bool bFace0Triangle = false;
    bool bFace1Triangle = false;
    if (Options.TriangleRule == ESubdivisionTriangleRule::Smooth && NumFaces == 2)
    {
        bFace0Triangle = GetFaceSize(Level, Level.EdgeFaces[Level.EdgeFaceOffsets[Edge]]) == 3;
        bFace1Triangle = GetFaceSize(Level, Level.EdgeFaces[Level.EdgeFaceOffsets[Edge] + 1]) == 3;
    }

    if (!bFace0Triangle && !bFace1Triangle)
    {
        Mask.VertexWeights[0] = 0.25f;
        Mask.VertexWeights[1] = 0.25f;
        const float FaceWeight = NumFaces == 2 ? 0.25f : 0.5f / static_cast<float>(NumFaces);
        for (int32 Index = 0; Index < NumFaces; ++Index)
        {
            Mask.FaceWeights[Index] = FaceWeight;
        }

        return;
    }

    const float Face0Weight = bFace0Triangle ? CATMULL_CLARK_SMOOTH_TRIANGLE_WEIGHT : 0.25f;
    const float Face1Weight = bFace1Triangle ? CATMULL_CLARK_SMOOTH_TRIANGLE_WEIGHT : 0.25f;
    const float FaceWeight  = 0.5f * (Face0Weight + Face1Weight);
    const float VertexWeight = 0.5f * (1.0f - 2.0f * FaceWeight);
    Mask.VertexWeights[0] = VertexWeight;
    Mask.VertexWeights[1] = VertexWeight;
    Mask.FaceWeights[0]   = FaceWeight;
    Mask.FaceWeights[1]   = FaceWeight;
}

// An edge's new vertex: smooth, a crease's midpoint, or for a semi-sharp edge whose new vertex isn't a crease a blend of the two by its sharpness
static void ComputeEdgeMask(const FSubdivisionOptions& Options, const FSubdivisionLevel& Level, int32 Edge, uint8 ChildRule, FSubdivisionMask& Mask)
{
    if (Options.Scheme == ESubdivisionScheme::Bilinear)
    {
        AssignCreaseEdgeMask(Mask);
        return;
    }

    const float Sharpness = Level.EdgeSharpness[Edge];
    if (!IsSharp(Sharpness))
    {
        AssignSmoothEdgeMask(Options, Level, Edge, Mask);
        return;
    }

    if (ChildRule == RULE_CREASE)
    {
        AssignCreaseEdgeMask(Mask);
        return;
    }

    AssignSmoothEdgeMask(Options, Level, Edge, Mask);
    const float ParentWeight = Sharpness;
    const float ChildWeight  = 1.0f - ParentWeight;
    Mask.VertexWeights[0] = ParentWeight * 0.5f + ChildWeight * Mask.VertexWeights[0];
    Mask.VertexWeights[1] = ParentWeight * 0.5f + ChildWeight * Mask.VertexWeights[1];
    for (int32 Index = 0; Index < Mask.NumFaceWeights; ++Index)
    {
        Mask.FaceWeights[Index] *= ChildWeight;
    }
}

static void AssignSmoothVertexMask(const FSubdivisionOptions& Options, int32 Valence, FSubdivisionMask& Mask)
{
    if (Options.Scheme == ESubdivisionScheme::Loop)
    {
        float EdgeWeight   = 0.0625f;
        float VertexWeight = 0.625f;
        if (Valence != 6)
        {
            const double DoubleValence = static_cast<double>(Valence);
            const double Inverse       = 1.0 / DoubleValence;
            const double CosTheta      = std::cos(3.14159265358979323846 * 2.0 * Inverse);
            const double Beta          = 0.25 * CosTheta + 0.375;
            EdgeWeight   = static_cast<float>((0.625 - (Beta * Beta)) * Inverse);
            VertexWeight = static_cast<float>(1.0 - (static_cast<double>(EdgeWeight) * DoubleValence));
        }

        Mask.VertexWeights[0] = VertexWeight;
        Mask.NumEdgeWeights   = Valence;
        Mask.NumFaceWeights   = 0;
        Mask.bFaceCenters     = false;
        for (int32 Index = 0; Index < Valence; ++Index)
        {
            Mask.EdgeWeights[Index] = EdgeWeight;
        }

        return;
    }

    const float FaceWeight = 1.0f / (static_cast<float>(Valence) * static_cast<float>(Valence));
    Mask.VertexWeights[0] = static_cast<float>(Valence - 2) / static_cast<float>(Valence);
    Mask.NumEdgeWeights   = Valence;
    Mask.NumFaceWeights   = Valence;
    Mask.bFaceCenters     = true;
    for (int32 Index = 0; Index < Valence; ++Index)
    {
        Mask.EdgeWeights[Index] = FaceWeight;
        Mask.FaceWeights[Index] = FaceWeight;
    }
}

static void AssignCreaseVertexMask(const float* EdgeSharpness, int32 NumEdges, FSubdivisionMask& Mask)
{
    // The crease runs along the first and last sharp edges around the vertex, its only two
    int32 First = 0;
    while (IsSmooth(EdgeSharpness[First]))
    {
        ++First;
    }

    int32 Last = NumEdges - 1;
    while (IsSmooth(EdgeSharpness[Last]))
    {
        --Last;
    }

    Mask.VertexWeights[0] = 0.75f;
    Mask.NumEdgeWeights   = NumEdges;
    Mask.NumFaceWeights   = 0;
    Mask.bFaceCenters     = false;
    for (int32 Index = 0; Index < NumEdges; ++Index)
    {
        Mask.EdgeWeights[Index] = 0.0f;
    }

    Mask.EdgeWeights[First] = 0.125f;
    Mask.EdgeWeights[Last]  = 0.125f;
}

static void AssignCornerVertexMask(FSubdivisionMask& Mask)
{
    Mask.VertexWeights[0] = 1.0f;
    Mask.NumEdgeWeights   = 0;
    Mask.NumFaceWeights   = 0;
    Mask.bFaceCenters     = false;
}

static void AssignVertexMaskForRule(const FSubdivisionOptions& Options, uint8 Rule, int32 NumFaces, const float* EdgeSharpness, int32 NumEdges, FSubdivisionMask& Mask)
{
    if (Rule == RULE_SMOOTH || Rule == RULE_DART)
    {
        AssignSmoothVertexMask(Options, NumFaces, Mask);
    }
    else if (Rule == RULE_CREASE)
    {
        AssignCreaseVertexMask(EdgeSharpness, NumEdges, Mask);
    }
    else
    {
        AssignCornerVertexMask(Mask);
    }
}

// Mask = DestinationWeight * Mask + SourceWeight * Source, where the source has the weights the destination lacks
static void CombineVertexMasks(const FSubdivisionMask& Source, float SourceWeight, float DestinationWeight, FSubdivisionMask& Mask)
{
    Mask.VertexWeights[0] = DestinationWeight * Mask.VertexWeights[0] + SourceWeight * Source.VertexWeights[0];
    if (Source.NumEdgeWeights > 0)
    {
        const bool bHadEdges = Mask.NumEdgeWeights > 0;
        Mask.NumEdgeWeights = Source.NumEdgeWeights;
        for (int32 Index = 0; Index < Source.NumEdgeWeights; ++Index)
        {
            Mask.EdgeWeights[Index] = bHadEdges ? DestinationWeight * Mask.EdgeWeights[Index] + SourceWeight * Source.EdgeWeights[Index] : SourceWeight * Source.EdgeWeights[Index];
        }
    }

    if (Source.NumFaceWeights > 0)
    {
        const bool bHadFaces = Mask.NumFaceWeights > 0;
        Mask.NumFaceWeights = Source.NumFaceWeights;
        Mask.bFaceCenters   = Source.bFaceCenters;
        for (int32 Index = 0; Index < Source.NumFaceWeights; ++Index)
        {
            Mask.FaceWeights[Index] = bHadFaces ? DestinationWeight * Mask.FaceWeights[Index] + SourceWeight * Source.FaceWeights[Index] : SourceWeight * Source.FaceWeights[Index];
        }
    }
}

// A vertex's new position by its rule, blended with the rule it takes a level down when sharpness decays below one there.
// Scratch holds four times the level's largest valence
static void ComputeVertexMask(const FSubdivisionOptions& Options, const FSubdivisionLevel& Parent, const FSubdivisionLevel& Child, int32 Vertex, FSubdivisionMask& Mask, FSubdivisionMask& ChildMask, float* Scratch)
{
    if (Options.Scheme == ESubdivisionScheme::Bilinear)
    {
        AssignCornerVertexMask(Mask);
        return;
    }

    const uint8 ParentRule = Parent.VertexRules[Vertex];
    const uint8 ChildRule  = Child.VertexRules[Vertex];
    const int32 NumFaces   = GetNumVertexFaces(Parent, Vertex);
    if (ParentRule == RULE_SMOOTH || ParentRule == RULE_DART)
    {
        AssignSmoothVertexMask(Options, NumFaces, Mask);
        return;
    }

    const int32  NumEdges        = GetNumVertexEdges(Parent, Vertex);
    const int32* Edges           = Parent.VertexEdges.Data() + Parent.VertexEdgeOffsets[Vertex];
    float*       ParentSharpness = Scratch;
    float*       ChildSharpness  = Scratch + NumEdges;
    for (int32 Index = 0; Index < NumEdges; ++Index)
    {
        ParentSharpness[Index] = Parent.EdgeSharpness[Edges[Index]];
    }

    AssignVertexMaskForRule(Options, ParentRule, NumFaces, ParentSharpness, NumEdges, Mask);
    if (ChildRule == ParentRule)
    {
        return;
    }

    SubdivideEdgeSharpnessesAroundVertex(Options.CreaseMethod, NumEdges, ParentSharpness, ChildSharpness);
    AssignVertexMaskForRule(Options, ChildRule, NumFaces, ChildSharpness, NumEdges, ChildMask);

    const float ParentWeight = ComputeFractionalWeight(Options.CreaseMethod, Parent.VertexSharpness[Vertex], Child.VertexSharpness[Vertex], NumEdges, ParentSharpness, ChildSharpness);
    CombineVertexMasks(ChildMask, 1.0f - ParentWeight, ParentWeight, Mask);
}

static void AddWithWeight(float* Destination, const float* Source, float Weight, int32 NumComponents)
{
    for (int32 Component = 0; Component < NumComponents; ++Component)
    {
        Destination[Component] += Source[Component] * Weight;
    }
}

static void Clear(float* Destination, int32 NumComponents)
{
    for (int32 Component = 0; Component < NumComponents; ++Component)
    {
        Destination[Component] = 0.0f;
    }
}

// Builds CSR offsets from counts already stored at Offsets[Index + 1]
static void AccumulateOffsets(TArray<int32>& Offsets)
{
    Offsets[0] = 0;
    for (int32 Index = 1; Index < Offsets.Size(); ++Index)
    {
        Offsets[Index] += Offsets[Index - 1];
    }
}

static int32 FindEdge(const FSubdivisionLevel& Level, int32 Vertex0, int32 Vertex1)
{
    for (int32 Slot = Level.VertexEdgeOffsets[Vertex0]; Slot < Level.VertexEdgeOffsets[Vertex0 + 1]; ++Slot)
    {
        const int32  Edge = Level.VertexEdges[Slot];
        const int32* Ends = &Level.EdgeVertices[Edge * 2];
        if (Vertex0 != Vertex1 ? (Ends[0] == Vertex1 || Ends[1] == Vertex1) : Ends[0] == Ends[1])
        {
            return Edge;
        }
    }

    return -1;
}

// Puts a vertex's faces and edges in order around it, starting at a boundary edge if it has one; false when they don't form a single fan
static bool OrderVertexFacesAndEdges(FSubdivisionLevel& Level, int32 Vertex, TArray<int32>& OrderedFaces, TArray<int32>& OrderedEdges)
{
    const int32  FaceCount = GetNumVertexFaces(Level, Vertex);
    const int32  EdgeCount = GetNumVertexEdges(Level, Vertex);
    int32*       Faces     = Level.VertexFaces.Data() + Level.VertexFaceOffsets[Vertex];
    int32*       Edges     = Level.VertexEdges.Data() + Level.VertexEdgeOffsets[Vertex];
    if (FaceCount == 0 || EdgeCount < 2 || EdgeCount - FaceCount > 1)
    {
        return false;
    }

    int32 StartFace   = -1;
    int32 StartEdge   = -1;
    int32 StartInFace = 0;
    if (EdgeCount == FaceCount)
    {
        StartFace   = Faces[0];
        StartInFace = FindIndex(&Level.FaceVertices[Level.FaceOffsets[StartFace]], GetFaceSize(Level, StartFace), Vertex);
        StartEdge   = Level.FaceEdges[Level.FaceOffsets[StartFace] + StartInFace];
    }
    else
    {
        for (int32 Index = 0; Index < EdgeCount; ++Index)
        {
            if (GetNumEdgeFaces(Level, Edges[Index]) == 1)
            {
                StartEdge   = Edges[Index];
                StartFace   = Level.EdgeFaces[Level.EdgeFaceOffsets[StartEdge]];
                StartInFace = FindIndex(&Level.FaceVertices[Level.FaceOffsets[StartFace]], GetFaceSize(Level, StartFace), Vertex);
                if (StartEdge == Level.FaceEdges[Level.FaceOffsets[StartFace] + StartInFace])
                {
                    break;
                }
            }
        }

        if (StartEdge < 0)
        {
            return false;
        }
    }

    OrderedFaces.Reset(FaceCount, -1);
    OrderedEdges.Reset(EdgeCount, -1);
    OrderedFaces[0] = StartFace;
    OrderedEdges[0] = StartEdge;
    int32 OrderedFaceCount = 1;
    int32 OrderedEdgeCount = 1;
    const int32 FirstEdge = StartEdge;
    while (OrderedEdgeCount < EdgeCount)
    {
        const int32  Size      = GetFaceSize(Level, StartFace);
        const int32* FaceEdges = &Level.FaceEdges[Level.FaceOffsets[StartFace]];
        const int32  NextEdge  = FaceEdges[StartInFace ? StartInFace - 1 : Size - 1];
        if (NextEdge == StartEdge || NextEdge == FirstEdge)
        {
            return false;
        }

        OrderedEdges[OrderedEdgeCount++] = NextEdge;
        if (OrderedFaceCount < FaceCount)
        {
            const int32  NumEdgeFaces = GetNumEdgeFaces(Level, NextEdge);
            const int32* EdgeFaces    = &Level.EdgeFaces[Level.EdgeFaceOffsets[NextEdge]];
            if (NumEdgeFaces == 0 || (NumEdgeFaces == 1 && EdgeFaces[0] == StartFace))
            {
                return false;
            }

            StartFace   = EdgeFaces[EdgeFaces[0] == StartFace ? 1 : 0];
            StartInFace = FindIndex(&Level.FaceEdges[Level.FaceOffsets[StartFace]], GetFaceSize(Level, StartFace), NextEdge);
            OrderedFaces[OrderedFaceCount++] = StartFace;
        }

        StartEdge = NextEdge;
    }

    if (OrderedFaceCount != FaceCount)
    {
        return false;
    }

    for (int32 Index = 0; Index < FaceCount; ++Index)
    {
        Faces[Index] = OrderedFaces[Index];
    }

    for (int32 Index = 0; Index < EdgeCount; ++Index)
    {
        Edges[Index] = OrderedEdges[Index];
    }

    return true;
}

// Whether a non-manifold vertex on exactly two non-manifold edges is a crease along them: each fan of faces between them runs from one to the other
static bool IsNonManifoldCrease(const FSubdivisionLevel& Level, int32 Vertex)
{
    int32 NonManifoldEdges[2] = { -1, -1 };
    for (int32 Slot = Level.VertexEdgeOffsets[Vertex]; Slot < Level.VertexEdgeOffsets[Vertex + 1]; ++Slot)
    {
        const int32 Edge = Level.VertexEdges[Slot];
        if (Level.EdgeFlags[Edge] & EDGE_NON_MANIFOLD)
        {
            if (NonManifoldEdges[1] >= 0)
            {
                return false;
            }

            NonManifoldEdges[NonManifoldEdges[0] >= 0 ? 1 : 0] = Edge;
        }
        else if (GetNumEdgeFaces(Level, Edge) != 2)
        {
            return false;
        }
    }

    if (NonManifoldEdges[1] < 0 || GetNumEdgeFaces(Level, NonManifoldEdges[0]) != GetNumEdgeFaces(Level, NonManifoldEdges[1]))
    {
        return false;
    }

    const int32 NumVertexFaces = GetNumVertexFaces(Level, Vertex);
    int32 FacesTraversed = 0;
    for (int32 Side = 0; Side < 2; ++Side)
    {
        const int32 StartEdge = NonManifoldEdges[Side];
        const int32 EndEdge   = NonManifoldEdges[1 - Side];
        for (int32 Slot = Level.EdgeFaceOffsets[StartEdge]; Slot < Level.EdgeFaceOffsets[StartEdge + 1]; ++Slot)
        {
            const int32 StartFace = Level.EdgeFaces[Slot];
            if (Level.FaceVertices[Level.FaceOffsets[StartFace] + Level.EdgeFaceLocals[Slot]] != Vertex)
            {
                continue;
            }

            int32 NextEdge = StartEdge;
            int32 NextFace = StartFace;
            for (int32 Step = 0; NextEdge != EndEdge; ++Step)
            {
                if (Step > NumVertexFaces)
                {
                    return false;
                }

                if (NextEdge != StartEdge)
                {
                    const int32* Pair = &Level.EdgeFaces[Level.EdgeFaceOffsets[NextEdge]];
                    NextFace = Pair[Pair[0] == NextFace ? 1 : 0];
                }

                ++FacesTraversed;
                const int32  Size      = GetFaceSize(Level, NextFace);
                const int32* FaceEdges = &Level.FaceEdges[Level.FaceOffsets[NextFace]];
                const int32  InFace    = FindIndex(FaceEdges, Size, NextEdge);
                NextEdge = FaceEdges[InFace ? InFace - 1 : Size - 1];
                if (NextEdge == StartEdge)
                {
                    return false;
                }
            }
        }
    }

    return FacesTraversed == NumVertexFaces;
}

// The vertex faces' places in their faces and the edge faces' places in theirs, a face that holds a vertex or edge twice listing each place
static void PopulateLocalIndices(FSubdivisionLevel& Level)
{
    Level.VertexFaceLocals.Resize(Level.VertexFaces.Size());
    for (int32 Vertex = 0; Vertex < Level.NumVertices; ++Vertex)
    {
        int32 LastFace = -1;
        for (int32 Slot = Level.VertexFaceOffsets[Vertex]; Slot < Level.VertexFaceOffsets[Vertex + 1]; ++Slot)
        {
            const int32 Face  = Level.VertexFaces[Slot];
            const int32 Start = Face == LastFace ? Level.VertexFaceLocals[Slot - 1] + 1 : 0;
            Level.VertexFaceLocals[Slot] = static_cast<uint16>(FindIndex(&Level.FaceVertices[Level.FaceOffsets[Face]], GetFaceSize(Level, Face), Vertex, Start));
            LastFace = Face;
        }
    }

    Level.VertexEdgeLocals.Resize(Level.VertexEdges.Size());
    for (int32 Vertex = 0; Vertex < Level.NumVertices; ++Vertex)
    {
        for (int32 Slot = Level.VertexEdgeOffsets[Vertex]; Slot < Level.VertexEdgeOffsets[Vertex + 1]; ++Slot)
        {
            const int32* Ends = &Level.EdgeVertices[Level.VertexEdges[Slot] * 2];
            if (Ends[0] != Ends[1])
            {
                Level.VertexEdgeLocals[Slot] = Vertex == Ends[1] ? 1 : 0;
            }
            else
            {
                Level.VertexEdgeLocals[Slot] = Slot > Level.VertexEdgeOffsets[Vertex] && Level.VertexEdges[Slot] == Level.VertexEdges[Slot - 1] ? 1 : 0;
            }
        }
    }

    Level.EdgeFaceLocals.Resize(Level.EdgeFaces.Size());
    for (int32 Edge = 0; Edge < Level.NumEdges; ++Edge)
    {
        int32 LastFace = -1;
        for (int32 Slot = Level.EdgeFaceOffsets[Edge]; Slot < Level.EdgeFaceOffsets[Edge + 1]; ++Slot)
        {
            const int32 Face  = Level.EdgeFaces[Slot];
            const int32 Start = Face == LastFace ? Level.EdgeFaceLocals[Slot - 1] + 1 : 0;
            Level.EdgeFaceLocals[Slot] = static_cast<uint16>(FindIndex(&Level.FaceEdges[Level.FaceOffsets[Face]], GetFaceSize(Level, Face), Edge, Start));
            LastFace = Face;
        }
    }
}

static void ComputeMaxValence(FSubdivisionLevel& Level)
{
    Level.MaxValence = 0;
    for (int32 Vertex = 0; Vertex < Level.NumVertices; ++Vertex)
    {
        Level.MaxValence = Math::Max(Level.MaxValence, Math::Max(GetNumVertexFaces(Level, Vertex), GetNumVertexEdges(Level, Vertex)));
    }

    for (int32 Edge = 0; Edge < Level.NumEdges; ++Edge)
    {
        Level.MaxValence = Math::Max(Level.MaxValence, GetNumEdgeFaces(Level, Edge));
    }

    for (int32 Face = 0; Face < Level.NumFaces; ++Face)
    {
        Level.MaxValence = Math::Max(Level.MaxValence, GetFaceSize(Level, Face));
    }
}

// The cage's edges, each pair of vertices a face joins, with what's non-manifold marked: an edge more than two faces share, two faces
// along it the same way round, one face using it twice, or one from a vertex to itself
static void BuildBaseTopology(const FSubdivisionCage& Cage, FSubdivisionLevel& Level)
{
    Level.NumVertices = Cage.NumVertices;
    Level.NumFaces    = Cage.FaceVertexCounts.Size();
    Level.FaceOffsets.Reset(Level.NumFaces + 1, 0);
    for (int32 Face = 0; Face < Level.NumFaces; ++Face)
    {
        Level.FaceOffsets[Face + 1] = Level.FaceOffsets[Face] + Cage.FaceVertexCounts[Face];
    }

    Level.FaceVertices = Cage.FaceVertexIndices;
    Level.FaceEdges.Reset(Level.FaceVertices.Size(), -1);
    Level.ParentFaces.Reset(Level.NumFaces, -1);
    Level.FaceHoles.Reset(Level.NumFaces, 0);

    TMap<uint64, int32> FirstEdges;
    TArray<int32> EdgeFaceCounts;
    TArray<int32> EdgeLastFaces;
    TArray<int32> NonManifoldEdges;
    for (int32 Face = 0; Face < Level.NumFaces; ++Face)
    {
        const int32 Start = Level.FaceOffsets[Face];
        const int32 Size  = GetFaceSize(Level, Face);
        for (int32 Corner = 0; Corner < Size; ++Corner)
        {
            const int32 Vertex0 = Level.FaceVertices[Start + Corner];
            const int32 Vertex1 = Level.FaceVertices[Start + (Corner + 1) % Size];
            int32 Edge = -1;
            const uint64 Key = (static_cast<uint64>(Math::Min(Vertex0, Vertex1)) << 32) | static_cast<uint32>(Math::Max(Vertex0, Vertex1));
            if (Vertex0 == Vertex1)
            {
                NonManifoldEdges.Add(Level.NumEdges);
            }
            else if (const int32* Found = FirstEdges.Find(Key))
            {
                Edge = *Found;
                if (EdgeLastFaces[Edge] == Face)
                {
                    NonManifoldEdges.Add(Edge);
                    NonManifoldEdges.Add(Level.NumEdges);
                    Edge = -1;
                }
                else if (EdgeFaceCounts[Edge] > 1 || Vertex0 == Level.EdgeVertices[Edge * 2])
                {
                    NonManifoldEdges.Add(Edge);
                }
            }

            if (Edge < 0)
            {
                Edge = Level.NumEdges++;
                Level.EdgeVertices.Add(Vertex0);
                Level.EdgeVertices.Add(Vertex1);
                EdgeFaceCounts.Add(0);
                EdgeLastFaces.Add(-1);
                if (Vertex0 != Vertex1 && !FirstEdges.Contains(Key))
                {
                    FirstEdges.Add(Key, Edge);
                }
            }

            ++EdgeFaceCounts[Edge];
            EdgeLastFaces[Edge] = Face;
            Level.FaceEdges[Start + Corner] = Edge;
        }
    }

    Level.EdgeFaceOffsets.Reset(Level.NumEdges + 1, 0);
    Level.VertexFaceOffsets.Reset(Level.NumVertices + 1, 0);
    Level.VertexEdgeOffsets.Reset(Level.NumVertices + 1, 0);
    for (int32 Slot = 0; Slot < Level.FaceVertices.Size(); ++Slot)
    {
        ++Level.EdgeFaceOffsets[Level.FaceEdges[Slot] + 1];
        ++Level.VertexFaceOffsets[Level.FaceVertices[Slot] + 1];
    }

    for (int32 Edge = 0; Edge < Level.NumEdges; ++Edge)
    {
        ++Level.VertexEdgeOffsets[Level.EdgeVertices[Edge * 2] + 1];
        ++Level.VertexEdgeOffsets[Level.EdgeVertices[Edge * 2 + 1] + 1];
    }

    AccumulateOffsets(Level.EdgeFaceOffsets);
    AccumulateOffsets(Level.VertexFaceOffsets);
    AccumulateOffsets(Level.VertexEdgeOffsets);

    Level.EdgeFaces.Resize(Level.EdgeFaceOffsets.Last());
    Level.VertexFaces.Resize(Level.VertexFaceOffsets.Last());
    Level.VertexEdges.Resize(Level.VertexEdgeOffsets.Last());
    TArray<int32> EdgeFill(Level.EdgeFaceOffsets);
    TArray<int32> VertexFaceFill(Level.VertexFaceOffsets);
    TArray<int32> VertexEdgeFill(Level.VertexEdgeOffsets);
    for (int32 Face = 0; Face < Level.NumFaces; ++Face)
    {
        for (int32 Slot = Level.FaceOffsets[Face]; Slot < Level.FaceOffsets[Face + 1]; ++Slot)
        {
            Level.EdgeFaces[EdgeFill[Level.FaceEdges[Slot]]++]       = Face;
            Level.VertexFaces[VertexFaceFill[Level.FaceVertices[Slot]]++] = Face;
        }
    }

    for (int32 Edge = 0; Edge < Level.NumEdges; ++Edge)
    {
        Level.VertexEdges[VertexEdgeFill[Level.EdgeVertices[Edge * 2]]++]     = Edge;
        Level.VertexEdges[VertexEdgeFill[Level.EdgeVertices[Edge * 2 + 1]]++] = Edge;
    }

    Level.EdgeFlags.Reset(Level.NumEdges, 0);
    Level.EdgeSharpness.Reset(Level.NumEdges, SHARPNESS_SMOOTH);
    Level.VertexFlags.Reset(Level.NumVertices, 0);
    Level.VertexRules.Reset(Level.NumVertices, RULE_SMOOTH);
    Level.VertexSharpness.Reset(Level.NumVertices, SHARPNESS_SMOOTH);
    for (int32 Edge : NonManifoldEdges)
    {
        Level.EdgeFlags[Edge] |= EDGE_NON_MANIFOLD;
        Level.VertexFlags[Level.EdgeVertices[Edge * 2]]     |= VERTEX_NON_MANIFOLD;
        Level.VertexFlags[Level.EdgeVertices[Edge * 2 + 1]] |= VERTEX_NON_MANIFOLD;
    }

    // Edge faces are needed in place to order the vertices, so their local indices come after
    TArray<int32> OrderedFaces;
    TArray<int32> OrderedEdges;
    for (int32 Vertex = 0; Vertex < Level.NumVertices; ++Vertex)
    {
        if (!(Level.VertexFlags[Vertex] & VERTEX_NON_MANIFOLD) && !OrderVertexFacesAndEdges(Level, Vertex, OrderedFaces, OrderedEdges))
        {
            Level.VertexFlags[Vertex] |= VERTEX_NON_MANIFOLD;
        }
    }

    PopulateLocalIndices(Level);
    ComputeMaxValence(Level);
}

// Boundary and non-manifold edges become infinitely sharp, as do corners under EdgeAndCorner and non-manifold vertices that aren't creases,
// and each vertex takes its rule from the sharp edges around it
static void TagBaseLevel(const FSubdivisionOptions& Options, FSubdivisionLevel& Level)
{
    if (Options.Boundary == ESubdivisionBoundary::None && Options.Scheme != ESubdivisionScheme::Bilinear)
    {
        for (int32 Vertex = 0; Vertex < Level.NumVertices; ++Vertex)
        {
            if (GetNumVertexEdges(Level, Vertex) == GetNumVertexFaces(Level, Vertex) && !(Level.VertexFlags[Vertex] & VERTEX_NON_MANIFOLD))
            {
                continue;
            }

            bool bExcludeFaces = false;
            for (int32 Slot = Level.VertexEdgeOffsets[Vertex]; !bExcludeFaces && Slot < Level.VertexEdgeOffsets[Vertex + 1]; ++Slot)
            {
                const int32 Edge = Level.VertexEdges[Slot];
                bExcludeFaces = GetNumEdgeFaces(Level, Edge) == 1 && !IsInfinite(Level.EdgeSharpness[Edge]);
            }

            for (int32 Slot = Level.VertexFaceOffsets[Vertex]; bExcludeFaces && Slot < Level.VertexFaceOffsets[Vertex + 1]; ++Slot)
            {
                Level.FaceHoles[Level.VertexFaces[Slot]] = 1;
            }
        }
    }

    for (int32 Edge = 0; Edge < Level.NumEdges; ++Edge)
    {
        uint8& Flags = Level.EdgeFlags[Edge];
        if (GetNumEdgeFaces(Level, Edge) < 2)
        {
            Flags |= EDGE_BOUNDARY;
        }

        if (Flags & (EDGE_BOUNDARY | EDGE_NON_MANIFOLD))
        {
            Level.EdgeSharpness[Edge] = SHARPNESS_INFINITE;
        }

        const float Sharpness = Level.EdgeSharpness[Edge];
        Flags = static_cast<uint8>((Flags & ~(EDGE_INF_SHARP | EDGE_SEMI_SHARP)) | (IsInfinite(Sharpness) ? EDGE_INF_SHARP : 0) | (IsSharp(Sharpness) && !IsInfinite(Sharpness) ? EDGE_SEMI_SHARP : 0));
    }

    for (int32 Vertex = 0; Vertex < Level.NumVertices; ++Vertex)
    {
        int32 BoundaryEdgeCount    = 0;
        int32 InfSharpEdgeCount    = 0;
        int32 SemiSharpEdgeCount   = 0;
        int32 NonManifoldEdgeCount = 0;
        for (int32 Slot = Level.VertexEdgeOffsets[Vertex]; Slot < Level.VertexEdgeOffsets[Vertex + 1]; ++Slot)
        {
            const uint8 EdgeFlags = Level.EdgeFlags[Level.VertexEdges[Slot]];
            BoundaryEdgeCount    += (EdgeFlags & EDGE_BOUNDARY) ? 1 : 0;
            InfSharpEdgeCount    += (EdgeFlags & EDGE_INF_SHARP) ? 1 : 0;
            SemiSharpEdgeCount   += (EdgeFlags & EDGE_SEMI_SHARP) ? 1 : 0;
            NonManifoldEdgeCount += (EdgeFlags & EDGE_NON_MANIFOLD) ? 1 : 0;
        }

        const int32 NumFaces = GetNumVertexFaces(Level, Vertex);
        const int32 NumEdges = GetNumVertexEdges(Level, Vertex);
        float&      Sharpness = Level.VertexSharpness[Vertex];
        uint8&      Flags     = Level.VertexFlags[Vertex];
        if (NumFaces == 1 && NumEdges == 2 && Options.Boundary == ESubdivisionBoundary::EdgeAndCorner)
        {
            Sharpness = SHARPNESS_INFINITE;
        }
        else if ((Flags & VERTEX_NON_MANIFOLD) && !IsInfinite(Sharpness))
        {
            const bool bCrease = NonManifoldEdgeCount == 2 && BoundaryEdgeCount == 0 && NumFaces > NumEdges && IsNonManifoldCrease(Level, Vertex);
            if (!bCrease)
            {
                Sharpness = SHARPNESS_INFINITE;
            }
        }

        Flags = static_cast<uint8>(Flags & VERTEX_NON_MANIFOLD);
        Flags |= IsInfinite(Sharpness) ? VERTEX_INF_SHARP : 0;
        Flags |= IsSemiSharp(Sharpness) ? VERTEX_SEMI_SHARP : 0;
        Flags |= SemiSharpEdgeCount > 0 ? VERTEX_SEMI_SHARP_EDGES : 0;
        Flags |= BoundaryEdgeCount > 0 ? VERTEX_BOUNDARY : 0;
        Level.VertexRules[Vertex] = GetVertexRule(Sharpness, InfSharpEdgeCount + SemiSharpEdgeCount);
    }
}

// Whether the level after one fits what its counts are kept in, with the reason where it doesn't
static bool CanSubdivide(const FSubdivisionLevel& Parent, bool bQuads, FString& OutError)
{
    if (!FSubdivisionRefiner::FitsNextLevel(Parent.NumVertices, Parent.NumEdges, Parent.NumFaces, Parent.FaceVertices.Size(), bQuads))
    {
        OutError = FString::Printf(TEXT("The level after one of %d faces has more vertices and face corners than the %lld a level holds"), Parent.NumFaces, MAX_LEVEL_ELEMENTS);
        return false;
    }

    // The vertex an edge splits at has two of the children of each face along it around it, or three of a triangle's
    for (int32 Edge = 0; Edge < Parent.NumEdges; ++Edge)
    {
        const int32 NumFaces = GetNumEdgeFaces(Parent, Edge);
        if (NumFaces > VALENCE_LIMIT / (bQuads ? 2 : 3))
        {
            OutError = FString::Printf(TEXT("An edge has %d faces along it, more than the %d the vertex splitting it can have"), NumFaces, VALENCE_LIMIT / (bQuads ? 2 : 3));
            return false;
        }
    }

    return true;
}

// The next level's topology: quads from each face's corners for Catmull-Clark and bilinear, four triangles from each triangle for Loop,
// with each new vertex's faces and edges in the same order around it as its parent's, which the face-varying rules rely on
static void SubdivideTopology(const FSubdivisionLevel& Parent, bool bQuads, FSubdivisionLevel& Child)
{
    const int32 NumFaceVertices = Parent.FaceVertices.Size();
    const int32 ChildFaceSize   = bQuads ? 4 : 3;
    Child.FirstVertexFromFaces = Parent.NumVertices;
    Child.FirstVertexFromEdges = Parent.NumVertices + (bQuads ? Parent.NumFaces : 0);
    Child.NumVertices          = Child.FirstVertexFromEdges + Parent.NumEdges;
    Child.FirstEdgeFromEdges   = bQuads ? NumFaceVertices : Parent.NumFaces * 3;
    Child.NumEdges             = Child.FirstEdgeFromEdges + Parent.NumEdges * 2;
    Child.NumFaces             = bQuads ? NumFaceVertices : Parent.NumFaces * 4;

    const auto ChildFace = [&](int32 Face, int32 Index) { return bQuads ? Parent.FaceOffsets[Face] + Index : Face * 4 + Index; };
    const auto ChildEdgeOfFace = [&](int32 Face, int32 Index) { return bQuads ? Parent.FaceOffsets[Face] + Index : Face * 3 + Index; };
    const auto ChildEdgeOfEdge = [&](int32 Edge, int32 End) { return Child.FirstEdgeFromEdges + Edge * 2 + End; };
    const auto VertexOfEdge = [&](int32 Edge) { return Child.FirstVertexFromEdges + Edge; };
    const auto VertexOfFace = [&](int32 Face) { return Child.FirstVertexFromFaces + Face; };

    Child.FaceOffsets.Resize(Child.NumFaces + 1);
    for (int32 Face = 0; Face <= Child.NumFaces; ++Face)
    {
        Child.FaceOffsets[Face] = Face * ChildFaceSize;
    }

    Child.FaceVertices.Resize(Child.NumFaces * ChildFaceSize);
    Child.FaceEdges.Resize(Child.NumFaces * ChildFaceSize);
    Child.ParentFaces.Resize(Child.NumFaces);
    Child.FaceHoles.Resize(Child.NumFaces);
    Child.EdgeVertices.Resize(Child.NumEdges * 2);
    for (int32 Face = 0; Face < Parent.NumFaces; ++Face)
    {
        const int32  Size     = GetFaceSize(Parent, Face);
        const int32* Vertices = &Parent.FaceVertices[Parent.FaceOffsets[Face]];
        const int32* Edges    = &Parent.FaceEdges[Parent.FaceOffsets[Face]];
        if (bQuads)
        {
            for (int32 Corner = 0; Corner < Size; ++Corner)
            {
                const int32  Previous         = Corner ? Corner - 1 : Size - 1;
                const int32* PreviousEnds     = &Parent.EdgeVertices[Edges[Previous] * 2];
                const int32* NextEnds         = &Parent.EdgeVertices[Edges[Corner] * 2];
                const int32  CornerInPrevious = PreviousEnds[0] != PreviousEnds[1] ? (PreviousEnds[0] != Vertices[Corner] ? 1 : 0) : 1;
                const int32  CornerInNext     = NextEnds[0] != NextEnds[1] ? (NextEnds[0] != Vertices[Corner] ? 1 : 0) : 0;
                const int32  QuadVertices[4]  = { Vertices[Corner], VertexOfEdge(Edges[Corner]), VertexOfFace(Face), VertexOfEdge(Edges[Previous]) };
                const int32  QuadEdges[4]     = { ChildEdgeOfEdge(Edges[Corner], CornerInNext), ChildEdgeOfFace(Face, Corner), ChildEdgeOfFace(Face, Previous), ChildEdgeOfEdge(Edges[Previous], CornerInPrevious) };

                // A quad's children keep its corner where it was, so they turn with it
                const int32 Quad     = ChildFace(Face, Corner);
                const int32 Rotation = Size == 4 ? Corner : 0;
                for (int32 Index = 0; Index < 4; ++Index)
                {
                    Child.FaceVertices[Quad * 4 + (Index + Rotation) % 4] = QuadVertices[Index];
                    Child.FaceEdges[Quad * 4 + (Index + Rotation) % 4]    = QuadEdges[Index];
                }

                Child.ParentFaces[Quad] = Face;
                Child.FaceHoles[Quad]   = Parent.FaceHoles[Face];

                const int32 Edge = ChildEdgeOfFace(Face, Corner);
                Child.EdgeVertices[Edge * 2]     = VertexOfFace(Face);
                Child.EdgeVertices[Edge * 2 + 1] = VertexOfEdge(Edges[Corner]);
            }
        }
        else
        {
            int32 EdgeVertices[3];
            int32 EdgeChildren[3][2];
            for (int32 Index = 0; Index < 3; ++Index)
            {
                const int32* Ends      = &Parent.EdgeVertices[Edges[Index] * 2];
                const bool   bReversed = Ends[0] != Ends[1] && Vertices[Index] != Ends[0];
                EdgeVertices[Index]    = VertexOfEdge(Edges[Index]);
                EdgeChildren[Index][0] = ChildEdgeOfEdge(Edges[Index], bReversed ? 1 : 0);
                EdgeChildren[Index][1] = ChildEdgeOfEdge(Edges[Index], bReversed ? 0 : 1);
            }

            const int32 InnerEdges[3] = { ChildEdgeOfFace(Face, 0), ChildEdgeOfFace(Face, 1), ChildEdgeOfFace(Face, 2) };
            const int32 Triangles[4][3] =
            {
                { Vertices[0], EdgeVertices[0], EdgeVertices[2] },
                { EdgeVertices[0], Vertices[1], EdgeVertices[1] },
                { EdgeVertices[2], EdgeVertices[1], Vertices[2] },
                { EdgeVertices[1], EdgeVertices[2], EdgeVertices[0] },
            };

            const int32 TriangleEdges[4][3] =
            {
                { EdgeChildren[0][0], InnerEdges[0], EdgeChildren[2][1] },
                { EdgeChildren[0][1], EdgeChildren[1][0], InnerEdges[1] },
                { InnerEdges[2], EdgeChildren[1][1], EdgeChildren[2][0] },
                { InnerEdges[2], InnerEdges[0], InnerEdges[1] },
            };

            for (int32 Index = 0; Index < 4; ++Index)
            {
                const int32 Triangle = ChildFace(Face, Index);
                for (int32 Corner = 0; Corner < 3; ++Corner)
                {
                    Child.FaceVertices[Triangle * 3 + Corner] = Triangles[Index][Corner];
                    Child.FaceEdges[Triangle * 3 + Corner]    = TriangleEdges[Index][Corner];
                }

                Child.ParentFaces[Triangle] = Face;
                Child.FaceHoles[Triangle]   = Parent.FaceHoles[Face];
            }

            const int32 InnerEnds[3][2] = { { EdgeVertices[0], EdgeVertices[2] }, { EdgeVertices[1], EdgeVertices[0] }, { EdgeVertices[2], EdgeVertices[1] } };
            for (int32 Index = 0; Index < 3; ++Index)
            {
                Child.EdgeVertices[InnerEdges[Index] * 2]     = InnerEnds[Index][0];
                Child.EdgeVertices[InnerEdges[Index] * 2 + 1] = InnerEnds[Index][1];
            }
        }
    }

    for (int32 Edge = 0; Edge < Parent.NumEdges; ++Edge)
    {
        for (int32 End = 0; End < 2; ++End)
        {
            const int32 ChildEdge = ChildEdgeOfEdge(Edge, End);
            Child.EdgeVertices[ChildEdge * 2]     = VertexOfEdge(Edge);
            Child.EdgeVertices[ChildEdge * 2 + 1] = Parent.EdgeVertices[Edge * 2 + End];
        }
    }

    // Edge faces: two for an edge inside a face, and one per parent face for each half of a parent edge
    Child.EdgeFaceOffsets.Reset(Child.NumEdges + 1, 0);
    for (int32 Edge = 0; Edge < Child.FirstEdgeFromEdges; ++Edge)
    {
        Child.EdgeFaceOffsets[Edge + 1] = 2;
    }

    for (int32 Edge = 0; Edge < Parent.NumEdges; ++Edge)
    {
        Child.EdgeFaceOffsets[ChildEdgeOfEdge(Edge, 0) + 1] = GetNumEdgeFaces(Parent, Edge);
        Child.EdgeFaceOffsets[ChildEdgeOfEdge(Edge, 1) + 1] = GetNumEdgeFaces(Parent, Edge);
    }

    AccumulateOffsets(Child.EdgeFaceOffsets);
    Child.EdgeFaces.Resize(Child.EdgeFaceOffsets.Last());
    Child.EdgeFaceLocals.Resize(Child.EdgeFaceOffsets.Last());
    for (int32 Face = 0; Face < Parent.NumFaces; ++Face)
    {
        const int32 Size = GetFaceSize(Parent, Face);
        for (int32 Index = 0; Index < (bQuads ? Size : 3); ++Index)
        {
            const int32 Slot = Child.EdgeFaceOffsets[ChildEdgeOfFace(Face, Index)];
            if (bQuads)
            {
                const int32 Next = Index + 1 < Size ? Index + 1 : 0;
                Child.EdgeFaces[Slot]          = ChildFace(Face, Index);
                Child.EdgeFaceLocals[Slot]     = static_cast<uint16>(Size == 4 ? Next : 1);
                Child.EdgeFaces[Slot + 1]      = ChildFace(Face, Next);
                Child.EdgeFaceLocals[Slot + 1] = static_cast<uint16>(Size == 4 ? (Next + 2) & 3 : 2);
            }
            else
            {
                Child.EdgeFaces[Slot]          = ChildFace(Face, Index);
                Child.EdgeFaceLocals[Slot]     = static_cast<uint16>((Index + 1) % 3);
                Child.EdgeFaces[Slot + 1]      = ChildFace(Face, 3);
                Child.EdgeFaceLocals[Slot + 1] = static_cast<uint16>((Index + 1) % 3);
            }
        }
    }

    for (int32 Edge = 0; Edge < Parent.NumEdges; ++Edge)
    {
        const int32* Ends        = &Parent.EdgeVertices[Edge * 2];
        const bool   bDegenerate = Ends[0] == Ends[1];
        for (int32 End = 0; End < 2; ++End)
        {
            int32 Slot = Child.EdgeFaceOffsets[ChildEdgeOfEdge(Edge, End)];
            for (int32 ParentSlot = Parent.EdgeFaceOffsets[Edge]; ParentSlot < Parent.EdgeFaceOffsets[Edge + 1]; ++ParentSlot, ++Slot)
            {
                const int32 Face        = Parent.EdgeFaces[ParentSlot];
                const int32 EdgeInFace  = Parent.EdgeFaceLocals[ParentSlot];
                const int32 Size        = GetFaceSize(Parent, Face);
                const int32 ChildOfEdge = bDegenerate ? End : (Parent.FaceVertices[Parent.FaceOffsets[Face] + EdgeInFace] != Ends[End] ? 1 : 0);
                int32 ChildInFace = EdgeInFace + ChildOfEdge;
                if (ChildInFace == Size)
                {
                    ChildInFace = 0;
                }

                Child.EdgeFaces[Slot]      = ChildFace(Face, ChildInFace);
                Child.EdgeFaceLocals[Slot] = static_cast<uint16>(!bQuads || Size == 4 ? EdgeInFace : (ChildOfEdge ? 3 : 0));
            }
        }
    }

    // Vertex faces, in the same turning order as each parent vertex's, edge's or face's around the new vertex
    Child.VertexFaceOffsets.Reset(Child.NumVertices + 1, 0);
    Child.VertexEdgeOffsets.Reset(Child.NumVertices + 1, 0);
    for (int32 Vertex = 0; Vertex < Parent.NumVertices; ++Vertex)
    {
        Child.VertexFaceOffsets[Vertex + 1] = GetNumVertexFaces(Parent, Vertex);
        Child.VertexEdgeOffsets[Vertex + 1] = GetNumVertexEdges(Parent, Vertex);
    }

    for (int32 Face = 0; bQuads && Face < Parent.NumFaces; ++Face)
    {
        Child.VertexFaceOffsets[VertexOfFace(Face) + 1] = GetFaceSize(Parent, Face);
        Child.VertexEdgeOffsets[VertexOfFace(Face) + 1] = GetFaceSize(Parent, Face);
    }

    for (int32 Edge = 0; Edge < Parent.NumEdges; ++Edge)
    {
        const int32 NumFaces = GetNumEdgeFaces(Parent, Edge);
        Child.VertexFaceOffsets[VertexOfEdge(Edge) + 1] = (bQuads ? 2 : 3) * NumFaces;
        Child.VertexEdgeOffsets[VertexOfEdge(Edge) + 1] = (bQuads ? 1 : 2) * NumFaces + 2;
    }

    AccumulateOffsets(Child.VertexFaceOffsets);
    AccumulateOffsets(Child.VertexEdgeOffsets);
    Child.VertexFaces.Resize(Child.VertexFaceOffsets.Last());
    Child.VertexFaceLocals.Resize(Child.VertexFaceOffsets.Last());
    Child.VertexEdges.Resize(Child.VertexEdgeOffsets.Last());
    Child.VertexEdgeLocals.Resize(Child.VertexEdgeOffsets.Last());
    for (int32 Vertex = 0; Vertex < Parent.NumVertices; ++Vertex)
    {
        int32 Slot = Child.VertexFaceOffsets[Vertex];
        for (int32 ParentSlot = Parent.VertexFaceOffsets[Vertex]; ParentSlot < Parent.VertexFaceOffsets[Vertex + 1]; ++ParentSlot, ++Slot)
        {
            const int32 Face   = Parent.VertexFaces[ParentSlot];
            const int32 InFace = Parent.VertexFaceLocals[ParentSlot];
            Child.VertexFaces[Slot]      = ChildFace(Face, InFace);
            Child.VertexFaceLocals[Slot] = static_cast<uint16>(!bQuads || GetFaceSize(Parent, Face) == 4 ? InFace : 0);
        }

        Slot = Child.VertexEdgeOffsets[Vertex];
        for (int32 ParentSlot = Parent.VertexEdgeOffsets[Vertex]; ParentSlot < Parent.VertexEdgeOffsets[Vertex + 1]; ++ParentSlot, ++Slot)
        {
            Child.VertexEdges[Slot]      = ChildEdgeOfEdge(Parent.VertexEdges[ParentSlot], Parent.VertexEdgeLocals[ParentSlot]);
            Child.VertexEdgeLocals[Slot] = 1;
        }
    }

    for (int32 Face = 0; bQuads && Face < Parent.NumFaces; ++Face)
    {
        const int32 Size       = GetFaceSize(Parent, Face);
        const int32 FaceSlot   = Child.VertexFaceOffsets[VertexOfFace(Face)];
        const int32 EdgeSlot   = Child.VertexEdgeOffsets[VertexOfFace(Face)];
        for (int32 Index = 0; Index < Size; ++Index)
        {
            Child.VertexFaces[FaceSlot + Index]      = ChildFace(Face, Index);
            Child.VertexFaceLocals[FaceSlot + Index] = static_cast<uint16>(Size == 4 ? (Index + 2) & 3 : 2);
            Child.VertexEdges[EdgeSlot + Index]      = ChildEdgeOfFace(Face, Index ? Index - 1 : Size - 1);
            Child.VertexEdgeLocals[EdgeSlot + Index] = 0;
        }
    }

    for (int32 Edge = 0; Edge < Parent.NumEdges; ++Edge)
    {
        const int32* Ends        = &Parent.EdgeVertices[Edge * 2];
        const bool   bDegenerate = Ends[0] == Ends[1];
        const int32  Vertex      = VertexOfEdge(Edge);
        int32 FaceSlot = Child.VertexFaceOffsets[Vertex];
        int32 EdgeSlot = Child.VertexEdgeOffsets[Vertex];
        if (bQuads)
        {
            Child.VertexEdges[EdgeSlot]          = ChildEdgeOfEdge(Edge, 0);
            Child.VertexEdgeLocals[EdgeSlot]     = 0;
            Child.VertexEdges[EdgeSlot + 1]      = ChildEdgeOfEdge(Edge, 1);
            Child.VertexEdgeLocals[EdgeSlot + 1] = 0;
        }

        int32 EdgeCount = bQuads ? 2 : 0;
        for (int32 ParentSlot = Parent.EdgeFaceOffsets[Edge]; ParentSlot < Parent.EdgeFaceOffsets[Edge + 1]; ++ParentSlot)
        {
            const int32 Face       = Parent.EdgeFaces[ParentSlot];
            const int32 EdgeInFace = Parent.EdgeFaceLocals[ParentSlot];
            const int32 Size       = GetFaceSize(Parent, Face);
            const bool  bFirst     = ParentSlot == Parent.EdgeFaceOffsets[Edge];
            const bool  bAlong     = !bDegenerate && Parent.FaceVertices[Parent.FaceOffsets[Face] + EdgeInFace] == Ends[0];
            if (bQuads)
            {
                const int32 Next = EdgeInFace + 1 == Size ? 0 : EdgeInFace + 1;
                Child.VertexFaces[FaceSlot]          = ChildFace(Face, Next);
                Child.VertexFaceLocals[FaceSlot++]   = static_cast<uint16>(Size == 4 ? EdgeInFace : 3);
                Child.VertexFaces[FaceSlot]          = ChildFace(Face, EdgeInFace);
                Child.VertexFaceLocals[FaceSlot++]   = static_cast<uint16>(Size == 4 ? Next : 1);
                Child.VertexEdges[EdgeSlot + EdgeCount]      = ChildEdgeOfFace(Face, EdgeInFace);
                Child.VertexEdgeLocals[EdgeSlot + EdgeCount] = 1;
                ++EdgeCount;
                if (bFirst)
                {
                    // The halves go either side of the first face's inner edge, the half leaving the vertex in the face after it first
                    if (bAlong)
                    {
                        Swap(Child.VertexEdges[EdgeSlot], Child.VertexEdges[EdgeSlot + 1]);
                    }

                    Swap(Child.VertexEdges[EdgeSlot + 1], Child.VertexEdges[EdgeSlot + 2]);
                    Swap(Child.VertexEdgeLocals[EdgeSlot + 1], Child.VertexEdgeLocals[EdgeSlot + 2]);
                }
            }
            else
            {
                Child.VertexFaces[FaceSlot]        = ChildFace(Face, (EdgeInFace + 1) % 3);
                Child.VertexFaceLocals[FaceSlot++] = static_cast<uint16>(EdgeInFace);
                Child.VertexFaces[FaceSlot]        = ChildFace(Face, 3);
                Child.VertexFaceLocals[FaceSlot++] = static_cast<uint16>((EdgeInFace + 2) % 3);
                Child.VertexFaces[FaceSlot]        = ChildFace(Face, EdgeInFace);
                Child.VertexFaceLocals[FaceSlot++] = static_cast<uint16>((EdgeInFace + 1) % 3);

                const bool bReversed = !bDegenerate && !bAlong;
                if (bFirst)
                {
                    Child.VertexEdges[EdgeSlot + EdgeCount]        = ChildEdgeOfEdge(Edge, bReversed ? 0 : 1);
                    Child.VertexEdgeLocals[EdgeSlot + EdgeCount++] = 0;
                }

                Child.VertexEdges[EdgeSlot + EdgeCount]        = ChildEdgeOfFace(Face, (EdgeInFace + 1) % 3);
                Child.VertexEdgeLocals[EdgeSlot + EdgeCount++] = 1;
                Child.VertexEdges[EdgeSlot + EdgeCount]        = ChildEdgeOfFace(Face, EdgeInFace);
                Child.VertexEdgeLocals[EdgeSlot + EdgeCount++] = 0;
                if (bFirst)
                {
                    Child.VertexEdges[EdgeSlot + EdgeCount]        = ChildEdgeOfEdge(Edge, bReversed ? 1 : 0);
                    Child.VertexEdgeLocals[EdgeSlot + EdgeCount++] = 0;
                }
            }
        }
    }

    ComputeMaxValence(Child);
}

// The next level's sharpness, decaying by one a level (or by Chaikin's rule), and each new vertex's rule from the edges still sharp around it
static void SubdivideSharpness(const FSubdivisionOptions& Options, const FSubdivisionLevel& Parent, FSubdivisionLevel& Child)
{
    Child.EdgeFlags.Reset(Child.NumEdges, 0);
    Child.EdgeSharpness.Reset(Child.NumEdges, SHARPNESS_SMOOTH);
    TArray<float> Sharpnesses;
    Sharpnesses.Resize(Math::Max(Parent.MaxValence, 1));
    for (int32 Edge = 0; Edge < Parent.NumEdges; ++Edge)
    {
        for (int32 End = 0; End < 2; ++End)
        {
            const int32 ChildEdge = Child.FirstEdgeFromEdges + Edge * 2 + End;
            uint8& Flags = Child.EdgeFlags[ChildEdge];
            Flags = Parent.EdgeFlags[Edge];
            if (Flags & EDGE_INF_SHARP)
            {
                Child.EdgeSharpness[ChildEdge] = SHARPNESS_INFINITE;
            }
            else if (Flags & EDGE_SEMI_SHARP)
            {
                const int32 Vertex   = Parent.EdgeVertices[Edge * 2 + End];
                const int32 NumEdges = GetNumVertexEdges(Parent, Vertex);
                for (int32 Index = 0; Index < NumEdges; ++Index)
                {
                    Sharpnesses[Index] = Parent.EdgeSharpness[Parent.VertexEdges[Parent.VertexEdgeOffsets[Vertex] + Index]];
                }

                const float Sharpness = SubdivideEdgeSharpnessAtVertex(Options.CreaseMethod, Parent.EdgeSharpness[Edge], NumEdges, Sharpnesses.Data());
                Child.EdgeSharpness[ChildEdge] = Sharpness;
                if (!IsSharp(Sharpness))
                {
                    Flags &= ~EDGE_SEMI_SHARP;
                }
            }
        }
    }

    Child.VertexFlags.Reset(Child.NumVertices, 0);
    Child.VertexRules.Reset(Child.NumVertices, RULE_SMOOTH);
    Child.VertexSharpness.Reset(Child.NumVertices, SHARPNESS_SMOOTH);
    for (int32 Vertex = 0; Vertex < Parent.NumVertices; ++Vertex)
    {
        uint8& Flags = Child.VertexFlags[Vertex];
        Flags = Parent.VertexFlags[Vertex];
        Child.VertexRules[Vertex] = Parent.VertexRules[Vertex];
        if (Flags & VERTEX_INF_SHARP)
        {
            Child.VertexSharpness[Vertex] = SHARPNESS_INFINITE;
        }
        else if (Flags & VERTEX_SEMI_SHARP)
        {
            Child.VertexSharpness[Vertex] = DecrementSharpness(Parent.VertexSharpness[Vertex]);
            if (!IsSharp(Child.VertexSharpness[Vertex]))
            {
                Flags &= ~VERTEX_SEMI_SHARP;
            }
        }
    }

    for (int32 Edge = 0; Edge < Parent.NumEdges; ++Edge)
    {
        const int32 Vertex     = Child.FirstVertexFromEdges + Edge;
        const uint8 EdgeFlags  = Parent.EdgeFlags[Edge];
        uint8       Flags      = 0;
        Flags |= (EdgeFlags & EDGE_NON_MANIFOLD) ? VERTEX_NON_MANIFOLD : 0;
        Flags |= (EdgeFlags & EDGE_BOUNDARY) ? VERTEX_BOUNDARY : 0;
        Flags |= (EdgeFlags & EDGE_SEMI_SHARP) ? VERTEX_SEMI_SHARP_EDGES : 0;
        Child.VertexFlags[Vertex] = Flags;
        Child.VertexRules[Vertex] = (EdgeFlags & (EDGE_SEMI_SHARP | EDGE_INF_SHARP)) ? RULE_CREASE : RULE_SMOOTH;
        if (Flags & VERTEX_SEMI_SHARP_EDGES)
        {
            const int32 SharpEdgeCount = ((Child.EdgeFlags[Child.FirstEdgeFromEdges + Edge * 2] & EDGE_SEMI_SHARP) ? 1 : 0) + ((Child.EdgeFlags[Child.FirstEdgeFromEdges + Edge * 2 + 1] & EDGE_SEMI_SHARP) ? 1 : 0);
            Child.VertexFlags[Vertex] = static_cast<uint8>(SharpEdgeCount > 0 ? Flags : Flags & ~VERTEX_SEMI_SHARP_EDGES);
            Child.VertexRules[Vertex] = GetVertexRule(SHARPNESS_SMOOTH, SharpEdgeCount);
        }
    }

    for (int32 Vertex = 0; Vertex < Parent.NumVertices; ++Vertex)
    {
        const uint8 ParentFlags = Parent.VertexFlags[Vertex];
        uint8&      Flags       = Child.VertexFlags[Vertex];
        const bool  bDecayed    = (ParentFlags & VERTEX_SEMI_SHARP) && !(Flags & VERTEX_SEMI_SHARP);
        if (!(ParentFlags & VERTEX_SEMI_SHARP_EDGES) && !bDecayed)
        {
            continue;
        }

        int32 InfSharpEdgeCount  = 0;
        int32 SemiSharpEdgeCount = 0;
        for (int32 Slot = Child.VertexEdgeOffsets[Vertex]; Slot < Child.VertexEdgeOffsets[Vertex + 1]; ++Slot)
        {
            const uint8 EdgeFlags = Child.EdgeFlags[Child.VertexEdges[Slot]];
            InfSharpEdgeCount  += (EdgeFlags & EDGE_INF_SHARP) ? 1 : 0;
            SemiSharpEdgeCount += (EdgeFlags & EDGE_SEMI_SHARP) ? 1 : 0;
        }

        Flags = static_cast<uint8>(SemiSharpEdgeCount > 0 ? Flags | VERTEX_SEMI_SHARP_EDGES : Flags & ~VERTEX_SEMI_SHARP_EDGES);
        if (!(Flags & (VERTEX_SEMI_SHARP | VERTEX_INF_SHARP)))
        {
            Child.VertexRules[Vertex] = GetVertexRule(SHARPNESS_SMOOTH, InfSharpEdgeCount + SemiSharpEdgeCount);
        }
    }
}

// Each vertex's run of faces holding one value, from the face it starts at, and the discontinuous and sharp edges inside it
static void GatherValueSpans(const FSubdivisionLevel& Level, const FSubdivisionFaceVarying& Channel, int32 Vertex, FSubdivisionValueSpan* Spans)
{
    const int32   NumFaces   = GetNumVertexFaces(Level, Vertex);
    const int32   NumEdges   = GetNumVertexEdges(Level, Vertex);
    const int32*  Edges      = &Level.VertexEdges[Level.VertexEdgeOffsets[Vertex]];
    const uint16* Siblings   = &Channel.VertexFaceSiblings[Level.VertexFaceOffsets[Vertex]];
    const bool    bBoundary  = NumEdges > NumFaces;
    const int32   NumValues  = Channel.SiblingCounts[Vertex];
    const auto CountEdge = [&](FSubdivisionValueSpan& Span, int32 Edge)
    {
        if (Channel.EdgeFlags[Edge] & FACE_VARYING_EDGE_MISMATCH)
        {
            ++Span.DisctsEdgeCount;
        }
        else if (Level.EdgeFlags[Edge] & EDGE_INF_SHARP)
        {
            ++Span.InfSharpEdgeCount;
        }
        else if (Level.EdgeFlags[Edge] & EDGE_SEMI_SHARP)
        {
            ++Span.SemiSharpEdgeCount;
        }
    };

    if (Level.VertexFlags[Vertex] & VERTEX_NON_MANIFOLD)
    {
        for (int32 Index = 0; Index < NumValues; ++Index)
        {
            Spans[Index].Size            = 0;
            Spans[Index].DisctsEdgeCount = 1;
        }
    }
    else if (NumValues == 1 && !bBoundary)
    {
        Spans[0].Size  = 0;
        Spans[0].Start = 0;
        for (int32 Index = 0; Index < NumEdges; ++Index)
        {
            if (Channel.EdgeFlags[Edges[Index]] & FACE_VARYING_EDGE_MISMATCH)
            {
                if (Spans[0].Size > 0)
                {
                    Spans[0].DisctsEdgeCount = 1;
                    break;
                }

                Spans[0].Size  = static_cast<uint16>(NumFaces);
                Spans[0].Start = static_cast<uint16>(Index);
            }
            else if (Level.EdgeFlags[Edges[Index]] & EDGE_INF_SHARP)
            {
                ++Spans[0].InfSharpEdgeCount;
            }
            else if (Level.EdgeFlags[Edges[Index]] & EDGE_SEMI_SHARP)
            {
                ++Spans[0].SemiSharpEdgeCount;
            }
        }

        Spans[0].Size = static_cast<uint16>(NumFaces);
    }
    else
    {
        Spans[0].Size  = 1;
        Spans[0].Start = 0;
        if (!bBoundary && Siblings[NumFaces - 1] == 0)
        {
            CountEdge(Spans[0], Edges[0]);
        }

        for (int32 Index = 1; Index < NumFaces; ++Index)
        {
            FSubdivisionValueSpan& Span = Spans[Siblings[Index]];
            if (Siblings[Index] == Siblings[Index - 1])
            {
                CountEdge(Span, Edges[Index]);
            }
            else
            {
                if (Span.Size > 0)
                {
                    ++Span.DisctsEdgeCount;
                }

                Span.Start = static_cast<uint16>(Index);
            }

            ++Span.Size;
        }

        if (Siblings[NumFaces - 1] == 0 && !bBoundary)
        {
            --Spans[0].DisctsEdgeCount;
        }
    }
}

// The cage's face-varying topology: where values split across an edge, each vertex's distinct values, and whether each is a corner,
// a crease along its seam, or a semi-sharp corner decaying into a crease, by the linear interpolation option
static void CompleteFaceVarying(const FSubdivisionOptions& Options, const FSubdivisionLevel& Level, FSubdivisionFaceVarying& Channel)
{
    const ESubdivisionFaceVaryingLinear Linear = Options.FaceVaryingLinear;
    Channel.bLinear             = Linear == ESubdivisionFaceVaryingLinear::All;
    Channel.bLinearBoundaries   = Linear == ESubdivisionFaceVaryingLinear::All || Linear == ESubdivisionFaceVaryingLinear::Boundaries;
    Channel.bDependentSharpness = Linear == ESubdivisionFaceVaryingLinear::CornersPlus1 || Linear == ESubdivisionFaceVaryingLinear::CornersPlus2;

    const bool bCornersSharp          = Linear != ESubdivisionFaceVaryingLinear::None;
    const bool bMakeSmoothCornersSharp = Options.Boundary != ESubdivisionBoundary::EdgeAndCorner && bCornersSharp;
    const bool bSharpenBothIfOneCorner = Linear == ESubdivisionFaceVaryingLinear::CornersPlus2;
    const bool bSharpenDarts           = bSharpenBothIfOneCorner || Channel.bLinearBoundaries;

    Channel.EdgeFlags.Reset(Level.NumEdges, 0);
    Channel.SiblingCounts.Reset(Level.NumVertices, 0);
    Channel.SiblingOffsets.Reset(Level.NumVertices, 0);
    Channel.VertexFaceSiblings.Reset(Level.VertexFaces.Size(), 0);

    TArray<uint8> Mismatched;
    Mismatched.Reset(Level.NumVertices, 0);
    TArray<int32>  FaceValues;
    TArray<int32>  UniqueValues;
    TArray<uint16> Siblings;
    int32 TotalValues = 0;
    for (int32 Vertex = 0; Vertex < Level.NumVertices; ++Vertex)
    {
        const int32  NumFaces = GetNumVertexFaces(Level, Vertex);
        const int32  FaceSlot = Level.VertexFaceOffsets[Vertex];
        const int32* Edges    = Level.VertexEdges.Data() + Level.VertexEdgeOffsets[Vertex];
        FaceValues.Resize(NumFaces);
        for (int32 Index = 0; Index < NumFaces; ++Index)
        {
            FaceValues[Index] = Channel.FaceValues[Level.FaceOffsets[Level.VertexFaces[FaceSlot + Index]] + Level.VertexFaceLocals[FaceSlot + Index]];
        }

        const bool bManifold = !(Level.VertexFlags[Vertex] & VERTEX_NON_MANIFOLD);
        const bool bBoundary = (Level.VertexFlags[Vertex] & VERTEX_BOUNDARY) != 0;
        const auto MarkEdge = [&](int32 Edge)
        {
            Mismatched[Level.EdgeVertices[Edge * 2]]     = 1;
            Mismatched[Level.EdgeVertices[Edge * 2 + 1]] = 1;
            Channel.EdgeFlags[Edge] = static_cast<uint8>(FACE_VARYING_EDGE_MISMATCH | (Channel.bLinearBoundaries ? FACE_VARYING_EDGE_LINEAR : 0));
        };

        if (bManifold)
        {
            for (int32 Index = bBoundary ? 1 : 0; Index < NumFaces; ++Index)
            {
                if (FaceValues[Index] != FaceValues[Index ? Index - 1 : NumFaces - 1])
                {
                    MarkEdge(Edges[Index]);
                }
            }
        }
        else if (NumFaces > 0)
        {
            for (int32 Slot = Level.VertexEdgeOffsets[Vertex]; Slot < Level.VertexEdgeOffsets[Vertex + 1]; ++Slot)
            {
                const int32 Edge = Level.VertexEdges[Slot];
                if (GetNumEdgeFaces(Level, Edge) < 2)
                {
                    continue;
                }

                // The value at this vertex in each face along the edge, compared with the first face's
                const int32* Ends          = &Level.EdgeVertices[Edge * 2];
                const int32  VertexInEdge  = Level.VertexEdgeLocals[Slot];
                bool  bDiscontinuous = false;
                int32 FirstValue     = 0;
                for (int32 EdgeSlot = Level.EdgeFaceOffsets[Edge]; !bDiscontinuous && EdgeSlot < Level.EdgeFaceOffsets[Edge + 1]; ++EdgeSlot)
                {
                    const int32 Face          = Level.EdgeFaces[EdgeSlot];
                    const int32 Size          = GetFaceSize(Level, Face);
                    const int32 EdgeInFace    = Level.EdgeFaceLocals[EdgeSlot];
                    const int32 EdgeReversed  = Ends[0] != Level.FaceVertices[Level.FaceOffsets[Face] + EdgeInFace] ? 1 : 0;
                    int32       VertexInFace  = EdgeInFace + (VertexInEdge != EdgeReversed ? 1 : 0);
                    if (VertexInFace == Size)
                    {
                        VertexInFace = 0;
                    }

                    const int32 Value = Channel.FaceValues[Level.FaceOffsets[Face] + VertexInFace];
                    if (EdgeSlot == Level.EdgeFaceOffsets[Edge])
                    {
                        FirstValue = Value;
                    }
                    else
                    {
                        bDiscontinuous = Value != FirstValue;
                    }
                }

                if (bDiscontinuous)
                {
                    MarkEdge(Edge);
                }
            }
        }

        if (bBoundary && !Mismatched[Vertex])
        {
            if (Channel.bLinearBoundaries && NumFaces > 0)
            {
                Mismatched[Vertex] = 1;
                if (bManifold)
                {
                    Channel.EdgeFlags[Edges[0]] |= FACE_VARYING_EDGE_LINEAR;
                    Channel.EdgeFlags[Edges[GetNumVertexEdges(Level, Vertex) - 1]] |= FACE_VARYING_EDGE_LINEAR;
                }
                else
                {
                    for (int32 Slot = Level.VertexEdgeOffsets[Vertex]; Slot < Level.VertexEdgeOffsets[Vertex + 1]; ++Slot)
                    {
                        if (Level.EdgeFlags[Level.VertexEdges[Slot]] & EDGE_BOUNDARY)
                        {
                            Channel.EdgeFlags[Level.VertexEdges[Slot]] |= FACE_VARYING_EDGE_LINEAR;
                        }
                    }
                }
            }
            else if (NumFaces == 1 && bMakeSmoothCornersSharp)
            {
                Mismatched[Vertex] = 1;
            }
        }

        // Distinct values in order of their first face; a value met again after a different one is only found among the first two,
        // so a third run of it counts as a new sibling, as OpenSubdiv counts it
        UniqueValues.Clear();
        Siblings.Resize(NumFaces);
        if (NumFaces > 0)
        {
            UniqueValues.Add(FaceValues[0]);
            Siblings[0] = 0;
        }

        for (int32 Index = 1; Index < NumFaces; ++Index)
        {
            if (FaceValues[Index] == FaceValues[Index - 1])
            {
                Siblings[Index] = Siblings[Index - 1];
            }
            else if (UniqueValues.Size() == 1 || (UniqueValues.Size() == 2 && UniqueValues[0] != FaceValues[Index]))
            {
                Siblings[Index] = static_cast<uint16>(UniqueValues.Size());
                UniqueValues.Add(FaceValues[Index]);
            }
            else
            {
                const int32 Found = UniqueValues.Find(FaceValues[Index]);
                if (Found < 0)
                {
                    Siblings[Index] = static_cast<uint16>(UniqueValues.Size());
                    UniqueValues.Add(FaceValues[Index]);
                }
                else
                {
                    Siblings[Index] = static_cast<uint16>(Found);
                }
            }
        }

        const int32 NumValues = Math::Max(UniqueValues.Size(), 1);
        if (!bManifold && !Mismatched[Vertex] && NumValues > 1)
        {
            Mismatched[Vertex] = 1;
        }

        Channel.SiblingCounts[Vertex]  = static_cast<uint16>(NumValues);
        Channel.SiblingOffsets[Vertex] = TotalValues;
        TotalValues += NumValues;
        for (int32 Index = 0; NumValues > 1 && Index < NumFaces; ++Index)
        {
            Channel.VertexFaceSiblings[FaceSlot + Index] = Siblings[Index];
        }
    }

    Channel.Values.Reset(TotalValues, 0);
    Channel.ValueFlags.Reset(TotalValues, 0);
    Channel.CreaseStarts.Reset(TotalValues, 0);
    Channel.CreaseEnds.Reset(TotalValues, 0);
    TArray<FSubdivisionValueSpan> Spans;
    for (int32 Vertex = 0; Vertex < Level.NumVertices; ++Vertex)
    {
        const int32 NumFaces  = GetNumVertexFaces(Level, Vertex);
        const int32 FaceSlot  = Level.VertexFaceOffsets[Vertex];
        const int32 Offset    = Channel.SiblingOffsets[Vertex];
        const int32 NumValues = Channel.SiblingCounts[Vertex];
        Channel.Values[Offset] = NumFaces > 0 ? Channel.FaceValues[Level.FaceOffsets[Level.VertexFaces[FaceSlot]] + Level.VertexFaceLocals[FaceSlot]] : 0;
        if (!Mismatched[Vertex])
        {
            continue;
        }

        for (int32 Index = 1, NextSibling = 1; Index < NumFaces && NumValues > 1; ++Index)
        {
            if (Channel.VertexFaceSiblings[FaceSlot + Index] == NextSibling)
            {
                Channel.Values[Offset + NextSibling++] = Channel.FaceValues[Level.FaceOffsets[Level.VertexFaces[FaceSlot + Index]] + Level.VertexFaceLocals[FaceSlot + Index]];
            }
        }

        const uint8 VertexFlags = Level.VertexFlags[Vertex];
        bool bAllCornersSharp = Channel.bLinearBoundaries || (VertexFlags & (VERTEX_INF_SHARP | VERTEX_NON_MANIFOLD)) || (Channel.bDependentSharpness && NumValues > 2) || (bSharpenDarts && NumValues == 1 && !(VertexFlags & VERTEX_BOUNDARY));

        Spans.Reset(NumValues, FSubdivisionValueSpan());
        GatherValueSpans(Level, Channel, Vertex, Spans.Data());

        bool bDependentValuesToSharpen = false;
        if (!bAllCornersSharp && Channel.bDependentSharpness && NumValues == 2)
        {
            bAllCornersSharp = Spans[0].InfSharpEdgeCount || Spans[1].InfSharpEdgeCount || Spans[0].DisctsEdgeCount || Spans[1].DisctsEdgeCount;
            if (bSharpenBothIfOneCorner)
            {
                bAllCornersSharp = bAllCornersSharp || Spans[0].Size == 1 || Spans[1].Size == 1;
            }

            bDependentValuesToSharpen = (Spans[0].SemiSharpEdgeCount > 0) != (Spans[1].SemiSharpEdgeCount > 0);
        }

        for (int32 Index = 0; Index < NumValues; ++Index)
        {
            uint8& Flags = Channel.ValueFlags[Offset + Index];
            Flags = VALUE_MISMATCH;
            const FSubdivisionValueSpan& Span = Spans[Index];
            if (Span.DisctsEdgeCount)
            {
                continue;
            }

            const bool bInfSharp = bAllCornersSharp || Span.InfSharpEdgeCount || (Span.Size == 1 && bCornersSharp);
            if (bInfSharp)
            {
                continue;
            }

            if (Span.SemiSharpEdgeCount || (VertexFlags & VERTEX_SEMI_SHARP))
            {
                Flags |= VALUE_SEMI_SHARP;
            }
            else if (bDependentValuesToSharpen)
            {
                Flags |= VALUE_SEMI_SHARP | VALUE_DEP_SHARP;
            }
            else
            {
                Flags |= VALUE_CREASE;
            }

            if (!Channel.bLinearBoundaries)
            {
                Channel.CreaseStarts[Offset + Index] = Span.Start;
                Channel.CreaseEnds[Offset + Index]   = static_cast<uint16>(Index == 0 && Span.Start != 0 ? Span.Start + Span.Size - 1 - NumFaces : Span.Start + Span.Size - 1);
            }
        }
    }
}

static bool IsValueMismatched(const FSubdivisionFaceVarying& Channel, int32 Vertex)
{
    return (Channel.ValueFlags[Channel.SiblingOffsets[Vertex]] & VALUE_MISMATCH) != 0;
}

static bool IsValueInfSharp(uint8 Flags)
{
    return !(Flags & (VALUE_SEMI_SHARP | VALUE_CREASE));
}

// The next level's face-varying topology: a new vertex inside a face has one value, one on a seam a value for each face along it, and one
// from a vertex the same values as its parent, with their tags and crease spans carried down and semi-sharp values that decayed made creases
static void SubdivideFaceVarying(const FSubdivisionOptions& Options, const FSubdivisionLevel& Parent, const FSubdivisionLevel& Child, const FSubdivisionFaceVarying& ParentChannel, FSubdivisionFaceVarying& Channel)
{
    const bool bQuads = Options.Scheme != ESubdivisionScheme::Loop;
    Channel.bLinear             = ParentChannel.bLinear;
    Channel.bLinearBoundaries   = ParentChannel.bLinearBoundaries;
    Channel.bDependentSharpness = ParentChannel.bDependentSharpness;
    Channel.EdgeFlags.Reset(Child.NumEdges, 0);
    Channel.SiblingCounts.Reset(Child.NumVertices, 1);
    Channel.SiblingOffsets.Reset(Child.NumVertices, 0);
    Channel.VertexFaceSiblings.Reset(Child.VertexFaces.Size(), 0);

    int32 NumValues = 0;
    for (int32 Vertex = 0; Vertex < Parent.NumVertices; ++Vertex)
    {
        Channel.SiblingOffsets[Vertex] = NumValues;
        if (!IsValueMismatched(ParentChannel, Vertex))
        {
            ++NumValues;
            continue;
        }

        const int32 Count = ParentChannel.SiblingCounts[Vertex];
        Channel.SiblingCounts[Vertex] = static_cast<uint16>(Count);
        for (int32 Index = 0; Count > 1 && Index < GetNumVertexFaces(Child, Vertex); ++Index)
        {
            Channel.VertexFaceSiblings[Child.VertexFaceOffsets[Vertex] + Index] = ParentChannel.VertexFaceSiblings[Parent.VertexFaceOffsets[Vertex] + Index];
        }

        NumValues += Count;
    }

    for (int32 Vertex = Child.FirstVertexFromFaces; Vertex < Child.FirstVertexFromEdges; ++Vertex)
    {
        Channel.SiblingOffsets[Vertex] = NumValues++;
    }

    for (int32 Edge = 0; Edge < Parent.NumEdges; ++Edge)
    {
        const int32 Vertex   = Child.FirstVertexFromEdges + Edge;
        const int32 NumFaces = GetNumEdgeFaces(Parent, Edge);
        Channel.SiblingOffsets[Vertex] = NumValues;
        if (!(ParentChannel.EdgeFlags[Edge] & FACE_VARYING_EDGE_MISMATCH) || NumFaces == 1)
        {
            ++NumValues;
            continue;
        }

        // Each of the new vertex's faces takes the value of the parent face along the edge it lies in
        const int32* EdgeFaces = &Parent.EdgeFaces[Parent.EdgeFaceOffsets[Edge]];
        Channel.SiblingCounts[Vertex] = static_cast<uint16>(NumFaces);
        for (int32 Slot = Child.VertexFaceOffsets[Vertex]; Slot < Child.VertexFaceOffsets[Vertex + 1]; ++Slot)
        {
            const int32 ParentFace = Child.ParentFaces[Child.VertexFaces[Slot]];
            if (NumFaces == 2)
            {
                Channel.VertexFaceSiblings[Slot] = ParentFace == EdgeFaces[1] ? 1 : 0;
                continue;
            }

            for (int32 Index = 0; Index < NumFaces; ++Index)
            {
                if (ParentFace == EdgeFaces[Index])
                {
                    Channel.VertexFaceSiblings[Slot] = static_cast<uint16>(Index);
                }
            }
        }

        NumValues += NumFaces;
    }

    Channel.NumValues = NumValues;
    Channel.Values.Resize(NumValues);
    for (int32 Value = 0; Value < NumValues; ++Value)
    {
        Channel.Values[Value] = Value;
    }

    for (int32 Edge = 0; Edge < Parent.NumEdges; ++Edge)
    {
        Channel.EdgeFlags[Child.FirstEdgeFromEdges + Edge * 2]     = ParentChannel.EdgeFlags[Edge];
        Channel.EdgeFlags[Child.FirstEdgeFromEdges + Edge * 2 + 1] = ParentChannel.EdgeFlags[Edge];
    }

    Channel.ValueFlags.Reset(NumValues, 0);
    Channel.CreaseStarts.Reset(NumValues, 0);
    Channel.CreaseEnds.Reset(NumValues, 0);
    const uint8 SplitEdgeFlags = static_cast<uint8>(VALUE_MISMATCH | (ParentChannel.bLinearBoundaries ? 0 : VALUE_CREASE));
    const int32 FacesPerEdge   = bQuads ? 2 : 3;
    for (int32 Edge = 0; Edge < Parent.NumEdges; ++Edge)
    {
        const int32 Vertex = Child.FirstVertexFromEdges + Edge;
        const int32 Offset = Channel.SiblingOffsets[Vertex];
        if (!(ParentChannel.EdgeFlags[Edge] & (FACE_VARYING_EDGE_MISMATCH | FACE_VARYING_EDGE_LINEAR)))
        {
            continue;
        }

        for (int32 Index = 0; Index < Channel.SiblingCounts[Vertex]; ++Index)
        {
            Channel.ValueFlags[Offset + Index] = SplitEdgeFlags;
            if (!Channel.bLinearBoundaries && !IsValueInfSharp(SplitEdgeFlags))
            {
                Channel.CreaseStarts[Offset + Index] = static_cast<uint16>(Index * FacesPerEdge);
                Channel.CreaseEnds[Offset + Index]   = static_cast<uint16>(Index * FacesPerEdge + FacesPerEdge - 1);
            }
        }
    }

    for (int32 Vertex = 0; Vertex < Parent.NumVertices; ++Vertex)
    {
        const int32 ParentOffset = ParentChannel.SiblingOffsets[Vertex];
        const int32 Offset       = Channel.SiblingOffsets[Vertex];
        for (int32 Index = 0; Index < Channel.SiblingCounts[Vertex]; ++Index)
        {
            Channel.ValueFlags[Offset + Index] = ParentChannel.ValueFlags[ParentOffset + Index];
            if (!Channel.bLinearBoundaries && (Channel.ValueFlags[Offset] & VALUE_MISMATCH) && !IsValueInfSharp(Channel.ValueFlags[Offset + Index]))
            {
                Channel.CreaseStarts[Offset + Index] = ParentChannel.CreaseStarts[ParentOffset + Index];
                Channel.CreaseEnds[Offset + Index]   = ParentChannel.CreaseEnds[ParentOffset + Index];
            }
        }
    }

    for (int32 Vertex = 0; !Channel.bLinearBoundaries && Vertex < Parent.NumVertices; ++Vertex)
    {
        const int32 Offset = Channel.SiblingOffsets[Vertex];
        const int32 Count  = Channel.SiblingCounts[Vertex];
        if (!(Channel.ValueFlags[Offset] & VALUE_MISMATCH))
        {
            continue;
        }

        const uint8 ParentFlags = Parent.VertexFlags[Vertex];
        const uint8 ChildFlags  = Child.VertexFlags[Vertex];
        if (!(ParentFlags & (VERTEX_SEMI_SHARP | VERTEX_SEMI_SHARP_EDGES)) || (ChildFlags & (VERTEX_SEMI_SHARP | VERTEX_INF_SHARP)))
        {
            continue;
        }

        const auto MakeCrease = [&](int32 Index)
        {
            Channel.ValueFlags[Offset + Index] = static_cast<uint8>((Channel.ValueFlags[Offset + Index] & ~(VALUE_SEMI_SHARP | VALUE_DEP_SHARP)) | VALUE_CREASE);
        };

        if (!(ChildFlags & VERTEX_SEMI_SHARP_EDGES))
        {
            for (int32 Index = 0; Index < Count; ++Index)
            {
                if (Channel.ValueFlags[Offset + Index] & VALUE_SEMI_SHARP)
                {
                    MakeCrease(Index);
                }
            }

            continue;
        }

        const int32  NumEdges = GetNumVertexEdges(Child, Vertex);
        const int32* Edges    = &Child.VertexEdges[Child.VertexEdgeOffsets[Vertex]];
        for (int32 Index = 0; Index < Count; ++Index)
        {
            const uint8 Flags = Channel.ValueFlags[Offset + Index];
            if (!(Flags & VALUE_SEMI_SHARP) || (Flags & VALUE_DEP_SHARP))
            {
                continue;
            }

            // Still semi-sharp while an edge inside its span is
            const int32 Start = Channel.CreaseStarts[Offset + Index];
            const int32 End   = Channel.CreaseEnds[Offset + Index];
            bool bStillSemiSharp = false;
            if (End > Start)
            {
                for (int32 Edge = Start + 1; !bStillSemiSharp && Edge <= End; ++Edge)
                {
                    bStillSemiSharp = (Child.EdgeFlags[Edges[Edge]] & EDGE_SEMI_SHARP) != 0;
                }
            }
            else if (Start > End)
            {
                for (int32 Edge = Start + 1; !bStillSemiSharp && Edge < NumEdges; ++Edge)
                {
                    bStillSemiSharp = (Child.EdgeFlags[Edges[Edge]] & EDGE_SEMI_SHARP) != 0;
                }

                for (int32 Edge = 0; !bStillSemiSharp && Edge <= End; ++Edge)
                {
                    bStillSemiSharp = (Child.EdgeFlags[Edges[Edge]] & EDGE_SEMI_SHARP) != 0;
                }
            }

            if (!bStillSemiSharp)
            {
                MakeCrease(Index);
            }
        }

        if (Count == 2 && Channel.bDependentSharpness)
        {
            uint8& First  = Channel.ValueFlags[Offset];
            uint8& Second = Channel.ValueFlags[Offset + 1];
            if ((First & VALUE_DEP_SHARP) && !(Second & VALUE_SEMI_SHARP))
            {
                First &= ~VALUE_DEP_SHARP;
            }
            else if ((Second & VALUE_DEP_SHARP) && !(First & VALUE_SEMI_SHARP))
            {
                Second &= ~VALUE_DEP_SHARP;
            }
        }
    }

    Channel.FaceValues.Resize(Child.FaceVertices.Size());
    for (int32 Slot = 0; Slot < Child.FaceVertices.Size(); ++Slot)
    {
        Channel.FaceValues[Slot] = Channel.SiblingOffsets[Child.FaceVertices[Slot]];
    }

    for (int32 Vertex = 0; NumValues > Child.NumVertices && Vertex < Child.NumVertices; ++Vertex)
    {
        if (Channel.SiblingCounts[Vertex] < 2)
        {
            continue;
        }

        for (int32 Slot = Child.VertexFaceOffsets[Vertex]; Slot < Child.VertexFaceOffsets[Vertex + 1]; ++Slot)
        {
            Channel.FaceValues[Child.FaceOffsets[Child.VertexFaces[Slot]] + Child.VertexFaceLocals[Slot]] += Channel.VertexFaceSiblings[Slot];
        }
    }
}

// The values at an edge's two ends as one of its faces holds them, or the vertices' only values when neither end is split
static void GetEdgeFaceValues(const FSubdivisionLevel& Level, const FSubdivisionFaceVarying& Channel, int32 Edge, int32 FaceIndex, int32 (&OutValues)[2])
{
    const int32* Ends = &Level.EdgeVertices[Edge * 2];
    if (Channel.SiblingCounts[Ends[0]] + Channel.SiblingCounts[Ends[1]] > 2)
    {
        const int32  Slot       = Level.EdgeFaceOffsets[Edge] + FaceIndex;
        const int32  Face       = Level.EdgeFaces[Slot];
        const int32  EdgeInFace = Level.EdgeFaceLocals[Slot];
        const int32  Size       = GetFaceSize(Level, Face);
        const int32* Values     = &Channel.FaceValues[Level.FaceOffsets[Face]];
        OutValues[0] = Values[EdgeInFace];
        OutValues[1] = Values[EdgeInFace + 1 < Size ? EdgeInFace + 1 : 0];
        if (Ends[0] != Level.FaceVertices[Level.FaceOffsets[Face] + EdgeInFace])
        {
            Swap(OutValues[0], OutValues[1]);
        }
    }
    else
    {
        OutValues[0] = Channel.Values[Channel.SiblingOffsets[Ends[0]]];
        OutValues[1] = Channel.Values[Channel.SiblingOffsets[Ends[1]]];
    }
}

// The value at the far end of each of a vertex's edges, on the side of its first value
static void GetVertexEdgeValues(const FSubdivisionLevel& Level, const FSubdivisionFaceVarying& Channel, int32 Vertex, int32* OutValues)
{
    const int32  EdgeSlot  = Level.VertexEdgeOffsets[Vertex];
    const int32  FaceSlot  = Level.VertexFaceOffsets[Vertex];
    const int32  NumEdges  = GetNumVertexEdges(Level, Vertex);
    const bool   bBoundary = (Level.VertexFlags[Vertex] & VERTEX_BOUNDARY) != 0;
    const bool   bManifold = !(Level.VertexFlags[Vertex] & VERTEX_NON_MANIFOLD);
    for (int32 Index = 0; Index < NumEdges; ++Index)
    {
        const int32 Edge  = Level.VertexEdges[EdgeSlot + Index];
        const int32 Other = Level.EdgeVertices[Edge * 2 + (Level.VertexEdgeLocals[EdgeSlot + Index] ? 0 : 1)];
        if (Channel.SiblingCounts[Other] == 1)
        {
            OutValues[Index] = Channel.Values[Channel.SiblingOffsets[Other]];
        }
        else if (bManifold)
        {
            if (bBoundary && Index == NumEdges - 1)
            {
                const int32 Face   = Level.VertexFaces[FaceSlot + Index - 1];
                const int32 InFace = Level.VertexFaceLocals[FaceSlot + Index - 1];
                OutValues[Index] = Channel.FaceValues[Level.FaceOffsets[Face] + (InFace ? InFace - 1 : GetFaceSize(Level, Face) - 1)];
            }
            else
            {
                const int32 Face   = Level.VertexFaces[FaceSlot + Index];
                const int32 InFace = Level.VertexFaceLocals[FaceSlot + Index];
                OutValues[Index] = Channel.FaceValues[Level.FaceOffsets[Face] + (InFace == GetFaceSize(Level, Face) - 1 ? 0 : InFace + 1)];
            }
        }
        else
        {
            const int32 Face   = Level.EdgeFaces[Level.EdgeFaceOffsets[Edge]];
            const int32 InFace = Level.EdgeFaceLocals[Level.EdgeFaceOffsets[Edge]];
            const int32 Size   = GetFaceSize(Level, Face);
            OutValues[Index] = Other == Level.FaceVertices[Level.FaceOffsets[Face] + InFace] ? Channel.FaceValues[Level.FaceOffsets[Face] + InFace] : Channel.FaceValues[Level.FaceOffsets[Face] + (InFace == Size - 1 ? 0 : InFace + 1)];
        }
    }
}

// The values at the far ends of the seam a vertex's sibling creases along: after the vertex in its span's first face, before it in its last
static void GetCreaseEndValues(const FSubdivisionLevel& Level, const FSubdivisionFaceVarying& Channel, int32 Vertex, int32 Sibling, int32 (&OutValues)[2])
{
    const int32 FaceSlot = Level.VertexFaceOffsets[Vertex];
    const int32 Offset   = Channel.SiblingOffsets[Vertex] + Sibling;
    const int32 Face0    = Level.VertexFaces[FaceSlot + Channel.CreaseStarts[Offset]];
    const int32 Face1    = Level.VertexFaces[FaceSlot + Channel.CreaseEnds[Offset]];
    const int32 InFace0  = Level.VertexFaceLocals[FaceSlot + Channel.CreaseStarts[Offset]];
    const int32 InFace1  = Level.VertexFaceLocals[FaceSlot + Channel.CreaseEnds[Offset]];
    OutValues[0] = Channel.FaceValues[Level.FaceOffsets[Face0] + (InFace0 == GetFaceSize(Level, Face0) - 1 ? 0 : InFace0 + 1)];
    OutValues[1] = Channel.FaceValues[Level.FaceOffsets[Face1] + (InFace1 ? InFace1 : GetFaceSize(Level, Face1)) - 1];
}

// The weight a semi-sharp value keeps its corner by, from the sharpness of the edges inside its span as they decay
static float GetFaceVaryingFractionalWeight(const FSubdivisionOptions& Options, const FSubdivisionLevel& Parent, const FSubdivisionLevel& Child, const FSubdivisionFaceVarying& ParentChannel, int32 Vertex, int32 Sibling, TArray<float>& Scratch)
{
    const int32  NumEdges     = GetNumVertexEdges(Parent, Vertex);
    const int32* ParentEdges  = &Parent.VertexEdges[Parent.VertexEdgeOffsets[Vertex]];
    const int32* ChildEdges   = &Child.VertexEdges[Child.VertexEdgeOffsets[Vertex]];
    const int32  Offset       = ParentChannel.SiblingOffsets[Vertex] + Sibling;
    const int32  Start        = ParentChannel.CreaseStarts[Offset];
    const int32  End          = ParentChannel.CreaseEnds[Offset];
    Scratch.Resize(Math::Max(NumEdges * 2, 1));
    float* ParentSharpness = Scratch.Data();
    float* ChildSharpness  = Scratch.Data() + NumEdges;
    int32  Count           = 0;
    const auto AddEdge = [&](int32 Index)
    {
        ParentSharpness[Count] = Parent.EdgeSharpness[ParentEdges[Index]];
        ChildSharpness[Count]  = Child.EdgeSharpness[ChildEdges[Index]];
        ++Count;
    };

    if (End > Start)
    {
        for (int32 Index = Start + 1; Index <= End; ++Index)
        {
            AddEdge(Index);
        }
    }
    else if (Start > End)
    {
        for (int32 Index = Start + 1; Index < NumEdges; ++Index)
        {
            AddEdge(Index);
        }

        for (int32 Index = 0; Index <= End; ++Index)
        {
            AddEdge(Index);
        }
    }

    return ComputeFractionalWeight(Options.CreaseMethod, Parent.VertexSharpness[Vertex], Child.VertexSharpness[Vertex], Count, ParentSharpness, ChildSharpness);
}

static void InterpolateVertexLevel(const FSubdivisionOptions& Options, const FSubdivisionLevel& Parent, const FSubdivisionLevel& Child, const float* Source, float* Destination, int32 NumComponents)
{
    TArray<float> Weights;
    Weights.Resize(Math::Max(Parent.MaxValence, 1) * 8);
    FSubdivisionMask Mask;
    FSubdivisionMask ChildMask;
    Mask.EdgeWeights      = Weights.Data();
    Mask.FaceWeights      = Weights.Data() + Parent.MaxValence;
    ChildMask.EdgeWeights = Weights.Data() + Parent.MaxValence * 2;
    ChildMask.FaceWeights = Weights.Data() + Parent.MaxValence * 3;
    float* Scratch        = Weights.Data() + Parent.MaxValence * 4;

    for (int32 Face = 0; Face < Child.FirstVertexFromEdges - Child.FirstVertexFromFaces; ++Face)
    {
        float*      Value  = Destination + (Child.FirstVertexFromFaces + Face) * NumComponents;
        const int32 Size   = GetFaceSize(Parent, Face);
        const float Weight = 1.0f / static_cast<float>(Size);
        Clear(Value, NumComponents);
        for (int32 Slot = Parent.FaceOffsets[Face]; Slot < Parent.FaceOffsets[Face + 1]; ++Slot)
        {
            AddWithWeight(Value, Source + Parent.FaceVertices[Slot] * NumComponents, Weight, NumComponents);
        }
    }

    for (int32 Edge = 0; Edge < Parent.NumEdges; ++Edge)
    {
        const int32 Vertex = Child.FirstVertexFromEdges + Edge;
        float*      Value  = Destination + Vertex * NumComponents;
        ComputeEdgeMask(Options, Parent, Edge, Child.VertexRules[Vertex], Mask);
        Clear(Value, NumComponents);
        AddWithWeight(Value, Source + Parent.EdgeVertices[Edge * 2] * NumComponents, Mask.VertexWeights[0], NumComponents);
        AddWithWeight(Value, Source + Parent.EdgeVertices[Edge * 2 + 1] * NumComponents, Mask.VertexWeights[1], NumComponents);
        for (int32 Index = 0; Index < Mask.NumFaceWeights; ++Index)
        {
            const int32 Slot = Parent.EdgeFaceOffsets[Edge] + Index;
            const int32 Face = Parent.EdgeFaces[Slot];
            if (Mask.bFaceCenters)
            {
                AddWithWeight(Value, Destination + (Child.FirstVertexFromFaces + Face) * NumComponents, Mask.FaceWeights[Index], NumComponents);
            }
            else
            {
                const int32 Size     = GetFaceSize(Parent, Face);
                int32       Opposite = Parent.EdgeFaceLocals[Slot] + 2;
                Opposite = Opposite >= Size ? Opposite - Size : Opposite;
                AddWithWeight(Value, Source + Parent.FaceVertices[Parent.FaceOffsets[Face] + Opposite] * NumComponents, Mask.FaceWeights[Index], NumComponents);
            }
        }
    }

    for (int32 Vertex = 0; Vertex < Parent.NumVertices; ++Vertex)
    {
        float* Value = Destination + Vertex * NumComponents;
        ComputeVertexMask(Options, Parent, Child, Vertex, Mask, ChildMask, Scratch);
        Clear(Value, NumComponents);
        for (int32 Index = 0; Index < Mask.NumFaceWeights; ++Index)
        {
            AddWithWeight(Value, Destination + (Child.FirstVertexFromFaces + Parent.VertexFaces[Parent.VertexFaceOffsets[Vertex] + Index]) * NumComponents, Mask.FaceWeights[Index], NumComponents);
        }

        for (int32 Index = 0; Index < Mask.NumEdgeWeights; ++Index)
        {
            const int32  Edge  = Parent.VertexEdges[Parent.VertexEdgeOffsets[Vertex] + Index];
            const int32* Ends  = &Parent.EdgeVertices[Edge * 2];
            const int32  Other = Ends[0] == Vertex ? Ends[1] : Ends[0];
            AddWithWeight(Value, Source + Other * NumComponents, Mask.EdgeWeights[Index], NumComponents);
        }

        AddWithWeight(Value, Source + Vertex * NumComponents, Mask.VertexWeights[0], NumComponents);
    }
}

static void InterpolateVaryingLevel(const FSubdivisionLevel& Parent, const FSubdivisionLevel& Child, const float* Source, float* Destination, int32 NumComponents)
{
    for (int32 Face = 0; Face < Child.FirstVertexFromEdges - Child.FirstVertexFromFaces; ++Face)
    {
        float*      Value  = Destination + (Child.FirstVertexFromFaces + Face) * NumComponents;
        const float Weight = 1.0f / static_cast<float>(GetFaceSize(Parent, Face));
        Clear(Value, NumComponents);
        for (int32 Slot = Parent.FaceOffsets[Face]; Slot < Parent.FaceOffsets[Face + 1]; ++Slot)
        {
            AddWithWeight(Value, Source + Parent.FaceVertices[Slot] * NumComponents, Weight, NumComponents);
        }
    }

    for (int32 Edge = 0; Edge < Parent.NumEdges; ++Edge)
    {
        float* Value = Destination + (Child.FirstVertexFromEdges + Edge) * NumComponents;
        Clear(Value, NumComponents);
        AddWithWeight(Value, Source + Parent.EdgeVertices[Edge * 2] * NumComponents, 0.5f, NumComponents);
        AddWithWeight(Value, Source + Parent.EdgeVertices[Edge * 2 + 1] * NumComponents, 0.5f, NumComponents);
    }

    for (int32 Vertex = 0; Vertex < Parent.NumVertices; ++Vertex)
    {
        float* Value = Destination + Vertex * NumComponents;
        Clear(Value, NumComponents);
        AddWithWeight(Value, Source + Vertex * NumComponents, 1.0f, NumComponents);
    }
}

static void InterpolateFaceVaryingLevel(const FSubdivisionOptions& Options, const FSubdivisionLevel& Parent, const FSubdivisionLevel& Child, int32 ChannelIndex, const float* Source, float* Destination, int32 NumComponents)
{
    const FSubdivisionFaceVarying& ParentChannel = Parent.FaceVarying[ChannelIndex];
    const FSubdivisionFaceVarying& Channel       = Child.FaceVarying[ChannelIndex];
    const bool bLinear = ParentChannel.bLinear || Options.Scheme == ESubdivisionScheme::Bilinear;

    TArray<float> Weights;
    Weights.Resize(Math::Max(Parent.MaxValence, 1) * 8);
    FSubdivisionMask Mask;
    FSubdivisionMask ChildMask;
    Mask.EdgeWeights      = Weights.Data();
    Mask.FaceWeights      = Weights.Data() + Parent.MaxValence;
    ChildMask.EdgeWeights = Weights.Data() + Parent.MaxValence * 2;
    ChildMask.FaceWeights = Weights.Data() + Parent.MaxValence * 3;
    float* Scratch        = Weights.Data() + Parent.MaxValence * 4;
    TArray<int32> EdgeValues;
    EdgeValues.Resize(Math::Max(Parent.MaxValence, 1));
    TArray<float> FractionalScratch;

    for (int32 Face = 0; Face < Child.FirstVertexFromEdges - Child.FirstVertexFromFaces; ++Face)
    {
        float*      Value  = Destination + Channel.SiblingOffsets[Child.FirstVertexFromFaces + Face] * NumComponents;
        const float Weight = 1.0f / static_cast<float>(GetFaceSize(Parent, Face));
        Clear(Value, NumComponents);
        for (int32 Slot = Parent.FaceOffsets[Face]; Slot < Parent.FaceOffsets[Face + 1]; ++Slot)
        {
            AddWithWeight(Value, Source + ParentChannel.FaceValues[Slot] * NumComponents, Weight, NumComponents);
        }
    }

    for (int32 Edge = 0; Edge < Parent.NumEdges; ++Edge)
    {
        const int32 Vertex = Child.FirstVertexFromEdges + Edge;
        const int32 Offset = Channel.SiblingOffsets[Vertex];
        if (Channel.ValueFlags[Offset] & VALUE_MISMATCH)
        {
            // Split along a seam: each side is the middle of its own two values
            for (int32 Index = 0; Index < Channel.SiblingCounts[Vertex]; ++Index)
            {
                int32 Ends[2];
                GetEdgeFaceValues(Parent, ParentChannel, Edge, Index, Ends);
                float* Value = Destination + (Offset + Index) * NumComponents;
                Clear(Value, NumComponents);
                AddWithWeight(Value, Source + Ends[0] * NumComponents, 0.5f, NumComponents);
                AddWithWeight(Value, Source + Ends[1] * NumComponents, 0.5f, NumComponents);
            }

            continue;
        }

        if (bLinear)
        {
            AssignCreaseEdgeMask(Mask);
        }
        else
        {
            ComputeEdgeMask(Options, Parent, Edge, Child.VertexRules[Vertex], Mask);
        }

        int32 Ends[2];
        GetEdgeFaceValues(Parent, ParentChannel, Edge, 0, Ends);
        float* Value = Destination + Offset * NumComponents;
        Clear(Value, NumComponents);
        AddWithWeight(Value, Source + Ends[0] * NumComponents, Mask.VertexWeights[0], NumComponents);
        AddWithWeight(Value, Source + Ends[1] * NumComponents, Mask.VertexWeights[1], NumComponents);
        for (int32 Index = 0; Index < Mask.NumFaceWeights; ++Index)
        {
            const int32 Slot = Parent.EdgeFaceOffsets[Edge] + Index;
            const int32 Face = Parent.EdgeFaces[Slot];
            if (Mask.bFaceCenters)
            {
                AddWithWeight(Value, Destination + Channel.SiblingOffsets[Child.FirstVertexFromFaces + Face] * NumComponents, Mask.FaceWeights[Index], NumComponents);
            }
            else
            {
                const int32 Size     = GetFaceSize(Parent, Face);
                int32       Opposite = Parent.EdgeFaceLocals[Slot] + 2;
                Opposite = Opposite >= Size ? Opposite - Size : Opposite;
                AddWithWeight(Value, Source + ParentChannel.FaceValues[Parent.FaceOffsets[Face] + Opposite] * NumComponents, Mask.FaceWeights[Index], NumComponents);
            }
        }
    }

    for (int32 Vertex = 0; Vertex < Parent.NumVertices; ++Vertex)
    {
        const int32 ParentOffset = ParentChannel.SiblingOffsets[Vertex];
        const int32 Offset       = Channel.SiblingOffsets[Vertex];
        const bool  bMatches     = !(Channel.ValueFlags[Offset] & VALUE_MISMATCH);
        if (bLinear && bMatches)
        {
            float* Value = Destination + Offset * NumComponents;
            Clear(Value, NumComponents);
            AddWithWeight(Value, Source + ParentChannel.Values[ParentOffset] * NumComponents, 1.0f, NumComponents);
            continue;
        }

        if (bMatches)
        {
            ComputeVertexMask(Options, Parent, Child, Vertex, Mask, ChildMask, Scratch);
            float* Value = Destination + Offset * NumComponents;
            Clear(Value, NumComponents);
            for (int32 Index = 0; Index < Mask.NumFaceWeights; ++Index)
            {
                const int32 Face = Parent.VertexFaces[Parent.VertexFaceOffsets[Vertex] + Index];
                AddWithWeight(Value, Destination + Channel.SiblingOffsets[Child.FirstVertexFromFaces + Face] * NumComponents, Mask.FaceWeights[Index], NumComponents);
            }

            if (Mask.NumEdgeWeights > 0)
            {
                GetVertexEdgeValues(Parent, ParentChannel, Vertex, EdgeValues.Data());
                for (int32 Index = 0; Index < Mask.NumEdgeWeights; ++Index)
                {
                    AddWithWeight(Value, Source + EdgeValues[Index] * NumComponents, Mask.EdgeWeights[Index], NumComponents);
                }
            }

            AddWithWeight(Value, Source + ParentChannel.Values[ParentOffset] * NumComponents, Mask.VertexWeights[0], NumComponents);
            continue;
        }

        // Split: each sibling a corner, or a crease along its seam that a semi-sharp value blends towards a corner as it decays
        for (int32 Sibling = 0; Sibling < Channel.SiblingCounts[Vertex]; ++Sibling)
        {
            const uint8 ParentFlags = ParentChannel.ValueFlags[ParentOffset + Sibling];
            float*      Value       = Destination + (Offset + Sibling) * NumComponents;
            const float* Center     = Source + ParentChannel.Values[ParentOffset + Sibling] * NumComponents;
            Clear(Value, NumComponents);
            if (bLinear || !(Channel.ValueFlags[Offset + Sibling] & VALUE_CREASE))
            {
                AddWithWeight(Value, Center, 1.0f, NumComponents);
                continue;
            }

            int32 Ends[2];
            GetCreaseEndValues(Parent, ParentChannel, Vertex, Sibling, Ends);
            float VertexWeight = 0.75f;
            float EdgeWeight   = 0.125f;
            if (ParentFlags & VALUE_SEMI_SHARP)
            {
                const int32 WeightSibling = (ParentFlags & VALUE_DEP_SHARP) ? (Sibling ? 0 : 1) : Sibling;
                const float CornerWeight  = GetFaceVaryingFractionalWeight(Options, Parent, Child, ParentChannel, Vertex, WeightSibling, FractionalScratch);
                const float CreaseWeight  = 1.0f - CornerWeight;
                VertexWeight = CreaseWeight * 0.75f + CornerWeight;
                EdgeWeight   = CreaseWeight * 0.125f;
            }

            AddWithWeight(Value, Source + Ends[0] * NumComponents, EdgeWeight, NumComponents);
            AddWithWeight(Value, Source + Ends[1] * NumComponents, EdgeWeight, NumComponents);
            AddWithWeight(Value, Center, VertexWeight, NumComponents);
        }
    }
}

FSubdivisionRefiner::FSubdivisionRefiner()
{
}

FSubdivisionRefiner::~FSubdivisionRefiner() = default;

bool FSubdivisionRefiner::FitsNextLevel(int64 NumVertices, int64 NumEdges, int64 NumFaces, int64 NumFaceVertices, bool bQuads)
{
    const int64 NumNextVertices     = NumVertices + NumEdges + (bQuads ? NumFaces : 0);
    const int64 NumNextFaceVertices = bQuads ? NumFaceVertices * 4 : NumFaces * 12;
    return NumNextVertices + NumNextFaceVertices <= MAX_LEVEL_ELEMENTS;
}

bool FSubdivisionRefiner::Create(const FSubdivisionCage& Cage, const FSubdivisionOptions& InOptions, FString& OutError)
{
    TRACE_SCOPE(TEXT("Subdivision: create"));
    Options = InOptions;
    Levels.Clear();
    BaseFaces.Clear();
    FaceVertexCounts.Clear();
    Warnings.Clear();
    if (Cage.NumVertices <= 0 || Cage.FaceVertexCounts.IsEmpty())
    {
        OutError = FString(TEXT("The cage has no vertices or no faces"));
        return false;
    }

    int64 NumFaceVertices = 0;
    for (int32 Face = 0; Face < Cage.FaceVertexCounts.Size(); ++Face)
    {
        const int32 Count = Cage.FaceVertexCounts[Face];
        if (Count < 3)
        {
            OutError = FString::Printf(TEXT("Face %d has %d vertices, fewer than three"), Face, Count);
            return false;
        }

        if (Count > VALENCE_LIMIT)
        {
            OutError = FString::Printf(TEXT("Face %d has %d vertices, more than the %d one refined can have"), Face, Count, VALENCE_LIMIT);
            return false;
        }

        if (Options.Scheme == ESubdivisionScheme::Loop && Count != 3)
        {
            OutError = FString::Printf(TEXT("Face %d has %d vertices, and the Loop scheme refines only triangles"), Face, Count);
            return false;
        }

        NumFaceVertices += Count;
    }

    if (NumFaceVertices != Cage.FaceVertexIndices.Size())
    {
        OutError = FString::Printf(TEXT("The faces have %lld vertices between them but %d vertex indices"), NumFaceVertices, Cage.FaceVertexIndices.Size());
        return false;
    }

    for (int32 Vertex : Cage.FaceVertexIndices)
    {
        if (Vertex < 0 || Vertex >= Cage.NumVertices)
        {
            OutError = FString::Printf(TEXT("A face indexes vertex %d of %d"), Vertex, Cage.NumVertices);
            return false;
        }
    }

    TUniquePtr<FSubdivisionLevel> Base = MakeUniquePtr<FSubdivisionLevel>();
    BuildBaseTopology(Cage, *Base);
    if (Base->MaxValence > VALENCE_LIMIT)
    {
        OutError = FString::Printf(TEXT("A vertex has %d faces or edges around it, or an edge as many faces, more than the %d a surface refined can have"), Base->MaxValence, VALENCE_LIMIT);
        return false;
    }

    const int32 NumCreases = Math::Min(Cage.CreaseEdges.Size() / 2, Cage.CreaseSharpnesses.Size());
    for (int32 Crease = 0; Crease < NumCreases; ++Crease)
    {
        const int32 Vertex0 = Cage.CreaseEdges[Crease * 2];
        const int32 Vertex1 = Cage.CreaseEdges[Crease * 2 + 1];
        const int32 Edge    = Vertex0 >= 0 && Vertex0 < Cage.NumVertices && Vertex1 >= 0 && Vertex1 < Cage.NumVertices ? FindEdge(*Base, Vertex0, Vertex1) : -1;
        if (Edge < 0)
        {
            Warnings.Add(FString::Printf(TEXT("A crease runs from vertex %d to vertex %d, which no edge joins"), Vertex0, Vertex1));
            continue;
        }

        Base->EdgeSharpness[Edge] = Cage.CreaseSharpnesses[Crease];
    }

    for (int32 Corner = 0; Corner < Math::Min(Cage.Corners.Size(), Cage.CornerSharpnesses.Size()); ++Corner)
    {
        const int32 Vertex = Cage.Corners[Corner];
        if (Vertex < 0 || Vertex >= Cage.NumVertices)
        {
            Warnings.Add(FString::Printf(TEXT("Corner %d is vertex %d, which the cage doesn't have"), Corner, Vertex));
            continue;
        }

        Base->VertexSharpness[Vertex] = Cage.CornerSharpnesses[Corner];
    }

    for (int32 Hole : Cage.Holes)
    {
        if (Hole < 0 || Hole >= Base->NumFaces)
        {
            Warnings.Add(FString::Printf(TEXT("Hole %d is a face the cage doesn't have"), Hole));
            continue;
        }

        Base->FaceHoles[Hole] = 1;
    }

    TagBaseLevel(Options, *Base);
    BaseFaces.Resize(Base->NumFaces);
    for (int32 Face = 0; Face < Base->NumFaces; ++Face)
    {
        BaseFaces[Face] = Face;
    }

    FaceVertexCounts = Cage.FaceVertexCounts;
    Levels.Add(::Move(Base));
    return true;
}

int32 FSubdivisionRefiner::AddFaceVaryingChannel(const TArray<int32>& FaceValueIndices, int32 NumValues, FString& OutError)
{
    if (Levels.Size() != 1)
    {
        OutError = FString(TEXT("Face-varying channels are added to the cage before it's refined"));
        return -1;
    }

    FSubdivisionLevel& Base = *Levels[0];
    if (FaceValueIndices.Size() != Base.FaceVertices.Size())
    {
        OutError = FString::Printf(TEXT("The channel has %d indices for %d face vertices"), FaceValueIndices.Size(), Base.FaceVertices.Size());
        return -1;
    }

    for (int32 Value : FaceValueIndices)
    {
        if (Value < 0 || Value >= NumValues)
        {
            OutError = FString::Printf(TEXT("The channel indexes value %d of %d"), Value, NumValues);
            return -1;
        }
    }

    FSubdivisionFaceVarying& Channel = Base.FaceVarying.AddDefault();
    Channel.NumValues  = NumValues;
    Channel.FaceValues = FaceValueIndices;
    CompleteFaceVarying(Options, Base, Channel);
    return Base.FaceVarying.Size() - 1;
}

bool FSubdivisionRefiner::Refine(int32 NumLevels, FString& OutError)
{
    TRACE_SCOPE(TEXT("Subdivision: refine"));
    const bool bQuads = Options.Scheme != ESubdivisionScheme::Loop;
    for (int32 Step = 0; Step < NumLevels && !Levels.IsEmpty(); ++Step)
    {
        const FSubdivisionLevel& Parent = *Levels.Last();
        if (!CanSubdivide(Parent, bQuads, OutError))
        {
            return false;
        }

        TUniquePtr<FSubdivisionLevel> Child = MakeUniquePtr<FSubdivisionLevel>();
        SubdivideTopology(Parent, bQuads, *Child);
        SubdivideSharpness(Options, Parent, *Child);
        for (const FSubdivisionFaceVarying& ParentChannel : Parent.FaceVarying)
        {
            SubdivideFaceVarying(Options, Parent, *Child, ParentChannel, Child->FaceVarying.AddDefault());
        }

        TArray<int32> ChildBaseFaces;
        ChildBaseFaces.Resize(Child->NumFaces);
        for (int32 Face = 0; Face < Child->NumFaces; ++Face)
        {
            ChildBaseFaces[Face] = BaseFaces[Child->ParentFaces[Face]];
        }

        BaseFaces = ::Move(ChildBaseFaces);
        FaceVertexCounts.Reset(Child->NumFaces, bQuads ? 4 : 3);
        Levels.Add(::Move(Child));
    }

    return true;
}

void FSubdivisionRefiner::InterpolateVertex(const float* Source, int32 NumComponents, TArray<float>& OutValues) const
{
    OutValues.Resize(Levels[0]->NumVertices * NumComponents);
    for (int32 Index = 0; Index < OutValues.Size(); ++Index)
    {
        OutValues[Index] = Source[Index];
    }

    TArray<float> Next;
    for (int32 Level = 1; Level < Levels.Size(); ++Level)
    {
        Next.Resize(Levels[Level]->NumVertices * NumComponents);
        InterpolateVertexLevel(Options, *Levels[Level - 1], *Levels[Level], OutValues.Data(), Next.Data(), NumComponents);
        Swap(OutValues, Next);
    }
}

void FSubdivisionRefiner::InterpolateVarying(const float* Source, int32 NumComponents, TArray<float>& OutValues) const
{
    OutValues.Resize(Levels[0]->NumVertices * NumComponents);
    for (int32 Index = 0; Index < OutValues.Size(); ++Index)
    {
        OutValues[Index] = Source[Index];
    }

    TArray<float> Next;
    for (int32 Level = 1; Level < Levels.Size(); ++Level)
    {
        Next.Resize(Levels[Level]->NumVertices * NumComponents);
        InterpolateVaryingLevel(*Levels[Level - 1], *Levels[Level], OutValues.Data(), Next.Data(), NumComponents);
        Swap(OutValues, Next);
    }
}

void FSubdivisionRefiner::InterpolateFaceVarying(int32 Channel, const float* Source, int32 NumComponents, TArray<float>& OutValues) const
{
    OutValues.Resize(Levels[0]->FaceVarying[Channel].NumValues * NumComponents);
    for (int32 Index = 0; Index < OutValues.Size(); ++Index)
    {
        OutValues[Index] = Source[Index];
    }

    TArray<float> Next;
    for (int32 Level = 1; Level < Levels.Size(); ++Level)
    {
        Next.Resize(Levels[Level]->FaceVarying[Channel].NumValues * NumComponents);
        InterpolateFaceVaryingLevel(Options, *Levels[Level - 1], *Levels[Level], Channel, OutValues.Data(), Next.Data(), NumComponents);
        Swap(OutValues, Next);
    }
}

int32 FSubdivisionRefiner::GetNumVertices() const
{
    return Levels.IsEmpty() ? 0 : Levels.Last()->NumVertices;
}

int32 FSubdivisionRefiner::GetNumFaces() const
{
    return Levels.IsEmpty() ? 0 : Levels.Last()->NumFaces;
}

const TArray<int32>& FSubdivisionRefiner::GetFaceVertexCounts() const
{
    return FaceVertexCounts;
}

const TArray<int32>& FSubdivisionRefiner::GetFaceVertexIndices() const
{
    return Levels.Last()->FaceVertices;
}

const TArray<int32>& FSubdivisionRefiner::GetBaseFaces() const
{
    return BaseFaces;
}

bool FSubdivisionRefiner::IsHole(int32 Face) const
{
    return Levels.Last()->FaceHoles[Face] != 0;
}

const TArray<int32>& FSubdivisionRefiner::GetFaceVaryingIndices(int32 Channel) const
{
    return Levels.Last()->FaceVarying[Channel].FaceValues;
}

int32 FSubdivisionRefiner::GetNumFaceVaryingValues(int32 Channel) const
{
    return Levels.Last()->FaceVarying[Channel].NumValues;
}
