#include "SubdivisionTests.h"

#include <Core/Containers/Map.h>
#include <Core/Geometry/Subdivision.h>
#include <Core/Json/Json.h>
#include <Core/Misc/Paths.h>

#include "TestCommon/TestMacros.h"
#include "TestCommon/TestMath.h"

#include <algorithm>
#include <cmath>

// Cages refined by Blender's Subdivision modifier, which refines with OpenSubdiv (write_subdivision_fixtures.py), and by OpenSubdiv itself
// for what Blender can't author (write_opensubdiv_fixtures.js), refined again here and compared vertex by vertex, face by face and UV by
// UV, matched by position since each numbers its vertices its own way

static constexpr double POSITION_TOLERANCE = 1e-5;
static constexpr double UV_TOLERANCE       = 1e-5;

static FString GetSubdivisionFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Core/Core-Tests/Fixtures/Subdivision/") + Name;
}

// Blender hands OpenSubdiv an edge or vertex crease c as the sharpness 10 c²
static float CreaseToSharpness(double Crease)
{
    return static_cast<float>(Crease * Crease * 10.0);
}

template<typename EnumType>
static bool ParseOption(const FString& Name, const CHAR_T* const* Names, int32 NumNames, EnumType& OutValue)
{
    for (int32 Index = 0; Index < NumNames; ++Index)
    {
        if (Name == Names[Index])
        {
            OutValue = static_cast<EnumType>(Index);
            return true;
        }
    }

    return false;
}

static void ReadInts(const FJsonValue& Array, TArray<int32>& OutValues)
{
    OutValues.Resize(Array.Num());
    for (int32 Index = 0; Index < Array.Num(); ++Index)
    {
        OutValues[Index] = static_cast<int32>(Array[Index].GetInt64Or(-1));
    }
}

static void ReadVectors(const FJsonValue& Array, int32 NumComponents, TArray<double>& OutValues)
{
    OutValues.Resize(Array.Num() * NumComponents);
    for (int32 Index = 0; Index < Array.Num(); ++Index)
    {
        for (int32 Component = 0; Component < NumComponents; ++Component)
        {
            OutValues[Index * NumComponents + Component] = Array[Index][Component].GetDoubleOr(0.0);
        }
    }
}

// For each of Blender's points the refined point at its position, or -1, found among the refined points sorted along x
static double MatchPoints(const TArray<float>& Points, const TArray<double>& Expected, TArray<int32>& OutMatches)
{
    const int32 NumPoints = Points.Size() / 3;
    TArray<int32> Order;
    Order.Resize(NumPoints);
    for (int32 Index = 0; Index < NumPoints; ++Index)
    {
        Order[Index] = Index;
    }

    std::sort(Order.Data(), Order.Data() + NumPoints, [&](int32 Left, int32 Right) { return Points[Left * 3] < Points[Right * 3]; });

    double MaxError = 0.0;
    OutMatches.Reset(Expected.Size() / 3, -1);
    for (int32 Point = 0; Point < Expected.Size() / 3; ++Point)
    {
        const double* Target = &Expected[Point * 3];
        const int32*  Lower  = std::lower_bound(Order.Data(), Order.Data() + NumPoints, Target[0] - 1e-3, [&](int32 Index, double X) { return Points[Index * 3] < X; });
        double Best = 1e-3;
        for (const int32* Candidate = Lower; Candidate < Order.Data() + NumPoints && Points[*Candidate * 3] <= Target[0] + 1e-3; ++Candidate)
        {
            const float* Position = &Points[*Candidate * 3];
            const double Distance = std::sqrt((Position[0] - Target[0]) * (Position[0] - Target[0]) + (Position[1] - Target[1]) * (Position[1] - Target[1]) + (Position[2] - Target[2]) * (Position[2] - Target[2]));
            if (Distance < Best)
            {
                Best = Distance;
                OutMatches[Point] = *Candidate;
            }
        }

        MaxError = std::max(MaxError, OutMatches[Point] >= 0 ? Best : 1.0);
    }

    return MaxError;
}

// A face as its corners from the lowest-numbered one on, keeping their order, so the same face reads the same from any first corner
static FString MakeFaceKey(const int32* Corners, int32 Count)
{
    int32 First = 0;
    for (int32 Index = 1; Index < Count; ++Index)
    {
        First = Corners[Index] < Corners[First] ? Index : First;
    }

    FString Key;
    for (int32 Index = 0; Index < Count; ++Index)
    {
        Key += FString::Printf(TEXT("%d,"), Corners[(First + Index) % Count]);
    }

    return Key;
}

// Holes and no boundary interpolation leave every vertex where it was and only take faces out of the surface: the ones under each hole,
// and with no boundary interpolation those at a boundary vertex. So a case without them still gives the expected points
static bool CompareCase(const FJsonValue& Case, const TArray<int32>& Holes, bool bNoBoundary, FString& OutDifference)
{
    static const CHAR_T* const Schemes[]    = { TEXT("CatmullClark"), TEXT("Loop"), TEXT("Bilinear") };
    static const CHAR_T* const Boundaries[] = { TEXT("None"), TEXT("EdgeOnly"), TEXT("EdgeAndCorner") };
    static const CHAR_T* const Linear[]     = { TEXT("None"), TEXT("CornersOnly"), TEXT("CornersPlus1"), TEXT("CornersPlus2"), TEXT("Boundaries"), TEXT("All") };
    static const CHAR_T* const Triangles[]  = { TEXT("CatmullClark"), TEXT("Smooth") };
    static const CHAR_T* const Creasing[]   = { TEXT("Uniform"), TEXT("Chaikin") };

    const FJsonValue*   TriangleRule = Case.Find(TEXT("triangleRule"));
    const FJsonValue*   CreaseMethod = Case.Find(TEXT("creaseMethod"));
    FSubdivisionOptions Options;
    if (!ParseOption(Case.Find(TEXT("scheme"))->GetStringOr(TEXT("")), Schemes, 3, Options.Scheme) ||
        !ParseOption(Case.Find(TEXT("boundary"))->GetStringOr(TEXT("")), Boundaries, 3, Options.Boundary) ||
        !ParseOption(Case.Find(TEXT("faceVaryingLinear"))->GetStringOr(TEXT("")), Linear, 6, Options.FaceVaryingLinear) ||
        (TriangleRule && !ParseOption(TriangleRule->GetStringOr(TEXT("")), Triangles, 2, Options.TriangleRule)) ||
        (CreaseMethod && !ParseOption(CreaseMethod->GetStringOr(TEXT("")), Creasing, 2, Options.CreaseMethod)))
    {
        OutDifference = TEXT("unknown options");
        return false;
    }

    if (bNoBoundary)
    {
        Options.Boundary = ESubdivisionBoundary::None;
    }

    TArray<double> CagePoints;
    ReadVectors(*Case.Find(TEXT("points")), 3, CagePoints);

    FSubdivisionCage Cage;
    Cage.NumVertices = CagePoints.Size() / 3;
    ReadInts(*Case.Find(TEXT("counts")), Cage.FaceVertexCounts);
    ReadInts(*Case.Find(TEXT("indices")), Cage.FaceVertexIndices);
    Cage.Holes = Holes;
    if (const FJsonValue* CageHoles = Case.Find(TEXT("holes")))
    {
        TArray<int32> Authored;
        ReadInts(*CageHoles, Authored);
        Cage.Holes.Append(Authored);
    }

    TArray<bool> ExpectedHoles;
    ExpectedHoles.Reset(Cage.FaceVertexCounts.Size(), false);
    for (int32 Hole : Cage.Holes)
    {
        ExpectedHoles[Hole] = true;
    }

    if (bNoBoundary)
    {
        TMap<uint64, int32> EdgeUses;
        for (int32 Face = 0, Start = 0; Face < Cage.FaceVertexCounts.Size(); Start += Cage.FaceVertexCounts[Face], ++Face)
        {
            for (int32 Corner = 0; Corner < Cage.FaceVertexCounts[Face]; ++Corner)
            {
                const int32 A = Cage.FaceVertexIndices[Start + Corner];
                const int32 B = Cage.FaceVertexIndices[Start + (Corner + 1) % Cage.FaceVertexCounts[Face]];
                ++EdgeUses.FindOrAdd((static_cast<uint64>(std::min(A, B)) << 32) | static_cast<uint32>(std::max(A, B)));
            }
        }

        TArray<bool> BoundaryVertices;
        BoundaryVertices.Reset(Cage.NumVertices, false);
        for (const TPair<const uint64&, int32&>& Use : EdgeUses)
        {
            if (Use.Second == 1)
            {
                BoundaryVertices[static_cast<int32>(Use.First >> 32)] = true;
                BoundaryVertices[static_cast<int32>(Use.First & 0xFFFFFFFFu)] = true;
            }
        }

        for (int32 Face = 0, Start = 0; Face < Cage.FaceVertexCounts.Size(); Start += Cage.FaceVertexCounts[Face], ++Face)
        {
            for (int32 Corner = 0; Corner < Cage.FaceVertexCounts[Face]; ++Corner)
            {
                ExpectedHoles[Face] = ExpectedHoles[Face] || BoundaryVertices[Cage.FaceVertexIndices[Start + Corner]];
            }
        }
    }

    // Blender's cases hold its creases, OpenSubdiv's the sharpness itself
    const FJsonValue* EdgeCreases = Case.Find(TEXT("edgeCreases"));
    const FJsonValue& Edges       = EdgeCreases ? *EdgeCreases : *Case.Find(TEXT("edgeSharpness"));
    for (int32 Index = 0; Index < Edges.Num(); ++Index)
    {
        const double Value = Edges[Index][2].GetDoubleOr(0.0);
        Cage.CreaseEdges.Add(static_cast<int32>(Edges[Index][0].GetInt64Or(-1)));
        Cage.CreaseEdges.Add(static_cast<int32>(Edges[Index][1].GetInt64Or(-1)));
        Cage.CreaseSharpnesses.Add(EdgeCreases ? CreaseToSharpness(Value) : static_cast<float>(Value));
    }

    const FJsonValue* VertexCreases = Case.Find(TEXT("vertexCreases"));
    const FJsonValue& Vertices      = VertexCreases ? *VertexCreases : *Case.Find(TEXT("vertexSharpness"));
    for (int32 Index = 0; Index < Vertices.Num(); ++Index)
    {
        const double Value = Vertices[Index][1].GetDoubleOr(0.0);
        Cage.Corners.Add(static_cast<int32>(Vertices[Index][0].GetInt64Or(-1)));
        Cage.CornerSharpnesses.Add(VertexCreases ? CreaseToSharpness(Value) : static_cast<float>(Value));
    }

    FString Error;
    FSubdivisionRefiner Refiner;
    if (!Refiner.Create(Cage, Options, Error))
    {
        OutDifference = Error;
        return false;
    }

    const FJsonValue* UVIndices = Case.Find(TEXT("uvIndices"));
    TArray<double> UVValues;
    if (UVIndices)
    {
        TArray<int32> Indices;
        ReadInts(*UVIndices, Indices);
        ReadVectors(*Case.Find(TEXT("uvValues")), 2, UVValues);
        if (Refiner.AddFaceVaryingChannel(Indices, UVValues.Size() / 2, Error) != 0)
        {
            OutDifference = Error;
            return false;
        }
    }

    if (!Refiner.Refine(static_cast<int32>(Case.Find(TEXT("levels"))->GetInt64Or(0)), Error))
    {
        OutDifference = Error;
        return false;
    }

    TArray<float> SourcePoints;
    SourcePoints.Resize(CagePoints.Size());
    for (int32 Index = 0; Index < CagePoints.Size(); ++Index)
    {
        SourcePoints[Index] = static_cast<float>(CagePoints[Index]);
    }

    TArray<float> Points;
    Refiner.InterpolateVertex(SourcePoints.Data(), 3, Points);

    const FJsonValue& Result = *Case.Find(TEXT("result"));
    TArray<double> ExpectedPoints;
    TArray<int32>  ExpectedCounts;
    TArray<int32>  ExpectedIndices;
    ReadVectors(*Result.Find(TEXT("points")), 3, ExpectedPoints);
    ReadInts(*Result.Find(TEXT("counts")), ExpectedCounts);
    ReadInts(*Result.Find(TEXT("indices")), ExpectedIndices);
    if (Points.Size() != ExpectedPoints.Size() || Refiner.GetNumFaces() != ExpectedCounts.Size())
    {
        OutDifference = FString::Printf(TEXT("%d points and %d faces where the oracle has %d and %d"), Points.Size() / 3, Refiner.GetNumFaces(), ExpectedPoints.Size() / 3, ExpectedCounts.Size());
        return false;
    }

    TArray<int32> Matches;
    const double PositionError = MatchPoints(Points, ExpectedPoints, Matches);
    if (PositionError > POSITION_TOLERANCE)
    {
        int32 Worst = 0;
        for (int32 Index = 0; Index < Matches.Size(); ++Index)
        {
            Worst = Matches[Index] < 0 ? Index : Worst;
        }

        OutDifference = FString::Printf(TEXT("a point is %g away from the oracle's, such as its point %d at (%g, %g, %g)"), PositionError, Worst, ExpectedPoints[Worst * 3], ExpectedPoints[Worst * 3 + 1], ExpectedPoints[Worst * 3 + 2]);
        return false;
    }

    // The oracle's faces in the refined numbering, each with its corners' UVs, and OpenSubdiv's which are holes
    TMap<FString, int32> ExpectedFaces;
    TArray<int32>  ExpectedStarts;
    TArray<double> ExpectedUVs;
    if (UVIndices)
    {
        ReadVectors(*Result.Find(TEXT("uvs")), 2, ExpectedUVs);
    }

    TArray<bool> ExpectedFaceHoles;
    if (const FJsonValue* ResultHoles = Result.Find(TEXT("holes")))
    {
        TArray<int32> Faces;
        ReadInts(*ResultHoles, Faces);
        ExpectedFaceHoles.Reset(ExpectedCounts.Size(), false);
        for (int32 Face : Faces)
        {
            ExpectedFaceHoles[Face] = true;
        }
    }

    TArray<int32> Corners;
    for (int32 Face = 0, Start = 0; Face < ExpectedCounts.Size(); Start += ExpectedCounts[Face], ++Face)
    {
        Corners.Resize(ExpectedCounts[Face]);
        for (int32 Corner = 0; Corner < ExpectedCounts[Face]; ++Corner)
        {
            Corners[Corner] = Matches[ExpectedIndices[Start + Corner]];
        }

        ExpectedFaces.Add(MakeFaceKey(Corners.Data(), Corners.Size()), Face);
        ExpectedStarts.Add(Start);
    }

    TArray<float> UVs;
    if (UVIndices)
    {
        TArray<float> SourceUVs;
        SourceUVs.Resize(UVValues.Size());
        for (int32 Index = 0; Index < UVValues.Size(); ++Index)
        {
            SourceUVs[Index] = static_cast<float>(UVValues[Index]);
        }

        Refiner.InterpolateFaceVarying(0, SourceUVs.Data(), 2, UVs);
    }

    double UVError = 0.0;
    const TArray<int32>& Counts  = Refiner.GetFaceVertexCounts();
    const TArray<int32>& Indices = Refiner.GetFaceVertexIndices();
    for (int32 Face = 0, Start = 0; Face < Counts.Size(); Start += Counts[Face], ++Face)
    {
        const int32* Found = ExpectedFaces.Find(MakeFaceKey(&Indices[Start], Counts[Face]));
        if (!Found)
        {
            OutDifference = FString::Printf(TEXT("face %d isn't one of the oracle's"), Face);
            return false;
        }

        const bool bExpectedHole = ExpectedFaceHoles.IsEmpty() ? ExpectedHoles[Refiner.GetBaseFaces()[Face]] : ExpectedFaceHoles[*Found];
        if (Refiner.IsHole(Face) != bExpectedHole)
        {
            OutDifference = FString::Printf(TEXT("face %d, from cage face %d, %s a hole"), Face, Refiner.GetBaseFaces()[Face], Refiner.IsHole(Face) ? TEXT("is") : TEXT("isn't"));
            return false;
        }

        for (int32 Corner = 0; UVIndices && Corner < Counts[Face]; ++Corner)
        {
            // The oracle's corner at the same refined vertex
            const int32 ExpectedStart  = ExpectedStarts[*Found];
            int32       ExpectedCorner = -1;
            for (int32 Other = 0; Other < Counts[Face]; ++Other)
            {
                ExpectedCorner = Matches[ExpectedIndices[ExpectedStart + Other]] == Indices[Start + Corner] ? ExpectedStart + Other : ExpectedCorner;
            }

            const int32 Value = Refiner.GetFaceVaryingIndices(0)[Start + Corner];
            if (ExpectedCorner < 0)
            {
                OutDifference = FString::Printf(TEXT("corner %d of face %d isn't one of the oracle's"), Corner, Face);
                return false;
            }

            UVError = std::max(UVError, TestMath::GetDifference(UVs[Value * 2], ExpectedUVs[ExpectedCorner * 2]));
            UVError = std::max(UVError, TestMath::GetDifference(UVs[Value * 2 + 1], ExpectedUVs[ExpectedCorner * 2 + 1]));
        }
    }

    if (UVError > UV_TOLERANCE)
    {
        OutDifference = FString::Printf(TEXT("a UV is %g away from the oracle's"), UVError);
        return false;
    }

    return true;
}

// Triangles around one vertex, the first, whose rim closes
static FSubdivisionCage MakeFan(int32 NumTriangles)
{
    FSubdivisionCage Cage;
    Cage.NumVertices = NumTriangles + 1;
    Cage.FaceVertexCounts.Reset(NumTriangles, 3);
    Cage.FaceVertexIndices.Reserve(NumTriangles * 3);
    for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
    {
        Cage.FaceVertexIndices.Append({ 0, Triangle + 1, (Triangle + 1) % NumTriangles + 1 });
    }

    return Cage;
}

// Triangles that all have the edge between the first two vertices
static FSubdivisionCage MakeBook(int32 NumTriangles)
{
    FSubdivisionCage Cage;
    Cage.NumVertices = NumTriangles + 2;
    Cage.FaceVertexCounts.Reset(NumTriangles, 3);
    Cage.FaceVertexIndices.Reserve(NumTriangles * 3);
    for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
    {
        Cage.FaceVertexIndices.Append({ 0, 1, Triangle + 2 });
    }

    return Cage;
}

bool Subdivision_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Cages refined as Blender's Subdivision modifier refines them with OpenSubdiv"));
    {
        FJsonValue Fixtures;
        if (!Json::LoadFromFile(GetSubdivisionFixturePath(TEXT("subdivision_blender.json")), Fixtures) || !Fixtures.Find(TEXT("cases")))
        {
            LOG_ERROR("subdivision_blender.json couldn't be read");
            return false;
        }

        const FJsonValue& Cases = *Fixtures.Find(TEXT("cases"));
        TEST_EXPECT(Cases.Num() == 54);
        for (int32 Index = 0; Index < Cases.Num(); ++Index)
        {
            FString Difference;
            const bool bMatches = CompareCase(Cases[Index], TArray<int32>(), false, Difference);
            if (!bMatches)
            {
                LOG_ERROR("%s: %s", *Cases[Index].Find(TEXT("name"))->GetStringOr(TEXT("")), *Difference);
            }

            TEST_EXPECT(bMatches);
        }
    }

    TEST_SECTION(TEXT("Loop, Chaikin creases, the smooth triangle rule, holes and no boundary interpolation as OpenSubdiv itself refines them"));
    {
        FJsonValue Fixtures;
        TEST_EXPECT(Json::LoadFromFile(GetSubdivisionFixturePath(TEXT("subdivision_opensubdiv.json")), Fixtures));
        const FJsonValue* Cases = Fixtures.Find(TEXT("cases"));
        TEST_EXPECT(Cases && Cases->Num() == 53);
        for (int32 Index = 0; Cases && Index < Cases->Num(); ++Index)
        {
            FString Difference;
            const bool bMatches = CompareCase((*Cases)[Index], TArray<int32>(), false, Difference);
            if (!bMatches)
            {
                LOG_ERROR("%s: %s", *(*Cases)[Index].Find(TEXT("name"))->GetStringOr(TEXT("")), *Difference);
            }

            TEST_EXPECT(bMatches);
        }
    }

    TEST_SECTION(TEXT("Holes and no boundary interpolation take faces out of the surface and leave the points where they were"));
    {
        FJsonValue Fixtures;
        TEST_CHECK(Json::LoadFromFile(GetSubdivisionFixturePath(TEXT("subdivision_blender.json")), Fixtures) && Fixtures.Find(TEXT("cases")));
        const FJsonValue& Cases = *Fixtures.Find(TEXT("cases"));
        const TArray<int32> GridHoles  = { 4, 5 };
        const TArray<int32> CubeHoles  = { 1 };
        const TArray<int32> TowerHoles = { 6 };
        int32               NumCompared = 0;
        for (int32 Index = 0; Index < Cases.Num(); ++Index)
        {
            const FString Name = Cases[Index].Find(TEXT("name"))->GetStringOr(TEXT(""));
            FString Difference;
            if (Name == TEXT("grid_EdgeOnly") || Name == TEXT("tower_EdgeOnly") || Name == TEXT("grid_regions_CornersPlus1_EdgeOnly") || Name == TEXT("grid_regions_None_EdgeOnly"))
            {
                const bool bMatches = CompareCase(Cases[Index], Name.StartsWith(TEXT("tower")) ? TowerHoles : GridHoles, true, Difference);
                if (!bMatches)
                {
                    LOG_ERROR("%s without boundary interpolation: %s", *Name, *Difference);
                }

                TEST_EXPECT(bMatches);
                ++NumCompared;
            }
            else if (Name == TEXT("cube_creases") || Name == TEXT("cube_island_uvs_CornersOnly") || Name == TEXT("grid_EdgeAndCorner"))
            {
                const bool bMatches = CompareCase(Cases[Index], Name.StartsWith(TEXT("grid")) ? GridHoles : CubeHoles, false, Difference);
                if (!bMatches)
                {
                    LOG_ERROR("%s with holes: %s", *Name, *Difference);
                }

                TEST_EXPECT(bMatches);
                ++NumCompared;
            }
        }

        TEST_EXPECT(NumCompared == 7);
    }

    TEST_SECTION(TEXT("Cages the schemes can't refine are refused"));
    {
        FString Error;
        FSubdivisionRefiner Refiner;
        FSubdivisionCage Cage;
        Cage.NumVertices       = 5;
        Cage.FaceVertexCounts  = { 4, 2 };
        Cage.FaceVertexIndices = { 0, 1, 2, 3, 3, 4 };
        TEST_EXPECT(!Refiner.Create(Cage, FSubdivisionOptions(), Error) && Error.Contains(TEXT("fewer than three")));

        Cage.FaceVertexCounts  = { 4, 3 };
        Cage.FaceVertexIndices = { 0, 1, 2, 3, 0, 3, 4 };
        FSubdivisionOptions Loop;
        Loop.Scheme = ESubdivisionScheme::Loop;
        TEST_EXPECT(!Refiner.Create(Cage, Loop, Error) && Error.Contains(TEXT("Loop")));

        Cage.FaceVertexIndices = { 0, 1, 2, 3, 0, 3, 5 };
        TEST_EXPECT(!Refiner.Create(Cage, FSubdivisionOptions(), Error) && Error.Contains(TEXT("indexes vertex 5")));

        Cage.FaceVertexIndices = { 0, 1, 2, 3, 0, 3, 4 };
        Cage.CreaseEdges       = { 0, 2, 0, 1 };
        Cage.CreaseSharpnesses = { 2.0f, 1.5f };
        TEST_EXPECT(Refiner.Create(Cage, FSubdivisionOptions(), Error) && Refiner.GetWarnings().Size() == 1 && Refiner.GetWarnings()[0].Contains(TEXT("vertex 0 to vertex 2")));
        TEST_EXPECT(Refiner.AddFaceVaryingChannel({ 0, 1, 2, 3, 0, 3 }, 4, Error) < 0);
        TEST_EXPECT(Refiner.AddFaceVaryingChannel({ 0, 1, 2, 3, 0, 3, 4 }, 4, Error) < 0 && Error.Contains(TEXT("value 4 of 4")));

        // Counts whose sum is four in 32 bits
        FSubdivisionCage Wrapping;
        Wrapping.NumVertices       = 4;
        Wrapping.FaceVertexIndices = { 0, 1, 2, 3 };
        Wrapping.FaceVertexCounts.Reset(65537, 65535);
        Wrapping.FaceVertexCounts.Add(5);
        TEST_EXPECT(!Refiner.Create(Wrapping, FSubdivisionOptions(), Error) && Error.Contains(TEXT("4294967300 vertices")));
    }

    TEST_SECTION(TEXT("As many faces around a vertex and along an edge, corners in a face and faces in a level as there's room for, and no more"));
    {
        FString             Error;
        FSubdivisionRefiner Refiner;
        TEST_EXPECT(Refiner.Create(MakeFan(65535), FSubdivisionOptions(), Error));
        TEST_EXPECT(!Refiner.Create(MakeFan(65536), FSubdivisionOptions(), Error) && Error.Contains(TEXT("65536 faces or edges")));

        FSubdivisionCage Polygon;
        Polygon.NumVertices      = 65536;
        Polygon.FaceVertexCounts = { 65536 };
        TEST_EXPECT(!Refiner.Create(Polygon, FSubdivisionOptions(), Error) && Error.Contains(TEXT("more than the 65535")));
        Polygon.FaceVertexCounts = { 65535 };
        TEST_EXPECT(!Refiner.Create(Polygon, FSubdivisionOptions(), Error) && Error.Contains(TEXT("but 0 vertex indices")));

        // A vertex of a great many faces has weights that still add up to one
        const FSubdivisionCage Fan = MakeFan(50000);
        TArray<float> Points;
        for (int32 Vertex = 0; Vertex < Fan.NumVertices; ++Vertex)
        {
            Points.Append({ 1000.0f, 0.0f, 0.0f });
        }

        TArray<float> Refined;
        TEST_EXPECT(Refiner.Create(Fan, FSubdivisionOptions(), Error) && Refiner.Refine(1, Error));
        Refiner.InterpolateVertex(Points.Data(), 3, Refined);
        bool bStay = Refined.Size() == Refiner.GetNumVertices() * 3;
        for (int32 Index = 0; Index < Refined.Size(); Index += 3)
        {
            bStay = bStay && std::fabs(Refined[Index] - 1000.0f) < 0.01f && Refined[Index + 1] == 0.0f && Refined[Index + 2] == 0.0f;
        }

        TEST_EXPECT(bStay);

        // The vertex that splits an edge has two faces for each along it, or three under Loop, and a refusal leaves the levels before it
        FSubdivisionOptions Loop;
        Loop.Scheme = ESubdivisionScheme::Loop;
        TEST_EXPECT(Refiner.Create(MakeBook(32767), FSubdivisionOptions(), Error) && Refiner.Refine(1, Error) && Refiner.GetNumFaces() == 32767 * 3);
        TEST_EXPECT(Refiner.Create(MakeBook(32768), FSubdivisionOptions(), Error) && !Refiner.Refine(2, Error) && Error.Contains(TEXT("32768 faces along it, more than the 32767")));
        TEST_EXPECT(Refiner.GetNumLevels() == 1 && Refiner.GetNumFaces() == 32768 && Refiner.GetFaceVertexCounts().Size() == 32768 && Refiner.GetBaseFaces().Size() == 32768);
        TEST_EXPECT(Refiner.Create(MakeBook(21845), Loop, Error) && Refiner.Refine(1, Error) && Refiner.GetNumFaces() == 21845 * 4);
        TEST_EXPECT(Refiner.Create(MakeBook(21846), Loop, Error) && !Refiner.Refine(1, Error) && Error.Contains(TEXT("21846 faces along it, more than the 21845")));

        // 131,072 quads: the fourth level has room, and the fifth and sixth don't. The sixth has 2^31 face corners
        TEST_EXPECT(FSubdivisionRefiner::FitsNextLevel(8388608, 16777216, 8388608, 33554432, true));
        TEST_EXPECT(!FSubdivisionRefiner::FitsNextLevel(33554432, 67108864, 33554432, 134217728, true));
        TEST_EXPECT(!FSubdivisionRefiner::FitsNextLevel(134217728, 268435456, 134217728, 536870912, true));
        TEST_EXPECT(FSubdivisionRefiner::FitsNextLevel(3, 0, 0, 134217727, true) && !FSubdivisionRefiner::FitsNextLevel(4, 0, 0, 134217727, true));
        TEST_EXPECT(FSubdivisionRefiner::FitsNextLevel(1, 2, 44739242, 0, false) && !FSubdivisionRefiner::FitsNextLevel(1, 7, 44739242, 0, false));
        TEST_EXPECT(!FSubdivisionRefiner::FitsNextLevel(3, 0, 134217727, 134217727, true) && FSubdivisionRefiner::FitsNextLevel(3, 4, 44739242, 0, false));
    }

    TEST_SECTION(TEXT("Points no face has are carried along, the last ones too"));
    {
        FSubdivisionCage Cage;
        Cage.NumVertices       = 6;
        Cage.FaceVertexCounts  = { 4 };
        Cage.FaceVertexIndices = { 0, 1, 2, 3 };

        FString             Error;
        FSubdivisionRefiner Refiner;
        const TArray<float> Points = { 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f, 5.0f, 6.0f, 7.0f, 8.0f };
        TArray<float>       Refined;
        TEST_EXPECT(Refiner.Create(Cage, FSubdivisionOptions(), Error) && Refiner.AddFaceVaryingChannel({ 0, 1, 2, 3 }, 4, Error) == 0 && Refiner.Refine(2, Error));
        Refiner.InterpolateVertex(Points.Data(), 2, Refined);
        TEST_EXPECT(Refiner.GetNumFaces() == 16 && Refined.Size() == Refiner.GetNumVertices() * 2 && Refined[8] == 5.0f && Refined[9] == 6.0f && Refined[10] == 7.0f && Refined[11] == 8.0f);
        Refiner.InterpolateFaceVarying(0, Points.Data(), 2, Refined);
        TEST_EXPECT(Refined.Size() == Refiner.GetNumFaceVaryingValues(0) * 2);
    }

    TEST_END();
}
