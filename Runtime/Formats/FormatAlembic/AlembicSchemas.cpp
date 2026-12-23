#include "Core/Containers/Map.h"
#include "Core/Containers/Set.h"
#include "Core/Geometry/NURBS.h"
#include "Core/Geometry/Subdivision.h"
#include "Core/Math/Math.h"
#include "FormatAlembic/AlembicSchemas.h"

#include <cmath>

// After Alembic's AbcGeom, AbcMaterial and AbcCollection (BSD-3-Clause, Copyright Sony Pictures Imageworks and Industrial Light & Magic,
// see LICENSE-Alembic.md). Its geometry schemas keep their properties in a compound of the object's top compound, ".xform" for transforms
// and ".geom" for the rest, ".faceset" for face sets; an object's visibility is "visible" in its top compound. Bounds are six doubles, the
// minimum and then the maximum corner

static constexpr double DEGREES_TO_RADIANS = 3.14159265358979323846 / 180.0;

struct FAlembicSchemaName
{
    const CHAR_T*  Title;
    EAlembicSchema Schema;
    const CHAR_T*  Compound;
};

static constexpr FAlembicSchemaName SCHEMA_NAMES[] =
{
    { TEXT("AbcGeom_Xform_v3"),             EAlembicSchema::Xform,       TEXT(".xform") },
    { TEXT("AbcGeom_PolyMesh_v1"),          EAlembicSchema::PolyMesh,    TEXT(".geom") },
    { TEXT("AbcGeom_SubD_v1"),              EAlembicSchema::SubD,        TEXT(".geom") },
    { TEXT("AbcGeom_FaceSet_v1"),           EAlembicSchema::FaceSet,     TEXT(".faceset") },
    { TEXT("AbcGeom_Curve_v2"),             EAlembicSchema::Curves,      TEXT(".geom") },
    { TEXT("AbcGeom_Points_v1"),            EAlembicSchema::Points,      TEXT(".geom") },
    { TEXT("AbcGeom_NuPatch_v2"),           EAlembicSchema::NuPatch,     TEXT(".geom") },
    { TEXT("AbcGeom_Camera_v1"),            EAlembicSchema::Camera,      TEXT(".geom") },
    { TEXT("AbcGeom_Light_v1"),             EAlembicSchema::Light,       TEXT(".geom") },
    { TEXT("AbcMaterial_Material_v1"),      EAlembicSchema::Material,    TEXT(".material") },
    { TEXT("AbcCollection_Collections_v1"), EAlembicSchema::Collections, TEXT(".collection") },
};

static const FAlembicSchemaName* FindSchemaName(const FAlembicArchive& Archive, int32 Object)
{
    const FString Title = Archive.GetObjectAt(Object).MetaData.Get(FString(TEXT("schema")));
    for (const FAlembicSchemaName& Name : SCHEMA_NAMES)
    {
        if (Title == Name.Title)
        {
            return &Name;
        }
    }

    return nullptr;
}

EAlembicSchema AlembicSchemas::GetSchema(const FAlembicArchive& Archive, int32 Object)
{
    if (Object < 0 || Object >= Archive.GetNumObjects())
    {
        return EAlembicSchema::None;
    }

    Object = ResolveInstance(Archive, Object);
    if (const FAlembicSchemaName* Name = FindSchemaName(Archive, Object))
    {
        return Name->Schema;
    }

    return Archive.GetObjectAt(Object).MetaData.Find(FString(TEXT("schema"))) ? EAlembicSchema::Unknown : EAlembicSchema::None;
}

int32 AlembicSchemas::ResolveInstance(const FAlembicArchive& Archive, int32 Object)
{
    for (int32 Step = 0; Object >= 0 && Step < Archive.GetNumObjects() && Archive.GetObjectAt(Object).InstanceSource >= 0; ++Step)
    {
        Object = Archive.GetObjectAt(Object).InstanceSource;
    }

    return Object;
}

int32 AlembicSchemas::GetSchemaCompound(const FAlembicArchive& Archive, int32 Object)
{
    if (Object < 0 || Object >= Archive.GetNumObjects())
    {
        return -1;
    }

    Object = ResolveInstance(Archive, Object);
    const FAlembicSchemaName* Name = FindSchemaName(Archive, Object);
    return Name ? Archive.FindProperty(Archive.GetObjectAt(Object).Properties, FString(Name->Compound)) : -1;
}

uint32 AlembicSchemas::GetSample(const FAlembicArchive& Archive, int32 Property, const FAlembicSampleSelector& Selector)
{
    if (Property < 0 || Property >= Archive.GetNumProperties() || Archive.GetProperty(Property).NumSamples == 0)
    {
        return 0;
    }

    return Selector.bTime ? Archive.GetSampleAt(Property, Selector.Time, Selector.Select) : Math::Min(Selector.Index, Archive.GetProperty(Property).NumSamples - 1);
}

bool AlembicSchemas::IsConstant(const FAlembicArchive& Archive, int32 Property)
{
    return Property < 0 || Archive.GetProperty(Property).NumSamples <= 1 || Archive.GetProperty(Property).FirstChangedIndex == 0;
}

// A property's values at a selector, empty when it isn't there or has no samples, or an error when Required is set
template<typename ValueType>
static bool ReadOptional(const FAlembicArchive& Archive, int32 Compound, const CHAR_T* Name, const FAlembicSampleSelector& Selector, TArray<ValueType>& OutValues, bool bRequired, FString& OutError)
{
    OutValues.Clear();
    const int32 Property = Archive.FindProperty(Compound, FString(Name));
    if (Property < 0 || Archive.GetProperty(Property).NumSamples == 0)
    {
        if (bRequired)
        {
            OutError = FString::Printf(TEXT("'%s' has no %s"), *Archive.GetFullName(Archive.GetProperty(Compound).Object), Name);
            return false;
        }

        return true;
    }

    TArray<uint64> Dimensions;
    return Archive.ReadValues(Property, AlembicSchemas::GetSample(Archive, Property, Selector), OutValues, Dimensions, OutError);
}

// A scalar's first value, or Default when it isn't there
template<typename ValueType>
static bool ReadScalar(const FAlembicArchive& Archive, int32 Compound, const CHAR_T* Name, const FAlembicSampleSelector& Selector, ValueType& OutValue, ValueType Default, FString& OutError)
{
    TArray<ValueType> Values;
    if (!ReadOptional(Archive, Compound, Name, Selector, Values, false, OutError))
    {
        return false;
    }

    OutValue = Values.IsEmpty() ? Default : Values[0];
    return true;
}

static bool ReadPositions(const FAlembicArchive& Archive, int32 Compound, const FAlembicSampleSelector& Selector, TArray<float>& OutPositions, FString& OutError)
{
    const int32 Property = Archive.FindProperty(Compound, FString(TEXT("P")));
    if (Property >= 0 && Archive.GetProperty(Property).Extent != 3)
    {
        OutError = FString::Printf(TEXT("'%s''s positions have %u values each, not 3"), *Archive.GetFullName(Archive.GetProperty(Compound).Object), static_cast<uint32>(Archive.GetProperty(Property).Extent));
        return false;
    }

    return ReadOptional(Archive, Compound, TEXT("P"), Selector, OutPositions, true, OutError);
}

static bool ReadVectors(const FAlembicArchive& Archive, int32 Compound, const CHAR_T* Name, const FAlembicSampleSelector& Selector, TArray<float>& OutValues, FString& OutError)
{
    const int32 Property = Archive.FindProperty(Compound, FString(Name));
    if (Property >= 0 && Archive.GetProperty(Property).Extent != 3)
    {
        OutError = FString::Printf(TEXT("'%s''s %s have %u values each, not 3"), *Archive.GetFullName(Archive.GetProperty(Compound).Object), Name, static_cast<uint32>(Archive.GetProperty(Property).Extent));
        return false;
    }

    return ReadOptional(Archive, Compound, Name, Selector, OutValues, false, OutError);
}

// The rotation of Angle degrees about an axis, for row vectors, counterclockwise looking down the axis
static FDoubleMatrix MakeRotation(double X, double Y, double Z, double Angle)
{
    FDoubleMatrix Matrix = DoubleMatrix::MakeIdentity();
    const double  Length = std::sqrt(X * X + Y * Y + Z * Z);
    if (Length == 0.0)
    {
        return Matrix;
    }

    X /= Length;
    Y /= Length;
    Z /= Length;
    const double Cosine = std::cos(Angle * DEGREES_TO_RADIANS);
    const double Sine   = std::sin(Angle * DEGREES_TO_RADIANS);
    const double Rest   = 1.0 - Cosine;
    Matrix.M[0][0] = X * X * Rest + Cosine;
    Matrix.M[0][1] = X * Y * Rest + Z * Sine;
    Matrix.M[0][2] = X * Z * Rest - Y * Sine;
    Matrix.M[1][0] = X * Y * Rest - Z * Sine;
    Matrix.M[1][1] = Y * Y * Rest + Cosine;
    Matrix.M[1][2] = Y * Z * Rest + X * Sine;
    Matrix.M[2][0] = X * Z * Rest + Y * Sine;
    Matrix.M[2][1] = Y * Z * Rest - X * Sine;
    Matrix.M[2][2] = Z * Z * Rest + Cosine;
    return Matrix;
}

static uint32 GetNumChannels(EAlembicXformOpType Type)
{
    switch (Type)
    {
        case EAlembicXformOpType::Scale:
        case EAlembicXformOpType::Translate: return 3;
        case EAlembicXformOpType::Rotate:    return 4;
        case EAlembicXformOpType::Matrix:    return 16;
        default:                             return 1;
    }
}

FDoubleMatrix AlembicSchemas::ComposeXformOps(const TArray<FAlembicXformOp>& Ops)
{
    FDoubleMatrix Result = DoubleMatrix::MakeIdentity();
    for (const FAlembicXformOp& Op : Ops)
    {
        FDoubleMatrix Matrix = DoubleMatrix::MakeIdentity();
        const double* Values = Op.Values;
        switch (Op.Type)
        {
            case EAlembicXformOpType::Scale:
            {
                Matrix.M[0][0] = Values[0];
                Matrix.M[1][1] = Values[1];
                Matrix.M[2][2] = Values[2];
                break;
            }

            case EAlembicXformOpType::Translate:
            {
                Matrix.M[3][0] = Values[0];
                Matrix.M[3][1] = Values[1];
                Matrix.M[3][2] = Values[2];
                break;
            }

            case EAlembicXformOpType::Rotate:  Matrix = MakeRotation(Values[0], Values[1], Values[2], Values[3]); break;
            case EAlembicXformOpType::RotateX: Matrix = MakeRotation(1.0, 0.0, 0.0, Values[0]); break;
            case EAlembicXformOpType::RotateY: Matrix = MakeRotation(0.0, 1.0, 0.0, Values[0]); break;
            case EAlembicXformOpType::RotateZ: Matrix = MakeRotation(0.0, 0.0, 1.0, Values[0]); break;
            default:
            {
                for (int32 Index = 0; Index < 16; ++Index)
                {
                    Matrix.M[Index / 4][Index % 4] = Values[Index];
                }

                break;
            }
        }

        // Each operation goes outside the ones before it, so the first is applied last
        Result = DoubleMatrix::Multiply(Matrix, Result);
    }

    return Result;
}

bool AlembicSchemas::ReadXform(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicXform& OutXform, FString& OutError)
{
    OutXform = FAlembicXform();
    if (GetSchema(Archive, Object) != EAlembicSchema::Xform)
    {
        OutError = FString::Printf(TEXT("'%s' isn't a transform"), *Archive.GetFullName(Object));
        return false;
    }

    const int32 Compound = GetSchemaCompound(Archive, Object);
    if (Compound < 0)
    {
        return true;
    }

    OutXform.bConstantIdentity = Archive.FindProperty(Compound, FString(TEXT("isNotConstantIdentity"))) < 0;

    // The operations are written once, in the first sample of ".ops"; ".vals" holds every operation's values in turn
    TArray<uint8>  Ops;
    TArray<double> Values;
    TArray<uint64> Dimensions;
    const int32    OpsProperty = Archive.FindProperty(Compound, FString(TEXT(".ops")));
    if (OpsProperty >= 0 && Archive.GetProperty(OpsProperty).NumSamples > 0 && !Archive.ReadValues(OpsProperty, 0, Ops, Dimensions, OutError))
    {
        return false;
    }

    uint64 NumChannels = 0;
    for (uint8 Encoded : Ops)
    {
        const uint32 Type = Encoded >> 4;
        if (Type > static_cast<uint32>(EAlembicXformOpType::RotateZ))
        {
            OutError = FString::Printf(TEXT("'%s' has transform operation %u, which Alembic doesn't have"), *Archive.GetFullName(Object), Type);
            return false;
        }

        NumChannels += GetNumChannels(static_cast<EAlembicXformOpType>(Type));
    }

    if (!ReadOptional(Archive, Compound, TEXT(".vals"), Selector, Values, false, OutError))
    {
        return false;
    }

    if (static_cast<uint64>(Values.Size()) < NumChannels)
    {
        OutError = FString::Printf(TEXT("'%s' has %d transform values for operations of %llu"), *Archive.GetFullName(Object), Values.Size(), NumChannels);
        return false;
    }

    int32 Channel = 0;
    for (uint8 Encoded : Ops)
    {
        FAlembicXformOp& Op = OutXform.Ops.Emplace();
        Op.Type = static_cast<EAlembicXformOpType>(Encoded >> 4);
        Op.Hint = static_cast<uint8>(Encoded & 0xF);
        for (uint32 Index = 0; Index < GetNumChannels(Op.Type); ++Index)
        {
            Op.Values[Index] = Values[Channel++];
        }
    }

    bool bInherits = true;
    if (!ReadScalar(Archive, Compound, TEXT(".inherits"), Selector, bInherits, true, OutError))
    {
        return false;
    }

    OutXform.bInherits = bInherits;
    OutXform.Matrix    = ComposeXformOps(OutXform.Ops);
    return true;
}

bool AlembicSchemas::ComputeWorldTransform(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FDoubleMatrix& OutMatrix, FString& OutError)
{
    OutMatrix = DoubleMatrix::MakeIdentity();
    for (int32 Current = Object; Current >= 0; Current = Archive.GetObjectAt(Current).Parent)
    {
        if (GetSchema(Archive, Current) != EAlembicSchema::Xform)
        {
            continue;
        }

        FAlembicXform Xform;
        if (!ReadXform(Archive, Current, Selector, Xform, OutError))
        {
            return false;
        }

        OutMatrix = DoubleMatrix::Multiply(OutMatrix, Xform.Matrix);
        if (!Xform.bInherits)
        {
            break;
        }
    }

    return true;
}

EAlembicVisibility AlembicSchemas::GetVisibility(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector)
{
    if (Object < 0 || Object >= Archive.GetNumObjects())
    {
        return EAlembicVisibility::Deferred;
    }

    FString     Error;
    int8        Visibility = static_cast<int8>(EAlembicVisibility::Deferred);
    const int32 Properties = Archive.GetObjectAt(ResolveInstance(Archive, Object)).Properties;
    if (!ReadScalar(Archive, Properties, TEXT("visible"), Selector, Visibility, static_cast<int8>(-1), Error))
    {
        return EAlembicVisibility::Deferred;
    }

    return Visibility == 0 ? EAlembicVisibility::Hidden : (Visibility == 1 ? EAlembicVisibility::Visible : EAlembicVisibility::Deferred);
}

bool AlembicSchemas::IsVisible(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector)
{
    for (int32 Current = Object; Current >= 0; Current = Archive.GetObjectAt(Current).Parent)
    {
        const EAlembicVisibility Visibility = GetVisibility(Archive, Current, Selector);
        if (Visibility != EAlembicVisibility::Deferred)
        {
            return Visibility == EAlembicVisibility::Visible;
        }
    }

    return true;
}

bool AlembicSchemas::ReadBounds(const FAlembicArchive& Archive, int32 Compound, const CHAR_T* Name, const FAlembicSampleSelector& Selector, FAlembicBounds& OutBounds, FString& OutError)
{
    OutBounds = FAlembicBounds();
    TArray<double> Values;
    if (Compound < 0 || !ReadOptional(Archive, Compound, Name, Selector, Values, false, OutError))
    {
        return Compound < 0;
    }

    if (Values.Size() == 6)
    {
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            OutBounds.Min[Axis] = Values[Axis];
            OutBounds.Max[Axis] = Values[Axis + 3];
        }

        OutBounds.bValid = true;
    }

    return true;
}

bool AlembicSchemas::ReadFloatParam(const FAlembicArchive& Archive, int32 Property, const FAlembicSampleSelector& Selector, FAlembicFloatParam& OutParam, FString& OutError)
{
    OutParam = FAlembicFloatParam();
    FAlembicGeomParam Param;
    if (Property < 0)
    {
        return true;
    }

    if (!Archive.GetGeomParam(Property, Param))
    {
        OutError = FString::Printf(TEXT("'%s' isn't a geometry parameter"), *Archive.GetProperty(Property).Name);
        return false;
    }

    // The values and the indices each pick their own sample
    TArray<uint64> Dimensions;
    OutParam.Scope  = Param.Scope;
    OutParam.Extent = Math::Max<uint32>(Archive.GetProperty(Param.Values).Extent, 1);
    if (Archive.GetProperty(Param.Values).NumSamples > 0 && !Archive.ReadValues(Param.Values, GetSample(Archive, Param.Values, Selector), OutParam.Values, Dimensions, OutError))
    {
        return false;
    }

    if (Param.Indices >= 0 && Archive.GetProperty(Param.Indices).NumSamples > 0 && !Archive.ReadValues(Param.Indices, GetSample(Archive, Param.Indices, Selector), OutParam.Indices, Dimensions, OutError))
    {
        return false;
    }

    const uint32 NumValues = static_cast<uint32>(OutParam.Values.Size()) / OutParam.Extent;
    for (uint32 Index : OutParam.Indices)
    {
        if (Index >= NumValues)
        {
            OutError = FString::Printf(TEXT("'%s' has index %u past its %u values"), *Archive.GetProperty(Property).Name, Index, NumValues);
            return false;
        }
    }

    OutParam.bPresent = true;
    OutParam.bIndexed = Param.Indices >= 0;
    return true;
}

void AlembicSchemas::GetArbitraryParams(const FAlembicArchive& Archive, int32 Object, TArray<FString>& OutNames, TArray<FAlembicGeomParam>& OutParams)
{
    OutNames.Clear();
    OutParams.Clear();
    const int32 Compound  = Archive.FindProperty(GetSchemaCompound(Archive, Object), FString(TEXT(".arbGeomParams")));
    if (Compound < 0)
    {
        return;
    }

    for (int32 Child : Archive.GetProperty(Compound).Children)
    {
        FAlembicGeomParam Param;
        if (Archive.GetGeomParam(Child, Param))
        {
            OutNames.Add(Archive.GetProperty(Child).Name);
            OutParams.Add(Param);
        }
    }
}

EAlembicTopologyVariance AlembicSchemas::GetTopologyVariance(const FAlembicArchive& Archive, int32 Object)
{
    const int32 Compound = GetSchemaCompound(Archive, Object);
    if (!IsConstant(Archive, Archive.FindProperty(Compound, FString(TEXT(".faceIndices")))) || !IsConstant(Archive, Archive.FindProperty(Compound, FString(TEXT(".faceCounts")))))
    {
        return EAlembicTopologyVariance::Heterogeneous;
    }

    return IsConstant(Archive, Archive.FindProperty(Compound, FString(TEXT("P")))) ? EAlembicTopologyVariance::Constant : EAlembicTopologyVariance::Homogeneous;
}

// Faces whose counts add up to the indices and whose indices name points that exist
static bool CheckFaces(const FAlembicArchive& Archive, int32 Object, const TArray<int32>& FaceIndices, const TArray<int32>& FaceCounts, int32 NumPoints, FString& OutError)
{
    int64 Corners = 0;
    for (int32 Face = 0; Face < FaceCounts.Size(); ++Face)
    {
        if (FaceCounts[Face] < 0)
        {
            OutError = FString::Printf(TEXT("'%s''s face %d has %d corners"), *Archive.GetFullName(Object), Face, FaceCounts[Face]);
            return false;
        }

        Corners += FaceCounts[Face];
    }

    if (Corners != FaceIndices.Size())
    {
        OutError = FString::Printf(TEXT("'%s''s face counts add up to %lld corners where it has %d"), *Archive.GetFullName(Object), Corners, FaceIndices.Size());
        return false;
    }

    for (int32 Index : FaceIndices)
    {
        if (Index < 0 || Index >= NumPoints)
        {
            OutError = FString::Printf(TEXT("'%s' has a face corner on point %d of %d"), *Archive.GetFullName(Object), Index, NumPoints);
            return false;
        }
    }

    return true;
}

static bool CheckSchema(const FAlembicArchive& Archive, int32 Object, EAlembicSchema Schema, const CHAR_T* What, int32& OutCompound, FString& OutError)
{
    if (AlembicSchemas::GetSchema(Archive, Object) != Schema)
    {
        OutError = FString::Printf(TEXT("'%s' isn't %s"), *Archive.GetFullName(Object), What);
        return false;
    }

    OutCompound = AlembicSchemas::GetSchemaCompound(Archive, Object);
    if (OutCompound < 0)
    {
        OutError = FString::Printf(TEXT("'%s' has no schema properties"), *Archive.GetFullName(Object));
        return false;
    }

    return true;
}

bool AlembicSchemas::ReadPolyMesh(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicPolyMesh& OutMesh, FString& OutError)
{
    OutMesh = FAlembicPolyMesh();
    int32 Compound = -1;
    if (!CheckSchema(Archive, Object, EAlembicSchema::PolyMesh, TEXT("a polygon mesh"), Compound, OutError) || !ReadPositions(Archive, Compound, Selector, OutMesh.Positions, OutError) ||
        !ReadOptional(Archive, Compound, TEXT(".faceIndices"), Selector, OutMesh.FaceIndices, true, OutError) || !ReadOptional(Archive, Compound, TEXT(".faceCounts"), Selector, OutMesh.FaceCounts, true, OutError) ||
        !ReadVectors(Archive, Compound, TEXT(".velocities"), Selector, OutMesh.Velocities, OutError) ||
        !ReadFloatParam(Archive, Archive.FindProperty(Compound, FString(TEXT("uv"))), Selector, OutMesh.UVs, OutError) ||
        !ReadFloatParam(Archive, Archive.FindProperty(Compound, FString(TEXT("N"))), Selector, OutMesh.Normals, OutError) ||
        !ReadBounds(Archive, Compound, TEXT(".selfBnds"), Selector, OutMesh.Bounds, OutError))
    {
        return false;
    }

    return CheckFaces(Archive, ResolveInstance(Archive, Object), OutMesh.FaceIndices, OutMesh.FaceCounts, OutMesh.Positions.Size() / 3, OutError);
}

bool AlembicSchemas::ReadSubD(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicSubD& OutSubD, FString& OutError)
{
    OutSubD = FAlembicSubD();
    int32 Compound = -1;
    if (!CheckSchema(Archive, Object, EAlembicSchema::SubD, TEXT("a subdivision surface"), Compound, OutError) || !ReadPositions(Archive, Compound, Selector, OutSubD.Positions, OutError) ||
        !ReadOptional(Archive, Compound, TEXT(".faceIndices"), Selector, OutSubD.FaceIndices, true, OutError) || !ReadOptional(Archive, Compound, TEXT(".faceCounts"), Selector, OutSubD.FaceCounts, true, OutError) ||
        !ReadVectors(Archive, Compound, TEXT(".velocities"), Selector, OutSubD.Velocities, OutError) ||
        !ReadOptional(Archive, Compound, TEXT(".creaseIndices"), Selector, OutSubD.CreaseIndices, false, OutError) || !ReadOptional(Archive, Compound, TEXT(".creaseLengths"), Selector, OutSubD.CreaseLengths, false, OutError) ||
        !ReadOptional(Archive, Compound, TEXT(".creaseSharpnesses"), Selector, OutSubD.CreaseSharpnesses, false, OutError) ||
        !ReadOptional(Archive, Compound, TEXT(".cornerIndices"), Selector, OutSubD.CornerIndices, false, OutError) ||
        !ReadOptional(Archive, Compound, TEXT(".cornerSharpnesses"), Selector, OutSubD.CornerSharpnesses, false, OutError) || !ReadOptional(Archive, Compound, TEXT(".holes"), Selector, OutSubD.Holes, false, OutError) ||
        !ReadScalar(Archive, Compound, TEXT(".interpolateBoundary"), Selector, OutSubD.InterpolateBoundary, -1, OutError) ||
        !ReadScalar(Archive, Compound, TEXT(".faceVaryingInterpolateBoundary"), Selector, OutSubD.FaceVaryingInterpolateBoundary, -1, OutError) ||
        !ReadScalar(Archive, Compound, TEXT(".faceVaryingPropagateCorners"), Selector, OutSubD.FaceVaryingPropagateCorners, 0, OutError) ||
        !ReadFloatParam(Archive, Archive.FindProperty(Compound, FString(TEXT("uv"))), Selector, OutSubD.UVs, OutError) ||
        !ReadBounds(Archive, Compound, TEXT(".selfBnds"), Selector, OutSubD.Bounds, OutError))
    {
        return false;
    }

    OutSubD.Scheme = FString(TEXT("catmull-clark"));
    const int32 Scheme = Archive.FindProperty(Compound, FString(TEXT(".scheme")));
    if (Scheme >= 0 && Archive.GetProperty(Scheme).NumSamples > 0)
    {
        TArray<FString> Strings;
        TArray<uint64>  Dimensions;
        if (!Archive.ReadStrings(Scheme, GetSample(Archive, Scheme, Selector), Strings, Dimensions, OutError))
        {
            return false;
        }

        OutSubD.Scheme = Strings.IsEmpty() ? OutSubD.Scheme : Strings[0];
    }

    return CheckFaces(Archive, ResolveInstance(Archive, Object), OutSubD.FaceIndices, OutSubD.FaceCounts, OutSubD.Positions.Size() / 3, OutError);
}

bool AlembicSchemas::ReadFaceSets(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, TArray<FAlembicFaceSet>& OutFaceSets, FString& OutError)
{
    OutFaceSets.Clear();
    const int32 Mesh = ResolveInstance(Archive, Object);
    for (int32 Child : Archive.GetObjectAt(Mesh).Children)
    {
        if (GetSchema(Archive, Child) != EAlembicSchema::FaceSet)
        {
            continue;
        }

        FAlembicFaceSet& FaceSet = OutFaceSets.Emplace();
        FaceSet.Name   = Archive.GetObjectAt(Child).Name;
        FaceSet.Object = Child;

        // Exclusivity is read from the last sample, as Alembic reads it
        const int32 Compound  = GetSchemaCompound(Archive, Child);
        const int32 Exclusive = Archive.FindProperty(Compound, FString(TEXT(".facesExclusive")));
        uint32      Value     = 0;
        if (!ReadOptional(Archive, Compound, TEXT(".faces"), Selector, FaceSet.Faces, false, OutError) ||
            (Exclusive >= 0 && !ReadScalar(Archive, Compound, TEXT(".facesExclusive"), FAlembicSampleSelector::AtIndex(~0u), Value, 0u, OutError)))
        {
            return false;
        }

        FaceSet.bExclusive = Value == 1;
    }

    return true;
}

bool AlembicSchemas::ReadCurves(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicCurves& OutCurves, FString& OutError)
{
    OutCurves = FAlembicCurves();
    int32         Compound = -1;
    TArray<uint8> BasisAndType;
    if (!CheckSchema(Archive, Object, EAlembicSchema::Curves, TEXT("curves"), Compound, OutError) || !ReadPositions(Archive, Compound, Selector, OutCurves.Positions, OutError) ||
        !ReadOptional(Archive, Compound, TEXT("nVertices"), Selector, OutCurves.NumVertices, true, OutError) ||
        !ReadOptional(Archive, Compound, TEXT("curveBasisAndType"), Selector, BasisAndType, false, OutError) ||
        !ReadVectors(Archive, Compound, TEXT(".velocities"), Selector, OutCurves.Velocities, OutError) ||
        !ReadOptional(Archive, Compound, TEXT(".orders"), Selector, OutCurves.Orders, false, OutError) || !ReadOptional(Archive, Compound, TEXT(".knots"), Selector, OutCurves.Knots, false, OutError) ||
        !ReadOptional(Archive, Compound, TEXT("w"), Selector, OutCurves.Weights, false, OutError) ||
        !ReadFloatParam(Archive, Archive.FindProperty(Compound, FString(TEXT("width"))), Selector, OutCurves.Widths, OutError) ||
        !ReadFloatParam(Archive, Archive.FindProperty(Compound, FString(TEXT("uv"))), Selector, OutCurves.UVs, OutError) ||
        !ReadFloatParam(Archive, Archive.FindProperty(Compound, FString(TEXT("N"))), Selector, OutCurves.Normals, OutError) ||
        !ReadBounds(Archive, Compound, TEXT(".selfBnds"), Selector, OutCurves.Bounds, OutError))
    {
        return false;
    }

    // The type, wrap and basis, and the basis again in the fourth byte, which Alembic ignores
    if (BasisAndType.Size() >= 3)
    {
        if (BasisAndType[0] > static_cast<uint8>(EAlembicCurveType::VariableOrder) || BasisAndType[1] > static_cast<uint8>(EAlembicCurveWrap::Periodic) || BasisAndType[2] > static_cast<uint8>(EAlembicCurveBasis::Power))
        {
            OutError = FString::Printf(TEXT("'%s' has curve type %u, wrap %u and basis %u, which Alembic doesn't have"), *Archive.GetFullName(Object), BasisAndType[0], BasisAndType[1], BasisAndType[2]);
            return false;
        }

        OutCurves.Type  = static_cast<EAlembicCurveType>(BasisAndType[0]);
        OutCurves.Wrap  = static_cast<EAlembicCurveWrap>(BasisAndType[1]);
        OutCurves.Basis = static_cast<EAlembicCurveBasis>(BasisAndType[2]);
    }

    int64 Points = 0;
    for (int32 Curve = 0; Curve < OutCurves.NumVertices.Size(); ++Curve)
    {
        if (OutCurves.NumVertices[Curve] < 0)
        {
            OutError = FString::Printf(TEXT("'%s''s curve %d has %d points"), *Archive.GetFullName(Object), Curve, OutCurves.NumVertices[Curve]);
            return false;
        }

        Points += OutCurves.NumVertices[Curve];
    }

    if (Points != OutCurves.Positions.Size() / 3)
    {
        OutError = FString::Printf(TEXT("'%s''s curves have %lld points where it has %d"), *Archive.GetFullName(Object), Points, OutCurves.Positions.Size() / 3);
        return false;
    }

    return true;
}

bool AlembicSchemas::ReadPoints(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicPoints& OutPoints, FString& OutError)
{
    OutPoints = FAlembicPoints();
    int32 Compound = -1;
    return CheckSchema(Archive, Object, EAlembicSchema::Points, TEXT("points"), Compound, OutError) && ReadPositions(Archive, Compound, Selector, OutPoints.Positions, OutError) &&
           ReadOptional(Archive, Compound, TEXT(".pointIds"), Selector, OutPoints.Ids, false, OutError) && ReadVectors(Archive, Compound, TEXT(".velocities"), Selector, OutPoints.Velocities, OutError) &&
           ReadFloatParam(Archive, Archive.FindProperty(Compound, FString(TEXT(".widths"))), Selector, OutPoints.Widths, OutError) &&
           ReadBounds(Archive, Compound, TEXT(".selfBnds"), Selector, OutPoints.Bounds, OutError);
}

bool AlembicSchemas::ReadNuPatch(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicNuPatch& OutPatch, FString& OutError)
{
    OutPatch = FAlembicNuPatch();
    int32 Compound = -1;
    if (!CheckSchema(Archive, Object, EAlembicSchema::NuPatch, TEXT("a NURBS patch"), Compound, OutError) || !ReadPositions(Archive, Compound, Selector, OutPatch.Positions, OutError) ||
        !ReadScalar(Archive, Compound, TEXT("nu"), Selector, OutPatch.NumU, 0, OutError) || !ReadScalar(Archive, Compound, TEXT("nv"), Selector, OutPatch.NumV, 0, OutError) ||
        !ReadScalar(Archive, Compound, TEXT("uOrder"), Selector, OutPatch.UOrder, 0, OutError) || !ReadScalar(Archive, Compound, TEXT("vOrder"), Selector, OutPatch.VOrder, 0, OutError) ||
        !ReadOptional(Archive, Compound, TEXT("uKnot"), Selector, OutPatch.UKnots, true, OutError) || !ReadOptional(Archive, Compound, TEXT("vKnot"), Selector, OutPatch.VKnots, true, OutError) ||
        !ReadOptional(Archive, Compound, TEXT("w"), Selector, OutPatch.Weights, false, OutError) || !ReadVectors(Archive, Compound, TEXT(".velocities"), Selector, OutPatch.Velocities, OutError) ||
        !ReadScalar(Archive, Compound, TEXT("trim_nloops"), Selector, OutPatch.NumTrimLoops, 0, OutError) ||
        !ReadOptional(Archive, Compound, TEXT("trim_ncurves"), Selector, OutPatch.TrimNumCurves, false, OutError) || !ReadOptional(Archive, Compound, TEXT("trim_n"), Selector, OutPatch.TrimNumVertices, false, OutError) ||
        !ReadOptional(Archive, Compound, TEXT("trim_order"), Selector, OutPatch.TrimOrders, false, OutError) || !ReadOptional(Archive, Compound, TEXT("trim_knot"), Selector, OutPatch.TrimKnots, false, OutError) ||
        !ReadOptional(Archive, Compound, TEXT("trim_min"), Selector, OutPatch.TrimMin, false, OutError) || !ReadOptional(Archive, Compound, TEXT("trim_max"), Selector, OutPatch.TrimMax, false, OutError) ||
        !ReadOptional(Archive, Compound, TEXT("trim_u"), Selector, OutPatch.TrimU, false, OutError) || !ReadOptional(Archive, Compound, TEXT("trim_v"), Selector, OutPatch.TrimV, false, OutError) ||
        !ReadOptional(Archive, Compound, TEXT("trim_w"), Selector, OutPatch.TrimW, false, OutError) ||
        !ReadFloatParam(Archive, Archive.FindProperty(Compound, FString(TEXT("uv"))), Selector, OutPatch.UVs, OutError) ||
        !ReadFloatParam(Archive, Archive.FindProperty(Compound, FString(TEXT("N"))), Selector, OutPatch.Normals, OutError) ||
        !ReadBounds(Archive, Compound, TEXT(".selfBnds"), Selector, OutPatch.Bounds, OutError))
    {
        return false;
    }

    // NumU by NumV control points with a weight each when weighted; the orders and knots are read as written, as writers differ on them
    // (Blender writes each order one higher with a knot added at each end), and tessellation makes sense of them
    if (OutPatch.NumU <= 0 || OutPatch.NumV <= 0 || static_cast<int64>(OutPatch.NumU) * OutPatch.NumV != OutPatch.Positions.Size() / 3 ||
        (!OutPatch.Weights.IsEmpty() && OutPatch.Weights.Size() != OutPatch.Positions.Size() / 3))
    {
        OutError = FString::Printf(TEXT("'%s' is a %d by %d patch with %d points and %d weights, which don't agree"), *Archive.GetFullName(Object), OutPatch.NumU, OutPatch.NumV,
                                   OutPatch.Positions.Size() / 3, OutPatch.Weights.Size());
        return false;
    }

    return true;
}

bool AlembicSchemas::ReadCamera(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicCamera& OutCamera, FString& OutError)
{
    int32 Compound = -1;
    OutCamera = FAlembicCamera();
    return CheckSchema(Archive, Object, EAlembicSchema::Camera, TEXT("a camera"), Compound, OutError) && ReadCameraCompound(Archive, Compound, Selector, OutCamera, OutError);
}

bool AlembicSchemas::ReadCameraCompound(const FAlembicArchive& Archive, int32 Compound, const FAlembicSampleSelector& Selector, FAlembicCamera& OutCamera, FString& OutError)
{
    OutCamera = FAlembicCamera();
    TArray<double> Core;
    if (!ReadOptional(Archive, Compound, TEXT(".core"), Selector, Core, true, OutError))
    {
        return false;
    }

    if (Core.Size() != 16)
    {
        OutError = FString::Printf(TEXT("a camera's core has %d values, not 16"), Core.Size());
        return false;
    }

    double* const Fields[16] = { &OutCamera.FocalLength, &OutCamera.HorizontalAperture, &OutCamera.HorizontalFilmOffset, &OutCamera.VerticalAperture, &OutCamera.VerticalFilmOffset,
                                 &OutCamera.LensSqueezeRatio, &OutCamera.OverScanLeft, &OutCamera.OverScanRight, &OutCamera.OverScanTop, &OutCamera.OverScanBottom, &OutCamera.FStop,
                                 &OutCamera.FocusDistance, &OutCamera.ShutterOpen, &OutCamera.ShutterClose, &OutCamera.NearClippingPlane, &OutCamera.FarClippingPlane };
    for (int32 Index = 0; Index < 16; ++Index)
    {
        *Fields[Index] = Core[Index];
    }

    // Film back operations, named 't', 's' or 'm' and a hint, and their values in turn
    const int32 OpsProperty = Archive.FindProperty(Compound, FString(TEXT(".filmBackOps")));
    if (OpsProperty < 0 || Archive.GetProperty(OpsProperty).NumSamples == 0)
    {
        return true;
    }

    TArray<FString> Ops;
    TArray<double>  Channels;
    TArray<uint64>  Dimensions;
    if (!Archive.ReadStrings(OpsProperty, 0, Ops, Dimensions, OutError) || !ReadOptional(Archive, Compound, TEXT(".filmBackChannels"), Selector, Channels, false, OutError))
    {
        return false;
    }

    int32 Channel = 0;
    for (const FString& Name : Ops)
    {
        FAlembicFilmBackOp& Op = OutCamera.FilmBackOps.Emplace();
        Op.Type = Name.IsEmpty() ? CHAR_T('t') : Name[0];
        Op.Hint = Name.IsEmpty() ? FString() : Name.SubString(1, Name.Length() - 1);
        if (Op.Type != 's' && Op.Type != 'm')
        {
            Op.Type = 't';
        }

        const int32 Count = Op.Type == 'm' ? 9 : 2;
        if (Channel + Count > Channels.Size())
        {
            OutError = FString::Printf(TEXT("a camera's film back has %d values for operations needing more"), Channels.Size());
            return false;
        }

        for (int32 Index = 0; Index < Count; ++Index)
        {
            Op.Values[Index] = Channels[Channel++];
        }
    }

    return true;
}

bool AlembicSchemas::RefineSubD(const FAlembicSubD& SubD, int32 Levels, FAlembicSurfaceMesh& OutMesh, FString& OutError)
{
    OutMesh = FAlembicSurfaceMesh();
    FSubdivisionOptions Options;
    if (SubD.Scheme == TEXT("loop"))
    {
        Options.Scheme = ESubdivisionScheme::Loop;
    }
    else if (SubD.Scheme == TEXT("bilinear"))
    {
        Options.Scheme = ESubdivisionScheme::Bilinear;
    }
    else if (SubD.Scheme != TEXT("catmull-clark") && !SubD.Scheme.IsEmpty())
    {
        OutMesh.Warnings.Add(FString::Printf(TEXT("subdivision scheme '%s' isn't Alembic's and is refined as catmull-clark"), *SubD.Scheme));
    }

    // Alembic's integers as OpenUSD maps them, unknown values as their 0
    switch (SubD.InterpolateBoundary)
    {
        case -1:
        case 1:  Options.Boundary = ESubdivisionBoundary::EdgeAndCorner; break;
        case 2:  Options.Boundary = ESubdivisionBoundary::EdgeOnly; break;
        default: Options.Boundary = ESubdivisionBoundary::None; break;
    }

    switch (SubD.FaceVaryingInterpolateBoundary)
    {
        case -1:
        case 1:  Options.FaceVaryingLinear = ESubdivisionFaceVaryingLinear::CornersPlus1; break;
        case 2:  Options.FaceVaryingLinear = ESubdivisionFaceVaryingLinear::None; break;
        case 3:  Options.FaceVaryingLinear = ESubdivisionFaceVaryingLinear::Boundaries; break;
        default: Options.FaceVaryingLinear = ESubdivisionFaceVaryingLinear::All; break;
    }

    if (SubD.InterpolateBoundary > 2 || SubD.InterpolateBoundary < -1 || SubD.FaceVaryingInterpolateBoundary > 3 || SubD.FaceVaryingInterpolateBoundary < -1)
    {
        OutMesh.Warnings.Add(FString::Printf(TEXT("boundary rules %d and %d aren't Alembic's and are read as 0"), SubD.InterpolateBoundary, SubD.FaceVaryingInterpolateBoundary));
    }

    FSubdivisionCage Cage;
    Cage.NumVertices       = SubD.Positions.Size() / 3;
    Cage.FaceVertexCounts  = SubD.FaceCounts;
    Cage.FaceVertexIndices = SubD.FaceIndices;
    Cage.Corners           = SubD.CornerIndices;
    Cage.CornerSharpnesses = SubD.CornerSharpnesses;
    Cage.Holes             = SubD.Holes;

    // Creases are runs of points, each pair along a run an edge, with a sharpness per run or per edge
    int64 NumEdges = 0;
    for (int32 Length : SubD.CreaseLengths)
    {
        NumEdges += Math::Max(Length - 1, 0);
    }

    const bool bPerRun = SubD.CreaseSharpnesses.Size() == SubD.CreaseLengths.Size();
    if (!bPerRun && SubD.CreaseSharpnesses.Size() != NumEdges)
    {
        OutError = FString::Printf(TEXT("a SubD has %d crease sharpnesses for %d creases of %lld edges"), SubD.CreaseSharpnesses.Size(), SubD.CreaseLengths.Size(), NumEdges);
        return false;
    }

    int32 Start = 0;
    int32 Edge  = 0;
    for (int32 Run = 0; Run < SubD.CreaseLengths.Size(); ++Run)
    {
        const int32 Length = SubD.CreaseLengths[Run];
        if (Length < 0 || Length > SubD.CreaseIndices.Size() - Start)
        {
            OutError = FString::Printf(TEXT("a SubD's crease %d of %d points runs past its %d crease points"), Run, Length, SubD.CreaseIndices.Size());
            return false;
        }

        for (int32 Index = 0; Index + 1 < Length; ++Index, ++Edge)
        {
            Cage.CreaseEdges.Add(SubD.CreaseIndices[Start + Index]);
            Cage.CreaseEdges.Add(SubD.CreaseIndices[Start + Index + 1]);
            Cage.CreaseSharpnesses.Add(SubD.CreaseSharpnesses[bPerRun ? Run : Edge]);
        }

        Start += Length;
    }

    FSubdivisionRefiner Refiner;
    if (!Refiner.Create(Cage, Options, OutError))
    {
        return false;
    }

    // UVs per face corner refine as a face-varying channel; per vertex they refine with the points
    int32 Channel = -1;
    const FAlembicFloatParam& UVs = SubD.UVs;
    const bool bUVs = UVs.bPresent && UVs.Extent == 2;
    const bool bCornerUVs = bUVs && UVs.Scope == EAlembicGeometryScope::FaceVarying;
    const bool bVertexUVs = bUVs && (UVs.Scope == EAlembicGeometryScope::Vertex || UVs.Scope == EAlembicGeometryScope::Varying) && UVs.Values.Size() == SubD.Positions.Size() / 3 * 2 && !UVs.bIndexed;
    if (bCornerUVs)
    {
        TArray<int32> Indices;
        for (int32 Corner = 0; Corner < SubD.FaceIndices.Size(); ++Corner)
        {
            Indices.Add(UVs.bIndexed ? (Corner < UVs.Indices.Size() ? static_cast<int32>(UVs.Indices[Corner]) : -1) : Corner);
        }

        Channel = Refiner.AddFaceVaryingChannel(Indices, UVs.Values.Size() / 2, OutError);
        if (Channel < 0)
        {
            return false;
        }
    }
    else if (UVs.bPresent && !bVertexUVs)
    {
        OutMesh.Warnings.Add(FString(TEXT("a SubD's UVs aren't two values per corner or per vertex, and are left out")));
    }

    FString Refusal;
    if (!Refiner.Refine(Levels, Refusal))
    {
        OutMesh.Warnings.Add(FString::Printf(TEXT("a SubD is refined to level %d rather than %d: %s"), Refiner.GetNumLevels() - 1, Levels, *Refusal));
    }

    Refiner.InterpolateVertex(SubD.Positions.Data(), 3, OutMesh.Positions);

    TArray<float> RefinedUVs;
    if (Channel >= 0)
    {
        Refiner.InterpolateFaceVarying(Channel, UVs.Values.Data(), 2, RefinedUVs);
    }
    else if (bVertexUVs)
    {
        if (UVs.Scope == EAlembicGeometryScope::Vertex)
        {
            Refiner.InterpolateVertex(UVs.Values.Data(), 2, RefinedUVs);
        }
        else
        {
            Refiner.InterpolateVarying(UVs.Values.Data(), 2, RefinedUVs);
        }
    }

    // The refined faces, holes left out, with their UVs per corner
    const TArray<int32>& Counts  = Refiner.GetFaceVertexCounts();
    const TArray<int32>& Indices = Refiner.GetFaceVertexIndices();
    int32                First   = 0;
    for (int32 Face = 0; Face < Counts.Size(); First += Counts[Face], ++Face)
    {
        if (Refiner.IsHole(Face))
        {
            continue;
        }

        OutMesh.FaceCounts.Add(Counts[Face]);
        OutMesh.BaseFaces.Add(Refiner.GetBaseFaces()[Face]);
        for (int32 Corner = First; Corner < First + Counts[Face]; ++Corner)
        {
            OutMesh.FaceIndices.Add(Indices[Corner]);
            if (!RefinedUVs.IsEmpty())
            {
                const int32 Value = Channel >= 0 ? Refiner.GetFaceVaryingIndices(Channel)[Corner] : Indices[Corner];
                OutMesh.UVs.Add(RefinedUVs[Value * 2]);
                OutMesh.UVs.Add(RefinedUVs[Value * 2 + 1]);
            }
        }
    }

    OutMesh.Warnings.Append(Refiner.GetWarnings());
    return true;
}

// One direction's order and knots as the NURBS code takes them: as written when there are as many knots as points and order make, or
// as Blender writes them, with one more
static bool NormalizeKnots(int32 Count, int32 Order, const TArray<float>& Knots, int32& OutOrder, TArray<double>& OutKnots, bool& bOutBlender)
{
    OutKnots.Clear();
    bOutBlender = false;
    if (Order > 0 && Knots.Size() == Count + Order)
    {
        OutOrder = Order;
        for (float Knot : Knots)
        {
            OutKnots.Add(Knot);
        }

        return true;
    }

    if (Order > 1 && Knots.Size() == Count + Order + 1)
    {
        OutOrder    = Order - 1;
        bOutBlender = true;
        for (int32 Index = 1; Index + 1 < Knots.Size(); ++Index)
        {
            OutKnots.Add(Knots[Index]);
        }

        return true;
    }

    return false;
}

bool AlembicSchemas::TessellateNuPatch(const FAlembicNuPatch& Patch, int32 SegmentsPerSpan, FAlembicSurfaceMesh& OutMesh, FString& OutError)
{
    OutMesh = FAlembicSurfaceMesh();
    FNURBSSurface Surface;
    Surface.UCount = Patch.NumU;
    Surface.VCount = Patch.NumV;
    bool bBlenderU = false;
    bool bBlenderV = false;
    if (!NormalizeKnots(Patch.NumU, Patch.UOrder, Patch.UKnots, Surface.UOrder, Surface.UKnots, bBlenderU) || !NormalizeKnots(Patch.NumV, Patch.VOrder, Patch.VKnots, Surface.VOrder, Surface.VKnots, bBlenderV))
    {
        OutError = FString::Printf(TEXT("a %d by %d NURBS patch of orders %d and %d has %d and %d knots, which fit neither Alembic's count nor Blender's"), Patch.NumU, Patch.NumV, Patch.UOrder, Patch.VOrder,
                                   Patch.UKnots.Size(), Patch.VKnots.Size());
        return false;
    }

    if (bBlenderU || bBlenderV)
    {
        OutMesh.Warnings.Add(FString(TEXT("a NURBS patch's orders and knots are read as Blender writes them, each order one higher and a knot added at each end")));
    }

    for (float Value : Patch.Positions)
    {
        Surface.Points.Add(Value);
    }

    for (float Weight : Patch.Weights)
    {
        Surface.Weights.Add(Weight);
    }

    // Trim loops: curves per loop, and per curve its points, order, knots, range and (u, v, w) points in turn
    int32 Curve = 0;
    int32 Knot  = 0;
    int32 Point = 0;
    for (int32 Loop = 0; Loop < Patch.NumTrimLoops; ++Loop)
    {
        if (Loop >= Patch.TrimNumCurves.Size())
        {
            OutError = FString::Printf(TEXT("a NURBS patch has %d trim loops but curve counts for %d"), Patch.NumTrimLoops, Patch.TrimNumCurves.Size());
            return false;
        }

        FNURBSTrimLoop& TrimLoop = Surface.TrimLoops.Emplace();
        for (int32 Index = 0; Index < Patch.TrimNumCurves[Loop]; ++Index, ++Curve)
        {
            if (Curve >= Patch.TrimNumVertices.Size() || Curve >= Patch.TrimOrders.Size() || Curve >= Patch.TrimMin.Size() || Curve >= Patch.TrimMax.Size())
            {
                OutError = FString::Printf(TEXT("a NURBS patch's trim curve %d has no point count, order or range"), Curve);
                return false;
            }

            const int32 Count     = Patch.TrimNumVertices[Curve];
            const int32 Order     = Patch.TrimOrders[Curve];
            const int32 NumPoints = Math::Min(Math::Min(Patch.TrimU.Size(), Patch.TrimV.Size()), Patch.TrimW.IsEmpty() ? Patch.TrimV.Size() : Patch.TrimW.Size());
            if (Count <= 0 || Order <= 0 || static_cast<int64>(Count) + Order > Patch.TrimKnots.Size() - Knot || Count > NumPoints - Point)
            {
                OutError = FString::Printf(TEXT("a NURBS patch's trim curve %d of %d points and order %d runs past its knots or points"), Curve, Count, Order);
                return false;
            }

            FNURBSTrimCurve& TrimCurve = TrimLoop.Curves.Emplace();
            TrimCurve.Order    = Order;
            TrimCurve.Range[0] = Patch.TrimMin[Curve];
            TrimCurve.Range[1] = Patch.TrimMax[Curve];
            for (int32 Value = 0; Value < Count + Order; ++Value)
            {
                TrimCurve.Knots.Add(Patch.TrimKnots[Knot + Value]);
            }

            for (int32 Value = 0; Value < Count; ++Value)
            {
                TrimCurve.Points.Add(Patch.TrimU[Point + Value]);
                TrimCurve.Points.Add(Patch.TrimV[Point + Value]);
                TrimCurve.Points.Add(Patch.TrimW.IsEmpty() ? 1.0 : Patch.TrimW[Point + Value]);
            }

            Knot  += Count + Order;
            Point += Count;
        }
    }

    FNURBSTessellation Tessellation;
    if (!NURBS::Tessellate(Surface, SegmentsPerSpan, Tessellation, OutError))
    {
        return false;
    }

    for (double Value : Tessellation.Positions)
    {
        OutMesh.Positions.Add(static_cast<float>(Value));
    }

    // UVs from a UV parameter per control point, blended as the points blend, else the parameters across their range
    const FAlembicFloatParam& UVs = Patch.UVs;
    const bool bControlUVs = UVs.bPresent && !UVs.bIndexed && UVs.Extent == 2 && UVs.Values.Size() == Patch.NumU * Patch.NumV * 2;
    TArray<double> ControlUVs;
    for (int32 Index = 0; bControlUVs && Index < UVs.Values.Size(); ++Index)
    {
        ControlUVs.Add(UVs.Values[Index]);
    }

    double UMin = 0.0;
    double UMax = 1.0;
    double VMin = 0.0;
    double VMax = 1.0;
    NURBS::GetRange(Surface.UKnots, Surface.UCount, Surface.UOrder, Surface.URange, UMin, UMax);
    NURBS::GetRange(Surface.VKnots, Surface.VCount, Surface.VOrder, Surface.VRange, VMin, VMax);
    for (int32 Corner = 0; Corner < Tessellation.Triangles.Size(); ++Corner)
    {
        const int32  Vertex = Tessellation.Triangles[Corner];
        const double U      = Tessellation.Parameters[Vertex * 2];
        const double V      = Tessellation.Parameters[Vertex * 2 + 1];
        if (Corner % 3 == 0)
        {
            OutMesh.FaceCounts.Add(3);
        }

        OutMesh.FaceIndices.Add(Vertex);
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            OutMesh.Normals.Add(static_cast<float>(Tessellation.Normals[Vertex * 3 + Axis]));
        }

        double UV[2] = { UMax > UMin ? (U - UMin) / (UMax - UMin) : 0.0, VMax > VMin ? (V - VMin) / (VMax - VMin) : 0.0 };
        if (bControlUVs)
        {
            NURBS::EvaluateControlData(Surface, ControlUVs, 2, U, V, UV);
        }

        OutMesh.UVs.Add(static_cast<float>(UV[0]));
        OutMesh.UVs.Add(static_cast<float>(UV[1]));
    }

    return true;
}

bool AlembicSchemas::ReadLight(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, FAlembicLight& OutLight, FString& OutError)
{
    OutLight = FAlembicLight();
    int32 Compound = -1;
    if (!CheckSchema(Archive, Object, EAlembicSchema::Light, TEXT("a light"), Compound, OutError) || !ReadBounds(Archive, Compound, TEXT(".childBnds"), Selector, OutLight.ChildBounds, OutError))
    {
        return false;
    }

    const int32 Camera = Archive.FindProperty(Compound, FString(TEXT(".camera")));
    OutLight.bHasCamera = Camera >= 0 && Archive.GetProperty(Camera).Type == EAlembicPropertyType::Compound;
    return !OutLight.bHasCamera || ReadCameraCompound(Archive, Camera, Selector, OutLight.Camera, OutError);
}

// A string property's first sample's strings, empty when it isn't there
static bool ReadStringList(const FAlembicArchive& Archive, int32 Compound, const CHAR_T* Name, TArray<FString>& OutStrings, FString& OutError)
{
    OutStrings.Clear();
    const int32 Property = Archive.FindProperty(Compound, FString(Name));
    if (Property < 0 || Archive.GetProperty(Property).Type == EAlembicPropertyType::Compound || Archive.GetProperty(Property).DataType != EAlembicDataType::String ||
        Archive.GetProperty(Property).NumSamples == 0)
    {
        return true;
    }

    TArray<uint64> Dimensions;
    return Archive.ReadStrings(Property, 0, OutStrings, Dimensions, OutError);
}

// "first.rest" split at its first dot, as Alembic's material names are
static void SplitAtDot(const FString& Value, FString& OutFirst, FString& OutRest)
{
    const int32 Dot = Value.FindChar('.');
    OutFirst = Dot < 0 ? Value : Value.SubString(0, Dot);
    OutRest  = Dot < 0 ? FString() : Value.SubString(Dot + 1, Value.Length() - Dot - 1);
}

// Add a compound's properties not yet among Parameters by name, so the strongest compound's parameter of a name is kept
static void AddParameters(const FAlembicArchive& Archive, int32 Compound, TArray<int32>& InOutParameters)
{
    if (Compound < 0 || Archive.GetProperty(Compound).Type != EAlembicPropertyType::Compound)
    {
        return;
    }

    TSet<FString> Names;
    for (int32 Existing : InOutParameters)
    {
        Names.Add(Archive.GetProperty(Existing).Name);
    }

    for (int32 Child : Archive.GetProperty(Compound).Children)
    {
        bool bFound = false;
        Names.Add(Archive.GetProperty(Child).Name, &bFound);
        if (!bFound)
        {
            InOutParameters.Add(Child);
        }
    }
}

// Add pairs of a name and "node.output", split at its dot, whose names aren't there yet
static void AddPairs(const TArray<FString>& Pairs, TArray<FString>& InOutNames, TArray<FString>& InOutNodes, TArray<FString>& InOutOutputs)
{
    TSet<FString> Known;
    for (const FString& Name : InOutNames)
    {
        Known.Add(Name);
    }

    for (int32 Index = 0; Index + 1 < Pairs.Size(); Index += 2)
    {
        bool bKnown = false;
        Known.Add(Pairs[Index], &bKnown);
        if (!bKnown)
        {
            InOutNames.Add(Pairs[Index]);
            SplitAtDot(Pairs[Index + 1], InOutNodes.Emplace(), InOutOutputs.Emplace());
        }
    }
}

// Fold one material compound into a material, weaker than what's there: names and parameters it already has keep theirs
static bool FlattenCompound(const FAlembicArchive& Archive, int32 Compound, FAlembicMaterial& InOutMaterial, FString& OutError)
{
    InOutMaterial.Compounds.Add(Compound);

    // Shaders by "target.shaderType", from their names and from their parameter compounds, "target.shaderType.params"
    TArray<FString> Pairs;
    if (!ReadStringList(Archive, Compound, TEXT(".shaderNames"), Pairs, OutError))
    {
        return false;
    }

    TArray<FString> Keys;
    TArray<FString> Names;
    for (int32 Index = 0; Index + 1 < Pairs.Size(); Index += 2)
    {
        Keys.Add(Pairs[Index]);
        Names.Add(Pairs[Index + 1]);
    }

    static const FString ParamsSuffix(TEXT(".params"));
    for (int32 Child : Archive.GetProperty(Compound).Children)
    {
        const FString& Name = Archive.GetProperty(Child).Name;
        if (Archive.GetProperty(Child).Type == EAlembicPropertyType::Compound && Name.Length() > ParamsSuffix.Length() &&
            Name.SubString(Name.Length() - ParamsSuffix.Length(), ParamsSuffix.Length()) == ParamsSuffix && Name.FindChar('.') < Name.Length() - ParamsSuffix.Length())
        {
            Keys.Add(Name.SubString(0, Name.Length() - ParamsSuffix.Length()));
            Names.Add(FString());
        }
    }

    TMap<FString, int32> ShaderIndices;
    for (int32 Index = 0; Index < InOutMaterial.Shaders.Size(); ++Index)
    {
        ShaderIndices.Add(InOutMaterial.Shaders[Index].Target + TEXT(".") + InOutMaterial.Shaders[Index].ShaderType, Index);
    }

    for (int32 Index = 0; Index < Keys.Size(); ++Index)
    {
        FString Target;
        FString ShaderType;
        SplitAtDot(Keys[Index], Target, ShaderType);

        const int32 Found = ShaderIndices.FindOrAdd(Target + TEXT(".") + ShaderType, InOutMaterial.Shaders.Size());
        if (Found == InOutMaterial.Shaders.Size())
        {
            FAlembicShader& Added = InOutMaterial.Shaders.Emplace();
            Added.Target     = Target;
            Added.ShaderType = ShaderType;
        }

        FAlembicShader& Shader = InOutMaterial.Shaders[Found];
        Shader.Name = Shader.Name.IsEmpty() ? Names[Index] : Shader.Name;
        AddParameters(Archive, Archive.FindProperty(Compound, Keys[Index] + ParamsSuffix), Shader.Parameters);
    }

    // Network nodes, each a compound of "target", "type", "params" and ".connections" pairs of an input and "node.output"
    TMap<FString, int32> NodeIndices;
    for (int32 Index = 0; Index < InOutMaterial.Nodes.Size(); ++Index)
    {
        NodeIndices.Add(InOutMaterial.Nodes[Index].Name, Index);
    }

    const int32 Nodes = Archive.FindProperty(Compound, FString(TEXT(".nodes")));
    for (int32 NodeProperty : Nodes >= 0 ? Archive.GetProperty(Nodes).Children : TArray<int32>())
    {
        if (Archive.GetProperty(NodeProperty).Type != EAlembicPropertyType::Compound)
        {
            continue;
        }

        const int32 Found = NodeIndices.FindOrAdd(Archive.GetProperty(NodeProperty).Name, InOutMaterial.Nodes.Size());
        if (Found == InOutMaterial.Nodes.Size())
        {
            InOutMaterial.Nodes.Emplace().Name = Archive.GetProperty(NodeProperty).Name;
        }

        FAlembicMaterialNode& Node = InOutMaterial.Nodes[Found];

        TArray<FString> Target;
        TArray<FString> Type;
        TArray<FString> Connections;
        if (!ReadStringList(Archive, NodeProperty, TEXT("target"), Target, OutError) || !ReadStringList(Archive, NodeProperty, TEXT("type"), Type, OutError) ||
            !ReadStringList(Archive, NodeProperty, TEXT(".connections"), Connections, OutError))
        {
            return false;
        }

        Node.Target = Node.Target.IsEmpty() && !Target.IsEmpty() ? Target[0] : Node.Target;
        Node.Type   = Node.Type.IsEmpty() && !Type.IsEmpty() ? Type[0] : Node.Type;
        AddParameters(Archive, Archive.FindProperty(NodeProperty, FString(TEXT("params"))), Node.Parameters);
        AddPairs(Connections, Node.Inputs, Node.ConnectedNodes, Node.ConnectedOutputs);
    }

    // Terminals, "target.shaderType" and "node.output", and the interface, a parameter name and "node.parameter"
    TArray<FString> Terminals;
    TArray<FString> Interface;
    if (!ReadStringList(Archive, Compound, TEXT(".terminals"), Terminals, OutError) || !ReadStringList(Archive, Compound, TEXT(".interface"), Interface, OutError))
    {
        return false;
    }

    AddPairs(Terminals, InOutMaterial.Terminals, InOutMaterial.TerminalNodes, InOutMaterial.TerminalOutputs);
    AddPairs(Interface, InOutMaterial.Interface, InOutMaterial.InterfaceNodes, InOutMaterial.InterfaceNodeParameters);
    const int32 InterfaceParams = Archive.FindProperty(Compound, FString(TEXT(".interfaceParams")));
    for (int32 Index = InOutMaterial.InterfaceParameters.Size(); Index < InOutMaterial.Interface.Size(); ++Index)
    {
        InOutMaterial.InterfaceParameters.Add(Archive.FindProperty(InterfaceParams, InOutMaterial.Interface[Index]));
    }

    return true;
}

// A material object and the material objects above it, strongest first
static bool FlattenMaterialObject(const FAlembicArchive& Archive, int32 Object, FAlembicMaterial& InOutMaterial, FString& OutError)
{
    for (int32 Current = Object; Current >= 0; Current = Archive.GetObjectAt(Current).Parent)
    {
        // One without its compound defines nothing
        const int32 Compound = AlembicSchemas::GetSchema(Archive, Current) == EAlembicSchema::Material ? AlembicSchemas::GetSchemaCompound(Archive, Current) : -1;
        if (Compound >= 0 && !FlattenCompound(Archive, Compound, InOutMaterial, OutError))
        {
            return false;
        }
    }

    return true;
}

FString AlembicSchemas::GetMaterialAssignment(const FAlembicArchive& Archive, int32 Object)
{
    TArray<FString> Strings;
    FString         Error;
    const int32     Property = Object >= 0 && Object < Archive.GetNumObjects() ? Archive.FindProperty(Archive.GetObjectAt(ResolveInstance(Archive, Object)).Properties, FString(TEXT(".material.assign"))) : -1;
    TArray<uint64>  Dimensions;
    if (Property < 0 || Archive.GetProperty(Property).Type != EAlembicPropertyType::Scalar || Archive.GetProperty(Property).DataType != EAlembicDataType::String ||
        Archive.GetProperty(Property).NumSamples == 0 || !Archive.ReadStrings(Property, 0, Strings, Dimensions, Error) || Strings.IsEmpty())
    {
        return FString();
    }

    return Strings[0];
}

bool AlembicSchemas::ReadMaterial(const FAlembicArchive& Archive, int32 Object, FAlembicMaterial& OutMaterial, FString& OutError)
{
    OutMaterial = FAlembicMaterial();
    int32 Compound = -1;
    return CheckSchema(Archive, Object, EAlembicSchema::Material, TEXT("a material"), Compound, OutError) && FlattenMaterialObject(Archive, ResolveInstance(Archive, Object), OutMaterial, OutError);
}

bool AlembicSchemas::ReadObjectMaterial(const FAlembicArchive& Archive, int32 Object, FAlembicMaterial& OutMaterial, FString& OutError)
{
    OutMaterial = FAlembicMaterial();
    if (Object < 0 || Object >= Archive.GetNumObjects())
    {
        OutError = FString::Printf(TEXT("there's no object %d"), Object);
        return false;
    }

    // The object's own material first
    const int32 Source = ResolveInstance(Archive, Object);
    const int32 Local  = Archive.FindProperty(Archive.GetObjectAt(Source).Properties, FString(TEXT(".material")));
    if (Local >= 0 && Archive.GetProperty(Local).Type == EAlembicPropertyType::Compound && !FlattenCompound(Archive, Local, OutMaterial, OutError))
    {
        return false;
    }

    // Then the material it's assigned, found by its path from the top, empty names skipped, and the materials above it
    const FString Path = GetMaterialAssignment(Archive, Object);
    if (Path.IsEmpty())
    {
        return true;
    }

    int32 Current = 0;
    for (int32 Start = 0; Current >= 0 && Start < Path.Length();)
    {
        int32 End = Path.FindChar('/', Start);
        End = End < 0 ? Path.Length() : End;
        if (End > Start)
        {
            Current = Archive.FindChild(Current, Path.SubString(Start, End - Start));
        }

        Start = End + 1;
    }

    return Current < 0 || GetSchema(Archive, Current) != EAlembicSchema::Material || FlattenMaterialObject(Archive, Current, OutMaterial, OutError);
}

const FAlembicShader* AlembicSchemas::FindShader(const FAlembicMaterial& Material, const FString& Target, const FString& ShaderType)
{
    for (const FAlembicShader& Shader : Material.Shaders)
    {
        if (Shader.Target == Target && Shader.ShaderType == ShaderType)
        {
            return &Shader;
        }
    }

    return nullptr;
}

int32 AlembicSchemas::FindParameter(const FAlembicArchive& Archive, const FAlembicShader& Shader, const FString& Name)
{
    for (int32 Parameter : Shader.Parameters)
    {
        if (Archive.GetProperty(Parameter).Name == Name)
        {
            return Parameter;
        }
    }

    return -1;
}

bool AlembicSchemas::ReadCollections(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, TArray<FAlembicCollection>& OutCollections, FString& OutError)
{
    OutCollections.Clear();
    int32 Compound = -1;
    if (!CheckSchema(Archive, Object, EAlembicSchema::Collections, TEXT("collections"), Compound, OutError))
    {
        return false;
    }

    // Each string array of the compound is a collection
    for (int32 Child : Archive.GetProperty(Compound).Children)
    {
        const FAlembicProperty& Property = Archive.GetProperty(Child);
        if (Property.Type != EAlembicPropertyType::Array || Property.DataType != EAlembicDataType::String || Property.Extent != 1)
        {
            continue;
        }

        FAlembicCollection& Collection = OutCollections.Emplace();
        Collection.Name = Property.Name;
        TArray<uint64> Dimensions;
        if (Property.NumSamples > 0 && !Archive.ReadStrings(Child, GetSample(Archive, Child, Selector), Collection.Paths, Dimensions, OutError))
        {
            return false;
        }
    }

    return true;
}
