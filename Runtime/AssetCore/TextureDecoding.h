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

    /** @brief Decode a BC4 block's 16 texels, a row at a time from the top left */
    static void DecodeBC4Block(const uint8* Block, float (&OutTexels)[16]);

    /** @brief Decode an unsigned BC6H block's 16 texels to the bits of half floats, RGB, a row at a time from the top left */
    static void DecodeBC6HBlock(const uint8* Block, uint16 (&OutTexels)[16][3]);

    /** @brief Decode a BC7 block's 16 texels to 8-bit RGBA, a row at a time from the top left */
    static void DecodeBC7Block(const uint8* Block, uint8 (&OutTexels)[16][4]);
};
