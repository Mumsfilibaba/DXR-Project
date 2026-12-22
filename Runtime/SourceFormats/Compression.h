#pragma once
#include "Core/Core.h"
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

struct SOURCEFORMATS_API Inflate
{
    /**
     * @brief Inflate raw DEFLATE data (RFC 1951) into Output
     * @param OutWritten Receives how many bytes the data held; when nullptr, the data must fill all of Output
     */
    static bool DecompressRaw(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize, uint64* OutWritten = nullptr);

    /**
     * @brief Inflate a zlib stream (RFC 1950), its header, DEFLATE data and Adler-32 checksum, into Output
     * @param OutWritten Receives how many bytes the data held; when nullptr, the data must fill all of Output
     */
    static bool DecompressZlib(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize, uint64* OutWritten = nullptr);

    /**
     * @brief Inflate a gzip stream (RFC 1952) into Output: each of its members one after another, their checksums and sizes checked
     * @param OutWritten Receives how many bytes the data held; when nullptr, the data must fill all of Output
     */
    static bool DecompressGzip(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize, uint64* OutWritten = nullptr);

    /** @return Returns the Adler-32 checksum of the bytes, as a zlib stream ends with it */
    NODISCARD static uint32 Adler32(const uint8* Bytes, uint64 Size);
};

struct SOURCEFORMATS_API Deflate
{
    /**
     * @brief Compress bytes into a zlib stream (RFC 1950) appended to Output: one DEFLATE block (RFC 1951) of matches from the last 32 KiB and
     * the fixed codes, quick to make rather than the smallest
     */
    static void CompressZlib(const uint8* Input, uint64 InputSize, TArray64<uint8>& Output);
};

struct SOURCEFORMATS_API LZ4
{
    /**
     * @brief Decode one LZ4 block (the block format, without a frame) into Output, checking every length and offset against both buffers
     * @param OutWritten Receives how many bytes the block held
     */
    static bool DecompressBlock(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputCapacity, uint64& OutWritten);
};

struct SOURCEFORMATS_API Blosc
{
    /**
     * @brief Decode a Blosc 1 chunk, as c-blosc 1.21 writes it, into Output, which must take exactly the bytes it holds: a copied chunk, or
     * blocks of LZ4, LZ4HC, zlib or zstd, each split by the bytes of its type, then byte or bit unshuffled. BloscLZ and Snappy are refused by
     * name, as nothing that writes Blosc for the formats read uses them
     */
    static bool Decompress(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize, FString& OutError);

    /** @return Returns the bytes a chunk holds, from its header, or false for one too short to have a header */
    static bool GetDecompressedSize(const uint8* Input, uint64 InputSize, uint64& OutSize);
};
