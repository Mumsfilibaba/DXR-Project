#pragma once
#include "Core/Containers/String.h"

struct FORMATOPENVDB_API Blosc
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
