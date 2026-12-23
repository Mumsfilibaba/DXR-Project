#include "Core/Filesystem/File.h"
#include "Core/Misc/OutputDeviceManager.h"
#include "Core/Platform/PlatformFile.h"
#include "RHI/RHITypes.h"
#include "Engine/Assets/AssetImporters/TextureImporterDDS.h"
#include "Engine/Resources/Texture.h"
#include "FormatDDS/DDS.h"

// The DXGI format a DDS file names as the engine's own, which follows DXGI's numbers only part of the way
static EFormat ConvertFormat(uint32 Format)
{
    switch (Format)
    {
        case 1:  return EFormat::R32G32B32A32_Typeless; // DXGI_FORMAT_R32G32B32A32_TYPELESS
        case 2:  return EFormat::R32G32B32A32_Float;    // DXGI_FORMAT_R32G32B32A32_FLOAT
        case 3:  return EFormat::R32G32B32A32_Uint;     // DXGI_FORMAT_R32G32B32A32_UINT
        case 4:  return EFormat::R32G32B32A32_Sint;     // DXGI_FORMAT_R32G32B32A32_SINT
        case 5:  return EFormat::R32G32B32_Typeless;    // DXGI_FORMAT_R32G32B32_TYPELESS
        case 6:  return EFormat::R32G32B32_Float;       // DXGI_FORMAT_R32G32B32_FLOAT
        case 7:  return EFormat::R32G32B32_Uint;        // DXGI_FORMAT_R32G32B32_UINT
        case 8:  return EFormat::R32G32B32_Sint;        // DXGI_FORMAT_R32G32B32_SINT
        case 9:  return EFormat::R16G16B16A16_Typeless; // DXGI_FORMAT_R16G16B16A16_TYPELESS
        case 10: return EFormat::R16G16B16A16_Float;    // DXGI_FORMAT_R16G16B16A16_FLOAT
        case 11: return EFormat::R16G16B16A16_Unorm;    // DXGI_FORMAT_R16G16B16A16_UNORM
        case 12: return EFormat::R16G16B16A16_Uint;     // DXGI_FORMAT_R16G16B16A16_UINT
        case 13: return EFormat::R16G16B16A16_Snorm;    // DXGI_FORMAT_R16G16B16A16_SNORM
        case 14: return EFormat::R16G16B16A16_Sint;     // DXGI_FORMAT_R16G16B16A16_SINT
        case 15: return EFormat::R32G32_Typeless;       // DXGI_FORMAT_R32G32_TYPELESS
        case 16: return EFormat::R32G32_Float;          // DXGI_FORMAT_R32G32_FLOAT
        case 17: return EFormat::R32G32_Uint;           // DXGI_FORMAT_R32G32_UINT
        case 18: return EFormat::R32G32_Sint;           // DXGI_FORMAT_R32G32_SINT
        case 23: return EFormat::R10G10B10A2_Typeless;  // DXGI_FORMAT_R10G10B10A2_TYPELESS
        case 24: return EFormat::R10G10B10A2_Unorm;     // DXGI_FORMAT_R10G10B10A2_UNORM
        case 25: return EFormat::R10G10B10A2_Uint;      // DXGI_FORMAT_R10G10B10A2_UINT
        case 26: return EFormat::R11G11B10_Float;       // DXGI_FORMAT_R11G11B10_FLOAT
        case 27: return EFormat::R8G8B8A8_Typeless;     // DXGI_FORMAT_R8G8B8A8_TYPELESS
        case 28: return EFormat::R8G8B8A8_Unorm;        // DXGI_FORMAT_R8G8B8A8_UNORM
        case 29: return EFormat::R8G8B8A8_Unorm_SRGB;   // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
        case 30: return EFormat::R8G8B8A8_Uint;         // DXGI_FORMAT_R8G8B8A8_UINT
        case 31: return EFormat::R8G8B8A8_Snorm;        // DXGI_FORMAT_R8G8B8A8_SNORM
        case 32: return EFormat::R8G8B8A8_Sint;         // DXGI_FORMAT_R8G8B8A8_SINT
        case 33: return EFormat::R16G16_Typeless;       // DXGI_FORMAT_R16G16_TYPELESS
        case 34: return EFormat::R16G16_Float;          // DXGI_FORMAT_R16G16_FLOAT
        case 35: return EFormat::R16G16_Unorm;          // DXGI_FORMAT_R16G16_UNORM
        case 36: return EFormat::R16G16_Uint;           // DXGI_FORMAT_R16G16_UINT
        case 37: return EFormat::R16G16_Snorm;          // DXGI_FORMAT_R16G16_SNORM
        case 38: return EFormat::R16G16_Sint;           // DXGI_FORMAT_R16G16_SINT
        case 39: return EFormat::R32_Typeless;          // DXGI_FORMAT_R32_TYPELESS
        case 40: return EFormat::D32_Float;             // DXGI_FORMAT_D32_FLOAT
        case 41: return EFormat::R32_Float;             // DXGI_FORMAT_R32_FLOAT
        case 42: return EFormat::R32_Uint;              // DXGI_FORMAT_R32_UINT
        case 43: return EFormat::R32_Sint;              // DXGI_FORMAT_R32_SINT
        case 44: return EFormat::R24G8_Typeless;        // DXGI_FORMAT_R24G8_TYPELESS
        case 45: return EFormat::D24_Unorm_S8_Uint;     // DXGI_FORMAT_D24_UNORM_S8_UINT
        case 46: return EFormat::R24_Unorm_X8_Typeless; // DXGI_FORMAT_R24_UNORM_X8_TYPELESS
        case 47: return EFormat::X24_Typeless_G8_Uint;  // DXGI_FORMAT_X24_TYPELESS_G8_UINT
        case 48: return EFormat::R8G8_Typeless;         // DXGI_FORMAT_R8G8_TYPELESS
        case 49: return EFormat::R8G8_Unorm;            // DXGI_FORMAT_R8G8_UNORM
        case 50: return EFormat::R8G8_Uint;             // DXGI_FORMAT_R8G8_UINT
        case 51: return EFormat::R8G8_Snorm;            // DXGI_FORMAT_R8G8_SNORM
        case 52: return EFormat::R8G8_Sint;             // DXGI_FORMAT_R8G8_SINT
        case 53: return EFormat::R16_Typeless;          // DXGI_FORMAT_R16_TYPELESS
        case 54: return EFormat::R16_Float;             // DXGI_FORMAT_R16_FLOAT
        case 55: return EFormat::D16_Unorm;             // DXGI_FORMAT_D16_UNORM
        case 56: return EFormat::R16_Unorm;             // DXGI_FORMAT_R16_UNORM
        case 57: return EFormat::R16_Uint;              // DXGI_FORMAT_R16_UINT
        case 58: return EFormat::R16_Snorm;             // DXGI_FORMAT_R16_SNORM
        case 59: return EFormat::R16_Sint;              // DXGI_FORMAT_R16_SINT
        case 60: return EFormat::R8_Typeless;           // DXGI_FORMAT_R8_TYPELESS
        case 61: return EFormat::R8_Unorm;              // DXGI_FORMAT_R8_UNORM
        case 62: return EFormat::R8_Uint;               // DXGI_FORMAT_R8_UINT
        case 63: return EFormat::R8_Snorm;              // DXGI_FORMAT_R8_SNORM
        case 64: return EFormat::R8_Sint;               // DXGI_FORMAT_R8_SINT
        case 70: return EFormat::BC1_Typeless;          // DXGI_FORMAT_BC1_TYPELESS
        case 71: return EFormat::BC1_UNorm;             // DXGI_FORMAT_BC1_UNORM
        case 72: return EFormat::BC1_UNorm_SRGB;        // DXGI_FORMAT_BC1_UNORM_SRGB
        case 73: return EFormat::BC2_Typeless;          // DXGI_FORMAT_BC2_TYPELESS
        case 74: return EFormat::BC2_UNorm;             // DXGI_FORMAT_BC2_UNORM
        case 75: return EFormat::BC2_UNorm_SRGB;        // DXGI_FORMAT_BC2_UNORM_SRGB
        case 76: return EFormat::BC3_Typeless;          // DXGI_FORMAT_BC3_TYPELESS
        case 77: return EFormat::BC3_UNorm;             // DXGI_FORMAT_BC3_UNORM
        case 78: return EFormat::BC3_UNorm_SRGB;        // DXGI_FORMAT_BC3_UNORM_SRGB
        case 79: return EFormat::BC4_Typeless;          // DXGI_FORMAT_BC4_TYPELESS
        case 80: return EFormat::BC4_UNorm;             // DXGI_FORMAT_BC4_UNORM
        case 81: return EFormat::BC4_SNorm;             // DXGI_FORMAT_BC4_SNORM
        case 82: return EFormat::BC5_Typeless;          // DXGI_FORMAT_BC5_TYPELESS
        case 83: return EFormat::BC5_UNorm;             // DXGI_FORMAT_BC5_UNORM
        case 84: return EFormat::BC5_SNorm;             // DXGI_FORMAT_BC5_SNORM
        case 94: return EFormat::BC6H_Typeless;         // DXGI_FORMAT_BC6H_TYPELESS
        case 95: return EFormat::BC6H_UF16;             // DXGI_FORMAT_BC6H_UF16
        case 96: return EFormat::BC6H_SF16;             // DXGI_FORMAT_BC6H_SF16
        case 97: return EFormat::BC7_Typeless;          // DXGI_FORMAT_BC7_TYPELESS
        case 98: return EFormat::BC7_UNorm;             // DXGI_FORMAT_BC7_UNORM
        case 99: return EFormat::BC7_UNorm_SRGB;        // DXGI_FORMAT_BC7_UNORM_SRGB
        default: return EFormat::Unknown;
    }
}

// A legacy layout given by bit masks, as the DXGI format tinyddsloader, which loaded DDS files before, took it as; 0 for others
static uint32 GetLegacyFormat(const FDDSMasks& Layout)
{
    const uint32* Masks = Layout.Masks;
    auto Matches = [Masks](uint32 Red, uint32 Green, uint32 Blue, uint32 Alpha)
    {
        return Masks[0] == Red && Masks[1] == Green && Masks[2] == Blue && Masks[3] == Alpha;
    };

    switch (Layout.Kind)
    {
        case EDDSMaskKind::RGB:
        {
            if (Layout.BitCount == 32 && Matches(0xFF, 0xFF00, 0xFF0000, 0xFF000000))
            {
                return 28; // DXGI_FORMAT_R8G8B8A8_UNORM
            }

            if (Layout.BitCount == 32 && Matches(0xFFFF, 0xFFFF0000, 0, 0))
            {
                return 35; // DXGI_FORMAT_R16G16_UNORM
            }

            break;
        }

        case EDDSMaskKind::Luminance:
        {
            if (Layout.BitCount == 8 && Matches(0xFF, 0, 0, 0))
            {
                return 61; // DXGI_FORMAT_R8_UNORM
            }

            if (Layout.BitCount == 16 && Matches(0xFFFF, 0, 0, 0))
            {
                return 56; // DXGI_FORMAT_R16_UNORM
            }

            if (Layout.BitCount == 16 && Matches(0xFF, 0, 0, 0xFF00))
            {
                return 49; // DXGI_FORMAT_R8G8_UNORM, luminance and alpha
            }

            break;
        }

        case EDDSMaskKind::BumpDuDv:
        {
            if (Layout.BitCount == 16 && Matches(0xFF, 0xFF00, 0, 0))
            {
                return 51; // DXGI_FORMAT_R8G8_SNORM
            }

            if (Layout.BitCount == 32 && Matches(0xFF, 0xFF00, 0xFF0000, 0xFF000000))
            {
                return 31; // DXGI_FORMAT_R8G8B8A8_SNORM
            }

            if (Layout.BitCount == 32 && Matches(0xFFFF, 0xFFFF0000, 0, 0))
            {
                return 37; // DXGI_FORMAT_R16G16_SNORM
            }

            break;
        }

        default:
            break;
    }

    return 0;
}

TSharedPtr<FTexture> FTextureImporterDDS::ImportFromFile(const FStringView& FileName)
{
    TArray64<uint8> FileData;
    {
        TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(FString(FileName));
        if (!FileHandle || !File::ReadFile(FileHandle.Get(), FileData))
        {
            LOG_ERROR("[FTextureImporterDDS]: Failed to open '%s'", *FileName);
            return nullptr;
        }
    }

    FDDSFile File;
    FString  Error;
    if (!DDS::Read(FileData.Data(), static_cast<uint64>(FileData.Size()), File, Error))
    {
        LOG_ERROR("[FTextureImporterDDS]: Failed to read '%s': %s", *FileName, *Error);
        return nullptr;
    }

    // TODO: Support other types. A cube map's faces and an array's items are both layers, so this covers both
    if (File.Dimension != EDDSDimension::Texture2D || File.bCube || File.ArraySize > 1)
    {
        LOG_ERROR("[FTextureImporterDDS]: The image '%s' is not a single 2D texture. Cubemaps, arrays and volumes are not "
            "supported", *FileName);
        return nullptr;
    }

    const EFormat Format = ConvertFormat(File.Format != 0 ? File.Format : GetLegacyFormat(File.Masks));
    if (Format == EFormat::Unknown || (IsBlockCompressed(Format) && (!IsBlockCompressedAligned(File.Width) || !IsBlockCompressedAligned(File.Height))))
    {
        LOG_ERROR("[FTextureImporterDDS]: The image '%s' is in an unsupported format, %s", *FileName, *DDS::GetFormatName(File));
        return nullptr;
    }

    if (File.NumMips > MAX_TEXTURE_MIPS)
    {
        LOG_ERROR("[FTextureImporterDDS]: The image '%s' has %d mips, more than the %d a texture can have", *FileName, File.NumMips, MAX_TEXTURE_MIPS);
        return nullptr;
    }

    TSharedPtr<FTexture2D> NewTexture = MakeSharedPtr<FTexture2D>(Format, File.Width, File.Height, File.NumMips);
    NewTexture->CreateData();

    FTextureResourceData* TextureData = NewTexture->GetTextureResourceData();
    for (int32 Mip = 0; Mip < File.NumMips; ++Mip)
    {
        const FDDSSurface& Surface = File.Surfaces[DDS::GetSurfaceIndex(File, 0, Mip)];
        TextureData->InitMipData(File.Data.Data() + Surface.Offset, Surface.RowPitch, Surface.SlicePitch, static_cast<uint32>(Mip));
    }

    return NewTexture;
}

bool FTextureImporterDDS::MatchExtenstion(const FStringView& FileName)
{
    return FileName.EndsWith(TEXT(".dds"), EStringCaseType::NoCase);
}
