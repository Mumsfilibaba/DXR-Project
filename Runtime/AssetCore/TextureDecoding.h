#pragma once
#include "AssetCore/TextureAsset.h"

struct ASSETCORE_API TextureDecoding
{
    /**
     * @brief Decode one channel of a mip as a shader's Load returns it: UNORM values over their range, sRGB colour made linear, half floats
     * widened, channels a format lacks as 0 (or 1 for alpha), and blocks as the Khronos Data Format Specification defines them
     * @return Returns false for a mip that doesn't exist or holds less data than its format and size need
     */
    static bool DecodeChannel(const FTextureAssetData& Texture, int32 MipIndex, uint32 Channel, TArray<float>& OutValues);
};
