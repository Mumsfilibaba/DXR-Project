#include "AssetCore/TextureAssetExporter.h"
#include "AssetCore/VertexFormat.h"
#include "Core/Filesystem/File.h"
#include "Core/Math/Math.h"
#include "Core/Misc/FrameProfiler.h"
#include "FormatDDS/DDS.h"
#include "FormatPNG/PNG.h"

#include <cmath>

// The rows decoded at once, whole blocks' worth
static constexpr int32 DECODED_ROWS = 64;
static_assert(DECODED_ROWS % TextureAssets::BlockSize == 0, "Decode whole blocks at a time");

static constexpr const CHAR_T* CUBE_NAMES[] = { TEXT("Sky"), TEXT("Specular"), TEXT("Diffuse") };
static constexpr const CHAR_T* FACE_NAMES[] = { TEXT("PositiveX"), TEXT("NegativeX"), TEXT("PositiveY"), TEXT("NegativeY"), TEXT("PositiveZ"), TEXT("NegativeZ") };
static_assert(ARRAY_COUNT(FACE_NAMES) == EnvironmentAssets::NumCubeFaces, "Name every face of a cube");

FPNGWriteOptions TextureExport::MakePNGOptions(bool bSRGB)
{
    FPNGWriteOptions Options;
    if (bSRGB)
    {
        Options.SRGBIntent = uint8(0);
    }

    return Options;
}

uint32 TextureExport::GetDXGIFormat(ETextureFormat Format, bool bSRGB)
{
    switch (Format)
    {
        case ETextureFormat::R8_UNorm:           return 61;
        case ETextureFormat::R8G8B8A8_UNorm:     return bSRGB ? 29 : 28;
        case ETextureFormat::R16G16B16A16_Float: return 10;
        case ETextureFormat::BC1_UNorm:          return bSRGB ? 72 : 71;
        case ETextureFormat::BC2_UNorm:          return bSRGB ? 75 : 74;
        case ETextureFormat::BC3_UNorm:          return bSRGB ? 78 : 77;
        case ETextureFormat::BC4_UNorm:          return 80;
        case ETextureFormat::BC5_UNorm:          return 83;
        case ETextureFormat::BC6H_UF16:          return 95;
        case ETextureFormat::BC7_UNorm:          return bSRGB ? 99 : 98;
        default:                                 return 0;
    }
}

bool TextureExport::IsHDR(ETextureFormat Format)
{
    return Format == ETextureFormat::R16G16B16A16_Float || Format == ETextureFormat::BC6H_UF16;
}

uint8 TextureExport::ToByte(float Value)
{
    return Value > 0.0f ? static_cast<uint8>(Math::Min(Value, 1.0f) * 255.0f + 0.5f) : uint8(0);
}

bool TextureExport::DecodeRows(ETextureFormat Format, int32 Width, int32 Height, TArray64<uint8>& Data, int64 Offset, TFunction<void(int32 Y, const float* Row)> VisitRow, FString& OutError)
{
    // The file's surface is moved down the image, a few rows at a time
    FDDSFile File;
    File.Format = GetDXGIFormat(Format, false);
    File.Data   = ::Move(Data);

    FDDSSurface& Surface = File.Surfaces.Emplace();
    Surface.Width      = Width;
    Surface.RowPitch   = TextureAssets::GetRowPitch(Format, Width);
    Surface.SlicePitch = TextureAssets::GetMipSize(Format, Width, Height);

    TArray64<float> Colors;
    bool            bDecoded = true;
    for (int32 FirstRow = 0; bDecoded && FirstRow < Height; FirstRow += DECODED_ROWS)
    {
        Surface.Offset = Offset + Surface.RowPitch * (TextureAssets::IsBlockCompressed(Format) ? FirstRow / TextureAssets::BlockSize : FirstRow);
        Surface.Height = Math::Min(DECODED_ROWS, Height - FirstRow);
        bDecoded       = DDS::DecodeSurface(File, 0, Colors, OutError);
        for (int32 Row = 0; bDecoded && Row < Surface.Height; ++Row)
        {
            VisitRow(FirstRow + Row, Colors.Data() + static_cast<int64>(Row) * Width * 4);
        }
    }

    Data = ::Move(File.Data);
    return bDecoded;
}

float TextureExport::GetNormalBlue(float Red, float Green)
{
    const float X = Red * 2.0f - 1.0f;
    const float Y = Green * 2.0f - 1.0f;
    return std::sqrt(Math::Max(1.0f - X * X - Y * Y, 0.0f)) * 0.5f + 0.5f;
}

bool TextureExport::DropOpaqueAlpha(TArray64<uint8>& Pixels)
{
    const int64 NumPixels = Pixels.Size() / 4;
    for (int64 Pixel = 0; Pixel < NumPixels; ++Pixel)
    {
        if (Pixels[Pixel * 4 + 3] != 255)
        {
            return false;
        }
    }

    for (int64 Pixel = 1; Pixel < NumPixels; ++Pixel)
    {
        for (int32 Channel = 0; Channel < 3; ++Channel)
        {
            Pixels[Pixel * 3 + Channel] = Pixels[Pixel * 4 + Channel];
        }
    }

    Pixels.Resize(NumPixels * 3);
    return true;
}

// Writes high dynamic range colour as a 16-bit PNG, clipped to what a PNG holds, 0 to 1, and sRGB-encoded so its dark colours keep their steps
static bool WriteClippedPNG(FAssetExportContext& Context, const FString& File, ETextureFormat Format, int32 Width, int32 Height, TArray64<uint8>& Data, int64 Offset, FString& OutError)
{
    TArray64<uint8> Pixels;
    Pixels.Resize(static_cast<int64>(Width) * Height * 3 * sizeof(uint16));

    uint16* Samples    = reinterpret_cast<uint16*>(Pixels.Data());
    int64   NumClipped = 0;
    const bool bDecoded = TextureExport::DecodeRows(Format, Width, Height, Data, Offset, [&](int32 Y, const float* Row)
    {
        uint16* RowSamples = Samples + static_cast<int64>(Y) * Width * 3;
        for (int32 X = 0; X < Width; ++X)
        {
            bool bClipped = false;
            for (int32 Channel = 0; Channel < 3; ++Channel)
            {
                const float Value = Row[X * 4 + Channel];
                bClipped = bClipped || Value > 1.0f;
                RowSamples[X * 3 + Channel] = Value > 0.0f ? static_cast<uint16>(FSourceVertex::EncodeSRGB(Value) * 65535.0f + 0.5f) : uint16(0);
            }

            NumClipped += bClipped ? 1 : 0;
        }
    }, OutError);

    if (!bDecoded)
    {
        return false;
    }

    if (NumClipped > 0)
    {
        const double Share = 100.0 * static_cast<double>(NumClipped) / (static_cast<double>(Width) * Height);
        Context.AddWarning(FString::Printf(TEXT("%.2f%% of the image is brighter than a PNG can hold and is clipped to white; a DDS keeps it"), Share));
    }

    return PNG::WriteFile(File, FImageView(Pixels.Data(), Width, Height, EImageFormat::R16G16B16), OutError, TextureExport::MakePNGOptions(true));
}

const CHAR_T* FTextureAssetExporter::GetName() const
{
    return TEXT("Texture");
}

TArray<FString> FTextureAssetExporter::GetExtensions(EAssetType Type) const
{
    return Type == EAssetType::Texture || Type == EAssetType::Environment ? TArray<FString>{ FString(TEXT(".dds")), FString(TEXT(".png")) } : TArray<FString>();
}

bool FTextureAssetExporter::Export(FAssetExportContext& Context, FString& OutError)
{
    TRACE_SCOPE(TEXT("Export: texture"));
    const bool bPNG = File::ExtractExtension(Context.GetFilename()).Equals(TEXT(".png"), EStringCaseType::NoCase);
    return Context.GetAsset().Type == EAssetType::Environment ? ExportEnvironment(Context, bPNG, OutError) : ExportTexture(Context, bPNG, OutError);
}

bool FTextureAssetExporter::ExportTexture(FAssetExportContext& Context, bool bPNG, FString& OutError) const
{
    static constexpr const CHAR_T* PNGSettings[] = { TEXT("Mip") };

    TArray64<uint8>   Payload;
    FTextureAssetData Texture;
    if (!Context.CheckSettings(TArrayView<const CHAR_T* const>(PNGSettings, bPNG ? ARRAY_COUNT(PNGSettings) : 0), OutError) || !Context.ReadPayload(Context.GetAsset(), Payload, OutError) ||
        !TextureAssets::Read(Payload, Texture, OutError))
    {
        return false;
    }

    Payload.Clear(true);

    int32   MipIndex = 0;
    FString StagedFile;
    if (!Context.ReadSetting(TEXT("Mip"), 0, Texture.Mips.Size() - 1, MipIndex, OutError) || !Context.StageFile(Context.GetFilename(), StagedFile, OutError))
    {
        return false;
    }

    if (!bPNG)
    {
        FDDSFile File;
        File.Width      = Texture.Mips[0].Width;
        File.Height     = Texture.Mips[0].Height;
        File.NumMips    = Texture.Mips.Size();
        File.Format     = TextureExport::GetDXGIFormat(Texture.Format, Texture.bSRGB);
        File.bSRGB      = Texture.bSRGB;
        File.bNormalMap = Texture.Usage == ETextureUsage::Normal;
        if (!DDS::LayOutSurfaces(File, OutError))
        {
            return false;
        }

        for (int32 Index = 0; Index < Texture.Mips.Size(); ++Index)
        {
            const FTextureMip& Mip = Texture.Mips[Index];
            if (Mip.Width != File.Surfaces[Index].Width || Mip.Height != File.Surfaces[Index].Height)
            {
                OutError = FString::Printf(TEXT("its mip %d is %dx%d, not half of the one before as a DDS's is"), Index, Mip.Width, Mip.Height);
                return false;
            }

            Memory::Memcpy(File.Data.Data() + File.Surfaces[Index].Offset, Mip.Data.Data(), static_cast<uint64>(Mip.Data.Size()));
        }

        return DDS::WriteFile(StagedFile, File, OutError, EDDSHeader::LegacyWherePossible);
    }

    FTextureMip& Mip = Texture.Mips[MipIndex];
    if (TextureExport::IsHDR(Texture.Format))
    {
        return WriteClippedPNG(Context, StagedFile, Texture.Format, Mip.Width, Mip.Height, Mip.Data, 0, OutError);
    }

    const bool      bGrey       = Texture.Format == ETextureFormat::R8_UNorm || Texture.Format == ETextureFormat::BC4_UNorm;
    const bool      bTwoChannel = Texture.Format == ETextureFormat::BC5_UNorm;
    const int32     NumChannels = bGrey ? 1 : bTwoChannel ? 3 : 4;
    TArray64<uint8> Pixels;
    Pixels.Resize(static_cast<int64>(Mip.Width) * Mip.Height * NumChannels);
    const bool bDecoded = TextureExport::DecodeRows(Texture.Format, Mip.Width, Mip.Height, Mip.Data, 0, [&](int32 Y, const float* Row)
    {
        uint8* RowPixels = Pixels.Data() + static_cast<int64>(Y) * Mip.Width * NumChannels;
        for (int32 X = 0; X < Mip.Width; ++X)
        {
            for (int32 Channel = 0; Channel < NumChannels; ++Channel)
            {
                const bool bBlue = bTwoChannel && Channel == 2 && Texture.Usage == ETextureUsage::Normal;
                RowPixels[X * NumChannels + Channel] = TextureExport::ToByte(bBlue ? TextureExport::GetNormalBlue(Row[X * 4], Row[X * 4 + 1]) : Row[X * 4 + Channel]);
            }
        }
    }, OutError);

    if (!bDecoded)
    {
        return false;
    }

    const bool         bAlpha = NumChannels == 4 && !TextureExport::DropOpaqueAlpha(Pixels);
    const EImageFormat Format = bGrey ? EImageFormat::R8 : bAlpha ? EImageFormat::R8G8B8A8 : EImageFormat::R8G8B8;
    return PNG::WriteFile(StagedFile, FImageView(Pixels.Data(), Mip.Width, Mip.Height, Format), OutError, TextureExport::MakePNGOptions(Texture.bSRGB));
}

bool FTextureAssetExporter::ExportEnvironment(FAssetExportContext& Context, bool bPNG, FString& OutError) const
{
    static constexpr const CHAR_T* SettingNames[] = { TEXT("Cube"), TEXT("Face"), TEXT("Mip") };

    int32                 CubeIndex = 0;
    int32                 Face      = 0;
    TArray64<uint8>       Payload;
    FEnvironmentAssetData Environment;
    if (!Context.CheckSettings(TArrayView<const CHAR_T* const>(SettingNames, bPNG ? ARRAY_COUNT(SettingNames) : 1), OutError) ||
        !Context.ReadSetting(TEXT("Cube"), TArrayView<const CHAR_T* const>(CUBE_NAMES, ARRAY_COUNT(CUBE_NAMES)), CubeIndex, OutError) ||
        !Context.ReadSetting(TEXT("Face"), TArrayView<const CHAR_T* const>(FACE_NAMES, ARRAY_COUNT(FACE_NAMES)), Face, OutError) ||
        !Context.ReadPayload(Context.GetAsset(), Payload, OutError) || !EnvironmentAssets::Read(Payload, Environment, OutError))
    {
        return false;
    }

    Payload.Clear(true);

    FEnvironmentCube& Cube     = CubeIndex == 0 ? Environment.Sky : CubeIndex == 1 ? Environment.Specular : Environment.Diffuse;
    int32             MipIndex = 0;
    FString           StagedFile;
    if (Cube.Mips.IsEmpty())
    {
        OutError = FString::Printf(TEXT("it has no %s cube map"), CUBE_NAMES[CubeIndex]);
        return false;
    }

    if (!Context.ReadSetting(TEXT("Mip"), 0, Cube.Mips.Size() - 1, MipIndex, OutError) || !Context.StageFile(Context.GetFilename(), StagedFile, OutError))
    {
        return false;
    }

    if (bPNG)
    {
        FTextureMip& Mip = Cube.Mips[MipIndex];
        return WriteClippedPNG(Context, StagedFile, Cube.Format, Mip.Width, Mip.Height, Mip.Data, TextureAssets::GetMipSize(Cube.Format, Mip.Width, Mip.Height) * Face, OutError);
    }

    // The asset holds each mip's six faces in turn, and a DDS each face's mips
    FDDSFile File;
    File.Width   = Cube.Mips[0].Width;
    File.Height  = Cube.Mips[0].Height;
    File.NumMips = Cube.Mips.Size();
    File.bCube   = true;
    File.Format  = TextureExport::GetDXGIFormat(Cube.Format, false);
    if (!DDS::LayOutSurfaces(File, OutError))
    {
        return false;
    }

    for (int32 Layer = 0; Layer < EnvironmentAssets::NumCubeFaces; ++Layer)
    {
        for (int32 Index = 0; Index < Cube.Mips.Size(); ++Index)
        {
            const FTextureMip& Mip     = Cube.Mips[Index];
            const FDDSSurface& Surface = File.Surfaces[DDS::GetSurfaceIndex(File, Layer, Index)];
            const int64        Size    = TextureAssets::GetMipSize(Cube.Format, Mip.Width, Mip.Height);
            if (Mip.Width != Surface.Width || Mip.Height != Surface.Height)
            {
                OutError = FString::Printf(TEXT("its mip %d is %dx%d, not half of the one before as a DDS's is"), Index, Mip.Width, Mip.Height);
                return false;
            }

            Memory::Memcpy(File.Data.Data() + Surface.Offset, Mip.Data.Data() + Size * Layer, static_cast<uint64>(Size));
        }
    }

    return DDS::WriteFile(StagedFile, File, OutError, EDDSHeader::LegacyWherePossible);
}
