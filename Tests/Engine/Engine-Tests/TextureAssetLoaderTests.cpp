#include "TextureAssetLoaderTests.h"

#include <Engine/Assets/TextureAssetLoader.h>

#include "TestCommon/TestMacros.h"

bool TextureAssetLoader_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A colour texture asset loads in its format's sRGB form, which the hardware decodes, as the renderer plan's 0.7 counts on when it drops the shaders' own decode (B1)"));
    {
        FTextureAssetData Texture;
        Texture.bSRGB = true;
        for (const ETextureFormat Format : { ETextureFormat::R8G8B8A8_UNorm, ETextureFormat::BC1_UNorm, ETextureFormat::BC2_UNorm, ETextureFormat::BC3_UNorm, ETextureFormat::BC7_UNorm })
        {
            Texture.Format = Format;
            TEST_EXPECT(TextureAssetLoader::GetLoadFormat(Texture) == TextureAssetLoader::GetRHIFormat(Format, true));
            TEST_EXPECT(TextureAssetLoader::GetLoadFormat(Texture) != TextureAssetLoader::GetRHIFormat(Format, false));
        }

        Texture.bSRGB  = false;
        Texture.Format = ETextureFormat::BC5_UNorm;
        TEST_EXPECT(TextureAssetLoader::GetLoadFormat(Texture) == TextureAssetLoader::GetRHIFormat(ETextureFormat::BC5_UNorm, false));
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
