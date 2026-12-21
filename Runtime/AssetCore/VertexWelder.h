#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/HashTable.h"
#include "Core/Math/Math.h"
#include "AssetCore/VertexFormat.h"

// Welds vertices exactly, as FSourceVertex compares them, holding indices into the list the vertices are kept in rather than copies
class ASSETCORE_API FVertexWelder
{
public:
    FVertexWelder();
    ~FVertexWelder();

    // Forgets the vertices recorded and frees the table
    void Reset();

    // The index of the recorded vertex equal to Vertex, or, with none, NewIndex, recorded for it: Vertices[NewIndex] must hold Vertex before the
    // next call. Vertices is any list indexed by uint32, an array or FVertexChunks
    template<typename VertexListType>
    uint32 FindOrAdd(const VertexListType& Vertices, const FSourceVertex& Vertex, uint32 NewIndex)
    {
        // Linear probing, kept under half full
        if ((NumRecorded + 1) * 2 > Slots.Size())
        {
            Grow(Vertices);
        }

        const uint32 Mask = static_cast<uint32>(Slots.Size()) - 1;
        for (uint32 Slot = GetSlotHash(Vertex) & Mask;; Slot = (Slot + 1) & Mask)
        {
            const uint32 Index = Slots[Slot];
            if (Index == EmptySlot)
            {
                Slots[Slot] = NewIndex;
                ++NumRecorded;
                return NewIndex;
            }

            if (Vertices[Index] == Vertex)
            {
                return Index;
            }
        }
    }

    // Vertex's index in Vertices, appended when no recorded vertex equals it
    template<typename VertexListType>
    FORCEINLINE uint32 Weld(VertexListType& Vertices, const FSourceVertex& Vertex)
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
    static constexpr uint32 EmptySlot   = 0xFFFFFFFFu;
    static constexpr int32  MinNumSlots = 64;

    static FORCEINLINE uint32 GetSlotHash(const FSourceVertex& Vertex)
    {
        return MixHash(THash<FSourceVertex>::GetHash(Vertex));
    }

    template<typename VertexListType>
    void Grow(const VertexListType& Vertices)
    {
        const TArray<uint32> Recorded = ::Move(Slots);
        Slots.Reset(Math::Max(MinNumSlots, Recorded.Size() * 2), EmptySlot);

        const uint32 Mask = static_cast<uint32>(Slots.Size()) - 1;
        for (uint32 Index : Recorded)
        {
            if (Index != EmptySlot)
            {
                uint32 Slot = GetSlotHash(Vertices[Index]) & Mask;
                while (Slots[Slot] != EmptySlot)
                {
                    Slot = (Slot + 1) & Mask;
                }

                Slots[Slot] = Index;
            }
        }
    }

    TArray<uint32> Slots;
    int32          NumRecorded;
};

// Vertices appended in chunks of a fixed size, which never move as more are added, so a mesh too large to grow one array for, holding the
// old and the new one at once, can be welded; MoveTo packs them into an array of the size they need, freeing each chunk as it's copied
class ASSETCORE_API FVertexChunks
{
public:
    static constexpr uint32 ChunkShift = 20;
    static constexpr uint32 ChunkSize  = 1u << ChunkShift;

    FVertexChunks();
    ~FVertexChunks();

    // Appends the vertices to OutVertices and leaves the list empty
    void MoveTo(TArray<FSourceVertex>& OutVertices);

    FORCEINLINE void Add(const FSourceVertex& Vertex)
    {
        // A chunk grows as an array does up to its size, so a small mesh holds no more than it would
        if ((NumVertices & (ChunkSize - 1)) == 0)
        {
            Chunks.Emplace();
        }

        Chunks.Last().Add(Vertex);
        ++NumVertices;
    }

    NODISCARD FORCEINLINE const FSourceVertex& operator[](uint32 Index) const
    {
        return Chunks[Index >> ChunkShift][Index & (ChunkSize - 1)];
    }

    NODISCARD FORCEINLINE int32 Size() const
    {
        return NumVertices;
    }

private:
    TArray<TArray<FSourceVertex>> Chunks;
    int32                         NumVertices;
};
