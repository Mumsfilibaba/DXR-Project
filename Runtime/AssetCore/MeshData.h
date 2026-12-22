#pragma once
#include "Core/Containers/String.h"
#include "Core/Containers/Array.h"
#include "AssetCore/VertexFormat.h"
#include "AssetCore/MeshStreamLayout.h"

struct FSubMesh
{
    FSubMesh()
        : BaseVertex(0)
        , VertexCount(0)
        , StartIndex(0)
        , IndexCount(0)
        , MaterialIndex(-1)
    {
    }
    
    uint32 BaseVertex;
    uint32 VertexCount;
    uint32 StartIndex;
    uint32 IndexCount;
    int32  MaterialIndex;
};

struct ASSETCORE_API FMeshData
{
    FMeshData();
    FMeshData(const FMeshData& Other);
    FMeshData(FMeshData&& Other);
    ~FMeshData();

    FMeshData& operator=(const FMeshData& Other);
    FMeshData& operator=(FMeshData&& Other);

    void Subdivide(uint32 Subdivisions = 1);
    void Optimize(uint32 StartVertex = 0);

    void CalculateHardNormals();
    void CalculateSoftNormals();

    /**
     * @brief Each corner's normal from the faces around its position, each weighted by its angle there, of those turning from its own face
     * by at most SmoothingAngle degrees, so sharper edges stay hard; the vertices welded again, each submesh's apart, without tangents
     */
    void ComputeNormals(float SmoothingAngle);
    void CalculateTangents();
    void CalculateTangentSigns();
    void SplitTangentSeams();

    void ValidateTangents();
    void ReverseHandedness();
    void InvertAxisX();

    bool PackVertexStreams(TArray64<uint8> (&OutStreams)[MESH_MAX_STREAMS]) const;

    /** @brief The vertices PackedStreams holds, with the defaults for what they leave out and normals and tangents within a step of what was packed */
    void UnpackVertexStreams(TArray<FSourceVertex>& OutVertices) const;

    TArray<uint16> GetSmallIndices() const;

    FORCEINLINE const FMeshStreamLayout& GetStreamLayout() const
    {
        return FMeshStreamLayout::GetOrCreate(VertexAttributes);
    }

    /** @return Returns whether the vertices' colours are written, which an importer sets when its source has them */
    FORCEINLINE bool HasVertexColors() const
    {
        return IsEnumFlagSet(VertexAttributes, EMeshVertexAttributes::Color);
    }

    FString               Name;
    TArray<FSubMesh>      SubMeshes;
    TArray<uint32>        Indices;
    TArray<FSourceVertex> Vertices;
    EMeshVertexAttributes VertexAttributes;
    TArray64<uint8>       PackedStreams[MESH_MAX_STREAMS];
    int32                 PackedVertexCount;
};
