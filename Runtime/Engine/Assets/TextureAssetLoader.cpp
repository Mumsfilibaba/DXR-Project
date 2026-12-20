#include "AssetCore/AssetFile.h"
#include "Core/Math/Math.h"
#include "Engine/Assets/TextureAssetLoader.h"
#include "RHI/RHI.h"

EFormat TextureAssetLoader::GetRHIFormat(ETextureFormat Format, bool bSRGB)
{
    switch (Format)
    {
        case ETextureFormat::R8_UNorm:           return EFormat::R8_Unorm;
        case ETextureFormat::R8G8B8A8_UNorm:     return bSRGB ? EFormat::R8G8B8A8_Unorm_SRGB : EFormat::R8G8B8A8_Unorm;
        case ETextureFormat::R16G16B16A16_Float: return EFormat::R16G16B16A16_Float;
        case ETextureFormat::BC4_UNorm:          return EFormat::BC4_UNorm;
        case ETextureFormat::BC5_UNorm:          return EFormat::BC5_UNorm;
        case ETextureFormat::BC6H_UF16:          return EFormat::BC6H_UF16;
        case ETextureFormat::BC7_UNorm:          return bSRGB ? EFormat::BC7_UNorm_SRGB : EFormat::BC7_UNorm;
        case ETextureFormat::BC1_UNorm:          return bSRGB ? EFormat::BC1_UNorm_SRGB : EFormat::BC1_UNorm;
        case ETextureFormat::BC2_UNorm:          return bSRGB ? EFormat::BC2_UNorm_SRGB : EFormat::BC2_UNorm;
        case ETextureFormat::BC3_UNorm:          return bSRGB ? EFormat::BC3_UNorm_SRGB : EFormat::BC3_UNorm;
        default:                                 return EFormat::Unknown;
    }
}

EFormat TextureAssetLoader::GetLoadFormat(const FTextureAssetData& Texture)
{
    return GetRHIFormat(Texture.Format, Texture.bSRGB);
}

int32 TextureAssetLoader::GetFirstLoadableMip(const FTextureAssetData& Texture, uint32 MaxSize)
{
    for (int32 Mip = 0; Mip < Texture.Mips.Size(); ++Mip)
    {
        if (static_cast<uint32>(Math::Max(Texture.Mips[Mip].Width, Texture.Mips[Mip].Height)) <= MaxSize)
        {
            return Mip;
        }
    }

    return -1;
}

TSharedPtr<FTexture> TextureAssetLoader::Load(const FAssetData& Asset, const FString& DiskPath, FString& OutError)
{
    FAssetFileReader  Reader;
    TArray64<uint8>   Payload;
    FTextureAssetData Texture;

    if (!Reader.Open(DiskPath, OutError) || !Reader.ReadChunk(AssetChunk::Data, Payload, OutError))
    {
        return nullptr;
    }

    const FAssetChunkEntry* DataChunk   = Reader.FindChunk(AssetChunk::Data);
    const uint64            ContentHash = FAssetFile::GetContentHash(*DataChunk);

    if (!TextureAssets::Read(Payload, Texture, OutError))
    {
        OutError = FString::Printf(TEXT("The texture data of '%s' can't be read: %s"), *Asset.Path, *OutError);
        return nullptr;
    }

    Payload.Clear(true);

    // Mips wider or taller than the RHI loads are left out, as an asset imported for another device may have them
    const int32 FirstMip = GetFirstLoadableMip(Texture, RHI::MaxTexture2DSize);
    if (FirstMip < 0)
    {
        OutError = FString::Printf(TEXT("'%s' has no mip of at most the %u texels a side this device loads"), *Asset.Path, RHI::MaxTexture2DSize);
        return nullptr;
    }

    const FTextureMip& TopMip  = Texture.Mips[FirstMip];
    const int32        NumMips = Texture.Mips.Size() - FirstMip;
    if (NumMips > MAX_TEXTURE_MIPS)
    {
        OutError = FString::Printf(TEXT("'%s' has %d mips, more than the %d a texture can have"), *Asset.Path, NumMips, MAX_TEXTURE_MIPS);
        return nullptr;
    }

    if (TextureAssets::IsBlockCompressed(Texture.Format) && ((TopMip.Width % TextureAssets::BlockSize) != 0 || (TopMip.Height % TextureAssets::BlockSize) != 0))
    {
        OutError = FString::Printf(TEXT("'%s' is %dx%d, which a block-compressed texture can't be"), *Asset.Path, TopMip.Width, TopMip.Height);
        return nullptr;
    }

    TSharedPtr<FTexture2D> Result = MakeSharedPtr<FTexture2D>(GetLoadFormat(Texture), TopMip.Width, TopMip.Height, NumMips);
    Result->CreateData();

    for (int32 Index = 0; Index < NumMips; ++Index)
    {
        const FTextureMip& Mip = Texture.Mips[FirstMip + Index];
        Result->GetTextureResourceData()->InitMipData(Mip.Data.Data(), TextureAssets::GetRowPitch(Texture.Format, Mip.Width), Mip.Data.Size(), Index);
    }

    if (!Result->CreateRHITexture(false))
    {
        OutError = FString::Printf(TEXT("The RHI texture for '%s' couldn't be created"), *Asset.Path);
        return nullptr;
    }

    Result->ReleaseData();
    Result->SetDebugName(Asset.Name);
    Result->SetFilename(DiskPath);
    Result->SetContentHash(ContentHash);
    return Result;
}
