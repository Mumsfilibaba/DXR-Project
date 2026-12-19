#include "TextureDecodingTests.h"

#include <Core/Memory/Memory.h>
#include <AssetCore/TextureDecoding.h>

#include "TestCommon/TestMacros.h"

// Equal or one ulp apart: in Release a division by a constant chosen at run time may become a multiplication by its reciprocal, one ulp
// from the constant a test works out
static bool IsWithinUlp(float Value, float Expected)
{
    if (Value == Expected)
    {
        return true;
    }

    int32 ValueBits    = 0;
    int32 ExpectedBits = 0;
    Memory::Memcpy(&ValueBits, &Value, sizeof(Value));
    Memory::Memcpy(&ExpectedBits, &Expected, sizeof(Expected));
    return (ValueBits < 0) == (ExpectedBits < 0) && (ValueBits - ExpectedBits == 1 || ExpectedBits - ValueBits == 1);
}

bool TextureDecoding_Test()
{
    TEST_BEGIN();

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
        TEST_EXPECT(TextureDecoding::DecodeChannel(Texture, 0, 3, Values) && IsWithinUlp(Values[0], 128.0f / 255.0f));

        FTextureAssetData Single;
        Single.Format = ETextureFormat::R8_UNorm;
        FTextureMip& SingleMip = Single.Mips.Emplace();
        SingleMip.Width  = 1;
        SingleMip.Height = 1;
        SingleMip.Data   = { 51 };

        TEST_EXPECT(TextureDecoding::DecodeChannel(Single, 0, 0, Values) && IsWithinUlp(Values[0], 51.0f / 255.0f));
        TEST_EXPECT(TextureDecoding::DecodeChannel(Single, 0, 1, Values) && Values[0] == 0.0f);
        TEST_EXPECT(TextureDecoding::DecodeChannel(Single, 0, 3, Values) && Values[0] == 1.0f);
        TEST_EXPECT(!TextureDecoding::DecodeChannel(Single, 1, 0, Values));
    }

    TEST_END();
}
