#include "USDImporterTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/InstanceListAsset.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/ModelImporters/USDImporter.h>
#include <Core/Filesystem/File.h>
#include <Core/Image/PngWriter.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/TestMacros.h"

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

    FPngWriter Writer;
    return Writer.WriteToFile(Filename, FImageView(Pixels.Data(), 4, 4));
}

static bool IsNear(float Value, float Expected)
{
    return Math::Abs(Value - Expected) < 1.0e-4f;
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

bool USDImporter_Test()
{
    TEST_BEGIN();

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
            float2 inputs:st.connect = </Looks/Bark/Placement.outputs:result>
            float3 outputs:rgb
            float outputs:a
        }

        def Shader "ORM"
        {
            uniform token info:id = "UsdUVTexture"
            asset inputs:file = @./Textures/Bark_ORM.png@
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
            TEST_EXPECT(Material.Textures[EMaterialTexture::Normal] >= 0 && IsEnumFlagSet(Material.MaterialFlags, EMaterialFlags::NormalMapPositiveY));

            // Opacity from the base colour's alpha, alpha-tested at 0.25, so its factor is 0.5 / 0.25
            TEST_EXPECT(Material.Routes[EMaterialScalar::Opacity].Texture == EMaterialTexture::Diffuse && Material.Routes[EMaterialScalar::Opacity].Channel == ETextureChannel::A);
            TEST_EXPECT(IsEnumFlagSet(Material.MaterialFlags, EMaterialFlags::EnableAlpha) && IsNear(Material.Opacity, 2.0f) && !Material.bAlphaBlend);

            // The translucency map beside the base colour, its name in another case, found by its stem
            const int32 Translucency = Material.Textures[EMaterialTexture::Translucency];
            TEST_EXPECT(Translucency >= 0 && Scene.Textures[Translucency].SourcePath.EndsWith(TEXT("bark_translucency.png"), EStringCaseType::NoCase));
            TEST_EXPECT(HasWarning(Scene, TEXT("translucency")));

            const FImportMaterial& PlainMaterial = Scene.Materials[Plain];
            TEST_EXPECT(IsNear(PlainMaterial.Diffuse.X, 0.5f) && IsNear(PlainMaterial.Roughness, 0.75f) && PlainMaterial.bAlphaBlend && IsNear(PlainMaterial.Opacity, 0.5f));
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

    TEST_SECTION(TEXT("PointInstancers: prototypes under the instancer with their roots' transforms, and instances with invisible and inactive ids left out"));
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
    float3[] scales = [(1, 1, 1), (2, 2, 2), (1, 2, 3), (1, 1, 1)]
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
            TEST_EXPECT(IsNear(Instancer.Scales[1].X, 2.0f) && IsNear(Instancer.Scales[1].Z, 2.0f));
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
        TArray<uint8>          Payload;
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

    TEST_SECTION(TEXT("Blender's default scene imports its cube with its material, the camera and light left out with a warning"));
    {
        FImportScene Scene;
        FString      Error;
        const FString Blender = Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/USD/blender_scene.usda");
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Blender), EMeshImportFlags::Default, Scene, Error));

        TEST_EXPECT(Scene.Meshes.Size() == 1 && Scene.Meshes[0].Indices.Size() == 36 && Scene.Meshes[0].Vertices.Size() == 24);
        TEST_EXPECT(Scene.Materials.Size() == 1 && HasWarning(Scene, TEXT("lights and cameras")));
    }

    TEST_SECTION(TEXT("A USDZ package is refused by name until its step"));
    {
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(!Importer.ImportFromFile(FStringView(Root + TEXT("/package.usdz")), EMeshImportFlags::Default, Scene, Error) && Error.Contains(TEXT("USDZ")));
        TEST_EXPECT(Importer.MatchExtenstion(FStringView(FString(TEXT("a.usdc")))) && Importer.MatchExtenstion(FStringView(FString(TEXT("b.USD")))) && !Importer.MatchExtenstion(FStringView(FString(TEXT("c.fbx")))));
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
