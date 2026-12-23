#include "MeshAssetTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/InstanceListAsset.h>
#include <AssetCore/MeshAsset.h>
#include <Core/Memory/Memory.h>

#include "TestCommon/TestMacros.h"

static FGuid MakeGuid(const CHAR_T* Text)
{
    FGuid Guid;
    // VERIFY, as CHECK compiles its condition, and with it the parse, away in Release
    VERIFY(FGuid::Parse(FString(Text), Guid));
    return Guid;
}

// A payload with the four bytes at Offset another value
static TArray64<uint8> WithValue(const TArray64<uint8>& Payload, int64 Offset, uint32 Value)
{
    TArray64<uint8> Changed = Payload;
    Memory::Memcpy(Changed.Data() + Offset, &Value, sizeof(Value));
    return Changed;
}

// Where a section of a mesh's payload starts: its header's 32 bytes are followed by an offset and a size for each
static int64 GetSectionOffset(const TArray64<uint8>& Payload, int32 Section)
{
    uint64 Offset = 0;
    Memory::Memcpy(&Offset, Payload.Data() + 32 + Section * 16, sizeof(Offset));
    return static_cast<int64>(Offset);
}

static FMeshData MakeBox()
{
    static const FVector3 Normals[]  = { FVector3(1, 0, 0), FVector3(-1, 0, 0), FVector3(0, 1, 0), FVector3(0, -1, 0), FVector3(0, 0, 1), FVector3(0, 0, -1) };
    static const FVector3 Tangents[] = { FVector3(0, 0, 1), FVector3(0, 0, -1), FVector3(1, 0, 0), FVector3(1, 0, 0), FVector3(-1, 0, 0), FVector3(1, 0, 0) };

    FMeshData Mesh;
    for (int32 Face = 0; Face < 6; ++Face)
    {
        const FVector3 Normal    = Normals[Face];
        const FVector3 Tangent   = Tangents[Face];
        const FVector3 Bitangent = Normal.CrossProduct(Tangent);

        for (int32 Corner = 0; Corner < 4; ++Corner)
        {
            const float U = (Corner == 1 || Corner == 2) ? 1.0f : 0.0f;
            const float V = (Corner >= 2) ? 1.0f : 0.0f;

            FSourceVertex& Vertex = Mesh.Vertices.Emplace();
            Vertex.Position = (Normal + Tangent * (U * 2.0f - 1.0f) + Bitangent * (V * 2.0f - 1.0f)) * 0.5f;
            Vertex.Normal   = Normal;
            Vertex.Tangent  = Tangent;
            Vertex.TexCoord = FVector2(U, V);
        }

        const uint32 Base = static_cast<uint32>(Face * 4);
        for (const uint32 Index : { Base, Base + 1, Base + 2, Base, Base + 2, Base + 3 })
        {
            Mesh.Indices.Add(Index);
        }
    }

    return Mesh;
}

static FMeshAssetData MakeCube()
{
    FMeshAssetData Cube;
    Cube.Mesh      = MakeBox();
    Cube.Mesh.Name = TEXT("Cube");

    FSubMesh& First = Cube.Mesh.SubMeshes.Emplace();
    First.VertexCount   = Cube.Mesh.Vertices.Size();
    First.IndexCount    = 12;
    First.MaterialIndex = 0;

    uint32 FirstVertex = Cube.Mesh.Vertices.Size();
    for (int32 Index = 12; Index < Cube.Mesh.Indices.Size(); ++Index)
    {
        FirstVertex = Math::Min(FirstVertex, Cube.Mesh.Indices[Index]);
    }

    FSubMesh& Second = Cube.Mesh.SubMeshes.Emplace();
    Second.BaseVertex    = FirstVertex;
    Second.VertexCount   = Cube.Mesh.Vertices.Size() - FirstVertex;
    Second.StartIndex    = 12;
    Second.IndexCount    = Cube.Mesh.Indices.Size() - 12;
    Second.MaterialIndex = 1;

    FMeshAssetSlot& Bricks = Cube.MaterialSlots.Emplace();
    Bricks.Name     = TEXT("Bricks");
    Bricks.Material = FAssetRef(MakeGuid(TEXT("55555555000000010000000100000001")), TEXT("/Project/Materials/Bricks.dxrmaterial"));

    FMeshAssetSlot& Trim = Cube.MaterialSlots.Emplace();
    Trim.Name = TEXT("Trim");
    return Cube;
}

bool MeshAsset_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A mesh's packed streams, indices, submeshes and material slots survive a round trip"));
    {
        const FMeshAssetData Cube = MakeCube();

        TArray64<uint8> Payload;
        FString       Error;
        TEST_EXPECT(MeshAssets::Write(Cube, Payload, Error));

        FMeshAssetData Read;
        TEST_EXPECT(MeshAssets::Read(Payload, Read, Error));

        TArray64<uint8> Streams[MESH_MAX_STREAMS];
        TEST_EXPECT(Cube.Mesh.PackVertexStreams(Streams));

        TEST_EXPECT(Read.Mesh.PackedVertexCount == Cube.Mesh.Vertices.Size());
        TEST_EXPECT(Read.Mesh.VertexAttributes == Cube.Mesh.VertexAttributes);
        for (int32 StreamIndex = 0; StreamIndex < MESH_MAX_STREAMS; ++StreamIndex)
        {
            TEST_EXPECT(Read.Mesh.PackedStreams[StreamIndex] == Streams[StreamIndex]);
        }

        TEST_EXPECT(Read.Mesh.Indices == Cube.Mesh.Indices);
        TEST_EXPECT(Read.Mesh.SubMeshes.Size() == 2);
        TEST_EXPECT(Read.Mesh.SubMeshes.Size() == 2 && Read.Mesh.SubMeshes[1].StartIndex == 12 && Read.Mesh.SubMeshes[1].IndexCount == Cube.Mesh.SubMeshes[1].IndexCount);
        TEST_EXPECT(Read.Mesh.SubMeshes.Size() == 2 && Read.Mesh.SubMeshes[1].BaseVertex > 0 && Read.Mesh.SubMeshes[1].BaseVertex == Cube.Mesh.SubMeshes[1].BaseVertex);
        TEST_EXPECT(Read.Mesh.SubMeshes.Size() == 2 && Read.Mesh.SubMeshes[0].MaterialIndex == 0 && Read.Mesh.SubMeshes[1].MaterialIndex == 1);

        TEST_EXPECT(Read.MaterialSlots.Size() == 2);
        TEST_EXPECT(Read.MaterialSlots.Size() == 2 && Read.MaterialSlots[0].Name.Equals(TEXT("Bricks")) && Read.MaterialSlots[0].Material == Cube.MaterialSlots[0].Material);
        TEST_EXPECT(Read.MaterialSlots.Size() == 2 && Read.MaterialSlots[0].Material.GetPath().Equals(TEXT("/Project/Materials/Bricks.dxrmaterial")));
        TEST_EXPECT(Read.MaterialSlots.Size() == 2 && Read.MaterialSlots[1].Name.Equals(TEXT("Trim")) && !Read.MaterialSlots[1].Material.IsSet());

        TArray64<uint8> Rewritten;
        TEST_EXPECT(MeshAssets::Write(Read, Rewritten, Error) && Rewritten == Payload);

        const TArray<FGuid> Dependencies = MeshAssets::GetDependencies(Cube);
        TEST_EXPECT(Dependencies.Size() == 1 && Dependencies[0] == Cube.MaterialSlots[0].Material.GetGuid());
    }

    TEST_SECTION(TEXT("A mesh without submeshes or materials is written as it is"));
    {
        FMeshAssetData Sphere;
        Sphere.Mesh = MakeBox();

        TArray64<uint8> Payload;
        FMeshAssetData Read;
        FString        Error;
        TEST_EXPECT(MeshAssets::Write(Sphere, Payload, Error) && MeshAssets::Read(Payload, Read, Error));
        TEST_EXPECT(Read.Mesh.PackedVertexCount == Sphere.Mesh.Vertices.Size() && Read.Mesh.Indices == Sphere.Mesh.Indices);
        TEST_EXPECT(Read.Mesh.SubMeshes.IsEmpty() && Read.MaterialSlots.IsEmpty());
    }

    TEST_SECTION(TEXT("A mesh that isn't consistent isn't written"));
    {
        FString Error;
        TArray64<uint8> Payload;

        FMeshAssetData Empty;
        TEST_EXPECT(!MeshAssets::Write(Empty, Payload, Error) && Error.Contains(TEXT("no vertices")));

        FMeshAssetData NoSlot = MakeCube();
        NoSlot.Mesh.SubMeshes[1].MaterialIndex = 2;
        TEST_EXPECT(!MeshAssets::Write(NoSlot, Payload, Error) && Error.Contains(TEXT("Cube")) && Error.Contains(TEXT("material 2 of 2")));

        FMeshAssetData PastTheEnd = MakeCube();
        PastTheEnd.Mesh.SubMeshes[1].IndexCount += 3;
        TEST_EXPECT(!MeshAssets::Write(PastTheEnd, Payload, Error) && Error.Contains(TEXT("submesh")));

        FMeshAssetData BadIndex = MakeCube();
        BadIndex.Mesh.Indices[5] = 1000;
        TEST_EXPECT(!MeshAssets::Write(BadIndex, Payload, Error) && Error.Contains(TEXT("index 5")));

        // A slot's name or path of as much as a payload's text may take is read back, and one of more is neither written nor read
        FString Longest;
        for (uint32 Index = 0; Index < FAssetFile::MaxTextSize; ++Index)
        {
            Longest.Append(TEXT('s'));
        }

        FMeshAssetData Named = MakeCube();
        FMeshAssetData Read;
        Named.MaterialSlots[0].Name     = Longest;
        Named.MaterialSlots[1].Material = FAssetRef(MakeGuid(TEXT("55555555000000010000000100000001")), Longest);
        TEST_EXPECT(MeshAssets::Write(Named, Payload, Error) && MeshAssets::Read(Payload, Read, Error) && Read.MaterialSlots.Size() == 2 && Read.MaterialSlots[0].Name == Longest);
        TEST_EXPECT(Read.MaterialSlots.Size() == 2 && Read.MaterialSlots[1].Material.GetPath() == Longest);
        // The first slot's name a byte longer into its path, a byte shorter: still all there, and refused for its length alone
        const int64 Slots    = GetSectionOffset(Payload, MESH_MAX_STREAMS + 2);
        uint32      PathSize = 0;
        Memory::Memcpy(&PathSize, Payload.Data() + Slots + 20, sizeof(PathSize));
        TEST_EXPECT(PathSize > 0 && !MeshAssets::Read(WithValue(WithValue(Payload, Slots + 16, FAssetFile::MaxTextSize + 1), Slots + 20, PathSize - 1), Read, Error) && Error.Contains(TEXT("longer than any it holds")));

        FMeshAssetData LongName = MakeCube();
        FMeshAssetData LongPath = MakeCube();
        LongName.MaterialSlots[0].Name     = Longest + TEXT("s");
        LongPath.MaterialSlots[1].Material = FAssetRef(MakeGuid(TEXT("55555555000000010000000100000001")), Longest + TEXT("s"));
        TEST_EXPECT(!MeshAssets::Write(LongName, Payload, Error) && Error.Contains(TEXT("more than 65536 bytes")));
        TEST_EXPECT(!MeshAssets::Write(LongPath, Payload, Error) && Error.Contains(TEXT("more than 65536 bytes")));
    }

    TEST_SECTION(TEXT("Mesh data that is damaged is refused"));
    {
        TArray64<uint8> Payload;
        FString       Error;
        TEST_EXPECT(MeshAssets::Write(MakeCube(), Payload, Error));

        FMeshAssetData Read;

        TArray64<uint8> WrongMagic = Payload;
        WrongMagic[0] = 'X';
        TEST_EXPECT(!MeshAssets::Read(WrongMagic, Read, Error) && Error.Contains(TEXT("DXMS")));

        TArray64<uint8> Truncated = Payload;
        Truncated.Resize(Payload.Size() - 40);
        TEST_EXPECT(!MeshAssets::Read(Truncated, Read, Error) && Error.Contains(TEXT("past")));

        TArray64<uint8> MoreVertices = Payload;
        MoreVertices[12] += 1;
        TEST_EXPECT(!MeshAssets::Read(MoreVertices, Read, Error) && Error.Contains(TEXT("Stream 0")));

        TArray64<uint8> NoAttributes = Payload;
        NoAttributes[8] = 0;
        NoAttributes[9] = 0;
        TEST_EXPECT(!MeshAssets::Read(NoAttributes, Read, Error) && Error.Contains(TEXT("vertex attributes")));

        // An index past the vertices, a submesh past the indices and one of a slot there isn't, a name of 1 MB or 4 GB, and a slot more than
        // there are
        const int64 Indices   = GetSectionOffset(Payload, MESH_MAX_STREAMS);
        const int64 SubMeshes = GetSectionOffset(Payload, MESH_MAX_STREAMS + 1);
        const int64 Slots     = GetSectionOffset(Payload, MESH_MAX_STREAMS + 2);
        TEST_EXPECT(MeshAssets::Read(Payload, Read, Error));
        TEST_EXPECT(!MeshAssets::Read(WithValue(Payload, Indices + 5 * 4, 1000), Read, Error) && Error.Contains(TEXT("index 5")));
        TEST_EXPECT(!MeshAssets::Read(WithValue(Payload, SubMeshes + 20 + 12, 1000), Read, Error) && Error.Contains(TEXT("submesh")));
        TEST_EXPECT(!MeshAssets::Read(WithValue(Payload, SubMeshes + 20 + 16, 2), Read, Error) && Error.Contains(TEXT("material 2 of 2")));
        TEST_EXPECT(!MeshAssets::Read(WithValue(Payload, Slots + 16, 1u << 20), Read, Error) && Error.Contains(TEXT("Material slot 0's name")));
        TEST_EXPECT(!MeshAssets::Read(WithValue(Payload, Slots + 16, 0xFFFFFFF0u), Read, Error) && Error.Contains(TEXT("Material slot 0's name")));
        TEST_EXPECT(!MeshAssets::Read(WithValue(Payload, 24, 3), Read, Error) && Error.Contains(TEXT("Material slot 2")));
    }

    TEST_SECTION(TEXT("An instance list survives a round trip, one of a path too long isn't written, and a damaged one is refused"));
    {
        FInstanceListAssetData List;
        List.Prototypes.Add(FAssetRef(MakeGuid(TEXT("55555555000000010000000100000001")), TEXT("/Project/Rock.dxrasset")));
        List.Prototypes.Add(FAssetRef());
        List.ProtoIndices = { 1, 0 };
        List.Positions    = { FVector3(1.0f, 2.0f, 3.0f), FVector3(4.0f, 5.0f, 6.0f) };
        List.Orientations = { FVector4(0.0f, 0.0f, 0.0f, 1.0f), FVector4(1.0f, 0.0f, 0.0f, 0.0f) };
        List.Scales       = { FVector3(1.0f, 1.0f, 1.0f), FVector3(2.0f, 2.0f, 2.0f) };

        TArray64<uint8>        Payload;
        FInstanceListAssetData Read;
        FString                Error;
        TEST_EXPECT(InstanceListAssets::Write(List, Payload, Error) && InstanceListAssets::Read(Payload, Read, Error) && Read.Prototypes == List.Prototypes && Read.ProtoIndices == List.ProtoIndices);
        TEST_EXPECT(Read.Positions == List.Positions && Read.Orientations == List.Orientations && Read.Scales == List.Scales);

        // The 16-byte header, the first prototype's GUID, its path's size and its 22 bytes, the second's, then the instances' prototypes
        static constexpr int64 PathSize  = 16 + 16;
        static constexpr int64 Instances = 16 + 20 + 22 + 20;
        TArray64<uint8> Cut = Payload;
        Cut.Resize(Cut.Size() - 1);
        TEST_EXPECT(!InstanceListAssets::Read(Cut, Read, Error) && Error.Contains(TEXT("for 2 instances")));
        Cut.Resize(Instances - 10);
        TEST_EXPECT(!InstanceListAssets::Read(Cut, Read, Error) && Error.Contains(TEXT("prototype 1 lies past")));
        Cut.Resize(15);
        TEST_EXPECT(!InstanceListAssets::Read(Cut, Read, Error) && Error.Contains(TEXT("shorter than its header")));
        TEST_EXPECT(!InstanceListAssets::Read(WithValue(Payload, 4, 2), Read, Error) && Error.Contains(TEXT("version 2")));
        TEST_EXPECT(!InstanceListAssets::Read(WithValue(Payload, 12, 0x80000002u), Read, Error) && Error.Contains(TEXT("instances")));
        TEST_EXPECT(!InstanceListAssets::Read(WithValue(Payload, PathSize, 0xFFFFFFFFu), Read, Error) && Error.Contains(TEXT("prototype 0's path")));
        TEST_EXPECT(!InstanceListAssets::Read(WithValue(Payload, Instances + 4, 2), Read, Error) && Error.Contains(TEXT("prototype 2 of 2")));
        TEST_EXPECT(!InstanceListAssets::Read(WithValue(Payload, Instances, 0xFFFFFFFFu), Read, Error) && Error.Contains(TEXT("prototype -1 of 2")));

        FString Longest;
        for (uint32 Index = 0; Index < FAssetFile::MaxTextSize; ++Index)
        {
            Longest.Append(TEXT('p'));
        }

        List.Prototypes[1] = FAssetRef(List.Prototypes[0].GetGuid(), Longest);
        TEST_EXPECT(InstanceListAssets::Write(List, Payload, Error) && InstanceListAssets::Read(Payload, Read, Error) && Read.Prototypes.Size() == 2 && Read.Prototypes[1].GetPath() == Longest);

        // Said to be a byte longer, into the instances after it: still all there, and refused for its length alone
        TEST_EXPECT(!InstanceListAssets::Read(WithValue(Payload, 16 + 20 + 22 + 16, FAssetFile::MaxTextSize + 1), Read, Error) && Error.Contains(TEXT("prototype 1's path")));
        List.Prototypes[1] = FAssetRef(List.Prototypes[0].GetGuid(), Longest + TEXT("p"));
        TEST_EXPECT(!InstanceListAssets::Write(List, Payload, Error) && Error.Contains(TEXT("more than 65536 bytes")));
    }

    TEST_END();
}
