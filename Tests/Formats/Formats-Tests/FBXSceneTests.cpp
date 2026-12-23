#include "FormatsTests.h"

#include <Core/Math/Math.h>
#include <FormatFBX/FBX.h>
#include <FormatFBX/FBXScene.h>

#include "TestCommon/TestMacros.h"

#include <cmath>

// What FBX scenes of the older versions keep in other places than version 7.4 does, and scenes that are damaged, as inline ASCII files. The
// layouts are those of files that Maya, MotionBuilder and Blender have written

static constexpr int64 SECONDS_IN_TIME = 46186158000;

static bool ReadScene(const FString& Text, FFBXDocument& OutDocument, FFBXScene& OutScene, FString& OutError)
{
    TArray64<uint8> Bytes;
    Bytes.Reserve(Text.Length());
    for (int32 Index = 0; Index < Text.Length(); ++Index)
    {
        Bytes.Add(static_cast<uint8>(Text[Index]));
    }

    OutError = FString();
    return OutDocument.Read(::Move(Bytes), OutError) && OutScene.Read(OutDocument, OutError);
}

// The object of a class and name, or -1
static int32 FindNamed(const FFBXScene& Scene, const CHAR_T* Class, const CHAR_T* Name)
{
    for (int32 Index = 1; Index < Scene.GetNumObjects(); ++Index)
    {
        if (Scene.GetObjectAt(Index).Class == Class && Scene.GetObjectAt(Index).Name == Name)
        {
            return Index;
        }
    }

    return -1;
}

static bool HasWarning(const FFBXScene& Scene, const CHAR_T* Text)
{
    for (const FString& Warning : Scene.GetWarnings())
    {
        if (Warning.Contains(Text))
        {
            return true;
        }
    }

    return false;
}

static bool IsNear(double Value, double Expected)
{
    return std::fabs(Value - Expected) < 1.0e-9;
}

// A version 6 scene whose one curve has the keys given, times in seconds written as @
static bool ReadKeys(const CHAR_T* Keys, FFBXCurve& OutCurve, FString& OutError)
{
    FString Text(TEXT("; FBX 6.1.0 project file\nObjects:  {\n\tModel: \"Model::Box\", \"Null\" {\n\t}\n}\nTakes:  {\n\tTake: \"Move\" {\n\t\tModel: \"Model::Box\" {\n\t\t\tChannel: \"Visibility\" {\n\t\t\t\tKey: "));
    for (const CHAR_T* Char = Keys; *Char; ++Char)
    {
        if (*Char == '@')
        {
            Text.Append(TEXT("46186158000"));
        }
        else
        {
            Text.Append(*Char);
        }
    }

    Text.Append(TEXT("\n\t\t\t}\n\t\t}\n\t}\n}\n"));
    FFBXDocument Document;
    FFBXScene    Scene;
    if (!ReadScene(Text, Document, Scene, OutError))
    {
        return false;
    }

    const int32 Node = FindNamed(Scene, TEXT("AnimationCurveNode"), TEXT("Visibility"));
    const FFBXCurveNode CurveNode = Node >= 0 ? Scene.ReadCurveNode(Node) : FFBXCurveNode();
    return CurveNode.Channels.Size() == 1 && CurveNode.Channels[0].Curve >= 0 && Scene.ReadCurve(CurveNode.Channels[0].Curve, OutCurve, OutError);
}

static double EvaluateSeconds(const FFBXCurve& Curve, double Seconds)
{
    return FFBXScene::EvaluateCurve(Curve, static_cast<int64>(Seconds * static_cast<double>(SECONDS_IN_TIME)), SECONDS_IN_TIME);
}

bool FBXScene_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Versions before 6000 are refused by name, and the root is reached by the identifier the document gives it"));
    {
        FFBXDocument Old;
        FFBXScene    OldScene;
        FString      Error;
        TEST_EXPECT(!ReadScene(FString(TEXT("; FBX 5.8.0 project file\nFBXHeaderExtension:  {\n\tFBXVersion: 5800\n}\n")), Old, OldScene, Error) && Error.Contains(TEXT("FBX version 5800")));

        FFBXDocument Document;
        FFBXScene    Scene;
        TEST_EXPECT(ReadScene(FString(TEXT("; FBX 7.4.0 project file\nDocuments:  {\n\tCount: 1\n\tDocument: 5, \"\", \"Scene\" {\n\t\tRootNode: 77\n\t}\n}\nObjects:  {\n\tModel: 1, \"Model::Box\", \"Null\" {\n\t}\n}\n"
                                           "Connections:  {\n\tC: \"OO\",1,77\n}\n")), Document, Scene, Error));
        TEST_EXPECT(Scene.GetConnections().Size() == 1 && Scene.GetConnections()[0].Parent == 0 && Scene.GetWarnings().IsEmpty());
    }

    TEST_SECTION(TEXT("Connections that make models their own ancestors are left out with a warning, and a long chain of models is placed without recursion"));
    {
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(ReadScene(FString(TEXT("; FBX 7.4.0 project file\nObjects:  {\n\tModel: 1, \"Model::A\", \"Null\" {\n\t}\n\tModel: 2, \"Model::B\", \"Null\" {\n\t}\n\tModel: 3, \"Model::C\", \"Null\" {\n\t}\n"
                                           "\tModel: 4, \"Model::Self\", \"Null\" {\n\t}\n\tModel: 5, \"Model::Twice\", \"Null\" {\n\t}\n}\n"
                                           "Connections:  {\n\tC: \"OO\",1,2\n\tC: \"OO\",2,3\n\tC: \"OO\",3,1\n\tC: \"OO\",4,4\n\tC: \"OO\",4,1\n\tC: \"OO\",5,5\n}\n")), Document, Scene, Error));
        TEST_EXPECT(HasWarning(Scene, TEXT("3 connections make models their own ancestors")));

        // A hangs from B, which hangs from C, whose connection to A is the one left out; Self's second connection counts in place of its first
        const bool bAll = Scene.GetNumObjects() == 6;
        TEST_EXPECT(bAll && Scene.GetParentModel(1) == 2 && Scene.GetParentModel(2) == 3 && Scene.GetParentModel(3) <= 0 && Scene.GetParentModel(4) == 1 && Scene.GetParentModel(5) <= 0);
        TArray<int32> Children;
        if (bAll)
        {
            Scene.GetChildren(1, TEXT("Model"), nullptr, Children);
        }

        TEST_EXPECT(Children.Size() == 1 && Children[0] == 4);

        // Each model of the chain is 1 further along X
        static constexpr int32 NumModels = 20000;
        FString Text(TEXT("; FBX 7.4.0 project file\nObjects:  {\n"));
        for (int32 Index = 1; Index <= NumModels; ++Index)
        {
            Text.Append(FString::Printf(TEXT("\tModel: %d, \"Model::M\", \"Null\" {\n\t\tProperties70:  {\n\t\t\tP: \"Lcl Translation\", \"Lcl Translation\", \"\", \"A\",1,0,0\n\t\t}\n\t}\n"), Index));
        }

        Text.Append(TEXT("}\nConnections:  {\n"));
        for (int32 Index = 1; Index <= NumModels; ++Index)
        {
            Text.Append(FString::Printf(TEXT("\tC: \"OO\",%d,%d\n"), Index, Index - 1));
        }

        Text.Append(TEXT("}\n"));
        FFBXDocument ChainDocument;
        FFBXScene    Chain;
        TEST_EXPECT(ReadScene(Text, ChainDocument, Chain, Error) && Chain.GetNumObjects() == NumModels + 1 && Chain.GetWarnings().IsEmpty());
        TEST_EXPECT(Chain.GetNumObjects() == NumModels + 1 && Chain.ComputeWorldTransform(NumModels).M[3][0] == static_cast<double>(NumModels));
    }

    TEST_SECTION(TEXT("Version 6's global settings among the objects, and Blender's frame rate and camera in the settings of version 5"));
    {
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(ReadScene(FString(TEXT("; FBX 6.1.0 project file\nObjects:  {\n\tModel: \"Model::Box\", \"Null\" {\n\t}\n\tGlobalSettings:  {\n\t\tVersion: 1000\n\t\tProperties60:  {\n"
                                           "\t\t\tProperty: \"UpAxis\", \"int\", \"\",2\n\t\t\tProperty: \"FrontAxis\", \"int\", \"\",1\n\t\t\tProperty: \"FrontAxisSign\", \"int\", \"\",-1\n"
                                           "\t\t\tProperty: \"UnitScaleFactor\", \"double\", \"\",2.54\n\t\t}\n\t}\n}\n"
                                           "Version5:  {\n\tSettings:  {\n\t\tFrameRate: \"25\"\n\t}\n\tRendererSetting:  {\n\t\tDefaultCamera: \"Camera\"\n\t}\n}\n")), Document, Scene, Error));
        const FFBXGlobalSettings& Settings = Scene.GetGlobalSettings();
        TEST_EXPECT(Settings.UpAxis == 2 && Settings.FrontAxis == 1 && Settings.FrontAxisSign == -1 && Settings.UnitScaleFactor == 2.54);
        TEST_EXPECT(Settings.FrameRate == 25.0 && Settings.DefaultCamera == TEXT("Camera"));

        // A time mode, 24 frames a second, goes before the old settings' rate
        FFBXDocument Timed;
        FFBXScene    TimedScene;
        TEST_EXPECT(ReadScene(FString(TEXT("; FBX 6.1.0 project file\nObjects:  {\n\tGlobalSettings:  {\n\t\tProperties60:  {\n\t\t\tProperty: \"TimeMode\", \"enum\", \"\",11\n\t\t}\n\t}\n}\n"
                                           "Version5:  {\n\tSettings:  {\n\t\tFrameRate: \"25\"\n\t}\n}\n")), Timed, TimedScene, Error));
        TEST_EXPECT(TimedScene.GetGlobalSettings().FrameRate == 24.0);
    }

    TEST_SECTION(TEXT("Version 6's skin, shapes and textures, connected to the model, reach the geometry and the materials its polygons have"));
    {
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(ReadScene(FString(TEXT("; FBX 6.1.0 project file\nObjects:  {\n"
            "\tModel: \"Model::Quads\", \"Mesh\" {\n\t\tProperties60:  {\n\t\t\tProperty: \"Raised\", \"Shape\", \"A+\",40\n\t\t}\n"
            "\t\tVertices: 0,0,0,1,0,0,1,1,0,0,1,0\n\t\tPolygonVertexIndex: 0,1,-3,0,2,-4,1,2,-4\n"
            "\t\tLayerElementMaterial: 0 {\n\t\t\tMappingInformationType: \"ByPolygon\"\n\t\t\tReferenceInformationType: \"IndexToDirect\"\n\t\t\tMaterials: 0,1,1\n\t\t}\n"
            "\t\tLayerElementTexture: 0 {\n\t\t\tMappingInformationType: \"ByPolygon\"\n\t\t\tReferenceInformationType: \"IndexToDirect\"\n\t\t\tTextureId: 1,0,2\n\t\t}\n"
            "\t\tLayerElementBumpTextures: 0 {\n\t\t\tMappingInformationType: \"AllSame\"\n\t\t\tReferenceInformationType: \"IndexToDirect\"\n\t\t\tTextureId: 2\n\t\t}\n"
            "\t\tShape: \"Raised\" {\n\t\t\tIndexes: 2\n\t\t\tVertices: 0,0,5\n\t\t\tNormals: 0,0,1\n\t\t}\n\t\tShape: \"Wide\" {\n\t\t\tIndexes: 1\n\t\t\tVertices: 3,0,0\n\t\t}\n\t}\n"
            "\tModel: \"Model::Bone\", \"Limb\" {\n\t}\n\tMaterial: \"Material::Red\", \"\" {\n\t}\n\tMaterial: \"Material::Blue\", \"\" {\n\t}\n"
            "\tTexture: \"Texture::First\", \"TextureVideoClip\" {\n\t}\n\tTexture: \"Texture::Second\", \"TextureVideoClip\" {\n\t}\n\tTexture: \"Texture::Third\", \"TextureVideoClip\" {\n\t}\n"
            "\tDeformer: \"Deformer::Skin\", \"Skin\" {\n\t}\n\tDeformer: \"SubDeformer::Cluster\", \"Cluster\" {\n\t\tIndexes: 0,3\n\t\tWeights: 1,0.5\n\t}\n}\n"
            "Connections:  {\n\tConnect: \"OO\", \"Model::Quads\", \"Model::Scene\"\n\tConnect: \"OO\", \"Model::Bone\", \"Model::Scene\"\n"
            "\tConnect: \"OO\", \"Material::Red\", \"Model::Quads\"\n\tConnect: \"OO\", \"Material::Blue\", \"Model::Quads\"\n"
            "\tConnect: \"OO\", \"Texture::First\", \"Model::Quads\"\n\tConnect: \"OO\", \"Texture::Second\", \"Model::Quads\"\n\tConnect: \"OO\", \"Texture::Third\", \"Model::Quads\"\n"
            "\tConnect: \"OO\", \"Deformer::Skin\", \"Model::Quads\"\n\tConnect: \"OO\", \"SubDeformer::Cluster\", \"Deformer::Skin\"\n\tConnect: \"OO\", \"Model::Bone\", \"SubDeformer::Cluster\"\n}\n"
            "Takes:  {\n\tTake: \"Move\" {\n\t\tModel: \"Model::Quads\" {\n"
            "\t\t\tChannel: \"Transform\" {\n\t\t\t\tChannel: \"T\" {\n\t\t\t\t\tChannel: \"X\" {\n\t\t\t\t\t\tDefault: 3\n\t\t\t\t\t}\n\t\t\t\t}\n\t\t\t}\n"
            "\t\t\tChannel: \"Raised\" {\n\t\t\t\tDefault: 40\n\t\t\t\tKey: 0,10,L,46186158000,20,L\n\t\t\t}\n"
            "\t\t\tChannel: \"Tint\" {\n\t\t\t\tChannel: \"R\" {\n\t\t\t\t\tKey: 0,0.25,L\n\t\t\t\t}\n\t\t\t\tChannel: \"G\" {\n\t\t\t\t\tKey: 0,0.75,L\n\t\t\t\t}\n\t\t\t}\n\t\t}\n\t}\n}\n")), Document, Scene, Error));

        const int32 Model    = FindNamed(Scene, TEXT("Model"), TEXT("Quads"));
        const int32 Geometry = FindNamed(Scene, TEXT("Geometry"), TEXT("Quads"));
        TEST_EXPECT(Model > 0 && Geometry > 0 && Scene.GetWarnings().Size() == 1);

        TArray<int32> Skins;
        TArray<int32> BlendShapes;
        TArray<int32> Channels;
        FFBXSkin      Skin;
        FFBXCluster   Cluster;
        if (Geometry > 0)
        {
            Scene.GetDeformers(Geometry, TEXT("Skin"), Skins);
            Scene.GetDeformers(Geometry, TEXT("BlendShape"), BlendShapes);
        }

        TEST_EXPECT(Skins.Size() == 1 && Scene.ReadSkin(Skins[0], Skin, Error) && Skin.Clusters.Size() == 1 && Scene.ReadCluster(Skin.Clusters[0], Cluster, Error));
        TEST_EXPECT(Cluster.Model == FindNamed(Scene, TEXT("Model"), TEXT("Bone")) && Cluster.Indices.Size() == 2 && Cluster.Weights.Size() == 2 && Cluster.Weights[1] == 0.5);

        // Each shape a channel, weighed by the model's property of its name when it has one
        if (BlendShapes.Size() == 1)
        {
            Scene.GetBlendShapeChannels(BlendShapes[0], Channels);
        }

        TEST_EXPECT(BlendShapes.Size() == 1 && Channels.Size() == 2);
        if (Channels.Size() == 2)
        {
            const FFBXBlendShapeChannel Raised = Scene.ReadBlendShapeChannel(Channels[0]);
            const FFBXBlendShapeChannel Wide   = Scene.ReadBlendShapeChannel(Channels[1]);
            FFBXShape Shape;
            TEST_EXPECT(Scene.GetObjectAt(Channels[0]).Name == TEXT("Raised") && Raised.DeformPercent == 40.0 && Wide.DeformPercent == 0.0 && Raised.Shapes.Size() == 1 && Wide.Shapes.Size() == 1);
            TEST_EXPECT(Raised.Shapes.Size() == 1 && Scene.ReadShape(Raised.Shapes[0], Shape, Error) && Shape.Indices.Size() == 1 && Shape.Indices[0] == 2 && Shape.Offsets[2] == 5.0 &&
                        Shape.Normals.Size() == 3);
        }

        // Red's polygon has the second texture; Blue's have the first and the third, of which it takes the first with a warning; both have the
        // third for their bumps
        const int32 First  = FindNamed(Scene, TEXT("Texture"), TEXT("First"));
        const int32 Second = FindNamed(Scene, TEXT("Texture"), TEXT("Second"));
        const int32 Third  = FindNamed(Scene, TEXT("Texture"), TEXT("Third"));
        TArray<FFBXTextureLink> Red;
        TArray<FFBXTextureLink> Blue;
        Scene.GetTextureLinks(FindNamed(Scene, TEXT("Material"), TEXT("Red")), Red);
        Scene.GetTextureLinks(FindNamed(Scene, TEXT("Material"), TEXT("Blue")), Blue);
        TEST_EXPECT(Red.Size() == 2 && Red[0].Texture == Second && Red[0].Property == TEXT("DiffuseColor") && Red[1].Texture == Third && Red[1].Property == TEXT("Bump"));
        TEST_EXPECT(Blue.Size() == 2 && Blue[0].Texture == First && Blue[0].Property == TEXT("DiffuseColor") && Blue[1].Texture == Third && Blue[1].Property == TEXT("Bump"));
        TEST_EXPECT(HasWarning(Scene, TEXT("1 materials, such as 'Blue', have more than one texture for a property")));

        // The take animates the shape's weight, a compound property's parts, and the translation
        const int32 Weight = FindNamed(Scene, TEXT("AnimationCurveNode"), TEXT("DeformPercent"));
        const int32 Tint   = FindNamed(Scene, TEXT("AnimationCurveNode"), TEXT("Tint"));
        const FFBXCurveNode WeightNode = Weight >= 0 ? Scene.ReadCurveNode(Weight) : FFBXCurveNode();
        const FFBXCurveNode TintNode   = Tint >= 0 ? Scene.ReadCurveNode(Tint) : FFBXCurveNode();
        FFBXCurve Curve;
        TEST_EXPECT(Channels.Size() == 2 && WeightNode.Target == Channels[0] && WeightNode.Property == TEXT("DeformPercent") && WeightNode.Channels.Size() == 1);
        TEST_EXPECT(WeightNode.Channels.Size() == 1 && WeightNode.Channels[0].Name == TEXT("d|DeformPercent") && Scene.ReadCurve(WeightNode.Channels[0].Curve, Curve, Error) &&
                    EvaluateSeconds(Curve, 0.5) == 15.0);
        TEST_EXPECT(TintNode.Target == Model && TintNode.Property == TEXT("Tint") && TintNode.Channels.Size() == 2 && TintNode.Channels[0].Name == TEXT("d|R") && TintNode.Channels[1].Name == TEXT("d|G"));
        TEST_EXPECT(TintNode.Channels.Size() == 2 && Scene.ReadCurve(TintNode.Channels[1].Curve, Curve, Error) && Curve.Keys.Size() == 1 && Curve.Keys[0].Value == 0.75);
        TEST_EXPECT(FindNamed(Scene, TEXT("AnimationCurveNode"), TEXT("Lcl Translation")) > 0);
    }

    TEST_SECTION(TEXT("Version 6's layers of textures are the layered texture that has just those, and without one the first with a warning"));
    {
        const FString Start(TEXT("; FBX 6.1.0 project file\nObjects:  {\n\tModel: \"Model::Tri\", \"Mesh\" {\n\t\tVertices: 0,0,0,1,0,0,1,1,0\n\t\tPolygonVertexIndex: 0,1,-3\n"
            "\t\tLayerElementTexture: 0 {\n\t\t\tMappingInformationType: \"AllSame\"\n\t\t\tReferenceInformationType: \"IndexToDirect\"\n\t\t\tTextureId: 0\n\t\t}\n"
            "\t\tLayerElementTexture: 1 {\n\t\t\tMappingInformationType: \"AllSame\"\n\t\t\tReferenceInformationType: \"IndexToDirect\"\n\t\t\tTextureId: 1\n\t\t}\n\t}\n"
            "\tMaterial: \"Material::Paint\", \"\" {\n\t}\n\tTexture: \"Texture::Base\", \"TextureVideoClip\" {\n\t}\n\tTexture: \"Texture::Dirt\", \"TextureVideoClip\" {\n\t}\n"
            "\tLayeredTexture: \"LayeredTexture::Stack\", \"\" {\n\t}\n}\nConnections:  {\n\tConnect: \"OO\", \"Material::Paint\", \"Model::Tri\"\n"
            "\tConnect: \"OO\", \"Texture::Base\", \"Model::Tri\"\n\tConnect: \"OO\", \"Texture::Dirt\", \"Model::Tri\"\n\tConnect: \"OO\", \"Texture::Base\", \"LayeredTexture::Stack\"\n"));
        FFBXDocument Layered;
        FFBXScene    LayeredScene;
        FString      Error;
        TEST_EXPECT(ReadScene(Start + TEXT("\tConnect: \"OO\", \"Texture::Dirt\", \"LayeredTexture::Stack\"\n}\n"), Layered, LayeredScene, Error));
        TArray<FFBXTextureLink> Links;
        LayeredScene.GetTextureLinks(FindNamed(LayeredScene, TEXT("Material"), TEXT("Paint")), Links);
        TEST_EXPECT(Links.Size() == 1 && Links[0].Texture == FindNamed(LayeredScene, TEXT("LayeredTexture"), TEXT("Stack")) && LayeredScene.GetWarnings().IsEmpty());

        FFBXDocument Loose;
        FFBXScene    LooseScene;
        TEST_EXPECT(ReadScene(Start + TEXT("}\n"), Loose, LooseScene, Error));
        LooseScene.GetTextureLinks(FindNamed(LooseScene, TEXT("Material"), TEXT("Paint")), Links);
        TEST_EXPECT(Links.Size() == 1 && Links[0].Texture == FindNamed(LooseScene, TEXT("Texture"), TEXT("Base")) && HasWarning(LooseScene, TEXT("such as 'Paint'")));
    }

    TEST_SECTION(TEXT("Versions 7.0 and 7.1 keep a mesh's shapes in its geometry, weighed and animated by the geometry's properties of their names"));
    {
        // The held objects are numbered past the file's, one of which has the number the first of them would take
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(ReadScene(FString(TEXT("; FBX 7.1.0 project file\nFBXHeaderExtension:  {\n\tFBXVersion: 7100\n}\nObjects:  {\n"
            "\tGeometry: 10, \"Geometry::Box\", \"Mesh\" {\n\t\tProperties70:  {\n\t\t\tP: \"Top\", \"Number\", \"\", \"A+\",25\n\t\t}\n\t\tVertices: *9 {\n\t\t\ta: 0,0,0,1,0,0,0,1,0\n\t\t}\n"
            "\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n\t\tShape: \"Top\" {\n\t\t\tIndexes: *1 {\n\t\t\t\ta: 1\n\t\t\t}\n\t\t\tVertices: *3 {\n\t\t\t\ta: 0,0,2\n\t\t\t}\n\t\t}\n\t}\n"
            "\tModel: 2, \"Model::Box\", \"Mesh\" {\n\t}\n\tAnimationStack: 3, \"AnimStack::Take\", \"\" {\n\t}\n\tAnimationLayer: 4, \"AnimLayer::Base\", \"\" {\n\t}\n"
            "\tAnimationCurveNode: 5, \"AnimCurveNode::Top\", \"\" {\n\t\tProperties70:  {\n\t\t\tP: \"d|Top\", \"Number\", \"\", \"A\",25\n\t\t}\n\t}\n"
            "\tAnimationCurve: 6, \"AnimCurve::\", \"\" {\n\t\tKeyTime: *1 {\n\t\t\ta: 0\n\t\t}\n\t\tKeyValueFloat: *1 {\n\t\t\ta: 75\n\t\t}\n\t}\n}\n"
            "Connections:  {\n\tC: \"OO\",2,0\n\tC: \"OO\",10,2\n\tC: \"OO\",4,3\n\tC: \"OO\",5,4\n\tC: \"OP\",5,10, \"Top\"\n\tC: \"OP\",6,5, \"d|Top\"\n}\n")), Document, Scene, Error));
        TEST_EXPECT(Scene.GetWarnings().IsEmpty() && Scene.FindObject(10) > 0 && Scene.GetObjectAt(Scene.FindObject(2)).Name == TEXT("Box") && Scene.GetParentModel(Scene.FindObject(2)) == 0);

        TArray<int32> BlendShapes;
        TArray<int32> Channels;
        Scene.GetDeformers(Scene.FindObject(10), TEXT("BlendShape"), BlendShapes);
        if (BlendShapes.Size() == 1)
        {
            Scene.GetBlendShapeChannels(BlendShapes[0], Channels);
        }

        const FFBXCurveNode Node = Scene.ReadCurveNode(Scene.FindObject(5));
        TEST_EXPECT(Channels.Size() == 1 && Node.Target == Channels[0] && Node.Property == TEXT("DeformPercent") && Node.Channels.Size() == 1 && Node.Channels[0].Name == TEXT("d|DeformPercent") &&
                    Node.Channels[0].Curve == Scene.FindObject(6));
        if (Channels.Size() == 1)
        {
            const FFBXBlendShapeChannel Channel = Scene.ReadBlendShapeChannel(Channels[0]);
            FFBXShape Shape;
            TEST_EXPECT(Channel.DeformPercent == 25.0 && Channel.Shapes.Size() == 1 && Scene.ReadShape(Channel.Shapes[0], Shape, Error) && Shape.Offsets.Size() == 3 && Shape.Offsets[2] == 2.0);
        }
    }

    TEST_SECTION(TEXT("Version 6's keys in every tangent and weight mode, each key's end found, and one in an unknown mode refused by its number"));
    {
        FFBXCurve Curve;
        FString   Error;

        // Slopes given, broken and not, with weights on both sides, the right alone, the left alone, and none written as c
        TEST_EXPECT(ReadKeys(TEXT("0,1,U,s,2,3,n,@,2,U,b,4,5,a,0.25,0.5,@0,3,U,s,0,0,r,0.75,@1,4,U,s,0,0,l,0.125,@2,5,U,s,6,7,c,n,@3,6,C,@4,7,C,n,@5,8,C,s,@6,9,L"), Curve, Error) && Curve.Keys.Size() == 9);
        if (Curve.Keys.Size() == 9)
        {
            TEST_EXPECT(Curve.Keys[0].RightSlope == 2.0 && Curve.Keys[0].NextLeftSlope == 3.0 && Curve.Keys[1].RightWeight == 0.25 && Curve.Keys[1].NextLeftWeight == 0.5 && Curve.Keys[1].RightSlope == 4.0);
            TEST_EXPECT(Curve.Keys[2].RightWeight == 0.75 && Curve.Keys[3].NextLeftWeight == 0.125 && Curve.Keys[2].Flags != Curve.Keys[3].Flags && Curve.Keys[4].NextLeftSlope == 7.0);
            TEST_EXPECT(Curve.Keys[5].Flags != Curve.Keys[6].Flags && Curve.Keys[5].Flags == Curve.Keys[7].Flags && Curve.Keys[8].Value == 9.0);
        }

        // The modes without slopes: automatic, its two with numbers, TCB, and d, each followed by the right key
        TEST_EXPECT(ReadKeys(TEXT("0,0,U,a,n,@,1,U,p,0.5,0.5,n,n,@0,2,U,q,0,0,n,@1,3,U,t,0,0,0,n,@2,4,U,d,1,n,@3,5,L"), Curve, Error) && Curve.Keys.Size() == 6);
        TEST_EXPECT(Curve.Keys.Size() == 6 && Curve.Keys[2].Value == 2.0 && Curve.Keys[3].Value == 3.0 && Curve.Keys[4].Value == 4.0 && Curve.Keys[5].Value == 5.0);

        TEST_EXPECT(!ReadKeys(TEXT("0,1,L,@,2,U,z,0,0,n,@0,3,L"), Curve, Error) && Error.Contains(TEXT("a key 1 written in a way that isn't known")));
        TEST_EXPECT(!ReadKeys(TEXT("0,1,L,@,2,X"), Curve, Error) && Error.Contains(TEXT("a key 1 written")));
        TEST_EXPECT(!ReadKeys(TEXT("0,1,U,s,0"), Curve, Error) && Error.Contains(TEXT("a key 0 written")));
        TEST_EXPECT(!ReadKeys(TEXT("0,1,U,s,0,0,a,0.5"), Curve, Error) && Error.Contains(TEXT("a key 0 written")));
        TEST_EXPECT(!ReadKeys(TEXT("0,1,L,@"), Curve, Error) && Error.Contains(TEXT("a key 0 written")));
    }

    TEST_SECTION(TEXT("Automatic keys follow their neighbours, flat at the ends and where the curve turns, and never past their neighbours' values"));
    {
        // One, two and three seconds of a line, so the middle key has its slope and the ends none
        FFBXCurve Curve;
        FString   Error;
        TEST_EXPECT(ReadKeys(TEXT("0,0,U,a,n,46186158000,2,U,a,n,92372316000,4,U,a,n"), Curve, Error) && Curve.Keys.Size() == 3);
        TEST_EXPECT(Curve.Keys.Size() == 3 && Curve.Keys[0].RightSlope == 0.0 && IsNear(Curve.Keys[0].NextLeftSlope, 2.0) && IsNear(Curve.Keys[1].RightSlope, 2.0) && Curve.Keys[1].NextLeftSlope == 0.0);

        // Turning at the middle key, it's flat there; nearly level before it and steep after, it takes three times the lower slope
        TEST_EXPECT(ReadKeys(TEXT("0,0,U,a,n,46186158000,2,U,a,n,92372316000,1,U,a,n"), Curve, Error) && Curve.Keys.Size() == 3 && Curve.Keys[1].RightSlope == 0.0);
        TEST_EXPECT(ReadKeys(TEXT("0,0,U,a,n,46186158000,1,U,a,n,92372316000,101,U,a,n"), Curve, Error) && Curve.Keys.Size() == 3 && IsNear(Curve.Keys[1].RightSlope, 3.0));
        TEST_EXPECT(ReadKeys(TEXT("0,0,U,a,n,46186158000,-1,U,a,n,92372316000,-101,U,a,n"), Curve, Error) && Curve.Keys.Size() == 3 && IsNear(Curve.Keys[1].RightSlope, -3.0));

        // Two keys at one time have no slope between them
        TEST_EXPECT(ReadKeys(TEXT("0,0,U,a,n,46186158000,1,U,a,n,46186158000,2,U,a,n"), Curve, Error) && Curve.Keys.Size() == 3 && Curve.Keys[1].RightSlope == 0.0);
    }

    TEST_SECTION(TEXT("A curve kept along its slope from two keys at one time stays level, and a skin's blend weights without indices are the points' in order"));
    {
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(ReadScene(FString(TEXT("; FBX 7.4.0 project file\nObjects:  {\n\tAnimationCurve: 1, \"AnimCurve::\", \"\" {\n\t\tKeyTime: *2 {\n\t\t\ta: 5,5\n\t\t}\n\t\tKeyValueFloat: *2 {\n\t\t\ta: 1,2\n\t\t}\n"
            "\t\tKeyAttrFlags: *1 {\n\t\t\ta: 4\n\t\t}\n\t\tKeyAttrRefCount: *1 {\n\t\t\ta: 2\n\t\t}\n\t\tPost-Extrapolation:  {\n\t\t\tType: \"K\"\n\t\t}\n\t}\n"
            "\tDeformer: 2, \"Deformer::Skin\", \"Skin\" {\n\t\tSkinningType: \"Blend\"\n\t\tBlendWeights: *3 {\n\t\t\ta: 0.5,0.25,1\n\t\t}\n\t}\n"
            "\tDeformer: 3, \"Deformer::Odd\", \"Skin\" {\n\t\tBlendIndexes: *1 {\n\t\t\ta: 0\n\t\t}\n\t\tBlendWeights: *2 {\n\t\t\ta: 0.5,0.25\n\t\t}\n\t}\n}\n")), Document, Scene, Error));
        FFBXCurve Curve;
        TEST_EXPECT(Scene.ReadCurve(Scene.FindObject(1), Curve, Error) && Curve.PostExtrapolation.Type == 'K' && FFBXScene::EvaluateCurve(Curve, 1000, SECONDS_IN_TIME) == 2.0);

        FFBXSkin Skin;
        TEST_EXPECT(Scene.ReadSkin(Scene.FindObject(2), Skin, Error) && Skin.BlendIndices.Size() == 3 && Skin.BlendIndices[2] == 2 && Skin.BlendWeights[1] == 0.25);
        TEST_EXPECT(!Scene.ReadSkin(Scene.FindObject(3), Skin, Error) && Error.Contains(TEXT("1 blend indices for 2 blend weights")));
    }

    TEST_SECTION(TEXT("A damaged layer element, weights or edges are left out and named, the mesh kept, and a NURBS surface's counts don't wrap"));
    {
        FFBXDocument Document;
        FFBXScene    Scene;
        FString      Error;
        TEST_EXPECT(ReadScene(FString(TEXT("; FBX 7.4.0 project file\nObjects:  {\n\tGeometry: 1, \"Geometry::Tri\", \"Mesh\" {\n\t\tVertices: *9 {\n\t\t\ta: 0,0,0,1,0,0,0,1,0\n\t\t}\n"
            "\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n\t\tEdges: *3 {\n\t\t\ta: 0,1,7\n\t\t}\n"
            "\t\tLayerElementNormal: 0 {\n\t\t\tMappingInformationType: \"AllSame\"\n\t\t\tReferenceInformationType: \"Direct\"\n\t\t\tNormals: *4 {\n\t\t\t\ta: 0,0,1,0\n\t\t\t}\n\t\t}\n"
            "\t\tLayerElementNormal: 1 {\n\t\t\tMappingInformationType: \"AllSame\"\n\t\t\tReferenceInformationType: \"Direct\"\n\t\t\tNormals: *3 {\n\t\t\t\ta: 0,0,1\n\t\t\t}\n\t\t\tNormalsW: *2 {\n\t\t\t\ta: 1,1\n\t\t\t}\n\t\t}\n"
            "\t\tLayerElementUV: 0 {\n\t\t\tMappingInformationType: \"ByPolygonVertex\"\n\t\t\tReferenceInformationType: \"IndexToDirect\"\n\t\t\tUV: *2 {\n\t\t\t\ta: 0,0\n\t\t\t}\n\t\t\tUVIndex: *3 {\n\t\t\t\ta: 0,0,5\n\t\t\t}\n\t\t}\n"
            "\t\tLayerElementUV: 1 {\n\t\t\tMappingInformationType: \"ByPolygonVertex\"\n\t\t\tReferenceInformationType: \"IndexToDirect\"\n\t\t\tUV: *2 {\n\t\t\t\ta: 0.5,1\n\t\t\t}\n\t\t\tUVIndex: *3 {\n\t\t\t\ta: 0,0,-1\n\t\t\t}\n\t\t}\n"
            "\t\tLayerElementSmoothing: 0 {\n\t\t\tMappingInformationType: \"ByEdge\"\n\t\t\tReferenceInformationType: \"Direct\"\n\t\t\tSmoothing: *3 {\n\t\t\t\ta: 1,1,1\n\t\t\t}\n\t\t}\n\t}\n"
            "\tGeometry: 2, \"Geometry::Sheet\", \"NurbsSurface\" {\n\t\tNurbsSurfaceOrder: 1073741824,4\n\t\tDimensions: 1073741824,4\n\t\tKnotVectorV: *8 {\n\t\t\ta: 0,0,0,0,1,1,1,1\n\t\t}\n\t}\n}\n")), Document, Scene, Error));
        FFBXMesh Mesh;
        TEST_EXPECT(Scene.ReadMesh(Scene.FindObject(1), Mesh, Error) && Mesh.PolygonVertices.Size() == 3 && Mesh.Elements.Size() == 2 && Mesh.Edges.IsEmpty() && Mesh.UnreadElements.Size() == 4);
        if (Mesh.Elements.Size() == 2 && Mesh.UnreadElements.Size() == 4)
        {
            TEST_EXPECT(Mesh.Elements[0].Type == TEXT("LayerElementNormal") && Mesh.Elements[0].TypedIndex == 1 && Mesh.Elements[0].Weights.IsEmpty());
            TEST_EXPECT(Mesh.Elements[1].Type == TEXT("LayerElementUV") && Mesh.Elements[1].TypedIndex == 1);
            TEST_EXPECT(Mesh.UnreadElements[0] == TEXT("a LayerElementNormal whose 4 numbers aren't values of 3") && Mesh.UnreadElements[1] == TEXT("the weights of a LayerElementNormal, 2 for its 1 values"));
            TEST_EXPECT(Mesh.UnreadElements[2] == TEXT("a LayerElementUV whose index 2 is 5, past its 1 values") && Mesh.UnreadElements[3] == TEXT("edge 2 at polygon vertex 7, past its 3"));
        }

        FFBXNurbsSurface Surface;
        TEST_EXPECT(!Scene.ReadNurbsSurface(Scene.FindObject(2), Surface, Error) && Error.Contains(TEXT("of 1073741824 by 4 points")));

        // 65536 by 65536 points, which wrap to the none it has, with all their knots
        FString Knots;
        for (int32 Knot = 0; Knot < 65540; ++Knot)
        {
            Knots += FString::Printf(TEXT("%s%d"), Knot > 0 ? TEXT(",") : TEXT(""), Knot);
        }

        FString Sheet = TEXT("; FBX 7.4.0 project file\nObjects:  {\n\tGeometry: 1, \"Geometry::Sheet\", \"NurbsSurface\" {\n\t\tNurbsSurfaceOrder: 4,4\n\t\tDimensions: 65536,65536\n");
        for (const CHAR_T* Direction : { TEXT("U"), TEXT("V") })
        {
            Sheet += FString::Printf(TEXT("\t\tKnotVector%s: *65540 {\n\t\t\ta: "), Direction) + Knots + TEXT("\n\t\t}\n");
        }

        TEST_EXPECT(ReadScene(Sheet + TEXT("\t}\n}\n"), Document, Scene, Error));
        TEST_EXPECT(!Scene.ReadNurbsSurface(Scene.FindObject(1), Surface, Error) && Error.Contains(TEXT("of 65536 by 65536 points")));
    }

    TEST_END();
}
