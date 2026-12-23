#include "Core/Filesystem/File.h"
#include "Core/Misc/Paths.h"
#include "AssetCore/ModelImporters/MaterialXMaterials.h"

#include <cmath>

// MaterialX surfaces as the engine's materials. Each input of a surface is followed through its graph and comes down to a constant, a
// texture read (per component a channel times a scale plus a bias, at coordinates through an affine transform) or texture coordinates.
// Nodes MaterialX defines as graphs of other nodes, such as gltf_image, tiledimage, UsdUVTexture and place2d, are followed through their
// implementation graphs in the standard libraries, so only the nodes those graphs are built from are known here

static constexpr int32 MAX_REDUCTION_DEPTH = 128;
static constexpr float DEGREES_TO_RADIANS  = 0.0174532925f;

// The nodes one input is followed through at most, those of an implementation graph again for each node it implements
static constexpr int32 MAX_REDUCED_NODES = 65536;

enum class EMaterialXSymbolKind : uint8
{
    // Nothing authored and no default to fall back on: the surface's own default applies
    Unset,

    // The graph doesn't come down to a constant, a texture or coordinates
    Unreduced,

    Constant,
    Texture,
    Coordinates,
};

// What an input comes down to. A constant's components are its biases; a texture's component reads its channel, or none, times its scale
// plus its bias
struct FMaterialXSymbol
{
    EMaterialXSymbolKind Kind = EMaterialXSymbolKind::Unset;
    int32 NumComponents = 0;
    int32 Channels[4] = { -1, -1, -1, -1 };
    float Scale[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    float Bias[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

    FString File;

    /** @brief The colour space a texture is stored in, or one a constant is given in that the import can't convert */
    FString ColorSpace;

    /** @brief The address modes the texture reads with along u and v, empty for periodic */
    FString AddressModes[2];

    bool  bNormalMap = false;
    float NormalScale = 1.0f;

    /** @brief Whether the normal map's scale is one number, as the engine's is */
    bool  bEvenNormalScale = true;
    FMaterialXCoordinates Coordinates;

    /** @brief The element the reduction stopped at, and why, and the document it's in */
    FString Stopper;
    const FMaterialXDocument* StopperDocument = nullptr;
};

// An implementation graph being followed: interface names in it are the inputs of the node it implements
struct FMaterialXFrame
{
    const FMaterialXElement* Graph    = nullptr;
    const FMaterialXElement* Instance = nullptr;
    const FMaterialXElement* NodeDef  = nullptr;
    const FMaterialXFrame*   Parent   = nullptr;
};

// A node's output, or a node with no output's name, read within a frame
struct FMaterialXNodeKey
{
    const FMaterialXElement* Node  = nullptr;
    const FMaterialXFrame*   Frame = nullptr;
    FString                  Output;

    bool operator==(const FMaterialXNodeKey& Other) const
    {
        return Node == Other.Node && Frame == Other.Frame && Output == Other.Output;
    }
};

template<>
struct THash<FMaterialXNodeKey>
{
    static uint64 GetHash(const FMaterialXNodeKey& Key)
    {
        uint64 Result = THash<const FMaterialXElement*>::GetHash(Key.Node);
        HashCombine<const FMaterialXFrame*>(Result, Key.Frame);
        HashCombine<FString>(Result, Key.Output);
        return Result;
    }
};

// Colours linear in another space as linear Rec. 709, for row vectors, as MaterialX's cmlib has them
static constexpr float AP1_TO_REC709[9]        = { 1.705050992658f, -0.130256417507f, -0.024003356805f, -0.621792120657f, 1.140804736575f, -0.128968976065f, -0.083258872001f, -0.010548319068f, 1.15297233287f };
static constexpr float ADOBE_RGB_TO_REC709[9]  = { 1.39835574f, 0.0f, 0.0f, -0.398355744f, 1.0f, -0.0429289893f, 0.0f, 0.0f, 1.04292899f };
static constexpr float DISPLAY_P3_TO_REC709[9] = { 1.22493029f, -0.04205868f, -0.01964128f, -0.22492968f, 1.04205894f, -0.07864794f, 0.00000006f, -0.00000001f, 1.09828925f };

// The exponents of the encoded spaces, where SRGB_CURVE stands for the sRGB curve
static constexpr float SRGB_CURVE      = 0.0f;
static constexpr float ADOBE_RGB_GAMMA = 563.0f / 256.0f;

struct FMaterialXColorSpace
{
    const CHAR_T* Name;
    float         Gamma;
    const float*  ToRec709;
};

// The colour spaces a constant is converted from, by MaterialX's names and those of the ASWF's interoperability forum
static constexpr FMaterialXColorSpace COLOR_SPACES[] =
{
    { TEXT("srgb_texture"),        SRGB_CURVE,     nullptr           },
    { TEXT("srgb_rec709_scene"),   SRGB_CURVE,     nullptr           },
    { TEXT("g18_rec709"),          1.8f,          nullptr           },
    { TEXT("g18_rec709_scene"),    1.8f,          nullptr           },
    { TEXT("gamma18"),             1.8f,          nullptr           },
    { TEXT("g22_rec709"),          2.2f,          nullptr           },
    { TEXT("g22_rec709_scene"),    2.2f,          nullptr           },
    { TEXT("gamma22"),             2.2f,          nullptr           },
    { TEXT("rec709_display"),      2.4f,          nullptr           },
    { TEXT("gamma24"),             2.4f,          nullptr           },
    { TEXT("acescg"),              1.0f,          AP1_TO_REC709       },
    { TEXT("lin_ap1"),             1.0f,          AP1_TO_REC709       },
    { TEXT("lin_ap1_scene"),       1.0f,          AP1_TO_REC709       },
    { TEXT("g22_ap1"),             2.2f,          AP1_TO_REC709       },
    { TEXT("g22_ap1_scene"),       2.2f,          AP1_TO_REC709       },
    { TEXT("srgb_ap1_scene"),      SRGB_CURVE,     AP1_TO_REC709       },
    { TEXT("lin_adobergb"),        1.0f,          ADOBE_RGB_TO_REC709  },
    { TEXT("lin_adobergb_scene"),  1.0f,          ADOBE_RGB_TO_REC709  },
    { TEXT("adobergb"),            ADOBE_RGB_GAMMA, ADOBE_RGB_TO_REC709  },
    { TEXT("g22_adobergb_scene"),  ADOBE_RGB_GAMMA, ADOBE_RGB_TO_REC709  },
    { TEXT("lin_displayp3"),       1.0f,          DISPLAY_P3_TO_REC709 },
    { TEXT("lin_p3d65_scene"),     1.0f,          DISPLAY_P3_TO_REC709 },
    { TEXT("srgb_displayp3"),      SRGB_CURVE,     DISPLAY_P3_TO_REC709 },
    { TEXT("srgb_p3d65_scene"),    SRGB_CURVE,     DISPLAY_P3_TO_REC709 },
};

// Spaces whose textures are stored with the sRGB curve or a display gamma, which the engine decodes as sRGB
static bool IsSRGBColorSpace(const FString& ColorSpace)
{
    const FString Name = ColorSpace.ToLower();
    if (Name.IsEmpty() || Name.StartsWith(TEXT("lin")) || Name.Contains(TEXT("linear")) || Name == TEXT("raw") || Name == TEXT("acescg") || Name == TEXT("data"))
    {
        return false;
    }

    return Name.Contains(TEXT("srgb")) || Name.StartsWith(TEXT("g22")) || Name.StartsWith(TEXT("g18")) || Name.Contains(TEXT("display")) || Name.Contains(TEXT("gamma"));
}

static bool HasRec709Primaries(const FString& ColorSpace)
{
    const FString Name = ColorSpace.ToLower();
    return Name.IsEmpty() || Name.Contains(TEXT("rec709")) || Name == TEXT("srgb_texture") || Name == TEXT("lin_srgb") || Name == TEXT("raw") || Name == TEXT("srgb")
        || Name == TEXT("data") || Name == TEXT("none") || Name.StartsWith(TEXT("utility"));
}

// A constant colour's space undone, leaving it linear Rec. 709, its alpha as it is; a space the table hasn't is read by its name as a
// texture's is, and kept in the symbol where its primaries are others
static void DecodeColor(FMaterialXSymbol& Symbol, const FString& ColorSpace)
{
    const FString Name = ColorSpace.ToLower();
    float         Gamma    = IsSRGBColorSpace(ColorSpace) ? SRGB_CURVE : 1.0f;
    const float*  ToRec709 = nullptr;
    bool          bKnown   = HasRec709Primaries(ColorSpace);
    for (const FMaterialXColorSpace& Space : COLOR_SPACES)
    {
        if (Name == Space.Name)
        {
            Gamma    = Space.Gamma;
            ToRec709 = Space.ToRec709;
            bKnown   = true;
        }
    }

    float Color[3];
    for (int32 Index = 0; Index < 3; ++Index)
    {
        const float Value = Symbol.Bias[Index];
        Color[Index] = Gamma == 1.0f ? Value : Gamma == SRGB_CURVE ? FSourceVertex::DecodeSRGB(Value) : std::pow(Math::Max(Value, 0.0f), Gamma);
    }

    for (int32 Index = 0; Index < 3; ++Index)
    {
        Symbol.Bias[Index] = ToRec709 ? Color[0] * ToRec709[Index] + Color[1] * ToRec709[3 + Index] + Color[2] * ToRec709[6 + Index] : Color[Index];
    }

    Symbol.ColorSpace = bKnown ? FString() : ColorSpace;
}

static int32 GetNumComponents(const FString& Type)
{
    if (Type == TEXT("float") || Type == TEXT("integer") || Type == TEXT("boolean"))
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

// A value's numbers, separated by commas and spaces as MaterialX writes them
static TArray<float> ParseNumbers(const FString& Value)
{
    TArray<float> Numbers;
    int32 Index = 0;
    while (Index < Value.Length())
    {
        while (Index < Value.Length() && (Value[Index] == ',' || Value[Index] == ' '))
        {
            ++Index;
        }

        const int32 Start = Index;
        while (Index < Value.Length() && Value[Index] != ',' && Value[Index] != ' ')
        {
            ++Index;
        }

        if (Index > Start)
        {
            const FString Token = Value.SubString(Start, Index - Start);
            Numbers.Add(static_cast<float>(CString::Strtod(*Token, nullptr)));
        }
    }

    return Numbers;
}

static FMaterialXSymbol MakeUnreduced(const FMaterialXElement& Element, const CHAR_T* Reason)
{
    FMaterialXSymbol Symbol;
    Symbol.Kind    = EMaterialXSymbolKind::Unreduced;
    Symbol.Stopper = FString::Printf(TEXT("%s (%s), %s"), *Element.GetNamePath(), *Element.GetCategory(), Reason);
    Symbol.StopperDocument = &Element.GetDocument();
    return Symbol;
}

static FMaterialXSymbol MakeConstant(float Value)
{
    FMaterialXSymbol Symbol;
    Symbol.Kind          = EMaterialXSymbolKind::Constant;
    Symbol.NumComponents = 1;
    Symbol.Bias[0]       = Value;
    return Symbol;
}

static FMaterialXSymbol MakeConstant(const FMaterialXElement& Port, const FString& Value, const FString& Type)
{
    const int32 NumComponents = GetNumComponents(Type);
    if (NumComponents == 0)
    {
        return MakeUnreduced(Port, TEXT("whose type isn't a number"));
    }

    FMaterialXSymbol Symbol;
    Symbol.Kind          = EMaterialXSymbolKind::Constant;
    Symbol.NumComponents = NumComponents;
    if (Type == TEXT("boolean"))
    {
        Symbol.Bias[0] = Value == TEXT("true") ? 1.0f : 0.0f;
        return Symbol;
    }

    const TArray<float> Numbers = ParseNumbers(Value);
    for (int32 Index = 0; Index < NumComponents; ++Index)
    {
        Symbol.Bias[Index] = Numbers.IsEmpty() ? 0.0f : Numbers[Index < Numbers.Size() ? Index : 0];
    }

    if (Type == TEXT("color3") || Type == TEXT("color4"))
    {
        DecodeColor(Symbol, Port.GetActiveColorSpace());
    }

    return Symbol;
}

// A single-component symbol repeated to fill more components, as MaterialX's float-argument nodes broadcast one
static FMaterialXSymbol Broadcast(const FMaterialXSymbol& Symbol, int32 NumComponents)
{
    if (Symbol.NumComponents != 1 || NumComponents <= 1 || Symbol.Kind == EMaterialXSymbolKind::Coordinates)
    {
        return Symbol;
    }

    FMaterialXSymbol Result = Symbol;
    Result.NumComponents = NumComponents;
    for (int32 Index = 1; Index < NumComponents; ++Index)
    {
        Result.Channels[Index] = Symbol.Channels[0];
        Result.Scale[Index]    = Symbol.Scale[0];
        Result.Bias[Index]     = Symbol.Bias[0];
    }

    return Result;
}

static FMaterialXSymbol GetComponent(const FMaterialXSymbol& Symbol, int32 Component, const FMaterialXElement& Node)
{
    if (Symbol.Kind != EMaterialXSymbolKind::Constant && Symbol.Kind != EMaterialXSymbolKind::Texture)
    {
        return Symbol.Kind == EMaterialXSymbolKind::Coordinates ? MakeUnreduced(Node, TEXT("which takes a component of texture coordinates")) : Symbol;
    }

    if (Component < 0 || Component >= Symbol.NumComponents)
    {
        return MakeUnreduced(Node, TEXT("which takes a component its input doesn't have"));
    }

    if (Symbol.Kind == EMaterialXSymbolKind::Constant || Symbol.Channels[Component] < 0)
    {
        return MakeConstant(Symbol.Bias[Component]);
    }

    FMaterialXSymbol Result = Symbol;
    Result.NumComponents = 1;
    Result.Channels[0]   = Symbol.Channels[Component];
    Result.Scale[0]      = Symbol.Scale[Component];
    Result.Bias[0]       = Symbol.Bias[Component];
    return Result;
}

static bool IsSameTexture(const FMaterialXSymbol& A, const FMaterialXSymbol& B)
{
    return A.File == B.File && A.ColorSpace == B.ColorSpace && A.bNormalMap == B.bNormalMap && A.Coordinates == B.Coordinates;
}

static int32 GetOutputComponent(const FString& OutputName)
{
    static constexpr const CHAR_T* Names[4][2] = { { TEXT("outr"), TEXT("outx") }, { TEXT("outg"), TEXT("outy") }, { TEXT("outb"), TEXT("outz") }, { TEXT("outa"), TEXT("outw") } };
    for (int32 Index = 0; Index < 4; ++Index)
    {
        if (OutputName == Names[Index][0] || OutputName == Names[Index][1])
        {
            return Index;
        }
    }

    return -1;
}

enum class EMaterialXOperation : uint8
{
    Add,
    Subtract,
    Multiply,
    Divide,
};

struct FMaterialXOperationNode
{
    const CHAR_T*       Category;
    EMaterialXOperation Operation;
};

static float Apply(EMaterialXOperation Operation, float A, float B)
{
    switch (Operation)
    {
    case EMaterialXOperation::Add:      return A + B;
    case EMaterialXOperation::Subtract: return A - B;
    case EMaterialXOperation::Multiply: return A * B;
    default:                            return B != 0.0f ? A / B : 0.0f;
    }
}

// Texture coordinates moved by a constant: the transform's rows scaled or offset
static FMaterialXSymbol TransformCoordinates(EMaterialXOperation Operation, const FMaterialXSymbol& Coordinates, const FMaterialXSymbol& Constant, bool bConstantFirst,
                                             const FMaterialXElement& Node)
{
    FMaterialXSymbol Result = Coordinates;
    float* const Transform = Result.Coordinates.Transform;
    for (int32 Row = 0; Row < 2; ++Row)
    {
        const float Value = Constant.Bias[Constant.NumComponents > 1 ? Row : 0];
        float* const Elements = Transform + Row * 3;
        switch (Operation)
        {
        case EMaterialXOperation::Multiply:
            Elements[0] *= Value;
            Elements[1] *= Value;
            Elements[2] *= Value;
            break;
        case EMaterialXOperation::Divide:
            if (bConstantFirst || Value == 0.0f)
            {
                return MakeUnreduced(Node, TEXT("which divides by texture coordinates"));
            }

            Elements[0] /= Value;
            Elements[1] /= Value;
            Elements[2] /= Value;
            break;
        case EMaterialXOperation::Add:
            Elements[2] += Value;
            break;
        case EMaterialXOperation::Subtract:
            if (bConstantFirst)
            {
                Elements[0] = -Elements[0];
                Elements[1] = -Elements[1];
                Elements[2] = Value - Elements[2];
            }
            else
            {
                Elements[2] -= Value;
            }

            break;
        }
    }

    return Result;
}

static FMaterialXSymbol Combine(EMaterialXOperation Operation, FMaterialXSymbol A, FMaterialXSymbol B, const FMaterialXElement& Node)
{
    if (A.Kind == EMaterialXSymbolKind::Unreduced)
    {
        return A;
    }

    if (B.Kind == EMaterialXSymbolKind::Unreduced)
    {
        return B;
    }

    if (A.Kind == EMaterialXSymbolKind::Unset || B.Kind == EMaterialXSymbolKind::Unset)
    {
        return MakeUnreduced(Node, TEXT("which has an input with no value"));
    }

    if (A.Kind == EMaterialXSymbolKind::Coordinates && B.Kind == EMaterialXSymbolKind::Constant)
    {
        return TransformCoordinates(Operation, A, B, false, Node);
    }

    if (A.Kind == EMaterialXSymbolKind::Constant && B.Kind == EMaterialXSymbolKind::Coordinates)
    {
        return TransformCoordinates(Operation, B, A, true, Node);
    }

    const int32 NumComponents = A.NumComponents > B.NumComponents ? A.NumComponents : B.NumComponents;
    A = Broadcast(A, NumComponents);
    B = Broadcast(B, NumComponents);
    if (A.NumComponents != B.NumComponents || A.Kind == EMaterialXSymbolKind::Coordinates || B.Kind == EMaterialXSymbolKind::Coordinates)
    {
        return MakeUnreduced(Node, TEXT("which combines values of different sizes"));
    }

    if (A.Kind == EMaterialXSymbolKind::Constant && B.Kind == EMaterialXSymbolKind::Constant)
    {
        for (int32 Index = 0; Index < NumComponents; ++Index)
        {
            A.Bias[Index] = Apply(Operation, A.Bias[Index], B.Bias[Index]);
        }

        A.ColorSpace = A.ColorSpace.IsEmpty() ? B.ColorSpace : A.ColorSpace;
        return A;
    }

    if (A.Kind == EMaterialXSymbolKind::Texture && B.Kind == EMaterialXSymbolKind::Texture)
    {
        return MakeUnreduced(Node, TEXT("which combines two textures"));
    }

    // A texture with a constant: x * s + b with the constant folded into s and b
    const bool bTextureFirst = A.Kind == EMaterialXSymbolKind::Texture;
    FMaterialXSymbol Result = bTextureFirst ? A : B;
    const FMaterialXSymbol& Constant = bTextureFirst ? B : A;
    for (int32 Index = 0; Index < NumComponents; ++Index)
    {
        const float Value = Constant.Bias[Index];
        switch (Operation)
        {
        case EMaterialXOperation::Multiply:
            Result.Scale[Index] *= Value;
            Result.Bias[Index]  *= Value;
            break;
        case EMaterialXOperation::Divide:
            if (!bTextureFirst || Value == 0.0f)
            {
                return MakeUnreduced(Node, TEXT("which divides by a texture"));
            }

            Result.Scale[Index] /= Value;
            Result.Bias[Index]  /= Value;
            break;
        case EMaterialXOperation::Add:
            Result.Bias[Index] += Value;
            break;
        case EMaterialXOperation::Subtract:
            if (bTextureFirst)
            {
                Result.Bias[Index] -= Value;
            }
            else
            {
                Result.Scale[Index] = -Result.Scale[Index];
                Result.Bias[Index]  = Value - Result.Bias[Index];
            }

            break;
        }
    }

    return Result;
}

// mix: fg * mix + bg * (1 - mix), with a constant mix
static FMaterialXSymbol Mix(FMaterialXSymbol Foreground, FMaterialXSymbol Background, const FMaterialXSymbol& Amount, const FMaterialXElement& Node)
{
    if (Amount.Kind != EMaterialXSymbolKind::Constant)
    {
        return Amount.Kind == EMaterialXSymbolKind::Unreduced ? Amount : MakeUnreduced(Node, TEXT("whose mix isn't a constant"));
    }

    const int32 NumComponents = Foreground.NumComponents > Background.NumComponents ? Foreground.NumComponents : Background.NumComponents;
    const FMaterialXSymbol Weights = Broadcast(Amount, NumComponents);
    bool bAllOne = true;
    bool bAllZero = true;
    for (int32 Index = 0; Index < Weights.NumComponents; ++Index)
    {
        bAllOne  = bAllOne && Weights.Bias[Index] == 1.0f;
        bAllZero = bAllZero && Weights.Bias[Index] == 0.0f;
    }

    if (bAllOne)
    {
        return Foreground;
    }

    if (bAllZero)
    {
        return Background;
    }

    FMaterialXSymbol Inverse = Weights;
    for (int32 Index = 0; Index < Inverse.NumComponents; ++Index)
    {
        Inverse.Bias[Index] = 1.0f - Inverse.Bias[Index];
    }

    const FMaterialXSymbol WeightedForeground = Combine(EMaterialXOperation::Multiply, Foreground, Weights, Node);
    const FMaterialXSymbol WeightedBackground = Combine(EMaterialXOperation::Multiply, Background, Inverse, Node);
    if (WeightedForeground.Kind == EMaterialXSymbolKind::Texture && WeightedBackground.Kind == EMaterialXSymbolKind::Texture)
    {
        return MakeUnreduced(Node, TEXT("which mixes two textures"));
    }

    return Combine(EMaterialXOperation::Add, WeightedForeground, WeightedBackground, Node);
}

// Follows one input through its graph. A node read more than once is followed once, so a graph takes as long as it has nodes
class FMaterialXReducer : public FNonCopyable
{
public:
    // The element holding a uniform input's value, such as an image's filename, through the interface names it's passed down by
    static const FMaterialXElement* FindUniform(const FMaterialXElement& Node, const CHAR_T* Name, const FMaterialXFrame* Frame)
    {
        const FMaterialXElement* Input = Node.GetInput(Name);
        if (!Input)
        {
            const FMaterialXElement* NodeDef = Node.GetNodeDef();
            return NodeDef ? NodeDef->GetActiveInput(Name) : nullptr;
        }

        for (int32 Depth = 0; Input && Input->HasAttribute(TEXT("interfacename")) && Depth < MAX_REDUCTION_DEPTH; ++Depth)
        {
            const FString InterfaceName = Input->GetAttribute(TEXT("interfacename"));
            if (Frame && Input->GetAncestorGraph() == Frame->Graph)
            {
                const FMaterialXElement* InstanceInput = Frame->Instance->GetInput(InterfaceName);
                if (!InstanceInput)
                {
                    return Frame->NodeDef ? Frame->NodeDef->GetActiveInput(InterfaceName) : nullptr;
                }

                Input = InstanceInput;
                Frame = Frame->Parent;
            }
            else
            {
                Input = Input->GetInterfaceInput();
            }
        }

        return Input;
    }

    FMaterialXReducer()  = default;
    ~FMaterialXReducer() = default;

    // A node's input, or the default its definition gives it
    FMaterialXSymbol ReduceInput(const FMaterialXElement& Node, const CHAR_T* Name, const FMaterialXFrame* Frame, int32 Depth)
    {
        if (const FMaterialXElement* Input = Node.GetInput(Name))
        {
            return ReducePort(*Input, Frame, Depth + 1);
        }

        return ReduceDefault(Node, Node.GetNodeDef(), Name);
    }

private:
    // A definition's default: its value, or texture coordinates for a default geometric property that names a texture coordinate set
    static FMaterialXSymbol ReduceDefault(const FMaterialXElement& Context, const FMaterialXElement* NodeDef, const FString& Name)
    {
        const FMaterialXElement* Input = NodeDef ? NodeDef->GetActiveInput(Name) : nullptr;
        if (!Input)
        {
            return FMaterialXSymbol();
        }

        if (Input->HasValue())
        {
            return MakeConstant(*Input, Input->GetValueString(), Input->GetType());
        }

        const FString& GeomProp = Input->GetAttribute(TEXT("defaultgeomprop"));
        const FMaterialXElement* Definition = GeomProp.IsEmpty() ? nullptr : Context.GetDocument().GetRoot().GetChildOfClass(EMaterialXElementClass::GeomPropDef, GeomProp);
        if (Definition && Definition->GetAttribute(TEXT("geomprop")) == TEXT("texcoord"))
        {
            FMaterialXSymbol Symbol;
            Symbol.Kind          = EMaterialXSymbolKind::Coordinates;
            Symbol.NumComponents = 2;
            Symbol.Coordinates.Index = CString::Strtoi(*Definition->GetAttribute(TEXT("index")), nullptr, 10);
            return Symbol;
        }

        return FMaterialXSymbol();
    }

    static const FMaterialXElement* FindImplementationGraph(const FMaterialXElement& Node, const FMaterialXElement* NodeDef)
    {
        if (!NodeDef)
        {
            return nullptr;
        }

        const FMaterialXDocument& Document = Node.GetDocument();
        TArray<FMaterialXElement*> Implementations = Document.GetMatchingImplementations(NodeDef->GetQualifiedName(NodeDef->GetName()));
        Implementations.Append(Document.GetMatchingImplementations(NodeDef->GetName()));
        for (const FMaterialXElement* Implementation : Implementations)
        {
            if (Implementation->GetClass() == EMaterialXElementClass::NodeGraph && Implementation->GetAttribute(TEXT("target")).IsEmpty())
            {
                return Implementation;
            }
        }

        return nullptr;
    }

    FMaterialXSymbol ReducePort(const FMaterialXElement& Port, const FMaterialXFrame* Frame, int32 Depth)
    {
        if (Depth > MAX_REDUCTION_DEPTH)
        {
            return MakeUnreduced(Port, TEXT("where the graph goes too deep"));
        }

        if (Port.HasAttribute(TEXT("interfacename")))
        {
            const FString& InterfaceName = Port.GetAttribute(TEXT("interfacename"));
            if (Frame && Port.GetAncestorGraph() == Frame->Graph)
            {
                if (const FMaterialXElement* InstanceInput = Frame->Instance->GetInput(InterfaceName))
                {
                    return ReducePort(*InstanceInput, Frame->Parent, Depth + 1);
                }

                return ReduceDefault(*Frame->Instance, Frame->NodeDef, InterfaceName);
            }

            const FMaterialXElement* GraphInput = Port.GetInterfaceInput();
            return GraphInput ? ReducePort(*GraphInput, Frame, Depth + 1) : FMaterialXSymbol();
        }

        if (Port.HasAttribute(TEXT("nodegraph")) || (Port.HasAttribute(TEXT("output")) && !Port.HasAttribute(TEXT("nodename"))))
        {
            const FMaterialXElement* Output = Port.GetConnectedOutput();
            return Output ? ReducePort(*Output, Frame, Depth + 1) : MakeUnreduced(Port, TEXT("which connects to an output that isn't there"));
        }

        if (Port.HasAttribute(TEXT("nodename")))
        {
            const FMaterialXElement* Node = Port.GetConnectedNode();
            return Node ? ReduceNode(*Node, Port.GetAttribute(TEXT("output")), Frame, Depth + 1) : MakeUnreduced(Port, TEXT("which connects to a node that isn't there"));
        }

        return Port.HasValue() ? MakeConstant(Port, Port.GetValueString(), Port.GetType()) : FMaterialXSymbol();
    }

    FMaterialXSymbol ReduceNode(const FMaterialXElement& Node, const FString& OutputName, const FMaterialXFrame* Frame, int32 Depth)
    {
        const FMaterialXNodeKey Key = { &Node, Frame, OutputName };
        if (const FMaterialXSymbol* Existing = Reduced.Find(Key))
        {
            return *Existing;
        }

        if (Depth > MAX_REDUCTION_DEPTH || Reduced.Size() >= MAX_REDUCED_NODES)
        {
            return MakeUnreduced(Node, Depth > MAX_REDUCTION_DEPTH ? TEXT("where the graph goes too deep") : TEXT("where the graph has too many nodes"));
        }

        // What it reads finds this in its place until it's followed
        Reduced.Add(Key, MakeUnreduced(Node, TEXT("which reads its own output")));
        FMaterialXSymbol Result = FollowNode(Node, OutputName, Frame, Depth);
        Reduced[Key] = Result;
        return Result;
    }

    FMaterialXSymbol FollowNode(const FMaterialXElement& Node, const FString& OutputName, const FMaterialXFrame* Frame, int32 Depth)
    {
        const FString& Category = Node.GetCategory();
        const FMaterialXElement* NodeDef = Node.GetNodeDef();
        FString OutputType = Node.GetType();
        if (OutputType == TEXT("multioutput") && NodeDef)
        {
            const TArray<FMaterialXElement*> Outputs = NodeDef->GetActiveOutputs();
            const FMaterialXElement* Output = OutputName.IsEmpty() ? (Outputs.IsEmpty() ? nullptr : Outputs[0]) : NodeDef->GetActiveOutput(OutputName);
            OutputType = Output ? Output->GetType() : FString();
        }

        const int32 NumComponents = GetNumComponents(OutputType);
        const auto In = [&](const CHAR_T* Name)
        {
            return ReduceInput(Node, Name, Frame, Depth);
        };

        if (Category == TEXT("constant"))
        {
            return In(TEXT("value"));
        }

        if (Category == TEXT("dot"))
        {
            return In(TEXT("in"));
        }

        if (Category == TEXT("image"))
        {
            return ReduceImage(Node, NumComponents, Frame, Depth);
        }

        // The geometry's own normal, tangent and bitangent: what a surface's normal is without a normal map
        if (Category == TEXT("normal") || Category == TEXT("tangent") || Category == TEXT("bitangent"))
        {
            return FMaterialXSymbol();
        }

        if (Category == TEXT("texcoord"))
        {
            const FMaterialXSymbol Index = In(TEXT("index"));
            FMaterialXSymbol Symbol;
            Symbol.Kind              = EMaterialXSymbolKind::Coordinates;
            Symbol.NumComponents     = 2;
            Symbol.Coordinates.Index = Index.Kind == EMaterialXSymbolKind::Constant ? static_cast<int32>(Index.Bias[0]) : 0;
            return NumComponents == 2 ? Symbol : MakeUnreduced(Node, TEXT("which isn't two-dimensional"));
        }

        if (Category == TEXT("geompropvalue"))
        {
            const FMaterialXElement* GeomProp = FindUniform(Node, TEXT("geomprop"), Frame);
            if (NumComponents != 2 || !GeomProp || GeomProp->GetValueString().IsEmpty())
            {
                return MakeUnreduced(Node, TEXT("which reads geometry other than texture coordinates"));
            }

            FMaterialXSymbol Symbol;
            Symbol.Kind             = EMaterialXSymbolKind::Coordinates;
            Symbol.NumComponents    = 2;
            Symbol.Coordinates.Name = GeomProp->GetValueString();
            return Symbol;
        }

        if (Category == TEXT("normalmap"))
        {
            FMaterialXSymbol Symbol = In(TEXT("in"));
            if (Symbol.Kind != EMaterialXSymbolKind::Texture)
            {
                return Symbol.Kind == EMaterialXSymbolKind::Unreduced ? Symbol : MakeUnreduced(Node, TEXT("whose input isn't a texture"));
            }

            const FMaterialXSymbol Scale = In(TEXT("scale"));
            Symbol.bNormalMap       = true;
            Symbol.NormalScale      = Scale.Kind == EMaterialXSymbolKind::Constant ? Scale.Bias[0] : 1.0f;
            Symbol.bEvenNormalScale = Scale.Kind == EMaterialXSymbolKind::Unset || (Scale.Kind == EMaterialXSymbolKind::Constant && (Scale.NumComponents < 2 || Scale.Bias[1] == Scale.Bias[0]));
            return Symbol;
        }

        if (Category.EndsWith(TEXT("_to_lin_rec709")))
        {
            // A colour space conversion: a texture is read in that space, and a constant converted from it
            FMaterialXSymbol Symbol     = In(TEXT("in"));
            const FString    ColorSpace = Category.SubString(0, Category.Length() - 14);
            if (Symbol.Kind == EMaterialXSymbolKind::Texture)
            {
                Symbol.ColorSpace = ColorSpace;
            }
            else if (Symbol.Kind == EMaterialXSymbolKind::Constant && Symbol.NumComponents >= 3)
            {
                DecodeColor(Symbol, ColorSpace);
            }

            return Symbol;
        }

        if (Category == TEXT("extract"))
        {
            const FMaterialXSymbol Index = In(TEXT("index"));
            return GetComponent(In(TEXT("in")), Index.Kind == EMaterialXSymbolKind::Constant ? static_cast<int32>(Index.Bias[0]) : -1, Node);
        }

        if (Category == TEXT("separate2") || Category == TEXT("separate3") || Category == TEXT("separate4"))
        {
            return GetComponent(In(TEXT("in")), GetOutputComponent(OutputName), Node);
        }

        if (Category == TEXT("combine2") || Category == TEXT("combine3") || Category == TEXT("combine4"))
        {
            return CombineComponents(Node, Category[Category.Length() - 1] - '0', Frame, Depth);
        }

        static constexpr FMaterialXOperationNode Operations[] =
        {
            { TEXT("add"), EMaterialXOperation::Add }, { TEXT("subtract"), EMaterialXOperation::Subtract },
            { TEXT("multiply"), EMaterialXOperation::Multiply }, { TEXT("divide"), EMaterialXOperation::Divide },
        };

        for (const FMaterialXOperationNode& Entry : Operations)
        {
            if (Category == Entry.Category && NumComponents > 0)
            {
                return Combine(Entry.Operation, In(TEXT("in1")), In(TEXT("in2")), Node);
            }
        }

        if (Category == TEXT("invert") && NumComponents > 0)
        {
            return Combine(EMaterialXOperation::Subtract, In(TEXT("amount")), In(TEXT("in")), Node);
        }

        if (Category == TEXT("mix") && NumComponents > 0)
        {
            return Mix(In(TEXT("fg")), In(TEXT("bg")), In(TEXT("mix")), Node);
        }

        if (Category == TEXT("switch") && NumComponents > 0)
        {
            const FMaterialXSymbol Which = In(TEXT("which"));
            if (Which.Kind != EMaterialXSymbolKind::Constant)
            {
                return MakeUnreduced(Node, TEXT("whose which isn't a constant"));
            }

            const int32 Selected = Which.Bias[0] < 0.0f ? 0 : (Which.Bias[0] > 9.0f ? 9 : static_cast<int32>(Which.Bias[0]));
            const FString InputName = FString::Printf(TEXT("in%d"), Selected + 1);
            return In(*InputName);
        }

        if (Category == TEXT("rotate2d"))
        {
            FMaterialXSymbol Symbol = In(TEXT("in"));
            const FMaterialXSymbol Amount = In(TEXT("amount"));
            if (Symbol.Kind != EMaterialXSymbolKind::Coordinates || Amount.Kind != EMaterialXSymbolKind::Constant)
            {
                return MakeUnreduced(Node, TEXT("which rotates something other than texture coordinates by a constant"));
            }

            // rotate2d's (ca x + sa y, -sa x + ca y), applied after the transform so far
            const float Sine   = std::sin(Amount.Bias[0] * DEGREES_TO_RADIANS);
            const float Cosine = std::cos(Amount.Bias[0] * DEGREES_TO_RADIANS);
            float* const Transform = Symbol.Coordinates.Transform;
            for (int32 Column = 0; Column < 3; ++Column)
            {
                const float U = Transform[Column];
                const float V = Transform[3 + Column];
                Transform[Column]     = Cosine * U + Sine * V;
                Transform[3 + Column] = -Sine * U + Cosine * V;
            }

            return Symbol;
        }

        // Anything else MaterialX implements as a graph of other nodes is followed through that graph
        if (const FMaterialXElement* Graph = FindImplementationGraph(Node, NodeDef))
        {
            const TArray<FMaterialXElement*> Outputs = Graph->GetOutputs();
            const FMaterialXElement* Output = OutputName.IsEmpty() ? (Outputs.IsEmpty() ? nullptr : Outputs[0]) : Graph->GetOutput(OutputName);
            if (!Output)
            {
                return MakeUnreduced(Node, TEXT("whose implementation has no such output"));
            }

            // Where the implementation stops in a library's own graph, the node it implements is what the warning names
            const FMaterialXSymbol Result = ReducePort(*Output, &FindOrAddFrame(*Graph, Node, NodeDef, Frame), Depth + 1);
            if (Result.Kind == EMaterialXSymbolKind::Unreduced && Result.StopperDocument != &Node.GetDocument())
            {
                return MakeUnreduced(Node, TEXT("which the import doesn't follow through its implementation"));
            }

            return Result;
        }

        return MakeUnreduced(Node, TEXT("which the import doesn't follow"));
    }

    // One frame for all of a node's outputs, so the nodes they share within its implementation are followed once
    const FMaterialXFrame& FindOrAddFrame(const FMaterialXElement& Graph, const FMaterialXElement& Node, const FMaterialXElement* NodeDef, const FMaterialXFrame* Parent)
    {
        const FMaterialXNodeKey Key = { &Node, Parent, FString() };
        if (const TUniquePtr<FMaterialXFrame>* Existing = Frames.Find(Key))
        {
            return **Existing;
        }

        TUniquePtr<FMaterialXFrame> Frame = MakeUniquePtr<FMaterialXFrame>();
        Frame->Graph    = &Graph;
        Frame->Instance = &Node;
        Frame->NodeDef  = NodeDef;
        Frame->Parent   = Parent;
        return *Frames.Add(Key, ::Move(Frame));
    }

    FMaterialXSymbol ReduceImage(const FMaterialXElement& Node, int32 NumComponents, const FMaterialXFrame* Frame, int32 Depth)
    {
        if (NumComponents == 0)
        {
            return MakeUnreduced(Node, TEXT("whose type isn't a number"));
        }

        const FMaterialXElement* FileInput = FindUniform(Node, TEXT("file"), Frame);
        const FString File = FileInput ? FileInput->GetResolvedValueString() : FString();
        if (File.IsEmpty())
        {
            return ReduceInput(Node, TEXT("default"), Frame, Depth);
        }

        FMaterialXSymbol Symbol;
        Symbol.Kind          = EMaterialXSymbolKind::Texture;
        Symbol.NumComponents = NumComponents;
        Symbol.File          = File;
        Symbol.ColorSpace    = FileInput->GetActiveColorSpace();
        for (int32 Index = 0; Index < NumComponents; ++Index)
        {
            Symbol.Channels[Index] = Index;
        }

        const FMaterialXSymbol Coordinates = ReduceInput(Node, TEXT("texcoord"), Frame, Depth);
        if (Coordinates.Kind == EMaterialXSymbolKind::Coordinates)
        {
            Symbol.Coordinates = Coordinates.Coordinates;
        }
        else if (Coordinates.Kind != EMaterialXSymbolKind::Unset)
        {
            return Coordinates.Kind == EMaterialXSymbolKind::Unreduced ? Coordinates : MakeUnreduced(Node, TEXT("whose texture coordinates aren't a set of them"));
        }

        const CHAR_T* const Modes[2] = { TEXT("uaddressmode"), TEXT("vaddressmode") };
        for (int32 Axis = 0; Axis < 2; ++Axis)
        {
            const FMaterialXElement* ModeInput = FindUniform(Node, Modes[Axis], Frame);
            if (ModeInput && !ModeInput->GetValueString().IsEmpty() && ModeInput->GetValueString() != TEXT("periodic"))
            {
                Symbol.AddressModes[Axis] = ModeInput->GetValueString();
            }
        }

        return Symbol;
    }

    FMaterialXSymbol CombineComponents(const FMaterialXElement& Node, int32 NumComponents, const FMaterialXFrame* Frame, int32 Depth)
    {
        FMaterialXSymbol Result;
        Result.Kind          = EMaterialXSymbolKind::Constant;
        Result.NumComponents = NumComponents;
        bool bTexture = false;
        for (int32 Index = 0; Index < NumComponents; ++Index)
        {
            const FString InputName = FString::Printf(TEXT("in%d"), Index + 1);
            const FMaterialXSymbol Component = ReduceInput(Node, *InputName, Frame, Depth);
            if (Component.Kind == EMaterialXSymbolKind::Unreduced)
            {
                return Component;
            }

            if (Component.Kind != EMaterialXSymbolKind::Constant && Component.Kind != EMaterialXSymbolKind::Texture)
            {
                return MakeUnreduced(Node, TEXT("which has a component that isn't a number"));
            }

            if (Component.Kind == EMaterialXSymbolKind::Texture)
            {
                if (bTexture && !IsSameTexture(Result, Component))
                {
                    return MakeUnreduced(Node, TEXT("which combines channels of different textures"));
                }

                if (!bTexture)
                {
                    const int32 Channels[4] = { Result.Channels[0], Result.Channels[1], Result.Channels[2], Result.Channels[3] };
                    const float Scale[4] = { Result.Scale[0], Result.Scale[1], Result.Scale[2], Result.Scale[3] };
                    const float Bias[4] = { Result.Bias[0], Result.Bias[1], Result.Bias[2], Result.Bias[3] };
                    Result = Component;
                    Result.NumComponents = NumComponents;
                    for (int32 Earlier = 0; Earlier < 4; ++Earlier)
                    {
                        Result.Channels[Earlier] = Channels[Earlier];
                        Result.Scale[Earlier]    = Scale[Earlier];
                        Result.Bias[Earlier]     = Bias[Earlier];
                    }

                    bTexture = true;
                }

                Result.Channels[Index] = Component.Channels[0];
                Result.Scale[Index]    = Component.Scale[0];
                Result.Bias[Index]     = Component.Bias[0];
            }
            else
            {
                Result.Channels[Index] = -1;
                Result.Bias[Index]     = Component.Bias[0];
            }
        }

        return Result;
    }

    TMap<FMaterialXNodeKey, FMaterialXSymbol>            Reduced;
    TMap<FMaterialXNodeKey, TUniquePtr<FMaterialXFrame>> Frames;
};

// The inputs of each surface the import reads, with the defaults MaterialX's definitions give them for when the libraries aren't there; an
// input a surface doesn't have is null
struct FMaterialXSurfaceInputs
{
    const CHAR_T* Category;
    const CHAR_T* BaseColor;
    float         BaseColorDefault;
    const CHAR_T* BaseWeight;
    const CHAR_T* Roughness;
    float         RoughnessDefault;
    const CHAR_T* Metallic;
    float         MetallicDefault;
    const CHAR_T* Normal;
    const CHAR_T* Occlusion;
    const CHAR_T* Opacity;
    const CHAR_T* EmissionWeight;
    float         EmissionWeightDefault;
    const CHAR_T* EmissionColor;
    float         EmissionColorDefault;
    const CHAR_T* Transmission;
    const CHAR_T* IndexOfRefraction;
};

static constexpr FMaterialXSurfaceInputs SURFACE_INPUTS[] =
{
    { TEXT("standard_surface"), TEXT("base_color"), 0.8f, TEXT("base"), TEXT("specular_roughness"), 0.2f, TEXT("metalness"), 0.0f, TEXT("normal"), nullptr,
      TEXT("opacity"), TEXT("emission"), 0.0f, TEXT("emission_color"), 1.0f, TEXT("transmission"), TEXT("specular_IOR") },
    { TEXT("open_pbr_surface"), TEXT("base_color"), 0.8f, TEXT("base_weight"), TEXT("specular_roughness"), 0.3f, TEXT("base_metalness"), 0.0f, TEXT("geometry_normal"),
      nullptr, TEXT("geometry_opacity"), TEXT("emission_luminance"), 0.0f, TEXT("emission_color"), 1.0f, TEXT("transmission_weight"), TEXT("specular_ior") },
    { TEXT("gltf_pbr"), TEXT("base_color"), 1.0f, nullptr, TEXT("roughness"), 1.0f, TEXT("metallic"), 1.0f, TEXT("normal"), TEXT("occlusion"), TEXT("alpha"),
      TEXT("emissive_strength"), 1.0f, TEXT("emissive"), 0.0f, TEXT("transmission"), TEXT("ior") },
    { TEXT("UsdPreviewSurface"), TEXT("diffuseColor"), 0.18f, nullptr, TEXT("roughness"), 0.5f, TEXT("metallic"), 0.0f, TEXT("normal"), TEXT("occlusion"),
      TEXT("opacity"), nullptr, 1.0f, TEXT("emissiveColor"), 0.0f, nullptr, TEXT("ior") },
    { TEXT("disney_principled"), TEXT("baseColor"), 0.16f, nullptr, TEXT("roughness"), 0.5f, TEXT("metallic"), 0.0f, nullptr, nullptr, nullptr, nullptr, 0.0f,
      nullptr, 0.0f, TEXT("specTrans"), TEXT("ior") },

    // An unlit surface is read as a lit one of its emission colour, rough and not metallic
    { TEXT("surface_unlit"), TEXT("emission_color"), 1.0f, TEXT("emission"), nullptr, 1.0f, nullptr, 0.0f, nullptr, nullptr, TEXT("opacity"), nullptr, 0.0f,
      nullptr, 0.0f, TEXT("transmission"), nullptr },
};

// Each surface's lobes the engine's materials don't have, by the inputs that turn them on, 0 unless authored
struct FMaterialXUnreadLobes
{
    const CHAR_T* Category;
    const CHAR_T* Inputs[4];
};

static constexpr FMaterialXUnreadLobes UNREAD_LOBES[] =
{
    { TEXT("standard_surface"), { TEXT("coat"), TEXT("sheen"), TEXT("subsurface"), TEXT("thin_film_thickness") } },
    { TEXT("open_pbr_surface"), { TEXT("coat_weight"), TEXT("fuzz_weight"), TEXT("subsurface_weight"), TEXT("thin_film_weight") } },
    { TEXT("gltf_pbr"), { TEXT("clearcoat"), TEXT("sheen_color"), TEXT("iridescence"), nullptr } },
    { TEXT("UsdPreviewSurface"), { TEXT("clearcoat"), nullptr, nullptr, nullptr } },
    { TEXT("disney_principled"), { TEXT("clearcoat"), TEXT("sheen"), TEXT("subsurface"), nullptr } },
};

static ETextureChannel ToChannel(int32 Channel)
{
    return static_cast<ETextureChannel>(Channel >= 0 && Channel < 4 ? Channel : 0);
}

class FMaterialXSurfaceConverter : public FNonCopyable
{
public:
    FMaterialXSurfaceConverter(IMaterialXTextures& InTextures, FImportMaterial& InMaterial, FMaterialXCoordinates& InCoordinates)
        : Textures(InTextures)
        , Material(InMaterial)
        , Coordinates(InCoordinates)
    {
    }

    ~FMaterialXSurfaceConverter() = default;

    // The lobes a surface turns on that the import leaves out, listed in one warning: an input that's connected, or not 0
    void WarnUnreadLobes(const FMaterialXElement& Shader)
    {
        FString List;
        for (const FMaterialXUnreadLobes& Lobes : UNREAD_LOBES)
        {
            for (int32 Index = 0; Shader.GetCategory() == Lobes.Category && Index < 4 && Lobes.Inputs[Index]; ++Index)
            {
                const FMaterialXSymbol Symbol = Reduce(Shader, Lobes.Inputs[Index]);
                bool bOn = Symbol.Kind != EMaterialXSymbolKind::Unset && Symbol.Kind != EMaterialXSymbolKind::Constant;
                for (int32 Component = 0; Symbol.Kind == EMaterialXSymbolKind::Constant && Component < Symbol.NumComponents; ++Component)
                {
                    bOn = bOn || Symbol.Bias[Component] != 0.0f;
                }

                List += bOn ? FString::Printf(TEXT("%s%s"), List.IsEmpty() ? TEXT("") : TEXT(", "), Lobes.Inputs[Index]) : FString();
            }
        }

        if (!List.IsEmpty())
        {
            Textures.AddWarning(FString::Printf(TEXT("'%s' sets %s, which the import leaves out"), *Material.Name, *List));
        }
    }

    // An input the import reads only as a value, fed through a node, read as its default
    void WarnNotConstant(const FMaterialXSymbol& Symbol, const CHAR_T* Name, const CHAR_T* Default)
    {
        if (Symbol.Kind != EMaterialXSymbolKind::Unset && Symbol.Kind != EMaterialXSymbolKind::Constant)
        {
            Textures.AddWarning(FString::Printf(TEXT("'%s' feeds its %s through a node, which the import reads as %s"), *Material.Name, Name, Default));
        }
    }

    // A displacement shader's height, a texture's channel as the height map; a vector displacement or another channel is read as its red.
    // The engine's height maps have no scale of their own, so how far they displace is left out
    void ConvertDisplacement(const FMaterialXElement& Displacement)
    {
        const FMaterialXSymbol Height = Reduce(Displacement, TEXT("displacement"));
        const FMaterialXSymbol Scale  = Reduce(Displacement, TEXT("scale"));
        const bool             bUnit  = Scale.Kind == EMaterialXSymbolKind::Unset || (Scale.Kind == EMaterialXSymbolKind::Constant && Scale.Bias[0] == 1.0f);
        const bool             bPlain = Height.Kind == EMaterialXSymbolKind::Texture ? bUnit && Height.Scale[0] == 1.0f && Height.Bias[0] == 0.0f :
                                                                                       Height.Kind != EMaterialXSymbolKind::Constant || Height.Bias[0] == 0.0f;
        if (!bPlain)
        {
            Textures.AddWarning(FString::Printf(TEXT("'%s' scales or offsets its displacement, which the import leaves out"), *Material.Name));
        }

        if (Height.Kind == EMaterialXSymbolKind::Texture)
        {
            Material.Textures[EMaterialTexture::Height] = AddTexture(EMaterialTexture::Height, Height, true);
            if (Height.NumComponents != 1 || Height.Channels[0] > 0)
            {
                Textures.AddTextureWarning(FString::Printf(TEXT("'%s' displaces by more than a texture's red, which the import reads as its red"), *Material.Name));
            }
        }
        else if (Height.Kind != EMaterialXSymbolKind::Unset && Height.Kind != EMaterialXSymbolKind::Constant)
        {
            Warn(Height, TEXT("displacement"));
        }
    }

    void Convert(const FMaterialXElement& Shader, const FMaterialXSurfaceInputs& Inputs)
    {
        const bool bGLTF = Shader.GetCategory() == TEXT("gltf_pbr");
        const bool bPreviewSurface = Shader.GetCategory() == TEXT("UsdPreviewSurface");
        WarnUnreadLobes(Shader);

        // Base colour, scaled by the base weight where the surface has one
        float Weight = 1.0f;
        if (Inputs.BaseWeight)
        {
            const FMaterialXSymbol BaseWeight = Reduce(Shader, Inputs.BaseWeight);
            if (BaseWeight.Kind == EMaterialXSymbolKind::Constant)
            {
                Weight = BaseWeight.Bias[0];
            }
            else if (BaseWeight.Kind == EMaterialXSymbolKind::Texture)
            {
                Textures.AddTextureWarning(FString::Printf(TEXT("'%s' weights its base colour with a texture, which the import leaves out"), *Material.Name));
            }
            else if (BaseWeight.Kind != EMaterialXSymbolKind::Unset)
            {
                Warn(BaseWeight, Inputs.BaseWeight);
            }
        }

        const FMaterialXSymbol BaseColor = Broadcast(Reduce(Shader, Inputs.BaseColor), 3);
        Material.Diffuse = FVector3(Inputs.BaseColorDefault, Inputs.BaseColorDefault, Inputs.BaseColorDefault) * Weight;
        if (BaseColor.Kind == EMaterialXSymbolKind::Constant)
        {
            Material.Diffuse = FVector3(BaseColor.Bias[0], BaseColor.Bias[1], BaseColor.Bias[2]) * Weight;
            WarnColorSpace(BaseColor);
        }
        else if (BaseColor.Kind == EMaterialXSymbolKind::Texture && IsWholeTexture(BaseColor, 3))
        {
            Material.Textures[EMaterialTexture::Diffuse] = AddTexture(EMaterialTexture::Diffuse, BaseColor, false);
            Material.Diffuse = FVector3(BaseColor.Scale[0], BaseColor.Scale[1], BaseColor.Scale[2]) * Weight;
            BaseColorFile = BaseColor.File;
        }
        else if (BaseColor.Kind != EMaterialXSymbolKind::Unset)
        {
            Warn(BaseColor, Inputs.BaseColor);
        }

        Material.Roughness = Inputs.Roughness ? ConvertScalar(Shader, Inputs.Roughness, EMaterialTexture::Roughness, EMaterialScalar::Roughness, Inputs.RoughnessDefault) : Inputs.RoughnessDefault;
        Material.Metallic  = Inputs.Metallic ? ConvertScalar(Shader, Inputs.Metallic, EMaterialTexture::Metallic, EMaterialScalar::Metallic, Inputs.MetallicDefault) : Inputs.MetallicDefault;
        if (Inputs.Occlusion)
        {
            ConvertScalar(Shader, Inputs.Occlusion, EMaterialTexture::AmbientOcclusion, EMaterialScalar::Occlusion, 1.0f);
        }

        if (Inputs.Normal)
        {
            ConvertNormal(Shader, Inputs.Normal, bPreviewSurface);
        }

        if (Inputs.Opacity)
        {
            ConvertOpacity(Shader, Inputs, bGLTF, bPreviewSurface);
        }

        if (Inputs.EmissionColor)
        {
            ConvertEmission(Shader, Inputs);
        }

        if (Shader.GetCategory() == TEXT("surface_unlit"))
        {
            Textures.AddWarning(FString::Printf(TEXT("'%s' is unlit, which the import reads as a lit surface of its colour"), *Material.Name));
        }

        if (Inputs.IndexOfRefraction)
        {
            const FMaterialXSymbol Index = Reduce(Shader, Inputs.IndexOfRefraction);
            if (Index.Kind == EMaterialXSymbolKind::Constant)
            {
                Material.IndexOfRefraction = Index.Bias[0];
            }
            else if (Index.Kind != EMaterialXSymbolKind::Unset)
            {
                Warn(Index, Inputs.IndexOfRefraction);
            }
        }

        if (Inputs.Transmission)
        {
            ConvertTransmission(Shader, Inputs);
        }

        if (bPreviewSurface)
        {
            const FMaterialXSymbol Workflow = Reduce(Shader, TEXT("useSpecularWorkflow"));
            if (Workflow.Kind == EMaterialXSymbolKind::Constant && Workflow.Bias[0] != 0.0f)
            {
                Textures.AddWarning(FString::Printf(TEXT("'%s' uses the specular workflow, which the import reads as metallic 0"), *Material.Name));
            }
        }
    }

private:
    static FMaterialXSymbol Reduce(const FMaterialXElement& Shader, const CHAR_T* Name)
    {
        FMaterialXReducer Reducer;
        return Reducer.ReduceInput(Shader, Name, nullptr, 0);
    }

    static bool IsWholeTexture(const FMaterialXSymbol& Symbol, int32 NumComponents)
    {
        for (int32 Index = 0; Index < NumComponents; ++Index)
        {
            if (Symbol.Channels[Index] != Index || Symbol.Bias[Index] != 0.0f)
            {
                return false;
            }
        }

        return true;
    }

    void Warn(const FMaterialXSymbol& Symbol, const CHAR_T* Input)
    {
        if (Symbol.Kind == EMaterialXSymbolKind::Unreduced)
        {
            Textures.AddWarning(FString::Printf(TEXT("'%s' input %s doesn't come down to a texture or a constant at %s, so it keeps its default"), *Material.Name, Input,
                                                *Symbol.Stopper));
        }
        else
        {
            Textures.AddWarning(FString::Printf(TEXT("'%s' input %s comes down to a value the import can't use there, so it keeps its default"), *Material.Name, Input));
        }
    }

    // A constant in a space the import can't convert
    void WarnColorSpace(const FMaterialXSymbol& Constant)
    {
        if (!Constant.ColorSpace.IsEmpty())
        {
            Textures.AddWarning(FString::Printf(TEXT("'%s' has a colour in %s, which the import reads with Rec. 709 primaries"), *Material.Name, *Constant.ColorSpace));
        }
    }

    // How a texture's channel gives a scalar: times a factor, or one minus it times a factor where the scale is below 0; what a bias adds
    // beyond that is left out
    bool IsInverted(const FMaterialXSymbol& Symbol, const CHAR_T* Name, float& OutFactor)
    {
        const bool  bInvert = Symbol.Scale[0] < 0.0f;
        const float Offset  = Symbol.Bias[0] + (bInvert ? Symbol.Scale[0] : 0.0f);
        if (std::fabs(Offset) > 1.0e-4f)
        {
            Textures.AddTextureWarning(FString::Printf(TEXT("'%s' offsets its %s texture, which the import leaves out"), *Material.Name, Name));
        }

        OutFactor = std::fabs(Symbol.Scale[0]);
        return bInvert;
    }

    int32 AddTexture(EMaterialTexture::Type Slot, const FMaterialXSymbol& Symbol, bool bData)
    {
        if (!bHasCoordinates)
        {
            Coordinates     = Symbol.Coordinates;
            bHasCoordinates = true;
        }
        else if (!(Coordinates == Symbol.Coordinates) && !bWarnedCoordinates)
        {
            Textures.AddTextureWarning(FString::Printf(TEXT("'%s' reads its textures through different texture coordinates, so they all read the first texture's"), *Material.Name));
            bWarnedCoordinates = true;
        }

        // Its address modes wrap the material where it's the base colour or the first to say: clamp, mirror, and constant as a black border
        const auto ToWrap = [](const FString& Mode)
        {
            return Mode == TEXT("clamp") ? EMaterialTextureWrap::Clamp : Mode == TEXT("mirror") ? EMaterialTextureWrap::Mirror : Mode == TEXT("constant") ? EMaterialTextureWrap::Border :
                   EMaterialTextureWrap::Repeat;
        };

        if (!ImportScenes::SetTextureWrap(Material, Slot, ToWrap(Symbol.AddressModes[0]), ToWrap(Symbol.AddressModes[1])) && !bWarnedAddressMode)
        {
            Textures.AddTextureWarning(FString::Printf(TEXT("'%s' wraps its textures in more than one way, which its one sampler can't, so it wraps them as its base colour does"), *Material.Name));
            bWarnedAddressMode = true;
        }

        if (!bData && !HasRec709Primaries(Symbol.ColorSpace) && !bWarnedColorSpace)
        {
            Textures.AddTextureWarning(FString::Printf(TEXT("'%s' has a texture in %s, which the import reads with Rec. 709 primaries"), *Material.Name, *Symbol.ColorSpace));
            bWarnedColorSpace = true;
        }

        return Textures.AddTexture(Material, Slot, Symbol.File, bData || !IsSRGBColorSpace(Symbol.ColorSpace));
    }

    // A scalar input: its constant, or a texture channel times a factor, or one minus it for a texture inverted
    float ConvertScalar(const FMaterialXElement& Shader, const CHAR_T* Name, EMaterialTexture::Type Slot, EMaterialScalar::Type Scalar, float Default)
    {
        const FMaterialXSymbol Symbol = Reduce(Shader, Name);
        if (Symbol.Kind == EMaterialXSymbolKind::Constant)
        {
            return Symbol.Bias[0];
        }

        if (Symbol.Kind == EMaterialXSymbolKind::Texture && Symbol.Channels[0] >= 0)
        {
            float      Factor  = 1.0f;
            const bool bInvert = IsInverted(Symbol, Name, Factor);
            Material.Textures[Slot] = AddTexture(Slot, Symbol, true);
            Material.Routes[Scalar] = FMaterialSourceRoute(Slot, ToChannel(Symbol.Channels[0]), bInvert);
            return Factor;
        }

        if (Symbol.Kind != EMaterialXSymbolKind::Unset)
        {
            Warn(Symbol, Name);
        }

        return Default;
    }

    void ConvertNormal(const FMaterialXElement& Shader, const CHAR_T* Name, bool bPreviewSurface)
    {
        // A constant normal is the geometry's own as far as the import goes
        const FMaterialXSymbol Symbol = Reduce(Shader, Name);
        if (Symbol.Kind == EMaterialXSymbolKind::Unset || Symbol.Kind == EMaterialXSymbolKind::Constant)
        {
            return;
        }

        // A surface's normal is a normal map's output, but UsdPreviewSurface's is the tangent-space normal, a texture scaled by 2 less 1
        const bool bPreviewMap = bPreviewSurface && Symbol.Kind == EMaterialXSymbolKind::Texture;
        if (Symbol.Kind != EMaterialXSymbolKind::Texture || (!Symbol.bNormalMap && !bPreviewMap))
        {
            Warn(Symbol, Name);
            return;
        }

        // The map as it's stored for a normal map node; its green turned over is a map whose green points down
        const float Scale = bPreviewMap ? 2.0f : 1.0f;
        const float Bias  = bPreviewMap ? -1.0f : 0.0f;
        const auto IsReadBy = [&Symbol](int32 Index, float InScale, float InBias)
        {
            return Symbol.Channels[Index] == Index && std::fabs(Symbol.Scale[Index] - InScale) < 1.0e-3f && std::fabs(Symbol.Bias[Index] - InBias) < 1.0e-3f;
        };

        const bool bGreenDown = IsReadBy(1, -Scale, Scale + Bias);
        if (!IsReadBy(0, Scale, Bias) || !(IsReadBy(1, Scale, Bias) || bGreenDown) || !IsReadBy(2, Scale, Bias) || !Symbol.bEvenNormalScale)
        {
            Textures.AddTextureWarning(FString::Printf(TEXT("'%s' scales its normal map or reads its channels unusually, which the import doesn't keep"), *Material.Name));
        }

        Material.NormalScale = Symbol.NormalScale;
        Material.Textures[EMaterialTexture::Normal] = AddTexture(EMaterialTexture::Normal, Symbol, true);
        if (bGreenDown)
        {
            Material.MaterialFlags &= ~EMaterialFlags::NormalMapPositiveY;
        }
    }

    // Opacity, alpha-tested with a cutoff, blended without one, or opaque where the surface says so
    void ConvertOpacity(const FMaterialXElement& Shader, const FMaterialXSurfaceInputs& Inputs, bool bGLTF, bool bPreviewSurface)
    {
        float Cutoff = 0.0f;
        if (bGLTF)
        {
            const FMaterialXSymbol Mode = Reduce(Shader, TEXT("alpha_mode"));
            const int32 AlphaMode = Mode.Kind == EMaterialXSymbolKind::Constant ? static_cast<int32>(Mode.Bias[0]) : 0;
            WarnNotConstant(Mode, TEXT("alpha_mode"), TEXT("opaque"));
            if (AlphaMode == 0)
            {
                return;
            }

            const FMaterialXSymbol AlphaCutoff = Reduce(Shader, TEXT("alpha_cutoff"));
            Cutoff = AlphaMode == 1 ? (AlphaCutoff.Kind == EMaterialXSymbolKind::Constant ? AlphaCutoff.Bias[0] : 0.5f) : 0.0f;
            WarnNotConstant(AlphaCutoff, TEXT("alpha_cutoff"), TEXT("0.5"));
        }
        else if (bPreviewSurface)
        {
            const FMaterialXSymbol Threshold = Reduce(Shader, TEXT("opacityThreshold"));
            Cutoff = Threshold.Kind == EMaterialXSymbolKind::Constant ? Threshold.Bias[0] : 0.0f;
            WarnNotConstant(Threshold, TEXT("opacityThreshold"), TEXT("0"));
        }

        const FMaterialXSymbol Symbol = Reduce(Shader, Inputs.Opacity);
        bool bOpacity = false;
        if (Symbol.Kind == EMaterialXSymbolKind::Constant)
        {
            // standard_surface's opacity is a colour, read as its mean
            float Sum = 0.0f;
            for (int32 Index = 0; Index < Symbol.NumComponents; ++Index)
            {
                Sum += Symbol.Bias[Index];
            }

            Material.Opacity = Symbol.NumComponents > 0 ? Sum / static_cast<float>(Symbol.NumComponents) : 1.0f;
            bOpacity = Material.Opacity < 1.0f;
        }
        else if (Symbol.Kind == EMaterialXSymbolKind::Texture && Symbol.Channels[0] >= 0)
        {
            const bool bInvert = IsInverted(Symbol, Inputs.Opacity, Material.Opacity);
            bOpacity = true;
            if (Symbol.File == BaseColorFile && Symbol.Channels[0] == 3)
            {
                Material.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute(EMaterialTexture::Diffuse, ETextureChannel::A, bInvert);
            }
            else
            {
                Material.Textures[EMaterialTexture::AlphaMask] = AddTexture(EMaterialTexture::AlphaMask, Symbol, true);
                Material.Routes[EMaterialScalar::Opacity]      = FMaterialSourceRoute(EMaterialTexture::AlphaMask, ToChannel(Symbol.Channels[0]), bInvert);
            }
        }
        else if (Symbol.Kind != EMaterialXSymbolKind::Unset)
        {
            Warn(Symbol, Inputs.Opacity);
        }

        if (bOpacity && Cutoff > 0.0f)
        {
            Material.MaterialFlags |= EMaterialFlags::EnableAlpha;
            Material.Opacity       *= 0.5f / Cutoff;
        }
        else if (bOpacity && bPreviewSurface && Symbol.Kind == EMaterialXSymbolKind::Constant)
        {
            // A preview surface's constant opacity is light passing through, refracted by its ior, as the USD importer reads one
            Material.Transmission = Math::Clamp(1.0f - Material.Opacity, 0.0f, 1.0f);
            Material.Opacity      = 1.0f;
        }
        else if (bOpacity)
        {
            Material.bAlphaBlend = true;
        }
    }

    // Light passing through: a constant weight, or a texture's channel, which an opaque surface's opacity reads inverted, a masked or blended one
    // keeping its own; its scale is read as 1 with a warning when it isn't
    void ConvertTransmission(const FMaterialXElement& Shader, const FMaterialXSurfaceInputs& Inputs)
    {
        const FMaterialXSymbol Transmission = Reduce(Shader, Inputs.Transmission);
        if (Transmission.Kind == EMaterialXSymbolKind::Constant)
        {
            Material.Transmission = Math::Clamp(Transmission.Bias[0], 0.0f, 1.0f);
        }
        else if (Transmission.Kind == EMaterialXSymbolKind::Texture && Transmission.Bias[0] == 0.0f)
        {
            Material.Transmission = 1.0f;
            Material.Textures[EMaterialTexture::Transmission] = AddTexture(EMaterialTexture::Transmission, Transmission, true);
            if (!Material.bAlphaBlend && !IsEnumFlagSet(Material.MaterialFlags, EMaterialFlags::EnableAlpha))
            {
                Material.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute(EMaterialTexture::Transmission, ToChannel(Transmission.Channels[0]), true);
            }

            if (Transmission.Scale[0] != 1.0f)
            {
                Textures.AddTextureWarning(FString::Printf(TEXT("'%s' scales its transmission texture by %g, which the import reads as 1"), *Material.Name, Transmission.Scale[0]));
            }
        }
        else if (Transmission.Kind != EMaterialXSymbolKind::Unset)
        {
            Warn(Transmission, Inputs.Transmission);
        }
    }

    // Emission's colour, or its texture with its scale as the colour, times its weight as the intensity: standard_surface's emission,
    // OpenPBR's emission_luminance in nits and glTF's emissive_strength, kept as each gives it
    void ConvertEmission(const FMaterialXElement& Shader, const FMaterialXSurfaceInputs& Inputs)
    {
        float Weight = Inputs.EmissionWeightDefault;
        if (Inputs.EmissionWeight)
        {
            const FMaterialXSymbol Symbol = Reduce(Shader, Inputs.EmissionWeight);
            if (Symbol.Kind == EMaterialXSymbolKind::Constant)
            {
                Weight = Symbol.Bias[0];
            }
            else if (Symbol.Kind != EMaterialXSymbolKind::Unset)
            {
                Warn(Symbol, Inputs.EmissionWeight);
            }
        }

        const FMaterialXSymbol Color = Broadcast(Reduce(Shader, Inputs.EmissionColor), 3);
        Material.EmissiveIntensity = Weight;
        if (Color.Kind == EMaterialXSymbolKind::Texture && IsWholeTexture(Color, 3) && Weight > 0.0f)
        {
            Material.Textures[EMaterialTexture::Emissive] = AddTexture(EMaterialTexture::Emissive, Color, false);
            Material.EmissiveColor = FVector3(Color.Scale[0], Color.Scale[1], Color.Scale[2]);
        }
        else if (Color.Kind == EMaterialXSymbolKind::Constant)
        {
            Material.EmissiveColor = FVector3(Color.Bias[0], Color.Bias[1], Color.Bias[2]);
            WarnColorSpace(Color);
        }
        else if (Color.Kind == EMaterialXSymbolKind::Unset)
        {
            Material.EmissiveColor = FVector3(Inputs.EmissionColorDefault, Inputs.EmissionColorDefault, Inputs.EmissionColorDefault);
        }
        else if (Weight > 0.0f)
        {
            Warn(Color, Inputs.EmissionColor);
        }
    }

    IMaterialXTextures&    Textures;
    FImportMaterial&       Material;
    FMaterialXCoordinates& Coordinates;
    FString                BaseColorFile;

    bool bHasCoordinates    = false;
    bool bWarnedCoordinates = false;
    bool bWarnedAddressMode = false;
    bool bWarnedColorSpace  = false;
};

class FMaterialXStandardLibrary : public FNonCopyable
{
public:
    FMaterialXStandardLibrary()
    {
        const FString Folder = Paths::GetEngineDir() + TEXT("/Assets/MaterialX/libraries");
        TArray<FString> Files;
        File::IterateDirectoryTree(Folder, [&Files](const FString& Path, bool bIsDirectory)
        {
            if (!bIsDirectory && File::ExtractExtension(Path).Equals(TEXT(".mtlx"), EStringCaseType::NoCase))
            {
                Files.Add(Path);
            }

            return true;
        });

        if (Files.IsEmpty())
        {
            Error = FString::Printf(TEXT("there are no MaterialX libraries in %s"), *Folder);
            return;
        }

        Files.Sort();
        for (const FString& Path : Files)
        {
            FMaterialXDocument Library;
            FString LibraryError;
            if (!FMaterialXDocument::ReadFile(Path, TArray<FString>(), Library, LibraryError) || !Document.ImportLibrary(Library, LibraryError))
            {
                Error = FString::Printf(TEXT("%s can't be read: %s"), *Path, *LibraryError);
                return;
            }
        }

        bValid = true;
    }

    ~FMaterialXStandardLibrary() = default;

    const FMaterialXDocument* GetDocument() const
    {
        return bValid ? &Document : nullptr;
    }

    const FString& GetError() const
    {
        return Error;
    }

private:
    FMaterialXDocument Document;
    FString            Error;
    bool               bValid = false;
};

const FMaterialXDocument* FMaterialXMaterialConverter::GetStandardLibrary(FString* OutError)
{
    static const FMaterialXStandardLibrary Library;
    if (OutError)
    {
        *OutError = Library.GetError();
    }

    return Library.GetDocument();
}

FMaterialXMaterialConverter::FMaterialXMaterialConverter(IMaterialXTextures& InTextures)
    : Textures(InTextures)
{
}

FMaterialXMaterialConverter::~FMaterialXMaterialConverter() = default;

void FMaterialXMaterialConverter::Convert(const FMaterialXElement& Node, FImportMaterial& OutMaterial, FMaterialXCoordinates& OutCoordinates)
{
    OutMaterial.Name          = OutMaterial.Name.IsEmpty() ? Node.GetName() : OutMaterial.Name;
    OutMaterial.Diffuse       = FVector3(0.18f, 0.18f, 0.18f);
    OutMaterial.Roughness     = 0.5f;
    OutMaterial.Metallic      = 0.0f;
    OutMaterial.MaterialFlags = EMaterialFlags::NormalMapPositiveY;
    OutMaterial.Routes[EMaterialScalar::Opacity] = FMaterialSourceRoute();
    OutCoordinates = FMaterialXCoordinates();

    const FMaterialXElement* Shader       = &Node;
    const FMaterialXElement* Displacement = nullptr;
    if (Node.GetCategory() == TEXT("surfacematerial"))
    {
        const FMaterialXElement* DisplacementInput = Node.GetInput(TEXT("displacementshader"));
        Displacement = DisplacementInput ? DisplacementInput->GetConnectedNode() : nullptr;
    }

    if (Node.GetCategory() == TEXT("surfacematerial") || Node.GetCategory() == TEXT("volumematerial"))
    {
        const FMaterialXElement* SurfaceInput = Node.GetInput(TEXT("surfaceshader"));
        Shader = SurfaceInput ? SurfaceInput->GetConnectedNode() : nullptr;
        if (!Shader)
        {
            Textures.AddWarning(FString::Printf(TEXT("'%s' has no surface shader, so it's grey"), *OutMaterial.Name));
            return;
        }
    }

    for (const FMaterialXSurfaceInputs& Inputs : SURFACE_INPUTS)
    {
        if (Shader->GetCategory() == Inputs.Category)
        {
            FMaterialXSurfaceConverter Converter(Textures, OutMaterial, OutCoordinates);
            Converter.Convert(*Shader, Inputs);
            if (Displacement)
            {
                Converter.ConvertDisplacement(*Displacement);
            }

            return;
        }
    }

    Textures.AddWarning(FString::Printf(TEXT("'%s' is a %s surface, which the import doesn't read, so it's grey"), *OutMaterial.Name, *Shader->GetCategory()));
}
