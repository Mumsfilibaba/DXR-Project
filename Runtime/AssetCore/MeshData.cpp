#include "AssetCore/MeshData.h"
#include "AssetCore/VertexWelder.h"
#include "Core/Containers/Map.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Misc/OutputDeviceManager.h"

#include <cmath>

// Below this a tangent is treated as collapsed, since normalizing it in a shader would produce NaN.
constexpr float TangentLengthSquaredEpsilon = 1.0e-12f;

struct FTriangleTangentFrame
{
    FVector3 Tangent;
    FVector3 Bitangent;
    float    Determinant;
};

// Lengyel's method
static FTriangleTangentFrame ComputeTriangleTangentFrame(const FSourceVertex& Vertex0, const FSourceVertex& Vertex1, const FSourceVertex& Vertex2)
{
    const FVector3 Edge1    = Vertex1.Position - Vertex0.Position;
    const FVector3 Edge2    = Vertex2.Position - Vertex0.Position;
    const FVector2 DeltaUV1 = Vertex1.TexCoord - Vertex0.TexCoord;
    const FVector2 DeltaUV2 = Vertex2.TexCoord - Vertex0.TexCoord;

    FTriangleTangentFrame Frame;
    Frame.Determinant = DeltaUV1.X * DeltaUV2.Y - DeltaUV2.X * DeltaUV1.Y;

    const float RcpDenom = Math::Abs<float>(Frame.Determinant) > 0.0f ? 1.0f / Frame.Determinant : 0.0f;

    Frame.Tangent.X = RcpDenom * (DeltaUV2.Y * Edge1.X - DeltaUV1.Y * Edge2.X);
    Frame.Tangent.Y = RcpDenom * (DeltaUV2.Y * Edge1.Y - DeltaUV1.Y * Edge2.Y);
    Frame.Tangent.Z = RcpDenom * (DeltaUV2.Y * Edge1.Z - DeltaUV1.Y * Edge2.Z);

    Frame.Bitangent.X = RcpDenom * (DeltaUV1.X * Edge2.X - DeltaUV2.X * Edge1.X);
    Frame.Bitangent.Y = RcpDenom * (DeltaUV1.X * Edge2.Y - DeltaUV2.X * Edge1.Y);
    Frame.Bitangent.Z = RcpDenom * (DeltaUV1.X * Edge2.Z - DeltaUV2.X * Edge1.Z);

    return Frame;
}

static float DeriveTangentSign(const FVector3& Normal, const FVector3& Tangent, const FVector3& AccumulatedBitangent)
{
    return (Normal.CrossProduct(Tangent).DotProduct(AccumulatedBitangent) < 0.0f) ? -1.0f : 1.0f;
}

FMeshData::FMeshData()
    : Name()
    , SubMeshes()
    , Indices()
    , Vertices()
    , VertexAttributes(FMeshStreamLayout::GetStandardStaticMesh().GetAttributeFlags())
    , PackedStreams()
    , PackedVertexCount(0)
{
}

FMeshData::FMeshData(const FMeshData& Other) = default;

FMeshData::FMeshData(FMeshData&& Other) = default;

FMeshData::~FMeshData() = default;

FMeshData& FMeshData::operator=(const FMeshData& Other) = default;

FMeshData& FMeshData::operator=(FMeshData&& Other) = default;

static_assert(TIsMoveConstructible<FMeshData>::Value,
    "FMeshData is moved into FModelData::Meshes by the importers; without a move constructor TArray silently deep-copies every mesh");

bool FMeshData::PackVertexStreams(TArray64<uint8> (&OutStreams)[MESH_MAX_STREAMS]) const
{
    const int32 VertexCount = Vertices.Size();

    const FMeshStreamLayout& Layout = GetStreamLayout();

    for (uint8 StreamIndex = 0; StreamIndex < Layout.GetNumStreams(); StreamIndex++)
    {
        const uint16 Stride = Layout.GetStreamStride(StreamIndex);
        if (Stride == 0)
        {
            continue;
        }

        TArray64<uint8>& StreamData = OutStreams[StreamIndex];
        StreamData.Resize(int64(VertexCount) * Stride);

        for (const FMeshStreamElement& Attribute : Layout.GetElements())
        {
            if (Attribute.StreamIndex != StreamIndex)
            {
                continue;
            }

            for (int32 Index = 0; Index < VertexCount; Index++)
            {
                const FSourceVertex& Vertex = Vertices[Index];
                void* Destination = StreamData.Data() + (int64(Index) * Stride) + Attribute.ByteOffset;

                switch (Attribute.Element)
                {
                    case EMeshVertexElement::Position:
                        *reinterpret_cast<FVector3*>(Destination) = Vertex.Position;
                        break;

                    case EMeshVertexElement::Normal:
                        *reinterpret_cast<FRGBA16Snorm*>(Destination) = FRGBA16Snorm(Vertex.Normal);
                        break;

                    case EMeshVertexElement::Tangent:
                        *reinterpret_cast<FRGBA16Snorm*>(Destination) = FRGBA16Snorm(Vertex.Tangent, Vertex.TangentSign);
                        break;

                    case EMeshVertexElement::TexCoord0:
                        *reinterpret_cast<FVector2*>(Destination) = Vertex.TexCoord;
                        break;

                    case EMeshVertexElement::Color:
                        *reinterpret_cast<uint32*>(Destination) = Vertex.Color.ToPackedRGBA();
                        break;

                    default:
                        LOG_ERROR("Mesh '%s' declares vertex element %u, which FSourceVertex cannot provide", Name.Data(), UnderlyingTypeValue(Attribute.Element));
                        return false;
                }
            }
        }
    }

    return true;
}

void FMeshData::UnpackVertexStreams(TArray<FSourceVertex>& OutVertices) const
{
    OutVertices.Clear();
    OutVertices.Resize(PackedVertexCount);

    const FMeshStreamLayout& Layout = GetStreamLayout();
    for (const FMeshStreamElement& Attribute : Layout.GetElements())
    {
        const uint16 Stride = Layout.GetStreamStride(Attribute.StreamIndex);
        const uint8* Source = PackedStreams[Attribute.StreamIndex].Data() + Attribute.ByteOffset;
        for (int32 Index = 0; Index < PackedVertexCount; ++Index, Source += Stride)
        {
            FSourceVertex& Vertex = OutVertices[Index];
            if (Attribute.Element == EMeshVertexElement::Position)
            {
                Memory::Memcpy(&Vertex.Position, Source, sizeof(Vertex.Position));
            }
            else if (Attribute.Element == EMeshVertexElement::TexCoord0)
            {
                Memory::Memcpy(&Vertex.TexCoord, Source, sizeof(Vertex.TexCoord));
            }
            else if (Attribute.Element == EMeshVertexElement::Color)
            {
                Memory::Memcpy(&Vertex.Color, Source, sizeof(Vertex.Color));
            }
            else
            {
                FRGBA16Snorm Packed;
                Memory::Memcpy(&Packed, Source, sizeof(Packed));

                const FVector3 Direction = FVector3(FRGBA16Snorm::DecodeChannel(Packed.R), FRGBA16Snorm::DecodeChannel(Packed.G), FRGBA16Snorm::DecodeChannel(Packed.B));
                if (Attribute.Element == EMeshVertexElement::Normal)
                {
                    Vertex.Normal = Direction;
                }
                else
                {
                    Vertex.Tangent     = Direction;
                    Vertex.TangentSign = Packed.A < 0 ? -1.0f : 1.0f;
                }
            }
        }
    }
}

TArray<uint16> FMeshData::GetSmallIndices() const
{
    TArray<uint16> NewArray;
    NewArray.Reserve(Indices.Size());

    for (uint32 Index : Indices)
    {
        NewArray.Add(static_cast<uint16>(Index));
    }

    return NewArray;
}

void FMeshData::Optimize(uint32 StartVertex)
{
    TRACE_SCOPE(TEXT("Mesh: optimize"));
    // Each vertex from StartVertex on merges into the first identical vertex, and the others keep their order
    const int32 VertexCount = Vertices.Size();

    FVertexWelder  Welder;
    TArray<uint32> Remap;
    Remap.Resize(VertexCount);

    // A kept vertex is written to its place right after the welder records it there
    uint32 NumKept = 0;
    for (int32 Index = 0; Index < VertexCount; ++Index)
    {
        const FSourceVertex Vertex = Vertices[Index];
        const uint32        First  = Welder.FindOrAdd(Vertices, Vertex, NumKept);
        if (First != NumKept && static_cast<uint32>(Index) >= StartVertex)
        {
            Remap[Index] = First;
            continue;
        }

        Remap[Index] = NumKept;
        Vertices[NumKept++] = Vertex;
    }

    Vertices.Resize(static_cast<int32>(NumKept));

    for (uint32& VertexIndex : Indices)
    {
        VertexIndex = Remap[VertexIndex];
    }
}

void FMeshData::CalculateHardNormals()
{
    CHECK(Indices.Size() % 3 == 0);

    for (int32 i = 0; i < Indices.Size(); i += 3)
    {
        FSourceVertex& Vertex0 = Vertices[Indices[i + 0]];
        FSourceVertex& Vertex1 = Vertices[Indices[i + 1]];
        FSourceVertex& Vertex2 = Vertices[Indices[i + 2]];

        FVector3 Edge0  = Vertex2.Position - Vertex0.Position;
        FVector3 Edge1  = Vertex1.Position - Vertex0.Position;
        FVector3 Normal = Edge0.CrossProduct(Edge1);
        Normal.Normalize();

        Vertex0.Normal = Normal;
        Vertex1.Normal = Normal;
        Vertex2.Normal = Normal;
    }
}

void FMeshData::CalculateSoftNormals()
{
    TRACE_SCOPE(TEXT("Mesh: normals"));
    CHECK(Indices.Size() % 3 == 0);

    // TODO: Write better version. For now calculate the hard normals and then average all of them
    CalculateHardNormals();

    for (int32 i = 0; i < Indices.Size(); i += 3)
    {
        FSourceVertex& Vertex0 = Vertices[Indices[i + 0]];
        FSourceVertex& Vertex1 = Vertices[Indices[i + 1]];
        FSourceVertex& Vertex2 = Vertices[Indices[i + 2]];

        FVector3 Edge0  = Vertex2.Position - Vertex0.Position;
        FVector3 Edge1  = Vertex1.Position - Vertex0.Position;
        FVector3 Normal = Edge0.CrossProduct(Edge1);
        Normal.Normalize();

        // Average current and new normal
        Vertex0.Normal = (Vertex0.Normal + Normal) * 0.5f;
        Vertex0.Normal.Normalize();
        Vertex1.Normal = (Vertex1.Normal + Normal) * 0.5f;
        Vertex1.Normal.Normalize();
        Vertex2.Normal = (Vertex2.Normal + Normal) * 0.5f;
        Vertex2.Normal.Normalize();
    }
}

void FMeshData::ComputeNormals(float SmoothingAngle)
{
    TRACE_SCOPE(TEXT("Mesh: computed normals"));
    CHECK(Indices.Size() % 3 == 0);

    // Each face's direction, out of its front as the importers wind triangles, and each corner's angle, which weighs the face there, so a
    // polygon gives a corner its normal alike however it was split into triangles
    const int32      NumTriangles = Indices.Size() / 3;
    TArray<FVector3> FaceDirections;
    TArray<float>    CornerAngles;
    FaceDirections.Reserve(NumTriangles);
    CornerAngles.Reserve(Indices.Size());
    for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
    {
        const FVector3 Positions[3] = { Vertices[Indices[Triangle * 3]].Position, Vertices[Indices[Triangle * 3 + 1]].Position, Vertices[Indices[Triangle * 3 + 2]].Position };
        const FVector3 Normal       = (Positions[1] - Positions[0]).CrossProduct(Positions[2] - Positions[0]);
        const float    Length       = Normal.GetLength();
        FaceDirections.Add(Length > 0.0f ? Normal / Length : FVector3(0.0f, 0.0f, 0.0f));
        for (int32 Corner = 0; Corner < 3; ++Corner)
        {
            const FVector3 First  = (Positions[(Corner + 1) % 3] - Positions[Corner]).GetNormalized();
            const FVector3 Second = (Positions[(Corner + 2) % 3] - Positions[Corner]).GetNormalized();
            CornerAngles.Add(Length > 0.0f ? std::acos(Math::Clamp(First.DotProduct(Second), -1.0f, 1.0f)) : 0.0f);
        }
    }

    // The corners in order of their positions' bits, so those at one position are a run
    TArray<int32> Corners;
    Corners.Reserve(Indices.Size());
    for (int32 Corner = 0; Corner < Indices.Size(); ++Corner)
    {
        Corners.Add(Corner);
    }

    const auto GetKey = [this](int32 Corner, int32 Axis)
    {
        const FVector3& Position = Vertices[Indices[Corner]].Position;
        return GetWeldBits(Axis == 0 ? Position.X : Axis == 1 ? Position.Y : Position.Z);
    };

    Corners.SortWithPredicate([&GetKey](int32 Left, int32 Right)
    {
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            if (GetKey(Left, Axis) != GetKey(Right, Axis))
            {
                return GetKey(Left, Axis) < GetKey(Right, Axis);
            }
        }

        return Left < Right;
    });

    // A corner's normal: the sum of its face's and those of the faces at its position within the angle of it, in one order for all of them, so
    // corners with the same faces weld. Only the faces with an angle there count, which a face without area never has
    const float      MinCosine = std::cos(Math::Clamp(SmoothingAngle, 0.0f, 180.0f) * (3.14159265358979323846f / 180.0f)) - 1.0e-6f;
    TArray<int32>    Weighing;
    TArray<FVector3> CornerNormals;
    CornerNormals.Resize(Indices.Size());
    for (int32 Start = 0; Start < Corners.Size();)
    {
        int32 End = Start + 1;
        while (End < Corners.Size() && GetKey(Corners[End], 0) == GetKey(Corners[Start], 0) && GetKey(Corners[End], 1) == GetKey(Corners[Start], 1) &&
               GetKey(Corners[End], 2) == GetKey(Corners[Start], 2))
        {
            ++End;
        }

        FVector3 Total(0.0f, 0.0f, 0.0f);
        Weighing.Clear();
        for (int32 Index = Start; Index < End; ++Index)
        {
            if (CornerAngles[Corners[Index]] > 0.0f)
            {
                Weighing.Add(Corners[Index]);
                Total += FaceDirections[Corners[Index] / 3] * CornerAngles[Corners[Index]];
            }
        }

        for (int32 Index = Start; Index < End; ++Index)
        {
            // A face without area has no direction for others to be within the angle of, and takes every face's from a right angle on
            const FVector3& Direction = FaceDirections[Corners[Index] / 3];
            const bool      bDirected = Direction.DotProduct(Direction) > 0.0f;
            FVector3        Sum       = MinCosine <= (bDirected ? -1.0f : 0.0f) ? Total : FVector3(0.0f, 0.0f, 0.0f);
            for (int32 Other = 0; bDirected && MinCosine > -1.0f && Other < Weighing.Size(); ++Other)
            {
                const FVector3& OtherDirection = FaceDirections[Weighing[Other] / 3];
                if (Direction.DotProduct(OtherDirection) >= MinCosine)
                {
                    Sum += OtherDirection * CornerAngles[Weighing[Other]];
                }
            }

            const float Length = Sum.GetLength();
            CornerNormals[Corners[Index]] = Length > 0.0f ? FoldNegativeZero(Sum / Length) : FVector3(0.0f, 1.0f, 0.0f);
        }

        Start = End;
    }

    // Welded again in the corners' order, each submesh on its own, so its indices stay inside the vertices its range gives
    TArray<FSourceVertex> Welded;
    TArray<uint32>        WeldedIndices;
    FVertexWelder         Welder;
    Welded.Reserve(Vertices.Size());
    WeldedIndices.Reserve(Indices.Size());

    // A submesh without indices never starts, so its range is made empty where it's passed
    const auto EndSubMesh = [this, &Welded](int32 Index)
    {
        SubMeshes[Index].BaseVertex  = SubMeshes[Index].IndexCount == 0 ? static_cast<uint32>(Welded.Size()) : SubMeshes[Index].BaseVertex;
        SubMeshes[Index].VertexCount = static_cast<uint32>(Welded.Size()) - SubMeshes[Index].BaseVertex;
    };

    int32 SubMesh = 0;
    for (int32 Corner = 0; Corner < Indices.Size(); ++Corner)
    {
        for (; SubMesh < SubMeshes.Size() && static_cast<uint32>(Corner) >= SubMeshes[SubMesh].StartIndex + SubMeshes[SubMesh].IndexCount; ++SubMesh)
        {
            EndSubMesh(SubMesh);
        }

        if (SubMesh < SubMeshes.Size() && static_cast<uint32>(Corner) == SubMeshes[SubMesh].StartIndex)
        {
            SubMeshes[SubMesh].BaseVertex = static_cast<uint32>(Welded.Size());
            Welder.Reset();
        }

        FSourceVertex Vertex = Vertices[Indices[Corner]];
        Vertex.Normal      = CornerNormals[Corner];
        Vertex.Tangent     = FVector3(0.0f, 0.0f, 0.0f);
        Vertex.TangentSign = 1.0f;
        WeldedIndices.Add(Welder.Weld(Welded, Vertex));
    }

    for (; SubMesh < SubMeshes.Size(); ++SubMesh)
    {
        EndSubMesh(SubMesh);
    }

    Vertices = ::Move(Welded);
    Indices  = ::Move(WeldedIndices);
}

void FMeshData::CalculateTangents()
{
    TRACE_SCOPE(TEXT("Mesh: tangents"));
    CHECK(Indices.Size() % 3 == 0);

    TArray<FVector3> TangentAccumulation;
    TangentAccumulation.Resize(Vertices.Size());

    TArray<FVector3> BitangentAccumulation;
    BitangentAccumulation.Resize(Vertices.Size());

    for (int32 i = 0; i < Indices.Size(); i += 3)
    {
        const uint32 Index0 = Indices[i + 0];
        const uint32 Index1 = Indices[i + 1];
        const uint32 Index2 = Indices[i + 2];

        const FTriangleTangentFrame Frame = ComputeTriangleTangentFrame(Vertices[Index0], Vertices[Index1], Vertices[Index2]);
        TangentAccumulation[Index0] += Frame.Tangent;
        TangentAccumulation[Index1] += Frame.Tangent;
        TangentAccumulation[Index2] += Frame.Tangent;

        BitangentAccumulation[Index0] += Frame.Bitangent;
        BitangentAccumulation[Index1] += Frame.Bitangent;
        BitangentAccumulation[Index2] += Frame.Bitangent;
    }

    for (int32 i = 0; i < Vertices.Size(); i++)
    {
        const FVector3 Tangent = TangentAccumulation[i].GetNormalized();
        Vertices[i].Tangent      = Tangent.GetOrthonormalTo(Vertices[i].Normal);
        Vertices[i].TangentSign  = DeriveTangentSign(Vertices[i].Normal, Vertices[i].Tangent, BitangentAccumulation[i]);
    }

    ValidateTangents();
    SplitTangentSeams();
}

void FMeshData::CalculateTangentSigns()
{
    CHECK(Indices.Size() % 3 == 0);

    TArray<FVector3> BitangentAccumulation;
    BitangentAccumulation.Resize(Vertices.Size());

    for (int32 i = 0; i < Indices.Size(); i += 3)
    {
        const uint32 Index0 = Indices[i + 0];
        const uint32 Index1 = Indices[i + 1];
        const uint32 Index2 = Indices[i + 2];

        const FTriangleTangentFrame Frame = ComputeTriangleTangentFrame(Vertices[Index0], Vertices[Index1], Vertices[Index2]);
        BitangentAccumulation[Index0] += Frame.Bitangent;
        BitangentAccumulation[Index1] += Frame.Bitangent;
        BitangentAccumulation[Index2] += Frame.Bitangent;
    }

    for (int32 i = 0; i < Vertices.Size(); i++)
    {
        Vertices[i].TangentSign = DeriveTangentSign(Vertices[i].Normal, Vertices[i].Tangent, BitangentAccumulation[i]);
    }

    ValidateTangents();
    SplitTangentSeams();
}

void FMeshData::SplitTangentSeams()
{
    CHECK(Indices.Size() % 3 == 0);

    const int32 OriginalVertexCount = Vertices.Size();

    TMap<uint32, uint32> SplitLookup;
    for (int32 i = 0; i < Indices.Size(); i += 3)
    {
        const FTriangleTangentFrame Frame = ComputeTriangleTangentFrame(Vertices[Indices[i + 0]], Vertices[Indices[i + 1]], Vertices[Indices[i + 2]]);
        if (Frame.Determinant == 0.0f)
        {
            continue;
        }

        const float TriangleSign = (Frame.Determinant < 0.0f) ? -1.0f : 1.0f;

        for (int32 Corner = 0; Corner < 3; Corner++)
        {
            const uint32 VertexIndex = Indices[i + Corner];
            if (Vertices[VertexIndex].TangentSign == TriangleSign)
            {
                continue;
            }

            // The sign is binary, so one duplicate per original vertex covers every triangle that disagrees with it.
            if (uint32* ExistingSplit = SplitLookup.Find(VertexIndex))
            {
                Indices[i + Corner] = *ExistingSplit;
                continue;
            }

            FSourceVertex SplitVertex = Vertices[VertexIndex];
            SplitVertex.TangentSign = TriangleSign;

            const uint32 SplitIndex = static_cast<uint32>(Vertices.Size());
            Vertices.Add(SplitVertex);

            SplitLookup[VertexIndex] = SplitIndex;
            Indices[i + Corner]      = SplitIndex;
        }
    }

    // Duplicates are appended to the end of the shared vertex array and reached through absolute indices, so they
    // do not belong to whichever submesh happens to be last. Rebuild every range from the indices it actually uses.
    const int32 NumSplitVertices = Vertices.Size() - OriginalVertexCount;
    if (NumSplitVertices > 0)
    {
        for (FSubMesh& SubMesh : SubMeshes)
        {
            if (SubMesh.IndexCount == 0)
            {
                continue;
            }

            uint32 MinIndex = ~uint32(0);
            uint32 MaxIndex = 0;

            const int32 IndexBegin = static_cast<int32>(SubMesh.StartIndex);
            const int32 IndexEnd   = IndexBegin + static_cast<int32>(SubMesh.IndexCount);
            for (int32 i = IndexBegin; i < IndexEnd; i++)
            {
                MinIndex = (Indices[i] < MinIndex) ? Indices[i] : MinIndex;
                MaxIndex = (Indices[i] > MaxIndex) ? Indices[i] : MaxIndex;
            }

            SubMesh.BaseVertex  = MinIndex;
            SubMesh.VertexCount = (MaxIndex - MinIndex) + 1;
        }
    }
}

void FMeshData::ValidateTangents()
{
    // A tangent that collapsed to zero is as unusable as a NaN.
    const auto IsValid = [](const FVector3& Vector)
    {
        return !Vector.ContainsInfinity() && !Vector.ContainsNaN() && Vector.GetLengthSquared() > TangentLengthSquaredEpsilon;
    };

    // Loop over each triangle (assumes indices are in groups of 3).
    for (int32 i = 0; i < Indices.Size(); i += 3)
    {
        const uint32 Index0 = Indices[i + 0];
        const uint32 Index1 = Indices[i + 1];
        const uint32 Index2 = Indices[i + 2];

        FSourceVertex& Vertex1 = Vertices[Index0];
        FSourceVertex& Vertex2 = Vertices[Index1];
        FSourceVertex& Vertex3 = Vertices[Index2];

        const bool bValid1 = IsValid(Vertex1.Tangent);
        const bool bValid2 = IsValid(Vertex2.Tangent);
        const bool bValid3 = IsValid(Vertex3.Tangent);

        // If any vertex in the triangle has invalid data, recalculate based on triangle geometry.
        if (!bValid1 || !bValid2 || !bValid3)
        {
            // Compute two edge vectors from the triangle.
            FVector3 Edge1 = Vertex2.Position - Vertex1.Position;
            FVector3 Edge2 = Vertex3.Position - Vertex1.Position;

            // Calculate the triangle's normal using the cross product, then normalize.
            FVector3 TriangleNormal  = Edge1.CrossProduct(Edge2).GetNormalized();
            FVector3 Arbitrary       = (Math::Abs<float>(TriangleNormal.X) < 0.9f) ? FVector3(1.0f, 0.0f, 0.0f) : FVector3(0.0f, 1.0f, 0.0f);
            FVector3 TriangleTangent = TriangleNormal.CrossProduct(Arbitrary).GetNormalized();

            // Update vertices with invalid tangent.
            if (!bValid1)
            {
                Vertex1.Tangent     = TriangleTangent.GetOrthonormalTo(TriangleNormal);
                Vertex1.TangentSign = 1.0f;
            }

            if (!bValid2)
            {
                Vertex2.Tangent     = TriangleTangent.GetOrthonormalTo(TriangleNormal);
                Vertex2.TangentSign = 1.0f;
            }

            if (!bValid3)
            {
                Vertex3.Tangent     = TriangleTangent.GetOrthonormalTo(TriangleNormal);
                Vertex3.TangentSign = 1.0f;
            }
        }
    }
}

void FMeshData::ReverseHandedness()
{
    CHECK(Indices.Size() % 3 == 0);

    // Reverse the triangle winding order
    for (int32 i = 0; i < Indices.Size(); i += 3)
    {
        uint32 TempIndex = Indices[i + 1];
        Indices[i + 1]   = Indices[i + 2];
        Indices[i + 2]   = TempIndex;
    }

    for (int32 i = 0; i < Vertices.Size(); ++i)
    {
        Vertices[i].Position.Z  *= -1.0f;
        Vertices[i].Normal.Z    *= -1.0f;
        Vertices[i].Tangent.Z   *= -1.0f;
        Vertices[i].TangentSign *= -1.0f;
    }
}

void FMeshData::InvertAxisX()
{
    // Reverse the triangle winding order
    for (int32 i = 0; i < Indices.Size(); i += 3)
    {
        uint32 TempIndex = Indices[i + 1];
        Indices[i + 1] = Indices[i + 2];
        Indices[i + 2] = TempIndex;
    }

    for (int32 i = 0; i < Vertices.Size(); ++i)
    {
        Vertices[i].Position.X  *= -1.0f;
        Vertices[i].Normal.X    *= -1.0f;
        Vertices[i].Tangent.X   *= -1.0f;
        Vertices[i].TangentSign *= -1.0f;
    }
}

void FMeshData::Subdivide(uint32 Subdivisions)
{
    if (Subdivisions < 1)
    {
        return;
    }

    FSourceVertex TempVertices[3];

    uint32 IndexCount     = 0;
    uint32 VertexCount    = 0;
    uint32 OldVertexCount = 0;

    Vertices.Reserve((Vertices.Size() * static_cast<uint32>(pow(2, Subdivisions))));
    Indices.Reserve((Indices.Size() * static_cast<uint32>(pow(4, Subdivisions))));

    for (uint32 i = 0; i < Subdivisions; i++)
    {
        OldVertexCount = uint32(Vertices.Size());
        IndexCount     = uint32(Indices.Size());

        CHECK(IndexCount % 3 == 0);

        for (uint32 j = 0; j < IndexCount; j += 3)
        {
            // Calculate Position
            FVector3 Position0 = Vertices[Indices[j]].Position;
            FVector3 Position1 = Vertices[Indices[j + 1]].Position;
            FVector3 Position2 = Vertices[Indices[j + 2]].Position;

            FVector3 Position = Position0 + Position1;
            TempVertices[0].Position = Position * 0.5f;

            Position = Position0 + Position2;
            TempVertices[1].Position = Position * 0.5f;

            Position = Position1 + Position2;
            TempVertices[2].Position = Position * 0.5f;

            // Calculate TexCoord
            FVector2 TexCoord0 = Vertices[Indices[j]].TexCoord;
            FVector2 TexCoord1 = Vertices[Indices[j + 1]].TexCoord;
            FVector2 TexCoord2 = Vertices[Indices[j + 2]].TexCoord;

            FVector2 TexCoord = TexCoord0 + TexCoord1;
            TempVertices[0].TexCoord = TexCoord * 0.5f;

            TexCoord = TexCoord0 + TexCoord2;
            TempVertices[1].TexCoord = TexCoord * 0.5f;

            TexCoord = TexCoord1 + TexCoord2;
            TempVertices[2].TexCoord = TexCoord * 0.5f;

            // Calculate Normal
            FVector3 Normal0 = Vertices[Indices[j]].Normal;
            FVector3 Normal1 = Vertices[Indices[j + 1]].Normal;
            FVector3 Normal2 = Vertices[Indices[j + 2]].Normal;

            FVector3 Normal = Normal0 + Normal1;
            Normal = Normal * 0.5f;
            TempVertices[0].Normal = Normal.GetNormalized();

            Normal = Normal0 + Normal2;
            Normal = Normal * 0.5f;
            TempVertices[1].Normal = Normal.GetNormalized();

            Normal = Normal1 + Normal2;
            Normal = Normal * 0.5f;
            TempVertices[2].Normal = Normal.GetNormalized();

            // Calculate Tangent
            FVector3 Tangent0 = Vertices[Indices[j]].Tangent;
            FVector3 Tangent1 = Vertices[Indices[j + 1]].Tangent;
            FVector3 Tangent2 = Vertices[Indices[j + 2]].Tangent;

            FVector3 Tangent        = Tangent0 + Tangent1;
            Tangent                 = Tangent * 0.5f;
            TempVertices[0].Tangent = Tangent.GetNormalized();

            Tangent                 = Tangent0 + Tangent2;
            Tangent                 = Tangent * 0.5f;
            TempVertices[1].Tangent = Tangent.GetNormalized();

            Tangent                 = Tangent1 + Tangent2;
            Tangent                 = Tangent * 0.5f;
            TempVertices[2].Tangent = Tangent.GetNormalized();

            const float TangentSign0 = Vertices[Indices[j]].TangentSign;
            const float TangentSign1 = Vertices[Indices[j + 1]].TangentSign;
            const float TangentSign2 = Vertices[Indices[j + 2]].TangentSign;

            TempVertices[0].TangentSign = TangentSign0 == TangentSign1 ? TangentSign0 : 1.0f;
            TempVertices[1].TangentSign = TangentSign0 == TangentSign2 ? TangentSign0 : 1.0f;
            TempVertices[2].TangentSign = TangentSign1 == TangentSign2 ? TangentSign1 : 1.0f;

            // Add the new Vertices
            Vertices.Emplace(TempVertices[0]);
            Vertices.Emplace(TempVertices[1]);
            Vertices.Emplace(TempVertices[2]);

            // Add index of the new triangles
            VertexCount = uint32(Vertices.Size());
            Indices.Emplace(VertexCount - 3);
            Indices.Emplace(VertexCount - 1);
            Indices.Emplace(VertexCount - 2);

            Indices.Emplace(VertexCount - 3);
            Indices.Emplace(Indices[j + 1]);
            Indices.Emplace(VertexCount - 1);

            Indices.Emplace(VertexCount - 2);
            Indices.Emplace(VertexCount - 1);
            Indices.Emplace(Indices[j + 2]);

            // Reassign the old indexes
            Indices[j + 1] = VertexCount - 3;
            Indices[j + 2] = VertexCount - 2;
        }

        Optimize(OldVertexCount);
    }

    Vertices.Shrink();
    Indices.Shrink();
}
