#include "Core/Containers/Map.h"
#include "Core/Math/Math.h"
#include "Core/Misc/FrameProfiler.h"
#include "AssetCore/ImportScene.h"
#include "AssetCore/VertexWelder.h"

#include <cmath>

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
        const FMatrix4 NormalTransform = World.GetInverse().GetTranspose();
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
    if (NumCorners <= 4)
    {
        for (int32 Corner = 1; Corner + 1 < NumCorners; ++Corner)
        {
            OutCorners.Add(0);
            OutCorners.Add(Corner);
            OutCorners.Add(Corner + 1);
        }

        return;
    }

    // Newell's normal picks the plane to project onto
    double Normal[3] = {};
    for (int32 Corner = 0; Corner < NumCorners; ++Corner)
    {
        const double* Current = &Points[FacePoints[Corner] * 3];
        const double* Next    = &Points[FacePoints[(Corner + 1) % NumCorners] * 3];
        Normal[0] += (Current[1] - Next[1]) * (Current[2] + Next[2]);
        Normal[1] += (Current[2] - Next[2]) * (Current[0] + Next[0]);
        Normal[2] += (Current[0] - Next[0]) * (Current[1] + Next[1]);
    }

    const int32 Drop  = std::fabs(Normal[0]) > std::fabs(Normal[1]) ? (std::fabs(Normal[0]) > std::fabs(Normal[2]) ? 0 : 2) : (std::fabs(Normal[1]) > std::fabs(Normal[2]) ? 1 : 2);
    const int32 AxisU = (Drop + 1) % 3;
    const int32 AxisV = (Drop + 2) % 3;
    const double Sign = Normal[Drop] < 0.0 ? -1.0 : 1.0;
    const auto Projected = [&](int32 Corner, double& OutU, double& OutV)
    {
        OutU = Points[FacePoints[Corner] * 3 + AxisU];
        OutV = Points[FacePoints[Corner] * 3 + AxisV] * Sign;
    };

    TArray<int32> Remaining;
    for (int32 Corner = 0; Corner < NumCorners; ++Corner)
    {
        Remaining.Add(Corner);
    }

    int32 Guard = NumCorners * NumCorners;
    while (Remaining.Size() > 3 && Guard-- > 0)
    {
        bool bClipped = false;
        for (int32 Index = 0; Index < Remaining.Size() && !bClipped; ++Index)
        {
            const int32 Previous = Remaining[(Index + Remaining.Size() - 1) % Remaining.Size()];
            const int32 Current  = Remaining[Index];
            const int32 Next     = Remaining[(Index + 1) % Remaining.Size()];
            double AU, AV, BU, BV, CU, CV;
            Projected(Previous, AU, AV);
            Projected(Current, BU, BV);
            Projected(Next, CU, CV);
            if ((BU - AU) * (CV - AV) - (BV - AV) * (CU - AU) <= 0.0)
            {
                continue;
            }

            bool bContains = false;
            for (int32 Other : Remaining)
            {
                if (Other == Previous || Other == Current || Other == Next)
                {
                    continue;
                }

                double PU, PV;
                Projected(Other, PU, PV);
                const double D1 = (BU - AU) * (PV - AV) - (BV - AV) * (PU - AU);
                const double D2 = (CU - BU) * (PV - BV) - (CV - BV) * (PU - BU);
                const double D3 = (AU - CU) * (PV - CV) - (AV - CV) * (PU - CU);
                bContains = bContains || (D1 >= 0.0 && D2 >= 0.0 && D3 >= 0.0);
            }

            if (!bContains)
            {
                OutCorners.Add(Previous);
                OutCorners.Add(Current);
                OutCorners.Add(Next);
                Remaining.RemoveAt(Index);
                bClipped = true;
            }
        }

        if (!bClipped)
        {
            break;
        }
    }

    for (int32 Index = 1; Index + 1 < Remaining.Size(); ++Index)
    {
        OutCorners.Add(Remaining[0]);
        OutCorners.Add(Remaining[Index]);
        OutCorners.Add(Remaining[Index + 1]);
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
