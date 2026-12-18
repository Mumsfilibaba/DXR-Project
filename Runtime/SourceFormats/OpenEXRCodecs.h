#pragma once
#include "SourceFormats/OpenEXR.h"

// Internal to the OpenEXR reader: the compressions whose data depends on the chunk's layout, and OpenEXR's Huffman coder, which PIZ and DWA share

// The lines a chunk holds and the channels sampled on them, which tell a compression how its data is laid out
struct FEXRChunkLines
{
    const TArray<FEXRChannel>* Channels = nullptr;
    int32 MinX   = 0;
    int32 MaxX   = -1;
    int32 FirstY = 0;
    int32 LastY  = -1;
};

struct EXRCodecs
{
    /** @return Returns how many of a channel's samples lie in [Min, Max] at Sampling, as OpenEXR counts them */
    NODISCARD static int32 CountSamples(int32 Sampling, int32 Min, int32 Max);

    /** @return Returns the remainder of Value over Divisor that is never negative */
    NODISCARD static int32 PositiveModulo(int32 Value, int32 Divisor);

    /** @brief Decode OpenEXR's Huffman data, its code table included, into exactly OutputCount 16-bit values */
    static bool DecodeHuffman(const uint8* Packed, uint64 PackedSize, uint16* Output, uint64 OutputCount);

    /** @brief Undo PIZ: the range bitmap, Huffman data and each channel's 2D wavelet, back into the chunk's lines */
    static bool DecompressPIZ(const FEXRChunkLines& Lines, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize);

    /** @brief Undo DWAA or DWAB: the lossy channels' DCT blocks and the others' zlib or run-length data, back into the chunk's lines */
    static bool DecompressDWA(const FEXRChunkLines& Lines, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize);
};
