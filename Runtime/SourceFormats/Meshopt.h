#pragma once
#include "Core/Containers/String.h"

// meshoptimizer's codecs as EXT_meshopt_compression and KHR_meshopt_compression define them: each decodes a buffer view's compressed bytes
// into Count elements of Stride bytes, and refuses a stream that isn't one with the reason in OutError
struct SOURCEFORMATS_API Meshopt
{
    /** @brief Mode ATTRIBUTES: the vertex codec, version 0 (EXT and KHR) or version 1 with its control and channel modes (KHR) */
    static bool DecodeVertexBuffer(uint8* Output, int32 Count, int32 Stride, const uint8* Data, int64 Size, FString& OutError);

    /** @brief Mode TRIANGLES: the index buffer codec, its edge and vertex FIFOs, as 2- or 4-byte indices */
    static bool DecodeIndexBuffer(uint8* Output, int32 Count, int32 IndexSize, const uint8* Data, int64 Size, FString& OutError);

    /** @brief Mode INDICES: the index sequence codec, deltas from two baselines, as 2- or 4-byte indices */
    static bool DecodeIndexSequence(uint8* Output, int32 Count, int32 IndexSize, const uint8* Data, int64 Size, FString& OutError);

    /**
     * @brief A filter over decoded attributes, in place: OCTAHEDRAL normals of 8- or 16-bit components, QUATERNION rotations of 16-bit
     * components, EXPONENTIAL floats, or KHR's COLOR from YCoCg; NONE leaves them. Rounding is half away from zero, as the reference has it
     */
    static bool ApplyFilter(const FString& Filter, uint8* Data, int32 Count, int32 Stride, FString& OutError);
};
