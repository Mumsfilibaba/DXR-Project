#pragma once
#include "Core/Math/DoubleMatrix.h"
#include "FormatAlembic/Alembic.h"

// The schemas Alembic's geometry, material and collection libraries write, by an object's "schema" metadata
enum class EAlembicSchema : uint8
{
    None        = 0,
    Xform       = 1,
    PolyMesh    = 2,
    SubD        = 3,
    FaceSet     = 4,
    Curves      = 5,
    Points      = 6,
    NuPatch     = 7,
    Camera      = 8,
    Light       = 9,
    Material    = 10,
    Collections = 11,

    /** @brief A schema Alembic's libraries don't write, which is read as plain properties */
    Unknown     = 12,
};

// Which sample a schema reads: an index, or a time and how a time between samples picks one, each property resolving its own sample
// through its own time sampling and clamping to its own samples, as Alembic's sample selector does; index 0 by default
struct FAlembicSampleSelector
{
    NODISCARD static FAlembicSampleSelector AtIndex(uint32 Index)
    {
        FAlembicSampleSelector Selector;
        Selector.Index = Index;
        return Selector;
    }

    NODISCARD static FAlembicSampleSelector AtTime(double Time, EAlembicSampleSelect Select = EAlembicSampleSelect::Floor)
    {
        FAlembicSampleSelector Selector;
        Selector.bTime  = true;
        Selector.Time   = Time;
        Selector.Select = Select;
        return Selector;
    }

    bool                 bTime  = false;
    uint32               Index  = 0;
    double               Time   = 0.0;
    EAlembicSampleSelect Select = EAlembicSampleSelect::Floor;
};

enum class EAlembicXformOpType : uint8
{
    Scale     = 0,
    Translate = 1,
    Rotate    = 2,
    Matrix    = 3,
    RotateX   = 4,
    RotateY   = 5,
    RotateZ   = 6,
};

// A transform operation with its values: a vector for scale and translate, an axis and an angle in degrees for rotate, an angle for the
// single-axis rotations, or 16 values row by row for a matrix; the hint says what a writing application meant by it, such as a pivot
struct FAlembicXformOp
{
    EAlembicXformOpType Type   = EAlembicXformOpType::Translate;
    uint8               Hint   = 0;
    double              Values[16] = {};
};

// A transform: its operations, the first applied last, and their matrix for row vectors, as Alembic composes them; whether it inherits
// its parent's transform; and whether the writer marked it as never anything but the identity
struct FAlembicXform
{
    TArray<FAlembicXformOp> Ops;
    FDoubleMatrix           Matrix            = DoubleMatrix::MakeIdentity();
    bool                    bInherits         = true;
    bool                    bConstantIdentity = true;
};

enum class EAlembicVisibility : int8
{
    /** @brief The parent's visibility decides */
    Deferred = -1,
    Hidden   = 0,
    Visible  = 1,
};

// Whether a mesh's samples keep their topology and points, keep their topology, or change both, as Alembic judges it from its properties
enum class EAlembicTopologyVariance : uint8
{
    Constant      = 0,
    Homogeneous   = 1,
    Heterogeneous = 2,
};

struct FAlembicBounds
{
    double Min[3] = { 0.0, 0.0, 0.0 };
    double Max[3] = { 0.0, 0.0, 0.0 };
    bool   bValid = false;
};

// A geometry parameter's sample as floats: its scope, the floats per value, the values and, for an indexed one, the indices into them
struct FAlembicFloatParam
{
    bool                  bPresent = false;
    bool                  bIndexed = false;
    EAlembicGeometryScope Scope    = EAlembicGeometryScope::Constant;
    uint32                Extent   = 0;
    TArray<float>         Values;
    TArray<uint32>        Indices;
};

struct FAlembicPolyMesh
{
    /** @brief Three floats per point, the face corners' point indices, and the corners of each face */
    TArray<float> Positions;
    TArray<int32> FaceIndices;
    TArray<int32> FaceCounts;

    /** @brief Three floats per point, empty when not written */
    TArray<float> Velocities;

    FAlembicFloatParam UVs;
    FAlembicFloatParam Normals;
    FAlembicBounds     Bounds;
};

struct FAlembicSubD
{
    TArray<float> Positions;
    TArray<int32> FaceIndices;
    TArray<int32> FaceCounts;
    TArray<float> Velocities;

    /** @brief "catmull-clark" when not written, "loop" or "bilinear" */
    FString Scheme;

    /** @brief Creases as runs of point indices, a length per run and a sharpness per run or per edge; corners and their sharpness */
    TArray<int32> CreaseIndices;
    TArray<int32> CreaseLengths;
    TArray<float> CreaseSharpnesses;
    TArray<int32> CornerIndices;
    TArray<float> CornerSharpnesses;
    TArray<int32> Holes;

    /** @brief RenderMan's boundary rules: 0 none, 1 edges and corners, 2 edges only; and face-varying interpolation: 0 linear everywhere,
     *  1 corners and one more, 2 smooth everywhere, 3 linear boundaries; -1 when not written */
    int32 InterpolateBoundary            = -1;
    int32 FaceVaryingInterpolateBoundary = -1;
    int32 FaceVaryingPropagateCorners    = 0;

    FAlembicFloatParam UVs;
    FAlembicBounds     Bounds;
};

struct FAlembicFaceSet
{
    FString       Name;
    int32         Object = -1;
    TArray<int32> Faces;

    /** @brief Whether no face of the mesh is in two of its exclusive face sets */
    bool bExclusive = false;
};

enum class EAlembicCurveType : uint8
{
    Cubic         = 0,
    Linear        = 1,
    VariableOrder = 2,
};

enum class EAlembicCurveWrap : uint8
{
    NonPeriodic = 0,
    Periodic    = 1,
};

enum class EAlembicCurveBasis : uint8
{
    None       = 0,
    Bezier     = 1,
    BSpline    = 2,
    CatmullRom = 3,
    Hermite    = 4,
    Power      = 5,
};

struct FAlembicCurves
{
    TArray<float> Positions;
    TArray<int32> NumVertices;
    TArray<float> Velocities;

    EAlembicCurveType  Type  = EAlembicCurveType::Cubic;
    EAlembicCurveWrap  Wrap  = EAlembicCurveWrap::NonPeriodic;
    EAlembicCurveBasis Basis = EAlembicCurveBasis::None;

    /** @brief A variable-order curve's order per curve, its knots, and position weights per point, each empty when not written */
    TArray<uint8> Orders;
    TArray<float> Knots;
    TArray<float> Weights;

    FAlembicFloatParam Widths;
    FAlembicFloatParam UVs;
    FAlembicFloatParam Normals;
    FAlembicBounds     Bounds;
};

struct FAlembicPoints
{
    TArray<float>      Positions;
    TArray<uint64>     Ids;
    TArray<float>      Velocities;
    FAlembicFloatParam Widths;
    FAlembicBounds     Bounds;
};

struct FAlembicNuPatch
{
    /** @brief Three floats per control point, NumU by NumV of them with U varying fastest, the orders, the knots and the weights */
    TArray<float> Positions;
    int32         NumU   = 0;
    int32         NumV   = 0;
    int32         UOrder = 0;
    int32         VOrder = 0;
    TArray<float> UKnots;
    TArray<float> VKnots;
    TArray<float> Weights;
    TArray<float> Velocities;

    /** @brief Trim loops: the number of loops, curves per loop, and per curve its control points, order, knots, range and its U, V and
     *  W values */
    int32         NumTrimLoops = 0;
    TArray<int32> TrimNumCurves;
    TArray<int32> TrimNumVertices;
    TArray<int32> TrimOrders;
    TArray<float> TrimKnots;
    TArray<float> TrimMin;
    TArray<float> TrimMax;
    TArray<float> TrimU;
    TArray<float> TrimV;
    TArray<float> TrimW;

    FAlembicFloatParam UVs;
    FAlembicFloatParam Normals;
    FAlembicBounds     Bounds;
};

// A surface made into polygons: points, faces as counts and indices into them, and two floats of UV and three of normal per face corner,
// each empty when the surface doesn't give them; for a refined SubD, each face's face of the cage
struct FAlembicSurfaceMesh
{
    TArray<float>   Positions;
    TArray<int32>   FaceIndices;
    TArray<int32>   FaceCounts;
    TArray<float>   UVs;
    TArray<float>   Normals;
    TArray<int32>   BaseFaces;
    TArray<FString> Warnings;
};

// An operation on the film back: 't' translate and 's' scale of 2 values, 'm' a 3 by 3 matrix row by row, with its hint
struct FAlembicFilmBackOp
{
    CHAR_T  Type = 't';
    FString Hint;
    double  Values[9] = {};
};

// A camera as Alembic's camera keeps it: lengths in millimetres for the focal length and centimetres for the apertures and film offsets,
// clipping planes and focus distance in scene units, shutter times in seconds relative to the frame
struct FAlembicCamera
{
    double FocalLength          = 35.0;
    double HorizontalAperture   = 3.6;
    double HorizontalFilmOffset = 0.0;
    double VerticalAperture     = 2.4;
    double VerticalFilmOffset   = 0.0;
    double LensSqueezeRatio     = 1.0;
    double OverScanLeft         = 0.0;
    double OverScanRight        = 0.0;
    double OverScanTop          = 0.0;
    double OverScanBottom       = 0.0;
    double FStop                = 5.6;
    double FocusDistance        = 5.0;
    double ShutterOpen          = 0.0;
    double ShutterClose         = 0.020833333333333332;
    double NearClippingPlane    = 0.1;
    double FarClippingPlane     = 100000.0;

    TArray<FAlembicFilmBackOp> FilmBackOps;
};

// A light: Alembic keeps only its camera, its shader coming from a material the light has or is assigned
struct FAlembicLight
{
    bool           bHasCamera = false;
    FAlembicCamera Camera;
    FAlembicBounds ChildBounds;
};

// A shader a material defines: its target, such as "arnold" or "prman", its shader type, such as "surface" or "displacement", its name,
// and its parameters, each a property of the archive with a value of any type
struct FAlembicShader
{
    FString       Target;
    FString       ShaderType;
    FString       Name;
    TArray<int32> Parameters;
};

// A node of a material's shading network, with its parameters and, for each connected input, the node and output it's connected to
struct FAlembicMaterialNode
{
    FString         Name;
    FString         Target;
    FString         Type;
    TArray<int32>   Parameters;
    TArray<FString> Inputs;
    TArray<FString> ConnectedNodes;
    TArray<FString> ConnectedOutputs;
};

// A material as Alembic's material flattening combines one: the material compounds it's made of, strongest first, and the shaders, network
// nodes, network terminals and interface they define, each name and parameter taken from the strongest compound that has it
struct FAlembicMaterial
{
    TArray<int32>                Compounds;
    TArray<FAlembicShader>       Shaders;
    TArray<FAlembicMaterialNode> Nodes;

    /** @brief Each terminal, "target.shaderType", and the node and output it is */
    TArray<FString> Terminals;
    TArray<FString> TerminalNodes;
    TArray<FString> TerminalOutputs;

    /** @brief Each interface parameter, the node parameter it maps to, and its property among ".interfaceParams", or -1 */
    TArray<FString> Interface;
    TArray<FString> InterfaceNodes;
    TArray<FString> InterfaceNodeParameters;
    TArray<int32>   InterfaceParameters;
};

// A named collection of object paths
struct FAlembicCollection
{
    FString         Name;
    TArray<FString> Paths;
};

// Reading Alembic's schemas from an archive: each takes an object, which for an instance reads its source, and a sample selector
struct FORMATALEMBIC_API AlembicSchemas
{
    /** @brief An object's schema, an instance's its source's */
    NODISCARD static EAlembicSchema GetSchema(const FAlembicArchive& Archive, int32 Object);

    /** @brief The object an instance reads, following instances of instances, or the object itself */
    NODISCARD static int32 ResolveInstance(const FAlembicArchive& Archive, int32 Object);

    /** @brief The compound of an object's schema properties, such as ".xform" or ".geom", or -1 */
    NODISCARD static int32 GetSchemaCompound(const FAlembicArchive& Archive, int32 Object);

    /** @brief The sample of a property a selector picks */
    NODISCARD static uint32 GetSample(const FAlembicArchive& Archive, int32 Property, const FAlembicSampleSelector& Selector);

    /** @brief Whether a property's samples are all the same, as Alembic judges it */
    NODISCARD static bool IsConstant(const FAlembicArchive& Archive, int32 Property);

    /** @brief The matrix of transform operations, the first applied last, for row vectors */
    NODISCARD static FDoubleMatrix ComposeXformOps(const TArray<FAlembicXformOp>& Ops);

    static bool ReadXform(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicXform& OutXform, FString& OutError);

    /** @brief An object's transform in the archive's space: its transforms and its ancestors' up to one that doesn't inherit */
    static bool ComputeWorldTransform(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FDoubleMatrix& OutMatrix, FString& OutError);

    /** @brief An object's own visibility, an instance's its source's as Alembic reads it, deferred when not written; and whether it's
     *  visible: the nearest visibility that isn't deferred, its own or an ancestor's, isn't hidden */
    NODISCARD static EAlembicVisibility GetVisibility(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector);
    NODISCARD static bool IsVisible(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector);

    /** @brief A geometry's own bounds, ".selfBnds", or a transform's or the top object's bounds of its children, ".childBnds" */
    static bool ReadBounds(const FAlembicArchive& Archive, int32 Compound, const CHAR_T* Name, const FAlembicSampleSelector& Selector, FAlembicBounds& OutBounds, FString& OutError);

    /** @brief A geometry parameter's sample as floats; a missing parameter reads as not present */
    static bool ReadFloatParam(const FAlembicArchive& Archive, int32 Property, const FAlembicSampleSelector& Selector, FAlembicFloatParam& OutParam, FString& OutError);

    /** @brief A geometry's arbitrary parameters, such as colours, by name */
    static void GetArbitraryParams(const FAlembicArchive& Archive, int32 Object, TArray<FString>& OutNames, TArray<FAlembicGeomParam>& OutParams);

    NODISCARD static EAlembicTopologyVariance GetTopologyVariance(const FAlembicArchive& Archive, int32 Object);

    static bool ReadPolyMesh(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicPolyMesh& OutMesh, FString& OutError);
    static bool ReadSubD(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicSubD& OutSubD, FString& OutError);

    /** @brief A mesh's or SubD's face sets, its children of the face set schema */
    static bool ReadFaceSets(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, TArray<FAlembicFaceSet>& OutFaceSets, FString& OutError);

    /** @brief A SubD refined Levels times by its scheme with its creases, corners, holes, boundary rules and face-varying UVs, as OpenSubdiv
     *  refines it; boundary rules that weren't written are edges and corners, and corners and one more for UVs, as OpenUSD reads Alembic */
    static bool RefineSubD(const FAlembicSubD& SubD, int32 Levels, FAlembicSurfaceMesh& OutMesh, FString& OutError);

    /** @brief A NURBS patch tessellated with SegmentsPerSpan steps across each knot span and cut along its trim loops, as triangles
     *  counterclockwise in parameter space with normals and UVs per corner: its UV parameter blended per control point when it has one,
     *  else its parameters across their range. Knots of one more than the points and order make are read as Blender writes them, the
     *  order one higher and a knot added at each end */
    static bool TessellateNuPatch(const FAlembicNuPatch& Patch, int32 SegmentsPerSpan, FAlembicSurfaceMesh& OutMesh, FString& OutError);

    static bool ReadCurves(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicCurves& OutCurves, FString& OutError);
    static bool ReadPoints(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicPoints& OutPoints, FString& OutError);
    static bool ReadNuPatch(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicNuPatch& OutPatch, FString& OutError);

    static bool ReadLight(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicLight& OutLight, FString& OutError);

    /** @brief The path of the material an object is assigned, its ".material.assign", empty when it has none */
    NODISCARD static FString GetMaterialAssignment(const FAlembicArchive& Archive, int32 Object);

    /** @brief A material object flattened with the material objects above it, as Alembic flattens one */
    static bool ReadMaterial(const FAlembicArchive& Archive, int32 Object, FAlembicMaterial& OutMaterial, FString& OutError);

    /** @brief The material an object ends up with: its own ".material" first, then the material it's assigned and those above it; empty
     *  when it has neither */
    static bool ReadObjectMaterial(const FAlembicArchive& Archive, int32 Object, FAlembicMaterial& OutMaterial, FString& OutError);

    /** @brief A material's shader for a target and shader type, or nullptr */
    NODISCARD static const FAlembicShader* FindShader(const FAlembicMaterial& Material, const FString& Target, const FString& ShaderType);

    /** @brief A shader's parameter by name, or -1 */
    NODISCARD static int32 FindParameter(const FAlembicArchive& Archive, const FAlembicShader& Shader, const FString& Name);

    static bool ReadCollections(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, TArray<FAlembicCollection>& OutCollections, FString& OutError);

    /** @brief A camera, or a light's camera, from a compound holding ".core" and its film back */
    static bool ReadCamera(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicCamera& OutCamera, FString& OutError);
    static bool ReadCameraCompound(const FAlembicArchive& Archive, int32 Compound, const FAlembicSampleSelector& Selector, FAlembicCamera& OutCamera, FString& OutError);
};
