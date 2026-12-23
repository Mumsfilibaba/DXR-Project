#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Math/Float.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatDDS/BlockDecoding.h>
#include <FormatDDS/DDS.h>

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

static bool ReadDDSFixture(const CHAR_T* Name, TArray64<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/DDS/") + Name);
    return Handle && File::ReadFile(Handle.Get(), OutBytes);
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

    return DDS::DecodeSurface(OutFile, 0, OutColors, Error);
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

// The header of BlueNoise_Vec2_128_RG.dds, R16G16_UNORM of 128 by 128, as tinyddsloader wrote it
static constexpr uint8 NoiseHeader[148] =
{
    0x44, 0x44, 0x53, 0x20, 0x7C, 0x00, 0x00, 0x00, 0x0F, 0x10, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00,
    0x80, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00,
    0x04, 0x00, 0x00, 0x00, 0x44, 0x58, 0x31, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x23, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00,
};

// A file of noise with any format and shape
static FDDSFile MakeNoiseFile(uint32 Format, EDDSDimension Dimension, int32 Width, int32 Height, int32 Depth, int32 NumMips, int32 ArraySize = 1, bool bCube = false)
{
    FDDSFile File;
    File.Format    = Format;
    File.Dimension = Dimension;
    File.Width     = Width;
    File.Height    = Height;
    File.Depth     = Depth;
    File.NumMips   = NumMips;
    File.ArraySize = ArraySize;
    File.bCube     = bCube;

    FString Error;
    DDS::LayOutSurfaces(File, Error);
    uint32 Noise = Format * 7919u + 1u;
    for (uint8& Byte : File.Data)
    {
        Noise = Noise * 1664525u + 1013904223u;
        Byte  = static_cast<uint8>(Noise >> 24);
    }

    return File;
}

static bool IsSameFile(const FDDSFile& A, const FDDSFile& B)
{
    bool bSame = A.Dimension == B.Dimension && A.Width == B.Width && A.Height == B.Height && A.Depth == B.Depth && A.NumMips == B.NumMips && A.ArraySize == B.ArraySize && A.bCube == B.bCube &&
        A.Format == B.Format && A.Masks.Kind == B.Masks.Kind && A.Masks.BitCount == B.Masks.BitCount && Memory::Memcmp(A.Masks.Masks, B.Masks.Masks, sizeof(A.Masks.Masks)) == 0 &&
        A.bSRGB == B.bSRGB && A.bNormalMap == B.bNormalMap && A.FourCC == B.FourCC && A.AlphaMode == B.AlphaMode && A.Palette == B.Palette && A.Data == B.Data && A.Surfaces.Size() == B.Surfaces.Size();

    for (int32 Index = 0; bSame && Index < A.Surfaces.Size(); ++Index)
    {
        const FDDSSurface& First  = A.Surfaces[Index];
        const FDDSSurface& Second = B.Surfaces[Index];
        bSame = First.Width == Second.Width && First.Height == Second.Height && First.Depth == Second.Depth && First.Offset == Second.Offset && First.RowPitch == Second.RowPitch &&
            First.SlicePitch == Second.SlicePitch;
    }

    return bSame;
}

static bool WriteAndRead(const FDDSFile& File, EDDSHeader Header, FDDSFile& OutRead, int64& OutHeaderBytes)
{
    TArray64<uint8> Bytes;
    FString         Error;
    if (!DDS::Write(File, Bytes, Error, Header) || !DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), OutRead, Error))
    {
        return false;
    }

    OutHeaderBytes = Bytes.Size() - File.Data.Size();
    return true;
}

// Whether a written header's numbers are those given, at the offsets of its flags, its pitch or size, and its two capabilities
static bool HasHeader(const FDDSFile& File, EDDSHeader Header, uint32 Flags, uint32 PitchOrSize, uint32 Caps, uint32 Caps2)
{
    TArray64<uint8> Bytes;
    FString         Error;
    if (!DDS::Write(File, Bytes, Error, Header))
    {
        return false;
    }

    const uint32 Expected[][2] = { { 8, Flags }, { 20, PitchOrSize }, { 108, Caps }, { 112, Caps2 } };
    for (const uint32 (&Number)[2] : Expected)
    {
        if (Memory::Memcmp(Bytes.Data() + Number[0], &Number[1], sizeof(uint32)) != 0)
        {
            return false;
        }
    }

    return true;
}

static bool WriteError(const FDDSFile& File, EDDSHeader Header, const CHAR_T* Expected)
{
    TArray64<uint8> Bytes;
    FString         Error;
    return !DDS::Write(File, Bytes, Error, Header) && Bytes.IsEmpty() && Error.Contains(Expected);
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

        // Q8W8V8U8's fourth channel is signed too and has no flag for alpha; A2W10V10U10's of two bits isn't signed
        TEST_EXPECT(ReadColors(MakeMasked(1, FlagBumpDuDv, 32, 0xFF, 0xFF00, 0xFF0000, 0xFF000000), { 0x7F, 0x81, 0x00, 0x81 }, File, Colors) && IsColor(Colors, 0, 1.0f, -1.0f, 0.0f, -1.0f));
        TEST_EXPECT(ReadColors(MakeMasked(1, FlagBumpDuDv, 32, 0x3FF00000, 0xFFC00, 0x3FF, 0xC0000000), { 0x01, 0x02, 0xF0, 0xDF }, File, Colors) && IsColor(Colors, 0, 1.0f, 0.0f, -1.0f, 1.0f));
        TEST_EXPECT(DDS::IsSigned(File));

        // D3DX's R32F names its whole pixel red
        const float   Value = 2.5f;
        TArray<uint8> Float(reinterpret_cast<const uint8*>(&Value), 4);
        TEST_EXPECT(ReadColors(MakeMasked(1, FlagRGB, 32, 0xFFFFFFFF, 0, 0, 0), Float, File, Colors) && File.Format == 41 && Colors.Size() == 4 && Colors[0] == 2.5f && DDS::IsHDR(File));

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
        TEST_EXPECT(ReadColors(MakeDX10(66, 10), { 0xA0, 0x40 }, File, Colors) && Colors.Size() == 40);
        TEST_EXPECT(Colors.Size() == 40 && Colors[0] == 1.0f && Colors[4] == 0.0f && Colors[8] == 1.0f && Colors[12] == 0.0f && Colors[32] == 0.0f && Colors[36] == 1.0f);

        // BC7 decodes as BlockDecoding does, its sRGB variant flagged
        TArray<uint8> Block;
        Block.Reset(16, 0);
        Block[0] = 0x40;
        Block[1] = 0xFF;
        TEST_EXPECT(ReadColors(MakeDX10(99, 4, 4), Block, File, Colors) && File.bSRGB);
        uint8 Texels[16][4];
        BlockDecoding::DecodeBC7Block(Block.Data(), Texels);
        TEST_EXPECT(Colors.Size() == 64 && IsWithinUlp(Colors[0], Texels[0][0] / 255.0f) && IsWithinUlp(Colors[63], Texels[15][3] / 255.0f));
        TEST_EXPECT(ReadColors(MakeDX10(96, 4, 4), Block, File, Colors) && DDS::IsHDR(File) && !DDS::IsSigned(File) && DDS::GetNumChannels(File) == 3);

        FString Error;
        TEST_EXPECT(ReadError(MakeDDS(MakeDX10(103, 2, 2), { 0, 0, 0, 0, 0, 0 }), Error) && Error.Contains(TEXT("NV12")));
        TEST_EXPECT(ReadError(MakeDDS(MakeDX10(250, 1), { 0 }), Error) && Error.Contains(TEXT("250")));
    }

    TEST_SECTION(TEXT("Blocks of random bits in every mode BC7 and BC6H have decode to what OpenImageIO makes of them"));
    {
        TArray64<uint8> Bytes;
        TArray64<uint8> Wanted;
        TArray64<float> Colors;
        FDDSFile        File;
        FString         Error;
        TEST_CHECK(ReadDDSFixture(TEXT("bc7.dds"), Bytes) && ReadDDSFixture(TEXT("bc7.bin"), Wanted) && DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, Error) && DDS::DecodeSurface(File, 0, Colors, Error));
        TEST_CHECK(File.Width == 64 && File.Height == 8 * 4 && Colors.Size() == Wanted.Size() && Wanted.Size() == 64 * 32 * 4);
        int32 NumDifferent = 0;
        for (int64 Index = 0; Index < Colors.Size(); ++Index)
        {
            NumDifferent += IsWithinUlp(Colors[Index], Wanted[Index] / 255.0f) ? 0 : 1;
        }

        TEST_EXPECT(NumDifferent == 0);

        // Halves of red, green and blue, compared by their bits
        for (const CHAR_T* Name : { TEXT("bc6h_u"), TEXT("bc6h_s") })
        {
            TEST_CHECK(ReadDDSFixture(*(FString(Name) + TEXT(".dds")), Bytes) && ReadDDSFixture(*(FString(Name) + TEXT(".bin")), Wanted) && DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, Error) &&
                       DDS::DecodeSurface(File, 0, Colors, Error));
            TEST_CHECK(File.Width == 64 && File.Height == 14 * 4 && Colors.Size() == 64 * 56 * 4 && Wanted.Size() == 64 * 56 * 3 * 2);
            NumDifferent = 0;
            for (int64 Texel = 0; Texel < Colors.Size() / 4; ++Texel)
            {
                for (int32 Channel = 0; Channel < 3; ++Channel)
                {
                    uint16 Half = 0;
                    Memory::Memcpy(&Half, &Wanted[(Texel * 3 + Channel) * 2], sizeof(Half));
                    NumDifferent += FFloat16(Colors[Texel * 4 + Channel]).Encoded == Half ? 0 : 1;
                }
            }

            if (NumDifferent > 0)
            {
                LOG_ERROR("%s: %d of %lld values differ from OpenImageIO's", Name, NumDifferent, static_cast<int64>(Colors.Size() / 4 * 3));
            }

            TEST_EXPECT(NumDifferent == 0);
        }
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
        TEST_EXPECT(DDS::DecodeSurface(File, 0, Colors, Error) && Colors.Size() == 4 * 4 * 4 * 4 && Colors[16 * 4] == 1.0f && Colors[15 * 4] == 0.0f);

        FDDSTestHeader Line = MakeDX10(61, 5);
        Line.Dimension = 2;
        Bytes          = MakeDDS(Line, { 1, 2, 3, 4, 5 });
        TEST_EXPECT(DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, Error) && File.Dimension == EDDSDimension::Texture1D && File.Height == 1);

        Payload.Reset(63, 0);
        TEST_EXPECT(ReadError(MakeDDS(MakeDX10(61, 8, 8), Payload), Error) && Error.Contains(TEXT("1 bytes short")));

        // What's missing is counted to the end of the last mip of the last layer: 85 bytes a layer here
        FDDSTestHeader Short = MakeDX10(61, 8, 8);
        Short.Mips = 4;
        Payload.Reset(60, 0);
        TEST_EXPECT(ReadError(MakeDDS(Short, Payload), Error) && Error.Contains(TEXT(" 25 bytes short")));
        Short.ArraySize = 3;
        TEST_EXPECT(ReadError(MakeDDS(Short, Payload), Error) && Error.Contains(TEXT(" 195 bytes short")));
        Payload.Reset(200, 0);
        TEST_EXPECT(ReadError(MakeDDS(Short, Payload), Error) && Error.Contains(TEXT(" 55 bytes short")));
        Short.ArraySize = 1;
        Short.Misc      = 0x4;
        TEST_EXPECT(ReadError(MakeDDS(Short, Payload), Error) && Error.Contains(TEXT(" 310 bytes short")));
        TEST_EXPECT(ReadError({ 'D', 'D', 'S' }, Error) && !DDS::IsDDS(reinterpret_cast<const uint8*>("PNG "), 4));
    }

    TEST_SECTION(TEXT("Every DXGI format written with the DX10 header reads back as the same file, and with the legacy one where it can say it as the same colours"));
    {
        int32 NumFormats = 0;
        int32 NumLegacy  = 0;
        for (uint32 Format = 1; Format < 200; ++Format)
        {
            if (Format > 99 && Format != 115 && Format != 191)
            {
                continue;
            }

            ++NumFormats;
            FDDSFile File = MakeNoiseFile(Format, EDDSDimension::Texture2D, 7, 5, 1, 3);
            File.bSRGB    = DDS::GetFormatName(File).EndsWith(TEXT("_SRGB"));
            FDDSFile Read;
            int64    HeaderBytes = 0;
            TEST_EXPECT(WriteAndRead(File, EDDSHeader::DX10, Read, HeaderBytes) && HeaderBytes == 148 && IsSameFile(File, Read));

            TEST_EXPECT(WriteAndRead(File, EDDSHeader::LegacyWherePossible, Read, HeaderBytes) && (HeaderBytes == 148 || HeaderBytes == 128) && Read.Data == File.Data && Read.bSRGB == File.bSRGB);
            NumLegacy += HeaderBytes == 128 ? 1 : 0;
            for (int32 Surface = 0; Surface < 3; ++Surface)
            {
                TArray64<float> Colors;
                TArray64<float> ReadBack;
                FString         Error;
                TEST_EXPECT(DDS::DecodeSurface(File, Surface, Colors, Error) && DDS::DecodeSurface(Read, Surface, ReadBack, Error));
                TEST_EXPECT(Colors.Size() == ReadBack.Size() && Memory::Memcmp(Colors.Data(), ReadBack.Data(), static_cast<uint64>(Colors.Size()) * sizeof(float)) == 0);
            }
        }

        TEST_EXPECT(NumFormats == 101 && NumLegacy == 25);
    }

    TEST_SECTION(TEXT("Every shape written reads back: mips, arrays, cube maps, their arrays, volumes and 1D, and the alpha modes"));
    {
        const FDDSFile Files[] =
        {
            MakeNoiseFile(28, EDDSDimension::Texture2D, 1, 1, 1, 1),
            MakeNoiseFile(71, EDDSDimension::Texture2D, 13, 6, 1, 4, 3),
            MakeNoiseFile(98, EDDSDimension::Texture2D, 16, 16, 1, 5, 1, true),
            MakeNoiseFile(10, EDDSDimension::Texture2D, 4, 4, 1, 2, 2, true),
            MakeNoiseFile(61, EDDSDimension::Texture3D, 5, 9, 7, 4),
            MakeNoiseFile(77, EDDSDimension::Texture3D, 9, 5, 3, 2),
            MakeNoiseFile(41, EDDSDimension::Texture1D, 33, 1, 1, 6),
            MakeNoiseFile(56, EDDSDimension::Texture1D, 8, 1, 1, 1, 5),
        };

        for (const FDDSFile& File : Files)
        {
            for (const EDDSHeader Header : { EDDSHeader::DX10, EDDSHeader::LegacyWherePossible })
            {
                FDDSFile Read;
                int64    HeaderBytes = 0;
                TEST_EXPECT(WriteAndRead(File, Header, Read, HeaderBytes) && Read.Dimension == File.Dimension && Read.bCube == File.bCube && Read.ArraySize == File.ArraySize);
                TEST_EXPECT(Read.Depth == File.Depth && Read.NumMips == File.NumMips && Read.Data == File.Data && (Header != EDDSHeader::DX10 || IsSameFile(File, Read)));
            }
        }

        for (const EDDSAlphaMode Mode : { EDDSAlphaMode::Straight, EDDSAlphaMode::Premultiplied, EDDSAlphaMode::Opaque, EDDSAlphaMode::Custom })
        {
            FDDSFile File = MakeNoiseFile(77, EDDSDimension::Texture2D, 4, 4, 1, 1);
            File.AlphaMode = Mode;
            FDDSFile Read;
            int64    HeaderBytes = 0;
            TEST_EXPECT(WriteAndRead(File, EDDSHeader::DX10, Read, HeaderBytes) && IsSameFile(File, Read));

            // DXT4 says premultiplied; no legacy format says the others
            TEST_EXPECT(WriteAndRead(File, EDDSHeader::LegacyWherePossible, Read, HeaderBytes) && Read.AlphaMode == Mode);
            TEST_EXPECT(HeaderBytes == (Mode == EDDSAlphaMode::Premultiplied ? 128 : 148));
        }
    }

    TEST_SECTION(TEXT("A legacy file written again reads back as itself: masks of every kind, palettes, FourCCs, and NVIDIA's sRGB and normal map marks"));
    {
        TArray<uint8> Payload;
        for (int32 Index = 0; Index < 1024 + 64; ++Index)
        {
            Payload.Add(static_cast<uint8>(Index * 37 + Index / 5));
        }

        TArray<FDDSTestHeader> Headers =
        {
            MakeMasked(3, FlagRGB, 24, 0xFF0000, 0xFF00, 0xFF, 0),
            MakeMasked(3, FlagRGBA, 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000),
            MakeMasked(3, FlagRGBA, 32, 0x3FF00000, 0xFFC00, 0x3FF, 0xC0000000),
            MakeMasked(3, FlagRGBA, 32, 0x3FF, 0xFFC00, 0x3FF00000, 0xC0000000),
            MakeMasked(3, FlagRGBA, 16, 0x7C00, 0x3E0, 0x1F, 0x8000),
            MakeMasked(3, FlagLuminance, 8, 0xFF, 0, 0, 0),
            MakeMasked(3, FlagLuminance | 1, 16, 0xFF, 0, 0, 0xFF00),
            MakeMasked(3, FlagAlpha, 8, 0, 0, 0, 0xFF),
            MakeMasked(3, FlagBumpDuDv, 16, 0xFF, 0xFF00, 0, 0),
            MakeMasked(3, FlagBumpDuDv, 32, 0xFF, 0xFF00, 0xFF0000, 0xFF000000),
            MakeMasked(3, FlagBumpDuDv, 32, 0x3FF00000, 0xFFC00, 0x3FF, 0xC0000000),
            MakeMasked(3, 0x40000, 32, 0xFF, 0xFF00, 0xFF0000, 0),
            MakeMasked(3, FlagPalette, 8, 0, 0, 0, 0),
            MakeMasked(3, FlagPalette | 1, 16, 0, 0, 0, 0xFF00),
        };

        for (const uint32 FourCC : { MakeTestFourCC('D', 'X', 'T', '1'), MakeTestFourCC('D', 'X', 'T', '2'), MakeTestFourCC('D', 'X', 'T', '4'), MakeTestFourCC('x', 'G', 'x', 'R'),
                                     MakeTestFourCC('A', '2', 'X', 'Y'), MakeTestFourCC('B', 'C', '7', 'L'), 113u })
        {
            FDDSTestHeader Header;
            Header.Width      = 3;
            Header.PixelFlags = FlagFourCC;
            Header.FourCC     = FourCC;
            Headers.Add(Header);
        }

        FDDSTestHeader Marked = MakeMasked(3, FlagRGBA | 0xC0000000, 32, 0xFF, 0xFF00, 0xFF0000, 0xFF000000);
        Marked.Reserved9 = MakeTestFourCC('N', 'V', 'T', 'T');
        Headers.Add(Marked);
        for (const FDDSTestHeader& Header : Headers)
        {
            const TArray<uint8> Bytes = MakeDDS(Header, Payload);
            FDDSFile            File;
            FDDSFile            Read;
            FString             Error;
            int64               HeaderBytes = 0;
            TEST_EXPECT(DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, Error));
            TEST_EXPECT(WriteAndRead(File, EDDSHeader::LegacyWherePossible, Read, HeaderBytes) && IsSameFile(File, Read));
            TEST_EXPECT(HeaderBytes == (File.Palette.IsEmpty() ? 128 : 128 + 1024));

            // The pixel format is the one it was read from, its flags too, which our reader doesn't need all of
            TArray64<uint8> Written;
            TEST_EXPECT(DDS::Write(File, Written, Error, EDDSHeader::LegacyWherePossible) && Memory::Memcmp(Written.Data() + 76, Bytes.Data() + 76, 32) == 0);
        }

        // The sRGB mark becomes an sRGB format in a DX10 header, for a format with one
        FDDSFile File = MakeNoiseFile(71, EDDSDimension::Texture2D, 4, 4, 1, 1);
        File.bSRGB = true;
        FDDSFile Read;
        int64    HeaderBytes = 0;
        TEST_EXPECT(WriteAndRead(File, EDDSHeader::DX10, Read, HeaderBytes) && Read.Format == 72 && Read.bSRGB);

        // Nothing but the FourCC says a DXT5's channels are swapped, so it's written whichever header is asked for, and never lost
        FDDSFile Swizzled = MakeNoiseFile(77, EDDSDimension::Texture2D, 8, 4, 1, 2);
        Swizzled.FourCC = MakeTestFourCC('x', 'G', 'x', 'R');
        TEST_EXPECT(WriteAndRead(Swizzled, EDDSHeader::DX10, Read, HeaderBytes) && HeaderBytes == 128 && IsSameFile(Swizzled, Read));
        Swizzled.AlphaMode = EDDSAlphaMode::Straight;
        TEST_EXPECT(WriteError(Swizzled, EDDSHeader::DX10, TEXT("swizzled")) && WriteError(Swizzled, EDDSHeader::LegacyWherePossible, TEXT("swizzled")));
        Swizzled = MakeNoiseFile(77, EDDSDimension::Texture2D, 8, 4, 1, 1, 2);
        Swizzled.FourCC = MakeTestFourCC('x', 'G', 'x', 'R');
        TEST_EXPECT(WriteError(Swizzled, EDDSHeader::DX10, TEXT("swizzled")));
        TEST_EXPECT(WriteAndRead(File, EDDSHeader::LegacyWherePossible, Read, HeaderBytes) && Read.Format == 71 && Read.bSRGB && HeaderBytes == 128);
        File.Format = 80;
        TEST_EXPECT(WriteError(File, EDDSHeader::DX10, TEXT("no sRGB format")));
    }

    TEST_SECTION(TEXT("The header is the one tinyddsloader wrote, rows longer than their pixels are packed, and what a DDS can't hold is refused"));
    {
        const FDDSFile  Noise = MakeNoiseFile(35, EDDSDimension::Texture2D, 128, 128, 1, 1);
        TArray64<uint8> Bytes;
        FString         Error;
        TEST_EXPECT(DDS::Write(Noise, Bytes, Error) && Bytes.Size() == 148 + 128 * 128 * 4 && Memory::Memcmp(Bytes.Data(), NoiseHeader, sizeof(NoiseHeader)) == 0);

        // Blocks give the largest mip's size and the rest a row's; mips, layers and volumes are named among the capabilities
        for (const EDDSHeader Header : { EDDSHeader::DX10, EDDSHeader::LegacyWherePossible })
        {
            TEST_EXPECT(HasHeader(MakeNoiseFile(77, EDDSDimension::Texture2D, 30, 18, 1, 1), Header, 0x81007, 8 * 5 * 16, 0x1000, 0));
            TEST_EXPECT(HasHeader(MakeNoiseFile(71, EDDSDimension::Texture2D, 32, 16, 1, 3), Header, 0xA1007, 8 * 4 * 8, 0x401008, 0));
            TEST_EXPECT(HasHeader(MakeNoiseFile(28, EDDSDimension::Texture2D, 8, 8, 1, 1, 1, true), Header, 0x100F, 32, 0x1008, 0xFE00));
            TEST_EXPECT(HasHeader(MakeNoiseFile(28, EDDSDimension::Texture3D, 5, 6, 7, 1), Header, 0x80100F, 20, 0x1008, 0x200000));
        }

        // The same volume with 5 bytes after each row and a row after each slice
        const FDDSFile Packed = MakeNoiseFile(49, EDDSDimension::Texture3D, 5, 3, 2, 2);
        FDDSFile       Padded = Packed;
        Padded.Data.Clear();
        for (int32 Index = 0; Index < 2; ++Index)
        {
            const FDDSSurface& From = Packed.Surfaces[Index];
            FDDSSurface&       To   = Padded.Surfaces[Index];
            To.Offset     = Padded.Data.Size();
            To.RowPitch   = From.RowPitch + 5;
            To.SlicePitch = To.RowPitch * (From.Height + 1);
            for (int32 Row = 0; Row < From.Depth * (From.Height + 1); ++Row)
            {
                const int32 Slice = Row / (From.Height + 1);
                const int32 Y     = Row % (From.Height + 1);
                for (int64 Byte = 0; Byte < To.RowPitch; ++Byte)
                {
                    Padded.Data.Add(Byte < From.RowPitch && Y < From.Height ? Packed.Data[From.Offset + From.SlicePitch * Slice + From.RowPitch * Y + Byte] : uint8(0xCD));
                }
            }
        }

        TArray64<uint8> PackedBytes;
        TEST_EXPECT(DDS::Write(Packed, PackedBytes, Error) && DDS::Write(Padded, Bytes, Error) && Bytes == PackedBytes);

        // Its last slice's last row may end where its pixels do
        Padded.Data.Resize(Padded.Data.Size() - (Padded.Surfaces[1].RowPitch + 5));
        TEST_EXPECT(DDS::Write(Padded, Bytes, Error) && Bytes == PackedBytes);
        Padded.Data.Resize(Padded.Data.Size() - 1);
        TEST_EXPECT(WriteError(Padded, EDDSHeader::DX10, TEXT("whole within its data")));

        const auto Changed = [&Packed](auto Change)
        {
            FDDSFile File = Packed;
            Change(File);
            return File;
        };

        TEST_EXPECT(WriteError(Changed([](FDDSFile& File) { File.Format = 103; }), EDDSHeader::DX10, TEXT("NV12")));
        TEST_EXPECT(WriteError(Changed([](FDDSFile& File) { File.Format = 250; }), EDDSHeader::DX10, TEXT("250")));
        TEST_EXPECT(WriteError(Changed([](FDDSFile& File) { File.Format = 0; }), EDDSHeader::DX10, TEXT("8, 16, 24 or 32 bits")));
        TEST_EXPECT(WriteError(Changed([](FDDSFile& File) { File.Width = 0; }), EDDSHeader::DX10, TEXT("0 x 3 x 2")));
        TEST_EXPECT(WriteError(Changed([](FDDSFile& File) { File.NumMips = 4; }), EDDSHeader::DX10, TEXT("4 mips, 1 items isn't a texture")));
        TEST_EXPECT(WriteError(Changed([](FDDSFile& File) { File.ArraySize = 2; }), EDDSHeader::DX10, TEXT("2 items")));
        TEST_EXPECT(WriteError(Changed([](FDDSFile& File) { File.Dimension = EDDSDimension::Texture2D; }), EDDSHeader::DX10, TEXT("isn't a texture")));
        TEST_EXPECT(WriteError(Changed([](FDDSFile& File) { File.Dimension = EDDSDimension::Texture1D; }), EDDSHeader::DX10, TEXT("isn't a texture")));
        TEST_EXPECT(WriteError(Changed([](FDDSFile& File) { File.Surfaces.Pop(); }), EDDSHeader::DX10, TEXT("its 1 surfaces")));
        TEST_EXPECT(WriteError(Changed([](FDDSFile& File) { File.Surfaces[0].RowPitch = 9; }), EDDSHeader::DX10, TEXT("whole within")));
        TEST_EXPECT(WriteError(Changed([](FDDSFile& File) { File.Surfaces[1].Width = 3; }), EDDSHeader::DX10, TEXT("whole within")));

        FDDSFile Tall = MakeNoiseFile(28, EDDSDimension::Texture2D, 4, 3, 1, 1);
        Tall.Dimension = EDDSDimension::Texture1D;
        TEST_EXPECT(WriteError(Tall, EDDSHeader::DX10, TEXT("4 x 3 x 1 with 1 mips, 1 items isn't a texture")));

        FDDSFile Masked;
        Masked.Width     = 2;
        Masked.Height    = 2;
        Masked.ArraySize = 2;
        Masked.Masks     = { EDDSMaskKind::Luminance, 8, { 0xFF, 0, 0, 0 } };
        TEST_EXPECT(DDS::LayOutSurfaces(Masked, Error) && Masked.Data.Size() == 8 && WriteError(Masked, EDDSHeader::DX10, TEXT("legacy 8-bit luminance")));
        Masked.ArraySize  = 1;
        Masked.AlphaMode  = EDDSAlphaMode::Premultiplied;
        TEST_EXPECT(DDS::LayOutSurfaces(Masked, Error) && WriteError(Masked, EDDSHeader::LegacyWherePossible, TEXT("have an alpha mode")));
        Masked.AlphaMode  = EDDSAlphaMode::Unknown;
        Masked.Masks.Kind = EDDSMaskKind::Palette;
        TEST_EXPECT(!DDS::LayOutSurfaces(Masked, Error) && Error.Contains(TEXT("256 entries, not 0")) && Masked.Surfaces.IsEmpty());
    }

    TEST_END();
}
