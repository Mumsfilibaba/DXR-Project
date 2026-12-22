// Refines a cage read from a text file with OpenSubdiv 3.6.1's Far API and writes its last level as JSON, the oracle
// write_opensubdiv_fixtures.js runs; its .cc extension keeps it out of the test build. Build it against OpenSubdiv 3.6.1's
// opensubdiv/far, vtr and sdc sources, for example with MSVC:
//   cl /std:c++17 /O2 /EHsc /D_USE_MATH_DEFINES /I<OpenSubdiv> /Tp opensubdiv_refine.cc <OpenSubdiv>/opensubdiv/{far,vtr,sdc}/*.cpp
#include <opensubdiv/far/topologyDescriptor.h>
#include <opensubdiv/far/primvarRefiner.h>
#include <cstdio>
#include <vector>

using namespace OpenSubdiv;

struct Point { float V[3]; void Clear() { V[0] = V[1] = V[2] = 0; } void AddWithWeight(const Point& S, float W) { V[0] += W * S.V[0]; V[1] += W * S.V[1]; V[2] += W * S.V[2]; } };
struct Coord { float V[2]; void Clear() { V[0] = V[1] = 0; } void AddWithWeight(const Coord& S, float W) { V[0] += W * S.V[0]; V[1] += W * S.V[1]; } };

int main(int argc, char** argv)
{
    FILE* In = fopen(argv[1], "r");
    FILE* Out = fopen(argv[2], "w");
    int Scheme, Boundary, Linear, Triangle, Crease, Levels;
    fscanf(In, "%d %d %d %d %d %d", &Scheme, &Boundary, &Linear, &Triangle, &Crease, &Levels);
    int NumVerts; fscanf(In, "%d", &NumVerts);
    std::vector<Point> Cage(NumVerts);
    for (Point& P : Cage) fscanf(In, "%f %f %f", &P.V[0], &P.V[1], &P.V[2]);
    int NumFaces; fscanf(In, "%d", &NumFaces);
    std::vector<int> Counts(NumFaces), Indices;
    for (int F = 0; F < NumFaces; ++F) { fscanf(In, "%d", &Counts[F]); for (int C = 0; C < Counts[F]; ++C) { int I; fscanf(In, "%d", &I); Indices.push_back(I); } }
    int NumCreases; fscanf(In, "%d", &NumCreases);
    std::vector<int> CreasePairs(NumCreases * 2); std::vector<float> CreaseWeights(NumCreases);
    for (int I = 0; I < NumCreases; ++I) fscanf(In, "%d %d %f", &CreasePairs[I * 2], &CreasePairs[I * 2 + 1], &CreaseWeights[I]);
    int NumCorners; fscanf(In, "%d", &NumCorners);
    std::vector<int> Corners(NumCorners); std::vector<float> CornerWeights(NumCorners);
    for (int I = 0; I < NumCorners; ++I) fscanf(In, "%d %f", &Corners[I], &CornerWeights[I]);
    int NumHoles; fscanf(In, "%d", &NumHoles);
    std::vector<int> Holes(NumHoles);
    for (int& H : Holes) fscanf(In, "%d", &H);
    int NumValues; fscanf(In, "%d", &NumValues);
    std::vector<Coord> Values(NumValues);
    for (Coord& V : Values) fscanf(In, "%f %f", &V.V[0], &V.V[1]);
    std::vector<int> ValueIndices(NumValues ? Indices.size() : 0);
    for (int& I : ValueIndices) fscanf(In, "%d", &I);
    fclose(In);

    Sdc::Options Options;
    Options.SetVtxBoundaryInterpolation((Sdc::Options::VtxBoundaryInterpolation)Boundary);
    Options.SetFVarLinearInterpolation((Sdc::Options::FVarLinearInterpolation)Linear);
    Options.SetTriangleSubdivision((Sdc::Options::TriangleSubdivision)Triangle);
    Options.SetCreasingMethod((Sdc::Options::CreasingMethod)Crease);

    Far::TopologyDescriptor Desc;
    Desc.numVertices = NumVerts;
    Desc.numFaces = NumFaces;
    Desc.numVertsPerFace = Counts.data();
    Desc.vertIndicesPerFace = Indices.data();
    Desc.numCreases = NumCreases;
    Desc.creaseVertexIndexPairs = CreasePairs.data();
    Desc.creaseWeights = CreaseWeights.data();
    Desc.numCorners = NumCorners;
    Desc.cornerVertexIndices = Corners.data();
    Desc.cornerWeights = CornerWeights.data();
    Desc.numHoles = NumHoles;
    Desc.holeIndices = Holes.data();
    Far::TopologyDescriptor::FVarChannel Channel;
    Channel.numValues = NumValues;
    Channel.valueIndices = ValueIndices.data();
    Desc.numFVarChannels = NumValues ? 1 : 0;
    Desc.fvarChannels = &Channel;

    typedef Far::TopologyRefinerFactory<Far::TopologyDescriptor> Factory;
    Far::TopologyRefiner* Refiner = Factory::Create(Desc, Factory::Options((Sdc::SchemeType)Scheme, Options));
    if (!Refiner) { fprintf(Out, "{\"error\":\"create\"}"); fclose(Out); return 1; }
    Far::TopologyRefiner::UniformOptions Uniform(Levels);
    Uniform.fullTopologyInLastLevel = true;
    Refiner->RefineUniform(Uniform);

    Far::PrimvarRefiner Primvars(*Refiner);
    std::vector<Point> Points = Cage;
    std::vector<Coord> UVs = Values;
    for (int Level = 1; Level <= Levels; ++Level)
    {
        std::vector<Point> Next(Refiner->GetLevel(Level).GetNumVertices());
        Point* Src = Points.data(); Point* Dst = Next.data();
        Primvars.Interpolate(Level, Src, Dst);
        Points.swap(Next);
        if (NumValues)
        {
            std::vector<Coord> NextUVs(Refiner->GetLevel(Level).GetNumFVarValues(0));
            Coord* SrcUV = UVs.data(); Coord* DstUV = NextUVs.data();
            Primvars.InterpolateFaceVarying(Level, SrcUV, DstUV, 0);
            UVs.swap(NextUVs);
        }
    }

    const Far::TopologyLevel& Last = Refiner->GetLevel(Levels);
    fprintf(Out, "{\"points\":[");
    for (size_t I = 0; I < Points.size(); ++I) fprintf(Out, "%s[%.9g,%.9g,%.9g]", I ? "," : "", Points[I].V[0], Points[I].V[1], Points[I].V[2]);
    fprintf(Out, "],\"counts\":[");
    for (int F = 0; F < Last.GetNumFaces(); ++F) fprintf(Out, "%s%d", F ? "," : "", Last.GetFaceVertices(F).size());
    fprintf(Out, "],\"indices\":[");
    bool First = true;
    for (int F = 0; F < Last.GetNumFaces(); ++F) { Far::ConstIndexArray V = Last.GetFaceVertices(F); for (int C = 0; C < V.size(); ++C) { fprintf(Out, "%s%d", First ? "" : ",", V[C]); First = false; } }
    fprintf(Out, "],\"holes\":[");
    First = true;
    for (int F = 0; F < Last.GetNumFaces(); ++F) if (Last.IsFaceHole(F)) { fprintf(Out, "%s%d", First ? "" : ",", F); First = false; }
    fprintf(Out, "]");
    if (NumValues)
    {
        fprintf(Out, ",\"uvs\":[");
        First = true;
        for (int F = 0; F < Last.GetNumFaces(); ++F) { Far::ConstIndexArray V = Last.GetFaceFVarValues(F, 0); for (int C = 0; C < V.size(); ++C) { fprintf(Out, "%s[%.9g,%.9g]", First ? "" : ",", UVs[V[C]].V[0], UVs[V[C]].V[1]); First = false; } }
        fprintf(Out, "]");
    }

    fprintf(Out, "}");
    fclose(Out);
    delete Refiner;
    return 0;
}
