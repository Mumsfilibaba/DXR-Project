#pragma once
#include "Core/Core.h"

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

    /** @return Returns the Adler-32 checksum of the bytes, as a zlib stream ends with it */
    NODISCARD static uint32 Adler32(const uint8* Bytes, uint64 Size);
};

struct SOURCEFORMATS_API LZ4
{
    /**
     * @brief Decode one LZ4 block (the block format, without a frame) into Output, checking every length and offset against both buffers
     * @param OutWritten Receives how many bytes the block held
     */
    static bool DecompressBlock(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputCapacity, uint64& OutWritten);
};
