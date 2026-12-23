#include "Core/Containers/StringConversion.h"
#include "Core/Image/Exif.h"
#include "Core/Image/ImageMemory.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/ByteOrder.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Templates/NumericLimits.h"
#include "FormatJPEG/JPEG.h"

#if PLATFORM_SUPPORT_AVX2_INTRIN
    #include <immintrin.h>
#endif

// After ITU-T T.81 (ISO/IEC 10918-1) and its Annex K tables. Where the standard leaves the decoder a choice, the IDCT, the upsampling and
// the colour conversion compute what libjpeg-turbo's defaults compute (its slow integer IDCT, its "fancy" upsampling and its YCbCr tables),
// and damaged data is read past as libjpeg reads past it, so a decode gives libjpeg-turbo's samples. These parts are based on the work of
// the Independent JPEG Group (see LICENSE-libjpeg.md)

static constexpr int32 MAX_IMAGE_COMPONENTS = 4;
static constexpr int32 MAX_BLOCKS_IN_MCU    = 10;
static constexpr int32 MAX_SAMPLING_FACTOR  = 4;
static constexpr int32 NUM_TABLES           = 4;
static constexpr int32 BLOCK_SIDE           = 8;
static constexpr int32 BLOCK_AREA           = 64;
static constexpr int32 HUFFMAN_LOOKUP_BITS  = 9;
static constexpr int32 NUM_DC_STATISTICS    = 64;
static constexpr int32 NUM_AC_STATISTICS    = 256;
static constexpr uint8 FIXED_STATISTIC      = 113;

static constexpr uint8 MARKER_SOF0  = 0xC0;
static constexpr uint8 MARKER_SOF1  = 0xC1;
static constexpr uint8 MARKER_SOF2  = 0xC2;
static constexpr uint8 MARKER_SOF3  = 0xC3;
static constexpr uint8 MARKER_DHT   = 0xC4;
static constexpr uint8 MARKER_SOF9  = 0xC9;
static constexpr uint8 MARKER_SOF10 = 0xCA;
static constexpr uint8 MARKER_SOF11 = 0xCB;
static constexpr uint8 MARKER_DAC   = 0xCC;
static constexpr uint8 MARKER_RST0  = 0xD0;
static constexpr uint8 MARKER_RST7  = 0xD7;
static constexpr uint8 MARKER_SOI   = 0xD8;
static constexpr uint8 MARKER_EOI   = 0xD9;
static constexpr uint8 MARKER_SOS   = 0xDA;
static constexpr uint8 MARKER_DQT   = 0xDB;
static constexpr uint8 MARKER_DNL   = 0xDC;
static constexpr uint8 MARKER_DRI   = 0xDD;
static constexpr uint8 MARKER_DHP   = 0xDE;
static constexpr uint8 MARKER_EXP   = 0xDF;
static constexpr uint8 MARKER_APP0  = 0xE0;
static constexpr uint8 MARKER_APP1  = 0xE1;
static constexpr uint8 MARKER_APP2  = 0xE2;
static constexpr uint8 MARKER_APP14 = 0xEE;
static constexpr uint8 MARKER_TEM   = 0x01;

// Where each coefficient in zigzag order goes in the block; 16 more entries hold 63, so a damaged run past the end lands on the last
static constexpr uint8 ZIG_ZAG_TO_NATURAL[BLOCK_AREA + 16] =
{
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
    63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63,
};

// Annex K.3's tables, which libjpeg takes for table 0 and 1 when a file defines none, as Motion JPEG frames don't
static constexpr uint8 STANDARD_DC_LUMINANCE_COUNTS[16]   = { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 };
static constexpr uint8 STANDARD_DC_CHROMINANCE_COUNTS[16] = { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 };
static constexpr uint8 STANDARD_DC_SYMBOLS[12]            = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static constexpr uint8 STANDARD_AC_LUMINANCE_COUNTS[16]   = { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7D };
static constexpr uint8 STANDARD_AC_CHROMINANCE_COUNTS[16] = { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77 };

static constexpr uint8 STANDARD_AC_LUMINANCE_SYMBOLS[162] =
{
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xA1,
    0x08, 0x23, 0x42, 0xB1, 0xC1, 0x15, 0x52, 0xD1, 0xF0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0A, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x25, 0x26,
    0x27, 0x28, 0x29, 0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56,
    0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x83, 0x84, 0x85,
    0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA,
    0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6,
    0xD7, 0xD8, 0xD9, 0xDA, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9,
    0xFA,
};

static constexpr uint8 STANDARD_AC_CHROMINANCE_SYMBOLS[162] =
{
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42,
    0x91, 0xA1, 0xB1, 0xC1, 0x09, 0x23, 0x33, 0x52, 0xF0, 0x15, 0x62, 0x72, 0xD1, 0x0A, 0x16, 0x24, 0x34, 0xE1, 0x25, 0xF1, 0x17, 0x18, 0x19,
    0x1A, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55,
    0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x82, 0x83,
    0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8,
    0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4,
    0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9,
    0xFA,
};

// Table D.2's probability estimation states for the arithmetic decoder; the last one, 113, is a fixed even split that never moves
struct FQeState
{
    uint16 Qe;
    uint8  NextLPS;
    uint8  NextMPS;
    uint8  bSwitchMPS;
};

static constexpr FQeState QE_STATES[114] =
{
    { 0x5A1D,   1,   1, 1 }, { 0x2586,  14,   2, 0 }, { 0x1114,  16,   3, 0 }, { 0x080B,  18,   4, 0 }, { 0x03D8,  20,   5, 0 },
    { 0x01DA,  23,   6, 0 }, { 0x00E5,  25,   7, 0 }, { 0x006F,  28,   8, 0 }, { 0x0036,  30,   9, 0 }, { 0x001A,  33,  10, 0 },
    { 0x000D,  35,  11, 0 }, { 0x0006,   9,  12, 0 }, { 0x0003,  10,  13, 0 }, { 0x0001,  12,  13, 0 }, { 0x5A7F,  15,  15, 1 },
    { 0x3F25,  36,  16, 0 }, { 0x2CF2,  38,  17, 0 }, { 0x207C,  39,  18, 0 }, { 0x17B9,  40,  19, 0 }, { 0x1182,  42,  20, 0 },
    { 0x0CEF,  43,  21, 0 }, { 0x09A1,  45,  22, 0 }, { 0x072F,  46,  23, 0 }, { 0x055C,  48,  24, 0 }, { 0x0406,  49,  25, 0 },
    { 0x0303,  51,  26, 0 }, { 0x0240,  52,  27, 0 }, { 0x01B1,  54,  28, 0 }, { 0x0144,  56,  29, 0 }, { 0x00F5,  57,  30, 0 },
    { 0x00B7,  59,  31, 0 }, { 0x008A,  60,  32, 0 }, { 0x0068,  62,  33, 0 }, { 0x004E,  63,  34, 0 }, { 0x003B,  32,  35, 0 },
    { 0x002C,  33,   9, 0 }, { 0x5AE1,  37,  37, 1 }, { 0x484C,  64,  38, 0 }, { 0x3A0D,  65,  39, 0 }, { 0x2EF1,  67,  40, 0 },
    { 0x261F,  68,  41, 0 }, { 0x1F33,  69,  42, 0 }, { 0x19A8,  70,  43, 0 }, { 0x1518,  72,  44, 0 }, { 0x1177,  73,  45, 0 },
    { 0x0E74,  74,  46, 0 }, { 0x0BFB,  75,  47, 0 }, { 0x09F8,  77,  48, 0 }, { 0x0861,  78,  49, 0 }, { 0x0706,  79,  50, 0 },
    { 0x05CD,  48,  51, 0 }, { 0x04DE,  50,  52, 0 }, { 0x040F,  50,  53, 0 }, { 0x0363,  51,  54, 0 }, { 0x02D4,  52,  55, 0 },
    { 0x025C,  53,  56, 0 }, { 0x01F8,  54,  57, 0 }, { 0x01A4,  55,  58, 0 }, { 0x0160,  56,  59, 0 }, { 0x0125,  57,  60, 0 },
    { 0x00F6,  58,  61, 0 }, { 0x00CB,  59,  62, 0 }, { 0x00AB,  61,  63, 0 }, { 0x008F,  61,  32, 0 }, { 0x5B12,  65,  65, 1 },
    { 0x4D04,  80,  66, 0 }, { 0x412C,  81,  67, 0 }, { 0x37D8,  82,  68, 0 }, { 0x2FE8,  83,  69, 0 }, { 0x293C,  84,  70, 0 },
    { 0x2379,  86,  71, 0 }, { 0x1EDF,  87,  72, 0 }, { 0x1AA9,  87,  73, 0 }, { 0x174E,  72,  74, 0 }, { 0x1424,  72,  75, 0 },
    { 0x119C,  74,  76, 0 }, { 0x0F6B,  74,  77, 0 }, { 0x0D51,  75,  78, 0 }, { 0x0BB6,  77,  79, 0 }, { 0x0A40,  77,  48, 0 },
    { 0x5832,  80,  81, 1 }, { 0x4D1C,  88,  82, 0 }, { 0x438E,  89,  83, 0 }, { 0x3BDD,  90,  84, 0 }, { 0x34EE,  91,  85, 0 },
    { 0x2EAE,  92,  86, 0 }, { 0x299A,  93,  87, 0 }, { 0x2516,  86,  71, 0 }, { 0x5570,  88,  89, 1 }, { 0x4CA9,  95,  90, 0 },
    { 0x44D9,  96,  91, 0 }, { 0x3E22,  97,  92, 0 }, { 0x3824,  99,  93, 0 }, { 0x32B4,  99,  94, 0 }, { 0x2E17,  93,  86, 0 },
    { 0x56A8,  95,  96, 1 }, { 0x4F46, 101,  97, 0 }, { 0x47E5, 102,  98, 0 }, { 0x41CF, 103,  99, 0 }, { 0x3C3D, 104, 100, 0 },
    { 0x375E,  99,  93, 0 }, { 0x5231, 105, 102, 0 }, { 0x4C0F, 106, 103, 0 }, { 0x4639, 107, 104, 0 }, { 0x415E, 103,  99, 0 },
    { 0x5627, 105, 106, 1 }, { 0x50E7, 108, 107, 0 }, { 0x4B85, 109, 103, 0 }, { 0x5597, 110, 109, 0 }, { 0x504F, 111, 107, 0 },
    { 0x5A10, 110, 111, 1 }, { 0x5522, 112, 109, 0 }, { 0x59EB, 112, 111, 1 }, { 0x5A1D, 113, 113, 0 },
};

// A Huffman table: a lookup of the codes up to HUFFMAN_LOOKUP_BITS long by the bits that start them, and the largest code of each length
// for the longer ones
struct FHuffmanTable
{
    bool  bDefined = false;
    uint8 LookupLength[1 << HUFFMAN_LOOKUP_BITS];
    uint8 LookupSymbol[1 << HUFFMAN_LOOKUP_BITS];
    int32 MaxCode[18];
    int32 ValueOffset[17];
    uint8 Symbols[256];
    int32 NumSymbols = 0;

    // For AC codes whose value's bits fit in the lookup too: the value, its run of zeros and the bits both take, as
    // (Value << 16) | (Run << 8) | Bits; zero where the code and its bits are longer
    int32 FastAC[1 << HUFFMAN_LOOKUP_BITS];
};

// Codes assigned in order of length as Annex C does; false for a table whose codes run out of room, or reach a code of all ones, which
// libjpeg refuses too
static bool BuildHuffmanTable(const uint8* Counts, const uint8* Symbols, int32 NumSymbols, FHuffmanTable& OutTable)
{
    Memory::Memzero(OutTable.LookupLength, sizeof(OutTable.LookupLength));
    Memory::Memcpy(OutTable.Symbols, Symbols, NumSymbols);
    OutTable.NumSymbols = NumSymbols;

    int32 Code  = 0;
    int32 Index = 0;
    for (int32 Length = 1; Length <= 16; ++Length)
    {
        if (Counts[Length - 1] != 0 && Code + Counts[Length - 1] >= (1 << Length))
        {
            return false;
        }

        OutTable.ValueOffset[Length] = Index - Code;
        for (int32 Count = 0; Count < Counts[Length - 1]; ++Count, ++Code, ++Index)
        {
            if (Length <= HUFFMAN_LOOKUP_BITS)
            {
                const int32 First  = Code << (HUFFMAN_LOOKUP_BITS - Length);
                const int32 Spread = 1 << (HUFFMAN_LOOKUP_BITS - Length);
                for (int32 Entry = First; Entry < First + Spread; ++Entry)
                {
                    OutTable.LookupLength[Entry] = static_cast<uint8>(Length);
                    OutTable.LookupSymbol[Entry] = Symbols[Index];
                }
            }
        }

        OutTable.MaxCode[Length] = Counts[Length - 1] != 0 ? Code - 1 : -1;
        Code <<= 1;
    }

    OutTable.MaxCode[17] = TNumericLimits<int32>::Max();
    OutTable.bDefined    = true;

    for (int32 Entry = 0; Entry < (1 << HUFFMAN_LOOKUP_BITS); ++Entry)
    {
        OutTable.FastAC[Entry] = 0;
        const int32 Length    = OutTable.LookupLength[Entry];
        const int32 Run       = OutTable.LookupSymbol[Entry] >> 4;
        const int32 ValueBits = OutTable.LookupSymbol[Entry] & 15;
        if (Length == 0 || ValueBits == 0 || Length + ValueBits > HUFFMAN_LOOKUP_BITS)
        {
            continue;
        }

        const uint32 Bits  = (uint32(Entry) >> (HUFFMAN_LOOKUP_BITS - Length - ValueBits)) & ((1u << ValueBits) - 1);
        const int32  Value = Bits < (1u << (ValueBits - 1)) ? static_cast<int32>(Bits) - (1 << ValueBits) + 1 : static_cast<int32>(Bits);
        OutTable.FastAC[Entry] = static_cast<int32>(uint32(Value) << 16) | (Run << 8) | (Length + ValueBits);
    }

    return true;
}

// Entropy-coded data as libjpeg reads it: 0xFF 0x00 is a 0xFF byte and fill bytes of 0xFF before a marker are passed over; once a marker,
// or the end of the data, is reached every byte after is a zero
class FEntropyBytes
{
public:
    void Begin(const uint8* InData, uint64 InSize, uint64 InPosition)
    {
        Data           = InData;
        Size           = InSize;
        Position       = InPosition;
        MarkerPosition = InSize;
        NextRestart    = 0;
        bAtMarker      = false;
    }

    FORCEINLINE uint8 Next(bool& bOutData)
    {
        if (!bAtMarker && Position < Size)
        {
            const uint8 Byte = Data[Position];
            if (Byte != 0xFF)
            {
                ++Position;
                bOutData = true;
                return Byte;
            }

            return NextAfterFF(bOutData);
        }

        if (!bAtMarker)
        {
            bAtMarker      = true;
            MarkerPosition = Size;
        }

        bOutData = false;
        return 0;
    }

    // Where the marker that ends the data starts, at its last 0xFF, or the end of the data without one
    uint64 FindMarker()
    {
        if (!bAtMarker)
        {
            while (Position < Size)
            {
                if (Data[Position] == 0xFF)
                {
                    uint64 Next = Position + 1;
                    while (Next < Size && Data[Next] == 0xFF)
                    {
                        ++Next;
                    }

                    if (Next >= Size || Data[Next] != 0x00)
                    {
                        MarkerPosition = Next >= Size ? Size : Next - 1;
                        break;
                    }

                    Position = Next + 1;
                    continue;
                }

                ++Position;
            }

            bAtMarker = true;
            if (Position >= Size)
            {
                MarkerPosition = Size;
            }
        }

        return MarkerPosition;
    }

    // At a restart: the RSTn marker that should be next read past, true when it was there. As libjpeg gets back in step after damage, one
    // of the two after it is left for its own restart, and one of the two before it, or what isn't a marker, is passed over
    bool ReadRestartMarker()
    {
        const int32 Due = NextRestart;
        NextRestart = (NextRestart + 1) & 7;
        while (true)
        {
            const uint64 At = FindMarker();
            if (At + 1 >= Size)
            {
                return false;
            }

            const uint8 Marker   = Data[At + 1];
            const bool  bRestart = Marker >= MARKER_RST0 && Marker <= MARKER_RST7;
            const int32 Ahead    = (Marker - MARKER_RST0 - Due) & 7;
            if (Marker >= MARKER_SOF0 && (!bRestart || Ahead == 1 || Ahead == 2))
            {
                return false;
            }

            Position  = At + 2;
            bAtMarker = false;
            if (bRestart && Ahead < 6)
            {
                return true;
            }
        }
    }

private:
    uint8 NextAfterFF(bool& bOutData)
    {
        uint64 Next = Position + 1;
        while (Next < Size && Data[Next] == 0xFF)
        {
            ++Next;
        }

        if (Next < Size && Data[Next] == 0x00)
        {
            Position = Next + 1;
            bOutData = true;
            return 0xFF;
        }

        bAtMarker      = true;
        MarkerPosition = Next >= Size ? Size : Next - 1;
        bOutData       = false;
        return 0;
    }

    const uint8* Data           = nullptr;
    uint64       Size           = 0;
    uint64       Position       = 0;
    uint64       MarkerPosition = 0;
    int32        NextRestart    = 0;
    bool         bAtMarker      = false;
};

// Huffman-coded bits, most significant first; reading past the data's end gives zeros and marks the reader exhausted, after which libjpeg
// leaves the rest of the scan's blocks as they are until the next restart
class FBitReader
{
public:
    void Begin(const uint8* Data, uint64 Size, uint64 Position)
    {
        Bytes.Begin(Data, Size, Position);
        Buffer     = 0;
        NumBits    = 0;
        NumPadBits = 0;
        bMissing   = false;
    }

    bool Restart()
    {
        Buffer     = 0;
        NumBits    = 0;
        NumPadBits = 0;
        bMissing   = !Bytes.ReadRestartMarker();
        return !bMissing;
    }

    uint64 FindMarker()
    {
        return Bytes.FindMarker();
    }

    // The zeros after the data are the buffer's last NumPadBits: fewer bits than that left means some were read as data
    FORCEINLINE bool IsExhausted() const
    {
        return bMissing || NumBits < NumPadBits;
    }

    FORCEINLINE uint32 Peek16()
    {
        if (NumBits < 16)
        {
            Fill();
        }

        return static_cast<uint32>(Buffer >> 48);
    }

    FORCEINLINE void Skip(int32 Count)
    {
        Buffer <<= Count;
        NumBits -= Count;
    }

    FORCEINLINE uint32 GetBits(int32 Count)
    {
        if (Count == 0)
        {
            return 0;
        }

        if (NumBits < Count)
        {
            Fill();
        }

        const uint32 Value = static_cast<uint32>(Buffer >> (64 - Count));
        Skip(Count);
        return Value;
    }

private:
    void Fill()
    {
        while (NumBits <= 56)
        {
            bool        bData = false;
            const uint8 Byte  = Bytes.Next(bData);
            Buffer  |= uint64(Byte) << (56 - NumBits);
            NumBits += 8;
            if (!bData)
            {
                NumPadBits += 8;
            }
        }
    }

    FEntropyBytes Bytes;
    uint64        Buffer     = 0;
    int32         NumBits    = 0;
    int32         NumPadBits = 0;
    bool          bMissing   = false;
};

static FORCEINLINE int32 DecodeHuffman(FBitReader& Reader, const FHuffmanTable& Table)
{
    const uint32 Bits   = Reader.Peek16();
    const uint32 Lookup = Bits >> (16 - HUFFMAN_LOOKUP_BITS);
    if (const int32 Length = Table.LookupLength[Lookup])
    {
        Reader.Skip(Length);
        return Table.LookupSymbol[Lookup];
    }

    for (int32 Length = HUFFMAN_LOOKUP_BITS + 1; Length <= 16; ++Length)
    {
        const int32 Code = static_cast<int32>(Bits >> (16 - Length));
        if (Code <= Table.MaxCode[Length])
        {
            Reader.Skip(Length);
            return Table.Symbols[Code + Table.ValueOffset[Length]];
        }
    }

    // No code is this long: damaged data, which libjpeg reads as a zero
    Reader.Skip(16);
    return 0;
}

// Section F.2.2.1's EXTEND: Size bits as a signed difference
static FORCEINLINE int32 Extend(uint32 Value, int32 Size)
{
    return Value < (1u << (Size - 1)) ? static_cast<int32>(Value) - (1 << Size) + 1 : static_cast<int32>(Value);
}

// Annex D's decoder, kept as libjpeg keeps its registers so it reads the same bits: the code register C, the interval A, and the bits
// left before the next byte in CT. A state byte holds its estimate's index in the low 7 bits and the more probable symbol in the top one
class FArithmeticDecoder
{
public:
    void Begin(const uint8* Data, uint64 Size, uint64 Position)
    {
        Bytes.Begin(Data, Size, Position);
        Reset();
    }

    void Reset()
    {
        C          = 0;
        A          = 0;
        CT         = -16;
        bExhausted = false;
    }

    bool Restart()
    {
        const bool bFound = Bytes.ReadRestartMarker();
        Reset();
        bExhausted = !bFound;
        return bFound;
    }

    uint64 FindMarker()
    {
        return Bytes.FindMarker();
    }

    // A code libjpeg can't read, a magnitude past 15 bits or a run past the band: it decodes nothing more until the next restart
    FORCEINLINE void MarkBad()
    {
        bExhausted = true;
    }

    FORCEINLINE bool IsExhausted() const
    {
        return bExhausted;
    }

    int32 Decode(uint8& State)
    {
        while (A < 0x8000)
        {
            if (--CT < 0)
            {
                bool        bData = false;
                const uint8 Byte  = Bytes.Next(bData);
                C = (C << 8) | Byte;
                if ((CT += 8) < 0)
                {
                    if (++CT == 0)
                    {
                        A = 0x8000;
                    }
                }
            }

            A <<= 1;
        }

        const FQeState& Estimate = QE_STATES[State & 0x7F];
        const int64     Qe       = Estimate.Qe;
        const uint8     AfterLPS = static_cast<uint8>((Estimate.bSwitchMPS << 7) | Estimate.NextLPS);
        int32           Symbol   = State >> 7;

        int64 Temp = A - Qe;
        A    = Temp;
        Temp <<= CT;
        if (C >= Temp)
        {
            C -= Temp;
            if (A < Qe)
            {
                A     = Qe;
                State = static_cast<uint8>((State & 0x80) ^ Estimate.NextMPS);
            }
            else
            {
                A      = Qe;
                State  = static_cast<uint8>((State & 0x80) ^ AfterLPS);
                Symbol ^= 1;
            }
        }
        else if (A < 0x8000)
        {
            if (A < Qe)
            {
                State  = static_cast<uint8>((State & 0x80) ^ AfterLPS);
                Symbol ^= 1;
            }
            else
            {
                State = static_cast<uint8>((State & 0x80) ^ Estimate.NextMPS);
            }
        }

        return Symbol;
    }

private:
    FEntropyBytes Bytes;
    int64         C          = 0;
    int64         A          = 0;
    int32         CT         = -16;
    bool          bExhausted = false;
};

// The IDCT's rounding shift: Section A.3.3's inverse DCT as libjpeg-turbo's jidctint computes it in integers, the Loeffler, Ligtenberg
// and Moschytz factorisation with 13-bit constants, which its SIMD versions match
static constexpr int32 IDCT_CONST_BITS = 13;

static constexpr int32 FIX0_298631336 = 2446;
static constexpr int32 FIX0_390180644 = 3196;
static constexpr int32 FIX0_541196100 = 4433;
static constexpr int32 FIX0_765366865 = 6270;
static constexpr int32 FIX0_899976223 = 7373;
static constexpr int32 FIX1_175875602 = 9633;
static constexpr int32 FIX1_501321110 = 12299;
static constexpr int32 FIX1_847759065 = 15137;
static constexpr int32 FIX1_961570560 = 16069;
static constexpr int32 FIX2_053119869 = 16819;
static constexpr int32 FIX2_562915447 = 20995;
static constexpr int32 FIX3_072711026 = 25172;

static FORCEINLINE int32 Descale(int32 Value, int32 Shift)
{
    return (Value + (1 << (Shift - 1))) >> Shift;
}

// One 8-point inverse DCT, even and odd halves, over In's samples Stride apart; Out gets the eight sums before their final shift
static FORCEINLINE void InverseDCT8(int32 In0, int32 In1, int32 In2, int32 In3, int32 In4, int32 In5, int32 In6, int32 In7, int32* Out)
{
    int32 Z1   = (In2 + In6) * FIX0_541196100;
    int32 Tmp2 = Z1 + In6 * -FIX1_847759065;
    int32 Tmp3 = Z1 + In2 * FIX0_765366865;
    int32 Tmp0 = (In0 + In4) * (1 << IDCT_CONST_BITS);
    int32 Tmp1 = (In0 - In4) * (1 << IDCT_CONST_BITS);

    const int32 Tmp10 = Tmp0 + Tmp3;
    const int32 Tmp13 = Tmp0 - Tmp3;
    const int32 Tmp11 = Tmp1 + Tmp2;
    const int32 Tmp12 = Tmp1 - Tmp2;

    Tmp0 = In7;
    Tmp1 = In5;
    Tmp2 = In3;
    Tmp3 = In1;
    Z1         = Tmp0 + Tmp3;
    int32 Z2   = Tmp1 + Tmp2;
    int32 Z3   = Tmp0 + Tmp2;
    int32 Z4   = Tmp1 + Tmp3;
    const int32 Z5 = (Z3 + Z4) * FIX1_175875602;

    Tmp0 = Tmp0 * FIX0_298631336;
    Tmp1 = Tmp1 * FIX2_053119869;
    Tmp2 = Tmp2 * FIX3_072711026;
    Tmp3 = Tmp3 * FIX1_501321110;
    Z1   = Z1 * -FIX0_899976223;
    Z2   = Z2 * -FIX2_562915447;
    Z3   = Z3 * -FIX1_961570560 + Z5;
    Z4   = Z4 * -FIX0_390180644 + Z5;

    Tmp0 += Z1 + Z3;
    Tmp1 += Z2 + Z4;
    Tmp2 += Z2 + Z3;
    Tmp3 += Z1 + Z4;

    Out[0] = Tmp10 + Tmp3;
    Out[7] = Tmp10 - Tmp3;
    Out[1] = Tmp11 + Tmp2;
    Out[6] = Tmp11 - Tmp2;
    Out[2] = Tmp12 + Tmp1;
    Out[5] = Tmp12 - Tmp1;
    Out[3] = Tmp13 + Tmp0;
    Out[4] = Tmp13 - Tmp0;
}

// A block's coefficients, natural order, dequantized and transformed into 8 rows of samples at Out, Stride apart. Columns first, kept
// PassBits more precise (2 at 8 bits, 1 at 12), then rows; a column or row whose AC terms are all zero takes libjpeg's shortcut, which
// gives the same samples. Values out of range are clamped, as libjpeg-turbo's SIMD IDCT clamps them
template<typename SampleType>
static void InverseDCTScalar(const int16* Coefficients, const uint16* Quant, int32 Precision, SampleType* Out, int64 Stride)
{
    const int32 PassBits  = Precision == 8 ? 2 : 1;
    const int32 Center    = 1 << (Precision - 1);
    const int32 MaxSample = (1 << Precision) - 1;

    int32 Workspace[BLOCK_AREA];
    int32 Sums[8];
    for (int32 Column = 0; Column < BLOCK_SIDE; ++Column)
    {
        const int16*  In = Coefficients + Column;
        const uint16* Q  = Quant + Column;
        if (In[8] == 0 && In[16] == 0 && In[24] == 0 && In[32] == 0 && In[40] == 0 && In[48] == 0 && In[56] == 0)
        {
            const int32 DC = (int32(In[0]) * int32(Q[0])) * (1 << PassBits);
            for (int32 Row = 0; Row < BLOCK_SIDE; ++Row)
            {
                Workspace[Row * BLOCK_SIDE + Column] = DC;
            }

            continue;
        }

        InverseDCT8(In[0] * int32(Q[0]), In[8] * int32(Q[8]), In[16] * int32(Q[16]), In[24] * int32(Q[24]), In[32] * int32(Q[32]),
            In[40] * int32(Q[40]), In[48] * int32(Q[48]), In[56] * int32(Q[56]), Sums);
        for (int32 Row = 0; Row < BLOCK_SIDE; ++Row)
        {
            Workspace[Row * BLOCK_SIDE + Column] = Descale(Sums[Row], IDCT_CONST_BITS - PassBits);
        }
    }

    for (int32 Row = 0; Row < BLOCK_SIDE; ++Row)
    {
        const int32* In     = Workspace + Row * BLOCK_SIDE;
        SampleType*  OutRow = Out + Row * Stride;
        if (In[1] == 0 && In[2] == 0 && In[3] == 0 && In[4] == 0 && In[5] == 0 && In[6] == 0 && In[7] == 0)
        {
            const SampleType Value = static_cast<SampleType>(Math::Clamp(Descale(In[0], PassBits + 3) + Center, 0, MaxSample));
            for (int32 Column = 0; Column < BLOCK_SIDE; ++Column)
            {
                OutRow[Column] = Value;
            }

            continue;
        }

        InverseDCT8(In[0], In[1], In[2], In[3], In[4], In[5], In[6], In[7], Sums);
        for (int32 Column = 0; Column < BLOCK_SIDE; ++Column)
        {
            OutRow[Column] = static_cast<SampleType>(Math::Clamp(Descale(Sums[Column], IDCT_CONST_BITS + PassBits + 3) + Center, 0, MaxSample));
        }
    }
}

#if PLATFORM_SUPPORT_AVX2_INTRIN

static FORCEINLINE __m256i MultiplyConstant(__m256i Value, int32 Constant)
{
    return _mm256_mullo_epi32(Value, _mm256_set1_epi32(Constant));
}

static FORCEINLINE __m256i DescaleVector(__m256i Value, int32 Shift)
{
    return _mm256_srai_epi32(_mm256_add_epi32(Value, _mm256_set1_epi32(1 << (Shift - 1))), Shift);
}

// InverseDCT8 on eight lanes at once, in the same 32-bit integers, so every lane gets the scalar transform's sums
static FORCEINLINE void InverseDCT8Vector(const __m256i* In, __m256i* Out)
{
    __m256i Z1   = MultiplyConstant(_mm256_add_epi32(In[2], In[6]), FIX0_541196100);
    __m256i Tmp2 = _mm256_add_epi32(Z1, MultiplyConstant(In[6], -FIX1_847759065));
    __m256i Tmp3 = _mm256_add_epi32(Z1, MultiplyConstant(In[2], FIX0_765366865));
    __m256i Tmp0 = _mm256_slli_epi32(_mm256_add_epi32(In[0], In[4]), IDCT_CONST_BITS);
    __m256i Tmp1 = _mm256_slli_epi32(_mm256_sub_epi32(In[0], In[4]), IDCT_CONST_BITS);

    const __m256i Tmp10 = _mm256_add_epi32(Tmp0, Tmp3);
    const __m256i Tmp13 = _mm256_sub_epi32(Tmp0, Tmp3);
    const __m256i Tmp11 = _mm256_add_epi32(Tmp1, Tmp2);
    const __m256i Tmp12 = _mm256_sub_epi32(Tmp1, Tmp2);

    Tmp0 = In[7];
    Tmp1 = In[5];
    Tmp2 = In[3];
    Tmp3 = In[1];
    Z1         = _mm256_add_epi32(Tmp0, Tmp3);
    __m256i Z2 = _mm256_add_epi32(Tmp1, Tmp2);
    __m256i Z3 = _mm256_add_epi32(Tmp0, Tmp2);
    __m256i Z4 = _mm256_add_epi32(Tmp1, Tmp3);
    const __m256i Z5 = MultiplyConstant(_mm256_add_epi32(Z3, Z4), FIX1_175875602);

    Tmp0 = MultiplyConstant(Tmp0, FIX0_298631336);
    Tmp1 = MultiplyConstant(Tmp1, FIX2_053119869);
    Tmp2 = MultiplyConstant(Tmp2, FIX3_072711026);
    Tmp3 = MultiplyConstant(Tmp3, FIX1_501321110);
    Z1   = MultiplyConstant(Z1, -FIX0_899976223);
    Z2   = MultiplyConstant(Z2, -FIX2_562915447);
    Z3   = _mm256_add_epi32(MultiplyConstant(Z3, -FIX1_961570560), Z5);
    Z4   = _mm256_add_epi32(MultiplyConstant(Z4, -FIX0_390180644), Z5);

    Tmp0 = _mm256_add_epi32(Tmp0, _mm256_add_epi32(Z1, Z3));
    Tmp1 = _mm256_add_epi32(Tmp1, _mm256_add_epi32(Z2, Z4));
    Tmp2 = _mm256_add_epi32(Tmp2, _mm256_add_epi32(Z2, Z3));
    Tmp3 = _mm256_add_epi32(Tmp3, _mm256_add_epi32(Z1, Z4));

    Out[0] = _mm256_add_epi32(Tmp10, Tmp3);
    Out[7] = _mm256_sub_epi32(Tmp10, Tmp3);
    Out[1] = _mm256_add_epi32(Tmp11, Tmp2);
    Out[6] = _mm256_sub_epi32(Tmp11, Tmp2);
    Out[2] = _mm256_add_epi32(Tmp12, Tmp1);
    Out[5] = _mm256_sub_epi32(Tmp12, Tmp1);
    Out[3] = _mm256_add_epi32(Tmp13, Tmp0);
    Out[4] = _mm256_sub_epi32(Tmp13, Tmp0);
}

static FORCEINLINE void Transpose8x8(__m256i* Rows)
{
    const __m256i T0 = _mm256_unpacklo_epi32(Rows[0], Rows[1]);
    const __m256i T1 = _mm256_unpackhi_epi32(Rows[0], Rows[1]);
    const __m256i T2 = _mm256_unpacklo_epi32(Rows[2], Rows[3]);
    const __m256i T3 = _mm256_unpackhi_epi32(Rows[2], Rows[3]);
    const __m256i T4 = _mm256_unpacklo_epi32(Rows[4], Rows[5]);
    const __m256i T5 = _mm256_unpackhi_epi32(Rows[4], Rows[5]);
    const __m256i T6 = _mm256_unpacklo_epi32(Rows[6], Rows[7]);
    const __m256i T7 = _mm256_unpackhi_epi32(Rows[6], Rows[7]);
    const __m256i S0 = _mm256_unpacklo_epi64(T0, T2);
    const __m256i S1 = _mm256_unpackhi_epi64(T0, T2);
    const __m256i S2 = _mm256_unpacklo_epi64(T1, T3);
    const __m256i S3 = _mm256_unpackhi_epi64(T1, T3);
    const __m256i S4 = _mm256_unpacklo_epi64(T4, T6);
    const __m256i S5 = _mm256_unpackhi_epi64(T4, T6);
    const __m256i S6 = _mm256_unpacklo_epi64(T5, T7);
    const __m256i S7 = _mm256_unpackhi_epi64(T5, T7);
    Rows[0] = _mm256_permute2x128_si256(S0, S4, 0x20);
    Rows[1] = _mm256_permute2x128_si256(S1, S5, 0x20);
    Rows[2] = _mm256_permute2x128_si256(S2, S6, 0x20);
    Rows[3] = _mm256_permute2x128_si256(S3, S7, 0x20);
    Rows[4] = _mm256_permute2x128_si256(S0, S4, 0x31);
    Rows[5] = _mm256_permute2x128_si256(S1, S5, 0x31);
    Rows[6] = _mm256_permute2x128_si256(S2, S6, 0x31);
    Rows[7] = _mm256_permute2x128_si256(S3, S7, 0x31);
}

// InverseDCTScalar with a lane per column, then per row after a transpose; the shortcuts it takes give the sums this computes anyway
template<typename SampleType>
static void InverseDCTVector(const int16* Coefficients, const uint16* Quant, int32 Precision, SampleType* Out, int64 Stride)
{
    const int32 PassBits = Precision == 8 ? 2 : 1;

    __m256i Rows[8];
    __m256i Sums[8];
    for (int32 Row = 0; Row < BLOCK_SIDE; ++Row)
    {
        const __m256i Coefficient = _mm256_cvtepi16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(Coefficients + Row * BLOCK_SIDE)));
        const __m256i Step        = _mm256_cvtepu16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(Quant + Row * BLOCK_SIDE)));
        Rows[Row] = _mm256_mullo_epi32(Coefficient, Step);
    }

    InverseDCT8Vector(Rows, Sums);
    for (int32 Row = 0; Row < BLOCK_SIDE; ++Row)
    {
        Rows[Row] = DescaleVector(Sums[Row], IDCT_CONST_BITS - PassBits);
    }

    Transpose8x8(Rows);
    InverseDCT8Vector(Rows, Sums);

    const __m256i Center = _mm256_set1_epi32(1 << (Precision - 1));
    for (int32 Column = 0; Column < BLOCK_SIDE; ++Column)
    {
        Sums[Column] = _mm256_add_epi32(DescaleVector(Sums[Column], IDCT_CONST_BITS + PassBits + 3), Center);
    }

    Transpose8x8(Sums);
    for (int32 Row = 0; Row < BLOCK_SIDE; ++Row)
    {
        if constexpr (sizeof(SampleType) == 1)
        {
            // Saturating to 16 bits and then to unsigned bytes clamps to 0 to 255
            const __m256i Words = _mm256_packs_epi32(Sums[Row], Sums[Row]);
            const __m256i Bytes = _mm256_packus_epi16(Words, Words);
            const __m128i Low   = _mm256_castsi256_si128(Bytes);
            const __m128i High  = _mm256_extracti128_si256(Bytes, 1);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(Out + Row * Stride), _mm_unpacklo_epi32(Low, High));
        }
        else
        {
            const __m256i Clamped = _mm256_min_epi32(_mm256_max_epi32(Sums[Row], _mm256_setzero_si256()), _mm256_set1_epi32((1 << Precision) - 1));
            const __m256i Words   = _mm256_permute4x64_epi64(_mm256_packus_epi32(Clamped, Clamped), 0x08);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(Out + Row * Stride), _mm256_castsi256_si128(Words));
        }
    }
}

#endif

template<typename SampleType>
static FORCEINLINE void InverseDCT(const int16* Coefficients, const uint16* Quant, int32 Precision, SampleType* Out, int64 Stride)
{
#if PLATFORM_SUPPORT_AVX2_INTRIN
    InverseDCTVector<SampleType>(Coefficients, Quant, Precision, Out, Stride);
#else
    InverseDCTScalar<SampleType>(Coefficients, Quant, Precision, Out, Stride);
#endif
}

// A frame component: its sampling, its blocks (padded out to whole MCUs), and its samples once decoded
struct FFrameComponent
{
    uint8 Id         = 0;
    int32 H          = 1;
    int32 V          = 1;
    int32 QuantIndex = 0;

    // The blocks the MCUs hold, padding included, and the ones a scan of this component alone covers
    int32 BlocksWide     = 0;
    int32 BlocksHigh     = 0;
    int32 UsedBlocksWide = 0;
    int32 UsedBlocksHigh = 0;

    // The samples the image itself takes at this component's sampling
    int32 SampledWidth  = 0;
    int32 SampledHeight = 0;

    // Samples a row in the planes: the blocks' width, padding included
    int64 PlaneWidth = 0;

    // 8-bit DCT samples, or deeper ones; lossless samples are kept here unscaled until their scan ends
    TArray64<uint8>  Plane8;
    TArray64<uint16> Plane16;

    // A progressive frame's coefficients, natural order within each block, until the last scan
    TArray64<int16> Coefficients;

    // The quantization table as it was at the component's first scan, as libjpeg latches it
    uint16 Quant[BLOCK_AREA];
    bool   bQuantLatched = false;

    // The scan in progress
    int32 DCTable     = 0;
    int32 ACTable     = 0;
    int32 DCPredictor = 0;
    int32 DCContext   = 0;
};

struct FScanHeader
{
    int32 NumComponents = 0;
    int32 Components[MAX_IMAGE_COMPONENTS];
    int32 Ss = 0;
    int32 Se = 0;
    int32 Ah = 0;
    int32 Al = 0;
};

struct FICCChunk
{
    int32 Sequence = 0;
    int32 Count    = 0;
    TArray<uint8> Data;
};

class FJPEGDecoder
{
public:
    FJPEGDecoder(const uint8* InData, uint64 InSize, FJPEGImage& InImage, FString& InError)
        : Data(InData)
        , Size(InSize)
        , Image(InImage)
        , Error(InError)
    {
        for (int32 Index = 0; Index < NUM_TABLES; ++Index)
        {
            ArithmeticDCL[Index] = 0;
            ArithmeticDCU[Index] = 1;
            ArithmeticACK[Index] = 5;
        }
    }

    bool Read(bool bDecode, const FJPEGDecodeOptions& Options);

private:
    bool ReadTableStream(const uint8* Stream, uint64 StreamSize);
    bool ReadNextSegment(bool bDecode, const FJPEGDecodeOptions& Options, uint64& InOutPosition, bool& bOutEnded);
    bool ReadSegment(const uint8* Stream, uint64 StreamSize, uint8 Marker, uint64 Position, uint64& OutNext);
    bool ReadQuantTables(const uint8* Segment, int32 Length);
    bool ReadHuffmanTables(const uint8* Segment, int32 Length);
    bool ReadArithmeticConditioning(const uint8* Segment, int32 Length);
    void ReadApplication(uint8 Marker, const uint8* Segment, int32 Length);
    bool ReadFrame(uint8 Marker, const uint8* Segment, int32 Length);
    bool ReadScanHeader(const uint8* Segment, int32 Length, FScanHeader& OutScan);
    bool PrepareScan(const FScanHeader& Scan);
    uint64 DecodeScan(const FScanHeader& Scan, uint64 Position);
    bool ChooseColorSpace(EJPEGColorSpace Requested);
    bool AllocatePlanes();
    void FinishProgressive();
    bool Convert();

    template<typename EntropyType, typename BlockFuncType>
    void ForEachBlock(const FScanHeader& Scan, EntropyType& Entropy, BlockFuncType&& DecodeBlock);
    void ResetScanState(const FScanHeader& Scan);

    void DecodeSequentialHuffman(const FScanHeader& Scan, FBitReader& Reader);
    void DecodeProgressiveHuffman(const FScanHeader& Scan, FBitReader& Reader);
    void DecodeSequentialArithmetic(const FScanHeader& Scan, FArithmeticDecoder& Decoder);
    void DecodeProgressiveArithmetic(const FScanHeader& Scan, FArithmeticDecoder& Decoder);
    void DecodeLossless(const FScanHeader& Scan, FBitReader& Reader);

    int32 DecodeArithmeticDC(FArithmeticDecoder& Decoder, FFrameComponent& Component);
    void  DecodeArithmeticAC(FArithmeticDecoder& Decoder, const FFrameComponent& Component, int32 Ss, int32 Se, int32 Al, int16* Block);

    template<typename SampleType>
    void StoreBlock(FFrameComponent& Component, int32 BlockX, int32 BlockY, const int16* Block);

    template<typename SampleType>
    bool ConvertRows(TArray64<SampleType>& OutRGBA);

    void Warn(const CHAR_T* Message)
    {
        if (!Image.Warnings.Contains(FString(Message)))
        {
            Image.Warnings.Add(FString(Message));
        }
    }

    const uint8* Data;
    uint64       Size;
    FJPEGImage&  Image;
    FString&     Error;

    FHuffmanTable DCTables[NUM_TABLES];
    FHuffmanTable ACTables[NUM_TABLES];
    uint16        QuantTables[NUM_TABLES][BLOCK_AREA];
    bool          bQuantDefined[NUM_TABLES] = { false, false, false, false };
    uint8         ArithmeticDCL[NUM_TABLES];
    uint8         ArithmeticDCU[NUM_TABLES];
    uint8         ArithmeticACK[NUM_TABLES];
    uint8         DCStatistics[NUM_TABLES][NUM_DC_STATISTICS];
    uint8         ACStatistics[NUM_TABLES][NUM_AC_STATISTICS];
    uint8         FixedBin = FIXED_STATISTIC;
    int32         RestartInterval = 0;

    bool            bFrame       = false;
    bool            bProgressive = false;
    bool            bArithmetic  = false;
    bool            bLossless    = false;
    int32           NumComponents = 0;
    FFrameComponent Components[MAX_IMAGE_COMPONENTS];
    int32           MaxH      = 1;
    int32           MaxV      = 1;
    int32           MCUsWide  = 0;
    int32           MCUsHigh  = 0;
    int32           BlockSize = BLOCK_SIDE;
    int32           NumScans  = 0;

    TArray<FICCChunk> ICCChunks;
};

bool FJPEGDecoder::ReadQuantTables(const uint8* Segment, int32 Length)
{
    int32 Offset = 0;
    while (Offset < Length)
    {
        const int32 Precision = Segment[Offset] >> 4;
        const int32 Index     = Segment[Offset] & 15;
        const int32 Bytes     = Precision == 0 ? BLOCK_AREA : BLOCK_AREA * 2;
        if (Index >= NUM_TABLES || Precision > 1 || Offset + 1 + Bytes > Length)
        {
            Error = FString::Printf(TEXT("its quantization table %d (precision %d) is damaged"), Index, Precision);
            return false;
        }

        for (int32 Entry = 0; Entry < BLOCK_AREA; ++Entry)
        {
            const uint8* Value = Segment + Offset + 1 + (Precision == 0 ? Entry : Entry * 2);
            QuantTables[Index][ZIG_ZAG_TO_NATURAL[Entry]] = Precision == 0 ? uint16(Value[0]) : ByteOrder::ReadBigEndian<uint16>(Value);
        }

        bQuantDefined[Index] = true;
        Offset += 1 + Bytes;
    }

    return true;
}

bool FJPEGDecoder::ReadHuffmanTables(const uint8* Segment, int32 Length)
{
    int32 Offset = 0;
    while (Offset < Length)
    {
        if (Offset + 17 > Length)
        {
            Error = FString(TEXT("its Huffman table segment is cut short"));
            return false;
        }

        const int32  Class      = Segment[Offset] >> 4;
        const int32  Index      = Segment[Offset] & 15;
        const uint8* Counts     = Segment + Offset + 1;
        int32        NumSymbols = 0;
        for (int32 Length16 = 0; Length16 < 16; ++Length16)
        {
            NumSymbols += Counts[Length16];
        }

        if (Class > 1 || Index >= NUM_TABLES || NumSymbols > 256 || Offset + 17 + NumSymbols > Length)
        {
            Error = FString::Printf(TEXT("its Huffman table %s %d is damaged"), Class == 0 ? TEXT("DC") : TEXT("AC"), Index);
            return false;
        }

        FHuffmanTable& Table = Class == 0 ? DCTables[Index] : ACTables[Index];
        if (!BuildHuffmanTable(Counts, Segment + Offset + 17, NumSymbols, Table))
        {
            Error = FString::Printf(TEXT("its Huffman table %s %d has more codes than its lengths allow"), Class == 0 ? TEXT("DC") : TEXT("AC"), Index);
            return false;
        }

        Offset += 17 + NumSymbols;
    }

    return true;
}

bool FJPEGDecoder::ReadArithmeticConditioning(const uint8* Segment, int32 Length)
{
    for (int32 Offset = 0; Offset + 2 <= Length; Offset += 2)
    {
        const int32 Class = Segment[Offset] >> 4;
        const int32 Index = Segment[Offset] & 15;
        const uint8 Value = Segment[Offset + 1];
        if (Index >= NUM_TABLES || Class > 1)
        {
            Error = FString::Printf(TEXT("its arithmetic conditioning table %d is damaged"), Index);
            return false;
        }

        if (Class == 0)
        {
            ArithmeticDCL[Index] = Value & 15;
            ArithmeticDCU[Index] = Value >> 4;
            if (ArithmeticDCL[Index] > ArithmeticDCU[Index])
            {
                Error = FString::Printf(TEXT("its arithmetic DC conditioning %d has its lower bound above its upper"), Index);
                return false;
            }
        }
        else
        {
            if (Value < 1 || Value > 63)
            {
                Error = FString::Printf(TEXT("its arithmetic AC conditioning %d is %u, outside 1 to 63"), Index, Value);
                return false;
            }

            ArithmeticACK[Index] = Value;
        }
    }

    return true;
}

void FJPEGDecoder::ReadApplication(uint8 Marker, const uint8* Segment, int32 Length)
{
    if (Marker == MARKER_APP0 && Length >= 14 && Memory::Memcmp(Segment, "JFIF\0", 5) == 0)
    {
        Image.bJFIF = true;
    }
    else if (Marker == MARKER_APP1 && Length >= 6 && Memory::Memcmp(Segment, "Exif\0", 5) == 0 && Image.Exif.IsEmpty())
    {
        Image.Exif.Reset(Segment + 6, Length - 6);
        Image.Orientation = Exif::ReadOrientation(Image.Exif.Data(), static_cast<uint64>(Image.Exif.Size()));
    }
    else if (Marker == MARKER_APP2 && Length >= 14 && Memory::Memcmp(Segment, "ICC_PROFILE\0", 12) == 0)
    {
        FICCChunk& Chunk = ICCChunks.Emplace();
        Chunk.Sequence = Segment[12];
        Chunk.Count    = Segment[13];
        Chunk.Data.Reset(Segment + 14, Length - 14);
    }
    else if (Marker == MARKER_APP14 && Length >= 12 && Memory::Memcmp(Segment, "Adobe", 5) == 0)
    {
        Image.bAdobe         = true;
        Image.AdobeTransform = Segment[11];
    }
}

bool FJPEGDecoder::ReadFrame(uint8 Marker, const uint8* Segment, int32 Length)
{
    switch (Marker)
    {
        case MARKER_SOF0:  Image.Process = EJPEGProcess::Baseline;              break;
        case MARKER_SOF1:  Image.Process = EJPEGProcess::ExtendedHuffman;       break;
        case MARKER_SOF2:  Image.Process = EJPEGProcess::ProgressiveHuffman;    break;
        case MARKER_SOF3:  Image.Process = EJPEGProcess::LosslessHuffman;       break;
        case MARKER_SOF9:  Image.Process = EJPEGProcess::ExtendedArithmetic;    break;
        case MARKER_SOF10: Image.Process = EJPEGProcess::ProgressiveArithmetic; break;
        default:
            Error = FString::Printf(TEXT("its frame is coded as SOF%d, which isn't a process this reader reads"), Marker - MARKER_SOF0);
            return false;
    }

    bProgressive = Marker == MARKER_SOF2 || Marker == MARKER_SOF10;
    bArithmetic  = Marker == MARKER_SOF9 || Marker == MARKER_SOF10;
    bLossless    = Marker == MARKER_SOF3;
    BlockSize    = bLossless ? 1 : BLOCK_SIDE;

    if (Length < 6)
    {
        Error = FString(TEXT("its frame header is cut short"));
        return false;
    }

    Image.Precision     = Segment[0];
    Image.Height        = ByteOrder::ReadBigEndian<uint16>(Segment + 1);
    Image.Width         = ByteOrder::ReadBigEndian<uint16>(Segment + 3);
    Image.NumComponents = Segment[5];
    NumComponents       = Image.NumComponents;
    if (bLossless ? (Image.Precision < 2 || Image.Precision > 16) : (Image.Precision != 8 && Image.Precision != 12))
    {
        Error = FString::Printf(TEXT("its samples are %d bits, which a %s frame can't hold"), Image.Precision, bLossless ? TEXT("lossless") : TEXT("DCT"));
        return false;
    }

    if (Image.Height == 0)
    {
        Error = FString(TEXT("its height is left to a DNL marker after the first scan, which libjpeg doesn't read either"));
        return false;
    }

    if (Image.Width == 0)
    {
        Error = FString(TEXT("its width is zero"));
        return false;
    }

    if (NumComponents != 1 && NumComponents != 3 && NumComponents != 4)
    {
        Error = FString::Printf(TEXT("it has %d components, and only grey (1), colour (3) and CMYK or YCCK (4) can be read"), NumComponents);
        return false;
    }

    if (Length < 6 + NumComponents * 3)
    {
        Error = FString(TEXT("its frame header is cut short"));
        return false;
    }

    for (int32 Index = 0; Index < NumComponents; ++Index)
    {
        FFrameComponent& Component = Components[Index];
        const uint8*     Field     = Segment + 6 + Index * 3;
        Component.Id         = Field[0];
        Component.H          = Field[1] >> 4;
        Component.V          = Field[1] & 15;
        Component.QuantIndex = Field[2];
        if (Component.H < 1 || Component.H > MAX_SAMPLING_FACTOR || Component.V < 1 || Component.V > MAX_SAMPLING_FACTOR || Component.QuantIndex >= NUM_TABLES)
        {
            Error = FString::Printf(TEXT("its component %u has sampling %d x %d and quantization table %d"), Component.Id, Component.H, Component.V, Component.QuantIndex);
            return false;
        }

        MaxH = Math::Max(MaxH, Component.H);
        MaxV = Math::Max(MaxV, Component.V);
    }

    for (int32 Index = 0; Index < NumComponents; ++Index)
    {
        FFrameComponent& Component = Components[Index];
        if (MaxH % Component.H != 0 || MaxV % Component.V != 0)
        {
            Error = FString::Printf(TEXT("its component %u is sampled %d x %d against %d x %d, a fraction libjpeg doesn't upsample either"), Component.Id,
                Component.H, Component.V, MaxH, MaxV);
            return false;
        }
    }

    const int64 MCUWidth  = int64(MaxH) * BlockSize;
    const int64 MCUHeight = int64(MaxV) * BlockSize;
    MCUsWide = static_cast<int32>((Image.Width + MCUWidth - 1) / MCUWidth);
    MCUsHigh = static_cast<int32>((Image.Height + MCUHeight - 1) / MCUHeight);
    for (int32 Index = 0; Index < NumComponents; ++Index)
    {
        FFrameComponent& Component = Components[Index];
        Component.BlocksWide     = MCUsWide * Component.H;
        Component.BlocksHigh     = MCUsHigh * Component.V;
        Component.SampledWidth   = static_cast<int32>((int64(Image.Width) * Component.H + MaxH - 1) / MaxH);
        Component.SampledHeight  = static_cast<int32>((int64(Image.Height) * Component.V + MaxV - 1) / MaxV);
        Component.UsedBlocksWide = (Component.SampledWidth + BlockSize - 1) / BlockSize;
        Component.UsedBlocksHigh = (Component.SampledHeight + BlockSize - 1) / BlockSize;
        Component.PlaneWidth     = int64(Component.BlocksWide) * BlockSize;
    }

    bFrame = true;
    return true;
}

bool FJPEGDecoder::ChooseColorSpace(EJPEGColorSpace Requested)
{
    if (Requested != EJPEGColorSpace::Unknown)
    {
        const int32 Needed = Requested == EJPEGColorSpace::Grey ? 1 : (Requested == EJPEGColorSpace::CMYK || Requested == EJPEGColorSpace::YCCK ? 4 : 3);
        if (NumComponents != Needed)
        {
            Error = FString::Printf(TEXT("it has %d components rather than the %d of the colour space it's read as"), NumComponents, Needed);
            return false;
        }

        Image.ColorSpace = Requested;
    }
    else if (NumComponents == 1)
    {
        Image.ColorSpace = EJPEGColorSpace::Grey;
    }
    else if (NumComponents == 3)
    {
        // libjpeg-turbo's guess: JFIF says YCbCr, Adobe's transform says, then the IDs; a lossless frame is RGB unless something says
        const uint8 Id0 = Components[0].Id;
        const uint8 Id1 = Components[1].Id;
        const uint8 Id2 = Components[2].Id;
        if (Image.bJFIF)
        {
            Image.ColorSpace = EJPEGColorSpace::YCbCr;
        }
        else if (Image.bAdobe)
        {
            Image.ColorSpace = Image.AdobeTransform == 0 ? EJPEGColorSpace::RGB : EJPEGColorSpace::YCbCr;
        }
        else if (Id0 == 'R' && Id1 == 'G' && Id2 == 'B')
        {
            Image.ColorSpace = EJPEGColorSpace::RGB;
        }
        else
        {
            Image.ColorSpace = bLossless ? EJPEGColorSpace::RGB : EJPEGColorSpace::YCbCr;
        }
    }
    else
    {
        // Adobe's transform says YCCK unless it's 0; without the marker the four components are CMYK
        Image.ColorSpace = Image.bAdobe && Image.AdobeTransform != 0 ? EJPEGColorSpace::YCCK : EJPEGColorSpace::CMYK;
    }

    Image.NumChannels = Image.ColorSpace == EJPEGColorSpace::Grey ? 1 : 3;
    return true;
}

// Planes and coefficients take the whole MCUs a file of a few bytes can claim, so they may not fit in memory
bool FJPEGDecoder::AllocatePlanes()
{
    // DCT planes start at the sample a block of zeros gives, so a component no scan reaches reads as libjpeg leaves it
    const bool   bDeep  = Image.Precision > 8 || bLossless;
    const uint16 Center = bLossless ? 0 : static_cast<uint16>(1 << (Image.Precision - 1));
    for (int32 Index = 0; Index < NumComponents; ++Index)
    {
        FFrameComponent& Component = Components[Index];
        const int64      Rows      = int64(Component.BlocksHigh) * BlockSize;
        if (!(bDeep ? ImageMemory::AllocateFilled(Component.PlaneWidth, Rows, 1, Center, Component.Plane16, Error)
                    : ImageMemory::AllocateFilled(Component.PlaneWidth, Rows, 1, static_cast<uint8>(Center), Component.Plane8, Error)))
        {
            return false;
        }

        if (bProgressive && !ImageMemory::AllocateFilled(Component.PlaneWidth, Rows, 1, int16(0), Component.Coefficients, Error))
        {
            return false;
        }
    }

    return true;
}

bool FJPEGDecoder::ReadScanHeader(const uint8* Segment, int32 Length, FScanHeader& OutScan)
{
    if (Length < 1 || Length < 1 + Segment[0] * 2 + 3)
    {
        Error = FString(TEXT("its scan header is cut short"));
        return false;
    }

    OutScan.NumComponents = Segment[0];
    if (OutScan.NumComponents < 1 || OutScan.NumComponents > NumComponents)
    {
        Error = FString::Printf(TEXT("a scan holds %d components of the frame's %d"), OutScan.NumComponents, NumComponents);
        return false;
    }

    for (int32 Index = 0; Index < OutScan.NumComponents; ++Index)
    {
        const uint8 Id    = Segment[1 + Index * 2];
        int32       Found = -1;
        for (int32 Component = 0; Component < NumComponents; ++Component)
        {
            if (Components[Component].Id == Id)
            {
                Found = Component;
                break;
            }
        }

        for (int32 Earlier = 0; Earlier < Index && Found >= 0; ++Earlier)
        {
            if (OutScan.Components[Earlier] == Found)
            {
                Found = -1;
            }
        }

        if (Found < 0)
        {
            Error = FString::Printf(TEXT("a scan names component %u, which the frame doesn't have or the scan names twice"), Id);
            return false;
        }

        OutScan.Components[Index]        = Found;
        Components[Found].DCTable = Segment[2 + Index * 2] >> 4;
        Components[Found].ACTable = Segment[2 + Index * 2] & 15;
        if (Components[Found].DCTable >= NUM_TABLES || Components[Found].ACTable >= NUM_TABLES)
        {
            Error = FString::Printf(TEXT("a scan gives component %u table %d and %d"), Id, Components[Found].DCTable, Components[Found].ACTable);
            return false;
        }
    }

    const uint8* Tail = Segment + 1 + OutScan.NumComponents * 2;
    OutScan.Ss = Tail[0];
    OutScan.Se = Tail[1];
    OutScan.Ah = Tail[2] >> 4;
    OutScan.Al = Tail[2] & 15;
    return true;
}

bool FJPEGDecoder::PrepareScan(const FScanHeader& Scan)
{
    if (bLossless)
    {
        if (Scan.Ss < 1 || Scan.Ss > 7 || Scan.Se != 0 || Scan.Ah != 0 || Scan.Al >= Image.Precision)
        {
            Error = FString::Printf(TEXT("a lossless scan has predictor %d, Se %d, Ah %d and point transform %d"), Scan.Ss, Scan.Se, Scan.Ah, Scan.Al);
            return false;
        }
    }
    else if (bProgressive)
    {
        const bool bDC  = Scan.Ss == 0;
        const bool bBad = Scan.Ss > Scan.Se || Scan.Se > 63 || (bDC && Scan.Se != 0) || (!bDC && Scan.NumComponents != 1) || Scan.Al > 13 || Scan.Ah > 13;
        if (bBad)
        {
            Error = FString::Printf(TEXT("a progressive scan covers coefficients %d to %d at bits %d and %d, which isn't a progression"), Scan.Ss, Scan.Se, Scan.Ah, Scan.Al);
            return false;
        }
    }

    int32 NumBlocks = 0;
    for (int32 Index = 0; Index < Scan.NumComponents; ++Index)
    {
        const FFrameComponent& Component = Components[Scan.Components[Index]];
        NumBlocks += Scan.NumComponents > 1 ? Component.H * Component.V : 1;
    }

    if (NumBlocks > MAX_BLOCKS_IN_MCU && !bLossless)
    {
        Error = FString::Printf(TEXT("an interleaved scan's MCU holds %d blocks, more than the 10 the standard allows"), NumBlocks);
        return false;
    }

    for (int32 Index = 0; Index < Scan.NumComponents; ++Index)
    {
        FFrameComponent& Component = Components[Scan.Components[Index]];
        if (!bLossless && !Component.bQuantLatched)
        {
            if (!bQuantDefined[Component.QuantIndex])
            {
                Error = FString::Printf(TEXT("component %u's quantization table %d isn't defined"), Component.Id, Component.QuantIndex);
                return false;
            }

            Memory::Memcpy(Component.Quant, QuantTables[Component.QuantIndex], sizeof(Component.Quant));
            Component.bQuantLatched = true;
        }

        if (bArithmetic)
        {
            continue;
        }

        // Tables a Huffman scan uses: libjpeg falls back on Annex K's for 0 and 1, which Motion JPEG frames leave out
        const bool bNeedsDC = bLossless || !bProgressive || (Scan.Ss == 0 && Scan.Ah == 0);
        const bool bNeedsAC = !bLossless && (!bProgressive || Scan.Ss != 0);
        if (bNeedsDC && !DCTables[Component.DCTable].bDefined && Component.DCTable < 2)
        {
            const uint8* Counts = Component.DCTable == 0 ? STANDARD_DC_LUMINANCE_COUNTS : STANDARD_DC_CHROMINANCE_COUNTS;
            BuildHuffmanTable(Counts, STANDARD_DC_SYMBOLS, 12, DCTables[Component.DCTable]);
        }

        if (bNeedsAC && !ACTables[Component.ACTable].bDefined && Component.ACTable < 2)
        {
            BuildHuffmanTable(Component.ACTable == 0 ? STANDARD_AC_LUMINANCE_COUNTS : STANDARD_AC_CHROMINANCE_COUNTS,
                Component.ACTable == 0 ? STANDARD_AC_LUMINANCE_SYMBOLS : STANDARD_AC_CHROMINANCE_SYMBOLS, 162, ACTables[Component.ACTable]);
        }

        if ((bNeedsDC && !DCTables[Component.DCTable].bDefined) || (bNeedsAC && !ACTables[Component.ACTable].bDefined))
        {
            Error = FString::Printf(TEXT("component %u's Huffman table %d isn't defined"), Component.Id, bNeedsDC && !DCTables[Component.DCTable].bDefined ? Component.DCTable : Component.ACTable);
            return false;
        }

        if (bNeedsDC)
        {
            const FHuffmanTable& Table = DCTables[Component.DCTable];
            for (int32 Symbol = 0; Symbol < Table.NumSymbols; ++Symbol)
            {
                if (Table.Symbols[Symbol] > (bLossless ? 16 : 15))
                {
                    Error = FString::Printf(TEXT("its DC Huffman table %d holds a difference of %u bits"), Component.DCTable, Table.Symbols[Symbol]);
                    return false;
                }
            }
        }
    }

    return true;
}

void FJPEGDecoder::ResetScanState(const FScanHeader& Scan)
{
    for (int32 Index = 0; Index < Scan.NumComponents; ++Index)
    {
        FFrameComponent& Component = Components[Scan.Components[Index]];
        Component.DCPredictor = 0;
        Component.DCContext   = 0;
        if (bArithmetic)
        {
            if (!bProgressive || (Scan.Ss == 0 && Scan.Ah == 0))
            {
                Memory::Memzero(DCStatistics[Component.DCTable], NUM_DC_STATISTICS);
            }

            if (!bProgressive || Scan.Ss != 0)
            {
                Memory::Memzero(ACStatistics[Component.ACTable], NUM_AC_STATISTICS);
            }
        }
    }
}

// Every block a scan holds, in order, with its restarts: an interleaved scan's MCUs, each component's H x V blocks in turn, or a single
// component's blocks one by one over the part of it the image covers. Once the data runs out, the blocks left until the next restart
// aren't decoded, as libjpeg leaves them
template<typename EntropyType, typename BlockFuncType>
void FJPEGDecoder::ForEachBlock(const FScanHeader& Scan, EntropyType& Entropy, BlockFuncType&& DecodeBlock)
{
    const bool  bInterleaved = Scan.NumComponents > 1;
    const FFrameComponent& First = Components[Scan.Components[0]];
    const int32 Columns = bInterleaved ? MCUsWide : First.UsedBlocksWide;
    const int32 Rows    = bInterleaved ? MCUsHigh : First.UsedBlocksHigh;

    int32 RestartsToGo = RestartInterval;
    for (int32 Row = 0; Row < Rows; ++Row)
    {
        for (int32 Column = 0; Column < Columns; ++Column)
        {
            if (RestartInterval > 0)
            {
                if (RestartsToGo == 0)
                {
                    if (!Entropy.Restart())
                    {
                        Warn(TEXT("A restart marker is missing, so the blocks after it are left as they are"));
                    }

                    ResetScanState(Scan);
                    RestartsToGo = RestartInterval;
                }

                --RestartsToGo;
            }

            if (Entropy.IsExhausted())
            {
                continue;
            }

            if (!bInterleaved)
            {
                DecodeBlock(Components[Scan.Components[0]], Column, Row);
                continue;
            }

            for (int32 Index = 0; Index < Scan.NumComponents; ++Index)
            {
                FFrameComponent& Component = Components[Scan.Components[Index]];
                for (int32 V = 0; V < Component.V; ++V)
                {
                    for (int32 H = 0; H < Component.H; ++H)
                    {
                        DecodeBlock(Component, Column * Component.H + H, Row * Component.V + V);
                    }
                }
            }
        }
    }

    if (Entropy.IsExhausted())
    {
        Warn(TEXT("Its image data ends early or is damaged, so what comes after that point is left as libjpeg leaves it: grey, or as earlier scans drew it"));
    }
}

template<typename SampleType>
void FJPEGDecoder::StoreBlock(FFrameComponent& Component, int32 BlockX, int32 BlockY, const int16* Block)
{
    SampleType* Plane = nullptr;
    if constexpr (sizeof(SampleType) == 1)
    {
        Plane = Component.Plane8.Data();
    }
    else
    {
        Plane = Component.Plane16.Data();
    }

    SampleType* Out = Plane + int64(BlockY) * BLOCK_SIDE * Component.PlaneWidth + int64(BlockX) * BLOCK_SIDE;
    InverseDCT<SampleType>(Block, Component.Quant, Image.Precision, Out, Component.PlaneWidth);
}

void FJPEGDecoder::DecodeSequentialHuffman(const FScanHeader& Scan, FBitReader& Reader)
{
    const bool bDeep = Image.Precision > 8;
    ForEachBlock(Scan, Reader, [&](FFrameComponent& Component, int32 BlockX, int32 BlockY)
    {
        int16 Block[BLOCK_AREA] = {};
        const FHuffmanTable& DCTable = DCTables[Component.DCTable];
        const FHuffmanTable& ACTable = ACTables[Component.ACTable];

        if (const int32 Category = DecodeHuffman(Reader, DCTable))
        {
            Component.DCPredictor += Extend(Reader.GetBits(Category), Category);
        }

        Block[0] = static_cast<int16>(Component.DCPredictor);
        for (int32 K = 1; K < BLOCK_AREA; ++K)
        {
            if (const int32 Fast = ACTable.FastAC[Reader.Peek16() >> (16 - HUFFMAN_LOOKUP_BITS)])
            {
                Reader.Skip(Fast & 0xFF);
                K += (Fast >> 8) & 15;
                Block[ZIG_ZAG_TO_NATURAL[K]] = static_cast<int16>(Fast >> 16);
                continue;
            }

            const int32 Symbol   = DecodeHuffman(Reader, ACTable);
            const int32 Run      = Symbol >> 4;
            const int32 Category = Symbol & 15;
            if (Category != 0)
            {
                K += Run;
                Block[ZIG_ZAG_TO_NATURAL[K]] = static_cast<int16>(Extend(Reader.GetBits(Category), Category));
            }
            else if (Run == 15)
            {
                K += 15;
            }
            else
            {
                break;
            }
        }

        if (bDeep)
        {
            StoreBlock<uint16>(Component, BlockX, BlockY, Block);
        }
        else
        {
            StoreBlock<uint8>(Component, BlockX, BlockY, Block);
        }
    });
}

void FJPEGDecoder::DecodeProgressiveHuffman(const FScanHeader& Scan, FBitReader& Reader)
{
    const int32 Ss      = Scan.Ss;
    const int32 Se      = Scan.Se;
    const int32 Al      = Scan.Al;
    const int32 Plus    = 1 << Al;
    const int32 Minus   = -1 * (1 << Al);
    const bool  bRefine = Scan.Ah != 0;
    uint32      EOBRun  = 0;

    struct FRestartingReader
    {
        FBitReader& Reader;
        uint32&     EOBRun;

        bool Restart()
        {
            EOBRun = 0;
            return Reader.Restart();
        }

        bool IsExhausted() const
        {
            return Reader.IsExhausted();
        }
    };

    FRestartingReader Entropy = { Reader, EOBRun };
    ForEachBlock(Scan, Entropy, [&](FFrameComponent& Component, int32 BlockX, int32 BlockY)
    {
        int16* Block = Component.Coefficients.Data() + (int64(BlockY) * Component.BlocksWide + BlockX) * BLOCK_AREA;

        if (Ss == 0)
        {
            if (!bRefine)
            {
                if (const int32 Category = DecodeHuffman(Reader, DCTables[Component.DCTable]))
                {
                    Component.DCPredictor += Extend(Reader.GetBits(Category), Category);
                }

                Block[0] = static_cast<int16>(Component.DCPredictor * (1 << Al));
            }
            else if (Reader.GetBits(1))
            {
                Block[0] = static_cast<int16>(Block[0] | Plus);
            }

            return;
        }

        const FHuffmanTable& ACTable = ACTables[Component.ACTable];
        if (!bRefine)
        {
            if (EOBRun > 0)
            {
                --EOBRun;
                return;
            }

            for (int32 K = Ss; K <= Se; ++K)
            {
                const int32 Symbol   = DecodeHuffman(Reader, ACTable);
                const int32 Run      = Symbol >> 4;
                const int32 Category = Symbol & 15;
                if (Category != 0)
                {
                    K += Run;
                    Block[ZIG_ZAG_TO_NATURAL[K]] = static_cast<int16>(Extend(Reader.GetBits(Category), Category) * (1 << Al));
                }
                else if (Run == 15)
                {
                    K += 15;
                }
                else
                {
                    EOBRun = (1u << Run) - 1;
                    if (Run != 0)
                    {
                        EOBRun += Reader.GetBits(Run);
                    }

                    break;
                }
            }

            return;
        }

        // Refinement: a bit more of each coefficient already non-zero, and new ones of magnitude 1 << Al placed by their run of zeros
        auto Refine = [&](int16& Coefficient)
        {
            if (Reader.GetBits(1) && (Coefficient & Plus) == 0)
            {
                Coefficient = static_cast<int16>(Coefficient >= 0 ? Coefficient + Plus : Coefficient + Minus);
            }
        };

        int32 K = Ss;
        if (EOBRun == 0)
        {
            for (; K <= Se; ++K)
            {
                const int32 Symbol = DecodeHuffman(Reader, ACTable);
                int32       Run    = Symbol >> 4;
                int32       Value  = 0;
                if ((Symbol & 15) != 0)
                {
                    Value = Reader.GetBits(1) ? Plus : Minus;
                }
                else if (Run != 15)
                {
                    EOBRun = 1u << Run;
                    if (Run != 0)
                    {
                        EOBRun += Reader.GetBits(Run);
                    }

                    break;
                }

                do
                {
                    int16& Coefficient = Block[ZIG_ZAG_TO_NATURAL[K]];
                    if (Coefficient != 0)
                    {
                        Refine(Coefficient);
                    }
                    else if (--Run < 0)
                    {
                        break;
                    }

                    ++K;
                } while (K <= Se);

                if (Value != 0)
                {
                    Block[ZIG_ZAG_TO_NATURAL[K]] = static_cast<int16>(Value);
                }
            }
        }

        if (EOBRun > 0)
        {
            for (; K <= Se; ++K)
            {
                int16& Coefficient = Block[ZIG_ZAG_TO_NATURAL[K]];
                if (Coefficient != 0)
                {
                    Refine(Coefficient);
                }
            }

            --EOBRun;
        }
    });
}

int32 FJPEGDecoder::DecodeArithmeticDC(FArithmeticDecoder& Decoder, FFrameComponent& Component)
{
    uint8* Statistics = DCStatistics[Component.DCTable];
    uint8* State      = Statistics + Component.DCContext;
    if (Decoder.Decode(State[0]) == 0)
    {
        Component.DCContext = 0;
        return 0;
    }

    const int32 Sign = Decoder.Decode(State[1]);
    State += 2 + Sign;
    int32 Magnitude = Decoder.Decode(State[0]);
    if (Magnitude != 0)
    {
        State = Statistics + 20;
        while (Decoder.Decode(State[0]))
        {
            if ((Magnitude <<= 1) == 0x8000)
            {
                Decoder.MarkBad();
                return 0;
            }

            ++State;
        }
    }

    const int32 Table = Component.DCTable;
    if (Magnitude < ((1 << ArithmeticDCL[Table]) >> 1))
    {
        Component.DCContext = 0;
    }
    else if (Magnitude > ((1 << ArithmeticDCU[Table]) >> 1))
    {
        Component.DCContext = 12 + Sign * 4;
    }
    else
    {
        Component.DCContext = 4 + Sign * 4;
    }

    int32 Value = Magnitude;
    State += 14;
    while (Magnitude >>= 1)
    {
        if (Decoder.Decode(State[0]))
        {
            Value |= Magnitude;
        }
    }

    Value += 1;
    return Sign ? -Value : Value;
}

void FJPEGDecoder::DecodeArithmeticAC(FArithmeticDecoder& Decoder, const FFrameComponent& Component, int32 Ss, int32 Se, int32 Al, int16* Block)
{
    uint8* Statistics = ACStatistics[Component.ACTable];
    const int32 K1    = ArithmeticACK[Component.ACTable];
    for (int32 K = Ss; K <= Se; ++K)
    {
        uint8* State = Statistics + 3 * (K - 1);
        if (Decoder.Decode(State[0]))
        {
            break;
        }

        while (Decoder.Decode(State[1]) == 0)
        {
            State += 3;
            if (++K > Se)
            {
                Decoder.MarkBad();
                return;
            }
        }

        const int32 Sign = Decoder.Decode(FixedBin);
        State += 2;
        int32 Magnitude = Decoder.Decode(State[0]);
        if (Magnitude != 0 && Decoder.Decode(State[0]))
        {
            Magnitude <<= 1;
            State = Statistics + (K <= K1 ? 189 : 217);
            while (Decoder.Decode(State[0]))
            {
                if ((Magnitude <<= 1) == 0x8000)
                {
                    Decoder.MarkBad();
                    return;
                }

                ++State;
            }
        }

        int32 Value = Magnitude;
        State += 14;
        while (Magnitude >>= 1)
        {
            if (Decoder.Decode(State[0]))
            {
                Value |= Magnitude;
            }
        }

        Value += 1;
        Block[ZIG_ZAG_TO_NATURAL[K]] = static_cast<int16>((Sign ? -Value : Value) * (1 << Al));
    }
}

void FJPEGDecoder::DecodeSequentialArithmetic(const FScanHeader& Scan, FArithmeticDecoder& Decoder)
{
    const bool bDeep = Image.Precision > 8;
    ForEachBlock(Scan, Decoder, [&](FFrameComponent& Component, int32 BlockX, int32 BlockY)
    {
        int16 Block[BLOCK_AREA] = {};
        const int32 Difference = DecodeArithmeticDC(Decoder, Component);
        if (Decoder.IsExhausted())
        {
            return;
        }

        Component.DCPredictor = (Component.DCPredictor + Difference) & 0xFFFF;
        Block[0] = static_cast<int16>(Component.DCPredictor);
        DecodeArithmeticAC(Decoder, Component, 1, BLOCK_AREA - 1, 0, Block);
        if (Decoder.IsExhausted())
        {
            return;
        }

        if (bDeep)
        {
            StoreBlock<uint16>(Component, BlockX, BlockY, Block);
        }
        else
        {
            StoreBlock<uint8>(Component, BlockX, BlockY, Block);
        }
    });
}

void FJPEGDecoder::DecodeProgressiveArithmetic(const FScanHeader& Scan, FArithmeticDecoder& Decoder)
{
    const int32 Ss    = Scan.Ss;
    const int32 Se    = Scan.Se;
    const int32 Al    = Scan.Al;
    const int32 Plus  = 1 << Al;
    const int32 Minus = -1 * (1 << Al);

    ForEachBlock(Scan, Decoder, [&](FFrameComponent& Component, int32 BlockX, int32 BlockY)
    {
        int16* Block = Component.Coefficients.Data() + (int64(BlockY) * Component.BlocksWide + BlockX) * BLOCK_AREA;
        if (Ss == 0)
        {
            if (Scan.Ah == 0)
            {
                const int32 Difference = DecodeArithmeticDC(Decoder, Component);
                if (!Decoder.IsExhausted())
                {
                    Component.DCPredictor = (Component.DCPredictor + Difference) & 0xFFFF;
                    Block[0] = static_cast<int16>(Component.DCPredictor << Al);
                }
            }
            else if (Decoder.Decode(FixedBin))
            {
                Block[0] = static_cast<int16>(Block[0] | Plus);
            }

            return;
        }

        if (Scan.Ah == 0)
        {
            DecodeArithmeticAC(Decoder, Component, Ss, Se, Al, Block);
            return;
        }

        // Refinement: where the band's last non-zero coefficient is decides where an end of band can be coded
        uint8* Statistics = ACStatistics[Component.ACTable];
        int32  Last       = Se;
        while (Last > 0 && Block[ZIG_ZAG_TO_NATURAL[Last]] == 0)
        {
            --Last;
        }

        for (int32 K = Ss; K <= Se; ++K)
        {
            uint8* State = Statistics + 3 * (K - 1);
            if (K > Last && Decoder.Decode(State[0]))
            {
                break;
            }

            for (;;)
            {
                int16& Coefficient = Block[ZIG_ZAG_TO_NATURAL[K]];
                if (Coefficient != 0)
                {
                    if (Decoder.Decode(State[2]))
                    {
                        Coefficient = static_cast<int16>(Coefficient < 0 ? Coefficient + Minus : Coefficient + Plus);
                    }

                    break;
                }

                if (Decoder.Decode(State[1]))
                {
                    Coefficient = static_cast<int16>(Decoder.Decode(FixedBin) ? Minus : Plus);
                    break;
                }

                State += 3;
                if (++K > Se)
                {
                    Decoder.MarkBad();
                    return;
                }
            }
        }
    });
}

// Lossless: each sample a Huffman-coded difference from Annex H's prediction out of its neighbours, kept unscaled in the plane until the
// scan ends. A row's differences come in MCU order, so an MCU row's are gathered first and then undone a row at a time; the first row of
// the scan, and of each restart interval, which libjpeg requires to be whole MCU rows, is predicted from the left alone
void FJPEGDecoder::DecodeLossless(const FScanHeader& Scan, FBitReader& Reader)
{
    const bool  bInterleaved = Scan.NumComponents > 1;
    const int32 Columns      = bInterleaved ? MCUsWide : Components[Scan.Components[0]].SampledWidth;
    const int32 Rows         = bInterleaved ? MCUsHigh : Components[Scan.Components[0]].SampledHeight;
    const int32 Initial      = 1 << (Image.Precision - Scan.Al - 1);
    const int32 Predictor    = Scan.Ss;

    if (RestartInterval > 0 && RestartInterval % Columns != 0)
    {
        Warn(TEXT("Its restart interval isn't a whole number of MCU rows, which a lossless scan needs; it's read as one"));
    }

    const int32 RowsPerRestart = RestartInterval > 0 ? Math::Max(RestartInterval / Columns, 1) : 0;

    // Each component's differences for an MCU row: V rows of its plane's width
    TArray64<int32> Differences[MAX_IMAGE_COMPONENTS];
    for (int32 Index = 0; Index < Scan.NumComponents; ++Index)
    {
        const FFrameComponent& Component = Components[Scan.Components[Index]];
        Differences[Index].Reset(Component.PlaneWidth * (bInterleaved ? Component.V : 1), 0);
    }

    int32 RowsToRestart = RowsPerRestart;
    bool  bFirstRow     = true;
    for (int32 Row = 0; Row < Rows; ++Row)
    {
        if (RowsPerRestart > 0)
        {
            if (RowsToRestart == 0)
            {
                if (!Reader.Restart())
                {
                    Warn(TEXT("A restart marker is missing, so the rows after it are left as they are"));
                }

                RowsToRestart = RowsPerRestart;
                bFirstRow     = true;
            }

            --RowsToRestart;
        }

        for (int32 Index = 0; Index < Scan.NumComponents; ++Index)
        {
            Differences[Index].Reset(Differences[Index].Size(), 0);
        }

        for (int32 Column = 0; Column < Columns && !Reader.IsExhausted(); ++Column)
        {
            for (int32 Index = 0; Index < Scan.NumComponents; ++Index)
            {
                const FFrameComponent& Component = Components[Scan.Components[Index]];
                const FHuffmanTable&   Table     = DCTables[Component.DCTable];
                const int32            NumH      = bInterleaved ? Component.H : 1;
                const int32            NumV      = bInterleaved ? Component.V : 1;
                for (int32 V = 0; V < NumV; ++V)
                {
                    for (int32 H = 0; H < NumH; ++H)
                    {
                        const int32 Category   = DecodeHuffman(Reader, Table);
                        int32       Difference = 0;
                        if (Category == 16)
                        {
                            Difference = 32768;
                        }
                        else if (Category != 0)
                        {
                            Difference = Extend(Reader.GetBits(Category), Category);
                        }

                        Differences[Index][int64(V) * Component.PlaneWidth + int64(Column) * NumH + H] = Difference;
                    }
                }
            }
        }

        // Undo the differences a sample row at a time, each predicted from the row above and the sample to its left
        for (int32 Index = 0; Index < Scan.NumComponents; ++Index)
        {
            FFrameComponent& Component = Components[Scan.Components[Index]];
            const int32      NumV      = bInterleaved ? Component.V : 1;
            const int64      Width     = bInterleaved ? int64(Columns) * Component.H : Columns;
            for (int32 V = 0; V < NumV; ++V)
            {
                const int64   SampleRow = int64(Row) * NumV + V;
                uint16*       Out       = Component.Plane16.Data() + SampleRow * Component.PlaneWidth;
                const uint16* Above     = SampleRow > 0 ? Out - Component.PlaneWidth : nullptr;
                const int32*  In        = Differences[Index].Data() + int64(V) * Component.PlaneWidth;
                const bool    bFirst    = bFirstRow && V == 0;

                int32 Left = (In[0] + (bFirst ? Initial : int32(Above[0]))) & 0xFFFF;
                Out[0] = static_cast<uint16>(Left);
                for (int64 X = 1; X < Width; ++X)
                {
                    int32 Prediction = Left;
                    if (!bFirst)
                    {
                        const int32 Up     = Above[X];
                        const int32 Corner = Above[X - 1];
                        switch (Predictor)
                        {
                            case 1: Prediction = Left;                       break;
                            case 2: Prediction = Up;                         break;
                            case 3: Prediction = Corner;                     break;
                            case 4: Prediction = Left + Up - Corner;         break;
                            case 5: Prediction = Left + ((Up - Corner) >> 1); break;
                            case 6: Prediction = Up + ((Left - Corner) >> 1); break;
                            case 7: Prediction = (Left + Up) >> 1;           break;
                        }
                    }

                    Left   = (In[X] + Prediction) & 0xFFFF;
                    Out[X] = static_cast<uint16>(Left);
                }
            }
        }

        bFirstRow = false;
    }

    if (Reader.IsExhausted())
    {
        Warn(TEXT("Its image data ends early or is damaged, so the samples after that point are only predicted from the ones before them"));
    }

    // The point transform: samples were coded shifted down by Al. Differences are taken modulo 2^16, so damaged ones can pass the precision
    const uint32 SampleMask = (1u << Image.Precision) - 1;
    for (int32 Index = 0; Index < Scan.NumComponents && (Scan.Al > 0 || Image.Precision < 16); ++Index)
    {
        FFrameComponent& Component = Components[Scan.Components[Index]];
        for (uint16& Sample : Component.Plane16)
        {
            Sample = static_cast<uint16>((uint32(Sample) << Scan.Al) & SampleMask);
        }
    }
}

// Where the marker after the scan is
uint64 FJPEGDecoder::DecodeScan(const FScanHeader& Scan, uint64 Position)
{
    TRACE_SCOPE(TEXT("JPEG: scan"));

    ResetScanState(Scan);
    if (bArithmetic)
    {
        FArithmeticDecoder Decoder;
        Decoder.Begin(Data, Size, Position);
        if (bProgressive)
        {
            DecodeProgressiveArithmetic(Scan, Decoder);
        }
        else
        {
            DecodeSequentialArithmetic(Scan, Decoder);
        }

        return Decoder.FindMarker();
    }

    FBitReader Reader;
    Reader.Begin(Data, Size, Position);
    if (bLossless)
    {
        DecodeLossless(Scan, Reader);
    }
    else if (bProgressive)
    {
        DecodeProgressiveHuffman(Scan, Reader);
    }
    else
    {
        DecodeSequentialHuffman(Scan, Reader);
    }

    return Reader.FindMarker();
}

void FJPEGDecoder::FinishProgressive()
{
    TRACE_SCOPE(TEXT("JPEG: IDCT"));

    const bool bDeep = Image.Precision > 8;
    for (int32 Index = 0; Index < NumComponents; ++Index)
    {
        FFrameComponent& Component = Components[Index];
        if (!Component.bQuantLatched)
        {
            continue;
        }

        for (int32 BlockY = 0; BlockY < Component.BlocksHigh; ++BlockY)
        {
            for (int32 BlockX = 0; BlockX < Component.BlocksWide; ++BlockX)
            {
                const int16* Block = Component.Coefficients.Data() + (int64(BlockY) * Component.BlocksWide + BlockX) * BLOCK_AREA;
                if (bDeep)
                {
                    StoreBlock<uint16>(Component, BlockX, BlockY, Block);
                }
                else
                {
                    StoreBlock<uint8>(Component, BlockX, BlockY, Block);
                }
            }
        }

        Component.Coefficients.Clear(true);
    }
}

// A component's samples for one output row, upsampled to the image's width as libjpeg-turbo does: fancy (triangular) upsampling for
// 2 x 1, 1 x 2 and 2 x 2 when the DCT is used and the component is wider than 2 samples, replication otherwise; rows past the
// component's last repeat it, and the first row's neighbour above is itself
template<typename SampleType>
static const SampleType* UpsampleRow(const FFrameComponent& Component, const SampleType* Plane, int32 MaxH, int32 MaxV, bool bFancy, int32 Y,
    int32 Width, SampleType* Scratch)
{
    const int32 ExpandH = MaxH / Component.H;
    const int32 ExpandV = MaxV / Component.V;
    const int64 Stride  = Component.PlaneWidth;
    const int32 InWidth = Component.SampledWidth;
    const int32 LastRow = Component.SampledHeight - 1;

    if (ExpandH == 1 && ExpandV == 1)
    {
        return Plane + int64(Y) * Stride;
    }

    if (ExpandH == 2 && ExpandV == 1 && bFancy && InWidth > 2)
    {
        const SampleType* In = Plane + int64(Y) * Stride;
        Scratch[0] = In[0];
        Scratch[1] = static_cast<SampleType>((In[0] * 3 + In[1] + 2) >> 2);
        int32 X = 1;
#if PLATFORM_SUPPORT_AVX2_INTRIN
        if constexpr (sizeof(SampleType) == 1)
        {
            const __m128i Three = _mm_set1_epi16(3);
            for (; X + 8 < InWidth; X += 8)
            {
                const __m128i Near     = _mm_mullo_epi16(_mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(In + X))), Three);
                const __m128i Previous = _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(In + X - 1)));
                const __m128i Next     = _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(In + X + 1)));
                const __m128i Even     = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(Near, Previous), _mm_set1_epi16(1)), 2);
                const __m128i Odd      = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(Near, Next), _mm_set1_epi16(2)), 2);
                const __m128i Bytes    = _mm_packus_epi16(Even, Odd);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(Scratch + X * 2), _mm_unpacklo_epi8(Bytes, _mm_srli_si128(Bytes, 8)));
            }
        }
#endif
        for (; X < InWidth - 1; ++X)
        {
            const int32 Near = In[X] * 3;
            Scratch[X * 2]     = static_cast<SampleType>((Near + In[X - 1] + 1) >> 2);
            Scratch[X * 2 + 1] = static_cast<SampleType>((Near + In[X + 1] + 2) >> 2);
        }

        const int32 Last = InWidth - 1;
        Scratch[Last * 2]     = static_cast<SampleType>((In[Last] * 3 + In[Last - 1] + 1) >> 2);
        Scratch[Last * 2 + 1] = In[Last];
        return Scratch;
    }

    if (ExpandH == 1 && ExpandV == 2 && bFancy)
    {
        const int32       InRow = Y >> 1;
        const bool        bLow  = (Y & 1) != 0;
        const SampleType* Near  = Plane + int64(InRow) * Stride;
        const SampleType* Far   = Plane + int64(Math::Clamp(InRow + (bLow ? 1 : -1), 0, LastRow)) * Stride;
        const int32       Bias  = bLow ? 2 : 1;
        for (int32 X = 0; X < InWidth; ++X)
        {
            Scratch[X] = static_cast<SampleType>((Near[X] * 3 + Far[X] + Bias) >> 2);
        }

        return Scratch;
    }

    if (ExpandH == 2 && ExpandV == 2 && bFancy && InWidth > 2)
    {
        const int32       InRow = Y >> 1;
        const bool        bLow  = (Y & 1) != 0;
        const SampleType* Near  = Plane + int64(InRow) * Stride;
        const SampleType* Far   = Plane + int64(Math::Clamp(InRow + (bLow ? 1 : -1), 0, LastRow)) * Stride;

        int32 This = Near[0] * 3 + Far[0];
        int32 Next = Near[1] * 3 + Far[1];
        Scratch[0] = static_cast<SampleType>((This * 4 + 8) >> 4);
        Scratch[1] = static_cast<SampleType>((This * 3 + Next + 7) >> 4);
        int32 Previous = This;
        This = Next;
        int32 X = 1;
#if PLATFORM_SUPPORT_AVX2_INTRIN
        if constexpr (sizeof(SampleType) == 1)
        {
            // Each column's sum of 3 x near + far, at X - 1, X and X + 1, eight columns at a time in 16 bits
            const __m128i Three   = _mm_set1_epi16(3);
            auto ColumnSums = [&](int32 At)
            {
                const __m128i NearRow = _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(Near + At)));
                const __m128i FarRow  = _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(Far + At)));
                return _mm_add_epi16(_mm_mullo_epi16(NearRow, Three), FarRow);
            };

            for (; X + 8 < InWidth; X += 8)
            {
                const __m128i Current = _mm_mullo_epi16(ColumnSums(X), Three);
                const __m128i Even    = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(Current, ColumnSums(X - 1)), _mm_set1_epi16(8)), 4);
                const __m128i Odd     = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(Current, ColumnSums(X + 1)), _mm_set1_epi16(7)), 4);
                const __m128i Bytes   = _mm_packus_epi16(Even, Odd);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(Scratch + X * 2), _mm_unpacklo_epi8(Bytes, _mm_srli_si128(Bytes, 8)));
            }

            if (X > 1)
            {
                Previous = Near[X - 1] * 3 + Far[X - 1];
                This     = Near[X] * 3 + Far[X];
            }
        }
#endif
        for (; X < InWidth - 1; ++X)
        {
            Next = Near[X + 1] * 3 + Far[X + 1];
            Scratch[X * 2]     = static_cast<SampleType>((This * 3 + Previous + 8) >> 4);
            Scratch[X * 2 + 1] = static_cast<SampleType>((This * 3 + Next + 7) >> 4);
            Previous = This;
            This     = Next;
        }

        const int32 Last = InWidth - 1;
        Scratch[Last * 2]     = static_cast<SampleType>((This * 3 + Previous + 8) >> 4);
        Scratch[Last * 2 + 1] = static_cast<SampleType>((This * 4 + 7) >> 4);
        return Scratch;
    }

    // Replication: each sample repeated across ExpandH columns, and the row ExpandV output rows share
    const SampleType* In = Plane + int64(Y / ExpandV) * Stride;
    for (int32 X = 0; X < Width; ++X)
    {
        Scratch[X] = In[X / ExpandH];
    }

    return Scratch;
}

// The YCbCr conversion's factors in libjpeg's 16-bit fixed point
static constexpr int32 YCBCR_SCALE_BITS = 16;
static constexpr int64 YCBCR_ONE_HALF   = int64(1) << (YCBCR_SCALE_BITS - 1);
static constexpr int64 FIX_CR_TO_R      = static_cast<int64>(1.40200 * 65536.0 + 0.5);
static constexpr int64 FIX_CB_TO_B      = static_cast<int64>(1.77200 * 65536.0 + 0.5);
static constexpr int64 FIX_CR_TO_G      = static_cast<int64>(0.71414 * 65536.0 + 0.5);
static constexpr int64 FIX_CB_TO_G      = static_cast<int64>(0.34414 * 65536.0 + 0.5);

// JFIF's YCbCr conversion as libjpeg's tables compute it, for samples of Precision bits
class FYCbCrTables
{
public:
    void Initialize(int32 Precision)
    {
        const int32 Count  = 1 << Precision;
        const int32 Center = Count >> 1;
        CrToR.Resize(Count);
        CbToB.Resize(Count);
        CrToG.Resize(Count);
        CbToG.Resize(Count);
        for (int32 Index = 0; Index < Count; ++Index)
        {
            const int64 X = Index - Center;
            CrToR[Index] = static_cast<int32>((FIX_CR_TO_R * X + YCBCR_ONE_HALF) >> YCBCR_SCALE_BITS);
            CbToB[Index] = static_cast<int32>((FIX_CB_TO_B * X + YCBCR_ONE_HALF) >> YCBCR_SCALE_BITS);
            CrToG[Index] = -FIX_CR_TO_G * X;
            CbToG[Index] = -FIX_CB_TO_G * X + YCBCR_ONE_HALF;
        }
    }

    // R, G and B before they're clamped to the samples' range
    FORCEINLINE void Convert(int32 Y, int32 Cb, int32 Cr, int32& OutR, int32& OutG, int32& OutB) const
    {
        OutR = Y + CrToR[Cr];
        OutG = Y + static_cast<int32>((CbToG[Cb] + CrToG[Cr]) >> 16);
        OutB = Y + CbToB[Cb];
    }

private:
    TArray<int32> CrToR;
    TArray<int32> CbToB;
    TArray<int64> CrToG;
    TArray<int64> CbToG;
};

#if PLATFORM_SUPPORT_AVX2_INTRIN

// Eight 8-bit YCbCr pixels as RGBA, each sum the tables' entry computed directly, in 32 bits as they all fit
static FORCEINLINE void ConvertYCbCrVector(const uint8* Y, const uint8* Cb, const uint8* Cr, uint8* Out)
{
    const __m256i Center  = _mm256_set1_epi32(128);
    const __m256i OneHalf = _mm256_set1_epi32(static_cast<int32>(YCBCR_ONE_HALF));
    const __m256i Luma    = _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(Y)));
    const __m256i Blue    = _mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(Cb))), Center);
    const __m256i Red     = _mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(Cr))), Center);

    const __m256i R = _mm256_add_epi32(Luma, _mm256_srai_epi32(_mm256_add_epi32(MultiplyConstant(Red, static_cast<int32>(FIX_CR_TO_R)), OneHalf), YCBCR_SCALE_BITS));
    const __m256i B = _mm256_add_epi32(Luma, _mm256_srai_epi32(_mm256_add_epi32(MultiplyConstant(Blue, static_cast<int32>(FIX_CB_TO_B)), OneHalf), YCBCR_SCALE_BITS));
    const __m256i GreenSum = _mm256_add_epi32(_mm256_add_epi32(MultiplyConstant(Blue, -static_cast<int32>(FIX_CB_TO_G)), OneHalf), MultiplyConstant(Red, -static_cast<int32>(FIX_CR_TO_G)));
    const __m256i G = _mm256_add_epi32(Luma, _mm256_srai_epi32(GreenSum, YCBCR_SCALE_BITS));

    // Saturating packs clamp to 0 to 255; each 128-bit half then holds four pixels' R, G, B and A in turn, shuffled into pixels
    const __m256i RedGreen  = _mm256_packs_epi32(R, G);
    const __m256i BlueAlpha = _mm256_packs_epi32(B, _mm256_set1_epi32(255));
    const __m256i Planar    = _mm256_packus_epi16(RedGreen, BlueAlpha);
    const __m256i Order     = _mm256_setr_epi8(0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15, 0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(Out), _mm256_shuffle_epi8(Planar, Order));
}

#endif

// An Adobe CMYK ink and K as RGB: Adobe stores them inverted, so the colour is their product, rounded
static FORCEINLINE int32 MultiplyInks(int32 Ink, int32 Black, int32 MaxSample)
{
    if (MaxSample == 255)
    {
        const int32 Product = Ink * Black + 128;
        return (Product + (Product >> 8)) >> 8;
    }

    return static_cast<int32>((int64(Ink) * Black + MaxSample / 2) / MaxSample);
}

template<typename SampleType>
bool FJPEGDecoder::ConvertRows(TArray64<SampleType>& OutRGBA)
{
    TRACE_SCOPE(TEXT("JPEG: upsample and convert"));

    const int32  Width     = Image.Width;
    const int32  MaxSample = (1 << Image.Precision) - 1;
    const bool   bFancy    = !bLossless;
    FYCbCrTables Tables;
    if (Image.ColorSpace == EJPEGColorSpace::YCbCr || Image.ColorSpace == EJPEGColorSpace::YCCK)
    {
        Tables.Initialize(Image.Precision);
    }

    if (!ImageMemory::Allocate(Width, Image.Height, 4, OutRGBA, Error))
    {
        return false;
    }

    // Room for a row upsampled, with a sample to spare for the last pair of a 2 x 1 row
    TArray<SampleType> Scratch[MAX_IMAGE_COMPONENTS];
    const SampleType*  Planes[MAX_IMAGE_COMPONENTS];
    for (int32 Index = 0; Index < NumComponents; ++Index)
    {
        Scratch[Index].Resize(Math::Max<int32>(Width, Components[Index].SampledWidth * 2) + 1);
        if constexpr (sizeof(SampleType) == 1)
        {
            Planes[Index] = Components[Index].Plane8.Data();
        }
        else
        {
            Planes[Index] = Components[Index].Plane16.Data();
        }
    }

    const SampleType* Rows[MAX_IMAGE_COMPONENTS] = {};
    for (int32 Y = 0; Y < Image.Height; ++Y)
    {
        for (int32 Index = 0; Index < NumComponents; ++Index)
        {
            Rows[Index] = UpsampleRow<SampleType>(Components[Index], Planes[Index], MaxH, MaxV, bFancy, Y, Width, Scratch[Index].Data());
        }

        SampleType* Out = OutRGBA.Data() + int64(Y) * Width * 4;
        switch (Image.ColorSpace)
        {
            case EJPEGColorSpace::Grey:
            {
                for (int32 X = 0; X < Width; ++X)
                {
                    const SampleType Value = Rows[0][X];
                    Out[X * 4] = Out[X * 4 + 1] = Out[X * 4 + 2] = Value;
                    Out[X * 4 + 3] = static_cast<SampleType>(MaxSample);
                }

                break;
            }

            case EJPEGColorSpace::YCbCr:
            {
                int32 X = 0;
#if PLATFORM_SUPPORT_AVX2_INTRIN
                if constexpr (sizeof(SampleType) == 1)
                {
                    for (; X + 8 <= Width && Image.Precision == 8; X += 8)
                    {
                        ConvertYCbCrVector(Rows[0] + X, Rows[1] + X, Rows[2] + X, Out + X * 4);
                    }
                }
#endif
                for (; X < Width; ++X)
                {
                    int32 R, G, B;
                    Tables.Convert(Rows[0][X], Rows[1][X], Rows[2][X], R, G, B);
                    Out[X * 4]     = static_cast<SampleType>(Math::Clamp(R, 0, MaxSample));
                    Out[X * 4 + 1] = static_cast<SampleType>(Math::Clamp(G, 0, MaxSample));
                    Out[X * 4 + 2] = static_cast<SampleType>(Math::Clamp(B, 0, MaxSample));
                    Out[X * 4 + 3] = static_cast<SampleType>(MaxSample);
                }

                break;
            }

            case EJPEGColorSpace::RGB:
            {
                for (int32 X = 0; X < Width; ++X)
                {
                    Out[X * 4]     = Rows[0][X];
                    Out[X * 4 + 1] = Rows[1][X];
                    Out[X * 4 + 2] = Rows[2][X];
                    Out[X * 4 + 3] = static_cast<SampleType>(MaxSample);
                }

                break;
            }

            case EJPEGColorSpace::CMYK:
            case EJPEGColorSpace::YCCK:
            {
                for (int32 X = 0; X < Width; ++X)
                {
                    int32 C      = Rows[0][X];
                    int32 M      = Rows[1][X];
                    int32 Yellow = Rows[2][X];
                    if (Image.ColorSpace == EJPEGColorSpace::YCCK)
                    {
                        // YCCK is inverted CMY coded as YCbCr: libjpeg turns it back into CMY by the YCbCr conversion, inverted
                        int32 R, G, B;
                        Tables.Convert(C, M, Yellow, R, G, B);
                        C      = Math::Clamp(MaxSample - R, 0, MaxSample);
                        M      = Math::Clamp(MaxSample - G, 0, MaxSample);
                        Yellow = Math::Clamp(MaxSample - B, 0, MaxSample);
                    }

                    const int32 K = Rows[3][X];
                    Out[X * 4]     = static_cast<SampleType>(MultiplyInks(C, K, MaxSample));
                    Out[X * 4 + 1] = static_cast<SampleType>(MultiplyInks(M, K, MaxSample));
                    Out[X * 4 + 2] = static_cast<SampleType>(MultiplyInks(Yellow, K, MaxSample));
                    Out[X * 4 + 3] = static_cast<SampleType>(MaxSample);
                }

                break;
            }

            default:
                break;
        }
    }

    return true;
}

bool FJPEGDecoder::Convert()
{
    if (Image.Precision <= 8)
    {
        if (bLossless)
        {
            // Lossless samples of 8 bits or fewer were kept 16-bit; they go into bytes as libjpeg's 8-bit samples hold them
            for (int32 Index = 0; Index < NumComponents; ++Index)
            {
                FFrameComponent& Component = Components[Index];
                if (!ImageMemory::Allocate(Component.PlaneWidth, int64(Component.BlocksHigh) * BlockSize, 1, Component.Plane8, Error))
                {
                    return false;
                }

                for (int64 Sample = 0; Sample < Component.Plane16.Size(); ++Sample)
                {
                    Component.Plane8[Sample] = static_cast<uint8>(Component.Plane16[Sample]);
                }

                Component.Plane16.Clear(true);
            }
        }

        if (!ConvertRows<uint8>(Image.Pixels))
        {
            return false;
        }

        // A lossless image of fewer bits reaches 255 at its largest sample
        if (Image.Precision < 8)
        {
            const uint32 MaxSample = (1u << Image.Precision) - 1;
            for (uint8& Sample : Image.Pixels)
            {
                Sample = static_cast<uint8>((uint32(Sample) * 255 + MaxSample / 2) / MaxSample);
            }
        }

        return true;
    }

    return ConvertRows<uint16>(Image.Samples);
}

bool FJPEGDecoder::ReadSegment(const uint8* Stream, uint64 StreamSize, uint8 Marker, uint64 Position, uint64& OutNext)
{
    if (Position + 4 > StreamSize)
    {
        Error = FString::Printf(TEXT("its marker 0x%02X is cut short"), Marker);
        return false;
    }

    const int32 Length = ByteOrder::ReadBigEndian<uint16>(Stream + Position + 2);
    if (Length < 2 || Position + 2 + uint64(Length) > StreamSize)
    {
        Error = FString::Printf(TEXT("its marker 0x%02X runs past the end of the file"), Marker);
        return false;
    }

    const uint8* Segment = Stream + Position + 4;
    const int32  Bytes   = Length - 2;
    OutNext = Position + 2 + uint64(Length);
    switch (Marker)
    {
        case MARKER_DQT: return ReadQuantTables(Segment, Bytes);
        case MARKER_DHT: return ReadHuffmanTables(Segment, Bytes);
        case MARKER_DAC: return ReadArithmeticConditioning(Segment, Bytes);
        case MARKER_DRI:
        {
            if (Bytes < 2)
            {
                Error = FString(TEXT("its restart interval marker is cut short"));
                return false;
            }

            RestartInterval = ByteOrder::ReadBigEndian<uint16>(Segment);
            return true;
        }

        default:
        {
            if (Marker >= MARKER_APP0 && Marker <= MARKER_APP0 + 15)
            {
                ReadApplication(Marker, Segment, Bytes);
            }

            return true;
        }
    }
}

bool FJPEGDecoder::ReadTableStream(const uint8* Stream, uint64 StreamSize)
{
    uint64 Position = 0;
    while (Position + 1 < StreamSize)
    {
        if (Stream[Position] != 0xFF)
        {
            ++Position;
            continue;
        }

        const uint8 Marker = Stream[Position + 1];
        if (Marker == 0xFF)
        {
            ++Position;
            continue;
        }

        if (Marker == MARKER_SOI || Marker == MARKER_TEM || (Marker >= MARKER_RST0 && Marker <= MARKER_RST7))
        {
            Position += 2;
            continue;
        }

        if (Marker == MARKER_EOI)
        {
            break;
        }

        uint64 Next = 0;
        if (!ReadSegment(Stream, StreamSize, Marker, Position, Next))
        {
            Error = FString::Printf(TEXT("its tables can't be read: %s"), *Error);
            return false;
        }

        Position = Next;
    }

    return true;
}

// The next marker and what belongs to it, a scan's image data included
bool FJPEGDecoder::ReadNextSegment(bool bDecode, const FJPEGDecodeOptions& Options, uint64& InOutPosition, bool& bOutEnded)
{
    // The next marker, passing over fill bytes, and over anything else libjpeg passes over with a warning
    uint64 Skipped = 0;
    while (InOutPosition + 1 < Size && (Data[InOutPosition] != 0xFF || Data[InOutPosition + 1] == 0xFF || Data[InOutPosition + 1] == 0x00))
    {
        if (Data[InOutPosition] != 0xFF || Data[InOutPosition + 1] == 0x00)
        {
            ++Skipped;
        }

        ++InOutPosition;
    }

    if (Skipped > 0)
    {
        Warn(TEXT("Bytes that aren't a marker were passed over between segments"));
    }

    if (InOutPosition + 1 >= Size)
    {
        if (NumScans == 0 || !bDecode)
        {
            Error = bFrame ? FString(TEXT("it ends before its first scan")) : FString(TEXT("it ends before its frame header"));
            return false;
        }

        Warn(TEXT("It ends without an EOI marker"));
        bOutEnded = true;
        return true;
    }

    const uint8 Marker = Data[InOutPosition + 1];
    switch (Marker)
    {
        case MARKER_SOF0:
        case MARKER_SOF1:
        case MARKER_SOF2:
        case MARKER_SOF3:
        case MARKER_SOF9:
        case MARKER_SOF10:
        {
            if (bFrame)
            {
                Error = FString(TEXT("it has a second frame header"));
                return false;
            }

            if (InOutPosition + 4 > Size)
            {
                Error = FString(TEXT("its frame header is cut short"));
                return false;
            }

            const int32 Length = ByteOrder::ReadBigEndian<uint16>(Data + InOutPosition + 2);
            if (Length < 2 || InOutPosition + 2 + uint64(Length) > Size || !ReadFrame(Marker, Data + InOutPosition + 4, Length - 2))
            {
                if (Error.IsEmpty())
                {
                    Error = FString(TEXT("its frame header runs past the end of the file"));
                }

                return false;
            }

            if (!ChooseColorSpace(Options.ColorSpace))
            {
                return false;
            }

            if (!bDecode)
            {
                bOutEnded = true;
                return true;
            }

            if (!AllocatePlanes())
            {
                return false;
            }

            InOutPosition += 2 + uint64(Length);
            break;
        }

        case MARKER_SOF11:
        {
            Error = FString(TEXT("its frame is lossless and arithmetic coded (SOF11), which libjpeg doesn't read either"));
            return false;
        }

        case 0xC5:
        case 0xC6:
        case 0xC7:
        case 0xCD:
        case 0xCE:
        case 0xCF:
        case MARKER_DHP:
        case MARKER_EXP:
        {
            Error = FString::Printf(TEXT("it's hierarchical (marker 0x%02X), which libjpeg doesn't read either"), Marker);
            return false;
        }

        case 0xC8:
        {
            Error = FString(TEXT("its frame uses the reserved JPG marker (0xC8), a JPEG extension no decoder reads"));
            return false;
        }

        case MARKER_SOS:
        {
            if (!bFrame)
            {
                Error = FString(TEXT("it has a scan before its frame header"));
                return false;
            }

            if (InOutPosition + 4 > Size)
            {
                Error = FString(TEXT("its scan header is cut short"));
                return false;
            }

            const int32 Length = ByteOrder::ReadBigEndian<uint16>(Data + InOutPosition + 2);
            FScanHeader Scan;
            if (Length < 2 || InOutPosition + 2 + uint64(Length) > Size)
            {
                Error = FString(TEXT("its scan header runs past the end of the file"));
                return false;
            }

            if (!ReadScanHeader(Data + InOutPosition + 4, Length - 2, Scan) || !PrepareScan(Scan))
            {
                return false;
            }

            InOutPosition = DecodeScan(Scan, InOutPosition + 2 + uint64(Length));
            ++NumScans;
            break;
        }

        case MARKER_EOI:
        {
            if (NumScans == 0)
            {
                Error = bFrame ? FString(TEXT("it ends before its first scan")) : FString(TEXT("it ends before its frame header"));
                return false;
            }

            bOutEnded = true;
            break;
        }

        case MARKER_SOI:
        case MARKER_TEM:
        {
            InOutPosition += 2;
            break;
        }

        case MARKER_DNL:
        {
            InOutPosition += InOutPosition + 4 <= Size ? 2 + uint64(ByteOrder::ReadBigEndian<uint16>(Data + InOutPosition + 2)) : 2;
            break;
        }

        default:
        {
            if (Marker >= MARKER_RST0 && Marker <= MARKER_RST7)
            {
                InOutPosition += 2;
                break;
            }

            uint64 Next = 0;
            if (!ReadSegment(Data, Size, Marker, InOutPosition, Next))
            {
                return false;
            }

            InOutPosition = Next;
            break;
        }
    }

    return true;
}

bool FJPEGDecoder::Read(bool bDecode, const FJPEGDecodeOptions& Options)
{
    if (Size < 4 || Data[0] != 0xFF || Data[1] != MARKER_SOI)
    {
        Error = FString(TEXT("it doesn't start with a JPEG SOI marker"));
        return false;
    }

    if (Options.Tables && Options.TablesSize > 0 && !ReadTableStream(Options.Tables, Options.TablesSize))
    {
        return false;
    }

    bool   bEnded   = false;
    uint64 Position = 2;
    while (!bEnded)
    {
        if (!ReadNextSegment(bDecode, Options, Position, bEnded))
        {
            if (NumScans == 0)
            {
                return false;
            }

            // Damage in a scan can look like a marker: the image is what was read before it, as libjpeg has handed it over by then
            Image.Warnings.Add(FString::Printf(TEXT("What follows its image data can't be read: %s"), *Error));
            Error.Clear();
            bEnded = true;
        }
    }

    if (!bDecode)
    {
        return true;
    }

    // The ICC profile, its pieces put in their order when every one is there
    if (!ICCChunks.IsEmpty())
    {
        const int32 Count    = ICCChunks[0].Count;
        bool        bComplete = Count == ICCChunks.Size();
        for (int32 Sequence = 1; bComplete && Sequence <= Count; ++Sequence)
        {
            bool bFound = false;
            for (const FICCChunk& Chunk : ICCChunks)
            {
                if (Chunk.Sequence == Sequence && Chunk.Count == Count)
                {
                    Image.ICCProfile.Append(Chunk.Data);
                    bFound = true;
                    break;
                }
            }

            bComplete = bFound;
        }

        if (!bComplete)
        {
            Image.ICCProfile.Clear();
            Warn(TEXT("Its ICC profile is missing pieces, so it's left out"));
        }
    }

    if (bProgressive)
    {
        FinishProgressive();
    }

    return Convert();
}

bool JPEG::IsJPEG(const uint8* Data, uint64 Size)
{
    return Size >= 3 && Data[0] == 0xFF && Data[1] == MARKER_SOI && Data[2] == 0xFF;
}

bool JPEG::Read(const uint8* Data, uint64 Size, bool bDecode, FJPEGImage& OutImage, FString& OutError, const FJPEGDecodeOptions& Options)
{
    TRACE_SCOPE(TEXT("JPEG: read"));

    OutImage = FJPEGImage();
    OutError.Clear();
    FJPEGDecoder Decoder(Data, Size, OutImage, OutError);
    return Decoder.Read(bDecode, Options);
}
