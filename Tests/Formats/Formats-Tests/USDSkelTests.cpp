#include "FormatsTests.h"

#include <Core/Containers/StringConversion.h>
#include <Core/Json/Json.h>
#include <Core/Misc/Paths.h>
#include <FormatUSD/USDSkel.h>

#include "TestCommon/TestMacros.h"
#include "TestCommon/TestMath.h"

#include <cmath>
#include <cstring>

// UsdSkel's evaluation checked against OpenUSD's own (write_skel_fixtures.py): skeleton transforms as UsdSkelSkeletonQuery computes them,
// bindings as UsdSkelCache finds them, and points and normals as UsdSkelBakeSkinning bakes them; and against Blender's own evaluated mesh
// for a rig Blender exported (write_skel_blender_fixture.py)

static constexpr double MATRIX_TOLERANCE = 1e-5;
static constexpr double POINT_TOLERANCE  = 1e-5;
static constexpr double BLENDER_TOLERANCE = 1e-4;

static FString GetSkelFixturePath(const CHAR_T* Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD/") + Name;
}

static FDoubleMatrix ReadMatrix(const FJsonValue& Values)
{
    FDoubleMatrix Matrix;
    for (int32 Index = 0; Index < 16; ++Index)
    {
        Matrix.M[Index / 4][Index % 4] = Values[Index].GetDoubleOr(0.0);
    }

    return Matrix;
}

static double CompareMatrices(const TArray<FDoubleMatrix>& Actual, const FJsonValue& Expected)
{
    if (Actual.Size() != Expected.Num())
    {
        return 1.0e30;
    }

    double Error = 0.0;
    for (int32 Matrix = 0; Matrix < Actual.Size(); ++Matrix)
    {
        for (int32 Index = 0; Index < 16; ++Index)
        {
            Error = std::fmax(Error, TestMath::GetDifference(Actual[Matrix].M[Index / 4][Index % 4], Expected[Matrix][Index].GetDoubleOr(1.0e30)));
        }
    }

    return Error;
}

static double CompareValues(const TArray<float>& Actual, const FJsonValue& Expected)
{
    if (Actual.Size() != Expected.Num())
    {
        return 1.0e30;
    }

    double Error = 0.0;
    for (int32 Index = 0; Index < Actual.Size(); ++Index)
    {
        Error = std::fmax(Error, TestMath::GetDifference(Actual[Index], Expected[Index].GetDoubleOr(1.0e30)));
    }

    return Error;
}

static void ReadComponents(const FUSDLayer& Stage, const FString& AttributePath, TArray<float>& OutValues)
{
    OutValues.Clear();
    const FUSDSpec*  Spec    = USD::FindSpec(Stage, AttributePath);
    const FUSDValue* Default = Spec ? USD::FindField(*Spec, TEXT("default")) : nullptr;
    for (int32 Index = 0; Default && Index < USD::GetNumElements(*Default) * USD::GetNumComponents(Default->Type); ++Index)
    {
        OutValues.Add(static_cast<float>(USD::GetComponent(*Default, Index)));
    }
}

// Points by a transform as GfMatrix4d::Transform takes them, with the divide by w
static void TransformPoints(const FDoubleMatrix& Matrix, TArray<float>& InOutPoints)
{
    for (int32 Point = 0; Point < InOutPoints.Size() / 3; ++Point)
    {
        float* const P = &InOutPoints[Point * 3];
        double Result[4];
        for (int32 Axis = 0; Axis < 4; ++Axis)
        {
            Result[Axis] = P[0] * Matrix.M[0][Axis] + P[1] * Matrix.M[1][Axis] + P[2] * Matrix.M[2][Axis] + Matrix.M[3][Axis];
        }

        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            P[Axis] = static_cast<float>(Result[Axis] / Result[3]);
        }
    }
}

// Normals by a transform's inverse transpose, unnormalized as UsdSkelBakeSkinning leaves them
static void TransformNormals(const FDoubleMatrix& Matrix, TArray<float>& InOutNormals)
{
    const FDoubleMatrix Inverse = DoubleMatrix::Invert(Matrix);
    for (int32 Normal = 0; Normal < InOutNormals.Size() / 3; ++Normal)
    {
        float* const N = &InOutNormals[Normal * 3];
        double Result[3];
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Result[Axis] = N[0] * Inverse.M[Axis][0] + N[1] * Inverse.M[Axis][1] + N[2] * Inverse.M[Axis][2];
        }

        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            N[Axis] = static_cast<float>(Result[Axis]);
        }
    }
}

// A prim's points, and its normals when it has them, at Time as UsdSkelBakeSkinning makes them: blend shapes first, then the skinning
// into the skeleton's space and from there into the prim's own
static bool BakePrim(const FUSDLayer& Stage, const FString& Path, double Time, const FDoubleMatrix& SkelToPrim, TArray<float>& OutPoints, TArray<float>& OutNormals, FString& OutError)
{
    FUSDSkinBinding Binding;
    TArray<FString> Warnings;
    FUSDSkeleton    Skeleton;
    if (!USDSkel::GetBinding(Stage, Path, Time, Binding, Warnings) || !USDSkel::ReadSkeleton(Stage, Binding.SkeletonPath, Skeleton, OutError))
    {
        OutError = OutError.IsEmpty() ? FString(TEXT("no binding")) : OutError;
        return false;
    }

    ReadComponents(Stage, Path + TEXT(".points"), OutPoints);
    ReadComponents(Stage, Path + TEXT(".normals"), OutNormals);
    const int32 NumPoints = OutPoints.Size() / 3;

    const FUSDSpec*  NormalsSpec   = USD::FindSpec(Stage, Path + TEXT(".normals"));
    const FUSDValue* Interpolation = NormalsSpec ? USD::FindField(*NormalsSpec, TEXT("interpolation")) : nullptr;
    const bool       bFaceVarying  = Interpolation && !Interpolation->Strings.IsEmpty() && Interpolation->Strings[0] == TEXT("faceVarying");
    if (!USDSkel::ApplyBlendShapes(Stage, Binding, Skeleton, Time, false, OutPoints.Data(), NumPoints, OutError) ||
        (!OutNormals.IsEmpty() && !bFaceVarying && !USDSkel::ApplyBlendShapes(Stage, Binding, Skeleton, Time, true, OutNormals.Data(), OutNormals.Size() / 3, OutError)))
    {
        return false;
    }

    if (!Binding.bJointInfluences)
    {
        return true;
    }

    TArray<FDoubleMatrix> Transforms;
    if (!USDSkel::ComputeSkinningTransforms(Stage, Skeleton, Time, Transforms, OutError) || !USDSkel::SkinPoints(Binding, Skeleton, Transforms, OutPoints.Data(), NumPoints, OutError))
    {
        return false;
    }

    TransformPoints(SkelToPrim, OutPoints);
    if (!OutNormals.IsEmpty())
    {
        TArray<float> FaceVertexIndices;
        ReadComponents(Stage, Path + TEXT(".faceVertexIndices"), FaceVertexIndices);
        TArray<int32> PointIndices;
        for (float Index : FaceVertexIndices)
        {
            PointIndices.Add(static_cast<int32>(Index));
        }

        if (!USDSkel::SkinNormals(Binding, Skeleton, Transforms, bFaceVarying ? PointIndices.Data() : nullptr, NumPoints, OutNormals.Data(), OutNormals.Size() / 3, OutError))
        {
            return false;
        }

        TransformNormals(SkelToPrim, OutNormals);
    }

    return true;
}

bool USDSkel_Test()
{
    TEST_BEGIN();

    FUSDLayer       Stage;
    TArray<FString> Warnings;
    FString         Error;
    FJsonValue      Baked;
    if (!USD::Compose(GetSkelFixturePath(TEXT("skel.usda")), Stage, Warnings, Error) || !Json::LoadFromFile(GetSkelFixturePath(TEXT("skel_baked.json")), Baked))
    {
        LOG_ERROR("skel.usda or skel_baked.json couldn't be read: %s", *Error);
        return false;
    }

    TEST_SECTION(TEXT("Skeletons as UsdSkelSkeletonQuery reads them: joints, parents past missing ancestors, the animation source, and joint and skinning transforms at times"));
    {
        const FJsonValue& Skeletons = *Baked.Find(TEXT("skeletons"));
        for (int32 Index = 0; Index < Skeletons.NumMembers(); ++Index)
        {
            const FString&    Path     = Skeletons.GetMemberName(Index);
            const FJsonValue& Expected = Skeletons.GetMemberValue(Index);
            FUSDSkeleton Skeleton;
            TEST_EXPECT(USDSkel::ReadSkeleton(Stage, Path, Skeleton, Error));
            TEST_EXPECT(Skeleton.AnimationPath == Expected.Find(TEXT("animation"))->GetStringOr(TEXT("")));
            const FJsonValue& Joints  = *Expected.Find(TEXT("joints"));
            const FJsonValue& Parents = *Expected.Find(TEXT("parents"));
            bool bTopology = Skeleton.Joints.Size() == Joints.Num() && Skeleton.Parents.Size() == Parents.Num();
            for (int32 Joint = 0; bTopology && Joint < Joints.Num(); ++Joint)
            {
                bTopology = Skeleton.Joints[Joint] == Joints[Joint].GetStringOr(TEXT("")) && Skeleton.Parents[Joint] == Parents[Joint].GetInt64Or(-2);
            }

            TEST_EXPECT(bTopology);

            const FJsonValue& Times = *Expected.Find(TEXT("times"));
            for (int32 TimeIndex = 0; TimeIndex < Times.Num(); ++TimeIndex)
            {
                const double Time = Times[TimeIndex].Find(TEXT("time"))->GetDoubleOr(0.0);
                TArray<FDoubleMatrix> Joint;
                TArray<FDoubleMatrix> Skinning;
                const bool bComputed = USDSkel::ComputeJointTransforms(Stage, Skeleton, Time, false, Joint, Error) && USDSkel::ComputeSkinningTransforms(Stage, Skeleton, Time, Skinning, Error);
                const double JointError    = CompareMatrices(Joint, *Times[TimeIndex].Find(TEXT("skel")));
                const double SkinningError = CompareMatrices(Skinning, *Times[TimeIndex].Find(TEXT("skinning")));
                if (!bComputed || JointError > MATRIX_TOLERANCE || SkinningError > MATRIX_TOLERANCE)
                {
                    LOG_ERROR("%s at %g: %s, joint error %g, skinning error %g", *Path, Time, *Error, JointError, SkinningError);
                }

                TEST_EXPECT(bComputed && JointError <= MATRIX_TOLERANCE && SkinningError <= MATRIX_TOLERANCE);
            }
        }
    }

    TEST_SECTION(TEXT("Bindings as UsdSkelCache finds them: inherited skeletons and influences, and none under a prim that isn't imageable or outside a SkelRoot"));
    {
        const FJsonValue& Prims = *Baked.Find(TEXT("prims"));
        for (int32 Index = 0; Index < Prims.NumMembers(); ++Index)
        {
            const FString& Path     = Prims.GetMemberName(Index);
            const FString  Expected = Prims.GetMemberValue(Index).Find(TEXT("skeleton"))->GetStringOr(TEXT(""));
            FUSDSkinBinding Binding;
            TArray<FString> BindingWarnings;
            const bool bBound = USDSkel::GetBinding(Stage, Path, 1.0, Binding, BindingWarnings);
            if (bBound != !Expected.IsEmpty() || (bBound && Binding.SkeletonPath != Expected))
            {
                LOG_ERROR("%s is bound to '%s' where OpenUSD binds it to '%s'", *Path, bBound ? *Binding.SkeletonPath : TEXT(""), *Expected);
            }

            TEST_EXPECT(bBound == !Expected.IsEmpty() && (!bBound || Binding.SkeletonPath == Expected));
        }
    }

    TEST_SECTION(TEXT("Points and normals as UsdSkelBakeSkinning bakes them: linear and dual-quaternion skinning, blend shapes with in-betweens, own joint orders, rigid and indexed influences"));
    {
        const FJsonValue& Prims = *Baked.Find(TEXT("prims"));
        for (int32 Index = 0; Index < Prims.NumMembers(); ++Index)
        {
            const FString&    Path    = Prims.GetMemberName(Index);
            const FJsonValue& Samples = *Prims.GetMemberValue(Index).Find(TEXT("samples"));
            for (int32 Sample = 0; Sample < Samples.Num(); ++Sample)
            {
                const FJsonValue& Expected = Samples[Sample];
                const double      Time     = Expected.Find(TEXT("time"))->GetDoubleOr(0.0);
                TArray<float> Points;
                TArray<float> Normals;
                Error = FString();
                const bool bBaked = BakePrim(Stage, Path, Time, ReadMatrix(*Expected.Find(TEXT("skelToGprim"))), Points, Normals, Error);
                const double PointError  = CompareValues(Points, *Expected.Find(TEXT("points")));
                const double NormalError = Expected.Find(TEXT("normals")) ? CompareValues(Normals, *Expected.Find(TEXT("normals"))) : 0.0;
                if (!bBaked || PointError > POINT_TOLERANCE || NormalError > POINT_TOLERANCE)
                {
                    LOG_ERROR("%s at %g: %s, point error %g, normal error %g", *Path, Time, *Error, PointError, NormalError);
                }

                TEST_EXPECT(bBaked && PointError <= POINT_TOLERANCE && NormalError <= POINT_TOLERANCE);
            }
        }
    }

    TEST_SECTION(TEXT("A rig Blender exported, posed at frames and compared with Blender's own evaluated mesh"));
    {
        FUSDLayer  BlenderStage;
        FJsonValue Evaluated;
        TEST_EXPECT(USD::Compose(GetSkelFixturePath(TEXT("skel_blender.usda")), BlenderStage, Warnings, Error));
        TEST_EXPECT(Json::LoadFromFile(GetSkelFixturePath(TEXT("skel_blender.json")), Evaluated));
        const FString     Mesh   = Evaluated.Find(TEXT("mesh"))->GetStringOr(TEXT(""));
        const FJsonValue& Frames = *Evaluated.Find(TEXT("frames"));
        for (int32 Frame = 0; Frame < Frames.Num(); ++Frame)
        {
            const double Time = Frames[Frame].Find(TEXT("time"))->GetDoubleOr(0.0);
            TArray<float> Points;
            TArray<float> Normals;
            Error = FString();
            const bool bBaked = BakePrim(BlenderStage, Mesh, Time, ReadMatrix(*Frames[Frame].Find(TEXT("skelToWorld"))), Points, Normals, Error);
            const double PointError = CompareValues(Points, *Frames[Frame].Find(TEXT("points")));
            if (!bBaked || PointError > BLENDER_TOLERANCE)
            {
                LOG_ERROR("Blender's rig at frame %g: %s, point error %g", Time, *Error, PointError);
            }

            TEST_EXPECT(bBaked && PointError <= BLENDER_TOLERANCE);
        }
    }

    TEST_SECTION(TEXT("Influences, indices and joints that can't be right are refused before anything is read or written past them"));
    {
        // Influences left out with why, given the primvars a mesh of one skeleton has
        const auto LeavesOut = [](const CHAR_T* Primvars, const CHAR_T* Warning)
        {
            const FString Text = FString(TEXT("#usda 1.0\ndef SkelRoot \"R\"\n{\n    def Skeleton \"S\"\n    {\n        uniform token[] joints = [\"A\", \"A/B\"]\n    }\n    def Mesh \"M\" ( apiSchemas = [\"SkelBindingAPI\"] )\n    {\n        rel skel:skeleton = </R.forward>\n        ")) +
                Primvars + TEXT("\n    }\n    custom rel forward = [</R.second>, </R.forward>]\n    custom rel second = </R/S>\n}\n");
            const auto      Narrow = StringCast<char>(Text.Data(), Text.Length());
            FUSDLayer       Layer;
            FString         Reason;
            FUSDSkinBinding Binding;
            TArray<FString> Reasons;
            if (!USD::ReadUSDA(reinterpret_cast<const uint8*>(Narrow.Get()), Narrow.Length(), Layer, Reason) || !USDSkel::GetBinding(Layer, FString(TEXT("/R/M")), 1.0, Binding, Reasons) || Binding.SkeletonPath != TEXT("/R/S"))
            {
                LOG_ERROR("%s: %s, bound to '%s'", Primvars, *Reason, *Binding.SkeletonPath);
                return false;
            }

            const bool bLeftOut = Reasons.Size() == 1 && Warning && Reasons[0].Contains(Warning);
            if (Warning ? !bLeftOut || Binding.bJointInfluences : !Reasons.IsEmpty() || !Binding.bJointInfluences)
            {
                LOG_ERROR("%s: '%s'", Primvars, Reasons.IsEmpty() ? TEXT("") : *Reasons[0]);
                return false;
            }

            return true;
        };

        static const CHAR_T* const WEIGHTS = TEXT("\n        float[] primvars:skel:jointWeights = [1] ( interpolation = \"vertex\" )");
        TEST_EXPECT(LeavesOut(*(FString(TEXT("int[] primvars:skel:jointIndices = [0] ( interpolation = \"vertex\" )\n        int[] primvars:skel:jointIndices:indices = [0]")) + WEIGHTS), nullptr));
        for (const CHAR_T* Indices : { TEXT("2147483647"), TEXT("-1"), TEXT("1") })
        {
            TEST_EXPECT(LeavesOut(*(FString(TEXT("int[] primvars:skel:jointIndices = [0] ( interpolation = \"vertex\" )\n        int[] primvars:skel:jointIndices:indices = [")) + Indices + TEXT("]") + WEIGHTS), TEXT("whose values or indices can't be read")));
        }

        static const CHAR_T* const HUGE_SIZE = TEXT("int[] primvars:skel:jointIndices = [0] ( elementSize = 1073741824 interpolation = \"vertex\" )\n        int[] primvars:skel:jointIndices:indices = [%s]\n        "
            "float[] primvars:skel:jointWeights = [1] ( elementSize = 1073741824 interpolation = \"vertex\" )");
        TEST_EXPECT(LeavesOut(*FString::Printf(HUGE_SIZE, TEXT("1")), TEXT("whose values or indices can't be read")) && LeavesOut(*FString::Printf(HUGE_SIZE, TEXT("0, 0, 0, 0")), TEXT("whose values or indices can't be read")));

        // 20,000 indices of one element of 20,000 joints, more than an index primvar is flattened to
        FString Zeros = TEXT("0");
        for (int32 Index = 1; Index < 20000; ++Index)
        {
            Zeros += TEXT(", 0");
        }

        TEST_EXPECT(LeavesOut(*(FString(TEXT("int[] primvars:skel:jointIndices = [")) + Zeros + TEXT("] ( elementSize = 20000 interpolation = \"vertex\" )\n        int[] primvars:skel:jointIndices:indices = [") + Zeros + TEXT("]\n        "
            "float[] primvars:skel:jointWeights = [") + Zeros + TEXT("] ( elementSize = 20000 interpolation = \"vertex\" )")), TEXT("whose values or indices can't be read")));
        TEST_EXPECT(LeavesOut(*(FString(TEXT("int[] primvars:skel:jointIndices = [0] ( elementSize = 0 interpolation = \"vertex\" )\n        float[] primvars:skel:jointWeights = [1] ( elementSize = 0 interpolation = \"vertex\" )"))), TEXT("element size 0")));
        TEST_EXPECT(LeavesOut(*(FString(TEXT("int[] primvars:skel:jointIndices = [0, 0] ( elementSize = 2 interpolation = \"vertex\" )")) + WEIGHTS), TEXT("element size 2 but joint weights of 1")));
        TEST_EXPECT(LeavesOut(*(FString(TEXT("int[] primvars:skel:jointIndices = [0]")) + WEIGHTS), TEXT("of constant interpolation but joint weights of vertex")));
        TEST_EXPECT(LeavesOut(*(FString(TEXT("int[] primvars:skel:jointIndices = [0, 1] ( interpolation = \"vertex\" )")) + WEIGHTS), TEXT("has 2 joint indices and 1 joint weights")));

        // Two joints, the second moved up by 1, and sizes whose product wraps to what there is
        FUSDSkeleton Skeleton;
        Skeleton.Joints = { FString(TEXT("A")), FString(TEXT("A/B")) };
        Skeleton.Parents = { -1, 0 };
        TArray<FDoubleMatrix> Transforms;
        Transforms.Add(DoubleMatrix::MakeIdentity());
        Transforms.Add(DoubleMatrix::MakeIdentity());
        Transforms[1].M[3][1] = 1.0;

        TArray<float>   Values = { 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f };
        FUSDSkinBinding Binding;
        const auto Refuses = [&](int32 NumPoints, const CHAR_T* Expected)
        {
            FString Reason;
            const bool bSkinned = USDSkel::SkinPoints(Binding, Skeleton, Transforms, Values.Data(), NumPoints, Reason);
            return !bSkinned && Reason.Contains(Expected) && Values[1] == 2.0f;
        };

        TEST_EXPECT(Refuses(2, TEXT("no valid joint influences")));
        Binding.bJointInfluences   = true;
        Binding.InfluencesPerPoint = 65536;
        Binding.JointIndices.Reset(65536, 0);
        Binding.JointWeights.Reset(65536, 0.0f);
        TEST_EXPECT(Refuses(65536, TEXT("65536 points of 65536 influences need 4294967296")) && Refuses(65537, TEXT("65537 points of 65536 influences need 4295032832")) && Refuses(2, TEXT("need 131072")));
        Binding.InfluencesPerPoint = 1;
        Binding.JointWeights       = { 1.0f, 1.0f };
        Binding.JointIndices       = { 1, 2 };
        TEST_EXPECT(Refuses(2, TEXT("joint index 2 at influence 1 isn't one of its 2 joints")));
        Binding.JointIndices = { -1, 1 };
        TEST_EXPECT(Refuses(2, TEXT("joint index -1 at influence 0 isn't one of its 2 joints")));
        Binding.JointIndices = { 0, 1 };
        Binding.JointWeights = { 1.0f };
        TEST_EXPECT(Refuses(2, TEXT("2 joint influences")) || Refuses(2, TEXT("need 2")));

        // One set of influences for every point, half of each joint
        Binding.bConstant          = true;
        Binding.InfluencesPerPoint = 2;
        Binding.JointWeights       = { 0.5f, 0.5f };
        FString Reason;
        TEST_EXPECT(USDSkel::SkinPoints(Binding, Skeleton, Transforms, Values.Data(), 2, Reason));
        TEST_EXPECT(Values[0] == 1.0f && Values[1] == 2.5f && Values[2] == 3.0f && Values[3] == 4.0f && Values[4] == 5.5f && Values[5] == 6.0f);

        TArray<float> Normals = { 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f };
        TEST_EXPECT(USDSkel::SkinNormals(Binding, Skeleton, Transforms, nullptr, 2, Normals.Data(), 2, Reason) && Normals[1] == 1.0f && Normals[3] == 1.0f);
        static constexpr int32 FIRST_POINTS[2] = { 0, 0 };
        TEST_EXPECT(!USDSkel::SkinNormals(Binding, Skeleton, Transforms, FIRST_POINTS, 0, Normals.Data(), 2, Reason) && Reason.Contains(TEXT("2 normals but no points")));

        // Parents listed after their children
        const char* Backwards = "#usda 1.0\ndef Skeleton \"S\"\n{\n    uniform token[] joints = [\"A/B\", \"A\"]\n}\n";
        FUSDLayer   Layer;
        TEST_EXPECT(USD::ReadUSDA(reinterpret_cast<const uint8*>(Backwards), static_cast<int64>(std::strlen(Backwards)), Layer, Reason));
        TEST_EXPECT(!USDSkel::ReadSkeleton(Layer, FString(TEXT("/S")), Skeleton, Reason) && Reason.Contains(TEXT("lists joint 0 before its parent 1")));
    }

    TEST_END();
}
