#include "FormatMaterialX/MaterialXInternal.h"

// Document::upgradeVersion of MaterialX 1.39.4's Version.cpp (Apache 2.0, Copyright Contributors to the MaterialX Project, see
// LICENSE-MaterialX.md), step by step from 1.22 to 1.39: the walks follow the tree as it changes the way MaterialX's do, and where
// MaterialX would throw the read fails

class FMaterialXUpgrader
{
public:
    explicit FMaterialXUpgrader(FMaterialXDocument& InDocument)
        : Document(InDocument)
        , Root(InDocument.GetRoot())
    {
    }

    bool Upgrade()
    {
        int32 Major = 0;
        int32 Minor = 0;
        Root.GetVersionIntegers(Major, Minor);
        if (Major > 1 || (Major == 1 && Minor >= 39))
        {
            return true;
        }

        if (Major == 1 && Minor == 22)
        {
            UpgradeFrom122();
            Minor = 23;
        }

        if (Major == 1 && Minor == 23)
        {
            UpgradeFrom123();
            Minor = 24;
        }

        if (Major == 1 && Minor == 24)
        {
            UpgradeFrom124();
            Minor = 25;
        }

        if (Major == 1 && Minor == 25)
        {
            if (!UpgradeFrom125())
            {
                return false;
            }

            Minor = 26;
        }

        if (Major == 1 && Minor == 26)
        {
            UpgradeFrom126();
            Minor = 34;
        }

        if (Major == 1 && Minor == 34)
        {
            UpgradeFrom134();
            Minor = 35;
        }

        if (Major == 1 && Minor == 35)
        {
            if (!UpgradeFrom135())
            {
                return false;
            }

            Minor = 36;
        }

        if (Major == 1 && Minor == 36)
        {
            if (!UpgradeFrom136())
            {
                return false;
            }

            Minor = 37;
        }

        if (Major == 1 && Minor == 37)
        {
            if (!UpgradeFrom137())
            {
                return false;
            }

            Minor = 38;
        }

        if (Major == 1 && Minor == 38)
        {
            if (!UpgradeFrom138())
            {
                return false;
            }

            Minor = 39;
        }

        if (Major == 1 && Minor == 39)
        {
            Root.SetAttribute(TEXT("version"), TEXT("1.39"));
        }

        return true;
    }

    NODISCARD FORCEINLINE const FString& GetError() const
    {
        return Error;
    }

private:
    bool Fail(const FString& Message)
    {
        if (Error.IsEmpty())
        {
            Error = Message;
        }

        return false;
    }

    bool Rename(FMaterialXElement* Element, const FString& Name)
    {
        return Element->SetName(Name) || Fail(TEXT("Element name is not unique at the given scope: ") + Name);
    }

    FMaterialXElement* AddChild(FMaterialXElement* Parent, EMaterialXElementClass Class, const FString& Name)
    {
        FMaterialXElement* Child = Parent->AddChildOfClass(Class, Name);
        if (!Child)
        {
            Fail(TEXT("Child name is not unique: ") + Name);
        }

        return Child;
    }

    FMaterialXElement* AddInput(FMaterialXElement* Element, const FString& Name, const FString& Type = FString(TEXT("color3")))
    {
        FMaterialXElement* Input = AddChild(Element, EMaterialXElementClass::Input, Name);
        if (Input)
        {
            Input->SetAttribute(TEXT("type"), Type);
        }

        return Input;
    }

    FMaterialXElement* AddOutput(FMaterialXElement* Element, const FString& Name, const FString& Type)
    {
        FMaterialXElement* Output = AddChild(Element, EMaterialXElementClass::Output, Name);
        if (Output)
        {
            Output->SetAttribute(TEXT("type"), Type);
        }

        return Output;
    }

    FMaterialXElement* AddNode(FMaterialXElement* Graph, const FString& Category, const FString& Name, const FString& Type)
    {
        if (!Graph || !Graph->IsGraphElement())
        {
            Fail(TEXT("A node to upgrade isn't inside a graph"));
            return nullptr;
        }

        FMaterialXElement* Node = AddChild(Graph, EMaterialXElementClass::Node, Name);
        if (Node)
        {
            Node->SetCategory(Category);
            Node->SetAttribute(TEXT("type"), Type);
        }

        return Node;
    }

    // InterfaceElement::setInputValue: an input added with an empty type when there's none, then typed and given the value
    FMaterialXElement* SetInputValue(FMaterialXElement* Node, const FString& Name, const FString& Value, const FString& Type)
    {
        FMaterialXElement* Input = Node->GetInput(Name);
        if (!Input)
        {
            Input = AddInput(Node, Name, FString());
        }

        if (Input)
        {
            Input->SetAttribute(TEXT("type"), Type);
            Input->SetAttribute(TEXT("value"), Value);
        }

        return Input;
    }

    static void RemoveInput(FMaterialXElement* Node, const FString& Name)
    {
        if (Node->GetInput(Name))
        {
            const FString InputName = Name;
            Node->RemoveChild(InputName);
        }
    }

    static FMaterialXElement* GetConnectedNodeOfInput(const FMaterialXElement* Node, const FString& Name)
    {
        const FMaterialXElement* Input = Node->GetInput(Name);
        return Input ? Input->GetConnectedNode() : nullptr;
    }

    bool CopyInputWithBindings(FMaterialXElement* SourceNode, const FString& SourceName, FMaterialXElement* DestinationNode, const FString& DestinationName)
    {
        const FMaterialXElement* Source = SourceNode->GetInput(SourceName);
        if (!Source)
        {
            return true;
        }

        FMaterialXElement* Destination = DestinationNode->GetInput(DestinationName);
        if (!Destination)
        {
            Destination = AddInput(DestinationNode, DestinationName, Source->GetType());
            if (!Destination)
            {
                return false;
            }
        }

        Destination->CopyContentFrom(*Source);
        return true;
    }

    // The node definition of a legacy shaderref: by its nodedef, or matched by its node, type, target and version
    FMaterialXElement* GetShaderNodeDef(const FMaterialXElement* ShaderRef) const
    {
        if (ShaderRef->HasAttribute(TEXT("nodedef")))
        {
            const FString& NodeDefString = ShaderRef->GetAttribute(TEXT("nodedef"));
            FMaterialXElement* Child = Root.GetChildOfClass(EMaterialXElementClass::NodeDef, ShaderRef->GetQualifiedName(NodeDefString));
            return Child ? Child : Root.GetChildOfClass(EMaterialXElementClass::NodeDef, NodeDefString);
        }

        if (ShaderRef->HasAttribute(TEXT("node")))
        {
            const FString& NodeString = ShaderRef->GetAttribute(TEXT("node"));
            const FString& Type       = ShaderRef->GetAttribute(TEXT("type"));
            TArray<FMaterialXElement*> NodeDefs = Document.GetMatchingNodeDefs(ShaderRef->GetQualifiedName(NodeString));
            NodeDefs.Append(Document.GetMatchingNodeDefs(NodeString));
            for (FMaterialXElement* NodeDef : NodeDefs)
            {
                if (FMaterialXStrings::TargetStringsMatch(NodeDef->GetAttribute(TEXT("target")), ShaderRef->GetAttribute(TEXT("target")))
                    && NodeDef->IsVersionCompatible(ShaderRef->GetAttribute(TEXT("version"))) && (Type.IsEmpty() || NodeDef->GetType() == Type))
                {
                    return NodeDef;
                }
            }
        }

        return nullptr;
    }

    // Document::getGeomPropValue taken as whether a value comes out: the last geometric property of the name in a geominfo applying to
    // every geometry, and whether its value reads as its type
    bool HasGeomPropValue(const FString& Name) const
    {
        bool bHasValue = false;
        for (const FMaterialXElement* GeomInfo : Root.GetChildrenOfClass(EMaterialXElementClass::GeomInfo))
        {
            const FString ActiveGeom = GeomInfo->HasAttribute(TEXT("geom")) ? GeomInfo->GetActiveGeomPrefix() + GeomInfo->GetAttribute(TEXT("geom")) : FString();
            if (!FMaterialXStrings::GeomStringsMatch(TEXT("/"), ActiveGeom))
            {
                continue;
            }

            if (const FMaterialXElement* GeomProp = GeomInfo->GetChildOfClass(EMaterialXElementClass::GeomProp, Name))
            {
                double Number = 0.0;
                bHasValue = GeomProp->HasValue() && FMaterialXStrings::ParseValue(GeomProp->GetValueString(), GeomProp->GetType(), Number);
            }
        }

        return bHasValue;
    }

    static TArray<FMaterialXElement*> GetChildPointers(const FMaterialXElement* Element)
    {
        TArray<FMaterialXElement*> Children;
        for (const TUniquePtr<FMaterialXElement>& Child : Element->GetChildren())
        {
            Children.Add(Child.Get());
        }

        return Children;
    }

    // std::set<std::string>'s order and uniqueness
    static void SortUnique(TArray<FString>& Strings)
    {
        Algorithm::Sort(Strings, [](const FString& A, const FString& B)
        {
            for (int32 Index = 0; Index < A.Length() && Index < B.Length(); ++Index)
            {
                if (A[Index] != B[Index])
                {
                    return static_cast<uint32>(A[Index]) < static_cast<uint32>(B[Index]);
                }
            }

            return A.Length() < B.Length();
        });

        TArray<FString> Unique;
        for (const FString& String : Strings)
        {
            if (Unique.IsEmpty() || Unique.Last() != String)
            {
                Unique.Add(String);
            }
        }

        Strings = ::Move(Unique);
    }

    void UpgradeFrom122()
    {
        for (FMaterialXTreeWalk Walk(&Root); FMaterialXElement* Element = Walk.Get(); Walk.Next())
        {
            if (Element->GetAttribute(TEXT("type")) == TEXT("vector"))
            {
                Element->SetAttribute(TEXT("type"), TEXT("vector3"));
            }
        }
    }

    void UpgradeFrom123()
    {
        for (FMaterialXTreeWalk Walk(&Root); FMaterialXElement* Element = Walk.Get(); Walk.Next())
        {
            if (Element->GetCategory() == TEXT("shader") && Element->HasAttribute(TEXT("shadername")))
            {
                Element->SetAttribute(TEXT("node"), Element->GetAttribute(TEXT("shadername")));
                Element->RemoveAttribute(TEXT("shadername"));
            }

            // MaterialX looks the assign elements up at the document for every element; the document comes first and converts them all
            for (FMaterialXElement* Assign : Root.GetAllChildren(TEXT("assign")))
            {
                Element->ChangeChildCategory(Assign, TEXT("materialassign"));
            }
        }
    }

    void UpgradeFrom124()
    {
        for (FMaterialXTreeWalk Walk(&Root); FMaterialXElement* Element = Walk.Get(); Walk.Next())
        {
            if (Element->GetClass() == EMaterialXElementClass::Input && Element->HasAttribute(TEXT("graphname")))
            {
                Element->SetAttribute(TEXT("opgraph"), Element->GetAttribute(TEXT("graphname")));
                Element->RemoveAttribute(TEXT("graphname"));
            }
        }
    }

    bool UpgradeFrom125()
    {
        for (FMaterialXTreeWalk Walk(&Root); FMaterialXElement* Element = Walk.Get(); Walk.Next())
        {
            if (Element->GetCategory() == TEXT("constant"))
            {
                FMaterialXElement* Color = Element->GetChild(TEXT("color"));
                if (Color && !Rename(Color, TEXT("value")))
                {
                    return false;
                }
            }
        }

        return true;
    }

    void UpgradeFrom126()
    {
        for (FMaterialXTreeWalk Walk(&Root); FMaterialXElement* Element = Walk.Get(); Walk.Next())
        {
            for (FMaterialXElement* Child : GetChildPointers(Element))
            {
                const FString& Category = Child->GetCategory();
                if (Category == TEXT("opgraph"))
                {
                    Element->ChangeChildCategory(Child, TEXT("nodegraph"));
                }
                else if (Category == TEXT("shader"))
                {
                    FMaterialXElement* NodeDef = Element->ChangeChildCategory(Child, TEXT("nodedef"));
                    if (!NodeDef)
                    {
                        continue;
                    }

                    if (NodeDef->HasAttribute(TEXT("shadertype")))
                    {
                        NodeDef->SetAttribute(TEXT("type"), TEXT("surfaceshader"));
                    }

                    if (NodeDef->HasAttribute(TEXT("shaderprogram")))
                    {
                        NodeDef->SetAttribute(TEXT("node"), NodeDef->GetAttribute(TEXT("shaderprogram")));
                    }
                }
                else if (Category == TEXT("shaderref"))
                {
                    if (Child->HasAttribute(TEXT("shadertype")))
                    {
                        Child->SetAttribute(TEXT("type"), TEXT("surfaceshader"));
                        Child->RemoveAttribute(TEXT("shadertype"));
                    }
                }
                else if (Category == TEXT("parameter") && Child->GetAttribute(TEXT("type")) == TEXT("opgraphnode"))
                {
                    if (Element->GetClass() == EMaterialXElementClass::Node)
                    {
                        FMaterialXElement* Input = Element->ChangeChildCategory(Child, TEXT("input"));
                        if (!Input)
                        {
                            continue;
                        }

                        Input->SetAttribute(TEXT("nodename"), Input->GetAttribute(TEXT("value")));
                        Input->RemoveAttribute(TEXT("value"));
                        const FMaterialXElement* Connected = Input->GetConnectedNode();
                        Input->SetAttribute(TEXT("type"), Connected ? Connected->GetType() : FString(TEXT("color3")));
                    }
                    else if (Element->GetClass() == EMaterialXElementClass::Output)
                    {
                        if (Child->GetName() == TEXT("in"))
                        {
                            Element->SetAttribute(TEXT("nodename"), Child->GetAttribute(TEXT("value")));
                        }

                        const FString ChildName = Child->GetName();
                        Element->RemoveChild(ChildName);
                    }
                }
            }
        }

        // Node definition names for shaderrefs that don't find theirs
        for (FMaterialXElement* Material : Root.GetAllChildren(TEXT("material")))
        {
            for (FMaterialXElement* ShaderRef : Material->GetAllChildren(TEXT("shaderref")))
            {
                if (!GetShaderNodeDef(ShaderRef))
                {
                    if (const FMaterialXElement* NodeDef = Root.GetChildOfClass(EMaterialXElementClass::NodeDef, ShaderRef->GetName()))
                    {
                        ShaderRef->SetAttribute(TEXT("nodedef"), NodeDef->GetName());
                        ShaderRef->SetAttribute(TEXT("node"), NodeDef->GetAttribute(TEXT("node")));
                    }
                }
            }
        }

        // Connections on node definition inputs moved to bindinputs on the shaderrefs using them
        const TArray<FMaterialXElement*> Materials = Root.GetAllChildren(TEXT("material"));
        for (FMaterialXElement* NodeDef : Root.GetChildrenOfClass(EMaterialXElementClass::NodeDef))
        {
            for (FMaterialXElement* Input : NodeDef->GetActiveInputs())
            {
                if (!Input->HasAttribute(TEXT("opgraph")) || !Input->HasAttribute(TEXT("graphoutput")))
                {
                    continue;
                }

                for (FMaterialXElement* Material : Materials)
                {
                    for (FMaterialXElement* ShaderRef : Material->GetAllChildren(TEXT("shaderref")))
                    {
                        if (GetShaderNodeDef(ShaderRef) == NodeDef && !ShaderRef->GetChild(Input->GetName()))
                        {
                            FMaterialXElement* BindInput = ShaderRef->AddChildOfCategory(TEXT("bindinput"), Input->GetName());
                            BindInput->SetAttribute(TEXT("type"), Input->GetType());
                            BindInput->SetAttribute(TEXT("nodegraph"), Input->GetAttribute(TEXT("opgraph")));
                            BindInput->SetAttribute(TEXT("output"), Input->GetAttribute(TEXT("graphoutput")));
                        }
                    }
                }

                Input->RemoveAttribute(TEXT("opgraph"));
                Input->RemoveAttribute(TEXT("graphoutput"));
            }
        }

        // UDIM assignments combined into a UDIM set
        for (FMaterialXElement* GeomInfo : Root.GetChildrenOfClass(EMaterialXElementClass::GeomInfo))
        {
            for (FMaterialXElement* GeomAttr : GeomInfo->GetAllChildren(TEXT("geomattr")))
            {
                GeomInfo->ChangeChildCategory(GeomAttr, TEXT("geomprop"));
            }
        }

        if (HasGeomPropValue(TEXT("udim")) && !HasGeomPropValue(TEXT("udimset")))
        {
            TArray<FString> UDIMs;
            for (const FMaterialXElement* GeomInfo : Root.GetChildrenOfClass(EMaterialXElementClass::GeomInfo))
            {
                for (const FMaterialXElement* GeomProp : GeomInfo->GetChildrenOfClass(EMaterialXElementClass::GeomProp))
                {
                    if (GeomProp->GetName() == TEXT("udim"))
                    {
                        UDIMs.Add(GeomProp->GetValueString());
                    }
                }
            }

            SortUnique(UDIMs);

            FMaterialXElement* SetInfo = Root.AddChildOfClass(EMaterialXElementClass::GeomInfo, FString());
            SetInfo->SetAttribute(TEXT("geom"), TEXT("/"));
            FMaterialXElement* SetProp = SetInfo->AddChildOfClass(EMaterialXElementClass::GeomProp, TEXT("udimset"));
            SetProp->SetAttribute(TEXT("type"), TEXT("stringarray"));
            SetProp->SetAttribute(TEXT("value"), FMaterialXStrings::Join(UDIMs, TEXT(", ")));
        }
    }

    void UpgradeFrom134()
    {
        for (FMaterialXTreeWalk Walk(&Root); FMaterialXElement* Element = Walk.Get(); Walk.Next())
        {
            if (Element->GetAttribute(TEXT("type")) == TEXT("matrix"))
            {
                Element->SetAttribute(TEXT("type"), TEXT("matrix44"));
            }

            if (Element->HasAttribute(TEXT("default")) && !Element->HasAttribute(TEXT("value")))
            {
                Element->SetAttribute(TEXT("value"), Element->GetAttribute(TEXT("default")));
                Element->RemoveAttribute(TEXT("default"));
            }

            if (Element->GetClass() == EMaterialXElementClass::MaterialAssign)
            {
                Element->SetAttribute(TEXT("material"), Element->GetName());
            }
        }
    }

    bool UpgradeFrom135()
    {
        for (FMaterialXTreeWalk Walk(&Root); FMaterialXElement* Element = Walk.Get(); Walk.Next())
        {
            const bool bLook = Element->GetClass() == EMaterialXElementClass::Look;
            if (Element->GetAttribute(TEXT("type")) == TEXT("geomname") && Element->GetAttribute(TEXT("value")) == TEXT("*"))
            {
                Element->SetAttribute(TEXT("value"), TEXT("/"));
            }

            // Set even where there's no value, as MaterialX sets it
            if (Element->GetAttribute(TEXT("type")) == TEXT("filename"))
            {
                const FString Value = FMaterialXStrings::Replace(Element->GetAttribute(TEXT("value")), TEXT("%UDIM"), TEXT("<UDIM>"));
                Element->SetAttribute(TEXT("value"), FMaterialXStrings::Replace(Value, TEXT("%UVTILE"), TEXT("<UVTILE>")));
            }

            for (FMaterialXElement* Child : GetChildPointers(Element))
            {
                const bool bMaterial = Element->GetCategory() == TEXT("material");
                if (bMaterial && Child->GetCategory() == TEXT("override"))
                {
                    for (FMaterialXElement* ShaderRef : Element->GetAllChildren(TEXT("shaderref")))
                    {
                        const FMaterialXElement* NodeDef = GetShaderNodeDef(ShaderRef);
                        if (!NodeDef)
                        {
                            continue;
                        }

                        for (const FMaterialXElement* ActiveValue : NodeDef->GetActiveValueElements())
                        {
                            if (ActiveValue->GetAttribute(TEXT("publicname")) != Child->GetName() || ShaderRef->GetChild(Child->GetName()))
                            {
                                continue;
                            }

                            const bool bParameter = ActiveValue->GetCategory() == TEXT("parameter");
                            if (!bParameter && ActiveValue->GetClass() != EMaterialXElementClass::Input)
                            {
                                continue;
                            }

                            FMaterialXElement* Binding = ShaderRef->AddChildOfCategory(bParameter ? TEXT("bindparam") : TEXT("bindinput"), ActiveValue->GetName());
                            if (!Binding)
                            {
                                return Fail(TEXT("Child name is not unique: ") + ActiveValue->GetName());
                            }

                            Binding->SetAttribute(TEXT("type"), ActiveValue->GetType());
                            Binding->SetAttribute(TEXT("value"), Child->GetAttribute(TEXT("value")));
                        }
                    }

                    const FString ChildName = Child->GetName();
                    Element->RemoveChild(ChildName);
                }
                else if (bMaterial && Child->GetCategory() == TEXT("materialinherit"))
                {
                    Element->SetAttribute(TEXT("inherit"), Child->GetAttribute(TEXT("material")));
                    const FString ChildName = Child->GetName();
                    Element->RemoveChild(ChildName);
                }
                else if (bLook && Child->GetCategory() == TEXT("lookinherit"))
                {
                    Element->SetAttribute(TEXT("inherit"), Child->GetAttribute(TEXT("look")));
                    const FString ChildName = Child->GetName();
                    Element->RemoveChild(ChildName);
                }
            }
        }

        return true;
    }

    bool UpgradeFrom136()
    {
        // Type attributes of node definitions become child outputs
        for (FMaterialXElement* NodeDef : Root.GetChildrenOfClass(EMaterialXElementClass::NodeDef))
        {
            if (!NodeDef->HasAttribute(TEXT("type")))
            {
                continue;
            }

            const FString Type = NodeDef->GetAttribute(TEXT("type"));
            FMaterialXElement* Output = nullptr;
            if (!Type.IsEmpty() && Type != TEXT("multioutput"))
            {
                Output = NodeDef->GetOutput(TEXT("out"));
                if (!Output && !(Output = AddOutput(NodeDef, TEXT("out"), Type)))
                {
                    return false;
                }
            }

            NodeDef->RemoveAttribute(TEXT("type"));
            const FString DefaultInput = NodeDef->GetAttribute(TEXT("defaultinput"));
            if (Output && !DefaultInput.IsEmpty())
            {
                Output->SetAttribute(TEXT("defaultinput"), DefaultInput);
            }

            NodeDef->RemoveAttribute(TEXT("defaultinput"));
        }

        // Legacy shader node definitions removed
        for (FMaterialXElement* NodeDef : Root.GetChildrenOfClass(EMaterialXElementClass::NodeDef))
        {
            if (!NodeDef->HasAttribute(TEXT("shadertype")))
            {
                continue;
            }

            for (FMaterialXElement* Material : Root.GetAllChildren(TEXT("material")))
            {
                for (FMaterialXElement* ShaderRef : Material->GetAllChildren(TEXT("shaderref")))
                {
                    if (ShaderRef->GetAttribute(TEXT("nodedef")) == NodeDef->GetName())
                    {
                        ShaderRef->RemoveAttribute(TEXT("nodedef"));
                    }
                }
            }

            const FString NodeDefName = NodeDef->GetName();
            if (Root.GetChildOfClass(EMaterialXElementClass::NodeDef, NodeDefName))
            {
                Root.RemoveChild(NodeDefName);
            }
        }

        for (FMaterialXElement* GeomInfo : Root.GetChildrenOfClass(EMaterialXElementClass::GeomInfo))
        {
            for (FMaterialXElement* GeomAttr : GeomInfo->GetAllChildren(TEXT("geomattr")))
            {
                GeomInfo->ChangeChildCategory(GeomAttr, TEXT("geomprop"));
            }
        }

        for (FMaterialXTreeWalk Walk(&Root); FMaterialXElement* Element = Walk.Get(); Walk.Next())
        {
            if (Element->GetClass() == EMaterialXElementClass::Node && Element->GetCategory() == TEXT("geomattrvalue"))
            {
                Element->SetCategory(TEXT("geompropvalue"));
                if (Element->HasAttribute(TEXT("attrname")))
                {
                    Element->SetAttribute(TEXT("geomprop"), Element->GetAttribute(TEXT("attrname")));
                    Element->RemoveAttribute(TEXT("attrname"));
                }
            }
        }

        TArray<FMaterialXElement*> Unused;
        for (FMaterialXTreeWalk Walk(&Root); FMaterialXElement* Node = Walk.Get(); Walk.Next())
        {
            if (Node->GetClass() != EMaterialXElementClass::Node)
            {
                continue;
            }

            const FString Category = Node->GetCategory();
            const FString& Type = Node->GetType();
            if (Category == TEXT("invert") && (Type == TEXT("matrix33") || Type == TEXT("matrix44")))
            {
                Node->SetCategory(TEXT("invertmatrix"));
            }
            else if (Category == TEXT("rotate"))
            {
                Node->SetCategory(Type == TEXT("vector2") ? TEXT("rotate2d") : TEXT("rotate3d"));
            }
            else if (Category == TEXT("compare"))
            {
                Node->SetCategory(TEXT("ifgreatereq"));
                if (FMaterialXElement* InTest = Node->GetInput(TEXT("intest")))
                {
                    if (!Rename(InTest, TEXT("value1")))
                    {
                        return false;
                    }
                }

                if (FMaterialXElement* Cutoff = Node->GetChild(TEXT("cutoff")))
                {
                    Cutoff = Node->ChangeChildCategory(Cutoff, TEXT("input"));
                    if (Cutoff && !Rename(Cutoff, TEXT("value2")))
                    {
                        return false;
                    }
                }

                FMaterialXElement* In1 = Node->GetInput(TEXT("in1"));
                FMaterialXElement* In2 = Node->GetInput(TEXT("in2"));
                if (In1 && In2 && (!Rename(In1, Node->CreateValidChildName(TEXT("temp"))) || !Rename(In2, TEXT("in1")) || !Rename(In1, TEXT("in2"))))
                {
                    return false;
                }
            }
            else if (Category == TEXT("transformpoint") || Category == TEXT("transformvector") || Category == TEXT("transformnormal"))
            {
                if (!Node->GetChild(TEXT("fromspace")) && !Node->GetChild(TEXT("tospace")))
                {
                    Node->SetCategory(TEXT("transformmatrix"));
                }
            }
            else if (Category == TEXT("combine"))
            {
                Node->SetCategory(Node->GetChild(TEXT("in4")) ? TEXT("combine4") : Node->GetChild(TEXT("in3")) ? TEXT("combine3") : TEXT("combine2"));
            }
            else if (Category == TEXT("separate"))
            {
                if (const FMaterialXElement* In = Node->GetInput(TEXT("in")))
                {
                    const FString& InType = In->GetType();
                    if (InType == TEXT("vector4") || InType == TEXT("color4"))
                    {
                        Node->SetCategory(TEXT("separate4"));
                    }
                    else if (InType == TEXT("vector3") || InType == TEXT("color3"))
                    {
                        Node->SetCategory(TEXT("separate3"));
                    }
                    else
                    {
                        Node->SetCategory(TEXT("separate2"));
                    }
                }
            }
            else if (Category == TEXT("backdrop"))
            {
                // Only a node made a backdrop after reading gets here: a backdrop read from a file is a backdrop element already
                FMaterialXElement* Backdrop = AddChild(&Root, EMaterialXElementClass::Backdrop, Node->GetName());
                if (!Backdrop)
                {
                    return false;
                }

                for (const FMaterialXElement* Parameter : Node->GetAllChildren(TEXT("parameter")))
                {
                    if (Parameter->HasValue())
                    {
                        Backdrop->SetAttribute(Parameter->GetName(), Parameter->GetValueString());
                    }
                }

                Unused.Add(Node);
            }
        }

        for (FMaterialXElement* Node : Unused)
        {
            const FString NodeName = Node->GetName();
            Node->GetParent()->RemoveChild(NodeName);
        }

        return true;
    }

    // The layering of 1.37's BSDF nodes through a base input, made a layer node with the old name on top of the renamed node
    bool UpgradeBsdfLayering(FMaterialXElement* Node)
    {
        const FMaterialXElement* Base = Node->GetInput(TEXT("base"));
        if (!Base)
        {
            return true;
        }

        if (const FMaterialXElement* BaseNode = Base->GetConnectedNode())
        {
            const FString OldName = Node->GetName();
            if (!Rename(Node, OldName + TEXT("__layer_top")))
            {
                return false;
            }

            FMaterialXElement* Layer = AddNode(Node->GetParent(), TEXT("layer"), OldName, TEXT("BSDF"));
            FMaterialXElement* LayerTop = Layer ? AddInput(Layer, TEXT("top"), TEXT("BSDF")) : nullptr;
            FMaterialXElement* LayerBase = LayerTop ? AddInput(Layer, TEXT("base"), TEXT("BSDF")) : nullptr;
            if (!LayerBase)
            {
                return false;
            }

            LayerTop->SetConnectedNode(Node);
            LayerBase->SetConnectedNode(BaseNode);
        }

        RemoveInput(Node, TEXT("base"));
        return true;
    }

    bool UpgradeFrom137()
    {
        // color2 becomes vector2, its channel names with it
        for (FMaterialXTreeWalk Walk(&Root); FMaterialXElement* Element = Walk.Get(); Walk.Next())
        {
            if (Element->GetAttribute(TEXT("type")) != TEXT("color2"))
            {
                continue;
            }

            Element->SetAttribute(TEXT("type"), TEXT("vector2"));
            FMaterialXElement* ParentNode = Element->GetParent();
            if (!ParentNode || ParentNode->GetClass() != EMaterialXElementClass::Node)
            {
                continue;
            }

            const auto RenameChannels = [](const FString& Text)
            {
                return FMaterialXStrings::Replace(FMaterialXStrings::Replace(Text, TEXT("r"), TEXT("x")), TEXT("a"), TEXT("y"));
            };

            for (FMaterialXElement* Port : ParentNode->GetDownstreamPorts())
            {
                if (Port->HasAttribute(TEXT("channels")))
                {
                    Port->SetAttribute(TEXT("channels"), RenameChannels(Port->GetAttribute(TEXT("channels"))));
                }

                if (Port->HasAttribute(TEXT("output")))
                {
                    Port->SetAttribute(TEXT("output"), RenameChannels(Port->GetAttribute(TEXT("output"))));
                }
            }

            FMaterialXElement* Channels = ParentNode->GetChild(TEXT("channels"));
            if (Channels && Channels->HasValue())
            {
                Channels->SetAttribute(TEXT("value"), RenameChannels(Channels->GetValueString()));
            }
        }

        // Material elements become material nodes, each shaderref a shader node
        for (FMaterialXElement* Material : Root.GetAllChildren(TEXT("material")))
        {
            FMaterialXElement* MaterialNode = nullptr;
            for (FMaterialXElement* ShaderRef : Material->GetAllChildren(TEXT("shaderref")))
            {
                const FMaterialXElement* NodeDef = GetShaderNodeDef(ShaderRef);
                const FString ShaderType = NodeDef ? NodeDef->GetType() : FString(TEXT("surfaceshader"));
                const FString ShaderCategory = NodeDef ? NodeDef->GetAttribute(TEXT("node")) : ShaderRef->GetAttribute(TEXT("node"));

                FMaterialXElement* ShaderNode = AddNode(&Root, ShaderCategory, Root.CreateValidChildName(ShaderRef->GetName()), ShaderType);
                if (!ShaderNode)
                {
                    return false;
                }

                static const CHAR_T* const Copied[] = { TEXT("nodedef"), TEXT("target"), TEXT("version") };
                for (const CHAR_T* Attribute : Copied)
                {
                    if (!ShaderRef->GetAttribute(Attribute).IsEmpty())
                    {
                        ShaderNode->SetAttribute(Attribute, ShaderRef->GetAttribute(Attribute));
                    }
                }

                ShaderNode->SetSourceURI(ShaderRef->GetSourceURI());
                for (FMaterialXElement* Child : GetChildPointers(ShaderRef))
                {
                    FMaterialXElement* Copy = nullptr;
                    if (Child->GetCategory() == TEXT("bindinput") || Child->GetCategory() == TEXT("bindparam"))
                    {
                        Copy = AddInput(ShaderNode, Child->GetName());
                    }
                    else if (Child->GetCategory() == TEXT("bindtoken"))
                    {
                        Copy = AddChild(ShaderNode, EMaterialXElementClass::Token, Child->GetName());
                    }
                    else
                    {
                        continue;
                    }

                    if (!Copy)
                    {
                        return false;
                    }

                    Copy->CopyContentFrom(*Child);
                }

                if (!MaterialNode)
                {
                    const bool bVolume = ShaderNode->GetType() == TEXT("volumeshader");
                    MaterialNode = AddNode(&Root, bVolume ? TEXT("volumematerial") : TEXT("surfacematerial"), TEXT("temp"), TEXT("material"));
                    FMaterialXElement* ShaderInput = MaterialNode ? AddInput(MaterialNode, ShaderNode->GetType(), ShaderNode->GetType()) : nullptr;
                    if (!ShaderInput)
                    {
                        return false;
                    }

                    ShaderInput->SetConnectedNode(ShaderNode);
                    MaterialNode->SetSourceURI(Material->GetSourceURI());
                }

                if (!MaterialNode->GetInput(ShaderType))
                {
                    FMaterialXElement* ShaderInput = AddInput(MaterialNode, ShaderType, ShaderType);
                    if (!ShaderInput)
                    {
                        return false;
                    }

                    ShaderInput->SetAttribute(TEXT("nodename"), ShaderNode->GetName());
                }
            }

            const FString MaterialName = Material->GetName();
            Root.RemoveChild(MaterialName);
            if (MaterialNode)
            {
                if (!Rename(MaterialNode, MaterialName))
                {
                    return false;
                }

                for (const FString& Attribute : Material->GetAttributeNames())
                {
                    if (!MaterialNode->HasAttribute(Attribute))
                    {
                        MaterialNode->SetAttribute(Attribute, Material->GetAttribute(Attribute));
                    }
                }
            }
        }

        // BSDF nodes renamed and relayered, conductors given artistic_ior nodes
        TArray<FMaterialXElement*> IorConnections;
        TArray<FMaterialXElement*> ExtinctionConnections;
        for (FMaterialXTreeWalk Walk(&Root); FMaterialXElement* Node = Walk.Get(); Walk.Next())
        {
            if (Node->GetClass() != EMaterialXElementClass::Node)
            {
                continue;
            }

            const FString Category = Node->GetCategory();
            if (Category == TEXT("atan2"))
            {
                FMaterialXElement* In1 = Node->GetInput(TEXT("in1"));
                FMaterialXElement* In2 = Node->GetInput(TEXT("in2"));
                if (In1 && In2)
                {
                    if (!Rename(In1, FString()) || !Rename(In2, TEXT("in1")) || !Rename(In1, TEXT("in2")))
                    {
                        return false;
                    }
                }
                else if ((In1 && !Rename(In1, TEXT("in2"))) || (In2 && !Rename(In2, TEXT("in1"))))
                {
                    return false;
                }
            }
            else if (Category == TEXT("rotate3d"))
            {
                if (FMaterialXElement* Axis = Node->GetChild(TEXT("axis")))
                {
                    Node->ChangeChildCategory(Axis, TEXT("input"));
                }
            }
            else if (Category == TEXT("dielectric_brdf") || Category == TEXT("generalized_schlick_brdf") || Category == TEXT("sheen_brdf")
                || Category == TEXT("thin_film_brdf"))
            {
                Node->SetCategory(Category.SubString(0, Category.Length() - 4) + TEXT("bsdf"));
                if (!UpgradeBsdfLayering(Node))
                {
                    return false;
                }
            }
            else if (Category == TEXT("dielectric_btdf"))
            {
                Node->SetCategory(TEXT("dielectric_bsdf"));
                RemoveInput(Node, TEXT("interior"));
                FMaterialXElement* Mode = AddInput(Node, TEXT("scatter_mode"), TEXT("string"));
                if (!Mode)
                {
                    return false;
                }

                Mode->SetAttribute(TEXT("value"), TEXT("T"));
            }
            else if (Category == TEXT("conductor_brdf"))
            {
                Node->SetCategory(TEXT("conductor_bsdf"));
                FMaterialXElement* ArtisticIor = AddNode(Node->GetParent(), TEXT("artistic_ior"), Node->GetName() + TEXT("__artistic_ior"), TEXT("multioutput"));
                if (!ArtisticIor || !AddOutput(ArtisticIor, TEXT("ior"), TEXT("color3")) || !AddOutput(ArtisticIor, TEXT("extinction"), TEXT("color3"))
                    || !CopyInputWithBindings(Node, TEXT("reflectivity"), ArtisticIor, TEXT("reflectivity"))
                    || !CopyInputWithBindings(Node, TEXT("edge_color"), ArtisticIor, TEXT("edge_color")))
                {
                    return false;
                }

                RemoveInput(Node, TEXT("reflectivity"));
                RemoveInput(Node, TEXT("edge_color"));
                FMaterialXElement* Ior = AddInput(Node, TEXT("ior"), TEXT("color3"));
                FMaterialXElement* Extinction = Ior ? AddInput(Node, TEXT("extinction"), TEXT("color3")) : nullptr;
                if (!Extinction)
                {
                    return false;
                }

                Ior->SetAttribute(TEXT("nodename"), ArtisticIor->GetName());
                Ior->SetAttribute(TEXT("output"), TEXT("ior"));
                Extinction->SetAttribute(TEXT("nodename"), ArtisticIor->GetName());
                Extinction->SetAttribute(TEXT("output"), TEXT("extinction"));
            }
            else if (Category == TEXT("diffuse_brdf"))
            {
                Node->SetCategory(TEXT("oren_nayar_diffuse_bsdf"));
            }
            else if (Category == TEXT("burley_diffuse_brdf"))
            {
                Node->SetCategory(TEXT("burley_diffuse_bsdf"));
            }
            else if (Category == TEXT("diffuse_btdf"))
            {
                Node->SetCategory(TEXT("translucent_bsdf"));
            }
            else if (Category == TEXT("subsurface_brdf"))
            {
                Node->SetCategory(TEXT("subsurface_bsdf"));
            }
            else if (Category == TEXT("artistic_ior"))
            {
                if (FMaterialXElement* Ior = Node->GetOutput(TEXT("ior")))
                {
                    Ior->SetAttribute(TEXT("type"), TEXT("color3"));
                }

                if (FMaterialXElement* Extinction = Node->GetOutput(TEXT("extinction")))
                {
                    Extinction->SetAttribute(TEXT("type"), TEXT("color3"));
                }
            }

            // Inputs taking an artistic_ior output as vector3 get a conversion from its color3 outputs, once the walk is done
            for (FMaterialXElement* Input : Node->GetInputs())
            {
                const FString& OutputString = Input->GetAttribute(TEXT("output"));
                const bool bIor = OutputString == TEXT("ior");
                if ((bIor || OutputString == TEXT("extinction")) && Input->GetType() == TEXT("vector3"))
                {
                    const FMaterialXElement* Connected = Input->GetConnectedNode();
                    if (Connected && Connected->GetCategory() == TEXT("artistic_ior"))
                    {
                        (bIor ? IorConnections : ExtinctionConnections).Add(Input);
                    }
                }
            }
        }

        if (!InsertIorConversions(IorConnections, TEXT("ior")) || !InsertIorConversions(ExtinctionConnections, TEXT("extinction")))
        {
            return false;
        }

        // Nodes named like an interface name of their node graph renamed
        for (FMaterialXElement* NodeGraph : Root.GetChildrenOfClass(EMaterialXElementClass::NodeGraph))
        {
            NodeGraph->RemoveAttribute(TEXT("version"));

            TArray<FString> InterfaceNames;
            for (const TUniquePtr<FMaterialXElement>& Child : NodeGraph->GetChildren())
            {
                if (Child->GetClass() != EMaterialXElementClass::Node)
                {
                    continue;
                }

                for (const FMaterialXElement* Value : Child->GetValueElements())
                {
                    const FString& InterfaceName = Value->GetAttribute(TEXT("interfacename"));
                    if (!InterfaceName.IsEmpty())
                    {
                        InterfaceNames.Add(InterfaceName);
                    }
                }
            }

            SortUnique(InterfaceNames);
            for (const FString& InterfaceName : InterfaceNames)
            {
                FMaterialXElement* Node = NodeGraph->GetNode(InterfaceName);
                if (!Node)
                {
                    continue;
                }

                const FString NewName = NodeGraph->CreateValidChildName(InterfaceName);
                for (FMaterialXElement* Port : Node->GetDownstreamPorts())
                {
                    if (Port->GetAttribute(TEXT("nodename")) == InterfaceName)
                    {
                        Port->SetAttribute(TEXT("nodename"), NewName);
                    }
                }

                if (!Rename(Node, NewName))
                {
                    return false;
                }
            }
        }

        // Parameters become inputs, uniform ones on node definitions
        for (FMaterialXTreeWalk Walk(&Root); FMaterialXElement* Element = Walk.Get(); Walk.Next())
        {
            if (!Element->IsInterfaceElement())
            {
                continue;
            }

            for (FMaterialXElement* Parameter : Element->GetAllChildren(TEXT("parameter")))
            {
                FMaterialXElement* Input = Element->ChangeChildCategory(Parameter, TEXT("input"));
                if (Input && Element->GetClass() == EMaterialXElementClass::NodeDef)
                {
                    Input->SetAttribute(TEXT("uniform"), TEXT("true"));
                }
            }
        }

        return true;
    }

    bool InsertIorConversions(const TArray<FMaterialXElement*>& Inputs, const FString& OutputName)
    {
        for (FMaterialXElement* Input : Inputs)
        {
            const FMaterialXElement* ArtisticIor = Input->GetConnectedNode();
            FMaterialXElement* Node = Input->GetParent();
            if (!ArtisticIor)
            {
                continue;
            }

            FMaterialXElement* Convert = AddNode(Node->GetParent(), TEXT("convert"), Node->GetName() + TEXT("__convert_") + OutputName, TEXT("vector3"));
            FMaterialXElement* ConvertInput = Convert ? AddInput(Convert, TEXT("in"), TEXT("color3")) : nullptr;
            if (!ConvertInput)
            {
                return false;
            }

            ConvertInput->SetAttribute(TEXT("nodename"), ArtisticIor->GetName());
            ConvertInput->SetAttribute(TEXT("output"), OutputName);
            Input->SetAttribute(TEXT("nodename"), Convert->GetName());
            Input->RemoveAttribute(TEXT("output"));
        }

        return true;
    }

    static int32 GetChannelIndex(CHAR_T Channel)
    {
        switch (Channel)
        {
        case 'r': case 'x': return 0;
        case 'g': case 'y': return 1;
        case 'b': case 'z': return 2;
        case 'a': case 'w': return 3;
        default:            return -1;
        }
    }

    static int32 GetChannelCount(const FString& Type)
    {
        if (Type == TEXT("float"))
        {
            return 1;
        }

        if (Type == TEXT("vector2"))
        {
            return 2;
        }

        if (Type == TEXT("color3") || Type == TEXT("vector3"))
        {
            return 3;
        }

        return Type == TEXT("color4") || Type == TEXT("vector4") ? 4 : 0;
    }

    struct FConvertPattern
    {
        const CHAR_T* Channels;
        int32         SourceCount;
    };

    static bool IsConvertPattern(const FString& Channels, int32 SourceCount)
    {
        static const FConvertPattern Patterns[] =
        {
            { TEXT("rgb"), 3 }, { TEXT("rgb"), 4 }, { TEXT("rgba"), 4 }, { TEXT("xyz"), 3 }, { TEXT("xyz"), 4 },
            { TEXT("xyzw"), 4 }, { TEXT("rr"), 1 }, { TEXT("rrr"), 1 }, { TEXT("xx"), 1 }, { TEXT("xxx"), 1 },
        };

        for (const FConvertPattern& Pattern : Patterns)
        {
            if (Channels == Pattern.Channels && SourceCount == Pattern.SourceCount)
            {
                return true;
            }
        }

        return false;
    }

    // The type a channels attribute reads its upstream as, when the upstream doesn't say
    static FString GetChannelPatternType(const FString& Channels)
    {
        if (Channels == TEXT("xx") || Channels == TEXT("xxx") || Channels == TEXT("xxxx"))
        {
            return TEXT("float");
        }

        if (Channels == TEXT("xyz") || Channels == TEXT("x") || Channels == TEXT("y") || Channels == TEXT("z"))
        {
            return TEXT("vector3");
        }

        return Channels == TEXT("rgba") || Channels == TEXT("a") ? FString(TEXT("color4")) : FString();
    }

    bool UpgradeSwizzle(FMaterialXElement* Node)
    {
        FMaterialXElement* InInput = Node->GetInput(TEXT("in"));
        FMaterialXElement* ChannelsInput = Node->GetInput(TEXT("channels"));
        if (!InInput || !GetChannelCount(InInput->GetType()) || !GetChannelCount(Node->GetType()))
        {
            return true;
        }

        const FString Channels    = ChannelsInput ? ChannelsInput->GetValueString() : FString();
        const FString SourceType  = InInput->GetType();
        const FString DestType    = Node->GetType();
        const int32   SourceCount = GetChannelCount(SourceType);
        const int32   DestCount   = GetChannelCount(DestType);
        const FString InName      = InInput->GetName();

        if (InInput->HasValue() && (InInput->HasAttribute(TEXT("nodename")) || InInput->HasAttribute(TEXT("nodegraph")) || InInput->HasAttribute(TEXT("interfacename"))))
        {
            InInput->RemoveAttribute(TEXT("value"));
        }

        if (InInput->HasValue())
        {
            Node->SetCategory(TEXT("constant"));
            if (Node->HasAttribute(TEXT("nodedef")))
            {
                Node->SetAttribute(TEXT("nodedef"), TEXT("ND_constant_") + Node->GetType());
            }

            const TArray<FString> Tokens = FMaterialXStrings::Split(InInput->GetValueString(), TEXT(", "));
            TArray<FString> NewTokens;
            for (int32 Index = 0; Index < DestCount; ++Index)
            {
                const CHAR_T Channel = Index < Channels.Length() ? Channels[Index] : 0;
                const int32 ChannelIndex = GetChannelIndex(Channel);
                if (Index < Channels.Length() && ChannelIndex >= 0)
                {
                    if (ChannelIndex < Tokens.Size())
                    {
                        NewTokens.Add(Tokens[ChannelIndex]);
                    }
                }
                else if (Index < Channels.Length() && (Channel == '0' || Channel == '1'))
                {
                    NewTokens.Add(Channel == '0' ? TEXT("0.000000") : TEXT("1.000000"));
                }
                else if (!Tokens.IsEmpty())
                {
                    NewTokens.Add(Tokens[0]);
                }
            }

            FMaterialXElement* ValueInput = AddInput(Node, TEXT("value"), Node->GetType());
            if (!ValueInput)
            {
                return false;
            }

            ValueInput->SetAttribute(TEXT("value"), FMaterialXStrings::Join(NewTokens, TEXT(", ")));
            RemoveInput(Node, InName);
        }
        else if (DestCount == 1)
        {
            Node->SetCategory(TEXT("extract"));
            if (Node->HasAttribute(TEXT("nodedef")))
            {
                Node->SetAttribute(TEXT("nodedef"), TEXT("ND_extract_") + SourceType);
            }

            const int32 ChannelIndex = Channels.IsEmpty() ? -1 : GetChannelIndex(Channels[0]);
            if (ChannelIndex >= 0 && !SetInputValue(Node, TEXT("index"), FString::Printf(TEXT("%d"), ChannelIndex), TEXT("integer")))
            {
                return false;
            }
        }
        else if (SourceType != DestType && IsConvertPattern(Channels, SourceCount))
        {
            Node->SetCategory(TEXT("convert"));
            if (Node->HasAttribute(TEXT("nodedef")))
            {
                Node->SetAttribute(TEXT("nodedef"), TEXT("ND_convert_") + SourceType + TEXT("_") + DestType);
            }
        }
        else
        {
            FMaterialXElement* Separate = nullptr;
            if (SourceCount != 1)
            {
                FMaterialXElement* Graph = Node->GetAncestorGraph();
                Separate = AddNode(Graph, FString::Printf(TEXT("separate%d"), SourceCount), Graph ? Graph->CreateValidChildName(TEXT("separate")) : FString(), TEXT("multioutput"));
                if (!Separate)
                {
                    return false;
                }

                const int32 ChildIndex = Graph->GetChildIndex(Node->GetName());
                if (ChildIndex != -1)
                {
                    Graph->SetChildIndex(Separate->GetName(), ChildIndex);
                }
            }

            Node->SetCategory(FString::Printf(TEXT("combine%d"), DestCount));
            if (Node->HasAttribute(TEXT("nodedef")))
            {
                Node->SetAttribute(TEXT("nodedef"), FString::Printf(TEXT("ND_combine%d_"), DestCount) + Node->GetType());
            }

            for (int32 Index = 0; Index < DestCount; ++Index)
            {
                FMaterialXElement* CombineInput = AddInput(Node, FString::Printf(TEXT("in%d"), Index + 1), TEXT("float"));
                if (!CombineInput)
                {
                    return false;
                }

                const bool bHasChannel = Index < Channels.Length();
                const CHAR_T Channel = bHasChannel ? Channels[Index] : 0;
                if (bHasChannel && (Channel == '0' || Channel == '1'))
                {
                    CombineInput->SetAttribute(TEXT("type"), TEXT("float"));
                    CombineInput->SetAttribute(TEXT("value"), Channel == '0' ? TEXT("0") : TEXT("1"));
                }
                else if (!Separate)
                {
                    if (!CopyInputWithBindings(Node, InName, Node, CombineInput->GetName()))
                    {
                        return false;
                    }
                }
                else if (!bHasChannel || GetChannelIndex(Channel) >= 0)
                {
                    CombineInput->SetConnectedNode(Separate);
                    CombineInput->SetAttribute(TEXT("output"), bHasChannel ? FString(TEXT("out")) + Channel : FString(TEXT("outx")));
                }
            }

            if (Separate && !CopyInputWithBindings(Node, InName, Separate, TEXT("in")))
            {
                return false;
            }

            RemoveInput(Node, InName);
        }

        if (ChannelsInput)
        {
            RemoveInput(Node, ChannelsInput->GetName());
        }

        return true;
    }

    bool UpgradeNormalMap(FMaterialXElement* Node)
    {
        const FMaterialXElement* Space = Node->GetInput(TEXT("space"));
        FMaterialXElement* Graph = Node->GetAncestorGraph();
        if (Space && Space->GetValueString() == TEXT("object"))
        {
            // An object-space normal map becomes normalize(in * 2 - 1)
            FMaterialXElement* Multiply = AddNode(Graph, TEXT("multiply"), Graph ? Graph->CreateValidChildName(TEXT("multiply")) : FString(), TEXT("vector3"));
            if (!Multiply || !CopyInputWithBindings(Node, TEXT("in"), Multiply, TEXT("in1")) || !SetInputValue(Multiply, TEXT("in2"), TEXT("2"), TEXT("float")))
            {
                return false;
            }

            FMaterialXElement* Subtract = AddNode(Graph, TEXT("subtract"), Graph->CreateValidChildName(TEXT("subtract")), TEXT("vector3"));
            FMaterialXElement* SubtractInput = Subtract ? AddInput(Subtract, TEXT("in1"), TEXT("vector3")) : nullptr;
            if (!SubtractInput)
            {
                return false;
            }

            SubtractInput->SetConnectedNode(Multiply);
            if (!SetInputValue(Subtract, TEXT("in2"), TEXT("1"), TEXT("float")))
            {
                return false;
            }

            Node->SetCategory(TEXT("normalize"));
            for (const FMaterialXElement* Input : Node->GetInputs())
            {
                const FString InputName = Input->GetName();
                Node->RemoveChild(InputName);
            }

            FMaterialXElement* In = AddInput(Node, TEXT("in"), TEXT("vector3"));
            if (!In)
            {
                return false;
            }

            In->SetConnectedNode(Subtract);
            if (Node->HasAttribute(TEXT("nodedef")))
            {
                Node->SetAttribute(TEXT("nodedef"), TEXT("ND_normalize_vector3"));
            }

            return true;
        }

        RemoveInput(Node, TEXT("space"));

        // A bitangent from the normal and tangent when either is set and it isn't
        const bool bNormalOrTangent = Node->GetInput(TEXT("normal")) || Node->GetInput(TEXT("tangent"));
        if (bNormalOrTangent && !Node->GetInput(TEXT("bitangent")))
        {
            FMaterialXElement* Cross = AddNode(Graph, TEXT("crossproduct"), Graph ? Graph->CreateValidChildName(TEXT("normalmap_cross")) : FString(), TEXT("vector3"));
            if (!Cross || !CopyInputWithBindings(Node, TEXT("normal"), Cross, TEXT("in1")) || !CopyInputWithBindings(Node, TEXT("tangent"), Cross, TEXT("in2")))
            {
                return false;
            }

            FMaterialXElement* Normalize = AddNode(Graph, TEXT("normalize"), Graph->CreateValidChildName(TEXT("normalmap_cross_norm")), TEXT("vector3"));
            FMaterialXElement* NormalizeInput = Normalize ? AddInput(Normalize, TEXT("in"), TEXT("vector3")) : nullptr;
            if (!NormalizeInput)
            {
                return false;
            }

            NormalizeInput->SetConnectedNode(Cross);
            FMaterialXElement* Bitangent = AddInput(Node, TEXT("bitangent"), TEXT("vector3"));
            if (!Bitangent)
            {
                return false;
            }

            Bitangent->SetConnectedNode(Normalize);
        }

        if (Node->GetAttribute(TEXT("nodedef")) == TEXT("ND_normalmap"))
        {
            Node->SetAttribute(TEXT("nodedef"), TEXT("ND_normalmap_float"));
        }

        return true;
    }

    // GraphIterator's walk from a node up its connections, the node first; false on a cycle, where MaterialX throws
    bool GatherUpstream(FMaterialXElement* Start, TArray<FMaterialXElement*>& OutNodes)
    {
        struct FStep
        {
            FMaterialXElement*         Node = nullptr;
            TArray<FMaterialXElement*> Inputs;
            int32                      NextInput = 0;
        };

        // Each node walked, and whether it's on the path to where the walk is
        TMap<FMaterialXElement*, bool> OnPath;
        TArray<FStep> Path;
        const auto Enter = [&](FMaterialXElement* Node)
        {
            OutNodes.Add(Node);
            OnPath.Add(Node, true);
            FStep& Step = Path.Emplace();
            Step.Node   = Node;
            Step.Inputs = Node->GetInputs();
        };

        Enter(Start);
        while (!Path.IsEmpty())
        {
            FStep& Step = Path.Last();
            if (Step.NextInput == Step.Inputs.Size())
            {
                OnPath[Step.Node] = false;
                Path.Pop();
                continue;
            }

            FMaterialXElement* Upstream = Step.Inputs[Step.NextInput++]->GetConnectedNode();
            const bool* bOnPath = Upstream ? OnPath.Find(Upstream) : nullptr;
            if (bOnPath && *bOnPath)
            {
                return Fail(TEXT("Encountered cycle at element: ") + Upstream->GetNamePath());
            }

            if (Upstream && !bOnPath)
            {
                Enter(Upstream);
            }
        }

        return true;
    }

    bool UpgradeFrom138()
    {
        // Channels attributes become swizzle nodes, which the next walk turns into the nodes that replace swizzle
        for (FMaterialXTreeWalk Walk(&Root); FMaterialXElement* Port = Walk.Get(); Walk.Next())
        {
            if (!Port->IsPortElement() || Port->GetAttribute(TEXT("channels")).IsEmpty())
            {
                continue;
            }

            const FString Channels = Port->GetAttribute(TEXT("channels"));
            FMaterialXElement* Parent = Port->GetParent();
            FMaterialXElement* Graph = Port->GetAncestorGraph();
            const FMaterialXElement* Upstream = Port->GetConnectedNode();
            FString UpstreamType = Upstream ? Upstream->GetType() : FString();
            if (UpstreamType.IsEmpty() || UpstreamType == TEXT("multioutput"))
            {
                UpstreamType = GetChannelPatternType(Channels);
                if (UpstreamType.IsEmpty())
                {
                    UpstreamType = Port->GetType() == TEXT("color3") ? TEXT("color4") : TEXT("color3");
                }
            }

            if (UpstreamType == TEXT("float") && Port->GetType() == TEXT("float"))
            {
                Port->RemoveAttribute(TEXT("channels"));
                continue;
            }

            FMaterialXElement* Swizzle = AddNode(Graph, TEXT("swizzle"), Graph ? Graph->CreateValidChildName(TEXT("swizzle")) : FString(), Port->GetType());
            if (!Swizzle)
            {
                return false;
            }

            const int32 ChildIndex = Parent->GetParent() == Graph ? Graph->GetChildIndex(Parent->GetName()) : Graph->GetChildIndex(Port->GetName());
            if (ChildIndex != -1)
            {
                Graph->SetChildIndex(Swizzle->GetName(), ChildIndex);
            }

            FMaterialXElement* In = AddInput(Swizzle, TEXT("in"));
            if (!In)
            {
                return false;
            }

            In->CopyContentFrom(*Port);
            In->RemoveAttribute(TEXT("channels"));
            In->SetAttribute(TEXT("type"), UpstreamType);
            if (!SetInputValue(Swizzle, TEXT("channels"), Channels, TEXT("string")))
            {
                return false;
            }

            Port->SetConnectedNode(Swizzle);
            Port->RemoveAttribute(TEXT("output"));
            Port->RemoveAttribute(TEXT("interfacename"));
            Port->RemoveAttribute(TEXT("channels"));
        }

        TArray<FMaterialXElement*> Unused;
        for (FMaterialXTreeWalk Walk(&Root); FMaterialXElement* Node = Walk.Get(); Walk.Next())
        {
            if (Node->GetClass() != EMaterialXElementClass::Node)
            {
                continue;
            }

            const FString Category = Node->GetCategory();
            if (Category == TEXT("layer"))
            {
                // A thin-film layer becomes thin-film inputs on the BSDFs under it that reflect
                FMaterialXElement* Top = GetConnectedNodeOfInput(Node, TEXT("top"));
                FMaterialXElement* Base = GetConnectedNodeOfInput(Node, TEXT("base"));
                if (!Top || !Base || Top->GetCategory() != TEXT("thin_film_bsdf"))
                {
                    continue;
                }

                TArray<FMaterialXElement*> UpstreamNodes;
                if (!GatherUpstream(Node, UpstreamNodes))
                {
                    return false;
                }

                for (FMaterialXElement* Upstream : UpstreamNodes)
                {
                    const FString& UpstreamCategory = Upstream->GetCategory();
                    if (UpstreamCategory != TEXT("dielectric_bsdf") && UpstreamCategory != TEXT("conductor_bsdf") && UpstreamCategory != TEXT("generalized_schlick_bsdf"))
                    {
                        continue;
                    }

                    const FMaterialXElement* ScatterMode = Upstream->GetInput(TEXT("scatter_mode"));
                    if (!ScatterMode || ScatterMode->GetValueString() != TEXT("T"))
                    {
                        if (!CopyInputWithBindings(Top, TEXT("thickness"), Upstream, TEXT("thinfilm_thickness")) || !CopyInputWithBindings(Top, TEXT("ior"), Upstream, TEXT("thinfilm_ior")))
                        {
                            return false;
                        }
                    }
                }

                for (FMaterialXElement* Port : Node->GetDownstreamPorts())
                {
                    Port->SetAttribute(TEXT("nodename"), Base->GetName());
                }

                Unused.Add(Node);
                Unused.Add(Top);
            }
            else if (Category == TEXT("subsurface_bsdf"))
            {
                FMaterialXElement* Radius = Node->GetInput(TEXT("radius"));
                if (Radius && Radius->GetType() == TEXT("vector3"))
                {
                    FMaterialXElement* Graph = Node->GetAncestorGraph();
                    FMaterialXElement* Convert = AddNode(Graph, TEXT("convert"), Graph ? Graph->CreateValidChildName(TEXT("convert")) : FString(), TEXT("color3"));
                    if (!Convert || !CopyInputWithBindings(Node, TEXT("radius"), Convert, TEXT("in")))
                    {
                        return false;
                    }

                    Radius->SetConnectedNode(Convert);
                    Radius->SetAttribute(TEXT("type"), TEXT("color3"));
                }
            }
            else if (Category == TEXT("switch"))
            {
                // A constant which of 5 or more fell back to the first input in 1.38's five-input switch
                FMaterialXElement* Which = Node->GetInput(TEXT("which"));
                double Value = 0.0;
                if (Which && Which->HasValue() && FMaterialXStrings::ParseValue(Which->GetValueString(), Which->GetType(), Value) && Value >= 5.0)
                {
                    if (Which->GetType() == TEXT("integer"))
                    {
                        Which->SetAttribute(TEXT("type"), TEXT("integer"));
                        Which->SetAttribute(TEXT("value"), TEXT("0"));
                    }
                    else if (Which->GetType() == TEXT("float"))
                    {
                        Which->SetAttribute(TEXT("type"), TEXT("float"));
                        Which->SetAttribute(TEXT("value"), TEXT("0"));
                    }
                }
            }
            else if (Category == TEXT("swizzle"))
            {
                if (!UpgradeSwizzle(Node))
                {
                    return false;
                }
            }
            else if (Category == TEXT("atan2"))
            {
                FMaterialXElement* In1 = Node->GetInput(TEXT("in1"));
                FMaterialXElement* In2 = Node->GetInput(TEXT("in2"));
                if ((In1 && !Rename(In1, TEXT("iny"))) || (In2 && !Rename(In2, TEXT("inx"))))
                {
                    return false;
                }
            }
            else if (Category == TEXT("normalmap"))
            {
                if (!UpgradeNormalMap(Node))
                {
                    return false;
                }
            }
        }

        for (FMaterialXElement* Node : Unused)
        {
            const FString NodeName = Node->GetName();
            Node->GetParent()->RemoveChild(NodeName);
        }

        return true;
    }

    FMaterialXDocument& Document;
    FMaterialXElement&  Root;
    FString             Error;
};

bool FMaterialXDocument::UpgradeVersion(FString& OutError)
{
    FMaterialXUpgrader Upgrader(*this);
    if (!Upgrader.Upgrade())
    {
        OutError = Upgrader.GetError();
        return false;
    }

    return true;
}
