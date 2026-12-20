#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

struct FPICImage
{
    int32 Width  = 0;
    int32 Height = 0;

    /** @brief The channel packets as stored: each its compression (0 none, 1 pure run-length, 2 mixed) and channel mask (R 0x80, G 0x40, B 0x20, A 0x10) */
    struct FPacket
    {
        uint8 Compression = 0;
        uint8 Channels    = 0;
    };

    TArray<FPacket> Packets;

    /** @brief The channels the image has: 4 when a packet holds alpha, 3 otherwise */
    int32 NumChannels = 0;

    /** @brief RGBA bytes, row by row from the top; a channel no packet holds is 255 */
    TArray64<uint8> Pixels;

    /** @brief Damage read past: rows cut short, runs past a row's end */
    TArray<FString> Warnings;
};

struct SOURCEFORMATS_API PIC
{
    /** @return Returns true when the bytes start with Softimage's magic and hold "PICT" where its header puts it */
    NODISCARD static bool IsPIC(const uint8* Data, uint64 Size);

    /**
     * @brief Read a Softimage PIC: its channel packets, each uncompressed, pure run-length or mixed run-length over any set of R, G, B
     * and A, rows from the top. What isn't one that can be read, such as channels of other than 8 bits, is refused with the reason in
     * OutError
     * @param bDecode Decode the pixels; without it only the header and packets are read
     */
    static bool Read(const uint8* Data, uint64 Size, bool bDecode, FPICImage& OutImage, FString& OutError);
};
