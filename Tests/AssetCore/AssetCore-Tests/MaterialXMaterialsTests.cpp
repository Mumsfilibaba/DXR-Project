#include "MaterialXMaterialsTests.h"

#include <AssetCore/AssetImporter.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/ModelImporters/MaterialXImporter.h>
#include <AssetCore/ModelImporters/MaterialXMaterials.h>
#include <AssetCore/ModelImporters/USDImporter.h>
#include <Core/Containers/StringConversion.h>
#include <Core/Filesystem/File.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatPNG/PNG.h>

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
    FString Error;
    return PNG::WriteFile(Filename, FImageView(Pixels.Data(), 4, 4), Error);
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

// Converts the material or surface shader M of a document's elements
static bool ConvertText(const FString& Elements, FMaterialXTestTextures& Textures, FImportMaterial& Material)
{
    FMaterialXDocument Document;
    FString            Error;
    const FString      Source = FString(TEXT("<materialx version=\"1.39\">")) + Elements + TEXT("</materialx>");
    const TStringConversion<ANSICHAR, CHAR_T> Text = StringCast<ANSICHAR>(*Source);
    if (!FMaterialXDocument::Read(reinterpret_cast<const uint8*>(Text.Get()), static_cast<uint64>(Text.Length()), TArray<FString>(), Document, Error))
    {
        LOG_ERROR("The document can't be read: %s", *Error);
        return false;
    }

    Document.SetDataLibrary(FMaterialXMaterialConverter::GetStandardLibrary());
    const FMaterialXElement* Node = Document.GetRoot().GetChild(TEXT("M"));
    if (Node)
    {
        FMaterialXCoordinates       Coordinates;
        FMaterialXMaterialConverter Converter(Textures);
        Converter.Convert(*Node, Material, Coordinates);
    }

    return Node != nullptr;
}

static bool IsColor(const FVector3& Color, float R, float G, float B)
{
    return IsNear(Color.X, R) && IsNear(Color.Y, G) && IsNear(Color.Z, B);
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
    if (!FMaterialXDocument::ReadFile(Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/MaterialX/materials.mtlx"), TArray<FString>(), Document, Error))
    {
        LOG_ERROR("materials.mtlx can't be read: %s", *Error);
        return false;
    }
    Document.SetDataLibrary(Library);

    const auto Convert = [&Document](const CHAR_T* Name, FMaterialXTestTextures& Textures, FImportMaterial& Material, FMaterialXCoordinates& Coordinates)
    {
        const FMaterialXElement* Node = Document.GetRoot().GetChild(Name);
        FMaterialXMaterialConverter Converter(Textures);
        if (Node)
        {
            Converter.Convert(*Node, Material, Coordinates);
        }

        return Node != nullptr;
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
            TEST_EXPECT(Node != nullptr);
            if (!Node)
            {
                continue;
            }

            Converter.Convert(*Node, Material, Coordinates);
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

    TEST_SECTION(TEXT("A node many read is followed once, so a graph that doubles at each step ends at once, as does one that reads itself, or is made of ever more nodes"));
    {
        // Each of 40 nodes adds the one before to itself: 2^-41 doubled 40 times is a half
        FString Chain = TEXT("<constant name=\"n0\" type=\"float\"><input name=\"value\" type=\"float\" value=\"4.547473508864641e-13\"/></constant>");
        for (int32 Index = 1; Index <= 40; ++Index)
        {
            Chain += FString::Printf(TEXT("<add name=\"n%d\" type=\"float\"><input name=\"in1\" type=\"float\" nodename=\"n%d\"/><input name=\"in2\" type=\"float\" nodename=\"n%d\"/></add>"), Index, Index - 1, Index - 1);
        }

        FMaterialXTestTextures ChainTextures;
        FImportMaterial        ChainMaterial;
        TEST_EXPECT(ConvertText(Chain + TEXT("<standard_surface name=\"M\" type=\"surfaceshader\"><input name=\"specular_roughness\" type=\"float\" nodename=\"n40\"/></standard_surface>"), ChainTextures, ChainMaterial));
        TEST_EXPECT(IsNear(ChainMaterial.Roughness, 0.5f) && ChainTextures.Warnings.IsEmpty());

        FMaterialXTestTextures CycleTextures;
        FImportMaterial        CycleMaterial;
        TEST_EXPECT(ConvertText(TEXT("<add name=\"a\" type=\"float\"><input name=\"in1\" type=\"float\" nodename=\"a\"/><input name=\"in2\" type=\"float\" nodename=\"a\"/></add>"
                                     "<standard_surface name=\"M\" type=\"surfaceshader\"><input name=\"specular_roughness\" type=\"float\" nodename=\"a\"/></standard_surface>"), CycleTextures, CycleMaterial));
        TEST_EXPECT(IsNear(CycleMaterial.Roughness, 0.2f) && CycleTextures.HasWarning(TEXT("a (add), which reads its own output")));

        // Nodes the document defines itself, each implemented by two of the one before, are as many as 2^20 when followed
        FString Defined = TEXT("<nodedef name=\"ND_d0\" node=\"d0\"><input name=\"in\" type=\"float\" value=\"1\"/><output name=\"out\" type=\"float\"/></nodedef>"
                               "<nodegraph name=\"NG_d0\" nodedef=\"ND_d0\"><dot name=\"s\" type=\"float\"><input name=\"in\" type=\"float\" interfacename=\"in\"/></dot><output name=\"out\" type=\"float\" nodename=\"s\"/></nodegraph>");
        for (int32 Index = 1; Index <= 20; ++Index)
        {
            Defined += FString::Printf(TEXT("<nodedef name=\"ND_d%d\" node=\"d%d\"><input name=\"in\" type=\"float\" value=\"1\"/><output name=\"out\" type=\"float\"/></nodedef>"
                                            "<nodegraph name=\"NG_d%d\" nodedef=\"ND_d%d\"><d%d name=\"a\" type=\"float\"/><d%d name=\"b\" type=\"float\"/>"
                                            "<add name=\"s\" type=\"float\"><input name=\"in1\" type=\"float\" nodename=\"a\"/><input name=\"in2\" type=\"float\" nodename=\"b\"/></add>"
                                            "<output name=\"out\" type=\"float\" nodename=\"s\"/></nodegraph>"), Index, Index, Index, Index, Index - 1, Index - 1);
        }

        FMaterialXTestTextures DefinedTextures;
        FImportMaterial        DefinedMaterial;
        TEST_EXPECT(ConvertText(Defined + TEXT("<d3 name=\"r\" type=\"float\"/><d20 name=\"m\" type=\"float\"/><standard_surface name=\"M\" type=\"surfaceshader\">"
                                               "<input name=\"specular_roughness\" type=\"float\" nodename=\"r\"/><input name=\"metalness\" type=\"float\" nodename=\"m\"/></standard_surface>"), DefinedTextures, DefinedMaterial));
        TEST_EXPECT(IsNear(DefinedMaterial.Roughness, 8.0f) && IsNear(DefinedMaterial.Metallic, 0.0f));
        TEST_EXPECT(DefinedTextures.Warnings.Size() == 1 && DefinedTextures.HasWarning(TEXT("where the graph has too many nodes")));
    }

    TEST_SECTION(TEXT("A constant colour is converted from its space to linear Rec. 709, by its own attribute, an ancestor's or a conversion node; one in a space not known is said"));
    {
        const auto ReadBase = [](const FString& Input, FVector3& OutColor, FMaterialXTestTextures& OutTextures, const FString& Nodes = FString())
        {
            FImportMaterial Material;
            const bool bConverted = ConvertText(Nodes + TEXT("<standard_surface name=\"M\" type=\"surfaceshader\">") + Input + TEXT("</standard_surface>"), OutTextures, Material);
            OutColor = Material.Diffuse;
            return bConverted;
        };

        FVector3 Color;
        FMaterialXTestTextures Textures;
        TEST_EXPECT(ReadBase(TEXT("<input name=\"base_color\" type=\"color3\" value=\"0.5, 0.02, 1\" colorspace=\"srgb_texture\"/>"), Color, Textures) && IsColor(Color, 0.2140411f, 0.0015480f, 1.0f));
        TEST_EXPECT(ReadBase(TEXT("<input name=\"base_color\" type=\"color3\" value=\"0.5, 0.25, 1\" colorspace=\"lin_rec709\"/>"), Color, Textures) && IsColor(Color, 0.5f, 0.25f, 1.0f));
        TEST_EXPECT(ReadBase(TEXT("<input name=\"base_color\" type=\"color3\" value=\"0.5, 0.25, 1\" colorspace=\"g22_rec709\"/>"), Color, Textures) && IsColor(Color, 0.2176376f, 0.0473661f, 1.0f));
        TEST_EXPECT(ReadBase(TEXT("<input name=\"base_color\" type=\"color3\" value=\"1, 0, 0\" colorspace=\"acescg\"/>"), Color, Textures) && IsColor(Color, 1.7050510f, -0.1302564f, -0.0240034f));
        TEST_EXPECT(ReadBase(TEXT("<input name=\"base_color\" type=\"color3\" value=\"0, 0.5, 0\" colorspace=\"srgb_displayp3\"/>"), Color, Textures) && IsColor(Color, -0.0481442f, 0.2230435f, -0.0168339f));
        TEST_EXPECT(Textures.Warnings.IsEmpty());

        // On the node, on the graph the node is in, and through a conversion node; a vector isn't a colour
        const FString Connected = TEXT("<input name=\"base_color\" type=\"color3\" nodename=\"c\"/>");
        TEST_EXPECT(ReadBase(Connected, Color, Textures, TEXT("<constant name=\"c\" type=\"color3\" colorspace=\"srgb_texture\"><input name=\"value\" type=\"color3\" value=\"0.5, 0.5, 0.5\"/></constant>")) && IsColor(Color, 0.2140411f, 0.2140411f, 0.2140411f));
        TEST_EXPECT(ReadBase(TEXT("<input name=\"base_color\" type=\"color3\" nodegraph=\"g\" output=\"out\"/>"), Color, Textures,
                             TEXT("<nodegraph name=\"g\" colorspace=\"srgb_texture\"><constant name=\"c\" type=\"color3\"><input name=\"value\" type=\"color3\" value=\"0.5, 0.5, 0.5\"/></constant>"
                                  "<output name=\"out\" type=\"color3\" nodename=\"c\"/></nodegraph>")) && IsColor(Color, 0.2140411f, 0.2140411f, 0.2140411f));
        TEST_EXPECT(ReadBase(Connected, Color, Textures, TEXT("<constant name=\"a\" type=\"color4\" colorspace=\"srgb_texture\"><input name=\"value\" type=\"color4\" value=\"0.5, 0.02, 1, 0.5\"/></constant>"
                                                              "<convert name=\"c\" type=\"color3\"><input name=\"in\" type=\"color4\" nodename=\"a\"/></convert>")) && IsColor(Color, 0.2140411f, 0.0015480f, 1.0f));
        TEST_EXPECT(ReadBase(Connected, Color, Textures, TEXT("<srgb_texture_to_lin_rec709 name=\"c\" type=\"color3\"><input name=\"in\" type=\"color3\" value=\"0.5, 0.5, 0.5\"/></srgb_texture_to_lin_rec709>")) && IsColor(Color, 0.2140411f, 0.2140411f, 0.2140411f));
        TEST_EXPECT(Textures.Warnings.IsEmpty());

        TEST_EXPECT(ReadBase(TEXT("<input name=\"base_color\" type=\"color3\" value=\"0.5, 0.25, 1\" colorspace=\"lin_camera\"/>"), Color, Textures) && IsColor(Color, 0.5f, 0.25f, 1.0f));
        TEST_EXPECT(Textures.Warnings.Size() == 1 && Textures.HasWarning(TEXT("'M' has a colour in lin_camera, which the import reads with Rec. 709 primaries")));

        FMaterialXTestTextures EmissiveTextures;
        FImportMaterial        Emissive;
        TEST_EXPECT(ConvertText(TEXT("<standard_surface name=\"M\" type=\"surfaceshader\"><input name=\"emission\" type=\"float\" value=\"2\"/>"
                                     "<input name=\"emission_color\" type=\"color3\" value=\"0.5, 0.5, 0.5\" colorspace=\"srgb_texture\"/></standard_surface>"), EmissiveTextures, Emissive));
        TEST_EXPECT(IsColor(Emissive.EmissiveColor, 0.2140411f, 0.2140411f, 0.2140411f) && Emissive.EmissiveIntensity == 2.0f && EmissiveTextures.Warnings.IsEmpty());
    }

    TEST_SECTION(TEXT("An inverted opacity texture is routed inverted, a normal map keeps its scale and turned over green, and an index of refraction is read without transmission"));
    {
        const FString Mask = TEXT("<image name=\"mask\" type=\"float\"><input name=\"file\" type=\"filename\" value=\"mask.png\"/></image>");
        FMaterialXTestTextures Textures;
        FImportMaterial        Material;
        TEST_EXPECT(ConvertText(Mask + TEXT("<invert name=\"i\" type=\"float\"><input name=\"in\" type=\"float\" nodename=\"mask\"/></invert>"
                                            "<open_pbr_surface name=\"M\" type=\"surfaceshader\"><input name=\"geometry_opacity\" type=\"float\" nodename=\"i\"/></open_pbr_surface>"), Textures, Material));
        TEST_EXPECT(Material.Opacity == 1.0f && Material.bAlphaBlend && IsRoute(Material, EMaterialScalar::Opacity, EMaterialTexture::AlphaMask, ETextureChannel::R, true) && Textures.Warnings.IsEmpty());

        // One of the base colour's alpha, and a half of it taken from one, whose rest is left out
        FMaterialXTestTextures AlphaTextures;
        FImportMaterial        Alpha;
        TEST_EXPECT(ConvertText(TEXT("<image name=\"base\" type=\"color4\"><input name=\"file\" type=\"filename\" value=\"base.png\"/></image>"
                                     "<separate4 name=\"s\" type=\"multioutput\"><input name=\"in\" type=\"color4\" nodename=\"base\"/></separate4>"
                                     "<combine3 name=\"c\" type=\"color3\"><input name=\"in1\" type=\"float\" nodename=\"s\" output=\"outr\"/><input name=\"in2\" type=\"float\" nodename=\"s\" output=\"outg\"/>"
                                     "<input name=\"in3\" type=\"float\" nodename=\"s\" output=\"outb\"/></combine3>"
                                     "<multiply name=\"h\" type=\"float\"><input name=\"in1\" type=\"float\" nodename=\"s\" output=\"outa\"/><input name=\"in2\" type=\"float\" value=\"0.5\"/></multiply>"
                                     "<invert name=\"i\" type=\"float\"><input name=\"in\" type=\"float\" nodename=\"h\"/></invert>"
                                     "<open_pbr_surface name=\"M\" type=\"surfaceshader\"><input name=\"base_color\" type=\"color3\" nodename=\"c\"/>"
                                     "<input name=\"geometry_opacity\" type=\"float\" nodename=\"i\"/></open_pbr_surface>"), AlphaTextures, Alpha));
        TEST_EXPECT(Alpha.Opacity == 0.5f && IsRoute(Alpha, EMaterialScalar::Opacity, EMaterialTexture::Diffuse, ETextureChannel::A, true) && Alpha.Textures[EMaterialTexture::AlphaMask] < 0);
        TEST_EXPECT(AlphaTextures.Warnings.Size() == 1 && AlphaTextures.HasWarning(TEXT("'M' offsets its geometry_opacity texture, which the import leaves out")));

        const FString NormalImage = TEXT("<image name=\"n\" type=\"vector3\"><input name=\"file\" type=\"filename\" value=\"normal.png\"/></image>");
        const FString NormalShader = TEXT("<standard_surface name=\"M\" type=\"surfaceshader\"><input name=\"normal\" type=\"vector3\" nodename=\"m\"/></standard_surface>");
        FMaterialXTestTextures ScaledTextures;
        FImportMaterial        Scaled;
        TEST_EXPECT(ConvertText(NormalImage + NormalShader + TEXT("<normalmap name=\"m\" type=\"vector3\"><input name=\"in\" type=\"vector3\" nodename=\"n\"/><input name=\"scale\" type=\"float\" value=\"0.5\"/></normalmap>"), ScaledTextures, Scaled));
        TEST_EXPECT(Scaled.NormalScale == 0.5f && Scaled.Textures[EMaterialTexture::Normal] >= 0 && IsEnumFlagSet(Scaled.MaterialFlags, EMaterialFlags::NormalMapPositiveY) && ScaledTextures.Warnings.IsEmpty());

        FMaterialXTestTextures UnevenTextures;
        FImportMaterial        Uneven;
        TEST_EXPECT(ConvertText(NormalImage + NormalShader + TEXT("<normalmap name=\"m\" type=\"vector3\"><input name=\"in\" type=\"vector3\" nodename=\"n\"/><input name=\"scale\" type=\"vector2\" value=\"0.5, 1\"/></normalmap>"), UnevenTextures, Uneven));
        TEST_EXPECT(Uneven.NormalScale == 0.5f && UnevenTextures.Warnings.Size() == 1 && UnevenTextures.HasWarning(TEXT("scales its normal map or reads its channels unusually")));

        // Green taken from one, before a normal map node and in UsdPreviewSurface's reading of a DirectX map
        FMaterialXTestTextures DownTextures;
        FImportMaterial        Down;
        TEST_EXPECT(ConvertText(NormalImage + NormalShader + TEXT("<separate3 name=\"s\" type=\"multioutput\"><input name=\"in\" type=\"vector3\" nodename=\"n\"/></separate3>"
                                     "<invert name=\"i\" type=\"float\"><input name=\"in\" type=\"float\" nodename=\"s\" output=\"outy\"/></invert>"
                                     "<combine3 name=\"c\" type=\"vector3\"><input name=\"in1\" type=\"float\" nodename=\"s\" output=\"outx\"/><input name=\"in2\" type=\"float\" nodename=\"i\"/>"
                                     "<input name=\"in3\" type=\"float\" nodename=\"s\" output=\"outz\"/></combine3>"
                                     "<normalmap name=\"m\" type=\"vector3\"><input name=\"in\" type=\"vector3\" nodename=\"c\"/></normalmap>"), DownTextures, Down));
        TEST_EXPECT(!IsEnumFlagSet(Down.MaterialFlags, EMaterialFlags::NormalMapPositiveY) && Down.NormalScale == 1.0f && Down.Textures[EMaterialTexture::Normal] >= 0 && DownTextures.Warnings.IsEmpty());

        const auto ReadPreview = [](const CHAR_T* Scale, const CHAR_T* Bias, FMaterialXTestTextures& OutTextures, FImportMaterial& OutMaterial)
        {
            return ConvertText(FString::Printf(TEXT("<UsdUVTexture name=\"t\" type=\"multioutput\"><input name=\"file\" type=\"filename\" value=\"normal.png\"/>"
                                                    "<input name=\"scale\" type=\"color4\" value=\"%s\"/><input name=\"bias\" type=\"color4\" value=\"%s\"/></UsdUVTexture>"
                                                    "<UsdPreviewSurface name=\"M\" type=\"surfaceshader\"><input name=\"normal\" type=\"vector3\" nodename=\"t\" output=\"rgb\"/>"
                                                    "<input name=\"ior\" type=\"float\" value=\"1.33\"/></UsdPreviewSurface>"), Scale, Bias), OutTextures, OutMaterial);
        };

        FMaterialXTestTextures PreviewTextures;
        FImportMaterial        Preview;
        TEST_EXPECT(ReadPreview(TEXT("2, -2, 2, 1"), TEXT("-1, 1, -1, 0"), PreviewTextures, Preview) && PreviewTextures.Warnings.IsEmpty());
        TEST_EXPECT(!IsEnumFlagSet(Preview.MaterialFlags, EMaterialFlags::NormalMapPositiveY) && IsNear(Preview.IndexOfRefraction, 1.33f));

        // Its constant opacity is light passing through, unless its threshold cuts it out
        FMaterialXTestTextures ClearTextures;
        FImportMaterial        Clear;
        TEST_EXPECT(ConvertText(TEXT("<UsdPreviewSurface name=\"M\" type=\"surfaceshader\"><input name=\"opacity\" type=\"float\" value=\"0.25\"/></UsdPreviewSurface>"), ClearTextures, Clear));
        TEST_EXPECT(IsNear(Clear.Transmission, 0.75f) && IsNear(Clear.Opacity, 1.0f) && !Clear.bAlphaBlend && !IsEnumFlagSet(Clear.MaterialFlags, EMaterialFlags::EnableAlpha));

        FMaterialXTestTextures CutTextures;
        FImportMaterial        Cut;
        TEST_EXPECT(ConvertText(TEXT("<UsdPreviewSurface name=\"M\" type=\"surfaceshader\"><input name=\"opacity\" type=\"float\" value=\"0.25\"/><input name=\"opacityThreshold\" type=\"float\" value=\"0.5\"/></UsdPreviewSurface>"), CutTextures, Cut));
        TEST_EXPECT(Cut.Transmission == 0.0f && IsNear(Cut.Opacity, 0.25f) && IsEnumFlagSet(Cut.MaterialFlags, EMaterialFlags::EnableAlpha));

        FMaterialXTestTextures OddTextures;
        FImportMaterial        Odd;
        TEST_EXPECT(ReadPreview(TEXT("-2, 2, 2, 1"), TEXT("1, -1, -1, 0"), OddTextures, Odd) && OddTextures.HasWarning(TEXT("scales its normal map or reads its channels unusually")));
        TEST_EXPECT(IsEnumFlagSet(Odd.MaterialFlags, EMaterialFlags::NormalMapPositiveY));
    }

    TEST_SECTION(TEXT("A transmission texture leaves a blended surface its opacity texture, and a scaled, offset or constant displacement is said"));
    {
        const FString Images = TEXT("<image name=\"mask\" type=\"color3\"><input name=\"file\" type=\"filename\" value=\"mask.png\"/></image>"
                                    "<image name=\"glass\" type=\"float\"><input name=\"file\" type=\"filename\" value=\"glass.png\"/></image>");
        FMaterialXTestTextures BothTextures;
        FImportMaterial        Both;
        TEST_EXPECT(ConvertText(Images + TEXT("<standard_surface name=\"M\" type=\"surfaceshader\"><input name=\"opacity\" type=\"color3\" nodename=\"mask\"/><input name=\"transmission\" type=\"float\" nodename=\"glass\"/></standard_surface>"), BothTextures, Both));
        TEST_EXPECT(IsRoute(Both, EMaterialScalar::Opacity, EMaterialTexture::AlphaMask, ETextureChannel::R) && Both.Textures[EMaterialTexture::Transmission] >= 0 && Both.Transmission == 1.0f && Both.bAlphaBlend);

        FMaterialXTestTextures GlassTextures;
        FImportMaterial        Glass;
        TEST_EXPECT(ConvertText(Images + TEXT("<standard_surface name=\"M\" type=\"surfaceshader\"><input name=\"transmission\" type=\"float\" nodename=\"glass\"/></standard_surface>"), GlassTextures, Glass));
        TEST_EXPECT(IsRoute(Glass, EMaterialScalar::Opacity, EMaterialTexture::Transmission, ETextureChannel::R, true) && !Glass.bAlphaBlend);

        const auto ReadDisplaced = [&Images](const CHAR_T* Inputs, FMaterialXTestTextures& OutTextures)
        {
            FImportMaterial Material;
            const bool bConverted = ConvertText(Images + TEXT("<standard_surface name=\"s\" type=\"surfaceshader\"/><multiply name=\"half\" type=\"float\"><input name=\"in1\" type=\"float\" nodename=\"glass\"/>"
                                                              "<input name=\"in2\" type=\"float\" value=\"0.5\"/></multiply><displacement name=\"d\" type=\"displacementshader\">") + Inputs +
                                                TEXT("</displacement><surfacematerial name=\"M\" type=\"material\"><input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\"/>"
                                                     "<input name=\"displacementshader\" type=\"displacementshader\" nodename=\"d\"/></surfacematerial>"), OutTextures, Material);
            return bConverted ? OutTextures.Warnings.Size() : -1;
        };

        const CHAR_T* const Said = TEXT("'M' scales or offsets its displacement, which the import leaves out");
        FMaterialXTestTextures Plain, Scaled, Halved, Raised;
        TEST_EXPECT(ReadDisplaced(TEXT("<input name=\"displacement\" type=\"float\" nodename=\"glass\"/>"), Plain) == 0 && Plain.Added.Size() == 1);
        TEST_EXPECT(ReadDisplaced(TEXT("<input name=\"displacement\" type=\"float\" nodename=\"glass\"/><input name=\"scale\" type=\"float\" value=\"0.1\"/>"), Scaled) == 1 && Scaled.HasWarning(Said));
        TEST_EXPECT(ReadDisplaced(TEXT("<input name=\"displacement\" type=\"float\" nodename=\"half\"/>"), Halved) == 1 && Halved.HasWarning(Said));
        TEST_EXPECT(ReadDisplaced(TEXT("<input name=\"displacement\" type=\"float\" value=\"0.2\"/>"), Raised) == 1 && Raised.HasWarning(Said));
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
        const FString Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/MaterialX");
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
        const FString Fixture = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD/materialx_network.usda");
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
        const FString Fixture = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/USD/materialx_reference.usda");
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
