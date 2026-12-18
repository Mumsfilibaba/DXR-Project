#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "AssetCore/TextureDecoding.h"
#include "SourceFormats/BlockDecoding.h"

static constexpr int32 BlockTexels = TextureAssets::BlockSize * TextureAssets::BlockSize;

static float LinearizeSRGB(uint8 Value)
{
    static const TArray<float> Table = []()
    {
        TArray<float> Values;
        Values.Reserve(256);
        for (int32 Index = 0; Index < 256; ++Index)
        {
            const double Encoded = double(Index) / 255.0;
            Values.Add(static_cast<float>(Encoded <= 0.04045 ? Encoded / 12.92 : Math::Pow((Encoded + 0.055) / 1.055, 2.4)));
        }

        return Values;
    }();

    return Table[Value];
}

static float LinearizeSRGBValue(float Value)
{
    const double Encoded = double(Value);
    return static_cast<float>(Encoded <= 0.04045 ? Encoded / 12.92 : Math::Pow((Encoded + 0.055) / 1.055, 2.4));
}

static float WidenHalf(uint16 Bits)
{
    FFloat16 Half;
    Half.Encoded = Bits;
    return Half.GetFloat();
}


bool TextureDecoding::DecodeChannel(const FTextureAssetData& Texture, int32 MipIndex, uint32 Channel, TArray<float>& OutValues)
{
    if (!Texture.Mips.IsValidIndex(MipIndex) || Channel > 3)
    {
        return false;
    }

    const FTextureMip& Mip    = Texture.Mips[MipIndex];
    const int32        Width  = Mip.Width;
    const int32        Height = Mip.Height;

    if (Width <= 0 || Height <= 0 || int64(Mip.Data.Size()) < TextureAssets::GetMipSize(Texture.Format, Width, Height))
    {
        return false;
    }

    OutValues.Resize(Width * Height);

    const uint8* Data        = Mip.Data.Data();
    const bool   bLinearize  = Texture.bSRGB && Channel < 3;
    const float  MissingValue = Channel == 3 ? 1.0f : 0.0f;

    switch (Texture.Format)
    {
        case ETextureFormat::R8_UNorm:
        {
            for (int32 Index = 0; Index < Width * Height; ++Index)
            {
                OutValues[Index] = Channel == 0 ? static_cast<float>(Data[Index]) / 255.0f : MissingValue;
            }

            return true;
        }

        case ETextureFormat::R8G8B8A8_UNorm:
        {
            for (int32 Index = 0; Index < Width * Height; ++Index)
            {
                const uint8 Value = Data[Index * 4 + Channel];
                OutValues[Index] = bLinearize ? LinearizeSRGB(Value) : static_cast<float>(Value) / 255.0f;
            }

            return true;
        }

        case ETextureFormat::R16G16B16A16_Float:
        {
            for (int32 Index = 0; Index < Width * Height; ++Index)
            {
                uint16 Bits = 0;
                Memory::Memcpy(&Bits, Data + (Index * 4 + Channel) * sizeof(uint16), sizeof(uint16));
                OutValues[Index] = WidenHalf(Bits);
            }

            return true;
        }

        case ETextureFormat::BC1_UNorm:
        case ETextureFormat::BC2_UNorm:
        case ETextureFormat::BC3_UNorm:
        case ETextureFormat::BC4_UNorm:
        case ETextureFormat::BC5_UNorm:
        case ETextureFormat::BC6H_UF16:
        case ETextureFormat::BC7_UNorm:
        {
            const int32 BlockBytes = TextureAssets::GetElementSize(Texture.Format);
            const int32 BlocksX    = (Width + TextureAssets::BlockSize - 1) / TextureAssets::BlockSize;
            const int32 BlocksY    = TextureAssets::GetNumRows(Texture.Format, Height);

            for (int32 BlockY = 0; BlockY < BlocksY; ++BlockY)
            {
                for (int32 BlockX = 0; BlockX < BlocksX; ++BlockX)
                {
                    const uint8* Block = Data + (int64(BlockY) * BlocksX + BlockX) * BlockBytes;

                    float Texels[16];
                    if (Texture.Format == ETextureFormat::BC1_UNorm || Texture.Format == ETextureFormat::BC2_UNorm || Texture.Format == ETextureFormat::BC3_UNorm)
                    {
                        float Colors[16][4];
                        if (Texture.Format == ETextureFormat::BC1_UNorm)
                        {
                            BlockDecoding::DecodeBC1Block(Block, true, Colors);
                        }
                        else if (Texture.Format == ETextureFormat::BC2_UNorm)
                        {
                            BlockDecoding::DecodeBC2Block(Block, Colors);
                        }
                        else
                        {
                            BlockDecoding::DecodeBC3Block(Block, Colors);
                        }

                        // Linearized from the decoded value, as sampling an sRGB view decodes the block first
                        for (int32 Texel = 0; Texel < BlockTexels; ++Texel)
                        {
                            const float Value = Colors[Texel][Channel];
                            Texels[Texel] = bLinearize ? LinearizeSRGBValue(Value) : Value;
                        }
                    }
                    else if (Texture.Format == ETextureFormat::BC4_UNorm || Texture.Format == ETextureFormat::BC5_UNorm)
                    {
                        const bool bSecondChannel = Texture.Format == ETextureFormat::BC5_UNorm && Channel == 1;
                        if (Channel == 0 || bSecondChannel)
                        {
                            BlockDecoding::DecodeBC4Block(Block + (bSecondChannel ? 8 : 0), false, Texels);
                        }
                        else
                        {
                            for (float& Texel : Texels)
                            {
                                Texel = MissingValue;
                            }
                        }
                    }
                    else if (Texture.Format == ETextureFormat::BC6H_UF16)
                    {
                        uint16 Halves[16][3];
                        BlockDecoding::DecodeBC6HBlock(Block, false, Halves);
                        for (int32 Texel = 0; Texel < BlockTexels; ++Texel)
                        {
                            Texels[Texel] = Channel < 3 ? WidenHalf(Halves[Texel][Channel]) : 1.0f;
                        }
                    }
                    else
                    {
                        uint8 Colors[16][4];
                        BlockDecoding::DecodeBC7Block(Block, Colors);
                        for (int32 Texel = 0; Texel < BlockTexels; ++Texel)
                        {
                            const uint8 Value = Colors[Texel][Channel];
                            Texels[Texel] = bLinearize ? LinearizeSRGB(Value) : static_cast<float>(Value) / 255.0f;
                        }
                    }

                    for (int32 Texel = 0; Texel < BlockTexels; ++Texel)
                    {
                        const int32 X = BlockX * TextureAssets::BlockSize + Texel % TextureAssets::BlockSize;
                        const int32 Y = BlockY * TextureAssets::BlockSize + Texel / TextureAssets::BlockSize;
                        if (X < Width && Y < Height)
                        {
                            OutValues[Y * Width + X] = Texels[Texel];
                        }
                    }
                }
            }

            return true;
        }

        default:
        {
            return false;
        }
    }
}
