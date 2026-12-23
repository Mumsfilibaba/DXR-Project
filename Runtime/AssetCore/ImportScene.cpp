#include "Core/Containers/Map.h"
#include "Core/Math/Math.h"
#include "Core/Misc/FrameProfiler.h"
#include "AssetCore/ImportScene.h"
#include "AssetCore/VertexWelder.h"

#include <cmath>

static constexpr int64 MAX_CLIPPING_STEPS = int64(1) << 32;

// A polygon's corner while its ears are clipped: where it lies in the polygon's plane, its neighbours among the corners left, Next being -1
// once it's clipped, and the corner that keeps it from being an ear for as long as that one is left, itself where it isn't convex
struct FPolygonCorner
{
    double U        = 0.0;
    double V        = 0.0;
    int32  Previous = -1;
    int32  Next     = -1;
    int32  Blocker  = -1;
};

static void AddTriangle(TArray<int32>& OutCorners, int32 A, int32 B, int32 C)
{
    OutCorners.Add(A);
    OutCorners.Add(B);
    OutCorners.Add(C);
}

// Twice the area of a triangle, positive where it turns left
static double GetTurn(const FPolygonCorner& A, const FPolygonCorner& B, const FPolygonCorner& C)
{
    return (B.U - A.U) * (C.V - A.V) - (B.V - A.V) * (C.U - A.U);
}

// The corners laid out in the plane the polygon's Newell normal faces most, its winding kept: twice the polygon's area there is returned
static double ProjectCorners(const TArray<double>& Points, const int32* FacePoints, int32 NumCorners, FPolygonCorner* OutCorners)
{
    double Normal[3] = {};
    for (int32 Corner = 0; Corner < NumCorners; ++Corner)
    {
        const double* Current = &Points[FacePoints[Corner] * 3];
        const double* Next    = &Points[FacePoints[Corner + 1 < NumCorners ? Corner + 1 : 0] * 3];
        Normal[0] += (Current[1] - Next[1]) * (Current[2] + Next[2]);
        Normal[1] += (Current[2] - Next[2]) * (Current[0] + Next[0]);
        Normal[2] += (Current[0] - Next[0]) * (Current[1] + Next[1]);
    }

    const int32 Drop  = std::fabs(Normal[0]) > std::fabs(Normal[1]) ? (std::fabs(Normal[0]) > std::fabs(Normal[2]) ? 0 : 2) : (std::fabs(Normal[1]) > std::fabs(Normal[2]) ? 1 : 2);
    const int32 AxisU = (Drop + 1) % 3;
    const int32 AxisV = (Drop + 2) % 3;
    const double Sign = Normal[Drop] < 0.0 ? -1.0 : 1.0;
    for (int32 Corner = 0; Corner < NumCorners; ++Corner)
    {
        OutCorners[Corner].U        = Points[FacePoints[Corner] * 3 + AxisU];
        OutCorners[Corner].V        = Points[FacePoints[Corner] * 3 + AxisV] * Sign;
        OutCorners[Corner].Previous = Corner > 0 ? Corner - 1 : NumCorners - 1;
        OutCorners[Corner].Next     = Corner + 1 < NumCorners ? Corner + 1 : 0;
    }

    return std::fabs(Normal[Drop]);
}

static bool IsSamePlace(const FPolygonCorner& A, const FPolygonCorner& B)
{
    return A.U == B.U && A.V == B.V;
}

// Whether a corner is an ear: convex, with no other corner in its triangle. What keeps it from being one is remembered in its Blocker. A
// corner standing on one of the triangle's own, as the two ends of a bridge to a hole do, isn't in its way: the outline goes on from there
// outside the ear, or it would cross itself
static bool IsEar(TArray<FPolygonCorner>& Corners, int32 Index, int64& InOutSteps)
{
    FPolygonCorner&       Ear = Corners[Index];
    const FPolygonCorner& A   = Corners[Ear.Previous];
    const FPolygonCorner& C   = Corners[Ear.Next];
    if (GetTurn(A, Ear, C) <= 0.0)
    {
        Ear.Blocker = Index;
        return false;
    }

    for (int32 Other = C.Next; Other != Ear.Previous; Other = Corners[Other].Next)
    {
        const FPolygonCorner& Corner = Corners[Other];
        ++InOutSteps;
        if (GetTurn(A, Ear, Corner) < 0.0 || GetTurn(Ear, C, Corner) < 0.0 || GetTurn(C, A, Corner) < 0.0)
        {
            continue;
        }

        if (!IsSamePlace(Corner, A) && !IsSamePlace(Corner, Ear) && !IsSamePlace(Corner, C))
        {
            Ear.Blocker = Other;
            return false;
        }
    }

    return true;
}

FImportMaterial::FImportMaterial()
    : Name()
    , Routes()
    , Diffuse()
    , AmbientFactor(1.0f)
    , Roughness(1.0f)
    , Metallic(0.0f)
    , Opacity(1.0f)
    , bAlphaBlend(false)
    , bAlphaFromBaseColor(false)
    , bMultiplyVertexColor(false)
    , EmissiveColor(0.0f, 0.0f, 0.0f)
    , EmissiveIntensity(1.0f)
    , NormalScale(1.0f)
    , OcclusionStrength(1.0f)
    , Thickness(0.0f)
    , AttenuationDistance(0.0f)
    , AttenuationColor(1.0f, 1.0f, 1.0f)
    , Filter(EMaterialTextureFilter::Linear)
    , Transmission(0.0f)
    , IndexOfRefraction(1.5f)
    , WrapU(EMaterialTextureWrap::Repeat)
    , WrapV(EMaterialTextureWrap::Repeat)
    , WrapTexture(-1)
    , MaterialFlags(EMaterialFlags::None)
{
    for (int32& Texture : Textures)
    {
        Texture = -1;
    }

    Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute(EMaterialTexture::Diffuse, ETextureChannel::A);
}

// Three floats a value through a basis: points by all of it, directions by its turn alone and kept unit
static void TransformValues(TArray<float>& InOutValues, const FMatrix4& Basis, bool bPoints)
{
    for (int32 Value = 0; Value + 2 < InOutValues.Size(); Value += 3)
    {
        const FVector3 Input(InOutValues[Value], InOutValues[Value + 1], InOutValues[Value + 2]);
        const FVector3 Output = bPoints ? Basis.TransformCoord(Input) : FoldNegativeZero(Basis.TransformNormal(Input));
        InOutValues[Value]     = Output.X;
        InOutValues[Value + 1] = Output.Y;
        InOutValues[Value + 2] = Output.Z;
    }
}

// A deforming mesh's frames changed as the scene they belong to was, each as it's read
class FBasisFrameSource final : public IGeometryCacheFrameSource
{
public:
    FBasisFrameSource(const TSharedPtr<IGeometryCacheFrameSource>& InSource, const FMatrix4& InBasis, const FMatrix4& InTurn)
        : Source(InSource)
        , Basis(InBasis)
        , Turn(InTurn)
    {
    }

    virtual bool ReadFrame(int32 Index, FGeometryCacheSourceFrame& OutFrame, TArray<FString>& OutWarnings, FString& OutError) override
    {
        if (!Source->ReadFrame(Index, OutFrame, OutWarnings, OutError))
        {
            return false;
        }

        TransformValues(OutFrame.Positions, Basis, true);
        TransformValues(OutFrame.Normals, Turn, false);

        // Velocities are distances a second, scaled and turned as positions are
        TransformValues(OutFrame.Velocities, Basis, true);
        return true;
    }

    virtual bool IsIndependent() const override
    {
        return Source->IsIndependent();
    }

private:
    TSharedPtr<IGeometryCacheFrameSource> Source;
    FMatrix4                              Basis;
    FMatrix4                              Turn;
};

FMatrix4 ImportScenes::GetWorldTransform(const FImportScene& Scene, int32 NodeIndex)
{
    FMatrix4 World = Scene.Nodes[NodeIndex].LocalTransform;
    for (int32 Parent = Scene.Nodes[NodeIndex].Parent; Parent >= 0; Parent = Scene.Nodes[Parent].Parent)
    {
        World = World * Scene.Nodes[Parent].LocalTransform;
    }

    return World;
}

FMatrix4 ImportScenes::MirrorTransform(const FMatrix4& Transform, int32 Axis)
{
    CHECK(Axis >= 0 && Axis < 3);

    FMatrix4 Result = Transform;
    for (int32 Index = 0; Index < 4; ++Index)
    {
        Result.M[Axis][Index] = -Result.M[Axis][Index];
        Result.M[Index][Axis] = -Result.M[Index][Axis];
    }

    return Result;
}

void ImportScenes::ChangeBasis(FImportScene& Scene, const FMatrix4& Basis)
{
    TRACE_SCOPE(TEXT("Model: change basis"));

    // The turn alone, the basis without its uniform scale, which a turn between axes keeps a signed permutation
    const float Scale = FVector3(Basis.M[0][0], Basis.M[0][1], Basis.M[0][2]).GetLength();
    FMatrix4    Turn  = FMatrix4::Identity();
    for (int32 Row = 0; Row < 3; ++Row)
    {
        for (int32 Column = 0; Column < 3; ++Column)
        {
            Turn.M[Row][Column] = Basis.M[Row][Column] / Scale;
        }
    }

    const FMatrix4 Inverse = Basis.GetInverse();
    for (FMeshData& Mesh : Scene.Meshes)
    {
        for (FSourceVertex& Vertex : Mesh.Vertices)
        {
            Vertex.Position = Basis.TransformCoord(Vertex.Position);
            Vertex.Normal   = FoldNegativeZero(Turn.TransformNormal(Vertex.Normal));
            Vertex.Tangent  = FoldNegativeZero(Turn.TransformNormal(Vertex.Tangent));
        }
    }

    // Each space's transform from its parent's: B^-1 T B, so a point in any space lands at its old world position through the basis
    for (FImportNode& Node : Scene.Nodes)
    {
        Node.LocalTransform = Inverse * Node.LocalTransform * Basis;
    }

    // An instance's orientation is a turn about an axis, which turns with the space; its scales go with the axes they scale
    for (FImportInstancer& Instancer : Scene.Instancers)
    {
        for (FVector3& Position : Instancer.Positions)
        {
            Position = Basis.TransformCoord(Position);
        }

        for (FVector4& Orientation : Instancer.Orientations)
        {
            const FVector3 Axis = FoldNegativeZero(Turn.TransformNormal(FVector3(Orientation.X, Orientation.Y, Orientation.Z)));
            Orientation = FVector4(Axis.X, Axis.Y, Axis.Z, Orientation.W);
        }

        for (FVector3& InstanceScale : Instancer.Scales)
        {
            const float Values[3] = { InstanceScale.X, InstanceScale.Y, InstanceScale.Z };
            float       Swapped[3] = { 0.0f, 0.0f, 0.0f };
            for (int32 Row = 0; Row < 3; ++Row)
            {
                for (int32 Column = 0; Column < 3; ++Column)
                {
                    Swapped[Column] += Math::Abs(Turn.M[Row][Column]) * Values[Row];
                }
            }

            InstanceScale = FVector3(Swapped[0], Swapped[1], Swapped[2]);
        }
    }

    for (FImportEnvironment& Environment : Scene.Environments)
    {
        Environment.Orientation = Environment.Orientation * Turn;
    }

    for (FImportGeometryCache& Cache : Scene.GeometryCaches)
    {
        if (Cache.Source)
        {
            Cache.Source = MakeSharedPtr<FBasisFrameSource>(Cache.Source, Basis, Turn);
        }
    }
}

bool ImportScenes::SetTextureWrap(FImportMaterial& Material, EMaterialTexture::Type Texture, EMaterialTextureWrap WrapU, EMaterialTextureWrap WrapV)
{
    const bool bSame = Material.WrapU == WrapU && Material.WrapV == WrapV;
    if (Material.WrapTexture < 0 || (Texture == EMaterialTexture::Diffuse && Material.WrapTexture != EMaterialTexture::Diffuse))
    {
        const bool bFirst = Material.WrapTexture < 0;
        Material.WrapU       = WrapU;
        Material.WrapV       = WrapV;
        Material.WrapTexture = Texture;
        return bFirst || bSame;
    }

    return bSame;
}

FMeshData ImportScenes::BakeNodeMesh(const FImportScene& Scene, int32 NodeIndex)
{
    return BakeNodeMesh(Scene, NodeIndex, GetWorldTransform(Scene, NodeIndex));
}

FMeshData ImportScenes::BakeNodeMesh(const FImportScene& Scene, int32 NodeIndex, const FMatrix4& World)
{
    TRACE_SCOPE(TEXT("BakeNodeMesh"));
    const FImportNode& Node = Scene.Nodes[NodeIndex];
    CHECK(Node.Mesh >= 0 && Node.Mesh < Scene.Meshes.Size());

    FMeshData Mesh = Scene.Meshes[Node.Mesh];
    Mesh.Name = Node.Name;

    if (!(World == FMatrix4::Identity()))
    {
        // A node flattened along an axis has no inverse; its adjugate is the inverse but for a scale, and finite
        const FMatrix4 Inverse         = World.GetInverse();
        const FMatrix4 NormalTransform = (Inverse.ContainsNaN() || Inverse.ContainsInfinity() ? World.GetAdjugate() : Inverse).GetTranspose();
        const bool     bMirrors        = World.GetDeterminant() < 0.0f;

        for (FSourceVertex& Vertex : Mesh.Vertices)
        {
            Vertex.Position = World.Transform(Vertex.Position);
            Vertex.Normal   = NormalTransform.TransformNormal(Vertex.Normal).GetNormalized();
            Vertex.Tangent  = World.TransformNormal(Vertex.Tangent).GetNormalized();

            if (bMirrors)
            {
                Vertex.TangentSign = -Vertex.TangentSign;
            }
        }

        if (bMirrors)
        {
            for (int32 Index = 0; Index + 2 < Mesh.Indices.Size(); Index += 3)
            {
                Swap(Mesh.Indices[Index + 1], Mesh.Indices[Index + 2]);
            }
        }
    }

    for (FSubMesh& SubMesh : Mesh.SubMeshes)
    {
        const int32 Slot = SubMesh.MaterialIndex;
        SubMesh.MaterialIndex = (Slot >= 0 && Slot < Node.Materials.Size()) ? Node.Materials[Slot] : -1;
    }

    return Mesh;
}

void ImportScenes::TriangulatePolygon(const TArray<double>& Points, const int32* FacePoints, int32 NumCorners, TArray<int32>& OutCorners)
{
    if (NumCorners < 3)
    {
        return;
    }

    if (NumCorners == 3)
    {
        AddTriangle(OutCorners, 0, 1, 2);
        return;
    }

    if (NumCorners == 4)
    {
        // Split from its first corner unless that turns a triangle over, as in a quad whose second or fourth corner is concave
        FPolygonCorner Quad[4];
        const double Turned = -1.0e-9 * ProjectCorners(Points, FacePoints, NumCorners, Quad);
        const bool   bFan   = GetTurn(Quad[0], Quad[1], Quad[2]) >= Turned && GetTurn(Quad[0], Quad[2], Quad[3]) >= Turned;
        if (bFan || GetTurn(Quad[0], Quad[1], Quad[3]) < Turned || GetTurn(Quad[1], Quad[2], Quad[3]) < Turned)
        {
            AddTriangle(OutCorners, 0, 1, 2);
            AddTriangle(OutCorners, 0, 2, 3);
        }
        else
        {
            AddTriangle(OutCorners, 0, 1, 3);
            AddTriangle(OutCorners, 1, 2, 3);
        }

        return;
    }

    TArray<FPolygonCorner> Corners;
    Corners.Resize(NumCorners);
    ProjectCorners(Points, FacePoints, NumCorners, Corners.Data());

    // The first ear from the lowest corner left is clipped each time. The budget holds a polygon of tens of thousands of corners, and what
    // one larger has left by then is fanned, as is what has no ear since its outline crosses itself
    int32 First    = 0;
    int32 NumLeft  = NumCorners;
    int64 NumSteps = 0;
    while (NumLeft > 3 && NumSteps < MAX_CLIPPING_STEPS)
    {
        bool  bClipped = false;
        int32 Current  = First;
        for (int32 Tried = 0; Tried < NumLeft && !bClipped; ++Tried)
        {
            FPolygonCorner& Ear = Corners[Current];
            ++NumSteps;

            const bool bStillBlocked = Ear.Blocker >= 0 && Corners[Ear.Blocker].Next >= 0;
            if (!bStillBlocked && IsEar(Corners, Current, NumSteps))
            {
                const int32 Previous = Ear.Previous;
                const int32 Next     = Ear.Next;
                AddTriangle(OutCorners, Previous, Current, Next);

                Corners[Previous].Next    = Next;
                Corners[Previous].Blocker = -1;
                Corners[Next].Previous    = Previous;
                Corners[Next].Blocker     = -1;
                Ear.Next = -1;

                First    = Current == First ? Next : First;
                bClipped = true;
                --NumLeft;
            }
            else
            {
                Current = Ear.Next;
            }
        }

        if (!bClipped)
        {
            break;
        }
    }

    for (int32 Second = Corners[First].Next; Corners[Second].Next != First; Second = Corners[Second].Next)
    {
        AddTriangle(OutCorners, First, Second, Corners[Second].Next);
    }
}

void ImportScenes::FitFrame(FGeometryCacheSourceFrame& Frame, const FGeometryCacheDesc& Desc)
{
    if (!Desc.bUVs)
    {
        Frame.UVs.Clear();
        Frame.UVIndices.Clear();
    }
    else if (Frame.UVIndices.IsEmpty())
    {
        Frame.UVs.Reset(2, 0.0f);
        Frame.UVIndices.Reset(Frame.FaceIndices.Size(), 0);
    }

    if (!Desc.bVelocities)
    {
        Frame.Velocities.Clear();
    }
    else if (Frame.Velocities.Size() != Frame.Positions.Size())
    {
        Frame.Velocities.Reset(Frame.Positions.Size(), 0.0f);
    }
}

FMeshData ImportScenes::MakeMesh(const FString& Name, const FGeometryCacheSourceFrame& Frame, int32 NumSlots)
{
    TRACE_SCOPE(TEXT("MakeMesh"));
    FMeshData Mesh;
    Mesh.Name = Name;
    // Each colour value encoded once, as the stream holds it, for the corners that read it
    TArray<FColor> Colors;
    if (!Frame.ColorIndices.IsEmpty())
    {
        Mesh.VertexAttributes |= EMeshVertexAttributes::Color;
        Colors.Reserve(Frame.Colors.Size() / 4);
        for (int32 Value = 0; Value * 4 + 3 < Frame.Colors.Size(); ++Value)
        {
            const float* Color = Frame.Colors.Data() + Value * 4;
            Colors.Add(FSourceVertex::MakeColor(Color[0], Color[1], Color[2], Color[3]));
        }
    }

    // The triangles grouped by slot in one pass, each slot's in their order; a triangle whose slot is out of range is left out
    const int32   NumTriangles = Frame.FaceCounts.Size();
    const int32   NumGroups    = Math::Max(NumSlots, 1);
    TArray<int32> SlotStarts;
    SlotStarts.Reset(NumGroups + 1, 0);
    for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
    {
        const int32 Slot = Frame.FaceSlots.IsEmpty() ? 0 : Frame.FaceSlots[Triangle];
        if (Slot >= 0 && Slot < NumGroups)
        {
            ++SlotStarts[Slot + 1];
        }
    }

    for (int32 Slot = 0; Slot < NumGroups; ++Slot)
    {
        SlotStarts[Slot + 1] += SlotStarts[Slot];
    }

    TArray<int32> SlotTriangles;
    TArray<int32> SlotEnds = SlotStarts;
    SlotTriangles.Resize(SlotStarts[NumGroups]);
    for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
    {
        const int32 Slot = Frame.FaceSlots.IsEmpty() ? 0 : Frame.FaceSlots[Triangle];
        if (Slot >= 0 && Slot < NumGroups)
        {
            SlotTriangles[SlotEnds[Slot]++] = Triangle;
        }
    }

    Mesh.Indices.Reserve(SlotStarts[NumGroups] * 3);
    for (int32 Slot = 0; Slot < NumGroups; ++Slot)
    {
        FSubMesh SubMesh;
        SubMesh.BaseVertex    = static_cast<uint32>(Mesh.Vertices.Size());
        SubMesh.StartIndex    = static_cast<uint32>(Mesh.Indices.Size());
        SubMesh.MaterialIndex = Slot;

        // Each slot welds its corners on its own
        FVertexWelder Welder;
        for (int32 Grouped = SlotStarts[Slot]; Grouped < SlotStarts[Slot + 1]; ++Grouped)
        {
            const int32 Triangle = SlotTriangles[Grouped];
            for (int32 Corner = Triangle * 3; Corner < Triangle * 3 + 3; ++Corner)
            {
                const float* Position = Frame.Positions.Data() + Frame.FaceIndices[Corner] * 3;
                const float* Normal   = Frame.Normals.Data() + Frame.NormalIndices[Corner] * 3;
                FSourceVertex Vertex;
                Vertex.Position = FVector3(Position[0], Position[1], Position[2]);
                Vertex.Normal   = FVector3(Normal[0], Normal[1], Normal[2]);
                if (!Frame.UVIndices.IsEmpty())
                {
                    Vertex.TexCoord = FVector2(Frame.UVs[Frame.UVIndices[Corner] * 2], Frame.UVs[Frame.UVIndices[Corner] * 2 + 1]);
                }

                if (!Colors.IsEmpty())
                {
                    Vertex.Color = Colors[Frame.ColorIndices[Corner]];
                }

                Mesh.Indices.Add(Welder.Weld(Mesh.Vertices, Vertex));
            }
        }

        SubMesh.VertexCount = static_cast<uint32>(Mesh.Vertices.Size()) - SubMesh.BaseVertex;
        SubMesh.IndexCount  = static_cast<uint32>(Mesh.Indices.Size()) - SubMesh.StartIndex;
        if (SubMesh.IndexCount > 0)
        {
            Mesh.SubMeshes.Add(SubMesh);
        }
    }

    return Mesh;
}
