#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"
#include "Core/Containers/UniquePtr.h"
#include "Core/Templates/Utility/NonCopyable.h"

enum class ESubdivisionScheme : uint8
{
    CatmullClark = 0,
    Loop         = 1,
    Bilinear     = 2,
};

enum class ESubdivisionBoundary : uint8
{
    /** @brief Faces at the boundary aren't part of the surface, though they still shape the faces beside them */
    None          = 0,

    /** @brief Boundary edges are sharp creases, and corners smooth */
    EdgeOnly      = 1,

    /** @brief Boundary edges are sharp creases, and corners with a single face sharp too */
    EdgeAndCorner = 2,
};

enum class ESubdivisionFaceVaryingLinear : uint8
{
    /** @brief Face-varying data is smooth everywhere, its boundaries too */
    None         = 0,
    CornersOnly  = 1,
    CornersPlus1 = 2,
    CornersPlus2 = 3,
    Boundaries   = 4,

    /** @brief Face-varying data is interpolated linearly everywhere */
    All          = 5,
};

enum class ESubdivisionTriangleRule : uint8
{
    CatmullClark = 0,

    /** @brief Catmull-Clark edge points beside triangles weighted to keep the surface rounder */
    Smooth       = 1,
};

enum class ESubdivisionCreaseMethod : uint8
{
    Uniform = 0,

    /** @brief Semi-sharp creases lose sharpness along their length as Chaikin's curve rule blends it with their neighbours' */
    Chaikin = 1,
};

struct FSubdivisionOptions
{
    ESubdivisionScheme            Scheme            = ESubdivisionScheme::CatmullClark;
    ESubdivisionBoundary          Boundary          = ESubdivisionBoundary::EdgeAndCorner;
    ESubdivisionFaceVaryingLinear FaceVaryingLinear = ESubdivisionFaceVaryingLinear::CornersPlus1;
    ESubdivisionTriangleRule      TriangleRule      = ESubdivisionTriangleRule::CatmullClark;
    ESubdivisionCreaseMethod      CreaseMethod      = ESubdivisionCreaseMethod::Uniform;
};

struct FSubdivisionCage
{
    int32 NumVertices = 0;

    /** @brief Each face's vertex count, three or more, and the vertices of the faces one after another */
    TArray<int32> FaceVertexCounts;
    TArray<int32> FaceVertexIndices;

    /** @brief Sharp edges as pairs of vertices, with a sharpness each: 0 or less is smooth, 10 or more infinitely sharp */
    TArray<int32> CreaseEdges;
    TArray<float> CreaseSharpnesses;

    /** @brief Sharp vertices, with a sharpness each as for the edges */
    TArray<int32> Corners;
    TArray<float> CornerSharpnesses;

    /** @brief The faces that aren't part of the surface */
    TArray<int32> Holes;
};

struct FSubdivisionLevel;

// Refines a cage uniformly by the Catmull-Clark, Loop or bilinear scheme as OpenSubdiv does, so a surface comes out as the applications
// that author them show it: sharp and semi-sharp creases and corners, holes, boundaries and face-varying data such as UVs split along seams
class CORE_API FSubdivisionRefiner : public FNonCopyable
{
public:

    /** @return Returns whether the level after one of these sizes is one a refiner can hold, about 107 million quads at the most */
    NODISCARD static bool FitsNextLevel(int64 NumVertices, int64 NumEdges, int64 NumFaces, int64 NumFaceVertices, bool bQuads);

    FSubdivisionRefiner();
    ~FSubdivisionRefiner();

    /**
     * @brief Build the cage's topology. False with the reason in OutError for a cage the scheme can't refine: a face with fewer than three
     * vertices, a vertex index out of range, a face that isn't a triangle under the Loop scheme, or over 65,535 faces or edges at a vertex,
     * faces along an edge or corners in a face
     */
    bool Create(const FSubdivisionCage& Cage, const FSubdivisionOptions& InOptions, FString& OutError);

    /**
     * @brief Add a face-varying channel before refining, with an index into its NumValues values for each face vertex of the cage.
     * @return Returns the channel's index, or -1 with the reason in OutError when the indices don't fit the cage
     */
    int32 AddFaceVaryingChannel(const TArray<int32>& FaceValueIndices, int32 NumValues, FString& OutError);

    /**
     * @brief Refine the last level Levels more times, each splitting every face. False with the reason in OutError when a level would be too
     * large to hold, which leaves the ones before it refined
     */
    bool Refine(int32 Levels, FString& OutError);

    /** @brief Refine per-vertex data of NumComponents floats each by the scheme's rules, as the vertices themselves refine */
    void InterpolateVertex(const float* Source, int32 NumComponents, TArray<float>& OutValues) const;

    /** @brief Refine per-vertex data linearly: a face's new vertex the average of its corners, an edge's the middle of its ends */
    void InterpolateVarying(const float* Source, int32 NumComponents, TArray<float>& OutValues) const;

    /** @brief Refine a face-varying channel's values, NumComponents floats each, into the last level's values */
    void InterpolateFaceVarying(int32 Channel, const float* Source, int32 NumComponents, TArray<float>& OutValues) const;

    NODISCARD int32 GetNumVertices() const;
    NODISCARD int32 GetNumFaces() const;

    /** @return Returns the last level's faces as vertex counts and vertices, in the cage's orientation */
    NODISCARD const TArray<int32>& GetFaceVertexCounts() const;
    NODISCARD const TArray<int32>& GetFaceVertexIndices() const;

    /** @return Returns for each of the last level's faces the cage face it came from */
    NODISCARD const TArray<int32>& GetBaseFaces() const;

    /** @return Returns whether a face of the last level is a hole, which it is when its cage face is or the boundary makes it one */
    NODISCARD bool IsHole(int32 Face) const;

    /** @return Returns a face-varying channel's value index for each face vertex of the last level, and how many values it has */
    NODISCARD const TArray<int32>& GetFaceVaryingIndices(int32 Channel) const;
    NODISCARD int32 GetNumFaceVaryingValues(int32 Channel) const;

    /** @return Returns what the cage held that refining ignores, such as a crease along an edge the cage doesn't have */
    NODISCARD const TArray<FString>& GetWarnings() const
    {
        return Warnings;
    }

    NODISCARD const FSubdivisionOptions& GetOptions() const
    {
        return Options;
    }

    NODISCARD int32 GetNumLevels() const
    {
        return Levels.Size();
    }

private:
    FSubdivisionOptions                   Options;
    TArray<TUniquePtr<FSubdivisionLevel>> Levels;
    TArray<int32>                         BaseFaces;
    TArray<int32>                         FaceVertexCounts;
    TArray<FString>                       Warnings;
};
