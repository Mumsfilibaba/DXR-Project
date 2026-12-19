#pragma once
#include "Core/Containers/Array.h"
#include "AssetCore/VertexFormat.h"

// Welds vertices exactly, as FSourceVertex compares them, holding indices into the array the vertices are kept in rather than copies
class ASSETCORE_API FVertexWelder
{
public:
    FVertexWelder();
    ~FVertexWelder();

    // The index of the recorded vertex equal to Vertex, or, with none, NewIndex, recorded for it: Vertices[NewIndex] must hold Vertex before the
    // next call
    uint32 FindOrAdd(const TArray<FSourceVertex>& Vertices, const FSourceVertex& Vertex, uint32 NewIndex);

    // Forgets the vertices recorded and frees the table
    void Reset();

    // Vertex's index in Vertices, appended when no recorded vertex equals it
    FORCEINLINE uint32 Weld(TArray<FSourceVertex>& Vertices, const FSourceVertex& Vertex)
    {
        const uint32 NewIndex = static_cast<uint32>(Vertices.Size());
        const uint32 Index    = FindOrAdd(Vertices, Vertex, NewIndex);
        if (Index == NewIndex)
        {
            Vertices.Add(Vertex);
        }

        return Index;
    }

private:
    void Grow(const TArray<FSourceVertex>& Vertices);

    TArray<uint32> Slots;
    int32          NumRecorded;
};
