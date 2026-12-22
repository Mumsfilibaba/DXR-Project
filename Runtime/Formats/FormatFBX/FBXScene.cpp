#include "Core/Math/Math.h"
#include "FormatFBX/FBXScene.h"

#include <cmath>

// The FBX SDK's object model as its documentation describes it: properties falling back on the Definitions templates of their object's
// type, objects joined by "OO" and property connections, and a node's transform composed as
//   World = ParentWorld * T * Roff * Rp * Rpre * R * Rpost^-1 * Rp^-1 * Soff * Sp * S * Sp^-1
// for column vectors, the rotation in its order and the pre- and post-rotations in XYZ, with the inherit type deciding how a parent's
// scale reaches its children (FbxTransform::EInheritType)

static constexpr double DegreesToRadians      = 3.14159265358979323846 / 180.0;
static constexpr int64  TimeUnitsVersion7     = 46186158000;
static constexpr int64  TimeUnitsVersion8     = 141120000;
static constexpr int64  TimeCodeHeaderVersion = 1004;
static constexpr uint32 Version8              = 8000;
static constexpr uint32 Version7              = 7000;
static constexpr uint32 Version6              = 6000;

// FbxTime::EMode's frames a second, by mode; 0 is the default mode and 14 the custom rate
static constexpr double FrameRates[] =
{
    30.0, 120.0, 100.0, 60.0, 50.0, 48.0, 30.0, 30.0, 30.0 / 1.001, 30.0 / 1.001, 25.0, 24.0, 1000.0, 24.0 / 1.001, -1.0, 96.0, 72.0, 60.0 / 1.001, 120.0 / 1.001,
};

// The Definitions template an object's class and sub-class take, as the FBX SDK names its classes
static constexpr const CHAR_T* TemplateNames[][3] =
{
    { TEXT("Model"),              nullptr,                      TEXT("FbxNode") },
    { TEXT("Geometry"),           TEXT("Mesh"),                 TEXT("FbxMesh") },
    { TEXT("Geometry"),           TEXT("Shape"),                TEXT("FbxShape") },
    { TEXT("Geometry"),           TEXT("NurbsCurve"),           TEXT("FbxNurbsCurve") },
    { TEXT("Geometry"),           TEXT("NurbsSurface"),         TEXT("FbxNurbsSurface") },
    { TEXT("Geometry"),           TEXT("Nurbs"),                TEXT("FbxNurbs") },
    { TEXT("Geometry"),           TEXT("Line"),                 TEXT("FbxLine") },
    { TEXT("Geometry"),           TEXT("Patch"),                TEXT("FbxPatch") },
    { TEXT("Geometry"),           TEXT("TrimNurbsSurface"),     TEXT("FbxTrimNurbsSurface") },
    { TEXT("Geometry"),           TEXT("Boundary"),             TEXT("FbxBoundary") },
    { TEXT("Texture"),            nullptr,                      TEXT("FbxFileTexture") },
    { TEXT("LayeredTexture"),     nullptr,                      TEXT("FbxLayeredTexture") },
    { TEXT("ProceduralTexture"),  nullptr,                      TEXT("FbxProceduralTexture") },
    { TEXT("Video"),              nullptr,                      TEXT("FbxVideo") },
    { TEXT("NodeAttribute"),      TEXT("Camera"),               TEXT("FbxCamera") },
    { TEXT("NodeAttribute"),      TEXT("CameraStereo"),         TEXT("FbxCameraStereo") },
    { TEXT("NodeAttribute"),      TEXT("CameraSwitcher"),       TEXT("FbxCameraSwitcher") },
    { TEXT("NodeAttribute"),      TEXT("Light"),                TEXT("FbxLight") },
    { TEXT("NodeAttribute"),      TEXT("Null"),                 TEXT("FbxNull") },
    { TEXT("NodeAttribute"),      TEXT("Marker"),               TEXT("FbxMarker") },
    { TEXT("NodeAttribute"),      TEXT("LimbNode"),             TEXT("FbxSkeleton") },
    { TEXT("NodeAttribute"),      TEXT("Limb"),                 TEXT("FbxSkeleton") },
    { TEXT("NodeAttribute"),      TEXT("Root"),                 TEXT("FbxSkeleton") },
    { TEXT("Deformer"),           TEXT("Skin"),                 TEXT("FbxSkin") },
    { TEXT("Deformer"),           TEXT("BlendShape"),           TEXT("FbxBlendShape") },
    { TEXT("Deformer"),           TEXT("VertexCacheDeformer"),  TEXT("FbxVertexCacheDeformer") },
    { TEXT("SubDeformer"),        TEXT("Cluster"),              TEXT("FbxCluster") },
    { TEXT("SubDeformer"),        TEXT("BlendShapeChannel"),    TEXT("FbxBlendShapeChannel") },
    { TEXT("AnimationStack"),     nullptr,                      TEXT("FbxAnimStack") },
    { TEXT("AnimationLayer"),     nullptr,                      TEXT("FbxAnimLayer") },
    { TEXT("AnimationCurveNode"), nullptr,                      TEXT("FbxAnimCurveNode") },
    { TEXT("Pose"),               nullptr,                      TEXT("FbxPose") },
    { TEXT("Constraint"),         TEXT("Position From Positions"), TEXT("FbxConstraintPosition") },
    { TEXT("Constraint"),         TEXT("Rotation From Rotations"), TEXT("FbxConstraintRotation") },
    { TEXT("Constraint"),         TEXT("Scale From Scales"),    TEXT("FbxConstraintScale") },
    { TEXT("Constraint"),         TEXT("Parent-Child"),         TEXT("FbxConstraintParent") },
    { TEXT("Constraint"),         TEXT("Aim"),                  TEXT("FbxConstraintAim") },
    { TEXT("Constraint"),         TEXT("Single Chain IK"),      TEXT("FbxConstraintSingleChainIK") },
    { TEXT("CollectionExclusive"), nullptr,                     TEXT("FbxDisplayLayer") },
    { TEXT("Collection"),         nullptr,                      TEXT("FbxCollection") },
    { TEXT("SelectionSet"),       nullptr,                      TEXT("FbxSelectionSet") },
    { TEXT("SelectionNode"),      nullptr,                      TEXT("FbxSelectionNode") },
    { TEXT("Implementation"),     nullptr,                      TEXT("FbxImplementation") },
    { TEXT("BindingTable"),       nullptr,                      TEXT("FbxBindingTable") },
};

// The nodes of a version 6 model that hold its geometry
static constexpr const CHAR_T* GeometryNodes[] = { TEXT("Vertices"), TEXT("PolygonVertexIndex"), TEXT("Points"), TEXT("KnotVector"), TEXT("KnotVectorU") };

// The properties of a material a version 6 texture element may name without its "Color"
static constexpr const CHAR_T* ColorNames[] = { TEXT("Diffuse"), TEXT("Emissive"), TEXT("Ambient"), TEXT("Specular"), TEXT("Transparent"), TEXT("Reflection") };

// The property of a material a version 6 mesh's textures are for by their layer element's name: the diffuse colour for LayerElementTexture,
// and the one named in LayerElementEmissive_Textures and its like; empty for another element
static FString GetTextureProperty(const FString& Element)
{
    static constexpr int32 PrefixLength = 12;
    static constexpr int32 SuffixLength = 8;
    if (Element == TEXT("LayerElementTexture"))
    {
        return FString(TEXT("DiffuseColor"));
    }

    if (Element.Length() <= PrefixLength + SuffixLength || !Element.StartsWith(TEXT("LayerElement")) || !Element.EndsWith(TEXT("Textures")))
    {
        return FString();
    }

    FString Property = Element.SubString(PrefixLength, Element.Length() - PrefixLength - SuffixLength);
    Property = Property.EndsWith(TEXT("_")) ? Property.SubString(0, Property.Length() - 1) : Property;
    for (const CHAR_T* Color : ColorNames)
    {
        if (Property == Color)
        {
            return Property + TEXT("Color");
        }
    }

    return Property == TEXT("Shininess") ? FString(TEXT("ShininessExponent")) : Property;
}

// "Name\x00\x01Class" as binary files write an object's name, or "Class::Name" as ASCII ones do
static FString StripClass(const FString& FullName)
{
    for (int32 Index = 0; Index + 1 < FullName.Length(); ++Index)
    {
        if (FullName[Index] == 0 && FullName[Index + 1] == 1)
        {
            return FullName.SubString(0, Index);
        }
    }

    const int32 Separator = FullName.IsEmpty() ? -1 : FullName.Find(TEXT("::"));
    return Separator >= 0 && Separator + 2 <= FullName.Length() ? FullName.SubString(Separator + 2, FullName.Length() - Separator - 2) : FullName;
}

static FDoubleMatrix MakeTranslation(const double (&Translation)[3])
{
    FDoubleMatrix Result = DoubleMatrix::MakeIdentity();
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        Result.M[Axis][3] = Translation[Axis];
    }

    return Result;
}

static FDoubleMatrix MakeScaling(const double (&Scaling)[3])
{
    FDoubleMatrix Result = DoubleMatrix::MakeIdentity();
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        Result.M[Axis][Axis] = Scaling[Axis];
    }

    return Result;
}

static FDoubleMatrix MakeAxisRotation(int32 Axis, double Degrees)
{
    const double Cosine = std::cos(Degrees * DegreesToRadians);
    const double Sine   = std::sin(Degrees * DegreesToRadians);
    const int32  First  = (Axis + 1) % 3;
    const int32  Second = (Axis + 2) % 3;
    FDoubleMatrix Result = DoubleMatrix::MakeIdentity();
    Result.M[First][First]   = Cosine;
    Result.M[First][Second]  = -Sine;
    Result.M[Second][First]  = Sine;
    Result.M[Second][Second] = Cosine;
    return Result;
}

// Euler angles in degrees as a rotation for column vectors, the axes applied in the order given
static FDoubleMatrix MakeRotation(const double (&Degrees)[3], EFBXRotationOrder Order)
{
    static constexpr int32 Orders[7][3] = { { 0, 1, 2 }, { 0, 2, 1 }, { 1, 2, 0 }, { 1, 0, 2 }, { 2, 0, 1 }, { 2, 1, 0 }, { 0, 1, 2 } };
    const int32 (&Axes)[3] = Orders[static_cast<int32>(Order) <= 6 ? static_cast<int32>(Order) : 0];
    FDoubleMatrix Result = DoubleMatrix::MakeIdentity();
    for (int32 Axis : Axes)
    {
        Result = DoubleMatrix::Multiply(MakeAxisRotation(Axis, Degrees[Axis]), Result);
    }

    return Result;
}

static FDoubleMatrix Transpose(const FDoubleMatrix& Matrix)
{
    FDoubleMatrix Result;
    for (int32 Row = 0; Row < 4; ++Row)
    {
        for (int32 Column = 0; Column < 4; ++Column)
        {
            Result.M[Row][Column] = Matrix.M[Column][Row];
        }
    }

    return Result;
}

// The rotation in a transform for column vectors: its axes normalized and made orthogonal in order, as GetR reads one
static FDoubleMatrix ExtractRotation(const FDoubleMatrix& Matrix)
{
    double Axes[3][3];
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        for (int32 Row = 0; Row < 3; ++Row)
        {
            Axes[Axis][Row] = Matrix.M[Row][Axis];
        }
    }

    const auto Normalize = [](double (&Vector)[3])
    {
        const double Length = std::sqrt(Vector[0] * Vector[0] + Vector[1] * Vector[1] + Vector[2] * Vector[2]);
        for (int32 Index = 0; Index < 3 && Length > 0.0; ++Index)
        {
            Vector[Index] /= Length;
        }
    };

    Normalize(Axes[0]);
    const double Dot = Axes[1][0] * Axes[0][0] + Axes[1][1] * Axes[0][1] + Axes[1][2] * Axes[0][2];
    for (int32 Row = 0; Row < 3; ++Row)
    {
        Axes[1][Row] -= Dot * Axes[0][Row];
    }

    Normalize(Axes[1]);
    Axes[2][0] = Axes[0][1] * Axes[1][2] - Axes[0][2] * Axes[1][1];
    Axes[2][1] = Axes[0][2] * Axes[1][0] - Axes[0][0] * Axes[1][2];
    Axes[2][2] = Axes[0][0] * Axes[1][1] - Axes[0][1] * Axes[1][0];

    FDoubleMatrix Result = DoubleMatrix::MakeIdentity();
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        for (int32 Row = 0; Row < 3; ++Row)
        {
            Result.M[Row][Axis] = Axes[Axis][Row];
        }
    }

    return Result;
}

static FDoubleMatrix GetUpper(const FDoubleMatrix& Matrix)
{
    FDoubleMatrix Result = Matrix;
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        Result.M[Axis][3] = 0.0;
        Result.M[3][Axis] = 0.0;
    }

    Result.M[3][3] = 1.0;
    return Result;
}

FDoubleMatrix FFBXScene::ComputeLocalTransform(const FFBXTransform& Transform)
{
    const double Inverted[3] = { -Transform.RotationPivot[0], -Transform.RotationPivot[1], -Transform.RotationPivot[2] };
    const double ScalingPivotInverted[3] = { -Transform.ScalingPivot[0], -Transform.ScalingPivot[1], -Transform.ScalingPivot[2] };
    const FDoubleMatrix Factors[] =
    {
        MakeTranslation(Transform.Translation),
        MakeTranslation(Transform.RotationOffset),
        MakeTranslation(Transform.RotationPivot),
        MakeRotation(Transform.PreRotation, EFBXRotationOrder::XYZ),
        MakeRotation(Transform.Rotation, Transform.RotationOrder),
        DoubleMatrix::Invert(MakeRotation(Transform.PostRotation, EFBXRotationOrder::XYZ)),
        MakeTranslation(Inverted),
        MakeTranslation(Transform.ScalingOffset),
        MakeTranslation(Transform.ScalingPivot),
        MakeScaling(Transform.Scaling),
        MakeTranslation(ScalingPivotInverted),
    };

    FDoubleMatrix Result = DoubleMatrix::MakeIdentity();
    for (const FDoubleMatrix& Factor : Factors)
    {
        Result = DoubleMatrix::Multiply(Result, Factor);
    }

    return Transpose(Result);
}

FDoubleMatrix FFBXScene::ComputeWorldTransform(const FDoubleMatrix& ParentWorld, const FFBXTransform& ParentTransform, const FFBXTransform& Transform)
{
    const FDoubleMatrix LocalTransform = ComputeLocalTransform(Transform);
    if (Transform.InheritType == EFBXInheritType::RSrs)
    {
        return DoubleMatrix::Multiply(LocalTransform, ParentWorld);
    }

    // The FBX SDK's composition for the other inherit types, for column vectors: the translation through the parent's whole transform, and the
    // rotation and scale with the parent's rotation first, its own rotation, then the parent's scale, without the parent's own local scale for
    // Rrs, and its own scale
    const FDoubleMatrix Parent         = Transpose(ParentWorld);
    const FDoubleMatrix Local          = Transpose(LocalTransform);
    const FDoubleMatrix ParentRotation = ExtractRotation(Parent);
    FDoubleMatrix       ParentScale    = DoubleMatrix::Multiply(Transpose(ParentRotation), GetUpper(Parent));
    if (Transform.InheritType == EFBXInheritType::Rrs)
    {
        double Inverse[3];
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Inverse[Axis] = ParentTransform.Scaling[Axis] != 0.0 ? 1.0 / ParentTransform.Scaling[Axis] : 0.0;
        }

        ParentScale = DoubleMatrix::Multiply(ParentScale, MakeScaling(Inverse));
    }

    const FDoubleMatrix LocalRotation = DoubleMatrix::Multiply(DoubleMatrix::Multiply(MakeRotation(Transform.PreRotation, EFBXRotationOrder::XYZ), MakeRotation(Transform.Rotation, Transform.RotationOrder)),
                                                               DoubleMatrix::Invert(MakeRotation(Transform.PostRotation, EFBXRotationOrder::XYZ)));
    FDoubleMatrix World = DoubleMatrix::Multiply(DoubleMatrix::Multiply(DoubleMatrix::Multiply(ParentRotation, LocalRotation), ParentScale), MakeScaling(Transform.Scaling));
    for (int32 Row = 0; Row < 3; ++Row)
    {
        World.M[Row][3] = Parent.M[Row][0] * Local.M[0][3] + Parent.M[Row][1] * Local.M[1][3] + Parent.M[Row][2] * Local.M[2][3] + Parent.M[Row][3];
    }

    return Transpose(World);
}

FDoubleMatrix FFBXScene::ComputeGeometricTransform(const FFBXTransform& Transform)
{
    const FDoubleMatrix Result = DoubleMatrix::Multiply(DoubleMatrix::Multiply(MakeTranslation(Transform.GeometricTranslation), MakeRotation(Transform.GeometricRotation, EFBXRotationOrder::XYZ)),
                                                        MakeScaling(Transform.GeometricScaling));
    return Transpose(Result);
}

FFBXScene::FFBXScene() = default;

FFBXScene::~FFBXScene() = default;

bool FFBXScene::Read(const FFBXDocument& InDocument, FString& OutError)
{
    Document = &InDocument;
    Objects.Clear();
    ObjectIndices.Clear();
    ObjectNames.Clear();
    Connections.Clear();
    Templates.Clear();
    HeldGeometries.Clear();
    Warnings.Clear();
    GlobalSettings = FFBXGlobalSettings();

    const uint32 Version = Document->GetVersion();
    if (Version > 0 && Version < Version6)
    {
        OutError = FString::Printf(TEXT("it's FBX version %u, and those before 6000 aren't read"), Version);
        return false;
    }

    // The root model, which connections reach by identifier 0 or the one the document gives it, and in version 6 by its name
    FFBXObject& Root = Objects.Emplace();
    Root.Name  = FString(TEXT("RootNode"));
    Root.Class = FString(TEXT("Model"));
    ObjectIndices.Add(0, 0);
    ObjectNames.Add(FString(TEXT("Model::Scene")), 0);
    ObjectNames.Add(FString(TEXT("Scene\x00\x01Model"), 12), 0);

    const int32 Documents    = Document->FindChild(0, TEXT("Documents"));
    const int32 FirstOne     = Documents >= 0 ? Document->FindChild(Documents, TEXT("Document")) : -1;
    const int32 RootNode     = FirstOne >= 0 ? Document->FindChild(FirstOne, TEXT("RootNode")) : -1;
    const int64 RootIdentity = RootNode >= 0 && Document->GetNode(RootNode).NumProperties > 0 ? Document->GetInteger(Document->GetProperty(Document->GetNode(RootNode), 0)) : 0;
    if (RootIdentity != 0)
    {
        ObjectIndices.Add(RootIdentity, 0);
    }

    if (Document->FindChild(0, TEXT("Objects")) < 0 && Document->GetRoot().NumChildren > 0 && Document->FindChild(0, TEXT("FBXHeaderExtension")) < 0)
    {
        OutError = FString(TEXT("it has neither the Objects nor the FBXHeaderExtension of an FBX scene"));
        return false;
    }

    ReadTimeUnits();
    ReadGlobalSettings();
    ReadTemplates();
    ReadObjects();
    ReadConnections();
    BreakModelCircles();
    LinkModelTextures();
    ReadTakes();
    return true;
}

int32 FFBXScene::FindObject(int64 Id) const
{
    const int32* Index = ObjectIndices.Find(Id);
    return Index ? *Index : -1;
}

const FFBXPropertyValue* FFBXScene::FindProperty(const FFBXObject& Object, const CHAR_T* Name) const
{
    for (const FFBXPropertyValue& Property : Object.Properties)
    {
        if (Property.Name == Name)
        {
            return &Property;
        }
    }

    if (Object.Template >= 0)
    {
        for (const FFBXPropertyValue& Property : Templates[Object.Template].Properties)
        {
            if (Property.Name == Name)
            {
                return &Property;
            }
        }
    }

    return nullptr;
}

double FFBXScene::GetNumber(const FFBXObject& Object, const CHAR_T* Name, double Default) const
{
    const FFBXPropertyValue* Property = FindProperty(Object, Name);
    return Property && Property->NumValues > 0 ? GetValueNumber(*Property, 0) : Default;
}

int64 FFBXScene::GetInteger(const FFBXObject& Object, const CHAR_T* Name, int64 Default) const
{
    const FFBXPropertyValue* Property = FindProperty(Object, Name);
    return Property && Property->NumValues > 0 ? GetValueInteger(*Property, 0) : Default;
}

FString FFBXScene::GetString(const FFBXObject& Object, const CHAR_T* Name, const CHAR_T* Default) const
{
    const FFBXPropertyValue* Property = FindProperty(Object, Name);
    return Property && Property->NumValues > 0 ? GetValueString(*Property, 0) : FString(Default);
}

bool FFBXScene::GetVector(const FFBXObject& Object, const CHAR_T* Name, double (&InOutValues)[3]) const
{
    const FFBXPropertyValue* Property = FindProperty(Object, Name);
    if (!Property || Property->NumValues < 3)
    {
        return false;
    }

    for (int32 Index = 0; Index < 3; ++Index)
    {
        InOutValues[Index] = GetValueNumber(*Property, Index);
    }

    return true;
}

double FFBXScene::GetValueNumber(const FFBXPropertyValue& Property, int32 Index) const
{
    return Index < Property.NumValues ? Document->GetNumber(Document->GetProperty(Document->GetNode(Property.Node), Property.FirstValue + Index)) : 0.0;
}

int64 FFBXScene::GetValueInteger(const FFBXPropertyValue& Property, int32 Index) const
{
    return Index < Property.NumValues ? Document->GetInteger(Document->GetProperty(Document->GetNode(Property.Node), Property.FirstValue + Index)) : 0;
}

FString FFBXScene::GetValueString(const FFBXPropertyValue& Property, int32 Index) const
{
    return Index < Property.NumValues ? Document->GetString(Document->GetProperty(Document->GetNode(Property.Node), Property.FirstValue + Index)) : FString();
}

void FFBXScene::GetChildren(int32 Object, const CHAR_T* Class, const CHAR_T* Property, TArray<int32>& OutChildren) const
{
    OutChildren.Clear();
    for (int32 Connection : Objects[Object].ChildConnections)
    {
        const FFBXConnection& Link = Connections[Connection];
        if ((!Class || Objects[Link.Child].Class == Class) && (Property ? Link.ParentProperty == Property : Link.ParentProperty.IsEmpty()))
        {
            OutChildren.Add(Link.Child);
        }
    }
}

void FFBXScene::GetParents(int32 Object, const CHAR_T* Class, TArray<int32>& OutParents) const
{
    OutParents.Clear();
    for (int32 Connection : Objects[Object].ParentConnections)
    {
        const FFBXConnection& Link = Connections[Connection];
        if (!Class || Objects[Link.Parent].Class == Class)
        {
            OutParents.Add(Link.Parent);
        }
    }
}

int32 FFBXScene::GetParentModel(int32 Object) const
{
    const int32 Connection = FindParentConnection(Object);
    return Connection >= 0 ? Connections[Connection].Parent : -1;
}

FFBXTransform FFBXScene::GetTransform(const FFBXObject& Model) const
{
    FFBXTransform Transform;
    GetVector(Model, TEXT("Lcl Translation"), Transform.Translation);
    GetVector(Model, TEXT("Lcl Rotation"), Transform.Rotation);
    GetVector(Model, TEXT("Lcl Scaling"), Transform.Scaling);
    GetVector(Model, TEXT("RotationOffset"), Transform.RotationOffset);
    GetVector(Model, TEXT("RotationPivot"), Transform.RotationPivot);
    GetVector(Model, TEXT("ScalingOffset"), Transform.ScalingOffset);
    GetVector(Model, TEXT("ScalingPivot"), Transform.ScalingPivot);
    GetVector(Model, TEXT("GeometricTranslation"), Transform.GeometricTranslation);
    GetVector(Model, TEXT("GeometricRotation"), Transform.GeometricRotation);
    GetVector(Model, TEXT("GeometricScaling"), Transform.GeometricScaling);

    const int64 Inherit = GetInteger(Model, TEXT("InheritType"), 0);
    Transform.InheritType = Inherit >= 0 && Inherit <= 2 ? static_cast<EFBXInheritType>(Inherit) : EFBXInheritType::RrSs;

    // With RotationActive off, the rotation order and the pre- and post-rotations are ignored
    if (GetInteger(Model, TEXT("RotationActive"), 0) != 0)
    {
        GetVector(Model, TEXT("PreRotation"), Transform.PreRotation);
        GetVector(Model, TEXT("PostRotation"), Transform.PostRotation);
        const int64 Order = GetInteger(Model, TEXT("RotationOrder"), 0);
        Transform.RotationOrder = Order >= 0 && Order <= 6 ? static_cast<EFBXRotationOrder>(Order) : EFBXRotationOrder::XYZ;
    }

    return Transform;
}

FDoubleMatrix FFBXScene::ComputeWorldTransform(int32 Model) const
{
    TArray<int32> Chain;
    for (int32 Current = Model; Current > 0; Current = GetParentModel(Current))
    {
        Chain.Add(Current);
    }

    // From the topmost model down to the one asked for
    FDoubleMatrix World = DoubleMatrix::MakeIdentity();
    FFBXTransform ParentTransform;
    for (int32 Index = Chain.Size() - 1; Index >= 0; --Index)
    {
        const FFBXTransform Transform = GetTransform(Objects[Chain[Index]]);
        World           = Index == Chain.Size() - 1 ? ComputeLocalTransform(Transform) : ComputeWorldTransform(World, ParentTransform, Transform);
        ParentTransform = Transform;
    }

    return World;
}

bool FFBXScene::IsVisible(int32 Model) const
{
    for (int32 Current = Model; Current > 0; Current = GetParentModel(Current))
    {
        const FFBXObject& Object = Objects[Current];
        if (GetNumber(Object, TEXT("Visibility"), 1.0) < 0.5 || GetInteger(Object, TEXT("Show"), 1) == 0)
        {
            return false;
        }

        if (GetInteger(Object, TEXT("Visibility Inheritance"), 1) == 0)
        {
            break;
        }
    }

    return true;
}

void FFBXScene::ReadProperties(int32 Node, TArray<FFBXPropertyValue>& OutProperties) const
{
    int32 Block = Document->FindChild(Node, TEXT("Properties70"));
    const bool bVersion6 = Block < 0;
    Block = bVersion6 ? Document->FindChild(Node, TEXT("Properties60")) : Block;
    if (Block < 0)
    {
        return;
    }

    // Version 7 writes name, type, label and flags; version 6 name, type and flags
    const int32 NumNames = bVersion6 ? 3 : 4;
    for (int32 Child = Document->GetNode(Block).FirstChild; Child >= 0; Child = Document->GetNode(Child).NextSibling)
    {
        const FFBXNode& Entry = Document->GetNode(Child);
        if (Entry.NumProperties < 1)
        {
            continue;
        }

        FFBXPropertyValue& Property = OutProperties.Emplace();
        const auto Text = [this, &Entry](int32 Index) { return Index < Entry.NumProperties ? Document->GetString(Document->GetProperty(Entry, Index)) : FString(); };
        Property.Name       = Text(0);
        Property.Type       = Text(1);
        Property.Label      = bVersion6 ? FString() : Text(2);
        Property.Flags      = Text(NumNames - 1);
        Property.Node       = Child;
        Property.FirstValue = Math::Min(NumNames, Entry.NumProperties);
        Property.NumValues  = Entry.NumProperties - Property.FirstValue;
    }
}

void FFBXScene::ReadTemplates()
{
    const int32 Definitions = Document->FindChild(0, TEXT("Definitions"));
    for (int32 Type = Definitions >= 0 ? Document->GetNode(Definitions).FirstChild : -1; Type >= 0; Type = Document->GetNode(Type).NextSibling)
    {
        const FFBXNode& TypeNode = Document->GetNode(Type);
        if (TypeNode.Name != TEXT("ObjectType") || TypeNode.NumProperties < 1)
        {
            continue;
        }

        for (int32 Child = TypeNode.FirstChild; Child >= 0; Child = Document->GetNode(Child).NextSibling)
        {
            const FFBXNode& TemplateNode = Document->GetNode(Child);
            if (TemplateNode.Name == TEXT("PropertyTemplate") && TemplateNode.NumProperties > 0)
            {
                FTemplate& Template = Templates.Emplace();
                Template.ObjectType = Document->GetString(Document->GetProperty(TypeNode, 0));
                Template.Name       = Document->GetString(Document->GetProperty(TemplateNode, 0));
                ReadProperties(Child, Template.Properties);
            }
        }
    }
}

int32 FFBXScene::FindTemplate(const FFBXObject& Object) const
{
    // A material's template follows its shading model
    FString Wanted;
    if (Object.Class == TEXT("Material"))
    {
        const int32 Model = Object.Node >= 0 ? Document->FindChild(Object.Node, TEXT("ShadingModel")) : -1;
        FString Shading = Model >= 0 && Document->GetNode(Model).NumProperties > 0 ? Document->GetString(Document->GetProperty(Document->GetNode(Model), 0)) : FString();
        Shading.ToLowerInline();
        Wanted = Shading == TEXT("lambert") ? FString(TEXT("FbxSurfaceLambert")) : FString(TEXT("FbxSurfacePhong"));
    }

    for (int32 Entry = 0; Entry < static_cast<int32>(sizeof(TemplateNames) / sizeof(TemplateNames[0])) && Wanted.IsEmpty(); ++Entry)
    {
        if (Object.Class == TemplateNames[Entry][0] && (!TemplateNames[Entry][1] || Object.SubClass == TemplateNames[Entry][1]))
        {
            Wanted = TemplateNames[Entry][2];
        }
    }

    int32 OfType = -1;
    int32 NumOfType = 0;
    for (int32 Index = 0; Index < Templates.Size(); ++Index)
    {
        const FTemplate& Template = Templates[Index];
        if (Template.ObjectType != Object.Class)
        {
            continue;
        }

        // Before version 7.4 the classes are written with a K in front
        if (!Wanted.IsEmpty() && (Template.Name == Wanted || Template.Name == FString(TEXT("K")) + Wanted))
        {
            return Index;
        }

        OfType = Index;
        ++NumOfType;
    }

    // A material whose shading model's template is missing takes the other, as does any object of a type with one template
    return NumOfType == 1 || (Object.Class == TEXT("Material") && NumOfType > 0) ? OfType : -1;
}

int32 FFBXScene::AddObject(int64 Id, const FString& FullName, const FString& SubClass, const FString& Class, int32 Node)
{
    const int32 Index = Objects.Size();
    FFBXObject& Object = Objects.Emplace();
    Object.Id       = Id;
    Object.Name     = StripClass(FullName);
    Object.Class    = Class;
    Object.SubClass = SubClass;
    Object.Node     = Node;
    if (Node >= 0)
    {
        ReadProperties(Node, Object.Properties);
    }

    Object.Template = FindTemplate(Object);
    if (ObjectIndices.Find(Id))
    {
        Warnings.Add(FString::Printf(TEXT("two objects have the identifier %lld, and connections reach the first"), Id));
    }
    else
    {
        ObjectIndices.Add(Id, Index);
    }

    if (!FullName.IsEmpty() && !ObjectNames.Find(FullName))
    {
        ObjectNames.Add(FullName, Index);
    }

    return Index;
}

// An object that the file keeps inside another, without properties, or an identifier connections could reach it by, of its own
int32 FFBXScene::AddHeldObject(const FString& Name, const FString& SubClass, const CHAR_T* Class, int32 Node)
{
    const int32 Index = Objects.Size();
    FFBXObject& Object = Objects.Emplace();
    Object.Id       = Index;
    Object.Name     = Name;
    Object.Class    = FString(Class);
    Object.SubClass = SubClass;
    Object.Node     = Node;
    Object.Template = FindTemplate(Object);
    return Index;
}

// Version 6 keeps a mesh's shapes inside its model, and versions 7.0 and 7.1 inside its geometry, each one's weight the holder's property
// of the shape's name
void FFBXScene::AddHeldShapes(int32 Holder, int32 Geometry)
{
    int32 BlendShape = -1;
    for (int32 Child = Document->GetNode(Objects[Holder].Node).FirstChild; Child >= 0; Child = Document->GetNode(Child).NextSibling)
    {
        const FFBXNode& Node = Document->GetNode(Child);
        if (Node.Name != TEXT("Shape") || Node.NumProperties < 1)
        {
            continue;
        }

        if (BlendShape < 0)
        {
            BlendShape = AddHeldObject(Objects[Holder].Name, FString(TEXT("BlendShape")), TEXT("Deformer"), -1);
            Connect(BlendShape, Geometry, FString(), FString());
            HeldGeometries.Add(Holder, Geometry);
        }

        const FString Name    = StripClass(Document->GetString(Document->GetProperty(Node, 0)));
        const int32   Channel = AddHeldObject(Name, FString(TEXT("BlendShapeChannel")), TEXT("SubDeformer"), -1);
        const int32   Shape   = AddHeldObject(Name, FString(TEXT("Shape")), TEXT("Geometry"), Child);
        Connect(Channel, BlendShape, FString(), FString());
        Connect(Shape, Channel, FString(), FString());
        if (const FFBXPropertyValue* Weight = FindProperty(Objects[Holder], *Name))
        {
            FFBXPropertyValue& Percent = Objects[Channel].Properties.Emplace();
            Percent      = *Weight;
            Percent.Name = FString(TEXT("DeformPercent"));
        }
    }
}

// The channel of the shape of a name that an object holds, which the object's property of that name weighs, or -1
int32 FFBXScene::FindShapeChannel(int32 Holder, const FString& Name) const
{
    const int32* Geometry = HeldGeometries.Find(Holder);
    TArray<int32> BlendShapes;
    TArray<int32> Channels;
    if (Geometry)
    {
        GetDeformers(*Geometry, TEXT("BlendShape"), BlendShapes);
    }

    for (int32 BlendShape : BlendShapes)
    {
        GetBlendShapeChannels(BlendShape, Channels);
        for (int32 Channel : Channels)
        {
            if (Objects[Channel].Name == Name)
            {
                return Channel;
            }
        }
    }

    return -1;
}

int32 FFBXScene::FindParentConnection(int32 Model) const
{
    if (Model <= 0 || Objects[Model].Class != TEXT("Model"))
    {
        return -1;
    }

    for (int32 Connection : Objects[Model].ParentConnections)
    {
        const FFBXConnection& Link = Connections[Connection];
        if (Link.ParentProperty.IsEmpty() && Objects[Link.Parent].Class == TEXT("Model"))
        {
            return Connection;
        }
    }

    return -1;
}

int32 FFBXScene::FindObjectByName(const FString& FullName) const
{
    const int32* Index = ObjectNames.Find(FullName);
    return Index ? *Index : -1;
}

void FFBXScene::ReadObjects()
{
    const int32 ObjectsNode = Document->FindChild(0, TEXT("Objects"));
    for (int32 Child = ObjectsNode >= 0 ? Document->GetNode(ObjectsNode).FirstChild : -1; Child >= 0; Child = Document->GetNode(Child).NextSibling)
    {
        const FFBXNode& Node = Document->GetNode(Child);
        if (Node.NumProperties < 1)
        {
            continue;
        }

        // Version 7 starts an object with its identifier; version 6 with its name, and an object's index stands in for the identifier
        const FFBXProperty& First   = Document->GetProperty(Node, 0);
        const bool          bNamed  = First.Type == EFBXPropertyType::String;
        const int32         NameAt  = bNamed ? 0 : 1;
        const int64         Id      = bNamed ? Objects.Size() : Document->GetInteger(First);
        const FString       Name    = NameAt < Node.NumProperties ? Document->GetString(Document->GetProperty(Node, NameAt)) : FString();
        const FString       SubClass = NameAt + 1 < Node.NumProperties ? Document->GetString(Document->GetProperty(Node, NameAt + 1)) : FString();
        const int32         Object  = AddObject(Id, Name, SubClass, Node.Name, Child);

        // A version 6 model holds its geometry, which becomes an object of its own below the model
        if (bNamed && Node.Name == TEXT("Model"))
        {
            bool bGeometry = false;
            for (const CHAR_T* GeometryNode : GeometryNodes)
            {
                bGeometry = bGeometry || Document->FindChild(Child, GeometryNode) >= 0;
            }

            if (bGeometry)
            {
                const int32 Geometry = AddHeldObject(Objects[Object].Name, SubClass, TEXT("Geometry"), Child);
                HeldGeometries.Add(Object, Geometry);
                Connect(Geometry, Object, FString(), FString());
                AddHeldShapes(Object, Geometry);
            }
        }
        else if (!bNamed && Node.Name == TEXT("Geometry"))
        {
            AddHeldShapes(Object, Object);
        }
    }
}

void FFBXScene::Connect(int32 Child, int32 Parent, const FString& ChildProperty, const FString& ParentProperty)
{
    const int32 Index = Connections.Size();
    FFBXConnection& Connection = Connections.Emplace();
    Connection.Child          = Child;
    Connection.Parent         = Parent;
    Connection.ChildProperty  = ChildProperty;
    Connection.ParentProperty = ParentProperty;
    Objects[Child].ParentConnections.Add(Index);
    Objects[Parent].ChildConnections.Add(Index);
}

void FFBXScene::ReadConnections()
{
    // Version 7 writes "C", version 6 "Connect", each its type, its child, the child's property when the type starts with P, its parent,
    // and the parent's property when the type ends with P; version 6 names the objects where version 7 numbers them
    const int32 ConnectionsNode = Document->FindChild(0, TEXT("Connections"));
    int32 NumUnknown = 0;
    for (int32 Child = ConnectionsNode >= 0 ? Document->GetNode(ConnectionsNode).FirstChild : -1; Child >= 0; Child = Document->GetNode(Child).NextSibling)
    {
        const FFBXNode& Node = Document->GetNode(Child);
        if ((Node.Name != TEXT("C") && Node.Name != TEXT("Connect")) || Node.NumProperties < 3)
        {
            continue;
        }

        const FString Type = Document->GetString(Document->GetProperty(Node, 0));
        int32 Cursor = 1;
        const auto Resolve = [this, &Node, &Cursor]()
        {
            const FFBXProperty& Property = Document->GetProperty(Node, Cursor++);
            return Property.Type == EFBXPropertyType::String ? FindObjectByName(Document->GetString(Property)) : FindObject(Document->GetInteger(Property));
        };

        const auto Text = [this, &Node, &Cursor]()
        {
            return Cursor < Node.NumProperties ? Document->GetString(Document->GetProperty(Node, Cursor++)) : FString();
        };

        if (Type.Length() != 2 || Node.NumProperties < 3 + (Type[0] == 'P' ? 1 : 0) + (Type[1] == 'P' ? 1 : 0))
        {
            ++NumUnknown;
            continue;
        }

        const int32   ChildObject    = Resolve();
        const FString ChildProperty  = Type[0] == 'P' ? Text() : FString();
        const int32   ParentObject   = Resolve();
        const FString ParentProperty = Type[1] == 'P' ? Text() : FString();
        if (ChildObject < 0 || ParentObject < 0)
        {
            ++NumUnknown;
            continue;
        }

        // Version 6 connects a mesh's deformers to its model, and a held shape's animation goes to its holder's property of its name
        const int32* Geometry = Type == TEXT("OO") && Objects[ChildObject].Class == TEXT("Deformer") ? HeldGeometries.Find(ParentObject) : nullptr;
        const int32  Shape    = Type == TEXT("OP") && Objects[ChildObject].Class == TEXT("AnimationCurveNode") ? FindShapeChannel(ParentObject, ParentProperty) : -1;
        if (Shape >= 0)
        {
            Connect(ChildObject, Shape, ChildProperty, FString(TEXT("DeformPercent")));
        }
        else
        {
            Connect(ChildObject, Geometry ? *Geometry : ParentObject, ChildProperty, ParentProperty);
        }
    }

    if (NumUnknown > 0)
    {
        Warnings.Add(FString::Printf(TEXT("%d connections reach objects the file doesn't have, or aren't of a known kind, so they're left out"), NumUnknown));
    }
}

// Every model hangs from the root in the end: a connection that would make a model its own ancestor is taken off
void FFBXScene::BreakModelCircles()
{
    // The model each one was first reached from, going up from every model in turn
    TArray<int32> ReachedFrom;
    ReachedFrom.Reset(Objects.Size(), 0);
    int32 NumCircles = 0;
    for (int32 Start = 1; Start < Objects.Size(); ++Start)
    {
        int32 Current = Start;
        while (Current > 0 && ReachedFrom[Current] == 0)
        {
            ReachedFrom[Current] = Start;
            int32 Connection = FindParentConnection(Current);
            while (Connection >= 0 && ReachedFrom[Connections[Connection].Parent] == Start)
            {
                Objects[Connections[Connection].Parent].ChildConnections.Remove(Connection);
                Objects[Current].ParentConnections.Remove(Connection);
                Connection = FindParentConnection(Current);
                ++NumCircles;
            }

            Current = Connection >= 0 ? Connections[Connection].Parent : -1;
        }
    }

    if (NumCircles > 0)
    {
        Warnings.Add(FString::Printf(TEXT("%d connections make models their own ancestors, so they're left out"), NumCircles));
    }
}

// Version 6 connects a mesh's textures to its model, and gives each polygon one by its place among them for each property and layer. They're
// connected to the materials those polygons have, as version 7 does it
void FFBXScene::LinkModelTextures()
{
    TArray<int32> Mixed;
    for (int32 Model = 1; Model < Objects.Size() && !HeldGeometries.IsEmpty(); ++Model)
    {
        const int32* Geometry = HeldGeometries.Find(Model);
        TArray<int32> Textures;
        TArray<int32> Materials;
        GetChildren(Model, TEXT("Texture"), nullptr, Textures);
        GetChildren(Model, TEXT("Material"), nullptr, Materials);
        if (!Geometry || Textures.IsEmpty() || Materials.IsEmpty())
        {
            continue;
        }

        TArray<FString> Elements;
        Elements.Add(FString(TEXT("LayerElementMaterial")));
        for (int32 Child = Document->GetNode(Objects[Model].Node).FirstChild; Child >= 0; Child = Document->GetNode(Child).NextSibling)
        {
            if (!GetTextureProperty(Document->GetNode(Child).Name).IsEmpty())
            {
                Elements.AddUnique(Document->GetNode(Child).Name);
            }
        }

        // A mesh that can't be read says so where it's converted
        FFBXMesh Mesh;
        FString  Error;
        if (!ReadMesh(*Geometry, Mesh, Error, &Elements))
        {
            continue;
        }

        // Each polygon's material, all the first where the mesh doesn't say
        TArray<double> PolygonMaterials;
        for (const FFBXLayerElement& Element : Mesh.Elements)
        {
            if (Element.Type == Elements[0] && PolygonMaterials.IsEmpty() && !ResolveElement(Mesh, Element, EFBXMapping::ByPolygon, PolygonMaterials, Error))
            {
                PolygonMaterials.Clear();
            }
        }

        for (int32 Kind = 1; Kind < Elements.Size(); ++Kind)
        {
            // Each material's textures for the property, one a layer from the lowest up
            TArray<TArray<int32>> Layers;
            Layers.Resize(Materials.Size());
            for (FFBXLayerElement& Element : Mesh.Elements)
            {
                if (Element.Type != Elements[Kind])
                {
                    continue;
                }

                if (Element.Mapping == EFBXMapping::AllSame && Element.Values.IsEmpty())
                {
                    Element.Values.Add(0.0);
                }

                TArray<double> PolygonTextures;
                TArray<int32>  Found;
                Found.Reset(Materials.Size(), -1);
                if (!ResolveElement(Mesh, Element, EFBXMapping::ByPolygon, PolygonTextures, Error))
                {
                    continue;
                }

                for (int32 Polygon = 0; Polygon < PolygonTextures.Size(); ++Polygon)
                {
                    const double Material = PolygonMaterials.IsEmpty() ? 0.0 : PolygonMaterials[Polygon];
                    const double Texture  = PolygonTextures[Polygon];
                    if (!(Material >= 0.0 && Material < Materials.Size() && Texture >= 0.0 && Texture < Textures.Size()))
                    {
                        continue;
                    }

                    int32& First = Found[static_cast<int32>(Material)];
                    First = First < 0 ? Textures[static_cast<int32>(Texture)] : First;
                    if (First != Textures[static_cast<int32>(Texture)])
                    {
                        Mixed.AddUnique(Materials[static_cast<int32>(Material)]);
                    }
                }

                for (int32 Slot = 0; Slot < Materials.Size(); ++Slot)
                {
                    if (Found[Slot] >= 0)
                    {
                        Layers[Slot].Add(Found[Slot]);
                    }
                }
            }

            const FString Property = GetTextureProperty(Elements[Kind]);
            for (int32 Slot = 0; Slot < Materials.Size(); ++Slot)
            {
                if (Layers[Slot].IsEmpty())
                {
                    continue;
                }

                // More than one layer is the layered texture that has just those, where the file has it
                int32 Texture = Layers[Slot][0];
                TArray<int32> LayeredTextures;
                GetParents(Texture, TEXT("LayeredTexture"), LayeredTextures);
                for (int32 Layered : LayeredTextures)
                {
                    Texture = Layers[Slot].Size() > 1 && ReadLayeredTexture(Layered).Layers == Layers[Slot] ? Layered : Texture;
                }

                TArray<int32> Linked;
                GetChildren(Materials[Slot], nullptr, *Property, Linked);
                if (Linked.IsEmpty())
                {
                    Connect(Texture, Materials[Slot], FString(), Property);
                }

                if ((!Linked.IsEmpty() && Linked[0] != Texture) || (Layers[Slot].Size() > 1 && Texture == Layers[Slot][0]))
                {
                    Mixed.AddUnique(Materials[Slot]);
                }
            }
        }
    }

    if (!Mixed.IsEmpty())
    {
        Warnings.Add(FString::Printf(TEXT("%d materials, such as '%s', have more than one texture for a property over the polygons, layers and meshes they're on, and take the first"), Mixed.Size(), *Objects[Mixed[0]].Name));
    }
}

void FFBXScene::ReadTimeUnits()
{
    // Version 8000 counts 141120000 units a second; 7700 does when FBXHeaderExtension > OtherFlags > TCDefinition opts into it
    TimeUnitsPerSecond = Document->GetVersion() >= Version8 ? TimeUnitsVersion8 : TimeUnitsVersion7;
    const int32 Header        = Document->FindChild(0, TEXT("FBXHeaderExtension"));
    const int32 HeaderVersion = Header >= 0 ? Document->FindChild(Header, TEXT("FBXHeaderVersion")) : -1;
    const int32 OtherFlags    = Header >= 0 ? Document->FindChild(Header, TEXT("OtherFlags")) : -1;
    const int32 Definition    = OtherFlags >= 0 ? Document->FindChild(OtherFlags, TEXT("TCDefinition")) : -1;
    if (HeaderVersion >= 0 && Definition >= 0 && Document->GetNode(HeaderVersion).NumProperties > 0 && Document->GetNode(Definition).NumProperties > 0 &&
        Document->GetInteger(Document->GetProperty(Document->GetNode(HeaderVersion), 0)) >= TimeCodeHeaderVersion)
    {
        TimeUnitsPerSecond = Document->GetInteger(Document->GetProperty(Document->GetNode(Definition), 0)) == 127 ? TimeUnitsVersion7 : TimeUnitsVersion8;
    }
}

void FFBXScene::ReadGlobalSettings()
{
    // Version 6 keeps them among the objects
    const int32 ObjectsNode = Document->FindChild(0, TEXT("Objects"));
    int32 Settings = Document->FindChild(0, TEXT("GlobalSettings"));
    Settings = Settings < 0 && ObjectsNode >= 0 ? Document->FindChild(ObjectsNode, TEXT("GlobalSettings")) : Settings;
    FFBXObject Holder;
    if (Settings >= 0)
    {
        ReadProperties(Settings, Holder.Properties);
    }

    FFBXGlobalSettings& Out = GlobalSettings;
    Out.UpAxis                  = static_cast<int32>(GetInteger(Holder, TEXT("UpAxis"), Out.UpAxis));
    Out.UpAxisSign              = static_cast<int32>(GetInteger(Holder, TEXT("UpAxisSign"), Out.UpAxisSign));
    Out.FrontAxis               = static_cast<int32>(GetInteger(Holder, TEXT("FrontAxis"), Out.FrontAxis));
    Out.FrontAxisSign           = static_cast<int32>(GetInteger(Holder, TEXT("FrontAxisSign"), Out.FrontAxisSign));
    Out.CoordAxis               = static_cast<int32>(GetInteger(Holder, TEXT("CoordAxis"), Out.CoordAxis));
    Out.CoordAxisSign           = static_cast<int32>(GetInteger(Holder, TEXT("CoordAxisSign"), Out.CoordAxisSign));
    Out.OriginalUpAxis          = static_cast<int32>(GetInteger(Holder, TEXT("OriginalUpAxis"), Out.OriginalUpAxis));
    Out.OriginalUpAxisSign      = static_cast<int32>(GetInteger(Holder, TEXT("OriginalUpAxisSign"), Out.OriginalUpAxisSign));
    Out.UnitScaleFactor         = GetNumber(Holder, TEXT("UnitScaleFactor"), Out.UnitScaleFactor);
    Out.OriginalUnitScaleFactor = GetNumber(Holder, TEXT("OriginalUnitScaleFactor"), Out.OriginalUnitScaleFactor);
    Out.TimeMode                = static_cast<int32>(GetInteger(Holder, TEXT("TimeMode"), Out.TimeMode));
    Out.CustomFrameRate         = GetNumber(Holder, TEXT("CustomFrameRate"), Out.CustomFrameRate);
    Out.TimeSpanStart           = GetInteger(Holder, TEXT("TimeSpanStart"), Out.TimeSpanStart);
    Out.TimeSpanStop            = GetInteger(Holder, TEXT("TimeSpanStop"), Out.TimeSpanStop);
    Out.DefaultCamera           = GetString(Holder, TEXT("DefaultCamera"), TEXT(""));

    // The custom mode, and the default mode when a custom rate is given, use the custom rate
    const bool bKnown = Out.TimeMode >= 0 && Out.TimeMode < static_cast<int32>(sizeof(FrameRates) / sizeof(FrameRates[0]));
    Out.FrameRate = bKnown ? FrameRates[Out.TimeMode] : -1.0;
    if ((Out.TimeMode == 14 || Out.TimeMode == 0 || !bKnown) && Out.CustomFrameRate > 0.0)
    {
        Out.FrameRate = Out.CustomFrameRate;
    }

    // Files that go without the time mode, as Blender's version 6 ones, have the rate and the camera in version 5's settings
    const int32 OldSettings = Document->FindChild(0, TEXT("Version5"));
    const int32 Timing      = OldSettings >= 0 && !FindProperty(Holder, TEXT("TimeMode")) ? Document->FindChild(OldSettings, TEXT("Settings")) : -1;
    const int32 Rendering   = OldSettings >= 0 && Out.DefaultCamera.IsEmpty() ? Document->FindChild(OldSettings, TEXT("RendererSetting")) : -1;
    double OldRate = 0.0;
    if (TTypeFromString<double>::FromString(ReadText(Timing, TEXT("FrameRate"), 0), OldRate) && OldRate > 0.0)
    {
        Out.FrameRate = OldRate;
    }

    Out.DefaultCamera = Rendering >= 0 ? ReadText(Rendering, TEXT("DefaultCamera"), 0) : Out.DefaultCamera;
    Out.FrameRate     = Out.FrameRate > 0.0 ? Out.FrameRate : FrameRates[0];
}
