#include "AssetCore/TextureAssetFactory.h"
#include "Core/Filesystem/File.h"
#include "Core/Image/Exif.h"
#include "Core/Image/ICC.h"
#include "Core/Image/ImageMemory.h"
#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Tasks/ParallelFor.h"
#include "Core/Tasks/Tasks.h"
#include "Core/Templates/Utility/BitCast.h"
#include "FormatDDS/DDS.h"
#include "FormatOpenEXR/OpenEXR.h"
#include "FormatBMP/BMP.h"
#include "FormatGIF/GIF.h"
#include "FormatJPEG/JPEG.h"
#include "FormatPIC/PIC.h"
#include "FormatPNG/PNG.h"
#include "FormatPNM/PNM.h"
#include "FormatPSD/PSD.h"
#include "FormatTGA/TGA.h"
#include "FormatRadiance/Radiance.h"
#include "FormatTIFF/TIFF.h"

// The words texture names use for what a texture holds, after Poly Haven (diff, nor_gl, arm), ambientCG (Color, NormalGL, AmbientOcclusion),
// Substance (BaseColor, Mixed_AO, OcclusionRoughnessMetallic), Quixel Megascans (Albedo, Cavity, Gloss) and the plain words. Several
// words run together, as camelCase and separators both split them
struct FUsageName
{
    const CHAR_T* Name;
    ETextureUsage Usage;
};

static constexpr FUsageName UsageNames[] =
{
    { TEXT("normal"), ETextureUsage::Normal }, { TEXT("normals"), ETextureUsage::Normal }, { TEXT("normalmap"), ETextureUsage::Normal },
    { TEXT("norm"), ETextureUsage::Normal }, { TEXT("nrm"), ETextureUsage::Normal }, { TEXT("nor"), ETextureUsage::Normal },
    { TEXT("nml"), ETextureUsage::Normal }, { TEXT("nrml"), ETextureUsage::Normal }, { TEXT("ddn"), ETextureUsage::Normal },
    { TEXT("n"), ETextureUsage::Normal },

    { TEXT("orm"), ETextureUsage::Mask }, { TEXT("arm"), ETextureUsage::Mask }, { TEXT("rma"), ETextureUsage::Mask },
    { TEXT("mra"), ETextureUsage::Mask }, { TEXT("rmo"), ETextureUsage::Mask }, { TEXT("aorm"), ETextureUsage::Mask },
    { TEXT("masks"), ETextureUsage::Mask }, { TEXT("packed"), ETextureUsage::Mask }, { TEXT("occlusionroughnessmetallic"), ETextureUsage::Mask },
    { TEXT("occlusionroughnessmetalness"), ETextureUsage::Mask },

    { TEXT("roughness"), ETextureUsage::Single }, { TEXT("rough"), ETextureUsage::Single }, { TEXT("rgh"), ETextureUsage::Single },
    { TEXT("metallic"), ETextureUsage::Single }, { TEXT("metalness"), ETextureUsage::Single }, { TEXT("metal"), ETextureUsage::Single },
    { TEXT("ao"), ETextureUsage::Single }, { TEXT("occlusion"), ETextureUsage::Single }, { TEXT("ambientocclusion"), ETextureUsage::Single },
    { TEXT("mixedao"), ETextureUsage::Single }, { TEXT("cavity"), ETextureUsage::Single }, { TEXT("height"), ETextureUsage::Single },
    { TEXT("displacement"), ETextureUsage::Single }, { TEXT("disp"), ETextureUsage::Single }, { TEXT("bump"), ETextureUsage::Single },
    { TEXT("gloss"), ETextureUsage::Single }, { TEXT("glossiness"), ETextureUsage::Single }, { TEXT("opacity"), ETextureUsage::Single },
    { TEXT("alpha"), ETextureUsage::Single }, { TEXT("transparency"), ETextureUsage::Single },

    { TEXT("albedo"), ETextureUsage::Color }, { TEXT("basecolor"), ETextureUsage::Color }, { TEXT("basecolour"), ETextureUsage::Color },
    { TEXT("diffuse"), ETextureUsage::Color }, { TEXT("diff"), ETextureUsage::Color }, { TEXT("color"), ETextureUsage::Color },
    { TEXT("colour"), ETextureUsage::Color }, { TEXT("col"), ETextureUsage::Color }, { TEXT("emissive"), ETextureUsage::Color },
    { TEXT("emission"), ETextureUsage::Color }, { TEXT("translucency"), ETextureUsage::Color }, { TEXT("subsurface"), ETextureUsage::Color },
};

// Words that say nothing of what a texture holds: a normal map's handedness, the file type ambientCG names, Megascans' LOD, and map
// or texture itself
static constexpr const CHAR_T* IgnoredNameWords[] =
{
    TEXT("gl"), TEXT("dx"), TEXT("ogl"), TEXT("opengl"), TEXT("directx"), TEXT("jpg"), TEXT("jpeg"), TEXT("png"), TEXT("exr"), TEXT("tif"), TEXT("tiff"),
    TEXT("lod"), TEXT("map"), TEXT("tex"), TEXT("texture"),
};

static constexpr int32 MaxTextureSize = 32768;

// The largest a texture is imported at, the largest D3D12 and Vulkan load: a larger image keeps its mips from the first that fits (B7)
static constexpr int32 MaxImportResolution = 16384;

// The fewest texels worth a task of their own
static constexpr int32 TexelsPerJob = 65536;

// The largest value a half float holds, which BC6H_UF16 can't exceed either
static constexpr float MaxHalfValue = 65504.0f;

// How many uncompressed bytes of textures may be built ahead of the one being compressed, judged by the largest built so far
static constexpr int64 TextureBuildAheadBudget = int64(1) << 30;

// How many uncompressed bytes of textures may be encoding at once, so the compressor has one to go on with while another is finished
static constexpr int64 TextureEncodeAheadBudget = int64(256) << 20;

// How many builds each worker may have ahead of the texture being written, so a slow one at the head doesn't leave the rest idle
static constexpr int32 MaxBuildsAheadPerWorker = 3;

// One level of the mip chain while it is built: RGBA bytes, or RGBA floats for HDR
struct FImageLevel
{
    int32           Width  = 0;
    int32           Height = 0;
    TArray64<uint8> Pixels;
    TArray64<float> Colors;
};

class FSRGBToLinearTable
{
public:
    FSRGBToLinearTable()
    {
        for (int32 Index = 0; Index < 256; ++Index)
        {
            const float Value = static_cast<float>(Index) / 255.0f;
            Values[Index] = (Value <= 0.04045f) ? (Value / 12.92f) : Math::Pow((Value + 0.055f) / 1.055f, 2.4f);
        }
    }

    float Decode(uint8 Value) const
    {
        return Values[Value];
    }

private:
    float Values[256];
};

// The fewest rows of a level this wide worth a task
static int32 GetRowsPerJob(int32 Width)
{
    return Math::Max(TexelsPerJob / Math::Max(Width, 1), 1);
}

static float SRGBToLinear(uint8 Value)
{
    static const FSRGBToLinearTable Table;
    return Table.Decode(Value);
}

// The sRGB curve for a value in [0, 1], as the table gives it for bytes
static float SRGBToLinear(float Value)
{
    return (Value <= 0.04045f) ? (Value / 12.92f) : Math::Pow((Value + 0.055f) / 1.055f, 2.4f);
}

static float LinearToSRGB(float Value)
{
    Value = Math::Clamp(Value, 0.0f, 1.0f);
    return (Value <= 0.0031308f) ? (Value * 12.92f) : (1.055f * Math::Pow(Value, 1.0f / 2.4f) - 0.055f);
}

static uint8 ToByte(float Value)
{
    return static_cast<uint8>(Math::Clamp(Value, 0.0f, 1.0f) * 255.0f + 0.5f);
}

// Values that aren't finite, as a renderer's stray texels hold, made ones that are, so neither the mips nor an environment's bake spread
// them: NaN is 0 and an infinity the largest a half float holds. Returns how many there were
static int64 MakeFinite(TArray64<float>& InOutValues)
{
    static constexpr uint32 ExponentMask = 0x7F800000u;
    static constexpr uint32 MantissaMask = 0x007FFFFFu;

    int64 NumChanged = 0;
    for (float& Value : InOutValues)
    {
        const uint32 Bits = BitCast<uint32>(Value);
        if ((Bits & ExponentMask) == ExponentMask)
        {
            Value = (Bits & MantissaMask) != 0 ? 0.0f : ((Bits >> 31) != 0 ? -MaxHalfValue : MaxHalfValue);
            ++NumChanged;
        }
    }

    return NumChanged;
}

// The smallest value at which ToByte(LinearToSRGB(Value)) reaches each byte, worked out once from those functions themselves
class FLinearToSRGBTable
{
public:
    FLinearToSRGBTable()
    {
        Thresholds[0] = 0.0f;
        for (int32 Byte = 1; Byte < 256; ++Byte)
        {
            uint32 Low  = 0;
            uint32 High = BitCast<uint32>(1.0f);
            while (Low < High)
            {
                const uint32 Middle = Low + (High - Low) / 2;
                if (ToByte(LinearToSRGB(BitCast<float>(Middle))) >= Byte)
                {
                    High = Middle;
                }
                else
                {
                    Low = Middle + 1;
                }
            }

            Thresholds[Byte] = BitCast<float>(Low);
        }
    }

    // ToByte(LinearToSRGB(Value)) without a powf: the bytes whose thresholds Value reaches, searched a bit at a time
    uint8 Encode(float Value) const
    {
        int32 Byte = 0;
        for (int32 Step = 128; Step > 0; Step >>= 1)
        {
            if (Thresholds[Byte + Step] <= Value)
            {
                Byte += Step;
            }
        }

        return static_cast<uint8>(Byte);
    }

private:
    float Thresholds[256];
};

// Float RGBA from an HDR source as bytes: colour through the sRGB curve when the texture is sRGB, alpha and linear colour as they are
static void ColorsToPixels(const TArray64<float>& Colors, bool bSRGB, TArray64<uint8>& OutPixels)
{
    OutPixels.ResizeUninitialized(Colors.Size());
    for (int64 Index = 0; Index < Colors.Size(); ++Index)
    {
        const bool bColor = bSRGB && Index % 4 != 3;
        OutPixels[Index] = ToByte(bColor ? LinearToSRGB(Math::Max(Colors[Index], 0.0f)) : Colors[Index]);
    }
}

static ETextureFormat GetUncompressedFormat(ETextureUsage Usage)
{
    switch (Usage)
    {
        case ETextureUsage::Single: return ETextureFormat::R8_UNorm;
        case ETextureUsage::HDR:    return ETextureFormat::R16G16B16A16_Float;
        default:                    return ETextureFormat::R8G8B8A8_UNorm;
    }
}

static ETextureFormat GetCompressedFormat(ETextureUsage Usage)
{
    switch (Usage)
    {
        case ETextureUsage::Normal: return ETextureFormat::BC5_UNorm;
        case ETextureUsage::Single: return ETextureFormat::BC4_UNorm;
        case ETextureUsage::HDR:    return ETextureFormat::BC6H_UF16;
        default:                    return ETextureFormat::BC7_UNorm;
    }
}

static bool ReadBool(const FJsonValue& Object, const CHAR_T* Name, bool& OutValue, FString& OutError)
{
    const FJsonValue* Value = Object.IsObject() ? Object.Find(Name) : nullptr;
    if (Value && !Value->TryGetBool(OutValue))
    {
        OutError = FString::Printf(TEXT("%s isn't true or false"), Name);
        return false;
    }

    return true;
}

// A layer's name as the Layer setting names it: its own, or its part's for a part's unnamed channels
static FString GetEXRLayerName(const FEXRFile& File, const FEXRLayer& Layer)
{
    return Layer.Name.IsEmpty() ? File.Parts[Layer.PartIndex].Header.Name : Layer.Name;
}

// The picture to import, in the view the View setting names or else the default one: the one the Layer setting names, by its name, its
// part's or both joined by a dot, or else the first with unnamed channels, or else the first of all
static bool FindEXRLayer(const FEXRFile& File, const FString& View, const FString& Name, FEXRLayer& OutLayer, FString& OutError)
{
    const TArray<FString> Views = OpenEXR::GetViews(File);
    if (!View.IsEmpty() && !Views.Contains(View))
    {
        FString Names;
        for (const FString& Known : Views)
        {
            Names += (Names.IsEmpty() ? TEXT("") : TEXT(", ")) + Known;
        }

        OutError = Views.IsEmpty() ? FString::Printf(TEXT("it has no view named '%s', being of one view"), *View) : FString::Printf(TEXT("it has no view named '%s', only %s"), *View, *Names);
        return false;
    }

    const TArray<FEXRLayer> Layers = OpenEXR::FindLayers(File, View);
    if (Layers.IsEmpty())
    {
        OutError = FString(TEXT("it has no R, G, B or Y channels"));
        return false;
    }

    for (const FEXRLayer& Layer : Layers)
    {
        const FString& PartName = File.Parts[Layer.PartIndex].Header.Name;
        const bool     bNamed   = Name.IsEmpty() ? Layer.Name.IsEmpty() :
            (Name.Equals(GetEXRLayerName(File, Layer)) || Name.Equals(Layer.Name) || Name.Equals(PartName + TEXT(".") + Layer.Name));
        if (bNamed)
        {
            OutLayer = Layer;
            return true;
        }
    }

    if (Name.IsEmpty())
    {
        OutLayer = Layers[0];
        return true;
    }

    FString Names;
    for (const FEXRLayer& Layer : Layers)
    {
        Names += (Names.IsEmpty() ? TEXT("") : TEXT(", ")) + GetEXRLayerName(File, Layer);
    }

    OutError = FString::Printf(TEXT("it has no layer named '%s', only %s"), *Name, *Names);
    return false;
}

// A deep part imports as the ordinary image its samples composite to
static bool FlattenEXRDeepParts(FEXRFile& File, FString& OutError)
{
    for (FEXRImage& Part : File.Parts)
    {
        if (Part.Header.Type == EEXRPartType::DeepScanline || Part.Header.Type == EEXRPartType::DeepTiled)
        {
            FEXRImage Flat;
            if (!OpenEXR::Flatten(Part, Flat, OutError))
            {
                return false;
            }

            Part = ::Move(Flat);
        }
    }

    return true;
}

static int32 CountEXRColorChannels(const FEXRLayer& Layer)
{
    int32 Count = 0;
    for (int32 Channel : { Layer.Red, Layer.Green, Layer.Blue, Layer.Alpha, Layer.Luminance })
    {
        Count += Channel >= 0 ? 1 : 0;
    }

    return Count;
}

// The size the full-size level imports at: the display window's, which the data window can fall short of or overrun
static void GetEXRDisplaySize(const FEXRHeader& Header, int32& OutWidth, int32& OutHeight)
{
    OutWidth  = Header.DisplayWindow.MaxX - Header.DisplayWindow.MinX + 1;
    OutHeight = Header.DisplayWindow.MaxY - Header.DisplayWindow.MinY + 1;
}

// An EXR layer's colour in one level, in Rec. 709's primaries and divided by its alpha, since OpenEXR premultiplies and textures don't,
// unless the settings say it's straight. The full-size level is framed by the display window, transparent black where the data window
// doesn't reach. Adds how many values weren't finite to InOutNonFinite
static bool DecodeEXRColors(const FEXRFile& File, const FEXRLayer& Layer, int32 LevelIndex, bool bUnpremultiply, int32& OutWidth, int32& OutHeight, TArray64<float>& OutColors,
    int64& InOutNonFinite, FString& OutError)
{
    const FEXRImage& Part  = File.Parts[Layer.PartIndex];
    const FEXRLevel& Level = Part.Levels[LevelIndex];

    TArray64<float> Colors;
    OpenEXR::GetLayerColors(File, Layer, LevelIndex, Colors);
    InOutNonFinite += MakeFinite(Colors);

    // Level 0 is cut to the display window, unless the data window is the same
    const FEXRBox& DataWindow    = Part.Header.DataWindow;
    const FEXRBox& DisplayWindow = Part.Header.DisplayWindow;
    const bool     bSameWindow   = DataWindow.MinX == DisplayWindow.MinX && DataWindow.MinY == DisplayWindow.MinY && DataWindow.MaxX == DisplayWindow.MaxX &&
        DataWindow.MaxY == DisplayWindow.MaxY;

    OutWidth  = Level.Width;
    OutHeight = Level.Height;
    if (LevelIndex == 0 && !bSameWindow)
    {
        const FEXRBox& Data    = Part.Header.DataWindow;
        const FEXRBox& Display = Part.Header.DisplayWindow;
        GetEXRDisplaySize(Part.Header, OutWidth, OutHeight);

        if (!ImageMemory::AllocateFilled(OutWidth, OutHeight, 4, 0.0f, OutColors, OutError))
        {
            return false;
        }

        for (int32 Y = Math::Max(Data.MinY, Display.MinY); Y <= Math::Min(Data.MaxY, Display.MaxY); ++Y)
        {
            for (int32 X = Math::Max(Data.MinX, Display.MinX); X <= Math::Min(Data.MaxX, Display.MaxX); ++X)
            {
                const int64 Source      = (int64(Y - Data.MinY) * Level.Width + (X - Data.MinX)) * 4;
                const int64 Destination = (int64(Y - Display.MinY) * OutWidth + (X - Display.MinX)) * 4;
                Memory::Memcpy(&OutColors[Destination], &Colors[Source], 4 * sizeof(float));
            }
        }
    }
    else
    {
        OutColors = ::Move(Colors);
    }

    FMatrix3   ToRec709;
    const bool bConvert = OpenEXR::GetRec709Matrix(Part.Header, ToRec709) && ToRec709 != FMatrix3::Identity();
    const bool bChanged = bConvert || (bUnpremultiply && Layer.Alpha >= 0);
    for (int64 Pixel = 0; bChanged && Pixel < int64(OutWidth) * OutHeight; ++Pixel)
    {
        float* Color = &OutColors[Pixel * 4];
        if (bConvert)
        {
            const FVector3 Converted = ToRec709 * FVector3(Color[0], Color[1], Color[2]);
            Color[0] = Converted.X;
            Color[1] = Converted.Y;
            Color[2] = Converted.Z;
        }

        for (int32 Channel = 0; Channel < 3 && bUnpremultiply && Layer.Alpha >= 0 && Color[3] > 0.0f; ++Channel)
        {
            Color[Channel] /= Color[3];
        }
    }

    return true;
}

// An EXR level as the factory's float image for HDR use, or quantized to 8 bits like any other source, through the sRGB curve when it's
// stored as sRGB
static bool DecodeEXR(const FEXRFile& File, const FEXRLayer& Layer, int32 LevelIndex, bool bFloat, bool bSRGB, bool bUnpremultiply, FImageLevel& OutLevel, int64& InOutNonFinite,
    FString& OutError)
{
    TArray64<float> Colors;
    if (!DecodeEXRColors(File, Layer, LevelIndex, bUnpremultiply, OutLevel.Width, OutLevel.Height, Colors, InOutNonFinite, OutError))
    {
        return false;
    }

    if (bFloat)
    {
        OutLevel.Colors = ::Move(Colors);
        return true;
    }

    ColorsToPixels(Colors, bSRGB, OutLevel.Pixels);
    return true;
}

// The levels of a tiled EXR that make up a texture's whole mip chain, each half the one before rounded down, found by size, when it stores
// every one and its data window is its display window. A mipmap that rounds up only has those sizes where they halve evenly
static bool FindEXRMips(const FEXRImage& Part, TArray<int32>& OutLevelIndices)
{
    const FEXRBox& Data    = Part.Header.DataWindow;
    const FEXRBox& Display = Part.Header.DisplayWindow;
    if (Data.MinX != Display.MinX || Data.MinY != Display.MinY || Data.MaxX != Display.MaxX || Data.MaxY != Display.MaxY)
    {
        return false;
    }

    int32 Width  = Part.Levels[0].Width;
    int32 Height = Part.Levels[0].Height;
    while (Width > 1 || Height > 1)
    {
        Width  = Math::Max(Width / 2, 1);
        Height = Math::Max(Height / 2, 1);

        int32 Found = -1;
        for (int32 Index = 1; Index < Part.Levels.Size() && Found < 0; ++Index)
        {
            Found = (Part.Levels[Index].Width == Width && Part.Levels[Index].Height == Height) ? Index : -1;
        }

        if (Found < 0)
        {
            return false;
        }

        OutLevelIndices.Add(Found);
    }

    return true;
}

// The side of a cube-map EXR's faces, six of them stacked down, as OpenEXR's CubeMap::sizeOfFace gives it; 0 for an image too small for six
static int32 GetEXRFaceSize(int32 Width, int32 Height)
{
    return Math::Min(Width, Height / 6);
}

// A cube-map EXR, its faces +X, -X, +Y, -Y, +Z, -Z stacked down, as the engine's latitude-longitude panorama, four faces across and two
// down. Each panorama pixel's direction, as the environment bake reads it (u = atan2(x, z) / 2pi, v = acos(y) / pi), is mirrored on Z into
// OpenEXR's right-handed space, as models are, and sampled from the face it meets where ImfEnvmap's CubeMap puts it. OpenEXR's own
// latitude-longitude maps need nothing of this: mirrored the same way they are already laid out as the engine's panoramas
static bool UnwrapEXRCube(const FImageLevel& Strip, FImageLevel& OutPanorama, FString& OutError)
{
    const int32 FaceSize = GetEXRFaceSize(Strip.Width, Strip.Height);
    const float Last     = float(FaceSize - 1);

    OutPanorama.Width  = FaceSize * 4;
    OutPanorama.Height = FaceSize * 2;
    if (!ImageMemory::Allocate(OutPanorama.Width, OutPanorama.Height, 4, OutPanorama.Colors, OutError))
    {
        return false;
    }

    for (int32 Row = 0; Row < OutPanorama.Height; ++Row)
    {
        for (int32 Column = 0; Column < OutPanorama.Width; ++Column)
        {
            const float Azimuth = 2.0f * Math::Constants::PI * (float(Column) + 0.5f) / float(OutPanorama.Width);
            const float Polar   = Math::Constants::PI * (float(Row) + 0.5f) / float(OutPanorama.Height);
            const float X       = Math::Sin(Polar) * Math::Sin(Azimuth);
            const float Y       = Math::Cos(Polar);
            const float Z       = -Math::Sin(Polar) * Math::Cos(Azimuth);

            // faceAndPixelPosition, then pixelPosition, in pixels of the face from its top-left
            const float AbsX = Math::Abs(X);
            const float AbsY = Math::Abs(Y);
            const float AbsZ = Math::Abs(Z);

            int32 Face      = 0;
            float FaceX     = 0.0f;
            float FaceY     = 0.0f;
            if (AbsX >= AbsY && AbsX >= AbsZ)
            {
                const float U = (Y / AbsX + 1.0f) * 0.5f * Last;
                const float V = (Z / AbsX + 1.0f) * 0.5f * Last;
                Face  = X > 0.0f ? 0 : 1;
                FaceX = X > 0.0f ? V : Last - V;
                FaceY = Last - U;
            }
            else if (AbsY >= AbsZ)
            {
                const float U = (X / AbsY + 1.0f) * 0.5f * Last;
                const float V = (Z / AbsY + 1.0f) * 0.5f * Last;
                Face  = Y > 0.0f ? 2 : 3;
                FaceX = U;
                FaceY = Y > 0.0f ? Last - V : V;
            }
            else
            {
                const float U = (X / AbsZ + 1.0f) * 0.5f * Last;
                const float V = (Y / AbsZ + 1.0f) * 0.5f * Last;
                Face  = Z > 0.0f ? 4 : 5;
                FaceX = Z > 0.0f ? Last - U : U;
                FaceY = Last - V;
            }

            // Bilinear within the face, so no sample reaches across into the next
            const int32 X0 = Math::Min(static_cast<int32>(FaceX), FaceSize - 1);
            const int32 Y0 = Math::Min(static_cast<int32>(FaceY), FaceSize - 1);
            const int32 X1 = Math::Min(X0 + 1, FaceSize - 1);
            const int32 Y1 = Math::Min(Y0 + 1, FaceSize - 1);
            const float FractionX = FaceX - float(X0);
            const float FractionY = FaceY - float(Y0);

            const auto Texel = [&](int32 TexelX, int32 TexelY, int32 Channel)
            {
                return Strip.Colors[((int64(Face) * FaceSize + TexelY) * Strip.Width + TexelX) * 4 + Channel];
            };

            for (int32 Channel = 0; Channel < 4; ++Channel)
            {
                const float Top    = Texel(X0, Y0, Channel) + (Texel(X1, Y0, Channel) - Texel(X0, Y0, Channel)) * FractionX;
                const float Bottom = Texel(X0, Y1, Channel) + (Texel(X1, Y1, Channel) - Texel(X0, Y1, Channel)) * FractionX;
                OutPanorama.Colors[(int64(Row) * OutPanorama.Width + Column) * 4 + Channel] = Top + (Bottom - Top) * FractionY;
            }
        }
    }

    return true;
}

// The texture format a DDS's blocks are kept in, or Unknown for a format the asset doesn't hold, which is decoded instead
static ETextureFormat GetDDSBlockFormat(uint32 Format)
{
    switch (Format)
    {
        case 70: case 71: case 72: return ETextureFormat::BC1_UNorm;
        case 73: case 74: case 75: return ETextureFormat::BC2_UNorm;
        case 76: case 77: case 78: return ETextureFormat::BC3_UNorm;
        case 79: case 80:          return ETextureFormat::BC4_UNorm;
        case 82: case 83:          return ETextureFormat::BC5_UNorm;
        case 94: case 95:          return ETextureFormat::BC6H_UF16;
        case 97: case 98: case 99: return ETextureFormat::BC7_UNorm;
        default:                   return ETextureFormat::Unknown;
    }
}

// Whether a usage takes a kept format: HDR only BC6H, normals only BC5, which keeps X and Y where the shaders read them, single
// channels only BC4, and colour and masks the colour formats
static bool CanKeepDDSBlocks(ETextureFormat Format, ETextureUsage Usage)
{
    switch (Usage)
    {
        case ETextureUsage::HDR:    return Format == ETextureFormat::BC6H_UF16;
        case ETextureUsage::Normal: return Format == ETextureFormat::BC5_UNorm;
        case ETextureUsage::Single: return Format == ETextureFormat::BC4_UNorm;
        default:                    return Format == ETextureFormat::BC1_UNorm || Format == ETextureFormat::BC2_UNorm || Format == ETextureFormat::BC3_UNorm || Format == ETextureFormat::BC7_UNorm;
    }
}

// What a DDS holds that a texture can't, for the error naming it
static FString DescribeDDSShape(const FDDSFile& File)
{
    if (File.Dimension == EDDSDimension::Texture3D)
    {
        return FString::Printf(TEXT("a volume texture of %d slices"), File.Depth);
    }

    if (File.Dimension == EDDSDimension::Texture1D)
    {
        return FString(TEXT("a 1D texture"));
    }

    if (File.ArraySize > 1)
    {
        return FString::Printf(TEXT("an array of %d %s"), File.ArraySize, File.bCube ? TEXT("cube maps") : TEXT("textures"));
    }

    return FString(File.bCube ? TEXT("a cube map") : TEXT("a 2D texture"));
}

// A DDS surface's RGBA floats as a level: floats for HDR, with sRGB colour made linear; bytes otherwise, as stored, signed values moved
// from [-1, 1] to [0, 1] as unsigned normal maps hold them
static bool ConvertDDSColors(TArray64<float>&& Colors, int32 Width, int32 Height, bool bFloat, bool bSRGB, bool bSigned, FImageLevel& OutLevel, FString& OutError)
{
    OutLevel.Width  = Width;
    OutLevel.Height = Height;
    if (bFloat)
    {
        for (int64 Index = 0; bSRGB && Index < Colors.Size(); ++Index)
        {
            Colors[Index] = (Index % 4) == 3 ? Colors[Index] : SRGBToLinear(Colors[Index]);
        }

        OutLevel.Colors = ::Move(Colors);
        return true;
    }

    if (!ImageMemory::Allocate(Width, Height, 4, OutLevel.Pixels, OutError))
    {
        return false;
    }

    for (int64 Index = 0; Index < Colors.Size(); ++Index)
    {
        OutLevel.Pixels[Index] = ToByte(bSigned ? Colors[Index] * 0.5f + 0.5f : Colors[Index]);
    }

    return true;
}

// RGBA bytes as a level: kept as they are, or floats made linear by the sRGB curve for HDR use, alpha linear already
static void ConvertRGBA8(TArray64<uint8>&& Pixels, int32 Width, int32 Height, bool bFloat, FImageLevel& OutLevel)
{
    OutLevel.Width  = Width;
    OutLevel.Height = Height;
    if (!bFloat)
    {
        OutLevel.Pixels = ::Move(Pixels);
        return;
    }

    OutLevel.Colors.ResizeUninitialized(Pixels.Size());
    for (int64 Index = 0; Index < Pixels.Size(); ++Index)
    {
        OutLevel.Colors[Index] = (Index % 4) < 3 ? SRGBToLinear(Pixels[Index]) : static_cast<float>(Pixels[Index]) / 255.0f;
    }
}

// A PNG's pixels as a level, as stb_image gave them so imports stay as they were: bytes as stored and 16-bit samples to their top 8 bits, or floats made
// linear by the sRGB curve for HDR use, 16-bit samples at their full precision
static void ConvertPNGImage(FPNGImage&& Image, bool bFloat, FImageLevel& OutLevel)
{
    OutLevel.Width  = Image.Width;
    OutLevel.Height = Image.Height;
    if (!Image.Samples.IsEmpty())
    {
        if (bFloat)
        {
            OutLevel.Colors.ResizeUninitialized(Image.Samples.Size());
            for (int64 Index = 0; Index < Image.Samples.Size(); ++Index)
            {
                const float Value = static_cast<float>(Image.Samples[Index]) / 65535.0f;
                OutLevel.Colors[Index] = (Index % 4) < 3 ? SRGBToLinear(Value) : Value;
            }
        }
        else
        {
            OutLevel.Pixels.ResizeUninitialized(Image.Samples.Size());
            for (int64 Index = 0; Index < Image.Samples.Size(); ++Index)
            {
                OutLevel.Pixels[Index] = static_cast<uint8>(Image.Samples[Index] >> 8);
            }
        }

        return;
    }

    ConvertRGBA8(::Move(Image.Pixels), Image.Width, Image.Height, bFloat, OutLevel);
}

// A JPEG's pixels as a level: bytes as decoded, or floats made linear by the sRGB curve for HDR use; samples deeper than 8 bits (12-bit and
// lossless JPEGs, which stb_image didn't read) are scaled to bytes with rounding, or to floats at their full precision
static void ConvertJPEGImage(FJPEGImage&& Image, bool bFloat, FImageLevel& OutLevel)
{
    OutLevel.Width  = Image.Width;
    OutLevel.Height = Image.Height;
    if (!Image.Samples.IsEmpty())
    {
        const uint32 MaxSample = (1u << Image.Precision) - 1;
        if (bFloat)
        {
            OutLevel.Colors.ResizeUninitialized(Image.Samples.Size());
            for (int64 Index = 0; Index < Image.Samples.Size(); ++Index)
            {
                const float Value = static_cast<float>(Image.Samples[Index]) / static_cast<float>(MaxSample);
                OutLevel.Colors[Index] = (Index % 4) < 3 ? SRGBToLinear(Value) : Value;
            }
        }
        else
        {
            OutLevel.Pixels.ResizeUninitialized(Image.Samples.Size());
            for (int64 Index = 0; Index < Image.Samples.Size(); ++Index)
            {
                OutLevel.Pixels[Index] = static_cast<uint8>((uint32(Image.Samples[Index]) * 255u + MaxSample / 2) / MaxSample);
            }
        }

        return;
    }

    ConvertRGBA8(::Move(Image.Pixels), Image.Width, Image.Height, bFloat, OutLevel);
}

// A decode that came as bytes, 16-bit samples or floats (a PSD's composite, a Netpbm image) as a level: bytes as decoded; 16-bit samples to
// their top 8 bits as stb_image took them, or floats at their full precision made linear by the sRGB curve; floats, which a 32-bit PSD and a
// PFM hold linear, as they are, or clamped to bytes as a TIFF's are
static void ConvertDecodedImage(TArray64<uint8>&& Pixels, TArray64<uint16>&& Samples, TArray64<float>&& Colors, int32 Width, int32 Height, bool bFloat,
    FImageLevel& OutLevel)
{
    OutLevel.Width  = Width;
    OutLevel.Height = Height;
    if (!Colors.IsEmpty())
    {
        if (bFloat)
        {
            OutLevel.Colors = ::Move(Colors);
            return;
        }

        OutLevel.Pixels.ResizeUninitialized(Colors.Size());
        for (int64 Index = 0; Index < Colors.Size(); ++Index)
        {
            OutLevel.Pixels[Index] = ToByte(Colors[Index]);
        }

        return;
    }

    if (!Samples.IsEmpty())
    {
        if (bFloat)
        {
            OutLevel.Colors.ResizeUninitialized(Samples.Size());
            for (int64 Index = 0; Index < Samples.Size(); ++Index)
            {
                const float Value = static_cast<float>(Samples[Index]) / 65535.0f;
                OutLevel.Colors[Index] = (Index % 4) < 3 ? SRGBToLinear(Value) : Value;
            }
        }
        else
        {
            OutLevel.Pixels.ResizeUninitialized(Samples.Size());
            for (int64 Index = 0; Index < Samples.Size(); ++Index)
            {
                OutLevel.Pixels[Index] = static_cast<uint8>(Samples[Index] >> 8);
            }
        }

        return;
    }

    ConvertRGBA8(::Move(Pixels), Width, Height, bFloat, OutLevel);
}

// A TIFF's pixels as a level: bytes as stored, or made linear floats for HDR; deeper samples as floats, or bytes for anything but HDR
static void ConvertTIFFImage(FTIFFImage&& Image, bool bFloat, FImageLevel& OutLevel)
{
    OutLevel.Width  = Image.Width;
    OutLevel.Height = Image.Height;
    if (bFloat && !Image.bDeep)
    {
        OutLevel.Colors.Resize(Image.Pixels.Size());
        for (int64 Index = 0; Index < Image.Pixels.Size(); ++Index)
        {
            const float Value = static_cast<float>(Image.Pixels[Index]) / 255.0f;
            OutLevel.Colors[Index] = (Index % 4) == 3 ? Value : SRGBToLinear(Value);
        }
    }
    else if (bFloat)
    {
        OutLevel.Colors = ::Move(Image.Colors);
    }
    else if (Image.bDeep)
    {
        OutLevel.Pixels.Resize(Image.Colors.Size());
        for (int64 Index = 0; Index < Image.Colors.Size(); ++Index)
        {
            OutLevel.Pixels[Index] = ToByte(Image.Colors[Index]);
        }
    }
    else
    {
        OutLevel.Pixels = ::Move(Image.Pixels);
    }
}

// A legacy FourCC as a DDS stores it, its first character in the low byte
static constexpr uint32 MakeDDSFourCC(char A, char B, char C, char D)
{
    return uint32(uint8(A)) | (uint32(uint8(B)) << 8) | (uint32(uint8(C)) << 16) | (uint32(uint8(D)) << 24);
}

// The swizzled DXT5 layouts a legacy FourCC names, as AMD's Compressonator writes them: each character says what the stored red, green,
// blue and alpha hold, x nothing, so xGxR is DXT5nm's X in alpha and Y in green. Doom 3's RXGB is read as NVIDIA's tools read it, red
// and alpha swapped
static constexpr uint32 SwizzledFourCCs[] =
{
    MakeDDSFourCC('x', 'G', 'B', 'R'), MakeDDSFourCC('R', 'x', 'B', 'G'), MakeDDSFourCC('R', 'B', 'x', 'G'), MakeDDSFourCC('x', 'R', 'B', 'G'),
    MakeDDSFourCC('R', 'G', 'x', 'B'), MakeDDSFourCC('x', 'G', 'x', 'R'), MakeDDSFourCC('G', 'X', 'R', 'B'), MakeDDSFourCC('G', 'R', 'X', 'B'),
    MakeDDSFourCC('B', 'R', 'G', 'X'),
};

static constexpr uint32 RXGBFourCC = MakeDDSFourCC('R', 'X', 'G', 'B');

// For each channel out, red, green, blue and alpha, the stored channel it comes from, or -1 for none
struct FChannelSwizzle
{
    int32 Source[4]  = { 0, 1, 2, 3 };
    bool  bSwizzled  = false;
};

static FChannelSwizzle GetDDSSwizzle(const FDDSFile& File)
{
    FChannelSwizzle Swizzle;
    if (File.FourCC == RXGBFourCC)
    {
        Swizzle.Source[0] = 3;
        Swizzle.Source[3] = 0;
        Swizzle.bSwizzled = true;
        return Swizzle;
    }

    for (uint32 FourCC : SwizzledFourCCs)
    {
        if (File.FourCC != FourCC)
        {
            continue;
        }

        for (int32& Source : Swizzle.Source)
        {
            Source = -1;
        }

        for (int32 Slot = 0; Slot < 4; ++Slot)
        {
            const char  Character = static_cast<char>((FourCC >> (Slot * 8)) & 0xFFu);
            const int32 Channel   = Character == 'R' ? 0 : (Character == 'G' ? 1 : (Character == 'B' ? 2 : (Character == 'A' ? 3 : -1)));
            if (Channel >= 0)
            {
                Swizzle.Source[Channel] = Slot;
            }
        }

        Swizzle.bSwizzled = true;
    }

    return Swizzle;
}

// Decoded RGBA floats put back in their channels; a channel the layout leaves out is 0, or 1 for alpha
static void UnswizzleColors(TArray64<float>& InOutColors, const FChannelSwizzle& Swizzle)
{
    if (!Swizzle.bSwizzled)
    {
        return;
    }

    for (int64 Texel = 0; Texel + 3 < InOutColors.Size(); Texel += 4)
    {
        const float Stored[4] = { InOutColors[Texel], InOutColors[Texel + 1], InOutColors[Texel + 2], InOutColors[Texel + 3] };
        for (int32 Channel = 0; Channel < 4; ++Channel)
        {
            const int32 Source = Swizzle.Source[Channel];
            InOutColors[Texel + Channel] = Source >= 0 ? Stored[Source] : (Channel == 3 ? 1.0f : 0.0f);
        }
    }
}

// A DXT5 normal map stored as DXT5nm without a FourCC saying so, X in alpha and Y in green: its red is the same everywhere while its alpha
// isn't. A map that only turns along Y, with something else such as gloss in its alpha, looks the same but for its red, green and blue being
// unit vectors already
static bool IsDXT5nm(const FImageLevel& Level)
{
    static constexpr int32 FlatRange       = 8;
    static constexpr float UnitTolerance   = 0.25f;
    static constexpr float MinNormalsShare = 0.9f;

    int32 Low[2]     = { 255, 255 };
    int32 High[2]    = { 0, 0 };
    int64 NumNormals = 0;
    for (int64 Texel = 0; Texel + 3 < Level.Pixels.Size(); Texel += 4)
    {
        const int32 Values[2] = { Level.Pixels[Texel], Level.Pixels[Texel + 3] };
        for (int32 Index = 0; Index < 2; ++Index)
        {
            Low[Index]  = Math::Min(Low[Index], Values[Index]);
            High[Index] = Math::Max(High[Index], Values[Index]);
        }

        const float X = Level.Pixels[Texel] / 127.5f - 1.0f;
        const float Y = Level.Pixels[Texel + 1] / 127.5f - 1.0f;
        const float Z = Level.Pixels[Texel + 2] / 127.5f - 1.0f;
        NumNormals += Z > 0.0f && Math::Abs(X * X + Y * Y + Z * Z - 1.0f) < UnitTolerance ? 1 : 0;
    }

    const bool bNormals = double(NumNormals) * 4.0 > double(Level.Pixels.Size()) * MinNormalsShare;
    return !Level.Pixels.IsEmpty() && High[0] - Low[0] <= FlatRange && High[1] - Low[1] > FlatRange && !bNormals;
}

// Premultiplied colour divided by its alpha, so the asset holds straight alpha as every other texture does: an sRGB format's in linear
// light, as DirectXTex premultiplies it, others as stored, as DXT2 and DXT4 were written. Colour without alpha stays 0, and only an HDR
// format's may come out above 1
static void UnpremultiplyColors(TArray64<float>& InOutColors, bool bSRGB, bool bHDR)
{
    for (int64 Texel = 0; Texel + 3 < InOutColors.Size(); Texel += 4)
    {
        const float Alpha = InOutColors[Texel + 3];
        if (Alpha <= 0.0f)
        {
            continue;
        }

        for (int32 Channel = 0; Channel < 3; ++Channel)
        {
            float Value = InOutColors[Texel + Channel];
            Value = (bSRGB ? SRGBToLinear(Value) : Value) / Alpha;
            Value = bHDR ? Value : Math::Min(Value, 1.0f);
            InOutColors[Texel + Channel] = bSRGB ? LinearToSRGB(Value) : Value;
        }
    }
}

// What the settings change of a decoded level: premultiplied colour divided by alpha, in linear terms for sRGB, alpha made 1, green turned over
static void ApplySourceSettings(FImageLevel& Level, bool bUnpremultiply, bool bSRGB, bool bIgnoreAlpha, bool bFlipGreen)
{
    if (!Level.Colors.IsEmpty())
    {
        if (bUnpremultiply)
        {
            UnpremultiplyColors(Level.Colors, false, true);
        }

        for (int64 Texel = 0; Texel + 3 < Level.Colors.Size(); Texel += 4)
        {
            Level.Colors[Texel + 1] = bFlipGreen ? 1.0f - Level.Colors[Texel + 1] : Level.Colors[Texel + 1];
            Level.Colors[Texel + 3] = bIgnoreAlpha ? 1.0f : Level.Colors[Texel + 3];
        }

        return;
    }

    for (int64 Texel = 0; Texel + 3 < Level.Pixels.Size(); Texel += 4)
    {
        uint8* const Pixel = &Level.Pixels[Texel];
        const float  Alpha = Pixel[3] / 255.0f;
        for (int32 Channel = 0; Channel < 3 && bUnpremultiply && Alpha > 0.0f; ++Channel)
        {
            const float Value    = Pixel[Channel] / 255.0f;
            const float Straight = Math::Min((bSRGB ? SRGBToLinear(Value) : Value) / Alpha, 1.0f);
            Pixel[Channel] = static_cast<uint8>(Math::Clamp(static_cast<int32>((bSRGB ? LinearToSRGB(Straight) : Straight) * 255.0f + 0.5f), 0, 255));
        }

        Pixel[1] = bFlipGreen ? static_cast<uint8>(255 - Pixel[1]) : Pixel[1];
        Pixel[3] = bIgnoreAlpha ? 255 : Pixel[3];
    }
}

// A DDS surface's colours as decoded and then put right: values that aren't finite made ones that are and added to InOutNonFinite, a
// swizzled layout undone, premultiplied alpha divided out
static bool DecodeDDSColors(const FDDSFile& File, int32 SurfaceIndex, TArray64<float>& OutColors, int64& InOutNonFinite, FString& OutError)
{
    if (!DDS::DecodeSurface(File, SurfaceIndex, OutColors, OutError))
    {
        return false;
    }

    InOutNonFinite += MakeFinite(OutColors);

    UnswizzleColors(OutColors, GetDDSSwizzle(File));
    if (File.AlphaMode == EDDSAlphaMode::Premultiplied)
    {
        UnpremultiplyColors(OutColors, File.bSRGB, DDS::IsHDR(File));
    }

    return true;
}

static bool DecodeDDSLevel(const FDDSFile& File, int32 Layer, int32 Mip, bool bFloat, FImageLevel& OutLevel, int64& InOutNonFinite, FString& OutError)
{
    const int32        SurfaceIndex = DDS::GetSurfaceIndex(File, Layer, Mip);
    const FDDSSurface& Surface      = File.Surfaces[SurfaceIndex];
    TArray64<float>    Colors;
    return DecodeDDSColors(File, SurfaceIndex, Colors, InOutNonFinite, OutError) &&
        ConvertDDSColors(::Move(Colors), Surface.Width, Surface.Height, bFloat, File.bSRGB, DDS::IsSigned(File), OutLevel, OutError);
}

// A DDS cube map, the Cube one of an array, its faces +X, -X, +Y, -Y, +Z, -Z as Direct3D samples them, as the engine's latitude-longitude
// panorama, four faces across and two down. Each panorama pixel's direction, as the environment bake reads it (u = atan2(x, z) / 2pi,
// v = acos(y) / pi), picks its face and place by the cube map face selection Direct3D and OpenGL share, in the engine's own space, which the
// faces are made for
static bool UnwrapDDSCube(const FDDSFile& File, int32 Cube, FImageLevel& OutPanorama, int64& InOutNonFinite, FString& OutError)
{
    const int32 FaceSize = File.Width;
    TArray64<float> Faces[6];
    for (int32 Face = 0; Face < 6; ++Face)
    {
        if (!DecodeDDSColors(File, DDS::GetSurfaceIndex(File, Cube * 6 + Face, 0), Faces[Face], InOutNonFinite, OutError))
        {
            return false;
        }

        for (int64 Index = 0; File.bSRGB && Index < Faces[Face].Size(); ++Index)
        {
            Faces[Face][Index] = (Index % 4) == 3 ? Faces[Face][Index] : SRGBToLinear(Faces[Face][Index]);
        }
    }

    OutPanorama.Width  = FaceSize * 4;
    OutPanorama.Height = FaceSize * 2;
    if (!ImageMemory::Allocate(OutPanorama.Width, OutPanorama.Height, 4, OutPanorama.Colors, OutError))
    {
        return false;
    }

    for (int32 Row = 0; Row < OutPanorama.Height; ++Row)
    {
        for (int32 Column = 0; Column < OutPanorama.Width; ++Column)
        {
            const float Azimuth = 2.0f * Math::Constants::PI * (float(Column) + 0.5f) / float(OutPanorama.Width);
            const float Polar   = Math::Constants::PI * (float(Row) + 0.5f) / float(OutPanorama.Height);
            const float X       = Math::Sin(Polar) * Math::Sin(Azimuth);
            const float Y       = Math::Cos(Polar);
            const float Z       = Math::Sin(Polar) * Math::Cos(Azimuth);

            // The major axis picks the face, and the other two, over it, the place from the face's top-left
            const float AbsX = Math::Abs(X);
            const float AbsY = Math::Abs(Y);
            const float AbsZ = Math::Abs(Z);

            int32 Face  = 0;
            float S     = 0.0f;
            float T     = 0.0f;
            float Major = 0.0f;
            if (AbsX >= AbsY && AbsX >= AbsZ)
            {
                Face  = X > 0.0f ? 0 : 1;
                S     = X > 0.0f ? -Z : Z;
                T     = -Y;
                Major = AbsX;
            }
            else if (AbsY >= AbsZ)
            {
                Face  = Y > 0.0f ? 2 : 3;
                S     = X;
                T     = Y > 0.0f ? Z : -Z;
                Major = AbsY;
            }
            else
            {
                Face  = Z > 0.0f ? 4 : 5;
                S     = Z > 0.0f ? X : -X;
                T     = -Y;
                Major = AbsZ;
            }

            // Texel centres at half-texel steps, bilinear within the face so no sample reaches across into the next
            const float FaceX     = Math::Clamp((S / Major + 1.0f) * 0.5f * float(FaceSize) - 0.5f, 0.0f, float(FaceSize - 1));
            const float FaceY     = Math::Clamp((T / Major + 1.0f) * 0.5f * float(FaceSize) - 0.5f, 0.0f, float(FaceSize - 1));
            const int32 X0        = static_cast<int32>(FaceX);
            const int32 Y0        = static_cast<int32>(FaceY);
            const int32 X1        = Math::Min(X0 + 1, FaceSize - 1);
            const int32 Y1        = Math::Min(Y0 + 1, FaceSize - 1);
            const float FractionX = FaceX - float(X0);
            const float FractionY = FaceY - float(Y0);

            const TArray64<float>& Texels = Faces[Face];
            for (int32 Channel = 0; Channel < 4; ++Channel)
            {
                const float Top    = Texels[(int64(Y0) * FaceSize + X0) * 4 + Channel] + (Texels[(int64(Y0) * FaceSize + X1) * 4 + Channel] - Texels[(int64(Y0) * FaceSize + X0) * 4 + Channel]) * FractionX;
                const float Bottom = Texels[(int64(Y1) * FaceSize + X0) * 4 + Channel] + (Texels[(int64(Y1) * FaceSize + X1) * 4 + Channel] - Texels[(int64(Y1) * FaceSize + X0) * 4 + Channel]) * FractionX;
                OutPanorama.Colors[(int64(Row) * OutPanorama.Width + Column) * 4 + Channel] = Top + (Bottom - Top) * FractionY;
            }
        }
    }

    return true;
}

// A two-channel normal map's z, which it doesn't store and which decodes as 0, rebuilt from x and y as a unit normal's, so its mips renormalise
// the normal it holds rather than one tipped to -z (B8)
static void RebuildNormalZ(FImageLevel& InOutLevel)
{
    for (int64 Texel = 0; Texel + 3 < InOutLevel.Pixels.Size(); Texel += 4)
    {
        const float X = static_cast<float>(InOutLevel.Pixels[Texel]) / 127.5f - 1.0f;
        const float Y = static_cast<float>(InOutLevel.Pixels[Texel + 1]) / 127.5f - 1.0f;
        const float Z = Math::Sqrt(Math::Max(1.0f - X * X - Y * Y, 0.0f));
        InOutLevel.Pixels[Texel + 2] = ToByte(Z * 0.5f + 0.5f);
    }
}

// A byte as the value the mips average it as: over 255, or in linear light by the sRGB table
class FDownsampleTables
{
public:
    FDownsampleTables()
    {
        for (int32 Index = 0; Index < 256; ++Index)
        {
            Linear[Index] = static_cast<float>(Index) / 255.0f;
            SRGB[Index]   = SRGBToLinear(static_cast<uint8>(Index));
        }
    }

    const float* GetTable(bool bSRGB) const
    {
        return bSRGB ? SRGB : Linear;
    }

private:
    float Linear[256];
    float SRGB[256];
};

// The texels of the level above that a mip's texel averages along one axis, and their weights: the two it halves, or, where the level
// above is odd, the three its area covers by how much of each, so the last row and column count rather than being dropped. A level of
// 2n + 1 shrinks to n, each texel covering 2 + 1/n of the level above
struct FMipTaps
{
    int32 Source[3]  = { 0, 0, 0 };
    float Weights[3] = { 0.0f, 0.0f, 0.0f };
    int32 Count      = 0;
};

static FMipTaps GetMipTaps(int32 SourceSize, int32 Index)
{
    FMipTaps Taps;
    if (SourceSize <= 1)
    {
        Taps.Weights[0] = 1.0f;
        Taps.Count      = 1;
    }
    else if ((SourceSize % 2) == 0)
    {
        Taps.Source[0]  = Index * 2;
        Taps.Source[1]  = Index * 2 + 1;
        Taps.Weights[0] = 0.5f;
        Taps.Weights[1] = 0.5f;
        Taps.Count      = 2;
    }
    else
    {
        const int32 Half = SourceSize / 2;
        for (int32 Tap = 0; Tap < 3; ++Tap)
        {
            Taps.Source[Tap] = Index * 2 + Tap;
        }

        Taps.Weights[0] = static_cast<float>(Half - Index) / static_cast<float>(SourceSize);
        Taps.Weights[1] = static_cast<float>(Half) / static_cast<float>(SourceSize);
        Taps.Weights[2] = static_cast<float>(Index + 1) / static_cast<float>(SourceSize);
        Taps.Count      = 3;
    }

    return Taps;
}

static bool HasOddSide(const FImageLevel& Level)
{
    return (Level.Width > 1 && (Level.Width % 2) == 1) || (Level.Height > 1 && (Level.Height % 2) == 1);
}

// A mip of a level with an odd side, each texel its area's weighted average: colour in linear light for sRGB, a normal map's vectors
// summed and renormalised, floats as they are
static void DownsampleOddLevel(const FImageLevel& Source, ETextureUsage Usage, bool bSRGB, FImageLevel& OutLevel)
{
    TRACE_SCOPE(TEXT("Texture: mip"));
    const bool bFloat = !Source.Colors.IsEmpty();
    OutLevel.Width  = Math::Max(Source.Width / 2, 1);
    OutLevel.Height = Math::Max(Source.Height / 2, 1);
    if (bFloat)
    {
        OutLevel.Colors.ResizeUninitialized(int64(OutLevel.Width) * OutLevel.Height * 4);
    }
    else
    {
        OutLevel.Pixels.ResizeUninitialized(int64(OutLevel.Width) * OutLevel.Height * 4);
    }

    Tasks::ParallelFor(OutLevel.Height, [&](int32 Y)
    {
        const FMipTaps Rows = GetMipTaps(Source.Height, Y);
        for (int32 X = 0; X < OutLevel.Width; ++X)
        {
            const FMipTaps Columns = GetMipTaps(Source.Width, X);
            double         Sum[4]  = { 0.0, 0.0, 0.0, 0.0 };
            for (int32 Row = 0; Row < Rows.Count; ++Row)
            {
                for (int32 Column = 0; Column < Columns.Count; ++Column)
                {
                    const int64  Texel  = (int64(Rows.Source[Row]) * Source.Width + Columns.Source[Column]) * 4;
                    const double Weight = double(Rows.Weights[Row]) * double(Columns.Weights[Column]);
                    for (int32 Channel = 0; Channel < 4; ++Channel)
                    {
                        double Value = 0.0;
                        if (bFloat)
                        {
                            Value = Source.Colors[Texel + Channel];
                        }
                        else if (Channel < 3 && Usage == ETextureUsage::Normal)
                        {
                            Value = Source.Pixels[Texel + Channel] / 127.5 - 1.0;
                        }
                        else if (Channel < 3 && bSRGB)
                        {
                            Value = SRGBToLinear(Source.Pixels[Texel + Channel]);
                        }
                        else
                        {
                            Value = Source.Pixels[Texel + Channel] / 255.0;
                        }

                        Sum[Channel] += Value * Weight;
                    }
                }
            }

            const int64 Destination = (int64(Y) * OutLevel.Width + X) * 4;
            if (bFloat)
            {
                for (int32 Channel = 0; Channel < 4; ++Channel)
                {
                    OutLevel.Colors[Destination + Channel] = static_cast<float>(Sum[Channel]);
                }

                continue;
            }

            const double Length = Math::Sqrt(Sum[0] * Sum[0] + Sum[1] * Sum[1] + Sum[2] * Sum[2]);
            const double Scale  = Length > 0.0 ? 1.0 / Length : 0.0;
            for (int32 Channel = 0; Channel < 3; ++Channel)
            {
                const float Value = static_cast<float>(Usage == ETextureUsage::Normal ? Sum[Channel] * Scale * 0.5 + 0.5 : Sum[Channel]);
                OutLevel.Pixels[Destination + Channel] = ToByte(Usage != ETextureUsage::Normal && bSRGB ? LinearToSRGB(Value) : Value);
            }

            OutLevel.Pixels[Destination + 3] = ToByte(static_cast<float>(Sum[3]));
        }
    }, GetRowsPerJob(OutLevel.Width));
}

// A normal map's mip from the level above, its vectors summed and renormalised
static void DownsampleNormals(const FImageLevel& Source, FImageLevel& OutLevel)
{
    TRACE_SCOPE(TEXT("Texture: mip"));
    OutLevel.Width  = Math::Max(Source.Width / 2, 1);
    OutLevel.Height = Math::Max(Source.Height / 2, 1);
    OutLevel.Pixels.ResizeUninitialized(int64(OutLevel.Width) * OutLevel.Height * 4);

    Tasks::ParallelFor(OutLevel.Height, [&](int32 Y)
    {
        const int32 SourceRows[2] = { Math::Min(Y * 2, Source.Height - 1), Math::Min(Y * 2 + 1, Source.Height - 1) };

        for (int32 X = 0; X < OutLevel.Width; ++X)
        {
            const int32 SourceColumns[2] = { Math::Min(X * 2, Source.Width - 1), Math::Min(X * 2 + 1, Source.Width - 1) };

            float Sum[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            for (int32 Row : SourceRows)
            {
                for (int32 Column : SourceColumns)
                {
                    const uint8* Texel = &Source.Pixels[(int64(Row) * Source.Width + Column) * 4];
                    for (int32 Channel = 0; Channel < 3; ++Channel)
                    {
                        Sum[Channel] += static_cast<float>(Texel[Channel]) / 127.5f - 1.0f;
                    }

                    Sum[3] += static_cast<float>(Texel[3]) / 255.0f;
                }
            }

            uint8*      Destination = &OutLevel.Pixels[(int64(Y) * OutLevel.Width + X) * 4];
            const float Length      = Math::Sqrt(Sum[0] * Sum[0] + Sum[1] * Sum[1] + Sum[2] * Sum[2]);
            const float Scale       = (Length > 0.0f) ? (1.0f / Length) : 0.0f;
            for (int32 Channel = 0; Channel < 3; ++Channel)
            {
                Destination[Channel] = ToByte(Sum[Channel] * Scale * 0.5f + 0.5f);
            }

            Destination[3] = ToByte(Sum[3] * 0.25f);
        }
    }, GetRowsPerJob(OutLevel.Width));
}

// The share of a level's texels whose Channel is neither nearly clear nor nearly solid, which tells a mask from a blend, and the share below
// a half, which an alpha test leaves out
static float GetPartialShare(const FImageLevel& Level, int32 Channel, float& OutClearShare)
{
    const int64 Texels  = int64(Level.Width) * Level.Height;
    int64       Partial = 0;
    int64       Clear   = 0;
    for (int64 Texel = 0; Texel < Texels; ++Texel)
    {
        const float Value = Level.Colors.IsEmpty() ? Level.Pixels[Texel * 4 + Channel] / 255.0f : Level.Colors[Texel * 4 + Channel];
        Partial += Value > 0.1f && Value < 0.9f ? 1 : 0;
        Clear   += Value < 0.5f ? 1 : 0;
    }

    OutClearShare = Texels > 0 ? static_cast<float>(double(Clear) / double(Texels)) : -1.0f;
    return Texels > 0 ? static_cast<float>(double(Partial) / double(Texels)) : -1.0f;
}

static void MeasureAlpha(const FImageLevel& Level, FTextureAlpha& OutAlpha)
{
    for (int32 Channel = 0; Channel < 4; ++Channel)
    {
        OutAlpha.Partial[Channel] = GetPartialShare(Level, Channel, OutAlpha.Clear[Channel]);
    }
}

// The share of a level's texels whose Channel, scaled by Scale and rounded as a byte, reaches Cutoff, from the channel's histogram
static double GetCoverage(const uint64 (&Histogram)[256], uint64 Texels, int32 Cutoff, double Scale)
{
    uint64 Passing = 0;
    for (int32 Value = 0; Value < 256; ++Value)
    {
        Passing += Math::Min(Value * Scale + 0.5, 255.0) >= Cutoff ? Histogram[Value] : 0;
    }

    return Texels > 0 ? double(Passing) / double(Texels) : 0.0;
}

static void BuildHistogram(const FImageLevel& Level, int32 Channel, uint64 (&OutHistogram)[256])
{
    for (uint64& Count : OutHistogram)
    {
        Count = 0;
    }

    for (int64 Texel = Channel; Texel < Level.Pixels.Size(); Texel += 4)
    {
        ++OutHistogram[Level.Pixels[Texel]];
    }
}

// Each mip's channel scaled so the share of texels reaching the cutoff matches the top level's, after Castano's coverage-preserving mips:
// averaging thins an alpha-tested leaf mip by mip, as more of each texel is a mix of leaf and gap
static void KeepAlphaCoverage(TArray<FImageLevel>& InOutLevels, int32 TopLevel, int32 Channel, int32 Cutoff)
{
    static constexpr int32  SearchSteps = 24;
    static constexpr double MaxScale    = 64.0;

    uint64 Histogram[256];
    BuildHistogram(InOutLevels[TopLevel], Channel, Histogram);
    const double Target = GetCoverage(Histogram, uint64(InOutLevels[TopLevel].Pixels.Size() / 4), Cutoff, 1.0);
    for (int32 Index = TopLevel + 1; Index < InOutLevels.Size(); ++Index)
    {
        FImageLevel& Level  = InOutLevels[Index];
        const uint64 Texels = uint64(Level.Pixels.Size() / 4);
        BuildHistogram(Level, Channel, Histogram);

        // The coverage only grows with the scale, so the scale closest to the target is found by halving
        double Low = 0.0, High = MaxScale;
        for (int32 Step = 0; Step < SearchSteps; ++Step)
        {
            const double Middle = (Low + High) * 0.5;
            (GetCoverage(Histogram, Texels, Cutoff, Middle) < Target ? Low : High) = Middle;
        }

        // A mip already as close as any scale gets, such as an opaque one at full coverage, is left as it is
        const double Best     = Math::Abs(GetCoverage(Histogram, Texels, Cutoff, Low) - Target) < Math::Abs(GetCoverage(Histogram, Texels, Cutoff, High) - Target) ? Low : High;
        const double Unscaled = Math::Abs(GetCoverage(Histogram, Texels, Cutoff, 1.0) - Target);
        const double Scale    = Unscaled <= Math::Abs(GetCoverage(Histogram, Texels, Cutoff, Best) - Target) ? 1.0 : Best;
        if (Scale == 1.0)
        {
            continue;
        }

        for (int64 Texel = Channel; Texel < Level.Pixels.Size(); Texel += 4)
        {
            Level.Pixels[Texel] = static_cast<uint8>(Math::Min(Level.Pixels[Texel] * Scale + 0.5, 255.0));
        }
    }
}

// The colour of texels whose alpha is below the cutoff filled from those that pass, by pushing their average down a pyramid of halved
// levels and pulling it back up into the gaps, so the nearest passing colours fill each one; alpha is left as it is
static void FillHiddenColor(FImageLevel& InOutLevel, int32 Cutoff)
{
    struct FPyramidLevel
    {
        int32           Width  = 0;
        int32           Height = 0;
        TArray64<float> Sums;
        TArray64<float> Weights;
    };

    TArray<FPyramidLevel> Pyramid;
    FPyramidLevel&        Base   = Pyramid.Emplace();
    const int64           Texels = int64(InOutLevel.Width) * InOutLevel.Height;
    Base.Width  = InOutLevel.Width;
    Base.Height = InOutLevel.Height;
    Base.Sums.Resize(Texels * 3);
    Base.Weights.Resize(Texels);

    int64 Passing = 0;
    for (int64 Texel = 0; Texel < Texels; ++Texel)
    {
        const bool bPasses = InOutLevel.Pixels[Texel * 4 + 3] >= Cutoff;
        Base.Weights[Texel] = bPasses ? 1.0f : 0.0f;
        for (int32 Channel = 0; Channel < 3; ++Channel)
        {
            Base.Sums[Texel * 3 + Channel] = bPasses ? static_cast<float>(InOutLevel.Pixels[Texel * 4 + Channel]) : 0.0f;
        }

        Passing += bPasses ? 1 : 0;
    }

    if (Passing == 0 || Passing == Texels)
    {
        return;
    }

    // Push: each level's texel sums the four below it, a level of odd size taking its last row and column into its last texels
    while (Pyramid.Last().Width > 1 || Pyramid.Last().Height > 1)
    {
        const FPyramidLevel& Below = Pyramid.Last();
        FPyramidLevel        Above;
        Above.Width  = (Below.Width + 1) / 2;
        Above.Height = (Below.Height + 1) / 2;
        Above.Sums.Resize(int64(Above.Width) * Above.Height * 3);
        Above.Weights.Resize(int64(Above.Width) * Above.Height);
        for (int32 Y = 0; Y < Above.Height; ++Y)
        {
            for (int32 X = 0; X < Above.Width; ++X)
            {
                const int64 At = int64(Y) * Above.Width + X;
                float Sums[3] = { 0.0f, 0.0f, 0.0f };
                float Weight  = 0.0f;
                for (int32 Row = Y * 2; Row < Math::Min(Y * 2 + 2, Below.Height); ++Row)
                {
                    for (int32 Column = X * 2; Column < Math::Min(X * 2 + 2, Below.Width); ++Column)
                    {
                        const int64 From = int64(Row) * Below.Width + Column;
                        Weight += Below.Weights[From];
                        for (int32 Channel = 0; Channel < 3; ++Channel)
                        {
                            Sums[Channel] += Below.Sums[From * 3 + Channel];
                        }
                    }
                }

                Above.Weights[At] = Weight;
                for (int32 Channel = 0; Channel < 3; ++Channel)
                {
                    Above.Sums[At * 3 + Channel] = Sums[Channel];
                }
            }
        }

        Pyramid.Add(::Move(Above));
    }

    // Pull: a texel with nothing passing under it takes its parent's average, which by then is filled
    for (int32 Index = Pyramid.Size() - 2; Index >= 0; --Index)
    {
        FPyramidLevel&       Level  = Pyramid[Index];
        const FPyramidLevel& Parent = Pyramid[Index + 1];
        for (int32 Y = 0; Y < Level.Height; ++Y)
        {
            for (int32 X = 0; X < Level.Width; ++X)
            {
                const int64 At = int64(Y) * Level.Width + X;
                if (Level.Weights[At] > 0.0f)
                {
                    continue;
                }

                const int64 From = int64(Y / 2) * Parent.Width + X / 2;
                for (int32 Channel = 0; Channel < 3; ++Channel)
                {
                    Level.Sums[At * 3 + Channel] = Parent.Sums[From * 3 + Channel] / Parent.Weights[From];
                }

                Level.Weights[At] = 1.0f;
            }
        }
    }

    // The base level, which growing the pyramid moved
    const FPyramidLevel& Filled = Pyramid[0];
    for (int64 Texel = 0; Texel < Texels; ++Texel)
    {
        if (InOutLevel.Pixels[Texel * 4 + 3] < Cutoff)
        {
            for (int32 Channel = 0; Channel < 3; ++Channel)
            {
                InOutLevel.Pixels[Texel * 4 + Channel] = static_cast<uint8>(Math::Min(Filled.Sums[Texel * 3 + Channel] + 0.5f, 255.0f));
            }
        }
    }
}

// A colour or mask mip from the level above, averaged in linear light by lookups rather than a division and powf per channel
static void DownsampleColorPixels(const FImageLevel& Source, bool bSRGB, FImageLevel& OutLevel)
{
    TRACE_SCOPE(TEXT("Texture: mip"));
    static const FDownsampleTables  Tables;
    static const FLinearToSRGBTable EncodeTable;

    OutLevel.Width  = Math::Max(Source.Width / 2, 1);
    OutLevel.Height = Math::Max(Source.Height / 2, 1);
    OutLevel.Pixels.ResizeUninitialized(int64(OutLevel.Width) * OutLevel.Height * 4);

    const float* Colors = Tables.GetTable(bSRGB);
    const float* Alphas = Tables.GetTable(false);
    Tasks::ParallelFor(OutLevel.Height, [&](int32 Y)
    {
        const uint8* Rows[2] = { Source.Pixels.Data() + int64(Math::Min(Y * 2, Source.Height - 1)) * Source.Width * 4,
                                 Source.Pixels.Data() + int64(Math::Min(Y * 2 + 1, Source.Height - 1)) * Source.Width * 4 };

        uint8* Destination = OutLevel.Pixels.Data() + int64(Y) * OutLevel.Width * 4;
        for (int32 X = 0; X < OutLevel.Width; ++X, Destination += 4)
        {
            const int32 Columns[2] = { Math::Min(X * 2, Source.Width - 1) * 4, Math::Min(X * 2 + 1, Source.Width - 1) * 4 };

            float Sum[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            for (const uint8* Row : Rows)
            {
                for (int32 Column : Columns)
                {
                    const uint8* Texel = Row + Column;
                    Sum[0] += Colors[Texel[0]];
                    Sum[1] += Colors[Texel[1]];
                    Sum[2] += Colors[Texel[2]];
                    Sum[3] += Alphas[Texel[3]];
                }
            }

            for (int32 Channel = 0; Channel < 3; ++Channel)
            {
                const float Average = Sum[Channel] * 0.25f;
                Destination[Channel] = bSRGB ? EncodeTable.Encode(Average) : ToByte(Average);
            }

            Destination[3] = ToByte(Sum[3] * 0.25f);
        }
    }, GetRowsPerJob(OutLevel.Width));
}

static void DownsampleColors(const FImageLevel& Source, FImageLevel& OutLevel)
{
    TRACE_SCOPE(TEXT("Texture: mip"));
    OutLevel.Width  = Math::Max(Source.Width / 2, 1);
    OutLevel.Height = Math::Max(Source.Height / 2, 1);
    OutLevel.Colors.ResizeUninitialized(int64(OutLevel.Width) * OutLevel.Height * 4);

    Tasks::ParallelFor(OutLevel.Height, [&](int32 Y)
    {
        const int32 SourceRows[2] = { Math::Min(Y * 2, Source.Height - 1), Math::Min(Y * 2 + 1, Source.Height - 1) };

        for (int32 X = 0; X < OutLevel.Width; ++X)
        {
            const int32 SourceColumns[2] = { Math::Min(X * 2, Source.Width - 1), Math::Min(X * 2 + 1, Source.Width - 1) };

            float* Destination = &OutLevel.Colors[(int64(Y) * OutLevel.Width + X) * 4];
            for (int32 Channel = 0; Channel < 4; ++Channel)
            {
                float Sum = 0.0f;
                for (int32 Row : SourceRows)
                {
                    for (int32 Column : SourceColumns)
                    {
                        Sum += Source.Colors[(int64(Row) * Source.Width + Column) * 4 + Channel];
                    }
                }

                Destination[Channel] = Sum * 0.25f;
            }
        }
    }, GetRowsPerJob(OutLevel.Width));
}

// The height a picture keeps its shape at when shrunk to Width, rounded
static int32 GetShrunkHeight(int32 SourceWidth, int32 SourceHeight, int32 Width)
{
    return Math::Max(static_cast<int32>((int64(SourceHeight) * Width + SourceWidth / 2) / SourceWidth), 1);
}

// Where each source texel along an axis lands when SourceSize of them are resampled to Size: from the first texel it overlaps, the share of
// each it makes up, so every texel's shares sum to 1
struct FResampleSpans
{
    TArray<int32> First;
    TArray<int32> Offsets;
    TArray<float> Shares;
};

static void GetResampleSpans(int32 SourceSize, int32 Size, FResampleSpans& OutSpans)
{
    const double Scale = double(SourceSize) / double(Size);
    OutSpans.First.ResizeUninitialized(SourceSize);
    OutSpans.Offsets.ResizeUninitialized(SourceSize + 1);
    OutSpans.Shares.Clear();
    for (int32 Index = 0; Index < SourceSize; ++Index)
    {
        const int32 First = Math::Min(static_cast<int32>(double(Index) / Scale), Size - 1);
        OutSpans.First[Index]   = First;
        OutSpans.Offsets[Index] = OutSpans.Shares.Size();
        for (int32 Texel = First; Texel < Size && double(Texel) * Scale < double(Index + 1); ++Texel)
        {
            const double Covered = Math::Min(double(Index + 1), double(Texel + 1) * Scale) - Math::Max(double(Index), double(Texel) * Scale);
            OutSpans.Shares.Add(static_cast<float>(Math::Max(Covered, 0.0) / Scale));
        }
    }

    OutSpans.Offsets[SourceSize] = OutSpans.Shares.Size();
}

// Resamples rows of RGBA floats to Width by Height, larger or smaller, each texel the average of the source area it covers, reading each row
// once from GetRow(Row), which returns its SourceWidth texels
template<typename GetRowType>
static void ResampleRows(int32 SourceWidth, int32 SourceHeight, int32 Width, int32 Height, const GetRowType& GetRow, FImageLevel& OutLevel)
{
    TRACE_SCOPE(TEXT("Texture: resample"));
    FResampleSpans Columns;
    FResampleSpans Rows;
    GetResampleSpans(SourceWidth, Width, Columns);
    GetResampleSpans(SourceHeight, Height, Rows);

    OutLevel.Width  = Width;
    OutLevel.Height = Height;
    OutLevel.Pixels.Clear();
    OutLevel.Colors.Reset(int64(Width) * Height * 4, 0.0f);

    TArray<float> Narrowed;
    for (int32 Row = 0; Row < SourceHeight; ++Row)
    {
        const float* Source = GetRow(Row);
        Narrowed.Reset(Width * 4, 0.0f);
        for (int32 Column = 0; Column < SourceWidth; ++Column)
        {
            const float* Color = Source + int64(Column) * 4;
            float*       Into  = Narrowed.Data() + int64(Columns.First[Column]) * 4;
            for (int32 Span = Columns.Offsets[Column]; Span < Columns.Offsets[Column + 1]; ++Span, Into += 4)
            {
                const float Share = Columns.Shares[Span];
                for (int32 Channel = 0; Channel < 4; ++Channel)
                {
                    Into[Channel] += Color[Channel] * Share;
                }
            }
        }

        float* Into = OutLevel.Colors.Data() + int64(Rows.First[Row]) * Width * 4;
        for (int32 Span = Rows.Offsets[Row]; Span < Rows.Offsets[Row + 1]; ++Span, Into += int64(Width) * 4)
        {
            const float Share = Rows.Shares[Span];
            for (int32 Index = 0; Index < Width * 4; ++Index)
            {
                Into[Index] += Narrowed[Index] * Share;
            }
        }
    }
}

// A level resampled to Width by Height, each texel its area's average: in linear light for sRGB colour and as unit vectors for normals, as
// the mips are made
static void ResizeLevel(const FImageLevel& Source, int32 Width, int32 Height, ETextureUsage Usage, bool bSRGB, FImageLevel& OutLevel)
{
    if (!Source.Colors.IsEmpty())
    {
        const auto GetRow = [&Source](int32 Y)
        {
            return Source.Colors.Data() + int64(Y) * Source.Width * 4;
        };

        ResampleRows(Source.Width, Source.Height, Width, Height, GetRow, OutLevel);
        return;
    }

    TArray<float> Row;
    Row.ResizeUninitialized(Source.Width * 4);
    const auto GetRow = [&Source, &Row, Usage, bSRGB](int32 Y)
    {
        const uint8* Texels = Source.Pixels.Data() + int64(Y) * Source.Width * 4;
        for (int32 Index = 0; Index < Source.Width * 4; ++Index)
        {
            const bool bAlpha = Index % 4 == 3;
            if (!bAlpha && Usage == ETextureUsage::Normal)
            {
                Row[Index] = static_cast<float>(Texels[Index]) / 127.5f - 1.0f;
            }
            else
            {
                Row[Index] = !bAlpha && bSRGB ? SRGBToLinear(Texels[Index]) : static_cast<float>(Texels[Index]) / 255.0f;
            }
        }

        return static_cast<const float*>(Row.Data());
    };

    FImageLevel Linear;
    ResampleRows(Source.Width, Source.Height, Width, Height, GetRow, Linear);

    static const FLinearToSRGBTable EncodeTable;
    OutLevel.Width  = Width;
    OutLevel.Height = Height;
    OutLevel.Colors.Clear();
    OutLevel.Pixels.ResizeUninitialized(int64(Width) * Height * 4);
    for (int64 Texel = 0; Texel < int64(Width) * Height; ++Texel)
    {
        const float* Color       = Linear.Colors.Data() + Texel * 4;
        uint8*       Destination = OutLevel.Pixels.Data() + Texel * 4;
        if (Usage == ETextureUsage::Normal)
        {
            const float Length = Math::Sqrt(Color[0] * Color[0] + Color[1] * Color[1] + Color[2] * Color[2]);
            const float Scale  = (Length > 0.0f) ? (1.0f / Length) : 0.0f;
            for (int32 Channel = 0; Channel < 3; ++Channel)
            {
                Destination[Channel] = ToByte(Color[Channel] * Scale * 0.5f + 0.5f);
            }
        }
        else
        {
            for (int32 Channel = 0; Channel < 3; ++Channel)
            {
                Destination[Channel] = bSRGB ? EncodeTable.Encode(Color[Channel]) : ToByte(Color[Channel]);
            }
        }

        Destination[3] = ToByte(Color[3]);
    }
}

// The nearest size that's whole blocks, at least one, and otherwise at most MaxSize, which Size is
static int32 RoundToBlocks(int32 Size, int32 MaxSize)
{
    const int32 Nearest = (Size + TextureAssets::BlockSize / 2) / TextureAssets::BlockSize;
    return Math::Max(Math::Min(Nearest, MaxSize / TextureAssets::BlockSize), 1) * TextureAssets::BlockSize;
}

// A Radiance picture's texels as RGBA floats, or as bytes the way an OpenEXR's are, shrunk to Width on the way when that's narrower
static void DecodeRadiance(const FRadianceImage& Image, bool bFloat, bool bSRGB, int32 Width, FImageLevel& OutLevel)
{
    TRACE_SCOPE(TEXT("Texture: decode Radiance"));
    if (Width < Image.Width)
    {
        TArray64<float> Row;
        Row.ResizeUninitialized(int64(Image.Width) * 4);
        const auto GetRow = [&Image, &Row](int32 Y)
        {
            Radiance::GetRowColors(Image, Y, Row.Data());
            return static_cast<const float*>(Row.Data());
        };

        ResampleRows(Image.Width, Image.Height, Width, GetShrunkHeight(Image.Width, Image.Height, Width), GetRow, OutLevel);
    }
    else
    {
        OutLevel.Width  = Image.Width;
        OutLevel.Height = Image.Height;
        OutLevel.Colors.ResizeUninitialized(int64(Image.Width) * Image.Height * 4);
        for (int32 Y = 0; Y < Image.Height; ++Y)
        {
            Radiance::GetRowColors(Image, Y, OutLevel.Colors.Data() + int64(Y) * Image.Width * 4);
        }
    }

    if (!bFloat)
    {
        ColorsToPixels(OutLevel.Colors, bSRGB, OutLevel.Pixels);
        OutLevel.Colors.Clear(true);
    }
}

// A level as a mip of Format; RGBA bytes are already that, so they're moved rather than copied
static void ConvertLevel(FImageLevel& Level, ETextureFormat Format, FTextureMip& OutMip)
{
    TRACE_SCOPE(TEXT("Texture: convert level"));
    const int64 NumTexels = int64(Level.Width) * Level.Height;

    OutMip.Width  = Level.Width;
    OutMip.Height = Level.Height;
    if (Format == ETextureFormat::R8G8B8A8_UNorm)
    {
        OutMip.Data = ::Move(Level.Pixels);
        return;
    }

    OutMip.Data.ResizeUninitialized(static_cast<int64>(TextureAssets::GetMipSize(Format, Level.Width, Level.Height)));

    if (Format == ETextureFormat::R8_UNorm)
    {
        for (int64 Index = 0; Index < NumTexels; ++Index)
        {
            OutMip.Data[Index] = Level.Pixels[Index * 4];
        }
    }
    else
    {
        uint16*     Halves    = reinterpret_cast<uint16*>(OutMip.Data.Data());
        const int64 RowValues = int64(Level.Width) * 4;
        Tasks::ParallelForRange(Level.Height, [&](int32 Begin, int32 End)
        {
            TArray<float> Row;
            Row.Resize(static_cast<int32>(RowValues));
            for (int64 Y = Begin; Y < End; ++Y)
            {
                const float* Values = Level.Colors.Data() + Y * RowValues;
                for (int32 Value = 0; Value < Row.Size(); ++Value)
                {
                    Row[Value] = Math::Clamp(Values[Value], 0.0f, MaxHalfValue);
                }

                FFloat16::FromFloats(Row.Data(), Halves + Y * RowValues, RowValues);
            }
        }, GetRowsPerJob(Level.Width));
    }
}

static bool EncodeThumbnail(const FImageLevel& Level, ETextureUsage Usage, TArray<uint8>& OutPng)
{
    TRACE_SCOPE(TEXT("Texture: thumbnail"));
    const int32 NumTexels = Level.Width * Level.Height;

    TArray<uint8> Pixels;
    Pixels.ResizeUninitialized(NumTexels * 4);

    for (int32 Index = 0; Index < NumTexels; ++Index)
    {
        uint8* Destination = &Pixels[Index * 4];
        if (Usage == ETextureUsage::HDR)
        {
            for (int32 Channel = 0; Channel < 3; ++Channel)
            {
                const float Value = Math::Max(Level.Colors[Index * 4 + Channel], 0.0f);
                Destination[Channel] = ToByte(LinearToSRGB(Value / (1.0f + Value)));
            }

            Destination[3] = 255;
            continue;
        }

        const uint8* Source = &Level.Pixels[Index * 4];
        for (int32 Channel = 0; Channel < 3; ++Channel)
        {
            Destination[Channel] = (Usage == ETextureUsage::Single) ? Source[0] : Source[Channel];
        }

        Destination[3] = (Usage == ETextureUsage::Color) ? Source[3] : 255;
    }

    TArray64<uint8> Bytes;
    FString         Error;
    if (!PNG::Write(FImageView(Pixels.Data(), Level.Width, Level.Height), Bytes, Error))
    {
        return false;
    }

    OutPng.Reset(Bytes.Data(), static_cast<int32>(Bytes.Size()));
    return true;
}

static bool HasMipSizes(const TArray<FTextureMip>& Mips, const TArray<FTextureMip>& SourceMips, ETextureFormat Format)
{
    if (Mips.Size() != SourceMips.Size())
    {
        return false;
    }

    for (int32 Index = 0; Index < Mips.Size(); ++Index)
    {
        const FTextureMip& Mip = Mips[Index];
        if (Mip.Width != SourceMips[Index].Width || Mip.Height != SourceMips[Index].Height || Mip.Data.Size() != TextureAssets::GetMipSize(Format, Mip.Width, Mip.Height))
        {
            return false;
        }
    }

    return true;
}

// What a file says about its colours that the import doesn't apply: an ICC profile other than sRGB, for colour samples only, as a normal
// map's or a mask's bytes are data whatever profile an editor embedded
static void AddICCWarning(const TArray<uint8>& Profile, bool bColorSamples, FTextureBuildJob& Job)
{
    if (Profile.IsEmpty() || !bColorSamples)
    {
        return;
    }

    FICCProfile Info;
    FString     Error;
    if (!ICC::Read(Profile.Data(), static_cast<uint64>(Profile.Size()), Info, Error))
    {
        Job.Warnings.Add(FString::Printf(TEXT("'%s' has an ICC profile that can't be read (%s), so its colours are taken as sRGB"), *Job.SourcePath, *Error));
    }
    else if (!ICC::IsSRGB(Info))
    {
        const FString Name = Info.Description.IsEmpty() ? FString(TEXT("without a description")) : FString::Printf(TEXT("'%s'"), *Info.Description);
        Job.Warnings.Add(FString::Printf(TEXT("'%s' has an ICC profile, %s, that isn't applied, so its colours are taken as sRGB"), *Job.SourcePath, *Name));
    }
}

// An Exif orientation other than as stored isn't applied: a model's UVs are laid out on the stored image, as DCC tools show it
static void AddOrientationWarning(uint16 Orientation, FTextureBuildJob& Job)
{
    if (Orientation > 1)
    {
        Job.Warnings.Add(FString::Printf(TEXT("'%s' says in its Exif to be shown %s, which isn't applied: it's imported as stored"), *Job.SourcePath,
            Exif::DescribeOrientation(Orientation)));
    }
}

// A PNG's cICP chunk says all there is; without it an ICC profile does, then an sRGB chunk, and then gAMA and cHRM, as the PNG
// specification orders them. gAMA is checked against the curve the texture is read with
static void AddPNGColorWarnings(const FPNGImage& Image, bool bColorSamples, bool bReadAsSRGB, FTextureBuildJob& Job)
{
    static constexpr float SRGBGamma          = 1.0f / 2.2f;
    static constexpr float GammaTolerance     = 0.01f;
    static constexpr float PrimariesTolerance = 0.01f;

    AddOrientationWarning(Image.Orientation, Job);
    for (const FString& Warning : Image.Warnings)
    {
        Job.Warnings.Add(FString::Printf(TEXT("'%s': %s"), *Job.SourcePath, *Warning));
    }

    if (!bColorSamples)
    {
        return;
    }

    if (Image.CodingPoints.HasValue())
    {
        // Rec. 709's primaries with sRGB's curve or none, as RGB of the full range
        const FPNGCodingPoints Points = Image.CodingPoints.GetValue();
        if (Points.Primaries != 1 || Points.Transfer != (bReadAsSRGB ? 13 : 8) || Points.Matrix != 0 || !Points.bFullRange)
        {
            Job.Warnings.Add(FString::Printf(TEXT("'%s' says in its cICP chunk its colours are in H.273's %u/%u/%u, which isn't applied: it's read as %s"), *Job.SourcePath,
                uint32(Points.Primaries), uint32(Points.Transfer), uint32(Points.Matrix), bReadAsSRGB ? TEXT("sRGB") : TEXT("linear")));
        }

        return;
    }

    if (!Image.ICCProfile.IsEmpty())
    {
        AddICCWarning(Image.ICCProfile, bColorSamples, Job);
        return;
    }

    if (Image.SRGBIntent.HasValue())
    {
        return;
    }

    if (Image.Gamma.HasValue())
    {
        const float Gamma    = Image.Gamma.GetValue();
        const float Expected = bReadAsSRGB ? SRGBGamma : 1.0f;
        if (Math::Abs(Gamma - Expected) > GammaTolerance)
        {
            Job.Warnings.Add(FString::Printf(TEXT("'%s' says in its gAMA chunk it was encoded with gamma %.5f, which isn't applied: it's read as %s"), *Job.SourcePath,
                Gamma, bReadAsSRGB ? TEXT("sRGB") : TEXT("linear")));
        }
    }

    if (Image.Chromaticities.HasValue())
    {
        const FChromaticities Found = Image.Chromaticities.GetValue();
        const FChromaticities SRGB;
        const FChromaticity   Pairs[4][2] = { { Found.Red, SRGB.Red }, { Found.Green, SRGB.Green }, { Found.Blue, SRGB.Blue }, { Found.White, SRGB.White } };
        for (const FChromaticity (&Pair)[2] : Pairs)
        {
            if (Math::Abs(Pair[0].X - Pair[1].X) > PrimariesTolerance || Math::Abs(Pair[0].Y - Pair[1].Y) > PrimariesTolerance)
            {
                Job.Warnings.Add(FString::Printf(TEXT("'%s' names primaries or a white point other than sRGB's in its cHRM chunk, which aren't converted"), *Job.SourcePath));
                break;
            }
        }
    }
}

static bool BuildTexture(FTextureBuildJob& Job, bool bCanCompress, FTextureAssetData& OutTexture, bool& bOutCompress)
{
    TRACE_SCOPE(TEXT("Texture: build"));
    TArray64<uint8> FileBytes;
    if (Job.SourceBytes.IsEmpty())
    {
        TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Job.SourcePath);
        if (!FileHandle || !File::ReadFile(FileHandle.Get(), FileBytes) || FileBytes.IsEmpty())
        {
            Job.Error = FString::Printf(TEXT("Couldn't read '%s'"), *Job.SourcePath);
            return false;
        }
    }

    const TArray64<uint8>& Bytes = Job.SourceBytes.IsEmpty() ? FileBytes : Job.SourceBytes;

    int32 Width    = 0;
    int32 Height   = 0;
    int32 Channels = 0;

    // An EXR's default picture guesses the usage; the Layer setting can pick another
    FEXRFile   EXR;
    FEXRLayer  EXRLayer;
    const bool bEXR = OpenEXR::IsEXR(Bytes.Data(), static_cast<uint64>(Bytes.Size()));

    // A DDS's own mips are taken unless asked otherwise, and its blocks kept when the asset holds them
    FDDSFile   DDSFile;
    const bool bDDS = !bEXR && DDS::IsDDS(Bytes.Data(), static_cast<uint64>(Bytes.Size()));

    FTIFFImage TIFFImage;
    const bool bTIFF = !bEXR && !bDDS && TIFF::IsTIFF(Bytes.Data(), static_cast<uint64>(Bytes.Size()));

    FRadianceImage RadianceImage;
    const bool     bRadiance = !bEXR && !bDDS && !bTIFF && Radiance::IsRadiance(Bytes.Data(), static_cast<uint64>(Bytes.Size()));

    FPNGImage  PNGImage;
    const bool bPNG = !bEXR && !bDDS && !bTIFF && !bRadiance && PNG::IsPNG(Bytes.Data(), static_cast<uint64>(Bytes.Size()));

    FJPEGImage JPEGImage;
    const bool bJPEG = !bEXR && !bDDS && !bTIFF && !bRadiance && !bPNG && JPEG::IsJPEG(Bytes.Data(), static_cast<uint64>(Bytes.Size()));

    FBMPImage  BMPImage;
    const bool bBMP = !bEXR && !bDDS && !bTIFF && !bRadiance && !bPNG && !bJPEG && BMP::IsBMP(Bytes.Data(), static_cast<uint64>(Bytes.Size()));

    FPSDImage  PSDImage;
    const bool bPSD = !bEXR && !bDDS && !bTIFF && !bRadiance && !bPNG && !bJPEG && !bBMP && PSD::IsPSD(Bytes.Data(), static_cast<uint64>(Bytes.Size()));

    FPICImage  PICImage;
    const bool bPIC = !bEXR && !bDDS && !bTIFF && !bRadiance && !bPNG && !bJPEG && !bBMP && !bPSD && PIC::IsPIC(Bytes.Data(), static_cast<uint64>(Bytes.Size()));

    FPNMImage  PNMImage;
    const bool bPNM = !bEXR && !bDDS && !bTIFF && !bRadiance && !bPNG && !bJPEG && !bBMP && !bPSD && !bPIC && PNM::IsPNM(Bytes.Data(), static_cast<uint64>(Bytes.Size()));

    FGIFImage  GIFImage;
    const bool bGIF = !bEXR && !bDDS && !bTIFF && !bRadiance && !bPNG && !bJPEG && !bBMP && GIF::IsGIF(Bytes.Data(), static_cast<uint64>(Bytes.Size()));

    // TGA has no signature, so it's tried once every format that has one has turned the file down
    FTGAImage  TGAImage;
    const bool bTGA = !bEXR && !bDDS && !bTIFF && !bRadiance && !bPNG && !bJPEG && !bBMP && !bPSD && !bPIC && !bPNM && !bGIF && TGA::IsTGA(Bytes.Data(), static_cast<uint64>(Bytes.Size()));
    if (bEXR)
    {
        if (!OpenEXR::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), EXR, Job.Error) || !FlattenEXRDeepParts(EXR, Job.Error) || !FindEXRLayer(EXR, FString(), FString(), EXRLayer, Job.Error))
        {
            Job.Error = FString::Printf(TEXT("'%s' isn't an OpenEXR image that can be read: %s"), *Job.SourcePath, *Job.Error);
            return false;
        }

        GetEXRDisplaySize(EXR.Parts[EXRLayer.PartIndex].Header, Width, Height);
        Channels = CountEXRColorChannels(EXRLayer);
    }
    else if (bDDS)
    {
        if (!DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), DDSFile, Job.Error))
        {
            Job.Error = FString::Printf(TEXT("'%s' isn't a DDS image that can be read: %s"), *Job.SourcePath, *Job.Error);
            return false;
        }

        // An environment's cube map, or a cube map array's that the ArrayLayer setting picks, is unwrapped into a panorama; whether the rest
        // is one image waits for that setting
        const bool bCube = DDSFile.bCube && Job.bPanorama;
        if (bCube && DDSFile.Width != DDSFile.Height)
        {
            Job.Error = FString::Printf(TEXT("'%s' is a cube map whose faces are %dx%d, which aren't square"), *Job.SourcePath, DDSFile.Width, DDSFile.Height);
            return false;
        }

        Width    = bCube ? DDSFile.Width * 4 : DDSFile.Width;
        Height   = bCube ? DDSFile.Width * 2 : DDSFile.Height;
        Channels = DDS::GetNumChannels(DDSFile);
    }
    else if (bTIFF)
    {
        // The first page, or the one the Page setting picks, which is taken ahead of the other settings as what it holds guides them
        const FJsonValue* PageSetting = Job.Settings.IsObject() ? Job.Settings.Find(TEXT("Page")) : nullptr;
        int64             Page        = 0;
        if (PageSetting && (!PageSetting->TryGetInt64(Page) || Page < 0 || Page > TNumericLimits<int32>::Max()))
        {
            Page = 0;
        }

        if (!TIFF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, TIFFImage, Job.Error, static_cast<int32>(Page)))
        {
            Job.Error = Page == 0 ? FString::Printf(TEXT("'%s' isn't a TIFF image that can be read: %s"), *Job.SourcePath, *Job.Error)
                                  : FString::Printf(TEXT("The settings for '%s' aren't valid: %s"), *Job.SourcePath, *Job.Error);
            return false;
        }

        Width    = TIFFImage.Width;
        Height   = TIFFImage.Height;
        Channels = TIFFImage.NumChannels;
    }
    else if (bRadiance)
    {
        if (!Radiance::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, RadianceImage, Job.Error))
        {
            Job.Error = FString::Printf(TEXT("'%s' isn't a Radiance image that can be read: %s"), *Job.SourcePath, *Job.Error);
            return false;
        }

        Width    = RadianceImage.Width;
        Height   = RadianceImage.Height;
        Channels = 3;
        if (RadianceImage.PixelAspect != 1.0f)
        {
            Job.Warnings.Add(FString::Printf(TEXT("'%s' says its pixels are %g times as tall as they're wide, which isn't applied: they're read as square"), *Job.SourcePath, RadianceImage.PixelAspect));
        }
    }
    else if (bPNG)
    {
        if (!PNG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, PNGImage, Job.Error))
        {
            Job.Error = FString::Printf(TEXT("'%s' isn't a PNG image that can be read: %s"), *Job.SourcePath, *Job.Error);
            return false;
        }

        Width    = PNGImage.Width;
        Height   = PNGImage.Height;
        Channels = PNGImage.NumChannels;
    }
    else if (bJPEG)
    {
        if (!JPEG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, JPEGImage, Job.Error))
        {
            Job.Error = FString::Printf(TEXT("'%s' isn't a JPEG image that can be read: %s"), *Job.SourcePath, *Job.Error);
            return false;
        }

        Width    = JPEGImage.Width;
        Height   = JPEGImage.Height;
        Channels = JPEGImage.NumChannels;
    }
    else if (bBMP)
    {
        if (!BMP::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, BMPImage, Job.Error))
        {
            Job.Error = FString::Printf(TEXT("'%s' isn't a BMP image that can be read: %s"), *Job.SourcePath, *Job.Error);
            return false;
        }

        Width    = BMPImage.Width;
        Height   = BMPImage.Height;
        Channels = BMPImage.NumChannels;
    }
    else if (bPSD)
    {
        // The composite, or the layer the Layer setting names, which is taken ahead of the other settings as its channels guide them
        const FJsonValue* LayerSetting = Job.Settings.IsObject() ? Job.Settings.Find(TEXT("Layer")) : nullptr;
        FString           PSDLayer;
        if (LayerSetting && !LayerSetting->TryGetString(PSDLayer))
        {
            PSDLayer.Clear();
        }

        if (!PSD::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, PSDImage, Job.Error, PSDLayer))
        {
            Job.Error = PSDLayer.IsEmpty() ? FString::Printf(TEXT("'%s' isn't a Photoshop document that can be read: %s"), *Job.SourcePath, *Job.Error)
                                           : FString::Printf(TEXT("The layer '%s' of '%s' can't be read: %s"), *PSDLayer, *Job.SourcePath, *Job.Error);
            return false;
        }

        Width    = PSDImage.Width;
        Height   = PSDImage.Height;
        Channels = PSDImage.NumChannels;
    }
    else if (bPIC || bPNM)
    {
        const bool bRead = bPIC ? PIC::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, PICImage, Job.Error)
                                : PNM::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, PNMImage, Job.Error);
        if (!bRead)
        {
            Job.Error = FString::Printf(TEXT("'%s' isn't a %s image that can be read: %s"), *Job.SourcePath, bPIC ? TEXT("Softimage PIC") : TEXT("Netpbm"), *Job.Error);
            return false;
        }

        Width    = bPIC ? PICImage.Width : PNMImage.Width;
        Height   = bPIC ? PICImage.Height : PNMImage.Height;
        Channels = bPIC ? PICImage.NumChannels : PNMImage.NumChannels;
    }
    else if (bGIF)
    {
        // Which frame is read once the settings are; until then the first says how large it is
        if (!GIF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, 0, GIFImage, Job.Error))
        {
            Job.Error = FString::Printf(TEXT("'%s' isn't a GIF image that can be read: %s"), *Job.SourcePath, *Job.Error);
            return false;
        }

        Width    = GIFImage.Width;
        Height   = GIFImage.Height;
        Channels = GIFImage.NumChannels;
    }
    else if (bTGA)
    {
        if (!TGA::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, TGAImage, Job.Error))
        {
            Job.Error = FString::Printf(TEXT("'%s' isn't a TGA image that can be read: %s"), *Job.SourcePath, *Job.Error);
            return false;
        }

        Width    = TGAImage.Width;
        Height   = TGAImage.Height;
        Channels = TGAImage.NumChannels;
    }
    else
    {
        Job.Error = FString::Printf(TEXT("'%s' isn't an image in a format that can be imported (OpenEXR, DDS, TIFF, Radiance, PNG, JPEG, BMP, PSD, PIC, Netpbm, GIF or TGA)"), *Job.SourcePath);
        return false;
    }

    // A panorama is shrunk to PanoramaWidth as it's decoded, so only a texture is held to the largest size one can be
    const bool bShrinksToFit = Job.bPanorama && Job.PanoramaWidth > 0;
    const auto CheckSize     = [&]()
    {
        FString Reason;
        if (bShrinksToFit && !ImageMemory::CheckSize(Width, Height, Reason))
        {
            Job.Error = FString::Printf(TEXT("'%s' can't be imported: %s"), *Job.SourcePath, *Reason);
            return false;
        }

        if (!bShrinksToFit && (Width > MaxTextureSize || Height > MaxTextureSize))
        {
            Job.Error = FString::Printf(TEXT("'%s' is %dx%d, larger than the %d pixels a texture can be"), *Job.SourcePath, Width, Height, MaxTextureSize);
            return false;
        }

        return true;
    };

    if (!CheckSize())
    {
        return false;
    }

    // An EXR is a float image unless its name says it holds normals, masks or one channel, like a .hdr otherwise
    const bool    bHDR         = bDDS ? DDS::IsHDR(DDSFile) : (bTIFF ? TIFFImage.bHDR : (bRadiance || (bPSD && PSDImage.Depth == 32) || (bPNM && PNMImage.MaxValue == 0)));
    ETextureUsage DefaultUsage = FTextureAssetFactory::GuessUsage(Job.SourcePath, Channels, bHDR);
    if (bEXR && DefaultUsage == ETextureUsage::Color)
    {
        DefaultUsage = ETextureUsage::HDR;
    }

    // NVIDIA's tools mark a normal map in a DDS, whatever it's called
    if (bDDS && DDSFile.bNormalMap)
    {
        DefaultUsage = ETextureUsage::Normal;
    }

    FTextureImportSettings Settings;
    if (!FTextureAssetFactory::ReadSettings(Job.Settings, DefaultUsage, bDDS, Settings, Job.Error))
    {
        Job.Error = FString::Printf(TEXT("The settings for '%s' aren't valid: %s"), *Job.SourcePath, *Job.Error);
        return false;
    }

    // A texture is one 2D image, a layer of an array or a cube map's face as the ArrayLayer setting picks, an array's first without it; an
    // environment is a 2D panorama or a cube map, an array's that the setting picks, its first without it
    int32 DDSLayer = 0;
    if (bDDS)
    {
        const bool  bCube     = DDSFile.bCube && Job.bPanorama;
        const bool  bLayer    = Job.bPanorama ? DDSFile.ArraySize > 1 || Settings.ArrayLayer >= 0 : Settings.ArrayLayer >= 0 || (DDSFile.ArraySize > 1 && !DDSFile.bCube);
        const int32 NumLayers = Job.bPanorama ? static_cast<int32>(DDSFile.ArraySize) : DDS::GetNumLayers(DDSFile);
        if (DDSFile.Dimension != EDDSDimension::Texture2D || (!bCube && !bLayer && (DDSFile.ArraySize > 1 || DDSFile.bCube)))
        {
            Job.Error = FString::Printf(TEXT("'%s' is %s, which %s"), *Job.SourcePath, *DescribeDDSShape(DDSFile),
                Job.bPanorama ? TEXT("an environment can't be made from") : (DDSFile.bCube && DDSFile.ArraySize == 1 ? TEXT("imports as an environment, not a texture, unless an ArrayLayer setting picks a face") : TEXT("a texture can't hold")));
            return false;
        }

        if (bLayer && Settings.ArrayLayer >= NumLayers)
        {
            Job.Error = FString::Printf(TEXT("The settings for '%s' aren't valid: it's %s, of %d %s, so it has no %s %d"), *Job.SourcePath, *DescribeDDSShape(DDSFile), NumLayers,
                                       bCube ? TEXT("cube maps") : TEXT("layers"), bCube ? TEXT("cube map") : TEXT("layer"), Settings.ArrayLayer);
            return false;
        }

        if (bLayer && Settings.ArrayLayer < 0 && NumLayers > 1)
        {
            Job.Warnings.Add(FString::Printf(TEXT("'%s' is %s, of which the import takes the first, as no ArrayLayer setting picks another"), *Job.SourcePath, *DescribeDDSShape(DDSFile)));
        }

        DDSLayer = bLayer ? Math::Max(Settings.ArrayLayer, 0) : 0;

        // The settings can say the colour is straight or premultiplied whatever the header says
        if (Settings.SourceAlpha != ETextureSourceAlpha::Source)
        {
            DDSFile.AlphaMode = Settings.SourceAlpha == ETextureSourceAlpha::Premultiplied ? EDDSAlphaMode::Premultiplied : EDDSAlphaMode::Straight;
        }
    }

    if (bTIFF && Settings.Page == 0 && TIFFImage.NumPages > 1)
    {
        Job.Warnings.Add(FString::Printf(TEXT("'%s' has %d pages, of which the import takes the first, as no Page setting picks another"), *Job.SourcePath, TIFFImage.NumPages));
    }

    // An EXR's view and layer as the settings pick them; a file of several views takes its default one, which is said
    if (bEXR && Settings.View.IsEmpty() && OpenEXR::GetViews(EXR).Size() > 1)
    {
        Job.Warnings.Add(FString::Printf(TEXT("'%s' has %d views, of which the import takes its default, '%s', as no View setting picks another"), *Job.SourcePath,
                                         OpenEXR::GetViews(EXR).Size(), *OpenEXR::GetViews(EXR)[0]));
    }

    if (bEXR && (!Settings.Layer.IsEmpty() || !Settings.View.IsEmpty()))
    {
        if (!FindEXRLayer(EXR, Settings.View, Settings.Layer, EXRLayer, Job.Error))
        {
            Job.Error = FString::Printf(TEXT("The settings for '%s' aren't valid: %s"), *Job.SourcePath, *Job.Error);
            return false;
        }

        GetEXRDisplaySize(EXR.Parts[EXRLayer.PartIndex].Header, Width, Height);
        Channels = CountEXRColorChannels(EXRLayer);
        if (!CheckSize())
        {
            return false;
        }
    }

    if (bEXR && Settings.Layer.IsEmpty() && OpenEXR::FindLayers(EXR, Settings.View).Size() > 1)
    {
        const FString Imported = GetEXRLayerName(EXR, EXRLayer);
        Job.Warnings.Add(FString::Printf(TEXT("'%s' has %d layers, of which the import takes %s, as no Layer setting picks another"), *Job.SourcePath, OpenEXR::FindLayers(EXR, Settings.View).Size(),
                                         Imported.IsEmpty() ? TEXT("the unnamed one") : *(FString(TEXT("'")) + Imported + TEXT("'"))));
    }

    // An OpenEXR cube map becomes a panorama four faces wide and two tall, as UnwrapEXRCube makes it, which is larger than the faces
    Job.SourceWidth  = Width;
    Job.SourceHeight = Height;
    if (bEXR && Job.bPanorama)
    {
        const TOptional<EEXREnvMap>& EnvMap = EXR.Parts[EXRLayer.PartIndex].Header.EnvMap;
        if (EnvMap.HasValue() && EnvMap.GetValue() == EEXREnvMap::Cube)
        {
            const int32 FaceSize = GetEXRFaceSize(Width, Height);
            if (FaceSize < 1)
            {
                Job.Error = FString::Printf(TEXT("'%s' is a cube map of %dx%d, too small for its six faces"), *Job.SourcePath, Width, Height);
                return false;
            }

            if (Width != FaceSize || Height != FaceSize * 6)
            {
                Job.Warnings.Add(FString::Printf(TEXT("'%s' is a cube map of %dx%d, which isn't six square faces, so they're read as the first %d pixels across of every %d rows"),
                                                 *Job.SourcePath, Width, Height, FaceSize, FaceSize));
            }

            Job.SourceWidth  = FaceSize * 4;
            Job.SourceHeight = FaceSize * 2;
        }
    }

    // A panorama wider than the environment bakes from is shrunk as it's decoded, a Radiance one a row at a time from its texels
    const bool bShrinkPanorama = Job.bPanorama && Job.PanoramaWidth > 0 && Job.SourceWidth > Job.PanoramaWidth;

    // An EXR's own mips replace the generated ones when asked for and it stores the whole chain
    TArray<int32> EXRLevels = { 0 };
    if (bEXR && Settings.bGenerateMips && Settings.bUseSourceMips && !FindEXRMips(EXR.Parts[EXRLayer.PartIndex], EXRLevels))
    {
        EXRLevels = { 0 };
    }

    // The mips the asset keeps start where MaxResolution is met, and never above what every RHI loads
    const int32 MaxResolution = Settings.MaxResolution > 0 ? Math::Min(Settings.MaxResolution, MaxImportResolution) : MaxImportResolution;
    int32 FirstMip = 0;
    while (Math::Max(Math::Max(Width >> FirstMip, 1), Math::Max(Height >> FirstMip, 1)) > MaxResolution)
    {
        ++FirstMip;
    }

    // Where the cap rather than the settings leaves mips out, the import says so
    if (Math::Max(Width, Height) > MaxImportResolution && (Settings.MaxResolution <= 0 || Settings.MaxResolution > MaxImportResolution))
    {
        Job.Warnings.Add(FString::Printf(TEXT("'%s' is %dx%d, larger than the %d a texture imports at, so it's shrunk to fit"), *Job.SourcePath, Width, Height, MaxImportResolution));
    }

    // A DDS's blocks are kept, with its own mips, when the usage takes its format, it has the whole chain and the first mip kept is whole
    // blocks; otherwise it's decoded and built like any image
    const ETextureFormat DDSBlockFormat = bDDS && !Job.bPanorama ? GetDDSBlockFormat(DDSFile.Format) : ETextureFormat::Unknown;
    const int32           NumChainMips   = bDDS ? static_cast<int32>(Math::MaxMipLevelsFromExtent(static_cast<uint32>(DDSFile.Width), static_cast<uint32>(DDSFile.Height), 1)) : 1;
    const bool            bWholeChain    = bDDS && DDSFile.NumMips == NumChainMips;
    const FChannelSwizzle DDSSwizzle     = bDDS ? GetDDSSwizzle(DDSFile) : FChannelSwizzle();
    const bool            bDDSBC3        = bDDS && (DDSFile.Format == 77 || DDSFile.Format == 78);
    const bool            bPremultiplied = bDDS && DDSFile.AlphaMode == EDDSAlphaMode::Premultiplied;
    const bool bKeepBlocks = DDSBlockFormat != ETextureFormat::Unknown && !DDSSwizzle.bSwizzled && !bPremultiplied && CanKeepDDSBlocks(DDSBlockFormat, Settings.Usage) && Settings.bCompress && Settings.bUseSourceMips &&
        DDSLayer == 0 && !Settings.bIgnoreAlpha && !Settings.bFlipGreen &&
        bWholeChain && FirstMip < DDSFile.NumMips && ((DDSFile.Width >> FirstMip) % TextureAssets::BlockSize) == 0 && ((DDSFile.Height >> FirstMip) % TextureAssets::BlockSize) == 0;

    // Two channels are red and green in a DDS or an OpenEXR, but grey and alpha in a DDS of luminance and in the other formats
    const bool          bRedGreen = bEXR || (bDDS && !(DDSFile.Format == 0 && DDSFile.Masks.Kind == EDDSMaskKind::Luminance));
    const bool          bFloat    = Settings.Usage == ETextureUsage::HDR;
    TArray<FImageLevel> Levels;

    // What a file says of its colours concerns textures of colour, read through the sRGB curve when an LDR image becomes HDR
    const bool bColorSamples = Settings.Usage == ETextureUsage::Color || Settings.Usage == ETextureUsage::HDR;
    const bool bReadAsSRGB   = Settings.Usage == ETextureUsage::HDR || Settings.bSRGB;
    bool       bDecoded      = true;
    int64      NumNonFinite  = 0;
    if (bKeepBlocks)
    {
        // Only their sizes until the thumbnail's level is known
        for (int32 Mip = 0; Mip < DDSFile.NumMips; ++Mip)
        {
            FImageLevel& Level = Levels.Emplace();
            Level.Width  = DDSFile.Surfaces[Mip].Width;
            Level.Height = DDSFile.Surfaces[Mip].Height;
        }
    }
    else if (bDDS)
    {
        if (Job.bPanorama && DDSFile.bCube)
        {
            bDecoded = UnwrapDDSCube(DDSFile, DDSLayer, Levels.Emplace(), NumNonFinite, Job.Error);
        }
        else
        {
            const int32 NumMips = Settings.bGenerateMips && Settings.bUseSourceMips && bWholeChain ? DDSFile.NumMips : 1;
            for (int32 Mip = 0; bDecoded && Mip < NumMips; ++Mip)
            {
                bDecoded = DecodeDDSLevel(DDSFile, DDSLayer, Mip, bFloat, Levels.Emplace(), NumNonFinite, Job.Error);
            }
        }
    }
    else if (bTIFF)
    {
        bDecoded = TIFF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, TIFFImage, Job.Error, Settings.Page);
        if (bDecoded)
        {
            if (!TIFFImage.Warning.IsEmpty())
            {
                Job.Warnings.Add(FString::Printf(TEXT("'%s': %s"), *Job.SourcePath, *TIFFImage.Warning));
            }

            AddICCWarning(TIFFImage.ICCProfile, bColorSamples, Job);
        }

        NumNonFinite += MakeFinite(TIFFImage.Colors);
        ConvertTIFFImage(::Move(TIFFImage), bFloat, Levels.Emplace());
    }
    else if (bEXR)
    {
        FMatrix3 ToRec709;
        if (!OpenEXR::GetRec709Matrix(EXR.Parts[EXRLayer.PartIndex].Header, ToRec709))
        {
            Job.Warnings.Add(FString::Printf(TEXT("'%s' names primaries and a white that don't make a colour space, so its colours are read as Rec. 709"), *Job.SourcePath));
        }

        for (int32 LevelIndex : EXRLevels)
        {
            bDecoded = bDecoded && DecodeEXR(EXR, EXRLayer, LevelIndex, bFloat, Settings.bSRGB, Settings.SourceAlpha != ETextureSourceAlpha::Straight, Levels.Emplace(), NumNonFinite, Job.Error);
        }

        // An environment's cube map becomes the panorama the environment bakes from
        const TOptional<EEXREnvMap>& EnvMap = EXR.Parts[EXRLayer.PartIndex].Header.EnvMap;
        if (bDecoded && Job.bPanorama && bFloat && EnvMap.HasValue() && EnvMap.GetValue() == EEXREnvMap::Cube)
        {
            FImageLevel Panorama;
            bDecoded = UnwrapEXRCube(Levels[0], Panorama, Job.Error);
            Levels.Clear();
            Levels.Add(::Move(Panorama));
        }
    }
    else if (bRadiance)
    {
        bDecoded = Radiance::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, RadianceImage, Job.Error);
        FileBytes.Clear(true);
        Job.SourceBytes.Clear(true);
        if (bDecoded)
        {
            DecodeRadiance(RadianceImage, bFloat, Settings.bSRGB, bShrinkPanorama ? Job.PanoramaWidth : RadianceImage.Width, Levels.Emplace());
        }

        RadianceImage = FRadianceImage();
    }
    else if (bPNG)
    {
        bDecoded = PNG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, PNGImage, Job.Error);
        FileBytes.Clear(true);
        Job.SourceBytes.Clear(true);
        if (bDecoded)
        {
            AddPNGColorWarnings(PNGImage, bColorSamples, bReadAsSRGB, Job);
            ConvertPNGImage(::Move(PNGImage), bFloat, Levels.Emplace());
        }
    }
    else if (bJPEG)
    {
        bDecoded = JPEG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, JPEGImage, Job.Error);
        FileBytes.Clear(true);
        Job.SourceBytes.Clear(true);
        if (bDecoded)
        {
            for (const FString& Warning : JPEGImage.Warnings)
            {
                Job.Warnings.Add(FString::Printf(TEXT("'%s': %s"), *Job.SourcePath, *Warning));
            }

            AddOrientationWarning(JPEGImage.Orientation, Job);
            AddICCWarning(JPEGImage.ICCProfile, bColorSamples, Job);
            ConvertJPEGImage(::Move(JPEGImage), bFloat, Levels.Emplace());
        }
    }
    else if (bBMP)
    {
        bDecoded = BMP::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, BMPImage, Job.Error);
        FileBytes.Clear(true);
        Job.SourceBytes.Clear(true);
        if (bDecoded)
        {
            for (const FString& Warning : BMPImage.Warnings)
            {
                Job.Warnings.Add(FString::Printf(TEXT("'%s': %s"), *Job.SourcePath, *Warning));
            }

            AddOrientationWarning(BMPImage.Orientation, Job);
            AddICCWarning(BMPImage.ICCProfile, bColorSamples, Job);
            ConvertRGBA8(::Move(BMPImage.Pixels), BMPImage.Width, BMPImage.Height, bFloat, Levels.Emplace());
        }
    }
    else if (bPSD)
    {
        bDecoded = PSD::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, PSDImage, Job.Error, Settings.Layer);
        FileBytes.Clear(true);
        Job.SourceBytes.Clear(true);
        if (bDecoded)
        {
            for (const FString& Warning : PSDImage.Warnings)
            {
                Job.Warnings.Add(FString::Printf(TEXT("'%s': %s"), *Job.SourcePath, *Warning));
            }

            AddICCWarning(PSDImage.ICCProfile, bColorSamples, Job);
            NumNonFinite += MakeFinite(PSDImage.Colors);
            ConvertDecodedImage(::Move(PSDImage.Pixels), ::Move(PSDImage.Samples), ::Move(PSDImage.Colors), PSDImage.Width, PSDImage.Height, bFloat, Levels.Emplace());
        }
    }
    else if (bPIC)
    {
        bDecoded = PIC::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, PICImage, Job.Error);
        FileBytes.Clear(true);
        Job.SourceBytes.Clear(true);
        if (bDecoded)
        {
            for (const FString& Warning : PICImage.Warnings)
            {
                Job.Warnings.Add(FString::Printf(TEXT("'%s': %s"), *Job.SourcePath, *Warning));
            }

            ConvertRGBA8(::Move(PICImage.Pixels), PICImage.Width, PICImage.Height, bFloat, Levels.Emplace());
        }
    }
    else if (bPNM)
    {
        bDecoded = PNM::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, PNMImage, Job.Error);
        FileBytes.Clear(true);
        Job.SourceBytes.Clear(true);
        if (bDecoded)
        {
            for (const FString& Warning : PNMImage.Warnings)
            {
                Job.Warnings.Add(FString::Printf(TEXT("'%s': %s"), *Job.SourcePath, *Warning));
            }

            NumNonFinite += MakeFinite(PNMImage.Colors);
            ConvertDecodedImage(::Move(PNMImage.Pixels), ::Move(PNMImage.Samples), ::Move(PNMImage.Colors), PNMImage.Width, PNMImage.Height, bFloat, Levels.Emplace());
        }
    }
    else if (bGIF)
    {
        bDecoded = GIF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, Settings.Frame, GIFImage, Job.Error);
        FileBytes.Clear(true);
        Job.SourceBytes.Clear(true);
        if (bDecoded)
        {
            for (const FString& Warning : GIFImage.Warnings)
            {
                Job.Warnings.Add(FString::Printf(TEXT("'%s': %s"), *Job.SourcePath, *Warning));
            }

            ConvertRGBA8(::Move(GIFImage.Pixels), GIFImage.Width, GIFImage.Height, bFloat, Levels.Emplace());
        }
    }
    else if (bTGA)
    {
        bDecoded = TGA::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, TGAImage, Job.Error);
        FileBytes.Clear(true);
        Job.SourceBytes.Clear(true);
        if (bDecoded)
        {
            for (const FString& Warning : TGAImage.Warnings)
            {
                Job.Warnings.Add(FString::Printf(TEXT("'%s': %s"), *Job.SourcePath, *Warning));
            }

            ConvertRGBA8(::Move(TGAImage.Pixels), TGAImage.Width, TGAImage.Height, bFloat, Levels.Emplace());
        }
    }

    EXR = FEXRFile();
    if (!bKeepBlocks)
    {
        DDSFile = FDDSFile();
    }

    if (!bDecoded)
    {
        Job.Error = FString::Printf(TEXT("'%s' couldn't be decoded: %s"), *Job.SourcePath, *Job.Error);
        return false;
    }

    for (FImageLevel& Level : Levels)
    {
        NumNonFinite += MakeFinite(Level.Colors);
    }

    if (NumNonFinite > 0)
    {
        Job.Warnings.Add(FString::Printf(TEXT("'%s' holds %lld values that aren't finite numbers, read as 0, or as %g for an infinity"), *Job.SourcePath, NumNonFinite, MaxHalfValue));
    }

    // A panorama wider than the environment bakes from is shrunk to that width, keeping its shape; a Radiance one already was
    if (bShrinkPanorama && Levels.Size() == 1 && Levels[0].Width > Job.PanoramaWidth && !Levels[0].Colors.IsEmpty())
    {
        const FImageLevel& Source = Levels[0];
        const auto         GetRow = [&Source](int32 Y)
        {
            return Source.Colors.Data() + int64(Y) * Source.Width * 4;
        };

        FImageLevel Shrunk;
        ResampleRows(Source.Width, Source.Height, Job.PanoramaWidth, GetShrunkHeight(Source.Width, Source.Height, Job.PanoramaWidth), GetRow, Shrunk);
        Levels[0] = ::Move(Shrunk);
    }

    // The environment maps a panorama's width to every direction around and its height from straight up to straight down
    if (Job.bPanorama && Job.SourceWidth != Job.SourceHeight * 2)
    {
        Job.Warnings.Add(FString::Printf(TEXT("'%s' is %dx%d rather than twice as wide as it's tall, so the sky is stretched to fit"), *Job.SourcePath, Job.SourceWidth,
                                         Job.SourceHeight));
    }

    // What the settings change of the image: colour a source of straight alpha by its format stores premultiplied divided by alpha, as
    // OpenEXR's and a DDS's were as they were read; alpha dropped; and green turned over
    if (!bKeepBlocks && (Settings.SourceAlpha == ETextureSourceAlpha::Premultiplied || Settings.bIgnoreAlpha || Settings.bFlipGreen))
    {
        const bool bUnpremultiply = Settings.SourceAlpha == ETextureSourceAlpha::Premultiplied && !bEXR && !bDDS;
        for (FImageLevel& Level : Levels)
        {
            ApplySourceSettings(Level, bUnpremultiply, Settings.bSRGB, Settings.bIgnoreAlpha, Settings.bFlipGreen);
        }
    }

    // How much of the channel an opacity reads is neither nearly clear nor nearly solid, for a model telling a mask from a blend
    if (Job.bMeasureAlpha && !bKeepBlocks && !Levels.IsEmpty())
    {
        MeasureAlpha(Levels[0], Job.Alpha);
    }

    // An alpha-tested texture, when asked only for a clean channel or one with enough of it clear only if it is, as the material it's built
    // for is then masked
    const int32 CutoffByte = Math::Clamp(static_cast<int32>(Math::Ceil(Settings.AlphaCutoff * 255.0f - 1.0e-3f)), 1, 255);
    bool        bAlphaTest = Settings.AlphaCutoff > 0.0f && !bKeepBlocks && !Levels.IsEmpty() && !Levels[0].Pixels.IsEmpty();
    if (bAlphaTest && (Settings.bAlphaCutoffWhenClean || Settings.bAlphaCutoffWhenClear))
    {
        float       ClearShare   = 0.0f;
        const float PartialShare = GetPartialShare(Levels[0], Settings.AlphaCutoffChannel, ClearShare);
        bAlphaTest = (!Settings.bAlphaCutoffWhenClean || PartialShare <= FTextureAssetFactory::CleanAlphaShare) &&
            (!Settings.bAlphaCutoffWhenClear || ClearShare > FTextureAssetFactory::MinClearAlphaShare);
    }

    // DXT5nm without a FourCC saying so has X moved from alpha into red, as a swizzled FourCC's layout has already been undone
    const bool bDXT5nm = Settings.Usage == ETextureUsage::Normal && bDDS && !bKeepBlocks && !DDSSwizzle.bSwizzled && bDDSBC3 &&
        !Levels.IsEmpty() && IsDXT5nm(Levels[0]);
    if (bDXT5nm)
    {
        for (FImageLevel& Level : Levels)
        {
            for (int64 Texel = 0; Texel + 3 < Level.Pixels.Size(); Texel += 4)
            {
                Level.Pixels[Texel]     = Level.Pixels[Texel + 3];
                Level.Pixels[Texel + 3] = 255;
            }
        }
    }

    // A normal map whose two channels are red and green gets its z before its mips are made, as does one whose layout left blue out
    const bool bNoBlue = bDXT5nm || (DDSSwizzle.bSwizzled && DDSSwizzle.Source[2] < 0);
    if (Settings.Usage == ETextureUsage::Normal && !bKeepBlocks && ((Channels == 2 && bRedGreen) || bNoBlue))
    {
        for (FImageLevel& Level : Levels)
        {
            RebuildNormalZ(Level);
        }
    }

    // Its hidden colour filled before the mips average it in, when what's tested is its own alpha
    if (bAlphaTest && Settings.AlphaCutoffChannel == 3)
    {
        FillHiddenColor(Levels[0], CutoffByte);
    }

    FileBytes.Clear(true);
    Job.SourceBytes.Clear(true);

    // Down to a texel, or without mips only as far as the resolution kept and the thumbnail are taken from
    const int32 SmallestLevel = Settings.bGenerateMips ? 1 : Math::Min(MaxResolution, FTextureAssetFactory::ThumbnailSize);
    const auto  MakeMips      = [&Levels, &Settings, SmallestLevel]()
    {
        while (Math::Max(Levels.Last().Width, Levels.Last().Height) > SmallestLevel)
        {
            // A level with an odd side averages by area, so its last row and column count; an even one halves as it always has
            FImageLevel Level;
            if (HasOddSide(Levels.Last()))
            {
                DownsampleOddLevel(Levels.Last(), Settings.Usage, Settings.bSRGB, Level);
            }
            else if (Settings.Usage == ETextureUsage::HDR)
            {
                DownsampleColors(Levels.Last(), Level);
            }
            else if (Settings.Usage == ETextureUsage::Normal)
            {
                DownsampleNormals(Levels.Last(), Level);
            }
            else
            {
                DownsampleColorPixels(Levels.Last(), Settings.bSRGB, Level);
            }

            Levels.Add(::Move(Level));
        }
    };

    if (!bKeepBlocks)
    {
        MakeMips();
    }

    int32 FirstLevel = 0;
    while (FirstLevel + 1 < Levels.Size() && Math::Max(Levels[FirstLevel].Width, Levels[FirstLevel].Height) > MaxResolution)
    {
        ++FirstLevel;
    }

    // A top mip to be compressed that isn't whole blocks is resampled to the nearest size that is, when the setting asks, and the mips below
    // it are made again from it. One smaller than a block isn't worth it, and a strip such as a gradient's would only be stretched
    const FImageLevel& Top         = Levels[FirstLevel];
    const bool         bBlockSized = Top.Width >= TextureAssets::BlockSize && Top.Height >= TextureAssets::BlockSize;
    const int32        BlockWidth  = RoundToBlocks(Top.Width, MaxResolution);
    const int32        BlockHeight = RoundToBlocks(Top.Height, MaxResolution);
    if (!bKeepBlocks && Settings.bCompress && Settings.bResizeToCompress && bCanCompress && bBlockSized && (BlockWidth != Top.Width || BlockHeight != Top.Height))
    {
        FImageLevel Resized;
        ResizeLevel(Levels[FirstLevel], BlockWidth, BlockHeight, Settings.Usage, Settings.bSRGB, Resized);
        Levels.Pop(Levels.Size() - FirstLevel);
        Levels.Add(::Move(Resized));
        MakeMips();
    }

    if (bAlphaTest)
    {
        KeepAlphaCoverage(Levels, FirstLevel, Settings.AlphaCutoffChannel, CutoffByte);
    }

    int32 ThumbnailLevel = FirstLevel;
    while (Math::Max(Levels[ThumbnailLevel].Width, Levels[ThumbnailLevel].Height) > FTextureAssetFactory::ThumbnailSize)
    {
        ++ThumbnailLevel;
    }

    // Blocks kept are decoded for their thumbnail, and to measure their alpha the largest too, as in a smaller one a mask's edges are as soft
    // as a blend's
    if (bKeepBlocks)
    {
        FImageLevel Largest;
        if (!DecodeDDSLevel(DDSFile, 0, ThumbnailLevel, bFloat, Levels[ThumbnailLevel], NumNonFinite, Job.Error) ||
            (Job.bMeasureAlpha && !DecodeDDSLevel(DDSFile, 0, 0, bFloat, Largest, NumNonFinite, Job.Error)))
        {
            Job.Error = FString::Printf(TEXT("'%s' couldn't be decoded: %s"), *Job.SourcePath, *Job.Error);
            return false;
        }

        if (Job.bMeasureAlpha)
        {
            MeasureAlpha(Largest, Job.Alpha);
        }
    }

    if (!EncodeThumbnail(Levels[ThumbnailLevel], Settings.Usage, Job.Thumbnail))
    {
        Job.Error = FString::Printf(TEXT("The thumbnail of '%s' couldn't be encoded"), *Job.SourcePath);
        return false;
    }

    const int32 LastLevel = Settings.bGenerateMips ? Levels.Size() - 1 : FirstLevel;

    OutTexture.Format = bKeepBlocks ? DDSBlockFormat : GetUncompressedFormat(Settings.Usage);
    OutTexture.Usage  = Settings.Usage;
    OutTexture.bSRGB  = Settings.bSRGB;
    OutTexture.Mips.Clear();

    for (int32 Index = FirstLevel; Index <= LastLevel; ++Index)
    {
        if (bKeepBlocks)
        {
            const FDDSSurface& Surface = DDSFile.Surfaces[Index];
            FTextureMip&       Mip     = OutTexture.Mips.Emplace();
            Mip.Width  = Surface.Width;
            Mip.Height = Surface.Height;
            Mip.Data.Reset(DDSFile.Data.Data() + Surface.Offset, static_cast<int32>(Surface.SlicePitch));
            continue;
        }

        ConvertLevel(Levels[Index], OutTexture.Format, OutTexture.Mips.Emplace());
    }

    const FTextureMip& TopMip = OutTexture.Mips[0];
    const bool         bBlocks = (TopMip.Width % TextureAssets::BlockSize) == 0 && (TopMip.Height % TextureAssets::BlockSize) == 0;
    bOutCompress = !bKeepBlocks && Settings.bCompress && bCanCompress && bBlocks;

    // Asked to compress but stored uncompressed, which the import warns of and records rather than its settings saying otherwise (B11)
    if (!bKeepBlocks && Settings.bCompress && !bOutCompress)
    {
        const bool bSmall = TopMip.Width < TextureAssets::BlockSize || TopMip.Height < TextureAssets::BlockSize;
        if (!bCanCompress)
        {
            Job.Uncompressed = FString::Printf(TEXT("'%s' is stored uncompressed: there's no texture compressor here"), *Job.SourcePath);
        }
        else
        {
            Job.Uncompressed = FString::Printf(TEXT("'%s' is stored uncompressed: %dx%d %s the %d texels a block holds%s"), *Job.SourcePath, TopMip.Width, TopMip.Height,
                                               bSmall ? TEXT("is smaller than") : TEXT("isn't a multiple of"), TextureAssets::BlockSize, bSmall ? TEXT("") : TEXT(", and ResizeToCompress is off"));
        }
    }

    Job.UsedSettings = FTextureAssetFactory::WriteSettings(Settings);
    return true;
}

// A built texture written into its job's payload and freed
static void WritePayload(FTextureBuildJob& Job, FTextureAssetData& Texture)
{
    TextureAssets::Write(Texture, Job.Data);
    Texture.Mips.Clear(true);
}

// A file name's words in lower case, split at separators, where a lower case letter meets a capital, before the last of several
// capitals followed by a lower case letter (AORoughness), and where letters meet digits (Rock023), so 4K stays one word
static TArray<FString> SplitNameWords(const FString& Name)
{
    using CharTraits = TCharTraits<CHAR_T>;

    TArray<FString> Words;
    FString         Word;
    for (int32 Index = 0; Index < Name.Length(); ++Index)
    {
        const CHAR_T Char = Name[Index];
        if (Char == '_' || Char == '-' || Char == ' ' || Char == '.')
        {
            if (!Word.IsEmpty())
            {
                Words.Add(Word.ToLower());
                Word.Clear();
            }

            continue;
        }

        const CHAR_T Previous = Index > 0 ? Name[Index - 1] : CHAR_T(0);
        const CHAR_T Next     = Index + 1 < Name.Length() ? Name[Index + 1] : CHAR_T(0);
        const bool   bCamel   = CharTraits::IsLower(Previous) && CharTraits::IsUpper(Char);
        const bool   bAcronym = CharTraits::IsUpper(Previous) && CharTraits::IsUpper(Char) && CharTraits::IsLower(Next);
        const bool   bDigits  = CharTraits::IsAlpha(Previous) && CharTraits::IsDigit(Char);
        if (!Word.IsEmpty() && (bCamel || bAcronym || bDigits))
        {
            Words.Add(Word.ToLower());
            Word.Clear();
        }

        Word += Char;
    }

    if (!Word.IsEmpty())
    {
        Words.Add(Word.ToLower());
    }

    return Words;
}

// A word that says nothing of what a texture holds: a number, a resolution such as 4k or 2048, a normal map's handedness, a file type
static bool IsIgnoredNameWord(const FString& Word)
{
    using CharTraits = TCharTraits<CHAR_T>;

    int32 Digits = 0;
    while (Digits < Word.Length() && CharTraits::IsDigit(Word[Digits]))
    {
        ++Digits;
    }

    if (Digits == Word.Length() || (Digits > 0 && Digits + 1 == Word.Length() && Word[Digits] == 'k'))
    {
        return true;
    }

    for (const CHAR_T* Ignored : IgnoredNameWords)
    {
        if (Word.Equals(Ignored))
        {
            return true;
        }
    }

    return false;
}

static bool FindUsageName(const FString& Name, ETextureUsage& OutUsage)
{
    for (const FUsageName& Entry : UsageNames)
    {
        if (Name.Equals(Entry.Name))
        {
            OutUsage = Entry.Usage;
            return true;
        }
    }

    return false;
}

ETextureUsage FTextureAssetFactory::GuessUsage(const FString& SourcePath, int32 NumChannels, bool bHDR)
{
    if (bHDR)
    {
        return ETextureUsage::HDR;
    }

    // The last word that says something, run together with up to two before it, the longest name first, so that Base_Color is colour and
    // OcclusionRoughnessMetallic a packed mask rather than metallic alone; earlier words aren't looked at, so Metal_Plate stays colour
    const TArray<FString> Words = SplitNameWords(File::ExtractFilenameWithoutExtension(SourcePath));
    // Two words are tried together first, as camelCase splits OpenGL and DirectX
    int32 Last = Words.Size() - 1;
    while (Last >= 0)
    {
        if (Last >= 1 && IsIgnoredNameWord(Words[Last - 1] + Words[Last]))
        {
            Last -= 2;
        }
        else if (IsIgnoredNameWord(Words[Last]))
        {
            --Last;
        }
        else
        {
            break;
        }
    }

    for (int32 Count = Math::Min(3, Last + 1); Count >= 1; --Count)
    {
        FString Name;
        for (int32 Index = Last - Count + 1; Index <= Last; ++Index)
        {
            Name += Words[Index];
        }

        ETextureUsage Usage = ETextureUsage::Color;
        if (FindUsageName(Name, Usage))
        {
            return Usage;
        }
    }

    return NumChannels == 1 ? ETextureUsage::Single : ETextureUsage::Color;
}

bool FTextureAssetFactory::ReadSettings(const FJsonValue& Value, ETextureUsage DefaultUsage, bool bDefaultUseSourceMips, FTextureImportSettings& OutSettings, FString& OutError)
{
    if (!Value.IsNull() && !Value.IsObject())
    {
        OutError = FString(TEXT("they aren't a JSON object"));
        return false;
    }

    FTextureImportSettings Settings;
    Settings.Usage          = DefaultUsage;
    Settings.bUseSourceMips = bDefaultUseSourceMips;

    if (const FJsonValue* Usage = Value.IsObject() ? Value.Find(TEXT("Usage")) : nullptr)
    {
        FString UsageName;
        if (!Usage->TryGetString(UsageName) || !TextureAssets::FindUsageByName(UsageName, Settings.Usage))
        {
            OutError = FString(TEXT("Usage isn't one of Color, Normal, Mask, Single or HDR"));
            return false;
        }
    }

    Settings.bSRGB = Settings.Usage == ETextureUsage::Color;
    if (!ReadBool(Value, TEXT("SRGB"), Settings.bSRGB, OutError) ||
        !ReadBool(Value, TEXT("Compress"), Settings.bCompress, OutError) ||
        !ReadBool(Value, TEXT("ResizeToCompress"), Settings.bResizeToCompress, OutError) ||
        !ReadBool(Value, TEXT("GenerateMips"), Settings.bGenerateMips, OutError) ||
        !ReadBool(Value, TEXT("UseSourceMips"), Settings.bUseSourceMips, OutError))
    {
        return false;
    }

    if (const FJsonValue* Layer = Value.IsObject() ? Value.Find(TEXT("Layer")) : nullptr)
    {
        if (!Layer->TryGetString(Settings.Layer))
        {
            OutError = FString(TEXT("Layer isn't a string"));
            return false;
        }
    }

    if (const FJsonValue* Frame = Value.IsObject() ? Value.Find(TEXT("Frame")) : nullptr)
    {
        int64 Number = 0;
        if (!Frame->TryGetInt64(Number) || Number < 0 || Number > TNumericLimits<int32>::Max())
        {
            OutError = FString(TEXT("Frame isn't a frame number, 0 for the first"));
            return false;
        }

        Settings.Frame = static_cast<int32>(Number);
    }

    if (const FJsonValue* View = Value.IsObject() ? Value.Find(TEXT("View")) : nullptr)
    {
        if (!View->TryGetString(Settings.View))
        {
            OutError = FString(TEXT("View isn't a string"));
            return false;
        }
    }

    // A page from 0, and an array layer from 0 or -1 for the default
    const CHAR_T* const IndexNames[] = { TEXT("Page"), TEXT("ArrayLayer") };
    int32* const        Indices[]    = { &Settings.Page, &Settings.ArrayLayer };
    for (int32 Index = 0; Index < 2; ++Index)
    {
        const FJsonValue* Number = Value.IsObject() ? Value.Find(IndexNames[Index]) : nullptr;
        int64             Read   = 0;
        if (Number && (!Number->TryGetInt64(Read) || Read < (Index == 0 ? 0 : -1) || Read > TNumericLimits<int32>::Max()))
        {
            OutError = Index == 0 ? FString(TEXT("Page isn't a page number, 0 for the first")) : FString(TEXT("ArrayLayer isn't a layer number, or -1 for the first of an array"));
            return false;
        }

        *Indices[Index] = Number ? static_cast<int32>(Read) : *Indices[Index];
    }

    if (const FJsonValue* SourceAlpha = Value.IsObject() ? Value.Find(TEXT("SourceAlpha")) : nullptr)
    {
        FString Name;
        const bool bString = SourceAlpha->TryGetString(Name);
        if (bString && Name.Equals(TEXT("Source"), EStringCaseType::NoCase))
        {
            Settings.SourceAlpha = ETextureSourceAlpha::Source;
        }
        else if (bString && Name.Equals(TEXT("Straight"), EStringCaseType::NoCase))
        {
            Settings.SourceAlpha = ETextureSourceAlpha::Straight;
        }
        else if (bString && Name.Equals(TEXT("Premultiplied"), EStringCaseType::NoCase))
        {
            Settings.SourceAlpha = ETextureSourceAlpha::Premultiplied;
        }
        else
        {
            OutError = FString(TEXT("SourceAlpha isn't Source, Straight or Premultiplied"));
            return false;
        }
    }

    if (!ReadBool(Value, TEXT("IgnoreAlpha"), Settings.bIgnoreAlpha, OutError) || !ReadBool(Value, TEXT("FlipGreen"), Settings.bFlipGreen, OutError))
    {
        return false;
    }

    if (const FJsonValue* AlphaCutoff = Value.IsObject() ? Value.Find(TEXT("AlphaCutoff")) : nullptr)
    {
        double Cutoff = 0.0;
        if (!AlphaCutoff->TryGetDouble(Cutoff) || Cutoff < 0.0 || Cutoff > 1.0)
        {
            OutError = FString(TEXT("AlphaCutoff isn't a value from 0 to 1, 0 when it isn't alpha-tested"));
            return false;
        }

        Settings.AlphaCutoff = static_cast<float>(Cutoff);
    }

    if (const FJsonValue* Channel = Value.IsObject() ? Value.Find(TEXT("AlphaCutoffChannel")) : nullptr)
    {
        int64 Number = 0;
        if (!Channel->TryGetInt64(Number) || Number < 0 || Number > 3)
        {
            OutError = FString(TEXT("AlphaCutoffChannel isn't a channel from 0 to 3"));
            return false;
        }

        Settings.AlphaCutoffChannel = static_cast<int32>(Number);
    }

    if (!ReadBool(Value, TEXT("AlphaCutoffWhenClean"), Settings.bAlphaCutoffWhenClean, OutError) ||
        !ReadBool(Value, TEXT("AlphaCutoffWhenClear"), Settings.bAlphaCutoffWhenClear, OutError))
    {
        return false;
    }

    if (Settings.Usage != ETextureUsage::Color && Settings.Usage != ETextureUsage::Mask)
    {
        Settings.bSRGB = false;
    }

    if (const FJsonValue* MaxResolution = Value.IsObject() ? Value.Find(TEXT("MaxResolution")) : nullptr)
    {
        int64 Resolution = 0;
        if (!MaxResolution->TryGetInt64(Resolution) || Resolution < 0 || Resolution > MaxTextureSize)
        {
            OutError = FString::Printf(TEXT("MaxResolution isn't a size from 1 to %d, or 0 for the source's size"), MaxTextureSize);
            return false;
        }

        Settings.MaxResolution = static_cast<int32>(Resolution);
    }

    OutSettings = Settings;
    return true;
}

FJsonValue FTextureAssetFactory::WriteSettings(const FTextureImportSettings& Settings)
{
    FJsonValue Value = FJsonValue::MakeObject();
    Value.AddMember(TEXT("Usage"), FJsonValue(TextureAssets::GetUsageName(Settings.Usage)));
    Value.AddMember(TEXT("SRGB"), FJsonValue(Settings.bSRGB));
    Value.AddMember(TEXT("Compress"), FJsonValue(Settings.bCompress));
    Value.AddMember(TEXT("ResizeToCompress"), FJsonValue(Settings.bResizeToCompress));
    Value.AddMember(TEXT("MaxResolution"), FJsonValue(Settings.MaxResolution));
    Value.AddMember(TEXT("GenerateMips"), FJsonValue(Settings.bGenerateMips));
    Value.AddMember(TEXT("UseSourceMips"), FJsonValue(Settings.bUseSourceMips));
    Value.AddMember(TEXT("Layer"), FJsonValue(Settings.Layer));

    // Written only when it picks a later frame, so a texture from any other source keeps the settings it had, as are the rest below
    if (Settings.Frame != 0)
    {
        Value.AddMember(TEXT("Frame"), FJsonValue(Settings.Frame));
    }

    if (!Settings.View.IsEmpty())
    {
        Value.AddMember(TEXT("View"), FJsonValue(Settings.View));
    }

    if (Settings.Page != 0)
    {
        Value.AddMember(TEXT("Page"), FJsonValue(Settings.Page));
    }

    if (Settings.ArrayLayer >= 0)
    {
        Value.AddMember(TEXT("ArrayLayer"), FJsonValue(Settings.ArrayLayer));
    }

    if (Settings.SourceAlpha != ETextureSourceAlpha::Source)
    {
        Value.AddMember(TEXT("SourceAlpha"), FJsonValue(Settings.SourceAlpha == ETextureSourceAlpha::Straight ? TEXT("Straight") : TEXT("Premultiplied")));
    }

    if (Settings.bIgnoreAlpha)
    {
        Value.AddMember(TEXT("IgnoreAlpha"), FJsonValue(true));
    }

    if (Settings.bFlipGreen)
    {
        Value.AddMember(TEXT("FlipGreen"), FJsonValue(true));
    }

    // Written only for an alpha-tested texture, likewise
    if (Settings.AlphaCutoff > 0.0f)
    {
        Value.AddMember(TEXT("AlphaCutoff"), FJsonValue(Settings.AlphaCutoff));
        Value.AddMember(TEXT("AlphaCutoffChannel"), FJsonValue(Settings.AlphaCutoffChannel));
        Value.AddMember(TEXT("AlphaCutoffWhenClean"), FJsonValue(Settings.bAlphaCutoffWhenClean));
        if (Settings.bAlphaCutoffWhenClear)
        {
            Value.AddMember(TEXT("AlphaCutoffWhenClear"), FJsonValue(true));
        }
    }

    return Value;
}

FTextureAssetFactory::FTextureAssetFactory(const TSharedPtr<ITextureBlockCompressor>& InCompressor)
    : Compressor(InCompressor)
{
}

FTextureAssetFactory::~FTextureAssetFactory() = default;

const CHAR_T* FTextureAssetFactory::GetName() const
{
    return TEXT("Texture");
}

TArray<FString> FTextureAssetFactory::GetExtensions() const
{
    return
    {
        FString(TEXT(".png")),
        FString(TEXT(".jpg")),
        FString(TEXT(".jpeg")),
        FString(TEXT(".tga")),
        FString(TEXT(".bmp")),
        FString(TEXT(".psd")),
        FString(TEXT(".gif")),
        FString(TEXT(".hdr")),
        FString(TEXT(".exr")),
        FString(TEXT(".dds")),
        FString(TEXT(".tif")),
        FString(TEXT(".tiff")),
        FString(TEXT(".pic")),
        FString(TEXT(".pbm")),
        FString(TEXT(".pgm")),
        FString(TEXT(".ppm")),
        FString(TEXT(".pnm")),
        FString(TEXT(".pam")),
        FString(TEXT(".pfm")),
    };
}

TArray<EAssetType> FTextureAssetFactory::GetAssetTypes() const
{
    return { EAssetType::Texture };
}

void FTextureAssetFactory::ReportBuild(FAssetImportContext& Context, const FTextureBuildJob& Job, FImportedAsset& InOutAsset)
{
    for (const FString& Warning : Job.Warnings)
    {
        Context.AddWarning(Warning);
    }

    if (Job.Uncompressed.IsEmpty())
    {
        return;
    }

    Context.AddWarning(Job.Uncompressed);
    InOutAsset.Details = InOutAsset.Details.IsObject() ? InOutAsset.Details : FJsonValue::MakeObject();
    InOutAsset.Details.AddMember(TEXT("Uncompressed"), FJsonValue(Job.Uncompressed));
}

bool FTextureAssetFactory::HasSourceMips(const FString& SourcePath, const TArray64<uint8>& SourceBytes)
{
    if (!SourceBytes.IsEmpty())
    {
        return DDS::IsDDS(SourceBytes.Data(), static_cast<uint64>(SourceBytes.Size()));
    }

    uint8                   Magic[4] = {};
    TFileRef<IPlatformFile> Handle   = FPlatformFile::OpenForRead(SourcePath);
    return Handle && Handle->Size() > static_cast<int64>(sizeof(Magic)) && File::ReadBytes(Handle.Get(), Magic, sizeof(Magic)) && DDS::IsDDS(Magic, sizeof(Magic));
}

FJsonValue FTextureAssetFactory::MakeBuildKey(const FJsonValue& Settings, bool bMeasureAlpha)
{
    // Read and written again, every setting is there in one order, whether given or left to its default
    FTextureImportSettings Read;
    FString                Error;
    if (!ReadSettings(Settings, ETextureUsage::Color, false, Read, Error))
    {
        return FJsonValue();
    }

    FJsonValue Key = WriteSettings(Read);
    Key.AddMember(TEXT("MeasureAlpha"), FJsonValue(bMeasureAlpha));
    return Key;
}

FJsonValue FTextureAssetFactory::MakeBuiltFrom(const FTextureBuildJob& Job, const FJsonValue& Key)
{
    if (!Key.IsObject())
    {
        return FJsonValue();
    }

    FJsonValue Measured = FJsonValue::MakeObject();
    if (Job.bMeasureAlpha)
    {
        FJsonValue Partial = FJsonValue::MakeArray();
        FJsonValue Clear   = FJsonValue::MakeArray();
        for (int32 Channel = 0; Channel < 4; ++Channel)
        {
            Partial.Add(FJsonValue(double(Job.Alpha.Partial[Channel])));
            Clear.Add(FJsonValue(double(Job.Alpha.Clear[Channel])));
        }

        Measured.AddMember(TEXT("PartialAlpha"), ::Move(Partial));
        Measured.AddMember(TEXT("ClearAlpha"), ::Move(Clear));
    }

    FJsonValue BuiltFrom = FJsonValue::MakeObject();
    BuiltFrom.AddMember(TEXT("File"), FJsonValue(Job.SourcePath));
    BuiltFrom.AddMember(TEXT("Settings"), FJsonValue(Key));
    BuiltFrom.AddMember(TEXT("Measured"), ::Move(Measured));
    return BuiltFrom;
}

FTextureAlpha FTextureAssetFactory::ReadMeasured(const FJsonValue& Measured)
{
    FTextureAlpha     Alpha;
    const FJsonValue* Partial = Measured.IsObject() ? Measured.Find(TEXT("PartialAlpha")) : nullptr;
    const FJsonValue* Clear   = Measured.IsObject() ? Measured.Find(TEXT("ClearAlpha")) : nullptr;
    for (int32 Channel = 0; Channel < 4 && Partial && Clear && Partial->IsArray() && Clear->IsArray() && Partial->Num() == 4 && Clear->Num() == 4; ++Channel)
    {
        Alpha.Partial[Channel] = static_cast<float>((*Partial)[Channel].GetDoubleOr(-1.0));
        Alpha.Clear[Channel]   = static_cast<float>((*Clear)[Channel].GetDoubleOr(-1.0));
    }

    return Alpha;
}

bool FTextureAssetFactory::Import(FAssetImportContext& Context, TArray<FImportedAsset>& OutAssets, FJsonValue& OutSettings, FString& OutError)
{
    TArray<FTextureBuildJob> Jobs;

    FTextureBuildJob& Job = Jobs.Emplace();
    Job.SourcePath = Context.GetSourcePath();
    Job.Settings   = Context.GetSettings();

    if (!BuildTextures(Jobs))
    {
        for (const FString& Warning : Jobs[0].Warnings)
        {
            Context.AddWarning(Warning);
        }

        OutError = ::Move(Jobs[0].Error);
        return false;
    }

    FImportedAsset& Asset = OutAssets.Emplace();
    Asset.Name      = Context.GetImportName();
    Asset.Type      = EAssetType::Texture;
    Asset.Guid      = Context.GetGuid(Asset.Name, Asset.Type);
    Asset.Data      = ::Move(Jobs[0].Data);
    Asset.Thumbnail = ::Move(Jobs[0].Thumbnail);
    Asset.BuiltFrom = MakeBuiltFrom(Jobs[0], MakeBuildKey(Jobs[0].UsedSettings, Jobs[0].bMeasureAlpha));
    ReportBuild(Context, Jobs[0], Asset);

    OutSettings = ::Move(Jobs[0].UsedSettings);
    return true;
}

bool FTextureAssetFactory::BuildTextures(TArray<FTextureBuildJob>& Jobs, TFunction<void(int32)> OnFinished) const
{
    TArray<FTextureAssetData> Textures;
    Textures.Resize(Jobs.Size());

    TArray<bool> Compress;
    Compress.Reset(Jobs.Size(), false);

    TArray<bool> Succeeded;
    Succeeded.Reset(Jobs.Size(), false);

    TArray<int64> BuiltSizes;
    BuiltSizes.Reset(Jobs.Size(), 0);

    // Textures are built on workers ahead of the one being compressed and written, in order, each freed once written: as many as fit
    // TextureBuildAheadBudget at the size of the largest built so far, up to MaxBuildsAheadPerWorker a worker
    const bool          bCanCompress = Compressor.IsValid();
    const int32         NumWorkers   = FTaskGraph::IsInitialized() ? Math::Max(FTaskGraph::Get().GetNumAnyThreadWorkers(), 1) : 1;
    TArray<FTaskHandle> Builds;
    Builds.Resize(Jobs.Size());
    int32 NextBuild    = 0;
    int64 LargestBuilt = 0;
    const auto LaunchBuilds = [&](int32 Consumed)
    {
        const int32 Ahead = LargestBuilt > 0 ? static_cast<int32>(Math::Clamp<int64>(TextureBuildAheadBudget / LargestBuilt, 1, NumWorkers * MaxBuildsAheadPerWorker)) : NumWorkers;
        while (NextBuild < Jobs.Size() && NextBuild < Consumed + Ahead)
        {
            const int32 Index = NextBuild++;
            const auto  Build = [&Jobs, &Succeeded, &Textures, &Compress, &BuiltSizes, bCanCompress, Index]()
            {
                Jobs[Index].Error.Clear();
                Succeeded[Index] = BuildTexture(Jobs[Index], bCanCompress, Textures[Index], Compress[Index]);
                for (const FTextureMip& Mip : Textures[Index].Mips)
                {
                    BuiltSizes[Index] += Mip.Data.Size();
                }

                // One that won't be compressed is written into its payload here rather than in turn on the importing thread
                if (Succeeded[Index] && !Compress[Index])
                {
                    WritePayload(Jobs[Index], Textures[Index]);
                }
            };

            if (FTaskGraph::IsInitialized())
            {
                Builds[Index] = Tasks::Launch(TEXT("Texture: build"), Build);
            }
            else
            {
                Build();
            }
        }
    };

    // Then each that's compressed is begun in turn, its pixels freed as the compressor has them, before the one being finished is waited for
    TArray<TUniquePtr<ITextureBlockEncode>> Encodes;
    Encodes.Resize(Jobs.Size());
    int32 NextEncode    = 0;
    int64 BytesEncoding = 0;
    const auto BeginEncode = [&](int32 Index)
    {
        Builds[Index].Wait();
        LargestBuilt = Math::Max(LargestBuilt, BuiltSizes[Index]);
        if (!Succeeded[Index] || !Compress[Index])
        {
            return;
        }

        TRACE_SCOPE(TEXT("Texture: begin compressing"));
        FTextureAssetData& Texture = Textures[Index];
        Encodes[Index] = Compressor->Begin(Texture.Format, Texture.Mips, GetCompressedFormat(Texture.Usage), Jobs[Index].Error);
        BytesEncoding += BuiltSizes[Index];
        for (FTextureMip& Mip : Texture.Mips)
        {
            Mip.Data.Clear(true);
        }
    };

    bool bAllSucceeded = true;
    for (int32 Index = 0; Index < Jobs.Size(); ++Index)
    {
        LaunchBuilds(Index);
        while (NextEncode <= Index || (NextEncode < NextBuild && Builds[NextEncode].IsComplete() && BytesEncoding + BuiltSizes[NextEncode] <= TextureEncodeAheadBudget))
        {
            BeginEncode(NextEncode++);
        }

        FTextureBuildJob&  Job     = Jobs[Index];
        FTextureAssetData& Texture = Textures[Index];
        if (Succeeded[Index] && Compress[Index])
        {
            const ETextureFormat Format = GetCompressedFormat(Texture.Usage);

            TArray<FTextureMip> Blocks;
            TRACE_SCOPE(TEXT("Texture: compress"));
            const bool bEncoded = Encodes[Index] && Encodes[Index]->Finish(Blocks, Job.Error);
            Encodes[Index].Reset();
            BytesEncoding -= BuiltSizes[Index];
            if (!bEncoded)
            {
                Job.Error        = FString::Printf(TEXT("'%s' couldn't be compressed to %s: %s"), *Job.SourcePath, TextureAssets::GetFormatName(Format), *Job.Error);
                Succeeded[Index] = false;
            }
            else if (!HasMipSizes(Blocks, Texture.Mips, Format))
            {
                Job.Error        = FString::Printf(TEXT("'%s' couldn't be compressed to %s: the compressor returned mips of the wrong size"), *Job.SourcePath, TextureAssets::GetFormatName(Format));
                Succeeded[Index] = false;
            }
            else
            {
                Texture.Format = Format;
                Texture.Mips   = ::Move(Blocks);
                WritePayload(Job, Texture);
            }
        }

        if (!Succeeded[Index])
        {
            Job.Thumbnail.Clear();
            Job.UsedSettings.Reset();
            Texture.Mips.Clear(true);
            bAllSucceeded = false;
        }

        if (OnFinished)
        {
            OnFinished(Index);
        }
    }

    return bAllSucceeded;
}
