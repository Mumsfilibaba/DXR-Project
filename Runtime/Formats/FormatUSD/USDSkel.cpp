#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "FormatUSD/USDSchemas.h"
#include "FormatUSD/USDSkel.h"

#include <cmath>
#include <cfloat>

// UsdSkel as OpenUSD 26.03 evaluates it, following its topology.cpp, skelDefinition.cpp, skeletonQuery.cpp, animMapper, animQueryImpl.cpp,
// skinningQuery.cpp, blendShapeQuery.cpp, cacheImpl.cpp, bindingAPI.cpp, bakeSkinning.cpp and utils.cpp, with Gf's matrix factoring and
// dual quaternions (Apache 2.0 modified, Copyright Pixar, see LICENSE-OpenUSD.md). Skinning transforms reach a prim's own joint order as
// UsdSkelBakeSkinning remaps them, a joint the skeleton doesn't have getting the identity

static constexpr double MinVectorLength     = 1.0e-10;
static constexpr double FactorEpsilon       = 1.0e-10;
static constexpr double JointScaleTolerance = 1.0e-6;
static constexpr float  BlendShapeEpsilon   = 1.0e-6f;
static constexpr int32  MaxForwardingDepth  = 16;
static constexpr int32  MaxOrthogonalizeIterations = 20;
static constexpr int32  MaxJacobiSweeps     = 50;

static constexpr uint32 SomeSourceValuesMapToTarget    = 0x1;
static constexpr uint32 AllSourceValuesMapToTarget     = 0x2;
static constexpr uint32 SourceOverridesAllTargetValues = 0x4;
static constexpr uint32 OrderedMap                     = 0x8;
static constexpr uint32 IdentityMap                    = AllSourceValuesMapToTarget | SourceOverridesAllTargetValues | OrderedMap;
static constexpr uint32 NonNullMap                     = SomeSourceValuesMapToTarget | AllSourceValuesMapToTarget;

struct FQuaternion
{
    double Real = 0.0;
    double Imaginary[3] = {};
};

struct FDualQuaternion
{
    FQuaternion Real;
    FQuaternion Dual;
};

struct FMatrix3d
{
    double M[3][3];
};

struct FSubShape
{
    int32 Shape = 0;
    float Weight = 0.0f;

    /** @brief The attribute holding the sub-shape's point offsets, empty for the null shape */
    FString Offsets;
};

// UsdSkelAnimMapper: maps values in a source order onto a target order, as one ordered run inside the target when the source is one, and
// through an index map otherwise
class FUSDAnimMapper
{
public:
    FUSDAnimMapper(const TArray<FString>& Source, const TArray<FString>& Target)
        : TargetSize(Target.Size())
    {
        if (Source.IsEmpty() || Target.IsEmpty())
        {
            return;
        }

        const int32 Position = Target.Find(Source[0]);
        if (Position >= 0 && Position + Source.Size() <= Target.Size())
        {
            bool bEqual = true;
            for (int32 Index = 0; Index < Source.Size() && bEqual; ++Index)
            {
                bEqual = Source[Index] == Target[Position + Index];
            }

            if (bEqual)
            {
                Offset = Position;
                Flags  = OrderedMap | AllSourceValuesMapToTarget | (Position == 0 && Source.Size() == Target.Size() ? SourceOverridesAllTargetValues : 0);
                return;
            }
        }

        // A name the target lists twice maps to its last place
        TMap<FString, int32> TargetIndices;
        for (int32 Index = 0; Index < Target.Size(); ++Index)
        {
            TargetIndices[Target[Index]] = Index;
        }

        TArray<bool> TargetMapped;
        TargetMapped.Reset(Target.Size(), false);
        int32 NumMapped = 0;
        IndexMap.Reset(Source.Size(), -1);
        for (int32 Index = 0; Index < Source.Size(); ++Index)
        {
            if (const int32* TargetIndex = TargetIndices.Find(Source[Index]))
            {
                IndexMap[Index] = *TargetIndex;
                TargetMapped[*TargetIndex] = true;
                ++NumMapped;
            }
        }

        Flags = NumMapped == Source.Size() ? AllSourceValuesMapToTarget : SomeSourceValuesMapToTarget;
        if (!TargetMapped.Contains(false))
        {
            Flags |= SourceOverridesAllTargetValues;
        }
    }

    NODISCARD bool IsNull() const
    {
        return (Flags & NonNullMap) == 0;
    }

    NODISCARD bool IsSparse() const
    {
        return (Flags & SourceOverridesAllTargetValues) == 0;
    }

    // The target keeps its values where the source doesn't reach, and is grown to the target order's size with Default
    template<typename ElementType>
    void Remap(const TArray<ElementType>& Source, TArray<ElementType>& InOutTarget, const ElementType& Default) const
    {
        if ((Flags & IdentityMap) == IdentityMap && Source.Size() == TargetSize)
        {
            InOutTarget = Source;
            return;
        }

        const int32 PreviousSize = InOutTarget.Size();
        InOutTarget.Resize(TargetSize);
        for (int32 Index = PreviousSize; Index < TargetSize; ++Index)
        {
            InOutTarget[Index] = Default;
        }

        if (IsNull())
        {
            return;
        }

        if ((Flags & OrderedMap) != 0)
        {
            const int32 Count = Math::Min(Source.Size(), TargetSize - Offset);
            for (int32 Index = 0; Index < Count; ++Index)
            {
                InOutTarget[Offset + Index] = Source[Index];
            }

            return;
        }

        const int32 Count = Math::Min(Source.Size(), IndexMap.Size());
        for (int32 Index = 0; Index < Count; ++Index)
        {
            if (IndexMap[Index] >= 0 && IndexMap[Index] < InOutTarget.Size())
            {
                InOutTarget[IndexMap[Index]] = Source[Index];
            }
        }
    }

private:
    int32         TargetSize = 0;
    int32         Offset     = 0;
    uint32        Flags      = 0;
    TArray<int32> IndexMap;
};

static FString GetParentPath(const FString& Path)
{
    const int32 Slash = Path.FindLast(TEXT("/"));
    return Slash <= 0 ? FString(TEXT("/")) : Path.SubString(0, Slash);
}

static const FUSDValue* GetField(const FUSDLayer& Stage, const FString& Path, const CHAR_T* Field)
{
    const FUSDSpec* Spec = USD::FindSpec(Stage, Path);
    return Spec ? USD::FindField(*Spec, Field) : nullptr;
}

static FString GetTypeName(const FUSDLayer& Stage, const FString& Path)
{
    const FUSDValue* TypeName = GetField(Stage, Path, TEXT("typeName"));
    return TypeName && !TypeName->Strings.IsEmpty() ? TypeName->Strings[0] : FString();
}

static bool IsPrim(const FUSDLayer& Stage, const FString& Path)
{
    const FUSDSpec* Spec = USD::FindSpec(Stage, Path);
    return Spec && Spec->Type == EUSDSpecType::Prim;
}

// UsdPrim::IsA: the prim's type is the schema or derives from it
static bool IsA(const FString& TypeName, const CHAR_T* Schema)
{
    if (TypeName == Schema)
    {
        return true;
    }

    const FUSDTypedSchema* Type = USDSchemas::FindTypedSchema(TypeName);
    TArray<FString> Bases;
    if (Type)
    {
        USDSchemas::AppendWords(Type->Bases, Bases);
    }

    return Bases.Contains(FString(Schema));
}

static bool IsActive(const FUSDLayer& Stage, const FString& Path)
{
    for (FString Current = Path; Current.Length() > 1; Current = GetParentPath(Current))
    {
        const FUSDValue* Active = GetField(Stage, Current, TEXT("active"));
        if (Active && !Active->Data.IsEmpty() && Active->Data[0] == 0)
        {
            return false;
        }
    }

    return true;
}

// UsdSkelIsSkinnablePrim
static bool IsSkinnable(const FString& TypeName)
{
    return IsA(TypeName, TEXT("Boundable")) && !IsA(TypeName, TEXT("Skeleton")) && !IsA(TypeName, TEXT("SkelRoot"));
}

static bool HasBindingAPI(const FUSDLayer& Stage, const FString& Path)
{
    const FUSDValue* Schemas = GetField(Stage, Path, TEXT("apiSchemas"));
    TArray<FString> Applied;
    USDSchemas::GetAppliedSchemas(GetTypeName(Stage, Path), Schemas && Schemas->Children && !Schemas->Children->IsEmpty() ? (*Schemas->Children)[0].Strings : TArray<FString>(), Applied);
    return Applied.Contains(FString(TEXT("SkelBindingAPI")));
}

static bool IsBlocked(const FUSDValue& Value)
{
    return Value.Type == EUSDValueType::ValueBlock || Value.Type == EUSDValueType::AnimationBlock;
}

// UsdAttribute::HasAuthoredValue: a default that isn't blocked, or time samples, or a spline
static bool HasAuthoredValue(const FUSDLayer& Stage, const FString& AttributePath)
{
    const FUSDSpec* Spec = USD::FindSpec(Stage, AttributePath);
    if (!Spec)
    {
        return false;
    }

    const FUSDValue* Samples = USD::FindField(*Spec, TEXT("timeSamples"));
    const FUSDValue* Spline  = USD::FindField(*Spec, TEXT("spline"));
    const FUSDValue* Default = USD::FindField(*Spec, TEXT("default"));
    return (Samples && Samples->Children && !Samples->Children->IsEmpty()) || (Spline && Spline->Children && !Spline->Children->IsEmpty()) || (Default && !IsBlocked(*Default));
}

// An attribute's value at the default time, which UsdSkel reads uniform properties at
static const FUSDValue* GetDefault(const FUSDLayer& Stage, const FString& AttributePath)
{
    const FUSDValue* Default = GetField(Stage, AttributePath, TEXT("default"));
    return Default && !IsBlocked(*Default) ? Default : nullptr;
}

static bool GetValueAt(const FUSDLayer& Stage, const FString& AttributePath, double Time, FUSDValue& OutValue)
{
    const FUSDSpec* Spec = USD::FindSpec(Stage, AttributePath);
    return Spec && USD::GetValueAtTime(*Spec, Time, OutValue) && !IsBlocked(OutValue);
}

static bool GetTokens(const FUSDLayer& Stage, const FString& AttributePath, TArray<FString>& OutTokens)
{
    const FUSDValue* Value = GetDefault(Stage, AttributePath);
    OutTokens = Value ? Value->Strings : TArray<FString>();
    return Value != nullptr;
}

static void ReadMatrices(const FUSDValue& Value, TArray<FDoubleMatrix>& OutMatrices)
{
    OutMatrices.Resize(Value.Type == EUSDValueType::Matrix4d ? USD::GetNumElements(Value) : 0);
    for (int32 Matrix = 0; Matrix < OutMatrices.Size(); ++Matrix)
    {
        for (int32 Index = 0; Index < 16; ++Index)
        {
            OutMatrices[Matrix].M[Index / 4][Index % 4] = USD::GetComponent(Value, Matrix * 16 + Index);
        }
    }
}

// UsdRelationship::GetForwardedTargets: a target that's itself a relationship gives its own targets in its place
static void AppendForwardedTargets(const FUSDLayer& Stage, const FString& RelationshipPath, int32 Depth, TArray<FString>& OutTargets)
{
    const FUSDValue* ListOp = GetField(Stage, RelationshipPath, TEXT("targetPaths"));
    if (!ListOp || !ListOp->Children || ListOp->Children->IsEmpty())
    {
        return;
    }

    for (const FString& Target : (*ListOp->Children)[0].Strings)
    {
        const FUSDSpec* Spec = Depth < MaxForwardingDepth ? USD::FindSpec(Stage, Target) : nullptr;
        if (Spec && Spec->Type == EUSDSpecType::Relationship)
        {
            AppendForwardedTargets(Stage, Target, Depth + 1, OutTargets);
        }
        else if (!OutTargets.Contains(Target))
        {
            OutTargets.Add(Target);
        }
    }
}

// UsdSkelBindingAPI::GetSkeleton and GetAnimationSource: true when the relationship authors targets, even none, its first target the prim
// it names when that's of Schema and empty otherwise
static bool GetBindingTarget(const FUSDLayer& Stage, const FString& RelationshipPath, const CHAR_T* Schema, FString& OutTarget)
{
    OutTarget = FString();
    TArray<FString> Targets;
    AppendForwardedTargets(Stage, RelationshipPath, 0, Targets);
    if (Targets.IsEmpty() && !GetField(Stage, RelationshipPath, TEXT("targetPaths")))
    {
        return false;
    }

    if (!Targets.IsEmpty() && IsPrim(Stage, Targets[0]) && IsA(GetTypeName(Stage, Targets[0]), Schema))
    {
        OutTarget = Targets[0];
    }

    return true;
}

// A joint name as SdfPath reads it: a prim path when each of its names is an identifier, so its ancestors can be found by name
static bool IsPrimPathToken(const FString& Joint)
{
    const int32 Start = Joint.StartsWith(TEXT("/")) ? 1 : 0;
    int32 NameStart = Start;
    for (int32 Index = Start; Index <= Joint.Length(); ++Index)
    {
        const CHAR_T Char = Index < Joint.Length() ? Joint[Index] : '/';
        if (Char == '/')
        {
            if (Index == NameStart || (Joint[NameStart] >= '0' && Joint[NameStart] <= '9'))
            {
                return false;
            }

            NameStart = Index + 1;
        }
        else if (!((Char >= 'a' && Char <= 'z') || (Char >= 'A' && Char <= 'Z') || (Char >= '0' && Char <= '9') || Char == '_' || static_cast<uint32>(Char) >= 0x80))
        {
            return false;
        }
    }

    return Joint.Length() > Start;
}

// UsdSkelTopology: each joint's parent is the nearest of its ancestor paths among the joints, the last of a name listed twice
static void ComputeParents(const TArray<FString>& Joints, TArray<int32>& OutParents)
{
    TMap<FString, int32> Indices;
    for (int32 Index = 0; Index < Joints.Size(); ++Index)
    {
        if (IsPrimPathToken(Joints[Index]))
        {
            Indices[Joints[Index]] = Index;
        }
    }

    OutParents.Reset(Joints.Size(), -1);
    for (int32 Index = 0; Index < Joints.Size(); ++Index)
    {
        if (!IsPrimPathToken(Joints[Index]))
        {
            continue;
        }

        for (FString Ancestor = Joints[Index]; OutParents[Index] < 0;)
        {
            const int32 Slash = Ancestor.FindLast(TEXT("/"));
            if (Slash <= 0)
            {
                break;
            }

            Ancestor = Ancestor.SubString(0, Slash);
            if (const int32* Parent = Indices.Find(Ancestor))
            {
                OutParents[Index] = *Parent;
            }
        }
    }
}

// The upper 3x3 of a transform as ExtractRotationMatrix gives it
static FMatrix3d GetUpper(const FDoubleMatrix& Matrix)
{
    FMatrix3d Result;
    for (int32 Row = 0; Row < 3; ++Row)
    {
        for (int32 Column = 0; Column < 3; ++Column)
        {
            Result.M[Row][Column] = Matrix.M[Row][Column];
        }
    }

    return Result;
}

static FMatrix3d Multiply3(const FMatrix3d& Left, const FMatrix3d& Right)
{
    FMatrix3d Result = {};
    for (int32 Row = 0; Row < 3; ++Row)
    {
        for (int32 Column = 0; Column < 3; ++Column)
        {
            for (int32 Index = 0; Index < 3; ++Index)
            {
                Result.M[Row][Column] += Left.M[Row][Index] * Right.M[Index][Column];
            }
        }
    }

    return Result;
}

// GfMatrix3d::GetInverse: a singular matrix inverts to the largest float's scale
static FMatrix3d Invert3(const FMatrix3d& Matrix)
{
    const double (&A)[3][3] = Matrix.M;
    const double Determinant = -(A[0][2] * A[1][1] * A[2][0]) + A[0][1] * A[1][2] * A[2][0] + A[0][2] * A[1][0] * A[2][1] - A[0][0] * A[1][2] * A[2][1] -
                               A[0][1] * A[1][0] * A[2][2] + A[0][0] * A[1][1] * A[2][2];
    FMatrix3d Result = {};
    if (std::fabs(Determinant) > 0.0)
    {
        const double Reciprocal = 1.0 / Determinant;
        Result.M[0][0] = (-(A[1][2] * A[2][1]) + A[1][1] * A[2][2]) * Reciprocal;
        Result.M[0][1] = (A[0][2] * A[2][1] - A[0][1] * A[2][2]) * Reciprocal;
        Result.M[0][2] = (-(A[0][2] * A[1][1]) + A[0][1] * A[1][2]) * Reciprocal;
        Result.M[1][0] = (A[1][2] * A[2][0] - A[1][0] * A[2][2]) * Reciprocal;
        Result.M[1][1] = (-(A[0][2] * A[2][0]) + A[0][0] * A[2][2]) * Reciprocal;
        Result.M[1][2] = (A[0][2] * A[1][0] - A[0][0] * A[1][2]) * Reciprocal;
        Result.M[2][0] = (-(A[1][1] * A[2][0]) + A[1][0] * A[2][1]) * Reciprocal;
        Result.M[2][1] = (A[0][1] * A[2][0] - A[0][0] * A[2][1]) * Reciprocal;
        Result.M[2][2] = (-(A[0][1] * A[1][0]) + A[0][0] * A[1][1]) * Reciprocal;
    }
    else
    {
        for (int32 Index = 0; Index < 3; ++Index)
        {
            Result.M[Index][Index] = FLT_MAX;
        }
    }

    return Result;
}

static FMatrix3d Transpose3(const FMatrix3d& Matrix)
{
    FMatrix3d Result;
    for (int32 Row = 0; Row < 3; ++Row)
    {
        for (int32 Column = 0; Column < 3; ++Column)
        {
            Result.M[Row][Column] = Matrix.M[Column][Row];
        }
    }

    return Result;
}

// The transform normals take: the inverse transpose of the upper 3x3
static FMatrix3d GetNormalTransform(const FDoubleMatrix& Matrix)
{
    return Transpose3(Invert3(GetUpper(Matrix)));
}

static double Dot3(const double* Left, const double* Right)
{
    return Left[0] * Right[0] + Left[1] * Right[1] + Left[2] * Right[2];
}

// GfVec3d::Normalize: a vector shorter than the minimum is divided by the minimum instead
static void Normalize3(double* Vector)
{
    const double Length = std::sqrt(Dot3(Vector, Vector));
    const double Divisor = Length > MinVectorLength ? Length : MinVectorLength;
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        Vector[Axis] /= Divisor;
    }
}

static void NormalizeFloat3(float* Vector)
{
    const float Length = std::sqrt(Vector[0] * Vector[0] + Vector[1] * Vector[1] + Vector[2] * Vector[2]);
    const float Divisor = Length > static_cast<float>(MinVectorLength) ? Length : static_cast<float>(MinVectorLength);
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        Vector[Axis] /= Divisor;
    }
}

// GfOrthogonalizeBasis with normalization, the rows of a 3x3 made orthonormal by iterated averaging
static void Orthonormalize(FMatrix3d& Matrix)
{
    double (&Rows)[3][3] = Matrix.M;
    for (int32 Row = 0; Row < 3; ++Row)
    {
        Normalize3(Rows[Row]);
    }

    double A[3][3];
    for (int32 Row = 0; Row < 3; ++Row)
    {
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            A[Row][Axis] = Rows[Row][Axis];
        }
    }

    for (int32 First = 0; First < 3; ++First)
    {
        for (int32 Second = First + 1; Second < 3; ++Second)
        {
            double Difference[3] = { A[First][0] - A[Second][0], A[First][1] - A[Second][1], A[First][2] - A[Second][2] };
            if (Dot3(Difference, Difference) <= MinVectorLength * MinVectorLength)
            {
                return;
            }
        }
    }

    for (int32 Iteration = 0; Iteration < MaxOrthogonalizeIterations; ++Iteration)
    {
        double B[3][3];
        double C[3][3];
        for (int32 Row = 0; Row < 3; ++Row)
        {
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                B[Row][Axis] = Rows[Row][Axis];
            }

            for (int32 Other = 0; Other < 3; ++Other)
            {
                if (Other != Row)
                {
                    const double Projection = Dot3(A[Other], B[Row]);
                    for (int32 Axis = 0; Axis < 3; ++Axis)
                    {
                        B[Row][Axis] -= Projection * A[Other][Axis];
                    }
                }
            }

            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                C[Row][Axis] = 0.5 * (Rows[Row][Axis] + B[Row][Axis]);
            }

            Normalize3(C[Row]);
        }

        double Error = 0.0;
        for (int32 Row = 0; Row < 3; ++Row)
        {
            double Difference[3] = { Rows[Row][0] - C[Row][0], Rows[Row][1] - C[Row][1], Rows[Row][2] - C[Row][2] };
            Error += Dot3(Difference, Difference);
        }

        if (Error < MinVectorLength * MinVectorLength)
        {
            break;
        }

        for (int32 Row = 0; Row < 3; ++Row)
        {
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                Rows[Row][Axis] = C[Row][Axis];
                A[Row][Axis]    = C[Row][Axis];
            }
        }
    }
}

// GfMatrix3d::ExtractRotationQuaternion
static FQuaternion ExtractRotation(const FMatrix3d& Matrix)
{
    const double (&M)[3][3] = Matrix.M;
    int32 Largest = 0;
    if (M[0][0] > M[1][1])
    {
        Largest = M[0][0] > M[2][2] ? 0 : 2;
    }
    else
    {
        Largest = M[1][1] > M[2][2] ? 1 : 2;
    }

    FQuaternion Result;
    if (M[0][0] + M[1][1] + M[2][2] > M[Largest][Largest])
    {
        Result.Real = 0.5 * std::sqrt(M[0][0] + M[1][1] + M[2][2] + 1.0);
        Result.Imaginary[0] = (M[1][2] - M[2][1]) / (4.0 * Result.Real);
        Result.Imaginary[1] = (M[2][0] - M[0][2]) / (4.0 * Result.Real);
        Result.Imaginary[2] = (M[0][1] - M[1][0]) / (4.0 * Result.Real);
    }
    else
    {
        const int32  J = (Largest + 1) % 3;
        const int32  K = (Largest + 2) % 3;
        const double Q = 0.5 * std::sqrt(M[Largest][Largest] - M[J][J] - M[K][K] + 1.0);
        Result.Imaginary[Largest] = Q;
        Result.Imaginary[J]       = (M[Largest][J] + M[J][Largest]) / (4.0 * Q);
        Result.Imaginary[K]       = (M[K][Largest] + M[Largest][K]) / (4.0 * Q);
        Result.Real               = (M[J][K] - M[K][J]) / (4.0 * Q);
    }

    Result.Real = Math::Clamp(Result.Real, -1.0, 1.0);
    return Result;
}

// GfMatrix4d::_Jacobi3: the eigenvalues and eigenvectors of a symmetric 3x3, the eigenvectors as its columns
static void Jacobi3(const FMatrix3d& Matrix, double (&OutValues)[3], double (&OutVectors)[3][3])
{
    double A[3][3];
    for (int32 Row = 0; Row < 3; ++Row)
    {
        for (int32 Column = 0; Column < 3; ++Column)
        {
            A[Row][Column]          = Matrix.M[Row][Column];
            OutVectors[Row][Column] = Row == Column ? 1.0 : 0.0;
        }

        OutValues[Row] = Matrix.M[Row][Row];
    }

    double B[3] = { OutValues[0], OutValues[1], OutValues[2] };
    double Z[3] = {};
    for (int32 Sweep = 0; Sweep < MaxJacobiSweeps; ++Sweep)
    {
        double Sum = 0.0;
        for (int32 P = 0; P < 2; ++P)
        {
            for (int32 Q = P + 1; Q < 3; ++Q)
            {
                Sum += std::fabs(A[P][Q]);
            }
        }

        if (Sum == 0.0)
        {
            return;
        }

        const double Threshold = Sweep < 3 ? 0.2 * Sum / 9.0 : 0.0;
        for (int32 P = 0; P < 3; ++P)
        {
            for (int32 Q = P + 1; Q < 3; ++Q)
            {
                double G = 100.0 * std::fabs(A[P][Q]);
                if (Sweep > 3 && std::fabs(OutValues[P]) + G == std::fabs(OutValues[P]) && std::fabs(OutValues[Q]) + G == std::fabs(OutValues[Q]))
                {
                    A[P][Q] = 0.0;
                }
                else if (std::fabs(A[P][Q]) > Threshold)
                {
                    double H = OutValues[Q] - OutValues[P];
                    double T = 0.0;
                    if (std::fabs(H) + G == std::fabs(H))
                    {
                        T = A[P][Q] / H;
                    }
                    else
                    {
                        const double Theta = 0.5 * H / A[P][Q];
                        T = 1.0 / (std::fabs(Theta) + std::sqrt(1.0 + Theta * Theta));
                        T = Theta < 0.0 ? -T : T;
                    }

                    const double C   = 1.0 / std::sqrt(1.0 + T * T);
                    const double S   = T * C;
                    const double Tau = S / (1.0 + C);
                    H = T * A[P][Q];
                    Z[P] -= H;
                    Z[Q] += H;
                    OutValues[P] -= H;
                    OutValues[Q] += H;
                    A[P][Q] = 0.0;

                    const auto Rotate = [S, Tau](double& First, double& Second)
                    {
                        const double GValue = First;
                        const double HValue = Second;
                        First  = GValue - S * (HValue + GValue * Tau);
                        Second = HValue + S * (GValue - HValue * Tau);
                    };

                    for (int32 J = 0; J < P; ++J)
                    {
                        Rotate(A[J][P], A[J][Q]);
                    }

                    for (int32 J = P + 1; J < Q; ++J)
                    {
                        Rotate(A[P][J], A[J][Q]);
                    }

                    for (int32 J = Q + 1; J < 3; ++J)
                    {
                        Rotate(A[P][J], A[Q][J]);
                    }

                    for (int32 J = 0; J < 3; ++J)
                    {
                        Rotate(OutVectors[J][P], OutVectors[J][Q]);
                    }
                }
            }
        }

        for (int32 P = 0; P < 3; ++P)
        {
            B[P] += Z[P];
            OutValues[P] = B[P];
            Z[P] = 0.0;
        }
    }
}

// GfMatrix4d::Factor's rotation-and-shear factor U and translation T, false for a singular matrix
static bool Factor(const FDoubleMatrix& Matrix, FMatrix3d& OutU, double (&OutTranslation)[3])
{
    const FMatrix3d A = GetUpper(Matrix);
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        OutTranslation[Axis] = Matrix.M[3][Axis];
    }

    const double Determinant = A.M[0][0] * (A.M[1][1] * A.M[2][2] - A.M[1][2] * A.M[2][1]) - A.M[0][1] * (A.M[1][0] * A.M[2][2] - A.M[1][2] * A.M[2][0]) +
                               A.M[0][2] * (A.M[1][0] * A.M[2][1] - A.M[1][1] * A.M[2][0]);
    const double Sign = Determinant < 0.0 ? -1.0 : 1.0;

    double    Values[3];
    FMatrix3d R;
    Jacobi3(Multiply3(A, Transpose3(A)), Values, R.M);

    FMatrix3d InverseScale = {};
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        const double Scale = Values[Axis] < FactorEpsilon ? Sign * FactorEpsilon : Sign * std::sqrt(Values[Axis]);
        InverseScale.M[Axis][Axis] = 1.0 / Scale;
    }

    OutU = Multiply3(Multiply3(Multiply3(R, InverseScale), Transpose3(R)), A);
    return Determinant * Sign >= FactorEpsilon;
}

static FQuaternion MultiplyQuaternions(const FQuaternion& Left, const FQuaternion& Right)
{
    const double* I1 = Left.Imaginary;
    const double* I2 = Right.Imaginary;
    FQuaternion Result;
    Result.Real         = Left.Real * Right.Real - Dot3(I1, I2);
    Result.Imaginary[0] = Left.Real * I2[0] + Right.Real * I1[0] + (I1[1] * I2[2] - I1[2] * I2[1]);
    Result.Imaginary[1] = Left.Real * I2[1] + Right.Real * I1[1] + (I1[2] * I2[0] - I1[0] * I2[2]);
    Result.Imaginary[2] = Left.Real * I2[2] + Right.Real * I1[2] + (I1[0] * I2[1] - I1[1] * I2[0]);
    return Result;
}

static double DotQuaternions(const FQuaternion& Left, const FQuaternion& Right)
{
    return Left.Real * Right.Real + Dot3(Left.Imaginary, Right.Imaginary);
}

static void AddScaled(FQuaternion& InOut, const FQuaternion& Quaternion, double Scale)
{
    InOut.Real += Quaternion.Real * Scale;
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        InOut.Imaginary[Axis] += Quaternion.Imaginary[Axis] * Scale;
    }
}

static void ScaleQuaternion(FQuaternion& InOut, double Scale)
{
    InOut.Real *= Scale;
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        InOut.Imaginary[Axis] *= Scale;
    }
}

// GfQuatd::Normalize: one shorter than the minimum becomes the identity
static void NormalizeQuaternion(FQuaternion& InOut)
{
    const double Length = std::sqrt(DotQuaternions(InOut, InOut));
    if (Length < MinVectorLength)
    {
        InOut = FQuaternion();
        InOut.Real = 1.0;
        return;
    }

    ScaleQuaternion(InOut, 1.0 / Length);
}

// GfQuatd::Transform, which divides by the squared length so the quaternion needn't be a unit one
static void RotatePoint(const FQuaternion& Quaternion, const double (&Point)[3], double (&OutPoint)[3])
{
    const double* I = Quaternion.Imaginary;
    const double ImaginaryDot = Dot3(I, I);
    const double RealSquared  = Quaternion.Real * Quaternion.Real;
    const double PointDot     = Dot3(I, Point);
    const double Cross[3]     = { I[1] * Point[2] - I[2] * Point[1], I[2] * Point[0] - I[0] * Point[2], I[0] * Point[1] - I[1] * Point[0] };
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        OutPoint[Axis] = (2.0 * PointDot * I[Axis] + (RealSquared - ImaginaryDot) * Point[Axis] + 2.0 * Quaternion.Real * Cross[Axis]) / (RealSquared + ImaginaryDot);
    }
}

static FDualQuaternion MakeDualQuaternion(const FQuaternion& Rotation, const double (&Translation)[3])
{
    FQuaternion Pure;
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        Pure.Imaginary[Axis] = 0.5 * Translation[Axis];
    }

    FDualQuaternion Result;
    Result.Real = Rotation;
    Result.Dual = MultiplyQuaternions(Pure, Rotation);
    return Result;
}

// GfDualQuatd::Normalize: a real part shorter than the minimum makes the identity
static void NormalizeDualQuaternion(FDualQuaternion& InOut)
{
    const double Length = std::sqrt(DotQuaternions(InOut.Real, InOut.Real));
    if (Length < MinVectorLength)
    {
        InOut = FDualQuaternion();
        InOut.Real.Real = 1.0;
        return;
    }

    ScaleQuaternion(InOut.Real, 1.0 / Length);
    ScaleQuaternion(InOut.Dual, 1.0 / Length);
    AddScaled(InOut.Dual, InOut.Real, -DotQuaternions(InOut.Real, InOut.Dual));
}

// GfDualQuatd::Transform: the real part's rotation, then the translation the dual part holds
static void TransformByDualQuaternion(const FDualQuaternion& Quaternion, const double (&Point)[3], double (&OutPoint)[3])
{
    RotatePoint(Quaternion.Real, Point, OutPoint);
    const double  R1 = Quaternion.Dual.Real;
    const double  R2 = Quaternion.Real.Real;
    const double* I1 = Quaternion.Dual.Imaginary;
    const double* I2 = Quaternion.Real.Imaginary;
    OutPoint[0] += -2.0 * (R1 * I2[0] - R2 * I1[0] + (I1[1] * I2[2] - I1[2] * I2[1]));
    OutPoint[1] += -2.0 * (R1 * I2[1] - R2 * I1[1] + (I1[2] * I2[0] - I1[0] * I2[2]));
    OutPoint[2] += -2.0 * (R1 * I2[2] - R2 * I1[2] + (I1[0] * I2[1] - I1[1] * I2[0]));
}

static bool IsIdentity3(const FMatrix3d& Matrix)
{
    for (int32 Row = 0; Row < 3; ++Row)
    {
        for (int32 Column = 0; Column < 3; ++Column)
        {
            if (std::fabs(Matrix.M[Row][Column] - (Row == Column ? 1.0 : 0.0)) >= JointScaleTolerance)
            {
                return false;
            }
        }
    }

    return true;
}

// The joint with the most weight on a point, the first of equals; -1 when none of its joints is in range
static int32 GetPivotJoint(const int32* Indices, const float* Weights, int32 Count, int32 NumJoints)
{
    int32 Pivot = -1;
    float Most  = -1.0f;
    for (int32 Influence = 0; Influence < Count; ++Influence)
    {
        if (Indices[Influence] >= 0 && Indices[Influence] < NumJoints && (Pivot < 0 || Most < Weights[Influence]))
        {
            Most  = Weights[Influence];
            Pivot = Indices[Influence];
        }
    }

    return Pivot;
}

static void ConvertToDualQuaternions(const TArray<FDoubleMatrix>& Transforms, TArray<FDualQuaternion>& OutQuaternions, TArray<FMatrix3d>& OutScales, bool& bOutScaled)
{
    bOutScaled = false;
    OutQuaternions.Resize(Transforms.Size());
    OutScales.Resize(Transforms.Size());
    for (int32 Joint = 0; Joint < Transforms.Size(); ++Joint)
    {
        FMatrix3d U;
        double    Translation[3];
        if (!Factor(Transforms[Joint], U, Translation))
        {
            OutQuaternions[Joint] = FDualQuaternion();
            OutScales[Joint]      = FMatrix3d{ { { 1.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0 }, { 0.0, 0.0, 1.0 } } };
            continue;
        }

        Orthonormalize(U);
        OutQuaternions[Joint] = MakeDualQuaternion(ExtractRotation(U), Translation);

        // The scale left when the rotation and translation are taken out, the joint's transform times their inverse
        FDoubleMatrix Rigid = DoubleMatrix::MakeIdentity();
        for (int32 Row = 0; Row < 3; ++Row)
        {
            for (int32 Column = 0; Column < 3; ++Column)
            {
                Rigid.M[Row][Column] = U.M[Row][Column];
            }

            Rigid.M[3][Row] = Translation[Row];
        }

        FMatrix3d Scale = GetUpper(DoubleMatrix::Multiply(Transforms[Joint], DoubleMatrix::Invert(Rigid)));
        for (int32 Row = 0; Row < 3; ++Row)
        {
            for (int32 Column = 0; Column < 3; ++Column)
            {
                Scale.M[Row][Column] = static_cast<float>(Scale.M[Row][Column]);
            }
        }

        OutScales[Joint] = Scale;
        bOutScaled = bOutScaled || !IsIdentity3(Scale);
    }
}

// UsdSkelSkinningQuery::ComputeVaryingJointInfluences: constant influences repeated for every point
static bool GetVaryingInfluences(const FUSDSkinBinding& Binding, int32 NumPoints, TArray<int32>& OutIndices, TArray<float>& OutWeights, FString& OutError)
{
    if (!Binding.bJointInfluences)
    {
        OutError = FString(TEXT("it has no valid joint influences"));
        return false;
    }

    const int32 Count = Binding.InfluencesPerPoint;
    if (Binding.bConstant)
    {
        OutIndices.Reset(NumPoints * Count, 0);
        OutWeights.Reset(NumPoints * Count, 0.0f);
        for (int32 Point = 0; Point < NumPoints; ++Point)
        {
            for (int32 Influence = 0; Influence < Count; ++Influence)
            {
                OutIndices[Point * Count + Influence] = Binding.JointIndices[Influence];
                OutWeights[Point * Count + Influence] = Binding.JointWeights[Influence];
            }
        }

        return true;
    }

    if (Binding.JointIndices.Size() != NumPoints * Count)
    {
        OutError = FString::Printf(TEXT("it has %d joint influences, but %d points of %d influences need %d"), Binding.JointIndices.Size(), NumPoints, Count, NumPoints * Count);
        return false;
    }

    OutIndices = Binding.JointIndices;
    OutWeights = Binding.JointWeights;
    return true;
}

// The skinning transforms in the order the binding's joint indices count in: through its own joint order when it has one
static void OrderTransforms(const FUSDSkinBinding& Binding, const FUSDSkeleton& Skeleton, const TArray<FDoubleMatrix>& Transforms, TArray<FDoubleMatrix>& OutTransforms)
{
    OutTransforms.Clear();
    if (!Binding.bJointOrder)
    {
        OutTransforms = Transforms;
        return;
    }

    const FUSDAnimMapper Mapper(Skeleton.Joints, Binding.Joints);
    Mapper.Remap(Transforms, OutTransforms, DoubleMatrix::MakeIdentity());
}

static bool CheckJointIndices(const TArray<int32>& Indices, int32 NumJoints, FString& OutError)
{
    for (int32 Index = 0; Index < Indices.Size(); ++Index)
    {
        if (Indices[Index] < 0 || Indices[Index] >= NumJoints)
        {
            OutError = FString::Printf(TEXT("joint index %d at influence %d isn't one of its %d joints"), Indices[Index], Index, NumJoints);
            return false;
        }
    }

    return true;
}

// UsdGeomPrimvar::ComputeFlattened: the values through the primvar's indices when it has them, ElementSize values an index
static bool ComputeFlattened(const FUSDLayer& Stage, const FString& AttributePath, double Time, int32 ElementSize, TArray<double>& OutValues)
{
    FUSDValue Value;
    if (!GetValueAt(Stage, AttributePath, Time, Value))
    {
        return false;
    }

    const int32 NumValues = USD::GetNumElements(Value) * Math::Max(USD::GetNumComponents(Value.Type), 1);
    FUSDValue Indices;
    if (!GetValueAt(Stage, AttributePath + TEXT(":indices"), Time, Indices))
    {
        OutValues.Resize(NumValues);
        for (int32 Index = 0; Index < NumValues; ++Index)
        {
            OutValues[Index] = USD::GetComponent(Value, Index);
        }

        return true;
    }

    OutValues.Clear();
    for (int32 Index = 0; Index < USD::GetNumElements(Indices); ++Index)
    {
        const int32 Element = static_cast<int32>(USD::GetComponent(Indices, Index));
        if (Element < 0 || (Element + 1) * ElementSize > NumValues)
        {
            return false;
        }

        for (int32 Component = 0; Component < ElementSize; ++Component)
        {
            OutValues.Add(USD::GetComponent(Value, Element * ElementSize + Component));
        }
    }

    return true;
}

static int32 GetElementSize(const FUSDLayer& Stage, const FString& AttributePath)
{
    const FUSDValue* Size = GetField(Stage, AttributePath, TEXT("elementSize"));
    return Size && USD::GetNumElements(*Size) > 0 ? static_cast<int32>(USD::GetComponent(*Size, 0)) : 1;
}

static FString GetInterpolation(const FUSDLayer& Stage, const FString& AttributePath)
{
    const FUSDValue* Interpolation = GetField(Stage, AttributePath, TEXT("interpolation"));
    return Interpolation && !Interpolation->Strings.IsEmpty() ? Interpolation->Strings[0] : FString(TEXT("constant"));
}

// The binding properties UsdSkelCache carries down from a SkelRoot, each the attribute or relationship nearest above that authors it
struct FBindingKey
{
    FString Skeleton;
    FString JointIndices;
    FString JointWeights;
    FString SkinningMethod;
    FString GeomBindTransform;
    FString Joints;
    FString BlendShapes;
    FString BlendShapeTargets;
};

bool USDSkel::ReadSkeleton(const FUSDLayer& Stage, const FString& Path, FUSDSkeleton& OutSkeleton, FString& OutError)
{
    OutSkeleton      = FUSDSkeleton();
    OutSkeleton.Path = Path;
    if (!IsPrim(Stage, Path) || !IsA(GetTypeName(Stage, Path), TEXT("Skeleton")))
    {
        OutError = FString::Printf(TEXT("'%s' isn't a Skeleton"), *Path);
        return false;
    }

    if (!IsActive(Stage, Path))
    {
        OutError = FString::Printf(TEXT("'%s' is inactive"), *Path);
        return false;
    }

    GetTokens(Stage, Path + TEXT(".joints"), OutSkeleton.Joints);
    ComputeParents(OutSkeleton.Joints, OutSkeleton.Parents);
    for (int32 Joint = 0; Joint < OutSkeleton.Parents.Size(); ++Joint)
    {
        const int32 Parent = OutSkeleton.Parents[Joint];
        if (Parent == Joint)
        {
            OutError = FString::Printf(TEXT("'%s' has joint %d as its own parent"), *Path, Joint);
            return false;
        }

        if (Parent > Joint)
        {
            OutError = FString::Printf(TEXT("'%s' lists joint %d before its parent %d, where parents must come first"), *Path, Joint, Parent);
            return false;
        }
    }

    // The bind and rest poses count only with a transform for each joint
    if (const FUSDValue* Bind = GetDefault(Stage, Path + TEXT(".bindTransforms")))
    {
        ReadMatrices(*Bind, OutSkeleton.BindTransforms);
    }

    if (const FUSDValue* Rest = GetDefault(Stage, Path + TEXT(".restTransforms")))
    {
        ReadMatrices(*Rest, OutSkeleton.RestTransforms);
    }

    if (OutSkeleton.BindTransforms.Size() != OutSkeleton.Joints.Size())
    {
        OutSkeleton.BindTransforms.Clear();
    }

    if (OutSkeleton.RestTransforms.Size() != OutSkeleton.Joints.Size())
    {
        OutSkeleton.RestTransforms.Clear();
    }

    // UsdSkelBindingAPI::GetInheritedAnimationSource, from the skeleton up
    for (FString Current = Path; Current.Length() > 1; Current = GetParentPath(Current))
    {
        FString Animation;
        if (HasBindingAPI(Stage, Current) && GetBindingTarget(Stage, Current + TEXT(".skel:animationSource"), TEXT("SkelAnimation"), Animation))
        {
            OutSkeleton.AnimationPath = !Animation.IsEmpty() && IsActive(Stage, Animation) ? Animation : FString();
            break;
        }
    }

    return true;
}

bool USDSkel::GetBinding(const FUSDLayer& Stage, const FString& Path, double Time, FUSDSkinBinding& OutBinding, TArray<FString>& OutWarnings)
{
    OutBinding = FUSDSkinBinding();

    // UsdSkelCache populates from each SkelRoot down, the outermost first, so a prim under nested roots takes the outermost's traversal
    FString Root;
    for (FString Current = GetParentPath(Path); Current.Length() > 1; Current = GetParentPath(Current))
    {
        if (IsA(GetTypeName(Stage, Current), TEXT("SkelRoot")))
        {
            Root = Current;
        }
    }

    if (Root.IsEmpty() || !IsSkinnable(GetTypeName(Stage, Path)))
    {
        return false;
    }

    TArray<FString> Chain;
    for (FString Current = Path; Current != Root; Current = GetParentPath(Current))
    {
        Chain.Insert(0, Current);
    }

    Chain.Insert(0, Root);

    // The traversal stops at a prim that isn't imageable, and below a skinnable one
    FBindingKey Key;
    for (const FString& Prim : Chain)
    {
        const FString TypeName = GetTypeName(Stage, Prim);
        if (!IsA(TypeName, TEXT("Imageable")) || (Prim != Path && IsSkinnable(TypeName)))
        {
            return false;
        }

        if (!HasBindingAPI(Stage, Prim))
        {
            continue;
        }

        FString Skeleton;
        if (GetBindingTarget(Stage, Prim + TEXT(".skel:skeleton"), TEXT("Skeleton"), Skeleton))
        {
            Key.Skeleton = Skeleton;
        }

        const auto Override = [&Stage, &Prim](const CHAR_T* Name, FString& InOutAttribute)
        {
            const FString Attribute = Prim + TEXT(".") + Name;
            if (HasAuthoredValue(Stage, Attribute))
            {
                InOutAttribute = Attribute;
            }
        };

        Override(TEXT("primvars:skel:jointIndices"), Key.JointIndices);
        Override(TEXT("primvars:skel:jointWeights"), Key.JointWeights);
        Override(TEXT("primvars:skel:skinningMethod"), Key.SkinningMethod);
        Override(TEXT("primvars:skel:geomBindTransform"), Key.GeomBindTransform);
        Override(TEXT("skel:joints"), Key.Joints);
        if (IsSkinnable(TypeName))
        {
            Override(TEXT("skel:blendShapes"), Key.BlendShapes);
            if (GetField(Stage, Prim + TEXT(".skel:blendShapeTargets"), TEXT("targetPaths")))
            {
                Key.BlendShapeTargets = Prim + TEXT(".skel:blendShapeTargets");
            }
        }
    }

    if (Key.Skeleton.IsEmpty())
    {
        return false;
    }

    OutBinding.SkeletonPath = Key.Skeleton;

    // Joint influences count only when both are authored as primvars of one element size and interpolation, constant or per point
    if (!Key.JointIndices.IsEmpty() && !Key.JointWeights.IsEmpty())
    {
        const int32   IndicesSize          = GetElementSize(Stage, Key.JointIndices);
        const int32   WeightsSize          = GetElementSize(Stage, Key.JointWeights);
        const FString IndicesInterpolation = GetInterpolation(Stage, Key.JointIndices);
        const FString WeightsInterpolation = GetInterpolation(Stage, Key.JointWeights);
        TArray<double> Indices;
        TArray<double> Weights;
        if (IndicesSize != WeightsSize)
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s' has joint indices of element size %d but joint weights of %d, so they're left out"), *Path, IndicesSize, WeightsSize));
        }
        else if (IndicesSize <= 0)
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s' has joint influences of element size %d, so they're left out"), *Path, IndicesSize));
        }
        else if (IndicesInterpolation != WeightsInterpolation)
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s' has joint indices of %s interpolation but joint weights of %s, so they're left out"), *Path, *IndicesInterpolation, *WeightsInterpolation));
        }
        else if (IndicesInterpolation != TEXT("constant") && IndicesInterpolation != TEXT("vertex"))
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s' has joint influences of %s interpolation, where only constant and vertex are valid, so they're left out"), *Path, *IndicesInterpolation));
        }
        else if (!ComputeFlattened(Stage, Key.JointIndices, Time, IndicesSize, Indices) || !ComputeFlattened(Stage, Key.JointWeights, Time, WeightsSize, Weights))
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s' has joint influences whose values or indices can't be read, so they're left out"), *Path));
        }
        else if (Indices.Size() != Weights.Size() || Indices.Size() % IndicesSize != 0 || (IndicesInterpolation == TEXT("constant") && Indices.Size() != IndicesSize))
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s' has %d joint indices and %d joint weights, which don't fit %d influences a point, so they're left out"), *Path, Indices.Size(), Weights.Size(), IndicesSize));
        }
        else
        {
            OutBinding.bJointInfluences   = true;
            OutBinding.InfluencesPerPoint = IndicesSize;
            OutBinding.bConstant          = IndicesInterpolation == TEXT("constant");
            OutBinding.JointIndices.Resize(Indices.Size());
            OutBinding.JointWeights.Resize(Weights.Size());
            for (int32 Index = 0; Index < Indices.Size(); ++Index)
            {
                OutBinding.JointIndices[Index] = static_cast<int32>(Indices[Index]);
                OutBinding.JointWeights[Index] = static_cast<float>(Weights[Index]);
            }
        }
    }

    FUSDValue GeomBind;
    if (!Key.GeomBindTransform.IsEmpty() && GetValueAt(Stage, Key.GeomBindTransform, Time, GeomBind) && GeomBind.Type == EUSDValueType::Matrix4d)
    {
        TArray<FDoubleMatrix> Matrices;
        ReadMatrices(GeomBind, Matrices);
        OutBinding.GeomBindTransform = Matrices.IsEmpty() ? DoubleMatrix::MakeIdentity() : Matrices[0];
    }

    const FUSDValue* Method = Key.SkinningMethod.IsEmpty() ? nullptr : GetDefault(Stage, Key.SkinningMethod);
    if (Method && !Method->Strings.IsEmpty())
    {
        OutBinding.SkinningMethod = Method->Strings[0];
    }

    OutBinding.bJointOrder = !Key.Joints.IsEmpty() && GetTokens(Stage, Key.Joints, OutBinding.Joints);

    // Blend shapes need both their names and their targets
    if (!Key.BlendShapes.IsEmpty() && !Key.BlendShapeTargets.IsEmpty() && GetTokens(Stage, Key.BlendShapes, OutBinding.BlendShapes))
    {
        const FUSDValue* Targets = GetField(Stage, Key.BlendShapeTargets, TEXT("targetPaths"));
        OutBinding.bBlendShapes      = true;
        OutBinding.BlendShapeTargets = Targets && Targets->Children && !Targets->Children->IsEmpty() ? (*Targets->Children)[0].Strings : TArray<FString>();
    }

    return true;
}

// A SkelAnimation's joint transforms at Time from its translations, rotations and scales, each a float3, quatf and half3 a joint, composed
// as UsdSkelMakeTransform composes them in float
static bool ReadAnimationTransforms(const FUSDLayer& Stage, const FString& Animation, int32 NumJoints, double Time, TArray<FDoubleMatrix>& OutTransforms)
{
    FUSDValue Translations;
    FUSDValue Rotations;
    FUSDValue Scales;
    if (!GetValueAt(Stage, Animation + TEXT(".translations"), Time, Translations) || Translations.Type != EUSDValueType::Vec3f ||
        !GetValueAt(Stage, Animation + TEXT(".rotations"), Time, Rotations) || Rotations.Type != EUSDValueType::Quatf ||
        !GetValueAt(Stage, Animation + TEXT(".scales"), Time, Scales) || Scales.Type != EUSDValueType::Vec3h)
    {
        return false;
    }

    const int32 Count = USD::GetNumElements(Translations);
    if (Count == 0 || USD::GetNumElements(Rotations) != Count || USD::GetNumElements(Scales) != Count || Count != NumJoints)
    {
        return false;
    }

    OutTransforms.Resize(Count);
    for (int32 Joint = 0; Joint < Count; ++Joint)
    {
        const float I = static_cast<float>(USD::GetComponent(Rotations, Joint * 4));
        const float J = static_cast<float>(USD::GetComponent(Rotations, Joint * 4 + 1));
        const float K = static_cast<float>(USD::GetComponent(Rotations, Joint * 4 + 2));
        const float R = static_cast<float>(USD::GetComponent(Rotations, Joint * 4 + 3));
        const float Rotation[3][3] =
        {
            { static_cast<float>(1.0 - 2.0 * (J * J + K * K)), static_cast<float>(2.0 * (I * J + K * R)), static_cast<float>(2.0 * (K * I - J * R)) },
            { static_cast<float>(2.0 * (I * J - K * R)), static_cast<float>(1.0 - 2.0 * (K * K + I * I)), static_cast<float>(2.0 * (J * K + I * R)) },
            { static_cast<float>(2.0 * (K * I + J * R)), static_cast<float>(2.0 * (J * K - I * R)), static_cast<float>(1.0 - 2.0 * (J * J + I * I)) },
        };

        FDoubleMatrix& Transform = OutTransforms[Joint];
        Transform = DoubleMatrix::MakeIdentity();
        for (int32 Row = 0; Row < 3; ++Row)
        {
            const float Scale = static_cast<float>(USD::GetComponent(Scales, Joint * 3 + Row));
            for (int32 Column = 0; Column < 3; ++Column)
            {
                Transform.M[Row][Column] = Rotation[Row][Column] * Scale;
            }

            Transform.M[3][Row] = static_cast<float>(USD::GetComponent(Translations, Joint * 3 + Row));
        }
    }

    return true;
}

bool USDSkel::ComputeJointTransforms(const FUSDLayer& Stage, const FUSDSkeleton& Skeleton, double Time, bool bAtRest, TArray<FDoubleMatrix>& OutTransforms, FString& OutError)
{
    const int32 NumJoints = Skeleton.Joints.Size();
    TArray<FString> AnimationJoints;
    if (!Skeleton.AnimationPath.IsEmpty())
    {
        GetTokens(Stage, Skeleton.AnimationPath + TEXT(".joints"), AnimationJoints);
    }

    const FUSDAnimMapper Mapper(AnimationJoints, Skeleton.Joints);
    const bool bRest = Skeleton.RestTransforms.Size() == NumJoints;
    TArray<FDoubleMatrix> Local;
    if (bAtRest || Skeleton.AnimationPath.IsEmpty() || Mapper.IsNull())
    {
        if (!bRest)
        {
            OutError = FString::Printf(TEXT("'%s' has no rest transform for each of its %d joints"), *Skeleton.Path, NumJoints);
            return false;
        }

        Local = Skeleton.RestTransforms;
    }
    else
    {
        // An animation that poses only some joints leaves the rest at their rest transforms
        if (Mapper.IsSparse())
        {
            if (!bRest)
            {
                OutError = FString::Printf(TEXT("'%s' poses only some joints of '%s', which has no rest transforms for the others"), *Skeleton.AnimationPath, *Skeleton.Path);
                return false;
            }

            Local = Skeleton.RestTransforms;
        }

        TArray<FDoubleMatrix> Animated;
        if (ReadAnimationTransforms(Stage, Skeleton.AnimationPath, AnimationJoints.Size(), Time, Animated))
        {
            Mapper.Remap(Animated, Local, DoubleMatrix::MakeIdentity());
        }
        else if (!Mapper.IsSparse())
        {
            if (!bRest)
            {
                OutError = FString::Printf(TEXT("'%s' has no joint transforms at %g, and '%s' has no rest transforms"), *Skeleton.AnimationPath, Time, *Skeleton.Path);
                return false;
            }

            Local = Skeleton.RestTransforms;
        }
    }

    OutTransforms.Resize(NumJoints);
    for (int32 Joint = 0; Joint < NumJoints; ++Joint)
    {
        const int32 Parent = Skeleton.Parents[Joint];
        OutTransforms[Joint] = Parent >= 0 ? DoubleMatrix::Multiply(Local[Joint], OutTransforms[Parent]) : Local[Joint];
    }

    return true;
}

bool USDSkel::ComputeSkinningTransforms(const FUSDLayer& Stage, const FUSDSkeleton& Skeleton, double Time, TArray<FDoubleMatrix>& OutTransforms, FString& OutError)
{
    if (!ComputeJointTransforms(Stage, Skeleton, Time, false, OutTransforms, OutError))
    {
        return false;
    }

    if (Skeleton.BindTransforms.Size() != OutTransforms.Size())
    {
        OutError = FString::Printf(TEXT("'%s' has no bind transform for each of its %d joints"), *Skeleton.Path, OutTransforms.Size());
        return false;
    }

    for (int32 Joint = 0; Joint < OutTransforms.Size(); ++Joint)
    {
        OutTransforms[Joint] = DoubleMatrix::Multiply(DoubleMatrix::Invert(Skeleton.BindTransforms[Joint]), OutTransforms[Joint]);
    }

    return true;
}

bool USDSkel::ApplyBlendShapes(const FUSDLayer& Stage, const FUSDSkinBinding& Binding, const FUSDSkeleton& Skeleton, double Time, bool bNormals, float* InOutValues, int32 NumValues, FString& OutError)
{
    FUSDValue AnimationWeights;
    if (!Binding.bBlendShapes || Skeleton.AnimationPath.IsEmpty() || !GetValueAt(Stage, Skeleton.AnimationPath + TEXT(".blendShapeWeights"), Time, AnimationWeights) ||
        AnimationWeights.Type != EUSDValueType::Float)
    {
        return true;
    }

    TArray<FString> AnimationShapes;
    GetTokens(Stage, Skeleton.AnimationPath + TEXT(".blendShapes"), AnimationShapes);
    TArray<float> Weights;
    Weights.Resize(USD::GetNumElements(AnimationWeights));
    for (int32 Index = 0; Index < Weights.Size(); ++Index)
    {
        Weights[Index] = static_cast<float>(USD::GetComponent(AnimationWeights, Index));
    }

    TArray<float> PrimWeights;
    FUSDAnimMapper(AnimationShapes, Binding.BlendShapes).Remap(Weights, PrimWeights, 0.0f);
    if (PrimWeights.Size() != Binding.BlendShapeTargets.Size())
    {
        OutError = FString::Printf(TEXT("it names %d blend shapes but targets %d"), PrimWeights.Size(), Binding.BlendShapeTargets.Size());
        return false;
    }

    // Each blend shape's sub-shapes in weight order: the null shape at 0, its in-betweens, and the shape itself at 1. A target that isn't
    // an active BlendShape has none, so it adds nothing
    const CHAR_T* const Suffix = bNormals ? TEXT(":normalOffsets") : TEXT("");
    TArray<FSubShape> SubShapes;
    TArray<int32>     FirstSubShapes;
    TArray<int32>     NumSubShapes;
    for (int32 Shape = 0; Shape < Binding.BlendShapeTargets.Size(); ++Shape)
    {
        const FString& Target = Binding.BlendShapeTargets[Shape];
        FirstSubShapes.Add(SubShapes.Size());
        if (!IsPrim(Stage, Target) || !IsA(GetTypeName(Stage, Target), TEXT("BlendShape")) || !IsActive(Stage, Target))
        {
            NumSubShapes.Add(0);
            continue;
        }

        SubShapes.Add({ Shape, 1.0f, Target + (bNormals ? TEXT(".normalOffsets") : TEXT(".offsets")) });
        SubShapes.Add({ Shape, 0.0f, FString() });
        const FUSDValue* Properties = GetField(Stage, Target, TEXT("properties"));
        for (int32 Index = 0; Properties && Index < Properties->Strings.Size(); ++Index)
        {
            const FString& Name = Properties->Strings[Index];
            const FUSDSpec* Spec = USD::FindSpec(Stage, Target + TEXT(".") + Name);
            const FUSDValue* InbetweenWeight = Spec ? USD::FindField(*Spec, TEXT("weight")) : nullptr;
            if (!Name.StartsWith(TEXT("inbetweens:")) || Name.EndsWith(TEXT(":normalOffsets")) || !Spec || Spec->Type != EUSDSpecType::Attribute || !InbetweenWeight ||
                USD::GetNumElements(*InbetweenWeight) == 0)
            {
                continue;
            }

            const float Weight = static_cast<float>(USD::GetComponent(*InbetweenWeight, 0));
            if (std::fabs(Weight) >= BlendShapeEpsilon && std::fabs(Weight - 1.0f) >= BlendShapeEpsilon)
            {
                SubShapes.Add({ Shape, Weight, Target + TEXT(".") + Name + Suffix });
            }
        }

        NumSubShapes.Add(SubShapes.Size() - FirstSubShapes[Shape]);
        for (int32 Index = FirstSubShapes[Shape] + 1; Index < SubShapes.Size(); ++Index)
        {
            for (int32 Other = Index; Other > FirstSubShapes[Shape] && SubShapes[Other].Weight < SubShapes[Other - 1].Weight; --Other)
            {
                Swap(SubShapes[Other], SubShapes[Other - 1]);
            }
        }
    }

    // UsdSkelBlendShapeQuery::ComputeSubShapeWeights: a weight between two sub-shapes blends them, beyond the ends it extrapolates the
    // outermost two
    TArray<int32> Applied;
    TArray<float> AppliedWeights;
    for (int32 Shape = 0; Shape < PrimWeights.Size(); ++Shape)
    {
        const int32 First = FirstSubShapes[Shape];
        const int32 Count = NumSubShapes[Shape];
        const float Weight = PrimWeights[Shape];
        if (Count == 0)
        {
            continue;
        }

        if (Count < 3)
        {
            Applied.Add(First + 1);
            AppliedWeights.Add(Weight);
            continue;
        }

        int32 Upper = First;
        while (Upper < First + Count && !(Weight < SubShapes[Upper].Weight))
        {
            ++Upper;
        }

        int32 Lower = 0;
        if (Upper == First + Count)
        {
            Lower = Upper - 2;
            Upper = Upper - 1;
        }
        else if (Upper > First)
        {
            Lower = Upper - 1;
        }
        else
        {
            Lower = First;
            Upper = First + 1;
        }

        const float Delta = SubShapes[Upper].Weight - SubShapes[Lower].Weight;
        if (Delta > BlendShapeEpsilon)
        {
            const float Alpha = (Weight - SubShapes[Lower].Weight) / Delta;
            if (SubShapes[Lower].Weight != 0.0f && std::fabs(Alpha - 1.0f) >= BlendShapeEpsilon)
            {
                Applied.Add(Lower);
                AppliedWeights.Add(static_cast<float>(1.0 - Alpha));
            }

            if (SubShapes[Upper].Weight != 0.0f && std::fabs(Alpha) >= BlendShapeEpsilon)
            {
                Applied.Add(Upper);
                AppliedWeights.Add(Alpha);
            }
        }
    }

    // Nothing changes unless some sub-shape has offsets
    TArray<TArray<float>> Offsets;
    Offsets.Resize(SubShapes.Size());
    bool bAnyOffsets = false;
    for (int32 Index = 0; Index < SubShapes.Size(); ++Index)
    {
        const FUSDValue* Value = SubShapes[Index].Offsets.IsEmpty() ? nullptr : GetDefault(Stage, SubShapes[Index].Offsets);
        const int32 NumComponents = Value ? USD::GetNumElements(*Value) * 3 : 0;
        Offsets[Index].Resize(NumComponents);
        for (int32 Component = 0; Component < NumComponents; ++Component)
        {
            Offsets[Index][Component] = static_cast<float>(USD::GetComponent(*Value, Component));
        }

        bAnyOffsets = bAnyOffsets || NumComponents > 0;
    }

    if (!bAnyOffsets)
    {
        return true;
    }

    TArray<float> Original(InOutValues, NumValues * 3);
    for (int32 Index = 0; Index < Applied.Size(); ++Index)
    {
        const TArray<float>& ShapeOffsets = Offsets[Applied[Index]];
        const float Weight = AppliedWeights[Index];
        if (ShapeOffsets.IsEmpty() || std::fabs(Weight) < BlendShapeEpsilon)
        {
            continue;
        }

        const FString& Target = Binding.BlendShapeTargets[SubShapes[Applied[Index]].Shape];
        const FUSDValue* PointIndices = GetDefault(Stage, Target + TEXT(".pointIndices"));
        const int32 NumIndices = PointIndices ? USD::GetNumElements(*PointIndices) : 0;
        const int32 NumOffsets = ShapeOffsets.Size() / 3;
        bool bFits = NumIndices > 0 ? NumOffsets == NumIndices : NumOffsets == NumValues;
        for (int32 Offset = 0; Offset < NumOffsets && bFits; ++Offset)
        {
            const int32 Point = NumIndices > 0 ? static_cast<int32>(USD::GetComponent(*PointIndices, Offset)) : Offset;
            bFits = Point >= 0 && Point < NumValues;
            for (int32 Axis = 0; Axis < 3 && bFits; ++Axis)
            {
                InOutValues[Point * 3 + Axis] += ShapeOffsets[Offset * 3 + Axis] * Weight;
            }
        }

        if (!bFits)
        {
            Memory::Memcpy(InOutValues, Original.Data(), sizeof(float) * NumValues * 3);
            OutError = FString::Printf(TEXT("blend shape '%s' has %d offsets and %d point indices, which don't fit its %d %s"), *Target, NumOffsets, NumIndices, NumValues,
                                       bNormals ? TEXT("normals") : TEXT("points"));
            return false;
        }
    }

    for (int32 Index = 0; bNormals && Index < NumValues; ++Index)
    {
        NormalizeFloat3(&InOutValues[Index * 3]);
    }

    return true;
}

bool USDSkel::SkinPoints(const FUSDSkinBinding& Binding, const FUSDSkeleton& Skeleton, const TArray<FDoubleMatrix>& SkinningTransforms, float* InOutPoints, int32 NumPoints, FString& OutError)
{
    TArray<int32> Indices;
    TArray<float> Weights;
    TArray<FDoubleMatrix> Transforms;
    if (!GetVaryingInfluences(Binding, NumPoints, Indices, Weights, OutError))
    {
        return false;
    }

    OrderTransforms(Binding, Skeleton, SkinningTransforms, Transforms);
    if (!CheckJointIndices(Indices, Transforms.Size(), OutError))
    {
        return false;
    }

    const bool bLinear = Binding.SkinningMethod == TEXT("classicLinear");
    if (!bLinear && Binding.SkinningMethod != TEXT("dualQuaternion"))
    {
        OutError = FString::Printf(TEXT("its skinning method %s isn't classicLinear or dualQuaternion"), *Binding.SkinningMethod);
        return false;
    }

    TArray<FDualQuaternion> Quaternions;
    TArray<FMatrix3d>       Scales;
    bool bScaled = false;
    if (!bLinear)
    {
        ConvertToDualQuaternions(Transforms, Quaternions, Scales, bScaled);
    }

    const FDoubleMatrix& GeomBind = Binding.GeomBindTransform;
    const int32       Count    = Binding.InfluencesPerPoint;
    for (int32 Point = 0; Point < NumPoints; ++Point)
    {
        float* const P = &InOutPoints[Point * 3];
        double Bound[3];
        double W = GeomBind.M[3][3];
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Bound[Axis] = P[0] * GeomBind.M[0][Axis] + P[1] * GeomBind.M[1][Axis] + P[2] * GeomBind.M[2][Axis] + GeomBind.M[3][Axis];
        }

        W += P[0] * GeomBind.M[0][3] + P[1] * GeomBind.M[1][3] + P[2] * GeomBind.M[2][3];
        const float Initial[3] = { static_cast<float>(Bound[0] / W), static_cast<float>(Bound[1] / W), static_cast<float>(Bound[2] / W) };

        const int32* PointIndices = &Indices[Point * Count];
        const float* PointWeights = &Weights[Point * Count];
        if (bLinear)
        {
            float Skinned[3] = {};
            for (int32 Influence = 0; Influence < Count; ++Influence)
            {
                const float Weight = PointWeights[Influence];
                if (Weight == 0.0f)
                {
                    continue;
                }

                const FDoubleMatrix& Joint = Transforms[PointIndices[Influence]];
                for (int32 Axis = 0; Axis < 3; ++Axis)
                {
                    Skinned[Axis] += static_cast<float>(Initial[0] * Joint.M[0][Axis] + Initial[1] * Joint.M[1][Axis] + Initial[2] * Joint.M[2][Axis] + Joint.M[3][Axis]) * Weight;
                }
            }

            P[0] = Skinned[0];
            P[1] = Skinned[1];
            P[2] = Skinned[2];
            continue;
        }

        const int32 Pivot = GetPivotJoint(PointIndices, PointWeights, Count, Quaternions.Size());
        FQuaternion PivotRotation;
        PivotRotation.Real = 0.0;
        if (Pivot >= 0)
        {
            PivotRotation = Quaternions[Pivot].Real;
        }

        float           Scaled[3] = {};
        FDualQuaternion Sum;
        Sum.Real.Real = 0.0;
        for (int32 Influence = 0; Influence < Count; ++Influence)
        {
            float Weight = PointWeights[Influence];
            if (Weight == 0.0f)
            {
                continue;
            }

            const int32 Joint = PointIndices[Influence];
            if (bScaled)
            {
                const FMatrix3d& Scale = Scales[Joint];
                for (int32 Axis = 0; Axis < 3; ++Axis)
                {
                    const float Component = Initial[0] * static_cast<float>(Scale.M[0][Axis]) + Initial[1] * static_cast<float>(Scale.M[1][Axis]) + Initial[2] * static_cast<float>(Scale.M[2][Axis]);
                    Scaled[Axis] += Component * Weight;
                }
            }

            const FDualQuaternion& Quaternion = Quaternions[Joint];
            if (DotQuaternions(Quaternion.Real, PivotRotation) < 0.0)
            {
                Weight = -Weight;
            }

            AddScaled(Sum.Real, Quaternion.Real, Weight);
            AddScaled(Sum.Dual, Quaternion.Dual, Weight);
        }

        if (!bScaled)
        {
            Scaled[0] = Initial[0];
            Scaled[1] = Initial[1];
            Scaled[2] = Initial[2];
        }

        NormalizeDualQuaternion(Sum);
        const double Source[3] = { Scaled[0], Scaled[1], Scaled[2] };
        double Skinned[3];
        TransformByDualQuaternion(Sum, Source, Skinned);
        P[0] = static_cast<float>(Skinned[0]);
        P[1] = static_cast<float>(Skinned[1]);
        P[2] = static_cast<float>(Skinned[2]);
    }

    return true;
}

bool USDSkel::SkinNormals(const FUSDSkinBinding& Binding, const FUSDSkeleton& Skeleton, const TArray<FDoubleMatrix>& SkinningTransforms, const int32* PointIndices, int32 NumPoints,
                          float* InOutNormals, int32 NumNormals, FString& OutError)
{
    TArray<int32> Indices;
    TArray<float> Weights;
    TArray<FDoubleMatrix> Transforms;
    if (!GetVaryingInfluences(Binding, PointIndices ? NumPoints : NumNormals, Indices, Weights, OutError))
    {
        return false;
    }

    OrderTransforms(Binding, Skeleton, SkinningTransforms, Transforms);
    if (!CheckJointIndices(Indices, Transforms.Size(), OutError))
    {
        return false;
    }

    const bool bLinear = Binding.SkinningMethod == TEXT("classicLinear");
    if (!bLinear && Binding.SkinningMethod != TEXT("dualQuaternion"))
    {
        OutError = FString::Printf(TEXT("its skinning method %s isn't classicLinear or dualQuaternion"), *Binding.SkinningMethod);
        return false;
    }

    // Normals take each transform's inverse transpose; dual-quaternion skinning blends those rotations with the scale left over
    TArray<FMatrix3d>   NormalTransforms;
    TArray<FQuaternion> Rotations;
    TArray<FMatrix3d>   Scales;
    bool bScaled = false;
    NormalTransforms.Resize(Transforms.Size());
    for (int32 Joint = 0; Joint < Transforms.Size(); ++Joint)
    {
        NormalTransforms[Joint] = GetNormalTransform(Transforms[Joint]);
        if (!bLinear)
        {
            FMatrix3d Rotation = NormalTransforms[Joint];
            Orthonormalize(Rotation);
            Rotations.Add(ExtractRotation(Rotation));
            Scales.Add(Multiply3(NormalTransforms[Joint], Invert3(Rotation)));
            bScaled = bScaled || !IsIdentity3(Scales.Last());
        }
    }

    const FMatrix3d GeomBind = GetNormalTransform(Binding.GeomBindTransform);
    const int32     Count    = Binding.InfluencesPerPoint;
    const int32     NumInfluencedPoints = Indices.Size() / Math::Max(Count, 1);
    for (int32 Normal = 0; Normal < NumNormals; ++Normal)
    {
        float* const N = &InOutNormals[Normal * 3];
        float Initial[3];
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Initial[Axis] = static_cast<float>(N[0] * GeomBind.M[0][Axis] + N[1] * GeomBind.M[1][Axis] + N[2] * GeomBind.M[2][Axis]);
        }

        // A face-varying normal whose point is out of range is skinned by the first point, as UsdSkel does
        int32 Point = PointIndices ? PointIndices[Normal] : Normal;
        Point = Point >= 0 && Point < NumInfluencedPoints ? Point : 0;
        const int32* NormalIndices = &Indices[Point * Count];
        const float* NormalWeights = &Weights[Point * Count];
        if (bLinear)
        {
            float Skinned[3] = {};
            for (int32 Influence = 0; Influence < Count; ++Influence)
            {
                const float Weight = NormalWeights[Influence];
                if (Weight == 0.0f)
                {
                    continue;
                }

                const FMatrix3d& Joint = NormalTransforms[NormalIndices[Influence]];
                for (int32 Axis = 0; Axis < 3; ++Axis)
                {
                    Skinned[Axis] += static_cast<float>(Initial[0] * Joint.M[0][Axis] + Initial[1] * Joint.M[1][Axis] + Initial[2] * Joint.M[2][Axis]) * Weight;
                }
            }

            NormalizeFloat3(Skinned);
            N[0] = Skinned[0];
            N[1] = Skinned[1];
            N[2] = Skinned[2];
            continue;
        }

        int32 Pivot = -1;
        float Most  = -1.0f;
        for (int32 Influence = 0; Influence < Count; ++Influence)
        {
            if (NormalIndices[Influence] >= 0 && NormalIndices[Influence] < Rotations.Size() && (Pivot < 0 || Most < NormalWeights[Influence]))
            {
                Most  = NormalWeights[Influence];
                Pivot = NormalIndices[Influence];
            }
        }

        FQuaternion PivotRotation;
        if (Pivot >= 0)
        {
            PivotRotation = Rotations[Pivot];
        }

        float       Scaled[3] = {};
        FQuaternion Sum;
        for (int32 Influence = 0; Influence < Count; ++Influence)
        {
            float Weight = NormalWeights[Influence];
            if (Weight == 0.0f)
            {
                continue;
            }

            const int32 Joint = NormalIndices[Influence];
            if (bScaled)
            {
                const FMatrix3d& Scale = Scales[Joint];
                for (int32 Axis = 0; Axis < 3; ++Axis)
                {
                    Scaled[Axis] += static_cast<float>(Initial[0] * Scale.M[0][Axis] + Initial[1] * Scale.M[1][Axis] + Initial[2] * Scale.M[2][Axis]) * Weight;
                }
            }

            if (DotQuaternions(Rotations[Joint], PivotRotation) < 0.0)
            {
                Weight = -Weight;
            }

            AddScaled(Sum, Rotations[Joint], Weight);
        }

        if (!bScaled)
        {
            Scaled[0] = Initial[0];
            Scaled[1] = Initial[1];
            Scaled[2] = Initial[2];
        }

        NormalizeQuaternion(Sum);
        const double Source[3] = { Scaled[0], Scaled[1], Scaled[2] };
        double Skinned[3];
        RotatePoint(Sum, Source, Skinned);
        Normalize3(Skinned);
        N[0] = static_cast<float>(Skinned[0]);
        N[1] = static_cast<float>(Skinned[1]);
        N[2] = static_cast<float>(Skinned[2]);
    }

    return true;
}
