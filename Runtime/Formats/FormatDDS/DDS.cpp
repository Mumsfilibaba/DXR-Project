#include "Core/Filesystem/File.h"
#include "Core/Image/ImageMemory.h"
#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/BinaryReader.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Templates/NumericLimits.h"
#include "FormatDDS/BlockDecoding.h"
#include "FormatDDS/DDS.h"

#include <bit>
#include <cmath>

// The layout and legacy formats follow DirectXTex's DDS reader (MIT, Copyright Microsoft Corporation, see LICENSE-DirectXTex.md):
// DirectXTexDDS.cpp and DDS.h

static constexpr uint32 DDSMagic           = 0x20534444;
static constexpr uint32 HeaderSize         = 124;
static constexpr uint32 PixelFormatSize    = 32;
static constexpr uint32 DX10HeaderSize     = 20;
static constexpr uint32 PaletteEntries     = 256;
static constexpr int32  MaxSide            = 65536;
static constexpr int32  MaxArraySize       = 65536;
static constexpr uint32 HeaderFlagTexture  = 0x00001007;
static constexpr uint32 HeaderFlagPitch    = 0x00000008;
static constexpr uint32 HeaderFlagMips     = 0x00020000;
static constexpr uint32 HeaderFlagLinear   = 0x00080000;
static constexpr uint32 HeaderFlagDepth    = 0x00800000;
static constexpr uint32 PixelAlphaPixels   = 0x00000001;
static constexpr uint32 PixelAlpha         = 0x00000002;
static constexpr uint32 PixelFourCC        = 0x00000004;
static constexpr uint32 PixelPalette8      = 0x00000020;
static constexpr uint32 PixelRGB           = 0x00000040;
static constexpr uint32 PixelLuminance     = 0x00020000;
static constexpr uint32 PixelBumpLuminance = 0x00040000;
static constexpr uint32 PixelBumpDuDv      = 0x00080000;
static constexpr uint32 PixelNVTTFlags     = 0xC0000000;
static constexpr uint32 PixelNVTTSRGB      = 0x40000000;
static constexpr uint32 PixelNVTTNormal    = 0x80000000;
static constexpr uint32 CapsComplex        = 0x00000008;
static constexpr uint32 CapsTexture        = 0x00001000;
static constexpr uint32 CapsMips           = 0x00400000;
static constexpr uint32 Caps2Cube          = 0x00000200;
static constexpr uint32 Caps2AllFaces      = 0x0000FC00;
static constexpr uint32 Caps2Volume        = 0x00200000;
static constexpr uint32 MiscTextureCube    = 0x4;
static constexpr uint32 AlphaModeMask      = 0x7;
static constexpr int32  NumCubeFaces       = 6;

static constexpr uint32 MakeFourCC(char A, char B, char C, char D)
{
    return uint32(uint8(A)) | (uint32(uint8(B)) << 8) | (uint32(uint8(C)) << 16) | (uint32(uint8(D)) << 24);
}

enum class EDDSChannelType : uint8
{
    None,
    UNorm,
    SNorm,
    UInt,
    SInt,
    Float,
};

// Where a channel lies in a pixel's little-endian bits
struct FDDSChannelBits
{
    uint8           Offset = 0;
    uint8           Bits   = 0;
    EDDSChannelType Type   = EDDSChannelType::None;
};

enum class EDDSLayout : uint8
{
    /** @brief Each channel at its bits in a pixel */
    Plain,

    /** @brief BC1 to BC7, Size bytes a 4x4 block */
    Block,

    /** @brief R9G9B9E5: three 9-bit mantissas and a shared exponent */
    SharedExponent,

    /** @brief R11G11B10: unsigned floats with 5-bit exponents */
    PackedFloat,

    /** @brief R10G10B10_XR_BIAS_A2: colour biased by 384 over 510 */
    BiasedXR,

    /** @brief R8G8_B8G8 and G8R8_G8B8: two pixels sharing red and blue in four bytes */
    Pairs,

    /** @brief R1: eight pixels a byte, the highest bit first */
    Bit,
};

struct FDDSFormatInfo
{
    uint32          Format = 0;
    const CHAR_T*   Name   = nullptr;
    EDDSLayout      Layout = EDDSLayout::Plain;

    /** @brief Bits a pixel, or bytes a block */
    uint8           Size = 0;
    FDDSChannelBits Channels[4];
    bool            bSRGB = false;
};

static constexpr FDDSChannelBits UNormBits(uint8 Offset, uint8 Bits)
{
    return { Offset, Bits, EDDSChannelType::UNorm };
}

static constexpr FDDSChannelBits SNormBits(uint8 Offset, uint8 Bits)
{
    return { Offset, Bits, EDDSChannelType::SNorm };
}

static constexpr FDDSChannelBits UIntBits(uint8 Offset, uint8 Bits)
{
    return { Offset, Bits, EDDSChannelType::UInt };
}

static constexpr FDDSChannelBits SIntBits(uint8 Offset, uint8 Bits)
{
    return { Offset, Bits, EDDSChannelType::SInt };
}

static constexpr FDDSChannelBits FloatBits(uint8 Offset, uint8 Bits)
{
    return { Offset, Bits, EDDSChannelType::Float };
}

static constexpr FDDSChannelBits NoBits = {};

// Every DXGI format a texture can have; a typeless one reads as its UNORM, or FLOAT for 32-bit channels, variant
static constexpr FDDSFormatInfo FormatInfos[] =
{
    { 1,   TEXT("R32G32B32A32_TYPELESS"),      EDDSLayout::Plain, 128, { FloatBits(0, 32), FloatBits(32, 32), FloatBits(64, 32), FloatBits(96, 32) } },
    { 2,   TEXT("R32G32B32A32_FLOAT"),         EDDSLayout::Plain, 128, { FloatBits(0, 32), FloatBits(32, 32), FloatBits(64, 32), FloatBits(96, 32) } },
    { 3,   TEXT("R32G32B32A32_UINT"),          EDDSLayout::Plain, 128, { UIntBits(0, 32), UIntBits(32, 32), UIntBits(64, 32), UIntBits(96, 32) } },
    { 4,   TEXT("R32G32B32A32_SINT"),          EDDSLayout::Plain, 128, { SIntBits(0, 32), SIntBits(32, 32), SIntBits(64, 32), SIntBits(96, 32) } },
    { 5,   TEXT("R32G32B32_TYPELESS"),         EDDSLayout::Plain, 96,  { FloatBits(0, 32), FloatBits(32, 32), FloatBits(64, 32), NoBits } },
    { 6,   TEXT("R32G32B32_FLOAT"),            EDDSLayout::Plain, 96,  { FloatBits(0, 32), FloatBits(32, 32), FloatBits(64, 32), NoBits } },
    { 7,   TEXT("R32G32B32_UINT"),             EDDSLayout::Plain, 96,  { UIntBits(0, 32), UIntBits(32, 32), UIntBits(64, 32), NoBits } },
    { 8,   TEXT("R32G32B32_SINT"),             EDDSLayout::Plain, 96,  { SIntBits(0, 32), SIntBits(32, 32), SIntBits(64, 32), NoBits } },
    { 9,   TEXT("R16G16B16A16_TYPELESS"),      EDDSLayout::Plain, 64,  { UNormBits(0, 16), UNormBits(16, 16), UNormBits(32, 16), UNormBits(48, 16) } },
    { 10,  TEXT("R16G16B16A16_FLOAT"),         EDDSLayout::Plain, 64,  { FloatBits(0, 16), FloatBits(16, 16), FloatBits(32, 16), FloatBits(48, 16) } },
    { 11,  TEXT("R16G16B16A16_UNORM"),         EDDSLayout::Plain, 64,  { UNormBits(0, 16), UNormBits(16, 16), UNormBits(32, 16), UNormBits(48, 16) } },
    { 12,  TEXT("R16G16B16A16_UINT"),          EDDSLayout::Plain, 64,  { UIntBits(0, 16), UIntBits(16, 16), UIntBits(32, 16), UIntBits(48, 16) } },
    { 13,  TEXT("R16G16B16A16_SNORM"),         EDDSLayout::Plain, 64,  { SNormBits(0, 16), SNormBits(16, 16), SNormBits(32, 16), SNormBits(48, 16) } },
    { 14,  TEXT("R16G16B16A16_SINT"),          EDDSLayout::Plain, 64,  { SIntBits(0, 16), SIntBits(16, 16), SIntBits(32, 16), SIntBits(48, 16) } },
    { 15,  TEXT("R32G32_TYPELESS"),            EDDSLayout::Plain, 64,  { FloatBits(0, 32), FloatBits(32, 32), NoBits, NoBits } },
    { 16,  TEXT("R32G32_FLOAT"),               EDDSLayout::Plain, 64,  { FloatBits(0, 32), FloatBits(32, 32), NoBits, NoBits } },
    { 17,  TEXT("R32G32_UINT"),                EDDSLayout::Plain, 64,  { UIntBits(0, 32), UIntBits(32, 32), NoBits, NoBits } },
    { 18,  TEXT("R32G32_SINT"),                EDDSLayout::Plain, 64,  { SIntBits(0, 32), SIntBits(32, 32), NoBits, NoBits } },
    { 19,  TEXT("R32G8X24_TYPELESS"),          EDDSLayout::Plain, 64,  { FloatBits(0, 32), UIntBits(32, 8), NoBits, NoBits } },
    { 20,  TEXT("D32_FLOAT_S8X24_UINT"),       EDDSLayout::Plain, 64,  { FloatBits(0, 32), UIntBits(32, 8), NoBits, NoBits } },
    { 21,  TEXT("R32_FLOAT_X8X24_TYPELESS"),   EDDSLayout::Plain, 64,  { FloatBits(0, 32), NoBits, NoBits, NoBits } },
    { 22,  TEXT("X32_TYPELESS_G8X24_UINT"),    EDDSLayout::Plain, 64,  { NoBits, UIntBits(32, 8), NoBits, NoBits } },
    { 23,  TEXT("R10G10B10A2_TYPELESS"),       EDDSLayout::Plain, 32,  { UNormBits(0, 10), UNormBits(10, 10), UNormBits(20, 10), UNormBits(30, 2) } },
    { 24,  TEXT("R10G10B10A2_UNORM"),          EDDSLayout::Plain, 32,  { UNormBits(0, 10), UNormBits(10, 10), UNormBits(20, 10), UNormBits(30, 2) } },
    { 25,  TEXT("R10G10B10A2_UINT"),           EDDSLayout::Plain, 32,  { UIntBits(0, 10), UIntBits(10, 10), UIntBits(20, 10), UIntBits(30, 2) } },
    { 26,  TEXT("R11G11B10_FLOAT"),            EDDSLayout::PackedFloat, 32, { FloatBits(0, 11), FloatBits(11, 11), FloatBits(22, 10), NoBits } },
    { 27,  TEXT("R8G8B8A8_TYPELESS"),          EDDSLayout::Plain, 32,  { UNormBits(0, 8), UNormBits(8, 8), UNormBits(16, 8), UNormBits(24, 8) } },
    { 28,  TEXT("R8G8B8A8_UNORM"),             EDDSLayout::Plain, 32,  { UNormBits(0, 8), UNormBits(8, 8), UNormBits(16, 8), UNormBits(24, 8) } },
    { 29,  TEXT("R8G8B8A8_UNORM_SRGB"),        EDDSLayout::Plain, 32,  { UNormBits(0, 8), UNormBits(8, 8), UNormBits(16, 8), UNormBits(24, 8) }, true },
    { 30,  TEXT("R8G8B8A8_UINT"),              EDDSLayout::Plain, 32,  { UIntBits(0, 8), UIntBits(8, 8), UIntBits(16, 8), UIntBits(24, 8) } },
    { 31,  TEXT("R8G8B8A8_SNORM"),             EDDSLayout::Plain, 32,  { SNormBits(0, 8), SNormBits(8, 8), SNormBits(16, 8), SNormBits(24, 8) } },
    { 32,  TEXT("R8G8B8A8_SINT"),              EDDSLayout::Plain, 32,  { SIntBits(0, 8), SIntBits(8, 8), SIntBits(16, 8), SIntBits(24, 8) } },
    { 33,  TEXT("R16G16_TYPELESS"),            EDDSLayout::Plain, 32,  { UNormBits(0, 16), UNormBits(16, 16), NoBits, NoBits } },
    { 34,  TEXT("R16G16_FLOAT"),               EDDSLayout::Plain, 32,  { FloatBits(0, 16), FloatBits(16, 16), NoBits, NoBits } },
    { 35,  TEXT("R16G16_UNORM"),               EDDSLayout::Plain, 32,  { UNormBits(0, 16), UNormBits(16, 16), NoBits, NoBits } },
    { 36,  TEXT("R16G16_UINT"),                EDDSLayout::Plain, 32,  { UIntBits(0, 16), UIntBits(16, 16), NoBits, NoBits } },
    { 37,  TEXT("R16G16_SNORM"),               EDDSLayout::Plain, 32,  { SNormBits(0, 16), SNormBits(16, 16), NoBits, NoBits } },
    { 38,  TEXT("R16G16_SINT"),                EDDSLayout::Plain, 32,  { SIntBits(0, 16), SIntBits(16, 16), NoBits, NoBits } },
    { 39,  TEXT("R32_TYPELESS"),               EDDSLayout::Plain, 32,  { FloatBits(0, 32), NoBits, NoBits, NoBits } },
    { 40,  TEXT("D32_FLOAT"),                  EDDSLayout::Plain, 32,  { FloatBits(0, 32), NoBits, NoBits, NoBits } },
    { 41,  TEXT("R32_FLOAT"),                  EDDSLayout::Plain, 32,  { FloatBits(0, 32), NoBits, NoBits, NoBits } },
    { 42,  TEXT("R32_UINT"),                   EDDSLayout::Plain, 32,  { UIntBits(0, 32), NoBits, NoBits, NoBits } },
    { 43,  TEXT("R32_SINT"),                   EDDSLayout::Plain, 32,  { SIntBits(0, 32), NoBits, NoBits, NoBits } },
    { 44,  TEXT("R24G8_TYPELESS"),             EDDSLayout::Plain, 32,  { UNormBits(0, 24), UIntBits(24, 8), NoBits, NoBits } },
    { 45,  TEXT("D24_UNORM_S8_UINT"),          EDDSLayout::Plain, 32,  { UNormBits(0, 24), UIntBits(24, 8), NoBits, NoBits } },
    { 46,  TEXT("R24_UNORM_X8_TYPELESS"),      EDDSLayout::Plain, 32,  { UNormBits(0, 24), NoBits, NoBits, NoBits } },
    { 47,  TEXT("X24_TYPELESS_G8_UINT"),       EDDSLayout::Plain, 32,  { NoBits, UIntBits(24, 8), NoBits, NoBits } },
    { 48,  TEXT("R8G8_TYPELESS"),              EDDSLayout::Plain, 16,  { UNormBits(0, 8), UNormBits(8, 8), NoBits, NoBits } },
    { 49,  TEXT("R8G8_UNORM"),                 EDDSLayout::Plain, 16,  { UNormBits(0, 8), UNormBits(8, 8), NoBits, NoBits } },
    { 50,  TEXT("R8G8_UINT"),                  EDDSLayout::Plain, 16,  { UIntBits(0, 8), UIntBits(8, 8), NoBits, NoBits } },
    { 51,  TEXT("R8G8_SNORM"),                 EDDSLayout::Plain, 16,  { SNormBits(0, 8), SNormBits(8, 8), NoBits, NoBits } },
    { 52,  TEXT("R8G8_SINT"),                  EDDSLayout::Plain, 16,  { SIntBits(0, 8), SIntBits(8, 8), NoBits, NoBits } },
    { 53,  TEXT("R16_TYPELESS"),               EDDSLayout::Plain, 16,  { UNormBits(0, 16), NoBits, NoBits, NoBits } },
    { 54,  TEXT("R16_FLOAT"),                  EDDSLayout::Plain, 16,  { FloatBits(0, 16), NoBits, NoBits, NoBits } },
    { 55,  TEXT("D16_UNORM"),                  EDDSLayout::Plain, 16,  { UNormBits(0, 16), NoBits, NoBits, NoBits } },
    { 56,  TEXT("R16_UNORM"),                  EDDSLayout::Plain, 16,  { UNormBits(0, 16), NoBits, NoBits, NoBits } },
    { 57,  TEXT("R16_UINT"),                   EDDSLayout::Plain, 16,  { UIntBits(0, 16), NoBits, NoBits, NoBits } },
    { 58,  TEXT("R16_SNORM"),                  EDDSLayout::Plain, 16,  { SNormBits(0, 16), NoBits, NoBits, NoBits } },
    { 59,  TEXT("R16_SINT"),                   EDDSLayout::Plain, 16,  { SIntBits(0, 16), NoBits, NoBits, NoBits } },
    { 60,  TEXT("R8_TYPELESS"),                EDDSLayout::Plain, 8,   { UNormBits(0, 8), NoBits, NoBits, NoBits } },
    { 61,  TEXT("R8_UNORM"),                   EDDSLayout::Plain, 8,   { UNormBits(0, 8), NoBits, NoBits, NoBits } },
    { 62,  TEXT("R8_UINT"),                    EDDSLayout::Plain, 8,   { UIntBits(0, 8), NoBits, NoBits, NoBits } },
    { 63,  TEXT("R8_SNORM"),                   EDDSLayout::Plain, 8,   { SNormBits(0, 8), NoBits, NoBits, NoBits } },
    { 64,  TEXT("R8_SINT"),                    EDDSLayout::Plain, 8,   { SIntBits(0, 8), NoBits, NoBits, NoBits } },
    { 65,  TEXT("A8_UNORM"),                   EDDSLayout::Plain, 8,   { NoBits, NoBits, NoBits, UNormBits(0, 8) } },
    { 66,  TEXT("R1_UNORM"),                   EDDSLayout::Bit,   1,   { UNormBits(0, 1), NoBits, NoBits, NoBits } },
    { 67,  TEXT("R9G9B9E5_SHAREDEXP"),         EDDSLayout::SharedExponent, 32, { FloatBits(0, 9), FloatBits(9, 9), FloatBits(18, 9), NoBits } },
    { 68,  TEXT("R8G8_B8G8_UNORM"),            EDDSLayout::Pairs, 16,  { UNormBits(0, 8), UNormBits(8, 8), UNormBits(16, 8), NoBits } },
    { 69,  TEXT("G8R8_G8B8_UNORM"),            EDDSLayout::Pairs, 16,  { UNormBits(8, 8), UNormBits(0, 8), UNormBits(24, 8), NoBits } },
    { 70,  TEXT("BC1_TYPELESS"),               EDDSLayout::Block, 8 },
    { 71,  TEXT("BC1_UNORM"),                  EDDSLayout::Block, 8 },
    { 72,  TEXT("BC1_UNORM_SRGB"),             EDDSLayout::Block, 8, {}, true },
    { 73,  TEXT("BC2_TYPELESS"),               EDDSLayout::Block, 16 },
    { 74,  TEXT("BC2_UNORM"),                  EDDSLayout::Block, 16 },
    { 75,  TEXT("BC2_UNORM_SRGB"),             EDDSLayout::Block, 16, {}, true },
    { 76,  TEXT("BC3_TYPELESS"),               EDDSLayout::Block, 16 },
    { 77,  TEXT("BC3_UNORM"),                  EDDSLayout::Block, 16 },
    { 78,  TEXT("BC3_UNORM_SRGB"),             EDDSLayout::Block, 16, {}, true },
    { 79,  TEXT("BC4_TYPELESS"),               EDDSLayout::Block, 8 },
    { 80,  TEXT("BC4_UNORM"),                  EDDSLayout::Block, 8 },
    { 81,  TEXT("BC4_SNORM"),                  EDDSLayout::Block, 8 },
    { 82,  TEXT("BC5_TYPELESS"),               EDDSLayout::Block, 16 },
    { 83,  TEXT("BC5_UNORM"),                  EDDSLayout::Block, 16 },
    { 84,  TEXT("BC5_SNORM"),                  EDDSLayout::Block, 16 },
    { 85,  TEXT("B5G6R5_UNORM"),               EDDSLayout::Plain, 16,  { UNormBits(11, 5), UNormBits(5, 6), UNormBits(0, 5), NoBits } },
    { 86,  TEXT("B5G5R5A1_UNORM"),             EDDSLayout::Plain, 16,  { UNormBits(10, 5), UNormBits(5, 5), UNormBits(0, 5), UNormBits(15, 1) } },
    { 87,  TEXT("B8G8R8A8_UNORM"),             EDDSLayout::Plain, 32,  { UNormBits(16, 8), UNormBits(8, 8), UNormBits(0, 8), UNormBits(24, 8) } },
    { 88,  TEXT("B8G8R8X8_UNORM"),             EDDSLayout::Plain, 32,  { UNormBits(16, 8), UNormBits(8, 8), UNormBits(0, 8), NoBits } },
    { 89,  TEXT("R10G10B10_XR_BIAS_A2_UNORM"), EDDSLayout::BiasedXR, 32, { UNormBits(0, 10), UNormBits(10, 10), UNormBits(20, 10), UNormBits(30, 2) } },
    { 90,  TEXT("B8G8R8A8_TYPELESS"),          EDDSLayout::Plain, 32,  { UNormBits(16, 8), UNormBits(8, 8), UNormBits(0, 8), UNormBits(24, 8) } },
    { 91,  TEXT("B8G8R8A8_UNORM_SRGB"),        EDDSLayout::Plain, 32,  { UNormBits(16, 8), UNormBits(8, 8), UNormBits(0, 8), UNormBits(24, 8) }, true },
    { 92,  TEXT("B8G8R8X8_TYPELESS"),          EDDSLayout::Plain, 32,  { UNormBits(16, 8), UNormBits(8, 8), UNormBits(0, 8), NoBits } },
    { 93,  TEXT("B8G8R8X8_UNORM_SRGB"),        EDDSLayout::Plain, 32,  { UNormBits(16, 8), UNormBits(8, 8), UNormBits(0, 8), NoBits }, true },
    { 94,  TEXT("BC6H_TYPELESS"),              EDDSLayout::Block, 16 },
    { 95,  TEXT("BC6H_UF16"),                  EDDSLayout::Block, 16 },
    { 96,  TEXT("BC6H_SF16"),                  EDDSLayout::Block, 16 },
    { 97,  TEXT("BC7_TYPELESS"),               EDDSLayout::Block, 16 },
    { 98,  TEXT("BC7_UNORM"),                  EDDSLayout::Block, 16 },
    { 99,  TEXT("BC7_UNORM_SRGB"),             EDDSLayout::Block, 16, {}, true },
    { 115, TEXT("B4G4R4A4_UNORM"),             EDDSLayout::Plain, 16,  { UNormBits(8, 4), UNormBits(4, 4), UNormBits(0, 4), UNormBits(12, 4) } },
    { 191, TEXT("A4B4G4R4_UNORM"),             EDDSLayout::Plain, 16,  { UNormBits(12, 4), UNormBits(8, 4), UNormBits(4, 4), UNormBits(0, 4) } },
};

// Formats a texture can't be read in, by name: video, palettes a DDS can't carry, and sampler feedback
struct FDDSRefusedFormat
{
    uint32        Format = 0;
    const CHAR_T* Name   = nullptr;
};

static constexpr FDDSRefusedFormat RefusedFormats[] =
{
    { 100, TEXT("AYUV") }, { 101, TEXT("Y410") }, { 102, TEXT("Y416") }, { 103, TEXT("NV12") }, { 104, TEXT("P010") }, { 105, TEXT("P016") },
    { 106, TEXT("420_OPAQUE") }, { 107, TEXT("YUY2") }, { 108, TEXT("Y210") }, { 109, TEXT("Y216") }, { 110, TEXT("NV11") }, { 111, TEXT("AI44") },
    { 112, TEXT("IA44") }, { 113, TEXT("P8") }, { 114, TEXT("A8P8") }, { 130, TEXT("P208") }, { 131, TEXT("V208") }, { 132, TEXT("V408") },
    { 189, TEXT("SAMPLER_FEEDBACK_MIN_MIP_OPAQUE") }, { 190, TEXT("SAMPLER_FEEDBACK_MIP_REGION_USED_OPAQUE") },
};

// A legacy FourCC and the DXGI format it stands for, as DirectXTex's g_LegacyDDSMap has them; DXT2 and DXT4 hold premultiplied alpha, and
// the swizzled DXT5 variants are read as BC3, as stored
struct FDDSFourCC
{
    uint32 FourCC         = 0;
    uint32 Format         = 0;
    bool   bPremultiplied = false;
    bool   bSwizzled      = false;
};

static constexpr FDDSFourCC FourCCFormats[] =
{
    { MakeFourCC('D', 'X', 'T', '1'), 71 }, { MakeFourCC('D', 'X', 'T', '3'), 74 }, { MakeFourCC('D', 'X', 'T', '5'), 77 },
    { MakeFourCC('D', 'X', 'T', '2'), 74, true }, { MakeFourCC('D', 'X', 'T', '4'), 77, true },
    { MakeFourCC('A', '2', 'D', '5'), 77 },
    { MakeFourCC('x', 'G', 'B', 'R'), 77, false, true }, { MakeFourCC('R', 'x', 'B', 'G'), 77, false, true }, { MakeFourCC('R', 'B', 'x', 'G'), 77, false, true },
    { MakeFourCC('x', 'R', 'B', 'G'), 77, false, true }, { MakeFourCC('R', 'G', 'x', 'B'), 77, false, true }, { MakeFourCC('x', 'G', 'x', 'R'), 77, false, true },
    { MakeFourCC('G', 'X', 'R', 'B'), 77, false, true }, { MakeFourCC('G', 'R', 'X', 'B'), 77, false, true }, { MakeFourCC('R', 'X', 'G', 'B'), 77, false, true },
    { MakeFourCC('B', 'R', 'G', 'X'), 77, false, true },
    { MakeFourCC('B', 'C', '4', 'U'), 80 }, { MakeFourCC('B', 'C', '4', 'S'), 81 }, { MakeFourCC('B', 'C', '5', 'U'), 83 }, { MakeFourCC('B', 'C', '5', 'S'), 84 },
    { MakeFourCC('A', 'T', 'I', '1'), 80 }, { MakeFourCC('A', 'T', 'I', '2'), 83 }, { MakeFourCC('A', '2', 'X', 'Y'), 83 },
    { MakeFourCC('B', 'C', '6', 'H'), 95 }, { MakeFourCC('B', 'C', '7', 'L'), 98 }, { MakeFourCC('B', 'C', '7', '\0'), 98 },
    { MakeFourCC('R', 'G', 'B', 'G'), 68 }, { MakeFourCC('G', 'R', 'G', 'B'), 69 },
    { 36, 11 }, { 110, 13 }, { 111, 54 }, { 112, 34 }, { 113, 10 }, { 114, 41 }, { 115, 16 }, { 116, 2 },
};

// The DXGI formats a legacy header can say so that they read back as the same: with a FourCC, or a mask layout
struct FDDSLegacyFormat
{
    uint32    Format = 0;
    uint32    FourCC = 0;
    FDDSMasks Masks;
};

static constexpr FDDSLegacyFormat LegacyFormats[] =
{
    { 71, MakeFourCC('D', 'X', 'T', '1') }, { 74, MakeFourCC('D', 'X', 'T', '3') }, { 77, MakeFourCC('D', 'X', 'T', '5') },
    { 80, MakeFourCC('A', 'T', 'I', '1') }, { 81, MakeFourCC('B', 'C', '4', 'S') }, { 83, MakeFourCC('A', 'T', 'I', '2') }, { 84, MakeFourCC('B', 'C', '5', 'S') },
    { 68, MakeFourCC('R', 'G', 'B', 'G') }, { 69, MakeFourCC('G', 'R', 'G', 'B') },
    { 11, 36 }, { 13, 110 }, { 54, 111 }, { 34, 112 }, { 10, 113 }, { 41, 114 }, { 16, 115 }, { 2, 116 },
    { 28, 0, { EDDSMaskKind::RGB, 32, { 0x000000FF, 0x0000FF00, 0x00FF0000, 0xFF000000 } } },
    { 87, 0, { EDDSMaskKind::RGB, 32, { 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000 } } },
    { 88, 0, { EDDSMaskKind::RGB, 32, { 0x00FF0000, 0x0000FF00, 0x000000FF, 0x00000000 } } },
    { 35, 0, { EDDSMaskKind::RGB, 32, { 0x0000FFFF, 0xFFFF0000, 0x00000000, 0x00000000 } } },
    { 85, 0, { EDDSMaskKind::RGB, 16, { 0x0000F800, 0x000007E0, 0x0000001F, 0x00000000 } } },
    { 86, 0, { EDDSMaskKind::RGB, 16, { 0x00007C00, 0x000003E0, 0x0000001F, 0x00008000 } } },
    { 115, 0, { EDDSMaskKind::RGB, 16, { 0x00000F00, 0x000000F0, 0x0000000F, 0x0000F000 } } },
    { 65, 0, { EDDSMaskKind::Alpha, 8, { 0x00000000, 0x00000000, 0x00000000, 0x000000FF } } },
};

// The two layouts of 10:10:10:2 a legacy header can name, which DirectXTex reads with red and blue the other way round, as D3DX wrote
// them reversed
static constexpr uint32 Masks1010102[2][4] =
{
    { 0x000003FF, 0x000FFC00, 0x3FF00000, 0xC0000000 },
    { 0x3FF00000, 0x000FFC00, 0x000003FF, 0xC0000000 },
};

static const FDDSFormatInfo* FindFormatInfo(uint32 Format)
{
    for (const FDDSFormatInfo& Info : FormatInfos)
    {
        if (Info.Format == Format)
        {
            return &Info;
        }
    }

    return nullptr;
}

static const CHAR_T* FindRefusedName(uint32 Format)
{
    for (const FDDSRefusedFormat& Refused : RefusedFormats)
    {
        if (Refused.Format == Format)
        {
            return Refused.Name;
        }
    }

    return nullptr;
}

static int32 CountMips(int32 Width, int32 Height, int32 Depth)
{
    return static_cast<int32>(Math::MaxMipLevelsFromExtent(static_cast<uint32>(Width), static_cast<uint32>(Height), static_cast<uint32>(Depth)));
}

// A mask's lowest bit and its width, false for one that isn't a single run of bits
static bool GetMaskBits(uint32 Mask, uint32& OutShift, uint32& OutBits)
{
    OutShift = Mask == 0 ? 0 : static_cast<uint32>(std::countr_zero(Mask));
    OutBits  = static_cast<uint32>(std::popcount(Mask));
    return Mask == 0 || (Mask >> OutShift) == (OutBits >= 32 ? 0xFFFFFFFFu : (1u << OutBits) - 1u);
}

// The bytes a row of a surface takes, and its rows
static void GetPitch(const FDDSFile& File, const FDDSFormatInfo* Info, int32 Width, int32 Height, int64& OutRowPitch, int32& OutRows)
{
    OutRows = Height;
    if (!Info)
    {
        OutRowPitch = (int64(Width) * File.Masks.BitCount + 7) / 8;
        return;
    }

    switch (Info->Layout)
    {
        case EDDSLayout::Block:
            OutRowPitch = int64(Math::Max(1, (Width + 3) / 4)) * Info->Size;
            OutRows     = Math::Max(1, (Height + 3) / 4);
            return;

        case EDDSLayout::Pairs:
            OutRowPitch = int64((Width + 1) / 2) * 4;
            return;

        default:
            OutRowPitch = (int64(Width) * Info->Size + 7) / 8;
            return;
    }
}

// The file's layers, six for each cube
static int64 CountLayers(const FDDSFile& File)
{
    return int64(File.ArraySize) * (File.bCube ? NumCubeFaces : 1);
}

// Each layer's mips in turn, each mip's depth slices together. False when they take more than MaxBytes; OutSize is what they all take either way
static bool AddSurfaces(FDDSFile& File, uint64 MaxBytes, uint64& OutSize)
{
    const FDDSFormatInfo* Info      = File.Format != 0 ? FindFormatInfo(File.Format) : nullptr;
    const int64           NumLayers = CountLayers(File);
    OutSize = 0;
    for (int64 Layer = 0; Layer < NumLayers; ++Layer)
    {
        for (int32 Mip = 0; Mip < File.NumMips; ++Mip)
        {
            FDDSSurface& Surface = File.Surfaces.Emplace();
            Surface.Width  = Math::Max(1, File.Width >> Mip);
            Surface.Height = Math::Max(1, File.Height >> Mip);
            Surface.Depth  = Math::Max(1, File.Depth >> Mip);

            int32 NumRows = 0;
            GetPitch(File, Info, Surface.Width, Surface.Height, Surface.RowPitch, NumRows);
            Surface.SlicePitch = Surface.RowPitch * NumRows;
            Surface.Offset     = static_cast<int64>(OutSize);
            OutSize += static_cast<uint64>(Surface.SlicePitch) * static_cast<uint64>(Surface.Depth);
        }

        // Every layer takes as much as the first, so a file too short for them all is known before the rest are laid out
        if (Layer == 0 && OutSize > MaxBytes / static_cast<uint64>(NumLayers))
        {
            OutSize *= static_cast<uint64>(NumLayers);
            return false;
        }
    }

    return true;
}

// A legacy pixel format: a FourCC's DXGI format, or the masks of an RGB, luminance, alpha, bump or palette layout
static bool ReadLegacyFormat(FBinaryReader& Reader, bool bNVTT, FDDSFile& OutFile, FString& OutError)
{
    const uint32 Size     = Reader.ReadUInt32();
    uint32       Flags    = Reader.ReadUInt32();
    const uint32 FourCC   = Reader.ReadUInt32();
    const uint32 BitCount = Reader.ReadUInt32();
    uint32       Masks[4];
    for (uint32& Mask : Masks)
    {
        Mask = Reader.ReadUInt32();
    }

    // NVIDIA's tools mark sRGB and normal maps in the top bits
    if (bNVTT)
    {
        OutFile.bSRGB      = (Flags & PixelNVTTSRGB) != 0;
        OutFile.bNormalMap = (Flags & PixelNVTTNormal) != 0;
        Flags &= ~PixelNVTTFlags;
    }

    if ((Flags & PixelFourCC) != 0 || (Size == 0 && Flags == 0 && FourCC != 0))
    {
        for (const FDDSFourCC& Entry : FourCCFormats)
        {
            if (Entry.FourCC == FourCC)
            {
                OutFile.Format    = Entry.Format;
                OutFile.FourCC    = FourCC;
                OutFile.AlphaMode = Entry.bPremultiplied ? EDDSAlphaMode::Premultiplied : OutFile.AlphaMode;
                return true;
            }
        }

        // A FourCC of four printable characters by name, such as YUY2, otherwise as the D3DFORMAT number it is
        CHAR_T Characters[5] = {};
        bool   bPrintable    = true;
        for (int32 Index = 0; Index < 4; ++Index)
        {
            const uint32 Character = (FourCC >> (8 * Index)) & 0xFFu;
            Characters[Index] = static_cast<CHAR_T>(Character);
            bPrintable        = bPrintable && Character >= 32 && Character < 127;
        }

        OutError = bPrintable ? FString::Printf(TEXT("it uses FourCC '%s', which isn't a texture format this reader takes"), Characters) :
                                FString::Printf(TEXT("it uses legacy format %u, which isn't a texture format this reader takes"), FourCC);
        return false;
    }

    FDDSMasks& Layout = OutFile.Masks;
    Layout.BitCount = BitCount;
    Memory::Memcpy(Layout.Masks, Masks, sizeof(Masks));
    if ((Flags & PixelPalette8) != 0)
    {
        Layout.Kind = EDDSMaskKind::Palette;
        if (BitCount != 8 && !(BitCount == 16 && Masks[3] == 0xFF00))
        {
            OutError = FString::Printf(TEXT("its palette layout of %u bits isn't one DDS writers use"), BitCount);
            return false;
        }

        Layout.Masks[0] = 0xFF;
        return true;
    }

    if ((Flags & PixelRGB) != 0)
    {
        // D3DX's R32F has its whole pixel in red
        if (BitCount == 32 && Masks[0] == 0xFFFFFFFF && Masks[1] == 0 && Masks[2] == 0 && Masks[3] == 0)
        {
            OutFile.Format = 41;
            return true;
        }

        if (BitCount == 32 && (Flags & PixelAlphaPixels) != 0)
        {
            for (const uint32 (&Swapped)[4] : Masks1010102)
            {
                if (Memory::Memcmp(Masks, Swapped, sizeof(Masks)) == 0)
                {
                    Layout.Masks[0] = Masks[2];
                    Layout.Masks[2] = Masks[0];
                }
            }
        }

        Layout.Masks[3] = (Flags & PixelAlphaPixels) != 0 ? Masks[3] : 0;
        Layout.Kind     = EDDSMaskKind::RGB;
    }
    else if ((Flags & PixelLuminance) != 0)
    {
        Layout.Masks[1] = 0;
        Layout.Masks[2] = 0;
        Layout.Masks[3] = (Flags & PixelAlphaPixels) != 0 ? Masks[3] : 0;
        Layout.Kind     = EDDSMaskKind::Luminance;
    }
    else if ((Flags & PixelAlpha) != 0)
    {
        Layout.Masks[0] = 0;
        Layout.Masks[1] = 0;
        Layout.Masks[2] = 0;
        Layout.Masks[3] = Masks[3] != 0 ? Masks[3] : (BitCount >= 32 ? 0xFFFFFFFFu : (1u << BitCount) - 1u);
        Layout.Kind     = EDDSMaskKind::Alpha;
    }
    else if ((Flags & PixelBumpDuDv) != 0)
    {
        // Direct3D's Q8W8V8U8 has a fourth channel without the flag for alpha
        Layout.Kind = EDDSMaskKind::BumpDuDv;
    }
    else if ((Flags & PixelBumpLuminance) != 0)
    {
        Layout.Masks[3] = 0;
        Layout.Kind     = EDDSMaskKind::BumpLuminance;
    }
    else
    {
        OutError = FString::Printf(TEXT("its pixel format flags 0x%08X name no layout DDS readers know"), Flags);
        return false;
    }

    // Each mask a single run of bits within the pixel
    const uint64 PixelMask = BitCount >= 32 ? 0xFFFFFFFFull : (1ull << BitCount) - 1ull;
    bool         bValid    = BitCount == 8 || BitCount == 16 || BitCount == 24 || BitCount == 32;
    for (const uint32 Mask : Layout.Masks)
    {
        uint32 Shift = 0;
        uint32 Bits  = 0;
        bValid = bValid && GetMaskBits(Mask, Shift, Bits) && (uint64(Mask) & ~PixelMask) == 0;
    }

    if (!bValid)
    {
        OutError = FString::Printf(TEXT("its legacy %u-bit layout has masks 0x%08X, 0x%08X, 0x%08X and 0x%08X, which aren't runs of bits within a pixel"), BitCount,
            Masks[0], Masks[1], Masks[2], Masks[3]);
        return false;
    }

    return true;
}

bool DDS::IsDDS(const uint8* Data, uint64 Size)
{
    uint32 Magic = 0;
    if (Size >= sizeof(uint32))
    {
        Memory::Memcpy(&Magic, Data, sizeof(uint32));
    }

    return Magic == DDSMagic;
}

bool DDS::Read(const uint8* Data, uint64 Size, FDDSFile& OutFile, FString& OutError)
{
    TRACE_SCOPE(TEXT("DDS: read"));
    OutFile = FDDSFile();

    FBinaryReader Reader(Data, Size);
    if (Reader.ReadUInt32() != DDSMagic)
    {
        OutError = FString(TEXT("it doesn't start with the DDS magic number"));
        return false;
    }

    const uint32 Header = static_cast<uint32>(Reader.Tell());
    const uint32 Length = Reader.ReadUInt32();
    const uint32 Flags  = Reader.ReadUInt32();
    const int64  Height = Reader.ReadUInt32();
    const int64  Width  = Reader.ReadUInt32();
    Reader.ReadUInt32();
    const int64  Depth  = Reader.ReadUInt32();
    const int64  Mips   = Reader.ReadUInt32();
    Reader.Seek(Header + 64);
    const bool   bNVTT  = Reader.ReadUInt32() == MakeFourCC('N', 'V', 'T', 'T');
    Reader.Seek(Header + 72);
    const uint32 PixelSize  = Reader.ReadUInt32();
    const uint32 PixelFlags = Reader.ReadUInt32();
    const uint32 FourCC     = Reader.ReadUInt32();
    Reader.Seek(Header + 108);
    const uint32 Caps2 = Reader.ReadUInt32();
    Reader.Seek(Header + HeaderSize);
    if (Reader.HasError() || Length != HeaderSize || (PixelSize != PixelFormatSize && PixelSize != 0 && PixelSize != 24))
    {
        OutError = FString(TEXT("its header isn't valid"));
        return false;
    }

    if ((PixelFlags & PixelFourCC) != 0 && FourCC == MakeFourCC('D', 'X', '1', '0'))
    {
        const uint32 Format    = Reader.ReadUInt32();
        const uint32 Dimension = Reader.ReadUInt32();
        const uint32 Misc      = Reader.ReadUInt32();
        const int64  ArraySize = Math::Max<int64>(Reader.ReadUInt32(), 1);
        const uint32 Misc2     = Reader.ReadUInt32();
        if (Reader.HasError() || PixelSize != PixelFormatSize)
        {
            OutError = FString(TEXT("its DX10 header isn't valid"));
            return false;
        }

        if (const CHAR_T* Refused = FindRefusedName(Format))
        {
            OutError = FString::Printf(TEXT("it uses DXGI format %s, which isn't a texture format that can be read"), Refused);
            return false;
        }

        if (!FindFormatInfo(Format))
        {
            OutError = FString::Printf(TEXT("it uses DXGI format %u, which isn't one DDS files hold"), Format);
            return false;
        }

        OutFile.Format    = Format;
        OutFile.bSRGB     = FindFormatInfo(Format)->bSRGB;
        OutFile.AlphaMode = static_cast<EDDSAlphaMode>(Math::Min<uint32>(Misc2 & AlphaModeMask, 4));
        OutFile.ArraySize = static_cast<int32>(Math::Min<int64>(ArraySize, MaxArraySize + 1));

        // A dimension left unknown is a 2D texture, as DirectXTex reads it
        switch (Dimension)
        {
            case 2:
                OutFile.Dimension = EDDSDimension::Texture1D;
                break;

            case 0:
            case 3:
                OutFile.Dimension = EDDSDimension::Texture2D;
                OutFile.bCube     = (Misc & MiscTextureCube) != 0;
                break;

            case 4:
                OutFile.Dimension = EDDSDimension::Texture3D;
                if (ArraySize > 1)
                {
                    OutError = FString(TEXT("it's an array of volume textures, which DDS doesn't allow"));
                    return false;
                }

                break;

            default:
                OutError = FString::Printf(TEXT("its resource dimension %u isn't one DDS files hold"), Dimension);
                return false;
        }
    }
    else
    {
        Reader.Seek(Header + 72);
        if (!ReadLegacyFormat(Reader, bNVTT, OutFile, OutError))
        {
            return false;
        }

        Reader.Seek(Header + HeaderSize);
        if ((Flags & HeaderFlagDepth) != 0)
        {
            OutFile.Dimension = EDDSDimension::Texture3D;
        }
        else if ((Caps2 & Caps2Cube) != 0)
        {
            if ((Caps2 & Caps2AllFaces) != Caps2AllFaces)
            {
                OutError = FString(TEXT("it's a cube map without all six faces"));
                return false;
            }

            OutFile.bCube = true;
        }

        if (OutFile.Format != 0 && FindFormatInfo(OutFile.Format))
        {
            OutFile.bSRGB = OutFile.bSRGB || FindFormatInfo(OutFile.Format)->bSRGB;
        }

        if (OutFile.Masks.Kind == EDDSMaskKind::Palette && OutFile.Format == 0)
        {
            OutFile.Palette.Resize(PaletteEntries);
            for (uint32& Entry : OutFile.Palette)
            {
                Entry = Reader.ReadUInt32();
            }
        }
    }

    // A 1D texture is one row; a volume has depth
    const int64 Rows   = OutFile.Dimension == EDDSDimension::Texture1D ? 1 : Height;
    const int64 Slices = OutFile.Dimension == EDDSDimension::Texture3D ? Depth : 1;
    if (Reader.HasError() || Width < 1 || Rows < 1 || Slices < 1 || Width > MaxSide || Rows > MaxSide || Slices > MaxSide || OutFile.ArraySize > MaxArraySize)
    {
        OutError = FString::Printf(TEXT("its size, %lld x %lld x %lld in %d layers, isn't one that can be read"), Width, Rows, Slices, OutFile.ArraySize);
        return false;
    }

    OutFile.Width  = static_cast<int32>(Width);
    OutFile.Height = static_cast<int32>(Rows);
    OutFile.Depth  = static_cast<int32>(Slices);

    // A count of 0 is one mip, and one beyond the whole chain is cut to it, as files with a miscounted chain exist
    OutFile.NumMips = static_cast<int32>(Math::Clamp<int64>(Mips, 1, CountMips(OutFile.Width, OutFile.Height, OutFile.Depth)));

    const uint64 DataStart = Reader.Tell();
    const uint64 Available = Size - DataStart;
    uint64       DataSize  = 0;
    if (!AddSurfaces(OutFile, Available, DataSize))
    {
        OutError = FString::Printf(TEXT("it ends before its surfaces do, %llu bytes short"), DataSize - Available);
        return false;
    }

    OutFile.Data.Reset(Data + DataStart, static_cast<int64>(DataSize));
    return true;
}

int32 DDS::GetNumLayers(const FDDSFile& File)
{
    return static_cast<int32>(CountLayers(File));
}

int32 DDS::GetSurfaceIndex(const FDDSFile& File, int32 Layer, int32 Mip)
{
    return Layer * File.NumMips + Mip;
}

// Up to 32 bits of a pixel, from bit Offset up
static uint32 ReadPixelBits(const uint8* Pixel, uint32 Offset, uint32 Bits)
{
    const uint32 First = Offset / 8;
    const uint32 Last  = (Offset + Bits - 1) / 8;
    uint64       Value = 0;
    for (uint32 Byte = First; Byte <= Last; ++Byte)
    {
        Value |= uint64(Pixel[Byte]) << (8 * (Byte - First));
    }

    Value >>= Offset % 8;
    return static_cast<uint32>(Value & (Bits >= 32 ? 0xFFFFFFFFull : (1ull << Bits) - 1ull));
}

static int32 SignExtend(uint32 Value, uint32 Bits)
{
    return Bits >= 32 ? static_cast<int32>(Value) : static_cast<int32>(Value << (32 - Bits)) >> (32 - Bits);
}

static float DecodeChannelValue(uint32 Value, uint32 Bits, EDDSChannelType Type)
{
    switch (Type)
    {
        case EDDSChannelType::UNorm:
            return static_cast<float>(double(Value) / double(Bits >= 32 ? 0xFFFFFFFFull : (1ull << Bits) - 1ull));

        case EDDSChannelType::SNorm:
            if (Bits < 2)
            {
                return static_cast<float>(Value);
            }

            return Math::Max(static_cast<float>(double(SignExtend(Value, Bits)) / double((1ull << (Bits - 1)) - 1ull)), -1.0f);

        case EDDSChannelType::UInt:
            return static_cast<float>(Value);

        case EDDSChannelType::SInt:
            return static_cast<float>(SignExtend(Value, Bits));

        case EDDSChannelType::Float:
        {
            if (Bits == 16)
            {
                FFloat16 Half;
                Half.Encoded = static_cast<uint16>(Value);
                return Half.GetFloat();
            }

            float Float = 0.0f;
            Memory::Memcpy(&Float, &Value, sizeof(float));
            return Float;
        }

        default:
            return 0.0f;
    }
}

// An unsigned float of R11G11B10, a 5-bit exponent and a 6 or 5-bit mantissa, which a half holds exactly
static float DecodeSmallFloat(uint32 Value, uint32 MantissaBits)
{
    FFloat16 Half;
    Half.Encoded = static_cast<uint16>(((Value >> MantissaBits) << 10) | ((Value & ((1u << MantissaBits) - 1u)) << (10 - MantissaBits)));
    return Half.GetFloat();
}

static void DecodePlainRow(const FDDSFormatInfo& Info, const uint8* Row, int32 Width, float* OutColors)
{
    const uint32 PixelBytes = Info.Size / 8;
    for (int32 X = 0; X < Width; ++X)
    {
        const uint8* Pixel = Row + int64(X) * PixelBytes;
        float*       Color = OutColors + int64(X) * 4;
        for (int32 Channel = 0; Channel < 4; ++Channel)
        {
            const FDDSChannelBits& Bits = Info.Channels[Channel];
            Color[Channel] = Bits.Type == EDDSChannelType::None ? (Channel == 3 ? 1.0f : 0.0f) : DecodeChannelValue(ReadPixelBits(Pixel, Bits.Offset, Bits.Bits), Bits.Bits, Bits.Type);
        }
    }
}

static void DecodeSpecialRow(const FDDSFormatInfo& Info, const uint8* Row, int32 Width, float* OutColors)
{
    for (int32 X = 0; X < Width; ++X)
    {
        float* Color = OutColors + int64(X) * 4;
        Color[3] = 1.0f;
        switch (Info.Layout)
        {
            case EDDSLayout::SharedExponent:
            {
                const uint32 Packed   = ReadPixelBits(Row + int64(X) * 4, 0, 32);
                const int32  Exponent = static_cast<int32>(Packed >> 27) - 15 - 9;
                for (int32 Channel = 0; Channel < 3; ++Channel)
                {
                    Color[Channel] = static_cast<float>(std::ldexp(double((Packed >> (9 * Channel)) & 511u), Exponent));
                }

                break;
            }

            case EDDSLayout::PackedFloat:
            {
                const uint32 Packed = ReadPixelBits(Row + int64(X) * 4, 0, 32);
                Color[0] = DecodeSmallFloat(Packed & 0x7FFu, 6);
                Color[1] = DecodeSmallFloat((Packed >> 11) & 0x7FFu, 6);
                Color[2] = DecodeSmallFloat(Packed >> 22, 5);
                break;
            }

            case EDDSLayout::BiasedXR:
            {
                const uint32 Packed = ReadPixelBits(Row + int64(X) * 4, 0, 32);
                for (int32 Channel = 0; Channel < 3; ++Channel)
                {
                    Color[Channel] = (static_cast<float>((Packed >> (10 * Channel)) & 1023u) - 384.0f) / 510.0f;
                }

                Color[3] = static_cast<float>(Packed >> 30) / 3.0f;
                break;
            }

            case EDDSLayout::Pairs:
            {
                // Each pixel of a pair takes its own green and their shared red and blue
                const uint8* Pair  = Row + int64(X / 2) * 4;
                const uint32 Green = Info.Channels[1].Offset + (X % 2 == 0 ? 0u : 16u);
                Color[0] = static_cast<float>(ReadPixelBits(Pair, Info.Channels[0].Offset, 8)) / 255.0f;
                Color[1] = static_cast<float>(ReadPixelBits(Pair, Green, 8)) / 255.0f;
                Color[2] = static_cast<float>(ReadPixelBits(Pair, Info.Channels[2].Offset, 8)) / 255.0f;
                break;
            }

            case EDDSLayout::Bit:
            {
                Color[0] = static_cast<float>((Row[X / 8] >> (7 - X % 8)) & 1u);
                Color[1] = 0.0f;
                Color[2] = 0.0f;
                break;
            }

            default:
                break;
        }
    }
}

static void DecodeBlockRows(uint32 Format, const uint8* Row, int32 Width, int32 Height, int32 BlockY, int32 SurfaceWidth, float* OutColors)
{
    const int32 BlockBytes = (Format <= 72 || (Format >= 79 && Format <= 81)) ? 8 : 16;
    const int32 BlocksX    = Math::Max(1, (Width + 3) / 4);
    for (int32 BlockX = 0; BlockX < BlocksX; ++BlockX)
    {
        const uint8* Block = Row + int64(BlockX) * BlockBytes;
        float        Texels[16][4];
        if (Format <= 72)
        {
            BlockDecoding::DecodeBC1Block(Block, true, Texels);
        }
        else if (Format <= 75)
        {
            BlockDecoding::DecodeBC2Block(Block, Texels);
        }
        else if (Format <= 78)
        {
            BlockDecoding::DecodeBC3Block(Block, Texels);
        }
        else if (Format <= 81)
        {
            float Reds[16];
            BlockDecoding::DecodeBC4Block(Block, Format == 81, Reds);
            for (int32 Texel = 0; Texel < 16; ++Texel)
            {
                Texels[Texel][0] = Reds[Texel];
                Texels[Texel][1] = 0.0f;
                Texels[Texel][2] = 0.0f;
                Texels[Texel][3] = 1.0f;
            }
        }
        else if (Format <= 84)
        {
            float RedGreen[16][2];
            BlockDecoding::DecodeBC5Block(Block, Format == 84, RedGreen);
            for (int32 Texel = 0; Texel < 16; ++Texel)
            {
                Texels[Texel][0] = RedGreen[Texel][0];
                Texels[Texel][1] = RedGreen[Texel][1];
                Texels[Texel][2] = 0.0f;
                Texels[Texel][3] = 1.0f;
            }
        }
        else if (Format <= 96)
        {
            uint16 Halves[16][3];
            BlockDecoding::DecodeBC6HBlock(Block, Format == 96, Halves);
            for (int32 Texel = 0; Texel < 16; ++Texel)
            {
                for (int32 Channel = 0; Channel < 3; ++Channel)
                {
                    FFloat16 Half;
                    Half.Encoded = Halves[Texel][Channel];
                    Texels[Texel][Channel] = Half.GetFloat();
                }

                Texels[Texel][3] = 1.0f;
            }
        }
        else
        {
            uint8 Colors[16][4];
            BlockDecoding::DecodeBC7Block(Block, Colors);
            for (int32 Texel = 0; Texel < 16; ++Texel)
            {
                for (int32 Channel = 0; Channel < 4; ++Channel)
                {
                    Texels[Texel][Channel] = static_cast<float>(Colors[Texel][Channel]) / 255.0f;
                }
            }
        }

        for (int32 Texel = 0; Texel < 16; ++Texel)
        {
            const int32 X = BlockX * 4 + Texel % 4;
            const int32 Y = BlockY * 4 + Texel / 4;
            if (X < Width && Y < Height)
            {
                Memory::Memcpy(OutColors + (int64(Y) * SurfaceWidth + X) * 4, Texels[Texel], sizeof(Texels[Texel]));
            }
        }
    }
}

static void DecodeMaskedRow(const FDDSFile& File, const uint8* Row, int32 Width, float* OutColors)
{
    const FDDSMasks& Layout     = File.Masks;
    const uint32     PixelBytes = Layout.BitCount / 8;
    for (int32 X = 0; X < Width; ++X)
    {
        const uint8* Pixel = Row + int64(X) * PixelBytes;
        const uint32 Value = ReadPixelBits(Pixel, 0, Layout.BitCount);
        float*       Color = OutColors + int64(X) * 4;
        if (Layout.Kind == EDDSMaskKind::Palette)
        {
            const uint32 Entry = File.Palette[Value & 0xFFu];
            for (int32 Channel = 0; Channel < 4; ++Channel)
            {
                Color[Channel] = static_cast<float>((Entry >> (8 * Channel)) & 0xFFu) / 255.0f;
            }

            Color[3] = Layout.BitCount == 16 ? static_cast<float>(Value >> 8) / 255.0f : Color[3];
            continue;
        }

        for (int32 Channel = 0; Channel < 4; ++Channel)
        {
            uint32 Shift = 0;
            uint32 Bits  = 0;
            GetMaskBits(Layout.Masks[Channel], Shift, Bits);
            if (Bits == 0)
            {
                Color[Channel] = Channel == 3 ? 1.0f : 0.0f;
                continue;
            }

            // Bump data's U, V, W and Q are signed, its luminance and A2W10V10U10's alpha of two bits not
            const bool bSigned = (Layout.Kind == EDDSMaskKind::BumpDuDv && (Channel < 3 || Bits > 2)) || (Layout.Kind == EDDSMaskKind::BumpLuminance && Channel < 2);
            Color[Channel] = DecodeChannelValue((Value & Layout.Masks[Channel]) >> Shift, Bits, bSigned ? EDDSChannelType::SNorm : EDDSChannelType::UNorm);
        }

        if (Layout.Kind == EDDSMaskKind::Luminance)
        {
            Color[1] = Color[0];
            Color[2] = Color[0];
        }
    }
}

bool DDS::DecodeSurface(const FDDSFile& File, int32 SurfaceIndex, TArray64<float>& OutColors, FString& OutError)
{
    const FDDSSurface&    Surface = File.Surfaces[SurfaceIndex];
    const FDDSFormatInfo* Info    = File.Format != 0 ? FindFormatInfo(File.Format) : nullptr;
    if (!ImageMemory::AllocateFilled(Surface.Width, int64(Surface.Height) * Surface.Depth, 4, 0.0f, OutColors, OutError))
    {
        return false;
    }

    for (int32 Slice = 0; Slice < Surface.Depth; ++Slice)
    {
        const uint8* SliceData = File.Data.Data() + Surface.Offset + Surface.SlicePitch * Slice;
        float*       Colors    = OutColors.Data() + int64(Slice) * Surface.Width * Surface.Height * 4;
        if (Info && Info->Layout == EDDSLayout::Block)
        {
            const int32 BlocksY = Math::Max(1, (Surface.Height + 3) / 4);
            for (int32 BlockY = 0; BlockY < BlocksY; ++BlockY)
            {
                DecodeBlockRows(File.Format, SliceData + Surface.RowPitch * BlockY, Surface.Width, Surface.Height, BlockY, Surface.Width, Colors);
            }

            continue;
        }

        for (int32 Y = 0; Y < Surface.Height; ++Y)
        {
            const uint8* Row      = SliceData + Surface.RowPitch * Y;
            float*       RowColor = Colors + int64(Y) * Surface.Width * 4;
            if (!Info)
            {
                DecodeMaskedRow(File, Row, Surface.Width, RowColor);
            }
            else if (Info->Layout == EDDSLayout::Plain)
            {
                DecodePlainRow(*Info, Row, Surface.Width, RowColor);
            }
            else
            {
                DecodeSpecialRow(*Info, Row, Surface.Width, RowColor);
            }
        }
    }

    return true;
}

// Whether a file's format and sizes are ones a DDS can say
static bool CanBeWritten(const FDDSFile& File, FString& OutError)
{
    if (File.Format != 0 && !FindFormatInfo(File.Format))
    {
        const CHAR_T* Refused = FindRefusedName(File.Format);
        OutError = Refused ? FString::Printf(TEXT("DXGI format %s isn't one written"), Refused) : FString::Printf(TEXT("DXGI format %u isn't one DDS files hold"), File.Format);
        return false;
    }

    const uint32 BitCount = File.Masks.BitCount;
    if (File.Format == 0 && BitCount != 8 && BitCount != 16 && BitCount != 24 && BitCount != 32)
    {
        OutError = FString::Printf(TEXT("a file without a DXGI format needs a legacy layout of 8, 16, 24 or 32 bits, not %u"), BitCount);
        return false;
    }

    if (File.Format == 0 && File.Masks.Kind == EDDSMaskKind::Palette && File.Palette.Size() != static_cast<int32>(PaletteEntries))
    {
        OutError = FString::Printf(TEXT("a legacy palette has 256 entries, not %d"), File.Palette.Size());
        return false;
    }

    const bool bDimension = File.Dimension == EDDSDimension::Texture1D ? File.Height == 1 && File.Depth == 1 && !File.bCube :
                            File.Dimension == EDDSDimension::Texture2D ? File.Depth == 1 :
                                                                         File.ArraySize == 1 && !File.bCube;

    const bool bSides = File.Width >= 1 && File.Height >= 1 && File.Depth >= 1 && File.Width <= MaxSide && File.Height <= MaxSide && File.Depth <= MaxSide;
    if (!bDimension || !bSides || File.ArraySize < 1 || File.ArraySize > MaxArraySize || File.NumMips < 1 || File.NumMips > CountMips(File.Width, File.Height, File.Depth))
    {
        OutError = FString::Printf(TEXT("%d x %d x %d with %d mips, %d items%s isn't a texture a DDS can hold"), File.Width, File.Height, File.Depth, File.NumMips, File.ArraySize,
            File.bCube ? TEXT(", of cubes,") : TEXT(""));
        return false;
    }

    return true;
}

bool DDS::LayOutSurfaces(FDDSFile& File, FString& OutError)
{
    File.Surfaces.Clear();
    if (!CanBeWritten(File, OutError))
    {
        return false;
    }

    uint64 DataSize = 0;
    AddSurfaces(File, TNumericLimits<uint64>::Max(), DataSize);
    File.Data.ResizeUninitialized(static_cast<int64>(DataSize));
    return true;
}

// The _SRGB format of a UNORM one, 0 for one without
static uint32 GetSRGBFormat(uint32 Format)
{
    switch (Format)
    {
        case 28: return 29;
        case 71: return 72;
        case 74: return 75;
        case 77: return 78;
        case 87: return 91;
        case 88: return 93;
        case 98: return 99;
        default: return 0;
    }
}

// Whether a file's channels are swapped as only its FourCC says
static bool IsSwizzled(const FDDSFile& File)
{
    for (const FDDSFourCC& Entry : FourCCFormats)
    {
        if (Entry.bSwizzled && Entry.Format == File.Format && Entry.FourCC == File.FourCC)
        {
            return true;
        }
    }

    return false;
}

static void AppendUInt32(TArray64<uint8>& Bytes, uint32 Value)
{
    Bytes.Append(reinterpret_cast<const uint8*>(&Value), sizeof(Value));
}

// The legacy header's pixel format for a file, or false when only a DX10 header can say what it is
static bool GetLegacyFormat(const FDDSFile& File, uint32& OutFourCC, FDDSMasks& OutMasks)
{
    // An array, a 1D texture, and an alpha mode other than the premultiplied one DXT2 and DXT4 stand for
    const bool bPremultiplied = File.AlphaMode == EDDSAlphaMode::Premultiplied;
    if (File.ArraySize > 1 || File.Dimension == EDDSDimension::Texture1D || (File.AlphaMode != EDDSAlphaMode::Unknown && !bPremultiplied))
    {
        return false;
    }

    OutFourCC = 0;
    if (File.Format == 0)
    {
        OutMasks = File.Masks;
        return !bPremultiplied;
    }

    // The FourCC it was read with, such as a swizzled DXT5's, says more than its format does
    for (const FDDSFourCC& Entry : FourCCFormats)
    {
        if (Entry.Format == File.Format && Entry.bPremultiplied == bPremultiplied && (File.FourCC != 0 ? Entry.FourCC == File.FourCC : bPremultiplied))
        {
            OutFourCC = Entry.FourCC;
            return true;
        }
    }

    for (const FDDSLegacyFormat& Entry : LegacyFormats)
    {
        if (Entry.Format == File.Format && !bPremultiplied)
        {
            OutFourCC = Entry.FourCC;
            OutMasks  = Entry.Masks;
            return true;
        }
    }

    return false;
}

static void AppendLegacyFormat(TArray64<uint8>& Bytes, uint32 FourCC, const FDDSMasks& Layout, uint32 NVTTFlags)
{
    uint32 Masks[4];
    Memory::Memcpy(Masks, Layout.Masks, sizeof(Masks));
    uint32 Flags = FourCC != 0 ? PixelFourCC : 0;
    if (FourCC == 0)
    {
        const uint32 AlphaFlag = Masks[3] != 0 ? PixelAlphaPixels : 0;
        switch (Layout.Kind)
        {
            case EDDSMaskKind::RGB:           Flags = PixelRGB | AlphaFlag; break;
            case EDDSMaskKind::Luminance:     Flags = PixelLuminance | AlphaFlag; break;
            case EDDSMaskKind::Alpha:         Flags = PixelAlpha; break;
            case EDDSMaskKind::BumpDuDv:      Flags = PixelBumpDuDv; break;
            case EDDSMaskKind::BumpLuminance: Flags = PixelBumpLuminance; break;
            case EDDSMaskKind::Palette:       Flags = PixelPalette8 | AlphaFlag; Masks[0] = 0; break;
        }

        // 10:10:10:2 is read with red and blue the other way round, as D3DX wrote it
        for (const uint32 (&Swapped)[4] : Masks1010102)
        {
            if (Layout.Kind == EDDSMaskKind::RGB && Memory::Memcmp(Layout.Masks, Swapped, sizeof(Masks)) == 0)
            {
                Masks[0] = Swapped[2];
                Masks[2] = Swapped[0];
            }
        }
    }

    AppendUInt32(Bytes, PixelFormatSize);
    AppendUInt32(Bytes, Flags | NVTTFlags);
    AppendUInt32(Bytes, FourCC);
    AppendUInt32(Bytes, FourCC != 0 ? 0 : Layout.BitCount);
    for (const uint32 Mask : Masks)
    {
        AppendUInt32(Bytes, FourCC != 0 ? 0 : Mask);
    }
}

bool DDS::Write(const FDDSFile& File, TArray64<uint8>& OutBytes, FString& OutError, EDDSHeader Header)
{
    TRACE_SCOPE(TEXT("DDS: write"));
    OutBytes.Clear();
    if (!CanBeWritten(File, OutError))
    {
        return false;
    }

    uint32     FourCC      = 0;
    FDDSMasks  Masks;
    const bool bSwizzled   = IsSwizzled(File);
    const bool bLegacyOnly = File.Format == 0 || bSwizzled;
    const bool bLegacy     = (bLegacyOnly || Header == EDDSHeader::LegacyWherePossible) && GetLegacyFormat(File, FourCC, Masks);
    if (bLegacyOnly && !bLegacy)
    {
        OutError = FString::Printf(TEXT("a %s%s layout can't be an array, 1D or have an alpha mode, as only its legacy header describes it"), bSwizzled ? TEXT("swizzled ") : TEXT(""),
            *GetFormatName(File));
        return false;
    }

    // A legacy file NVIDIA's tools marked as sRGB has a DXGI format that doesn't say so
    uint32 Format = File.Format;
    if (!bLegacy && File.bSRGB && !FindFormatInfo(Format)->bSRGB)
    {
        Format = GetSRGBFormat(Format);
        if (Format == 0)
        {
            OutError = FString::Printf(TEXT("%s has no sRGB format for its colours, which a DX10 header needs"), *GetFormatName(File));
            return false;
        }
    }

    // The surfaces as the file packs them, against the ones the caller has
    FDDSFile Packed;
    Packed.Width     = File.Width;
    Packed.Height    = File.Height;
    Packed.Depth     = File.Depth;
    Packed.NumMips   = File.NumMips;
    Packed.ArraySize = File.ArraySize;
    Packed.bCube     = File.bCube;
    Packed.Format    = File.Format;
    Packed.Masks     = File.Masks;
    uint64 DataSize  = 0;
    AddSurfaces(Packed, TNumericLimits<uint64>::Max(), DataSize);
    bool bSurfaces = Packed.Surfaces.Size() == File.Surfaces.Size();
    for (int32 Index = 0; bSurfaces && Index < Packed.Surfaces.Size(); ++Index)
    {
        const FDDSSurface& Target  = Packed.Surfaces[Index];
        const FDDSSurface& Surface = File.Surfaces[Index];
        const int64        NumRows = Target.SlicePitch / Target.RowPitch;
        bSurfaces = Surface.Width == Target.Width && Surface.Height == Target.Height && Surface.Depth == Target.Depth && Surface.RowPitch >= Target.RowPitch &&
            Surface.SlicePitch >= Surface.RowPitch * (NumRows - 1) + Target.RowPitch && Surface.Offset >= 0 &&
            Surface.Offset + Surface.SlicePitch * (Surface.Depth - 1) + Surface.RowPitch * (NumRows - 1) + Target.RowPitch <= File.Data.Size();
    }

    if (!bSurfaces)
    {
        OutError = FString::Printf(TEXT("its %d surfaces aren't its %lld layers of %d mips, each whole within its data"), File.Surfaces.Size(), CountLayers(File), File.NumMips);
        return false;
    }

    // The header, whose pitch is a row's of the largest mip, or that whole mip's size for blocks
    const FDDSSurface& Largest = Packed.Surfaces[0];
    const bool         bBlocks = IsBlockCompressed(File.Format);
    const bool         bVolume = File.Dimension == EDDSDimension::Texture3D;
    const bool         bMips   = File.NumMips > 1;
    OutBytes.Reserve(static_cast<int64>(DataSize + HeaderSize + DX10HeaderSize + sizeof(uint32) * (1 + PaletteEntries)));
    AppendUInt32(OutBytes, DDSMagic);
    AppendUInt32(OutBytes, HeaderSize);
    AppendUInt32(OutBytes, HeaderFlagTexture | (bBlocks ? HeaderFlagLinear : HeaderFlagPitch) | (bMips ? HeaderFlagMips : 0) | (bVolume ? HeaderFlagDepth : 0));
    AppendUInt32(OutBytes, static_cast<uint32>(File.Height));
    AppendUInt32(OutBytes, static_cast<uint32>(File.Width));
    AppendUInt32(OutBytes, static_cast<uint32>(bBlocks ? Largest.SlicePitch : Largest.RowPitch));
    AppendUInt32(OutBytes, static_cast<uint32>(File.Depth));
    AppendUInt32(OutBytes, static_cast<uint32>(File.NumMips));

    // Eleven reserved numbers, the tenth of which marks NVIDIA's flags in a legacy pixel format
    const uint32 NVTTFlags = bLegacy ? (File.bSRGB ? PixelNVTTSRGB : 0) | (File.bNormalMap ? PixelNVTTNormal : 0) : 0;
    for (int32 Index = 0; Index < 11; ++Index)
    {
        AppendUInt32(OutBytes, Index == 9 && NVTTFlags != 0 ? MakeFourCC('N', 'V', 'T', 'T') : 0);
    }

    AppendLegacyFormat(OutBytes, bLegacy ? FourCC : MakeFourCC('D', 'X', '1', '0'), Masks, NVTTFlags);
    AppendUInt32(OutBytes, CapsTexture | (bMips ? CapsMips : 0) | (bMips || bVolume || CountLayers(File) > 1 ? CapsComplex : 0));
    AppendUInt32(OutBytes, bVolume ? Caps2Volume : File.bCube ? Caps2Cube | Caps2AllFaces : 0);
    AppendUInt32(OutBytes, 0);
    AppendUInt32(OutBytes, 0);
    AppendUInt32(OutBytes, 0);
    if (!bLegacy)
    {
        AppendUInt32(OutBytes, Format);
        AppendUInt32(OutBytes, static_cast<uint32>(File.Dimension));
        AppendUInt32(OutBytes, File.bCube ? MiscTextureCube : 0);
        AppendUInt32(OutBytes, static_cast<uint32>(File.ArraySize));
        AppendUInt32(OutBytes, static_cast<uint32>(File.AlphaMode));
    }
    else if (File.Format == 0 && File.Masks.Kind == EDDSMaskKind::Palette)
    {
        for (const uint32 Entry : File.Palette)
        {
            AppendUInt32(OutBytes, Entry);
        }
    }

    for (int32 Index = 0; Index < Packed.Surfaces.Size(); ++Index)
    {
        const FDDSSurface& Target  = Packed.Surfaces[Index];
        const FDDSSurface& Surface = File.Surfaces[Index];
        const int64        NumRows = Target.SlicePitch / Target.RowPitch;
        for (int32 Slice = 0; Slice < Target.Depth; ++Slice)
        {
            const uint8* Rows = File.Data.Data() + Surface.Offset + Surface.SlicePitch * Slice;
            for (int64 Row = 0; Row < NumRows; ++Row)
            {
                OutBytes.Append(Rows + Surface.RowPitch * Row, Target.RowPitch);
            }
        }
    }

    return true;
}

bool DDS::WriteFile(const FString& Filename, const FDDSFile& File, FString& OutError, EDDSHeader Header)
{
    TArray64<uint8> Bytes;
    if (!Write(File, Bytes, OutError, Header))
    {
        return false;
    }

    if (!File::WriteFile(Filename, Bytes.Data(), Bytes.Size()))
    {
        OutError = FString(TEXT("the file couldn't be written"));
        return false;
    }

    return true;
}

FString DDS::GetFormatName(const FDDSFile& File)
{
    if (const FDDSFormatInfo* Info = File.Format != 0 ? FindFormatInfo(File.Format) : nullptr)
    {
        return FString(Info->Name);
    }

    static constexpr const CHAR_T* KindNames[] = { TEXT("RGB"), TEXT("luminance"), TEXT("alpha"), TEXT("bump"), TEXT("bump luminance"), TEXT("palette") };
    return FString::Printf(TEXT("legacy %u-bit %s"), File.Masks.BitCount, KindNames[static_cast<int32>(File.Masks.Kind)]);
}

bool DDS::IsBlockCompressed(uint32 Format)
{
    const FDDSFormatInfo* Info = FindFormatInfo(Format);
    return Info && Info->Layout == EDDSLayout::Block;
}

bool DDS::IsHDR(const FDDSFile& File)
{
    const FDDSFormatInfo* Info = File.Format != 0 ? FindFormatInfo(File.Format) : nullptr;
    if (!Info)
    {
        return false;
    }

    if (Info->Layout == EDDSLayout::SharedExponent || Info->Layout == EDDSLayout::PackedFloat || (File.Format >= 94 && File.Format <= 96))
    {
        return true;
    }

    for (const FDDSChannelBits& Channel : Info->Channels)
    {
        if (Channel.Type == EDDSChannelType::Float)
        {
            return true;
        }
    }

    return false;
}

bool DDS::IsSigned(const FDDSFile& File)
{
    const FDDSFormatInfo* Info = File.Format != 0 ? FindFormatInfo(File.Format) : nullptr;
    if (!Info)
    {
        return File.Masks.Kind == EDDSMaskKind::BumpDuDv || File.Masks.Kind == EDDSMaskKind::BumpLuminance;
    }

    if (File.Format == 81 || File.Format == 84)
    {
        return true;
    }

    for (const FDDSChannelBits& Channel : Info->Channels)
    {
        if (Channel.Type == EDDSChannelType::SNorm)
        {
            return true;
        }
    }

    return false;
}

int32 DDS::GetNumChannels(const FDDSFile& File)
{
    const FDDSFormatInfo* Info = File.Format != 0 ? FindFormatInfo(File.Format) : nullptr;
    if (!Info)
    {
        const FDDSMasks& Layout = File.Masks;
        switch (Layout.Kind)
        {
            case EDDSMaskKind::Luminance: return Layout.Masks[3] != 0 ? 2 : 1;
            case EDDSMaskKind::Alpha:     return 1;
            case EDDSMaskKind::Palette:   return 4;
            default:                      return (Layout.Masks[0] != 0) + (Layout.Masks[1] != 0) + (Layout.Masks[2] != 0) + (Layout.Masks[3] != 0);
        }
    }

    if (Info->Layout == EDDSLayout::Block)
    {
        if (File.Format >= 79 && File.Format <= 81)
        {
            return 1;
        }

        if (File.Format >= 82 && File.Format <= 84)
        {
            return 2;
        }

        return File.Format >= 94 && File.Format <= 96 ? 3 : 4;
    }

    int32 Count = 0;
    for (const FDDSChannelBits& Channel : Info->Channels)
    {
        Count += Channel.Type != EDDSChannelType::None ? 1 : 0;
    }

    return Count;
}
