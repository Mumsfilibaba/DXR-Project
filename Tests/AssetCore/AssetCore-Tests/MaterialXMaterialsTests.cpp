#include "MaterialXMaterialsTests.h"

#include <AssetCore/AssetImporter.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/ModelImporters/MaterialXImporter.h>
#include <AssetCore/ModelImporters/MaterialXMaterials.h>
#include <AssetCore/ModelImporters/USDImporter.h>
#include <Core/Filesystem/File.h>
#include <Core/Image/PngWriter.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>

#include "TestCommon/TestMacros.h"

#include <cstring>

struct FMaterialXTestTexture
{
    FString                File;
    EMaterialTexture::Type Slot;
    bool                   bLinear;
};

class FMaterialXTestTextures final : public IMaterialXTextures
{
public:
    virtual int32 AddTexture(FImportMaterial& /*Material*/, EMaterialTexture::Type Slot, const FString& File, bool bLinear) override
    {
        Added.Add({ File, Slot, bLinear });
        return Added.Size() - 1;
    }

    virtual void AddWarning(const FString& Warning) override
    {
        Warnings.Add(Warning);
    }

    virtual void AddTextureWarning(const FString& Warning) override
    {
        Warnings.Add(Warning);
    }

    bool HasWarning(const CHAR_T* Text) const
    {
        for (const FString& Warning : Warnings)
        {
            if (Warning.Contains(Text))
            {
                return true;
            }
        }

        return false;
    }

    TArray<FMaterialXTestTexture> Added;
    TArray<FString>               Warnings;
};

static bool WriteMaterialXFile(const FString& Filename, const FString& Text)
{
    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
    return FileHandle && File::WriteTextFile(FileHandle.Get(), Text);
}

static bool WriteMaterialXPng(const FString& Filename)
{
    TArray<uint8> Pixels;
    for (int32 Index = 0; Index < 4 * 4; ++Index)
    {
        Pixels.Append({ static_cast<uint8>(Index * 16), 120, 60, 255 });
    }

    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
    FPngWriter Writer;
    return Writer.WriteToFile(Filename, FImageView(Pixels.Data(), 4, 4));
}

static bool HasSceneWarning(const FImportScene& Scene, const CHAR_T* Text)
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

static int32 FindSceneMaterial(const FImportScene& Scene, const CHAR_T* Name)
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

static bool IsNear(float Value, float Expected)
{
    return Math::Abs(Value - Expected) < 1.0e-4f;
}

static bool IsTexture(const FMaterialXTestTextures& Textures, const FImportMaterial& Material, EMaterialTexture::Type Slot, const CHAR_T* File, bool bLinear)
{
    const int32 Index = Material.Textures[Slot];
    return Index >= 0 && Index < Textures.Added.Size() && Textures.Added[Index].File == File && Textures.Added[Index].bLinear == bLinear && Textures.Added[Index].Slot == Slot;
}

static bool IsRoute(const FImportMaterial& Material, EMaterialScalar::Type Scalar, EMaterialTexture::Type Texture, ETextureChannel Channel, bool bInvert = false)
{
    const FMaterialSourceRoute& Route = Material.Routes[Scalar];
    return Route.Texture == Texture && Route.Channel == Channel && Route.bInvert == bInvert;
}

static bool IsTransform(const FMaterialXCoordinates& Coordinates, float A, float B, float C, float D, float E, float F)
{
    const float Expected[6] = { A, B, C, D, E, F };
    for (int32 Index = 0; Index < 6; ++Index)
    {
        if (!IsNear(Coordinates.Transform[Index], Expected[Index]))
        {
            return false;
        }
    }

    return true;
}

bool MaterialXMaterials_Test()
{
    TEST_BEGIN();

    FString LibraryError;
    const FMaterialXDocument* Library = FMaterialXMaterialConverter::GetStandardLibrary(&LibraryError);
    if (!Library)
    {
        LOG_ERROR("The MaterialX libraries can't be read: %s", *LibraryError);
        return false;
    }

    FMaterialXDocument Document;
    FString Error;
    if (!FMaterialXDocument::ReadFile(Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/MaterialX/materials.mtlx"), TArray<FString>(), Document, Error))
    {
        LOG_ERROR("materials.mtlx can't be read: %s", *Error);
        return false;
    }
    Document.SetDataLibrary(Library);

    const auto Convert = [&Document](const CHAR_T* Name, FMaterialXTestTextures& Textures, FImportMaterial& Material, FMaterialXCoordinates& Coordinates)
    {
        const FMaterialXElement* Node = Document.GetRoot().GetChild(Name);
        FMaterialXMaterialConverter Converter(Textures);
        return Node && Converter.Convert(*Node, Material, Coordinates);
    };

    TEST_SECTION(TEXT("The standard libraries the engine ships are read: definitions, defaults and implementation graphs"));
    {
        const FMaterialXElement* Surface = Library->GetRoot().GetChild(TEXT("ND_standard_surface_surfaceshader"));
        TEST_EXPECT(Surface && Surface->GetActiveInput(TEXT("base")) && Surface->GetActiveInput(TEXT("base"))->GetValueString() == TEXT("1.0"));
        TEST_EXPECT(Surface && Surface->GetActiveInput(TEXT("specular_roughness")) && Surface->GetActiveInput(TEXT("specular_roughness"))->GetValueString() == TEXT("0.2"));
        TEST_EXPECT(Library->GetRoot().GetChild(TEXT("NG_place2d_vector2")) && Library->GetRoot().GetChild(TEXT("IMP_UsdUVTexture_23")));
    }

    TEST_SECTION(TEXT("standard_surface: an sRGB base colour weighted by base, a halved roughness map, metalness from a channel, a normal map, half opacity"));
    {
        FMaterialXTestTextures Textures;
        FImportMaterial Material;
        FMaterialXCoordinates Coordinates;
        TEST_EXPECT(Convert(TEXT("SS_Textured"), Textures, Material, Coordinates));
        TEST_EXPECT(Material.Name == TEXT("SS_Textured") && Textures.Warnings.IsEmpty());
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::Diffuse, TEXT("textures/albedo.png"), false));
        TEST_EXPECT(IsNear(Material.Diffuse.X, 0.9f) && IsNear(Material.Diffuse.Y, 0.9f) && IsNear(Material.Diffuse.Z, 0.9f));
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::Roughness, TEXT("textures/rough.png"), true) && IsNear(Material.Roughness, 0.5f));
        TEST_EXPECT(IsRoute(Material, EMaterialScalar::Roughness, EMaterialTexture::Roughness, ETextureChannel::R));
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::Metallic, TEXT("textures/orm.png"), true) && IsNear(Material.Metallic, 1.0f));
        TEST_EXPECT(IsRoute(Material, EMaterialScalar::Metallic, EMaterialTexture::Metallic, ETextureChannel::B));
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::Normal, TEXT("textures/normal.png"), true));
        TEST_EXPECT(IsNear(Material.Opacity, 0.5f) && Material.bAlphaBlend && !Material.Routes[EMaterialScalar::Opacity].IsRouted());
        TEST_EXPECT((Material.MaterialFlags & EMaterialFlags::NormalMapPositiveY) != EMaterialFlags::None && !Coordinates.IsTransformed());
    }

    TEST_SECTION(TEXT("open_pbr_surface through a node graph: a tiled base colour, an inverted gloss map, metal, opacity from an alpha channel"));
    {
        FMaterialXTestTextures Textures;
        FImportMaterial Material;
        FMaterialXCoordinates Coordinates;
        TEST_EXPECT(Convert(TEXT("OP_Tiled"), Textures, Material, Coordinates));
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::Diffuse, TEXT("textures/tile.png"), false) && IsNear(Material.Diffuse.X, 1.0f));
        TEST_EXPECT(IsTransform(Coordinates, 4.0f, 0.0f, 0.0f, 0.0f, 2.0f, 0.0f) && Coordinates.Index == 0 && Coordinates.Name.IsEmpty());
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::Roughness, TEXT("textures/gloss.png"), true) && IsNear(Material.Roughness, 1.0f));
        TEST_EXPECT(IsRoute(Material, EMaterialScalar::Roughness, EMaterialTexture::Roughness, ETextureChannel::R, true));
        TEST_EXPECT(IsNear(Material.Metallic, 1.0f) && Material.Textures[EMaterialTexture::Metallic] < 0);
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::AlphaMask, TEXT("textures/cutout.png"), true) && Material.bAlphaBlend);
        TEST_EXPECT(IsRoute(Material, EMaterialScalar::Opacity, EMaterialTexture::AlphaMask, ETextureChannel::A));
        TEST_EXPECT(Textures.HasWarning(TEXT("different texture coordinates")) && Textures.Warnings.Size() == 1);
    }

    TEST_SECTION(TEXT("gltf_pbr: a colour image whose alpha is cut out at 0.25, one ORM map's three channels, a normal map, an emissive texture"));
    {
        FMaterialXTestTextures Textures;
        FImportMaterial Material;
        FMaterialXCoordinates Coordinates;
        TEST_EXPECT(Convert(TEXT("GL_Packed"), Textures, Material, Coordinates));
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::Diffuse, TEXT("textures/gl_base.png"), false) && IsNear(Material.Diffuse.Z, 1.0f));
        TEST_EXPECT(IsRoute(Material, EMaterialScalar::Opacity, EMaterialTexture::Diffuse, ETextureChannel::A) && Material.Textures[EMaterialTexture::AlphaMask] < 0);
        TEST_EXPECT((Material.MaterialFlags & EMaterialFlags::EnableAlpha) != EMaterialFlags::None && IsNear(Material.Opacity, 2.0f) && !Material.bAlphaBlend);
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::AmbientOcclusion, TEXT("textures/gl_orm.png"), true));
        TEST_EXPECT(IsRoute(Material, EMaterialScalar::Occlusion, EMaterialTexture::AmbientOcclusion, ETextureChannel::R));
        TEST_EXPECT(IsRoute(Material, EMaterialScalar::Roughness, EMaterialTexture::Roughness, ETextureChannel::G) && IsNear(Material.Roughness, 1.0f));
        TEST_EXPECT(IsRoute(Material, EMaterialScalar::Metallic, EMaterialTexture::Metallic, ETextureChannel::B) && IsNear(Material.Metallic, 1.0f));
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::Normal, TEXT("textures/gl_normal.png"), true));
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::Emissive, TEXT("textures/gl_emissive.png"), false));
        TEST_EXPECT(IsNear(Material.EmissiveColor.X, 1.0f) && IsNear(Material.EmissiveColor.Z, 1.0f) && IsNear(Material.EmissiveIntensity, 1.0f));
        TEST_EXPECT(!Coordinates.IsTransformed() && Textures.Warnings.IsEmpty());
    }

    TEST_SECTION(TEXT("UsdPreviewSurface: UsdUVTexture outputs, the st primvar, a normal scaled by 2 less 1, opacity cut out at its threshold"));
    {
        FMaterialXTestTextures Textures;
        FImportMaterial Material;
        FMaterialXCoordinates Coordinates;
        TEST_EXPECT(Convert(TEXT("USD_Preview"), Textures, Material, Coordinates));
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::Diffuse, TEXT("textures/usd_diffuse.png"), false) && Coordinates.Name == TEXT("st"));
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::Roughness, TEXT("textures/usd_rough.png"), true) && IsNear(Material.Roughness, 1.0f));
        TEST_EXPECT(IsRoute(Material, EMaterialScalar::Roughness, EMaterialTexture::Roughness, ETextureChannel::G));
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::Normal, TEXT("textures/usd_normal.png"), true));
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::AlphaMask, TEXT("textures/usd_mask.png"), true));
        TEST_EXPECT(IsRoute(Material, EMaterialScalar::Opacity, EMaterialTexture::AlphaMask, ETextureChannel::A) && IsNear(Material.Opacity, 1.0f));
        TEST_EXPECT((Material.MaterialFlags & EMaterialFlags::EnableAlpha) != EMaterialFlags::None && Textures.Warnings.IsEmpty());
    }

    TEST_SECTION(TEXT("Placement: a second coordinate set scaled and moved by place2d, a base colour mixed half with black, a clamped texture, emission"));
    {
        FMaterialXTestTextures Textures;
        FImportMaterial Material;
        FMaterialXCoordinates Coordinates;
        TEST_EXPECT(Convert(TEXT("PL_Placed"), Textures, Material, Coordinates));
        TEST_EXPECT(IsTexture(Textures, Material, EMaterialTexture::Diffuse, TEXT("textures/placed.png"), true) && IsNear(Material.Diffuse.X, 0.5f));
        TEST_EXPECT(Coordinates.Index == 1 && IsTransform(Coordinates, 0.5f, 0.0f, -0.25f, 0.0f, 0.5f, 0.0f));
        TEST_EXPECT(IsNear(Material.Roughness, 0.2f) && IsNear(Material.Metallic, 0.0f));
        TEST_EXPECT(Material.WrapU == EMaterialTextureWrap::Clamp && Material.WrapV == EMaterialTextureWrap::Repeat && Textures.Warnings.IsEmpty());

        // standard_surface's emission of 1 with its emission_color's default of white
        TEST_EXPECT(IsNear(Material.EmissiveColor.Y, 1.0f) && IsNear(Material.EmissiveIntensity, 1.0f) && Material.Textures[EMaterialTexture::Emissive] < 0);
    }

    TEST_SECTION(TEXT("Inputs that don't come down to a texture or a constant keep their defaults, with a warning naming the node"));
    {
        FMaterialXTestTextures Textures;
        FImportMaterial Material;
        FMaterialXCoordinates Coordinates;
        TEST_EXPECT(Convert(TEXT("UN_Unreduced"), Textures, Material, Coordinates));
        TEST_EXPECT(IsNear(Material.Diffuse.X, 0.8f) && Material.Textures[EMaterialTexture::Diffuse] < 0 && Textures.HasWarning(TEXT("un_noise (noise2d)")));
        TEST_EXPECT(IsNear(Material.Roughness, 0.2f) && Material.Textures[EMaterialTexture::Roughness] < 0 && Textures.HasWarning(TEXT("un_product (multiply), which combines two textures")));
        TEST_EXPECT(IsNear(Material.Metallic, 0.25f) && Textures.Warnings.Size() == 2);

        FMaterialXTestTextures NoShaderTextures;
        FImportMaterial NoShader;
        TEST_EXPECT(Convert(TEXT("NO_Shader"), NoShaderTextures, NoShader, Coordinates) && IsNear(NoShader.Diffuse.X, 0.18f));
        TEST_EXPECT(NoShaderTextures.HasWarning(TEXT("'NO_Shader' has no surface shader")));

        FMaterialXTestTextures UnknownTextures;
        FImportMaterial Unknown;
        TEST_EXPECT(Convert(TEXT("SF_Unknown"), UnknownTextures, Unknown, Coordinates) && IsNear(Unknown.Diffuse.X, 0.18f));
        TEST_EXPECT(UnknownTextures.HasWarning(TEXT("is a surface surface, which the import doesn't read")));
    }

    TEST_SECTION(TEXT("Lobes the engine's materials lack, turned on or connected, are said in one warning, those left at 0 not; an alpha mode fed through a node is said"));
    {
        const char* Text =
            "<materialx version=\"1.39\">"
            "<standard_surface name=\"LB_Shader\" type=\"surfaceshader\"><input name=\"coat\" type=\"float\" value=\"1\"/><input name=\"sheen\" type=\"float\" value=\"0\"/>"
            "<input name=\"subsurface\" type=\"float\" nodename=\"LB_Mask\"/></standard_surface>"
            "<image name=\"LB_Mask\" type=\"float\"><input name=\"file\" type=\"filename\" value=\"mask.png\"/></image>"
            "<surfacematerial name=\"LB_Lobes\" type=\"material\"><input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"LB_Shader\"/></surfacematerial>"
            "<gltf_pbr name=\"AM_Shader\" type=\"surfaceshader\"><input name=\"alpha_mode\" type=\"integer\" nodename=\"AM_Mode\"/></gltf_pbr>"
            "<geompropvalue name=\"AM_Mode\" type=\"integer\"><input name=\"geomprop\" type=\"string\" value=\"mode\"/></geompropvalue>"
            "<surfacematerial name=\"AM_Moded\" type=\"material\"><input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"AM_Shader\"/></surfacematerial>"
            "</materialx>";
        FMaterialXDocument Said;
        TEST_EXPECT(FMaterialXDocument::Read(reinterpret_cast<const uint8*>(Text), std::strlen(Text), TArray<FString>(), Said, Error));
        Said.SetDataLibrary(Library);

        FMaterialXCoordinates Coordinates;
        for (const CHAR_T* Name : { TEXT("LB_Lobes"), TEXT("AM_Moded") })
        {
            FMaterialXTestTextures      Textures;
            FImportMaterial             Material;
            FMaterialXMaterialConverter Converter(Textures);
            const FMaterialXElement*    Node = Said.GetRoot().GetChild(Name);
            TEST_EXPECT(Node && Converter.Convert(*Node, Material, Coordinates));
            if (FString(Name) == TEXT("LB_Lobes"))
            {
                TEST_EXPECT(Textures.HasWarning(TEXT("'LB_Lobes' sets coat, subsurface, which the import leaves out")) && !Textures.HasWarning(TEXT("sheen")));
            }
            else
            {
                TEST_EXPECT(Textures.HasWarning(TEXT("'AM_Moded' feeds its alpha_mode through a node, which the import reads as opaque")));
            }
        }
    }

    TEST_SECTION(TEXT("disney_principled, an unlit surface read as a lit one of its colour, and the geometry's normal for a normal"));
    {
        FMaterialXTestTextures Textures;
        FImportMaterial Material;
        FMaterialXCoordinates Coordinates;
        TEST_EXPECT(Convert(TEXT("DP_Disney"), Textures, Material, Coordinates) && Textures.Warnings.IsEmpty());
        TEST_EXPECT(IsNear(Material.Diffuse.X, 0.5f) && IsNear(Material.Diffuse.Y, 0.25f) && IsNear(Material.Diffuse.Z, 0.125f));
        TEST_EXPECT(IsNear(Material.Metallic, 1.0f) && IsNear(Material.Roughness, 0.5f));

        FMaterialXTestTextures UnlitTextures;
        FImportMaterial Unlit;
        TEST_EXPECT(Convert(TEXT("UL_Unlit"), UnlitTextures, Unlit, Coordinates) && UnlitTextures.HasWarning(TEXT("'UL_Unlit' is unlit")) && UnlitTextures.Warnings.Size() == 1);
        TEST_EXPECT(IsTexture(UnlitTextures, Unlit, EMaterialTexture::Diffuse, TEXT("textures/unlit.png"), false) && IsNear(Unlit.Diffuse.X, 2.0f));
        TEST_EXPECT(IsNear(Unlit.Roughness, 1.0f) && IsNear(Unlit.Metallic, 0.0f));

        FMaterialXTestTextures GeometricTextures;
        FImportMaterial Geometric;
        TEST_EXPECT(Convert(TEXT("GN_Geometric"), GeometricTextures, Geometric, Coordinates) && GeometricTextures.Warnings.IsEmpty());
        TEST_EXPECT(Geometric.Textures[EMaterialTexture::Normal] < 0);
    }

    TEST_SECTION(TEXT("A .mtlx file imported on its own: each material with the textures it reads, found beside the file, and no geometry"));
    {
        const FString Fixtures = Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/MaterialX");
        FMaterialXImporter Importer;
        FImportScene Scene;
        TEST_EXPECT(Importer.MatchExtenstion(FStringView(TEXT("Sample.MTLX"))) && !Importer.MatchExtenstion(FStringView(TEXT("sample.mtl"))));
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixtures + TEXT("/materials.mtlx")), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(Scene.Materials.Size() == 11 && Scene.Nodes.IsEmpty() && Scene.Meshes.IsEmpty() && Scene.Materials[0].Name == TEXT("SS_Textured"));
        const int32 Albedo = Scene.Materials[0].Textures[EMaterialTexture::Diffuse];
        TEST_EXPECT(Albedo >= 0 && Scene.Textures[Albedo].SourcePath == File::NormalizePath(Fixtures + TEXT("/textures/albedo.png")) && !Scene.Textures[Albedo].bLinear);
        TEST_EXPECT(HasSceneWarning(Scene, TEXT("'PL_Placed' reads its textures through another texture coordinate set")));
        TEST_EXPECT(HasSceneWarning(Scene, TEXT("'OP_Tiled' reads its textures through another texture coordinate set")));
        TEST_EXPECT(!HasSceneWarning(Scene, TEXT("'USD_Preview' reads its textures through")));

        FImportScene LibraryScene;
        TEST_EXPECT(!Importer.ImportFromFile(FStringView(Fixtures + TEXT("/queries_library.mtlx")), EMeshImportFlags::Default, LibraryScene, Error));
        TEST_EXPECT(Error == TEXT("it has no materials or surface shaders"));
    }

    TEST_SECTION(TEXT("MaterialX networks in USD: the mtlx surface before the universal one, shaders by their node definition ids, a placed st"));
    {
        FUSDImporter Importer;
        FImportScene Scene;
        const FString Fixture = Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/USD/materialx_network.usda");
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixture), EMeshImportFlags::Default, Scene, Error));

        const int32 Brick = FindSceneMaterial(Scene, TEXT("Brick"));
        TEST_EXPECT(Brick >= 0);
        if (Brick >= 0)
        {
            const FImportMaterial& Material = Scene.Materials[Brick];
            const int32 Color = Material.Textures[EMaterialTexture::Diffuse];
            const int32 Metal = Material.Textures[EMaterialTexture::Metallic];
            TEST_EXPECT(Color >= 0 && Scene.Textures[Color].SourcePath.EndsWith(TEXT("USD/textures/brick.png")) && !Scene.Textures[Color].bLinear);
            TEST_EXPECT(Metal >= 0 && Scene.Textures[Metal].SourcePath.EndsWith(TEXT("USD/textures/brick_orm.png")) && Scene.Textures[Metal].bLinear);
            TEST_EXPECT(IsRoute(Material, EMaterialScalar::Metallic, EMaterialTexture::Metallic, ETextureChannel::B) && IsNear(Material.Roughness, 0.35f));
            TEST_EXPECT(IsNear(Material.Diffuse.X, 1.0f) && HasSceneWarning(Scene, TEXT("'Brick' reads its textures through different texture coordinates")));
        }

        // The base colour's place2d halves its scale, so st is read doubled; the importer flips v
        bool bDoubled = false;
        for (const FMeshData& Mesh : Scene.Meshes)
        {
            for (const FSourceVertex& Vertex : Mesh.Vertices)
            {
                bDoubled = bDoubled || (IsNear(Vertex.TexCoord.X, 2.0f) && IsNear(Vertex.TexCoord.Y, -1.0f));
            }
        }

        TEST_EXPECT(bDoubled);

        const int32 Both = FindSceneMaterial(Scene, TEXT("Both"));
        TEST_EXPECT(Both >= 0 && IsNear(Scene.Materials[Both].Diffuse.Y, 1.0f) && IsNear(Scene.Materials[Both].Diffuse.X, 0.0f));
        TEST_EXPECT(Both >= 0 && IsNear(Scene.Materials[Both].Roughness, 0.6f) && IsNear(Scene.Materials[Both].Metallic, 0.0f));

        const int32 Universal = FindSceneMaterial(Scene, TEXT("Universal"));
        TEST_EXPECT(Universal >= 0 && IsNear(Scene.Materials[Universal].Diffuse.Z, 1.0f) && IsNear(Scene.Materials[Universal].Roughness, 0.3f));

        const int32 Unknown = FindSceneMaterial(Scene, TEXT("Unknown"));
        TEST_EXPECT(Unknown >= 0 && IsNear(Scene.Materials[Unknown].Diffuse.X, 0.8f));
        TEST_EXPECT(HasSceneWarning(Scene, TEXT("'Unknown' reads ND_my_custom_thing from /World/Materials/Unknown/Custom, which isn't a MaterialX node definition")));
    }

    TEST_SECTION(TEXT("A .mtlx file a stage references, read as a layer as usdMtlx reads one, its materials bound and converted"));
    {
        FUSDImporter Importer;
        FImportScene Scene;
        const FString Fixture = Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/USD/materialx_reference.usda");
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixture), EMeshImportFlags::Default, Scene, Error));

        const int32 Wood = FindSceneMaterial(Scene, TEXT("M_Wood"));
        TEST_EXPECT(Wood >= 0);
        if (Wood >= 0)
        {
            const FImportMaterial& Material = Scene.Materials[Wood];
            const int32 Color = Material.Textures[EMaterialTexture::Diffuse];
            const int32 Rough = Material.Textures[EMaterialTexture::Roughness];
            TEST_EXPECT(Color >= 0 && Scene.Textures[Color].SourcePath.EndsWith(TEXT("textures/wood_color.png")) && !Scene.Textures[Color].bLinear);
            TEST_EXPECT(Rough >= 0 && Scene.Textures[Rough].SourcePath.EndsWith(TEXT("textures/wood_rough.png")) && Scene.Textures[Rough].bLinear);
            TEST_EXPECT(IsRoute(Material, EMaterialScalar::Roughness, EMaterialTexture::Roughness, ETextureChannel::R) && IsNear(Material.Metallic, 0.1f));
            // Its colour clamps along u and its roughness repeats: the material takes its base colour's, saying so
            TEST_EXPECT(Material.WrapU == EMaterialTextureWrap::Clamp && Material.WrapV == EMaterialTextureWrap::Repeat);
            TEST_EXPECT(HasSceneWarning(Scene, TEXT("'M_Wood' wraps its textures in more than one way")));
        }

        const int32 Gltf = FindSceneMaterial(Scene, TEXT("M_Gltf"));
        TEST_EXPECT(Gltf >= 0 && IsNear(Scene.Materials[Gltf].Diffuse.X, 0.5f) && IsNear(Scene.Materials[Gltf].Metallic, 1.0f) && IsNear(Scene.Materials[Gltf].Roughness, 1.0f));
        TEST_EXPECT(Scene.Meshes.Size() == 2);
    }

    TEST_SECTION(TEXT("Imported as assets: a material and its texture, no mesh, the included library a companion file"));
    {
        const FString Root = File::MakeAbsolute(TEXT("MaterialXMaterialsTests.Scratch"));
        File::DeleteDirectoryTree(Root);
        TEST_EXPECT(WriteMaterialXPng(Root + TEXT("/Source/maps/Wood_BaseColor.png")));
        TEST_EXPECT(WriteMaterialXFile(Root + TEXT("/Source/shared.mtlx"), TEXT("<materialx version=\"1.39\"><constant name=\"unused\" type=\"float\"/></materialx>\n")));
        TEST_EXPECT(WriteMaterialXFile(Root + TEXT("/Source/wood.mtlx"), TEXT("<materialx version=\"1.39\">\n")
            TEXT("  <xi:include href=\"shared.mtlx\"/>\n")
            TEXT("  <image name=\"color\" type=\"color3\"><input name=\"file\" type=\"filename\" value=\"maps/Wood_BaseColor.png\" colorspace=\"srgb_texture\"/></image>\n")
            TEXT("  <standard_surface name=\"Shader\" type=\"surfaceshader\"><input name=\"base_color\" type=\"color3\" nodename=\"color\"/>")
            TEXT("<input name=\"metalness\" type=\"float\" value=\"0.5\"/></standard_surface>\n")
            TEXT("  <surfacematerial name=\"Wood\" type=\"material\"><input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"Shader\"/></surfacematerial>\n")
            TEXT("</materialx>\n")));

        const FString Content = Root + TEXT("/Game/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(ModelFactory);

        const FAssetImportResult Result = AssetImporter.ImportFile(Root + TEXT("/Source/wood.mtlx"), TEXT("/Project/Wood"));
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.WrittenAssets.Size() == 2);
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Wood/Materials/Wood.dxrmaterial"))));

        FMaterialAssetData Wood;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Wood/Materials/Wood.dxrmaterial"), Wood, Error));
        TEST_EXPECT(Wood.Textures[EMaterialTextureSlot::BaseColor].IsSet() && IsNear(Wood.Info.Metallic, 0.5f) && IsNear(Wood.Info.Roughness, 0.2f));

        TArray<FString> Companions;
        ModelFactory->GetCompanionFiles(Root + TEXT("/Source/wood.mtlx"), Companions);
        TEST_EXPECT(Companions.Contains(File::NormalizePath(Root + TEXT("/Source/shared.mtlx"))) && Companions.Contains(File::NormalizePath(Root + TEXT("/Source/maps/Wood_BaseColor.png"))));
        File::DeleteDirectoryTree(Root);
    }

    TEST_END();
}
