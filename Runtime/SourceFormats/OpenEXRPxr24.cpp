#include "Core/Containers/Array.h"
#include "Core/Memory/Memory.h"
#include "Core/Templates/NumericLimits.h"
#include "SourceFormats/Compression.h"
#include "SourceFormats/OpenEXRCodecs.h"

// PXR24, ported from OpenEXRCore's internal_pxr24 (BSD-3-Clause, Copyright Contributors to the OpenEXR Project, see LICENSE-OpenEXR.md).
// Under zlib, each line holds every channel sampled on it in turn, each channel's samples as their difference from the one before, split
// into planes of bytes from the highest: four for a uint, two for a half and three for a float, which keeps only its top 24 bits

static int32 GetPlaneCount(EEXRPixelType Type)
{
    switch (Type)
    {
        case EEXRPixelType::UInt: return 4;
        case EEXRPixelType::Half: return 2;
        default:                  return 3;
    }
}

bool EXRCodecs::DecompressPXR24(const FEXRChunkLines& Lines, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize)
{
    uint64 PlanesSize = 0;
    for (int32 Y = Lines.FirstY; Y <= Lines.LastY; ++Y)
    {
        for (const FEXRChannel& Channel : *Lines.Channels)
        {
            const bool bSampled = PositiveModulo(Y, Channel.YSampling) == 0;
            PlanesSize += bSampled ? uint64(CountSamples(Channel.XSampling, Lines.MinX, Lines.MaxX)) * GetPlaneCount(Channel.Type) : 0;
        }
    }

    TArray<uint8> Planes;
    Planes.Resize(static_cast<int32>(PlanesSize));
    if (PlanesSize > uint64(TNumericLimits<int32>::Max()) || !Inflate::DecompressZlib(Packed, PackedSize, Planes.Data(), PlanesSize))
    {
        return false;
    }

    const uint8* In      = Planes.Data();
    uint64       Written = 0;
    for (int32 Y = Lines.FirstY; Y <= Lines.LastY; ++Y)
    {
        for (const FEXRChannel& Channel : *Lines.Channels)
        {
            if (PositiveModulo(Y, Channel.YSampling) != 0)
            {
                continue;
            }

            const int32  Width     = CountSamples(Channel.XSampling, Lines.MinX, Lines.MaxX);
            const int32  NumPlanes = GetPlaneCount(Channel.Type);
            const uint64 PixelSize = Channel.Type == EEXRPixelType::Half ? 2 : 4;
            if (Written + uint64(Width) * PixelSize > OutputSize)
            {
                return false;
            }

            // The highest plane holds bits 24 to 31, or a half's 8 to 15
            const int32 TopShift = Channel.Type == EEXRPixelType::Half ? 8 : 24;

            uint32 Value = 0;
            for (int32 X = 0; X < Width; ++X)
            {
                uint32 Difference = 0;
                for (int32 Plane = 0; Plane < NumPlanes; ++Plane)
                {
                    Difference |= uint32(In[Plane * Width + X]) << (TopShift - Plane * 8);
                }

                Value += Difference;
                if (Channel.Type == EEXRPixelType::Half)
                {
                    const uint16 Half = static_cast<uint16>(Value);
                    Memory::Memcpy(Output + Written, &Half, sizeof(uint16));
                }
                else
                {
                    Memory::Memcpy(Output + Written, &Value, sizeof(uint32));
                }

                Written += PixelSize;
            }

            In += uint64(NumPlanes) * Width;
        }
    }

    return Written == OutputSize;
}
