#include "Core/Memory/Memory.h"
#include "Core/Misc/BinaryReader.h"
#include "FormatOpenEXR/OpenEXRCodecs.h"

// PIZ and OpenEXR's Huffman coder, ported from OpenEXR's ImfPizCompressor, ImfHuf and ImfWav (BSD-3-Clause, Copyright Contributors to the
// OpenEXR Project, see LICENSE-OpenEXR.md): the data is the format's, so the decoder follows OpenEXR's bit for bit

// Huffman: codes of up to 58 bits for the 65536 values plus a run symbol, decoded 14 bits at a time with longer codes listed per entry
static constexpr int32  HUFFMAN_ENCODE_BITS = 16;
static constexpr int32  HUFFMAN_DECODE_BITS = 14;
static constexpr int32  HUFFMAN_ENCODE_SIZE = (1 << HUFFMAN_ENCODE_BITS) + 1;
static constexpr int32  HUFFMAN_DECODE_SIZE = 1 << HUFFMAN_DECODE_BITS;
static constexpr uint64 HUFFMAN_DECODE_MASK = HUFFMAN_DECODE_SIZE - 1;
static constexpr int32  HUFFMAN_MAX_CODE_LENGTH = 58;
static constexpr uint64 HUFFMAN_HEADER_SIZE = 20;

// In the packed code table a length of 59 to 62 is a short run of zero lengths, and 63 a long run with its length in the next 8 bits
static constexpr uint64 SHORT_ZERO_RUN   = 59;
static constexpr uint64 LONG_ZERO_RUN    = 63;
static constexpr int32  SHORTEST_LONG_RUN = 2 + int32(LONG_ZERO_RUN - SHORT_ZERO_RUN);

// PIZ: a bitmap of the 16-bit values the chunk uses, which the wavelet works on renumbered densely
static constexpr int32 SHORT_RANGE = 1 << 16;
static constexpr int32 BITMAP_SIZE = SHORT_RANGE >> 3;

struct FHuffmanDecodeEntry
{
    // A code of at most HUFFMAN_DECODE_BITS: its length and the value it stands for
    int32 Length = 0;
    int32 Value  = 0;

    // Longer codes starting with this entry's bits, the values they stand for
    TArray<int32> LongValues;
};

static uint64 GetCodeLength(uint64 Code)
{
    return Code & 63;
}

static uint64 GetCode(uint64 Code)
{
    return Code >> 6;
}

// Reads bits most significant first
class FHuffmanBitReader
{
public:
    FHuffmanBitReader(const uint8* InData, const uint8* InEnd)
        : Data(InData)
        , End(InEnd)
        , Bits(0)
        , Count(0)
    {
    }

    bool Read(int32 NumBits, uint64& OutValue)
    {
        while (Count < NumBits)
        {
            if (Data >= End)
            {
                return false;
            }

            Bits   = (Bits << 8) | *Data++;
            Count += 8;
        }

        Count   -= NumBits;
        OutValue = (Bits >> Count) & ((uint64(1) << NumBits) - 1);
        return true;
    }

    const uint8* GetPosition() const
    {
        return Data;
    }

private:
    const uint8* Data;
    const uint8* End;
    uint64       Bits;
    int32        Count;
};

// Each value's code length in the table becomes its length and canonical code, the numerically lowest codes going to the longest lengths
static void BuildCanonicalCodes(TArray<uint64>& InOutCodes)
{
    uint64 CountPerLength[HUFFMAN_MAX_CODE_LENGTH + 1] = {};
    for (uint64 Length : InOutCodes)
    {
        CountPerLength[Length] += 1;
    }

    uint64 Code = 0;
    for (int32 Length = HUFFMAN_MAX_CODE_LENGTH; Length > 0; --Length)
    {
        const uint64 Next = (Code + CountPerLength[Length]) >> 1;
        CountPerLength[Length] = Code;
        Code = Next;
    }

    for (uint64& Entry : InOutCodes)
    {
        const uint64 Length = Entry;
        if (Length > 0)
        {
            Entry = Length | (CountPerLength[Length]++ << 6);
        }
    }
}

static bool UnpackCodeTable(FHuffmanBitReader& Reader, int32 Min, int32 Max, TArray<uint64>& OutCodes)
{
    OutCodes.Reset(HUFFMAN_ENCODE_SIZE, 0);
    for (int32 Value = Min; Value <= Max; ++Value)
    {
        uint64 Length = 0;
        if (!Reader.Read(6, Length))
        {
            return false;
        }

        OutCodes[Value] = Length;
        if (Length >= SHORT_ZERO_RUN)
        {
            uint64 Run = Length - SHORT_ZERO_RUN + 2;
            if (Length == LONG_ZERO_RUN)
            {
                if (!Reader.Read(8, Run))
                {
                    return false;
                }

                Run += SHORTEST_LONG_RUN;
            }

            if (Value + int64(Run) > int64(Max) + 1)
            {
                return false;
            }

            for (uint64 Index = 0; Index < Run; ++Index)
            {
                OutCodes[Value++] = 0;
            }

            --Value;
        }
    }

    BuildCanonicalCodes(OutCodes);
    return true;
}

static bool BuildDecodeTable(const TArray<uint64>& Codes, int32 Min, int32 Max, TArray<FHuffmanDecodeEntry>& OutTable)
{
    OutTable.Resize(HUFFMAN_DECODE_SIZE);
    for (int32 Value = Min; Value <= Max; ++Value)
    {
        const uint64 Code   = GetCode(Codes[Value]);
        const int32  Length = static_cast<int32>(GetCodeLength(Codes[Value]));
        if (Length > 0 && (Code >> Length) != 0)
        {
            return false;
        }

        if (Length > HUFFMAN_DECODE_BITS)
        {
            FHuffmanDecodeEntry& Entry = OutTable[static_cast<int32>(Code >> (Length - HUFFMAN_DECODE_BITS))];
            if (Entry.Length != 0)
            {
                return false;
            }

            Entry.LongValues.Add(Value);
        }
        else if (Length > 0)
        {
            const int32 First = static_cast<int32>(Code << (HUFFMAN_DECODE_BITS - Length));
            for (int32 Index = 0; Index < (1 << (HUFFMAN_DECODE_BITS - Length)); ++Index)
            {
                FHuffmanDecodeEntry& Entry = OutTable[First + Index];
                if (Entry.Length != 0 || !Entry.LongValues.IsEmpty())
                {
                    return false;
                }

                Entry.Length = Length;
                Entry.Value  = Value;
            }
        }
    }

    return true;
}

// Writes a decoded value, or for the run symbol repeats the last value as many times as its next 8 bits say
class FHuffmanOutput
{
public:
    FHuffmanOutput(uint16* InOutput, uint64 InCount, int32 InRunSymbol)
        : Output(InOutput)
        , Count(InCount)
        , Written(0)
        , RunSymbol(InRunSymbol)
    {
    }

    bool Put(int32 Value, uint64& InOutBits, int32& InOutBitCount, const uint8*& InOutData, const uint8* End)
    {
        if (Value != RunSymbol)
        {
            if (Written >= Count)
            {
                return false;
            }

            Output[Written++] = static_cast<uint16>(Value);
            return true;
        }

        if (InOutBitCount < 8)
        {
            if (InOutData >= End)
            {
                return false;
            }

            InOutBits      = (InOutBits << 8) | *InOutData++;
            InOutBitCount += 8;
        }

        InOutBitCount -= 8;
        const uint64 Run = (InOutBits >> InOutBitCount) & 0xFF;
        if (Written == 0 || Run > Count - Written)
        {
            return false;
        }

        const uint16 Last = Output[Written - 1];
        for (uint64 Index = 0; Index < Run; ++Index)
        {
            Output[Written++] = Last;
        }

        return true;
    }

    uint64 GetWritten() const
    {
        return Written;
    }

private:
    uint16* Output;
    uint64  Count;
    uint64  Written;
    int32   RunSymbol;
};

static bool DecodeCodes(const TArray<uint64>& Codes, const TArray<FHuffmanDecodeEntry>& Table, const uint8* Data, uint64 NumBits, int32 RunSymbol, uint16* Output, uint64 Count)
{
    FHuffmanOutput Out(Output, Count, RunSymbol);

    const uint8* End      = Data + (NumBits + 7) / 8;
    uint64       Bits     = 0;
    int32        BitCount = 0;
    while (Data < End)
    {
        Bits      = (Bits << 8) | *Data++;
        BitCount += 8;

        while (BitCount >= HUFFMAN_DECODE_BITS)
        {
            const FHuffmanDecodeEntry& Entry = Table[static_cast<int32>((Bits >> (BitCount - HUFFMAN_DECODE_BITS)) & HUFFMAN_DECODE_MASK)];
            if (Entry.Length > 0)
            {
                BitCount -= Entry.Length;
                if (!Out.Put(Entry.Value, Bits, BitCount, Data, End))
                {
                    return false;
                }

                continue;
            }

            bool bFound = false;
            for (int32 Value : Entry.LongValues)
            {
                const int32 Length = static_cast<int32>(GetCodeLength(Codes[Value]));
                while (BitCount < Length && Data < End)
                {
                    Bits      = (Bits << 8) | *Data++;
                    BitCount += 8;
                }

                if (BitCount >= Length && GetCode(Codes[Value]) == ((Bits >> (BitCount - Length)) & ((uint64(1) << Length) - 1)))
                {
                    BitCount -= Length;
                    bFound    = true;
                    if (!Out.Put(Value, Bits, BitCount, Data, End))
                    {
                        return false;
                    }

                    break;
                }
            }

            if (!bFound)
            {
                return false;
            }
        }
    }

    // The last codes are shorter than a table index: the bits past NumBits in the last byte aren't data
    const int32 Unused = static_cast<int32>((8 - NumBits) & 7);
    Bits     >>= Unused;
    BitCount  -= Unused;
    while (BitCount > 0)
    {
        const FHuffmanDecodeEntry& Entry = Table[static_cast<int32>((Bits << (HUFFMAN_DECODE_BITS - BitCount)) & HUFFMAN_DECODE_MASK)];
        if (Entry.Length == 0 || Entry.Length > BitCount)
        {
            return false;
        }

        BitCount -= Entry.Length;
        if (!Out.Put(Entry.Value, Bits, BitCount, Data, End))
        {
            return false;
        }
    }

    return Out.GetWritten() == Count;
}

// One step of the wavelet, undone: with values below 2^14 the high part is a plain difference, otherwise both wrap at 16 bits
static void UndoWavelet14(uint16 Low, uint16 High, uint16& OutA, uint16& OutB)
{
    const int32 LowSigned  = static_cast<int16>(Low);
    const int32 HighSigned = static_cast<int16>(High);
    const int32 A          = LowSigned + (HighSigned & 1) + (HighSigned >> 1);
    OutA = static_cast<uint16>(static_cast<int16>(A));
    OutB = static_cast<uint16>(static_cast<int16>(A - HighSigned));
}

static void UndoWavelet16(uint16 Low, uint16 High, uint16& OutA, uint16& OutB)
{
    static constexpr int32 Offset = 1 << 15;
    static constexpr int32 Mask   = (1 << 16) - 1;

    const int32 M = Low;
    const int32 D = High;
    const int32 B = (M - (D >> 1)) & Mask;
    const int32 A = (D + B - Offset) & Mask;
    OutA = static_cast<uint16>(A);
    OutB = static_cast<uint16>(B);
}

// Undo the 2D wavelet of an NX x NY plane whose values are XStride apart along a row and YStride between rows, from the coarsest level down
static void UndoWavelet2D(uint16* Values, int32 NX, int32 XStride, int32 NY, int32 YStride, uint16 MaxValue)
{
    const bool  b14     = MaxValue < (1 << 14);
    const auto  Undo    = [b14](uint16 Low, uint16 High, uint16& OutA, uint16& OutB)
    {
        if (b14)
        {
            UndoWavelet14(Low, High, OutA, OutB);
        }
        else
        {
            UndoWavelet16(Low, High, OutA, OutB);
        }
    };

    const int32 N = NX > NY ? NY : NX;

    int32 P = 1;
    while (P <= N)
    {
        P <<= 1;
    }

    P >>= 1;
    int32 P2 = P;
    P >>= 1;

    while (P >= 1)
    {
        uint16*       Row     = Values;
        uint16* const LastRow = Values + int64(YStride) * (NY - P2);
        const int32   Y1      = YStride * P;
        const int32   Y2      = YStride * P2;
        const int32   X1      = XStride * P;
        const int32   X2      = XStride * P2;

        for (; Row <= LastRow; Row += Y2)
        {
            uint16*       Pixel     = Row;
            uint16* const LastPixel = Row + int64(XStride) * (NX - P2);
            for (; Pixel <= LastPixel; Pixel += X2)
            {
                uint16* const P01 = Pixel + X1;
                uint16* const P10 = Pixel + Y1;
                uint16* const P11 = P10 + X1;

                uint16 I00, I01, I10, I11;
                Undo(*Pixel, *P10, I00, I10);
                Undo(*P01, *P11, I01, I11);
                Undo(I00, I01, *Pixel, *P01);
                Undo(I10, I11, *P10, *P11);
            }

            if (NX & P)
            {
                uint16* const P10 = Pixel + Y1;
                uint16        I00;
                Undo(*Pixel, *P10, I00, *P10);
                *Pixel = I00;
            }
        }

        if (NY & P)
        {
            uint16*       Pixel     = Row;
            uint16* const LastPixel = Row + int64(XStride) * (NX - P2);
            for (; Pixel <= LastPixel; Pixel += X2)
            {
                uint16* const P01 = Pixel + X1;
                uint16        I00;
                Undo(*Pixel, *P01, I00, *P01);
                *Pixel = I00;
            }
        }

        P2 = P;
        P >>= 1;
    }
}

int32 EXRCodecs::CountSamples(int32 Sampling, int32 Min, int32 Max)
{
    const auto FloorDivide = [](int32 Value, int32 Divisor)
    {
        return Value >= 0 ? Value / Divisor : -((Divisor - 1 - Value) / Divisor);
    };

    const int32 First = FloorDivide(Min, Sampling);
    const int32 Last  = FloorDivide(Max, Sampling);
    return Last - First + ((First * Sampling < Min) ? 0 : 1);
}

int32 EXRCodecs::PositiveModulo(int32 Value, int32 Divisor)
{
    const int32 Remainder = Value % Divisor;
    return Remainder < 0 ? Remainder + Divisor : Remainder;
}

bool EXRCodecs::DecodeHuffman(const uint8* Packed, uint64 PackedSize, uint16* Output, uint64 OutputCount)
{
    if (PackedSize == 0)
    {
        return OutputCount == 0;
    }

    FBinaryReader Header(Packed, PackedSize);
    const int32  Min     = static_cast<int32>(Header.ReadUInt32());
    const int32  Max     = static_cast<int32>(Header.ReadUInt32());
    Header.Skip(4);
    const uint32 NumBits = Header.ReadUInt32();
    if (Header.HasError() || PackedSize < HUFFMAN_HEADER_SIZE || Min < 0 || Min >= HUFFMAN_ENCODE_SIZE || Max < 0 || Max >= HUFFMAN_ENCODE_SIZE)
    {
        return false;
    }

    const uint8* const End = Packed + PackedSize;

    FHuffmanBitReader TableReader(Packed + HUFFMAN_HEADER_SIZE, End);
    TArray<uint64>    Codes;
    if (!UnpackCodeTable(TableReader, Min, Max, Codes))
    {
        return false;
    }

    const uint8* CodeData = TableReader.GetPosition();
    if (uint64(NumBits) > 8 * uint64(End - CodeData))
    {
        return false;
    }

    TArray<FHuffmanDecodeEntry> Table;
    return BuildDecodeTable(Codes, Min, Max, Table) && DecodeCodes(Codes, Table, CodeData, NumBits, Max, Output, OutputCount);
}

bool EXRCodecs::DecompressPIZ(const FEXRChunkLines& Lines, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize)
{
    if (OutputSize % 2 != 0)
    {
        return false;
    }

    // Each channel's plane: its samples in the chunk, in 16-bit parts, a half one part and a float or uint two
    struct FPlane
    {
        uint64 Start = 0;
        uint64 Next  = 0;
        int32  NX    = 0;
        int32  NY    = 0;
        int32  YSampling = 1;
        int32  Parts = 1;
    };

    TArray<FPlane> Planes;
    uint64         NumValues = 0;
    for (const FEXRChannel& Channel : *Lines.Channels)
    {
        FPlane& Plane = Planes.Emplace();
        Plane.Start     = NumValues;
        Plane.Next      = NumValues;
        Plane.NX        = CountSamples(Channel.XSampling, Lines.MinX, Lines.MaxX);
        Plane.NY        = CountSamples(Channel.YSampling, Lines.FirstY, Lines.LastY);
        Plane.YSampling = Channel.YSampling;
        Plane.Parts     = Channel.Type == EEXRPixelType::Half ? 1 : 2;
        NumValues      += uint64(Plane.NX) * Plane.NY * Plane.Parts;
    }

    if (NumValues * 2 != OutputSize)
    {
        return false;
    }

    FBinaryReader Reader(Packed, PackedSize);
    const uint16 MinNonZero = Reader.ReadUInt16();
    const uint16 MaxNonZero = Reader.ReadUInt16();
    if (MaxNonZero >= BITMAP_SIZE)
    {
        return false;
    }

    uint8 Bitmap[BITMAP_SIZE] = {};
    if (MinNonZero <= MaxNonZero)
    {
        Reader.ReadBytes(Bitmap + MinNonZero, uint64(MaxNonZero) - MinNonZero + 1);
    }

    // The values the bitmap marks, numbered densely from 0, which is always there; the wavelet works on their numbers
    TArray<uint16> Lookup;
    Lookup.Reset(SHORT_RANGE, 0);

    int32 NumUsed = 0;
    for (int32 Value = 0; Value < SHORT_RANGE; ++Value)
    {
        if (Value == 0 || (Bitmap[Value >> 3] & (1 << (Value & 7))) != 0)
        {
            Lookup[NumUsed++] = static_cast<uint16>(Value);
        }
    }

    const uint16 MaxValue = static_cast<uint16>(NumUsed - 1);

    const int32  HuffmanSize = Reader.ReadInt32();
    const uint8* Huffman     = HuffmanSize >= 0 ? Reader.ReadView(static_cast<uint64>(HuffmanSize)) : nullptr;
    if (!Huffman)
    {
        return false;
    }

    TArray<uint16> Values;
    if (!Values.TryResizeUninitialized(static_cast<int32>(NumValues)) || !DecodeHuffman(Huffman, static_cast<uint64>(HuffmanSize), Values.Data(), NumValues))
    {
        return false;
    }

    for (const FPlane& Plane : Planes)
    {
        for (int32 Part = 0; Part < Plane.Parts; ++Part)
        {
            UndoWavelet2D(Values.Data() + Plane.Start + Part, Plane.NX, Plane.Parts, Plane.NY, Plane.NX * Plane.Parts, MaxValue);
        }
    }

    for (uint16& Value : Values)
    {
        Value = Lookup[Value];
    }

    // Back to lines: each line holds every channel sampled on it, its samples together
    uint8* Out = Output;
    for (int32 Y = Lines.FirstY; Y <= Lines.LastY; ++Y)
    {
        for (FPlane& Plane : Planes)
        {
            if (PositiveModulo(Y, Plane.YSampling) != 0)
            {
                continue;
            }

            const uint64 Count = uint64(Plane.NX) * Plane.Parts;
            Memory::Memcpy(Out, Values.Data() + Plane.Next, Count * sizeof(uint16));
            Out        += Count * sizeof(uint16);
            Plane.Next += Count;
        }
    }

    return true;
}
