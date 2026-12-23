#include "VertexColorTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/MeshAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/ModelImporters/AlembicImporter.h>
#include <AssetCore/ModelImporters/FBXImporter.h>
#include <AssetCore/ModelImporters/GLTFImporter.h>
#include <AssetCore/ModelImporters/OBJImporter.h>
#include <AssetCore/ModelImporters/USDImporter.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/TestFile.h"
#include "TestCommon/TestMacros.h"

// The fixtures write_colour_fixtures.py writes with Blender, and colours.json, the colours Blender's importers read back from each
static FString GetColourFixture(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/Colours/") + Name;
}

static TArray<uint32> GetDistinctColors(const FImportScene& Scene)
{
    TArray<uint32> Colors;
    for (const FMeshData& Mesh : Scene.Meshes)
    {
        for (int32 Index = 0; Mesh.HasVertexColors() && Index < Mesh.Vertices.Size(); ++Index)
        {
            Colors.AddUnique(Mesh.Vertices[Index].Color.ToPackedRGBA());
        }
    }

    return Colors;
}

// As many colours as Blender reads, each of its linear ones, encoded as the Color stream holds them, within a step of one of the import's
static bool MatchesBlender(const TArray<uint32>& Colors, const FJsonValue& Expected, FString& OutDifference)
{
    if (Colors.Size() != Expected.Num())
    {
        OutDifference = FString::Printf(TEXT("%d colours where Blender reads %d"), Colors.Size(), Expected.Num());
        return false;
    }

    for (int32 Index = 0; Index < Expected.Num(); ++Index)
    {
        const FJsonValue& Want    = Expected[Index];
        const FColor      Encoded = FSourceVertex::MakeColor(static_cast<float>(Want[0].GetDoubleOr(0.0)), static_cast<float>(Want[1].GetDoubleOr(0.0)),
                                                             static_cast<float>(Want[2].GetDoubleOr(0.0)), static_cast<float>(Want[3].GetDoubleOr(0.0)));
        const uint32      Packed  = Encoded.ToPackedRGBA();
        bool              bFound  = false;
        for (uint32 Have : Colors)
        {
            bool bNear = true;
            for (int32 Channel = 0; Channel < 4; ++Channel)
            {
                const int32 Difference = static_cast<int32>((Have >> (Channel * 8)) & 0xFF) - static_cast<int32>((Packed >> (Channel * 8)) & 0xFF);
                bNear = bNear && Difference >= -1 && Difference <= 1;
            }

            bFound = bFound || bNear;
        }

        if (!bFound)
        {
            OutDifference = FString::Printf(TEXT("no colour near Blender's %d, 0x%08x, among"), Index, Packed);
            for (uint32 Have : Colors)
            {
                OutDifference += FString::Printf(TEXT(" 0x%08x"), Have);
            }

            return false;
        }
    }

    return true;
}

bool VertexColor_Test()
{
    TEST_BEGIN();

    FJsonValue Readings;
    TEST_EXPECT(Json::LoadFromFile(GetColourFixture(TEXT("colours.json")), Readings) && Readings.Find(TEXT("files")));
    if (!Readings.Find(TEXT("files")))
    {
        TEST_END();
    }

    TEST_SECTION(TEXT("Each importer reads the colours Blender wrote as Blender reads them, OBJ's and FBX's sRGB-encoded and the rest linear, and only glTF's material multiplies"));
    {
        FOBJImporter      OBJ;
        FFBXImporter      FBX;
        FGLTFImporter     GLTF;
        FUSDImporter      USD;
        FAlembicImporter  Alembic;
        IModelImporter*   Importers[] = { &OBJ, &FBX, &GLTF, &USD, &Alembic };
        const FJsonValue& Files       = *Readings.Find(TEXT("files"));
        TEST_EXPECT(Files.Num() == 5);
        for (int32 Index = 0; Index < Files.Num() && Index < 5; ++Index)
        {
            const FString File = Files[Index].Find(TEXT("file"))->GetStringOr(TEXT(""));
            FImportScene  Scene;
            FString       Error;
            TEST_EXPECT(Importers[Index]->ImportFromFile(FStringView(GetColourFixture(File)), EMeshImportFlags::Default, Scene, Error));

            FString Difference;
            const bool bMatches = MatchesBlender(GetDistinctColors(Scene), *Files[Index].Find(TEXT("colours")), Difference);
            TEST_EXPECT(bMatches);
            if (!bMatches)
            {
                LOG_ERROR("%s: %s", *File, *Difference);
            }

            bool bMultiplies = false;
            for (const FImportMaterial& Material : Scene.Materials)
            {
                bMultiplies = bMultiplies || Material.bMultiplyVertexColor;
            }

            TEST_EXPECT(bMultiplies == File.EndsWith(TEXT(".glb")));
        }
    }

    TEST_SECTION(TEXT("Alembic's Cd is linear, as Houdini writes it: the values Blender writes for an attribute named Cd are taken as they are"));
    {
        FAlembicImporter Importer;
        FImportScene     Scene;
        FString          Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(GetColourFixture(TEXT("colours_cd.abc"))), EMeshImportFlags::Default, Scene, Error));

        FString Difference;
        TEST_EXPECT(MatchesBlender(GetDistinctColors(Scene), *Readings.Find(TEXT("cd_values")), Difference));
    }

    TEST_SECTION(TEXT("USD keeps colours a material reads, a gprim without one shows or that vary, not a constant viewport colour, and refines them with a subdivision surface"));
    {
        const FString Root = File::MakeAbsolute(TEXT("VertexColorTests.Scratch"));
        File::CreateDirectoryTree(Root);
        TEST_EXPECT(TestFile::WriteText(Root + TEXT("/rules.usda"), FString(TEXT(R"(#usda 1.0
(
    metersPerUnit = 1
    upAxis = "Y"
)

def Mesh "Bound" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
    color3f[] primvars:displayColor = [(0.1, 0.2, 0.3)]
    rel material:binding = </Looks/Plain>
    uniform token subdivisionScheme = "none"
}

def Mesh "Varying" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
    color3f[] primvars:displayColor = [(1, 0, 0), (0, 1, 0), (0, 0, 1)] (
        interpolation = "vertex"
    )
    float[] primvars:displayOpacity = [0.5]
    rel material:binding = </Looks/Plain>
    uniform token subdivisionScheme = "none"
}

def Mesh "Unbound"
{
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
    color3f[] primvars:displayColor = [(0.5, 0.25, 1)]
    uniform token subdivisionScheme = "none"
}

def Mesh "Tinted" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
    color3f[] primvars:tint = [(1, 0, 0), (0, 1, 0), (0, 0, 1)] (
        interpolation = "faceVarying"
    )
    rel material:binding = </Looks/Tint>
    uniform token subdivisionScheme = "none"
}

def Mesh "Smooth"
{
    int[] faceVertexCounts = [4]
    int[] faceVertexIndices = [0, 1, 2, 3]
    point3f[] points = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)]
    color3f[] primvars:displayColor = [(1, 0, 0), (0, 1, 0), (0, 0, 1), (1, 1, 1)] (
        interpolation = "vertex"
    )
}

def Scope "Looks"
{
    def Material "Plain"
    {
        token outputs:surface.connect = </Looks/Plain/Surface.outputs:surface>

        def Shader "Surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor = (0.5, 0.5, 0.5)
            token outputs:surface
        }
    }

    def Material "Tint"
    {
        token outputs:surface.connect = </Looks/Tint/Surface.outputs:surface>

        def Shader "Surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor.connect = </Looks/Tint/Reader.outputs:result>
            token outputs:surface
        }

        def Shader "Reader"
        {
            uniform token info:id = "UsdPrimvarReader_float3"
            string inputs:varname = "tint"
            float3 outputs:result
        }
    }
}
)"))));

        FUSDImporter Importer;
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/rules.usda")), EMeshImportFlags::Default, Scene, Error));
        const auto FindMesh = [&Scene](const CHAR_T* Name) -> const FImportNode*
        {
            for (const FImportNode& Node : Scene.Nodes)
            {
                if (Node.Name == Name && Node.Mesh >= 0)
                {
                    return &Node;
                }
            }

            return nullptr;
        };

        const FImportNode* Bound    = FindMesh(TEXT("Bound"));
        const FImportNode* Varying  = FindMesh(TEXT("Varying"));
        const FImportNode* Unbound  = FindMesh(TEXT("Unbound"));
        const FImportNode* Tinted   = FindMesh(TEXT("Tinted"));
        const FImportNode* Smooth   = FindMesh(TEXT("Smooth"));
        TEST_EXPECT(Bound && Varying && Unbound && Tinted && Smooth);
        if (Bound && Varying && Unbound && Tinted && Smooth)
        {
            for (const FImportNode* Node : { Varying, Unbound, Tinted, Smooth })
            {
                TEST_CHECK(Node->Materials.Size() == 1 && Scene.Materials.IsValidIndex(Node->Materials[0]) && !Scene.Meshes[Node->Mesh].Vertices.IsEmpty());
            }

            TEST_EXPECT(!Scene.Meshes[Bound->Mesh].HasVertexColors());

            // A colour by point, displayOpacity its alpha, on a material that doesn't multiply by it
            FImportScene VaryingOnly;
            VaryingOnly.Meshes.Add(Scene.Meshes[Varying->Mesh]);
            const TArray<uint32> VaryingColors = GetDistinctColors(VaryingOnly);
            TEST_EXPECT(VaryingColors.Size() == 3 && VaryingColors.Contains(FColor(255, 0, 0, 128).ToPackedRGBA()) && VaryingColors.Contains(FColor(0, 0, 255, 128).ToPackedRGBA()));
            TEST_EXPECT(!Scene.Materials[Varying->Materials[0]].bMultiplyVertexColor);

            // displayColor shown through a white material that multiplies by it
            const FImportMaterial& Display = Scene.Materials[Unbound->Materials[0]];
            TEST_EXPECT(Display.Name == TEXT("DisplayColor") && Display.bMultiplyVertexColor && Display.Diffuse.X == 1.0f);
            TEST_EXPECT(Scene.Meshes[Unbound->Mesh].Vertices[0].Color == FSourceVertex::MakeColor(0.5f, 0.25f, 1.0f, 1.0f));

            // The primvar the base colour reads, by corner
            const FImportMaterial& Tint = Scene.Materials[Tinted->Materials[0]];
            FImportScene TintedOnly;
            TintedOnly.Meshes.Add(Scene.Meshes[Tinted->Mesh]);
            TEST_EXPECT(Tint.bMultiplyVertexColor && Tint.Diffuse.Y == 1.0f && GetDistinctColors(TintedOnly).Size() == 3);

            // Refined twice, the colours blend between the cage's four, which a corner of the refined surface keeps
            FImportScene SmoothOnly;
            SmoothOnly.Meshes.Add(Scene.Meshes[Smooth->Mesh]);
            const TArray<uint32> SmoothColors = GetDistinctColors(SmoothOnly);
            TEST_EXPECT(SmoothColors.Size() > 4 && Scene.Materials[Smooth->Materials[0]].bMultiplyVertexColor);
            for (const FColor& Corner : { FColor(255, 0, 0, 255), FColor(0, 255, 0, 255), FColor(0, 0, 255, 255), FColor(255, 255, 255, 255) })
            {
                TEST_EXPECT(SmoothColors.Contains(Corner.ToPackedRGBA()));
            }
        }

        File::DeleteDirectoryTree(Root);
    }

    TEST_SECTION(TEXT("Imported as assets, a mesh with colours writes the Color stream and its material the flag that multiplies by it"));
    {
        const FString Content = File::MakeAbsolute(TEXT("VertexColorTests.Scratch/Content"));
        File::DeleteDirectoryTree(File::MakeAbsolute(TEXT("VertexColorTests.Scratch")));
        TEST_EXPECT(File::CreateDirectoryTree(Content));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter Importer(Mounts);
        Importer.RegisterFactory(TextureFactory);
        Importer.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(TextureFactory));
        const FAssetImportResult Result = Importer.ImportFile(GetColourFixture(TEXT("colours.glb")), TEXT("/Project/Colours"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);

        FAssetFileReader Reader;
        TArray64<uint8>  Payload;
        FMeshAssetData   Mesh;
        FString          Error;
        TEST_EXPECT(Reader.Open(Content + TEXT("/Colours/Meshes/Quads.dxrasset"), Error) && Reader.ReadChunk(AssetChunk::Data, Payload, Error) && MeshAssets::Read(Payload, Mesh, Error));
        const TArray64<uint8>& Stream = Mesh.Mesh.PackedStreams[EMeshStream::Color];
        TEST_EXPECT(Mesh.Mesh.HasVertexColors() && Mesh.Mesh.PackedVertexCount > 0 && Stream.Size() == Mesh.Mesh.PackedVertexCount * 4);

        // The stream holds the colours Blender reads from the file, as the mesh did
        TArray<uint32> Colors;
        for (int32 Vertex = 0; Vertex * 4 + 3 < Stream.Size(); ++Vertex)
        {
            Colors.AddUnique(static_cast<uint32>(Stream[Vertex * 4]) | (static_cast<uint32>(Stream[Vertex * 4 + 1]) << 8) | (static_cast<uint32>(Stream[Vertex * 4 + 2]) << 16) |
                             (static_cast<uint32>(Stream[Vertex * 4 + 3]) << 24));
        }

        FString Difference;
        TEST_EXPECT(MatchesBlender(Colors, *(*Readings.Find(TEXT("files")))[2].Find(TEXT("colours")), Difference));

        FMaterialAssetData Material;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Colours/Materials/Painted.dxrmaterial"), Material, Error) && Material.bMultiplyVertexColor);
        Reader.Close();
        TEST_EXPECT(File::DeleteDirectoryTree(File::MakeAbsolute(TEXT("VertexColorTests.Scratch"))));
    }

    TEST_END();
}
