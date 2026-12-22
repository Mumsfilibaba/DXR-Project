#pragma once
#include "FormatOpenEXR/OpenEXR.h"

// Internal to the OpenEXR reader: the compressions whose data depends on the chunk's layout, and OpenEXR's Huffman coder, which PIZ and DWA share

// The lines a chunk holds and the channels sampled on them, which tell a compression how its data is laid out
struct FEXRChunkLines
{
    const TArray<FEXRChannel>* Channels = nullptr;
    int32 MinX   = 0;
    int32 MaxX   = -1;
    int32 FirstY = 0;
    int32 LastY  = -1;

    /** @brief For deep samples, each line's number of them, which every channel has on it; null for ordinary lines */
    const uint64* DeepLineSamples = nullptr;
};

struct EXRCodecs
{
    /** @return Returns how many of a channel's samples lie in [Min, Max] at Sampling, as OpenEXR counts them */
    NODISCARD static int32 CountSamples(int32 Sampling, int32 Min, int32 Max);

    /** @return Returns the remainder of Value over Divisor that is never negative */
    NODISCARD static int32 PositiveModulo(int32 Value, int32 Divisor);

    /** @return Returns a sample's size in bytes */
    NODISCARD static int32 GetPixelSize(EEXRPixelType Type);

    /** @brief Undo RLE: a negative count is that many bytes as they are, any other repeats the next byte count + 1 times; exactly OutputSize bytes */
    static bool DecodeRLE(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize);

    /**
     * @brief Undo what RLE and ZIP do before they compress: each byte is its difference from the one before, plus 128, and the bytes at even and
     * odd places are split apart. Bytes are summed in place
     */
    static void UndoPredictorAndSplit(uint8* Bytes, uint64 Size, uint8* Output);

    /** @brief Decode OpenEXR's Huffman data, its code table included, into exactly OutputCount 16-bit values */
    static bool DecodeHuffman(const uint8* Packed, uint64 PackedSize, uint16* Output, uint64 OutputCount);

    /** @brief Undo PIZ: the range bitmap, Huffman data and each channel's 2D wavelet, back into the chunk's lines */
    static bool DecompressPIZ(const FEXRChunkLines& Lines, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize);

    /** @brief Undo DWAA or DWAB: the lossy channels' DCT blocks and the others' zlib or run-length data, back into the chunk's lines */
    static bool DecompressDWA(const FEXRChunkLines& Lines, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize);

    /** @brief Undo PXR24: zlib, then each line's channels from their byte planes of differences, floats from their top 24 bits */
    static bool DecompressPXR24(const FEXRChunkLines& Lines, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize);

    /** @brief Undo B44 or B44A: each half channel's 4x4 blocks and the other channels as stored, back into the chunk's lines */
    static bool DecompressB44(const FEXRChunkLines& Lines, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize);

    /** @brief Undo HTJ2K256, HTJ2K32 or, with bLJ2K, LJ2K: OpenEXR's channel map, then the JPEG 2000 codestream, a component a channel */
    static bool DecompressHTJ2K(const FEXRChunkLines& Lines, bool bLJ2K, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize);

    /** @brief Undo ZSTD: OpenEXR's header, the Zstandard frame, the byte planes, the differences and the sorting by value size */
    static bool DecompressZSTD(const FEXRChunkLines& Lines, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize);
};
