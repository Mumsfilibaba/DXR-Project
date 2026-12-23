#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "FormatGLTF/Meshopt.h"

#include <cmath>

// After the EXT_meshopt_compression and KHR_meshopt_compression specifications, the reference implementation, meshoptimizer (MIT, Copyright
// Arseny Kapoulkine, see LICENSE-meshoptimizer.md), settling what they leave open: where the vertex codec's tail padding sits, how its
// 16-bit and XOR channels combine their byte planes, and how the filters round

static constexpr uint8  VERTEX_HEADER       = 0xA0;
static constexpr uint8  TRIANGLE_HEADER     = 0xE0;
static constexpr uint8  SEQUENCE_HEADER     = 0xD0;
static constexpr int32  VERTEX_TAIL_MINIMUM[2] = { 32, 24 };
static constexpr int32  MAX_VERTEX_BLOCK     = 256;
static constexpr int32  GROUP_SIZE          = 16;
static constexpr int32  TRIANGLE_TABLE_SIZE  = 16;
static constexpr int32  SEQUENCE_TAIL_SIZE   = 4;

// The bits a group's header selects: version 0's, and version 1's for its two control modes that have headers
static constexpr int32 VERSION_ZERO_BITS[4] = { 0, 2, 4, 8 };
static constexpr int32 CONTROL_BITS[2][4]   = { { 0, 1, 2, 4 }, { 1, 2, 4, 8 } };

// A varint of up to five bytes, seven bits each, least significant first; false where it runs past End or doesn't end in five
static bool ReadVarint(const uint8*& Data, const uint8* End, uint32& OutValue)
{
    OutValue = 0;
    for (int32 Byte = 0; Byte < 5; ++Byte)
    {
        if (Data >= End)
        {
            return false;
        }

        const uint8 Value = *Data++;
        OutValue |= static_cast<uint32>(Value & 0x7F) << (7 * Byte);
        if ((Value & 0x80) == 0)
        {
            return true;
        }
    }

    return false;
}

static void WriteIndex(uint8* Output, int32 Index, int32 IndexSize, uint32 Value)
{
    if (IndexSize == 2)
    {
        const uint16 Short = static_cast<uint16>(Value);
        Memory::Memcpy(Output + Index * 2, &Short, sizeof(Short));
    }
    else
    {
        Memory::Memcpy(Output + Index * 4, &Value, sizeof(Value));
    }
}

static uint32 RotateRight(uint32 Value, int32 Amount)
{
    return Amount == 0 ? Value : (Value >> Amount) | (Value << (32 - Amount));
}

static int32 RoundAway(float Value)
{
    return static_cast<int32>(Value + (Value >= 0.0f ? 0.5f : -0.5f));
}

// One byte plane of a vertex block: its groups' header bits and packed deltas, or a version 1 control mode's literal bytes or zeros
static bool DecodePlane(const uint8*& Data, const uint8* End, int32 Version, int32 Control, int32 Count, uint8* OutPlane)
{
    const int32 Aligned   = (Count + GROUP_SIZE - 1) & ~(GROUP_SIZE - 1);
    const int32 NumGroups = Aligned / GROUP_SIZE;
    Memory::Memzero(OutPlane, Aligned);
    if (Version == 1 && Control == 2)
    {
        return true;
    }

    if (Version == 1 && Control == 3)
    {
        if (End - Data < Count)
        {
            return false;
        }

        Memory::Memcpy(OutPlane, Data, Count);
        Data += Count;
        return true;
    }

    const int32* Bits       = Version == 0 ? VERSION_ZERO_BITS : CONTROL_BITS[Control];
    const int32  HeaderSize = (NumGroups + 3) / 4;
    if (End - Data < HeaderSize)
    {
        return false;
    }

    const uint8* Header = Data;
    Data += HeaderSize;
    for (int32 Group = 0; Group < NumGroups; ++Group)
    {
        const int32 Width  = Bits[(Header[Group / 4] >> ((Group % 4) * 2)) & 3];
        uint8*      Values = OutPlane + Group * GROUP_SIZE;
        if (Width == 0)
        {
            continue;
        }

        if (Width == 8)
        {
            if (End - Data < GROUP_SIZE)
            {
                return false;
            }

            Memory::Memcpy(Values, Data, GROUP_SIZE);
            Data += GROUP_SIZE;
            continue;
        }

        // Fields of 1 bit are least significant first, of 2 and 4 bits most significant first; a field of all ones is a byte after them
        const int32 PackedSize = GROUP_SIZE * Width / 8;
        if (End - Data < PackedSize)
        {
            return false;
        }

        const uint8* Packed   = Data;
        const uint8  Sentinel = static_cast<uint8>((1 << Width) - 1);
        Data += PackedSize;
        for (int32 Element = 0; Element < GROUP_SIZE; ++Element)
        {
            const int32 Bit   = Element * Width;
            const int32 Shift = Width == 1 ? Bit % 8 : 8 - Width - Bit % 8;
            const uint8 Field = static_cast<uint8>((Packed[Bit / 8] >> Shift) & Sentinel);
            if (Field != Sentinel)
            {
                Values[Element] = Field;
            }
            else if (Data < End)
            {
                Values[Element] = *Data++;
            }
            else
            {
                return false;
            }
        }
    }

    return true;
}

bool Meshopt::DecodeVertexBuffer(uint8* Output, int32 Count, int32 Stride, const uint8* Data, int64 Size, FString& OutError)
{
    if (Stride < 4 || Stride > 256 || Stride % 4 != 0 || Count < 0)
    {
        OutError = FString::Printf(TEXT("attributes of stride %d aren't ones meshopt encodes"), Stride);
        return false;
    }

    const int32 Version = Size > 0 ? Data[0] & 0x0F : -1;
    if (Size <= 0 || (Data[0] & 0xF0) != VERTEX_HEADER || Version > 1)
    {
        OutError = FString::Printf(TEXT("its attribute header is 0x%02x, not 0xa0 or 0xa1"), Size > 0 ? Data[0] : 0);
        return false;
    }

    // The tail ends the stream: the baseline element and version 1's channel modes, after zeros that bring it to its minimum size
    const int32 RawTail    = Stride + (Version == 1 ? Stride / 4 : 0);
    const int32 PaddedTail = Math::Max(RawTail, VERTEX_TAIL_MINIMUM[Version]);
    if (Size - 1 < PaddedTail)
    {
        OutError = FString::Printf(TEXT("its %lld bytes are shorter than its %d-byte tail"), Size, PaddedTail);
        return false;
    }

    const uint8* Baseline = Data + Size - RawTail;
    const uint8* Channels = Version == 1 ? Baseline + Stride : nullptr;
    for (int32 Channel = 0; Channels && Channel < Stride / 4; ++Channel)
    {
        const int32 Mode = Channels[Channel] & 0x0F;
        if (Mode > 2 || (Mode < 2 && (Channels[Channel] >> 4) != 0))
        {
            OutError = FString::Printf(TEXT("channel %d's mode byte 0x%02x isn't one meshopt defines"), Channel, Channels[Channel]);
            return false;
        }
    }

    uint8 Last[256];
    uint8 Planes[256][MAX_VERTEX_BLOCK];
    Memory::Memcpy(Last, Baseline, Stride);

    const int32  BlockSize = Math::Min((8192 / Stride) & ~(GROUP_SIZE - 1), MAX_VERTEX_BLOCK);
    const uint8* Cursor    = Data + 1;
    const uint8* End       = Data + Size - PaddedTail;
    for (int32 Start = 0; Start < Count; Start += BlockSize)
    {
        const int32 NumElements = Math::Min(BlockSize, Count - Start);
        const uint8* Controls   = nullptr;
        if (Version == 1)
        {
            if (End - Cursor < Stride / 4)
            {
                OutError = FString(TEXT("its attribute data runs short"));
                return false;
            }

            Controls = Cursor;
            Cursor  += Stride / 4;
        }

        for (int32 Byte = 0; Byte < Stride; ++Byte)
        {
            const int32 Control = Controls ? (Controls[Byte / 4] >> ((Byte % 4) * 2)) & 3 : 0;
            if (!DecodePlane(Cursor, End, Version, Control, NumElements, Planes[Byte]))
            {
                OutError = FString(TEXT("its attribute data runs short"));
                return false;
            }
        }

        // Each channel of four bytes undoes its deltas from the element before: byte deltas, 16-bit deltas, or a rotated XOR
        for (int32 Channel = 0; Channel < Stride / 4; ++Channel)
        {
            const int32 Byte     = Channel * 4;
            const int32 Mode     = Channels ? Channels[Channel] & 0x0F : 0;
            const int32 Rotation = Channels ? Channels[Channel] >> 4 : 0;
            for (int32 Element = 0; Element < NumElements; ++Element)
            {
                uint8* Target = Output + static_cast<int64>(Start + Element) * Stride + Byte;
                if (Mode == 0)
                {
                    for (int32 Lane = 0; Lane < 4; ++Lane)
                    {
                        const uint8 Encoded = Planes[Byte + Lane][Element];
                        const uint8 Delta   = static_cast<uint8>((Encoded >> 1) ^ (0u - (Encoded & 1u)));
                        Last[Byte + Lane]   = static_cast<uint8>(Last[Byte + Lane] + Delta);
                        Target[Lane]        = Last[Byte + Lane];
                    }
                }
                else if (Mode == 1)
                {
                    for (int32 Half = 0; Half < 4; Half += 2)
                    {
                        const uint16 Encoded  = static_cast<uint16>(Planes[Byte + Half][Element] | (Planes[Byte + Half + 1][Element] << 8));
                        const uint16 Delta    = static_cast<uint16>((Encoded >> 1) ^ (0u - (Encoded & 1u)));
                        const uint16 Previous = static_cast<uint16>(Last[Byte + Half] | (Last[Byte + Half + 1] << 8));
                        const uint16 Value    = static_cast<uint16>(Previous + Delta);
                        Last[Byte + Half]     = static_cast<uint8>(Value);
                        Last[Byte + Half + 1] = static_cast<uint8>(Value >> 8);
                        Target[Half]          = Last[Byte + Half];
                        Target[Half + 1]      = Last[Byte + Half + 1];
                    }
                }
                else
                {
                    const uint32 Encoded  = static_cast<uint32>(Planes[Byte][Element]) | (static_cast<uint32>(Planes[Byte + 1][Element]) << 8) |
                                            (static_cast<uint32>(Planes[Byte + 2][Element]) << 16) | (static_cast<uint32>(Planes[Byte + 3][Element]) << 24);
                    uint32 Previous;
                    Memory::Memcpy(&Previous, Last + Byte, sizeof(Previous));
                    const uint32 Value = RotateRight(Encoded, Rotation) ^ Previous;
                    Memory::Memcpy(Last + Byte, &Value, sizeof(Value));
                    Memory::Memcpy(Target, &Value, sizeof(Value));
                }
            }
        }
    }

    if (Cursor != End)
    {
        OutError = FString::Printf(TEXT("its attribute data ends %lld bytes before its tail"), static_cast<int64>(End - Cursor));
        return false;
    }

    return true;
}

// The edge and vertex FIFOs of the triangle codec, the newest entry at index 0; reading an entry never written refuses the stream
class FMeshoptTriangleState
{
public:
    bool ReadEdge(int32 Relative, uint32& OutA, uint32& OutB) const
    {
        const int32 Slot = (EdgeOffset - 1 - Relative) & 15;
        OutA = Edges[Slot][0];
        OutB = Edges[Slot][1];
        return bEdgeWritten[Slot];
    }

    bool ReadVertex(int32 Slot, uint32& OutVertex) const
    {
        OutVertex = Vertices[Slot & 15];
        return bWritten[Slot & 15];
    }

    NODISCARD int32 GetVertexOffset() const
    {
        return VertexOffset;
    }

    void PushEdge(uint32 A, uint32 B)
    {
        Edges[EdgeOffset][0]     = A;
        Edges[EdgeOffset][1]     = B;
        bEdgeWritten[EdgeOffset] = true;
        EdgeOffset = (EdgeOffset + 1) & 15;
    }

    void PushVertex(uint32 Vertex)
    {
        Vertices[VertexOffset] = Vertex;
        bWritten[VertexOffset] = true;
        VertexOffset = (VertexOffset + 1) & 15;
    }

private:
    uint32 Edges[16][2]     = {};
    bool   bEdgeWritten[16] = {};
    uint32 Vertices[16]     = {};
    bool   bWritten[16]     = {};
    int32  EdgeOffset   = 0;
    int32  VertexOffset = 0;
};

bool Meshopt::DecodeIndexBuffer(uint8* Output, int32 Count, int32 IndexSize, const uint8* Data, int64 Size, FString& OutError)
{
    const int32 NumTriangles = Count / 3;
    if (Count < 0 || Count % 3 != 0 || (IndexSize != 2 && IndexSize != 4))
    {
        OutError = FString::Printf(TEXT("triangles of %d indices of %d bytes aren't ones meshopt encodes"), Count, IndexSize);
        return false;
    }

    const int32 Version = Size > 0 ? Data[0] & 0x0F : -1;
    if (Size < 1 + NumTriangles + TRIANGLE_TABLE_SIZE || (Data[0] & 0xF0) != TRIANGLE_HEADER || Version > 1)
    {
        OutError = FString::Printf(TEXT("its triangle header is 0x%02x, not 0xe0 or 0xe1, or its %lld bytes are too few for %d triangles"), Size > 0 ? Data[0] : 0, Size, NumTriangles);
        return false;
    }

    // Version 0 has no codes for the last index plus or minus one
    const uint8* Codes    = Data + 1;
    const uint8* Cursor   = Codes + NumTriangles;
    const uint8* End      = Data + Size - TRIANGLE_TABLE_SIZE;
    const uint8* Table    = End;
    const int32  MaxCached = Version == 1 ? 13 : 15;

    FMeshoptTriangleState State;
    uint32 Next = 0;
    uint32 Last = 0;
    const auto DecodeIndex = [&](uint32& OutIndex)
    {
        uint32 Value = 0;
        if (!ReadVarint(Cursor, End, Value))
        {
            return false;
        }

        Last    += (Value & 1) ? ~(Value >> 1) : (Value >> 1);
        OutIndex = Last;
        return true;
    };

    for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
    {
        const uint8 Code = Codes[Triangle];
        uint32      A    = 0;
        uint32      B    = 0;
        uint32      C    = 0;
        bool        bValid = true;
        if (Code < 0xF0)
        {
            // An edge of the FIFO and a third vertex: new, cached, one from the last, or coded
            const int32 Third = Code & 15;
            bValid = State.ReadEdge(Code >> 4, A, B);
            if (Third == 0)
            {
                C = Next++;
                State.PushVertex(C);
            }
            else if (Third < MaxCached)
            {
                bValid = bValid && State.ReadVertex(State.GetVertexOffset() - 1 - Third, C);
            }
            else
            {
                if (Third == 15)
                {
                    bValid = bValid && DecodeIndex(C);
                }
                else
                {
                    C    = Third == 13 ? Last - 1 : Last + 1;
                    Last = C;
                }

                State.PushVertex(C);
            }

            State.PushEdge(C, B);
            State.PushEdge(A, C);
        }
        else
        {
            // Three vertices: the next new one, or a coded one, then each of the other two new, cached or coded, as the table or a byte gives
            const bool  bTable  = Code < 0xFE;
            uint8       Aux     = 0;
            if (bTable)
            {
                Aux = Table[Code & 15];
            }
            else if (Cursor < End)
            {
                Aux = *Cursor++;
            }
            else
            {
                bValid = false;
            }

            if (!bTable && Aux == 0)
            {
                Next = 0;
            }

            const int32 First  = Code == 0xFF ? 15 : 0;
            const int32 Second = Aux >> 4;
            const int32 Third  = Aux & 15;
            const int32 Offset = State.GetVertexOffset();
            const int32 Coded  = bTable ? 16 : 15;
            if (First == 0)
            {
                A = Next++;
            }

            if (Second == 0)
            {
                B = Next++;
            }
            else if (Second < Coded)
            {
                bValid = bValid && State.ReadVertex(Offset - Second, B);
            }

            if (Third == 0)
            {
                C = Next++;
            }
            else if (Third < Coded)
            {
                bValid = bValid && State.ReadVertex(Offset - Third, C);
            }

            bValid = bValid && (First != 15 || DecodeIndex(A)) && (Second != Coded || DecodeIndex(B)) && (Third != Coded || DecodeIndex(C));
            State.PushVertex(A);
            if (Second == 0 || Second == Coded)
            {
                State.PushVertex(B);
            }

            if (Third == 0 || Third == Coded)
            {
                State.PushVertex(C);
            }

            State.PushEdge(B, A);
            State.PushEdge(C, B);
            State.PushEdge(A, C);
        }

        if (!bValid)
        {
            OutError = FString::Printf(TEXT("triangle %d reads past its data or a FIFO entry never written"), Triangle);
            return false;
        }

        WriteIndex(Output, Triangle * 3 + 0, IndexSize, A);
        WriteIndex(Output, Triangle * 3 + 1, IndexSize, B);
        WriteIndex(Output, Triangle * 3 + 2, IndexSize, C);
    }

    if (Cursor != End)
    {
        OutError = FString::Printf(TEXT("its triangle data ends %lld bytes before its table"), static_cast<int64>(End - Cursor));
        return false;
    }

    return true;
}

bool Meshopt::DecodeIndexSequence(uint8* Output, int32 Count, int32 IndexSize, const uint8* Data, int64 Size, FString& OutError)
{
    if (Count < 0 || (IndexSize != 2 && IndexSize != 4))
    {
        OutError = FString::Printf(TEXT("%d indices of %d bytes aren't ones meshopt encodes"), Count, IndexSize);
        return false;
    }

    if (Size < 1 + static_cast<int64>(Count) + SEQUENCE_TAIL_SIZE || (Data[0] & 0xF0) != SEQUENCE_HEADER || (Data[0] & 0x0F) > 1)
    {
        OutError = FString::Printf(TEXT("its index header is 0x%02x, not 0xd0 or 0xd1, or its %lld bytes are too few for %d indices"), Size > 0 ? Data[0] : 0, Size, Count);
        return false;
    }

    // Each index is a delta from one of two baselines, which its low bit picks
    const uint8* Cursor   = Data + 1;
    const uint8* End      = Data + Size - SEQUENCE_TAIL_SIZE;
    uint32       Last[2]  = { 0, 0 };
    for (int32 Index = 0; Index < Count; ++Index)
    {
        uint32 Value = 0;
        if (!ReadVarint(Cursor, End, Value))
        {
            OutError = FString::Printf(TEXT("index %d reads past its data"), Index);
            return false;
        }

        const uint32 Baseline = Value & 1;
        const uint32 Coded    = Value >> 1;
        Last[Baseline] += (Coded & 1) ? ~(Coded >> 1) : (Coded >> 1);
        WriteIndex(Output, Index, IndexSize, Last[Baseline]);
    }

    if (Cursor != End)
    {
        OutError = FString::Printf(TEXT("its index data ends %lld bytes before its tail"), static_cast<int64>(End - Cursor));
        return false;
    }

    return true;
}

// Unit normals from octahedral coordinates, the third component the scale; the fourth is kept
template<typename ComponentType>
static bool DecodeOctahedral(uint8* Data, int32 Count, int32 Stride, float Maximum)
{
    for (int32 Element = 0; Element < Count; ++Element)
    {
        ComponentType Values[4];
        Memory::Memcpy(Values, Data + static_cast<int64>(Element) * Stride, sizeof(Values));
        float X = static_cast<float>(Values[0]);
        float Y = static_cast<float>(Values[1]);
        const float Z = static_cast<float>(Values[2]) - std::fabs(X) - std::fabs(Y);
        const float T = Math::Min(Z, 0.0f);
        X = X >= 0.0f ? X + T : X - T;
        Y = Y >= 0.0f ? Y + T : Y - T;

        const float Length = std::sqrt(X * X + Y * Y + Z * Z);
        if (!(Length > 0.0f))
        {
            return false;
        }

        const float Scale = Maximum / Length;
        Values[0] = static_cast<ComponentType>(RoundAway(X * Scale));
        Values[1] = static_cast<ComponentType>(RoundAway(Y * Scale));
        Values[2] = static_cast<ComponentType>(RoundAway(Z * Scale));
        Memory::Memcpy(Data + static_cast<int64>(Element) * Stride, Values, sizeof(Values));
    }

    return true;
}

// YCoCg colours and alpha of K bits, K from alpha's highest bit, to unsigned normalized components
template<typename ComponentType, typename SignedType>
static bool DecodeColor(uint8* Data, int32 Count, int32 Stride, float Maximum)
{
    for (int32 Element = 0; Element < Count; ++Element)
    {
        ComponentType Values[4];
        Memory::Memcpy(Values, Data + static_cast<int64>(Element) * Stride, sizeof(Values));
        int32 Scale = Values[3];
        for (int32 Shift = 1; Shift < static_cast<int32>(sizeof(ComponentType)) * 8; Shift *= 2)
        {
            Scale |= Scale >> Shift;
        }

        if (Scale == 0)
        {
            return false;
        }

        const int32 Luma   = Values[0];
        const int32 Orange = static_cast<SignedType>(Values[1]);
        const int32 Green  = static_cast<SignedType>(Values[2]);
        const int32 Alpha  = ((Values[3] << 1) & Scale) | (Values[3] & 1);
        const int32 Colors[4] = { Luma + Orange - Green, Luma + Green, Luma - Orange - Green, Alpha };
        const float Factor = Maximum / static_cast<float>(Scale);
        for (int32 Channel = 0; Channel < 4; ++Channel)
        {
            Values[Channel] = static_cast<ComponentType>(static_cast<int32>(static_cast<float>(Colors[Channel]) * Factor + 0.5f));
        }

        Memory::Memcpy(Data + static_cast<int64>(Element) * Stride, Values, sizeof(Values));
    }

    return true;
}

bool Meshopt::ApplyFilter(const FString& Filter, uint8* Data, int32 Count, int32 Stride, FString& OutError)
{
    if (Filter.IsEmpty() || Filter == TEXT("NONE"))
    {
        return true;
    }

    if (Filter == TEXT("OCTAHEDRAL") && (Stride == 4 || Stride == 8))
    {
        const bool bDecoded = Stride == 4 ? DecodeOctahedral<int8>(Data, Count, Stride, 127.0f) : DecodeOctahedral<int16>(Data, Count, Stride, 32767.0f);
        OutError = bDecoded ? FString() : FString(TEXT("an octahedral normal is of length 0"));
        return bDecoded;
    }

    if (Filter == TEXT("QUATERNION") && Stride >= 8 && Stride % 8 == 0)
    {
        // The three smallest components scaled by the square root of 2, and the largest's index in the fourth's low bits. Its elements are
        // 8 bytes, packed from the start of the view whatever its stride says, as meshoptimizer decodes them
        const float Scale = 32767.0f / std::sqrt(2.0f);
        for (int32 Element = 0; Element < Count; ++Element)
        {
            int16 Values[4];
            Memory::Memcpy(Values, Data + static_cast<int64>(Element) * 8, sizeof(Values));
            const float  One     = static_cast<float>(Values[3] | 3);
            const float  X       = static_cast<float>(Values[0]);
            const float  Y       = static_cast<float>(Values[1]);
            const float  Z       = static_cast<float>(Values[2]);
            const float  W       = std::sqrt(Math::Max(One * One * 2.0f - X * X - Y * Y - Z * Z, 0.0f));
            const float  Factor  = Scale / One;
            const int32  Largest = Values[3] & 3;
            int16        Out[4];
            Out[(Largest + 1) & 3] = static_cast<int16>(RoundAway(X * Factor));
            Out[(Largest + 2) & 3] = static_cast<int16>(RoundAway(Y * Factor));
            Out[(Largest + 3) & 3] = static_cast<int16>(RoundAway(Z * Factor));
            Out[Largest]           = static_cast<int16>(static_cast<int32>(W * Factor + 0.5f));
            Memory::Memcpy(Data + static_cast<int64>(Element) * 8, Out, sizeof(Out));
        }

        return true;
    }

    if (Filter == TEXT("EXPONENTIAL") && Stride % 4 == 0)
    {
        // A 24-bit mantissa times two to an 8-bit exponent, exact in a float
        for (int64 Value = 0; Value < static_cast<int64>(Count) * Stride / 4; ++Value)
        {
            int32 Packed;
            Memory::Memcpy(&Packed, Data + Value * 4, sizeof(Packed));
            const int32  Mantissa = static_cast<int32>(static_cast<uint32>(Packed) << 8) >> 8;
            const int32  Exponent = Packed >> 24;
            const uint32 PowerBits = static_cast<uint32>(Exponent + 127) << 23;
            float        Power;
            Memory::Memcpy(&Power, &PowerBits, sizeof(Power));
            const float Result = Power * static_cast<float>(Mantissa);
            Memory::Memcpy(Data + Value * 4, &Result, sizeof(Result));
        }

        return true;
    }

    if (Filter == TEXT("COLOR") && (Stride == 4 || Stride == 8))
    {
        const bool bDecoded = Stride == 4 ? DecodeColor<uint8, int8>(Data, Count, Stride, 255.0f) : DecodeColor<uint16, int16>(Data, Count, Stride, 65535.0f);
        OutError = bDecoded ? FString() : FString(TEXT("a colour's alpha is 0, which gives its components no scale"));
        return bDecoded;
    }

    OutError = FString::Printf(TEXT("the filter %s doesn't apply to a stride of %d"), *Filter, Stride);
    return false;
}
