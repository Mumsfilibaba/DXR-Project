#include "SourceFormatsTests.h"

#include <Core/Math/Float.h>
#include <Core/Memory/Memory.h>
#include <SourceFormats/BlockDecoding.h>
#include <SourceFormats/DDS.h>

#include "TestCommon/TestMacros.h"

// Equal or one ulp apart: in Release a division by a constant chosen at run time may become a multiplication by its reciprocal, one ulp
// from the constant a test works out (B12)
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

static constexpr uint32 FlagRGB       = 0x40;
static constexpr uint32 FlagRGBA      = 0x41;
static constexpr uint32 FlagFourCC    = 0x4;
static constexpr uint32 FlagLuminance = 0x20000;
static constexpr uint32 FlagAlpha     = 0x2;
static constexpr uint32 FlagBumpDuDv  = 0x80000;
static constexpr uint32 FlagPalette   = 0x20;

static constexpr uint32 MakeTestFourCC(char A, char B, char C, char D)
{
    return uint32(uint8(A)) | (uint32(uint8(B)) << 8) | (uint32(uint8(C)) << 16) | (uint32(uint8(D)) << 24);
}

// What a test file's header says: legacy, by FourCC or masks, or with the DX10 header when DXGIFormat is set
struct FDDSTestHeader
{
    uint32 Width      = 1;
    uint32 Height     = 1;
    uint32 Depth      = 0;
    uint32 Mips       = 0;
    uint32 Flags      = 0x1007;
    uint32 PixelFlags = 0;
    uint32 FourCC     = 0;
    uint32 BitCount   = 0;
    uint32 Masks[4]   = {};
    uint32 Caps2      = 0;
    uint32 Reserved9  = 0;
    uint32 DXGIFormat = 0;
    uint32 Dimension  = 3;
    uint32 Misc       = 0;
    uint32 ArraySize  = 1;
};

static void AppendUInt32(TArray<uint8>& Bytes, uint32 Value)
{
    for (int32 Byte = 0; Byte < 4; ++Byte)
    {
        Bytes.Add(static_cast<uint8>(Value >> (8 * Byte)));
    }
}

static TArray<uint8> MakeDDS(const FDDSTestHeader& Header, const TArray<uint8>& Payload)
{
    const bool bDX10 = Header.DXGIFormat != 0;

    TArray<uint8> Bytes;
    AppendUInt32(Bytes, MakeTestFourCC('D', 'D', 'S', ' '));
    AppendUInt32(Bytes, 124);
    AppendUInt32(Bytes, Header.Flags);
    AppendUInt32(Bytes, Header.Height);
    AppendUInt32(Bytes, Header.Width);
    AppendUInt32(Bytes, 0);
    AppendUInt32(Bytes, Header.Depth);
    AppendUInt32(Bytes, Header.Mips);
    for (int32 Index = 0; Index < 11; ++Index)
    {
        AppendUInt32(Bytes, Index == 9 ? Header.Reserved9 : 0);
    }

    AppendUInt32(Bytes, 32);
    AppendUInt32(Bytes, bDX10 ? FlagFourCC : Header.PixelFlags);
    AppendUInt32(Bytes, bDX10 ? MakeTestFourCC('D', 'X', '1', '0') : Header.FourCC);
    AppendUInt32(Bytes, Header.BitCount);
    for (const uint32 Mask : Header.Masks)
    {
        AppendUInt32(Bytes, Mask);
    }

    AppendUInt32(Bytes, 0x1000);
    AppendUInt32(Bytes, Header.Caps2);
    AppendUInt32(Bytes, 0);
    AppendUInt32(Bytes, 0);
    AppendUInt32(Bytes, 0);
    if (bDX10)
    {
        AppendUInt32(Bytes, Header.DXGIFormat);
        AppendUInt32(Bytes, Header.Dimension);
        AppendUInt32(Bytes, Header.Misc);
        AppendUInt32(Bytes, Header.ArraySize);
        AppendUInt32(Bytes, 0);
    }

    Bytes.Append(Payload);
    return Bytes;
}

// A one-pixel or one-row file through its first surface's colours
static bool ReadColors(const FDDSTestHeader& Header, const TArray<uint8>& Payload, FDDSFile& OutFile, TArray64<float>& OutColors)
{
    const TArray<uint8> Bytes = MakeDDS(Header, Payload);
    FString             Error;
    if (!DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), OutFile, Error))
    {
        return false;
    }

    DDS::DecodeSurface(OutFile, 0, OutColors);
    return true;
}

static FDDSTestHeader MakeMasked(uint32 Width, uint32 PixelFlags, uint32 BitCount, uint32 Red, uint32 Green, uint32 Blue, uint32 Alpha)
{
    FDDSTestHeader Header;
    Header.Width      = Width;
    Header.PixelFlags = PixelFlags;
    Header.BitCount   = BitCount;
    Header.Masks[0]   = Red;
    Header.Masks[1]   = Green;
    Header.Masks[2]   = Blue;
    Header.Masks[3]   = Alpha;
    return Header;
}

static FDDSTestHeader MakeDX10(uint32 Format, uint32 Width, uint32 Height = 1)
{
    FDDSTestHeader Header;
    Header.DXGIFormat = Format;
    Header.Width      = Width;
    Header.Height     = Height;
    return Header;
}

static bool IsColor(const TArray64<float>& Colors, int32 Pixel, float Red, float Green, float Blue, float Alpha)
{
    return Colors.Size() >= (Pixel + 1) * 4 && IsWithinUlp(Colors[Pixel * 4], Red) && IsWithinUlp(Colors[Pixel * 4 + 1], Green) && IsWithinUlp(Colors[Pixel * 4 + 2], Blue) &&
           IsWithinUlp(Colors[Pixel * 4 + 3], Alpha);
}

static bool ReadError(const TArray<uint8>& Bytes, FString& OutError)
{
    FDDSFile File;
    return !DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, OutError);
}

bool DDS_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Legacy layouts read through their masks: 24-bit RGB, A8R8G8B8, 5:6:5, 1:5:5:5, 4:4:4:4, luminance, alpha, bump and D3DX's R32F"));
    {
        FDDSFile      File;
        TArray64<float> Colors;

        TEST_EXPECT(ReadColors(MakeMasked(2, FlagRGB, 24, 0xFF0000, 0xFF00, 0xFF, 0), { 0x10, 0x20, 0x30, 0xFF, 0x80, 0x00 }, File, Colors));
        TEST_EXPECT(File.Format == 0 && IsColor(Colors, 0, 0x30 / 255.0f, 0x20 / 255.0f, 0x10 / 255.0f, 1.0f) && IsColor(Colors, 1, 0.0f, 0x80 / 255.0f, 1.0f, 1.0f));
        TEST_EXPECT(DDS::GetFormatName(File).Equals(TEXT("legacy 24-bit RGB")) && DDS::GetNumChannels(File) == 3);

        TEST_EXPECT(ReadColors(MakeMasked(1, FlagRGBA, 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000), { 1, 2, 3, 4 }, File, Colors));
        TEST_EXPECT(IsColor(Colors, 0, 3 / 255.0f, 2 / 255.0f, 1 / 255.0f, 4 / 255.0f) && DDS::GetNumChannels(File) == 4);

        TEST_EXPECT(ReadColors(MakeMasked(1, FlagRGB, 16, 0xF800, 0x07E0, 0x001F, 0), { 0x1F, 0xF8 }, File, Colors) && IsColor(Colors, 0, 1.0f, 0.0f, 1.0f, 1.0f));
        TEST_EXPECT(ReadColors(MakeMasked(1, FlagRGBA, 16, 0x7C00, 0x03E0, 0x001F, 0x8000), { 0x00, 0xFC }, File, Colors) && IsColor(Colors, 0, 1.0f, 0.0f, 0.0f, 1.0f));
        TEST_EXPECT(ReadColors(MakeMasked(1, FlagRGBA, 16, 0x0F00, 0x00F0, 0x000F, 0xF000), { 0x3C, 0x5A }, File, Colors));
        TEST_EXPECT(IsColor(Colors, 0, 10 / 15.0f, 3 / 15.0f, 12 / 15.0f, 5 / 15.0f));

        TEST_EXPECT(ReadColors(MakeMasked(1, FlagLuminance, 8, 0xFF, 0, 0, 0), { 0x40 }, File, Colors) && IsColor(Colors, 0, 0x40 / 255.0f, 0x40 / 255.0f, 0x40 / 255.0f, 1.0f));
        TEST_EXPECT(DDS::GetNumChannels(File) == 1);
        TEST_EXPECT(ReadColors(MakeMasked(1, FlagLuminance | 1, 16, 0xFF, 0, 0, 0xFF00), { 0x80, 0x40 }, File, Colors));
        TEST_EXPECT(IsColor(Colors, 0, 0x80 / 255.0f, 0x80 / 255.0f, 0x80 / 255.0f, 0x40 / 255.0f) && DDS::GetNumChannels(File) == 2);
        TEST_EXPECT(ReadColors(MakeMasked(1, FlagAlpha, 8, 0, 0, 0, 0xFF), { 0x7F }, File, Colors) && IsColor(Colors, 0, 0.0f, 0.0f, 0.0f, 127 / 255.0f));

        // Bump data is signed, -127 the lowest
        TEST_EXPECT(ReadColors(MakeMasked(1, FlagBumpDuDv, 16, 0xFF, 0xFF00, 0, 0), { 0x7F, 0x81 }, File, Colors) && IsColor(Colors, 0, 1.0f, -1.0f, 0.0f, 1.0f));
        TEST_EXPECT(DDS::IsSigned(File));

        // D3DX's R32F names its whole pixel red
        const float   Value = 2.5f;
        TArray<uint8> Float(reinterpret_cast<const uint8*>(&Value), 4);
        TEST_EXPECT(ReadColors(MakeMasked(1, FlagRGB, 32, 0xFFFFFFFF, 0, 0, 0), Float, File, Colors) && File.Format == 41 && Colors[0] == 2.5f && DDS::IsHDR(File));

        // Either 10:10:10:2 header reads with red and blue the other way round from its masks, as D3DX wrote them
        const uint32  Packed = (1023u << 20) | (3u << 30);
        TArray<uint8> Bits(reinterpret_cast<const uint8*>(&Packed), 4);
        TEST_EXPECT(ReadColors(MakeMasked(1, FlagRGBA, 32, 0x3FF, 0xFFC00, 0x3FF00000, 0xC0000000), Bits, File, Colors) && IsColor(Colors, 0, 1.0f, 0.0f, 0.0f, 1.0f));
        TEST_EXPECT(ReadColors(MakeMasked(1, FlagRGBA, 32, 0x3FF00000, 0xFFC00, 0x3FF, 0xC0000000), Bits, File, Colors) && IsColor(Colors, 0, 0.0f, 0.0f, 1.0f, 1.0f));

        // An 8-bit palette follows the header, red, green, blue and alpha bytes
        TArray<uint8> Palette;
        Palette.Reset(256 * 4, 0);
        Palette[5 * 4]     = 0x10;
        Palette[5 * 4 + 1] = 0x20;
        Palette[5 * 4 + 2] = 0x40;
        Palette[5 * 4 + 3] = 0x80;
        Palette.Add(5);
        TEST_EXPECT(ReadColors(MakeMasked(1, FlagPalette, 8, 0, 0, 0, 0), Palette, File, Colors) && IsColor(Colors, 0, 0x10 / 255.0f, 0x20 / 255.0f, 0x40 / 255.0f, 0x80 / 255.0f));

        FString Error;
        TEST_EXPECT(ReadError(MakeDDS(MakeMasked(1, 0x100, 8, 0xFF, 0, 0, 0), { 0 }), Error) && Error.Contains(TEXT("0x00000100")));
        TEST_EXPECT(ReadError(MakeDDS(MakeMasked(1, FlagRGB, 16, 0xF0F0, 0x0F00, 0x000F, 0), { 0, 0 }), Error) && Error.Contains(TEXT("runs of bits")));
    }

    TEST_SECTION(TEXT("FourCCs: DXT1 to DXT5 as BC1 to BC3, DXT2 and DXT4 premultiplied, ATI and BC4/BC5 codes, D3DFORMAT numbers, NVIDIA's sRGB flag"));
    {
        const TArray<uint8> Block = { 0x00, 0xF8, 0x1F, 0x00, 0xE4, 0, 0, 0 };
        FDDSTestHeader      Header;
        Header.Width      = 4;
        Header.Height     = 4;
        Header.PixelFlags = FlagFourCC;
        Header.FourCC     = MakeTestFourCC('D', 'X', 'T', '1');

        FDDSFile      File;
        TArray64<float> Colors;
        TEST_EXPECT(ReadColors(Header, Block, File, Colors) && File.Format == 71 && !File.bSRGB && DDS::IsBlockCompressed(File.Format));

        float Texels[16][4];
        BlockDecoding::DecodeBC1Block(Block.Data(), true, Texels);
        TEST_EXPECT(Colors.Size() == 64 && Memory::Memcmp(Colors.Data(), Texels, sizeof(Texels)) == 0);

        Header.Reserved9  = MakeTestFourCC('N', 'V', 'T', 'T');
        Header.PixelFlags = FlagFourCC | 0x40000000;
        TEST_EXPECT(ReadColors(Header, Block, File, Colors) && File.Format == 71 && File.bSRGB);

        Header.Reserved9  = 0;
        Header.PixelFlags = FlagFourCC;
        Header.FourCC     = MakeTestFourCC('D', 'X', 'T', '4');
        TArray<uint8> Wide = Block;
        Wide.Append(Block);
        TEST_EXPECT(ReadColors(Header, Wide, File, Colors) && File.Format == 77 && File.AlphaMode == EDDSAlphaMode::Premultiplied);

        Header.FourCC = MakeTestFourCC('A', 'T', 'I', '2');
        TEST_EXPECT(ReadColors(Header, Wide, File, Colors) && File.Format == 83 && DDS::GetNumChannels(File) == 2);
        Header.FourCC = MakeTestFourCC('B', 'C', '4', 'S');
        TEST_EXPECT(ReadColors(Header, Block, File, Colors) && File.Format == 81 && DDS::IsSigned(File) && DDS::GetNumChannels(File) == 1);

        // D3DFMT_A16B16G16R16F
        FDDSTestHeader Halves;
        Halves.PixelFlags = FlagFourCC;
        Halves.FourCC     = 113;
        TArray<uint8> Pixel;
        for (const float Channel : { 1.0f, 0.5f, -2.0f, 1.0f })
        {
            const uint16 Bits = FFloat16(Channel).Encoded;
            Pixel.Add(static_cast<uint8>(Bits));
            Pixel.Add(static_cast<uint8>(Bits >> 8));
        }

        TEST_EXPECT(ReadColors(Halves, Pixel, File, Colors) && File.Format == 10 && IsColor(Colors, 0, 1.0f, 0.5f, -2.0f, 1.0f) && DDS::IsHDR(File));

        FString Error;
        Header.FourCC = MakeTestFourCC('Y', 'U', 'Y', '2');
        TEST_EXPECT(ReadError(MakeDDS(Header, Wide), Error) && Error.Contains(TEXT("'YUY2'")));
        Header.FourCC = 117;
        TEST_EXPECT(ReadError(MakeDDS(Header, Wide), Error) && Error.Contains(TEXT("117")));
    }

    TEST_SECTION(TEXT("DX10 formats: plain, packed, shared-exponent and paired layouts to RGBA, typeless as UNORM, video and unknown formats refused by name"));
    {
        FDDSFile      File;
        TArray64<float> Colors;

        TEST_EXPECT(ReadColors(MakeDX10(29, 1), { 255, 0, 51, 128 }, File, Colors) && File.bSRGB && IsColor(Colors, 0, 1.0f, 0.0f, 0.2f, 128 / 255.0f));
        TEST_EXPECT(DDS::GetFormatName(File).Equals(TEXT("R8G8B8A8_UNORM_SRGB")));
        TEST_EXPECT(ReadColors(MakeDX10(87, 1), { 1, 2, 3, 4 }, File, Colors) && IsColor(Colors, 0, 3 / 255.0f, 2 / 255.0f, 1 / 255.0f, 4 / 255.0f));
        TEST_EXPECT(ReadColors(MakeDX10(88, 1), { 1, 2, 3, 4 }, File, Colors) && IsColor(Colors, 0, 3 / 255.0f, 2 / 255.0f, 1 / 255.0f, 1.0f) && DDS::GetNumChannels(File) == 3);
        TEST_EXPECT(ReadColors(MakeDX10(31, 1), { 0x80, 0x7F, 0x00, 0xC1 }, File, Colors) && IsColor(Colors, 0, -1.0f, 1.0f, 0.0f, -63 / 127.0f) && DDS::IsSigned(File));
        TEST_EXPECT(ReadColors(MakeDX10(57, 1), { 0xD2, 0x04 }, File, Colors) && IsColor(Colors, 0, 1234.0f, 0.0f, 0.0f, 1.0f));
        TEST_EXPECT(ReadColors(MakeDX10(60, 1), { 51 }, File, Colors) && IsColor(Colors, 0, 0.2f, 0.0f, 0.0f, 1.0f));
        TEST_EXPECT(ReadColors(MakeDX10(65, 1), { 200 }, File, Colors) && IsColor(Colors, 0, 0.0f, 0.0f, 0.0f, 200 / 255.0f));
        TEST_EXPECT(ReadColors(MakeDX10(115, 1), { 0x3C, 0x5A }, File, Colors) && IsColor(Colors, 0, 10 / 15.0f, 3 / 15.0f, 12 / 15.0f, 5 / 15.0f));

        // R11G11B10: red 1, green 0.5 and blue 2, exponents biased by 15
        const uint32 SmallFloats = (15u << 6) | ((14u << 6) << 11) | ((16u << 5) << 22);
        TEST_EXPECT(ReadColors(MakeDX10(26, 1), TArray<uint8>(reinterpret_cast<const uint8*>(&SmallFloats), 4), File, Colors) && IsColor(Colors, 0, 1.0f, 0.5f, 2.0f, 1.0f));

        // R9G9B9E5: mantissas 256 and 128 over 2^(16 - 15 - 9)
        const uint32 Shared = 256u | (128u << 9) | (16u << 27);
        TEST_EXPECT(ReadColors(MakeDX10(67, 1), TArray<uint8>(reinterpret_cast<const uint8*>(&Shared), 4), File, Colors) && IsColor(Colors, 0, 1.0f, 0.5f, 0.0f, 1.0f));
        TEST_EXPECT(DDS::IsHDR(File));

        // XR bias: 384 is 0 and 894 is 1
        const uint32 Biased = 894u | (384u << 10) | (3u << 30);
        TEST_EXPECT(ReadColors(MakeDX10(89, 1), TArray<uint8>(reinterpret_cast<const uint8*>(&Biased), 4), File, Colors) && IsColor(Colors, 0, 1.0f, 0.0f, -384.0f / 510.0f, 1.0f));

        // Pairs share red and blue
        TEST_EXPECT(ReadColors(MakeDX10(68, 2), { 255, 0, 128, 255 }, File, Colors) && IsColor(Colors, 0, 1.0f, 0.0f, 128 / 255.0f, 1.0f) && IsColor(Colors, 1, 1.0f, 1.0f, 128 / 255.0f, 1.0f));
        TEST_EXPECT(ReadColors(MakeDX10(69, 2), { 10, 20, 30, 40 }, File, Colors) && IsColor(Colors, 0, 20 / 255.0f, 10 / 255.0f, 40 / 255.0f, 1.0f) && IsColor(Colors, 1, 20 / 255.0f, 30 / 255.0f, 40 / 255.0f, 1.0f));

        // R1 takes the highest bit first
        TEST_EXPECT(ReadColors(MakeDX10(66, 10), { 0xA0, 0x40 }, File, Colors));
        TEST_EXPECT(Colors[0] == 1.0f && Colors[4] == 0.0f && Colors[8] == 1.0f && Colors[12] == 0.0f && Colors[32] == 0.0f && Colors[36] == 1.0f);

        // BC7 decodes as BlockDecoding does, its sRGB variant flagged
        TArray<uint8> Block;
        Block.Reset(16, 0);
        Block[0] = 0x40;
        Block[1] = 0xFF;
        TEST_EXPECT(ReadColors(MakeDX10(99, 4, 4), Block, File, Colors) && File.bSRGB);
        uint8 Texels[16][4];
        BlockDecoding::DecodeBC7Block(Block.Data(), Texels);
        TEST_EXPECT(Colors.Size() == 64 && Colors[0] == Texels[0][0] / 255.0f && Colors[63] == Texels[15][3] / 255.0f);
        TEST_EXPECT(ReadColors(MakeDX10(96, 4, 4), Block, File, Colors) && DDS::IsHDR(File) && !DDS::IsSigned(File) && DDS::GetNumChannels(File) == 3);

        FString Error;
        TEST_EXPECT(ReadError(MakeDDS(MakeDX10(103, 2, 2), { 0, 0, 0, 0, 0, 0 }), Error) && Error.Contains(TEXT("NV12")));
        TEST_EXPECT(ReadError(MakeDDS(MakeDX10(250, 1), { 0 }), Error) && Error.Contains(TEXT("250")));
    }

    TEST_SECTION(TEXT("Surfaces lie where DirectXTex puts them: mips, partial blocks, cube maps, arrays, volumes and 1D; short files and partial cubes are refused"));
    {
        FString  Error;
        FDDSFile File;

        // 8x4 R8 with its four mips; a count beyond the chain is cut to it
        FDDSTestHeader Mips = MakeDX10(61, 8, 4);
        Mips.Mips = 10;
        TArray<uint8> Payload;
        Payload.Reset(43, 7);
        TArray<uint8> Bytes = MakeDDS(Mips, Payload);
        TEST_EXPECT(DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, Error) && File.NumMips == 4 && File.Surfaces.Size() == 4);
        TEST_EXPECT(File.Surfaces[1].Offset == 32 && File.Surfaces[2].Offset == 40 && File.Surfaces[3].Offset == 42 && File.Surfaces[2].Width == 2 && File.Surfaces[2].Height == 1);

        // BC1 6x5: 2 by 2 blocks, then 3x2 and 1x1 in one block each
        FDDSTestHeader Blocks = MakeDX10(71, 6, 5);
        Blocks.Mips = 3;
        Payload.Reset(48, 0);
        Bytes = MakeDDS(Blocks, Payload);
        TEST_EXPECT(DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, Error) && File.Surfaces[0].RowPitch == 16 && File.Surfaces[1].Offset == 32 && File.Surfaces[2].Offset == 40);

        // A legacy cube map, each face's mips in turn
        FDDSTestHeader Cube = MakeMasked(4, FlagLuminance, 8, 0xFF, 0, 0, 0);
        Cube.Height = 4;
        Cube.Mips   = 2;
        Cube.Caps2  = 0x200 | 0xFC00;
        Payload.Reset(6 * 20, 0);
        Bytes = MakeDDS(Cube, Payload);
        TEST_EXPECT(DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, Error) && File.bCube && DDS::GetNumLayers(File) == 6);
        TEST_EXPECT(DDS::GetSurfaceIndex(File, 1, 0) == 2 && File.Surfaces[DDS::GetSurfaceIndex(File, 5, 1)].Offset == 116);

        Cube.Caps2 = 0x200 | 0x400;
        TEST_EXPECT(ReadError(MakeDDS(Cube, Payload), Error) && Error.Contains(TEXT("six faces")));

        // Arrays of cubes count cubes in the header and faces in the layers
        FDDSTestHeader Cubes = MakeDX10(61, 2, 2);
        Cubes.Misc      = 0x4;
        Cubes.ArraySize = 2;
        Payload.Reset(12 * 4, 0);
        Bytes = MakeDDS(Cubes, Payload);
        TEST_EXPECT(DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, Error) && File.bCube && File.ArraySize == 2 && DDS::GetNumLayers(File) == 12);

        // A volume's mips each hold their depth slices, halving too
        FDDSTestHeader Volume = MakeMasked(4, FlagLuminance, 8, 0xFF, 0, 0, 0);
        Volume.Height = 4;
        Volume.Depth  = 4;
        Volume.Mips   = 3;
        Volume.Flags |= 0x800000;
        Payload.Reset(73, 0);
        Payload[16] = 255;
        Bytes = MakeDDS(Volume, Payload);
        TEST_EXPECT(DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, Error) && File.Dimension == EDDSDimension::Texture3D && File.Depth == 4);
        TEST_EXPECT(File.Surfaces.Size() == 3 && File.Surfaces[1].Offset == 64 && File.Surfaces[1].Depth == 2 && File.Surfaces[2].Offset == 72);

        TArray64<float> Colors;
        DDS::DecodeSurface(File, 0, Colors);
        TEST_EXPECT(Colors.Size() == 4 * 4 * 4 * 4 && Colors[16 * 4] == 1.0f && Colors[15 * 4] == 0.0f);

        FDDSTestHeader Line = MakeDX10(61, 5);
        Line.Dimension = 2;
        Bytes          = MakeDDS(Line, { 1, 2, 3, 4, 5 });
        TEST_EXPECT(DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, Error) && File.Dimension == EDDSDimension::Texture1D && File.Height == 1);

        Payload.Reset(63, 0);
        TEST_EXPECT(ReadError(MakeDDS(MakeDX10(61, 8, 8), Payload), Error) && Error.Contains(TEXT("1 bytes short")));
        TEST_EXPECT(ReadError({ 'D', 'D', 'S' }, Error) && !DDS::IsDDS(reinterpret_cast<const uint8*>("PNG "), 4));
    }

    TEST_END();
}
