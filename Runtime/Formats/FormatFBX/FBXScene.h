#pragma once
#include "Core/Containers/Map.h"
#include "Core/Math/DoubleMatrix.h"
#include "FormatFBX/FBX.h"

// A property as Properties70, or version 6's Properties60, holds it: its name, type, label and flags, and its values, which are the
// document's properties of its node from FirstValue on
struct FFBXPropertyValue
{
    FString Name;
    FString Type;
    FString Label;
    FString Flags;
    int32   Node       = -1;
    int32   FirstValue = 0;
    int32   NumValues  = 0;
};

// The objects a connection joins, by index, with the property of the parent an "OP" or "PP" connection targets and the property of the
// child a "PO" or "PP" one starts from
struct FFBXConnection
{
    int32   Child  = -1;
    int32   Parent = -1;
    FString ParentProperty;
    FString ChildProperty;
};

struct FFBXObject
{
    /** @brief Its identifier, which version 6 doesn't write, so a version 6 object's is its index */
    int64   Id = 0;

    /** @brief Its name without the class: "Cube" from "Cube\x00\x01Model" or "Model::Cube" */
    FString Name;

    /** @brief Its node's name, such as "Model" or "Geometry", and its sub-class, such as "Mesh" or "LimbNode" */
    FString Class;
    FString SubClass;

    /** @brief Its node in the document, or -1 for the scene's root */
    int32 Node = -1;

    /** @brief The Definitions template its properties fall back on, or -1 */
    int32 Template = -1;

    TArray<FFBXPropertyValue> Properties;

    /** @brief The connections that join it to its parents, and to its children */
    TArray<int32> ParentConnections;
    TArray<int32> ChildConnections;
};

enum class EFBXInheritType : uint8
{
    /** @brief As FbxTransform::EInheritType: the parent's scale after the child's rotation, in the parent's space, or not at all */
    RrSs = 0,
    RSrs = 1,
    Rrs  = 2,
};

enum class EFBXRotationOrder : uint8
{
    /** @brief The axes in the order they're applied; spheric XYZ is applied as XYZ */
    XYZ        = 0,
    XZY        = 1,
    YZX        = 2,
    YXZ        = 3,
    ZXY        = 4,
    ZYX        = 5,
    SphericXYZ = 6,
};

// A model's transform as FbxNode keeps it, angles in degrees
struct FFBXTransform
{
    double Translation[3]          = { 0.0, 0.0, 0.0 };
    double Rotation[3]             = { 0.0, 0.0, 0.0 };
    double Scaling[3]              = { 1.0, 1.0, 1.0 };
    double PreRotation[3]          = { 0.0, 0.0, 0.0 };
    double PostRotation[3]         = { 0.0, 0.0, 0.0 };
    double RotationOffset[3]       = { 0.0, 0.0, 0.0 };
    double RotationPivot[3]        = { 0.0, 0.0, 0.0 };
    double ScalingOffset[3]        = { 0.0, 0.0, 0.0 };
    double ScalingPivot[3]         = { 0.0, 0.0, 0.0 };
    double GeometricTranslation[3] = { 0.0, 0.0, 0.0 };
    double GeometricRotation[3]    = { 0.0, 0.0, 0.0 };
    double GeometricScaling[3]     = { 1.0, 1.0, 1.0 };

    EFBXRotationOrder RotationOrder = EFBXRotationOrder::XYZ;
    EFBXInheritType   InheritType   = EFBXInheritType::RrSs;
};

enum class EFBXMapping : uint8
{
    /** @brief What a layer element gives a value to: none, each polygon vertex, control point, polygon or edge, or everything alike */
    None            = 0,
    ByPolygonVertex = 1,
    ByControlPoint  = 2,
    ByPolygon       = 3,
    ByEdge          = 4,
    AllSame         = 5,
};

enum class EFBXReference : uint8
{
    /** @brief Values one an item, or indices one an item into the values; the old "Index" reads as IndexToDirect */
    Direct        = 0,
    IndexToDirect = 1,
};

// A mesh's layer element as its LayerElement node holds it: normals, UVs, colours, materials, smoothing and the rest
struct FFBXLayerElement
{
    /** @brief Its node's name, such as "LayerElementUV", the index layers know it by, and its own name */
    FString Type;
    int32   TypedIndex = 0;
    FString Name;

    EFBXMapping   Mapping   = EFBXMapping::None;
    EFBXReference Reference = EFBXReference::Direct;

    /** @brief The values, NumComponents each, the indices into them for IndexToDirect, and weights one a value when it has them */
    int32          NumComponents = 1;
    TArray<double> Values;
    TArray<int32>  Indices;
    TArray<double> Weights;
};

struct FFBXLayerEntry
{
    FString Type;
    int32   TypedIndex = 0;
};

// A Layer node: which elements make up one layer of the mesh
struct FFBXLayer
{
    int32                  Index = 0;
    TArray<FFBXLayerEntry> Elements;
};

struct FFBXMesh
{
    /** @brief The control points, three numbers each */
    TArray<double> Points;

    /** @brief Each polygon vertex's control point, and where each polygon's vertices start, with the count of them at the end */
    TArray<int32> PolygonVertices;
    TArray<int32> PolygonStarts;

    /** @brief Each edge as the polygon vertex it starts from, running to the next vertex of the polygon */
    TArray<int32> Edges;

    TArray<FFBXLayerElement> Elements;
    TArray<FFBXLayer>        Layers;

    /** @brief The layer elements left out because they're damaged, each with what's wrong with it */
    TArray<FString> UnreadElements;
};

// A blend shape's target: the control points it moves, by how much, and their normals' offsets when it has them
struct FFBXShape
{
    TArray<int32>  Indices;
    TArray<double> Offsets;
    TArray<double> Normals;
};

// A Line geometry: its points, and runs of them, each ended where PointsIndex marks an index as the last of its run
struct FFBXLine
{
    TArray<double> Points;
    TArray<int32>  PointIndices;
    TArray<int32>  RunStarts;
};

struct FFBXNurbsCurve
{
    int32   Order     = 4;
    int32   Dimension = 3;
    FString Form;
    bool    bRational = false;

    /** @brief The control points, four numbers each with the weight last, and the knots */
    TArray<double> Points;
    TArray<double> Knots;
};

struct FFBXNurbsSurface
{
    int32   OrderU = 4;
    int32   OrderV = 4;
    int32   CountU = 0;
    int32   CountV = 0;
    int32   StepU  = 4;
    int32   StepV  = 4;
    FString FormU;
    FString FormV;
    bool    bFlipNormals = false;

    /** @brief The control points, U fastest, four numbers each with the weight last, and the knots along U and V */
    TArray<double> Points;
    TArray<double> KnotsU;
    TArray<double> KnotsV;
};

// A texture, layered texture or procedural texture connected to a property of a material or another object
struct FFBXTextureLink
{
    int32   Texture = -1;
    FString Property;
};

// A Texture object as FbxFileTexture keeps it, its video when it has one, and how it lays on its UVs
struct FFBXTexture
{
    FString FileName;
    FString RelativeFileName;
    FString Media;
    FString TextureName;
    FString UVSet;

    /** @brief FbxTexture::EWrapMode: 0 repeats, 1 clamps */
    int32 WrapU = 0;
    int32 WrapV = 0;

    /** @brief The UV transform in its parts, rotation in degrees about Z, and its pivots */
    double Translation[3]   = { 0.0, 0.0, 0.0 };
    double Rotation[3]      = { 0.0, 0.0, 0.0 };
    double Scaling[3]       = { 1.0, 1.0, 1.0 };
    double RotationPivot[3] = { 0.0, 0.0, 0.0 };
    double ScalingPivot[3]  = { 0.0, 0.0, 0.0 };
    bool   bSwapUV          = false;

    /** @brief FbxTexture::EAlphaSource, whether colours are premultiplied, FbxTexture::EBlendMode, and the material's own colour used under it */
    int32 AlphaSource       = 2;
    bool  bPremultiplied    = true;
    int32 BlendMode         = 1;
    bool  bUseMaterial      = false;
    bool  bUseMipMap        = false;

    /** @brief Pixels cropped off its left, right, top and bottom */
    int32 Cropping[4] = { 0, 0, 0, 0 };

    /** @brief The Video object holding its image, or -1 */
    int32 Video = -1;
};

struct FFBXVideo
{
    FString FileName;
    FString RelativeFileName;
    FString Type;
    bool    bUseMipMap  = false;
    bool    bHasContent = false;
};

// A LayeredTexture: its layers bottom first with each one's FbxLayeredTexture::EBlendMode and alpha
struct FFBXLayeredTexture
{
    TArray<int32>  Layers;
    TArray<int32>  BlendModes;
    TArray<double> Alphas;
};

enum class EFBXLinkMode : uint8
{
    /** @brief FbxCluster::ELinkMode: weights normalized to one, added on top, or making up the whole with the rest staying put */
    Normalize = 0,
    Additive  = 1,
    TotalOne  = 2,
};

// A skin's cluster: the bone model it follows, the control points it moves and how much, and the matrices that bind them
struct FFBXCluster
{
    int32          Model = -1;
    EFBXLinkMode   Mode  = EFBXLinkMode::Normalize;
    TArray<int32>  Indices;
    TArray<double> Weights;

    /** @brief The mesh's transform in the bone's space and the bone's in the world when bound, so the mesh's in the world is their product,
     * and the associate model's for additive clusters, for row vectors */
    FDoubleMatrix Transform;
    FDoubleMatrix TransformLink;
    FDoubleMatrix TransformAssociateModel;
    bool          bAssociateModel = false;
};

struct FFBXSkin
{
    /** @brief FbxSkin::EType as text: "Linear", "Rigid", "DualQuaternion" or "Blend", with the blend's per point weights between them */
    FString        SkinningType;
    double         Accuracy = 50.0;
    TArray<int32>  Clusters;
    TArray<int32>  BlendIndices;
    TArray<double> BlendWeights;
};

// A blend shape channel: its weight in percent, its shapes from the first in-between to the full target, and the weight each is full at,
// as written: Blender writes one full weight for each point its shape moves rather than one a shape, and version 6 none
struct FFBXBlendShapeChannel
{
    double         DeformPercent = 0.0;
    TArray<int32>  Shapes;
    TArray<double> FullWeights;
};

struct FFBXPoseNode
{
    int32         Model  = -1;
    FDoubleMatrix Matrix;
    bool          bLocal = false;
};

// A bind or rest pose: each model's matrix, for row vectors, in the scene's space unless marked local
struct FFBXPose
{
    FString              Type;
    TArray<FFBXPoseNode> Nodes;
};

struct FFBXAnimationStack
{
    /** @brief Its span in the file's time units, local and reference */
    int64 LocalStart     = 0;
    int64 LocalStop      = 0;
    int64 ReferenceStart = 0;
    int64 ReferenceStop  = 0;

    /** @brief Its layers, bottom first */
    TArray<int32> Layers;
};

struct FFBXAnimationLayer
{
    double        Weight    = 100.0;
    bool          bMute     = false;
    bool          bSolo     = false;
    bool          bLock     = false;
    int32         BlendMode = 0;
    int32         RotationAccumulation = 0;
    int32         ScaleAccumulation    = 0;
    TArray<int32> CurveNodes;
};

struct FFBXCurveChannel
{
    FString Name;
    double  Default = 0.0;
    int32   Curve   = -1;
};

// A curve node: the object property it animates, and its channels, such as "d|X", each with a default and maybe a curve
struct FFBXCurveNode
{
    int32                    Target = -1;
    FString                  Property;
    TArray<FFBXCurveChannel> Channels;
};

struct FFBXCurveKey
{
    /** @brief Its time in the file's units, its value, its FbxAnimCurveDef flags, and its right and next left slopes and weights */
    int64  Time  = 0;
    double Value = 0.0;
    uint32 Flags = 0;
    double RightSlope      = 0.0;
    double NextLeftSlope   = 0.0;
    double RightWeight     = 1.0 / 3.0;
    double NextLeftWeight  = 1.0 / 3.0;
};

struct FFBXExtrapolation
{
    /** @brief 'C' constant, 'R' repetition, 'M' mirror repetition or 'K' keep slope, and how many times it repeats, -1 for always */
    CHAR_T Type       = 'C';
    int32  Repetition = -1;
};

struct FFBXCurve
{
    double              Default = 0.0;
    TArray<FFBXCurveKey> Keys;
    FFBXExtrapolation   PreExtrapolation;
    FFBXExtrapolation   PostExtrapolation;
};

// A constraint: what it constrains, from what, and how much
struct FFBXConstraint
{
    FString       Type;
    int32         Constrained = -1;
    TArray<int32> Sources;
    int32         WorldUpObject = -1;
    double        Weight  = 100.0;
    bool          bActive = true;
};

// A selection set's member: an object, and the vertices, edges and polygons of it that are selected when only some are
struct FFBXSelectionNode
{
    int32         Object = -1;
    TArray<int32> Vertices;
    TArray<int32> Edges;
    TArray<int32> Polygons;
};

struct FFBXGlobalSettings
{
    /** @brief The axes as 0 for X, 1 for Y and 2 for Z, each with a sign of 1 or -1, and the axes the file was authored with */
    int32 UpAxis             = 1;
    int32 UpAxisSign         = 1;
    int32 FrontAxis          = 2;
    int32 FrontAxisSign      = 1;
    int32 CoordAxis          = 0;
    int32 CoordAxisSign      = 1;
    int32 OriginalUpAxis     = -1;
    int32 OriginalUpAxisSign = 1;

    /** @brief Centimetres in a unit of the file, and of the file it was made from */
    double UnitScaleFactor         = 1.0;
    double OriginalUnitScaleFactor = 1.0;

    /** @brief FbxTime::EMode, the frames a second it gives, and the time span in the file's time units */
    int32  TimeMode        = 0;
    double CustomFrameRate = -1.0;
    double FrameRate       = 30.0;
    int64  TimeSpanStart   = 0;
    int64  TimeSpanStop    = 0;
    FString DefaultCamera;
};

// An FBX document as the objects it describes: their properties with Definitions templates as defaults, the connections between them,
// the global settings, and models' transforms. Version 6's objects, named rather than numbered and with a mesh's geometry and shapes
// inside its model, are read into the same objects, a mesh model getting a Geometry object of its own and its textures its materials'
class FORMATFBX_API FFBXScene : public FNonCopyable
{
public:
    /** @brief A model's transform from its parent's, without its geometric transform, as FBX composes it for row vectors */
    NODISCARD static FDoubleMatrix ComputeLocalTransform(const FFBXTransform& Transform);

    /** @brief A model's transform to the scene's space from its parent's, for a model that has one, its inherit type honoured */
    NODISCARD static FDoubleMatrix ComputeWorldTransform(const FDoubleMatrix& ParentWorld, const FFBXTransform& ParentTransform, const FFBXTransform& Transform);

    /** @brief The geometric transform, which places a model's geometry but not its children */
    NODISCARD static FDoubleMatrix ComputeGeometricTransform(const FFBXTransform& Transform);

    /**
     * @brief A layer element's values for each item Target counts, NumComponents an item: a value given for a control point or a polygon
     * reaches each of its polygon vertices, and AllSame reaches everything; false with the reason where the element can't give them
     */
    static bool ResolveElement(const FFBXMesh& Mesh, const FFBXLayerElement& Element, EFBXMapping Target, TArray<double>& OutValues, FString& OutError);

    /** @brief The control points an edge joins: its polygon vertex's, and the next one's in the polygon */
    static void GetEdgePoints(const FFBXMesh& Mesh, int32 Edge, int32& OutFirst, int32& OutSecond);

    /**
     * @brief A curve's value at Time in the file's units as FbxAnimCurve evaluates it: constant, linear or cubic between keys, the cubic a
     * Bezier through each key's slopes and weights, and before the first key and after the last as its extrapolation says
     */
    NODISCARD static double EvaluateCurve(const FFBXCurve& Curve, int64 Time, int64 TimeUnitsPerSecond);

    FFBXScene();
    ~FFBXScene();

    /** @brief Read a document's objects, which the scene keeps reading from; false with the reason for one that isn't a scene, or is older than version 6 */
    bool Read(const FFBXDocument& InDocument, FString& OutError);

    /** @return Returns the object with an identifier, or -1 */
    NODISCARD int32 FindObject(int64 Id) const;

    /** @return Returns a property of an object, its own or else its template's, or nullptr */
    NODISCARD const FFBXPropertyValue* FindProperty(const FFBXObject& Object, const CHAR_T* Name) const;

    /** @brief A property's value, or Default when the object and its template don't have it or it isn't a number */
    NODISCARD double GetNumber(const FFBXObject& Object, const CHAR_T* Name, double Default) const;
    NODISCARD int64 GetInteger(const FFBXObject& Object, const CHAR_T* Name, int64 Default) const;
    NODISCARD FString GetString(const FFBXObject& Object, const CHAR_T* Name, const CHAR_T* Default) const;

    /** @brief A property's first three values; false, leaving them, when there aren't three */
    bool GetVector(const FFBXObject& Object, const CHAR_T* Name, double (&InOutValues)[3]) const;

    /** @brief A value of a property, its Index-th */
    NODISCARD double GetValueNumber(const FFBXPropertyValue& Property, int32 Index) const;
    NODISCARD int64 GetValueInteger(const FFBXPropertyValue& Property, int32 Index) const;
    NODISCARD FString GetValueString(const FFBXPropertyValue& Property, int32 Index) const;

    /** @brief The objects connected below an object, of a class when Class isn't null, through a parent property when Property isn't null */
    void GetChildren(int32 Object, const CHAR_T* Class, const CHAR_T* Property, TArray<int32>& OutChildren) const;

    /** @brief The objects an object is connected below, of a class when Class isn't null */
    void GetParents(int32 Object, const CHAR_T* Class, TArray<int32>& OutParents) const;

    /** @return Returns the model a model hangs from, 0 for the root, or -1 for an object that isn't a model or hangs from none */
    NODISCARD int32 GetParentModel(int32 Object) const;

    /** @brief A model's transform components from its properties, those that RotationActive switches off left out when it's off */
    NODISCARD FFBXTransform GetTransform(const FFBXObject& Model) const;

    /** @brief A model's transform to the scene's space as FbxNode::EvaluateGlobalTransform computes it at rest, its inherit type honoured */
    NODISCARD FDoubleMatrix ComputeWorldTransform(int32 Model) const;

    /** @brief Whether a model shows: its Visibility over a half, and its parent's too when it inherits visibility */
    NODISCARD bool IsVisible(int32 Model) const;

    /**
     * @brief A mesh geometry: its points, polygons, edges and layer elements; false with the reason when they don't fit together.
     * Elements, when given, names the layer elements to read, such as "LayerElementNormal", and the rest are left out, with the edges
     * that only elements mapped by edge refer to
     */
    bool ReadMesh(int32 Geometry, FFBXMesh& OutMesh, FString& OutError, const TArray<FString>* Elements = nullptr) const;

    /** @brief A shape geometry, a blend shape's target; false with the reason when its arrays don't fit together */
    bool ReadShape(int32 Geometry, FFBXShape& OutShape, FString& OutError) const;

    /** @brief A Line geometry; false with the reason when an index lies past its points */
    bool ReadLine(int32 Geometry, FFBXLine& OutLine, FString& OutError) const;

    /** @brief A NurbsCurve geometry; false with the reason when its points and knots don't fit its order */
    bool ReadNurbsCurve(int32 Geometry, FFBXNurbsCurve& OutCurve, FString& OutError) const;

    /** @brief A NurbsSurface, or version 6's Nurbs, geometry; false with the reason when its points and knots don't fit */
    bool ReadNurbsSurface(int32 Geometry, FFBXNurbsSurface& OutSurface, FString& OutError) const;

    /** @brief The textures connected to an object's properties, such as a material's "DiffuseColor" or "Maya|baseColor", in file order */
    void GetTextureLinks(int32 Object, TArray<FFBXTextureLink>& OutLinks) const;

    /** @brief The properties of an object in a compound, such as "Maya" for "Maya|baseColor", its own and its template's */
    void GetCompoundProperties(const FFBXObject& Object, const FString& Compound, TArray<const FFBXPropertyValue*>& OutProperties) const;

    /** @brief A material's shading model, as its ShadingModel node gives it, lower case */
    NODISCARD FString GetShadingModel(int32 Material) const;

    NODISCARD FFBXTexture ReadTexture(int32 Texture) const;
    NODISCARD FFBXVideo ReadVideo(int32 Video) const;
    NODISCARD FFBXLayeredTexture ReadLayeredTexture(int32 Texture) const;

    /** @brief The image a Video embeds, raw in binary files and in base64 in ASCII ones; false when it embeds none */
    bool ReadVideoContent(int32 Video, TArray64<uint8>& OutBytes) const;

    /** @brief The deformers of a sub-class, such as "Skin" or "BlendShape", connected to a geometry */
    void GetDeformers(int32 Geometry, const CHAR_T* SubClass, TArray<int32>& OutDeformers) const;

    bool ReadSkin(int32 Skin, FFBXSkin& OutSkin, FString& OutError) const;
    bool ReadCluster(int32 Cluster, FFBXCluster& OutCluster, FString& OutError) const;

    /** @brief A blend shape's channels in connection order */
    void GetBlendShapeChannels(int32 BlendShape, TArray<int32>& OutChannels) const;
    NODISCARD FFBXBlendShapeChannel ReadBlendShapeChannel(int32 Channel) const;

    /** @brief The Pose objects, bind and rest, and one of them */
    void GetPoses(TArray<int32>& OutPoses) const;
    bool ReadPose(int32 Pose, FFBXPose& OutPose, FString& OutError) const;

    /** @brief The animation stacks, a version 6 file's takes among them */
    void GetAnimationStacks(TArray<int32>& OutStacks) const;
    NODISCARD FFBXAnimationStack ReadAnimationStack(int32 Stack) const;
    NODISCARD FFBXAnimationLayer ReadAnimationLayer(int32 Layer) const;
    NODISCARD FFBXCurveNode ReadCurveNode(int32 CurveNode) const;
    bool ReadCurve(int32 Curve, FFBXCurve& OutCurve, FString& OutError) const;

    NODISCARD FFBXConstraint ReadConstraint(int32 Constraint) const;

    /** @brief The objects in a collection or display layer, and the members of a selection set */
    void GetCollectionMembers(int32 Collection, TArray<int32>& OutMembers) const;
    void ReadSelectionSet(int32 SelectionSet, TArray<FFBXSelectionNode>& OutNodes) const;

    NODISCARD FORCEINLINE const FFBXDocument& GetDocument() const
    {
        return *Document;
    }

    NODISCARD FORCEINLINE int32 GetNumObjects() const
    {
        return Objects.Size();
    }

    /** @brief Object 0 is the scene's root, the "RootNode" model, with identifier 0 */
    NODISCARD FORCEINLINE const FFBXObject& GetObjectAt(int32 Index) const
    {
        return Objects[Index];
    }

    NODISCARD FORCEINLINE const TArray<FFBXConnection>& GetConnections() const
    {
        return Connections;
    }

    NODISCARD FORCEINLINE const FFBXGlobalSettings& GetGlobalSettings() const
    {
        return GlobalSettings;
    }

    /** @brief The file's time units in a second: 46186158000, or 141120000 from version 8000 and for 7700 files that opt into it */
    NODISCARD FORCEINLINE int64 GetTimeUnitsPerSecond() const
    {
        return TimeUnitsPerSecond;
    }

    /** @brief What was read in a way the file may not mean, such as a connection to an object it doesn't have */
    NODISCARD FORCEINLINE const TArray<FString>& GetWarnings() const
    {
        return Warnings;
    }

private:
    void ReadProperties(int32 Node, TArray<FFBXPropertyValue>& OutProperties) const;
    bool ReadDoubles(int32 Node, const CHAR_T* Name, TArray<double>& OutValues) const;
    bool ReadInts(int32 Node, const CHAR_T* Name, TArray<int32>& OutValues) const;
    FString ReadText(int32 Node, const CHAR_T* Name, int32 Index) const;
    void ReadTemplates();
    void ReadObjects();
    void ReadConnections();
    void BreakModelCircles();
    void LinkModelTextures();
    void ReadGlobalSettings();
    void ReadTimeUnits();
    void ReadTakes();
    bool ReadMatrix(int32 Node, const CHAR_T* Name, FDoubleMatrix& OutMatrix) const;
    int32 FindTemplate(const FFBXObject& Object) const;
    int32 AddObject(int64 Id, const FString& FullName, const FString& SubClass, const FString& Class, int32 Node);
    int32 AddHeldObject(const FString& Name, const FString& SubClass, const CHAR_T* Class, int32 Node);
    void AddHeldShapes(int32 Holder, int32 Geometry);
    int32 FindShapeChannel(int32 Holder, const FString& Name) const;
    int32 FindParentConnection(int32 Model) const;
    int32 FindObjectByName(const FString& FullName) const;
    void Connect(int32 Child, int32 Parent, const FString& ChildProperty, const FString& ParentProperty);

    struct FTemplate
    {
        FString                   ObjectType;
        FString                   Name;
        TArray<FFBXPropertyValue> Properties;
    };

    const FFBXDocument*     Document = nullptr;
    TArray<FFBXObject>      Objects;
    TMap<int64, int32>      ObjectIndices;
    TMap<FString, int32>    ObjectNames;
    TArray<FFBXConnection>  Connections;
    TArray<FTemplate>       Templates;

    /** @brief The Geometry object of each version 6 model that holds a mesh, and of each version 7 geometry that holds shapes, itself */
    TMap<int32, int32>      HeldGeometries;
    FFBXGlobalSettings      GlobalSettings;
    int64                   TimeUnitsPerSecond = 46186158000;
    TArray<FString>         Warnings;
};
