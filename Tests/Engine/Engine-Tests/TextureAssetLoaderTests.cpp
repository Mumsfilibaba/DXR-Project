#include "TextureAssetLoaderTests.h"

#include <Engine/Assets/TextureAssetLoader.h>

#include "TestCommon/TestMacros.h"

bool TextureAssetLoader_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Every format of a texture asset loads as the RHI's of the same name, a colour one marked sRGB in its sRGB form, which the hardware decodes (B1)"));
    {
        struct FLoadFormat
        {
            ETextureFormat Format;
            EFormat        Linear;
            EFormat        SRGB;
        };

        static constexpr FLoadFormat Formats[] =
        {
            { ETextureFormat::R8_UNorm,           EFormat::R8_Unorm,           EFormat::R8_Unorm },
            { ETextureFormat::R8G8B8A8_UNorm,     EFormat::R8G8B8A8_Unorm,     EFormat::R8G8B8A8_Unorm_SRGB },
            { ETextureFormat::R16G16B16A16_Float, EFormat::R16G16B16A16_Float, EFormat::R16G16B16A16_Float },
            { ETextureFormat::BC4_UNorm,          EFormat::BC4_UNorm,          EFormat::BC4_UNorm },
            { ETextureFormat::BC5_UNorm,          EFormat::BC5_UNorm,          EFormat::BC5_UNorm },
            { ETextureFormat::BC6H_UF16,          EFormat::BC6H_UF16,          EFormat::BC6H_UF16 },
            { ETextureFormat::BC7_UNorm,          EFormat::BC7_UNorm,          EFormat::BC7_UNorm_SRGB },
            { ETextureFormat::BC1_UNorm,          EFormat::BC1_UNorm,          EFormat::BC1_UNorm_SRGB },
            { ETextureFormat::BC2_UNorm,          EFormat::BC2_UNorm,          EFormat::BC2_UNorm_SRGB },
            { ETextureFormat::BC3_UNorm,          EFormat::BC3_UNorm,          EFormat::BC3_UNorm_SRGB },
        };

        for (const FLoadFormat& Format : Formats)
        {
            FTextureAssetData Texture;
            Texture.Format = Format.Format;
            Texture.bSRGB  = false;
            TEST_EXPECT(TextureAssetLoader::GetLoadFormat(Texture) == Format.Linear);
            Texture.bSRGB = true;
            TEST_EXPECT(TextureAssetLoader::GetLoadFormat(Texture) == Format.SRGB);
        }
    }

    TEST_SECTION(TEXT("A texture loads from its first mip no wider or taller than the RHI's limit, and with none such doesn't load (B7)"));
    {
        FTextureAssetData Texture;
        for (int32 Size : { 32768, 16384, 8192, 4096 })
        {
            FTextureMip& Mip = Texture.Mips.Emplace();
            Mip.Width  = Size;
            Mip.Height = Size / 2;
        }

        TEST_EXPECT(TextureAssetLoader::GetFirstLoadableMip(Texture, 32768) == 0);
        TEST_EXPECT(TextureAssetLoader::GetFirstLoadableMip(Texture, 16384) == 1);
        TEST_EXPECT(TextureAssetLoader::GetFirstLoadableMip(Texture, 8192) == 2);
        TEST_EXPECT(TextureAssetLoader::GetFirstLoadableMip(Texture, 2048) == -1);
    }

    TEST_END();
}
