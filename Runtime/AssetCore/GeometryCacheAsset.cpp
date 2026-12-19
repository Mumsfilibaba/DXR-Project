#include "Core/Containers/StringConversion.h"
#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/CRC.h"
#include "Core/Misc/FrameProfiler.h"
#include "AssetCore/GeometryCacheAsset.h"

#include <cmath>
#include <limits>

// The DXGC payload, a geometry cache asset's DATA chunk, laid out to be read a frame at a time: a header; the material slot names, each a
// 32-bit length and its UTF-8 bytes; for a cache that keeps one topology, its indices and submeshes once; then each frame's block, which
// holds its own indices and submeshes when the topology changes, then its positions (three floats, or three 16-bit fractions of the frame's
// bounds), normals (four 16-bit signed fractions, the last 0), UVs (two floats) and velocities (three floats), as the flags say; and last
// the frame table. Every section and frame starts on 16 bytes. A CRC over the header, slots and frame table, one over the topology and one
// per frame let each part be checked as it's read without reading the rest

struct FGeometryCachePayloadHeader
{
    uint32 Magic;
    uint32 Version;
    uint32 Flags;
    uint32 NumFrames;
    uint32 NumSlots;
    uint32 TableCRC;
    uint64 SlotsOffset;
    uint64 SlotsSize;
    uint64 TopologyOffset;
    uint64 TopologySize;
    uint64 FrameTableOffset;
    uint32 NumTopologyIndices;
    uint32 NumTopologySubMeshes;
    uint32 TopologyCRC;
    uint32 Reserved[5];
};

static_assert(sizeof(FGeometryCachePayloadHeader) == 96, "The DXGC header is 96 bytes");

struct FGeometryCacheFrameEntry
{
    double Time;
    float  BoundsMin[3];
    float  BoundsMax[3];
    uint32 NumVertices;
    uint32 NumIndices;
    uint32 NumSubMeshes;
    uint32 CRC;
    uint64 Offset;
    uint64 Size;
};

static_assert(sizeof(FGeometryCacheFrameEntry) == 64, "A DXGC frame entry is 64 bytes");

struct FGeometryCachePayloadSubMesh
{
    uint32 FirstIndex;
    uint32 NumIndices;
    uint32 Slot;
};

static_assert(sizeof(FGeometryCachePayloadSubMesh) == 12, "A DXGC submesh is 12 bytes");

// A frame's topology: for each vertex the point, normal and UV it takes, and the triangles by slot; with the source's arrays it came from,
// which later frames of a cache that keeps one topology must match
struct FGeometryCacheWriter::FTopology
{
    TArray<int32>                 VertexPoints;
    TArray<int32>                 VertexNormals;
    TArray<int32>                 VertexUVs;
    TArray<uint32>                Indices;
    TArray<FGeometryCacheSubMesh> SubMeshes;
    TArray<int32>                 FaceCounts;
    TArray<int32>                 FaceIndices;
    TArray<int32>                 FaceSlots;
    TArray<int32>                 NormalIndices;
    TArray<int32>                 UVIndices;

    /** @brief The highest point, normal and UV the corners name, which a later frame of the same topology needs values for */
    int32                         MaxPoint  = -1;
    int32                         MaxNormal = -1;
    int32                         MaxUV     = -1;
};

// The entries of a frame table, which may not be aligned for them
static FGeometryCacheFrameEntry GetEntry(const TArray<uint8>& FrameTable, int32 Index)
{
    FGeometryCacheFrameEntry Entry;
    Memory::Memcpy(&Entry, FrameTable.Data() + Index * sizeof(Entry), sizeof(Entry));
    return Entry;
}

static constexpr uint32 PayloadMagic   = MakeAssetChunkId("DXGC");
static constexpr uint32 PayloadVersion = 1;
static constexpr uint32 AllFlags       = GeometryCacheAssets::ConstantTopologyFlag | GeometryCacheAssets::QuantizedPositionsFlag | GeometryCacheAssets::NormalsFlag |
                                         GeometryCacheAssets::UVsFlag | GeometryCacheAssets::VelocitiesFlag;
static constexpr uint64 SectionAlignment = 16;
static constexpr float  QuantizedMax     = 65535.0f;
static constexpr float  SnormMax         = 32767.0f;

static uint64 Align16(uint64 Value)
{
    return (Value + SectionAlignment - 1) & ~(SectionAlignment - 1);
}

// The bytes of a frame's block for its counts and the cache's flags
static uint64 GetFrameSize(uint32 Flags, uint32 NumVertices, uint32 NumIndices, uint32 NumSubMeshes)
{
    uint64 Size = 0;
    if (!(Flags & GeometryCacheAssets::ConstantTopologyFlag))
    {
        Size += Align16(static_cast<uint64>(NumIndices) * sizeof(uint32));
        Size += Align16(static_cast<uint64>(NumSubMeshes) * sizeof(FGeometryCachePayloadSubMesh));
    }

    Size += Align16(static_cast<uint64>(NumVertices) * ((Flags & GeometryCacheAssets::QuantizedPositionsFlag) ? 6 : 12));
    Size += (Flags & GeometryCacheAssets::NormalsFlag) ? Align16(static_cast<uint64>(NumVertices) * 8) : 0;
    Size += (Flags & GeometryCacheAssets::UVsFlag) ? Align16(static_cast<uint64>(NumVertices) * 8) : 0;
    Size += (Flags & GeometryCacheAssets::VelocitiesFlag) ? Align16(static_cast<uint64>(NumVertices) * 12) : 0;
    return Size;
}

static uint32 GetFlags(const FGeometryCacheDesc& Desc)
{
    return (Desc.bConstantTopology ? GeometryCacheAssets::ConstantTopologyFlag : 0) | (Desc.bQuantizePositions ? GeometryCacheAssets::QuantizedPositionsFlag : 0) |
           (Desc.bNormals ? GeometryCacheAssets::NormalsFlag : 0) | (Desc.bUVs ? GeometryCacheAssets::UVsFlag : 0) | (Desc.bVelocities ? GeometryCacheAssets::VelocitiesFlag : 0);
}

FGeometryCacheWriter::FGeometryCacheWriter() = default;

FGeometryCacheWriter::~FGeometryCacheWriter() = default;

bool FGeometryCacheWriter::WriteBytes(const void* Data, uint64 Size)
{
    // Written in pieces a platform write takes at once
    const uint8* Bytes = static_cast<const uint8*>(Data);
    for (uint64 Done = 0; Done < Size;)
    {
        const uint32 Count   = static_cast<uint32>(Math::Min<uint64>(Size - Done, 1u << 30));
        const int32  Written = File->Write(Bytes + Done, Count);
        if (Written <= 0)
        {
            return false;
        }

        Done += static_cast<uint64>(Written);
    }

    Position += Size;
    return true;
}

bool FGeometryCacheWriter::PadTo16()
{
    static constexpr uint8 Padding[SectionAlignment] = {};
    return WriteBytes(Padding, Align16(Position) - Position);
}

bool FGeometryCacheWriter::Begin(const FString& Filename, const FGeometryCacheDesc& InDesc, FString& OutError)
{
    if (File.IsValid())
    {
        File.Close();
    }

    Desc = InDesc;
    FrameTable.Clear();
    SlotBytes.Clear();
    NumFrames     = 0;
    FirstTopology = TUniquePtr<FTopology>();
    Position      = 0;
    File     = FPlatformFile::OpenForWrite(Filename);
    if (!File.IsValid())
    {
        OutError = FString::Printf(TEXT("Could not open '%s' for writing"), *Filename);
        return false;
    }

    // The header is written last, once everything it points at is known
    const FGeometryCachePayloadHeader Empty = {};
    if (!WriteBytes(&Empty, sizeof(Empty)))
    {
        OutError = FString::Printf(TEXT("Could not write '%s'"), *Filename);
        return false;
    }

    SlotsOffset = Position;
    for (const FString& Name : Desc.SlotNames)
    {
        const TStringConversion<ANSICHAR, CHAR_T> Utf8   = StringCast<ANSICHAR>(Name);
        const uint32                              Length = static_cast<uint32>(Utf8.Length());
        const int32                               Start  = SlotBytes.Size();
        SlotBytes.Resize(Start + static_cast<int32>(sizeof(Length) + Length));
        Memory::Memcpy(SlotBytes.Data() + Start, &Length, sizeof(Length));
        Memory::Memcpy(SlotBytes.Data() + Start + sizeof(Length), Utf8.Get(), Length);
    }

    if (!WriteBytes(SlotBytes.Data(), static_cast<uint64>(SlotBytes.Size())) || !PadTo16())
    {
        OutError = FString::Printf(TEXT("Could not write '%s'"), *Filename);
        return false;
    }

    return true;
}

bool FGeometryCacheWriter::BuildTopology(const FGeometryCacheSourceFrame& Frame, FTopology& OutTopology, FString& OutError) const
{
    const int32 NumPoints  = Frame.Positions.Size() / 3;
    const int32 NumCorners = Frame.FaceIndices.Size();
    const int32 NumSlots   = Math::Max(Desc.SlotNames.Size(), 1);
    int64       Corners    = 0;
    bool        bNegative  = false;
    for (int32 Count : Frame.FaceCounts)
    {
        bNegative = bNegative || Count < 0;
        Corners  += Count;
    }

    if (Frame.Positions.Size() % 3 != 0 || bNegative || Corners != NumCorners)
    {
        OutError = FString::Printf(TEXT("a frame's %d face counts don't add up to its %d corners"), Frame.FaceCounts.Size(), NumCorners);
        return false;
    }

    const auto CheckIndices = [&](const TArray<int32>& Indices, int32 NumValues, int32 Expected, const CHAR_T* What)
    {
        if (Indices.Size() != Expected)
        {
            OutError = FString::Printf(TEXT("a frame has %d %s where it needs %d"), Indices.Size(), What, Expected);
            return false;
        }

        for (int32 Index : Indices)
        {
            if (Index < 0 || Index >= NumValues)
            {
                OutError = FString::Printf(TEXT("a frame's %s name value %d of %d"), What, Index, NumValues);
                return false;
            }
        }

        return true;
    };

    if (!CheckIndices(Frame.FaceIndices, NumPoints, NumCorners, TEXT("face corners")) ||
        (Desc.bNormals && !CheckIndices(Frame.NormalIndices, Frame.Normals.Size() / 3, NumCorners, TEXT("normal indices"))) ||
        (Desc.bUVs && !CheckIndices(Frame.UVIndices, Frame.UVs.Size() / 2, NumCorners, TEXT("UV indices"))) ||
        (!Frame.FaceSlots.IsEmpty() && !CheckIndices(Frame.FaceSlots, NumSlots, Frame.FaceCounts.Size(), TEXT("face slots"))))
    {
        return false;
    }

    if (Desc.bVelocities && Frame.Velocities.Size() != Frame.Positions.Size())
    {
        OutError = FString::Printf(TEXT("a frame has %d velocity values for %d points"), Frame.Velocities.Size(), NumPoints);
        return false;
    }

    // Corners become vertices by their point, normal and UV, in the order they're first met, through an open-addressing table
    OutTopology = FTopology();
    TArray<int32> CornerVertices;
    CornerVertices.Resize(NumCorners);
    uint32 Capacity = 16;
    while (Capacity < static_cast<uint32>(NumCorners) * 2)
    {
        Capacity *= 2;
    }

    TArray<int32> Table;
    Table.Resize(static_cast<int32>(Capacity));
    for (int32& Slot : Table)
    {
        Slot = -1;
    }

    for (int32 Corner = 0; Corner < NumCorners; ++Corner)
    {
        const int32 Point  = Frame.FaceIndices[Corner];
        const int32 Normal = Desc.bNormals ? Frame.NormalIndices[Corner] : -1;
        const int32 UV     = Desc.bUVs ? Frame.UVIndices[Corner] : -1;
        uint64      Hash   = static_cast<uint64>(static_cast<uint32>(Point)) * 0x9E3779B97F4A7C15ull ^ static_cast<uint64>(static_cast<uint32>(Normal)) * 0xC2B2AE3D27D4EB4Full ^
                             static_cast<uint64>(static_cast<uint32>(UV)) * 0x165667B19E3779F9ull;
        uint32      Slot   = static_cast<uint32>(Hash ^ (Hash >> 29)) & (Capacity - 1);
        while (Table[static_cast<int32>(Slot)] >= 0)
        {
            const int32 Vertex = Table[static_cast<int32>(Slot)];
            if (OutTopology.VertexPoints[Vertex] == Point && OutTopology.VertexNormals[Vertex] == Normal && OutTopology.VertexUVs[Vertex] == UV)
            {
                break;
            }

            Slot = (Slot + 1) & (Capacity - 1);
        }

        if (Table[static_cast<int32>(Slot)] < 0)
        {
            Table[static_cast<int32>(Slot)] = OutTopology.VertexPoints.Size();
            OutTopology.VertexPoints.Add(Point);
            OutTopology.VertexNormals.Add(Normal);
            OutTopology.VertexUVs.Add(UV);
        }

        CornerVertices[Corner] = Table[static_cast<int32>(Slot)];
    }

    // Faces of three or more corners fanned from their first, by slot; faces of fewer, which aren't surfaces, are left out
    TArray<TArray<uint32>> BySlot;
    BySlot.Resize(NumSlots);
    int32 First = 0;
    for (int32 Face = 0; Face < Frame.FaceCounts.Size(); First += Frame.FaceCounts[Face], ++Face)
    {
        TArray<uint32>& Indices = BySlot[Frame.FaceSlots.IsEmpty() ? 0 : Frame.FaceSlots[Face]];
        for (int32 Corner = 1; Corner + 1 < Frame.FaceCounts[Face]; ++Corner)
        {
            Indices.Append({ static_cast<uint32>(CornerVertices[First]), static_cast<uint32>(CornerVertices[First + Corner]), static_cast<uint32>(CornerVertices[First + Corner + 1]) });
        }
    }

    for (int32 Slot = 0; Slot < BySlot.Size(); ++Slot)
    {
        if (!BySlot[Slot].IsEmpty())
        {
            OutTopology.SubMeshes.Add({ static_cast<uint32>(OutTopology.Indices.Size()), static_cast<uint32>(BySlot[Slot].Size()), static_cast<uint32>(Slot) });
            OutTopology.Indices.Append(BySlot[Slot]);
        }
    }

    for (int32 Corner = 0; Corner < NumCorners; ++Corner)
    {
        OutTopology.MaxPoint  = Math::Max(OutTopology.MaxPoint, Frame.FaceIndices[Corner]);
        OutTopology.MaxNormal = Desc.bNormals ? Math::Max(OutTopology.MaxNormal, Frame.NormalIndices[Corner]) : -1;
        OutTopology.MaxUV     = Desc.bUVs ? Math::Max(OutTopology.MaxUV, Frame.UVIndices[Corner]) : -1;
    }

    OutTopology.FaceCounts    = Frame.FaceCounts;
    OutTopology.FaceIndices   = Frame.FaceIndices;
    OutTopology.FaceSlots     = Frame.FaceSlots;
    OutTopology.NormalIndices = Desc.bNormals ? Frame.NormalIndices : TArray<int32>();
    OutTopology.UVIndices     = Desc.bUVs ? Frame.UVIndices : TArray<int32>();
    return true;
}

// Indices and submeshes as the payload writes them, from Cursor, which moves past them and their padding
static void WriteTopology(const TArray<uint32>& Indices, const TArray<FGeometryCacheSubMesh>& SubMeshes, uint8*& InOutCursor)
{
    const uint64 IndexBytes = static_cast<uint64>(Indices.Size()) * sizeof(uint32);
    if (IndexBytes > 0)
    {
        Memory::Memcpy(InOutCursor, Indices.Data(), IndexBytes);
    }

    InOutCursor += Align16(IndexBytes);
    for (int32 Index = 0; Index < SubMeshes.Size(); ++Index)
    {
        const FGeometryCachePayloadSubMesh Entry = { SubMeshes[Index].FirstIndex, SubMeshes[Index].NumIndices, SubMeshes[Index].Slot };
        Memory::Memcpy(InOutCursor + Index * sizeof(Entry), &Entry, sizeof(Entry));
    }

    InOutCursor += Align16(static_cast<uint64>(SubMeshes.Size()) * sizeof(FGeometryCachePayloadSubMesh));
}

bool FGeometryCacheWriter::AddFrame(const FGeometryCacheSourceFrame& Frame, FString& OutError)
{
    TRACE_SCOPE(TEXT("Cache: build frame"));
    if (!File.IsValid())
    {
        OutError = FString(TEXT("the cache isn't being written"));
        return false;
    }

    if (static_cast<uint32>(NumFrames) >= Desc.NumFrames)
    {
        OutError = FString::Printf(TEXT("the cache is of %u frames"), Desc.NumFrames);
        return false;
    }

    // A cache that keeps one topology builds the first frame's alone; a later frame only has to have the same faces, and values for every
    // point, normal and UV they name
    FTopology  Built;
    const bool bReuse = Desc.bConstantTopology && FirstTopology;
    if (bReuse)
    {
        const FTopology& Kept = *FirstTopology;
        if (Frame.FaceCounts != Kept.FaceCounts || Frame.FaceIndices != Kept.FaceIndices || Frame.FaceSlots != Kept.FaceSlots ||
            (Desc.bNormals && Frame.NormalIndices != Kept.NormalIndices) || (Desc.bUVs && Frame.UVIndices != Kept.UVIndices))
        {
            OutError = FString::Printf(TEXT("frame %d's topology differs from the first frame's, which the cache keeps for every frame"), NumFrames);
            return false;
        }

        if (Frame.Positions.Size() % 3 != 0 || Frame.Positions.Size() / 3 <= Kept.MaxPoint || (Desc.bNormals && Frame.Normals.Size() / 3 <= Kept.MaxNormal) ||
            (Desc.bUVs && Frame.UVs.Size() / 2 <= Kept.MaxUV) || (Desc.bVelocities && Frame.Velocities.Size() != Frame.Positions.Size()))
        {
            OutError = FString::Printf(TEXT("frame %d has fewer points, normals, UVs or velocities than its corners name"), NumFrames);
            return false;
        }
    }
    else if (!BuildTopology(Frame, Built, OutError))
    {
        OutError = FString::Printf(TEXT("frame %d: %s"), NumFrames, *OutError);
        return false;
    }

    const uint32 Flags = GetFlags(Desc);
    if (Desc.bConstantTopology && !FirstTopology)
    {
        // The first frame's topology, written once ahead of the frames
        TArray<uint8> Bytes;
        Bytes.Resize(static_cast<int32>(GetFrameSize(Flags & ~GeometryCacheAssets::ConstantTopologyFlag, 0, static_cast<uint32>(Built.Indices.Size()), static_cast<uint32>(Built.SubMeshes.Size()))));
        Memory::Memzero(Bytes.Data(), static_cast<uint64>(Bytes.Size()));
        uint8* Cursor = Bytes.Data();
        WriteTopology(Built.Indices, Built.SubMeshes, Cursor);
        TopologyOffset = Position;
        TopologySize   = static_cast<uint64>(Bytes.Size());
        TopologyCRC    = CRC32::Generate(Bytes.Data(), TopologySize);
        if (!WriteBytes(Bytes.Data(), TopologySize))
        {
            OutError = FString(TEXT("Could not write the topology"));
            return false;
        }

        FirstTopology = MakeUniquePtr<FTopology>(Built);
    }

    // The frame's bytes, sized once from what it holds and written in place, its padding zero
    const FTopology&         Topology    = Desc.bConstantTopology ? *FirstTopology : Built;
    const int32              NumVertices = Topology.VertexPoints.Size();
    FGeometryCacheFrameEntry Entry       = {};
    Entry.Time         = Frame.Time;
    Entry.NumVertices  = static_cast<uint32>(NumVertices);
    Entry.NumIndices   = static_cast<uint32>(Topology.Indices.Size());
    Entry.NumSubMeshes = static_cast<uint32>(Topology.SubMeshes.Size());
    const uint64 FrameSize = GetFrameSize(Flags, Entry.NumVertices, Entry.NumIndices, Entry.NumSubMeshes);
    if (FrameSize > static_cast<uint64>(std::numeric_limits<int32>::max()))
    {
        OutError = FString::Printf(TEXT("frame %d's %llu bytes are more than a frame holds"), NumFrames, FrameSize);
        return false;
    }

    TArray<uint8> Bytes;
    Bytes.Resize(static_cast<int32>(FrameSize));
    Memory::Memzero(Bytes.Data(), FrameSize);
    uint8* Cursor = Bytes.Data();
    if (!Desc.bConstantTopology)
    {
        WriteTopology(Topology.Indices, Topology.SubMeshes, Cursor);
    }

    // The vertices' data, the frame's bounds taken from their positions
    for (int32 Vertex = 0; Vertex < NumVertices; ++Vertex)
    {
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            const float Value = Frame.Positions[Topology.VertexPoints[Vertex] * 3 + Axis];
            Entry.BoundsMin[Axis] = Vertex == 0 ? Value : Math::Min(Entry.BoundsMin[Axis], Value);
            Entry.BoundsMax[Axis] = Vertex == 0 ? Value : Math::Max(Entry.BoundsMax[Axis], Value);
        }
    }

    const auto AppendValue = [&Cursor](const void* Data, int32 Size)
    {
        Memory::Memcpy(Cursor, Data, static_cast<uint64>(Size));
        Cursor += Size;
    };

    const auto Pad = [&Bytes, &Cursor]()
    {
        Cursor = Bytes.Data() + Align16(static_cast<uint64>(Cursor - Bytes.Data()));
    };

    for (int32 Vertex = 0; Vertex < NumVertices; ++Vertex)
    {
        const float* Point = Frame.Positions.Data() + Topology.VertexPoints[Vertex] * 3;
        if (Desc.bQuantizePositions)
        {
            uint16 Quantized[3];
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                const float Extent = Entry.BoundsMax[Axis] - Entry.BoundsMin[Axis];
                Quantized[Axis]    = Extent > 0.0f ? static_cast<uint16>(std::lround(Math::Clamp((Point[Axis] - Entry.BoundsMin[Axis]) / Extent, 0.0f, 1.0f) * QuantizedMax)) : 0;
            }

            AppendValue(Quantized, sizeof(Quantized));
        }
        else
        {
            AppendValue(Point, 12);
        }
    }

    Pad();
    for (int32 Vertex = 0; Desc.bNormals && Vertex < NumVertices; ++Vertex)
    {
        const float* Normal = Frame.Normals.Data() + Topology.VertexNormals[Vertex] * 3;
        const float  Length = std::sqrt(Normal[0] * Normal[0] + Normal[1] * Normal[1] + Normal[2] * Normal[2]);
        int16        Encoded[4] = { 0, 0, 0, 0 };
        for (int32 Axis = 0; Axis < 3 && Length > 0.0f; ++Axis)
        {
            Encoded[Axis] = static_cast<int16>(std::lround(Math::Clamp(Normal[Axis] / Length, -1.0f, 1.0f) * SnormMax));
        }

        AppendValue(Encoded, sizeof(Encoded));
    }

    Pad();
    for (int32 Vertex = 0; Desc.bUVs && Vertex < NumVertices; ++Vertex)
    {
        AppendValue(Frame.UVs.Data() + Topology.VertexUVs[Vertex] * 2, 8);
    }

    Pad();
    for (int32 Vertex = 0; Desc.bVelocities && Vertex < NumVertices; ++Vertex)
    {
        AppendValue(Frame.Velocities.Data() + Topology.VertexPoints[Vertex] * 3, 12);
    }

    Pad();
    Entry.Offset = Position;
    Entry.Size   = static_cast<uint64>(Cursor - Bytes.Data());
    Entry.CRC    = CRC32::Generate(Bytes.Data(), Entry.Size);
    if (Entry.Size != FrameSize || !WriteBytes(Bytes.Data(), Entry.Size))
    {
        OutError = FString::Printf(TEXT("Could not write frame %d"), NumFrames);
        return false;
    }

    const int32 Start = FrameTable.Size();
    FrameTable.Resize(Start + static_cast<int32>(sizeof(Entry)));
    Memory::Memcpy(FrameTable.Data() + Start, &Entry, sizeof(Entry));
    ++NumFrames;
    return true;
}

bool FGeometryCacheWriter::End(FString& OutError)
{
    if (!File.IsValid() || static_cast<uint32>(NumFrames) != Desc.NumFrames)
    {
        OutError = FString::Printf(TEXT("the cache has %d of its %u frames"), NumFrames, Desc.NumFrames);
        return false;
    }

    FGeometryCachePayloadHeader Header = {};
    Header.Magic                = PayloadMagic;
    Header.Version              = PayloadVersion;
    Header.Flags                = GetFlags(Desc);
    Header.NumFrames            = Desc.NumFrames;
    Header.NumSlots             = static_cast<uint32>(Desc.SlotNames.Size());
    Header.SlotsOffset          = SlotsOffset;
    Header.SlotsSize            = static_cast<uint64>(SlotBytes.Size());
    Header.TopologyOffset       = TopologyOffset;
    Header.TopologySize         = TopologySize;
    Header.TopologyCRC          = TopologyCRC;
    Header.FrameTableOffset     = Position;
    Header.NumTopologyIndices   = FirstTopology ? static_cast<uint32>(FirstTopology->Indices.Size()) : 0;
    Header.NumTopologySubMeshes = FirstTopology ? static_cast<uint32>(FirstTopology->SubMeshes.Size()) : 0;

    // The table's CRC covers the header with it zeroed, the slots and the frame table
    const uint64 TableSize = static_cast<uint64>(FrameTable.Size());
    bool bWritten = WriteBytes(FrameTable.Data(), TableSize);
    Header.TableCRC = CRC32::Generate(&Header, sizeof(Header));
    Header.TableCRC = CRC32::Generate(SlotBytes.Data(), static_cast<uint64>(SlotBytes.Size()), Header.TableCRC);
    Header.TableCRC = CRC32::Generate(FrameTable.Data(), TableSize, Header.TableCRC);
    bWritten = bWritten && File->SeekFromStart(0) && File->Write(reinterpret_cast<const uint8*>(&Header), sizeof(Header)) == static_cast<int32>(sizeof(Header));
    File.Close();
    if (!bWritten)
    {
        OutError = FString(TEXT("Could not write the cache's header and frame table"));
        return false;
    }

    return true;
}

FJsonValue FGeometryCacheWriter::GetDetails() const
{
    FJsonValue Details   = FJsonValue::MakeObject();
    FJsonValue Vertices  = FJsonValue::MakeArray();
    FJsonValue Triangles = FJsonValue::MakeArray();
    FJsonValue Bounds    = FJsonValue::MakeArray();
    FJsonValue Slots     = FJsonValue::MakeArray();
    float      Min[3]    = { 0.0f, 0.0f, 0.0f };
    float      Max[3]    = { 0.0f, 0.0f, 0.0f };
    for (int32 Index = 0; Index < NumFrames; ++Index)
    {
        const FGeometryCacheFrameEntry Entry = GetEntry(FrameTable, Index);
        Vertices.Add(FJsonValue(Entry.NumVertices));
        Triangles.Add(FJsonValue(Entry.NumIndices / 3));
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Min[Axis] = Index == 0 ? Entry.BoundsMin[Axis] : Math::Min(Min[Axis], Entry.BoundsMin[Axis]);
            Max[Axis] = Index == 0 ? Entry.BoundsMax[Axis] : Math::Max(Max[Axis], Entry.BoundsMax[Axis]);
        }
    }

    for (int32 Axis = 0; Axis < 6; ++Axis)
    {
        Bounds.Add(FJsonValue(Axis < 3 ? Min[Axis] : Max[Axis - 3]));
    }

    for (const FString& Name : Desc.SlotNames)
    {
        Slots.Add(FJsonValue(Name));
    }

    Details.AddMember(TEXT("Frames"), FJsonValue(static_cast<uint32>(NumFrames)));
    Details.AddMember(TEXT("StartTime"), FJsonValue(NumFrames == 0 ? 0.0 : GetEntry(FrameTable, 0).Time));
    Details.AddMember(TEXT("EndTime"), FJsonValue(NumFrames == 0 ? 0.0 : GetEntry(FrameTable, NumFrames - 1).Time));
    Details.AddMember(TEXT("ConstantTopology"), FJsonValue(Desc.bConstantTopology));
    Details.AddMember(TEXT("QuantizedPositions"), FJsonValue(Desc.bQuantizePositions));
    Details.AddMember(TEXT("Slots"), ::Move(Slots));
    Details.AddMember(TEXT("Bounds"), ::Move(Bounds));
    Details.AddMember(TEXT("Vertices"), ::Move(Vertices));
    Details.AddMember(TEXT("Triangles"), ::Move(Triangles));
    return Details;
}

FGeometryCacheReader::FGeometryCacheReader() = default;

FGeometryCacheReader::~FGeometryCacheReader() = default;

bool FGeometryCacheReader::ReadPayload(uint64 Offset, void* Destination, uint64 Size, FString& OutError)
{
    if (Offset > PayloadSize || Size > PayloadSize - Offset)
    {
        OutError = FString::Printf(TEXT("the geometry cache reads %llu bytes at %llu, past its %llu"), Size, Offset, PayloadSize);
        return false;
    }

    return Size == 0 || Reader.ReadChunkRange(AssetChunk::Data, Offset, Destination, Size, OutError);
}

// A payload section of Size bytes at Offset, which must lie inside the payload and start on 16 bytes
static bool IsSection(uint64 Offset, uint64 Size, uint64 PayloadSize)
{
    return Offset % SectionAlignment == 0 && Offset <= PayloadSize && Size <= PayloadSize - Offset;
}

static bool CheckSubMeshes(const TArray<FGeometryCacheSubMesh>& SubMeshes, uint32 NumIndices, uint32 NumSlots)
{
    for (const FGeometryCacheSubMesh& SubMesh : SubMeshes)
    {
        if (SubMesh.FirstIndex > NumIndices || SubMesh.NumIndices > NumIndices - SubMesh.FirstIndex || SubMesh.NumIndices % 3 != 0 || SubMesh.Slot >= Math::Max(NumSlots, 1u))
        {
            return false;
        }
    }

    return true;
}

static void DecodeTopology(const uint8* Bytes, uint32 NumIndices, uint32 NumSubMeshes, TArray<uint32>& OutIndices, TArray<FGeometryCacheSubMesh>& OutSubMeshes)
{
    OutIndices.Resize(static_cast<int32>(NumIndices));
    if (NumIndices > 0)
    {
        Memory::Memcpy(OutIndices.Data(), Bytes, static_cast<uint64>(NumIndices) * sizeof(uint32));
    }

    const uint8* SubMeshes = Bytes + Align16(static_cast<uint64>(NumIndices) * sizeof(uint32));
    OutSubMeshes.Clear();
    for (uint32 Index = 0; Index < NumSubMeshes; ++Index)
    {
        FGeometryCachePayloadSubMesh Entry;
        Memory::Memcpy(&Entry, SubMeshes + Index * sizeof(Entry), sizeof(Entry));
        OutSubMeshes.Add({ Entry.FirstIndex, Entry.NumIndices, Entry.Slot });
    }
}

bool FGeometryCacheReader::OpenAsset(const FString& Filename, FString& OutError)
{
    NumFrames = 0;
    SlotNames.Clear();
    FrameTable.Clear();
    TopologyIndices.Clear();
    TopologySubMeshes.Clear();
    if (!Reader.Open(Filename, OutError))
    {
        return false;
    }

    const FAssetChunkEntry* Data = Reader.FindChunk(AssetChunk::Data);
    if (Reader.GetType() != EAssetType::GeometryCache || !Data)
    {
        OutError = FString::Printf(TEXT("'%s' isn't a geometry cache asset with a payload"), *Filename);
        return false;
    }

    PayloadSize = Data->Size;
    FGeometryCachePayloadHeader Header = {};
    if (PayloadSize < sizeof(Header))
    {
        OutError = FString::Printf(TEXT("the geometry cache's payload of %llu bytes is too short for its header"), PayloadSize);
        return false;
    }

    if (!ReadPayload(0, &Header, sizeof(Header), OutError))
    {
        return false;
    }

    if (Header.Magic != PayloadMagic || Header.Version != PayloadVersion || (Header.Flags & ~AllFlags) != 0)
    {
        OutError = FString::Printf(TEXT("the payload isn't a version %u DXGC geometry cache"), PayloadVersion);
        return false;
    }

    // The header, slots and frame table, checked against the table's CRC before anything in them is trusted
    const uint64 TableSize = static_cast<uint64>(Header.NumFrames) * sizeof(FGeometryCacheFrameEntry);
    if (Header.NumFrames > static_cast<uint32>(std::numeric_limits<int32>::max()) / sizeof(FGeometryCacheFrameEntry) || !IsSection(Header.SlotsOffset, Header.SlotsSize, PayloadSize) ||
        Header.SlotsSize > static_cast<uint64>(std::numeric_limits<int32>::max()) || !IsSection(Header.FrameTableOffset, TableSize, PayloadSize))
    {
        OutError = FString::Printf(TEXT("the geometry cache's slots or frame table of %u frames lie past its %llu bytes"), Header.NumFrames, PayloadSize);
        return false;
    }

    TArray<uint8> Slots;
    Slots.Resize(static_cast<int32>(Header.SlotsSize));
    FrameTable.Resize(static_cast<int32>(TableSize));
    if (!ReadPayload(Header.SlotsOffset, Slots.Data(), Header.SlotsSize, OutError) || !ReadPayload(Header.FrameTableOffset, FrameTable.Data(), TableSize, OutError))
    {
        return false;
    }

    FGeometryCachePayloadHeader Zeroed = Header;
    Zeroed.TableCRC = 0;
    uint32 CRC = CRC32::Generate(&Zeroed, sizeof(Zeroed));
    CRC = CRC32::Generate(Slots.Data(), Header.SlotsSize, CRC);
    CRC = CRC32::Generate(FrameTable.Data(), TableSize, CRC);
    if (CRC != Header.TableCRC)
    {
        OutError = FString(TEXT("the geometry cache's header, slots or frame table don't match their CRC"));
        return false;
    }

    for (uint64 Offset = 0; Offset < Header.SlotsSize;)
    {
        uint32 Length = 0;
        if (Header.SlotsSize - Offset < sizeof(Length))
        {
            OutError = FString(TEXT("the geometry cache's slot names are cut short"));
            return false;
        }

        Memory::Memcpy(&Length, Slots.Data() + Offset, sizeof(Length));
        Offset += sizeof(Length);
        if (Length > Header.SlotsSize - Offset)
        {
            OutError = FString(TEXT("the geometry cache's slot names are cut short"));
            return false;
        }

        SlotNames.Add(StringCast<CHAR_T>(reinterpret_cast<const ANSICHAR*>(Slots.Data() + Offset), static_cast<int32>(Length)).ToString());
        Offset += Length;
    }

    if (static_cast<uint32>(SlotNames.Size()) != Header.NumSlots)
    {
        OutError = FString::Printf(TEXT("the geometry cache names %d slots of %u"), SlotNames.Size(), Header.NumSlots);
        return false;
    }

    Flags     = Header.Flags;
    NumFrames = static_cast<int32>(Header.NumFrames);

    // Every frame's block must lie in the payload and be the size its counts make; a kept topology's counts must be every frame's
    const bool bConstant = (Flags & GeometryCacheAssets::ConstantTopologyFlag) != 0;
    for (int32 Index = 0; Index < NumFrames; ++Index)
    {
        const FGeometryCacheFrameEntry Entry = GetEntry(FrameTable, Index);
        if (!IsSection(Entry.Offset, Entry.Size, PayloadSize) || Entry.Size != GetFrameSize(Flags, Entry.NumVertices, Entry.NumIndices, Entry.NumSubMeshes) || Entry.NumIndices % 3 != 0 ||
            (bConstant && (Entry.NumIndices != Header.NumTopologyIndices || Entry.NumSubMeshes != Header.NumTopologySubMeshes ||
                           Entry.NumVertices != GetEntry(FrameTable, 0).NumVertices)))
        {
            OutError = FString::Printf(TEXT("the geometry cache's frame %d of %u vertices and %u indices doesn't fit its block or the payload"), Index, Entry.NumVertices, Entry.NumIndices);
            return false;
        }
    }

    if (bConstant)
    {
        const uint64 Expected = Align16(static_cast<uint64>(Header.NumTopologyIndices) * sizeof(uint32)) + Align16(static_cast<uint64>(Header.NumTopologySubMeshes) * sizeof(FGeometryCachePayloadSubMesh));
        TArray<uint8> Topology;
        if (Header.TopologySize != Expected || !IsSection(Header.TopologyOffset, Expected, PayloadSize) || Expected > static_cast<uint64>(std::numeric_limits<int32>::max()))
        {
            OutError = FString(TEXT("the geometry cache's topology doesn't fit its counts or the payload"));
            return false;
        }

        Topology.Resize(static_cast<int32>(Expected));
        if (!ReadPayload(Header.TopologyOffset, Topology.Data(), Expected, OutError))
        {
            return false;
        }

        if (CRC32::Generate(Topology.Data(), Expected) != Header.TopologyCRC)
        {
            OutError = FString(TEXT("the geometry cache's topology doesn't match its CRC"));
            return false;
        }

        DecodeTopology(Topology.Data(), Header.NumTopologyIndices, Header.NumTopologySubMeshes, TopologyIndices, TopologySubMeshes);
        const uint32 NumVertices = NumFrames > 0 ? GetEntry(FrameTable, 0).NumVertices : 0;
        for (uint32 Index : TopologyIndices)
        {
            if (Index >= NumVertices)
            {
                OutError = FString::Printf(TEXT("the geometry cache's topology names vertex %u of %u"), Index, NumVertices);
                return false;
            }
        }

        if (!CheckSubMeshes(TopologySubMeshes, Header.NumTopologyIndices, Header.NumSlots))
        {
            OutError = FString(TEXT("the geometry cache's submeshes lie past its indices or slots"));
            return false;
        }
    }

    return true;
}

double FGeometryCacheReader::GetFrameTime(int32 Index) const
{
    return GetEntry(FrameTable, Index).Time;
}

uint32 FGeometryCacheReader::GetNumVertices(int32 Index) const
{
    return GetEntry(FrameTable, Index).NumVertices;
}

uint32 FGeometryCacheReader::GetNumIndices(int32 Index) const
{
    return GetEntry(FrameTable, Index).NumIndices;
}

bool FGeometryCacheReader::ReadFrame(int32 Index, FGeometryCacheFrame& OutFrame, FString& OutError)
{
    OutFrame = FGeometryCacheFrame();
    if (Index < 0 || Index >= NumFrames)
    {
        OutError = FString::Printf(TEXT("the geometry cache has no frame %d of %d"), Index, NumFrames);
        return false;
    }

    const FGeometryCacheFrameEntry Entry = GetEntry(FrameTable, Index);
    if (Entry.Size > static_cast<uint64>(std::numeric_limits<int32>::max()))
    {
        OutError = FString::Printf(TEXT("the geometry cache's frame %d is %llu bytes, more than can be read at once"), Index, Entry.Size);
        return false;
    }

    TArray<uint8> Bytes;
    Bytes.Resize(static_cast<int32>(Entry.Size));
    if (!ReadPayload(Entry.Offset, Bytes.Data(), Entry.Size, OutError))
    {
        return false;
    }

    if (CRC32::Generate(Bytes.Data(), Entry.Size) != Entry.CRC)
    {
        OutError = FString::Printf(TEXT("the geometry cache's frame %d doesn't match its CRC"), Index);
        return false;
    }

    OutFrame.Time = Entry.Time;
    Memory::Memcpy(OutFrame.BoundsMin, Entry.BoundsMin, sizeof(Entry.BoundsMin));
    Memory::Memcpy(OutFrame.BoundsMax, Entry.BoundsMax, sizeof(Entry.BoundsMax));

    const uint8* Cursor = Bytes.Data();
    if (Flags & GeometryCacheAssets::ConstantTopologyFlag)
    {
        OutFrame.Indices   = TopologyIndices;
        OutFrame.SubMeshes = TopologySubMeshes;
    }
    else
    {
        DecodeTopology(Cursor, Entry.NumIndices, Entry.NumSubMeshes, OutFrame.Indices, OutFrame.SubMeshes);
        Cursor += Align16(static_cast<uint64>(Entry.NumIndices) * sizeof(uint32)) + Align16(static_cast<uint64>(Entry.NumSubMeshes) * sizeof(FGeometryCachePayloadSubMesh));
        for (uint32 Vertex : OutFrame.Indices)
        {
            if (Vertex >= Entry.NumVertices)
            {
                OutError = FString::Printf(TEXT("the geometry cache's frame %d names vertex %u of %u"), Index, Vertex, Entry.NumVertices);
                return false;
            }
        }

        if (!CheckSubMeshes(OutFrame.SubMeshes, Entry.NumIndices, static_cast<uint32>(SlotNames.Size())))
        {
            OutError = FString::Printf(TEXT("the geometry cache's frame %d has submeshes past its indices or slots"), Index);
            return false;
        }
    }

    const int32 NumVertices = static_cast<int32>(Entry.NumVertices);
    OutFrame.Positions.Resize(NumVertices * 3);
    for (int32 Vertex = 0; Vertex < NumVertices; ++Vertex)
    {
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            if (Flags & GeometryCacheAssets::QuantizedPositionsFlag)
            {
                uint16 Quantized;
                Memory::Memcpy(&Quantized, Cursor + (Vertex * 3 + Axis) * 2, 2);
                OutFrame.Positions[Vertex * 3 + Axis] = Entry.BoundsMin[Axis] + (static_cast<float>(Quantized) / QuantizedMax) * (Entry.BoundsMax[Axis] - Entry.BoundsMin[Axis]);
            }
            else
            {
                Memory::Memcpy(&OutFrame.Positions[Vertex * 3 + Axis], Cursor + (Vertex * 3 + Axis) * 4, 4);
            }
        }
    }

    Cursor += Align16(static_cast<uint64>(NumVertices) * ((Flags & GeometryCacheAssets::QuantizedPositionsFlag) ? 6 : 12));
    if (Flags & GeometryCacheAssets::NormalsFlag)
    {
        OutFrame.Normals.Resize(NumVertices * 3);
        for (int32 Vertex = 0; Vertex < NumVertices; ++Vertex)
        {
            int16 Encoded[4];
            Memory::Memcpy(Encoded, Cursor + Vertex * 8, 8);
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                OutFrame.Normals[Vertex * 3 + Axis] = Math::Max(static_cast<float>(Encoded[Axis]) / SnormMax, -1.0f);
            }
        }

        Cursor += Align16(static_cast<uint64>(NumVertices) * 8);
    }

    if (Flags & GeometryCacheAssets::UVsFlag)
    {
        OutFrame.UVs.Resize(NumVertices * 2);
        Memory::Memcpy(OutFrame.UVs.Data(), Cursor, static_cast<uint64>(NumVertices) * 8);
        Cursor += Align16(static_cast<uint64>(NumVertices) * 8);
    }

    if (Flags & GeometryCacheAssets::VelocitiesFlag)
    {
        OutFrame.Velocities.Resize(NumVertices * 3);
        Memory::Memcpy(OutFrame.Velocities.Data(), Cursor, static_cast<uint64>(NumVertices) * 12);
    }

    return true;
}

void FGeometryCacheWelder::Split(FValueClasses& InOutClasses, const TArray<float>& Values, int32 NumComponents)
{
    const int32 NumValues = Values.Size() / NumComponents;
    if (InOutClasses.bApart || (InOutClasses.NumValues >= 0 && InOutClasses.NumValues != NumValues))
    {
        InOutClasses.bApart = true;
        InOutClasses.Classes.Resize(Math::Max(InOutClasses.NumValues, 0));
        InOutClasses.Firsts.Resize(InOutClasses.Classes.Size());
        for (int32 Index = 0; Index < InOutClasses.Classes.Size(); ++Index)
        {
            InOutClasses.Classes[Index] = Index;
            InOutClasses.Firsts[Index]  = Index;
        }

        return;
    }

    if (InOutClasses.NumValues < 0)
    {
        InOutClasses.NumValues = NumValues;
        InOutClasses.Classes.Reset(NumValues, 0);
    }

    // A frame can only split classes further: one whose values are all apart already, or that repeats the last frame's, changes nothing
    if (InOutClasses.Firsts.Size() == NumValues || Values == InOutClasses.Last)
    {
        return;
    }

    InOutClasses.Last = Values;

    // Values sorted by their class so far and then their bits, +0 and -0 alike, so each run of equal keys is a class of its own
    const auto GetBits = [&Values](int32 Index)
    {
        uint32 Bits = 0;
        const float Value = Values[Index];
        Memory::Memcpy(&Bits, &Value, sizeof(Bits));
        return Value == 0.0f ? 0u : Bits;
    };

    const auto Compare = [&](int32 Left, int32 Right)
    {
        if (InOutClasses.Classes[Left] != InOutClasses.Classes[Right])
        {
            return InOutClasses.Classes[Left] < InOutClasses.Classes[Right] ? -1 : 1;
        }

        for (int32 Component = 0; Component < NumComponents; ++Component)
        {
            const uint32 LeftBits  = GetBits(Left * NumComponents + Component);
            const uint32 RightBits = GetBits(Right * NumComponents + Component);
            if (LeftBits != RightBits)
            {
                return LeftBits < RightBits ? -1 : 1;
            }
        }

        return 0;
    };

    TArray<int32> Order;
    Order.Resize(NumValues);
    for (int32 Index = 0; Index < NumValues; ++Index)
    {
        Order[Index] = Index;
    }

    Order.SortWithPredicate([&Compare](int32 Left, int32 Right)
    {
        const int32 Result = Compare(Left, Right);
        return Result != 0 ? Result < 0 : Left < Right;
    });

    TArray<int32> Classes;
    Classes.Resize(NumValues);
    int32 NumClasses = 0;
    for (int32 Position = 0; Position < NumValues; ++Position)
    {
        NumClasses += Position == 0 || Compare(Order[Position - 1], Order[Position]) != 0 ? 1 : 0;
        Classes[Order[Position]] = NumClasses - 1;
    }

    InOutClasses.Classes = ::Move(Classes);
    InOutClasses.Firsts.Reset(NumClasses, -1);
    for (int32 Index = 0; Index < NumValues; ++Index)
    {
        int32& First = InOutClasses.Firsts[InOutClasses.Classes[Index]];
        First = First < 0 ? Index : First;
    }
}

void FGeometryCacheWelder::Remap(const FValueClasses& Classes, TArray<int32>& InOutIndices)
{
    for (int32& Index : InOutIndices)
    {
        Index = Index >= 0 && Index < Classes.Classes.Size() ? Classes.Firsts[Classes.Classes[Index]] : Index;
    }
}

void FGeometryCacheWelder::AddFrame(const FGeometryCacheSourceFrame& Frame)
{
    TRACE_SCOPE(TEXT("Cache: weld analyse frame"));
    Split(Normals, Frame.Normals, 3);
    Split(UVs, Frame.UVs, 2);
}

void FGeometryCacheWelder::Apply(FGeometryCacheSourceFrame& InOutFrame) const
{
    TRACE_SCOPE(TEXT("Cache: weld apply frame"));
    Remap(Normals, InOutFrame.NormalIndices);
    Remap(UVs, InOutFrame.UVIndices);
}
