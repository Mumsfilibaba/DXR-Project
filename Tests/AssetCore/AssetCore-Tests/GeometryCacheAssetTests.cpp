#include "GeometryCacheAssetTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/GeometryCacheAsset.h>
#include <AssetCore/IModelImporter.h>
#include <AssetCore/ImportScene.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAssetFactory.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/Guid.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <Core/Platform/PlatformThreadMisc.h>
#include <Core/Threading/Atomic/AtomicInt.h>
#include <Core/Threading/ScopedLock.h>
#include <FormatAlembic/Alembic.h>
#include <FormatAlembic/AlembicSchemas.h>

#include "TestCommon/TestFile.h"
#include "TestCommon/TestMacros.h"
#include "TestCommon/TestMath.h"

#include <cmath>

// Geometry caches written from Blender's Alembic exports and read back frame by frame: a grid whose shape key rises and falls keeps its
// topology, checked against the Alembic source and against the heights Blender's shape key gives; a cube under an Array modifier changes
// topology every frame, its Alembic source checked against Blender's own evaluation of each frame. Payloads built and damaged here

static FString GetAlembicFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/Alembic/") + Name;
}

// A frame's corner indices into a parameter's values: its own indices, the corners themselves, or the corners' points
static TArray<int32> GetCornerIndices(const FAlembicFloatParam& Param, const TArray<int32>& FaceIndices)
{
    TArray<int32> Indices;
    for (int32 Corner = 0; Param.bPresent && Corner < FaceIndices.Size(); ++Corner)
    {
        if (Param.bIndexed)
        {
            Indices.Add(static_cast<int32>(Param.Indices[Corner]));
        }
        else
        {
            Indices.Add(Param.Scope == EAlembicGeometryScope::FaceVarying ? Corner : FaceIndices[Corner]);
        }
    }

    return Indices;
}

static bool ReadSourceFrame(const FAlembicArchive& Archive, int32 Object, uint32 Sample, FGeometryCacheSourceFrame& OutFrame, FString& OutError)
{
    FAlembicPolyMesh Mesh;
    if (!AlembicSchemas::ReadPolyMesh(Archive, Object, FAlembicSampleSelector::AtIndex(Sample), Mesh, OutError))
    {
        return false;
    }

    const int32 Points = Archive.FindProperty(AlembicSchemas::GetSchemaCompound(Archive, Object), FString(TEXT("P")));
    OutFrame = FGeometryCacheSourceFrame();
    OutFrame.Time          = Archive.GetTimeSampling(Archive.GetProperty(Points).TimeSampling).GetSampleTime(Sample);
    OutFrame.Positions     = Mesh.Positions;
    OutFrame.FaceCounts    = Mesh.FaceCounts;
    OutFrame.FaceIndices   = Mesh.FaceIndices;
    OutFrame.Normals       = Mesh.Normals.Values;
    OutFrame.NormalIndices = GetCornerIndices(Mesh.Normals, Mesh.FaceIndices);
    OutFrame.UVs           = Mesh.UVs.Values;
    OutFrame.UVIndices     = GetCornerIndices(Mesh.UVs, Mesh.FaceIndices);
    OutFrame.Velocities    = Mesh.Velocities;
    return true;
}

// Every frame through a cache: written to a payload file, put in an asset as a chunk read from that file, and opened again
static bool WriteCache(const FString& Directory, const FString& Name, const FGeometryCacheDesc& Desc, const TArray<FGeometryCacheSourceFrame>& Frames, FString& OutAsset, FJsonValue& OutDetails, FString& OutError)
{
    const FString Payload = Directory + TEXT("/") + Name + TEXT(".dxgc");
    OutAsset              = Directory + TEXT("/") + Name + TEXT(".dxrasset");
    FGeometryCacheWriter Writer;
    if (!Writer.Begin(Payload, Desc, OutError))
    {
        return false;
    }

    for (const FGeometryCacheSourceFrame& Frame : Frames)
    {
        if (!Writer.AddFrame(Frame, OutError))
        {
            return false;
        }
    }

    if (!Writer.End(OutError))
    {
        return false;
    }

    OutDetails = Writer.GetDetails();
    FGuid Guid;
    Guid.A = 1;
    FAssetFileWriter Asset(Guid, EAssetType::GeometryCache);
    Asset.SetChunkFile(AssetChunk::Data, Payload);
    return Asset.SaveToFile(OutAsset, OutError);
}

// Each fanned triangle of the source's faces against the cache frame's: the same corners' positions exactly, UVs exactly and normals to
// the 16-bit precision they're stored in, and the frame's bounds those of its points
static bool MatchesSource(const FGeometryCacheSourceFrame& Source, const FGeometryCacheFrame& Frame, bool bQuantized, FString& OutDifference)
{
    float Min[3];
    float Max[3];
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        Min[Axis] = Source.Positions[Axis];
        Max[Axis] = Source.Positions[Axis];
    }

    for (int32 Point = 0; Point * 3 < Source.Positions.Size(); ++Point)
    {
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Min[Axis] = Math::Min(Min[Axis], Source.Positions[Point * 3 + Axis]);
            Max[Axis] = Math::Max(Max[Axis], Source.Positions[Point * 3 + Axis]);
        }
    }

    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        if (Frame.BoundsMin[Axis] != Min[Axis] || Frame.BoundsMax[Axis] != Max[Axis])
        {
            OutDifference = FString::Printf(TEXT("bounds differ on axis %d"), Axis);
            return false;
        }
    }

    int32 Corner   = 0;
    int32 Triangle = 0;
    for (int32 Face = 0; Face < Source.FaceCounts.Size(); Corner += Source.FaceCounts[Face], ++Face)
    {
        for (int32 Fan = 1; Fan + 1 < Source.FaceCounts[Face]; ++Fan, ++Triangle)
        {
            const int32 Corners[3] = { Corner, Corner + Fan, Corner + Fan + 1 };
            for (int32 Index = 0; Index < 3; ++Index)
            {
                if (Triangle * 3 + Index >= Frame.Indices.Size())
                {
                    OutDifference = FString(TEXT("too few triangles"));
                    return false;
                }

                const uint32 Vertex = Frame.Indices[Triangle * 3 + Index];
                const int32  Point  = Source.FaceIndices[Corners[Index]];
                if (Vertex >= static_cast<uint32>(Frame.Positions.Size() / 3) || (!Source.UVIndices.IsEmpty() && Vertex >= static_cast<uint32>(Frame.UVs.Size() / 2)) ||
                    (!Source.NormalIndices.IsEmpty() && Vertex >= static_cast<uint32>(Frame.Normals.Size() / 3)))
                {
                    OutDifference = FString::Printf(TEXT("triangle %d names vertex %u, which there isn't"), Triangle, Vertex);
                    return false;
                }

                for (int32 Axis = 0; Axis < 3; ++Axis)
                {
                    const float Expected  = Source.Positions[Point * 3 + Axis];
                    const float Tolerance = bQuantized ? (Max[Axis] - Min[Axis]) / 65535.0f * 0.5f + 1.0e-6f : 0.0f;
                    if (!TestMath::IsNear(Frame.Positions[Vertex * 3 + Axis], Expected, Tolerance))
                    {
                        OutDifference = FString::Printf(TEXT("triangle %d corner %d's position differs"), Triangle, Index);
                        return false;
                    }
                }

                if (!Source.UVIndices.IsEmpty() && (Frame.UVs[Vertex * 2] != Source.UVs[Source.UVIndices[Corners[Index]] * 2] || Frame.UVs[Vertex * 2 + 1] != Source.UVs[Source.UVIndices[Corners[Index]] * 2 + 1]))
                {
                    OutDifference = FString::Printf(TEXT("triangle %d corner %d's UV differs"), Triangle, Index);
                    return false;
                }

                if (!Source.NormalIndices.IsEmpty())
                {
                    const float* Normal = Source.Normals.Data() + Source.NormalIndices[Corners[Index]] * 3;
                    const float  Length = std::sqrt(Normal[0] * Normal[0] + Normal[1] * Normal[1] + Normal[2] * Normal[2]);
                    for (int32 Axis = 0; Axis < 3; ++Axis)
                    {
                        if (!TestMath::IsNear(Frame.Normals[Vertex * 3 + Axis], Normal[Axis] / Length, 1.0e-4))
                        {
                            OutDifference = FString::Printf(TEXT("triangle %d corner %d's normal differs"), Triangle, Index);
                            return false;
                        }
                    }
                }
            }
        }
    }

    if (Triangle * 3 != Frame.Indices.Size())
    {
        OutDifference = FString::Printf(TEXT("%d triangles where %d are expected"), Frame.Indices.Size() / 3, Triangle);
        return false;
    }

    return true;
}

// A payload's bytes as a geometry cache asset, or as another type
static FString WritePayloadAsset(const FString& Filename, TArray<uint8> Payload, EAssetType Type = EAssetType::GeometryCache)
{
    FGuid Guid;
    Guid.A = 2;
    FAssetFileWriter Asset(Guid, Type);
    Asset.SetChunk(AssetChunk::Data, ::Move(Payload));
    FString Error;
    Asset.SaveToFile(Filename, Error);
    return Filename;
}

// The vertices welding should give, counted from values rather than indices: corners sharing a point, a UV and, in every frame, a normal,
// or without bNormals a point and a UV
static int32 CountWeldedCorners(const TArray<FGeometryCacheSourceFrame>& Frames, bool bNormals = true)
{
    const auto GetBits = [](float Value)
    {
        uint32 Bits = 0;
        Memory::Memcpy(&Bits, &Value, sizeof(Bits));
        return Value == 0.0f ? 0u : Bits;
    };

    TArray<TArray<uint32>> Keys;
    for (int32 Corner = 0; Corner < Frames[0].FaceIndices.Size(); ++Corner)
    {
        TArray<uint32> Key = { static_cast<uint32>(Frames[0].FaceIndices[Corner]) };
        for (int32 Component = 0; Component < 2; ++Component)
        {
            Key.Add(GetBits(Frames[0].UVs[Frames[0].UVIndices[Corner] * 2 + Component]));
        }

        for (const FGeometryCacheSourceFrame& Frame : Frames)
        {
            for (int32 Component = 0; bNormals && Component < 3; ++Component)
            {
                Key.Add(GetBits(Frame.Normals[Frame.NormalIndices[Corner] * 3 + Component]));
            }
        }

        if (!Keys.Contains(Key))
        {
            Keys.Add(Key);
        }
    }

    return Keys.Size();
}

// How many frames a test import's caches are reading at once, and the most that ever were; bWait has each read wait for a second to start,
// until one has or a second has passed
struct FFrameReads
{
    TAtomicInt<int32> InFlight;
    TAtomicInt<int32> MostAtOnce;
    bool              bWait = false;
    FCriticalSection  MostCS;
};

// A polygon of Corners corners rising a tenth a frame, its reads counted, as reading on its own or not as asked, up to FailingFrame if it
// has one
class FCountedFrameSource final : public IGeometryCacheFrameSource
{
public:
    FCountedFrameSource(const TSharedPtr<FFrameReads>& InReads, int32 InCorners, bool bInIndependent, int32 InFailingFrame)
        : Reads(InReads)
        , Corners(InCorners)
        , bIndependent(bInIndependent)
        , FailingFrame(InFailingFrame)
    {
    }

    virtual bool ReadFrame(int32 Index, FGeometryCacheSourceFrame& OutFrame, TArray<FString>& OutWarnings, FString& OutError) override
    {
        UNREFERENCED_VARIABLE(OutWarnings);
        const int32 Now = Reads->InFlight.Increment();
        {
            SCOPED_LOCK(Reads->MostCS);
            if (Now > Reads->MostAtOnce.Load())
            {
                Reads->MostAtOnce.Store(Now);
            }
        }

        // Long enough for reads that may overlap to
        FPlatformThreadMisc::Sleep(FTimespan::Milliseconds(2.0));
        for (int32 Wait = 0; Reads->bWait && Wait < 500 && Reads->MostAtOnce.Load() < 2; ++Wait)
        {
            FPlatformThreadMisc::Sleep(FTimespan::Milliseconds(2.0));
        }

        OutFrame.Time = Index / 24.0;
        for (int32 Corner = 0; Corner < Corners; ++Corner)
        {
            const double Angle = 6.283185307179586 * Corner / Corners;
            OutFrame.Positions.Append({ static_cast<float>(std::cos(Angle) * Corners), static_cast<float>(std::sin(Angle) * Corners), 0.1f * Index });
            OutFrame.FaceIndices.Add(Corner);
        }

        OutFrame.FaceCounts.Add(Corners);
        OutFrame.FaceSlots.Add(0);
        Reads->InFlight.Decrement();
        if (Index == FailingFrame)
        {
            OutError = TEXT("it's cut short");
            return false;
        }

        return true;
    }

    virtual bool IsIndependent() const override
    {
        return bIndependent;
    }

private:
    TSharedPtr<FFrameReads> Reads;
    int32                   Corners;
    bool                    bIndependent;
    int32                   FailingFrame;
};

// A file named *_cachetest.abc as five such polygons' caches, of 3 to 7 corners, their sources reading on their own when it's named
// independent_cachetest.abc or failing_cachetest.abc, the second's fifth frame failing in the latter
class FCacheTestImporter final : public IModelImporter
{
public:
    explicit FCacheTestImporter(const TSharedPtr<FFrameReads>& InReads)
        : Reads(InReads)
    {
    }

    virtual bool ImportFromFile(const FStringView& Filename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError) override
    {
        UNREFERENCED_VARIABLE(Flags);
        UNREFERENCED_VARIABLE(OutError);
        const bool bFailing     = FString(Filename).EndsWith(TEXT("failing_cachetest.abc"));
        const bool bIndependent = bFailing || FString(Filename).EndsWith(TEXT("independent_cachetest.abc"));
        for (int32 Corners = 3; Corners <= 7; ++Corners)
        {
            FImportNode& Node = OutScene.Nodes.Emplace();
            Node.Name          = FString::Printf(TEXT("Poly%d"), Corners);
            Node.GeometryCache = OutScene.GeometryCaches.Size();

            FImportGeometryCache& Cache = OutScene.GeometryCaches.Emplace();
            Cache.Name                    = Node.Name;
            Cache.Desc.NumFrames          = 6;
            Cache.Desc.bConstantTopology  = true;
            Cache.Desc.SlotNames          = { FString(TEXT("Slot")) };
            Cache.Source                  = MakeSharedPtr<FCountedFrameSource>(Reads, Corners, bIndependent, bFailing && Corners == 4 ? 4 : -1);
        }

        return true;
    }

    virtual bool MatchExtenstion(const FStringView& FileName) override
    {
        return FString(FileName).EndsWith(TEXT("_cachetest.abc"));
    }

private:
    TSharedPtr<FFrameReads> Reads;
};

// Two quads side by side, one of each of two slots, and a line of two corners, with a velocity per point
static FGeometryCacheSourceFrame MakeTwoQuads(double Time)
{
    FGeometryCacheSourceFrame Frame;
    Frame.Time        = Time;
    Frame.Positions   = { 0, 0, 0, 1, 0, 0, 2, 0, 0, 0, 1, 0, 1, 1, 0, 2, 1, 0 };
    Frame.FaceCounts  = { 4, 4, 2 };
    Frame.FaceIndices = { 0, 1, 4, 3, 1, 2, 5, 4, 0, 5 };
    Frame.FaceSlots   = { 1, 0, 0 };
    Frame.Velocities  = { 0, 0, 1, 0, 0, 2, 0, 0, 3, 0, 0, 4, 0, 0, 5, 0, 0, 6 };
    return Frame;
}

bool GeometryCacheAsset_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("GeometryCacheAssetTests.Scratch"));
    File::DeleteDirectoryTree(Root);
    File::CreateDirectoryTree(Root);

    TEST_SECTION(TEXT("A grid of constant topology whose shape key rises and falls over 9 frames, every frame read back against its Alembic source and the heights Blender's shape key gives"));
    {
        FAlembicArchive Archive;
        FString         Error;
        TEST_EXPECT(Archive.Open(GetAlembicFixturePath(TEXT("blender_return.abc")), Error));
        const int32 Grid = Archive.FindObject(TEXT("/Grid/Grid"));
        TEST_EXPECT(AlembicSchemas::GetTopologyVariance(Archive, Grid) == EAlembicTopologyVariance::Homogeneous);

        TArray<FGeometryCacheSourceFrame> Frames;
        for (uint32 Sample = 0; Sample < 9; ++Sample)
        {
            TEST_CHECK(ReadSourceFrame(Archive, Grid, Sample, Frames.Emplace(), Error));
        }

        FGeometryCacheDesc Desc;
        Desc.NumFrames         = 9;
        Desc.bConstantTopology = true;
        Desc.bNormals          = !Frames[0].NormalIndices.IsEmpty();
        Desc.bUVs              = !Frames[0].UVIndices.IsEmpty();
        TEST_EXPECT(Desc.bNormals && Desc.bUVs);

        FString    Asset;
        FJsonValue Details;
        TEST_CHECK(WriteCache(Root, TEXT("grid"), Desc, Frames, Asset, Details, Error));
        if (!Error.IsEmpty())
        {
            LOG_ERROR("Grid cache: %s", *Error);
        }

        FGeometryCacheReader Reader;
        TEST_CHECK(Reader.OpenAsset(Asset, Error) && Reader.GetNumFrames() == 9);
        TEST_EXPECT(Reader.GetFlags() == (GeometryCacheAssets::ConstantTopologyFlag | GeometryCacheAssets::NormalsFlag | GeometryCacheAssets::UVsFlag) && Reader.GetSlotNames().IsEmpty());
        const int32 NumPoints = Frames[0].Positions.Size() / 3;
        for (int32 Index = 0; Index < Reader.GetNumFrames(); ++Index)
        {
            FGeometryCacheFrame Frame;
            FString             Difference;
            TEST_EXPECT(Reader.ReadFrame(Index, Frame, Error) && MatchesSource(Frames[Index], Frame, false, Difference));
            TEST_EXPECT(Frame.Time == Frames[Index].Time && std::fabs(Frame.Time - (Index + 1) / 24.0) < 1.0e-12 && Reader.GetNumVertices(Index) == Reader.GetNumVertices(0));
            TEST_EXPECT(Frame.SubMeshes.Size() == 1 && Frame.SubMeshes[0].NumIndices == static_cast<uint32>(Frame.Indices.Size()) && Frame.Velocities.IsEmpty());

            // The highest point is the last, raised 0.25 times the point count at the key's weight, 0 to 1 and back over the frames
            const double Weight = (Index <= 4 ? Index : 8 - Index) / 4.0;
            float        Top    = -1.0f;
            for (int32 Vertex = 0; Vertex * 3 < Frame.Positions.Size(); ++Vertex)
            {
                Top = Math::Max(Top, Frame.Positions[Vertex * 3 + 1]);
            }

            TEST_EXPECT(std::fabs(Top - Weight * 0.25 * NumPoints) < 1.0e-5);
            if (!Difference.IsEmpty())
            {
                LOG_ERROR("Grid frame %d: %s", Index, *Difference);
            }
        }

        TEST_EXPECT(Details.Find(TEXT("Frames"))->GetInt64Or(-1) == 9 && Details.Find(TEXT("ConstantTopology"))->GetBoolOr(false) && Details.Find(TEXT("Triangles"))->Num() == 9);
        TEST_EXPECT(std::fabs(Details.Find(TEXT("EndTime"))->GetDoubleOr(0.0) - 9.0 / 24.0) < 1.0e-12 && Details.Find(TEXT("Bounds"))->Num() == 6);

        // Quantized against each frame's bounds, positions come back within half a step of 1/65535 of the bounds
        Desc.bQuantizePositions = true;
        TEST_EXPECT(WriteCache(Root, TEXT("quantized"), Desc, Frames, Asset, Details, Error) && Reader.OpenAsset(Asset, Error) && (Reader.GetFlags() & GeometryCacheAssets::QuantizedPositionsFlag));
        for (int32 Index = 0; Index < Reader.GetNumFrames(); ++Index)
        {
            FGeometryCacheFrame Frame;
            FString             Difference;
            TEST_EXPECT(Reader.ReadFrame(Index, Frame, Error) && MatchesSource(Frames[Index], Frame, true, Difference));
        }
    }

    TEST_SECTION(TEXT("A cube under an Array modifier whose topology changes every frame, its Alembic source against Blender's own evaluation and every frame read back against it"));
    {
        FAlembicArchive Archive;
        FJsonValue      Expected;
        FString         Error;
        TEST_CHECK(Archive.Open(GetAlembicFixturePath(TEXT("blender_changing.abc")), Error) && Json::LoadFromFile(GetAlembicFixturePath(TEXT("blender_changing.json")), Expected));
        const int32       Stack       = Archive.FindObject(TEXT("/Stack/Cube"));
        const FJsonValue& BlenderFrames = *Expected.Find(TEXT("scene"))->Find(TEXT("frames"));
        TEST_CHECK(AlembicSchemas::GetTopologyVariance(Archive, Stack) == EAlembicTopologyVariance::Heterogeneous && BlenderFrames.Num() == 4);

        TArray<FGeometryCacheSourceFrame> Frames;
        for (uint32 Sample = 0; Sample < 4; ++Sample)
        {
            FGeometryCacheSourceFrame& Frame = Frames.Emplace();
            TEST_EXPECT(ReadSourceFrame(Archive, Stack, Sample, Frame, Error));

            // The Alembic points and faces are Blender's evaluated ones
            const FJsonValue& Blender   = BlenderFrames[static_cast<int32>(Sample)];
            const FJsonValue& Positions = *Blender.Find(TEXT("positions"));
            bool bSame = Frame.Positions.Size() == Positions.Num() && Frame.FaceCounts.Size() == Blender.Find(TEXT("counts"))->Num() && Frame.FaceIndices.Size() == Blender.Find(TEXT("indices"))->Num();
            for (int32 Value = 0; bSame && Value < Positions.Num(); ++Value)
            {
                bSame = std::fabs(Frame.Positions[Value] - Positions[Value].GetDoubleOr(1.0e30)) < 1.0e-6;
            }

            TEST_EXPECT(bSame && Frame.Positions.Size() == static_cast<int32>(8 * 3 * (Sample + 1)));
        }

        FGeometryCacheDesc Desc;
        Desc.NumFrames = 4;
        Desc.bNormals  = true;
        Desc.bUVs      = true;
        FString    Asset;
        FJsonValue Details;
        TEST_CHECK(WriteCache(Root, TEXT("changing"), Desc, Frames, Asset, Details, Error));

        FGeometryCacheReader Reader;
        TEST_CHECK(Reader.OpenAsset(Asset, Error) && Reader.GetNumFrames() == 4 && !(Reader.GetFlags() & GeometryCacheAssets::ConstantTopologyFlag));
        for (int32 Index = 0; Index < Reader.GetNumFrames(); ++Index)
        {
            FGeometryCacheFrame Frame;
            FString             Difference;
            TEST_EXPECT(Reader.ReadFrame(Index, Frame, Error) && MatchesSource(Frames[Index], Frame, false, Difference) && Frame.Indices.Size() == 36 * (Index + 1));
            if (!Difference.IsEmpty())
            {
                LOG_ERROR("Changing frame %d: %s", Index, *Difference);
            }
        }

        TEST_EXPECT(!Details.Find(TEXT("ConstantTopology"))->GetBoolOr(true) && (*Details.Find(TEXT("Triangles")))[3].GetInt64Or(-1) == 48);

        // A cache that keeps its first frame's topology refuses the second
        FGeometryCacheWriter Writer;
        Desc.bConstantTopology = true;
        TEST_EXPECT(Writer.Begin(Root + TEXT("/refused.dxgc"), Desc, Error) && Writer.AddFrame(Frames[0], Error));
        TEST_EXPECT(!Writer.AddFrame(Frames[1], Error) && Error.Contains(TEXT("frame 1's topology differs")));
        TEST_EXPECT(!Writer.End(Error) && Error.Contains(TEXT("1 of its 4 frames")));
    }

    TEST_SECTION(TEXT("Built frames: material slots as submeshes, velocities, faces too small to be surfaces, the same frames writing the same bytes, and frames the writer refuses"));
    {
        FGeometryCacheDesc Desc;
        Desc.NumFrames   = 2;
        Desc.bVelocities = true;
        Desc.SlotNames   = { TEXT("Red"), TEXT("Blue") };
        TArray<FGeometryCacheSourceFrame> Frames = { MakeTwoQuads(0.0), MakeTwoQuads(0.5) };
        Frames[1].Positions[0] = -1.0f;

        FString    Asset;
        FJsonValue Details;
        FString    Error;
        TEST_EXPECT(WriteCache(Root, TEXT("slots"), Desc, Frames, Asset, Details, Error));
        FGeometryCacheReader Reader;
        FGeometryCacheFrame  Frame;
        TEST_EXPECT(Reader.OpenAsset(Asset, Error) && Reader.GetSlotNames() == TArray<FString>({ TEXT("Red"), TEXT("Blue") }) && Reader.ReadFrame(1, Frame, Error));
        TEST_EXPECT(Frame.Indices.Size() == 12 && Frame.SubMeshes.Size() == 2 && Frame.SubMeshes[0].Slot == 0 && Frame.SubMeshes[1].Slot == 1 && Frame.SubMeshes[1].FirstIndex == 6);
        TEST_EXPECT(Frame.Positions.Size() == 6 * 3 && Frame.BoundsMin[0] == -1.0f && Frame.Time == 0.5 && Frame.Normals.IsEmpty() && Frame.UVs.IsEmpty());
        bool bVelocities = Frame.Velocities.Size() == 6 * 3;
        for (int32 Vertex = 0; bVelocities && Vertex < 6; ++Vertex)
        {
            const float* Position = Frame.Positions.Data() + Vertex * 3;
            const int32  Point    = (Position[0] < 0.0f ? 0 : static_cast<int32>(Position[0])) + (Position[1] > 0.5f ? 3 : 0);
            bVelocities = Frame.Velocities[Vertex * 3 + 2] == static_cast<float>(Point + 1);
        }

        TEST_EXPECT(bVelocities);

        // The same frames give the same payload, byte for byte
        TArray<uint8> First;
        TArray<uint8> Second;
        TEST_EXPECT(TestFile::ReadBytes(Root + TEXT("/slots.dxgc"), First) && WriteCache(Root, TEXT("again"), Desc, Frames, Asset, Details, Error) && TestFile::ReadBytes(Root + TEXT("/again.dxgc"), Second) && First == Second);

        // Frames that don't fit their points, and more or fewer frames than the cache holds
        FGeometryCacheWriter Writer;
        const auto Refuses = [&](const FGeometryCacheSourceFrame& Bad, const CHAR_T* Reason)
        {
            const bool bRefused = Writer.Begin(Root + TEXT("/bad.dxgc"), Desc, Error) && !Writer.AddFrame(Bad, Error) && Error.Contains(Reason);
            if (!bRefused)
            {
                LOG_ERROR("Expected a refusal naming '%s', got '%s'", Reason, *Error);
            }

            return bRefused;
        };

        FGeometryCacheSourceFrame Bad = MakeTwoQuads(0.0);
        Bad.FaceCounts[0] = 5;
        TEST_EXPECT(Refuses(Bad, TEXT("don't add up")));
        Bad = MakeTwoQuads(0.0);
        Bad.FaceCounts = { -1, 4, 7 };
        TEST_EXPECT(Refuses(Bad, TEXT("don't add up")));
        // More corners than a frame may have, and one face of more triangles than its indices fit, refused before anything is sized by them
        Bad.FaceCounts = { (1 << 29) + 1 };
        TEST_EXPECT(Refuses(Bad, TEXT("more than a frame holds")));
        Bad.FaceCounts = { 178956973 };
        TEST_EXPECT(Refuses(Bad, TEXT("178956971 triangles are more than a frame holds")));
        Bad.FaceCounts = { 178956972 };
        TEST_EXPECT(Refuses(Bad, TEXT("don't add up")));
        Bad = MakeTwoQuads(0.0);
        Bad.FaceIndices[2] = 6;
        TEST_EXPECT(Refuses(Bad, TEXT("value 6 of 6")));
        Bad = MakeTwoQuads(0.0);
        Bad.FaceSlots[0] = 2;
        TEST_EXPECT(Refuses(Bad, TEXT("face slots")));
        Bad = MakeTwoQuads(0.0);
        Bad.Velocities.RemoveAt(0);
        TEST_EXPECT(Refuses(Bad, TEXT("velocity values")));
        FGeometryCacheDesc WithNormals = Desc;
        WithNormals.bNormals = true;
        TEST_EXPECT(Writer.Begin(Root + TEXT("/bad.dxgc"), WithNormals, Error) && !Writer.AddFrame(MakeTwoQuads(0.0), Error) && Error.Contains(TEXT("normal indices")));
        FGeometryCacheDesc WithLongName = Desc;
        for (uint32 Index = 0; Index <= FAssetFile::MaxTextSize; ++Index)
        {
            WithLongName.SlotNames[1].Append(TEXT('s'));
        }

        TEST_EXPECT(!Writer.Begin(Root + TEXT("/bad.dxgc"), WithLongName, Error) && Error.Contains(TEXT("the name of slot 1 takes more than 65536 bytes")));
        TEST_EXPECT(Writer.Begin(Root + TEXT("/bad.dxgc"), Desc, Error) && Writer.AddFrame(Frames[0], Error) && Writer.AddFrame(Frames[1], Error) && !Writer.AddFrame(Frames[0], Error) && Error.Contains(TEXT("2 frames")));
    }

    TEST_SECTION(TEXT("Welded vertices: corners sharing a point whose normals and UVs are equal in every frame share a vertex, Blender's smooth sphere among them, every frame as before"));
    {
        // Two triangles over an edge, a normal and a UV per corner: point 1's corners agree in both frames, +0 and -0 alike, and point 2's
        // normals part in the second
        const auto MakeFold = [](double Time, float Lift)
        {
            FGeometryCacheSourceFrame Frame;
            Frame.Time          = Time;
            Frame.Positions     = { 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, Lift, 1.0f, 1.0f, 0.0f };
            Frame.FaceCounts    = { 3, 3 };
            Frame.FaceIndices   = { 0, 1, 2, 2, 1, 3 };
            Frame.Normals       = { 0.0f, 0.0f, 1.0f, -0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, Lift, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f };
            Frame.NormalIndices = { 0, 1, 2, 3, 4, 5 };
            Frame.UVs           = { 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f, 1.0f };
            Frame.UVIndices     = { 0, 1, 2, 3, 4, 5 };
            return Frame;
        };

        const TArray<FGeometryCacheSourceFrame> Folds = { MakeFold(0.0, 0.0f), MakeFold(1.0, 0.5f) };
        FGeometryCacheWelder Welder;
        for (const FGeometryCacheSourceFrame& Frame : Folds)
        {
            Welder.AddFrame(Frame);
        }

        TArray<FGeometryCacheSourceFrame> Welded = Folds;
        for (FGeometryCacheSourceFrame& Frame : Welded)
        {
            Welder.Apply(Frame);
        }

        TEST_EXPECT(Welded[1].NormalIndices == TArray<int32>({ 0, 0, 0, 3, 0, 0 }) && Welded[1].UVIndices == TArray<int32>({ 0, 1, 2, 2, 1, 5 }));

        FGeometryCacheDesc Desc;
        Desc.NumFrames         = 2;
        Desc.bConstantTopology = true;
        Desc.bNormals          = true;
        Desc.bUVs              = true;
        FString              Asset;
        FString              WeldedAsset;
        FJsonValue           Details;
        FString              Error;
        FGeometryCacheReader Reader;
        FGeometryCacheReader WeldedReader;
        TEST_EXPECT(WriteCache(Root, TEXT("fold"), Desc, Folds, Asset, Details, Error) && WriteCache(Root, TEXT("fold_welded"), Desc, Welded, WeldedAsset, Details, Error));
        TEST_EXPECT(Reader.OpenAsset(Asset, Error) && WeldedReader.OpenAsset(WeldedAsset, Error) && Reader.GetNumVertices(0) == 6 && WeldedReader.GetNumVertices(0) == 5);
        for (int32 Index = 0; Index < 2; ++Index)
        {
            FGeometryCacheFrame Frame;
            FString             Difference;
            TEST_EXPECT(WeldedReader.ReadFrame(Index, Frame, Error) && MatchesSource(Folds[Index], Frame, false, Difference));
        }

        // A frame with another number of normals keeps every normal apart; its UVs still weld
        FGeometryCacheWelder      Uneven;
        FGeometryCacheSourceFrame Extra = Folds[1];
        Extra.Normals.Append({ 1.0f, 0.0f, 0.0f });
        Uneven.AddFrame(Folds[0]);
        Uneven.AddFrame(Extra);
        FGeometryCacheSourceFrame Apart = Folds[0];
        Uneven.Apply(Apart);
        TEST_EXPECT(Apart.NormalIndices == Folds[0].NormalIndices && Apart.UVIndices == TArray<int32>({ 0, 1, 2, 2, 1, 5 }));

        // Blender's smooth sphere with a sharp equator, its normals written per corner, keeps a vertex per point and UV and a second along
        // the equator, 70 for its 176 corners; the grid's faces tilt apart, so it keeps a vertex per corner
        for (const CHAR_T* Fixture : { TEXT("blender_smooth.abc"), TEXT("blender_return.abc") })
        {
            const bool      bSphere = FString(Fixture) == TEXT("blender_smooth.abc");
            FAlembicArchive Archive;
            TEST_EXPECT(Archive.Open(GetAlembicFixturePath(Fixture), Error));
            const int32 Object = Archive.FindObject(bSphere ? TEXT("/Ball/Sphere") : TEXT("/Grid/Grid"));
            TArray<FGeometryCacheSourceFrame> Frames;
            for (uint32 Sample = 0; Object >= 0 && Sample < (bSphere ? 3u : 9u); ++Sample)
            {
                TEST_EXPECT(ReadSourceFrame(Archive, Object, Sample, Frames.Emplace(), Error));
            }

            if (Frames.IsEmpty() || Frames[0].NormalIndices.IsEmpty() || Frames[0].UVIndices.IsEmpty())
            {
                TEST_EXPECT(!Frames.IsEmpty() && !Frames[0].NormalIndices.IsEmpty() && !Frames[0].UVIndices.IsEmpty());
                continue;
            }

            FGeometryCacheWelder Smooth;
            for (const FGeometryCacheSourceFrame& Frame : Frames)
            {
                Smooth.AddFrame(Frame);
            }

            TArray<FGeometryCacheSourceFrame> SmoothWelded = Frames;
            for (FGeometryCacheSourceFrame& Frame : SmoothWelded)
            {
                Smooth.Apply(Frame);
            }

            Desc.NumFrames = static_cast<uint32>(Frames.Size());
            const int32 NumCorners = Frames[0].FaceIndices.Size();
            const int32 Expected   = CountWeldedCorners(Frames);
            const FString Name = bSphere ? FString(TEXT("sphere")) : FString(TEXT("grid_plain"));
            TEST_EXPECT(WriteCache(Root, Name, Desc, Frames, Asset, Details, Error) && WriteCache(Root, Name + TEXT("_welded"), Desc, SmoothWelded, WeldedAsset, Details, Error));
            TEST_EXPECT(Reader.OpenAsset(Asset, Error) && WeldedReader.OpenAsset(WeldedAsset, Error) && Reader.GetNumVertices(0) == static_cast<uint32>(NumCorners));
            TEST_EXPECT(WeldedReader.GetNumVertices(0) == static_cast<uint32>(Expected) && (bSphere ? Expected == 70 && CountWeldedCorners(Frames, false) == 61 : Expected == NumCorners));
            for (int32 Index = 0; Index < Frames.Size(); ++Index)
            {
                FGeometryCacheFrame Frame;
                FString             Difference;
                TEST_EXPECT(WeldedReader.ReadFrame(Index, Frame, Error) && MatchesSource(Frames[Index], Frame, false, Difference));
                if (!Difference.IsEmpty())
                {
                    LOG_ERROR("%s frame %d: %s", Fixture, Index, *Difference);
                }
            }
        }
    }

    TEST_SECTION(TEXT("Damaged payloads: another magic, another asset type, a changed frame table, a changed frame, a changed topology and a cut-short payload, and summing a stream in blocks"));
    {
        // A small cache of kept topology, its payload's bytes damaged one way at a time
        FGeometryCacheDesc Desc;
        Desc.NumFrames         = 2;
        Desc.bConstantTopology = true;
        Desc.bVelocities       = true;
        Desc.SlotNames         = { TEXT("Red"), TEXT("Blue") };
        TArray<FGeometryCacheSourceFrame> Frames = { MakeTwoQuads(0.0), MakeTwoQuads(1.0) };
        FString    Asset;
        FJsonValue Details;
        FString    Error;
        TArray<uint8> Payload;
        TEST_CHECK(WriteCache(Root, TEXT("small"), Desc, Frames, Asset, Details, Error) && TestFile::ReadBytes(Root + TEXT("/small.dxgc"), Payload) && Payload.Size() > 200);

        FGeometryCacheReader Reader;
        FGeometryCacheFrame  Frame;
        int32 Counter = 0;
        const auto OpenDamaged = [&](TArray<uint8> Damaged, EAssetType Type = EAssetType::GeometryCache)
        {
            return Reader.OpenAsset(WritePayloadAsset(FString::Printf(TEXT("%s/damaged%d.dxrasset"), *Root, Counter++), ::Move(Damaged), Type), Error);
        };

        TEST_EXPECT(OpenDamaged(Payload) && Reader.ReadFrame(1, Frame, Error) && Frame.Time == 1.0 && !Reader.ReadFrame(2, Frame, Error) && Error.Contains(TEXT("no frame 2")));

        TArray<uint8> Damaged = Payload;
        Damaged[0] ^= 1;
        TEST_EXPECT(!OpenDamaged(Damaged) && Error.Contains(TEXT("DXGC")));
        TEST_EXPECT(!OpenDamaged(Payload, EAssetType::Mesh) && Error.Contains(TEXT("isn't a geometry cache")));

        // The frame table is the payload's last bytes; the first frame's time is its first value
        Damaged = Payload;
        Damaged[Damaged.Size() - 2 * 64] ^= 1;
        TEST_EXPECT(!OpenDamaged(Damaged) && Error.Contains(TEXT("CRC")));

        // The topology starts after the 96-byte header and the slots, padded to 16; the first frame follows it
        uint64 TopologyOffset = 0;
        uint64 FrameOffset    = 0;
        Memory::Memcpy(&TopologyOffset, Payload.Data() + 40, sizeof(TopologyOffset));
        Memory::Memcpy(&FrameOffset, Payload.Data() + Payload.Size() - 2 * 64 + 48, sizeof(FrameOffset));
        Damaged = Payload;
        Damaged[static_cast<int32>(TopologyOffset)] ^= 1;
        TEST_EXPECT(!OpenDamaged(Damaged) && Error.Contains(TEXT("topology doesn't match its CRC")));
        Damaged = Payload;
        Damaged[static_cast<int32>(FrameOffset)] ^= 1;
        TEST_EXPECT(OpenDamaged(Damaged) && !Reader.ReadFrame(0, Frame, Error) && Error.Contains(TEXT("frame 0 doesn't match its CRC")) && Reader.ReadFrame(1, Frame, Error));

        Damaged = Payload;
        Damaged.Resize(Payload.Size() - 1);
        TEST_EXPECT(!OpenDamaged(Damaged) && Error.Contains(TEXT("lie past its")));
        Damaged.Resize(50);
        TEST_EXPECT(!OpenDamaged(Damaged) && Error.Contains(TEXT("too short")));

        // A CRC summed in two blocks is the CRC of the whole
        const uint32 Whole = CRC32::Generate(Payload.Data(), static_cast<uint64>(Payload.Size()));
        const uint32 Split = CRC32::Generate(Payload.Data() + 37, static_cast<uint64>(Payload.Size() - 37), CRC32::Generate(Payload.Data(), 37));
        TEST_EXPECT(Whole == Split && Whole != 0);

        // A chunk read from a file is the file's bytes, with their CRC
        FAssetFileReader AssetReader;
        TArray<uint8>    Chunk;
        TEST_EXPECT(AssetReader.Open(Root + TEXT("/small.dxrasset"), Error) && AssetReader.ReadChunk(AssetChunk::Data, Chunk, Error) && Chunk == Payload && AssetReader.FindChunk(AssetChunk::Data)->CRC == Whole);
        FAssetFileWriter Missing(FGuid(), EAssetType::GeometryCache);
        Missing.SetChunkFile(AssetChunk::Data, Root + TEXT("/nowhere.dxgc"));
        TEST_EXPECT(!Missing.SaveToFile(Root + TEXT("/missing.dxrasset"), Error) && Error.Contains(TEXT("nowhere.dxgc")));
    }

    TEST_SECTION(TEXT("Caches' first passes read ahead of the one written: sources that read on their own several at once, each cache's asset its own frames; the others one at a time (3.27b); and waited for when a cache can't be read, which leaves nothing"));
    {
        const FString Content = Root + TEXT("/Scheduled/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        TSharedPtr<FFrameReads>         Reads          = MakeSharedPtr<FFrameReads>();
        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);
        ModelFactory->RegisterImporter(MakeSharedPtr<FCacheTestImporter>(Reads));
        FAssetImporter Importer(Mounts);
        Importer.RegisterFactory(TextureFactory);
        Importer.RegisterFactory(ModelFactory);

        // Shared sources: never two frames read at once
        TEST_EXPECT(File::CreateDirectoryTree(Root + TEXT("/Scheduled")));
        TArray<uint8> Empty = { 0 };
        for (const CHAR_T* Name : { TEXT("/Scheduled/shared_cachetest.abc"), TEXT("/Scheduled/independent_cachetest.abc"), TEXT("/Scheduled/failing_cachetest.abc") })
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Root + Name);
            TEST_EXPECT(Handle && Handle->Write(Empty.Data(), 1) == 1);
        }

        TEST_EXPECT(Importer.ImportFile(Root + TEXT("/Scheduled/shared_cachetest.abc"), TEXT("/Project/Shared")).Error == EAssetImportError::None && Reads->MostAtOnce.Load() == 1);

        // Independent ones: several read at once, each cache's asset its own polygon's corners
        Reads->MostAtOnce.Store(0);
        Reads->bWait = true;
        TEST_EXPECT(Importer.ImportFile(Root + TEXT("/Scheduled/independent_cachetest.abc"), TEXT("/Project/Independent")).Error == EAssetImportError::None && Reads->MostAtOnce.Load() > 1);
        Reads->bWait = false;
        for (int32 Corners = 3; Corners <= 7; ++Corners)
        {
            FGeometryCacheReader Reader;
            FGeometryCacheFrame  Frame;
            FString              Error;
            const bool bOpened = Reader.OpenAsset(Content + FString::Printf(TEXT("/Independent/GeometryCaches/Poly%d.dxrasset"), Corners), Error) && Reader.GetNumFrames() == 6;
            TEST_EXPECT(bOpened && Reader.GetNumVertices(0) == static_cast<uint32>(Corners) && Reader.ReadFrame(5, Frame, Error) && std::fabs(Frame.Time - 5.0 / 24.0) < 1.0e-9);
        }

        // The second cache fails on its fifth frame while the next ones' first passes read theirs
        const FAssetImportResult Failed = Importer.ImportFile(Root + TEXT("/Scheduled/failing_cachetest.abc"), TEXT("/Project/Failing"));
        TEST_EXPECT(Reads->InFlight.Load() == 0 && Failed.Error == EAssetImportError::ImportFailed && Failed.Message.Contains(TEXT("'Poly4'")) && Failed.Message.Contains(TEXT("it's cut short")));
        TEST_EXPECT(!FPlatformFile::IsDirectory(*(Content + TEXT("/Failing"))));
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
