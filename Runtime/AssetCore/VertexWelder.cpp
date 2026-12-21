#include "AssetCore/VertexWelder.h"

FVertexWelder::FVertexWelder()
    : Slots()
    , NumRecorded(0)
{
}

FVertexWelder::~FVertexWelder() = default;

void FVertexWelder::Reset()
{
    Slots.Clear(true);
    NumRecorded = 0;
}

FVertexChunks::FVertexChunks()
    : Chunks()
    , NumVertices(0)
{
}

FVertexChunks::~FVertexChunks() = default;

void FVertexChunks::MoveTo(TArray<FSourceVertex>& OutVertices)
{
    OutVertices.Reserve(OutVertices.Size() + NumVertices);
    for (TArray<FSourceVertex>& Chunk : Chunks)
    {
        OutVertices.Append(Chunk);
        Chunk.Clear(true);
    }

    Chunks.Clear(true);
    NumVertices = 0;
}
