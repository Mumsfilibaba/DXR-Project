#include "Core/Containers/HashTable.h"
#include "Core/Math/Math.h"
#include "AssetCore/VertexWelder.h"

static constexpr uint32 EmptySlot   = 0xFFFFFFFFu;
static constexpr int32  MinNumSlots = 64;

static uint32 GetSlotHash(const FSourceVertex& Vertex)
{
    return MixHash(THash<FSourceVertex>::GetHash(Vertex));
}

FVertexWelder::FVertexWelder()
    : Slots()
    , NumRecorded(0)
{
}

FVertexWelder::~FVertexWelder() = default;

uint32 FVertexWelder::FindOrAdd(const TArray<FSourceVertex>& Vertices, const FSourceVertex& Vertex, uint32 NewIndex)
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

void FVertexWelder::Reset()
{
    Slots.Clear(true);
    NumRecorded = 0;
}

void FVertexWelder::Grow(const TArray<FSourceVertex>& Vertices)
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
