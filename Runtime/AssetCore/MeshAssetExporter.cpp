#include "AssetCore/MeshAssetExporter.h"
#include "AssetCore/MaterialAsset.h"
#include "AssetCore/MeshAsset.h"
#include "AssetCore/TextureAssetExporter.h"
#include "AssetCore/VertexWelder.h"
#include "Core/Containers/Map.h"
#include "Core/Filesystem/File.h"
#include "Core/Math/Math.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Tasks/ParallelFor.h"
#include "FormatOBJ/OBJ.h"
#include "FormatPNG/PNG.h"

#include <cmath>

// What wrote the files, on their first line, by which the importer knows their normal maps are green-up
static constexpr const CHAR_T* WRITER_COMMENT = TEXT("DXR-Engine");

// The textures decoded and written at once, each holding its image in memory
static constexpr int32 TEXTURES_AT_ONCE = 4;

// A scalar of a material: its factor, times the channel of a texture where one is routed to it
struct FScalarInput
{
    bool IsSameAs(const FScalarInput& Other) const
    {
        return Channel == Other.Channel && bInvert == Other.bInvert && Factor == Other.Factor && Strength == Other.Strength;
    }

    // The value a texel gives, as the material's shader reads it
    float Evaluate(const float* Texel) const
    {
        const float Value = Texel[static_cast<int32>(Channel)];
        return (1.0f + ((bInvert ? 1.0f - Value : Value) - 1.0f) * Strength) * Factor;
    }

    FAssetRef       Texture;
    ETextureChannel Channel  = ETextureChannel::R;
    bool            bInvert  = false;
    float           Factor   = 1.0f;

    // How much of the texture's darkening counts, which occlusion alone has
    float           Strength = 1.0f;
};

enum class EExportedImage : uint8
{
    Color = 0,
    Normal,
    Scalar,
};

// A PNG made from a texture asset
struct FExportedImage
{
    bool IsSameAs(const FExportedImage& Other) const
    {
        return Content == Other.Content && Tint[0] == Other.Tint[0] && Tint[1] == Other.Tint[1] && Tint[2] == Other.Tint[2] && bAlpha == Other.bAlpha && Scalar.IsSameAs(Other.Scalar) && bFlipGreen == Other.bFlipGreen;
    }

    EExportedImage Content = EExportedImage::Color;

    // A colour's linear factors
    float          Tint[3] = { 1.0f, 1.0f, 1.0f };

    // A scalar's value, or a colour's alpha where it has one; a scalar with one has its value in both
    FScalarInput   Scalar;
    bool           bAlpha = false;

    // A normal map that is green-down in the asset
    bool           bFlipGreen = false;

    // Its path relative to the MTL, and the file to write it to
    FString        Path;
    FString        StagedFile;
};

struct FExportedTexture
{
    FAssetData             Asset;
    TArray<FExportedImage> Images;
    bool                   bClipped = false;
    FString                Error;
};

// Makes MTL materials of material assets, collecting the images they need
class FMaterialExporter
{
public:
    FMaterialExporter(FAssetExportContext& InContext, const FString& InFolder);
    ~FMaterialExporter();

    FOBJMaterial MakeMaterial(const FString& Name, const FMaterialAssetData& Material);

    // Stage and write every image the materials made so far use
    bool WriteTextures(FString& OutError);

private:
    // A material's texture, or an unset reference, with a warning when the asset isn't there
    FAssetRef FindTexture(const FString& MaterialName, const FAssetRef& Ref);

    // The path of the PNG that Image describes, made of Texture; Purpose names one that isn't the texture as it is
    FString AddImage(const FAssetRef& TextureRef, const FExportedImage& Image, const CHAR_T* Purpose);

    // A scalar as the shader reads it, a constant in place of a texture that isn't there
    FScalarInput GetScalar(const FString& MaterialName, const FMaterialAssetData& Material, EMaterialScalar::Type Scalar, float Factor, float Strength);

    FAssetExportContext&     Context;
    FString                  Folder;
    TArray<FExportedTexture> Textures;
    TArray<FString>          Paths;
};

// Writes the images made of one texture, its largest mip decoded for each
static void WriteTexture(const FAssetExportContext& Context, FExportedTexture& Texture)
{
    TRACE_SCOPE(TEXT("Export: material texture"));
    TArray64<uint8>   Payload;
    FTextureAssetData Data;
    if (!Context.ReadPayload(Texture.Asset, Payload, Texture.Error) || !TextureAssets::Read(Payload, Data, Texture.Error))
    {
        return;
    }

    Payload.Clear(true);

    FTextureMip&    Mip = Data.Mips[0];
    TArray64<uint8> Pixels;
    for (const FExportedImage& Image : Texture.Images)
    {
        // Each byte of an sRGB colour times its tint, which counts in linear light
        uint8 Tinted[3][256];
        for (int32 Channel = 0; Channel < 3; ++Channel)
        {
            for (int32 Value = 0; Value < 256; ++Value)
            {
                const float Linear = FSourceVertex::DecodeSRGB(static_cast<float>(Value) / 255.0f) * Image.Tint[Channel];
                Tinted[Channel][Value] = Image.Tint[Channel] == 1.0f ? static_cast<uint8>(Value) : TextureExport::ToByte(FSourceVertex::EncodeSRGB(Linear));
            }
        }

        const int32 NumChannels = (Image.Content == EExportedImage::Scalar ? 1 : 3) + (Image.bAlpha ? 1 : 0);
        Pixels.Resize(static_cast<int64>(Mip.Width) * Mip.Height * NumChannels);
        const bool bDecoded = TextureExport::DecodeRows(Data.Format, Mip.Width, Mip.Height, Mip.Data, 0, [&](int32 Y, const float* Row)
        {
            uint8* Output = Pixels.Data() + static_cast<int64>(Y) * Mip.Width * NumChannels;
            for (int32 X = 0; X < Mip.Width; ++X, Output += NumChannels)
            {
                const float* Texel = Row + X * 4;
                if (Image.Content == EExportedImage::Normal)
                {
                    Output[0] = TextureExport::ToByte(Texel[0]);
                    Output[1] = TextureExport::ToByte(Image.bFlipGreen ? 1.0f - Texel[1] : Texel[1]);
                    Output[2] = TextureExport::ToByte(Data.Format == ETextureFormat::BC5_UNorm ? TextureExport::GetNormalBlue(Texel[0], Texel[1]) : Texel[2]);
                }
                else if (Image.Content == EExportedImage::Color)
                {
                    for (int32 Channel = 0; Channel < 3; ++Channel)
                    {
                        const float Linear = Data.bSRGB ? 0.0f : Texel[Channel] * Image.Tint[Channel];
                        Output[Channel]  = Data.bSRGB ? Tinted[Channel][TextureExport::ToByte(Texel[Channel])] : TextureExport::ToByte(FSourceVertex::EncodeSRGB(Linear));
                        Texture.bClipped = Texture.bClipped || Linear > 1.0f;
                    }
                }

                if (Image.Content == EExportedImage::Scalar || Image.bAlpha)
                {
                    const uint8 Value = TextureExport::ToByte(Image.Scalar.Evaluate(Texel));
                    Output[0]               = Image.Content == EExportedImage::Scalar ? Value : Output[0];
                    Output[NumChannels - 1] = Value;
                }
            }
        }, Texture.Error);

        if (!bDecoded)
        {
            return;
        }

        static constexpr EImageFormat Formats[] = { EImageFormat::R8, EImageFormat::R8G8, EImageFormat::R8G8B8, EImageFormat::R8G8B8A8 };
        const EImageFormat            Format    = Formats[NumChannels - 1];
        if (!PNG::WriteFile(Image.StagedFile, FImageView(Pixels.Data(), Mip.Width, Mip.Height, Format), Texture.Error, TextureExport::MakePNGOptions(Image.Content == EExportedImage::Color)))
        {
            return;
        }
    }
}

FMaterialExporter::FMaterialExporter(FAssetExportContext& InContext, const FString& InFolder)
    : Context(InContext)
    , Folder(InFolder)
    , Textures()
    , Paths()
{
}

FMaterialExporter::~FMaterialExporter() = default;

FAssetRef FMaterialExporter::FindTexture(const FString& MaterialName, const FAssetRef& Ref)
{
    const FAssetData* Asset = Context.FindAsset(Ref);
    if (Asset && Asset->Type == EAssetType::Texture)
    {
        return Ref;
    }

    if (Ref.IsSet())
    {
        Context.AddWarning(FString::Printf(TEXT("'%s' uses the texture %s, which isn't there, so it's left out"), *MaterialName, *Ref.ToString()));
    }

    return FAssetRef();
}

FString FMaterialExporter::AddImage(const FAssetRef& TextureRef, const FExportedImage& Image, const CHAR_T* Purpose)
{
    const FAssetData* Asset        = Context.FindAsset(TextureRef);
    int32             TextureIndex = Textures.FindWithPredicate([Asset](const FExportedTexture& Texture) { return Texture.Asset.Guid == Asset->Guid; });
    if (TextureIndex < 0)
    {
        TextureIndex = Textures.Size();
        Textures.Emplace().Asset = *Asset;
    }

    FExportedTexture& Texture = Textures[TextureIndex];
    for (const FExportedImage& Existing : Texture.Images)
    {
        if (Existing.IsSameAs(Image))
        {
            return Existing.Path;
        }
    }

    FString Name = OBJ::MakeName(Asset->Name);
    if (Purpose && !Name.EndsWith(Purpose, EStringCaseType::NoCase))
    {
        Name += FString(TEXT("_")) + Purpose;
    }

    // Names that differ by case alone are one file on some systems
    FString Path = FString::Printf(TEXT("%s/%s.png"), *Folder, *Name);
    for (int32 Number = 2; Paths.Contains(Path.ToLower()); ++Number)
    {
        Path = FString::Printf(TEXT("%s/%s_%d.png"), *Folder, *Name, Number);
    }

    Paths.Add(Path.ToLower());

    FExportedImage& Added = Texture.Images.Emplace(Image);
    Added.Path = Path;
    return Path;
}

FScalarInput FMaterialExporter::GetScalar(const FString& MaterialName, const FMaterialAssetData& Material, EMaterialScalar::Type Scalar, float Factor, float Strength)
{
    const FMaterialTextureRoute& Route = Material.Info.Routes[Scalar];

    FScalarInput Constant;
    Constant.Factor = Factor;
    if (!Route.IsRouted() || Factor == 0.0f)
    {
        return Constant;
    }

    FScalarInput Input;
    Input.Texture  = FindTexture(MaterialName, Material.Textures[Route.Slot]);
    Input.Channel  = Route.Channel;
    Input.bInvert  = Route.bInvert;
    Input.Factor   = Factor;
    Input.Strength = Strength;
    if (Input.Texture.IsSet())
    {
        return Input;
    }

    // The texel the shader reads from a slot without a texture: white, or for a normal map one that's flat
    const float Flat           = Route.Slot == EMaterialTextureSlot::Normal ? 0.5f : 1.0f;
    const float DefaultTexel[] = { Flat, Flat, 1.0f, 1.0f };
    Constant.Factor = Input.Evaluate(DefaultTexel);
    return Constant;
}

FOBJMaterial FMaterialExporter::MakeMaterial(const FString& Name, const FMaterialAssetData& Material)
{
    const FMaterialInfo& Info = Material.Info;

    FOBJMaterial Result;
    Result.Name = Name;

    const bool bClamp = Material.WrapU == EMaterialTextureWrap::Clamp && Material.WrapV == EMaterialTextureWrap::Clamp;
    const auto AddMap = [&Result, bClamp](const CHAR_T* Statement, const FString& Path) -> FOBJTextureMap&
    {
        FOBJMaterialMap& Added = Result.Maps.Emplace();
        Added.Statement  = Statement;
        Added.Map.Path   = Path;
        Added.Map.bClamp = bClamp;
        return Added.Map;
    };

    const auto AddScalarMap = [&](const CHAR_T* Statement, const FScalarInput& Input, const CHAR_T* Purpose, bool bAlpha = false)
    {
        FExportedImage Image;
        Image.Content = EExportedImage::Scalar;
        Image.Scalar  = Input;
        Image.bAlpha  = bAlpha;
        AddMap(Statement, AddImage(Input.Texture, Image, Purpose));
    };

    // Opacity counts for a surface that blends with it, or that is cut away where it's under a half
    const bool                   bBlend       = IsEnumFlagSet(Info.MaterialFlags, EMaterialFlags::Translucent);
    const bool                   bMask        = !bBlend && IsEnumFlagSet(Info.MaterialFlags, EMaterialFlags::EnableAlpha);
    const FMaterialTextureRoute& OpacityRoute = Info.Routes[EMaterialScalar::Opacity];
    const FScalarInput           Opacity      = bBlend || bMask ? GetScalar(Name, Material, EMaterialScalar::Opacity, Info.Opacity, 1.0f) : FScalarInput();
    const bool                   bBaseAlpha   = Opacity.Texture.IsSet() && OpacityRoute.Slot == EMaterialTextureSlot::BaseColor && OpacityRoute.Channel == ETextureChannel::A;

    // A map takes Kd's place in most readers, ours too, so the map has the factor in it
    const FAssetRef BaseColor = FindTexture(Name, Material.Textures[EMaterialTextureSlot::BaseColor]);
    if (BaseColor.IsSet())
    {
        FExportedImage Image;
        Image.Tint[0] = Info.Albedo.R;
        Image.Tint[1] = Info.Albedo.G;
        Image.Tint[2] = Info.Albedo.B;
        Image.bAlpha  = bBaseAlpha;
        Image.Scalar  = bBaseAlpha ? Opacity : FScalarInput();

        const bool    bAsItIs = Image.Tint[0] == 1.0f && Image.Tint[1] == 1.0f && Image.Tint[2] == 1.0f && Image.Scalar.Factor == 1.0f && !Image.Scalar.bInvert;
        const FString Path    = AddImage(BaseColor, Image, bAsItIs ? nullptr : TEXT("BaseColor"));
        Result.Diffuse = FOBJColor{ 1.0, 1.0, 1.0 };
        AddMap(TEXT("map_kd"), Path);
        if (bBaseAlpha)
        {
            AddMap(TEXT("map_d"), Path);
        }
    }
    else
    {
        Result.Diffuse = FOBJColor{ static_cast<double>(Info.Albedo.R), static_cast<double>(Info.Albedo.G), static_cast<double>(Info.Albedo.B) };
    }

    if (Opacity.Texture.IsSet() && !bBaseAlpha)
    {
        // Some readers take an opacity map's colour, as ours does, and others, Blender among them, its alpha
        AddScalarMap(TEXT("map_d"), Opacity, TEXT("Opacity"), true);
    }
    else if (bBlend && !bBaseAlpha)
    {
        Result.Dissolve = static_cast<double>(Math::Clamp(Opacity.Factor, 0.0f, 1.0f));
    }
    else if (bMask && !bBaseAlpha)
    {
        Result.Dissolve = Opacity.Factor >= 0.5f ? 1.0 : 0.0;
    }

    // Half is the reflectance the engine shades a surface that isn't metal with, where readers of the PBR statements look for it
    Result.Specular          = FOBJColor{ 0.5, 0.5, 0.5 };
    Result.IndexOfRefraction = static_cast<double>(Info.IndexOfRefraction);
    Result.Illumination      = 2;

    const FScalarInput Roughness = GetScalar(Name, Material, EMaterialScalar::Roughness, Info.Roughness, 1.0f);
    if (Roughness.Texture.IsSet())
    {
        AddScalarMap(TEXT("map_pr"), Roughness, TEXT("Roughness"));
    }
    else
    {
        // Ns says the same to readers without the PBR statements
        const double Smoothness = 1.0 - static_cast<double>(Math::Clamp(Roughness.Factor, 0.0f, 1.0f));
        Result.Roughness        = static_cast<double>(Roughness.Factor);
        Result.SpecularExponent = Smoothness * Smoothness * 1000.0;
    }

    const FScalarInput Metallic = GetScalar(Name, Material, EMaterialScalar::Metallic, Info.Metallic, 1.0f);
    if (Metallic.Texture.IsSet())
    {
        AddScalarMap(TEXT("map_pm"), Metallic, TEXT("Metallic"));
    }
    else
    {
        Result.Metallic = static_cast<double>(Metallic.Factor);
    }

    const FScalarInput Occlusion = GetScalar(Name, Material, EMaterialScalar::Occlusion, Info.AmbientOcclusion, Material.OcclusionStrength);
    if (Occlusion.Texture.IsSet())
    {
        AddScalarMap(TEXT("map_ka"), Occlusion, TEXT("Occlusion"));
    }

    // Every normal map is written green-up, as most readers take them
    const bool      bNormal = IsEnumFlagSet(Info.MaterialFlags, EMaterialFlags::EnableNormalMapping);
    const FAssetRef Normal  = bNormal ? FindTexture(Name, Material.Textures[EMaterialTextureSlot::Normal]) : FAssetRef();
    if (Normal.IsSet())
    {
        FExportedImage Image;
        Image.Content    = EExportedImage::Normal;
        Image.bFlipGreen = !IsEnumFlagSet(Info.MaterialFlags, EMaterialFlags::NormalMapPositiveY);
        AddMap(TEXT("bump"), AddImage(Normal, Image, nullptr)).BumpMultiplier = static_cast<double>(Material.NormalScale);
    }

    const bool      bHeight = IsEnumFlagSet(Info.MaterialFlags, EMaterialFlags::EnableHeight);
    const FAssetRef Height  = bHeight ? FindTexture(Name, Material.Textures[EMaterialTextureSlot::Height]) : FAssetRef();
    if (Height.IsSet())
    {
        FScalarInput Input;
        Input.Texture = Height;
        AddScalarMap(TEXT("disp"), Input, nullptr);
    }

    // Readers take an emissive map without a Ke at full strength, so one whose factor is black is left out with it
    const FOBJColor Emissive = { static_cast<double>(Material.EmissiveColor.R * Material.EmissiveIntensity), static_cast<double>(Material.EmissiveColor.G * Material.EmissiveIntensity),
                                 static_cast<double>(Material.EmissiveColor.B * Material.EmissiveIntensity) };
    if (Emissive.Red > 0.0 || Emissive.Green > 0.0 || Emissive.Blue > 0.0)
    {
        const FAssetRef EmissiveTexture = FindTexture(Name, Material.EmissiveTexture);
        Result.Emissive = Emissive;
        if (EmissiveTexture.IsSet())
        {
            AddMap(TEXT("map_ke"), AddImage(EmissiveTexture, FExportedImage(), nullptr));
        }
    }

    // What an MTL has no statement for
    FString    Unsaid;
    const auto AddUnsaid = [&Unsaid](bool bUsed, const CHAR_T* What)
    {
        if (bUsed)
        {
            Unsaid += Unsaid.IsEmpty() ? FString(What) : FString(TEXT(", ")) + What;
        }
    };

    const bool bTextured = !Result.Maps.IsEmpty();
    const bool bRepeat   = Material.WrapU == EMaterialTextureWrap::Repeat && Material.WrapV == EMaterialTextureWrap::Repeat;
    AddUnsaid(IsEnumFlagSet(Info.MaterialFlags, EMaterialFlags::DoubleSided), TEXT("that it's double-sided"));
    AddUnsaid(bBlend && IsEnumFlagSet(Info.MaterialFlags, EMaterialFlags::EnableRefraction), TEXT("that it refracts"));
    AddUnsaid(bTextured && !bClamp && !bRepeat, TEXT("how its textures wrap"));
    AddUnsaid(bTextured && Material.Filter == EMaterialTextureFilter::Nearest, TEXT("that its textures aren't smoothed"));
    AddUnsaid(!Material.UDIMTiles.IsEmpty(), TEXT("its UDIM tiles but the first"));
    AddUnsaid(Material.TranslucencyTexture.IsSet(), TEXT("its translucency"));
    AddUnsaid(Material.Thickness > 0.0f || Material.AttenuationDistance > 0.0f, TEXT("its thickness and attenuation"));
    AddUnsaid(!Occlusion.Texture.IsSet() && Occlusion.Factor != 1.0f, TEXT("its occlusion, which no texture gives"));
    AddUnsaid(Height.IsSet() && Info.ParallaxHeightScale != FMaterialInfo().ParallaxHeightScale, TEXT("its height map's scale"));
    AddUnsaid(Material.bMultiplyVertexColor, TEXT("that vertex colours multiply its base colour"));
    if (!Unsaid.IsEmpty())
    {
        Context.AddWarning(FString::Printf(TEXT("'%s' has what an MTL can't say: %s"), *Name, *Unsaid));
    }

    return Result;
}

bool FMaterialExporter::WriteTextures(FString& OutError)
{
    const FString Directory = File::GetDirectoryOf(Context.GetFilename());
    for (FExportedTexture& Texture : Textures)
    {
        for (FExportedImage& Image : Texture.Images)
        {
            if (!Context.StageFile(File::CombinePath(Directory, Image.Path), Image.StagedFile, OutError))
            {
                return false;
            }
        }
    }

    for (int32 First = 0; First < Textures.Size(); First += TEXTURES_AT_ONCE)
    {
        const int32 Count = Math::Min(TEXTURES_AT_ONCE, Textures.Size() - First);
        Tasks::ParallelFor(Count, [&](int32 Index)
        {
            WriteTexture(Context, Textures[First + Index]);
        }, 1);

        for (int32 Index = First; Index < First + Count; ++Index)
        {
            const FExportedTexture& Texture = Textures[Index];
            if (!Texture.Error.IsEmpty())
            {
                OutError = FString::Printf(TEXT("the texture '%s' can't be written: %s"), *Texture.Asset.Path, *Texture.Error);
                return false;
            }

            if (Texture.bClipped)
            {
                Context.AddWarning(FString::Printf(TEXT("'%s' has colours brighter than a PNG can hold, which are clipped"), *Texture.Asset.Path));
            }
        }
    }

    return true;
}

// A unit vector that packs to the same 16-bit steps as Packed, once its reader has made it one: the direction of the steps themselves, made
// a unit vector, can round to others. Found by going back and forth between the sphere and the steps' cell; there is one unless what was
// packed wasn't a unit vector
static FVector3 FindPackedDirection(const FRGBA16Snorm& Packed)
{
    static constexpr double CellMargin    = 0.497;
    static constexpr int32  MaxIterations = 16;

    const double Center[3]    = { static_cast<double>(Packed.R), static_cast<double>(Packed.G), static_cast<double>(Packed.B) };
    double       Direction[3] = { Center[0], Center[1], Center[2] };
    for (int32 Iteration = 0; Iteration < MaxIterations; ++Iteration)
    {
        // The steps' cell first, where the direction already is to begin with
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Direction[Axis] = Math::Clamp(Direction[Axis], Center[Axis] - CellMargin, Center[Axis] + CellMargin);
        }

        const double Length = std::sqrt(Direction[0] * Direction[0] + Direction[1] * Direction[1] + Direction[2] * Direction[2]);
        if (Length == 0.0)
        {
            return FVector3(0.0f, 0.0f, 0.0f);
        }

        bool bInside = true;
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            Direction[Axis] *= static_cast<double>(FRGBA16SNORM_MAX) / Length;
            bInside = bInside && std::abs(Direction[Axis] - Center[Axis]) <= CellMargin;
        }

        if (bInside)
        {
            break;
        }
    }

    const double Scale = 1.0 / static_cast<double>(FRGBA16SNORM_MAX);
    return FVector3(static_cast<float>(Direction[0] * Scale), static_cast<float>(Direction[1] * Scale), static_cast<float>(Direction[2] * Scale));
}

// The mesh as an OBJ has it, turned back from how the importer turns one by default: z mirrored, with the triangles' winding, and v upwards.
// Each position with its colour, texture coordinate and normal is written once. Submeshes without a material come first, as a face can't be
// without one after a usemtl. SlotNames gives each material slot's name
static FOBJModel MakeModel(const FMeshAssetData& Mesh, const FString& Name, const TArray<FString>& SlotNames)
{
    TRACE_SCOPE(TEXT("Export: mesh"));
    const FMeshData& Data     = Mesh.Mesh;
    const bool       bNormals = IsEnumFlagSet(Data.VertexAttributes, EMeshVertexAttributes::TangentBasis);
    const bool       bCoords  = IsEnumFlagSet(Data.VertexAttributes, EMeshVertexAttributes::TexCoord0);
    const auto       Negate   = [](float Value) { return Value != 0.0f ? -Value : 0.0f; };

    TArray<FSourceVertex> Vertices;
    Data.UnpackVertexStreams(Vertices);

    FOBJModel             Model;
    FVertexWelder         Welder;
    TArray<FSourceVertex> Points;
    TMap<uint64, int32>   CoordIndices;
    TMap<uint64, int32>   NormalIndices;
    TArray<FOBJCorner>    VertexCorners;
    VertexCorners.Reserve(Vertices.Size());
    for (const FSourceVertex& Vertex : Vertices)
    {
        FSourceVertex Point;
        Point.Position = FVector3(Vertex.Position.X, Vertex.Position.Y, Negate(Vertex.Position.Z));
        Point.Color    = Vertex.Color;

        FOBJCorner& Corner = VertexCorners.Emplace();
        Corner.Position = static_cast<int32>(Welder.Weld(Points, Point));
        if (bCoords)
        {
            const float  V     = static_cast<float>(1.0 - static_cast<double>(Vertex.TexCoord.Y));
            const uint64 Key   = (static_cast<uint64>(GetWeldBits(Vertex.TexCoord.X)) << 32) | GetWeldBits(V);
            const int32* Known = CoordIndices.Find(Key);
            Corner.TexCoord = Known ? *Known : Model.TexCoords.Size() / 3;
            if (!Known)
            {
                CoordIndices.Add(Key, Corner.TexCoord);
                Model.TexCoords.Append({ static_cast<double>(Vertex.TexCoord.X), static_cast<double>(V), 0.0 });
            }
        }

        if (bNormals)
        {
            const FRGBA16Snorm Packed = FRGBA16Snorm(Vertex.Normal.X, Vertex.Normal.Y, Negate(Vertex.Normal.Z));
            const uint64       Key    = (static_cast<uint64>(static_cast<uint16>(Packed.R)) << 32) | (static_cast<uint64>(static_cast<uint16>(Packed.G)) << 16) | static_cast<uint16>(Packed.B);
            const int32*       Known  = NormalIndices.Find(Key);
            Corner.Normal = Known ? *Known : Model.Normals.Size() / 3;
            if (!Known)
            {
                const FVector3 Normal = FindPackedDirection(Packed);
                NormalIndices.Add(Key, Corner.Normal);
                Model.Normals.Append({ static_cast<double>(Normal.X), static_cast<double>(Normal.Y), static_cast<double>(Normal.Z) });
            }
        }
    }

    Model.Positions.Reserve(Points.Size() * 3);
    for (const FSourceVertex& Point : Points)
    {
        Model.Positions.Append({ static_cast<double>(Point.Position.X), static_cast<double>(Point.Position.Y), static_cast<double>(Point.Position.Z) });
        if (Data.HasVertexColors())
        {
            Model.Colors.Append({ static_cast<float>(Point.Color.R) / 255.0f, static_cast<float>(Point.Color.G) / 255.0f, static_cast<float>(Point.Color.B) / 255.0f, static_cast<float>(Point.Color.A) / 255.0f });
        }
    }

    TArray<FSubMesh> SubMeshes = Data.SubMeshes;
    if (SubMeshes.IsEmpty())
    {
        SubMeshes.Emplace().IndexCount = static_cast<uint32>(Data.Indices.Size());
    }

    TArray<int32> SlotMaterials;
    SlotMaterials.Reset(SlotNames.Size(), -1);
    for (int32 Pass = 0; Pass < 2; ++Pass)
    {
        for (const FSubMesh& SubMesh : SubMeshes)
        {
            const int32 Slot = SubMesh.MaterialIndex;
            if ((Slot >= 0) != (Pass == 1))
            {
                continue;
            }

            if (Slot >= 0 && SlotMaterials[Slot] < 0)
            {
                SlotMaterials[Slot] = Model.MaterialNames.Size();
                Model.MaterialNames.Add(SlotNames[Slot]);
            }

            for (uint32 Index = SubMesh.StartIndex; Index + 2 < SubMesh.StartIndex + SubMesh.IndexCount; Index += 3)
            {
                FOBJFace& Face = Model.Faces.Emplace();
                Face.FirstCorner = Model.Corners.Size();
                Face.NumCorners  = 3;
                Face.Material    = Slot >= 0 ? SlotMaterials[Slot] : -1;
                Model.Corners.Append({ VertexCorners[Data.Indices[Index]], VertexCorners[Data.Indices[Index + 2]], VertexCorners[Data.Indices[Index + 1]] });
            }
        }
    }

    FOBJShape& Shape = Model.Shapes.Emplace();
    Shape.Name     = OBJ::MakeName(Name);
    Shape.NumFaces = Model.Faces.Size();
    return Model;
}

// The material slots' names as an MTL has them: each a word, and no two alike
static TArray<FString> MakeSlotNames(const TArray<FMeshAssetSlot>& Slots)
{
    TArray<FString> Names;
    for (int32 Slot = 0; Slot < Slots.Size(); ++Slot)
    {
        const FString Name   = Slots[Slot].Name.IsEmpty() ? FString::Printf(TEXT("Material_%d"), Slot) : OBJ::MakeName(Slots[Slot].Name);
        FString       Unique = Name;
        for (int32 Number = 2; Names.Contains(Unique); ++Number)
        {
            Unique = FString::Printf(TEXT("%s_%d"), *Name, Number);
        }

        Names.Add(Unique);
    }

    return Names;
}

const CHAR_T* FMeshAssetExporter::GetName() const
{
    return TEXT("Mesh");
}

TArray<FString> FMeshAssetExporter::GetExtensions(EAssetType Type) const
{
    return Type == EAssetType::Mesh ? TArray<FString>{ FString(TEXT(".obj")) } : TArray<FString>();
}

bool FMeshAssetExporter::Export(FAssetExportContext& Context, FString& OutError)
{
    TRACE_SCOPE(TEXT("Export: OBJ"));
    TArray64<uint8> Payload;
    FMeshAssetData  Mesh;
    FString         ModelFile;
    if (!Context.CheckSettings(TArrayView<const CHAR_T* const>(), OutError) || !Context.ReadPayload(Context.GetAsset(), Payload, OutError) || !MeshAssets::Read(Payload, Mesh, OutError) ||
        !Context.StageFile(Context.GetFilename(), ModelFile, OutError))
    {
        return false;
    }

    Payload.Clear(true);

    FOBJWriteOptions Options;
    Options.Comment = WRITER_COMMENT;
    Options.bFloats = true;

    // The files the OBJ and the MTL name are a word each, as some readers split a name at its spaces
    const TArray<FString> SlotNames = MakeSlotNames(Mesh.MaterialSlots);
    const FString         BaseName  = OBJ::MakeName(File::ExtractFilenameWithoutExtension(Context.GetFilename()));
    FOBJModel             Model     = MakeModel(Mesh, Context.GetAsset().Name, SlotNames);
    if (!Model.MaterialNames.IsEmpty())
    {
        FMaterialExporter    Exporter(Context, BaseName + TEXT("_Textures"));
        TArray<FOBJMaterial> Materials;
        for (const FString& Name : Model.MaterialNames)
        {
            const FAssetRef&  Ref   = Mesh.MaterialSlots[SlotNames.Find(Name)].Material;
            const FAssetData* Asset = Context.FindAsset(Ref);
            if (!Asset)
            {
                Materials.Emplace().Name = Name;
                Context.AddWarning(Ref.IsSet() ? FString::Printf(TEXT("'%s' is the material %s, which isn't there, so only its name is written"), *Name, *Ref.ToString())
                                               : FString::Printf(TEXT("'%s' is a slot without a material, so only its name is written"), *Name));
                continue;
            }

            FMaterialAssetData Material;
            FString            AssetFile;
            FString            Error;
            if (!Context.GetAssetFile(*Asset, AssetFile, Error) || !MaterialAssets::LoadFromFile(AssetFile, Material, Error))
            {
                OutError = FString::Printf(TEXT("the material '%s' can't be read: %s"), *Asset->Path, *Error);
                return false;
            }

            Materials.Add(Exporter.MakeMaterial(Name, Material));
        }

        const FString      Library = BaseName + TEXT(".mtl");
        FString            LibraryFile;
        TArray64<ANSICHAR> Text;
        Model.MaterialLibraries.Add(Library);
        if (!Context.StageFile(File::CombinePath(File::GetDirectoryOf(Context.GetFilename()), Library), LibraryFile, OutError) || !OBJ::WriteMaterials(Materials, Text, OutError, Options))
        {
            return false;
        }

        if (!File::WriteFile(LibraryFile, reinterpret_cast<const uint8*>(Text.Data()), Text.Size()))
        {
            OutError = FString::Printf(TEXT("'%s' can't be written"), *Library);
            return false;
        }

        if (!Exporter.WriteTextures(OutError))
        {
            return false;
        }
    }

    return OBJ::WriteFile(ModelFile, Model, OutError, Options);
}
