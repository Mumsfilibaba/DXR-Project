#include "Core/Containers/BitArray.h"
#include "Core/Containers/Map.h"
#include "Core/Filesystem/File.h"
#include "Core/Math/Math.h"
#include "Core/Misc/FrameProfiler.h"
#include "AssetCore/ModelAssetFactory.h"
#include "AssetCore/ModelImporters/AlembicImporter.h"
#include "AssetCore/ModelImporters/ImportTextureFiles.h"
#include "AssetCore/ModelImporters/MaterialXMaterials.h"
#include "FormatAlembic/Alembic.h"
#include "FormatAlembic/AlembicSchemas.h"

#include <cmath>

// Alembic scenes are Y-up and right-handed, in whatever units the writer used, with polygons wound clockwise seen from their front. The
// import keeps Y up, scales to metres (Maya writes centimetres), mirrors into the engine's space as the other importers do, and winds
// every triangle as the engine expects

static constexpr int32  NURBS_SEGMENTS_PER_SPAN = 8;
static constexpr double MAYA_METERS_PER_UNIT    = 0.01;
static constexpr int32  MAX_DEPTH               = 256;

// What a small file can ask for without holding it: a node for each instance of an instance, and a frame for each sample stored once
static constexpr int32  MAX_NODES        = 1 << 22;
static constexpr uint32 MAX_CACHE_FRAMES = 1u << 20;

// The import's space: the source's units in metres, and the mirrors the import flags ask for, each of which turns the winding over
class FAlembicSpace
{
public:
    FAlembicSpace() = default;
    FAlembicSpace(double InMetersPerUnit, EMeshImportFlags Flags)
        : MetersPerUnit(InMetersPerUnit)
        , bMirrorZ((Flags & EMeshImportFlags::ForceLeftHanded) != EMeshImportFlags::None)
        , bMirrorX((Flags & EMeshImportFlags::InvertAxisX) != EMeshImportFlags::None)
    {
    }

    NODISCARD double GetMetersPerUnit() const
    {
        return MetersPerUnit;
    }

    NODISCARD bool FlipsWinding() const
    {
        return bMirrorZ != bMirrorX;
    }

    void Convert(const float* In, float* Out, bool bScale) const
    {
        const double Scale = bScale ? MetersPerUnit : 1.0;
        Out[0] = static_cast<float>(In[0] * Scale) * (bMirrorX ? -1.0f : 1.0f);
        Out[1] = static_cast<float>(In[1] * Scale);
        Out[2] = static_cast<float>(In[2] * Scale) * (bMirrorZ ? -1.0f : 1.0f);
    }

    NODISCARD FMatrix4 ConvertTransform(const FDoubleMatrix& Matrix) const
    {
        FMatrix4 Result = FMatrix4::Identity();
        for (int32 Row = 0; Row < 4; ++Row)
        {
            for (int32 Column = 0; Column < 4; ++Column)
            {
                Result.M[Row][Column] = static_cast<float>(Matrix.M[Row][Column] * (Row == 3 && Column < 3 ? MetersPerUnit : 1.0));
            }
        }

        if (bMirrorZ)
        {
            Result = ImportScenes::MirrorTransform(Result, 2);
        }

        if (bMirrorX)
        {
            Result = ImportScenes::MirrorTransform(Result, 0);
        }

        return Result;
    }

private:
    double MetersPerUnit = 1.0;
    bool   bMirrorZ      = false;
    bool   bMirrorX      = false;
};

// A surface at one sample in the source's space: points, faces as counts and corners, the faces that are holes, each corner's normal and UV
// by index into their values, a slot per face, velocities per point, and whether the faces are wound clockwise, as polygon meshes are
struct FAlembicSurface
{
    TArray<float> Positions;
    TArray<int32> FaceCounts;
    TArray<int32> FaceIndices;
    TArray<int32> FaceSlots;
    TArray<int32> Holes;
    TArray<float> Normals;
    TArray<int32> NormalIndices;
    TArray<float> UVs;
    TArray<int32> UVIndices;
    TArray<float> Velocities;
    bool          bClockwise = true;

    /** @brief Colours of ColorWidth floats each, three or four, a value per corner, and whether they're sRGB-encoded rather than linear */
    TArray<float> Colors;
    TArray<int32> ColorIndices;
    int32         ColorWidth = 0;
    bool          bEncodedColors = false;
};

// The corners of a parameter: its own indices, every corner, the corners' points, or their faces, as its scope says
static TArray<int32> GetCornerIndices(const FAlembicFloatParam& Param, const TArray<int32>& FaceCounts, const TArray<int32>& FaceIndices)
{
    TArray<int32> Indices;
    if (!Param.bPresent)
    {
        return Indices;
    }

    int32 Face  = 0;
    int32 Start = 0;
    for (int32 Corner = 0; Corner < FaceIndices.Size(); ++Corner)
    {
        while (Face < FaceCounts.Size() && Corner >= Start + FaceCounts[Face])
        {
            Start += FaceCounts[Face++];
        }

        int32 Index = Corner;
        switch (Param.Scope)
        {
            case EAlembicGeometryScope::Vertex:
            case EAlembicGeometryScope::Varying:  Index = FaceIndices[Corner]; break;
            case EAlembicGeometryScope::Uniform:  Index = Face; break;
            case EAlembicGeometryScope::Constant: Index = 0; break;
            default:                              break;
        }

        // Too few indices for the scope leave the parameter out, as too few values do
        if (Param.bIndexed && Index >= Param.Indices.Size())
        {
            return TArray<int32>();
        }

        Indices.Add(Param.bIndexed ? static_cast<int32>(Param.Indices[Index]) : Index);
    }

    const int32 NumValues = Param.Values.Size() / static_cast<int32>(Math::Max<uint32>(Param.Extent, 1));
    for (int32 Index : Indices)
    {
        if (Index < 0 || Index >= NumValues)
        {
            return TArray<int32>();
        }
    }

    return Indices;
}

// A parameter's corner indices as GetCornerIndices gives them, said when it's there but doesn't map onto the faces, as its extent or its
// indices leave it out
static TArray<int32> GetCornerIndicesOrWarn(const FAlembicFloatParam& Param, uint32 Extent, const TArray<int32>& FaceCounts, const TArray<int32>& FaceIndices, const CHAR_T* What,
                                            TArray<FString>& OutWarnings)
{
    if (!Param.bPresent)
    {
        return TArray<int32>();
    }

    TArray<int32> Indices = Param.Extent == Extent ? GetCornerIndices(Param, FaceCounts, FaceIndices) : TArray<int32>();
    if (Indices.IsEmpty() && !FaceIndices.IsEmpty())
    {
        OutWarnings.Add(FString::Printf(TEXT("its %s don't map onto its faces, so they're left out"), What));
    }

    return Indices;
}

// The triangles of a surface in the engine's winding, as the source corner of each triangle corner and the face of each triangle: a face
// wound clockwise is turned counterclockwise, triangulated in its plane, and turned again when the space mirrors once. Holes have none
static void TriangulateSurface(const FAlembicSurface& Surface, const FAlembicSpace& Space, TArray<int32>& OutCorners, TArray<int32>& OutFaces)
{
    OutCorners.Clear();
    OutFaces.Clear();
    TArray<double> Points;
    for (float Value : Surface.Positions)
    {
        Points.Add(Value);
    }

    TBitArray<> HoleFaces(Surface.FaceCounts.Size(), false);
    for (int32 Hole : Surface.Holes)
    {
        if (Hole >= 0 && Hole < Surface.FaceCounts.Size())
        {
            HoleFaces[Hole] = true;
        }
    }

    TArray<int32> Corners;
    TArray<int32> FacePoints;
    TArray<int32> Triangles;
    int32         Start = 0;
    for (int32 Face = 0; Face < Surface.FaceCounts.Size(); Start += Surface.FaceCounts[Face], ++Face)
    {
        if (HoleFaces[Face])
        {
            continue;
        }

        const int32 Count = Surface.FaceCounts[Face];
        Corners.Clear();
        FacePoints.Clear();
        for (int32 Corner = 0; Corner < Count; ++Corner)
        {
            const int32 Source = Surface.bClockwise && Corner > 0 ? Start + Count - Corner : Start + Corner;
            Corners.Add(Source);
            FacePoints.Add(Surface.FaceIndices[Source]);
        }

        Triangles.Clear();
        ImportScenes::TriangulatePolygon(Points, FacePoints.Data(), Count, Triangles);
        for (int32 Index = 0; Index + 2 < Triangles.Size(); Index += 3)
        {
            OutCorners.Add(Corners[Triangles[Index]]);
            OutCorners.Add(Corners[Triangles[Index + (Space.FlipsWinding() ? 2 : 1)]]);
            OutCorners.Add(Corners[Triangles[Index + (Space.FlipsWinding() ? 1 : 2)]]);
            OutFaces.Add(Face);
        }
    }
}

// A frame in the engine's space from a surface and its triangles: points scaled and mirrored, one face per triangle, normals as written or
// weighted by the triangles' areas around each point and then normalized, UVs with V turned so 0 is the top, velocities scaled and mirrored
static void BuildFrame(const FAlembicSurface& Surface, const TArray<int32>& Corners, const TArray<int32>& Faces, const FAlembicSpace& Space, double Time, FGeometryCacheSourceFrame& OutFrame)
{
    OutFrame = FGeometryCacheSourceFrame();
    OutFrame.Time = Time;
    OutFrame.Positions.Resize(Surface.Positions.Size());
    for (int32 Point = 0; Point * 3 < Surface.Positions.Size(); ++Point)
    {
        Space.Convert(Surface.Positions.Data() + Point * 3, OutFrame.Positions.Data() + Point * 3, true);
    }

    for (int32 Triangle = 0; Triangle < Faces.Size(); ++Triangle)
    {
        OutFrame.FaceCounts.Add(3);
        for (int32 Corner = 0; Corner < 3; ++Corner)
        {
            OutFrame.FaceIndices.Add(Surface.FaceIndices[Corners[Triangle * 3 + Corner]]);
        }

        if (!Surface.FaceSlots.IsEmpty())
        {
            OutFrame.FaceSlots.Add(Surface.FaceSlots[Faces[Triangle]]);
        }
    }

    if (!Surface.NormalIndices.IsEmpty())
    {
        OutFrame.Normals.Resize(Surface.Normals.Size());
        for (int32 Value = 0; Value * 3 < Surface.Normals.Size(); ++Value)
        {
            Space.Convert(Surface.Normals.Data() + Value * 3, OutFrame.Normals.Data() + Value * 3, false);
        }

        for (int32 Corner : Corners)
        {
            OutFrame.NormalIndices.Add(Surface.NormalIndices[Corner]);
        }
    }
    else
    {
        // In the engine's space and winding, each triangle's cross product points out of its front
        OutFrame.Normals.Resize(OutFrame.Positions.Size());
        for (int32 Index = 0; Index + 2 < OutFrame.FaceIndices.Size(); Index += 3)
        {
            const float* A = OutFrame.Positions.Data() + OutFrame.FaceIndices[Index] * 3;
            const float* B = OutFrame.Positions.Data() + OutFrame.FaceIndices[Index + 1] * 3;
            const float* C = OutFrame.Positions.Data() + OutFrame.FaceIndices[Index + 2] * 3;
            const float  Cross[3] = { (B[1] - A[1]) * (C[2] - A[2]) - (B[2] - A[2]) * (C[1] - A[1]), (B[2] - A[2]) * (C[0] - A[0]) - (B[0] - A[0]) * (C[2] - A[2]),
                                      (B[0] - A[0]) * (C[1] - A[1]) - (B[1] - A[1]) * (C[0] - A[0]) };
            for (int32 Corner = 0; Corner < 3; ++Corner)
            {
                for (int32 Axis = 0; Axis < 3; ++Axis)
                {
                    OutFrame.Normals[OutFrame.FaceIndices[Index + Corner] * 3 + Axis] += Cross[Axis];
                }
            }
        }

        OutFrame.NormalIndices = OutFrame.FaceIndices;
    }

    for (int32 Value = 0; Value * 3 < OutFrame.Normals.Size(); ++Value)
    {
        float* const   Normal     = OutFrame.Normals.Data() + Value * 3;
        const FVector3 Normalized = FVector3(Normal[0], Normal[1], Normal[2]).GetNormalized();
        Normal[0] = Normalized.X;
        Normal[1] = Normalized.Y;
        Normal[2] = Normalized.Z;
    }

    if (!Surface.ColorIndices.IsEmpty())
    {
        // The frame's colours are linear, so encoded ones are decoded for the mesh to encode again
        for (int32 Value = 0; Value * Surface.ColorWidth < Surface.Colors.Size(); ++Value)
        {
            const float* Color = Surface.Colors.Data() + Value * Surface.ColorWidth;
            for (int32 Channel = 0; Channel < 3; ++Channel)
            {
                OutFrame.Colors.Add(Surface.bEncodedColors ? FSourceVertex::DecodeSRGB(Color[Channel]) : Color[Channel]);
            }

            OutFrame.Colors.Add(Surface.ColorWidth == 4 ? Color[3] : 1.0f);
        }

        for (int32 Corner : Corners)
        {
            const int32 Value = Surface.ColorIndices[Corner];
            OutFrame.ColorIndices.Add(Value >= 0 && Value * Surface.ColorWidth < Surface.Colors.Size() ? Value : 0);
        }
    }

    if (!Surface.UVIndices.IsEmpty())
    {
        for (int32 Value = 0; Value * 2 < Surface.UVs.Size(); ++Value)
        {
            OutFrame.UVs.Add(Surface.UVs[Value * 2]);
            OutFrame.UVs.Add(1.0f - Surface.UVs[Value * 2 + 1]);
        }

        for (int32 Corner : Corners)
        {
            OutFrame.UVIndices.Add(Surface.UVIndices[Corner]);
        }
    }

    OutFrame.Velocities.Resize(Surface.Velocities.Size());
    for (int32 Point = 0; Point * 3 < Surface.Velocities.Size(); ++Point)
    {
        Space.Convert(Surface.Velocities.Data() + Point * 3, OutFrame.Velocities.Data() + Point * 3, true);
    }
}

// A surface's vertex colours, of three or four components: its arbitrary parameter Cd, linear as Houdini writes it, or else the first one
// interpreted as a colour, sRGB-encoded as Blender writes its colour attributes and reads them back, and as Maya's colour sets hold them
static void ReadColors(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, const TArray<int32>& FaceCounts, const TArray<int32>& FaceIndices,
                       FAlembicSurface& OutSurface, TArray<FString>& OutWarnings)
{
    TArray<FString>           Names;
    TArray<FAlembicGeomParam> Params;
    AlembicSchemas::GetArbitraryParams(Archive, Object, Names, Params);
    int32 Chosen = Names.Find(FString(TEXT("Cd")));
    for (int32 Index = 0; Index < Params.Size() && Chosen < 0; ++Index)
    {
        const FString Interpretation = Archive.GetProperty(Params[Index].Values).MetaData.Get(FString(TEXT("interpretation")));
        Chosen = Interpretation == TEXT("rgb") || Interpretation == TEXT("rgba") ? Index : -1;
    }

    FAlembicFloatParam Param;
    FString            Error;
    if (Chosen < 0)
    {
        return;
    }

    if (!AlembicSchemas::ReadFloatParam(Archive, Params[Chosen].Property, Selector, Param, Error))
    {
        OutWarnings.Add(FString::Printf(TEXT("its colours '%s' can't be read, so they're left out: %s"), *Names[Chosen], *Error));
        return;
    }

    if (Param.Extent != 3 && Param.Extent != 4)
    {
        OutWarnings.Add(FString::Printf(TEXT("its colours '%s' have %u components, not three or four, so they're left out"), *Names[Chosen], Param.Extent));
        return;
    }

    OutSurface.ColorIndices   = GetCornerIndicesOrWarn(Param, Param.Extent, FaceCounts, FaceIndices, TEXT("colours"), OutWarnings);
    OutSurface.Colors         = ::Move(Param.Values);
    OutSurface.ColorWidth     = static_cast<int32>(Param.Extent);
    OutSurface.bEncodedColors = Names[Chosen] != TEXT("Cd");
}

// A geometry object's surface at a sample, in the source's space: a polygon mesh, a SubD refined or as its cage, or a NURBS patch
// tessellated, with a slot for each face. A geometry cache's frames leave colours out, as a cache doesn't hold them
static bool ReadSurface(const FAlembicArchive& Archive, int32 Object, const FAlembicSampleSelector& Selector, const FModelImportOptions& Options, const TArray<int32>& FaceSlots,
                        FAlembicSurface& OutSurface, TArray<FString>& OutWarnings, FString& OutError, bool bWithColors = true)
{
    OutSurface = FAlembicSurface();
    switch (AlembicSchemas::GetSchema(Archive, Object))
    {
        case EAlembicSchema::PolyMesh:
        {
            FAlembicPolyMesh Mesh;
            if (!AlembicSchemas::ReadPolyMesh(Archive, Object, Selector, Mesh, OutError))
            {
                return false;
            }

            OutSurface.Positions     = ::Move(Mesh.Positions);
            OutSurface.FaceCounts    = ::Move(Mesh.FaceCounts);
            OutSurface.FaceIndices   = ::Move(Mesh.FaceIndices);
            OutSurface.NormalIndices = GetCornerIndicesOrWarn(Mesh.Normals, 3, OutSurface.FaceCounts, OutSurface.FaceIndices, TEXT("normals"), OutWarnings);
            OutSurface.Normals       = ::Move(Mesh.Normals.Values);
            OutSurface.UVIndices     = GetCornerIndicesOrWarn(Mesh.UVs, 2, OutSurface.FaceCounts, OutSurface.FaceIndices, TEXT("UVs"), OutWarnings);
            OutSurface.UVs           = ::Move(Mesh.UVs.Values);
            OutSurface.Velocities    = ::Move(Mesh.Velocities);
            OutSurface.FaceSlots     = FaceSlots;
            if (bWithColors)
            {
                ReadColors(Archive, Object, Selector, OutSurface.FaceCounts, OutSurface.FaceIndices, OutSurface, OutWarnings);
            }

            return true;
        }

        case EAlembicSchema::SubD:
        {
            FAlembicSubD SubD;
            if (!AlembicSchemas::ReadSubD(Archive, Object, Selector, SubD, OutError))
            {
                return false;
            }

            if (Options.bSubdivisionCages)
            {
                OutSurface.UVIndices   = GetCornerIndicesOrWarn(SubD.UVs, 2, SubD.FaceCounts, SubD.FaceIndices, TEXT("UVs"), OutWarnings);
                OutSurface.UVs         = ::Move(SubD.UVs.Values);
                OutSurface.Positions   = ::Move(SubD.Positions);
                OutSurface.FaceCounts  = ::Move(SubD.FaceCounts);
                OutSurface.FaceIndices = ::Move(SubD.FaceIndices);
                OutSurface.Holes       = ::Move(SubD.Holes);
                OutSurface.Velocities  = ::Move(SubD.Velocities);
                OutSurface.FaceSlots   = FaceSlots;
                if (bWithColors)
                {
                    ReadColors(Archive, Object, Selector, OutSurface.FaceCounts, OutSurface.FaceIndices, OutSurface, OutWarnings);
                }

                return true;
            }

            FAlembicSurfaceMesh Refined;
            if (!AlembicSchemas::RefineSubD(SubD, Math::Max(Options.SubdivisionLevel, 0), Refined, OutError))
            {
                return false;
            }

            OutWarnings.Append(Refined.Warnings);

            // Colours aren't refined with the surface; its cage keeps them
            FAlembicSurface Cage;
            if (bWithColors)
            {
                ReadColors(Archive, Object, Selector, SubD.FaceCounts, SubD.FaceIndices, Cage, OutWarnings);
            }

            if (!Cage.ColorIndices.IsEmpty())
            {
                OutWarnings.Add(FString(TEXT("vertex colours aren't refined with a subdivision surface, so a refined one leaves them out")));
            }

            OutSurface.Positions   = ::Move(Refined.Positions);
            OutSurface.FaceCounts  = ::Move(Refined.FaceCounts);
            OutSurface.FaceIndices = ::Move(Refined.FaceIndices);
            OutSurface.UVs         = ::Move(Refined.UVs);
            for (int32 Corner = 0; !OutSurface.UVs.IsEmpty() && Corner < OutSurface.FaceIndices.Size(); ++Corner)
            {
                OutSurface.UVIndices.Add(Corner);
            }

            for (int32 Face = 0; !FaceSlots.IsEmpty() && Face < Refined.BaseFaces.Size(); ++Face)
            {
                OutSurface.FaceSlots.Add(FaceSlots[Refined.BaseFaces[Face]]);
            }

            return true;
        }

        default:
        {
            FAlembicNuPatch     Patch;
            FAlembicSurfaceMesh Tessellated;
            if (!AlembicSchemas::ReadNuPatch(Archive, Object, Selector, Patch, OutError) || !AlembicSchemas::TessellateNuPatch(Patch, NURBS_SEGMENTS_PER_SPAN, Tessellated, OutError))
            {
                return false;
            }

            // Tessellated triangles face along the surface's normals already
            OutWarnings.Append(Tessellated.Warnings);
            OutSurface.bClockwise  = false;
            OutSurface.Positions   = ::Move(Tessellated.Positions);
            OutSurface.FaceCounts  = ::Move(Tessellated.FaceCounts);
            OutSurface.FaceIndices = ::Move(Tessellated.FaceIndices);
            OutSurface.Normals     = ::Move(Tessellated.Normals);
            OutSurface.UVs         = ::Move(Tessellated.UVs);
            for (int32 Corner = 0; Corner < OutSurface.FaceIndices.Size(); ++Corner)
            {
                OutSurface.NormalIndices.Add(Corner);
                OutSurface.UVIndices.Add(Corner);
            }

            return true;
        }
    }
}

// The slot each face of a frame of a changing topology takes: its face set's at the frame's own time, the sets numbered as the first frame's
// SlotObjects numbers them. A face in none takes the slot for such faces, or, where the first frame had every face in a set, the first, as
// Blender reads it, since Blender writes face sets once however its topology changes
static void ReadFrameSlots(const FAlembicArchive& Archive, int32 Object, double Time, const TArray<int32>& SlotObjects, TArray<int32>& OutFaceSlots, TArray<FString>& OutWarnings)
{
    const FAlembicSampleSelector Selector = FAlembicSampleSelector::AtTime(Time, EAlembicSampleSelect::Near);
    FString     Error;
    int32       NumFaces = 0;
    const int32 Counts   = Archive.FindProperty(AlembicSchemas::GetSchemaCompound(Archive, Object), FString(TEXT(".faceCounts")));
    if (Counts >= 0 && Archive.GetProperty(Counts).NumSamples > 0)
    {
        TArray<uint64> Dimensions;
        TArray<int32>  Values;
        if (Archive.ReadValues(Counts, AlembicSchemas::GetSample(Archive, Counts, Selector), Values, Dimensions, Error))
        {
            NumFaces = Values.Size();
        }
    }

    TArray<FAlembicFaceSet> FaceSets;
    if (!AlembicSchemas::ReadFaceSets(Archive, Object, Selector, FaceSets, Error))
    {
        FaceSets.Clear();
    }

    OutFaceSlots.Reset(NumFaces, -1);
    for (const FAlembicFaceSet& Set : FaceSets)
    {
        const int32 Slot = SlotObjects.Find(Set.Object);
        for (int32 Face : Set.Faces)
        {
            if (Slot >= 0 && Face >= 0 && Face < NumFaces && OutFaceSlots[Face] < 0)
            {
                OutFaceSlots[Face] = Slot;
            }
        }
    }

    const int32 RestSlot    = SlotObjects.Find(Object);
    bool        bUnassigned = false;
    for (int32& Slot : OutFaceSlots)
    {
        bUnassigned = bUnassigned || (Slot < 0 && RestSlot < 0);
        Slot        = Slot >= 0 ? Slot : Math::Max(RestSlot, 0);
    }

    if (bUnassigned)
    {
        OutWarnings.Add(FString(TEXT("the faces its later frames add in no face set take its first material, as every face of its first frame is in one")));
    }
}

// A deforming mesh's frames for its geometry cache, read from the archive when the factory writes the cache; a cache of one topology keeps
// the first frame's triangles for every frame, as its faces don't change, and one that changes reads its face sets every frame. Every frame
// carries what the cache's description says it holds
class FAlembicFrameSource final : public IGeometryCacheFrameSource
{
public:
    FAlembicFrameSource(const TSharedPtr<FAlembicArchive>& InArchive, int32 InObject, const FModelImportOptions& InOptions, const FAlembicSpace& InSpace, const TArray<int32>& InFaceSlots,
                        const TArray<int32>& InSlotObjects, const TArray<double>& InTimes, const FGeometryCacheDesc& InDesc)
        : Archive(InArchive)
        , Object(InObject)
        , Options(InOptions)
        , Space(InSpace)
        , FaceSlots(InFaceSlots)
        , SlotObjects(InSlotObjects)
        , Times(InTimes)
        , Desc(InDesc)
        , NumCorners(0)
    {
    }

    virtual bool ReadFrame(int32 Index, FGeometryCacheSourceFrame& OutFrame, TArray<FString>& OutWarnings, FString& OutError) override
    {
        TRACE_SCOPE(TEXT("Alembic: read frame"));
        FAlembicSurface Surface;
        TArray<FString> Warnings;
        TArray<int32>   FrameSlots;
        if (Index >= 0 && Index < Times.Size() && !Desc.bConstantTopology && !FaceSlots.IsEmpty())
        {
            ReadFrameSlots(*Archive, Object, Times[Index], SlotObjects, FrameSlots, Warnings);
        }

        const bool bRead = Index >= 0 && Index < Times.Size() &&
                           ReadSurface(*Archive, Object, FAlembicSampleSelector::AtTime(Times[Index], EAlembicSampleSelect::Near), Options, FrameSlots.IsEmpty() ? FaceSlots : FrameSlots, Surface, Warnings, OutError, false);

        // Named as the import names the mesh's first frame's warnings
        for (const FString& Warning : Warnings)
        {
            OutWarnings.Add(FString::Printf(TEXT("'%s': %s"), *Archive->GetFullName(Object), *Warning));
        }

        if (!bRead)
        {
            OutError = OutError.IsEmpty() ? FString::Printf(TEXT("there's no frame %d"), Index) : OutError;
            return false;
        }

        if (!Desc.bConstantTopology || Corners.IsEmpty())
        {
            TriangulateSurface(Surface, Space, Corners, Faces);
            NumCorners = Surface.FaceIndices.Size();
        }
        else if (Surface.FaceIndices.Size() != NumCorners)
        {
            OutError = FString::Printf(TEXT("frame %d has %d face corners where the first has %d, though the archive says its faces don't change"), Index, Surface.FaceIndices.Size(), NumCorners);
            return false;
        }

        BuildFrame(Surface, Corners, Faces, Space, Times[Index], OutFrame);
        ImportScenes::FitFrame(OutFrame, Desc);
        return true;
    }

private:
    TSharedPtr<FAlembicArchive> Archive;
    int32                       Object;
    FModelImportOptions         Options;
    FAlembicSpace               Space;
    TArray<int32>               FaceSlots;
    TArray<int32>               SlotObjects;
    TArray<double>              Times;
    FGeometryCacheDesc          Desc;

    /** @brief The triangles read last, and how many corners the faces they're of have */
    TArray<int32> Corners;
    TArray<int32> Faces;
    int32         NumCorners;
};

// Textures a material names, found relative to the archive
class FAlembicMaterialTextures final : public IMaterialXTextures
{
public:
    FAlembicMaterialTextures(FImportScene& InScene, const FString& InFolder, bool bInTextures)
        : Scene(InScene)
        , Folder(InFolder)
        , TextureFiles(InScene, nullptr, bInTextures)
        , bTextures(bInTextures)
    {
    }

    virtual int32 AddTexture(FImportMaterial& Material, EMaterialTexture::Type Slot, const FString& Path, bool bLinear) override
    {
        return TextureFiles.AddMaterialTexture(Material, Slot, File::IsAbsolutePath(Path) ? Path : File::CombinePath(Folder, Path), bLinear);
    }

    virtual void AddWarning(const FString& Warning) override
    {
        Scene.Warnings.AddUnique(Warning);
    }

    virtual void AddTextureWarning(const FString& Warning) override
    {
        if (bTextures)
        {
            Scene.Warnings.AddUnique(Warning);
        }
    }

private:
    FImportScene&       Scene;
    FString             Folder;
    FImportTextureFiles TextureFiles;
    bool                bTextures;
};

class FAlembicConverter : private FNonCopyable
{
public:
    FAlembicConverter(const TSharedPtr<FAlembicArchive>& InArchive, const FString& InFilename, const FModelImportOptions& InOptions, FImportScene& InScene)
        : Archive(InArchive)
        , Filename(InFilename)
        , Options(InOptions)
        , Scene(InScene)
        , Textures(InScene, File::GetDirectoryOf(InFilename), (InOptions.Flags & (EMeshImportFlags::ExcludeMaterials | EMeshImportFlags::ExcludeTextures)) == EMeshImportFlags::None)
    {
    }

    bool Convert(FString& OutError)
    {
        // Maya writes its working units, centimetres by default, and records itself as the application; other writers work in metres
        const FAlembicArchiveInfo Info  = Archive->GetInfo();
        const bool                bMaya = Info.Application.Contains(TEXT("Maya"));
        if (bMaya)
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' was written by %s, whose Alembic files are in centimetres, so it's scaled to metres"), *Filename, *Info.Application));
        }

        Space = FAlembicSpace(bMaya ? MAYA_METERS_PER_UNIT : 1.0, Options.Flags);

        // The time the options give, within the archive's own; an archive that doesn't change has no time to keep within. Given a start, the
        // first frame is the first sample at or after it, as a cache's first frame is
        const bool bTimed = Archive->GetStartAndEndTime(StartTime, EndTime);
        const bool bStart = Options.AlembicStartTime > TNumericLimits<double>::Lowest();
        StartTime = bTimed ? Math::Max(StartTime, Options.AlembicStartTime) : 0.0;
        EndTime   = bTimed ? Math::Min(EndTime, Options.AlembicEndTime) : 0.0;
        if (StartTime > EndTime)
        {
            OutError = FString::Printf(TEXT("the settings' time from %g to %g s is outside the archive's"), Options.AlembicStartTime, Options.AlembicEndTime);
            return false;
        }

        Selector = FAlembicSampleSelector::AtTime(StartTime, bTimed && bStart ? EAlembicSampleSelect::Ceil : EAlembicSampleSelect::Near);
        for (const FString& Warning : Archive->GetWarnings())
        {
            Scene.Warnings.AddUnique(Warning);
        }

        MeshOfObject.Reset(Archive->GetNumObjects(), -1);
        for (int32 Child : Archive->GetObjectAt(0).Children)
        {
            ConvertObject(Child, Child, -1, 0);
        }

        Summarize();
        return true;
    }

private:
    // An object and its children as nodes under Parent; Object is where the node stands in the hierarchy and Source what it reads, which
    // differ for an instance
    void ConvertObject(int32 Object, int32 Source, int32 Parent, int32 Depth)
    {
        if (bFull)
        {
            return;
        }

        if (Depth > MAX_DEPTH)
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' nests deeper than %d objects, as instances of their own ancestors do, so what's below is left out"), *Archive->GetFullName(Object), MAX_DEPTH));
            return;
        }

        Source = AlembicSchemas::ResolveInstance(*Archive, Source);
        const EAlembicSchema Schema = AlembicSchemas::GetSchema(*Archive, Source);
        if (Schema == EAlembicSchema::FaceSet || Schema == EAlembicSchema::Material || Schema == EAlembicSchema::Collections)
        {
            return;
        }

        if ((Options.Flags & EMeshImportFlags::KeepInvisible) == EMeshImportFlags::None && AlembicSchemas::GetVisibility(*Archive, Object, Selector) == EAlembicVisibility::Hidden)
        {
            ++NumHidden;
            return;
        }

        const int32 NodeIndex = Scene.Nodes.Size();
        if (NodeIndex >= MAX_NODES)
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' places more than %d objects, its instances' own among them, so the rest are left out"), *Filename, MAX_NODES));
            bFull = true;
            return;
        }

        FImportNode& Node = Scene.Nodes.Emplace();
        Node.Name   = Archive->GetObjectAt(Object).Name;
        Node.Parent = Parent;
        FString Error;
        switch (Schema)
        {
            case EAlembicSchema::Xform:
            {
                FAlembicXform Xform;
                if (AlembicSchemas::ReadXform(*Archive, Source, Selector, Xform, Error))
                {
                    Scene.Nodes[NodeIndex].LocalTransform = Space.ConvertTransform(Xform.Matrix);
                    const int32 Compound = AlembicSchemas::GetSchemaCompound(*Archive, Source);
                    if (IsIncluded(EMeshImportFlags::ExcludeAnimations) && (!AlembicSchemas::IsConstant(*Archive, Archive->FindProperty(Compound, FString(TEXT(".vals")))) ||
                        !AlembicSchemas::IsConstant(*Archive, Archive->FindProperty(Compound, FString(TEXT(".inherits"))))))
                    {
                        AnimatedNodes.Add(NodeIndex);
                    }

                    if (!Xform.bInherits)
                    {
                        Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' doesn't inherit its parent's transform, which the import keeps it under anyway"), *Archive->GetFullName(Object)));
                    }
                }
                else
                {
                    Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s''s transform can't be read, so it's left in place: %s"), *Archive->GetFullName(Object), *Error));
                }

                break;
            }

            case EAlembicSchema::PolyMesh:
            case EAlembicSchema::SubD:
            case EAlembicSchema::NuPatch:
            {
                ConvertGeometry(Source, NodeIndex);
                break;
            }

            case EAlembicSchema::Camera:
            {
                FAlembicCamera Camera;
                if (!IsIncluded(EMeshImportFlags::ExcludeCameras))
                {
                    // Left out, its node kept
                }
                else if (AlembicSchemas::ReadCamera(*Archive, Source, Selector, Camera, Error) && Camera.FocalLength > 0.0 && Camera.VerticalAperture > 0.0)
                {
                    FImportCamera& Imported = Scene.Cameras.Emplace();
                    Imported.Name        = Archive->GetObjectAt(Object).Name;
                    Imported.VerticalFov = static_cast<float>(2.0 * std::atan(Camera.VerticalAperture * 10.0 * 0.5 / Camera.FocalLength));
                    Imported.AspectRatio = static_cast<float>(Camera.HorizontalAperture / Camera.VerticalAperture);
                    Imported.NearPlane   = static_cast<float>(Camera.NearClippingPlane * Space.GetMetersPerUnit());
                    Imported.FarPlane    = static_cast<float>(Camera.FarClippingPlane * Space.GetMetersPerUnit());
                    Scene.Nodes[NodeIndex].Camera = Scene.Cameras.Size() - 1;
                }
                else
                {
                    Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' is a camera that can't be read, so it's left out: %s"), *Archive->GetFullName(Object), *Error));
                }

                break;
            }

            case EAlembicSchema::Curves: ++NumCurves; break;
            case EAlembicSchema::Points: ++NumPoints; break;
            case EAlembicSchema::Light:  NumLights += IsIncluded(EMeshImportFlags::ExcludeLights) ? 1 : 0; break;
            default:                     break;
        }

        // An instance of an object with children places them too, under itself
        const int32 Children = Object != Source ? Source : Object;
        for (int32 Child : Archive->GetObjectAt(Children).Children)
        {
            ConvertObject(Child, Child, NodeIndex, Depth + 1);
        }
    }

    // A geometry object's mesh at the first sample, made once and placed by every node of it, and a geometry cache when its points change
    void ConvertGeometry(int32 Object, int32 NodeIndex)
    {
        TRACE_SCOPE(TEXT("Alembic: geometry"));
        if (MeshOfObject[Object] >= 0)
        {
            Scene.Nodes[NodeIndex].Mesh          = MeshOfObject[Object];
            Scene.Nodes[NodeIndex].Materials     = MaterialsOfMesh[MeshOfObject[Object]];
            Scene.Nodes[NodeIndex].GeometryCache = CacheOfMesh[MeshOfObject[Object]];
            return;
        }

        // A mesh left out isn't read, its node keeping the materials its slots would take, read quietly
        const FString   Path = Archive->GetFullName(Object);
        TArray<int32>   FaceSlots;
        TArray<FString> SlotNames;
        TArray<int32>   SlotObjects;
        if (!IsIncluded(EMeshImportFlags::ExcludeMeshes))
        {
            TArray<FString> Kept = ::Move(Scene.Warnings);
            ReadSlots(Object, Selector, FaceSlots, SlotNames, SlotObjects);
            Scene.Warnings = ::Move(Kept);
            for (int32 Slot = 0; Slot < SlotNames.Size(); ++Slot)
            {
                Scene.Nodes[NodeIndex].Materials.Add(GetMaterial(SlotObjects[Slot], SlotNames[Slot]));
            }

            return;
        }

        const FAlembicSampleSelector First = FindFirstFaces(Object);
        ReadSlots(Object, First, FaceSlots, SlotNames, SlotObjects);

        FAlembicSurface Surface;
        TArray<FString> Warnings;
        FString         Error;
        if (!ReadSurface(*Archive, Object, First, Options, FaceSlots, Surface, Warnings, Error))
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' can't be read, so it's left out: %s"), *Path, *Error));
            return;
        }

        for (const FString& Warning : Warnings)
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s': %s"), *Path, *Warning));
        }

        TArray<int32>             Corners;
        TArray<int32>             Faces;
        FGeometryCacheSourceFrame Frame;
        TriangulateSurface(Surface, Space, Corners, Faces);
        BuildFrame(Surface, Corners, Faces, Space, StartTime, Frame);
        if (Faces.IsEmpty())
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' has no faces of three or more corners, so it's left out"), *Path));
            return;
        }

        const int32 MeshIndex = Scene.Meshes.Size();
        FMeshData Mesh = ImportScenes::MakeMesh(Archive->GetObjectAt(Object).Name, Frame, SlotNames.Size());
        Mesh.CalculateTangents();
        Scene.Meshes.Add(::Move(Mesh));

        TArray<int32> Materials;
        for (int32 Slot = 0; Slot < SlotNames.Size(); ++Slot)
        {
            Materials.Add(GetMaterial(SlotObjects[Slot], SlotNames[Slot]));
        }

        MeshOfObject[Object] = MeshIndex;
        MaterialsOfMesh.Add(Materials);
        CacheOfMesh.Add(-1);
        Scene.Nodes[NodeIndex].Mesh      = MeshIndex;
        Scene.Nodes[NodeIndex].Materials = Materials;

        // Points that change over time make a geometry cache of every sample of them, its frames read when the factory writes it; without
        // animations the mesh is its first frame
        const int32 Compound = AlembicSchemas::GetSchemaCompound(*Archive, Object);
        const int32 Points   = Archive->FindProperty(Compound, FString(TEXT("P")));
        if (AlembicSchemas::IsConstant(*Archive, Points) || !IsIncluded(EMeshImportFlags::ExcludeAnimations))
        {
            return;
        }

        const FAlembicProperty&     Property    = Archive->GetProperty(Points);
        const FAlembicTimeSampling& Sampling    = Archive->GetTimeSampling(Property.TimeSampling);
        const uint32                FirstSample = Sampling.GetFloorSample(StartTime, Property.NumSamples).Index;
        const uint32                LastSample  = Sampling.GetCeilSample(EndTime, Property.NumSamples).Index;
        if (LastSample - FirstSample >= MAX_CACHE_FRAMES)
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' has %u samples of its points, more than the %u frames a geometry cache is imported with, so it's imported as its first frame"), *Path, Property.NumSamples, MAX_CACHE_FRAMES));
            return;
        }

        TArray<double> Times;
        for (uint32 Sample = FirstSample; Sample <= LastSample; ++Sample)
        {
            const double Time = Sampling.GetSampleTime(Sample);
            if (Time >= StartTime - FAlembicTimeSampling::TimeTolerance && Time <= EndTime + FAlembicTimeSampling::TimeTolerance)
            {
                Times.Add(Time);
            }
        }

        // A cache of one frame within the time is its first frame alone
        if (Times.Size() < 2)
        {
            return;
        }

        FImportGeometryCache& Cache = Scene.GeometryCaches.Emplace();
        Cache.Name                    = Archive->GetObjectAt(Object).Name;
        Cache.Desc.NumFrames          = static_cast<uint32>(Times.Size());
        Cache.Desc.bConstantTopology  = IsTopologyConstant(Object, Compound);
        Cache.Desc.bNormals           = true;
        Cache.Desc.bUVs               = !Frame.UVIndices.IsEmpty();
        Cache.Desc.bVelocities        = !Frame.Velocities.IsEmpty();
        for (int32 Material : Materials)
        {
            Cache.Desc.SlotNames.Add(Material >= 0 ? Scene.Materials[Material].Name : FString());
        }

        Cache.Source = MakeSharedPtr<FAlembicFrameSource>(Archive, Object, Options, Space, FaceSlots, SlotObjects, Times, Cache.Desc);
        CacheOfMesh[MeshIndex]                   = Scene.GeometryCaches.Size() - 1;
        Scene.Nodes[NodeIndex].GeometryCache     = CacheOfMesh[MeshIndex];
        ++NumCaches;

        // A geometry cache holds no colours, so it plays without the first frame's
        if (!Frame.Colors.IsEmpty())
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s''s vertex colours aren't in its geometry cache, which plays without them"), *Path));
        }
    }

    // The first sample within the import's time where a mesh has a face of three corners or more, as a fluid that starts out empty has one
    // later, or the import's own where none has
    FAlembicSampleSelector FindFirstFaces(int32 Object) const
    {
        const int32 Counts = Archive->FindProperty(AlembicSchemas::GetSchemaCompound(*Archive, Object), FString(TEXT(".faceCounts")));
        if (Counts < 0 || AlembicSchemas::IsConstant(*Archive, Counts))
        {
            return Selector;
        }

        // Only the samples stored apart: those before the first change are the first one's, and those after the last the last one's
        const FAlembicProperty&     Property = Archive->GetProperty(Counts);
        const FAlembicTimeSampling& Sampling = Archive->GetTimeSampling(Property.TimeSampling);
        const uint32                Start    = AlembicSchemas::GetSample(*Archive, Counts, Selector);
        for (uint32 Sample = Start; Sample < Property.NumSamples && (Sample == Start || Sample <= Property.LastChangedIndex); Sample = Math::Max(Sample + 1, Property.FirstChangedIndex))
        {
            const double   Time = Sampling.GetSampleTime(Sample);
            FString        Error;
            TArray<uint64> Dimensions;
            TArray<int32>  Values;
            if ((Sample > Start && Time > EndTime + FAlembicTimeSampling::TimeTolerance) || !Archive->ReadValues(Counts, Sample, Values, Dimensions, Error))
            {
                break;
            }

            for (int32 Count : Values)
            {
                if (Count >= 3)
                {
                    return Sample == Start ? Selector : FAlembicSampleSelector::AtTime(Time, EAlembicSampleSelect::Near);
                }
            }
        }

        return Selector;
    }

    // Whether a parameter gives each corner the same value's index at every sample: its indices stay, or, without any, its number of values
    bool AreParamIndicesConstant(int32 Param) const
    {
        FAlembicGeomParam Layout;
        if (Param < 0 || !Archive->GetGeomParam(Param, Layout))
        {
            return true;
        }

        if (Layout.Indices >= 0)
        {
            return AlembicSchemas::IsConstant(*Archive, Layout.Indices);
        }

        if (AlembicSchemas::IsConstant(*Archive, Layout.Values))
        {
            return true;
        }

        const FAlembicProperty& Property = Archive->GetProperty(Layout.Values);
        FAlembicSampleKey       First;
        FString                 Error;
        if (!Archive->ReadSampleKey(Layout.Values, 0, First, Error))
        {
            return false;
        }

        for (uint32 Sample = Property.FirstChangedIndex; Sample <= Property.LastChangedIndex; ++Sample)
        {
            FAlembicSampleKey Key;
            if (!Archive->ReadSampleKey(Layout.Values, Sample, Key, Error) || Key.Size != First.Size)
            {
                return false;
            }
        }

        return true;
    }

    // Whether a deforming mesh's triangles stay the same: its faces, the holes, scheme and boundary rule it's refined by, the values its
    // corners name and the faces of its sets, and for patches whether everything but the points stays
    bool IsTopologyConstant(int32 Object, int32 Compound) const
    {
        if (AlembicSchemas::GetSchema(*Archive, Object) != EAlembicSchema::NuPatch)
        {
            for (int32 Child : Archive->GetObjectAt(AlembicSchemas::ResolveInstance(*Archive, Object)).Children)
            {
                if (AlembicSchemas::GetSchema(*Archive, Child) == EAlembicSchema::FaceSet &&
                    !AlembicSchemas::IsConstant(*Archive, Archive->FindProperty(AlembicSchemas::GetSchemaCompound(*Archive, Child), FString(TEXT(".faces")))))
                {
                    return false;
                }
            }

            return AlembicSchemas::GetTopologyVariance(*Archive, Object) != EAlembicTopologyVariance::Heterogeneous &&
                   AlembicSchemas::IsConstant(*Archive, Archive->FindProperty(Compound, FString(TEXT(".holes")))) &&
                   AlembicSchemas::IsConstant(*Archive, Archive->FindProperty(Compound, FString(TEXT(".scheme")))) &&
                   AlembicSchemas::IsConstant(*Archive, Archive->FindProperty(Compound, FString(TEXT(".interpolateBoundary")))) &&
                   AreParamIndicesConstant(Archive->FindProperty(Compound, FString(TEXT("uv")))) && AreParamIndicesConstant(Archive->FindProperty(Compound, FString(TEXT("N"))));
        }

        for (int32 Child : Archive->GetProperty(Compound).Children)
        {
            const FString& Name = Archive->GetProperty(Child).Name;
            if (Name != TEXT("P") && Name != TEXT("N") && Name != TEXT("uv") && Name != TEXT(".velocities") && Name != TEXT(".selfBnds") && !AlembicSchemas::IsConstant(*Archive, Child))
            {
                return false;
            }
        }

        return true;
    }

    // A mesh's slots: one per face set, in the order written, and one named after the mesh for faces in none, or for every face of a mesh
    // without face sets
    void ReadSlots(int32 Object, const FAlembicSampleSelector& Sample, TArray<int32>& OutFaceSlots, TArray<FString>& OutNames, TArray<int32>& OutObjects)
    {
        OutFaceSlots.Clear();
        OutNames.Clear();
        OutObjects.Clear();
        TArray<FAlembicFaceSet> FaceSets;
        FString                 Error;
        int32                   NumFaces = 0;
        const int32 Counts = Archive->FindProperty(AlembicSchemas::GetSchemaCompound(*Archive, Object), FString(TEXT(".faceCounts")));
        if (Counts >= 0 && Archive->GetProperty(Counts).NumSamples > 0)
        {
            TArray<uint64> Dimensions;
            TArray<int32>  Values;
            if (Archive->ReadValues(Counts, AlembicSchemas::GetSample(*Archive, Counts, Sample), Values, Dimensions, Error))
            {
                NumFaces = Values.Size();
            }
        }

        const bool bFaceSetsRead = AlembicSchemas::ReadFaceSets(*Archive, Object, Sample, FaceSets, Error);
        if (!bFaceSetsRead)
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s''s face sets can't be read, so its faces share one material slot: %s"), *Archive->GetFullName(Object), *Error));
        }

        if (!bFaceSetsRead || FaceSets.IsEmpty() || NumFaces == 0)
        {
            OutNames.Add(Archive->GetObjectAt(Object).Name);
            OutObjects.Add(Object);
            return;
        }

        OutFaceSlots.Reset(NumFaces, -1);
        for (int32 Set = 0; Set < FaceSets.Size(); ++Set)
        {
            OutNames.Add(FaceSets[Set].Name);
            OutObjects.Add(FaceSets[Set].Object);
            for (int32 Face : FaceSets[Set].Faces)
            {
                if (Face >= 0 && Face < NumFaces && OutFaceSlots[Face] < 0)
                {
                    OutFaceSlots[Face] = Set;
                }
            }
        }

        if (OutFaceSlots.Contains(-1))
        {
            OutNames.Add(Archive->GetObjectAt(Object).Name);
            OutObjects.Add(Object);
            for (int32& Slot : OutFaceSlots)
            {
                Slot = Slot < 0 ? FaceSets.Size() : Slot;
            }
        }
    }

    // A slot's material: the Alembic material assigned to its face set or mesh, or to the nearest object above with one, mapped when its
    // surface shader is one MaterialX knows; else a default material named after the slot
    int32 GetMaterial(int32 Object, const FString& SlotName)
    {
        FAlembicMaterial Material;
        FString          Error;
        for (int32 Current = Object; Current > 0; Current = Archive->GetObjectAt(Current).Parent)
        {
            if (AlembicSchemas::ReadObjectMaterial(*Archive, Current, Material, Error) && !Material.Compounds.IsEmpty())
            {
                break;
            }
        }

        // Materials are shared by what they're made of, or by name when they're defaults
        const FString Key = Material.Compounds.IsEmpty() ? TEXT("name:") + SlotName : FString::Printf(TEXT("compound:%d"), Material.Compounds[0]);
        if (const int32* Existing = MaterialByKey.Find(Key))
        {
            return *Existing;
        }

        // Left out, a material is its name alone, which the slots binding it keep
        FImportMaterial Imported;
        Imported.Name = SlotName;
        if (!Material.Compounds.IsEmpty())
        {
            const int32 Compound = Material.Compounds[0];
            const int32 Owner    = Archive->GetProperty(Compound).Object;
            Imported.Name = Archive->GetProperty(Compound).Name == TEXT(".material") && AlembicSchemas::GetSchema(*Archive, Owner) == EAlembicSchema::Material ? Archive->GetObjectAt(Owner).Name : SlotName;
            if (IsIncluded(EMeshImportFlags::ExcludeMaterials))
            {
                ConvertMaterial(Material, Imported);
            }
        }

        const int32 Index = Scene.Materials.Size();
        Scene.Materials.Add(Imported);
        MaterialByKey.Add(Key, Index);
        return Index;
    }

    // A material's surface shader through MaterialX's node of the same name: a shader of a surface type, or the node a network's surface
    // terminal is, with its parameters as the node's inputs; connected inputs aren't followed
    void ConvertMaterial(const FAlembicMaterial& Material, FImportMaterial& OutMaterial)
    {
        FString                   LibraryError;
        const FMaterialXDocument* Library = FMaterialXMaterialConverter::GetStandardLibrary(&LibraryError);
        if (!Library)
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("MaterialX's libraries can't be read, so '%s' keeps the import's defaults: %s"), *OutMaterial.Name, *LibraryError));
            return;
        }

        const auto FindDefinition = [Library](const FString& Name) -> const FMaterialXElement*
        {
            return Library->GetRoot().GetChildOfClass(EMaterialXElementClass::NodeDef, TEXT("ND_") + Name + TEXT("_surfaceshader"));
        };

        FString                 ShaderName;
        const TArray<int32>*    Parameters = nullptr;
        const FMaterialXElement* Definition = nullptr;
        for (const FAlembicShader& Shader : Material.Shaders)
        {
            if (!Definition && Shader.ShaderType == TEXT("surface") && (Definition = FindDefinition(Shader.Name)) != nullptr)
            {
                ShaderName = Shader.Name;
                Parameters = &Shader.Parameters;
            }
        }

        for (int32 Terminal = 0; !Definition && Terminal < Material.Terminals.Size(); ++Terminal)
        {
            if (!Material.Terminals[Terminal].EndsWith(TEXT(".surface")))
            {
                continue;
            }

            for (const FAlembicMaterialNode& Node : Material.Nodes)
            {
                if (!Definition && Node.Name == Material.TerminalNodes[Terminal] && (Definition = FindDefinition(Node.Type)) != nullptr)
                {
                    ShaderName = Node.Type;
                    Parameters = &Node.Parameters;
                    if (!Node.Inputs.IsEmpty())
                    {
                        Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s''s %s has %d connected inputs, which the import doesn't follow, so they keep their values"), *OutMaterial.Name, *Node.Type, Node.Inputs.Size()));
                    }
                }
            }
        }

        if (!Definition)
        {
            const FString First = Material.Shaders.IsEmpty() ? FString(TEXT("no surface shader")) : Material.Shaders[0].Target + TEXT(" ") + Material.Shaders[0].Name;
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' uses %s, which the import doesn't read, so it keeps the import's defaults"), *OutMaterial.Name, *First));
            return;
        }

        FMaterialXDocument Document;
        Document.SetDataLibrary(Library);
        FMaterialXElement& Root = Document.GetRoot();
        FMaterialXElement* Node = Root.AddChildOfCategory(Definition->GetAttribute(TEXT("node")), Root.CreateValidChildName(ShaderName));
        Node->SetAttribute(TEXT("type"), Definition->GetType());
        Node->SetAttribute(TEXT("nodedef"), TEXT("ND_") + ShaderName + TEXT("_surfaceshader"));
        for (int32 Parameter : *Parameters)
        {
            const FString&           Name  = Archive->GetProperty(Parameter).Name;
            const FMaterialXElement* Input = Definition->GetActiveInput(Name);
            FString                  Value;
            if (Input && FormatValue(Parameter, Value))
            {
                FMaterialXElement* Added = Node->AddChildOfClass(EMaterialXElementClass::Input, Name);
                Added->SetAttribute(TEXT("type"), Input->GetType());
                Added->SetAttribute(TEXT("value"), Value);
            }
        }

        FMaterialXMaterialConverter Converter(Textures);
        FMaterialXCoordinates       Coordinates;
        Converter.Convert(*Node, OutMaterial, Coordinates);
    }

    // A parameter's first sample as MaterialX writes a value: numbers joined by ", ", bools as true or false, a string as it is
    bool FormatValue(int32 Property, FString& OutValue) const
    {
        const FAlembicProperty& Header = Archive->GetProperty(Property);
        TArray<uint64>          Dimensions;
        FString                 Error;
        if (Header.Type == EAlembicPropertyType::Compound || Header.NumSamples == 0)
        {
            return false;
        }

        if (Header.DataType == EAlembicDataType::String || Header.DataType == EAlembicDataType::WideString)
        {
            TArray<FString> Strings;
            if (!Archive->ReadStrings(Property, 0, Strings, Dimensions, Error) || Strings.IsEmpty())
            {
                return false;
            }

            OutValue = Strings[0];
            return true;
        }

        TArray<double> Values;
        if (!Archive->ReadValues(Property, 0, Values, Dimensions, Error) || Values.IsEmpty())
        {
            return false;
        }

        OutValue = FString();
        for (int32 Index = 0; Index < Values.Size(); ++Index)
        {
            OutValue += Index > 0 ? TEXT(", ") : TEXT("");
            OutValue += Header.DataType == EAlembicDataType::Bool ? FString(Values[Index] != 0.0 ? TEXT("true") : TEXT("false")) : FString::Printf(TEXT("%.9g"), Values[Index]);
        }

        return true;
    }

    void Summarize()
    {
        if (NumCurves > 0 || NumPoints > 0)
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' has %d curves and %d point clouds, which the engine can't draw yet, so they're left out"), *Filename, NumCurves, NumPoints));
        }

        if (NumLights > 0)
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' has %d lights, which Alembic keeps only as cameras, so they're left out"), *Filename, NumLights));
        }

        if (NumHidden > 0)
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' has %d hidden objects, which are left out"), *Filename, NumHidden));
        }

        if (NumCaches > 0)
        {
            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' has %d meshes whose points change over time, imported as geometry caches of every frame with their first frame placed"), *Filename, NumCaches));
        }

        if (!AnimatedNodes.IsEmpty())
        {
            FImportAnimation& Animation = Scene.Animations.Emplace();
            Animation.Name      = File::ExtractFilenameWithoutExtension(Filename);
            Animation.StartTime = StartTime;
            Animation.EndTime   = EndTime;
            for (int32 Node : AnimatedNodes)
            {
                Animation.AnimatedNodes.Add(FModelAssetFactory::GetNodePath(Scene, Node));
            }

            Scene.Warnings.AddUnique(FString::Printf(TEXT("'%s' animates %d transforms, imported as a stub animation that names them, each placed at the first frame"), *Filename, AnimatedNodes.Size()));
        }
    }

    bool IsIncluded(EMeshImportFlags Exclusion) const
    {
        return (Options.Flags & Exclusion) == EMeshImportFlags::None;
    }

    TSharedPtr<FAlembicArchive> Archive;
    FString                     Filename;
    FModelImportOptions         Options;
    FImportScene&               Scene;
    FAlembicMaterialTextures    Textures;
    FAlembicSpace               Space;
    FAlembicSampleSelector      Selector;
    double                      StartTime = 0.0;
    double                      EndTime   = 0.0;
    TArray<int32>               MeshOfObject;
    TArray<TArray<int32>>       MaterialsOfMesh;
    TArray<int32>               CacheOfMesh;
    TMap<FString, int32>        MaterialByKey;
    TArray<int32>               AnimatedNodes;
    int32                       NumCurves = 0;
    int32                       NumPoints = 0;
    int32                       NumLights = 0;
    int32                       NumHidden = 0;
    int32                       NumCaches = 0;
    bool                        bFull     = false;
};

bool FAlembicImporter::ImportFromFile(const FStringView& InFilename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError)
{
    FModelImportOptions Options;
    Options.Flags = Flags;
    return ImportFromFile(InFilename, Options, OutScene, OutError);
}

bool FAlembicImporter::ImportFromFile(const FStringView& InFilename, const FModelImportOptions& Options, FImportScene& OutScene, FString& OutError)
{
    TRACE_SCOPE(TEXT("Alembic: import"));
    const FString               Filename = File::NormalizePath(FString(InFilename));
    TSharedPtr<FAlembicArchive> Archive  = MakeSharedPtr<FAlembicArchive>();
    FString                     Error;
    if (!Archive->Open(Filename, Error))
    {
        OutError = FString::Printf(TEXT("'%s' can't be imported: %s"), *Filename, *Error);
        return false;
    }

    FAlembicConverter Converter(Archive, Filename, Options, OutScene);
    if (!Converter.Convert(Error))
    {
        OutError = FString::Printf(TEXT("'%s' can't be imported: %s"), *Filename, *Error);
        return false;
    }

    return true;
}

bool FAlembicImporter::MatchExtenstion(const FStringView& FileName)
{
    return File::ExtractExtension(FString(FileName)).Equals(TEXT(".abc"), EStringCaseType::NoCase);
}
