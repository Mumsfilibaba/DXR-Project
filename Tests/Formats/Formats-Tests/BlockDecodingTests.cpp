#include "FormatsTests.h"

#include <Core/Math/Math.h>
#include <Core/Memory/Memory.h>
#include <FormatDDS/BlockDecoding.h>

#include "TestCommon/TestMacros.h"

// Writes a block's bits from the lowest up, as the Khronos Data Format Specification lays fields out
class FBlockBitWriter
{
public:
    FBlockBitWriter()
        : Bits()
        , Offset(0)
    {
    }

    void Write(uint32 Value, uint32 NumBits)
    {
        for (uint32 Bit = 0; Bit < NumBits; ++Bit, ++Offset)
        {
            Bits[Offset >> 6] |= static_cast<uint64>((Value >> Bit) & 1u) << (Offset & 63);
        }
    }

    // The specification's v^a..b: block bits go into v from bit b toward bit a
    void WriteField(uint32 Value, uint32 First, uint32 Last)
    {
        const int32 Step = First >= Last ? 1 : -1;
        for (int32 Bit = static_cast<int32>(Last);; Bit += Step)
        {
            Write((Value >> Bit) & 1u, 1);
            if (Bit == static_cast<int32>(First))
            {
                break;
            }
        }
    }

    void Seek(uint32 InOffset)
    {
        Offset = InOffset;
    }

    void CopyTo(uint8* OutBlock) const
    {
        Memory::Memcpy(OutBlock, Bits, sizeof(Bits));
    }

private:
    uint64 Bits[2];
    uint32 Offset;
};

// Equal or an ulp apart: in Release a division by a constant chosen at run time may become a multiplication by its reciprocal, one ulp
// from the constant a test works out (B12), and a value from two such divisions two
static bool IsWithinUlp(float Value, float Expected, int32 MaxUlps = 1)
{
    if (Value == Expected)
    {
        return true;
    }

    int32 ValueBits    = 0;
    int32 ExpectedBits = 0;
    Memory::Memcpy(&ValueBits, &Value, sizeof(Value));
    Memory::Memcpy(&ExpectedBits, &Expected, sizeof(Expected));
    return (ValueBits < 0) == (ExpectedBits < 0) && Math::Abs(ValueBits - ExpectedBits) <= MaxUlps;
}

static uint32 Interpolate(uint32 Endpoint0, uint32 Endpoint1, uint32 Weight)
{
    return ((64 - Weight) * Endpoint0 + Weight * Endpoint1 + 32) >> 6;
}

static constexpr uint32 WEIGHTS2[4]  = { 0, 21, 43, 64 };
static constexpr uint32 WEIGHTS3[8]  = { 0, 9, 18, 27, 37, 46, 55, 64 };
static constexpr uint32 WEIGHTS4[16] = { 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 };

bool BlockDecoding_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("DecodeBC4Block (eight-value palette)"));
    {
        uint8 Block[8] = { 200, 50 };
        uint64 Codes = 0;
        for (uint32 Texel = 0; Texel < 16; ++Texel)
        {
            Codes |= static_cast<uint64>(Texel % 8) << (3 * Texel);
        }

        Memory::Memcpy(Block + 2, &Codes, 6);

        float Texels[16];
        BlockDecoding::DecodeBC4Block(Block, false, Texels);

        const float Red0 = 200.0f / 255.0f;
        const float Red1 = 50.0f / 255.0f;
        TEST_EXPECT(IsWithinUlp(Texels[0], Red0));
        TEST_EXPECT(IsWithinUlp(Texels[1], Red1));
        TEST_EXPECT(IsWithinUlp(Texels[2], (6.0f * Red0 + 1.0f * Red1) / 7.0f, 2));
        TEST_EXPECT(IsWithinUlp(Texels[7], (1.0f * Red0 + 6.0f * Red1) / 7.0f, 2));
        TEST_EXPECT(Texels[15] == Texels[7]);
    }

    TEST_SECTION(TEXT("DecodeBC4Block (six-value palette with 0 and 1)"));
    {
        uint8 Block[8] = { 50, 200 };
        const uint64 Codes = (static_cast<uint64>(2) << 0) | (static_cast<uint64>(6) << 3) | (static_cast<uint64>(7) << 6);
        Memory::Memcpy(Block + 2, &Codes, 6);

        float Texels[16];
        BlockDecoding::DecodeBC4Block(Block, false, Texels);

        TEST_EXPECT(IsWithinUlp(Texels[0], (4.0f * (50.0f / 255.0f) + 1.0f * (200.0f / 255.0f)) / 5.0f, 2));
        TEST_EXPECT(Texels[1] == 0.0f);
        TEST_EXPECT(Texels[2] == 1.0f);
    }

    TEST_SECTION(TEXT("DecodeBC7Block (mode 6: 4-bit indices and per-endpoint P-bits)"));
    {
        FBlockBitWriter Writer;
        Writer.Write(1u << 6, 7);

        const uint32 Stored[2][4] = { { 10, 20, 30, 40 }, { 100, 110, 120, 127 } };
        for (uint32 Channel = 0; Channel < 4; ++Channel)
        {
            Writer.Write(Stored[0][Channel], 7);
            Writer.Write(Stored[1][Channel], 7);
        }

        const uint32 PBits[2] = { 1, 0 };
        Writer.Write(PBits[0], 1);
        Writer.Write(PBits[1], 1);

        for (uint32 Texel = 0; Texel < 16; ++Texel)
        {
            Writer.Write(Texel, Texel == 0 ? 3 : 4);
        }

        uint8 Block[16];
        Writer.CopyTo(Block);

        uint8 Texels[16][4];
        BlockDecoding::DecodeBC7Block(Block, Texels);

        bool bMatches = true;
        for (uint32 Texel = 0; Texel < 16; ++Texel)
        {
            for (uint32 Channel = 0; Channel < 4; ++Channel)
            {
                const uint32 Endpoint0 = (Stored[0][Channel] << 1) | PBits[0];
                const uint32 Endpoint1 = (Stored[1][Channel] << 1) | PBits[1];
                bMatches &= Texels[Texel][Channel] == Interpolate(Endpoint0, Endpoint1, WEIGHTS4[Texel]);
            }
        }

        TEST_EXPECT(bMatches);
    }

    TEST_SECTION(TEXT("DecodeBC7Block (mode 1: two subsets, shared P-bits and anchor indices)"));
    {
        FBlockBitWriter Writer;
        Writer.Write(1u << 1, 2);
        Writer.Write(0, 6);

        // Subset 0 is black at both ends, subset 1 runs from 2 (its shared P-bit sets the stored 0's low bit) to white
        for (uint32 Channel = 0; Channel < 3; ++Channel)
        {
            Writer.Write(0, 6);
            Writer.Write(0, 6);
            Writer.Write(0, 6);
            Writer.Write(63, 6);
        }

        Writer.Write(0, 1);
        Writer.Write(1, 1);

        // Every index at its largest: the anchors, texels 0 and 15 in partition 0, have one bit fewer
        for (uint32 Texel = 0; Texel < 16; ++Texel)
        {
            const uint32 Bits = Texel == 0 || Texel == 15 ? 2 : 3;
            Writer.Write((1u << Bits) - 1u, Bits);
        }

        uint8 Block[16];
        Writer.CopyTo(Block);

        uint8 Texels[16][4];
        BlockDecoding::DecodeBC7Block(Block, Texels);

        // Partition 0 puts the two right columns in subset 1
        bool bMatches = true;
        for (uint32 Texel = 0; Texel < 16; ++Texel)
        {
            const bool   bSubset1 = (Texel % 4) >= 2;
            const uint32 Weight   = Texel == 15 ? WEIGHTS3[3] : WEIGHTS3[7];
            bMatches &= Texels[Texel][0] == (bSubset1 ? Interpolate(2, 255, Weight) : 0u);
            bMatches &= Texels[Texel][3] == 255;
        }

        TEST_EXPECT(bMatches);
    }

    TEST_SECTION(TEXT("DecodeBC7Block (mode 4: rotation and index selection)"));
    {
        FBlockBitWriter Writer;
        Writer.Write(1u << 4, 5);
        Writer.Write(1, 2);
        Writer.Write(1, 1);

        for (uint32 Channel = 0; Channel < 3; ++Channel)
        {
            Writer.Write(0, 5);
            Writer.Write(31, 5);
        }

        Writer.Write(0, 6);
        Writer.Write(63, 6);

        for (uint32 Texel = 0; Texel < 16; ++Texel)
        {
            Writer.Write(Texel == 0 ? 1u : 3u, Texel == 0 ? 1 : 2);
        }

        for (uint32 Texel = 0; Texel < 16; ++Texel)
        {
            Writer.Write(Texel == 0 ? 3u : 7u, Texel == 0 ? 2 : 3);
        }

        uint8 Block[16];
        Writer.CopyTo(Block);

        uint8 Texels[16][4];
        BlockDecoding::DecodeBC7Block(Block, Texels);

        // With the selection bit set, colour takes the 3-bit indices and alpha the 2-bit ones; rotation 1 then swaps alpha and red
        TEST_EXPECT(Texels[0][1] == Interpolate(0, 255, WEIGHTS3[3]));
        TEST_EXPECT(Texels[0][3] == Interpolate(0, 255, WEIGHTS3[3]));
        TEST_EXPECT(Texels[0][0] == Interpolate(0, 255, WEIGHTS2[1]));
        TEST_EXPECT(Texels[5][0] == 255 && Texels[5][1] == 255 && Texels[5][3] == 255);
    }

    TEST_SECTION(TEXT("DecodeBC7Block (a zero low byte is reserved)"));
    {
        uint8 Block[16] = {};
        Block[5] = 0xFF;

        uint8 Texels[16][4];
        BlockDecoding::DecodeBC7Block(Block, Texels);
        TEST_EXPECT(Texels[0][0] == 0 && Texels[9][3] == 0);
    }

    TEST_SECTION(TEXT("DecodeBC6HBlock (mode 3: one subset, endpoints stored whole)"));
    {
        FBlockBitWriter Writer;
        Writer.Write(3, 5);
        for (uint32 Channel = 0; Channel < 3; ++Channel)
        {
            Writer.Write(0, 10);
        }

        for (uint32 Channel = 0; Channel < 3; ++Channel)
        {
            Writer.Write(1023, 10);
        }

        Writer.Seek(65);
        for (uint32 Texel = 0; Texel < 16; ++Texel)
        {
            Writer.Write(Texel == 0 ? 0u : 15u - (Texel % 16 == 2 ? 7u : 0u), Texel == 0 ? 3 : 4);
        }

        uint8 Block[16];
        Writer.CopyTo(Block);

        uint16 Texels[16][3];
        BlockDecoding::DecodeBC6HBlock(Block, false, Texels);

        // The largest 10-bit endpoint unquantizes to 0xFFFF, which the final step scales to the half float 65504
        TEST_EXPECT(Texels[0][0] == 0);
        TEST_EXPECT(Texels[1][0] == 0x7BFF && Texels[1][2] == 0x7BFF);
        TEST_EXPECT(Texels[2][1] == static_cast<uint16>((Interpolate(0, 0xFFFF, WEIGHTS4[8]) * 31) >> 6));
    }

    TEST_SECTION(TEXT("DecodeBC6HBlock (mode 15: a 16-bit base with reversed high bits and 4-bit deltas)"));
    {
        const uint32 Base  = 0x8400;
        const uint32 Delta = 0xF;

        FBlockBitWriter Writer;
        Writer.Write(15, 5);
        Writer.WriteField(Base, 9, 0);
        Writer.WriteField(Base, 9, 0);
        Writer.WriteField(Base, 9, 0);
        for (uint32 Channel = 0; Channel < 3; ++Channel)
        {
            Writer.WriteField(Delta, 3, 0);
            Writer.WriteField(Base, 10, 15);
        }

        Writer.Seek(65);
        for (uint32 Texel = 0; Texel < 16; ++Texel)
        {
            Writer.Write(Texel == 0 ? 0u : 15u, Texel == 0 ? 3 : 4);
        }

        uint8 Block[16];
        Writer.CopyTo(Block);

        uint16 Texels[16][3];
        BlockDecoding::DecodeBC6HBlock(Block, false, Texels);

        // The delta of -1 makes the second endpoint one below the base, and 16-bit endpoints aren't unquantized
        TEST_EXPECT(Texels[0][0] == static_cast<uint16>((Base * 31) >> 6));
        TEST_EXPECT(Texels[1][1] == static_cast<uint16>(((Base - 1) * 31) >> 6));
    }

    TEST_SECTION(TEXT("DecodeBC1Block (four colours, and three with transparent black when the first colour isn't above the second)"));
    {
        // Red and blue endpoints, texels 0 to 3 taking indices 0 to 3
        uint8 Block[8] = { 0x00, 0xF8, 0x1F, 0x00, 0xE4, 0, 0, 0 };
        float Texels[16][4];
        BlockDecoding::DecodeBC1Block(Block, true, Texels);
        TEST_EXPECT(Texels[0][0] == 1.0f && Texels[0][2] == 0.0f && Texels[0][3] == 1.0f);
        TEST_EXPECT(Texels[1][0] == 0.0f && Texels[1][2] == 1.0f);
        TEST_EXPECT(IsWithinUlp(Texels[2][0], 2.0f / 3.0f) && IsWithinUlp(Texels[2][2], 1.0f / 3.0f) && Texels[2][3] == 1.0f);
        TEST_EXPECT(IsWithinUlp(Texels[3][0], 1.0f / 3.0f) && IsWithinUlp(Texels[3][2], 2.0f / 3.0f));
        TEST_EXPECT(Texels[4][0] == 1.0f && Texels[15][0] == 1.0f);

        // Swapped, so the first colour is below the second: the midpoint, then transparent black, unless BC2 or BC3 holds it
        uint8 Swapped[8] = { 0x1F, 0x00, 0x00, 0xF8, 0xE4, 0, 0, 0 };
        BlockDecoding::DecodeBC1Block(Swapped, true, Texels);
        TEST_EXPECT(Texels[2][0] == 0.5f && Texels[2][2] == 0.5f && Texels[2][3] == 1.0f);
        TEST_EXPECT(Texels[3][0] == 0.0f && Texels[3][2] == 0.0f && Texels[3][3] == 0.0f);
        BlockDecoding::DecodeBC1Block(Swapped, false, Texels);
        TEST_EXPECT(IsWithinUlp(Texels[3][0], 2.0f / 3.0f) && Texels[3][3] == 1.0f);

        // Green has six bits
        uint8 Green[8] = { 0x20, 0x00, 0x00, 0x00, 0, 0, 0, 0 };
        BlockDecoding::DecodeBC1Block(Green, true, Texels);
        TEST_EXPECT(IsWithinUlp(Texels[0][1], 1.0f / 63.0f) && Texels[0][0] == 0.0f);
    }

    TEST_SECTION(TEXT("DecodeBC2Block and DecodeBC3Block (4-bit alpha, and alpha as a BC4 block, over four-colour BC1 colour)"));
    {
        uint8 Block[16] = { 0x10, 0x32, 0x54, 0x76, 0x98, 0xBA, 0xDC, 0xFE, 0x1F, 0x00, 0x00, 0xF8, 0xE4, 0, 0, 0 };
        float Texels[16][4];
        BlockDecoding::DecodeBC2Block(Block, Texels);
        for (int32 Texel = 0; Texel < 16; ++Texel)
        {
            TEST_EXPECT(IsWithinUlp(Texels[Texel][3], static_cast<float>(Texel) / 15.0f));
        }

        TEST_EXPECT(IsWithinUlp(Texels[3][0], 2.0f / 3.0f) && IsWithinUlp(Texels[3][2], 1.0f / 3.0f));

        uint8 Alpha[16] = { 255, 0, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x00, 0xF8, 0x1F, 0x00, 0, 0, 0, 0 };
        BlockDecoding::DecodeBC3Block(Alpha, Texels);
        TEST_EXPECT(Texels[0][3] == 1.0f && Texels[1][3] == 0.0f && IsWithinUlp(Texels[2][3], 6.0f / 7.0f));
        TEST_EXPECT(Texels[0][0] == 1.0f && Texels[0][2] == 0.0f);
    }

    TEST_SECTION(TEXT("DecodeBC4Block and DecodeBC5Block signed (-128 reads as -1, the six-value palette ends at -1 and 1)"));
    {
        // 127 and -128 as stored: the eight-value palette from 1 to -1, texels 0 to 2 taking indices 0, 1 and 3
        uint8 Block[8] = { 127, 0x80, 0xC8, 0, 0, 0, 0, 0 };
        float Texels[16];
        BlockDecoding::DecodeBC4Block(Block, true, Texels);
        TEST_EXPECT(Texels[0] == 1.0f && Texels[1] == -1.0f && IsWithinUlp(Texels[2], (5.0f * 1.0f + 2.0f * -1.0f) / 7.0f) && Texels[3] == 1.0f);

        // -64 not above 64 as stored: four values between them, then -1 and 1; texels 0 to 5 take indices 0, 1, 2, 7, 6 and 7
        uint8 Six[8] = { 0xC0, 64, 0x88, 0xEE, 0x03, 0, 0, 0 };
        BlockDecoding::DecodeBC4Block(Six, true, Texels);
        TEST_EXPECT(IsWithinUlp(Texels[0], -64.0f / 127.0f) && IsWithinUlp(Texels[1], 64.0f / 127.0f));
        TEST_EXPECT(IsWithinUlp(Texels[2], (4.0f * (-64.0f / 127.0f) + 64.0f / 127.0f) / 5.0f, 2));
        TEST_EXPECT(Texels[3] == 1.0f && Texels[4] == -1.0f && Texels[5] == 1.0f);

        uint8 Pair[16] = { 0xC0, 64, 0, 0, 0, 0, 0, 0, 200, 50, 1, 0, 0, 0, 0, 0 };
        float RedGreen[16][2];
        BlockDecoding::DecodeBC5Block(Pair, true, RedGreen);
        TEST_EXPECT(IsWithinUlp(RedGreen[0][0], -64.0f / 127.0f) && IsWithinUlp(RedGreen[0][1], 50.0f / 127.0f) && IsWithinUlp(RedGreen[1][1], -56.0f / 127.0f));
        BlockDecoding::DecodeBC5Block(Pair, false, RedGreen);
        TEST_EXPECT(IsWithinUlp(RedGreen[0][0], 192.0f / 255.0f) && IsWithinUlp(RedGreen[0][1], 50.0f / 255.0f) && IsWithinUlp(RedGreen[1][1], 200.0f / 255.0f));
    }

    TEST_SECTION(TEXT("DecodeBC6HBlock signed (mode 3: endpoints sign-extended, widened with the sign apart and scaled by 31/32)"));
    {
        // Endpoint 0 red -100 and endpoint 1 red 200 in 10-bit two's complement; green -1 and 511, blue 0 and -511
        FBlockBitWriter Writer;
        Writer.Write(3, 5);
        Writer.Write(static_cast<uint32>(-100) & 1023u, 10);
        Writer.Write(1023, 10);
        Writer.Write(0, 10);
        Writer.Write(200, 10);
        Writer.Write(511, 10);
        Writer.Write(static_cast<uint32>(-511) & 1023u, 10);
        Writer.Seek(65);
        for (uint32 Texel = 0; Texel < 16; ++Texel)
        {
            Writer.Write(Texel == 0 ? 0u : 15u, Texel == 0 ? 3 : 4);
        }

        uint8 Block[16];
        Writer.CopyTo(Block);

        uint16 Texels[16][3];
        BlockDecoding::DecodeBC6HBlock(Block, true, Texels);

        // -100 widens to -((100 << 15) + 0x4000 >> 9), 511 is the largest magnitude and widens to 0x7FFF, -1 to -((1 << 15) + 0x4000 >> 9)
        const int32 Minus100 = ((100 << 15) + 0x4000) >> 9;
        const int32 Plus200  = ((200 << 15) + 0x4000) >> 9;
        const int32 Minus1   = ((1 << 15) + 0x4000) >> 9;
        TEST_EXPECT(Texels[0][0] == static_cast<uint16>(0x8000u | static_cast<uint32>((Minus100 * 31) >> 5)));
        TEST_EXPECT(Texels[0][1] == static_cast<uint16>(0x8000u | static_cast<uint32>((Minus1 * 31) >> 5)));
        TEST_EXPECT(Texels[0][2] == 0);
        TEST_EXPECT(Texels[1][0] == static_cast<uint16>((Plus200 * 31) >> 5));
        TEST_EXPECT(Texels[1][1] == static_cast<uint16>((0x7FFF * 31) >> 5) && Texels[1][2] == static_cast<uint16>(0x8000u | static_cast<uint32>((0x7FFF * 31) >> 5)));

        // Unsigned, the same bits are endpoints 924 and 200
        BlockDecoding::DecodeBC6HBlock(Block, false, Texels);
        TEST_EXPECT(Texels[0][0] == static_cast<uint16>(((((924 << 15) + 0x4000) >> 9) * 31) >> 6));
    }

    TEST_END();
}
