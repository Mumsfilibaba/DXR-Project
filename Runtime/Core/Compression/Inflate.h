#pragma once
#include "Core/Core.h"

struct CORE_API Inflate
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
