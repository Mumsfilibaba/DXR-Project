#pragma once
#include "SourceFormats/DoubleMatrix.h"
#include "SourceFormats/USD.h"

struct FUSDSkeleton
{
    FString Path;

    /** @brief The joints as paths such as "Hips/Spine", and each one's parent, the nearest of its ancestors among them, or -1 */
    TArray<FString> Joints;
    TArray<int32>   Parents;

    /** @brief Each joint's transform in the skeleton's space when bound and its rest transform from its parent, empty unless one per joint */
    TArray<FDoubleMatrix> BindTransforms;
    TArray<FDoubleMatrix> RestTransforms;

    /** @brief The SkelAnimation that poses it, inherited from the nearest prim that names one, or empty for none */
    FString AnimationPath;
};

struct FUSDSkinBinding
{
    FString SkeletonPath;

    /** @brief Joint indices and weights, InfluencesPerPoint a point, or one set for every point when bConstant; bJointInfluences when valid */
    bool          bJointInfluences   = false;
    TArray<int32> JointIndices;
    TArray<float> JointWeights;
    int32         InfluencesPerPoint = 0;
    bool          bConstant          = false;

    FDoubleMatrix GeomBindTransform = DoubleMatrix::MakeIdentity();
    FString    SkinningMethod    = FString(TEXT("classicLinear"));

    /** @brief The prim's own joint order, which its joint indices count in, when it authors one */
    bool            bJointOrder = false;
    TArray<FString> Joints;

    /** @brief The blend shapes by the names the animation weights them by, and each one's BlendShape prim, when both are authored */
    bool            bBlendShapes = false;
    TArray<FString> BlendShapes;
    TArray<FString> BlendShapeTargets;
};

// Skeletons, skinning and blend shapes as OpenUSD 26.03's UsdSkel evaluates them on a flattened stage
struct SOURCEFORMATS_API USDSkel
{
    /** @brief Read a Skeleton prim; false with the reason for a prim that isn't an active one, or joints whose parents don't come first */
    static bool ReadSkeleton(const FUSDLayer& Stage, const FString& Path, FUSDSkeleton& OutSkeleton, FString& OutError);

    /**
     * @brief The skinning binding UsdSkelCache gives a skinnable prim under a SkelRoot: its binding properties inherited down from the root,
     * read at Time; false for a prim no skeleton binds. OutWarnings says why authored joint influences are left out
     */
    static bool GetBinding(const FUSDLayer& Stage, const FString& Path, double Time, FUSDSkinBinding& OutBinding, TArray<FString>& OutWarnings);

    /**
     * @brief Each joint's transform in the skeleton's space at Time: its animation's where the animation poses the joint and its rest
     * transform otherwise, or every joint at rest when bAtRest or the skeleton has no animation for its joints
     */
    static bool ComputeJointTransforms(const FUSDLayer& Stage, const FUSDSkeleton& Skeleton, double Time, bool bAtRest, TArray<FDoubleMatrix>& OutTransforms, FString& OutError);

    /** @brief Each joint's skinning transform at Time: its inverse bind transform times its transform in the skeleton's space */
    static bool ComputeSkinningTransforms(const FUSDLayer& Stage, const FUSDSkeleton& Skeleton, double Time, TArray<FDoubleMatrix>& OutTransforms, FString& OutError);

    /**
     * @brief Offset points, or normals when bNormals, by the binding's blend shapes as the skeleton's animation weights them at Time,
     * in-betweens included, normals normalized after; without weights at Time they're left as they are
     */
    static bool ApplyBlendShapes(const FUSDLayer& Stage, const FUSDSkinBinding& Binding, const FUSDSkeleton& Skeleton, double Time, bool bNormals, float* InOutValues, int32 NumValues, FString& OutError);

    /** @brief Skin points, three floats each, into the skeleton's space by the binding's method from skinning transforms in the skeleton's order */
    static bool SkinPoints(const FUSDSkinBinding& Binding, const FUSDSkeleton& Skeleton, const TArray<FDoubleMatrix>& SkinningTransforms, float* InOutPoints, int32 NumPoints, FString& OutError);

    /** @brief Skin normals as SkinPoints skins points, each by its point in PointIndices, or by the point of its own number when that's null */
    static bool SkinNormals(const FUSDSkinBinding& Binding, const FUSDSkeleton& Skeleton, const TArray<FDoubleMatrix>& SkinningTransforms, const int32* PointIndices, int32 NumPoints,
                            float* InOutNormals, int32 NumNormals, FString& OutError);
};
