#pragma once
#include "Core/CoreTypes.h"

// Decoders for the BC block-compressed formats as the Khronos Data Format Specification defines them, each block's 16 texels a row at a
// time from the top left
struct SOURCEFORMATS_API BlockDecoding
{
    /** @brief The texels a block covers across and down */
    static constexpr int32 BlockSize = 4;

    /**
     * @brief Decode a BC1 block to RGBA in [0, 1]. With bAllowTransparent, a block whose first colour isn't above its second has three colours
     * and transparent black, as BC1 has; BC2's and BC3's colour blocks always have four colours
     */
    static void DecodeBC1Block(const uint8* Block, bool bAllowTransparent, float (&OutTexels)[16][4]);

    /** @brief Decode a BC2 block to RGBA in [0, 1]: 4-bit alpha, then a BC1 colour block */
    static void DecodeBC2Block(const uint8* Block, float (&OutTexels)[16][4]);

    /** @brief Decode a BC3 block to RGBA in [0, 1]: alpha as a BC4 block, then a BC1 colour block */
    static void DecodeBC3Block(const uint8* Block, float (&OutTexels)[16][4]);

    /** @brief Decode a BC4 block's 16 texels, in [0, 1], or in [-1, 1] when bSigned */
    static void DecodeBC4Block(const uint8* Block, bool bSigned, float (&OutTexels)[16]);

    /** @brief Decode a BC5 block's 16 texels: red and green as two BC4 blocks */
    static void DecodeBC5Block(const uint8* Block, bool bSigned, float (&OutTexels)[16][2]);

    /** @brief Decode a BC6H block's 16 texels to the bits of half floats, RGB: unsigned (UF16), or signed (SF16) when bSigned */
    static void DecodeBC6HBlock(const uint8* Block, bool bSigned, uint16 (&OutTexels)[16][3]);

    /** @brief Decode a BC7 block's 16 texels to 8-bit RGBA */
    static void DecodeBC7Block(const uint8* Block, uint8 (&OutTexels)[16][4]);
};
