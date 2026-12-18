#include "Core/Containers/Array.h"
#include "Core/Memory/Memory.h"
#include "SourceFormats/BinaryReader.h"
#include "SourceFormats/HTJ2K.h"
#include "SourceFormats/OpenEXRCodecs.h"

// HTJ2K256 and HTJ2K32, after OpenEXRCore's internal_ht and internal_ht_common (BSD-3-Clause, Copyright Contributors to the OpenEXR Project,
// see LICENSE-OpenEXR.md). A chunk starts with a big-endian header, "HT", the length of what follows it, and for each JPEG 2000 component the
// OpenEXR channel it holds; the codestream follows, a component a channel, each sample a half's or a 32-bit value's bits as an integer

static constexpr uint16 HTJ2KMagic = ('H' << 8) | 'T';

bool EXRCodecs::DecompressHTJ2K(const FEXRChunkLines& Lines, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize)
{
    const TArray<FEXRChannel>& Channels = *Lines.Channels;

    FBinaryReader Header(Packed, PackedSize);
    const uint16  Magic         = Header.ReadUInt16BE();
    const uint32  PayloadLength = Header.ReadUInt32BE();
    const uint64  CodestreamStart = Header.Tell() + PayloadLength;
    const uint16  NumComponents = Header.ReadUInt16BE();
    if (Header.HasError() || Magic != HTJ2KMagic || CodestreamStart > PackedSize || NumComponents != Channels.Size())
    {
        return false;
    }

    // Each component's channel, every channel named once
    TArray<int32> ChannelOf;
    TArray<int32> ComponentOf;
    ComponentOf.Reset(Channels.Size(), -1);
    for (int32 Component = 0; Component < NumComponents; ++Component)
    {
        const uint16 Channel = Header.ReadUInt16BE();
        if (Header.HasError() || Channel >= Channels.Size() || ComponentOf[Channel] >= 0)
        {
            return false;
        }

        ChannelOf.Add(Channel);
        ComponentOf[Channel] = Component;
    }

    TArray<FHTJ2KComponent> Components;
    FString                 Error;
    if (!HTJ2K::Decode(Packed + CodestreamStart, PackedSize - CodestreamStart, Components, Error) || Components.Size() != NumComponents)
    {
        return false;
    }

    for (int32 Component = 0; Component < NumComponents; ++Component)
    {
        const FEXRChannel& Channel = Channels[ChannelOf[Component]];
        if (Components[Component].Width != CountSamples(Channel.XSampling, Lines.MinX, Lines.MaxX) || Components[Component].Height != CountSamples(Channel.YSampling, Lines.FirstY, Lines.LastY))
        {
            return false;
        }
    }

    // Each line holds every channel sampled on it in turn
    TArray<int32> NextRow;
    NextRow.Reset(NumComponents, 0);

    uint64 Written = 0;
    for (int32 Y = Lines.FirstY; Y <= Lines.LastY; ++Y)
    {
        for (int32 Index = 0; Index < Channels.Size(); ++Index)
        {
            const FEXRChannel& Channel = Channels[Index];
            if (PositiveModulo(Y, Channel.YSampling) != 0)
            {
                continue;
            }

            const FHTJ2KComponent& Component = Components[ComponentOf[Index]];
            const int64*           Samples   = Component.Samples.Data() + int64(NextRow[ComponentOf[Index]]++) * Component.Width;
            const uint64           PixelSize = Channel.Type == EEXRPixelType::Half ? 2 : 4;
            if (Written + uint64(Component.Width) * PixelSize > OutputSize)
            {
                return false;
            }

            for (int32 X = 0; X < Component.Width; ++X, Written += PixelSize)
            {
                const uint32 Bits = static_cast<uint32>(Samples[X]);
                if (Channel.Type == EEXRPixelType::Half)
                {
                    const uint16 Half = static_cast<uint16>(Bits);
                    Memory::Memcpy(Output + Written, &Half, sizeof(uint16));
                }
                else
                {
                    Memory::Memcpy(Output + Written, &Bits, sizeof(uint32));
                }
            }
        }
    }

    return Written == OutputSize;
}
