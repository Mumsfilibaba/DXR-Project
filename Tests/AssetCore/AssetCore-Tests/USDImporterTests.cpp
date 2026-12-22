#include "USDImporterTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/AssetMetadata.h>
#include <AssetCore/GeometryCacheAsset.h>
#include <AssetCore/InstanceListAsset.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/ModelImporters/USDImporter.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatPNG/PNG.h>

#include "TestCommon/TestMacros.h"

#include <cmath>

static bool WriteText(const FString& Filename, const FString& Text)
{
    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
    return FileHandle && File::WriteTextFile(FileHandle.Get(), Text);
}

static bool WritePng(const FString& Filename)
{
    TArray<uint8> Pixels;
    for (int32 Index = 0; Index < 4 * 4; ++Index)
    {
        Pixels.Append({ static_cast<uint8>(Index * 16), 200, 100, static_cast<uint8>(255 - Index * 16) });
    }

    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));

    FString Error;
    return PNG::WriteFile(Filename, FImageView(Pixels.Data(), 4, 4), Error);
}

static bool IsNear(float Value, float Expected)
{
    return Math::Abs(Value - Expected) < 1.0e-4f;
}

// A cache frame against Blender's evaluation of the mesh in its Z-up space: its points in order, turned Y-up; a triangle for each of a face's
// corners past two; each of Blender's face corners, its point, normal and UV with V flipped, among the frame's corners and each of the frame's
// among Blender's; and every triangle facing the way its normals do
static bool MatchesBlenderFrame(const FGeometryCacheSourceFrame& Frame, const FJsonValue& Reference)
{
    const FJsonValue* Points  = Reference.Find(TEXT("points"));
    const FJsonValue* Counts  = Reference.Find(TEXT("counts"));
    const FJsonValue* Indices = Reference.Find(TEXT("indices"));
    const FJsonValue* Normals = Reference.Find(TEXT("normals"));
    const FJsonValue* UVs     = Reference.Find(TEXT("uvs"));
    if (!Points || !Counts || !Indices || !Normals || !UVs || Frame.Positions.Size() != Points->Num() || Frame.UVIndices.Size() != Frame.FaceIndices.Size())
    {
        return false;
    }

    const auto GetFloat = [](const FJsonValue& Values, int32 Index)
    {
        return static_cast<float>(Values[Index].GetDoubleOr(0.0));
    };

    for (int32 Point = 0; Point * 3 < Points->Num(); ++Point)
    {
        if (!IsNear(Frame.Positions[Point * 3], GetFloat(*Points, Point * 3)) || !IsNear(Frame.Positions[Point * 3 + 1], GetFloat(*Points, Point * 3 + 2)) ||
            !IsNear(Frame.Positions[Point * 3 + 2], -GetFloat(*Points, Point * 3 + 1)))
        {
            return false;
        }
    }

    int32 NumTriangles = 0;
    for (int32 Face = 0; Face < Counts->Num(); ++Face)
    {
        NumTriangles += static_cast<int32>((*Counts)[Face].GetInt64Or(0)) - 2;
    }

    if (Frame.FaceCounts.Size() != NumTriangles)
    {
        return false;
    }

    struct FCorner
    {
        int32    Point;
        FVector3 Normal;
        FVector2 TexCoord;
    };

    TArray<FCorner> BlenderCorners;
    for (int32 Corner = 0; Corner < Indices->Num(); ++Corner)
    {
        const FVector3 Normal(GetFloat(*Normals, Corner * 3), GetFloat(*Normals, Corner * 3 + 2), -GetFloat(*Normals, Corner * 3 + 1));
        BlenderCorners.Add({ static_cast<int32>((*Indices)[Corner].GetInt64Or(-1)), Normal, FVector2(GetFloat(*UVs, Corner * 2), 1.0f - GetFloat(*UVs, Corner * 2 + 1)) });
    }

    TArray<FCorner> FrameCorners;
    for (int32 Corner = 0; Corner < Frame.FaceIndices.Size(); ++Corner)
    {
        const float* Normal   = Frame.Normals.Data() + Frame.NormalIndices[Corner] * 3;
        const float* TexCoord = Frame.UVs.Data() + Frame.UVIndices[Corner] * 2;
        FrameCorners.Add({ Frame.FaceIndices[Corner], FVector3(Normal[0], Normal[1], Normal[2]), FVector2(TexCoord[0], TexCoord[1]) });
    }

    const auto Contains = [](const TArray<FCorner>& Corners, const FCorner& Wanted)
    {
        return Corners.ContainsWithPredicate([&Wanted](const FCorner& Corner)
        {
            return Corner.Point == Wanted.Point && IsNear(Corner.Normal.X, Wanted.Normal.X) && IsNear(Corner.Normal.Y, Wanted.Normal.Y) && IsNear(Corner.Normal.Z, Wanted.Normal.Z) &&
                   IsNear(Corner.TexCoord.X, Wanted.TexCoord.X) && IsNear(Corner.TexCoord.Y, Wanted.TexCoord.Y);
        });
    };

    for (const FCorner& Corner : BlenderCorners)
    {
        if (!Contains(FrameCorners, Corner))
        {
            return false;
        }
    }

    for (const FCorner& Corner : FrameCorners)
    {
        if (!Contains(BlenderCorners, Corner))
        {
            return false;
        }
    }

    for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
    {
        const FCorner& First = FrameCorners[Triangle * 3];
        const float*   A     = Frame.Positions.Data() + First.Point * 3;
        const float*   B     = Frame.Positions.Data() + FrameCorners[Triangle * 3 + 1].Point * 3;
        const float*   C     = Frame.Positions.Data() + FrameCorners[Triangle * 3 + 2].Point * 3;
        const FVector3 Cross = FVector3(B[0] - A[0], B[1] - A[1], B[2] - A[2]).CrossProduct(FVector3(C[0] - A[0], C[1] - A[1], C[2] - A[2]));
        if (Cross.DotProduct(First.Normal) <= 0.0f)
        {
            return false;
        }
    }

    return true;
}

static int32 FindNode(const FImportScene& Scene, const CHAR_T* Name)
{
    for (int32 Index = 0; Index < Scene.Nodes.Size(); ++Index)
    {
        if (Scene.Nodes[Index].Name == Name)
        {
            return Index;
        }
    }

    return -1;
}

static int32 FindMaterial(const FImportScene& Scene, const CHAR_T* Name)
{
    for (int32 Index = 0; Index < Scene.Materials.Size(); ++Index)
    {
        if (Scene.Materials[Index].Name == Name)
        {
            return Index;
        }
    }

    return -1;
}

// A node's transform in the scene against UsdGeom.XformCache's, row by row
static bool HasWorldTransform(const FImportScene& Scene, const CHAR_T* Name, std::initializer_list<float> Expected)
{
    const int32 Node = FindNode(Scene, Name);
    if (Node < 0)
    {
        return false;
    }

    const FMatrix4 World = ImportScenes::GetWorldTransform(Scene, Node);
    int32 Index = 0;
    for (float Value : Expected)
    {
        if (!IsNear(World.M[Index / 4][Index % 4], Value))
        {
            return false;
        }

        ++Index;
    }

    return true;
}

static bool HasWarning(const FImportScene& Scene, const CHAR_T* Text)
{
    for (const FString& Warning : Scene.Warnings)
    {
        if (Warning.Contains(Text))
        {
            return true;
        }
    }

    return false;
}

// A node's axis in the world, the row of its world transform, against an expected direction
static bool HasWorldAxis(const FImportScene& Scene, int32 Node, int32 Axis, float X, float Y, float Z)
{
    const FMatrix4 World = ImportScenes::GetWorldTransform(Scene, Node);
    return IsNear(World.M[Axis][0], X) && IsNear(World.M[Axis][1], Y) && IsNear(World.M[Axis][2], Z);
}

static int32 FindLightNode(const FImportScene& Scene, const CHAR_T* Name)
{
    for (int32 Index = 0; Index < Scene.Nodes.Size(); ++Index)
    {
        if (Scene.Nodes[Index].Light >= 0 && Scene.Lights[Scene.Nodes[Index].Light].Name == Name)
        {
            return Index;
        }
    }

    return -1;
}

static int32 FindCameraNode(const FImportScene& Scene)
{
    for (int32 Index = 0; Index < Scene.Nodes.Size(); ++Index)
    {
        if (Scene.Nodes[Index].Camera >= 0)
        {
            return Index;
        }
    }

    return -1;
}

// Stands in for the editor's environment factory, which the engine owns: it records the panorama it was given
class FRecordingEnvironmentFactory final : public IAssetFactory
{
public:
    virtual const CHAR_T* GetName() const override final
    {
        return TEXT("Recording");
    }

    virtual TArray<FString> GetExtensions() const override final
    {
        return { FString(TEXT(".hdr")) };
    }

    virtual TArray<EAssetType> GetAssetTypes() const override final
    {
        return { EAssetType::Environment };
    }

    virtual bool Import(FAssetImportContext& Context, TArray<FImportedAsset>& OutAssets, FJsonValue& /*OutSettings*/, FString& /*OutError*/) override final
    {
        SourcePaths.Add(Context.GetSourcePath());

        FImportedAsset& Asset = OutAssets.Emplace();
        Asset.Name = Context.GetImportName();
        Asset.Type = EAssetType::Environment;
        Asset.Guid = Context.GetGuid(Asset.Name, Asset.Type);
        Asset.Data.Append({ 1, 2, 3, 4 });
        return true;
    }

    TArray<FString> SourcePaths;
};

bool USDImporter_Test()
{
    TEST_BEGIN();

    // What reading a cache's frames warns of, which the import hands on once each
    TArray<FString> FrameWarnings;

    const FString Root = File::MakeAbsolute(TEXT("USDImporterTests.Scratch"));
    File::DeleteDirectoryTree(Root);

    FUSDImporter Importer;

    TEST_SECTION(TEXT("Every xform op, pivots inverted, an orient, a matrix, a reset stack and a time-sampled op, as UsdGeom.XformCache places them"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/Xforms/xforms.usda"), FString(TEXT(R"(#usda 1.0
(
    metersPerUnit = 1
    upAxis = "Y"
)

def Xform "A"
{
    double3 xformOp:translate = (1, 2, 3)
    float3 xformOp:rotateXYZ = (90, 0, 0)
    float3 xformOp:scale = (2, 2, 2)
    uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateXYZ", "xformOp:scale"]

    def Xform "B"
    {
        float3 xformOp:translate:pivot = (1, 0, 0)
        float xformOp:rotateZ = 90
        uniform token[] xformOpOrder = ["xformOp:translate:pivot", "xformOp:rotateZ", "!invert!xformOp:translate:pivot"]
    }

    def Xform "C"
    {
        quatf xformOp:orient = (0.70710677, 0, 0.70710677, 0)
        matrix4d xformOp:transform = ((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (5, 0, 0, 1))
        uniform token[] xformOpOrder = ["xformOp:transform", "xformOp:orient"]
    }

    def Xform "D"
    {
        double3 xformOp:translate = (0, 0, 7)
        uniform token[] xformOpOrder = ["!resetXformStack!", "xformOp:translate"]
    }

    def Xform "E"
    {
        float3 xformOp:rotateZYX = (10, 20, 30)
        double3 xformOp:translate.timeSamples = {
            1: (4, 5, 6),
            2: (7, 8, 9),
        }
        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateZYX"]
    }
}
)"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Xforms/xforms.usda")), EMeshImportFlags::None, Scene, Error));
        TEST_EXPECT(Scene.Nodes.Size() == 5 && Scene.Nodes[FindNode(Scene, TEXT("B"))].Parent == FindNode(Scene, TEXT("A")));
        TEST_EXPECT(HasWorldTransform(Scene, TEXT("A"), { 2, 0, 0, 0,  0, 0, 2, 0,  0, -2, 0, 0,  1, 2, 3, 1 }));
        TEST_EXPECT(HasWorldTransform(Scene, TEXT("B"), { 0, 0, 2, 0,  -2, 0, 0, 0,  0, -2, 0, 0,  3, 2, 1, 1 }));
        TEST_EXPECT(HasWorldTransform(Scene, TEXT("C"), { 0, 2, 0, 0,  0, 0, 2, 0,  2, 0, 0, 0,  11, 2, 3, 1 }));
        TEST_EXPECT(HasWorldTransform(Scene, TEXT("D"), { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 7, 1 }));
        TEST_EXPECT(HasWorldTransform(Scene, TEXT("E"), { 1.627595f, 0.409748f, 1.087676f, 0,  -0.939693f, -0.637592f, 1.646346f, 0,  0.684040f, -1.850833f, -0.326352f, 0,  9, -10, 13, 1 }));
    }

    TEST_SECTION(TEXT("A Z-up stage in centimetres becomes Y-up in metres, mirrored left-handed; n-gons, holes, left-handed faces and indexed UVs"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/Units/units.usda"), FString(TEXT(R"(#usda 1.0
(
    metersPerUnit = 0.01
    upAxis = "Z"
)

def Xform "Root"
{
    double3 xformOp:translate = (0, 0, 500)
    uniform token[] xformOpOrder = ["xformOp:translate"]

    def Mesh "Shape"
    {
        int[] faceVertexCounts = [3, 4, 6, 3]
        int[] faceVertexIndices = [0, 1, 2,  0, 1, 3, 2,  4, 5, 6, 7, 8, 9,  0, 2, 1]
        int[] holeIndices = [3]
        point3f[] points = [(0, 0, 0), (100, 0, 0), (0, 100, 0), (100, 100, 0), (0, 0, 10), (40, 0, 10), (40, 40, 10), (20, 20, 10), (0, 40, 10), (0, 30, 10)]
        texCoord2f[] primvars:st = [(0, 0), (1, 0), (0, 1)] (
            interpolation = "faceVarying"
        )
        int[] primvars:st:indices = [0, 1, 2,  0, 1, 1, 2,  0, 0, 0, 0, 0, 0,  0, 0, 0]
        uniform token subdivisionScheme = "none"
    }

    def Mesh "Flipped"
    {
        int[] faceVertexCounts = [3]
        int[] faceVertexIndices = [0, 1, 2]
        point3f[] points = [(0, 0, 0), (100, 0, 0), (0, 100, 0)]
        uniform token orientation = "leftHanded"
        uniform token subdivisionScheme = "none"
    }
}
)"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Units/units.usda")), EMeshImportFlags::Default, Scene, Error));

        const int32 RootNode = FindNode(Scene, TEXT("Root"));
        TEST_EXPECT(RootNode >= 0 && IsNear(Scene.Nodes[RootNode].LocalTransform.GetTranslation().Y, 5.0f) && IsNear(Scene.Nodes[RootNode].LocalTransform.GetTranslation().Z, 0.0f));

        const int32 ShapeNode = FindNode(Scene, TEXT("Shape"));
        TEST_EXPECT(ShapeNode >= 0 && Scene.Nodes[ShapeNode].Mesh >= 0);
        if (ShapeNode >= 0 && Scene.Nodes[ShapeNode].Mesh >= 0)
        {
            const FMeshData& Mesh = Scene.Meshes[Scene.Nodes[ShapeNode].Mesh];

            // A triangle, a quad as two and a concave hexagon as four; the hole is left out
            TEST_EXPECT(Mesh.Indices.Size() == (1 + 2 + 4) * 3);

            // Z-up's (100, 0, 0) stays on X, (0, 100, 0) turns to -Z, then mirrored to +Z, all in metres
            bool bHasX = false;
            bool bHasZ = false;
            for (const FSourceVertex& Vertex : Mesh.Vertices)
            {
                bHasX = bHasX || (IsNear(Vertex.Position.X, 1.0f) && IsNear(Vertex.Position.Y, 0.0f) && IsNear(Vertex.Position.Z, 0.0f));
                bHasZ = bHasZ || (IsNear(Vertex.Position.X, 0.0f) && IsNear(Vertex.Position.Y, 0.0f) && IsNear(Vertex.Position.Z, 1.0f));
            }

            TEST_EXPECT(bHasX && bHasZ);

            // st (0, 1) is the image's top, v = 0 in the engine
            bool bHasTop = false;
            for (const FSourceVertex& Vertex : Mesh.Vertices)
            {
                bHasTop = bHasTop || (IsNear(Vertex.TexCoord.X, 0.0f) && IsNear(Vertex.TexCoord.Y, 0.0f));
            }

            TEST_EXPECT(bHasTop);
        }

        // The left-handed triangle faces the other way: its normal is the right-handed one's, reversed
        const int32 FlippedNode = FindNode(Scene, TEXT("Flipped"));
        TEST_EXPECT(FlippedNode >= 0 && Scene.Nodes[FlippedNode].Mesh >= 0);
        if (FlippedNode >= 0 && ShapeNode >= 0 && Scene.Nodes[FlippedNode].Mesh >= 0)
        {
            const FMeshData& Flipped = Scene.Meshes[Scene.Nodes[FlippedNode].Mesh];
            TEST_EXPECT(Flipped.Indices.Size() == 3 && IsNear(Flipped.Vertices[0].Normal.Y, -1.0f));
        }
    }

    TEST_SECTION(TEXT("Preview surfaces: textures and channels, a raw colour space, a UsdTransform2d, opacity thresholds, subsets and binding strength"));
    {
        TEST_EXPECT(WritePng(Root + TEXT("/Shading/Textures/Bark_BaseColor.png")));
        TEST_EXPECT(WritePng(Root + TEXT("/Shading/Textures/Bark_ORM.png")));
        TEST_EXPECT(WritePng(Root + TEXT("/Shading/Textures/Bark_Normal.png")));
        TEST_EXPECT(WritePng(Root + TEXT("/Shading/Textures/bark_translucency.png")));
        TEST_EXPECT(WriteText(Root + TEXT("/Shading/shading.usda"), FString(TEXT(R"(#usda 1.0
(
    metersPerUnit = 1
    upAxis = "Y"
)

def Xform "World" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    rel material:binding = </Looks/Plain> (
        bindMaterialAs = "strongerThanDescendants"
    )

    def Mesh "Forced" (
        prepend apiSchemas = ["MaterialBindingAPI"]
    )
    {
        int[] faceVertexCounts = [3]
        int[] faceVertexIndices = [0, 1, 2]
        point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
        rel material:binding = </Looks/Bark>
        uniform token subdivisionScheme = "none"
    }
}

def Xform "Free"
{
    def Mesh "Trunk" (
        prepend apiSchemas = ["MaterialBindingAPI"]
    )
    {
        int[] faceVertexCounts = [3, 3]
        int[] faceVertexIndices = [0, 1, 2, 0, 2, 3]
        point3f[] points = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)]
        texCoord2f[] primvars:uv = [(0, 0), (1, 0), (1, 1), (0, 1)] (
            interpolation = "vertex"
        )
        rel material:binding = </Looks/Bark>
        uniform bool doubleSided = 1
        uniform token subdivisionScheme = "none"

        def GeomSubset "Top" (
            prepend apiSchemas = ["MaterialBindingAPI"]
        )
        {
            uniform token elementType = "face"
            uniform token familyName = "materialBind"
            int[] indices = [1]
            rel material:binding = </Looks/Plain>
        }
    }

    def PointInstancer "Scatter"
    {
    }
}

def Scope "Looks"
{
    def Material "Bark"
    {
        string inputs:frame:stPrimvarName = "uv"
        token outputs:surface.connect = </Looks/Bark/Surface.outputs:surface>

        def Shader "Surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor.connect = </Looks/Bark/Color.outputs:rgb>
            float inputs:roughness.connect = </Looks/Bark/ORM.outputs:g>
            float inputs:metallic.connect = </Looks/Bark/ORM.outputs:b>
            float inputs:occlusion.connect = </Looks/Bark/ORM.outputs:r>
            normal3f inputs:normal.connect = </Looks/Bark/Normal.outputs:rgb>
            float inputs:opacity.connect = </Looks/Bark/Color.outputs:a>
            float inputs:opacityThreshold = 0.25
            token outputs:surface
        }

        def Shader "Reader"
        {
            uniform token info:id = "UsdPrimvarReader_float2"
            string inputs:varname.connect = </Looks/Bark.inputs:frame:stPrimvarName>
            float2 outputs:result
        }

        def Shader "Placement"
        {
            uniform token info:id = "UsdTransform2d"
            float2 inputs:in.connect = </Looks/Bark/Reader.outputs:result>
            float2 inputs:scale = (2, 2)
            float2 outputs:result
        }

        def Shader "Color"
        {
            uniform token info:id = "UsdUVTexture"
            asset inputs:file = @./Textures/Bark_BaseColor.png@
            token inputs:sourceColorSpace = "raw"
            float4 inputs:scale = (1, 1, 1, 0.5)
            float2 inputs:st.connect = </Looks/Bark/Placement.outputs:result>
            float3 outputs:rgb
            float outputs:a
        }

        def Shader "ORM"
        {
            uniform token info:id = "UsdUVTexture"
            asset inputs:file = @./Textures/Bark_ORM.png@
            float4 inputs:scale = (1, 0.8, 0.6, 1)
            float4 inputs:bias = (0, 0, 0.1, 0)
            float2 inputs:st.connect = </Looks/Bark/Placement.outputs:result>
            float outputs:r
            float outputs:g
            float outputs:b
        }

        def Shader "Normal"
        {
            uniform token info:id = "UsdUVTexture"
            asset inputs:file = @./Textures/Bark_Normal.png@
            float4 inputs:scale = (2, 2, 2, 1)
            float4 inputs:bias = (-1, -1, -1, 0)
            float2 inputs:st.connect = </Looks/Bark/Placement.outputs:result>
            float3 outputs:rgb
        }
    }

    def Material "Plain"
    {
        token outputs:surface.connect = </Looks/Plain/Surface.outputs:surface>

        def Shader "Surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor = (0.5, 0.25, 0.125)
            float inputs:roughness = 0.75
            float inputs:opacity = 0.5
            token outputs:surface
        }
    }
}
)"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Shading/shading.usda")), EMeshImportFlags::Default, Scene, Error));

        const int32 Bark  = FindMaterial(Scene, TEXT("Bark"));
        const int32 Plain = FindMaterial(Scene, TEXT("Plain"));
        TEST_EXPECT(Bark >= 0 && Plain >= 0);
        if (Bark >= 0 && Plain >= 0)
        {
            const FImportMaterial& Material = Scene.Materials[Bark];
            const int32 Color = Material.Textures[EMaterialTexture::Diffuse];
            const int32 ORM   = Material.Textures[EMaterialTexture::Roughness];
            TEST_EXPECT(Color >= 0 && Scene.Textures[Color].bLinear && Scene.Textures[Color].SourcePath.EndsWith(TEXT("Bark_BaseColor.png")));
            TEST_EXPECT(ORM >= 0 && Material.Textures[EMaterialTexture::Metallic] == ORM && Material.Textures[EMaterialTexture::AmbientOcclusion] == ORM);
            TEST_EXPECT(Material.Routes[EMaterialScalar::Roughness].Channel == ETextureChannel::G && Material.Routes[EMaterialScalar::Metallic].Channel == ETextureChannel::B);
            TEST_EXPECT(Material.Routes[EMaterialScalar::Occlusion].Texture == EMaterialTexture::AmbientOcclusion && Material.Routes[EMaterialScalar::Occlusion].Channel == ETextureChannel::R);

            // A routed texture is multiplied by its factor, so roughness and metallic take the texture's scale for their channels, not the
            // preview surface's fallbacks of 0.5 and 0; metallic's bias is left out with a warning
            TEST_EXPECT(IsNear(Material.Roughness, 0.8f) && IsNear(Material.Metallic, 0.6f));
            TEST_EXPECT(HasWarning(Scene, TEXT("biases its metallic texture")) && !HasWarning(Scene, TEXT("scales its occlusion")));
            TEST_EXPECT(Material.Textures[EMaterialTexture::Normal] >= 0 && IsEnumFlagSet(Material.MaterialFlags, EMaterialFlags::NormalMapPositiveY));

            // Opacity from the base colour's alpha scaled by 0.5, alpha-tested at 0.25, so its factor is 0.5 * 0.5 / 0.25
            TEST_EXPECT(Material.Routes[EMaterialScalar::Opacity].Texture == EMaterialTexture::Diffuse && Material.Routes[EMaterialScalar::Opacity].Channel == ETextureChannel::A);
            TEST_EXPECT(IsEnumFlagSet(Material.MaterialFlags, EMaterialFlags::EnableAlpha) && IsNear(Material.Opacity, 1.0f) && !Material.bAlphaBlend);

            // The translucency map beside the base colour, its name in another case, found by its stem
            const int32 Translucency = Material.Textures[EMaterialTexture::Translucency];
            TEST_EXPECT(Translucency >= 0 && Scene.Textures[Translucency].SourcePath.EndsWith(TEXT("bark_translucency.png"), EStringCaseType::NoCase));
            TEST_EXPECT(HasWarning(Scene, TEXT("translucency")));

            const FImportMaterial& PlainMaterial = Scene.Materials[Plain];
            // A constant opacity of 0.5 without a threshold passes half the light through, as Blender reads a preview surface
            TEST_EXPECT(IsNear(PlainMaterial.Diffuse.X, 0.5f) && IsNear(PlainMaterial.Roughness, 0.75f) && !PlainMaterial.bAlphaBlend && IsNear(PlainMaterial.Opacity, 1.0f));
            TEST_EXPECT(IsNear(PlainMaterial.Transmission, 0.5f) && IsNear(PlainMaterial.IndexOfRefraction, 1.5f));
        }

        // The world's binding is stronger than its descendants', so Forced takes Plain
        const int32 Forced = FindNode(Scene, TEXT("Forced"));
        TEST_EXPECT(Forced >= 0 && Scene.Nodes[Forced].Materials.Size() == 1 && Scene.Nodes[Forced].Materials[0] == Plain);

        // The trunk is double-sided, so its materials are double-sided copies; its subset's face takes the second slot; its UVs are scaled by 2
        const int32 Trunk = FindNode(Scene, TEXT("Trunk"));
        TEST_EXPECT(Trunk >= 0 && Scene.Nodes[Trunk].Materials.Size() == 2 && Scene.Nodes[Trunk].Mesh >= 0);
        if (Trunk >= 0 && Scene.Nodes[Trunk].Materials.Size() == 2 && Scene.Nodes[Trunk].Mesh >= 0)
        {
            const FImportMaterial& Slot0 = Scene.Materials[Scene.Nodes[Trunk].Materials[0]];
            TEST_EXPECT(Slot0.Name == TEXT("Bark") && IsEnumFlagSet(Slot0.MaterialFlags, EMaterialFlags::DoubleSided));
            TEST_EXPECT(FindMaterial(Scene, TEXT("Plain_DoubleSided")) >= 0 && !IsEnumFlagSet(Scene.Materials[Plain].MaterialFlags, EMaterialFlags::DoubleSided));

            const FMeshData& Mesh = Scene.Meshes[Scene.Nodes[Trunk].Mesh];
            TEST_EXPECT(Mesh.SubMeshes.Size() == 2 && Mesh.SubMeshes[0].IndexCount == 3 && Mesh.SubMeshes[1].MaterialIndex == 1);

            bool bHasScaled = false;
            for (const FSourceVertex& Vertex : Mesh.Vertices)
            {
                bHasScaled = bHasScaled || (IsNear(Vertex.TexCoord.X, 2.0f) && IsNear(Vertex.TexCoord.Y, 1.0f));
            }

            TEST_EXPECT(bHasScaled);
        }

        TEST_EXPECT(HasWarning(Scene, TEXT("PointInstancers")));

        FImportScene WithoutCompanions;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Shading/shading.usda")), EMeshImportFlags::ForceLeftHanded, WithoutCompanions, Error));
        const int32 BarkAgain = FindMaterial(WithoutCompanions, TEXT("Bark"));
        TEST_EXPECT(BarkAgain >= 0 && WithoutCompanions.Materials[BarkAgain].Textures[EMaterialTexture::Translucency] < 0);
    }

    TEST_SECTION(TEXT("PointInstancers: prototypes under the instancer with their roots' transforms, instances with invisible and inactive ids left out, and a mirrored one kept mirrored"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/Instances/instances.usda"), FString(TEXT(R"(#usda 1.0
(
    metersPerUnit = 1
    upAxis = "Y"
)

def PointInstancer "Scatter" (
    inactiveIds = [3]
)
{
    double3 xformOp:translate = (10, 0, 0)
    uniform token[] xformOpOrder = ["xformOp:translate"]
    rel prototypes = [</Scatter/Prototypes/Box>, </Scatter/Prototypes/Leaf>]
    int[] protoIndices = [0, 1, 0, 1]
    point3f[] positions = [(1, 2, 3), (4, 5, 6), (7, 8, 9), (0, 0, 0)]
    quath[] orientations = [(1, 0, 0, 0), (0.70710677, 0, 0, 0.70710677), (1, 0, 0, 0), (1, 0, 0, 0)]
    float3[] scales = [(1, 1, 1), (-2, 2, 3), (1, 2, 3), (1, 1, 1)]
    int64[] invisibleIds = [2]

    def Scope "Prototypes"
    {
        def Mesh "Box"
        {
            double3 xformOp:translate = (0, 1, 0)
            uniform token[] xformOpOrder = ["xformOp:translate"]
            int[] faceVertexCounts = [3]
            int[] faceVertexIndices = [0, 1, 2]
            point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
            uniform token subdivisionScheme = "none"
        }

        def Xform "Leaf"
        {
            def Mesh "Blade"
            {
                int[] faceVertexCounts = [3]
                int[] faceVertexIndices = [0, 1, 2]
                point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
                uniform token subdivisionScheme = "none"
            }
        }
    }
}
)"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Instances/instances.usda")), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(Scene.Instancers.Size() == 1 && Scene.Nodes.Size() == 4 && FindNode(Scene, TEXT("Prototypes")) < 0);
        if (Scene.Instancers.Size() == 1)
        {
            const FImportInstancer& Instancer = Scene.Instancers[0];
            const int32 Box = FindNode(Scene, TEXT("Box"));
            TEST_EXPECT(Instancer.Prototypes.Size() == 2 && Instancer.Prototypes[0] == Box && Scene.Nodes[Box].Parent == Instancer.Node);
            TEST_EXPECT(Scene.Nodes[Box].bPrototype && Scene.Nodes[FindNode(Scene, TEXT("Blade"))].bPrototype && !Scene.Nodes[Instancer.Node].bPrototype);
            TEST_EXPECT(IsNear(Scene.Nodes[Box].LocalTransform.GetTranslation().Y, 1.0f));

            // The third is invisible and the fourth inactive; positions are mirrored to the engine's left-handed space
            TEST_EXPECT(Instancer.ProtoIndices.Size() == 2 && Instancer.ProtoIndices[0] == 0 && Instancer.ProtoIndices[1] == 1);
            TEST_EXPECT(IsNear(Instancer.Positions[0].X, 1.0f) && IsNear(Instancer.Positions[0].Y, 2.0f) && IsNear(Instancer.Positions[0].Z, -3.0f));
            TEST_EXPECT(IsNear(Instancer.Orientations[1].Z, 0.7071068f) && IsNear(Instancer.Orientations[1].W, 0.7071068f) && IsNear(Instancer.Orientations[0].W, 1.0f));
            // A negative scale mirrors its instance, which the change of basis keeps
            TEST_EXPECT(IsNear(Instancer.Scales[1].X, -2.0f) && IsNear(Instancer.Scales[1].Y, 2.0f) && IsNear(Instancer.Scales[1].Z, 3.0f));
        }

        TEST_EXPECT(HasWarning(Scene, TEXT("placing 2 instances")));

        // Imported as assets: a mesh for each prototype and the instance list naming them, nothing placed
        const FString Content = Root + TEXT("/InstanceGame/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(ModelFactory);

        const FAssetImportResult Result = AssetImporter.ImportFile(Root + TEXT("/Instances/instances.usda"), TEXT("/Project/Scatter"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Scatter/Meshes/Scatter_Box.dxrasset"))) && Result.WrittenAssets.Contains(FString(TEXT("/Project/Scatter/Meshes/Scatter_Leaf.dxrasset"))));
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Scatter/Instances/Scatter.dxrasset"))) && Result.WrittenAssets.Size() == 3);

        FAssetFileReader       Reader;
        TArray64<uint8>        Payload;
        FInstanceListAssetData List;
        TEST_EXPECT(Reader.Open(Content + TEXT("/Scatter/Instances/Scatter.dxrasset"), Error) && Reader.ReadChunk(AssetChunk::Data, Payload, Error));
        TEST_EXPECT(InstanceListAssets::Read(Payload, List, Error) && List.Prototypes.Size() == 2 && List.Prototypes[0].IsSet() && List.ProtoIndices.Size() == 2);
        TEST_EXPECT(InstanceListAssets::GetDependencies(List).Size() == 2);

        FInstanceListAssetData Broken = List;
        Broken.ProtoIndices[0] = 5;
        TEST_EXPECT(!InstanceListAssets::Write(Broken, Payload, Error) && Error.Contains(TEXT("prototype 5")));
    }

    TEST_SECTION(TEXT("Imported as assets, the translucency map lands in the material's reserved slot and the raw base colour isn't sRGB"));
    {
        const FString Content = Root + TEXT("/Game/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);

        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(ModelFactory);

        const FAssetImportResult Result = AssetImporter.ImportFile(Root + TEXT("/Shading/shading.usda"), TEXT("/Project/Shading"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);

        FMaterialAssetData Bark;
        FString            Error;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Shading/Materials/Bark.dxrmaterial"), Bark, Error));
        TEST_EXPECT(Bark.TranslucencyTexture.IsSet() && Bark.Textures[EMaterialTextureSlot::BaseColor].IsSet());
    }

    TEST_SECTION(TEXT("A texture in UDIM tiles: each tile found from 1001 to 1100 a texture of its own, recorded on the material, the lowest shown"));
    {
        TEST_EXPECT(WritePng(Root + TEXT("/Tiles/Textures/paint.1001.png")) && WritePng(Root + TEXT("/Tiles/Textures/paint.1002.png")));
        TEST_EXPECT(WritePng(Root + TEXT("/Tiles/Textures/paint.1011.png")) && WritePng(Root + TEXT("/Tiles/Textures/paint.1101.png")));
        TEST_EXPECT(WriteText(Root + TEXT("/Tiles/tiles.usda"), FString(TEXT(R"(#usda 1.0
(
    metersPerUnit = 1
    upAxis = "Y"
)

def Mesh "Panel" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
    rel material:binding = </Paint>
}

def Material "Paint"
{
    token outputs:surface.connect = </Paint/Surface.outputs:surface>

    def Shader "Surface"
    {
        uniform token info:id = "UsdPreviewSurface"
        color3f inputs:diffuseColor.connect = </Paint/Color.outputs:rgb>
        token outputs:surface
    }

    def Shader "Color"
    {
        uniform token info:id = "UsdUVTexture"
        asset inputs:file = @./Textures/paint.<UDIM>.png@
        float3 outputs:rgb
    }
}
)"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Tiles/tiles.usda")), EMeshImportFlags::Default, Scene, Error) && Scene.Materials.Size() == 1);
        if (Scene.Materials.Size() == 1)
        {
            const FImportMaterial& Paint = Scene.Materials[0];
            TEST_EXPECT(Paint.UDIMTiles.Size() == 3 && Scene.Textures.Size() == 3);
            if (Paint.UDIMTiles.Size() == 3)
            {
                TEST_EXPECT(Paint.UDIMTiles[0].Tile == 1001 && Paint.UDIMTiles[1].Tile == 1002 && Paint.UDIMTiles[2].Tile == 1011);
                TEST_EXPECT(Paint.Textures[EMaterialTexture::Diffuse] == Paint.UDIMTiles[0].Texture && Paint.UDIMTiles[2].Slot == EMaterialTexture::Diffuse);
                TEST_EXPECT(Scene.Textures[Paint.UDIMTiles[2].Texture].SourcePath.EndsWith(TEXT("paint.1011.png")));
            }
        }

        TEST_EXPECT(Scene.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("3 UDIM tiles")) && Warning.Contains(TEXT("tile 1001")); }));
        TEST_EXPECT(HasWarning(Scene, TEXT("'Paint' has UDIM tiles past 1100 in '")) && HasWarning(Scene, TEXT("/Tiles/Textures/paint.<UDIM>.png', such as 1101, which are left out")));

        // As assets, every tile is a texture the material lists under the field its lowest tile fills, and depends on
        const FString Content = Root + TEXT("/TilesGame/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(ModelFactory);
        const FAssetImportResult Result = AssetImporter.ImportFile(Root + TEXT("/Tiles/tiles.usda"), TEXT("/Project/Tiles"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);

        FMaterialAssetData Material;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Tiles/Materials/Paint.dxrmaterial"), Material, Error));
        TEST_EXPECT(Material.UDIMTiles.Size() == 3 && Material.Textures[EMaterialTextureSlot::BaseColor].IsSet());
        if (Material.UDIMTiles.Size() == 3)
        {
            TEST_EXPECT(Material.UDIMTiles[0].Slot == TEXT("BaseColor") && Material.UDIMTiles[0].Texture == Material.Textures[EMaterialTextureSlot::BaseColor]);
            TEST_EXPECT(Material.UDIMTiles[2].Tile == 1011 && Material.UDIMTiles[2].Texture.IsSet() && !(Material.UDIMTiles[2].Texture == Material.UDIMTiles[1].Texture));
        }
    }

    TEST_SECTION(TEXT("Cameras and lights with UsdLux's quantities, looking down the axis they had in a Z-up stage, and dome lights as environments"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/Lights/lights.usda"), FString(TEXT(R"(#usda 1.0
(
    metersPerUnit = 0.01
    upAxis = "Z"
)

def Xform "Rig"
{
    double3 xformOp:translate = (100, 200, 300)
    uniform token[] xformOpOrder = ["xformOp:translate"]

    def Mesh "Floor"
    {
        int[] faceVertexCounts = [3]
        int[] faceVertexIndices = [0, 1, 2]
        point3f[] points = [(0, 0, 0), (100, 0, 0), (0, 100, 0)]
    }

    def Camera "Lens"
    {
        float2 clippingRange = (10, 5000)
        float focalLength = 25
        float horizontalAperture = 40
        float verticalAperture = 20
    }

    def Camera "Flat"
    {
        float horizontalAperture = 200
        token projection = "orthographic"
        float verticalAperture = 100
    }

    def DistantLight "Sun"
    {
        float inputs:angle = 0
        color3f inputs:color = (1, 0.5, 0.25)
        float inputs:exposure = 1
        float inputs:intensity = 2
    }

    def DistantLight "Disc"
    {
        float inputs:angle = 1
        float inputs:intensity = 1000
    }

    def DistantLight "Default"
    {
        bool inputs:normalize = 1
    }

    def SphereLight "Bulb"
    {
        float inputs:intensity = 100
        float inputs:radius = 10
    }

    def SphereLight "Normalized"
    {
        float inputs:intensity = 100
        bool inputs:normalize = 1
        float inputs:radius = 10
    }

    def SphereLight "Spot" (
        prepend apiSchemas = ["ShapingAPI"]
    )
    {
        float inputs:intensity = 7
        float inputs:radius = 0
        float inputs:shaping:cone:angle = 30
        float inputs:shaping:cone:softness = 0.5
    }

    def SphereLight "Legacy"
    {
        float exposure = 2
        float intensity = 3
        float radius = 0
    }

    def SphereLight "Holder"
    {
        float inputs:radius = 0

        def Xform "Held"
        {
            double3 xformOp:translate = (0, 0, 10)
            uniform token[] xformOpOrder = ["xformOp:translate"]
        }
    }

    def DomeLight "Sky"
    {
        float inputs:intensity = 2
        asset inputs:texture:file = @sky.hdr@
    }

    def DomeLight "Bare"
    {
    }

    def DomeLight_1 "Upright"
    {
        asset inputs:texture:file = @sky.hdr@
    }

    def RectLight "Panel"
    {
        float inputs:height = 20
        float inputs:intensity = 10
        bool inputs:normalize = 1
        float inputs:width = 50
        rel light:filters = </Rig/Barn>
    }

    def DiskLight "Puck"
    {
        float inputs:intensity = 100
        float inputs:radius = 10
    }

    def CylinderLight "Tube"
    {
        float inputs:intensity = 4
        float inputs:length = 100
        float inputs:radius = 5
    }

    def SphereLight "Warm"
    {
        float inputs:colorTemperature = 3000
        bool inputs:enableColorTemperature = 1
        float inputs:radius = 0
    }

    def PortalLight "Window"
    {
    }

    def LightFilter "Barn"
    {
    }

    def Mesh "Glow" (
        prepend apiSchemas = ["MeshLightAPI"]
    )
    {
        int[] faceVertexCounts = [3]
        int[] faceVertexIndices = [0, 1, 2]
        point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
    }
}
)"))));
        TEST_EXPECT(WriteText(Root + TEXT("/Lights/sky.hdr"), FString(TEXT("#?RADIANCE\n"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Lights/lights.usda")), EMeshImportFlags::Default, Scene, Error));

        // The vertical field of view from the focal length and aperture, the clipping range in metres, the orthographic half size in tenths
        TEST_EXPECT(Scene.Cameras.Size() == 2 && Scene.Cameras[0].Name == TEXT("Lens") && !Scene.Cameras[0].bOrthographic);
        TEST_EXPECT(IsNear(Scene.Cameras[0].VerticalFov, 2.0f * std::atan(20.0f / 50.0f)) && IsNear(Scene.Cameras[0].AspectRatio, 2.0f));
        TEST_EXPECT(IsNear(Scene.Cameras[0].NearPlane, 0.1f) && IsNear(Scene.Cameras[0].FarPlane, 50.0f));
        TEST_EXPECT(Scene.Cameras[1].bOrthographic && IsNear(Scene.Cameras[1].OrthographicWidth, 0.1f) && IsNear(Scene.Cameras[1].OrthographicHeight, 0.05f));

        // An unturned camera in a Z-up stage looks down at the ground, with the stage's +Y as its up; mirrored, it looks down the node's +Z
        const int32 Lens = FindNode(Scene, TEXT("Lens"));
        TEST_EXPECT(Lens >= 0 && Scene.Nodes[Lens].Camera == 0);
        TEST_EXPECT(HasWorldAxis(Scene, Lens, 2, 0.0f, -1.0f, 0.0f) && HasWorldAxis(Scene, Lens, 1, 0.0f, 0.0f, 1.0f));
        TEST_EXPECT(HasWorldTransform(Scene, TEXT("Lens"), { 1.0f, 0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 1.0f, 0.0f,  0.0f, -1.0f, 0.0f, 0.0f,  1.0f, 3.0f, 2.0f, 1.0f }));

        // A parallel distant light's intensity is its illuminance, and one with a disc shines through its solid angle
        TEST_EXPECT(Scene.Lights.Size() == 12);
        const FImportLight& Sun = Scene.Lights[Scene.Nodes[FindLightNode(Scene, TEXT("Sun"))].Light];
        TEST_EXPECT(Sun.Type == EImportLightType::Directional && IsNear(Sun.Intensity, 4.0f) && IsNear(Sun.Color.Y, 0.5f) && IsNear(Sun.Color.Z, 0.25f));
        const float DiscSine = std::sin(0.5f * 3.14159265f / 180.0f);
        TEST_EXPECT(IsNear(Scene.Lights[Scene.Nodes[FindLightNode(Scene, TEXT("Disc"))].Light].Intensity, 1000.0f * DiscSine * DiscSine * 3.14159265f));
        TEST_EXPECT(IsNear(Scene.Lights[Scene.Nodes[FindLightNode(Scene, TEXT("Default"))].Light].Intensity, 50000.0f));
        TEST_EXPECT(HasWorldAxis(Scene, FindLightNode(Scene, TEXT("Sun")), 2, 0.0f, -1.0f, 0.0f));

        // A sphere shines its luminance through its silhouette, a tenth of a metre across here, or a quarter of it when normalized
        const FImportLight& Bulb = Scene.Lights[Scene.Nodes[FindLightNode(Scene, TEXT("Bulb"))].Light];
        TEST_EXPECT(Bulb.Type == EImportLightType::Point && IsNear(Bulb.Intensity, 100.0f * 3.14159265f * 0.01f));
        TEST_EXPECT(IsNear(Scene.Lights[Scene.Nodes[FindLightNode(Scene, TEXT("Normalized"))].Light].Intensity, 25.0f));

        const FImportLight& Spot = Scene.Lights[Scene.Nodes[FindLightNode(Scene, TEXT("Spot"))].Light];
        TEST_EXPECT(Spot.Type == EImportLightType::Spot && IsNear(Spot.Intensity, 7.0f));
        TEST_EXPECT(IsNear(Spot.OuterConeAngle, 30.0f * 3.14159265f / 180.0f) && IsNear(Spot.InnerConeAngle, 15.0f * 3.14159265f / 180.0f));
        TEST_EXPECT(IsNear(Scene.Lights[Scene.Nodes[FindLightNode(Scene, TEXT("Legacy"))].Light].Intensity, 12.0f));

        // A light with children looks through a node of its own, so the children keep their place
        const int32 Holder = FindNode(Scene, TEXT("Holder"));
        const int32 Looker = FindLightNode(Scene, TEXT("Holder"));
        TEST_EXPECT(Holder >= 0 && Scene.Nodes[Holder].Light < 0 && Looker >= 0 && Scene.Nodes[Looker].Parent == Holder);
        TEST_EXPECT(HasWorldAxis(Scene, Looker, 2, 0.0f, -1.0f, 0.0f));
        TEST_EXPECT(HasWorldTransform(Scene, TEXT("Held"), { 1.0f, 0.0f, 0.0f, 0.0f,  0.0f, 1.0f, 0.0f, 0.0f,  0.0f, 0.0f, 1.0f, 0.0f,  1.0f, 3.1f, 2.0f, 1.0f }));

        TEST_EXPECT(Scene.Environments.Size() == 2 && Scene.Environments[0].Name == TEXT("Sky") && IsNear(Scene.Environments[0].Intensity, 2.0f));
        TEST_EXPECT(Scene.Environments[0].SourcePath.EndsWith(TEXT("sky.hdr")));

        // A DomeLight's pole is the stage's +Y whatever its up axis, which lies along the engine's +Z once turned and mirrored, while a
        // DomeLight_1's pole is the stage's up axis, with longitude 0 along the stage's -Y, which mirrored is the engine's -Z
        const FMatrix4& Sideways = Scene.Environments[0].Orientation;
        const FMatrix4& Upright  = Scene.Environments[1].Orientation;
        TEST_EXPECT(IsNear(Sideways.M[1][2], 1.0f) && IsNear(Upright.M[1][1], 1.0f) && IsNear(Upright.M[2][2], -1.0f) && IsNear(Upright.M[0][0], 1.0f));
        TEST_EXPECT(HasWarning(Scene, TEXT("'Bare' is a dome light without a texture")) && HasWarning(Scene, TEXT("'Window' is a portal")));

        // A disk and a rect shine one way through their area, a cylinder broadside through its side; all keep their shapes in metres
        const FImportLight& Puck = Scene.Lights[Scene.Nodes[FindLightNode(Scene, TEXT("Puck"))].Light];
        TEST_EXPECT(Puck.Type == EImportLightType::Spot && Puck.Shape == EImportLightShape::Disk && IsNear(Puck.Radius, 0.1f));
        TEST_EXPECT(IsNear(Puck.Intensity, 100.0f * 3.14159265f * 0.01f) && IsNear(Puck.OuterConeAngle, 0.5f * 3.14159265f));
        TEST_EXPECT(HasWorldAxis(Scene, FindLightNode(Scene, TEXT("Puck")), 2, 0.0f, -1.0f, 0.0f));

        const FImportLight& Panel = Scene.Lights[Scene.Nodes[FindLightNode(Scene, TEXT("Panel"))].Light];
        TEST_EXPECT(Panel.Shape == EImportLightShape::Rect && IsNear(Panel.Width, 0.5f) && IsNear(Panel.Height, 0.2f) && IsNear(Panel.Intensity, 10.0f));

        const FImportLight& Tube = Scene.Lights[Scene.Nodes[FindLightNode(Scene, TEXT("Tube"))].Light];
        TEST_EXPECT(Tube.Type == EImportLightType::Point && Tube.Shape == EImportLightShape::Cylinder && IsNear(Tube.Length, 1.0f) && IsNear(Tube.Intensity, 0.4f));

        // A colour temperature tints as UsdLux's blackbody table does, to unit luminance: 3000 K is the table's own knot
        const FImportLight& Warm = Scene.Lights[Scene.Nodes[FindLightNode(Scene, TEXT("Warm"))].Light];
        TEST_EXPECT(IsNear(Warm.Color.Y / Warm.Color.X, 0.476725f) && IsNear(Warm.Color.Z / Warm.Color.X, 0.153601f));
        TEST_EXPECT(IsNear(0.2126f * Warm.Color.X + 0.7152f * Warm.Color.Y + 0.0722f * Warm.Color.Z, 1.0f));

        // Light filters are left out with a warning; a mesh light gives off the light's white of intensity 1 through a material of its own
        TEST_EXPECT(HasWarning(Scene, TEXT("'Panel' has light filters")) && HasWarning(Scene, TEXT("1 plugin lights or light filters")));
        const int32 Glow = FindNode(Scene, TEXT("Glow"));
        TEST_EXPECT(Glow >= 0 && Scene.Nodes[Glow].Materials.Size() == 1 && Scene.Nodes[Glow].Materials[0] >= 0);
        if (Glow >= 0 && Scene.Nodes[Glow].Materials.Size() == 1 && Scene.Nodes[Glow].Materials[0] >= 0)
        {
            const FImportMaterial& Emitting = Scene.Materials[Scene.Nodes[Glow].Materials[0]];
            TEST_EXPECT(Emitting.Name == TEXT("Glow_GlowLight") && IsNear(Emitting.EmissiveColor.X, 1.0f) && IsNear(Emitting.EmissiveIntensity, 1.0f));
        }

        // Imported as assets, the dome's panorama goes to the environment factory, and without one it's a warning
        const FString Content = Root + TEXT("/LitGame/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));

        TSharedPtr<FTextureAssetFactory>         TextureFactory     = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>           ModelFactory       = MakeSharedPtr<FModelAssetFactory>(TextureFactory);
        TSharedPtr<FRecordingEnvironmentFactory> EnvironmentFactory = MakeSharedPtr<FRecordingEnvironmentFactory>();
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(ModelFactory);

        FAssetImportResult Result = AssetImporter.ImportFile(Root + TEXT("/Lights/lights.usda"), TEXT("/Project/Lit"));
        TEST_EXPECT(Result.Error == EAssetImportError::None && EnvironmentFactory->SourcePaths.IsEmpty());
        TEST_EXPECT(Result.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("only the editor imports")); }));

        ModelFactory->SetEnvironmentFactory(EnvironmentFactory);
        Result = AssetImporter.ImportFile(Root + TEXT("/Lights/lights.usda"), TEXT("/Project/Sky"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);
        TEST_EXPECT(EnvironmentFactory->SourcePaths.Size() == 2 && EnvironmentFactory->SourcePaths[0].EndsWith(TEXT("sky.hdr")));
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Sky/Environments/Sky.dxrasset"))) && Result.WrittenAssets.Contains(FString(TEXT("/Project/Sky/Environments/Upright.dxrasset"))));
    }

    TEST_SECTION(TEXT("Blender's default scene imports its cube with its material, its camera, its light and its dome light"));
    {
        FImportScene Scene;
        FString      Error;
        const FString Blender = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD/blender_scene.usda");
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Blender), EMeshImportFlags::Default, Scene, Error));

        TEST_EXPECT(Scene.Meshes.Size() == 1 && Scene.Meshes[0].Indices.Size() == 36 && Scene.Meshes[0].Vertices.Size() == 24);
        TEST_EXPECT(Scene.Materials.Size() == 1);

        // Blender's 1000 W point light written as a normalized sphere: 1000 / 4π, and its 50 mm lens on a 36 mm sensor, 16:9
        TEST_EXPECT(Scene.Lights.Size() == 1 && Scene.Lights[0].Type == EImportLightType::Point && Math::Abs(Scene.Lights[0].Intensity - 79.5775f) < 1.0e-3f);
        TEST_EXPECT(Scene.Cameras.Size() == 1 && IsNear(Scene.Cameras[0].VerticalFov, 2.0f * std::atan(20.25f / 100.0f)) && IsNear(Scene.Cameras[0].AspectRatio, 16.0f / 9.0f));
        TEST_EXPECT(Scene.Environments.Size() == 1 && Scene.Environments[0].SourcePath.EndsWith(TEXT("textures/color_0C0C0C.exr")));

        // The default camera looks at the cube at the origin
        const int32 Camera = FindCameraNode(Scene);
        TEST_EXPECT(Camera >= 0);
        if (Camera >= 0)
        {
            const FMatrix4 World    = ImportScenes::GetWorldTransform(Scene, Camera);
            const FVector3 Position = World.GetTranslation();
            const FVector3 Forward  = FVector3(World.M[2][0], World.M[2][1], World.M[2][2]);
            const FVector3 ToOrigin = -Position.GetNormalized();
            TEST_EXPECT(Forward.DotProduct(ToOrigin) > 0.95f);
        }
    }

    TEST_SECTION(TEXT("Bindings resolve for the preview purpose as UsdShade does: purposes, strengths, collections and their expansion rules"));
    {
        FImportScene  Scene;
        FString       Error;
        const FString Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD/");
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixtures + TEXT("bindings.usda")), EMeshImportFlags::Default, Scene, Error));

        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(Fixtures + TEXT("bindings.results.json"), Expected) && Expected.NumMembers() == 11);
        for (int32 Member = 0; Member < Expected.NumMembers(); ++Member)
        {
            const int32   Node     = FindNode(Scene, *Expected.GetMemberName(Member));
            const FString Material = Expected.GetMemberValue(Member).GetStringOr(TEXT("?"));
            TEST_EXPECT(Node >= 0 && Scene.Nodes[Node].Materials.Size() == 1);
            if (Node >= 0 && Scene.Nodes[Node].Materials.Size() == 1)
            {
                const int32 Index = Scene.Nodes[Node].Materials[0];
                TEST_EXPECT(Material.IsEmpty() ? Index < 0 : (Index >= 0 && Scene.Materials[Index].Name == Material));
            }
        }
    }

    TEST_SECTION(TEXT("Collections whose path expressions choose their members: patterns, references, modes and every collection predicate"));
    {
        FImportScene  Scene;
        FString       Error;
        const FString Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD/");
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixtures + TEXT("expression_bindings.usda")), EMeshImportFlags::Default, Scene, Error));

        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(Fixtures + TEXT("expression_bindings.results.json"), Expected) && Expected.NumMembers() == 238);
        for (int32 Member = 0; Member < Expected.NumMembers(); ++Member)
        {
            const int32   Node     = FindNode(Scene, *Expected.GetMemberName(Member));
            const FString Material = Expected.GetMemberValue(Member).GetStringOr(TEXT("?"));
            const int32   Index    = Node >= 0 && Scene.Nodes[Node].Materials.Size() == 1 ? Scene.Nodes[Node].Materials[0] : -2;
            const bool    bMatches = Material.IsEmpty() ? Index == -1 : (Index >= 0 && Scene.Materials[Index].Name == Material);
            if (!bMatches)
            {
                LOG_ERROR("%s is bound to %s rather than %s", *Expected.GetMemberName(Member), Index >= 0 ? *Scene.Materials[Index].Name : TEXT("nothing"), *Material);
            }

            TEST_EXPECT(bMatches);
        }

        // A collection that refers to itself, and predicates that don't bind, are named
        TEST_EXPECT(Scene.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("/Case21.collection:c")) && Warning.Contains(TEXT("through itself")); }));
        TEST_EXPECT(Scene.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("bogus")); }));
    }

    TEST_SECTION(TEXT("Collections that name one another in a great many ways are each expanded once, and circles and nesting without end stop with a warning"));
    {
        // Meshes named Mesh<n>, each bound to a material by a collection of the prim C
        const auto Import = [&](const CHAR_T* Name, const FString& Schemas, const FString& Collections, std::initializer_list<const CHAR_T*> Bindings, FImportScene& OutScene)
        {
            FString Text = FString(TEXT("#usda 1.0\n(\n    metersPerUnit = 1\n    upAxis = \"Y\"\n)\n\ndef Material \"Mat\"\n{\n}\n\ndef Scope \"C\" ( apiSchemas = [")) + Schemas + TEXT("] )\n{\n") + Collections + TEXT("}\n\n");
            int32 NumMeshes = 0;
            for (const CHAR_T* Collection : Bindings)
            {
                Text += FString::Printf(TEXT("def Mesh \"Mesh%d\" ( apiSchemas = [\"MaterialBindingAPI\"] )\n{\n    int[] faceVertexCounts = [3]\n    int[] faceVertexIndices = [0, 1, 2]\n    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]\n"
                    "    uniform token subdivisionScheme = \"none\"\n    rel material:binding:collection:x = [</C.collection:%s>, </Mat>]\n}\n\n"), NumMeshes++, Collection);
            }

            FString       Error;
            const FString Filename = Root + TEXT("/Collections/") + Name + TEXT(".usda");
            OutScene = FImportScene();
            return WriteText(Filename, Text) && Importer.ImportFromFile(FStringView(Filename), EMeshImportFlags::Default, OutScene, Error);
        };

        const auto IsBound = [](const FImportScene& Scene, const CHAR_T* Name)
        {
            const int32 Node = FindNode(Scene, Name);
            return Node >= 0 && Scene.Nodes[Node].Materials.Size() == 1 && Scene.Nodes[Node].Materials[0] >= 0;
        };

        const auto HasWarning = [](const FImportScene& Scene, const CHAR_T* Text)
        {
            return Scene.Warnings.ContainsWithPredicate([Text](const FString& Warning) { return Warning.Contains(Text); });
        };

        // Collection Index with those of Others, and the mesh when it's told to
        const auto AddCollection = [](int32 Index, const TArray<int32>& Others, const CHAR_T* Path, bool bExpressions, FString& InOutSchemas, FString& InOutCollections)
        {
            InOutSchemas += FString::Printf(TEXT("%s\"CollectionAPI:c%d\""), InOutSchemas.IsEmpty() ? TEXT("") : TEXT(", "), Index);
            FString Members;
            for (int32 Other : Others)
            {
                Members += Members.IsEmpty() ? TEXT("") : bExpressions ? TEXT(" + ") : TEXT(", ");
                Members += FString::Printf(bExpressions ? TEXT("%%:c%d") : TEXT("</C.collection:c%d>"), Other);
            }

            if (Path)
            {
                Members += Members.IsEmpty() ? TEXT("") : bExpressions ? TEXT(" + ") : TEXT(", ");
                Members += bExpressions ? FString(Path) : FString(TEXT("<")) + Path + TEXT(">");
            }

            InOutCollections += FString::Printf(bExpressions ? TEXT("    uniform pathExpression collection:c%d:membershipExpression = \"%s\"\n") : TEXT("    rel collection:c%d:includes = [%s]\n"), Index, *Members);
        };

        // Two collections a level that each have both of the next level's, the last level having the mesh
        const auto ImportLevels = [&](int32 NumLevels, bool bExpressions, FImportScene& OutScene)
        {
            FString Schemas;
            FString Collections;
            for (int32 Index = 0; Index < NumLevels * 2; ++Index)
            {
                const int32 Next = (Index / 2 + 1) * 2;
                AddCollection(Index, Next < NumLevels * 2 ? TArray<int32>({ Next, Next + 1 }) : TArray<int32>(), Next < NumLevels * 2 ? nullptr : TEXT("/Mesh0"), bExpressions, Schemas, Collections);
            }

            return Import(TEXT("levels"), Schemas, Collections, { TEXT("c0") }, OutScene);
        };

        FImportScene Scene;

        // The only warning is of the material, which has no surface
        TEST_EXPECT(ImportLevels(40, false, Scene) && IsBound(Scene, TEXT("Mesh0")) && Scene.Warnings.Size() == 1);
        TEST_EXPECT(ImportLevels(12, true, Scene) && IsBound(Scene, TEXT("Mesh0")) && Scene.Warnings.Size() == 1);
        TEST_EXPECT(ImportLevels(40, true, Scene) && !IsBound(Scene, TEXT("Mesh0")) && HasWarning(Scene, TEXT("has more than 131072 patterns")));

        for (const bool bExpressions : { false, true })
        {
            // A chain of as many as may be nested, and of one more, which only the query that comes from its start leaves the last of out
            const CHAR_T* BothMeshes = bExpressions ? TEXT("/Mesh0 + /Mesh1") : TEXT("/Mesh0>, </Mesh1");
            for (const int32 NumCollections : { 64, 65 })
            {
                FString Schemas;
                FString Collections;
                for (int32 Index = 0; Index < NumCollections; ++Index)
                {
                    AddCollection(Index, Index + 1 < NumCollections ? TArray<int32>({ Index + 1 }) : TArray<int32>(), Index + 1 < NumCollections ? nullptr : BothMeshes, bExpressions, Schemas, Collections);
                }

                TEST_EXPECT(Import(TEXT("chain"), Schemas, Collections, { TEXT("c0"), TEXT("c1") }, Scene) && IsBound(Scene, TEXT("Mesh1")));
                TEST_EXPECT(IsBound(Scene, TEXT("Mesh0")) == (NumCollections == 64) && HasWarning(Scene, TEXT("/C.collection:c0 is made of collections more than 64 deep")) == (NumCollections == 65));
            }

            // Ten that each have all the others, in more than a million ways
            FString Schemas;
            FString Collections;
            for (int32 Index = 0; Index < 10; ++Index)
            {
                TArray<int32> Others;
                for (int32 Other = 0; Other < 10; ++Other)
                {
                    if (Other != Index)
                    {
                        Others.Add(Other);
                    }
                }

                AddCollection(Index, Others, Index == 9 ? TEXT("/Mesh0") : nullptr, bExpressions, Schemas, Collections);
            }

            TEST_EXPECT(Import(TEXT("circles"), Schemas, Collections, { TEXT("c0") }, Scene) && IsBound(Scene, TEXT("Mesh0")) && HasWarning(Scene, TEXT("name one another in too many ways")));

            // Three in a circle have the same members, whichever a query comes to first
            Schemas     = FString();
            Collections = FString();
            AddCollection(0, { 1 }, TEXT("/Mesh1"), bExpressions, Schemas, Collections);
            AddCollection(1, { 2 }, nullptr, bExpressions, Schemas, Collections);
            AddCollection(2, { 0 }, TEXT("/Mesh0"), bExpressions, Schemas, Collections);
            TEST_EXPECT(Import(TEXT("circle"), Schemas, Collections, { TEXT("c0"), TEXT("c1") }, Scene) && IsBound(Scene, TEXT("Mesh0")) && IsBound(Scene, TEXT("Mesh1")));
            TEST_EXPECT(HasWarning(Scene, TEXT("itself")) && !HasWarning(Scene, TEXT("too many ways")));
        }
    }

    TEST_SECTION(TEXT("NURBS patches tessellated and trimmed, a tet mesh's surface, a volume's OpenVDB fields, and curves and points as empty nodes"));
    {
        FImportScene  Scene;
        FString       Error;
        const FString Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD/");
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixtures + TEXT("geometry.usda")), EMeshImportFlags::Default, Scene, Error));

        // The rational cylinder lies on its circle with radial normals, and its st blends as its points do: the control point at a double
        // knot is on the surface with its own coordinates
        const int32 Cylinder = FindNode(Scene, TEXT("Cylinder"));
        TEST_EXPECT(Cylinder >= 0 && Scene.Nodes[Cylinder].Mesh >= 0);
        if (Cylinder >= 0 && Scene.Nodes[Cylinder].Mesh >= 0)
        {
            const FMeshData& Mesh = Scene.Meshes[Scene.Nodes[Cylinder].Mesh];
            TEST_EXPECT(Mesh.Indices.Size() == 4 * 8 * 2 * 3);

            bool bOnCircle = true;
            bool bAtControlPoint = false;
            for (const FSourceVertex& Vertex : Mesh.Vertices)
            {
                const float Radius = std::sqrt(Vertex.Position.X * Vertex.Position.X + Vertex.Position.Y * Vertex.Position.Y);
                bOnCircle = bOnCircle && std::fabs(Radius - 2.0f) < 1e-4f && (Vertex.Normal.X * Vertex.Position.X + Vertex.Normal.Y * Vertex.Position.Y) / Radius > 0.999f;
                if (std::fabs(Vertex.Position.X) < 1e-5f && std::fabs(Vertex.Position.Y - 2.0f) < 1e-5f && std::fabs(Vertex.Position.Z) < 1e-5f)
                {
                    bAtControlPoint = std::fabs(Vertex.TexCoord.X - 0.25f) < 1e-5f && std::fabs(Vertex.TexCoord.Y - 1.0f) < 1e-5f;
                }
            }

            TEST_EXPECT(bOnCircle && bAtControlPoint);
        }

        // The plate keeps its square less the circular hole its second loop cuts, whose polygon is just inside the circle
        const int32 Plate = FindNode(Scene, TEXT("Plate"));
        TEST_EXPECT(Plate >= 0 && Scene.Nodes[Plate].Mesh >= 0);
        if (Plate >= 0 && Scene.Nodes[Plate].Mesh >= 0)
        {
            const FMeshData& Mesh = Scene.Meshes[Scene.Nodes[Plate].Mesh];
            double Area = 0.0;
            for (int32 Index = 0; Index < Mesh.Indices.Size(); Index += 3)
            {
                const FVector3 A = Mesh.Vertices[Mesh.Indices[Index]].Position;
                const FVector3 B = Mesh.Vertices[Mesh.Indices[Index + 1]].Position;
                const FVector3 C = Mesh.Vertices[Mesh.Indices[Index + 2]].Position;
                Area += 0.5 * (B - A).CrossProduct(C - A).GetLength();
            }

            bool bOutsideHole = true;
            for (const FSourceVertex& Vertex : Mesh.Vertices)
            {
                const float X = Vertex.Position.X - 5.0f;
                const float Y = Vertex.Position.Y - 5.0f;
                bOutsideHole = bOutsideHole && std::sqrt(X * X + Y * Y) > 2.5f * 0.995f;
            }

            TEST_EXPECT(std::fabs(Area - 100.0 * (1.0 - 3.14159265358979323846 / 16.0)) < 0.1 && bOutsideHole);
        }

        // Two tetrahedra sharing a face leave the six faces OpenUSD's ComputeSurfaceFaces finds
        const int32 Tets = FindNode(Scene, TEXT("Tets"));
        TEST_EXPECT(Tets >= 0 && Scene.Nodes[Tets].Mesh >= 0 && Scene.Meshes[Scene.Nodes[Tets].Mesh].Indices.Size() == 6 * 3);

        // The density field's files over time, in seconds at the default 24 time codes a second; the Field3D one is left out
        const int32 Smoke = FindNode(Scene, TEXT("Smoke"));
        TEST_EXPECT(Smoke >= 0 && Scene.Nodes[Smoke].Volume == 0 && Scene.Volumes.Size() == 1 && Scene.Volumes[0].Fields.Size() == 1);
        if (Scene.Volumes.Size() == 1 && Scene.Volumes[0].Fields.Size() == 1)
        {
            const FImportVolumeField& Density = Scene.Volumes[0].Fields[0];
            TEST_EXPECT(Density.Name == TEXT("density") && Density.GridName == TEXT("density") && Density.SourcePaths.Size() == 2 && Density.Times.Size() == 2);
            TEST_EXPECT(Density.SourcePaths.Size() == 2 && Density.SourcePaths[0].EndsWith(TEXT("smoke_0001.vdb")) && Density.SourcePaths[1].EndsWith(TEXT("smoke_0002.vdb")));
            TEST_EXPECT(Density.Times.Size() == 2 && std::fabs(Density.Times[0] - 1.0 / 24.0) < 1e-12 && std::fabs(Density.Times[1] - 2.0 / 24.0) < 1e-12);
        }

        TEST_EXPECT(Scene.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("Field3DAsset")); }));
        TEST_EXPECT(Scene.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("2 curves, point clouds")); }));
        TEST_EXPECT(FindNode(Scene, TEXT("Hair")) >= 0 && Scene.Nodes[FindNode(Scene, TEXT("Hair"))].Mesh < 0);
    }

    TEST_SECTION(TEXT("Trim curves of fewer points than none or more than there are leave their patch untrimmed, faces of such counts are refused, and a surface refines as far as it can"));
    {
        for (const CHAR_T* Curves : { TEXT("int[] trimCurve:counts = [2]\n    int[] trimCurve:orders = [3, 2]\n    int[] trimCurve:vertexCounts = [-1000, 3]"),
                                      TEXT("int[] trimCurve:counts = [2]\n    int[] trimCurve:orders = [-1000, 2]\n    int[] trimCurve:vertexCounts = [3, 3]"),
                                      TEXT("int[] trimCurve:counts = [1]\n    int[] trimCurve:orders = [2]\n    int[] trimCurve:vertexCounts = [2147483647]"),
                                      TEXT("int[] trimCurve:counts = [1]\n    int[] trimCurve:orders = [2147483647]\n    int[] trimCurve:vertexCounts = [3]") })
        {
            const FString Text = FString(TEXT("#usda 1.0\n\ndef NurbsPatch \"Patch\"\n{\n    int uVertexCount = 2\n    int vVertexCount = 2\n    int uOrder = 2\n    int vOrder = 2\n")) +
                                 TEXT("    double[] uKnots = [0, 0, 1, 1]\n    double[] vKnots = [0, 0, 1, 1]\n    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0), (1, 1, 0)]\n    ") + Curves +
                                 TEXT("\n    double[] trimCurve:knots = [0, 0, 0.5, 1, 1]\n    double2[] trimCurve:ranges = [(0, 1), (0, 1)]\n    double3[] trimCurve:points = [(0, 0, 1), (1, 0, 1), (0, 1, 1)]\n}\n");
            FImportScene Scene;
            FString      Error;
            TEST_EXPECT(WriteText(Root + TEXT("/Counts/trims.usda"), Text) && Importer.ImportFromFile(FStringView(Root + TEXT("/Counts/trims.usda")), EMeshImportFlags::Default, Scene, Error));
            TEST_EXPECT(Scene.Meshes.Size() == 1 && HasWarning(Scene, TEXT("trim curves that don't fit together")));
        }

        for (const CHAR_T* Counts : { TEXT("-1, 5"), TEXT("2147483647, 2147483647, 6") })
        {
            FImportScene Scene;
            FString      Error;
            TEST_EXPECT(WriteText(Root + TEXT("/Counts/faces.usda"), FString::Printf(TEXT("#usda 1.0\n\ndef Mesh \"Faces\"\n{\n    int[] faceVertexCounts = [%s]\n    int[] faceVertexIndices = [0, 1, 2, 3]\n    point3f[] points = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)]\n}\n"), Counts)));
            TEST_EXPECT(!Importer.ImportFromFile(FStringView(Root + TEXT("/Counts/faces.usda")), EMeshImportFlags::Default, Scene, Error) && Error.Contains(TEXT("corners")));
        }

        // More faces along one edge than the vertex splitting it can have around it
        FString Counts;
        FString Indices;
        FString Points = TEXT("(0, 0, 0), (0, 0, 1)");
        for (int32 Page = 0; Page < 32768; ++Page)
        {
            Counts  += TEXT("4, ");
            Indices += FString::Printf(TEXT("0, 1, %d, %d, "), Page * 2 + 3, Page * 2 + 2);
            Points  += FString::Printf(TEXT(", (1, %d, 0), (1, %d, 1)"), Page, Page);
        }

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(WriteText(Root + TEXT("/Counts/book.usda"), FString(TEXT("#usda 1.0\n\ndef Mesh \"Book\"\n{\n    int[] faceVertexCounts = [")) + Counts + TEXT("]\n    int[] faceVertexIndices = [") + Indices + TEXT("]\n    point3f[] points = [") + Points + TEXT("]\n}\n")));
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Counts/book.usda")), EMeshImportFlags::Default, Scene, Error) && Scene.Meshes.Size() == 1 && Scene.Meshes[0].Indices.Size() == 32768 * 2 * 3);
        TEST_EXPECT(HasWarning(Scene, TEXT("to level 0 rather than 2: An edge has 32768 faces")));
    }

    TEST_SECTION(TEXT("Purpose and visibility as UsdGeomImageable computes them: proxies, guides and what's invisible left out unless the import keeps them"));
    {
        const FString Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD/");
        FJsonValue    Expected;
        TEST_EXPECT(Json::LoadFromFile(Fixtures + TEXT("purposes.results.json"), Expected) && Expected.NumMembers() == 11);

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixtures + TEXT("purposes.usda")), EMeshImportFlags::Default, Scene, Error));
        for (int32 Member = 0; Member < Expected.NumMembers(); ++Member)
        {
            const int32 Node   = FindNode(Scene, *Expected.GetMemberName(Member));
            const bool  bShown = Node >= 0 && Scene.Nodes[Node].Mesh >= 0;
            const bool  bWant  = Expected.GetMemberValue(Member).Find(TEXT("shown"))->GetBoolOr(false);
            if (bShown != bWant)
            {
                LOG_ERROR("%s is %s", *Expected.GetMemberName(Member), bShown ? TEXT("shown") : TEXT("left out"));
            }

            TEST_EXPECT(bShown == bWant);
        }

        // Nodes left out with nothing shown under them go; the proxy's node stays for the render mesh inside it
        TEST_EXPECT(FindNode(Scene, TEXT("Hidden")) < 0 && FindNode(Scene, TEXT("Guide")) < 0 && FindNode(Scene, TEXT("Proxy")) >= 0);
        TEST_EXPECT(Scene.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("proxies or guides")); }));
        TEST_EXPECT(Scene.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("invisible")); }));

        FImportScene Kept;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixtures + TEXT("purposes.usda")), EMeshImportFlags::Default | EMeshImportFlags::KeepProxies | EMeshImportFlags::KeepGuides | EMeshImportFlags::KeepInvisible, Kept, Error));
        TEST_EXPECT(Kept.Meshes.Size() == 11);

        // Each purpose kept or left out on its own: a prim of no purpose shows by its visibility, and one of a purpose kept by that purpose's
        // effective visibility, as OpenUSD computes both; a guide shows only where its guide visibility says so
        for (int32 Combination = 0; Combination < 8; ++Combination)
        {
            const bool       bRender = (Combination & 1) != 0;
            const bool       bProxy  = (Combination & 2) != 0;
            const bool       bGuide  = (Combination & 4) != 0;
            EMeshImportFlags Flags   = EMeshImportFlags::Default | (bRender ? EMeshImportFlags::None : EMeshImportFlags::ExcludeRenderPurpose);
            Flags |= (bProxy ? EMeshImportFlags::KeepProxies : EMeshImportFlags::None) | (bGuide ? EMeshImportFlags::KeepGuides : EMeshImportFlags::None);

            FImportScene Purposes;
            TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixtures + TEXT("purposes.usda")), Flags, Purposes, Error));
            for (int32 Member = 0; Member < Expected.NumMembers(); ++Member)
            {
                const FJsonValue& Mesh       = Expected.GetMemberValue(Member);
                const FString     Purpose    = Mesh.Find(TEXT("purpose"))->GetStringOr(TEXT(""));
                const bool        bEffective = Mesh.Find(TEXT("effective"))->GetBoolOr(false);
                const bool        bIncluded  = Purpose == TEXT("default") || (Purpose == TEXT("render") && bRender) || (Purpose == TEXT("proxy") && bProxy) || (Purpose == TEXT("guide") && bGuide);
                const int32       Node       = FindNode(Purposes, *Expected.GetMemberName(Member));
                const bool        bShown     = Node >= 0 && Purposes.Nodes[Node].Mesh >= 0;
                TEST_EXPECT(bShown == (bIncluded && bEffective));
                if (bShown != (bIncluded && bEffective))
                {
                    LOG_ERROR("Keeping render %d, proxy %d and guide %d, %s is %s", bRender, bProxy, bGuide, *Expected.GetMemberName(Member), bShown ? TEXT("shown") : TEXT("left out"));
                }
            }
        }
    }

    TEST_SECTION(TEXT("Native instances: each prototype imported once and its instances placed through an instance list, a sheared one copied"));
    {
        FImportScene  Scene;
        FString       Error;
        const FString Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD/");
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixtures + TEXT("native_instances.usda")), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(Scene.Instancers.Size() == 2);
        if (Scene.Instancers.Size() == 2)
        {
            // The small crates' prototype holds the box, the large one's the box and its lid, each once
            const FImportInstancer& Small = Scene.Instancers[0];
            const FImportInstancer& Large = Scene.Instancers[1];
            TEST_EXPECT(Small.ProtoIndices.Size() == 2 && Large.ProtoIndices.Size() == 1 && Small.Prototypes.Size() == 1 && Large.Prototypes.Size() == 1);

            int32 SmallMeshes = 0;
            int32 LargeMeshes = 0;
            for (int32 Node = 0; Node < Scene.Nodes.Size(); ++Node)
            {
                for (int32 Parent = Scene.Nodes[Node].Parent; Parent >= 0 && Scene.Nodes[Node].Mesh >= 0; Parent = Scene.Nodes[Parent].Parent)
                {
                    SmallMeshes += Parent == Small.Prototypes[0] ? 1 : 0;
                    LargeMeshes += Parent == Large.Prototypes[0] ? 1 : 0;
                }
            }

            TEST_EXPECT(SmallMeshes == 1 && LargeMeshes == 2);

            // Each instance's scale, rotation and position place a point where the instance's own node does, mirrors included
            const FVector3 Point(1.0f, 2.0f, 3.0f);
            const CHAR_T* Names[2] = { TEXT("CrateA"), TEXT("CrateB") };
            for (int32 Instance = 0; Instance < Small.ProtoIndices.Size() && Instance < 2; ++Instance)
            {
                const FMatrix4 World  = ImportScenes::GetWorldTransform(Scene, FindNode(Scene, Names[Instance]));
                const FVector3 Expect = FVector3(Point.X * World.M[0][0] + Point.Y * World.M[1][0] + Point.Z * World.M[2][0] + World.M[3][0],
                                                 Point.X * World.M[0][1] + Point.Y * World.M[1][1] + Point.Z * World.M[2][1] + World.M[3][1],
                                                 Point.X * World.M[0][2] + Point.Y * World.M[1][2] + Point.Z * World.M[2][2] + World.M[3][2]);

                const FVector3 Scaled = FVector3(Point.X * Small.Scales[Instance].X, Point.Y * Small.Scales[Instance].Y, Point.Z * Small.Scales[Instance].Z);
                const FVector4 Q      = Small.Orientations[Instance];
                const FVector3 Axis(Q.X, Q.Y, Q.Z);
                const FVector3 Twice  = Axis.CrossProduct(Scaled) * 2.0f;
                const FVector3 Placed = Scaled + Twice * Q.W + Axis.CrossProduct(Twice) + Small.Positions[Instance];
                TEST_EXPECT((Placed - Expect).GetLength() < 1e-4f);
            }
        }

        // The sheared crate keeps its own copy of the box, and the crate that isn't instanced is imported as it is
        const int32 Sheared = FindNode(Scene, TEXT("CrateSheared"));
        bool bShearedCopy = false;
        for (int32 Node = 0; Node < Scene.Nodes.Size(); ++Node)
        {
            bShearedCopy = bShearedCopy || (Scene.Nodes[Node].Parent == Sheared && Scene.Nodes[Node].Mesh >= 0 && !Scene.Nodes[Node].bPrototype);
        }

        TEST_EXPECT(Sheared >= 0 && bShearedCopy);
        TEST_EXPECT(Scene.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("3 instances of 2 prototypes")); }));
        TEST_EXPECT(Scene.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("1 instances whose transforms shear")); }));

        // The import's own variant selection wins over the stage's, so the large crate is small like the others and shares their prototype
        FModelImportOptions Small;
        Small.VariantSelections.Add(FString(TEXT("size")), FString(TEXT("small")));
        FImportScene Chosen;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixtures + TEXT("native_instances.usda")), Small, Chosen, Error));
        TEST_EXPECT(Chosen.Instancers.Size() == 1 && Chosen.Instancers[0].ProtoIndices.Size() == 3);

        // Selections are model import settings, written in set order and read back
        FModelImportSettings Settings;
        Settings.VariantSelections.Add(FString(TEXT("size")), FString(TEXT("large")));
        Settings.VariantSelections.Add(FString(TEXT("look")), FString(TEXT("red")));
        const FJsonValue    Written = FModelAssetFactory::WriteSettings(Settings);
        FModelImportSettings Read;
        TEST_EXPECT(FModelAssetFactory::ReadSettings(Written, Read, Error) && Read.VariantSelections.Size() == 2 && *Read.VariantSelections.Find(FString(TEXT("look"))) == TEXT("red"));
        const FJsonValue* WrittenSelections = Written.Find(TEXT("VariantSelections"));
        TEST_EXPECT(WrittenSelections && WrittenSelections->NumMembers() == 2 && WrittenSelections->GetMemberName(0) == TEXT("look"));

        FJsonValue Broken = Written;
        Broken.AddMember(TEXT("VariantSelections"), FJsonValue::MakeArray());
        TEST_EXPECT(!FModelAssetFactory::ReadSettings(Broken, Read, Error) && Error.Contains(TEXT("VariantSelections")));

        // As assets, each prototype's meshes and an instance list per prototype
        const FString Content = Root + TEXT("/NativeGame/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(ModelFactory);
        const FAssetImportResult Result = AssetImporter.ImportFile(Fixtures + TEXT("native_instances.usda"), TEXT("/Project/Crates"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Crates/Instances/CrateA.dxrasset"))) && Result.WrittenAssets.Contains(FString(TEXT("/Project/Crates/Instances/CrateLarge.dxrasset"))));

        FAssetFileReader       Reader;
        TArray64<uint8>        Payload;
        FInstanceListAssetData List;
        TEST_EXPECT(Reader.Open(Content + TEXT("/Crates/Instances/CrateA.dxrasset"), Error) && Reader.ReadChunk(AssetChunk::Data, Payload, Error));
        TEST_EXPECT(InstanceListAssets::Read(Payload, List, Error) && List.Prototypes.Size() == 1 && List.Prototypes[0].IsSet() && List.ProtoIndices.Size() == 2);
    }

    TEST_SECTION(TEXT("Gprims become the meshes OpenUSD's GeomUtil makes for Hydra, on their axes, sized as authored"));
    {
        FImportScene  Scene;
        FString       Error;
        const FString Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD/");
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixtures + TEXT("gprims.usda")), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(Scene.Meshes.Size() == 7);

        // Every point GeomUtil generates is a vertex, the stage's Y-up space mirrored into the engine's, and the faces make as many triangles
        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(Fixtures + TEXT("gprims.geomutil.json"), Expected) && Expected.IsObject());
        for (int32 Member = 0; Member < Expected.NumMembers(); ++Member)
        {
            const FString&    Name  = Expected.GetMemberName(Member);
            const FJsonValue& Shape = Expected.GetMemberValue(Member);
            const int32       Node  = FindNode(Scene, *Name);
            TEST_EXPECT(Node >= 0 && Scene.Nodes[Node].Mesh >= 0);
            if (Node < 0 || Scene.Nodes[Node].Mesh < 0)
            {
                continue;
            }

            const FMeshData& Mesh = Scene.Meshes[Scene.Nodes[Node].Mesh];
            TEST_EXPECT(Mesh.Indices.Size() / 3 == Shape.Find(TEXT("triangles"))->GetInt64Or(-1));

            const FJsonValue& Points = *Shape.Find(TEXT("points"));
            for (int32 Index = 0; Index < Points.Num(); ++Index)
            {
                const FVector3 Point(float(Points[Index][0].GetDoubleOr(0.0)), float(Points[Index][1].GetDoubleOr(0.0)), -float(Points[Index][2].GetDoubleOr(0.0)));
                bool bFound = false;
                for (const FSourceVertex& Vertex : Mesh.Vertices)
                {
                    bFound = bFound || (Vertex.Position - Point).GetLength() < 1.0e-4f;
                }

                TEST_EXPECT(bFound);
            }
        }

        // A tapered cylinder's rings keep their own radii, the bottom one mirrored to the engine's +Z
        const FMeshData& Taper = Scene.Meshes[Scene.Nodes[FindNode(Scene, TEXT("Taper"))].Mesh];
        float BottomRadius = 0.0f;
        float TopRadius    = 0.0f;
        for (const FSourceVertex& Vertex : Taper.Vertices)
        {
            const float Radius = FVector2(Vertex.Position.X, Vertex.Position.Y).GetLength();
            BottomRadius = IsNear(Vertex.Position.Z, 2.0f) ? Math::Max(BottomRadius, Radius) : BottomRadius;
            TopRadius    = IsNear(Vertex.Position.Z, -2.0f) ? Math::Max(TopRadius, Radius) : TopRadius;
        }

        TEST_EXPECT(IsNear(BottomRadius, 2.0f) && IsNear(TopRadius, 1.0f));
        TEST_EXPECT(!HasWarning(Scene, TEXT("gprims")));
    }

    TEST_SECTION(TEXT("Eight slots reading the same texture coordinates each keep them, the later ones sharing the first's"));
    {
        // Triangle k is bound to material Mk and its corners read st (k / 10, 0), (k / 10 + 0.05, 0) and (k / 10, 0.5) through indices
        static constexpr int32 NumSlots = 8;
        FString Counts;
        FString Corners;
        FString Points;
        FString TexCoords;
        FString TexCoordIndices;
        FString Subsets;
        FString Materials;
        for (int32 Slot = 0; Slot < NumSlots; ++Slot)
        {
            const CHAR_T* Separator = Slot == 0 ? TEXT("") : TEXT(", ");
            Counts.Append(FString::Printf(TEXT("%s3"), Separator));
            Corners.Append(FString::Printf(TEXT("%s%d, %d, %d"), Separator, Slot * 3, Slot * 3 + 1, Slot * 3 + 2));
            Points.Append(FString::Printf(TEXT("%s(%d, 0, 0), (%d, 0, 0), (%d, 1, 0)"), Separator, Slot, Slot + 1, Slot));
            TexCoords.Append(FString::Printf(TEXT("%s(%.2f, 0), (%.2f, 0), (%.2f, 0.5)"), Separator, Slot * 0.1, Slot * 0.1 + 0.05, Slot * 0.1));
            TexCoordIndices.Append(FString::Printf(TEXT("%s%d, %d, %d"), Separator, Slot * 3 + 2, Slot * 3 + 1, Slot * 3));
            Subsets.Append(FString::Printf(TEXT("    def GeomSubset \"S%d\" (\n        prepend apiSchemas = [\"MaterialBindingAPI\"]\n    )\n    {\n")
                TEXT("        uniform token elementType = \"face\"\n        uniform token familyName = \"materialBind\"\n        int[] indices = [%d]\n")
                TEXT("        rel material:binding = </Looks/M%d>\n    }\n"), Slot, Slot, Slot));
            Materials.Append(FString::Printf(TEXT("    def Material \"M%d\"\n    {\n        token outputs:surface.connect = </Looks/M%d/Surface.outputs:surface>\n")
                TEXT("        def Shader \"Surface\"\n        {\n            uniform token info:id = \"UsdPreviewSurface\"\n")
                TEXT("            color3f inputs:diffuseColor = (%d, 0, 0)\n            token outputs:surface\n        }\n    }\n"), Slot, Slot, Slot));
        }

        // The texture coordinates' indices list each triangle's corners backwards, so they're read through the indices, not in order
        TEST_EXPECT(WriteText(Root + TEXT("/Slots/slots.usda"), FString::Printf(TEXT("#usda 1.0\n(\n    metersPerUnit = 1\n    upAxis = \"Y\"\n)\n\n")
            TEXT("def Mesh \"Strip\" (\n    prepend apiSchemas = [\"MaterialBindingAPI\"]\n)\n{\n    int[] faceVertexCounts = [%s]\n    int[] faceVertexIndices = [%s]\n")
            TEXT("    point3f[] points = [%s]\n    texCoord2f[] primvars:st = [%s] (\n        interpolation = \"faceVarying\"\n    )\n    int[] primvars:st:indices = [%s]\n")
            TEXT("    uniform token subdivisionScheme = \"none\"\n%s}\n\ndef Scope \"Looks\"\n{\n%s}\n"),
            *Counts, *Corners, *Points, *TexCoords, *TexCoordIndices, *Subsets, *Materials)));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Slots/slots.usda")), EMeshImportFlags::Default, Scene, Error));
        // Slot 0 is the mesh's own binding, which has none and no faces, and every subset's slot after it shares its coordinates
        const int32 Strip = FindNode(Scene, TEXT("Strip"));
        TEST_EXPECT(Strip >= 0 && Scene.Nodes[Strip].Mesh >= 0 && Scene.Nodes[Strip].Materials.Size() == NumSlots + 1);
        if (Strip >= 0 && Scene.Nodes[Strip].Mesh >= 0)
        {
            // Each slot's triangle k keeps its own coordinates, read through the reversed indices with v turned: (k, 0) reads (k / 10, 0.5),
            // (k + 1, 0) reads (k / 10 + 0.05, 1) and (k, 1) reads (k / 10, 1)
            const FMeshData& Mesh = Scene.Meshes[Scene.Nodes[Strip].Mesh];
            TEST_EXPECT(Mesh.SubMeshes.Size() == NumSlots);
            int32 Matched = 0;
            for (const FSubMesh& SubMesh : Mesh.SubMeshes)
            {
                float Lowest = 1.0e30f;
                for (uint32 Corner = 0; Corner < SubMesh.IndexCount; ++Corner)
                {
                    Lowest = Math::Min(Lowest, Mesh.Vertices[Mesh.Indices[SubMesh.StartIndex + Corner]].Position.X);
                }

                const float Slot = Lowest;
                for (uint32 Corner = 0; Corner < SubMesh.IndexCount; ++Corner)
                {
                    const FSourceVertex& Vertex = Mesh.Vertices[Mesh.Indices[SubMesh.StartIndex + Corner]];
                    const float          U      = IsNear(Vertex.Position.X, Slot + 1.0f) ? Slot * 0.1f + 0.05f : Slot * 0.1f;
                    const float          V      = IsNear(Vertex.Position.X, Slot) && IsNear(Vertex.Position.Y, 0.0f) ? 0.5f : 1.0f;
                    Matched += IsNear(Vertex.TexCoord.X, U) && IsNear(Vertex.TexCoord.Y, V) ? 1 : 0;
                }
            }

            TEST_EXPECT(Matched == NumSlots * 3);
        }
    }

    TEST_SECTION(TEXT("A USDZ package imports from its root layer, the images inside it carried in the scene as though they lay beside it"));
    {
        FImportScene  Scene;
        FString       Error;
        const FString Package = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD/package.usdz");
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Package), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(Scene.Meshes.Size() == 1 && Scene.Materials.Size() == 1 && Scene.Textures.Size() == 1);
        TEST_EXPECT(Scene.Textures[0].EmbeddedData.Size() == 75 && Scene.Textures[0].SourcePath.EndsWith(TEXT("Fixtures/USD/textures/checker.png")));
        TEST_EXPECT(Scene.Materials[0].Textures[EMaterialTexture::Diffuse] == 0 && FindNode(Scene, TEXT("Attached")) >= 0);
        TEST_EXPECT(IsNear(Scene.Nodes[FindNode(Scene, TEXT("Attached"))].LocalTransform.GetTranslation().Z, -2.0f));

        // Its layers are read from the package, which is the source, so nothing else is
        TEST_EXPECT(Scene.CompanionFiles.IsEmpty());

        TEST_EXPECT(!Importer.ImportFromFile(FStringView(Root + TEXT("/missing.usdz")), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(Importer.MatchExtenstion(FStringView(FString(TEXT("a.usdc")))) && Importer.MatchExtenstion(FStringView(FString(TEXT("b.USD")))) && !Importer.MatchExtenstion(FStringView(FString(TEXT("c.fbx")))));
    }

    TEST_SECTION(TEXT("Packages inside a package are read too, and images of one name in two of them are two textures"));
    {
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD/nested_model.usdz")), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(Scene.Meshes.Size() == 2 && Scene.Materials.Size() == 2 && Scene.Textures.Size() == 2 && Scene.Warnings.IsEmpty());
        if (Scene.Materials.Size() == 2 && Scene.Textures.Size() == 2)
        {
            const int32 First  = Scene.Materials[0].Textures[EMaterialTexture::Diffuse];
            const int32 Second = Scene.Materials[1].Textures[EMaterialTexture::Diffuse];
            TEST_EXPECT(First >= 0 && Second >= 0 && First != Second && Scene.Textures[0].EmbeddedData.Size() == 75 && Scene.Textures[1].EmbeddedData.Size() == 73);
            TEST_EXPECT(Scene.Textures[0].SourcePath.EndsWith(TEXT("Fixtures/USD/textures/checker.png")) && Scene.Textures[1].SourcePath.EndsWith(TEXT("Fixtures/USD/textures/checker.png")));
        }
    }

    TEST_SECTION(TEXT("Subdivision surfaces Blender wrote refine to the settings' level as its Subdivision modifier refines them, their UVs too"));
    {
        const FString Folder = Paths::GetEngineDir() + TEXT("/Tests/Core/Core-Tests/Fixtures/Subdivision");
        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(Folder + TEXT("/subdivision_blender_usd.json"), Expected) && Expected.Find(TEXT("meshes")));

        FModelImportOptions Options;
        Options.Flags            = EMeshImportFlags::None;
        Options.SubdivisionLevel = 2;
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("/subdivision_blender.usda")), Options, Scene, Error) && Scene.Meshes.Size() == 2);
        const FJsonValue* Meshes = Expected.Find(TEXT("meshes"));
        for (int32 Index = 0; Meshes && Index < Meshes->Num(); ++Index)
        {
            const FJsonValue& Reference = (*Meshes)[Index];
            const FMeshData*  Mesh      = nullptr;
            for (const FMeshData& Candidate : Scene.Meshes)
            {
                Mesh = Candidate.Name == Reference.Find(TEXT("mesh"))->GetStringOr(TEXT("")) ? &Candidate : Mesh;
            }

            TEST_EXPECT(Mesh && Mesh->Indices.Size() == Reference.Find(TEXT("faces"))->GetInt64Or(0) * 6);
            if (!Mesh)
            {
                continue;
            }

            // Each of Blender's face corners is a vertex here, Z-up turned Y-up and V flipped, and each vertex here one of its corners
            const FJsonValue& Points  = *Reference.Find(TEXT("points"));
            const FJsonValue& Corners = *Reference.Find(TEXT("corners"));
            TArray<bool> Matched;
            Matched.Reset(Mesh->Vertices.Size(), false);
            int32 Unmatched = 0;
            for (int32 Corner = 0; Corner < Corners.Num(); ++Corner)
            {
                const FJsonValue& Point = Points[static_cast<int32>(Corners[Corner][0].GetInt64Or(0))];
                const FVector3 Position(static_cast<float>(Point[0].GetDoubleOr(0.0)), static_cast<float>(Point[2].GetDoubleOr(0.0)), static_cast<float>(-Point[1].GetDoubleOr(0.0)));
                const FVector2 TexCoord(static_cast<float>(Corners[Corner][1].GetDoubleOr(0.0)), static_cast<float>(1.0 - Corners[Corner][2].GetDoubleOr(0.0)));
                bool bFound = false;
                for (int32 Vertex = 0; Vertex < Mesh->Vertices.Size(); ++Vertex)
                {
                    const FSourceVertex& Candidate = Mesh->Vertices[Vertex];
                    if (IsNear(Candidate.Position.X, Position.X) && IsNear(Candidate.Position.Y, Position.Y) && IsNear(Candidate.Position.Z, Position.Z) && IsNear(Candidate.TexCoord.X, TexCoord.X) && IsNear(Candidate.TexCoord.Y, TexCoord.Y))
                    {
                        bFound           = true;
                        Matched[Vertex] = true;
                    }
                }

                Unmatched += bFound ? 0 : 1;
            }

            TEST_EXPECT(Unmatched == 0 && !Matched.Contains(false));
        }

        // Told to, the import keeps the cages: the cube's six quads and the tower's eight faces, its triangles as they are
        Options.bSubdivisionCages = true;
        FImportScene Cages;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Folder + TEXT("/subdivision_blender.usda")), Options, Cages, Error) && Cages.Meshes.Size() == 2);
        TEST_EXPECT(Cages.Meshes.Size() == 2 && Cages.Meshes[0].Indices.Size() + Cages.Meshes[1].Indices.Size() == (6 * 2 + 4 * 2 + 4) * 3);
        TEST_EXPECT(HasWarning(Cages, TEXT("imported as their cages")));
    }

    TEST_SECTION(TEXT("Animated transforms placed at the stage's start time code and imported as a stub animation naming them, over the stage's frames"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/Animated/animation.usda"), FString(TEXT(R"(#usda 1.0
(
    endTimeCode = 40
    metersPerUnit = 1
    startTimeCode = 10
    timeCodesPerSecond = 30
    upAxis = "Y"
)

def Xform "Door"
{
    double3 xformOp:translate.timeSamples = {
        0: (0, 0, 0),
        20: (10, 0, 0),
        40: (20, 0, 4),
    }
    uniform token[] xformOpOrder = ["xformOp:translate"]
}

def Xform "Fan"
{
    double xformOp:rotateZ.spline = {
        0: 0; post linear,
        20: 90; post held,
    }
    uniform token[] xformOpOrder = ["xformOp:rotateZ"]
}

def Xform "Still"
{
    double3 xformOp:translate.timeSamples = {
        5: (1, 2, 3),
    }
    uniform token[] xformOpOrder = ["xformOp:translate"]

    def Mesh "Cloth"
    {
        int[] faceVertexCounts = [3]
        int[] faceVertexIndices = [0, 1, 2]
        point3f[] points.timeSamples = {
            10: [(0, 0, 0), (1, 0, 0), (0, 1, 0)],
            20: [(0, 0, 1), (1, 0, 1), (0, 1, 1)],
        }
        uniform token subdivisionScheme = "none"
        vector3f[] velocities = [(0, 0, 3), (0, 0, 3), (0, 0, 3)]
    }
}
)"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Animated/animation.usda")), EMeshImportFlags::None, Scene, Error));

        // Halfway between the first two samples, a quarter turn's half along the spline, and a single sample held
        TEST_EXPECT(HasWorldTransform(Scene, TEXT("Door"), { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  5, 0, 0, 1 }));
        TEST_EXPECT(HasWorldTransform(Scene, TEXT("Fan"), { 0.7071068f, 0.7071068f, 0, 0,  -0.7071068f, 0.7071068f, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 }));
        TEST_EXPECT(HasWorldTransform(Scene, TEXT("Still"), { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  1, 2, 3, 1 }));

        TEST_EXPECT(Scene.Animations.Size() == 1);
        if (Scene.Animations.Size() == 1)
        {
            const FImportAnimation& Animation = Scene.Animations[0];
            TEST_EXPECT(Animation.Name == TEXT("animation") && IsNear(static_cast<float>(Animation.StartTime), 10.0f / 30.0f) && IsNear(static_cast<float>(Animation.EndTime), 40.0f / 30.0f));
            TEST_EXPECT(Animation.AnimatedNodes.Size() == 2 && Animation.AnimatedNodes.Contains(FString(TEXT("Door"))) && Animation.AnimatedNodes.Contains(FString(TEXT("Fan"))));
        }

        TEST_EXPECT(HasWarning(Scene, TEXT("animates 2 transforms")) && HasWarning(Scene, TEXT("1 meshes whose points change over time, imported as geometry caches")));

        // The cloth's points change over time: a cache over the stage's 31 frames, halfway between its samples at time code 15 and held after
        const int32 Cloth = FindNode(Scene, TEXT("Cloth"));
        TEST_EXPECT(Cloth >= 0 && Scene.GeometryCaches.Size() == 1 && Scene.Nodes[Cloth].GeometryCache == 0);
        if (Scene.GeometryCaches.Size() == 1)
        {
            const FImportGeometryCache& Cache = Scene.GeometryCaches[0];
            TEST_EXPECT(Cache.Name == TEXT("Cloth") && Cache.Desc.NumFrames == 31 && Cache.Desc.bConstantTopology && Cache.Desc.bNormals && !Cache.Desc.bUVs && Cache.Desc.bVelocities);

            FGeometryCacheSourceFrame Frame;
            TEST_EXPECT(Cache.Source->ReadFrame(5, Frame, FrameWarnings, Error) && IsNear(static_cast<float>(Frame.Time), 0.5f) && Frame.Positions.Size() == 9 && Frame.FaceIndices.Size() == 3);
            TEST_EXPECT(Frame.Positions.Size() == 9 && IsNear(Frame.Positions[2], 0.5f) && IsNear(Frame.Positions[3], 1.0f) && IsNear(Frame.Positions[8], 0.5f));
            TEST_EXPECT(Frame.Velocities.Size() == 9 && IsNear(Frame.Velocities[2], 3.0f) && Frame.Normals.Size() == 9 && IsNear(Frame.Normals[2], 1.0f));
            TEST_EXPECT(Cache.Source->ReadFrame(30, Frame, FrameWarnings, Error) && IsNear(Frame.Positions[2], 1.0f) && !Cache.Source->ReadFrame(31, Frame, FrameWarnings, Error));
        }

        // Mirrored left-handed, a frame mirrors as the placed mesh does: Z turned and the triangle wound the other way
        FImportScene Mirrored;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Animated/animation.usda")), EMeshImportFlags::ForceLeftHanded, Mirrored, Error) && Mirrored.GeometryCaches.Size() == 1);
        if (Mirrored.GeometryCaches.Size() == 1)
        {
            FGeometryCacheSourceFrame Frame;
            TEST_EXPECT(Mirrored.GeometryCaches[0].Source->ReadFrame(5, Frame, FrameWarnings, Error) && Frame.Positions.Size() == 9 && IsNear(Frame.Positions[2], -0.5f));
            TEST_EXPECT(Frame.Velocities.Size() == 9 && IsNear(Frame.Velocities[2], -3.0f) && Frame.Normals.Size() == 9 && IsNear(Frame.Normals[2], -1.0f));
            TEST_EXPECT(Frame.FaceIndices.Size() == 3 && Frame.FaceIndices[0] == 0 && Frame.FaceIndices[1] == 2 && Frame.FaceIndices[2] == 1);
        }

        // Imported as assets, the animation is a stub whose metadata names what it moves and when
        const FString Content = Root + TEXT("/AnimatedGame/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);

        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(ModelFactory);

        const FAssetImportResult Result = AssetImporter.ImportFile(Root + TEXT("/Animated/animation.usda"), TEXT("/Project/Animated"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);

        FAssetMetadata Metadata;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Animated/Animations/animation.dxrasset"), Metadata, Error));
        const FJsonValue* Nodes = Metadata.Details.IsObject() ? Metadata.Details.Find(TEXT("AnimatedNodes")) : nullptr;
        TEST_EXPECT(Nodes && Nodes->Num() == 2 && IsNear(static_cast<float>(Metadata.Details.Find(TEXT("EndTime"))->GetDoubleOr(0.0)), 40.0f / 30.0f));

        // The cloth's cache is written as an asset, read back a frame at a time
        FGeometryCacheReader Reader;
        FGeometryCacheFrame  Frame;
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Animated/GeometryCaches/Cloth.dxrasset"))));
        TEST_EXPECT(Reader.OpenAsset(Content + TEXT("/Animated/GeometryCaches/Cloth.dxrasset"), Error) && Reader.GetNumFrames() == 31 && (Reader.GetFlags() & GeometryCacheAssets::VelocitiesFlag));
        TEST_EXPECT(Reader.ReadFrame(30, Frame, Error) && std::fabs(Frame.Time - 40.0 / 30.0) < 1.0e-12 && Frame.Indices.Size() == 3);
    }

    TEST_SECTION(TEXT("A file of animation alone imports its stub animation in either mode, one of a camera alone has nothing to import, and an empty one fails"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/Lone/motion.usda"), FString(TEXT(R"(#usda 1.0
(
    endTimeCode = 10
    startTimeCode = 0
    upAxis = "Y"
)

def Xform "Door"
{
    double3 xformOp:translate.timeSamples = {
        0: (0, 0, 0),
        10: (1, 0, 0),
    }
    uniform token[] xformOpOrder = ["xformOp:translate"]
}
)"))));
        TEST_EXPECT(WriteText(Root + TEXT("/Lone/camera.usda"), FString(TEXT(R"(#usda 1.0
(
    upAxis = "Y"
)

def Camera "View"
{
}
)"))));
        TEST_EXPECT(WriteText(Root + TEXT("/Lone/empty.usda"), FString(TEXT(R"(#usda 1.0
(
    upAxis = "Y"
)

def Xform "Nothing"
{
}
)"))));

        const FString Content = Root + TEXT("/LoneGame/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);

        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(ModelFactory);

        for (const CHAR_T* Mode : { TEXT("Separate"), TEXT("Combine") })
        {
            FAssetImportOptions Options;
            Options.Settings = FJsonValue::MakeObject();
            Options.Settings.AddMember(TEXT("Mode"), FJsonValue(Mode));
            const FString            Destination = FString(TEXT("/Project/Motion")) + Mode;
            const FAssetImportResult Motion      = AssetImporter.ImportFile(Root + TEXT("/Lone/motion.usda"), Destination, Options);
            TEST_EXPECT(Motion.Error == EAssetImportError::None && Motion.WrittenAssets.Size() == 1 && Motion.WrittenAssets.Contains(Destination + TEXT("/Animations/motion.dxrasset")));
        }

        const FAssetImportResult Camera = AssetImporter.ImportFile(Root + TEXT("/Lone/camera.usda"), TEXT("/Project/Camera"));
        TEST_EXPECT(Camera.Error == EAssetImportError::NothingToImport && Camera.WrittenAssets.IsEmpty());
        TEST_EXPECT(Camera.Warnings.Size() == 1 && Camera.Warnings[0].Contains(TEXT("cameras and lights alone")));

        const FAssetImportResult Empty = AssetImporter.ImportFile(Root + TEXT("/Lone/empty.usda"), TEXT("/Project/Empty"));
        TEST_EXPECT(Empty.Error == EAssetImportError::ImportFailed && Empty.Message.Contains(TEXT("place nothing")));
    }

    TEST_SECTION(TEXT("A cache keeps its faces only while nothing that shapes them changes: faces repeated at every sample keep them, faces rewired among as many points don't"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/Rewired/rewired.usda"), FString(TEXT(R"(#usda 1.0
(
    endTimeCode = 2
    metersPerUnit = 1
    startTimeCode = 1
    upAxis = "Y"
)

def Mesh "Repeated"
{
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices.timeSamples = {
        1: [0, 1, 2],
        2: [0, 1, 2],
    }
    point3f[] points.timeSamples = {
        1: [(0, 0, 0), (1, 0, 0), (0, 1, 0)],
        2: [(0, 0, 1), (1, 0, 1), (0, 1, 1)],
    }
    uniform token subdivisionScheme = "none"
}

def Mesh "Rewired"
{
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices.timeSamples = {
        1: [0, 1, 2],
        2: [0, 2, 3],
    }
    point3f[] points.timeSamples = {
        1: [(0, 0, 0), (1, 0, 0), (0, 1, 0), (-1, 0, 0)],
        2: [(0, 0, 1), (1, 0, 1), (0, 1, 1), (-1, 0, 1)],
    }
    uniform token subdivisionScheme = "none"
}
)"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Rewired/rewired.usda")), EMeshImportFlags::None, Scene, Error) && Scene.GeometryCaches.Size() == 2);
        for (const FImportGeometryCache& Cache : Scene.GeometryCaches)
        {
            const bool bRepeated = Cache.Name == TEXT("Repeated");
            TEST_EXPECT(Cache.Desc.NumFrames == 2 && Cache.Desc.bConstantTopology == bRepeated);

            FGeometryCacheSourceFrame Frame;
            TEST_EXPECT(Cache.Source->ReadFrame(1, Frame, FrameWarnings, Error) && Frame.FaceIndices.Size() == 3 && Frame.FaceIndices[1] == (bRepeated ? 1 : 2) && Frame.FaceIndices[2] == (bRepeated ? 2 : 3));
        }
    }

    TEST_SECTION(TEXT("A deforming subdivision surface's frames read in turn, its refiner and unchanged UVs kept between them, match each frame refined from scratch"));
    {
        // The UVs change at time 3 and the crease at time 4. A copy starting at each time reads that time's frame first, refined from scratch
        const FString Surface = TEXT(R"(
def Mesh "Surface"
{
    int[] faceVertexCounts = [4, 4]
    int[] faceVertexIndices = [0, 1, 4, 3, 1, 2, 5, 4]
    point3f[] points.timeSamples = {
        1: [(0, 0, 0), (1, 0, 0), (2, 0, 0), (0, 1, 0), (1, 1, 0), (2, 1, 0)],
        2: [(0, 0, 0.5), (1, 0, 0), (2, 0, 0.5), (0, 1, 0), (1, 1, 0.25), (2, 1, 0)],
        3: [(0, 0, 1), (1, 0, 0), (2, 0, 1), (0, 1, 0), (1, 1, 0.5), (2, 1, 0)],
        4: [(0, 0, 1.5), (1, 0, 0), (2, 0, 1.5), (0, 1, 0), (1, 1, 0.75), (2, 1, 0)],
    }
    int[] creaseIndices = [1, 4]
    int[] creaseLengths = [2]
    float[] creaseSharpnesses.timeSamples = {
        1: [0],
        3: [0],
        4: [3],
    }
    texCoord2f[] primvars:st (
        interpolation = "faceVarying"
    )
    texCoord2f[] primvars:st.timeSamples = {
        1: [(0, 0), (0.5, 0), (1, 0), (0, 1), (0.5, 1), (1, 1)],
        2: [(0, 0), (0.5, 0), (1, 0), (0, 1), (0.5, 1), (1, 1)],
        3: [(0, 0), (0.25, 0), (1, 0), (0, 0.5), (0.25, 0.5), (1, 0.5)],
        4: [(0, 0), (0.25, 0), (1, 0), (0, 0.5), (0.25, 0.5), (1, 0.5)],
    }
    int[] primvars:st:indices = [0, 1, 4, 3, 1, 2, 5, 4]
}
)");

        FModelImportOptions Options;
        Options.Flags            = EMeshImportFlags::None;
        Options.SubdivisionLevel = 2;
        for (int32 Start = 1; Start <= 4; ++Start)
        {
            const FString Header = FString::Printf(TEXT("#usda 1.0\n(\n    endTimeCode = 4\n    metersPerUnit = 1\n    startTimeCode = %d\n    upAxis = \"Y\"\n)\n"), Start);
            TEST_EXPECT(WriteText(Root + FString::Printf(TEXT("/Refined/refined_%d.usda"), Start), Header + Surface));
        }

        FImportScene InTurn;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Refined/refined_1.usda")), Options, InTurn, Error) && InTurn.GeometryCaches.Size() == 1);
        for (int32 Frame = 0; InTurn.GeometryCaches.Size() == 1 && Frame < 4; ++Frame)
        {
            FGeometryCacheSourceFrame Read;
            TEST_EXPECT(InTurn.GeometryCaches[0].Source->ReadFrame(Frame, Read, FrameWarnings, Error) && Read.Positions.Size() > 6 * 3 && Read.UVs.Size() > 6 * 2);

            FImportScene              Alone;
            FGeometryCacheSourceFrame Fresh;
            TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + FString::Printf(TEXT("/Refined/refined_%d.usda"), Frame + 1)), Options, Alone, Error) && Alone.GeometryCaches.Size() == 1);
            TEST_EXPECT(Alone.GeometryCaches.Size() == 1 && Alone.GeometryCaches[0].Source->ReadFrame(0, Fresh, FrameWarnings, Error));
            TEST_EXPECT(Read.Positions == Fresh.Positions && Read.Normals == Fresh.Normals && Read.UVs == Fresh.UVs && Read.FaceCounts == Fresh.FaceCounts && Read.FaceIndices == Fresh.FaceIndices);
            TEST_EXPECT(Read.FaceSlots == Fresh.FaceSlots && Read.NormalIndices == Fresh.NormalIndices && Read.UVIndices == Fresh.UVIndices);
        }
    }

    TEST_SECTION(TEXT("Blender's deforming meshes as geometry caches: a grid that keeps its faces and an Array cube whose faces change, every frame against Blender's own evaluation"));
    {
        const FString Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD");
        FJsonValue Expected;
        TEST_EXPECT(Json::LoadFromFile(Fixtures + TEXT("/blender_deforming.json"), Expected) && Expected.Find(TEXT("frames")));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixtures + TEXT("/blender_deforming.usda")), EMeshImportFlags::None, Scene, Error) && Scene.GeometryCaches.Size() == 2);
        TEST_EXPECT(HasWarning(Scene, TEXT("2 meshes whose points change over time, imported as geometry caches")));

        // The grid's mesh is named for its object; the cube's mesh keeps the cube's name under the Stack object
        const FJsonValue* Frames = Expected.Find(TEXT("frames"));
        for (int32 Index = 0; Frames && Index < Scene.GeometryCaches.Size(); ++Index)
        {
            const FImportGeometryCache& Cache  = Scene.GeometryCaches[Index];
            const bool                  bGrid  = Cache.Name == TEXT("Grid");
            const CHAR_T*               Object = bGrid ? TEXT("Grid") : TEXT("Stack");
            TEST_EXPECT((bGrid || Cache.Name == TEXT("Cube")) && Cache.Desc.NumFrames == 5 && Cache.Desc.bConstantTopology == bGrid && Cache.Desc.bNormals && Cache.Desc.bUVs);
            for (int32 FrameIndex = 0; FrameIndex < Frames->Num(); ++FrameIndex)
            {
                const FJsonValue*         Meshes    = (*Frames)[FrameIndex].Find(TEXT("meshes"));
                const FJsonValue*         Reference = Meshes ? Meshes->Find(Object) : nullptr;
                FGeometryCacheSourceFrame Frame;
                TEST_EXPECT(Reference && Cache.Source->ReadFrame(FrameIndex, Frame, FrameWarnings, Error) && IsNear(static_cast<float>(Frame.Time), static_cast<float>(FrameIndex + 1) / 24.0f));
                TEST_EXPECT(Reference && MatchesBlenderFrame(Frame, *Reference));
            }
        }

        // The placed grid, the mesh under the object of its name, is its cache's first frame: each of its vertices one of the frame's corners
        int32 Grid = -1;
        for (int32 Node = 0; Node < Scene.Nodes.Size(); ++Node)
        {
            Grid = Scene.Nodes[Node].Name == TEXT("Grid") && Scene.Nodes[Node].Mesh >= 0 ? Node : Grid;
        }

        FGeometryCacheSourceFrame First;
        TEST_EXPECT(Grid >= 0 && Scene.Nodes[Grid].Mesh >= 0 && Scene.Nodes[Grid].GeometryCache >= 0);
        if (Grid >= 0 && Scene.Nodes[Grid].Mesh >= 0 && Scene.Nodes[Grid].GeometryCache >= 0)
        {
            TEST_EXPECT(Scene.GeometryCaches[Scene.Nodes[Grid].GeometryCache].Source->ReadFrame(0, First, FrameWarnings, Error));
            int32 Unplaced = 0;
            for (const FSourceVertex& Vertex : Scene.Meshes[Scene.Nodes[Grid].Mesh].Vertices)
            {
                bool bFound = false;
                for (int32 Corner = 0; !bFound && Corner < First.FaceIndices.Size(); ++Corner)
                {
                    const float* Position = First.Positions.Data() + First.FaceIndices[Corner] * 3;
                    const float* Normal   = First.Normals.Data() + First.NormalIndices[Corner] * 3;
                    const float* TexCoord = First.UVs.Data() + First.UVIndices[Corner] * 2;
                    bFound = Vertex.Position == FVector3(Position[0], Position[1], Position[2]) && Vertex.Normal == FVector3(Normal[0], Normal[1], Normal[2]) &&
                             Vertex.TexCoord == FVector2(TexCoord[0], TexCoord[1]);
                }

                Unplaced += bFound ? 0 : 1;
            }

            TEST_EXPECT(Unplaced == 0 && !Scene.Meshes[Scene.Nodes[Grid].Mesh].Vertices.IsEmpty());
        }

        // Through the factory, both caches written as assets: the grid's with one topology, the cube's with its last frame's 48 triangles
        const FString Content = Root + TEXT("/DeformingGame/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(ModelFactory);
        const FAssetImportResult Result = AssetImporter.ImportFile(Fixtures + TEXT("/blender_deforming.usda"), TEXT("/Project/Deforming"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);

        FGeometryCacheReader Reader;
        FGeometryCacheFrame  Frame;
        TEST_EXPECT(Reader.OpenAsset(Content + TEXT("/Deforming/GeometryCaches/Grid.dxrasset"), Error) && Reader.GetNumFrames() == 5 && (Reader.GetFlags() & GeometryCacheAssets::ConstantTopologyFlag));
        TEST_EXPECT(Reader.OpenAsset(Content + TEXT("/Deforming/GeometryCaches/Cube.dxrasset"), Error) && Reader.GetNumFrames() == 5 && !(Reader.GetFlags() & GeometryCacheAssets::ConstantTopologyFlag));
        TEST_EXPECT(Reader.ReadFrame(4, Frame, Error) && Frame.Indices.Size() == 48 * 3);
    }

    TEST_SECTION(TEXT("Skinned prims in their bind pose as UsdSkel poses them, and each skeleton's animation a stub naming the skeleton and what it poses"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/Skinned/character.usda"), FString(TEXT(R"(#usda 1.0
(
    metersPerUnit = 1
    timeCodesPerSecond = 24
    upAxis = "Y"
)

def SkelRoot "Character"
{
    def Skeleton "Skel" (
        prepend apiSchemas = ["SkelBindingAPI"]
    )
    {
        uniform matrix4d[] bindTransforms = [( (1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 0, 1) ), ( (1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 1, 0, 1) )]
        uniform token[] joints = ["Hip", "Hip/Knee"]
        uniform matrix4d[] restTransforms = [( (1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 0, 1) ), ( (1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 1, 0, 1) )]
        rel skel:animationSource = </Character/Skel/Walk>
        double3 xformOp:translate = (0, 0, 2)
        uniform token[] xformOpOrder = ["xformOp:translate"]

        def SkelAnimation "Walk"
        {
            uniform token[] blendShapes = ["Flex"]
            float[] blendShapeWeights.timeSamples = {
                0: [0],
                24: [1],
            }
            uniform token[] joints = ["Hip/Knee"]
            quatf[] rotations.timeSamples = {
                0: [(1, 0, 0, 0)],
                24: [(0.70710677, 0, 0, 0.70710677)],
            }
            half3[] scales = [(1, 1, 1)]
            float3[] translations = [(0, 1, 0)]
        }
    }

    def Mesh "Leg" (
        prepend apiSchemas = ["SkelBindingAPI"]
    )
    {
        int[] faceVertexCounts = [3]
        int[] faceVertexIndices = [0, 1, 2]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1)] (
            interpolation = "vertex"
        )
        point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
        matrix4d primvars:skel:geomBindTransform = ( (0, 0, -1, 0), (0, 1, 0, 0), (1, 0, 0, 0), (0, 0, 3, 1) )
        int[] primvars:skel:jointIndices = [0, 0, 1] (
            elementSize = 1
            interpolation = "vertex"
        )
        float[] primvars:skel:jointWeights = [1, 0.5, 1] (
            elementSize = 1
            interpolation = "vertex"
        )
        uniform token[] skel:blendShapes = ["Flex"]
        rel skel:blendShapeTargets = </Character/Leg/Flex>
        rel skel:skeleton = </Character/Skel>
        uniform token subdivisionScheme = "none"
        double3 xformOp:translate = (0, 0, 1)
        uniform token[] xformOpOrder = ["xformOp:translate"]

        def BlendShape "Flex"
        {
            uniform vector3f[] offsets = [(0, 0, 0), (0, 5, 0), (0, 0, 0)]
        }
    }

    def Mesh "Unbound"
    {
        int[] faceVertexCounts = [3]
        int[] faceVertexIndices = [0, 1, 2]
        point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
        uniform token subdivisionScheme = "none"
    }
}
)"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Skinned/character.usda")), EMeshImportFlags::None, Scene, Error));

        // The bind pose: each point through the geometry bind transform into the skeleton's space, scaled by its weights as linear skinning
        // with every joint at its bind transform scales it, then from the skeleton's space into the mesh's; the blend shape stays unapplied
        const int32 Leg = FindNode(Scene, TEXT("Leg"));
        const FMeshData* LegMesh = Leg >= 0 && Scene.Nodes[Leg].Mesh >= 0 ? &Scene.Meshes[Scene.Nodes[Leg].Mesh] : nullptr;
        TEST_EXPECT(LegMesh && LegMesh->Vertices.Size() == 3);
        const FVector3 Posed[3] = { FVector3(0.0f, 0.0f, 4.0f), FVector3(0.0f, 0.0f, 2.0f), FVector3(0.0f, 1.0f, 4.0f) };
        for (int32 Index = 0; LegMesh && Index < 3; ++Index)
        {
            bool bFound = false;
            for (const FSourceVertex& Vertex : LegMesh->Vertices)
            {
                bFound = bFound || (IsNear(Vertex.Position.X, Posed[Index].X) && IsNear(Vertex.Position.Y, Posed[Index].Y) && IsNear(Vertex.Position.Z, Posed[Index].Z) &&
                                    IsNear(Vertex.Normal.X, 1.0f) && IsNear(Vertex.Normal.Y, 0.0f) && IsNear(Vertex.Normal.Z, 0.0f));
            }

            TEST_EXPECT(bFound);
        }

        const int32 Unbound = FindNode(Scene, TEXT("Unbound"));
        TEST_EXPECT(Unbound >= 0 && Scene.Nodes[Unbound].Mesh >= 0 && IsNear(Scene.Meshes[Scene.Nodes[Unbound].Mesh].Vertices[0].Position.Z, 0.0f));
        TEST_EXPECT(HasWarning(Scene, TEXT("1 prims skinned to skeletons")) && HasWarning(Scene, TEXT("poses the skeleton '/Character/Skel' of 2 joints")));

        TEST_EXPECT(Scene.Animations.Size() == 1);
        if (Scene.Animations.Size() == 1)
        {
            const FImportAnimation& Animation = Scene.Animations[0];
            TEST_EXPECT(Animation.Name == TEXT("Walk") && IsNear(static_cast<float>(Animation.StartTime), 0.0f) && IsNear(static_cast<float>(Animation.EndTime), 1.0f));
            TEST_EXPECT(Animation.Skeleton == TEXT("/Character/Skel") && Animation.SkeletonJoints.Size() == 2 && Animation.AnimatedJoints.Size() == 1 && Animation.AnimatedJoints[0] == TEXT("Hip/Knee"));
            TEST_EXPECT(Animation.BlendShapes.Size() == 1 && Animation.SkinnedNodes.Size() == 1 && Animation.SkinnedNodes[0] == TEXT("Character/Leg"));
        }

        // Blender's rig binds its cylinder where it already is, so the bind pose leaves it as authored: radius 0.3, 3 long, Z-up turned Y-up
        const FString Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD");
        FImportScene Blender;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixtures + TEXT("/skel_blender.usda")), EMeshImportFlags::None, Blender, Error) && Blender.Meshes.Size() == 1);
        float Longest = 0.0f;
        float Widest  = 0.0f;
        for (int32 Index = 0; Blender.Meshes.Size() == 1 && Index < Blender.Meshes[0].Vertices.Size(); ++Index)
        {
            const FVector3& Position = Blender.Meshes[0].Vertices[Index].Position;
            Longest = Math::Max(Longest, Math::Abs(Position.Y));
            Widest  = Math::Max(Widest, std::sqrt(Position.X * Position.X + Position.Z * Position.Z));
        }

        TEST_EXPECT(IsNear(Longest, 1.5f) && IsNear(Widest, 0.3f));
        TEST_EXPECT(Blender.Animations.Size() == 1 && Blender.Animations[0].Name == TEXT("RigAction") && Blender.Animations[0].SkeletonJoints.Size() == 3 &&
                    Blender.Animations[0].SkinnedNodes.Size() == 1 && Blender.Animations[0].BlendShapes.Size() == 1);

        // Imported as assets, the stub's metadata records the skeleton
        const FString Content = Root + TEXT("/SkinnedGame/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);

        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(ModelFactory);
        TEST_EXPECT(AssetImporter.ImportFile(Root + TEXT("/Skinned/character.usda"), TEXT("/Project/Skinned")).Error == EAssetImportError::None);

        FAssetMetadata Metadata;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Skinned/Animations/Walk.dxrasset"), Metadata, Error));
        const FJsonValue* Skeleton = Metadata.Details.IsObject() ? Metadata.Details.Find(TEXT("Skeleton")) : nullptr;
        const FJsonValue* Joints   = Skeleton ? Skeleton->Find(TEXT("Joints")) : nullptr;
        const FJsonValue* Skinned  = Metadata.Details.IsObject() ? Metadata.Details.Find(TEXT("SkinnedNodes")) : nullptr;
        TEST_EXPECT(Joints && Joints->Num() == 2 && Skinned && Skinned->Num() == 1 && Skeleton->Find(TEXT("Path"))->GetStringOr(TEXT("")) == TEXT("/Character/Skel"));
    }

    TEST_SECTION(TEXT("What a USD import leaves out is said: textures on other coordinates, a clearcoat, presence, a scaled displacement, short faces, too few orientations, a patch's moving points, a cache's colours"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/Said/said.usda"), FString(TEXT(R"(#usda 1.0
(
    metersPerUnit = 1
    upAxis = "Y"
)

def Mesh "Short" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    int[] faceVertexCounts = [3, 2]
    int[] faceVertexIndices = [0, 1, 2, 0, 1]
    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
    rel material:binding = </Looks/Coated>
    uniform token subdivisionScheme = "none"
}

def Mesh "Painted" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    int[] faceVertexCounts = [3, 2]
    int[] faceVertexIndices = [0, 1, 2, 0, 1]
    rel material:binding = </Looks/Placed>
    point3f[] points.timeSamples = {
        1: [(0, 0, 0), (1, 0, 0), (0, 1, 0)],
        2: [(0, 0, 0), (2, 0, 0), (0, 2, 0)],
    }
    color3f[] primvars:displayColor = [(1, 0, 0), (0, 1, 0), (0, 0, 1)] (
        interpolation = "vertex"
    )
    uniform token subdivisionScheme = "none"
}

def NurbsPatch "Patch"
{
    int uVertexCount = 2
    int vVertexCount = 2
    int uOrder = 2
    int vOrder = 2
    double[] uKnots = [0, 0, 1, 1]
    double[] vKnots = [0, 0, 1, 1]
    point3f[] points.timeSamples = {
        1: [(0, 0, 0), (1, 0, 0), (0, 1, 0), (1, 1, 0)],
        2: [(0, 0, 0), (1, 0, 1), (0, 1, 0), (1, 1, 1)],
    }
}

def PointInstancer "Scatter"
{
    rel prototypes = [</Scatter/Prototypes/Blade>]
    int[] protoIndices = [0, 0]
    point3f[] positions = [(0, 0, 0), (1, 0, 0)]
    quath[] orientations = [(1, 0, 0, 0)]

    def Scope "Prototypes"
    {
        def Mesh "Blade"
        {
            int[] faceVertexCounts = [3]
            int[] faceVertexIndices = [0, 1, 2]
            point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
            uniform token subdivisionScheme = "none"
        }
    }
}

def Scope "Looks"
{
    def Material "Placed"
    {
        token outputs:surface.connect = </Looks/Placed/Surface.outputs:surface>

        def Shader "Surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor.connect = </Looks/Placed/Color.outputs:rgb>
            color3f inputs:emissiveColor.connect = </Looks/Placed/Glow.outputs:rgb>
            token outputs:surface
        }

        def Shader "Reader"
        {
            uniform token info:id = "UsdPrimvarReader_float2"
            string inputs:varname = "st"
            float2 outputs:result
        }

        def Shader "Placement"
        {
            uniform token info:id = "UsdTransform2d"
            float2 inputs:in.connect = </Looks/Placed/Reader.outputs:result>
            float2 inputs:scale = (2, 2)
            float2 outputs:result
        }

        def Shader "Larger"
        {
            uniform token info:id = "UsdTransform2d"
            float2 inputs:in.connect = </Looks/Placed/Reader.outputs:result>
            float2 inputs:scale = (3, 3)
            float2 outputs:result
        }

        def Shader "Color"
        {
            uniform token info:id = "UsdUVTexture"
            asset inputs:file = @./color.png@
            float2 inputs:st.connect = </Looks/Placed/Larger.outputs:result>
            float3 outputs:rgb
        }

        def Shader "Glow"
        {
            uniform token info:id = "UsdUVTexture"
            asset inputs:file = @./glow.png@
            float2 inputs:st.connect = </Looks/Placed/Placement.outputs:result>
            float3 outputs:rgb
        }
    }

    def Material "Coated"
    {
        token outputs:surface.connect = </Looks/Coated/Surface.outputs:surface>

        def Shader "Surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor.connect = </Looks/Coated/Color.outputs:rgb>
            float inputs:roughness.connect = </Looks/Coated/Rough.outputs:r>
            float inputs:clearcoat = 1
            uniform token inputs:opacityMode = "presence"
            float inputs:displacement.connect = </Looks/Coated/Height.outputs:r>
            token outputs:surface
        }

        def Shader "First"
        {
            uniform token info:id = "UsdPrimvarReader_float2"
            string inputs:varname = "st"
            float2 outputs:result
        }

        def Shader "Second"
        {
            uniform token info:id = "UsdPrimvarReader_float2"
            string inputs:varname = "st1"
            float2 outputs:result
        }

        def Shader "Color"
        {
            uniform token info:id = "UsdUVTexture"
            asset inputs:file = @./color.png@
            float2 inputs:st.connect = </Looks/Coated/First.outputs:result>
            float3 outputs:rgb
        }

        def Shader "Rough"
        {
            uniform token info:id = "UsdUVTexture"
            asset inputs:file = @./color.png@
            float2 inputs:st.connect = </Looks/Coated/Second.outputs:result>
            float outputs:r
        }

        def Shader "Height"
        {
            uniform token info:id = "UsdUVTexture"
            asset inputs:file = @./height.png@
            float4 inputs:scale = (2, 2, 2, 2)
            float2 inputs:st.connect = </Looks/Coated/First.outputs:result>
            float outputs:r
        }
    }
}
)"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Said/said.usda")), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(HasWarning(Scene, TEXT("'Coated' reads its textures through different coordinates or transforms, so all of them take its first's")));
        TEST_EXPECT(HasWarning(Scene, TEXT("'Coated' has a clearcoat, which the import leaves out")));
        TEST_EXPECT(HasWarning(Scene, TEXT("'Coated' gives its opacity as presence, which the import reads as transparency")));
        TEST_EXPECT(HasWarning(Scene, TEXT("'Coated' scales or biases its displacement texture, which the import leaves out")));
        TEST_EXPECT(HasWarning(Scene, TEXT("'/Short' has 1 faces of fewer than three corners, which are left out")));
        TEST_EXPECT(HasWarning(Scene, TEXT("'/Scatter' has 2 instances but not as many orientations, so they're left unturned")));
        TEST_EXPECT(HasWarning(Scene, TEXT("'/Patch''s points change over time, which only a mesh's play, so it's imported at the first frame")));
        TEST_EXPECT(HasWarning(Scene, TEXT("'/Painted''s vertex colours aren't in its geometry cache, which plays without them")));
        TEST_EXPECT(HasWarning(Scene, TEXT("color.png' is read both as data and as colour, so it's read as colour")));

        // The same coordinates through another transform, both scaled but not alike, are other coordinates too
        TEST_EXPECT(HasWarning(Scene, TEXT("'Placed' reads its textures through different coordinates or transforms, so all of them take its first's")));

        // A cache's frames hand back what reading them warns of
        const int32 PaintedNode = FindNode(Scene, TEXT("Painted"));
        TEST_EXPECT(PaintedNode >= 0 && Scene.Nodes[PaintedNode].GeometryCache >= 0);
        if (PaintedNode >= 0 && Scene.Nodes[PaintedNode].GeometryCache >= 0)
        {
            FGeometryCacheSourceFrame Frame;
            FrameWarnings.Clear();
            TEST_EXPECT(Scene.GeometryCaches[Scene.Nodes[PaintedNode].GeometryCache].Source->ReadFrame(1, Frame, FrameWarnings, Error));
            TEST_EXPECT(FrameWarnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("'/Painted' has 1 faces of fewer than three corners")); }));
        }
    }

    TEST_SECTION(TEXT("The layers composition read besides the root, a sublayer's, a reference's and a MaterialX layer's with what it includes, once each, are the scene's companion files"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/Layered/root.usda"), TEXT("#usda 1.0\n(\n    subLayers = [@./layer.usda@, @./looks.mtlx@]\n)\n\ndef Xform \"A\" (\n    references = @parts/part.usda@\n)\n{\n}\n\ndef Xform \"B\" (\n    references = @parts/part.usda@\n)\n{\n}\n")));
        TEST_EXPECT(WriteText(Root + TEXT("/Layered/layer.usda"), TEXT("#usda 1.0\n\nover \"A\"\n{\n}\n")));
        TEST_EXPECT(WriteText(Root + TEXT("/Layered/looks.mtlx"), TEXT("<?xml version=\"1.0\"?>\n<materialx version=\"1.38\" xmlns:xi=\"http://www.w3.org/2001/XInclude\">\n  <xi:include href=\"shared/common.mtlx\" />\n</materialx>\n")));
        TEST_EXPECT(WriteText(Root + TEXT("/Layered/shared/common.mtlx"), TEXT("<?xml version=\"1.0\"?>\n<materialx version=\"1.38\">\n</materialx>\n")));
        TEST_EXPECT(WriteText(Root + TEXT("/Layered/parts/part.usda"), TEXT("#usda 1.0\n(\n    defaultPrim = \"Part\"\n)\n\ndef Mesh \"Part\"\n{\n    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]\n    int[] faceVertexCounts = [3]\n    int[] faceVertexIndices = [0, 1, 2]\n}\n")));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Layered/root.usda")), EMeshImportFlags::None, Scene, Error) && Scene.CompanionFiles.Size() == 4);
        TEST_EXPECT(Scene.CompanionFiles.Contains(File::NormalizePath(Root + TEXT("/Layered/layer.usda"))) && Scene.CompanionFiles.Contains(File::NormalizePath(Root + TEXT("/Layered/parts/part.usda"))));
        TEST_EXPECT(Scene.CompanionFiles.Contains(File::NormalizePath(Root + TEXT("/Layered/looks.mtlx"))) && Scene.CompanionFiles.Contains(File::NormalizePath(Root + TEXT("/Layered/shared/common.mtlx"))));
    }


    TEST_SECTION(TEXT("A USD's geometry caches read on their own, so several are read at once: each cache's asset holds its own mesh's frames, four of them of three to six corners (3.27b)"));
    {
        // Four polygons of 3 to 6 corners, each rising a tenth a frame over three
        FString Text = TEXT("#usda 1.0\n(\n    startTimeCode = 1\n    endTimeCode = 3\n    timeCodesPerSecond = 24\n    upAxis = \"Y\"\n)\n\ndef Xform \"Root\"\n{\n");
        for (int32 Corners = 3; Corners <= 6; ++Corners)
        {
            FString Indices;
            for (int32 Corner = 0; Corner < Corners; ++Corner)
            {
                Indices += FString::Printf(TEXT("%s%d"), Corner ? TEXT(", ") : TEXT(""), Corner);
            }

            Text += FString::Printf(TEXT("    def Mesh \"Poly%d\"\n    {\n        int[] faceVertexCounts = [%d]\n        int[] faceVertexIndices = [%s]\n        uniform token subdivisionScheme = \"none\"\n        point3f[] points.timeSamples = {\n"), Corners, Corners, *Indices);
            for (int32 Frame = 1; Frame <= 3; ++Frame)
            {
                Text += FString::Printf(TEXT("            %d: ["), Frame);
                for (int32 Corner = 0; Corner < Corners; ++Corner)
                {
                    const double Angle = 6.283185307179586 * Corner / Corners;
                    Text += FString::Printf(TEXT("%s(%.6f, %.6f, %.6f)"), Corner ? TEXT(", ") : TEXT(""), std::cos(Angle) * Corners, std::sin(Angle) * Corners, 0.1 * Frame);
                }

                Text += TEXT("],\n");
            }

            Text += TEXT("        }\n    }\n");
        }

        Text += TEXT("}\n");
        TEST_EXPECT(WriteText(Root + TEXT("/Polygons/polygons.usda"), Text));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Polygons/polygons.usda")), EMeshImportFlags::None, Scene, Error) && Scene.GeometryCaches.Size() == 4);
        TEST_EXPECT(!Scene.GeometryCaches.IsEmpty() && Scene.GeometryCaches[0].Source->IsIndependent());
        FImportScene Turned = Scene;
        ImportScenes::ChangeBasis(Turned, FMatrix4::Scale(2.0f));
        TEST_EXPECT(!Turned.GeometryCaches.IsEmpty() && Turned.GeometryCaches[0].Source->IsIndependent());

        const FString Content = Root + TEXT("/Polygons/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);
        FAssetImporter                   AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(ModelFactory);
        TEST_EXPECT(AssetImporter.ImportFile(Root + TEXT("/Polygons/polygons.usda"), TEXT("/Project/Polygons")).Error == EAssetImportError::None);

        // Each cache's corners as its polygon has them: its widest extent the polygon's, at the one scale the stage's units give every cache
        float Scale = 0.0f;
        for (int32 Corners = 3; Corners <= 6; ++Corners)
        {
            float Low[2]  = { 1.0e9f, 1.0e9f };
            float High[2] = { -1.0e9f, -1.0e9f };
            for (int32 Corner = 0; Corner < Corners; ++Corner)
            {
                const double Angle    = 6.283185307179586 * Corner / Corners;
                const float  Point[2] = { static_cast<float>(std::cos(Angle) * Corners), static_cast<float>(std::sin(Angle) * Corners) };
                for (int32 Axis = 0; Axis < 2; ++Axis)
                {
                    Low[Axis]  = Math::Min(Low[Axis], Point[Axis]);
                    High[Axis] = Math::Max(High[Axis], Point[Axis]);
                }
            }

            const float Expected = Math::Max(High[0] - Low[0], High[1] - Low[1]);

            FGeometryCacheReader Reader;
            FGeometryCacheFrame  Frame;
            const bool bOpened = Reader.OpenAsset(Content + FString::Printf(TEXT("/Polygons/GeometryCaches/Poly%d.dxrasset"), Corners), Error) && Reader.GetNumFrames() == 3;
            TEST_EXPECT(bOpened && Reader.GetNumVertices(0) == static_cast<uint32>(Corners) && Reader.ReadFrame(2, Frame, Error));
            float Widest = 0.0f;
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                Widest = Math::Max(Widest, Frame.BoundsMax[Axis] - Frame.BoundsMin[Axis]);
            }

            Scale = Scale > 0.0f ? Scale : Widest / Expected;
            TEST_EXPECT(bOpened && Scale > 0.0f && Math::Abs(Widest / Expected - Scale) < 1.0e-3f * Scale);
        }
    }


    TEST_SECTION(TEXT("A subdivision surface refining texture coordinates and colours together hands each out as its own: its colours as a twin refining colours alone has them (3.27b)"));
    {
        // Two copies of one cage with a colour per point, the first with texture coordinates per corner too
        FString Text = TEXT("#usda 1.0\n\n");
        for (int32 Twin = 0; Twin < 2; ++Twin)
        {
            Text += FString::Printf(TEXT("def Mesh \"Cage%d\"\n{\n    int[] faceVertexCounts = [4, 4]\n    int[] faceVertexIndices = [0, 1, 4, 3, 1, 2, 5, 4]\n"), Twin);
            Text += TEXT("    point3f[] points = [(0, 0, 0), (1, 0, 0), (2, 0, 0), (0, 1, 0), (1, 1, 0.5), (2, 1, 0)]\n");
            Text += TEXT("    color3f[] primvars:displayColor = [(1, 0, 0), (0, 1, 0), (0, 0, 1), (1, 1, 0), (0, 1, 1), (1, 0, 1)] (\n        interpolation = \"vertex\"\n    )\n");
            if (Twin == 0)
            {
                Text += TEXT("    texCoord2f[] primvars:st = [(0, 0), (0.5, 0), (0.5, 1), (0, 1), (0.5, 0), (1, 0), (1, 1), (0.5, 1)] (\n        interpolation = \"faceVarying\"\n    )\n");
            }

            Text += TEXT("}\n\n");
        }

        TEST_EXPECT(WriteText(Root + TEXT("/Twins/twins.usda"), Text));
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Twins/twins.usda")), EMeshImportFlags::None, Scene, Error) && Scene.Meshes.Size() == 2);

        // Every vertex of the first has a vertex of the second at its position, of its colour
        const int32 First  = Scene.Nodes.FindWithPredicate([](const FImportNode& Node) { return Node.Name == TEXT("Cage0"); });
        const int32 Second = Scene.Nodes.FindWithPredicate([](const FImportNode& Node) { return Node.Name == TEXT("Cage1"); });
        bool bSame = First >= 0 && Second >= 0 && Scene.Nodes[First].Mesh >= 0 && Scene.Nodes[Second].Mesh >= 0;
        if (bSame)
        {
            const FMeshData& WithTexCoords = Scene.Meshes[Scene.Nodes[First].Mesh];
            const FMeshData& ColoursAlone  = Scene.Meshes[Scene.Nodes[Second].Mesh];
            bSame = !WithTexCoords.Vertices.IsEmpty() && WithTexCoords.Vertices.Size() >= ColoursAlone.Vertices.Size();
            for (const FSourceVertex& Vertex : WithTexCoords.Vertices)
            {
                bSame = bSame && ColoursAlone.Vertices.ContainsWithPredicate([&Vertex](const FSourceVertex& Other) { return Other.Position == Vertex.Position && Other.Color == Vertex.Color; });
            }
        }

        TEST_EXPECT(bSame);
    }


    TEST_SECTION(TEXT("Instancers' prototypes that are copies of one another share a mesh, those differing in a point, a face subset or white colours and the placed meshes keeping their own (3.27c)"));
    {
        const auto MakeMeshText = [](const CHAR_T* Name, int32 NumFaces, float FirstX, const FString& Extra)
        {
            FString Text = FString::Printf(TEXT("    def Mesh \"%s\"\n    {\n        uniform token subdivisionScheme = \"none\"\n"), Name);
            FString Counts;
            FString Indices;
            FString Points;
            for (int32 Face = 0; Face < NumFaces; ++Face)
            {
                Counts  += Face ? TEXT(", 3") : TEXT("3");
                Indices += FString::Printf(TEXT("%s%d, %d, %d"), Face ? TEXT(", ") : TEXT(""), Face * 3, Face * 3 + 1, Face * 3 + 2);
                Points  += FString::Printf(TEXT("%s(%g, 0, %d), (1, 0, %d), (0, 1, %d)"), Face ? TEXT(", ") : TEXT(""), Face ? 0.0 : static_cast<double>(FirstX), Face, Face, Face);
            }

            Text += FString::Printf(TEXT("        int[] faceVertexCounts = [%s]\n        int[] faceVertexIndices = [%s]\n        point3f[] points = [%s]\n"), *Counts, *Indices, *Points);
            return Text + Extra + TEXT("    }\n\n");
        };

        const auto MakeSubsetText = [](const CHAR_T* Faces)
        {
            return FString::Printf(TEXT("        def GeomSubset \"Second\" (\n            prepend apiSchemas = [\"MaterialBindingAPI\"]\n        )\n        {\n            uniform token elementType = \"face\"\n            uniform token familyName = \"materialBind\"\n            int[] indices = [%s]\n            rel material:binding = </Paint>\n        }\n"), Faces);
        };

        const auto MakeInstancerText = [](const CHAR_T* Name, const CHAR_T* Prototypes, const FString& Meshes)
        {
            return FString::Printf(TEXT("def PointInstancer \"%s\"\n{\n    rel prototypes = [%s]\n    int[] protoIndices = [0]\n    point3f[] positions = [(0, 0, 0)]\n\n"), Name, Prototypes) + Meshes + TEXT("}\n\n");
        };

        // The second instancer's triangle is a copy of the first's; its faces split between two slots otherwise and its white triangle differ
        // from the first's in what no vertex or index shows, and its moved one in a point
        FString Text = TEXT("#usda 1.0\n(\n    metersPerUnit = 1\n    upAxis = \"Y\"\n)\n\ndef Material \"Paint\"\n{\n}\n\ndef Xform \"Placed\"\n{\n");
        Text += MakeMeshText(TEXT("PlacedA"), 1, 0.0f, TEXT("")) + MakeMeshText(TEXT("PlacedB"), 1, 0.0f, TEXT("")) + TEXT("}\n\n");
        Text += MakeInstancerText(TEXT("One"), TEXT("</One/TriOne>, </One/TwoOne>, </One/ThreeOne>"),
                                  MakeMeshText(TEXT("TriOne"), 1, 0.0f, TEXT("")) + MakeMeshText(TEXT("TwoOne"), 2, 0.0f, TEXT("")) + MakeMeshText(TEXT("ThreeOne"), 3, 0.0f, MakeSubsetText(TEXT("2"))));
        Text += MakeInstancerText(TEXT("Two"), TEXT("</Two/TriTwo>, </Two/SplitTwo>, </Two/WhiteTwo>, </Two/MovedTwo>, </Two/ThreeTwo>"),
                                  MakeMeshText(TEXT("TriTwo"), 1, 0.0f, TEXT("")) +
                                  MakeMeshText(TEXT("SplitTwo"), 2, 0.0f, MakeSubsetText(TEXT("1"))) +
                                  MakeMeshText(TEXT("WhiteTwo"), 1, 0.0f, TEXT("        color3f[] primvars:displayColor = [(1, 1, 1), (1, 1, 1), (1, 1, 1)] (\n            interpolation = \"vertex\"\n        )\n")) +
                                  MakeMeshText(TEXT("MovedTwo"), 1, 0.25f, TEXT("")) + MakeMeshText(TEXT("ThreeTwo"), 3, 0.0f, MakeSubsetText(TEXT("1, 2"))));
        TEST_EXPECT(WriteText(Root + TEXT("/Copies/copies.usda"), Text));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Copies/copies.usda")), EMeshImportFlags::Default, Scene, Error) && Scene.Instancers.Size() == 2);

        // Ten meshes converted, nine held: every node's its own but the two copies'
        const CHAR_T* const Names[] = { TEXT("PlacedA"), TEXT("PlacedB"), TEXT("TriOne"), TEXT("TwoOne"), TEXT("TriTwo"), TEXT("SplitTwo"), TEXT("WhiteTwo"), TEXT("MovedTwo"), TEXT("ThreeOne"), TEXT("ThreeTwo") };
        TArray<int32> Held;
        for (const CHAR_T* Name : Names)
        {
            const int32 Node = FindNode(Scene, Name);
            Held.Add(Node >= 0 ? Scene.Nodes[Node].Mesh : -1);
        }

        TEST_EXPECT(Scene.Meshes.Size() == 9 && Held[2] == Held[4] && Held[2] >= 0);
        for (int32 First = 0; First < Held.Size(); ++First)
        {
            for (int32 Second = First + 1; Second < Held.Size(); ++Second)
            {
                TEST_EXPECT(Held[First] >= 0 && Held[First] < Scene.Meshes.Size() && ((First == 2 && Second == 4) || Held[First] != Held[Second]));
            }
        }

        // Those after the copy moved up a place, their nodes with them
        if (Scene.Meshes.Size() == 9 && !Held.Contains(-1))
        {
            const FMeshData& Moved = Scene.Meshes[Held[7]];
            TEST_EXPECT(Scene.Meshes[Held[3]].Indices.Size() == 6 && Scene.Meshes[Held[3]].SubMeshes.Size() == 1 && Scene.Meshes[Held[5]].Indices.Size() == 6 && Scene.Meshes[Held[5]].SubMeshes.Size() == 2);
            TEST_EXPECT(Scene.Meshes[Held[6]].HasVertexColors() && !Scene.Meshes[Held[2]].HasVertexColors() && Scene.Meshes[Held[2]].Vertices.Size() == 3);
            TEST_EXPECT(Moved.Vertices.ContainsWithPredicate([](const FSourceVertex& Vertex) { return IsNear(Vertex.Position.X, 0.25f); }));
            TEST_EXPECT(Moved.Vertices.Capacity() == Moved.Vertices.Size());
        }
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
