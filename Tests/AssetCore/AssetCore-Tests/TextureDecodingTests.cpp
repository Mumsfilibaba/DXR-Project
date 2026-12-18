#include "TextureDecodingTests.h"

#include <AssetCore/TextureDecoding.h>
#include <Core/Memory/Memory.h>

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

static uint32 Interpolate(uint32 Endpoint0, uint32 Endpoint1, uint32 Weight)
{
    return ((64 - Weight) * Endpoint0 + Weight * Endpoint1 + 32) >> 6;
}

static constexpr uint32 Weights2[4]  = { 0, 21, 43, 64 };
static constexpr uint32 Weights3[8]  = { 0, 9, 18, 27, 37, 46, 55, 64 };
static constexpr uint32 Weights4[16] = { 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 };

bool TextureDecoding_Test()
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
        TextureDecoding::DecodeBC4Block(Block, Texels);

        const float Red0 = 200.0f / 255.0f;
        const float Red1 = 50.0f / 255.0f;
        TEST_EXPECT(Texels[0] == Red0);
        TEST_EXPECT(Texels[1] == Red1);
        TEST_EXPECT(Texels[2] == (6.0f * Red0 + 1.0f * Red1) / 7.0f);
        TEST_EXPECT(Texels[7] == (1.0f * Red0 + 6.0f * Red1) / 7.0f);
        TEST_EXPECT(Texels[15] == Texels[7]);
    }

    TEST_SECTION(TEXT("DecodeBC4Block (six-value palette with 0 and 1)"));
    {
        uint8 Block[8] = { 50, 200 };
        const uint64 Codes = (static_cast<uint64>(2) << 0) | (static_cast<uint64>(6) << 3) | (static_cast<uint64>(7) << 6);
        Memory::Memcpy(Block + 2, &Codes, 6);

        float Texels[16];
        TextureDecoding::DecodeBC4Block(Block, Texels);

        TEST_EXPECT(Texels[0] == (4.0f * (50.0f / 255.0f) + 1.0f * (200.0f / 255.0f)) / 5.0f);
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
        TextureDecoding::DecodeBC7Block(Block, Texels);

        bool bMatches = true;
        for (uint32 Texel = 0; Texel < 16; ++Texel)
        {
            for (uint32 Channel = 0; Channel < 4; ++Channel)
            {
                const uint32 Endpoint0 = (Stored[0][Channel] << 1) | PBits[0];
                const uint32 Endpoint1 = (Stored[1][Channel] << 1) | PBits[1];
                bMatches &= Texels[Texel][Channel] == Interpolate(Endpoint0, Endpoint1, Weights4[Texel]);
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
        TextureDecoding::DecodeBC7Block(Block, Texels);

        // Partition 0 puts the two right columns in subset 1
        bool bMatches = true;
        for (uint32 Texel = 0; Texel < 16; ++Texel)
        {
            const bool   bSubset1 = (Texel % 4) >= 2;
            const uint32 Weight   = Texel == 15 ? Weights3[3] : Weights3[7];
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
        TextureDecoding::DecodeBC7Block(Block, Texels);

        // With the selection bit set, colour takes the 3-bit indices and alpha the 2-bit ones; rotation 1 then swaps alpha and red
        TEST_EXPECT(Texels[0][1] == Interpolate(0, 255, Weights3[3]));
        TEST_EXPECT(Texels[0][3] == Interpolate(0, 255, Weights3[3]));
        TEST_EXPECT(Texels[0][0] == Interpolate(0, 255, Weights2[1]));
        TEST_EXPECT(Texels[5][0] == 255 && Texels[5][1] == 255 && Texels[5][3] == 255);
    }

    TEST_SECTION(TEXT("DecodeBC7Block (a zero low byte is reserved)"));
    {
        uint8 Block[16] = {};
        Block[5] = 0xFF;

        uint8 Texels[16][4];
        TextureDecoding::DecodeBC7Block(Block, Texels);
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
        TextureDecoding::DecodeBC6HBlock(Block, Texels);

        // The largest 10-bit endpoint unquantizes to 0xFFFF, which the final step scales to the half float 65504
        TEST_EXPECT(Texels[0][0] == 0);
        TEST_EXPECT(Texels[1][0] == 0x7BFF && Texels[1][2] == 0x7BFF);
        TEST_EXPECT(Texels[2][1] == static_cast<uint16>((Interpolate(0, 0xFFFF, Weights4[8]) * 31) >> 6));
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
        TextureDecoding::DecodeBC6HBlock(Block, Texels);

        // The delta of -1 makes the second endpoint one below the base, and 16-bit endpoints aren't unquantized
        TEST_EXPECT(Texels[0][0] == static_cast<uint16>((Base * 31) >> 6));
        TEST_EXPECT(Texels[1][1] == static_cast<uint16>(((Base - 1) * 31) >> 6));
    }

    TEST_SECTION(TEXT("DecodeChannel (sRGB colour is made linear, alpha isn't, missing channels read 0 and 1)"));
    {
        FTextureAssetData Texture;
        Texture.Format = ETextureFormat::R8G8B8A8_UNorm;
        Texture.bSRGB  = true;

        FTextureMip& Mip = Texture.Mips.Emplace();
        Mip.Width  = 2;
        Mip.Height = 1;
        Mip.Data   = { 255, 128, 0, 128, 0, 0, 0, 255 };

        TArray<float> Values;
        TEST_EXPECT(TextureDecoding::DecodeChannel(Texture, 0, 0, Values) && Values.Size() == 2 && Values[0] == 1.0f && Values[1] == 0.0f);
        TEST_EXPECT(TextureDecoding::DecodeChannel(Texture, 0, 1, Values) && Values[0] > 0.2158f && Values[0] < 0.2159f);
        TEST_EXPECT(TextureDecoding::DecodeChannel(Texture, 0, 3, Values) && Values[0] == 128.0f / 255.0f);

        FTextureAssetData Single;
        Single.Format = ETextureFormat::R8_UNorm;
        FTextureMip& SingleMip = Single.Mips.Emplace();
        SingleMip.Width  = 1;
        SingleMip.Height = 1;
        SingleMip.Data   = { 51 };

        TEST_EXPECT(TextureDecoding::DecodeChannel(Single, 0, 0, Values) && Values[0] == 51.0f / 255.0f);
        TEST_EXPECT(TextureDecoding::DecodeChannel(Single, 0, 1, Values) && Values[0] == 0.0f);
        TEST_EXPECT(TextureDecoding::DecodeChannel(Single, 0, 3, Values) && Values[0] == 1.0f);
        TEST_EXPECT(!TextureDecoding::DecodeChannel(Single, 1, 0, Values));
    }

    TEST_END();
}
