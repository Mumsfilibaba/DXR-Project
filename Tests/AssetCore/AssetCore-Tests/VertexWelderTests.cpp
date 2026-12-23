#include "VertexWelderTests.h"

#include <AssetCore/MeshData.h>
#include <AssetCore/VertexWelder.h>

#include "TestCommon/TestMacros.h"

static FSourceVertex MakeVertex(float X, float Y, float Z)
{
    return FSourceVertex(FVector3(X, Y, Z), FVector3(0.0f, 0.0f, 1.0f), FVector3(1.0f, 0.0f, 0.0f), FVector2(X, Y));
}

bool VertexWelder_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Exact"));
    {
        // A float apart, well within the vectors' own tolerance, they stay apart; -0 and +0 weld, and hash alike
        TArray<FSourceVertex> Vertices;
        FVertexWelder         Welder;
        const uint32 First = Welder.Weld(Vertices, MakeVertex(1.0f, 2.0f, 3.0f));
        const uint32 Near  = Welder.Weld(Vertices, MakeVertex(1.00000012f, 2.0f, 3.0f));
        TEST_EXPECT(First == 0 && Near == 1 && Vertices.Size() == 2);

        FSourceVertex Positive = MakeVertex(0.0f, 0.0f, 0.0f);
        FSourceVertex Negative = Positive;
        Negative.Normal = FVector3(-0.0f, -0.0f, 1.0f);
        Negative.Position.X = -0.0f;
        const uint32 PositiveIndex = Welder.Weld(Vertices, Positive);
        const uint32 NegativeIndex = Welder.Weld(Vertices, Negative);
        TEST_EXPECT(PositiveIndex == 2 && NegativeIndex == 2 && Vertices.Size() == 3);
        TEST_EXPECT(THash<FSourceVertex>::GetHash(Positive) == THash<FSourceVertex>::GetHash(Negative) && Positive == Negative);
        TEST_EXPECT(FoldNegativeZero(FVector3(-0.0f, 0.0f, -1.0f)).X == 0.0f && GetWeldBits(FoldNegativeZero(FVector3(-0.0f, 0.0f, -1.0f)).X) == 0u);

        // A colour a step apart keeps a vertex apart
        FSourceVertex Tinted = MakeVertex(1.0f, 2.0f, 3.0f);
        Tinted.Color = FColor(255, 255, 254, 255);
        TEST_EXPECT(Welder.Weld(Vertices, Tinted) == 3 && Welder.Weld(Vertices, MakeVertex(1.0f, 2.0f, 3.0f)) == 0 && Vertices.Size() == 4);
    }

    TEST_SECTION(TEXT("Growing"));
    {
        // Far past the first table's size, each vertex and its neighbour a float away are both kept, and welding them again finds the same
        // indices whatever the table grew to
        static constexpr int32 NumPairs = 20000;
        TArray<FSourceVertex> Vertices;
        FVertexWelder         Welder;
        bool bApart = true;
        for (int32 Pair = 0; Pair < NumPairs; ++Pair)
        {
            const float X = static_cast<float>(Pair) * 0.001f;
            bApart = bApart && Welder.Weld(Vertices, MakeVertex(X, 1.0f, 2.0f)) == static_cast<uint32>(Pair * 2);
            bApart = bApart && Welder.Weld(Vertices, MakeVertex(X, 1.0f, 2.00000024f)) == static_cast<uint32>(Pair * 2 + 1);
        }

        TEST_EXPECT(bApart && Vertices.Size() == NumPairs * 2);

        bool bFound = true;
        for (int32 Pair = NumPairs - 1; Pair >= 0; --Pair)
        {
            const float X = static_cast<float>(Pair) * 0.001f;
            bFound = bFound && Welder.Weld(Vertices, MakeVertex(X, 1.0f, 2.00000024f)) == static_cast<uint32>(Pair * 2 + 1);
        }

        TEST_EXPECT(bFound && Vertices.Size() == NumPairs * 2);

        Welder.Reset();
        TEST_EXPECT(Welder.Weld(Vertices, MakeVertex(0.0f, 1.0f, 2.0f)) == static_cast<uint32>(NumPairs * 2));
    }

    TEST_SECTION(TEXT("Welded into chunks: past several chunks' worth, each vertex found where it went, the welder finding them there, and packed into one array in order (3.27a)"));
    {
        // Two and a half chunks of vertices, each its own; then some from every chunk, from the last, welded again find their index
        const int32   NumVertices = static_cast<int32>(FVertexChunks::ChunkSize * 5 / 2);
        FVertexChunks Chunks;
        FVertexWelder Welder;
        bool          bAdded = true;
        for (int32 Index = 0; Index < NumVertices; ++Index)
        {
            bAdded = bAdded && Welder.Weld(Chunks, MakeVertex(static_cast<float>(Index), 1.0f, 2.0f)) == static_cast<uint32>(Index);
        }

        TEST_EXPECT(bAdded && Chunks.Size() == NumVertices);
        bool bFound = true;
        for (int32 Index = NumVertices - 1; Index >= 0; Index -= 997)
        {
            bFound = bFound && Chunks[static_cast<uint32>(Index)] == MakeVertex(static_cast<float>(Index), 1.0f, 2.0f);
            bFound = bFound && Welder.Weld(Chunks, MakeVertex(static_cast<float>(Index), 1.0f, 2.0f)) == static_cast<uint32>(Index);
        }

        TEST_EXPECT(bFound && Chunks.Size() == NumVertices);

        // Packed after what the array held, in their order, the list left empty
        TArray<FSourceVertex> Packed = { MakeVertex(-1.0f, 0.0f, 0.0f) };
        Chunks.MoveTo(Packed);
        bool bInOrder = Packed.Size() == NumVertices + 1 && Packed[0] == MakeVertex(-1.0f, 0.0f, 0.0f) && Chunks.Size() == 0;
        for (int32 Index = 0; bInOrder && Index < NumVertices; Index += 1009)
        {
            bInOrder = Packed[Index + 1] == MakeVertex(static_cast<float>(Index), 1.0f, 2.0f);
        }

        TEST_EXPECT(bInOrder && Packed.Last() == MakeVertex(static_cast<float>(NumVertices - 1), 1.0f, 2.0f));
    }

    TEST_SECTION(TEXT("Optimize"));
    {
        // Vertices before the start are kept even when they repeat; from it on, each merges into the first equal vertex
        FMeshData Mesh;
        Mesh.Vertices = { MakeVertex(1.0f, 0.0f, 0.0f), MakeVertex(1.0f, 0.0f, 0.0f), MakeVertex(2.0f, 0.0f, 0.0f), MakeVertex(1.0f, 0.0f, 0.0f), MakeVertex(2.0f, 0.0f, 0.0f), MakeVertex(3.0f, 0.0f, 0.0f) };
        Mesh.Indices  = { 0, 1, 2, 3, 4, 5 };
        Mesh.Optimize(2);
        TEST_EXPECT(Mesh.Vertices.Size() == 4 && Mesh.Vertices[3] == MakeVertex(3.0f, 0.0f, 0.0f));
        TEST_EXPECT(Mesh.Indices.Size() == 6 && Mesh.Indices[0] == 0 && Mesh.Indices[1] == 1 && Mesh.Indices[2] == 2 && Mesh.Indices[3] == 0 && Mesh.Indices[4] == 2 && Mesh.Indices[5] == 3);
    }

    TEST_END();
}
