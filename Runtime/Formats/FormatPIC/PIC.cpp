#include "Core/Image/ImageMemory.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "FormatPIC/PIC.h"

// After Softimage's PIC file format description: a 104-byte header, chained channel packets, and each row's channels as the packets say

static constexpr uint64 HEADER_SIZE  = 104;
static constexpr uint8  MAGIC[4]     = { 0x53, 0x80, 0xF6, 0x34 };
static constexpr int32  MAX_PACKETS  = 10;
static constexpr uint8  UNCOMPRESSED = 0;
static constexpr uint8  PURE_RUNS    = 1;
static constexpr uint8  MIXED_RUNS   = 2;

// One stored pixel's channels into Pixel's, in R, G, B, A order of the mask; false when the data ends first
static FORCEINLINE bool ReadChannels(const uint8* Data, uint64 Size, uint64& InOutPosition, uint8 Mask, uint8* OutValues)
{
    for (int32 Channel = 0; Channel < 4; ++Channel)
    {
        if (Mask & (0x80 >> Channel))
        {
            if (InOutPosition >= Size)
            {
                return false;
            }

            OutValues[Channel] = Data[InOutPosition++];
        }
    }

    return true;
}

static FORCEINLINE void StoreChannels(uint8* Pixel, uint8 Mask, const uint8* Values)
{
    for (int32 Channel = 0; Channel < 4; ++Channel)
    {
        if (Mask & (0x80 >> Channel))
        {
            Pixel[Channel] = Values[Channel];
        }
    }
}

bool PIC::IsPIC(const uint8* Data, uint64 Size)
{
    return Size >= HEADER_SIZE && Memory::Memcmp(Data, MAGIC, 4) == 0 && Memory::Memcmp(Data + 88, "PICT", 4) == 0;
}

bool PIC::Read(const uint8* Data, uint64 Size, bool bDecode, FPICImage& OutImage, FString& OutError)
{
    TRACE_SCOPE(TEXT("PIC: read"));

    OutImage = FPICImage();
    if (!IsPIC(Data, Size))
    {
        OutError = FString(TEXT("it doesn't start with Softimage's PIC magic and \"PICT\""));
        return false;
    }

    OutImage.Width  = (int32(Data[92]) << 8) | Data[93];
    OutImage.Height = (int32(Data[94]) << 8) | Data[95];
    if (OutImage.Width == 0 || OutImage.Height == 0)
    {
        OutError = FString::Printf(TEXT("it's %d x %d, without pixels"), OutImage.Width, OutImage.Height);
        return false;
    }

    // The packets, chained until one says it's the last
    uint64 Position    = HEADER_SIZE;
    uint8  AllChannels = 0;
    bool   bChained    = true;
    while (bChained)
    {
        if (Position + 4 > Size)
        {
            OutError = FString(TEXT("its channel packets run past the end of the file"));
            return false;
        }

        if (OutImage.Packets.Size() >= MAX_PACKETS)
        {
            OutError = FString::Printf(TEXT("it has more than %d channel packets"), MAX_PACKETS);
            return false;
        }

        bChained = Data[Position] != 0;
        const uint8 Bits = Data[Position + 1];
        FPICImage::FPacket& Packet = OutImage.Packets.Emplace();
        Packet.Compression = Data[Position + 2];
        Packet.Channels    = Data[Position + 3];
        Position += 4;
        if (Bits != 8)
        {
            OutError = FString::Printf(TEXT("its channels are %u bits, and only 8 can be read"), Bits);
            return false;
        }

        if (Packet.Compression > MIXED_RUNS)
        {
            OutError = FString::Printf(TEXT("a channel packet's compression is %u, which PIC doesn't have"), Packet.Compression);
            return false;
        }

        AllChannels |= Packet.Channels;
    }

    OutImage.NumChannels = (AllChannels & 0x10) ? 4 : 3;
    if (!bDecode)
    {
        return true;
    }

    const int64 Width = OutImage.Width;
    if (!ImageMemory::AllocateFilled(Width, OutImage.Height, 4, uint8(255), OutImage.Pixels, OutError))
    {
        return false;
    }

    bool bShort   = false;
    bool bOverrun = false;
    for (int64 Y = 0; Y < OutImage.Height && !bShort; ++Y)
    {
        uint8* Row = OutImage.Pixels.Data() + Y * Width * 4;
        for (const FPICImage::FPacket& Packet : OutImage.Packets)
        {
            uint8 Values[4] = { 0, 0, 0, 0 };
            if (Packet.Compression == UNCOMPRESSED)
            {
                for (int64 X = 0; X < Width && !bShort; ++X)
                {
                    bShort = !ReadChannels(Data, Size, Position, Packet.Channels, Values);
                    if (!bShort)
                    {
                        StoreChannels(Row + X * 4, Packet.Channels, Values);
                    }
                }

                continue;
            }

            int64 X = 0;
            while (X < Width && !bShort)
            {
                if (Position >= Size)
                {
                    bShort = true;
                    break;
                }

                int64 Count = Data[Position++];
                if (Packet.Compression == PURE_RUNS)
                {
                    // A count and one pixel repeated that many times
                    bShort   = !ReadChannels(Data, Size, Position, Packet.Channels, Values);
                    bOverrun = bOverrun || X + Count > Width;
                    for (int64 Repeat = 0; Repeat < Count && X < Width && !bShort; ++Repeat)
                    {
                        StoreChannels(Row + X++ * 4, Packet.Channels, Values);
                    }

                    continue;
                }

                // Mixed: under 128 is that many plus one pixels as they are; 128 is a 16-bit count of a repeat, past it a count less 127
                if (Count >= 128)
                {
                    if (Count == 128)
                    {
                        if (Position + 2 > Size)
                        {
                            bShort = true;
                            break;
                        }

                        Count = (int64(Data[Position]) << 8) | Data[Position + 1];
                        Position += 2;
                    }
                    else
                    {
                        Count -= 127;
                    }

                    bShort = !ReadChannels(Data, Size, Position, Packet.Channels, Values);
                    bOverrun = bOverrun || X + Count > Width;
                    for (int64 Repeat = 0; Repeat < Count && X < Width && !bShort; ++Repeat)
                    {
                        StoreChannels(Row + X++ * 4, Packet.Channels, Values);
                    }

                    continue;
                }

                ++Count;
                bOverrun = bOverrun || X + Count > Width;
                for (int64 Literal = 0; Literal < Count && !bShort; ++Literal)
                {
                    bShort = !ReadChannels(Data, Size, Position, Packet.Channels, Values);
                    if (!bShort && X < Width)
                    {
                        StoreChannels(Row + X * 4, Packet.Channels, Values);
                    }

                    ++X;
                }
            }
        }
    }

    if (bShort)
    {
        OutImage.Warnings.Add(FString(TEXT("Its pixel data ends early, so the rest is left white and opaque")));
    }

    if (bOverrun)
    {
        OutImage.Warnings.Add(FString(TEXT("Some of its runs go past the end of their row, and are cut there")));
    }

    return true;
}
