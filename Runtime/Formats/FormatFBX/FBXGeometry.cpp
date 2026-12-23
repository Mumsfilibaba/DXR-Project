#include "Core/Math/Math.h"
#include "FormatFBX/FBXScene.h"

// FBX's geometry as the FBX SDK lays it out: a mesh's control points, its polygons as one list of control points with each polygon's last
// written as its bitwise complement, its edges as the polygon vertex each starts from, and its layer elements, each a mapping (what it
// gives values to), a reference (direct, or indices into the values) and the values; shapes as moved control points; lines as runs of
// points; and NURBS curves and surfaces as weighted control points and knots

// A layer element's values, the indices into them and their weights by the element's node name, and the components a value has
struct FFBXElementLayout
{
    const CHAR_T* Type;
    const CHAR_T* Values;
    const CHAR_T* Indices;
    const CHAR_T* Weights;
    int32         NumComponents;
};

static constexpr FFBXElementLayout ELEMENT_LAYOUTS[] =
{
    { TEXT("LayerElementNormal"),          TEXT("Normals"),         TEXT("NormalsIndex"),   TEXT("NormalsW"),   3 },
    { TEXT("LayerElementBinormal"),        TEXT("Binormals"),       TEXT("BinormalsIndex"), TEXT("BinormalsW"), 3 },
    { TEXT("LayerElementTangent"),         TEXT("Tangents"),        TEXT("TangentsIndex"),  TEXT("TangentsW"),  3 },
    { TEXT("LayerElementUV"),              TEXT("UV"),              TEXT("UVIndex"),        nullptr,            2 },
    { TEXT("LayerElementColor"),           TEXT("Colors"),          TEXT("ColorIndex"),     nullptr,            4 },
    { TEXT("LayerElementMaterial"),        TEXT("Materials"),       nullptr,                nullptr,            1 },
    { TEXT("LayerElementSmoothing"),       TEXT("Smoothing"),       nullptr,                nullptr,            1 },
    { TEXT("LayerElementEdgeCrease"),      TEXT("EdgeCrease"),      nullptr,                nullptr,            1 },
    { TEXT("LayerElementVertexCrease"),    TEXT("VertexCrease"),    nullptr,                nullptr,            1 },
    { TEXT("LayerElementVisibility"),      TEXT("Visibility"),      nullptr,                nullptr,            1 },
    { TEXT("LayerElementHole"),            TEXT("Hole"),            nullptr,                nullptr,            1 },
    { TEXT("LayerElementPolygonGroup"),    TEXT("PolygonGroup"),    nullptr,                nullptr,            1 },
    { TEXT("LayerElementTexture"),         TEXT("TextureId"),       TEXT("TextureIdIndex"), nullptr,            1 },
};

// The nodes of a layer element that describe it rather than hold its values
static constexpr const CHAR_T* ELEMENT_META_NODES[] = { TEXT("Version"), TEXT("Name"), TEXT("MappingInformationType"), TEXT("ReferenceInformationType"), TEXT("BlendMode"), TEXT("TextureAlpha") };

static EFBXMapping ParseMapping(const FString& Text)
{
    if (Text == TEXT("ByPolygonVertex"))
    {
        return EFBXMapping::ByPolygonVertex;
    }

    if (Text == TEXT("ByVertice") || Text == TEXT("ByVertex") || Text == TEXT("ByControlPoint"))
    {
        return EFBXMapping::ByControlPoint;
    }

    if (Text == TEXT("ByPolygon"))
    {
        return EFBXMapping::ByPolygon;
    }

    if (Text == TEXT("ByEdge"))
    {
        return EFBXMapping::ByEdge;
    }

    return Text == TEXT("AllSame") ? EFBXMapping::AllSame : EFBXMapping::None;
}

static const CHAR_T* GetMappingName(EFBXMapping Mapping)
{
    static constexpr const CHAR_T* Names[] = { TEXT("no mapping"), TEXT("polygon vertex"), TEXT("control point"), TEXT("polygon"), TEXT("edge"), TEXT("everything alike") };
    return Names[static_cast<int32>(Mapping)];
}

static int32 CountItems(const FFBXMesh& Mesh, EFBXMapping Mapping)
{
    switch (Mapping)
    {
        case EFBXMapping::ByPolygonVertex: return Mesh.PolygonVertices.Size();
        case EFBXMapping::ByControlPoint:  return Mesh.Points.Size() / 3;
        case EFBXMapping::ByPolygon:       return Math::Max(Mesh.PolygonStarts.Size() - 1, 0);
        case EFBXMapping::ByEdge:          return Mesh.Edges.Size();
        default:                           return 1;
    }
}

// The polygon a polygon vertex belongs to, found among the polygons' starts
static int32 FindPolygon(const FFBXMesh& Mesh, int32 PolygonVertex)
{
    int32 Low  = 0;
    int32 High = Mesh.PolygonStarts.Size() - 2;
    while (Low < High)
    {
        const int32 Middle = (Low + High + 1) / 2;
        if (Mesh.PolygonStarts[Middle] <= PolygonVertex)
        {
            Low = Middle;
        }
        else
        {
            High = Middle - 1;
        }
    }

    return Low;
}

bool FFBXScene::ResolveElement(const FFBXMesh& Mesh, const FFBXLayerElement& Element, EFBXMapping Target, TArray<double>& OutValues, FString& OutError)
{
    OutValues.Clear();
    const int32 NumItems  = CountItems(Mesh, Target);
    const int32 NumValues = Element.Values.Size() / Element.NumComponents;
    const bool  bReaches  = Element.Mapping == Target || Element.Mapping == EFBXMapping::AllSame ||
                            (Target == EFBXMapping::ByPolygonVertex && (Element.Mapping == EFBXMapping::ByControlPoint || Element.Mapping == EFBXMapping::ByPolygon));
    if (!bReaches)
    {
        OutError = FString::Printf(TEXT("a %s given by %s can't give values by %s"), *Element.Type, GetMappingName(Element.Mapping), GetMappingName(Target));
        return false;
    }

    // The element's own item for each target item, then its value through the indices for IndexToDirect; an index of -1 gives zeros
    const int32 NumSource = CountItems(Mesh, Element.Mapping);
    OutValues.Reset(NumItems * Element.NumComponents, 0.0);
    for (int32 Item = 0; Item < NumItems; ++Item)
    {
        int32 Source = Item;
        if (Element.Mapping == EFBXMapping::AllSame)
        {
            Source = 0;
        }
        else if (Element.Mapping == EFBXMapping::ByControlPoint && Target == EFBXMapping::ByPolygonVertex)
        {
            Source = Mesh.PolygonVertices[Item];
        }
        else if (Element.Mapping == EFBXMapping::ByPolygon && Target == EFBXMapping::ByPolygonVertex)
        {
            Source = FindPolygon(Mesh, Item);
        }

        const bool bIndexed = Element.Reference == EFBXReference::IndexToDirect;
        if (bIndexed ? Source >= Element.Indices.Size() : Source >= NumValues)
        {
            OutError = FString::Printf(TEXT("a %s by %s has %d %s for %d items"), *Element.Type, GetMappingName(Element.Mapping), bIndexed ? Element.Indices.Size() : NumValues,
                                       bIndexed ? TEXT("indices") : TEXT("values"), NumSource);
            return false;
        }

        const int32 Value = bIndexed ? Element.Indices[Source] : Source;
        for (int32 Component = 0; Component < Element.NumComponents && Value >= 0; ++Component)
        {
            OutValues[Item * Element.NumComponents + Component] = Element.Values[Value * Element.NumComponents + Component];
        }
    }

    return true;
}

void FFBXScene::GetEdgePoints(const FFBXMesh& Mesh, int32 Edge, int32& OutFirst, int32& OutSecond)
{
    const int32 Vertex  = Mesh.Edges[Edge];
    const int32 Polygon = FindPolygon(Mesh, Vertex);
    const int32 Next    = Vertex + 1 < Mesh.PolygonStarts[Polygon + 1] ? Vertex + 1 : Mesh.PolygonStarts[Polygon];
    OutFirst  = Mesh.PolygonVertices[Vertex];
    OutSecond = Mesh.PolygonVertices[Next];
}

bool FFBXScene::ReadDoubles(int32 Node, const CHAR_T* Name, TArray<double>& OutValues) const
{
    OutValues.Clear();
    const int32 Child = Node >= 0 ? Document->FindChild(Node, Name) : -1;
    if (Child < 0)
    {
        return false;
    }

    // An array property, or version 6's list of numbers
    const FFBXNode& Data = Document->GetNode(Child);
    if (Data.NumProperties == 1 && Document->GetArray(Document->GetProperty(Data, 0), OutValues))
    {
        return true;
    }

    for (int32 Index = 0; Index < Data.NumProperties; ++Index)
    {
        OutValues.Add(Document->GetNumber(Document->GetProperty(Data, Index)));
    }

    return true;
}

bool FFBXScene::ReadInts(int32 Node, const CHAR_T* Name, TArray<int32>& OutValues) const
{
    OutValues.Clear();
    const int32 Child = Node >= 0 ? Document->FindChild(Node, Name) : -1;
    if (Child < 0)
    {
        return false;
    }

    const FFBXNode& Data = Document->GetNode(Child);
    if (Data.NumProperties == 1 && Document->GetArray(Document->GetProperty(Data, 0), OutValues))
    {
        return true;
    }

    for (int32 Index = 0; Index < Data.NumProperties; ++Index)
    {
        OutValues.Add(static_cast<int32>(Document->GetInteger(Document->GetProperty(Data, Index))));
    }

    return true;
}

FString FFBXScene::ReadText(int32 Node, const CHAR_T* Name, int32 Index) const
{
    const int32 Child = Node >= 0 ? Document->FindChild(Node, Name) : -1;
    return Child >= 0 && Index < Document->GetNode(Child).NumProperties ? Document->GetString(Document->GetProperty(Document->GetNode(Child), Index)) : FString();
}

bool FFBXScene::ReadMesh(int32 Geometry, FFBXMesh& OutMesh, FString& OutError, const TArray<FString>* Elements) const
{
    OutMesh = FFBXMesh();
    const FFBXObject& Object = Objects[Geometry];
    const int32       Node   = Object.Node;
    ReadDoubles(Node, TEXT("Vertices"), OutMesh.Points);
    if (OutMesh.Points.Size() % 3 != 0)
    {
        OutError = FString::Printf(TEXT("the mesh '%s' has %d numbers for its control points, which aren't threes"), *Object.Name, OutMesh.Points.Size());
        return false;
    }

    // A polygon's last vertex is written as its bitwise complement; vertices after the last such end close one more polygon
    TArray<int32> Polygons;
    ReadInts(Node, TEXT("PolygonVertexIndex"), Polygons);
    const int32 NumPoints = OutMesh.Points.Size() / 3;
    OutMesh.PolygonVertices.Reserve(Polygons.Size());
    OutMesh.PolygonStarts.Add(0);
    for (int32 Index = 0; Index < Polygons.Size(); ++Index)
    {
        const bool  bEnd  = Polygons[Index] < 0;
        const int32 Point = bEnd ? ~Polygons[Index] : Polygons[Index];
        if (Point >= NumPoints)
        {
            OutError = FString::Printf(TEXT("the mesh '%s' has polygon vertex %d at control point %d, past its %d control points"), *Object.Name, Index, Point, NumPoints);
            return false;
        }

        OutMesh.PolygonVertices.Add(Point);
        if (bEnd || Index + 1 == Polygons.Size())
        {
            OutMesh.PolygonStarts.Add(Index + 1);
        }
    }

    Polygons.Reset();
    for (int32 Child = Node >= 0 ? Document->GetNode(Node).FirstChild : -1; Child >= 0; Child = Document->GetNode(Child).NextSibling)
    {
        const FFBXNode& ChildNode = Document->GetNode(Child);
        if (ChildNode.Name == TEXT("Layer"))
        {
            FFBXLayer& Layer = OutMesh.Layers.Emplace();
            Layer.Index = ChildNode.NumProperties > 0 ? static_cast<int32>(Document->GetInteger(Document->GetProperty(ChildNode, 0))) : 0;
            for (int32 Entry = ChildNode.FirstChild; Entry >= 0; Entry = Document->GetNode(Entry).NextSibling)
            {
                if (Document->GetNode(Entry).Name == TEXT("LayerElement"))
                {
                    FFBXLayerEntry& Element = Layer.Elements.Emplace();
                    Element.Type       = ReadText(Entry, TEXT("Type"), 0);
                    const int32 Typed  = Document->FindChild(Entry, TEXT("TypedIndex"));
                    Element.TypedIndex = Typed >= 0 && Document->GetNode(Typed).NumProperties > 0 ? static_cast<int32>(Document->GetInteger(Document->GetProperty(Document->GetNode(Typed), 0))) : 0;
                }
            }

            continue;
        }

        if (!ChildNode.Name.StartsWith(TEXT("LayerElement")) || (Elements && !Elements->Contains(ChildNode.Name)))
        {
            continue;
        }

        FFBXLayerElement& Element = OutMesh.Elements.Emplace();
        Element.Type       = ChildNode.Name;
        Element.TypedIndex = ChildNode.NumProperties > 0 ? static_cast<int32>(Document->GetInteger(Document->GetProperty(ChildNode, 0))) : 0;
        Element.Name       = ReadText(Child, TEXT("Name"), 0);
        Element.Mapping    = ParseMapping(ReadText(Child, TEXT("MappingInformationType"), 0));
        Element.Reference  = ReadText(Child, TEXT("ReferenceInformationType"), 0) == TEXT("Direct") ? EFBXReference::Direct : EFBXReference::IndexToDirect;

        // A known element's values, or else an unknown one's first node of numbers
        const FFBXElementLayout* Layout = nullptr;
        for (const FFBXElementLayout& Candidate : ELEMENT_LAYOUTS)
        {
            Layout = ChildNode.Name == Candidate.Type ? &Candidate : Layout;
        }

        if (Layout)
        {
            Element.NumComponents = Layout->NumComponents;
            ReadDoubles(Child, Layout->Values, Element.Values);
            if (Layout->Indices)
            {
                ReadInts(Child, Layout->Indices, Element.Indices);
            }

            if (Layout->Weights)
            {
                ReadDoubles(Child, Layout->Weights, Element.Weights);
            }
        }
        else
        {
            for (int32 Data = ChildNode.FirstChild; Data >= 0 && Element.Values.IsEmpty(); Data = Document->GetNode(Data).NextSibling)
            {
                bool bMeta = false;
                for (const CHAR_T* Meta : ELEMENT_META_NODES)
                {
                    bMeta = bMeta || Document->GetNode(Data).Name == Meta;
                }

                if (!bMeta)
                {
                    ReadDoubles(Child, *Document->GetNode(Data).Name, Element.Values);
                }
            }
        }

        // An IndexToDirect element without indices reads its values directly, as Blender reads it
        if (Element.Reference == EFBXReference::IndexToDirect && Element.Indices.IsEmpty())
        {
            Element.Reference = EFBXReference::Direct;
        }

        const int32 NumValues = Element.Values.Size() / Element.NumComponents;
        if (Element.Values.Size() % Element.NumComponents != 0)
        {
            OutMesh.UnreadElements.Add(FString::Printf(TEXT("a %s whose %d numbers aren't values of %d"), *Element.Type, Element.Values.Size(), Element.NumComponents));
            OutMesh.Elements.Pop();
            continue;
        }

        if (!Element.Weights.IsEmpty() && Element.Weights.Size() != NumValues)
        {
            OutMesh.UnreadElements.Add(FString::Printf(TEXT("the weights of a %s, %d for its %d values"), *Element.Type, Element.Weights.Size(), NumValues));
            Element.Weights.Clear();
        }

        for (int32 Index = 0; Index < Element.Indices.Size(); ++Index)
        {
            if (Element.Indices[Index] < -1 || Element.Indices[Index] >= NumValues)
            {
                OutMesh.UnreadElements.Add(FString::Printf(TEXT("a %s whose index %d is %d, past its %d values"), *Element.Type, Index, Element.Indices[Index], NumValues));
                OutMesh.Elements.Pop();
                break;
            }
        }
    }

    // The edges, where every element is read or one that is maps by edge
    bool bEdges = !Elements;
    for (const FFBXLayerElement& Element : OutMesh.Elements)
    {
        bEdges = bEdges || Element.Mapping == EFBXMapping::ByEdge;
    }

    if (bEdges)
    {
        ReadInts(Node, TEXT("Edges"), OutMesh.Edges);
    }

    for (int32 Index = 0; Index < OutMesh.Edges.Size(); ++Index)
    {
        if (OutMesh.Edges[Index] < 0 || OutMesh.Edges[Index] >= OutMesh.PolygonVertices.Size())
        {
            OutMesh.UnreadElements.Add(FString::Printf(TEXT("edge %d at polygon vertex %d, past its %d"), Index, OutMesh.Edges[Index], OutMesh.PolygonVertices.Size()));
            OutMesh.Edges.Clear();
        }
    }

    // What's given by edge goes with the edges
    for (int32 Index = OutMesh.Elements.Size() - 1; Index >= 0 && bEdges && OutMesh.Edges.IsEmpty(); --Index)
    {
        if (OutMesh.Elements[Index].Mapping == EFBXMapping::ByEdge)
        {
            OutMesh.Elements.RemoveAt(Index);
        }
    }

    return true;
}

bool FFBXScene::ReadShape(int32 Geometry, FFBXShape& OutShape, FString& OutError) const
{
    OutShape = FFBXShape();
    const FFBXObject& Object = Objects[Geometry];
    ReadInts(Object.Node, TEXT("Indexes"), OutShape.Indices);
    ReadDoubles(Object.Node, TEXT("Vertices"), OutShape.Offsets);
    ReadDoubles(Object.Node, TEXT("Normals"), OutShape.Normals);
    if (OutShape.Offsets.Size() != OutShape.Indices.Size() * 3 || (!OutShape.Normals.IsEmpty() && OutShape.Normals.Size() != OutShape.Indices.Size() * 3))
    {
        OutError = FString::Printf(TEXT("the shape '%s' moves %d control points with %d numbers and %d of normals"), *Object.Name, OutShape.Indices.Size(), OutShape.Offsets.Size(), OutShape.Normals.Size());
        return false;
    }

    return true;
}

bool FFBXScene::ReadLine(int32 Geometry, FFBXLine& OutLine, FString& OutError) const
{
    OutLine = FFBXLine();
    const FFBXObject& Object = Objects[Geometry];
    TArray<int32> Raw;
    ReadDoubles(Object.Node, TEXT("Points"), OutLine.Points);
    ReadInts(Object.Node, TEXT("PointsIndex"), Raw);
    if (OutLine.Points.Size() % 3 != 0)
    {
        OutError = FString::Printf(TEXT("the line '%s' has %d numbers for its points, which aren't threes"), *Object.Name, OutLine.Points.Size());
        return false;
    }

    const int32 NumPoints = OutLine.Points.Size() / 3;
    OutLine.RunStarts.Add(0);
    for (int32 Index = 0; Index < Raw.Size(); ++Index)
    {
        const bool  bEnd  = Raw[Index] < 0;
        const int32 Point = bEnd ? ~Raw[Index] : Raw[Index];
        if (Point >= NumPoints)
        {
            OutError = FString::Printf(TEXT("the line '%s' uses point %d of its %d"), *Object.Name, Point, NumPoints);
            return false;
        }

        OutLine.PointIndices.Add(Point);
        if (bEnd || Index + 1 == Raw.Size())
        {
            OutLine.RunStarts.Add(Index + 1);
        }
    }

    return true;
}

bool FFBXScene::ReadNurbsCurve(int32 Geometry, FFBXNurbsCurve& OutCurve, FString& OutError) const
{
    OutCurve = FFBXNurbsCurve();
    const FFBXObject& Object = Objects[Geometry];
    TArray<int32> Number;
    OutCurve.Order     = ReadInts(Object.Node, TEXT("Order"), Number) && !Number.IsEmpty() ? Number[0] : OutCurve.Order;
    OutCurve.Dimension = ReadInts(Object.Node, TEXT("Dimension"), Number) && !Number.IsEmpty() ? Number[0] : OutCurve.Dimension;
    OutCurve.bRational = ReadInts(Object.Node, TEXT("Rational"), Number) && !Number.IsEmpty() && Number[0] != 0;
    OutCurve.Form      = ReadText(Object.Node, TEXT("Form"), 0);
    ReadDoubles(Object.Node, TEXT("Points"), OutCurve.Points);
    ReadDoubles(Object.Node, TEXT("KnotVector"), OutCurve.Knots);
    const int32 NumPoints = OutCurve.Points.Size() / 4;
    if (OutCurve.Points.Size() % 4 != 0 || OutCurve.Order < 1 || NumPoints < OutCurve.Order || OutCurve.Knots.Size() < NumPoints + OutCurve.Order)
    {
        OutError = FString::Printf(TEXT("the curve '%s' of order %d has %d numbers for its points and %d knots"), *Object.Name, OutCurve.Order, OutCurve.Points.Size(), OutCurve.Knots.Size());
        return false;
    }

    return true;
}

bool FFBXScene::ReadNurbsSurface(int32 Geometry, FFBXNurbsSurface& OutSurface, FString& OutError) const
{
    OutSurface = FFBXNurbsSurface();
    const FFBXObject& Object = Objects[Geometry];
    TArray<int32> Pair;
    if ((ReadInts(Object.Node, TEXT("NurbsSurfaceOrder"), Pair) || ReadInts(Object.Node, TEXT("NurbsOrder"), Pair)) && Pair.Size() >= 2)
    {
        OutSurface.OrderU = Pair[0];
        OutSurface.OrderV = Pair[1];
    }

    if (ReadInts(Object.Node, TEXT("Dimensions"), Pair) && Pair.Size() >= 2)
    {
        OutSurface.CountU = Pair[0];
        OutSurface.CountV = Pair[1];
    }

    if (ReadInts(Object.Node, TEXT("Step"), Pair) && Pair.Size() >= 2)
    {
        OutSurface.StepU = Pair[0];
        OutSurface.StepV = Pair[1];
    }

    OutSurface.FormU        = ReadText(Object.Node, TEXT("Form"), 0);
    OutSurface.FormV        = ReadText(Object.Node, TEXT("Form"), 1);
    OutSurface.bFlipNormals = ReadInts(Object.Node, TEXT("FlipNormals"), Pair) && !Pair.IsEmpty() && Pair[0] != 0;
    ReadDoubles(Object.Node, TEXT("Points"), OutSurface.Points);
    ReadDoubles(Object.Node, TEXT("KnotVectorU"), OutSurface.KnotsU);
    ReadDoubles(Object.Node, TEXT("KnotVectorV"), OutSurface.KnotsV);
    if (OutSurface.CountU < OutSurface.OrderU || OutSurface.CountV < OutSurface.OrderV || OutSurface.OrderU < 1 || OutSurface.OrderV < 1 ||
        OutSurface.Points.Size() / 4 != static_cast<int64>(OutSurface.CountU) * OutSurface.CountV || OutSurface.Points.Size() % 4 != 0 ||
        OutSurface.KnotsU.Size() < static_cast<int64>(OutSurface.CountU) + OutSurface.OrderU || OutSurface.KnotsV.Size() < static_cast<int64>(OutSurface.CountV) + OutSurface.OrderV)
    {
        OutError = FString::Printf(TEXT("the surface '%s' of %d by %d points of order %d by %d has %d numbers for its points and %d and %d knots"), *Object.Name, OutSurface.CountU, OutSurface.CountV,
                                   OutSurface.OrderU, OutSurface.OrderV, OutSurface.Points.Size(), OutSurface.KnotsU.Size(), OutSurface.KnotsV.Size());
        return false;
    }

    return true;
}
