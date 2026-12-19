#pragma once
#include "AssetCore/AssetRegistry.h"
#include "AssetCore/TextureAsset.h"
#include "Engine/Resources/Texture.h"

struct ENGINE_API TextureAssetLoader
{
    /** @return Returns the RHI format of Format, its sRGB form when bSRGB and it has one, or EFormat::Unknown */
    NODISCARD static EFormat GetRHIFormat(ETextureFormat Format, bool bSRGB);

    /**
     * @return Returns the RHI format a texture asset loads in: its format's sRGB form for sRGB texels, which the hardware decodes on sampling.
     * The material shaders still decode base colour themselves until the renderer plan's 0.7 removes that, whose incorporation counts on it
     */
    NODISCARD static EFormat GetLoadFormat(const FTextureAssetData& Texture);

    /** @return Returns the first of a texture's mips no wider or taller than MaxSize, which the RHI loads, or -1 when none is */
    NODISCARD static int32 GetFirstLoadableMip(const FTextureAssetData& Texture, uint32 MaxSize);

    /**
     * @brief Load a texture asset into an FTexture2D with its RHI texture, as the loader FAssetLoader calls for textures, from its first
     * mip the RHI can load (B7)
     */
    static TSharedPtr<FTexture> Load(const FAssetData& Asset, const FString& DiskPath, FString& OutError);
};
