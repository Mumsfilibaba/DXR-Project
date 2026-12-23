#include "TextureAssetTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/AssetMetadata.h>
#include <AssetCore/TextureAssetFactory.h>
#include <Core/Filesystem/File.h>
#include <Core/Math/Float.h>
#include <Core/Math/Math.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/Guid.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/CriticalSection.h>
#include <Core/Platform/PlatformFile.h>
#include <Core/Platform/PlatformThreadMisc.h>
#include <Core/Threading/ScopedLock.h>
#include <FormatDDS/DDS.h>
#include <FormatGIF/GIF.h>
#include <FormatJPEG/JPEG.h>
#include <FormatPNG/PNG.h>
#include <FormatPSD/PSD.h>

#include "TestCommon/TestMacros.h"

#include <cstring>

struct FCompressCall
{
    ETextureFormat SourceFormat;
    ETextureFormat Format;
    int32          NumMips;
};

class FTestBlockCompressor final : public ITextureBlockCompressor
{
    // Blocks of the format's number, and in each mip's last byte the first of the source's
    struct FEncode final : public ITextureBlockEncode
    {
        FEncode(FTestBlockCompressor& InOwner, TArray<FTextureMip>&& InBlocks, int64 InSourceBytes)
            : Owner(InOwner)
            , Blocks(::Move(InBlocks))
            , SourceBytes(InSourceBytes)
            , Order(InOwner.NumBegun++)
        {
            ++Owner.NumUnderWay;
            Owner.BytesUnderWay += SourceBytes;
            Owner.MostUnderWay      = Math::Max(Owner.MostUnderWay, Owner.NumUnderWay);
            Owner.MostBytesUnderWay = Math::Max(Owner.MostBytesUnderWay, Owner.BytesUnderWay);
        }

        virtual ~FEncode()
        {
            --Owner.NumUnderWay;
            Owner.BytesUnderWay -= SourceBytes;
        }

        virtual bool Finish(TArray<FTextureMip>& OutMips, FString& OutError) override
        {
            // Long enough for the textures after the first to be built, so there's something to begin while it's under way
            if (Order == 0 && Owner.FirstFinishDelay > 0)
            {
                FPlatformThreadMisc::Sleep(FTimespan::Milliseconds(Owner.FirstFinishDelay));
            }

            Owner.bInOrder = Owner.bInOrder && Order == Owner.NumFinished;
            ++Owner.NumFinished;
            if (Owner.FailFinishing == Order)
            {
                OutError = TEXT("the test compressor says to fail later");
                return false;
            }

            OutMips = ::Move(Blocks);
            return true;
        }

        FTestBlockCompressor& Owner;
        TArray<FTextureMip>   Blocks;
        int64                 SourceBytes;
        int32                 Order;
    };

public:
    virtual TUniquePtr<ITextureBlockEncode> Begin(ETextureFormat SourceFormat, const TArray<FTextureMip>& Mips, ETextureFormat Format, FString& OutError) override
    {
        Calls.Add({ SourceFormat, Format, Mips.Size() });
        LastMips = Mips;
        if (bFail)
        {
            OutError = TEXT("the test compressor says to fail");
            return nullptr;
        }

        int64               SourceBytes = 0;
        TArray<FTextureMip> Blocks;
        for (const FTextureMip& Mip : Mips)
        {
            FTextureMip& MipBlocks = Blocks.Emplace();
            MipBlocks.Width  = Mip.Width;
            MipBlocks.Height = Mip.Height;
            MipBlocks.Data.Reset(TextureAssets::GetMipSize(Format, Mip.Width, Mip.Height), static_cast<uint8>(Format));
            MipBlocks.Data.Last() = Mip.Data[0];
            SourceBytes += Mip.Data.Size();
        }

        return MakeUniquePtr<FEncode>(*this, ::Move(Blocks), SourceBytes);
    }

    TArray<FCompressCall> Calls;
    TArray<FTextureMip>   LastMips;
    int64                 BytesUnderWay     = 0;
    int64                 MostBytesUnderWay = 0;
    int32                 NumBegun          = 0;
    int32                 NumFinished       = 0;
    int32                 NumUnderWay       = 0;
    int32                 MostUnderWay      = 0;
    int32                 FailFinishing     = -1;
    int32                 FirstFinishDelay  = 0;
    bool                  bInOrder          = true;
    bool                  bFail             = false;
};

static bool WriteBytes(const FString& Filename, const TArray<uint8>& Bytes)
{
    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
    return FileHandle && FileHandle->Write(Bytes.Data(), static_cast<uint32>(Bytes.Size())) == Bytes.Size();
}

static void AppendUInt32(TArray<uint8>& Bytes, uint32 Value)
{
    for (int32 Byte = 0; Byte < 4; ++Byte)
    {
        Bytes.Add(static_cast<uint8>(Value >> (8 * Byte)));
    }
}

// A DDS with the DX10 header: a DXGI format, its size and mips, six faces a layer for a cube map, and the surfaces after
static TArray<uint8> MakeDDS(uint32 Format, uint32 Width, uint32 Height, uint32 NumMips, bool bCube, uint32 ArraySize, const TArray<uint8>& Payload, uint32 AlphaMode = 0)
{
    TArray<uint8> Bytes;
    AppendUInt32(Bytes, 0x20534444);
    AppendUInt32(Bytes, 124);
    AppendUInt32(Bytes, 0x1007 | (NumMips > 1 ? 0x20000 : 0));
    AppendUInt32(Bytes, Height);
    AppendUInt32(Bytes, Width);
    AppendUInt32(Bytes, 0);
    AppendUInt32(Bytes, 0);
    AppendUInt32(Bytes, NumMips);
    for (int32 Index = 0; Index < 11; ++Index)
    {
        AppendUInt32(Bytes, 0);
    }

    AppendUInt32(Bytes, 32);
    AppendUInt32(Bytes, 0x4);
    AppendUInt32(Bytes, 0x30315844);
    for (int32 Index = 0; Index < 5; ++Index)
    {
        AppendUInt32(Bytes, 0);
    }

    AppendUInt32(Bytes, 0x1000);
    for (int32 Index = 0; Index < 4; ++Index)
    {
        AppendUInt32(Bytes, 0);
    }

    AppendUInt32(Bytes, Format);
    AppendUInt32(Bytes, 3);
    AppendUInt32(Bytes, bCube ? 0x4 : 0);
    AppendUInt32(Bytes, ArraySize);
    AppendUInt32(Bytes, AlphaMode);
    Bytes.Append(Payload);
    return Bytes;
}

// Bytes counting up from First, to tell each block of a test file apart
static TArray<uint8> MakeCounting(int32 Count, uint8 First)
{
    TArray<uint8> Bytes;
    for (int32 Index = 0; Index < Count; ++Index)
    {
        Bytes.Add(static_cast<uint8>(First + Index));
    }

    return Bytes;
}

static bool HasBytes(const FTextureMip& Mip, const TArray<uint8>& Source, int32 Offset)
{
    return Offset + Mip.Data.Size() <= Source.Size() && Memory::Memcmp(Mip.Data.Data(), Source.Data() + Offset, Mip.Data.Size()) == 0;
}

static bool WritePng(const FString& Filename, int32 Width, int32 Height, const TArray<uint8>& Pixels)
{
    FString Error;
    return PNG::WriteFile(Filename, FImageView(Pixels.Data(), Width, Height), Error);
}

static bool WriteGreyTga(const FString& Filename, int32 Width, int32 Height, const TArray<uint8>& Values)
{
    TArray<uint8> Bytes = { 0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    Bytes.Add(static_cast<uint8>(Width & 0xFF));
    Bytes.Add(static_cast<uint8>(Width >> 8));
    Bytes.Add(static_cast<uint8>(Height & 0xFF));
    Bytes.Add(static_cast<uint8>(Height >> 8));
    Bytes.Add(8);
    Bytes.Add(0x20);
    Bytes.Append(Values);
    return WriteBytes(Filename, Bytes);
}

// A DDS of R8G8_UNORM through its DX10 header, Width by Height texels of Red and Green
static bool WriteRedGreenDDS(const FString& Filename, int32 Width, int32 Height, uint8 Red, uint8 Green)
{
    TArray<uint8> Bytes;
    const auto Put32 = [&Bytes](uint32 Value)
    {
        for (int32 Shift = 0; Shift < 32; Shift += 8)
        {
            Bytes.Add(static_cast<uint8>(Value >> Shift));
        }
    };

    // The magic, the header's size, flags (caps, height, width, pixel format), height, width, pitch, depth and one mip, then its reserved words
    for (uint32 Value : { 0x20534444u, 124u, 0x1007u, static_cast<uint32>(Height), static_cast<uint32>(Width), static_cast<uint32>(Width * 2), 0u, 1u })
    {
        Put32(Value);
    }

    for (int32 Index = 0; Index < 11; ++Index)
    {
        Put32(0);
    }

    // The pixel format, a FourCC of DX10; the caps, a texture; then the DX10 header: R8G8_UNORM, a 2D texture of one layer
    for (uint32 Value : { 32u, 0x4u, 0x30315844u, 0u, 0u, 0u, 0u, 0u, 0x1000u, 0u, 0u, 0u, 0u, 49u, 3u, 0u, 1u, 0u })
    {
        Put32(Value);
    }

    for (int32 Texel = 0; Texel < Width * Height; ++Texel)
    {
        Bytes.Add(Red);
        Bytes.Add(Green);
    }

    return WriteBytes(Filename, Bytes);
}

static bool WriteHdr(const FString& Filename, int32 Width, int32 Height)
{
    const FString Header = FString::Printf(TEXT("#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y %d +X %d\n"), Height, Width);

    TArray<uint8> Bytes;
    for (int32 Index = 0; Index < Header.Length(); ++Index)
    {
        Bytes.Add(static_cast<uint8>(Header[Index]));
    }

    for (int32 Index = 0; Index < Width * Height; ++Index)
    {
        Bytes.Append({ 128, 64, 32, 130 });
    }

    return WriteBytes(Filename, Bytes);
}

// A Radiance picture of GetTexel(X, Y, OutTexel)'s texels, each scanline's components written as runs, or for a width run-length encoding
// can't hold, each texel followed by markers repeating it, so banded pictures stay small
template<typename GetTexelType>
static bool WriteRadiance(const FString& Filename, int32 Width, int32 Height, const GetTexelType& GetTexel)
{
    const FString Header = FString::Printf(TEXT("#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y %d +X %d\n"), Height, Width);

    TArray<uint8> Bytes;
    for (int32 Index = 0; Index < Header.Length(); ++Index)
    {
        Bytes.Add(static_cast<uint8>(Header[Index]));
    }

    TArray<uint8> Texels;
    Texels.ResizeUninitialized(Width * 4);
    for (int32 Y = 0; Y < Height; ++Y)
    {
        for (int32 X = 0; X < Width; ++X)
        {
            GetTexel(X, Y, &Texels[X * 4]);
        }

        if (Width < 8 || Width > 0x7FFF)
        {
            for (int32 X = 0; X < Width;)
            {
                Bytes.Append(&Texels[X * 4], 4);
                int32 Repeats = 0;
                while (X + 1 + Repeats < Width && Memory::Memcmp(&Texels[(X + 1 + Repeats) * 4], &Texels[X * 4], 4) == 0)
                {
                    ++Repeats;
                }

                for (int32 Count = Repeats; Count > 0; Count >>= 8)
                {
                    Bytes.Append({ 1, 1, 1, static_cast<uint8>(Count & 255) });
                }

                X += 1 + Repeats;
            }

            continue;
        }

        Bytes.Append({ 2, 2, static_cast<uint8>(Width >> 8), static_cast<uint8>(Width & 255) });
        for (int32 Component = 0; Component < 4; ++Component)
        {
            for (int32 X = 0; X < Width;)
            {
                int32 Run = 1;
                while (X + Run < Width && Run < 127 && Texels[(X + Run) * 4 + Component] == Texels[X * 4 + Component])
                {
                    ++Run;
                }

                Bytes.Append({ static_cast<uint8>(128 + Run), Texels[X * 4 + Component] });
                X += Run;
            }
        }
    }

    return WriteBytes(Filename, Bytes);
}

// What a texel of a picture shrunk to Width by Height should be: the source's values, each weighted by how much of the texel's area it covers
template<typename GetValueType>
static double GetAreaAverage(int32 SourceWidth, int32 SourceHeight, int32 Width, int32 Height, int32 X, int32 Y, int32 Channel, const GetValueType& GetValue)
{
    const double ScaleX = double(SourceWidth) / double(Width);
    const double ScaleY = double(SourceHeight) / double(Height);
    const double Left   = X * ScaleX;
    const double Right  = (X + 1) * ScaleX;
    const double Top    = Y * ScaleY;
    const double Bottom = (Y + 1) * ScaleY;

    double Sum = 0.0;
    for (int32 SourceY = static_cast<int32>(Top); SourceY < SourceHeight && SourceY < Bottom; ++SourceY)
    {
        for (int32 SourceX = static_cast<int32>(Left); SourceX < SourceWidth && SourceX < Right; ++SourceX)
        {
            const double Covered = (Math::Min(double(SourceX + 1), Right) - Math::Max(double(SourceX), Left)) * (Math::Min(double(SourceY + 1), Bottom) - Math::Max(double(SourceY), Top));
            Sum += Covered * GetValue(SourceX, SourceY, Channel);
        }
    }

    return Sum / (ScaleX * ScaleY);
}

// The panorama tests' picture: mantissas of 128 or more, exponent 129, so values from 1 to 2
static void GetPanoramaTexel(int32 X, int32 Y, uint8* OutTexel)
{
    OutTexel[0] = static_cast<uint8>(128 + (X * 5 + Y * 3) % 128);
    OutTexel[1] = static_cast<uint8>(128 + (X * X + Y) % 128);
    OutTexel[2] = static_cast<uint8>(128 + (Y * 7) % 128);
    OutTexel[3] = 129;
}

// A texel's value as the reader gives it: exponent 129 makes a mantissa M stand for M / 128, and alpha is 1
template<void (*GetTexel)(int32, int32, uint8*)>
static double GetTexelValue(int32 X, int32 Y, int32 Channel)
{
    uint8 Texel[4];
    GetTexel(X, Y, Texel);
    return Channel == 3 ? 1.0 : double(Texel[Channel]) / 128.0;
}

// The large panoramas' picture: bands 125 texels wide and 1250 tall, so each scanline is a few hundred runs
static void GetBandedTexel(int32 X, int32 Y, uint8* OutTexel)
{
    const int32 Column = X / 125;
    const int32 Row    = Y / 1250;
    OutTexel[0] = static_cast<uint8>(128 + (Column * 37) % 128);
    OutTexel[1] = static_cast<uint8>(128 + (Column * 11 + Row * 29) % 128);
    OutTexel[2] = static_cast<uint8>(128 + (Row * 53) % 128);
    OutTexel[3] = 129;
}

static bool BuildPanorama(const FString& SourcePath, int32 PanoramaWidth, FTextureAssetData& OutTexture, TArray<FString>* OutWarnings = nullptr, const FString& Layer = FString(),
    FString* OutError = nullptr)
{
    TArray<FTextureBuildJob> Jobs;
    Jobs.Emplace().SourcePath = SourcePath;
    Jobs[0].bPanorama     = true;
    Jobs[0].PanoramaWidth = PanoramaWidth;

    FTextureImportSettings Settings;
    Settings.Usage         = ETextureUsage::HDR;
    Settings.bSRGB         = false;
    Settings.bCompress     = false;
    Settings.bGenerateMips = false;
    Settings.Layer         = Layer;
    Jobs[0].Settings       = FTextureAssetFactory::WriteSettings(Settings);

    FTextureAssetFactory Factory;
    FString              Error;
    const bool           bBuilt = Factory.BuildTextures(Jobs) && TextureAssets::Read(Jobs[0].Data, OutTexture, Error);
    if (OutError)
    {
        *OutError = Jobs[0].Error;
    }

    if (OutWarnings)
    {
        *OutWarnings = Jobs[0].Warnings;
    }

    return bBuilt && OutTexture.Mips.Size() == 1;
}

static TArray<uint8> MakeGradient(int32 Width, int32 Height)
{
    TArray<uint8> Pixels;
    for (int32 Y = 0; Y < Height; ++Y)
    {
        for (int32 X = 0; X < Width; ++X)
        {
            Pixels.Append({ static_cast<uint8>(X), static_cast<uint8>(Y), static_cast<uint8>(X + Y), 255 });
        }
    }

    return Pixels;
}

// A version 2 ICC profile of a header and one desc tag, as the colour warnings read it
static TArray<uint8> MakeICCProfile(const char* ColorSpace, const char* Description)
{
    const uint32  Length = static_cast<uint32>(std::strlen(Description)) + 1;
    TArray<uint8> Profile;
    Profile.Resize(144);
    Memory::Memzero(Profile.Data(), 144);
    const auto WriteBig = [&Profile](int32 Offset, uint32 Value)
    {
        for (int32 Index = 0; Index < 4; ++Index)
        {
            Profile[Offset + Index] = static_cast<uint8>(Value >> (24 - Index * 8));
        }
    };

    Profile[8] = 2;
    Memory::Memcpy(&Profile[16], ColorSpace, 4);
    Memory::Memcpy(&Profile[36], "acsp", 4);
    WriteBig(128, 1);
    Memory::Memcpy(&Profile[132], "desc", 4);
    WriteBig(136, 144);
    WriteBig(140, 12 + Length);
    Profile.Resize(144 + 12 + Length);
    Memory::Memzero(&Profile[144], 12 + Length);
    Memory::Memcpy(&Profile[144], "desc", 4);
    WriteBig(152, Length);
    Memory::Memcpy(&Profile[156], Description, Length - 1);
    WriteBig(0, static_cast<uint32>(Profile.Size()));
    return Profile;
}

// A little-endian Exif block whose first IFD holds the orientation alone
static TArray<uint8> MakeExifOrientation(uint16 Orientation)
{
    const uint8 Bytes[26] = { 'I', 'I', 42, 0, 8, 0, 0, 0, 1, 0, 0x12, 0x01, 3, 0, 1, 0, 0, 0, static_cast<uint8>(Orientation), 0, 0, 0, 0, 0, 0, 0 };
    TArray<uint8> Block;
    Block.Append(Bytes, 26);
    return Block;
}

// A JPEG's bytes with a marker segment, its header and payload, put straight after SOI
static TArray<uint8> InsertJPEGSegment(const TArray<uint8>& JPEG, uint8 Marker, const char* Header, int32 HeaderSize, const TArray<uint8>& Payload)
{
    const int32   Length = 2 + HeaderSize + Payload.Size();
    TArray<uint8> Bytes;
    Bytes.Append(JPEG.Data(), 2);
    Bytes.Add(0xFF);
    Bytes.Add(Marker);
    Bytes.Add(static_cast<uint8>(Length >> 8));
    Bytes.Add(static_cast<uint8>(Length));
    Bytes.Append(reinterpret_cast<const uint8*>(Header), HeaderSize);
    Bytes.Append(Payload);
    Bytes.Append(JPEG.Data() + 2, JPEG.Size() - 2);
    return Bytes;
}

// A PNG's bytes with a chunk put straight after IHDR, which ends 33 bytes in
static TArray<uint8> InsertPNGChunk(const TArray<uint8>& PNG, const char* Type, const TArray<uint8>& Data)
{
    TArray<uint8> Chunk;
    for (int32 Shift = 24; Shift >= 0; Shift -= 8)
    {
        Chunk.Add(static_cast<uint8>(uint32(Data.Size()) >> Shift));
    }

    Chunk.Append(reinterpret_cast<const uint8*>(Type), 4);
    Chunk.Append(Data);
    const uint32 Sum = CRC32::Generate(Chunk.Data() + 4, static_cast<uint64>(Chunk.Size() - 4));
    for (int32 Shift = 24; Shift >= 0; Shift -= 8)
    {
        Chunk.Add(static_cast<uint8>(Sum >> Shift));
    }

    TArray<uint8> Bytes;
    Bytes.Append(PNG.Data(), 33);
    Bytes.Append(Chunk);
    Bytes.Append(PNG.Data() + 33, PNG.Size() - 33);
    return Bytes;
}

static TArray<FString> BuildWarnings(const FTextureAssetFactory& Factory, const FString& SourcePath, const FJsonValue& Settings, bool bPanorama = false)
{
    TArray<FTextureBuildJob> Jobs;
    Jobs.Emplace().SourcePath = SourcePath;
    Jobs[0].Settings  = Settings;
    Jobs[0].bPanorama = bPanorama;
    Factory.BuildTextures(Jobs);
    return Jobs[0].Error.IsEmpty() ? Jobs[0].Warnings : TArray<FString>({ FString(TEXT("ERROR ")) + Jobs[0].Error });
}

static bool HasWarning(const TArray<FString>& Warnings, const CHAR_T* First, const CHAR_T* Second)
{
    return Warnings.ContainsWithPredicate([First, Second](const FString& Warning) { return Warning.Contains(First) && Warning.Contains(Second); });
}

// One BC3 block's stored values: 5-bit red, 6-bit green, 5-bit blue and 8-bit alpha, the whole block that colour
struct FBC3Block
{
    uint8 Red5   = 0;
    uint8 Green6 = 0;
    uint8 Blue5  = 0;
    uint8 Alpha  = 0;
};

// A legacy DDS of 16-byte blocks in a row under FourCC, written field by field, optionally marked a normal map by NVIDIA's flag, and
// optionally with its whole mip chain, each smaller mip one more of the first block
static TArray<uint8> MakeLegacyBlockDDS(const char* FourCC, const TArray<uint8>& BlockBytes, bool bNVTTNormal = false, bool bMips = false)
{
    const int32   NumBlocks = BlockBytes.Size() / 16;
    TArray<uint8> Bytes;
    Bytes.Resize(128);
    Memory::Memzero(Bytes.Data(), 128);
    const auto Write = [&Bytes](int32 Offset, uint32 Value)
    {
        for (int32 Index = 0; Index < 4; ++Index)
        {
            Bytes[Offset + Index] = static_cast<uint8>(Value >> (Index * 8));
        }
    };

    Memory::Memcpy(Bytes.Data(), "DDS ", 4);
    Write(4, 124);
    int32 NumMips = 1;
    while (bMips && (4 * NumBlocks) >> NumMips > 0)
    {
        ++NumMips;
    }

    Write(8, 0x1 | 0x2 | 0x4 | 0x1000 | (bMips ? 0x20000 : 0));
    Write(12, 4);
    Write(16, 4 * NumBlocks);
    Write(28, NumMips);
    Write(76, 32);
    Write(80, 0x4 | (bNVTTNormal ? 0x80000000u : 0u));
    Memory::Memcpy(&Bytes[84], FourCC, 4);
    Write(108, 0x1000 | (bMips ? 0x400008 : 0));
    if (bNVTTNormal)
    {
        Memory::Memcpy(&Bytes[68], "NVTT", 4);
    }

    Bytes.Append(BlockBytes);
    for (int32 Mip = 1; Mip < NumMips; ++Mip)
    {
        Bytes.Append(Bytes.Data() + 128, 16);
    }

    return Bytes;
}

// The same with BC3 blocks, each 4x4 block one colour: alpha from its first endpoint, colour from a 5:6:5 endpoint
static TArray<uint8> MakeLegacyBC3DDS(const char* FourCC, const TArray<FBC3Block>& Blocks, bool bNVTTNormal = false, bool bMips = false)
{
    TArray<uint8> BlockBytes;
    for (const FBC3Block& Block : Blocks)
    {
        const uint16 Color = static_cast<uint16>((uint32(Block.Red5) << 11) | (uint32(Block.Green6) << 5) | uint32(Block.Blue5));
        const uint8  Data[16] = { Block.Alpha, Block.Alpha, 0, 0, 0, 0, 0, 0, static_cast<uint8>(Color), static_cast<uint8>(Color >> 8),
                                  static_cast<uint8>(Color), static_cast<uint8>(Color >> 8), 0, 0, 0, 0 };
        BlockBytes.Append(Data, 16);
    }

    return MakeLegacyBlockDDS(FourCC, BlockBytes, bNVTTNormal, bMips);
}

static uint8 Expand5(uint8 Value)
{
    return static_cast<uint8>((Value * 255 + 15) / 31);
}

static uint8 Expand6(uint8 Value)
{
    return static_cast<uint8>((Value * 255 + 31) / 63);
}

// The blue a normal map's rebuilt z gives for its x and y bytes
static uint8 GetRebuiltZ(uint8 X, uint8 Y)
{
    const float NormalX = X / 127.5f - 1.0f;
    const float NormalY = Y / 127.5f - 1.0f;
    const float Z       = Math::Sqrt(Math::Max(1.0f - NormalX * NormalX - NormalY * NormalY, 0.0f));
    return static_cast<uint8>(Math::Clamp(Z * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
}

// Each block's first texel in the top mip, which is the block's colour throughout; Expected holds four bytes a block
static bool HasBlockTexels(const FTextureAssetData& Texture, const TArray<uint8>& Expected)
{
    const int32 NumBlocks = Expected.Size() / 4;
    if (Texture.Format != ETextureFormat::R8G8B8A8_UNorm || Texture.Mips.IsEmpty() || Texture.Mips[0].Width != 4 * NumBlocks)
    {
        return false;
    }

    for (int32 Block = 0; Block < NumBlocks; ++Block)
    {
        for (int32 Channel = 0; Channel < 4; ++Channel)
        {
            if (Texture.Mips[0].Data[Block * 16 + Channel] != Expected[Block * 4 + Channel])
            {
                return false;
            }
        }
    }

    return true;
}

// The share of an RGBA8 mip's texels whose Channel reaches Cutoff
static double GetMipCoverage(const FTextureMip& Mip, int32 Channel, int32 Cutoff)
{
    const int64 Texels  = int64(Mip.Width) * Mip.Height;
    int64       Passing = 0;
    for (int64 Texel = 0; Texel < Texels; ++Texel)
    {
        Passing += Mip.Data[Texel * 4 + Channel] >= Cutoff ? 1 : 0;
    }

    return Texels > 0 ? double(Passing) / double(Texels) : 0.0;
}

// The largest difference between a texture's top coverage and its mips', over the mips of at least MinTexels
static double GetCoverageDrift(const FTextureAssetData& Texture, int32 Cutoff, int64 MinTexels)
{
    const double Top   = GetMipCoverage(Texture.Mips[0], 3, Cutoff);
    double       Drift = 0.0;
    for (const FTextureMip& Mip : Texture.Mips)
    {
        if (int64(Mip.Width) * Mip.Height >= MinTexels)
        {
            Drift = Math::Max(Drift, Math::Abs(GetMipCoverage(Mip, 3, Cutoff) - Top));
        }
    }

    return Drift;
}

static bool HaveSameMips(const FTextureAssetData& A, const FTextureAssetData& B)
{
    if (A.Format != B.Format || A.Mips.Size() != B.Mips.Size())
    {
        return false;
    }

    for (int32 Index = 0; Index < A.Mips.Size(); ++Index)
    {
        if (A.Mips[Index].Width != B.Mips[Index].Width || A.Mips[Index].Height != B.Mips[Index].Height || A.Mips[Index].Data.Size() != B.Mips[Index].Data.Size() ||
            Memory::Memcmp(A.Mips[Index].Data.Data(), B.Mips[Index].Data.Data(), A.Mips[Index].Data.Size()) != 0)
        {
            return false;
        }
    }

    return true;
}

// A little-endian TIFF of grey pages one row high, one strip each, chained in order
static TArray<uint8> MakeGreyPages(const TArray<TArray<uint8>>& Rows)
{
    TArray<uint8> Bytes = { 'I', 'I', 42, 0 };
    AppendUInt32(Bytes, 8);
    for (int32 Page = 0; Page < Rows.Size(); ++Page)
    {
        // Seven entries of 12 bytes after their count, the next page's offset, then the row, padded to a word
        const uint32 Start  = static_cast<uint32>(Bytes.Size());
        const uint32 Sample = Start + 2 + 7 * 12 + 4;
        const uint32 Width  = static_cast<uint32>(Rows[Page].Size());
        const uint16 Tags[7]   = { 256, 257, 258, 262, 273, 277, 279 };
        const uint32 Fields[7] = { Width, 1, 8, 1, Sample, 1, Width };
        Bytes.Add(7);
        Bytes.Add(0);
        for (int32 Entry = 0; Entry < 7; ++Entry)
        {
            Bytes.Add(static_cast<uint8>(Tags[Entry]));
            Bytes.Add(static_cast<uint8>(Tags[Entry] >> 8));
            Bytes.Add(Tags[Entry] == 273 || Tags[Entry] == 279 ? 4 : 3);
            Bytes.Add(0);
            AppendUInt32(Bytes, 1);
            AppendUInt32(Bytes, Fields[Entry]);
        }

        const uint32 Padded = (Width + 3) & ~3u;
        AppendUInt32(Bytes, Page + 1 < Rows.Size() ? Sample + Padded : 0);
        Bytes.Append(Rows[Page]);
        for (uint32 Pad = Width; Pad < Padded; ++Pad)
        {
            Bytes.Add(0);
        }
    }

    return Bytes;
}

// An uncompressed OpenEXR of one scanline part with FLOAT channels, A, B, G and R unless Names gives others in the order files keep them,
// written to disk a line at a time, as it can be past 2 GB; GetValue takes a channel counted from the last, so R is 0
template<typename GetValueType>
static bool WriteFloatEXR(const FString& Filename, int32 Width, int32 Height, const GetValueType& GetValue, const TArray<const char*>& Names = { "A", "B", "G", "R" })
{
    const int32   NumChannels = Names.Size();
    TArray<uint8> Header = { 0x76, 0x2F, 0x31, 0x01, 2, 0, 0, 0 };
    const auto AppendAttribute = [&Header](const char* Name, const char* Type, const TArray<uint8>& Value)
    {
        Header.Append(reinterpret_cast<const uint8*>(Name), static_cast<int32>(strlen(Name)) + 1);
        Header.Append(reinterpret_cast<const uint8*>(Type), static_cast<int32>(strlen(Type)) + 1);
        AppendUInt32(Header, static_cast<uint32>(Value.Size()));
        Header.Append(Value);
    };

    TArray<uint8> Channels;
    for (const char* Name : Names)
    {
        Channels.Append(reinterpret_cast<const uint8*>(Name), static_cast<int32>(strlen(Name)) + 1);
        Channels.Append({ 2, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 });
    }

    Channels.Add(0);
    TArray<uint8> Window;
    for (uint32 Value : { 0u, 0u, static_cast<uint32>(Width - 1), static_cast<uint32>(Height - 1) })
    {
        AppendUInt32(Window, Value);
    }

    const float   One    = 1.0f;
    const float   Zero[] = { 0.0f, 0.0f };
    TArray<uint8> AspectBytes(reinterpret_cast<const uint8*>(&One), 4);
    AppendAttribute("channels", "chlist", Channels);
    AppendAttribute("compression", "compression", { 0 });
    AppendAttribute("dataWindow", "box2i", Window);
    AppendAttribute("displayWindow", "box2i", Window);
    AppendAttribute("lineOrder", "lineOrder", { 0 });
    AppendAttribute("pixelAspectRatio", "float", AspectBytes);
    AppendAttribute("screenWindowCenter", "v2f", TArray<uint8>(reinterpret_cast<const uint8*>(Zero), 8));
    AppendAttribute("screenWindowWidth", "float", AspectBytes);
    Header.Add(0);

    // Each line is its y, its size and its channels' floats in turn, after the table of where each starts
    const int64     LineSize = int64(Width) * NumChannels * 4;
    TArray<uint64>  Offsets;
    for (int32 Y = 0; Y < Height; ++Y)
    {
        Offsets.Add(static_cast<uint64>(Header.Size()) + uint64(Height) * 8 + uint64(Y) * uint64(8 + LineSize));
    }

    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Filename);
    bool bWritten = Handle && Handle->Write(Header.Data(), static_cast<uint32>(Header.Size())) == Header.Size() &&
                    Handle->Write(reinterpret_cast<const uint8*>(Offsets.Data()), static_cast<uint32>(Offsets.Size() * 8)) == Offsets.Size() * 8;

    TArray<uint8> Line;
    Line.ResizeUninitialized(static_cast<int32>(8 + LineSize));
    for (int32 Y = 0; bWritten && Y < Height; ++Y)
    {
        const uint32 Size = static_cast<uint32>(LineSize);
        Memory::Memcpy(&Line[0], &Y, 4);
        Memory::Memcpy(&Line[4], &Size, 4);
        for (int32 Channel = 0; Channel < NumChannels; ++Channel)
        {
            for (int32 X = 0; X < Width; ++X)
            {
                const float Value = static_cast<float>(GetValue(X, Y, NumChannels - 1 - Channel));
                Memory::Memcpy(&Line[8 + (Channel * Width + X) * 4], &Value, 4);
            }
        }

        bWritten = Handle->Write(Line.Data(), static_cast<uint32>(Line.Size())) == Line.Size();
    }

    return bWritten;
}

// A copy of an OpenEXR with other values in every attribute of a name and type, from the first or a later one on
static bool WritePatchedEXR(const FString& Source, const FString& Filename, const char* Attribute, const char* Type, const TArray<int32>& Values, int32 First = 0)
{
    TArray<uint8>           Bytes;
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Source);
    if (!Handle || !File::ReadFile(Handle.Get(), Bytes))
    {
        return false;
    }

    // The name and type end in a zero each, and a 4-byte size comes before the value
    const int32 NameSize  = static_cast<int32>(std::strlen(Attribute)) + 1;
    const int32 TypeSize  = static_cast<int32>(std::strlen(Type)) + 1;
    const int32 ValueSize = Values.Size() * 4;
    int32       NumFound  = 0;
    for (int32 At = 0; At + NameSize + TypeSize + 4 + ValueSize <= Bytes.Size(); ++At)
    {
        if (std::memcmp(&Bytes[At], Attribute, NameSize) == 0 && std::memcmp(&Bytes[At + NameSize], Type, TypeSize) == 0)
        {
            if (NumFound >= First)
            {
                Memory::Memcpy(&Bytes[At + NameSize + TypeSize + 4], Values.Data(), ValueSize);
            }

            ++NumFound;
        }
    }

    return NumFound > First && WriteBytes(Filename, Bytes);
}

static bool ReadTextureAsset(const FString& DiskPath, FTextureAssetData& OutTexture, FAssetMetadata& OutMetadata, TArray<uint8>& OutThumbnail)
{
    FAssetFileReader Reader;
    TArray64<uint8>  Data;
    FString          Error;

    return Reader.Open(DiskPath, Error)
        && Reader.ReadChunk(AssetChunk::Data, Data, Error)
        && Reader.ReadChunk(AssetChunk::Thumbnail, OutThumbnail, Error)
        && TextureAssets::Read(Data, OutTexture, Error)
        && AssetMetadata::ReadFromFile(DiskPath, OutMetadata, Error);
}

static bool BuildOne(const FTextureAssetFactory& Factory, const FString& SourcePath, const FJsonValue& Settings, FTextureAssetData& OutTexture, FString* OutError = nullptr, bool bPanorama = false)
{
    TArray<FTextureBuildJob> Jobs;
    Jobs.Emplace().SourcePath = SourcePath;
    Jobs[0].Settings  = Settings;
    Jobs[0].bPanorama = bPanorama;

    FString Error;
    const bool bResult = Factory.BuildTextures(Jobs) && TextureAssets::Read(Jobs[0].Data, OutTexture, Error);
    if (OutError)
    {
        *OutError = Jobs[0].Error;
    }

    return bResult;
}

// A Radiance header of non-square pixels and no pixels after it, which warns as it's measured and then can't be decoded
static TArray<uint8> MakeHeaderOnlyHdr()
{
    const FString Header = TEXT("#?RADIANCE\nFORMAT=32-bit_rle_rgbe\nPIXASPECT=2\n\n-Y 1 +X 1\n");
    TArray<uint8> Bytes;
    for (int32 Index = 0; Index < Header.Length(); ++Index)
    {
        Bytes.Add(static_cast<uint8>(Header[Index]));
    }

    return Bytes;
}

static FJsonValue MakeSettings(const CHAR_T* Name, const FJsonValue& Value)
{
    FJsonValue Settings = FJsonValue::MakeObject();
    Settings.AddMember(Name, FJsonValue(Value));
    return Settings;
}

static FString GetString(const FJsonValue& Object, const CHAR_T* Name)
{
    FString           Text;
    const FJsonValue* Value = Object.Find(Name);
    return (Value && Value->TryGetString(Text)) ? Text : FString();
}

static int32 ReadBigEndian32(const TArray<uint8>& Bytes, int32 Offset)
{
    return (Bytes[Offset] << 24) | (Bytes[Offset + 1] << 16) | (Bytes[Offset + 2] << 8) | Bytes[Offset + 3];
}

static uint16 ReadHalf(const FTextureMip& Mip, int32 Index)
{
    return reinterpret_cast<const uint16*>(Mip.Data.Data())[Index];
}

static float ReadHalfFloat(const FTextureMip& Mip, int32 Index)
{
    FFloat16 Half;
    Half.Encoded = ReadHalf(Mip, Index);
    return Half.GetFloat();
}

// Every texel in every RowStep'th row, and the last, matches its area average within a half float's precision
template<typename GetValueType>
static bool MatchesShrunk(const FTextureMip& Mip, int32 SourceWidth, int32 SourceHeight, int32 RowStep, const GetValueType& GetValue)
{
    const auto MatchesRow = [&](int32 Y)
    {
        for (int32 X = 0; X < Mip.Width; ++X)
        {
            for (int32 Channel = 0; Channel < 4; ++Channel)
            {
                const double Expected = GetAreaAverage(SourceWidth, SourceHeight, Mip.Width, Mip.Height, X, Y, Channel, GetValue);
                if (Math::Abs(double(ReadHalfFloat(Mip, (Y * Mip.Width + X) * 4 + Channel)) - Expected) > Math::Max(2.0e-3, Math::Abs(Expected) * 1.0e-3))
                {
                    return false;
                }
            }
        }

        return true;
    };

    for (int32 Y = 0; Y < Mip.Height; Y += RowStep)
    {
        if (!MatchesRow(Y))
        {
            return false;
        }
    }

    return MatchesRow(Mip.Height - 1);
}

static double EncodeSRGB(double Value)
{
    Value = Math::Clamp(Value, 0.0, 1.0);
    return Value <= 0.0031308 ? Value * 12.92 : 1.055 * Math::Pow(Value, 1.0 / 2.4) - 0.055;
}

static double DecodeSRGB(double Value)
{
    return Value <= 0.04045 ? Value / 12.92 : Math::Pow((Value + 0.055) / 1.055, 2.4);
}

// Whether each mip of an RGBA8 texture is, within one level, the exact area average of the mip above it as stored: colour in linear light
// for sRGB, a normal map's vectors averaged and renormalised, everything else as it is
static bool MipsAreAreaAverages(const FTextureAssetData& Texture, bool bSRGB, bool bNormal)
{
    for (int32 Index = 1; Index < Texture.Mips.Size(); ++Index)
    {
        const FTextureMip& Parent = Texture.Mips[Index - 1];
        const FTextureMip& Mip    = Texture.Mips[Index];
        const auto Decode = [&Parent, bSRGB, bNormal](int32 X, int32 Y, int32 Channel)
        {
            const double Value = Parent.Data[(int64(Y) * Parent.Width + X) * 4 + Channel] / 255.0;
            return Channel == 3 ? Value : (bNormal ? Value * 2.0 - 1.0 : (bSRGB ? DecodeSRGB(Value) : Value));
        };

        for (int32 Y = 0; Y < Mip.Height; ++Y)
        {
            for (int32 X = 0; X < Mip.Width; ++X)
            {
                double Average[4];
                for (int32 Channel = 0; Channel < 4; ++Channel)
                {
                    Average[Channel] = GetAreaAverage(Parent.Width, Parent.Height, Mip.Width, Mip.Height, X, Y, Channel, Decode);
                }

                const double Length = Math::Sqrt(Average[0] * Average[0] + Average[1] * Average[1] + Average[2] * Average[2]);
                for (int32 Channel = 0; Channel < 4; ++Channel)
                {
                    double Expected = Average[Channel];
                    if (Channel < 3 && bNormal)
                    {
                        Expected = (Length > 0.0 ? Expected / Length : 0.0) * 0.5 + 0.5;
                    }
                    else if (Channel < 3 && bSRGB)
                    {
                        Expected = EncodeSRGB(Expected);
                    }

                    const int32 Stored = Mip.Data[(int64(Y) * Mip.Width + X) * 4 + Channel];
                    if (Math::Abs(Stored - static_cast<int32>(Expected * 255.0 + 0.5)) > 1)
                    {
                        return false;
                    }
                }
            }
        }
    }

    return true;
}


// Every texel of an RGBA8 mip in every RowStep'th row, and the last, is within a step of its area average, taken in linear light for sRGB
// colour, of the source's pixels
static bool MatchesResizedPixels(const FTextureMip& Mip, const TArray<uint8>& Source, int32 SourceWidth, int32 SourceHeight, bool bSRGB, int32 RowStep)
{
    const auto GetValue = [&Source, SourceWidth, bSRGB](int32 X, int32 Y, int32 Channel)
    {
        const double Value = Source[(Y * SourceWidth + X) * 4 + Channel] / 255.0;
        return bSRGB && Channel < 3 ? DecodeSRGB(Value) : Value;
    };

    for (int32 Y = 0; Y < Mip.Height; Y = (Y + RowStep >= Mip.Height && Y != Mip.Height - 1) ? Mip.Height - 1 : Y + RowStep)
    {
        for (int32 X = 0; X < Mip.Width; ++X)
        {
            for (int32 Channel = 0; Channel < 4; ++Channel)
            {
                const double Average  = GetAreaAverage(SourceWidth, SourceHeight, Mip.Width, Mip.Height, X, Y, Channel, GetValue);
                const double Expected = (bSRGB && Channel < 3 ? EncodeSRGB(Average) : Average) * 255.0;
                if (Math::Abs(double(Mip.Data[(Y * Mip.Width + X) * 4 + Channel]) - Expected) > 1.0)
                {
                    return false;
                }
            }
        }
    }

    return true;
}

// A little-endian TIFF of a page of 8-bit greys and one of floats, each one row high
static TArray<uint8> MakeGreyAndFloatPages(const TArray<uint8>& Greys, const TArray<float>& Floats)
{
    TArray<uint8> Bytes = { 'I', 'I', 42, 0 };
    AppendUInt32(Bytes, 8);
    for (int32 Page = 0; Page < 2; ++Page)
    {
        const uint32 Start  = static_cast<uint32>(Bytes.Size());
        const uint32 Sample = Start + 2 + 8 * 12 + 4;
        const uint32 Width  = static_cast<uint32>(Page == 0 ? Greys.Size() : Floats.Size());
        const uint32 Size   = Page == 0 ? Width : Width * 4;
        const uint32 Fields[8][2] = { { 256, Width }, { 257, 1 }, { 258, Page == 0 ? 8u : 32u }, { 262, 1 }, { 273, Sample }, { 277, 1 }, { 279, Size }, { 339, Page == 0 ? 1u : 3u } };
        Bytes.Append({ 8, 0 });
        for (const uint32 (&Field)[2] : Fields)
        {
            Bytes.Append({ static_cast<uint8>(Field[0]), static_cast<uint8>(Field[0] >> 8), 4, 0 });
            AppendUInt32(Bytes, 1);
            AppendUInt32(Bytes, Field[1]);
        }

        const uint32 Padded = (Size + 3) & ~3u;
        AppendUInt32(Bytes, Page == 0 ? Sample + Padded : 0);
        Bytes.Append(Page == 0 ? Greys.Data() : reinterpret_cast<const uint8*>(Floats.Data()), static_cast<int32>(Size));
        while (Bytes.Size() < static_cast<int32>(Sample + Padded))
        {
            Bytes.Add(0);
        }
    }

    return Bytes;
}

static bool IsFinite(const FTextureAssetData& Texture)
{
    bool bFinite = Texture.Format == ETextureFormat::R16G16B16A16_Float && !Texture.Mips.IsEmpty();
    for (const FTextureMip& Mip : Texture.Mips)
    {
        for (int64 Index = 0; bFinite && Index < Mip.Data.Size() / 2; ++Index)
        {
            bFinite = (ReadHalf(Mip, static_cast<int32>(Index)) & 0x7C00) != 0x7C00;
        }
    }

    return bFinite;
}

// The suite's scratch project and its sections, in several functions as an optimizing compiler takes gigabytes for all of them in one
class FTextureAssetTest
{
public:
    FTextureAssetTest();
    ~FTextureAssetTest();

    bool Run();

private:
    bool WriteSources();
    bool TestImport();
    bool TestMips();
    bool TestFormats();
    bool TestColor();
    bool TestAlpha();
    bool TestPicked();
    bool TestUnusual();
    bool TestPayloads();
    bool TestSizes();

    const FString  Root;
    const FString  ProjectDir;
    const FString  Sources;
    FContentMounts Mounts;
};

FTextureAssetTest::FTextureAssetTest()
    : Root(File::MakeAbsolute(TEXT("TextureAssetTests.Scratch")))
    , ProjectDir(Root + TEXT("/Game"))
    , Sources(ProjectDir + TEXT("/Sources"))
{
    File::DeleteDirectoryTree(Root);
}

FTextureAssetTest::~FTextureAssetTest()
{
    File::DeleteDirectoryTree(Root);
}

bool FTextureAssetTest::Run()
{
    // Every one is run, whatever fails before it
    bool bPassed = WriteSources();
    bPassed = TestImport() && bPassed;
    bPassed = TestMips() && bPassed;
    bPassed = TestFormats() && bPassed;
    bPassed = TestColor() && bPassed;
    bPassed = TestAlpha() && bPassed;
    bPassed = TestPicked() && bPassed;
    bPassed = TestUnusual() && bPassed;
    bPassed = TestPayloads() && bPassed;
    bPassed = TestSizes() && bPassed;
    return bPassed;
}

bool FTextureAssetTest::WriteSources()
{
    TEST_BEGIN();

    TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, ProjectDir + TEXT("/Content")));
    TEST_EXPECT(File::CreateDirectoryTree(ProjectDir + TEXT("/Content/Textures")));

    TEST_EXPECT(WritePng(Sources + TEXT("/Brick.png"), 512, 256, MakeGradient(512, 256)));
    TEST_EXPECT(WritePng(Sources + TEXT("/Checker.png"), 2, 2, { 0, 0, 0, 255, 255, 255, 255, 255, 0, 0, 0, 255, 255, 255, 255, 255 }));
    TEST_EXPECT(WritePng(Sources + TEXT("/Checker_ORM.png"), 2, 2, { 0, 0, 0, 255, 255, 255, 255, 255, 0, 0, 0, 255, 255, 255, 255, 255 }));
    TEST_EXPECT(WritePng(Sources + TEXT("/Wall_normal.png"), 2, 1, { 255, 128, 128, 255, 128, 255, 128, 255 }));
    TEST_EXPECT(WritePng(Sources + TEXT("/Odd.png"), 6, 6, MakeGradient(6, 6)));
    TEST_EXPECT(WriteGreyTga(Sources + TEXT("/Grey.tga"), 4, 4, { 0, 16, 32, 48, 64, 80, 96, 112, 128, 144, 160, 176, 192, 208, 224, 240 }));
    TEST_EXPECT(WriteHdr(Sources + TEXT("/Sky.hdr"), 4, 4));
    TEST_EXPECT(WriteBytes(Sources + TEXT("/Broken.png"), { 'n', 'o', 't', ' ', 'a', ' ', 'p', 'n', 'g' }));

    TEST_END();
}

bool FTextureAssetTest::TestImport()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("The usage is guessed from the name, the channels and whether the image is HDR"));
    {
        TEST_EXPECT(FTextureAssetFactory::GuessUsage(TEXT("C:/Art/Brick_N.png"), 4, false) == ETextureUsage::Normal);
        TEST_EXPECT(FTextureAssetFactory::GuessUsage(TEXT("C:/Art/sponza_thorn_normal.png"), 3, false) == ETextureUsage::Normal);
        TEST_EXPECT(FTextureAssetFactory::GuessUsage(TEXT("C:/Art/Normal.png"), 3, false) == ETextureUsage::Normal);
        TEST_EXPECT(FTextureAssetFactory::GuessUsage(TEXT("C:/Art/Rock-ORM.png"), 3, false) == ETextureUsage::Mask);
        TEST_EXPECT(FTextureAssetFactory::GuessUsage(TEXT("C:/Art/Floor_Roughness.jpg"), 3, false) == ETextureUsage::Single);
        TEST_EXPECT(FTextureAssetFactory::GuessUsage(TEXT("C:/Art/lion.png"), 1, false) == ETextureUsage::Single);
        TEST_EXPECT(FTextureAssetFactory::GuessUsage(TEXT("C:/Art/lion.png"), 4, false) == ETextureUsage::Color);
        TEST_EXPECT(FTextureAssetFactory::GuessUsage(TEXT("C:/Art/sponza_floor_a_diff.png"), 3, false) == ETextureUsage::Color);
        TEST_EXPECT(FTextureAssetFactory::GuessUsage(TEXT("C:/Art/Brick_normal.hdr"), 3, true) == ETextureUsage::HDR);
    }

    TEST_SECTION(TEXT("The usage is read from the naming conventions of Poly Haven, ambientCG, Substance and Megascans, past resolutions, handedness, file types and numbers (3.22d)"));
    {
        struct FNameCase
        {
            const CHAR_T* Name;
            int32         Channels;
            ETextureUsage Usage;
        };

        static constexpr FNameCase Cases[] =
        {
            // Poly Haven
            { TEXT("palm_bark_nor_gl_4k.exr"), 3, ETextureUsage::Normal }, { TEXT("aerial_rocks_02_nor_dx_4k.jpg"), 3, ETextureUsage::Normal },
            { TEXT("aerial_rocks_02_diff_4k.jpg"), 3, ETextureUsage::Color }, { TEXT("aerial_rocks_02_arm_4k.jpg"), 3, ETextureUsage::Mask },
            { TEXT("aerial_rocks_02_rough_4k.jpg"), 3, ETextureUsage::Single }, { TEXT("aerial_rocks_02_disp_4k.png"), 3, ETextureUsage::Single },
            { TEXT("aerial_rocks_02_ao_4k.jpg"), 3, ETextureUsage::Single },
            // ambientCG
            { TEXT("Rock023_2K-JPG_Color.jpg"), 3, ETextureUsage::Color }, { TEXT("Rock023_2K-JPG_NormalGL.jpg"), 3, ETextureUsage::Normal },
            { TEXT("Rock023_2K-PNG_NormalDX.png"), 3, ETextureUsage::Normal }, { TEXT("Rock023_2K-JPG_AmbientOcclusion.jpg"), 3, ETextureUsage::Single },
            { TEXT("Rock023_2K-JPG_Displacement.jpg"), 3, ETextureUsage::Single }, { TEXT("Metal032_2K-JPG_Metalness.jpg"), 3, ETextureUsage::Single },
            { TEXT("Fabric_2K-PNG_Opacity.png"), 3, ETextureUsage::Single }, { TEXT("Lamp_2K-JPG_Emission.jpg"), 3, ETextureUsage::Color },
            // Substance
            { TEXT("Wall_BaseColor.png"), 1, ETextureUsage::Color }, { TEXT("Wall_Base_Color.png"), 3, ETextureUsage::Color },
            { TEXT("Wall_Normal_OpenGL.png"), 3, ETextureUsage::Normal }, { TEXT("Wall_Normal_DirectX.png"), 3, ETextureUsage::Normal }, { TEXT("Wall_Mixed_AO.png"), 3, ETextureUsage::Single },
            { TEXT("Wall_OcclusionRoughnessMetallic.png"), 3, ETextureUsage::Mask }, { TEXT("Wall_Height.png"), 3, ETextureUsage::Single },
            { TEXT("Wall_Metallic.png"), 3, ETextureUsage::Single },
            // Megascans
            { TEXT("vgvmcfk_4K_Albedo.jpg"), 3, ETextureUsage::Color }, { TEXT("vgvmcfk_4K_Normal_LOD0.jpg"), 3, ETextureUsage::Normal },
            { TEXT("vgvmcfk_4K_Cavity.jpg"), 3, ETextureUsage::Single }, { TEXT("vgvmcfk_4K_Gloss.jpg"), 3, ETextureUsage::Single },
            { TEXT("vgvmcfk_4K_Translucency.jpg"), 3, ETextureUsage::Color },
            // Numbers after the word, a word for metal that's colour, and a name with no word at all
            { TEXT("Terrain_Normal_3_3.jpg"), 3, ETextureUsage::Normal }, { TEXT("T_Rock_ORM.png"), 3, ETextureUsage::Mask },
            { TEXT("Metal_Plate.png"), 3, ETextureUsage::Color }, { TEXT("Wood_4096.png"), 1, ETextureUsage::Single },
            { TEXT("Brick_Normal_Map.png"), 3, ETextureUsage::Normal }, { TEXT("Rock_AOMap.png"), 3, ETextureUsage::Single },
        };

        for (const FNameCase& Case : Cases)
        {
            const ETextureUsage Usage = FTextureAssetFactory::GuessUsage(FString(TEXT("C:/Art/")) + Case.Name, Case.Channels, false);
            TEST_EXPECT(Usage == Case.Usage);
            if (Usage != Case.Usage)
            {
                LOG_ERROR("[TextureAssetTests]: '%s' guessed as %s, expected %s", Case.Name, TextureAssets::GetUsageName(Usage), TextureAssets::GetUsageName(Case.Usage));
            }
        }
    }

    TEST_SECTION(TEXT("An image imports with mips, its format, sRGB, a thumbnail and the settings it used"));
    {
        FAssetImporter Importer(Mounts);
        Importer.RegisterFactory(MakeSharedPtr<FTextureAssetFactory>());

        const FAssetImportResult Result = Importer.ImportFile(Sources + TEXT("/Brick.png"), TEXT("/Project/Textures"));
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.WrittenAssets.Size() == 1);

        FTextureAssetData Texture;
        FAssetMetadata    Metadata;
        TArray<uint8>     Thumbnail;
        TEST_EXPECT(ReadTextureAsset(ProjectDir + TEXT("/Content/Textures/Brick.dxrasset"), Texture, Metadata, Thumbnail));
        TEST_EXPECT(Texture.Format == ETextureFormat::R8G8B8A8_UNorm && Texture.Usage == ETextureUsage::Color && Texture.bSRGB);
        TEST_EXPECT(Texture.Mips.Size() == 10);
        TEST_EXPECT(Texture.Mips.Size() == 10 && Texture.Mips[0].Width == 512 && Texture.Mips[0].Height == 256);
        TEST_EXPECT(Texture.Mips.Size() == 10 && Texture.Mips[8].Width == 2 && Texture.Mips[8].Height == 1);
        TEST_EXPECT(Texture.Mips.Size() == 10 && Texture.Mips[9].Width == 1 && Texture.Mips[9].Height == 1);
        TEST_EXPECT(Texture.Mips.Size() == 10 && Texture.Mips[0].Data == MakeGradient(512, 256));

        TEST_EXPECT(Metadata.Factory.Equals(TEXT("Texture")));
        TEST_EXPECT(GetString(Metadata.ImportSettings, TEXT("Usage")).Equals(TEXT("Color")));

        bool  bSRGB = false;
        bool  bCompress = false;
        bool  bGenerateMips = false;
        int64 MaxResolution = -1;
        TEST_EXPECT(Metadata.ImportSettings.Find(TEXT("SRGB")) && Metadata.ImportSettings.Find(TEXT("SRGB"))->TryGetBool(bSRGB) && bSRGB);
        TEST_EXPECT(Metadata.ImportSettings.Find(TEXT("Compress")) && Metadata.ImportSettings.Find(TEXT("Compress"))->TryGetBool(bCompress) && bCompress);
        TEST_EXPECT(Metadata.ImportSettings.Find(TEXT("GenerateMips")) && Metadata.ImportSettings.Find(TEXT("GenerateMips"))->TryGetBool(bGenerateMips) && bGenerateMips);
        TEST_EXPECT(Metadata.ImportSettings.Find(TEXT("MaxResolution")) && Metadata.ImportSettings.Find(TEXT("MaxResolution"))->TryGetInt64(MaxResolution) && MaxResolution == 0);

        // Asked to compress with no compressor here, it's stored uncompressed, which the import warns of and META records (B11)
        TEST_EXPECT(Result.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("Brick.png")) && Warning.Contains(TEXT("no texture compressor")); }));
        TEST_EXPECT(Metadata.Details.IsObject() && Metadata.Details.Find(TEXT("Uncompressed")) && Metadata.Details.Find(TEXT("Uncompressed"))->GetStringOr(TEXT("")).Contains(TEXT("stored uncompressed")));

        TEST_EXPECT(Thumbnail.Size() > 24 && Thumbnail[0] == 0x89 && Thumbnail[1] == 'P' && Thumbnail[2] == 'N' && Thumbnail[3] == 'G');
        TEST_EXPECT(Thumbnail.Size() > 24 && ReadBigEndian32(Thumbnail, 16) == 256 && ReadBigEndian32(Thumbnail, 20) == 128);

        TEST_EXPECT(Importer.Reimport(TEXT("/Project/Textures/Brick.dxrasset")).Error == EAssetImportError::None);

        FTextureAssetData Reimported;
        TEST_EXPECT(ReadTextureAsset(ProjectDir + TEXT("/Content/Textures/Brick.dxrasset"), Reimported, Metadata, Thumbnail));
        TEST_EXPECT(Reimported.Mips.Size() == Texture.Mips.Size() && Reimported.Mips.LastIndex() >= 0 && Reimported.Mips.Last().Data == Texture.Mips.Last().Data);
    }

    TEST_END();
}

bool FTextureAssetTest::TestMips()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Mips average sRGB colour in linear space, and data linearly"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Checker.png"), FJsonValue(), Texture));
        TEST_EXPECT(Texture.bSRGB && Texture.Mips.Size() == 2);
        TEST_EXPECT(Texture.Mips.Size() == 2 && Texture.Mips[1].Data[0] == 188 && Texture.Mips[1].Data[1] == 188 && Texture.Mips[1].Data[3] == 255);

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Checker_ORM.png"), FJsonValue(), Texture));
        TEST_EXPECT(Texture.Usage == ETextureUsage::Mask && !Texture.bSRGB && Texture.Mips.Size() == 2);
        TEST_EXPECT(Texture.Mips.Size() == 2 && Texture.Mips[1].Data[0] == 128 && Texture.Mips[1].Data[3] == 255);

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Checker.png"), MakeSettings(TEXT("SRGB"), FJsonValue(false)), Texture));
        TEST_EXPECT(!Texture.bSRGB && Texture.Mips.Size() == 2 && Texture.Mips[1].Data[0] == 128);

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Checker_ORM.png"), MakeSettings(TEXT("SRGB"), FJsonValue(true)), Texture));
        TEST_EXPECT(Texture.bSRGB && Texture.Mips.Size() == 2 && Texture.Mips[1].Data[0] == 188);
    }

    TEST_SECTION(TEXT("Normal map mips are renormalized"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Wall_normal.png"), FJsonValue(), Texture));
        TEST_EXPECT(Texture.Usage == ETextureUsage::Normal && !Texture.bSRGB && Texture.Format == ETextureFormat::R8G8B8A8_UNorm);
        TEST_EXPECT(Texture.Mips.Size() == 2 && Texture.Mips[1].Data[0] == 218 && Texture.Mips[1].Data[1] == 218 && Texture.Mips[1].Data[2] == 128);

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Wall_normal.png"), MakeSettings(TEXT("SRGB"), FJsonValue(true)), Texture));
        TEST_EXPECT(!Texture.bSRGB);
    }

    TEST_SECTION(TEXT("One channel stores R8, and HDR stores half floats"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Grey.tga"), FJsonValue(), Texture));
        TEST_EXPECT(Texture.Usage == ETextureUsage::Single && Texture.Format == ETextureFormat::R8_UNorm && Texture.Mips.Size() == 3);
        TEST_EXPECT(Texture.Mips.Size() == 3 && Texture.Mips[0].Data.Size() == 16 && Texture.Mips[0].Data[5] == 80 && Texture.Mips[0].Data[15] == 240);
        TEST_EXPECT(Texture.Mips.Size() == 3 && Texture.Mips[2].Data.Size() == 1);

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Sky.hdr"), FJsonValue(), Texture));
        TEST_EXPECT(Texture.Usage == ETextureUsage::HDR && Texture.Format == ETextureFormat::R16G16B16A16_Float && !Texture.bSRGB);
        TEST_EXPECT(Texture.Mips.Size() == 3 && Texture.Mips[0].Data.Size() == 4 * 4 * 8);
        TEST_EXPECT(Texture.Mips.Size() == 3 && ReadHalf(Texture.Mips[0], 0) == FFloat16(2.0f).Encoded && ReadHalf(Texture.Mips[0], 1) == FFloat16(1.0f).Encoded);
        TEST_EXPECT(Texture.Mips.Size() == 3 && ReadHalf(Texture.Mips[2], 2) == FFloat16(0.5f).Encoded && ReadHalf(Texture.Mips[2], 3) == FFloat16(1.0f).Encoded);

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Grey.tga"), MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Color"))), Texture));
        TEST_EXPECT(Texture.Usage == ETextureUsage::Color && Texture.Format == ETextureFormat::R8G8B8A8_UNorm && Texture.bSRGB);
    }

    TEST_SECTION(TEXT("An OpenEXR image builds as half floats with its colour unpremultiplied, or as 8-bit data its name or settings ask for"));
    {
        const FString Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/EXR/");
        TEST_EXPECT(File::CreateDirectoryTree(Sources));
        TEST_EXPECT(FPlatformFile::CopyFile(*(Fixtures + TEXT("rgba_half_zip.exr")), *(Sources + TEXT("/Panel.exr")), true));
        TEST_EXPECT(FPlatformFile::CopyFile(*(Fixtures + TEXT("bw_half_zip.exr")), *(Sources + TEXT("/Panel_rough.exr")), true));

        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;

        // The fixture's first pixel is R 0, G 1, B 0.25 and A 0.25, so the stored colour is 0, 4, 1
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Panel.exr"), FJsonValue(), Texture));
        TEST_EXPECT(Texture.Usage == ETextureUsage::HDR && Texture.Format == ETextureFormat::R16G16B16A16_Float && Texture.Mips.Size() == 6);
        TEST_EXPECT(Texture.Mips.Size() == 6 && Texture.Mips[0].Width == 37 && Texture.Mips[0].Height == 21);
        TEST_EXPECT(Texture.Mips.Size() == 6 && ReadHalf(Texture.Mips[0], 0) == FFloat16(0.0f).Encoded && ReadHalf(Texture.Mips[0], 1) == FFloat16(4.0f).Encoded);
        TEST_EXPECT(Texture.Mips.Size() == 6 && ReadHalf(Texture.Mips[0], 2) == FFloat16(1.0f).Encoded && ReadHalf(Texture.Mips[0], 3) == FFloat16(0.25f).Encoded);

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Panel_rough.exr"), FJsonValue(), Texture));
        TEST_EXPECT(Texture.Usage == ETextureUsage::Single && Texture.Format == ETextureFormat::R8_UNorm && Texture.Mips.Size() == 6);

        // The second pixel's red, 1/36 over its alpha of 0.75, is 0.037 linear, 54 through the sRGB curve
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Panel.exr"), MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Color"))), Texture));
        TEST_EXPECT(Texture.Usage == ETextureUsage::Color && Texture.Format == ETextureFormat::R8G8B8A8_UNorm && Texture.bSRGB);
        TEST_EXPECT(Texture.Mips.Size() == 6 && Math::Abs(int32(Texture.Mips[0].Data[4]) - 54) <= 1 && Texture.Mips[0].Data[5] == 255 && Texture.Mips[0].Data[7] == 191);
    }

    TEST_SECTION(TEXT("An OpenEXR imports its display window, in Rec. 709, the picture its Layer setting names, and an environment's cube as a panorama"));
    {
        const FString Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/EXR/");
        for (const CHAR_T* Name : { TEXT("windows_inside"), TEXT("windows_outside"), TEXT("chromaticities_aces"), TEXT("multipart_views"), TEXT("envmap_cube"), TEXT("deep_tiled_zips") })
        {
            TEST_EXPECT(FPlatformFile::CopyFile(*(Fixtures + Name + TEXT(".exr")), *(Sources + TEXT("/") + Name + TEXT(".exr")), true));
        }

        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;

        // Data inside the display window: transparent black around it, and pixel (4, 2) is the data's first, G 7/16 over A 5/16
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/windows_inside.exr"), FJsonValue(), Texture) && Texture.Mips[0].Width == 16 && Texture.Mips[0].Height == 10);
        TEST_EXPECT(!Texture.Mips.IsEmpty() && ReadHalf(Texture.Mips[0], 1) == 0 && ReadHalf(Texture.Mips[0], 3) == 0);
        TEST_EXPECT(!Texture.Mips.IsEmpty() && ReadHalf(Texture.Mips[0], (2 * 16 + 4) * 4 + 1) == FFloat16(0.4375f / 0.3125f).Encoded);

        // Data beyond it is cut off: pixel (1, 0) is data (3, 1), R 14/16 over A 3/16
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/windows_outside.exr"), FJsonValue(), Texture) && Texture.Mips[0].Width == 8 && Texture.Mips[0].Height == 6);
        TEST_EXPECT(!Texture.Mips.IsEmpty() && ReadHalf(Texture.Mips[0], 4) == FFloat16(0.875f / 0.1875f).Encoded);

        // ACES AP0's red is Rec. 709's (2.52169, -0.27648, -0.01538), outside its gamut, so an HDR texture, which holds no negatives, keeps its
        // red; its green is (-1.13413, 1.37272, -0.15298), and its white stays white
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/chromaticities_aces.exr"), FJsonValue(), Texture) && Texture.Mips[0].Width == 6);
        TEST_EXPECT(!Texture.Mips.IsEmpty() && Math::Abs(ReadHalfFloat(Texture.Mips[0], 0) - 2.52169f) < 0.002f && ReadHalfFloat(Texture.Mips[0], 1) == 0.0f);
        TEST_EXPECT(!Texture.Mips.IsEmpty() && Math::Abs(ReadHalfFloat(Texture.Mips[0], 5) - 1.37272f) < 0.002f);
        TEST_EXPECT(!Texture.Mips.IsEmpty() && Math::Abs(ReadHalfFloat(Texture.Mips[0], 12) - 1.0f) < 0.002f && Math::Abs(ReadHalfFloat(Texture.Mips[0], 14) - 1.0f) < 0.002f);

        // The left view by default; diffuse by name, a part's or the layer's, and a name nothing has is refused with what there is
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/multipart_views.exr"), FJsonValue(), Texture) && ReadHalf(Texture.Mips[0], 1) == FFloat16(7.0f / 16.0f).Encoded);
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/multipart_views.exr"), MakeSettings(TEXT("Layer"), FJsonValue(TEXT("diffuse"))), Texture));
        TEST_EXPECT(!Texture.Mips.IsEmpty() && ReadHalf(Texture.Mips[0], 0) == FFloat16(6.0f / 16.0f).Encoded);

        // Without a Layer setting the layers left out are said, and with one they aren't
        const auto SaysLayers = [](const TArray<FString>& Warnings)
        {
            return Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("layers, of which the import takes 'left', as no Layer setting picks another")); });
        };

        TEST_EXPECT(SaysLayers(BuildWarnings(Factory, Sources + TEXT("/multipart_views.exr"), FJsonValue())));
        TEST_EXPECT(!SaysLayers(BuildWarnings(Factory, Sources + TEXT("/multipart_views.exr"), MakeSettings(TEXT("Layer"), FJsonValue(TEXT("diffuse"))))));

        FString Error;
        TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/multipart_views.exr"), MakeSettings(TEXT("Layer"), FJsonValue(TEXT("specular"))), Texture, &Error));
        TEST_EXPECT(Error.Contains(TEXT("specular")) && Error.Contains(TEXT("left")) && Error.Contains(TEXT("diffuse")));

        // A cube map's faces in the engine's panorama: +Y along the top, -Y along the bottom, and around the middle +Z mirrored to the centre,
        // +X a quarter in, -X three quarters in and -Z at the edges
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/envmap_cube.exr"), FJsonValue(), Texture, nullptr, true) && Texture.Mips[0].Width == 16 && Texture.Mips[0].Height == 8);
        const auto FaceRed = [&Texture](int32 Column, int32 Row)
        {
            return Texture.Mips.IsEmpty() ? -1.0f : ReadHalfFloat(Texture.Mips[0], (Row * 16 + Column) * 4);
        };

        TEST_EXPECT(FaceRed(8, 0) == 3.0f / 8.0f && FaceRed(8, 7) == 4.0f / 8.0f);
        TEST_EXPECT(FaceRed(8, 4) == 5.0f / 8.0f && FaceRed(4, 4) == 1.0f / 8.0f && FaceRed(12, 4) == 2.0f / 8.0f && FaceRed(0, 4) == 6.0f / 8.0f);

        // Imported as a texture it stays the strip of faces
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/envmap_cube.exr"), FJsonValue(), Texture) && Texture.Mips[0].Width == 4 && Texture.Mips[0].Height == 24);

        // A deep image imports as its composite: pixel (2, 0) holds red 0.5 at alpha 0.25 in front of red 0.75 at alpha 0.5, which make red
        // 0.5 + 0.75 * 0.75 over alpha 0.25 + 0.75 * 0.5
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/deep_tiled_zips.exr"), FJsonValue(), Texture) && Texture.Mips[0].Width == 11 && Texture.Mips[0].Height == 7);
        TEST_EXPECT(!Texture.Mips.IsEmpty() && ReadHalf(Texture.Mips[0], 2 * 4) == FFloat16((0.5f + 0.75f * 0.75f) / (0.25f + 0.75f * 0.5f)).Encoded);

        // Primaries that are all one point, no colour space, leave the colours as they're stored, with a warning
        TArray<int32> Zeros;
        Zeros.Reset(8, 0);
        TEST_EXPECT(WritePatchedEXR(Sources + TEXT("/chromaticities_aces.exr"), Sources + TEXT("/NoSpace.exr"), "chromaticities", "chromaticities", Zeros));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/NoSpace.exr"), FJsonValue(), Texture) && ReadHalfFloat(Texture.Mips[0], 0) == 1.0f && ReadHalfFloat(Texture.Mips[0], 1) == 0.0f);
        TEST_EXPECT(!Texture.Mips.IsEmpty() && ReadHalfFloat(Texture.Mips[0], 5) == 1.0f && ReadHalfFloat(Texture.Mips[0], 12) == 1.0f && ReadHalfFloat(Texture.Mips[0], 14) == 1.0f);
        TEST_EXPECT(HasWarning(BuildWarnings(Factory, Sources + TEXT("/NoSpace.exr"), FJsonValue()), TEXT("don't make a colour space"), TEXT("as Rec. 709")));
        TEST_EXPECT(!HasWarning(BuildWarnings(Factory, Sources + TEXT("/chromaticities_aces.exr"), FJsonValue()), TEXT("colour space"), TEXT("as Rec. 709")));
    }

    TEST_SECTION(TEXT("An OpenEXR's display window is held to what a texture can be, or for a panorama that's shrunk to what an image can, a layer the settings pick as well"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        FString              Error;

        const FString Wide = Sources + TEXT("/WideWindow.exr");
        TEST_EXPECT(WritePatchedEXR(Sources + TEXT("/windows_inside.exr"), Wide, "displayWindow", "box2i", { 0, 0, 39999, 0 }));
        TEST_EXPECT(!BuildOne(Factory, Wide, FJsonValue(), Texture, &Error) && Error.Contains(TEXT("40000x1, larger than")));
        TEST_EXPECT(BuildPanorama(Wide, 1024, Texture) && Texture.Mips[0].Width == 1024 && Texture.Mips[0].Height == 1);

        // Every part's window, as parts of one file share theirs
        const FString WideLayers = Sources + TEXT("/WideLayers.exr");
        TEST_EXPECT(WritePatchedEXR(Sources + TEXT("/multipart_views.exr"), WideLayers, "displayWindow", "box2i", { 0, 0, 39999, 0 }));
        TEST_EXPECT(BuildPanorama(WideLayers, 1024, Texture, nullptr, TEXT("diffuse")) && Texture.Mips[0].Width == 1024);
        TEST_EXPECT(!BuildOne(Factory, WideLayers, MakeSettings(TEXT("Layer"), FJsonValue(TEXT("diffuse"))), Texture, &Error) && Error.Contains(TEXT("40000x1, larger than")));

        // The first part's window alone being small doesn't let a wide layer through
        TEST_EXPECT(WritePatchedEXR(Sources + TEXT("/multipart_views.exr"), WideLayers, "displayWindow", "box2i", { 0, 0, 39999, 0 }, 1));
        TEST_EXPECT(!BuildOne(Factory, WideLayers, MakeSettings(TEXT("Layer"), FJsonValue(TEXT("diffuse"))), Texture, &Error) && Error.Contains(TEXT("40000x1, larger than")));

        // 10^10 pixels, whose floats no array can hold
        const FString Huge = Sources + TEXT("/HugeWindow.exr");
        TEST_EXPECT(WritePatchedEXR(Sources + TEXT("/windows_inside.exr"), Huge, "displayWindow", "box2i", { 0, 0, 99999, 99999 }));
        TEST_EXPECT(!BuildPanorama(Huge, 1024, Texture, nullptr, FString(), &Error) && Error.Contains(TEXT("can't be imported")));
    }

    TEST_SECTION(TEXT("A tiled OpenEXR's own mips are used when asked for and they have a texture's mip sizes, and generated otherwise"));
    {
        // Level l of the tiled fixtures holds red ((x + 2y + l * 9) % 64) / 64. A generated mip 1 of the odd 69 x 37 averages each texel's area
        // (3.22f): columns 0, 1 and 2 at 34, 34 and 1 over 69, rows at 18, 18 and 1 over 37, so its first red is (36/69 + 2 * 20/37) / 64.
        // The mipmap rounding up halves 69 x 37 into 35 x 19, not a mip's 34 x 18
        const FString Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/EXR/");
        TEST_EXPECT(FPlatformFile::CopyFile(*(Fixtures + TEXT("tiled_mipdown_zip.exr")), *(Sources + TEXT("/Tiles.exr")), true));
        TEST_EXPECT(FPlatformFile::CopyFile(*(Fixtures + TEXT("tiled_mipup_zip.exr")), *(Sources + TEXT("/TilesUp.exr")), true));

        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Tiles.exr"), MakeSettings(TEXT("UseSourceMips"), FJsonValue(true)), Texture));
        TEST_EXPECT(Texture.Mips.Size() == 7 && Texture.Mips[1].Width == 34 && Texture.Mips[1].Height == 18 && ReadHalf(Texture.Mips[1], 0) == FFloat16(9.0f / 64.0f).Encoded);
        TEST_EXPECT(Texture.Mips.Size() == 7 && Texture.Mips[6].Width == 1 && ReadHalf(Texture.Mips[6], 0) == FFloat16(54.0f / 64.0f).Encoded);

        const uint16 AreaRed = FFloat16(static_cast<float>((36.0 / 69.0 + 2.0 * 20.0 / 37.0) / 64.0)).Encoded;
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Tiles.exr"), FJsonValue(), Texture));
        TEST_EXPECT(Texture.Mips.Size() == 7 && ReadHalf(Texture.Mips[1], 0) == AreaRed);

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/TilesUp.exr"), MakeSettings(TEXT("UseSourceMips"), FJsonValue(true)), Texture));
        TEST_EXPECT(Texture.Mips.Size() == 7 && Texture.Mips[1].Width == 34 && ReadHalf(Texture.Mips[1], 0) == AreaRed);
    }

TEST_SECTION(TEXT("A mip of a level with an odd side averages each texel's area, three texels weighted where the level above is odd, so its last row and column count, for colour, masks, normal maps and HDR (3.22f)"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;

        // 11 x 7 halves to 5 x 3, 2 x 1 and 1 x 1, each odd side but the last averaging three texels a step
        TArray<uint8> Pixels;
        for (int32 Index = 0; Index < 11 * 7; ++Index)
        {
            Pixels.Append({ static_cast<uint8>((Index * 37) % 256), static_cast<uint8>((Index * 91 + 17) % 256), static_cast<uint8>((Index * 53 + 101) % 256), static_cast<uint8>(255 - (Index * 29) % 200) });
        }

        TEST_EXPECT(WritePng(Sources + TEXT("/Odd11x7.png"), 11, 7, Pixels));
        for (const CHAR_T* Usage : { TEXT("Color"), TEXT("Mask"), TEXT("Normal") })
        {
            FJsonValue Settings = MakeSettings(TEXT("Usage"), FJsonValue(Usage));
            Settings.AddMember(TEXT("Compress"), FJsonValue(false));
            TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Odd11x7.png"), Settings, Texture) && Texture.Mips.Size() == 4 && Texture.Mips[1].Width == 5 && Texture.Mips[1].Height == 3);
            TEST_EXPECT(MipsAreAreaAverages(Texture, FString(Usage) == TEXT("Color"), FString(Usage) == TEXT("Normal")));
        }

        // Even across and odd down, 8 x 5 halves its columns as before and weighs its rows by area
        TArray<uint8> Rows;
        for (int32 Index = 0; Index < 8 * 5; ++Index)
        {
            Rows.Append({ static_cast<uint8>((Index * 61) % 256), static_cast<uint8>((Index * 13 + 7) % 256), static_cast<uint8>((Index * 101) % 256), 255 });
        }

        FJsonValue Mask = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Mask")));
        Mask.AddMember(TEXT("Compress"), FJsonValue(false));
        TEST_EXPECT(WritePng(Sources + TEXT("/Odd8x5.png"), 8, 5, Rows));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Odd8x5.png"), Mask, Texture) && Texture.Mips[1].Width == 4 && Texture.Mips[1].Height == 2 && MipsAreAreaAverages(Texture, false, false));

        // A last column of white on black, which the mip used to drop: the second texel covers it by 2 / 5
        TArray<uint8> Column;
        for (int32 Index = 0; Index < 5 * 5; ++Index)
        {
            const uint8 Value = (Index % 5) == 4 ? 255 : 0;
            Column.Append({ Value, Value, Value, 255 });
        }

        FJsonValue Linear = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Mask")));
        Linear.AddMember(TEXT("Compress"), FJsonValue(false));
        TEST_EXPECT(WritePng(Sources + TEXT("/LastColumn.png"), 5, 5, Column));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/LastColumn.png"), Linear, Texture) && Texture.Mips[1].Width == 2 && Texture.Mips[1].Data[0] == 0 && Texture.Mips[1].Data[4] == 102);

        // HDR floats, 9 x 5 from a Radiance picture, each mip against the area average of the one above as stored in half floats
        TEST_EXPECT(WriteRadiance(Sources + TEXT("/Odd.hdr"), 9, 5, GetPanoramaTexel));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Odd.hdr"), MakeSettings(TEXT("Compress"), FJsonValue(false)), Texture) && Texture.Mips.Size() == 4);
        bool bHalves = Texture.Format == ETextureFormat::R16G16B16A16_Float;
        for (int32 Index = 1; bHalves && Index < Texture.Mips.Size(); ++Index)
        {
            const FTextureMip& Parent = Texture.Mips[Index - 1];
            const FTextureMip& Mip    = Texture.Mips[Index];
            const auto Value = [&Parent](int32 X, int32 Y, int32 Channel) { return double(ReadHalfFloat(Parent, (Y * Parent.Width + X) * 4 + Channel)); };
            for (int32 Texel = 0; bHalves && Texel < Mip.Width * Mip.Height; ++Texel)
            {
                for (int32 Channel = 0; bHalves && Channel < 4; ++Channel)
                {
                    const double Expected = GetAreaAverage(Parent.Width, Parent.Height, Mip.Width, Mip.Height, Texel % Mip.Width, Texel / Mip.Width, Channel, Value);
                    bHalves = Math::Abs(ReadHalfFloat(Mip, Texel * 4 + Channel) - Expected) <= 1.0e-3 * Math::Max(1.0, Expected);
                }
            }
        }

        TEST_EXPECT(bHalves);
    }

    TEST_SECTION(TEXT("A maximum resolution halves the image until it fits, and mips can be left out"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Brick.png"), MakeSettings(TEXT("MaxResolution"), FJsonValue(int64(128))), Texture));
        TEST_EXPECT(Texture.Mips.Size() == 8 && Texture.Mips[0].Width == 128 && Texture.Mips[0].Height == 64);

        FJsonValue Settings = MakeSettings(TEXT("MaxResolution"), FJsonValue(int64(200)));
        Settings.AddMember(TEXT("GenerateMips"), FJsonValue(false));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Brick.png"), Settings, Texture));
        TEST_EXPECT(Texture.Mips.Size() == 1 && Texture.Mips[0].Width == 128 && Texture.Mips[0].Height == 64);

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Brick.png"), MakeSettings(TEXT("MaxResolution"), FJsonValue(int64(4096))), Texture));
        TEST_EXPECT(Texture.Mips.Size() == 10 && Texture.Mips[0].Width == 512);
    }

    TEST_END();
}

bool FTextureAssetTest::TestFormats()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Compression picks BC7, BC5, BC4 or BC6H from the usage"));
    {
        TSharedPtr<FTestBlockCompressor> Compressor = MakeSharedPtr<FTestBlockCompressor>();
        FTextureAssetFactory             Factory(Compressor);
        FTextureAssetData                Texture;

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Brick.png"), FJsonValue(), Texture));
        TEST_EXPECT(Texture.Format == ETextureFormat::BC7_UNorm && Texture.bSRGB && Texture.Mips.Size() == 10);
        TEST_EXPECT(Texture.Mips.Size() == 10 && Texture.Mips[0].Data.Size() == 128 * 64 * 16 && Texture.Mips[0].Data[0] == static_cast<uint8>(ETextureFormat::BC7_UNorm));
        TEST_EXPECT(Texture.Mips.Size() == 10 && Texture.Mips[9].Width == 1 && Texture.Mips[9].Data.Size() == 16);
        TEST_EXPECT(Compressor->Calls.Size() == 1 && Compressor->Calls[0].SourceFormat == ETextureFormat::R8G8B8A8_UNorm && Compressor->Calls[0].NumMips == 10);

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Checker_ORM.png"), FJsonValue(), Texture) == true);
        TEST_EXPECT(Texture.Format == ETextureFormat::R8G8B8A8_UNorm);

        FJsonValue Mask = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Mask")));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Brick.png"), Mask, Texture) && Texture.Format == ETextureFormat::BC7_UNorm && !Texture.bSRGB);

        FJsonValue Normal = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Normal")));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Brick.png"), Normal, Texture) && Texture.Format == ETextureFormat::BC5_UNorm);

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Grey.tga"), FJsonValue(), Texture) && Texture.Format == ETextureFormat::BC4_UNorm);
        TEST_EXPECT(Texture.Mips.Size() == 3 && Texture.Mips[0].Data.Size() == 8 && Texture.Mips[0].Data[0] == static_cast<uint8>(ETextureFormat::BC4_UNorm));
        TEST_EXPECT(Compressor->Calls.Last().SourceFormat == ETextureFormat::R8_UNorm);

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Sky.hdr"), FJsonValue(), Texture) && Texture.Format == ETextureFormat::BC6H_UF16);
        TEST_EXPECT(Compressor->Calls.Last().SourceFormat == ETextureFormat::R16G16B16A16_Float);

        const int32      NumCalls = Compressor->Calls.Size();
        const FJsonValue Unsized  = MakeSettings(TEXT("ResizeToCompress"), FJsonValue(false));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Odd.png"), Unsized, Texture) && Texture.Format == ETextureFormat::R8G8B8A8_UNorm);
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Brick.png"), MakeSettings(TEXT("Compress"), FJsonValue(false)), Texture) && Texture.Format == ETextureFormat::R8G8B8A8_UNorm);
        TEST_EXPECT(Compressor->Calls.Size() == NumCalls);

        // A size blocks don't divide, not resized, is stored uncompressed and says so, as is one smaller than a block; asked not to compress,
        // nothing is said (B11)
        TArray<FTextureBuildJob> Jobs;
        Jobs.Emplace().SourcePath = Sources + TEXT("/Odd.png");
        Jobs[0].Settings = Unsized;
        FTextureBuildJob& Unasked = Jobs.Emplace();
        Unasked.SourcePath = Sources + TEXT("/Brick.png");
        Unasked.Settings   = MakeSettings(TEXT("Compress"), FJsonValue(false));
        Jobs.Emplace().SourcePath = Sources + TEXT("/Checker_ORM.png");
        TEST_EXPECT(Factory.BuildTextures(Jobs) && Jobs[0].Uncompressed.Contains(TEXT("6x6")) && Jobs[0].Uncompressed.Contains(TEXT("ResizeToCompress is off")) && Jobs[1].Uncompressed.IsEmpty());
        TEST_EXPECT(Jobs[2].Uncompressed.Contains(TEXT("2x2 is smaller than the 4 texels a block holds")));

        Compressor->bFail = true;

        FString Error;
        TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/Brick.png"), FJsonValue(), Texture, &Error));
        TEST_EXPECT(Error.Contains(TEXT("Brick.png")) && Error.Contains(TEXT("BC7_UNorm")) && Error.Contains(TEXT("the test compressor says to fail")));
    }

    TEST_SECTION(TEXT("A DDS keeps its blocks and mips when the usage takes its format, is decoded and built otherwise, and its cube map is an environment's panorama"));
    {
        TSharedPtr<FTestBlockCompressor> Compressor = MakeSharedPtr<FTestBlockCompressor>();
        FTextureAssetFactory             Factory(Compressor);
        FTextureAssetData                Texture;

        // BC1 8x8 with its whole chain, 4, 1, 1 and 1 blocks: kept as stored, colour and sRGB, without the compressor
        const TArray<uint8> Blocks = MakeCounting(7 * 8, 1);
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Wall.dds"), MakeDDS(71, 8, 8, 4, false, 1, Blocks)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Wall.dds"), FJsonValue(), Texture) && Texture.Format == ETextureFormat::BC1_UNorm && Texture.bSRGB);
        TEST_EXPECT(Texture.Mips.Size() == 4 && HasBytes(Texture.Mips[0], Blocks, 0) && HasBytes(Texture.Mips[1], Blocks, 32) && HasBytes(Texture.Mips[3], Blocks, 48));
        TEST_EXPECT(Compressor->Calls.IsEmpty());

        // A maximum resolution starts the kept mips lower; without the source's mips it's decoded and compressed like any image
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Wall.dds"), MakeSettings(TEXT("MaxResolution"), FJsonValue(int64(4))), Texture));
        TEST_EXPECT(Texture.Format == ETextureFormat::BC1_UNorm && Texture.Mips.Size() == 3 && Texture.Mips[0].Width == 4 && HasBytes(Texture.Mips[0], Blocks, 32));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Wall.dds"), MakeSettings(TEXT("UseSourceMips"), FJsonValue(false)), Texture) && Texture.Format == ETextureFormat::BC7_UNorm);
        TEST_EXPECT(Compressor->Calls.Size() == 1 && Compressor->Calls[0].SourceFormat == ETextureFormat::R8G8B8A8_UNorm && Compressor->Calls[0].NumMips == 4);

        // Normals keep only BC5, so BC1 asked to be a normal map is decoded and compressed to BC5; masks keep BC7, linear
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Wall.dds"), MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Normal"))), Texture) && Texture.Format == ETextureFormat::BC5_UNorm);
        TEST_EXPECT(Compressor->Calls.Size() == 2);

        const TArray<uint8> Pairs = MakeCounting(7 * 16, 3);
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Wall_normal.dds"), MakeDDS(83, 8, 8, 4, false, 1, Pairs)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Wall_normal.dds"), FJsonValue(), Texture) && Texture.Usage == ETextureUsage::Normal && Texture.Format == ETextureFormat::BC5_UNorm);
        TEST_EXPECT(Texture.Mips.Size() == 4 && HasBytes(Texture.Mips[0], Pairs, 0) && Compressor->Calls.Size() == 2);

        TArray<uint8> Modes = MakeCounting(7 * 16, 0);
        for (int32 Block = 0; Block < 7; ++Block)
        {
            Modes[Block * 16] = 0x40;
        }

        TEST_EXPECT(WriteBytes(Sources + TEXT("/Wall_orm.dds"), MakeDDS(98, 8, 8, 4, false, 1, Modes)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Wall_orm.dds"), FJsonValue(), Texture) && Texture.Format == ETextureFormat::BC7_UNorm && !Texture.bSRGB);
        TEST_EXPECT(Texture.Mips.Size() == 4 && HasBytes(Texture.Mips[2], Modes, 5 * 16) && Compressor->Calls.Size() == 2);

        // Without a whole chain, or not whole blocks, it's decoded: a 6x6 BC1 stays uncompressed, its mips generated
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Odd.dds"), MakeDDS(71, 6, 6, 1, false, 1, MakeCounting(4 * 8, 9))));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Odd.dds"), MakeSettings(TEXT("ResizeToCompress"), FJsonValue(false)), Texture) && Texture.Format == ETextureFormat::R8G8B8A8_UNorm && Texture.Mips.Size() == 3);

        // An uncompressed DDS's own mips are taken, not generated: mip 1 is the stored pixel, not the average
        const TArray<uint8> Pixels = { 255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 10, 20, 30, 40 };
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Tiny.dds"), MakeDDS(28, 2, 2, 2, false, 1, Pixels)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Tiny.dds"), FJsonValue(), Texture) && Texture.Mips.Size() == 2 && Texture.Mips[1].Data.Size() == 4);
        TEST_EXPECT(Texture.Mips.Size() == 2 && Texture.Mips[1].Data[0] == 10 && Texture.Mips[1].Data[3] == 40);
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Tiny.dds"), MakeSettings(TEXT("UseSourceMips"), FJsonValue(false)), Texture) && Texture.Mips[1].Data[0] == 255);

        // Signed values move to unsigned ones: -1 to 0 and 1 to 255
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Bump.dds"), MakeDDS(51, 1, 1, 1, false, 1, { 0x81, 0x7F })));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Bump.dds"), MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Color"))), Texture) && Texture.Mips[0].Data.Size() == 4);
        TEST_EXPECT(Texture.Mips[0].Data.Size() == 4 && Texture.Mips[0].Data[0] == 0 && Texture.Mips[0].Data[1] == 255);

        // A cube map of half floats, each face's red (face + 1) / 8, refused as a texture
        TArray<uint8> Faces;
        for (int32 Face = 0; Face < 6; ++Face)
        {
            for (int32 Texel = 0; Texel < 4; ++Texel)
            {
                for (const float Channel : { float(Face + 1) / 8.0f, 0.0f, 0.0f, 1.0f })
                {
                    const uint16 Bits = FFloat16(Channel).Encoded;
                    Faces.Add(static_cast<uint8>(Bits));
                    Faces.Add(static_cast<uint8>(Bits >> 8));
                }
            }
        }

        TEST_EXPECT(WriteBytes(Sources + TEXT("/Sky.dds"), MakeDDS(10, 2, 2, 1, true, 1, Faces)));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Layers.dds"), MakeDDS(28, 1, 1, 1, false, 2, { 1, 2, 3, 4, 5, 6, 7, 8 })));

        FString Error;
        TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/Sky.dds"), FJsonValue(), Texture, &Error) && Error.Contains(TEXT("a cube map")) && Error.Contains(TEXT("environment")));

        // As a panorama: +Y along the top, -Y along the bottom, and around the middle +Z at the edges, +X a quarter in, -Z at the centre and
        // -X three quarters in, the engine's own space
        FTextureAssetFactory Plain;
        TEST_EXPECT(BuildOne(Plain, Sources + TEXT("/Sky.dds"), FJsonValue(), Texture, nullptr, true) && Texture.Usage == ETextureUsage::HDR);
        TEST_EXPECT(!Texture.Mips.IsEmpty() && Texture.Mips[0].Width == 8 && Texture.Mips[0].Height == 4);
        const auto FaceRed = [&Texture](int32 Column, int32 Row)
        {
            return Texture.Mips.IsEmpty() ? -1.0f : ReadHalfFloat(Texture.Mips[0], (Row * 8 + Column) * 4);
        };

        TEST_EXPECT(FaceRed(4, 0) == 3.0f / 8.0f && FaceRed(4, 3) == 4.0f / 8.0f);
        TEST_EXPECT(FaceRed(0, 1) == 5.0f / 8.0f && FaceRed(7, 2) == 5.0f / 8.0f && FaceRed(2, 1) == 1.0f / 8.0f && FaceRed(4, 2) == 6.0f / 8.0f && FaceRed(6, 1) == 2.0f / 8.0f);
    }

    TEST_SECTION(TEXT("An environment from a DDS cube map array's cube or an array's panorama as ArrayLayer picks it, the first said of without it, and one past the last refused (3.26e)"));
    {
        // Two cubes of half floats, cube c's face f red (6c + f + 1) / 16; +Y, face 2, along the panorama's top
        FTextureAssetFactory Factory;
        TArray<uint8>        Cubes;
        for (int32 Face = 0; Face < 12; ++Face)
        {
            for (int32 Texel = 0; Texel < 4; ++Texel)
            {
                for (const float Channel : { float(Face + 1) / 16.0f, 0.0f, 0.0f, 1.0f })
                {
                    const uint16 Bits = FFloat16(Channel).Encoded;
                    Cubes.Add(static_cast<uint8>(Bits));
                    Cubes.Add(static_cast<uint8>(Bits >> 8));
                }
            }
        }

        TEST_EXPECT(WriteBytes(Sources + TEXT("/Skies.dds"), MakeDDS(10, 2, 2, 1, true, 2, Cubes)));
        FTextureAssetData First;
        FTextureAssetData Second;
        FTextureAssetData Missing;
        FString           Error;
        const auto TopRed = [](const FTextureAssetData& Sky)
        {
            return Sky.Mips.IsEmpty() || Sky.Mips[0].Width != 8 ? -1.0f : ReadHalfFloat(Sky.Mips[0], 4 * 4);
        };

        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Skies.dds"), FJsonValue(), First, nullptr, true) && TopRed(First) == 3.0f / 16.0f);
        TEST_EXPECT(HasWarning(BuildWarnings(Factory, Sources + TEXT("/Skies.dds"), FJsonValue(), true), TEXT("of which the import takes the first"), TEXT("ArrayLayer")));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Skies.dds"), MakeSettings(TEXT("ArrayLayer"), FJsonValue(1)), Second, nullptr, true) && TopRed(Second) == 9.0f / 16.0f);
        TEST_EXPECT(!HasWarning(BuildWarnings(Factory, Sources + TEXT("/Skies.dds"), MakeSettings(TEXT("ArrayLayer"), FJsonValue(1)), true), TEXT("twice as wide"), TEXT("")));
        TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/Skies.dds"), MakeSettings(TEXT("ArrayLayer"), FJsonValue(2)), Missing, &Error, true) && Error.Contains(TEXT("of 2 cube maps, so it has no cube map 2")));

        // An array of two 1 x 1 panoramas, each its own colour
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Panoramas.dds"), MakeDDS(28, 1, 1, 1, false, 2, { 1, 2, 3, 4, 5, 6, 7, 8 })));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Panoramas.dds"), FJsonValue(), First, nullptr, true) && First.Mips.Size() == 1 && First.Mips[0].Data[0] == 1);
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Panoramas.dds"), MakeSettings(TEXT("ArrayLayer"), FJsonValue(1)), Second, nullptr, true) && Second.Mips.Size() == 1 && Second.Mips[0].Data[0] == 5);
        TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/Panoramas.dds"), MakeSettings(TEXT("ArrayLayer"), FJsonValue(2)), Missing, &Error, true) && Error.Contains(TEXT("of 2 layers, so it has no layer 2")));

        // An OpenEXR's view reaches a panorama as it does a texture
        const FString     Views = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/EXR/multipart_views.exr");
        FTextureAssetData Left;
        FTextureAssetData Right;
        TEST_EXPECT(BuildOne(Factory, Views, FJsonValue(), Left, nullptr, true) && BuildOne(Factory, Views, MakeSettings(TEXT("View"), FJsonValue(TEXT("right"))), Right, nullptr, true));
        TEST_EXPECT(!HaveSameMips(Left, Right));
    }

    TEST_SECTION(TEXT("A TIFF imports as its pixels, its usage guessed from its channels"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        const FString        Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/TIFF");

        // rgba8.tif's samples are (x * 7 + y * 13 + c * 61 + 5) & 255
        TEST_EXPECT(BuildOne(Factory, Fixtures + TEXT("/rgba8.tif"), FJsonValue(), Texture) && Texture.Format == ETextureFormat::R8G8B8A8_UNorm && Texture.Usage == ETextureUsage::Color);
        TEST_EXPECT(!Texture.Mips.IsEmpty() && Texture.Mips[0].Width == 37 && Texture.Mips[0].Height == 21);
        TEST_EXPECT(!Texture.Mips.IsEmpty() && Texture.Mips[0].Data[(5 * 37 + 3) * 4 + 2] == ((3 * 7 + 5 * 13 + 2 * 61 + 5) & 255));

        TEST_EXPECT(BuildOne(Factory, Fixtures + TEXT("/grey8.tif"), FJsonValue(), Texture) && Texture.Usage == ETextureUsage::Single && Texture.Format == ETextureFormat::R8_UNorm);

        // RockySoil's albedo, LZW with the horizontal predictor, imports exactly as its PNG twin does; the AO and roughness PNGs hold other pixels
        // than their TIFFs
        FJsonValue Settings = MakeSettings(TEXT("GenerateMips"), FJsonValue(false));
        for (const CHAR_T* Name : { TEXT("RockySoil_Albedo") })
        {
            FTextureAssetData Png;
            const FString     Base = Paths::GetEngineDir() + TEXT("/Assets/Textures/") + Name;
            TEST_EXPECT(BuildOne(Factory, Base + TEXT(".tif"), Settings, Texture) && BuildOne(Factory, Base + TEXT(".png"), Settings, Png));
            TEST_EXPECT(Texture.Format == Png.Format && Texture.Mips.Size() == 1 && Png.Mips.Size() == 1 && Texture.Mips[0].Data.Size() == Png.Mips[0].Data.Size() &&
                Memory::Memcmp(Texture.Mips[0].Data.Data(), Png.Mips[0].Data.Data(), Png.Mips[0].Data.Size()) == 0);
        }

        // Its 16-bit normal map against the 16-bit PNG, within one step: stb_image cuts 16 bits to 8 where the TIFF's are rounded
        FTextureAssetData Png;
        const FString     Normal = Paths::GetEngineDir() + TEXT("/Assets/Textures/RockySoil_Normal");
        TEST_EXPECT(BuildOne(Factory, Normal + TEXT(".tif"), Settings, Texture) && BuildOne(Factory, Normal + TEXT(".png"), Settings, Png) && Texture.Usage == ETextureUsage::Normal);
        bool bClose = Texture.Format == Png.Format && !Texture.Mips.IsEmpty() && !Png.Mips.IsEmpty() && Texture.Mips[0].Data.Size() == Png.Mips[0].Data.Size();
        for (int32 Index = 0; bClose && Index < Png.Mips[0].Data.Size(); ++Index)
        {
            bClose = Math::Abs(int32(Texture.Mips[0].Data[Index]) - int32(Png.Mips[0].Data[Index])) <= 1;
        }

        TEST_EXPECT(bClose);
    }

    TEST_SECTION(TEXT("A JPEG imports as the JPEG reader decodes it, samples past 8 bits rounded to bytes, and damaged data warns"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        const FString        Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/JPEG/");
        const FJsonValue     Settings = MakeSettings(TEXT("GenerateMips"), FJsonValue(false));

        auto Decode = [&](const CHAR_T* Name, FJPEGImage& OutImage)
        {
            TArray64<uint8>         Bytes;
            FString                 Error;
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Fixtures + Name);
            return Handle && File::ReadFile(Handle.Get(), Bytes) && JPEG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, OutImage, Error);
        };

        FJPEGImage Image;
        TEST_EXPECT(Decode(TEXT("oiio_progressive.jpg"), Image) && BuildOne(Factory, Fixtures + TEXT("oiio_progressive.jpg"), Settings, Texture));
        TEST_EXPECT(Texture.Format == ETextureFormat::R8G8B8A8_UNorm && Texture.Mips.Size() == 1 && Texture.Mips[0].Data.Size() == Image.Pixels.Size()
            && Memory::Memcmp(Texture.Mips[0].Data.Data(), Image.Pixels.Data(), Image.Pixels.Size()) == 0);

        // 16-bit lossless grey: one channel, each sample rounded to the byte nearest it
        TEST_EXPECT(Decode(TEXT("lossless16_grey_p5.jpg"), Image) && BuildOne(Factory, Fixtures + TEXT("lossless16_grey_p5.jpg"), Settings, Texture));
        bool bRounded = Texture.Format == ETextureFormat::R8_UNorm && Texture.Mips.Size() == 1 && Texture.Mips[0].Data.Size() == int64(Image.Width) * Image.Height;
        for (int64 Pixel = 0; bRounded && Pixel < int64(Image.Width) * Image.Height; ++Pixel)
        {
            bRounded = Texture.Mips[0].Data[Pixel] == (uint32(Image.Samples[Pixel * 4]) * 255u + 32767u) / 65535u;
        }

        TEST_EXPECT(bRounded);

        TArray<FTextureBuildJob> Jobs;
        Jobs.Emplace().SourcePath = Fixtures + TEXT("truncated.jpg");
        // Cut short: its data ends early and it has no EOI, each a warning naming the file
        TEST_EXPECT(Factory.BuildTextures(Jobs) && Jobs[0].Warnings.Size() == 2 && Jobs[0].Warnings[0].Contains(TEXT("truncated.jpg")) && Jobs[0].Warnings[0].Contains(TEXT("ends early"))
            && Jobs[0].Warnings[1].Contains(TEXT("EOI")));

        // Imported, the build's warnings are the import's
        FAssetImporter Importer(Mounts);
        Importer.RegisterFactory(MakeSharedPtr<FTextureAssetFactory>());
        const FAssetImportResult Result = Importer.ImportFile(Fixtures + TEXT("truncated.jpg"), TEXT("/Project/Textures"));
        TEST_EXPECT(Result.Error == EAssetImportError::None && Result.Warnings.Contains(Jobs[0].Warnings[0]) && Result.Warnings.Contains(Jobs[0].Warnings[1]));
    }

    TEST_SECTION(TEXT("A texture past the size it imports at is shrunk with a warning unless MaxResolution asks for less, and a Radiance picture's non-square pixels are said"));
    {
        FTextureAssetFactory Factory;
        const auto Says = [](const TArray<FString>& Warnings, const CHAR_T* Part)
        {
            return Warnings.ContainsWithPredicate([Part](const FString& Warning) { return Warning.Contains(Part); });
        };

        TEST_EXPECT(WritePng(Sources + TEXT("/Wide.png"), 16385, 1, MakeGradient(16385, 1)));
        TEST_EXPECT(Says(BuildWarnings(Factory, Sources + TEXT("/Wide.png"), FJsonValue()), TEXT("is 16385x1, larger than the 16384 a texture imports at, so it's shrunk to fit")));
        TEST_EXPECT(!Says(BuildWarnings(Factory, Sources + TEXT("/Wide.png"), MakeSettings(TEXT("MaxResolution"), FJsonValue(8192))), TEXT("larger than the 16384")));


        const FString Header = TEXT("#?RADIANCE\nFORMAT=32-bit_rle_rgbe\nPIXASPECT=2\n\n-Y 1 +X 1\n");
        TArray<uint8> Tall;
        for (int32 Index = 0; Index < Header.Length(); ++Index)
        {
            Tall.Add(static_cast<uint8>(Header[Index]));
        }

        Tall.Append({ 128, 64, 32, 130 });
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Tall.hdr"), Tall));
        TEST_EXPECT(Says(BuildWarnings(Factory, Sources + TEXT("/Tall.hdr"), FJsonValue()), TEXT("says its pixels are 2 times as tall as they're wide, which isn't applied")));

        // Its header alone, it warns before it fails, and the failed import keeps the warning
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Cut.hdr"), MakeHeaderOnlyHdr()));
        FAssetImporter Importer(Mounts);
        Importer.RegisterFactory(MakeSharedPtr<FTextureAssetFactory>());
        const FAssetImportResult Cut = Importer.ImportFile(Sources + TEXT("/Cut.hdr"), TEXT("/Project/Textures"));
        TEST_EXPECT(Cut.Error == EAssetImportError::ImportFailed && Says(Cut.Warnings, TEXT("says its pixels are 2 times as tall")));
    }

    TEST_SECTION(TEXT("A GIF imports the frame its Frame setting picks, composed as the GIF reader composes it, and a frame past the last fails the import"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        const FString        Source = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/GIF/animated_disposal.gif");

        TArray64<uint8>         Bytes;
        FGIFImage               Image;
        FString                 Error;
        TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Source);
        TEST_EXPECT(Handle && File::ReadFile(Handle.Get(), Bytes) && GIF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, 3, Image, Error));

        FJsonValue Settings = MakeSettings(TEXT("GenerateMips"), FJsonValue(false));
        Settings.AddMember(TEXT("Compress"), FJsonValue(false));
        Settings.AddMember(TEXT("Frame"), FJsonValue(3));
        TEST_EXPECT(BuildOne(Factory, Source, Settings, Texture) && Texture.Mips.Size() == 1 && Texture.Mips[0].Data.Size() == Image.Pixels.Size()
            && Memory::Memcmp(Texture.Mips[0].Data.Data(), Image.Pixels.Data(), Image.Pixels.Size()) == 0);

        FTextureImportSettings Read;
        TEST_EXPECT(FTextureAssetFactory::ReadSettings(Settings, ETextureUsage::Color, false, Read, Error) && Read.Frame == 3);
        TEST_EXPECT(FTextureAssetFactory::WriteSettings(Read).Find(TEXT("Frame"))->GetInt64Or(-1) == 3 && !FTextureAssetFactory::WriteSettings(FTextureImportSettings()).Find(TEXT("Frame")));

        Settings.AddMember(TEXT("Frame"), FJsonValue(9));
        TEST_EXPECT(!BuildOne(Factory, Source, Settings, Texture, &Error) && Error.Contains(TEXT("animated_disposal.gif")) && Error.Contains(TEXT("frame 9")));
    }

    TEST_END();
}

bool FTextureAssetTest::TestColor()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A colour texture warns of an ICC profile other than sRGB, a PNG's gAMA against the curve it's read with and its cHRM, and any texture of an Exif orientation; none is applied (3.22a)"));
    {
        FTextureAssetFactory Factory;
        const FString        Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/JPEG/");
        TArray64<uint8> Original;
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Fixtures + TEXT("baseline_4x2.jpg"));
            TEST_EXPECT(Handle && File::ReadFile(Handle.Get(), Original));
        }

        TArray<uint8> JPEG;
        JPEG.Append(Original.Data(), static_cast<int32>(Original.Size()));
        const TArray<uint8> Turned  = InsertJPEGSegment(JPEG, 0xE1, "Exif\0\0", 6, MakeExifOrientation(6));
        const TArray<uint8> Adobe   = InsertJPEGSegment(Turned, 0xE2, "ICC_PROFILE\0\1\1", 14, MakeICCProfile("RGB ", "Adobe RGB (1998)"));
        const TArray<uint8> SRGB    = InsertJPEGSegment(JPEG, 0xE2, "ICC_PROFILE\0\1\1", 14, MakeICCProfile("RGB ", "sRGB IEC61966-2.1"));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Adobe.jpg"), Adobe) && WriteBytes(Sources + TEXT("/SRGB.jpg"), SRGB));

        const FJsonValue Color  = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Color")));
        const FJsonValue Normal = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Normal")));
        TArray<FString>  Warnings = BuildWarnings(Factory, Sources + TEXT("/Adobe.jpg"), Color);
        TEST_EXPECT(Warnings.Size() == 2 && HasWarning(Warnings, TEXT("Adobe.jpg"), TEXT("'Adobe RGB (1998)'")) && HasWarning(Warnings, TEXT("Exif"), TEXT("turned 90 degrees clockwise")));
        Warnings = BuildWarnings(Factory, Sources + TEXT("/Adobe.jpg"), Normal);
        TEST_EXPECT(Warnings.Size() == 1 && HasWarning(Warnings, TEXT("Adobe.jpg"), TEXT("turned 90 degrees clockwise")));
        TEST_EXPECT(BuildWarnings(Factory, Sources + TEXT("/SRGB.jpg"), Color).IsEmpty());

        // PngSuite's gamma 2.5 and 1.0 images: 1.0 is what a linear read expects, 0.45455 what an sRGB one does
        const FString Suite = Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/Corpus/Images/PngSuite/");
        Warnings = BuildWarnings(Factory, Suite + TEXT("g25n2c08.png"), Color);
        TEST_EXPECT(Warnings.Size() == 1 && HasWarning(Warnings, TEXT("gAMA"), TEXT("2.50000")) && HasWarning(Warnings, TEXT("g25n2c08.png"), TEXT("read as sRGB")));
        Warnings = BuildWarnings(Factory, Suite + TEXT("tp0n2c08.png"), Color);
        TEST_EXPECT(Warnings.Size() == 1 && HasWarning(Warnings, TEXT("gAMA"), TEXT("1.00000")));
        FJsonValue Linear = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Color")));
        Linear.AddMember(TEXT("SRGB"), FJsonValue(false));
        TEST_EXPECT(BuildWarnings(Factory, Suite + TEXT("tp0n2c08.png"), Linear).IsEmpty());
        TEST_EXPECT(BuildWarnings(Factory, Suite + TEXT("g25n2c08.png"), Normal).IsEmpty());

        // A PNG of our own with chunks put in: cHRM of Adobe RGB's primaries warns, an sRGB chunk silences gAMA, eXIf's orientation warns
        TArray<uint8> Pixels;
        Pixels.Resize(4 * 4 * 4);
        Memory::Memset(Pixels.Data(), 0x80, Pixels.Size());
        TArray64<uint8> Written;
        FString         Error;
        TEST_EXPECT(PNG::Write(FImageView(Pixels.Data(), 4, 4), Written, Error));
        const TArray<uint8> Plain(Written.Data(), static_cast<int32>(Written.Size()));
        const uint32  AdobePrimaries[8] = { 31270, 32900, 64000, 33000, 21000, 71000, 15000, 6000 };
        TArray<uint8> Chromaticities;
        for (uint32 Value : AdobePrimaries)
        {
            for (int32 Shift = 24; Shift >= 0; Shift -= 8)
            {
                Chromaticities.Add(static_cast<uint8>(Value >> Shift));
            }
        }

        const TArray<uint8> LinearGamma = { 0, 1, 0x86, 0xA0 };
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Primaries.png"), InsertPNGChunk(Plain, "cHRM", Chromaticities)));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Intent.png"), InsertPNGChunk(InsertPNGChunk(Plain, "gAMA", LinearGamma), "sRGB", { 0 })));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Mirrored.png"), InsertPNGChunk(Plain, "eXIf", MakeExifOrientation(2))));
        Warnings = BuildWarnings(Factory, Sources + TEXT("/Primaries.png"), Color);
        TEST_EXPECT(Warnings.Size() == 1 && HasWarning(Warnings, TEXT("Primaries.png"), TEXT("cHRM")));
        TEST_EXPECT(BuildWarnings(Factory, Sources + TEXT("/Intent.png"), Color).IsEmpty());
        Warnings = BuildWarnings(Factory, Sources + TEXT("/Mirrored.png"), Normal);
        TEST_EXPECT(Warnings.Size() == 1 && HasWarning(Warnings, TEXT("Mirrored.png"), TEXT("mirrored left to right")));

        // cICP: HDR10's PQ warns as colour alone, sRGB's own says nothing and silences the primaries; linear ones are read as they say
        TEST_EXPECT(WriteBytes(Sources + TEXT("/PQ.png"), InsertPNGChunk(Plain, "cICP", { 9, 16, 0, 1 })));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Coded.png"), InsertPNGChunk(InsertPNGChunk(Plain, "cHRM", Chromaticities), "cICP", { 1, 13, 0, 1 })));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/CodedLinear.png"), InsertPNGChunk(Plain, "cICP", { 1, 8, 0, 1 })));
        Warnings = BuildWarnings(Factory, Sources + TEXT("/PQ.png"), Color);
        TEST_EXPECT(Warnings.Size() == 1 && HasWarning(Warnings, TEXT("PQ.png"), TEXT("9/16/0")) && BuildWarnings(Factory, Sources + TEXT("/PQ.png"), Normal).IsEmpty());
        TEST_EXPECT(BuildWarnings(Factory, Sources + TEXT("/Coded.png"), Color).IsEmpty() && BuildWarnings(Factory, Sources + TEXT("/CodedLinear.png"), Linear).IsEmpty());
        TEST_EXPECT(BuildWarnings(Factory, Sources + TEXT("/CodedLinear.png"), Color).Size() == 1);

        // A profile goes before an sRGB chunk, and one that doesn't inflate is said to be left out
        FPNGWriteOptions Profiled;
        Profiled.ICCProfileName = TEXT("Adobe");
        Profiled.ICCProfile     = MakeICCProfile("RGB ", "Adobe RGB (1998)");
        TEST_EXPECT(PNG::Write(FImageView(Pixels.Data(), 4, 4), Written, Error, Profiled));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Profiled.png"), InsertPNGChunk(TArray<uint8>(Written.Data(), static_cast<int32>(Written.Size())), "sRGB", { 0 })));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Damaged.png"), InsertPNGChunk(Plain, "iCCP", { 'a', 0, 0, 1, 2, 3 })));
        Warnings = BuildWarnings(Factory, Sources + TEXT("/Profiled.png"), Color);
        TEST_EXPECT(Warnings.Size() == 1 && HasWarning(Warnings, TEXT("Profiled.png"), TEXT("'Adobe RGB (1998)'")));
        Warnings = BuildWarnings(Factory, Sources + TEXT("/Damaged.png"), Color);
        TEST_EXPECT(Warnings.Size() == 1 && HasWarning(Warnings, TEXT("Damaged.png"), TEXT("doesn't inflate")));

        // A bitmap's embedded PNG warns as one of its own does
        TArray<uint8> Bitmap = { 'B', 'M', 0, 0, 0, 0, 0, 0, 0, 0, 54, 0, 0, 0, 40, 0, 0, 0, 4, 0, 0, 0, 4, 0, 0, 0, 1, 0, 0, 0, 5, 0, 0, 0 };
        Bitmap.Resize(54);
        Bitmap.Append(InsertPNGChunk(Plain, "eXIf", MakeExifOrientation(6)));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Turned.bmp"), Bitmap));
        Warnings = BuildWarnings(Factory, Sources + TEXT("/Turned.bmp"), Color);
        TEST_EXPECT(Warnings.Size() == 1 && HasWarning(Warnings, TEXT("Turned.bmp"), TEXT("Exif")));

        // RockySoil's height map embeds Photoshop's grey "Dot Gain 15%": data as a height map, a warning as colour
        const FString Height = Paths::GetEngineDir() + TEXT("/Assets/Textures/RockySoil_Height.tif");
        TEST_EXPECT(BuildWarnings(Factory, Height, FJsonValue::MakeObject()).IsEmpty());
        Warnings = BuildWarnings(Factory, Height, Color);
        TEST_EXPECT(Warnings.Size() == 1 && HasWarning(Warnings, TEXT("RockySoil_Height.tif"), TEXT("'Dot Gain 15%'")));
    }

    TEST_SECTION(TEXT("A swizzled DXT5 is put back as its FourCC says (Compressonator's letters, Doom 3's RXGB as red and alpha swapped), DXT5nm unmarked is found by its flat red, blue is rebuilt where a layout left it out, swizzled blocks aren't kept, and NVIDIA's flag makes a normal map (3.22b)"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        FJsonValue           Normal = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Normal")));
        Normal.AddMember(TEXT("Compress"), FJsonValue(false));
        FJsonValue Color = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Color")));
        Color.AddMember(TEXT("Compress"), FJsonValue(false));

        // X in alpha, Y in green, red and blue unused
        const TArray<FBC3Block> NormalBlocks = { { 31, 32, 0, 200 }, { 31, 10, 0, 60 } };
        const uint8 Y[2] = { Expand6(32), Expand6(10) };
        const TArray<uint8> Rebuilt = { 200, Y[0], GetRebuiltZ(200, Y[0]), 255, 60, Y[1], GetRebuiltZ(60, Y[1]), 255 };
        TEST_EXPECT(WriteBytes(Sources + TEXT("/xGxR.dds"), MakeLegacyBC3DDS("xGxR", NormalBlocks)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/xGxR.dds"), Normal, Texture) && HasBlockTexels(Texture, Rebuilt));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/DXT5nm.dds"), MakeLegacyBC3DDS("DXT5", NormalBlocks)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/DXT5nm.dds"), Normal, Texture) && HasBlockTexels(Texture, Rebuilt));

        // Doom 3: red in alpha, z kept in blue
        const TArray<FBC3Block> DoomBlocks = { { 31, 32, 16, 200 }, { 31, 10, 16, 60 } };
        TEST_EXPECT(WriteBytes(Sources + TEXT("/RXGB.dds"), MakeLegacyBC3DDS("RXGB", DoomBlocks)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/RXGB.dds"), Normal, Texture) && HasBlockTexels(Texture, { 200, Y[0], Expand5(16), 255, 60, Y[1], Expand5(16), 255 }));

        // A DXT5 normal map with x in red stays as it is
        const TArray<FBC3Block> PlainBlocks = { { 31, 32, 16, 200 }, { 8, 10, 16, 60 } };
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Plain.dds"), MakeLegacyBC3DDS("DXT5", PlainBlocks)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Plain.dds"), Normal, Texture) &&
            HasBlockTexels(Texture, { 255, Y[0], Expand5(16), 200, Expand5(8), Y[1], Expand5(16), 60 }));

        // BRGX holds blue in red, red in green and green in blue; its blocks aren't kept as a plain DXT5's are
        TEST_EXPECT(WriteBytes(Sources + TEXT("/BRGX.dds"), MakeLegacyBC3DDS("BRGX", PlainBlocks)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/BRGX.dds"), Color, Texture) &&
            HasBlockTexels(Texture, { Y[0], Expand5(16), 255, 255, Y[1], Expand5(16), Expand5(8), 255 }));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/PlainChain.dds"), MakeLegacyBC3DDS("DXT5", PlainBlocks, false, true)));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/BRGXChain.dds"), MakeLegacyBC3DDS("BRGX", PlainBlocks, false, true)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/PlainChain.dds"), FJsonValue::MakeObject(), Texture) && Texture.Format == ETextureFormat::BC3_UNorm);
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/BRGXChain.dds"), FJsonValue::MakeObject(), Texture) && Texture.Format != ETextureFormat::BC3_UNorm);

        TEST_EXPECT(WriteBytes(Sources + TEXT("/Flagged.dds"), MakeLegacyBC3DDS("DXT5", PlainBlocks, true)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Flagged.dds"), FJsonValue::MakeObject(), Texture) && Texture.Usage == ETextureUsage::Normal);
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Plain.dds"), FJsonValue::MakeObject(), Texture) && Texture.Usage == ETextureUsage::Color);
    }

    TEST_SECTION(TEXT("Premultiplied DDS alpha, DXT2's and a DX10 header's, is divided out so the asset holds straight alpha: an sRGB format's in linear light; such blocks aren't kept (3.22c)"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        FJsonValue           Color = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Color")));
        Color.AddMember(TEXT("Compress"), FJsonValue(false));
        const auto Straight = [](int32 Value, int32 Alpha, bool bSRGB)
        {
            if (Alpha == 0)
            {
                return Value;
            }

            const double Stored = Value / 255.0;
            const double Linear = Math::Min((bSRGB ? DecodeSRGB(Stored) : Stored) / (Alpha / 255.0), 1.0);
            return static_cast<int32>((bSRGB ? EncodeSRGB(Linear) : Linear) * 255.0 + 0.5);
        };

        const auto Matches = [&Straight](const FTextureAssetData& Result, const TArray<uint8>& Stored, bool bSRGB)
        {
            if (Result.Format != ETextureFormat::R8G8B8A8_UNorm || Result.Mips.IsEmpty() || Result.Mips[0].Data.Size() < Stored.Size())
            {
                return false;
            }

            for (int32 Index = 0; Index < Stored.Size(); ++Index)
            {
                const int32 Expected = (Index % 4) == 3 ? Stored[Index] : Straight(Stored[Index], Stored[Index - Index % 4 + 3], bSRGB);
                if (Math::Abs(int32(Result.Mips[0].Data[Index]) - Expected) > 1)
                {
                    return false;
                }
            }

            return true;
        };

        const TArray<uint8> Stored = { 128, 64, 0, 128, 0, 0, 0, 0, 255, 255, 255, 255, 10, 20, 30, 40 };
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Premultiplied.dds"), MakeDDS(28, 2, 2, 1, false, 1, Stored, 2)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Premultiplied.dds"), Color, Texture) && Matches(Texture, Stored, false));
        TEST_EXPECT(Texture.Mips[0].Data[0] == 255 && Texture.Mips[0].Data[1] == 128 && Texture.Mips[0].Data[12] == 64 && Texture.Mips[0].Data[15] == 40);
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Straight.dds"), MakeDDS(28, 2, 2, 1, false, 1, Stored, 1)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Straight.dds"), Color, Texture) && Memory::Memcmp(Texture.Mips[0].Data.Data(), Stored.Data(), Stored.Size()) == 0);

        const TArray<uint8> StoredSRGB = { 188, 100, 20, 128, 90, 160, 200, 230, 0, 0, 0, 0, 255, 0, 255, 255 };
        TEST_EXPECT(WriteBytes(Sources + TEXT("/PremultipliedSRGB.dds"), MakeDDS(29, 2, 2, 1, false, 1, StoredSRGB, 2)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/PremultipliedSRGB.dds"), Color, Texture) && Matches(Texture, StoredSRGB, true));

        // DXT2: BC2's explicit alpha, 8 of 15 everywhere, over one 5:6:5 colour
        const uint16  Packed = static_cast<uint16>((8u << 11) | (16u << 5) | 4u);
        TArray<uint8> Block  = { 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, static_cast<uint8>(Packed), static_cast<uint8>(Packed >> 8),
                                 static_cast<uint8>(Packed), static_cast<uint8>(Packed >> 8), 0, 0, 0, 0 };
        TEST_EXPECT(WriteBytes(Sources + TEXT("/DXT2.dds"), MakeLegacyBlockDDS("DXT2", Block)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/DXT2.dds"), Color, Texture) && Matches(Texture, { Expand5(8), Expand6(16), Expand5(4), 136 }, false));

        TEST_EXPECT(WriteBytes(Sources + TEXT("/DXT2Chain.dds"), MakeLegacyBlockDDS("DXT2", Block, false, true)));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/DXT3Chain.dds"), MakeLegacyBlockDDS("DXT3", Block, false, true)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/DXT3Chain.dds"), FJsonValue::MakeObject(), Texture) && Texture.Format == ETextureFormat::BC2_UNorm);
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/DXT2Chain.dds"), FJsonValue::MakeObject(), Texture) && Texture.Format != ETextureFormat::BC2_UNorm);
    }

    TEST_END();
}

bool FTextureAssetTest::TestAlpha()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("An alpha-tested texture keeps its top level's coverage at the cutoff in every mip, within 2% for Sponza's thorn and vase plant, and fills its hidden colour from what passes; asked only when clean, a soft alpha is left as it is (3.22e)"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Tested;
        FTextureAssetData    Plain;
        FJsonValue           Settings = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Color")));
        Settings.AddMember(TEXT("Compress"), FJsonValue(false));
        FJsonValue Cutoff = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Color")));
        Cutoff.AddMember(TEXT("Compress"), FJsonValue(false));
        Cutoff.AddMember(TEXT("AlphaCutoff"), FJsonValue(0.5f));

        // Branches a texel or two wide, green and solid, over clear magenta, which averaging thins and tints mip by mip
        static constexpr int32 Size = 128;
        TArray<uint8> Pixels;
        Pixels.Resize(Size * Size * 4);
        for (int32 Y = 0; Y < Size; ++Y)
        {
            for (int32 X = 0; X < Size; ++X)
            {
                const bool bLeaf  = ((X + Y) % 23) < 2 || (X % 17) == 0 || ((X * 3 + Y) % 41) == 0;
                uint8*     Texel  = &Pixels[(Y * Size + X) * 4];
                Texel[0] = bLeaf ? 40 : 255;
                Texel[1] = bLeaf ? 160 : 0;
                Texel[2] = bLeaf ? 40 : 255;
                Texel[3] = bLeaf ? 255 : 0;
            }
        }

        TEST_EXPECT(WritePng(Sources + TEXT("/Branches.png"), Size, Size, Pixels));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Branches.png"), Cutoff, Tested) && BuildOne(Factory, Sources + TEXT("/Branches.png"), Settings, Plain));
        // Its half-covered texels all average to exactly the cutoff, a group no scale splits, so it gets within 5% where leaves get within 2%
        TEST_EXPECT(GetCoverageDrift(Tested, 128, 64) <= 0.05 && GetCoverageDrift(Plain, 128, 64) > 0.1);

        // Every hidden texel takes the leaves' green, as everything passing is green, and no mip brings in magenta
        bool bFilled = Tested.Mips[0].Data.Size() == Pixels.Size();
        for (int32 Texel = 0; bFilled && Texel < Size * Size; ++Texel)
        {
            const uint8* Result = &Tested.Mips[0].Data[Texel * 4];
            bFilled = Result[3] == Pixels[Texel * 4 + 3] && Result[0] == 40 && Result[1] == 160 && Result[2] == 40;
        }

        bool bNoMagenta = true;
        for (const FTextureMip& Mip : Tested.Mips)
        {
            for (int64 Texel = 0; bNoMagenta && Texel < int64(Mip.Width) * Mip.Height; ++Texel)
            {
                bNoMagenta = Mip.Data[Texel * 4] == 40 && Mip.Data[Texel * 4 + 2] == 40;
            }
        }

        TEST_EXPECT(bFilled && bNoMagenta);

        // Sponza's thorn and vase plant, as their material alpha-tests them
        for (const CHAR_T* Leaf : { TEXT("Sponza_Thorn_diffuse.tga"), TEXT("VasePlant_diffuse.tga") })
        {
            const FString Path = Paths::GetEngineDir() + TEXT("/Assets/Scenes/Sponza/textures_pbr/") + Leaf;
            TEST_EXPECT(BuildOne(Factory, Path, Cutoff, Tested) && BuildOne(Factory, Path, Settings, Plain));
            TEST_EXPECT(GetMipCoverage(Tested.Mips[0], 3, 128) > 0.05 && GetMipCoverage(Tested.Mips[0], 3, 128) < 0.95);
            TEST_EXPECT(GetCoverageDrift(Tested, 128, 64) <= 0.02 && GetCoverageDrift(Plain, 128, 64) > GetCoverageDrift(Tested, 128, 64));
        }

        // Asked only when clean: a soft gradient of alpha isn't touched, the branches are
        FJsonValue WhenClean = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Color")));
        WhenClean.AddMember(TEXT("Compress"), FJsonValue(false));
        WhenClean.AddMember(TEXT("AlphaCutoff"), FJsonValue(0.5f));
        WhenClean.AddMember(TEXT("AlphaCutoffWhenClean"), FJsonValue(true));
        TArray<uint8> Soft = Pixels;
        for (int32 Texel = 0; Texel < Size * Size; ++Texel)
        {
            Soft[Texel * 4 + 3] = static_cast<uint8>((Texel % Size) * 2);
        }

        TEST_EXPECT(WritePng(Sources + TEXT("/Soft.png"), Size, Size, Soft));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Soft.png"), WhenClean, Tested) && BuildOne(Factory, Sources + TEXT("/Soft.png"), Settings, Plain) && HaveSameMips(Tested, Plain));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Branches.png"), WhenClean, Tested) && BuildOne(Factory, Sources + TEXT("/Branches.png"), Settings, Plain) && !HaveSameMips(Tested, Plain));

        // An alpha solid everywhere keeps its mips as they are: full coverage at every level needs no scale (3.23c)
        TArray<uint8> Solid = Pixels;
        for (int32 Texel = 0; Texel < Size * Size; ++Texel)
        {
            Solid[Texel * 4 + 3] = 255;
        }

        TEST_EXPECT(WritePng(Sources + TEXT("/Solid.png"), Size, Size, Solid));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Solid.png"), Cutoff, Tested) && BuildOne(Factory, Sources + TEXT("/Solid.png"), Settings, Plain) && HaveSameMips(Tested, Plain));

        // Blocks kept are measured too: the DDS of two BC3 blocks, alpha 200 and 60, is all partial and half clear, and its red, all of it and a
        // quarter, half partial (3.23c)
        TArray<FTextureBuildJob> Jobs;
        FString                  ReadError;
        Jobs.Emplace().SourcePath = Sources + TEXT("/PlainChain.dds");
        Jobs[0].bMeasureAlpha = true;
        TEST_EXPECT(Factory.BuildTextures(Jobs) && TextureAssets::Read(Jobs[0].Data, Tested, ReadError) && Tested.Format == ETextureFormat::BC3_UNorm);
        TEST_EXPECT(Jobs[0].Alpha.Partial[3] == 1.0f && Jobs[0].Alpha.Clear[3] == 0.5f && Jobs[0].Alpha.Partial[0] == 0.5f && Jobs[0].Alpha.Clear[0] == 0.5f);

        // They're measured at their largest mip, where this mask is clean, not at the thumbnail's, whose texels average it to a half
        static constexpr int32 LeafSize = 512;
        static constexpr int32 LeafMips = 10;
        TArray<uint8> Leaf;
        for (int32 Mip = 0; Mip < LeafMips; ++Mip)
        {
            // Every other texel solid, or in the smaller mips all of them at 128
            const uint8 Block[16]  = { 255, 0, 0x08, 0x82, 0x20, 0x08, 0x82, 0x20 };
            const uint8 Middle[16] = { 128, 128 };
            const int32 BlocksWide = Math::Max((LeafSize >> Mip) / 4, 1);
            for (int32 Index = 0; Index < BlocksWide * BlocksWide; ++Index)
            {
                Leaf.Append(Mip == 0 ? Block : Middle, 16);
            }
        }

        TEST_EXPECT(WriteBytes(Sources + TEXT("/Leaf.dds"), MakeDDS(77, LeafSize, LeafSize, LeafMips, false, 1, Leaf)));
        Jobs[0] = FTextureBuildJob();
        Jobs[0].SourcePath    = Sources + TEXT("/Leaf.dds");
        Jobs[0].bMeasureAlpha = true;
        TEST_EXPECT(Factory.BuildTextures(Jobs) && TextureAssets::Read(Jobs[0].Data, Tested, ReadError) && Tested.Format == ETextureFormat::BC3_UNorm);
        TEST_EXPECT(Jobs[0].Alpha.Partial[3] == 0.0f && Jobs[0].Alpha.Clear[3] == 0.5f);

        // A cutoff on another channel scales that channel and leaves the colour
        FJsonValue Red = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Color")));
        Red.AddMember(TEXT("Compress"), FJsonValue(false));
        Red.AddMember(TEXT("AlphaCutoff"), FJsonValue(0.5f));
        Red.AddMember(TEXT("AlphaCutoffChannel"), FJsonValue(0));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Branches.png"), Red, Tested) && BuildOne(Factory, Sources + TEXT("/Branches.png"), Settings, Plain));
        TEST_EXPECT(Memory::Memcmp(Tested.Mips[0].Data.Data(), Plain.Mips[0].Data.Data(), Plain.Mips[0].Data.Size()) == 0 && !HaveSameMips(Tested, Plain));
        bool bAlphaKept = Tested.Mips.Size() == Plain.Mips.Size();
        for (int32 Index = 0; bAlphaKept && Index < Tested.Mips.Size(); ++Index)
        {
            for (int64 Texel = 3; bAlphaKept && Texel < Tested.Mips[Index].Data.Size(); Texel += 4)
            {
                bAlphaKept = Tested.Mips[Index].Data[Texel] == Plain.Mips[Index].Data[Texel];
            }
        }

        TEST_EXPECT(bAlphaKept);

        // The settings: written only for an alpha-tested texture, and read back; a cutoff or channel out of range fails
        FTextureImportSettings Read;
        FString                Error;
        TEST_EXPECT(FTextureAssetFactory::WriteSettings(FTextureImportSettings()).Find(TEXT("AlphaCutoff")) == nullptr);
        FTextureImportSettings Written;
        Written.AlphaCutoff           = 0.3125f;
        Written.AlphaCutoffChannel    = 1;
        Written.bAlphaCutoffWhenClean = true;
        TEST_EXPECT(FTextureAssetFactory::ReadSettings(FTextureAssetFactory::WriteSettings(Written), ETextureUsage::Color, false, Read, Error));
        TEST_EXPECT(Read.AlphaCutoff == 0.3125f && Read.AlphaCutoffChannel == 1 && Read.bAlphaCutoffWhenClean);
        TEST_EXPECT(!FTextureAssetFactory::ReadSettings(MakeSettings(TEXT("AlphaCutoff"), FJsonValue(1.5f)), ETextureUsage::Color, false, Read, Error) && Error.Contains(TEXT("AlphaCutoff")));
        TEST_EXPECT(!FTextureAssetFactory::ReadSettings(MakeSettings(TEXT("AlphaCutoffChannel"), FJsonValue(4)), ETextureUsage::Color, false, Read, Error) && Error.Contains(TEXT("AlphaCutoffChannel")));

        // The image a file of several gives and what's changed of it, each written only when it isn't the default
        FTextureImportSettings Picked;
        Picked.View         = TEXT("right");
        Picked.Page         = 2;
        Picked.ArrayLayer   = 5;
        Picked.SourceAlpha  = ETextureSourceAlpha::Premultiplied;
        Picked.bIgnoreAlpha = true;
        Picked.bFlipGreen   = true;
        TEST_EXPECT(FTextureAssetFactory::ReadSettings(FTextureAssetFactory::WriteSettings(Picked), ETextureUsage::Color, false, Read, Error) && Read.View == TEXT("right") && Read.Page == 2 &&
                    Read.ArrayLayer == 5 && Read.SourceAlpha == ETextureSourceAlpha::Premultiplied && Read.bIgnoreAlpha && Read.bFlipGreen);
        const FJsonValue Defaults = FTextureAssetFactory::WriteSettings(FTextureImportSettings());
        TEST_EXPECT(!Defaults.Find(TEXT("View")) && !Defaults.Find(TEXT("Page")) && !Defaults.Find(TEXT("ArrayLayer")) && !Defaults.Find(TEXT("SourceAlpha")) && !Defaults.Find(TEXT("IgnoreAlpha")));
        TEST_EXPECT(!FTextureAssetFactory::ReadSettings(MakeSettings(TEXT("SourceAlpha"), FJsonValue(TEXT("Halfway"))), ETextureUsage::Color, false, Read, Error) && Error.Contains(TEXT("SourceAlpha")));
        TEST_EXPECT(!FTextureAssetFactory::ReadSettings(MakeSettings(TEXT("ArrayLayer"), FJsonValue(-2)), ETextureUsage::Color, false, Read, Error) && Error.Contains(TEXT("ArrayLayer")));
        TEST_EXPECT(!FTextureAssetFactory::ReadSettings(MakeSettings(TEXT("Page"), FJsonValue(-1)), ETextureUsage::Color, false, Read, Error) && Error.Contains(TEXT("Page")));

        // The first layer asked for by name is kept apart from no layer asked for, as it picks a cube map's face
        FTextureImportSettings FirstLayer;
        FirstLayer.ArrayLayer = 0;
        TEST_EXPECT(FTextureAssetFactory::ReadSettings(FTextureAssetFactory::WriteSettings(FirstLayer), ETextureUsage::Color, false, Read, Error) && Read.ArrayLayer == 0);
    }

    TEST_SECTION(TEXT("Ignore alpha makes an image of alpha opaque, flip green turns its green over, and colour the settings say is premultiplied is divided by its alpha (3.26d)"));
    {
        FTextureAssetFactory Factory;
        const TArray<uint8>  Pixels = { 200, 100, 50, 128, 10, 20, 30, 255, 64, 32, 16, 0, 255, 255, 255, 64 };
        TEST_EXPECT(WritePng(Sources + TEXT("/Painted.png"), 2, 2, Pixels));
        const auto Build = [&](const CHAR_T* Name, const FJsonValue& Value, FTextureAssetData& OutTexture)
        {
            FJsonValue Settings = MakeSettings(TEXT("Compress"), FJsonValue(false));
            Settings.AddMember(TEXT("GenerateMips"), FJsonValue(false));
            Settings.AddMember(Name, FJsonValue(Value));
            return BuildOne(Factory, Sources + TEXT("/Painted.png"), Settings, OutTexture) && OutTexture.Format == ETextureFormat::R8G8B8A8_UNorm && OutTexture.Mips.Size() == 1;
        };

        FTextureAssetData Plain;
        FTextureAssetData Opaque;
        FTextureAssetData Flipped;
        FTextureAssetData Divided;
        FTextureAssetData Straight;
        TEST_EXPECT(Build(TEXT("SourceAlpha"), FJsonValue(TEXT("Source")), Plain) && HasBytes(Plain.Mips[0], Pixels, 0));
        TEST_EXPECT(Build(TEXT("IgnoreAlpha"), FJsonValue(true), Opaque) && Build(TEXT("FlipGreen"), FJsonValue(true), Flipped) && Build(TEXT("SourceAlpha"), FJsonValue(TEXT("Premultiplied")), Divided));
        TEST_EXPECT(Build(TEXT("SourceAlpha"), FJsonValue(TEXT("Straight")), Straight) && HasBytes(Straight.Mips[0], Pixels, 0));
        for (int32 Texel = 0; Texel < 4 && Opaque.Mips.Size() == 1 && Flipped.Mips.Size() == 1 && Divided.Mips.Size() == 1; ++Texel)
        {
            const uint8* Source = &Pixels[Texel * 4];
            const uint8* Solid  = &Opaque.Mips[0].Data[Texel * 4];
            const uint8* Turned = &Flipped.Mips[0].Data[Texel * 4];
            const uint8* Shared = &Divided.Mips[0].Data[Texel * 4];
            TEST_EXPECT(Solid[0] == Source[0] && Solid[1] == Source[1] && Solid[2] == Source[2] && Solid[3] == 255);
            TEST_EXPECT(Turned[0] == Source[0] && Turned[1] == 255 - Source[1] && Turned[2] == Source[2] && Turned[3] == Source[3]);

            // Divided in linear light, as sRGB colour is premultiplied in it; colour of no alpha stays as it is
            for (int32 Channel = 0; Channel < 3; ++Channel)
            {
                const float Alpha = Source[3] / 255.0f;
                const float Value = Source[Channel] / 255.0f;
                const float Light = Math::Min((Value <= 0.04045f ? Value / 12.92f : Math::Pow((Value + 0.055f) / 1.055f, 2.4f)) / Math::Max(Alpha, 1.0e-6f), 1.0f);
                const float Want  = Alpha > 0.0f ? (Light <= 0.0031308f ? Light * 12.92f : 1.055f * Math::Pow(Light, 1.0f / 2.4f) - 0.055f) * 255.0f : Source[Channel];
                TEST_EXPECT(Math::Abs(Shared[Channel] - Want) <= 1.0f && Shared[3] == Source[3]);
            }
        }
    }

    TEST_SECTION(TEXT("An OpenEXR's colour, which OpenEXR premultiplies, is divided by its alpha unless the settings say it's straight (3.26d)"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Divided;
        FTextureAssetData    Straight;
        const FString        Source = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/EXR/rgba_float_none.exr");
        FJsonValue           Settings = MakeSettings(TEXT("Compress"), FJsonValue(false));
        Settings.AddMember(TEXT("GenerateMips"), FJsonValue(false));
        TEST_EXPECT(BuildOne(Factory, Source, Settings, Divided));
        Settings.AddMember(TEXT("SourceAlpha"), FJsonValue(TEXT("Straight")));
        TEST_EXPECT(BuildOne(Factory, Source, Settings, Straight));
        int32 NumPartial = 0;
        bool  bKept      = Divided.Format == ETextureFormat::R16G16B16A16_Float && Straight.Format == Divided.Format && Divided.Mips.Size() == 1 && Straight.Mips.Size() == 1;
        for (int64 Texel = 0; bKept && Texel * 8 < Divided.Mips[0].Data.Size(); ++Texel)
        {
            FFloat16 Values[2][4];
            Memory::Memcpy(Values[0], &Divided.Mips[0].Data[Texel * 8], 8);
            Memory::Memcpy(Values[1], &Straight.Mips[0].Data[Texel * 8], 8);
            const float Alpha = Values[1][3].GetFloat();
            for (int32 Channel = 0; Channel < 3 && Alpha > 0.05f && Alpha < 0.95f; ++Channel)
            {
                const float Stored = Values[1][Channel].GetFloat();
                bKept = Math::Abs(Values[0][Channel].GetFloat() * Alpha - Stored) <= 2.0e-3f * Math::Max(1.0f, Math::Abs(Stored));
            }

            NumPartial += Alpha > 0.05f && Alpha < 0.95f ? 1 : 0;
        }

        TEST_EXPECT(bKept && NumPartial > 0);

        // Floats have their alpha made 1 and their green turned over as bytes do
        FTextureAssetData Changed;
        Settings.AddMember(TEXT("IgnoreAlpha"), FJsonValue(true));
        Settings.AddMember(TEXT("FlipGreen"), FJsonValue(true));
        TEST_EXPECT(BuildOne(Factory, Source, Settings, Changed) && Changed.Format == Straight.Format && Changed.Mips.Size() == 1 && Changed.Mips[0].Data.Size() == Straight.Mips[0].Data.Size());
        bool bChanged = Changed.Mips.Size() == 1 && Straight.Mips.Size() == 1;
        for (int64 Texel = 0; bChanged && Texel * 8 < Changed.Mips[0].Data.Size(); ++Texel)
        {
            FFloat16 Values[2][4];
            Memory::Memcpy(Values[0], &Straight.Mips[0].Data[Texel * 8], 8);
            Memory::Memcpy(Values[1], &Changed.Mips[0].Data[Texel * 8], 8);
            bChanged = Values[1][0].GetFloat() == Values[0][0].GetFloat() && Math::Abs(Values[1][1].GetFloat() - (1.0f - Values[0][1].GetFloat())) <= 2.0e-3f && Values[1][3].GetFloat() == 1.0f;
        }

        TEST_EXPECT(bChanged);
    }

    TEST_END();
}

bool FTextureAssetTest::TestPicked()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A DDS array's layer as ArrayLayer picks it, its first said of without the setting, a cube map's face only when asked for, and a layer past them refused (3.26d)"));
    {
        FTextureAssetFactory Factory;
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Array.dds"), MakeDDS(28, 1, 1, 1, false, 2, { 1, 2, 3, 255, 4, 5, 6, 255 })));
        TArray<uint8> Faces;
        for (uint8 Face = 0; Face < 6; ++Face)
        {
            Faces.Append({ static_cast<uint8>(Face * 10), 0, 0, 255 });
        }

        TEST_EXPECT(WriteBytes(Sources + TEXT("/Cube.dds"), MakeDDS(28, 1, 1, 1, true, 1, Faces)));
        const auto FirstTexelIs = [](const TArray<FTextureMip>& Mips, const TArray<uint8>& Texel)
        {
            return Mips.Size() > 0 && Mips[0].Data.Size() >= 4 && Memory::Memcmp(Mips[0].Data.Data(), Texel.Data(), 4) == 0;
        };

        const auto WithLayer = [](int32 Layer)
        {
            FJsonValue Settings = MakeSettings(TEXT("Compress"), FJsonValue(false));
            Settings.AddMember(TEXT("ArrayLayer"), FJsonValue(Layer));
            return Settings;
        };

        FTextureAssetData First;
        FTextureAssetData Second;
        FTextureAssetData Face;
        FTextureAssetData Missing;
        FString           Error;
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Array.dds"), MakeSettings(TEXT("Compress"), FJsonValue(false)), First) && HasBytes(First.Mips[0], { 1, 2, 3, 255 }, 0));
        TEST_EXPECT(HasWarning(BuildWarnings(Factory, Sources + TEXT("/Array.dds"), FJsonValue()), TEXT("an array of 2 textures"), TEXT("no ArrayLayer setting")));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Array.dds"), WithLayer(1), Second) && HasBytes(Second.Mips[0], { 4, 5, 6, 255 }, 0));
        TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/Array.dds"), WithLayer(2), Missing, &Error) && Error.Contains(TEXT("no layer 2")));
        TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/Cube.dds"), FJsonValue(), Missing, &Error) && Error.Contains(TEXT("imports as an environment")));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Cube.dds"), WithLayer(3), Face) && HasBytes(Face.Mips[0], { 30, 0, 0, 255 }, 0));

        // The settings overrule a header's alpha mode either way, colour divided once
        const TArray<uint8> Stored = { 128, 64, 0, 128, 0, 0, 0, 0, 255, 255, 255, 255, 10, 20, 30, 40 };
        FTextureAssetData   Kept;
        FTextureAssetData   Divided;
        FJsonValue          Straight = MakeSettings(TEXT("Compress"), FJsonValue(false));
        FJsonValue          Shared   = MakeSettings(TEXT("Compress"), FJsonValue(false));
        Straight.AddMember(TEXT("SourceAlpha"), FJsonValue(TEXT("Straight")));
        Shared.AddMember(TEXT("SourceAlpha"), FJsonValue(TEXT("Premultiplied")));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/SaysPremultiplied.dds"), MakeDDS(28, 2, 2, 1, false, 1, Stored, 2)) && WriteBytes(Sources + TEXT("/SaysStraight.dds"), MakeDDS(28, 2, 2, 1, false, 1, Stored, 1)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/SaysPremultiplied.dds"), Straight, Kept) && HasBytes(Kept.Mips[0], Stored, 0));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/SaysStraight.dds"), Shared, Divided) && Divided.Mips[0].Data[0] == 255 && Divided.Mips[0].Data[1] == 128 && Divided.Mips[0].Data[12] == 64 && Divided.Mips[0].Data[15] == 40);

        // Blocks are kept only as the file has them: another layer, alpha ignored or green turned over is decoded and compressed again
        TSharedPtr<FTestBlockCompressor> Compressor = MakeSharedPtr<FTestBlockCompressor>();
        FTextureAssetFactory             Compressing(Compressor);
        TArray<uint8>                    Layers;
        for (int32 Block = 0; Block < 6; ++Block)
        {
            // Each layer's whole chain, three blocks of red and then three of blue
            Layers.Append(Block < 3 ? TArray<uint8>{ 0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0 } : TArray<uint8>{ 0x1F, 0x00, 0x1F, 0x00, 0, 0, 0, 0 });
        }

        TEST_EXPECT(WriteBytes(Sources + TEXT("/Blocks.dds"), MakeDDS(71, 4, 4, 3, false, 2, Layers)));
        FTextureAssetData Built;
        FJsonValue        Ignored = MakeSettings(TEXT("IgnoreAlpha"), FJsonValue(true));
        FJsonValue        Turned  = MakeSettings(TEXT("FlipGreen"), FJsonValue(true));
        TEST_EXPECT(BuildOne(Compressing, Sources + TEXT("/Blocks.dds"), FJsonValue(), Built) && Built.Format == ETextureFormat::BC1_UNorm && HasBytes(Built.Mips[0], Layers, 0) && Compressor->Calls.IsEmpty());
        TEST_EXPECT(BuildOne(Compressing, Sources + TEXT("/Blocks.dds"), MakeSettings(TEXT("ArrayLayer"), FJsonValue(1)), Built) && Compressor->Calls.Size() == 1 && Compressor->LastMips.Size() > 0);
        TEST_EXPECT(FirstTexelIs(Compressor->LastMips, { 0, 0, 255, 255 }));
        TEST_EXPECT(BuildOne(Compressing, Sources + TEXT("/Blocks.dds"), Ignored, Built) && Compressor->Calls.Size() == 2);
        TEST_EXPECT(BuildOne(Compressing, Sources + TEXT("/Blocks.dds"), Turned, Built) && Compressor->Calls.Size() == 3 && FirstTexelIs(Compressor->LastMips, { 255, 255, 0, 255 }));
    }

    TEST_SECTION(TEXT("A TIFF's page and an OpenEXR's view as the settings pick them, the first page and default view said of without them (3.26d)"));
    {
        FTextureAssetFactory Factory;
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Pages.tif"), MakeGreyPages({ { 10 }, { 200, 100 } })));
        FTextureAssetData First;
        FTextureAssetData Second;
        FTextureAssetData Missing;
        FString           Error;
        FJsonValue        Settings = MakeSettings(TEXT("Compress"), FJsonValue(false));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Pages.tif"), Settings, First) && First.Mips.Size() > 0 && First.Mips[0].Data[0] == 10);
        TEST_EXPECT(HasWarning(BuildWarnings(Factory, Sources + TEXT("/Pages.tif"), FJsonValue()), TEXT("has 2 pages"), TEXT("no Page setting")));
        Settings.AddMember(TEXT("Page"), FJsonValue(1));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Pages.tif"), Settings, Second) && Second.Mips.Size() > 0 && Second.Mips[0].Width == 2 && Second.Mips[0].Data[0] == 200);
        TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/Pages.tif"), MakeSettings(TEXT("Page"), FJsonValue(2)), Missing, &Error) && Error.Contains(TEXT("no page 2")));

        // The page's own size, not the first's, is what the import measures: past the import cap, it's said to be shrunk
        TArray<uint8> Wide;
        Wide.Reset(16385, uint8(7));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/WidePage.tif"), MakeGreyPages({ { 10 }, Wide })));
        TEST_EXPECT(HasWarning(BuildWarnings(Factory, Sources + TEXT("/WidePage.tif"), MakeSettings(TEXT("Page"), FJsonValue(1))), TEXT("16385x1"), TEXT("shrunk to fit")));

        // And past what a texture can be it's refused, however small the first is
        Wide.Reset(40000, uint8(7));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/HugePage.tif"), MakeGreyPages({ { 10 }, Wide })));
        TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/HugePage.tif"), MakeSettings(TEXT("Page"), FJsonValue(1)), Missing, &Error) && Error.Contains(TEXT("40000x1, larger than")));

        // multipart_views: the right view is its own part, picture 1, beside the left's 0
        const FString     Views = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/EXR/multipart_views.exr");
        FTextureAssetData Left;
        FTextureAssetData Right;
        TEST_EXPECT(BuildOne(Factory, Views, MakeSettings(TEXT("Compress"), FJsonValue(false)), Left) && BuildOne(Factory, Views, MakeSettings(TEXT("View"), FJsonValue(TEXT("right"))), Right));
        TEST_EXPECT(!HaveSameMips(Left, Right) && HasWarning(BuildWarnings(Factory, Views, FJsonValue()), TEXT("has 2 views"), TEXT("'left'")));
        TEST_EXPECT(!BuildOne(Factory, Views, MakeSettings(TEXT("View"), FJsonValue(TEXT("middle"))), Missing, &Error) && Error.Contains(TEXT("no view named 'middle'")));
    }

    TEST_SECTION(TEXT("A Photoshop document's layer as the Layer setting names it, with its transparency, from a document without a composite too, and a name none has refused (3.26d)"));
    {
        FTextureAssetFactory Factory;
        const FString        Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/PSD/");
        FTextureAssetData    Composite;
        FTextureAssetData    Layer;
        FTextureAssetData    Missing;
        FString              Error;
        FJsonValue           Settings = MakeSettings(TEXT("Compress"), FJsonValue(false));
        Settings.AddMember(TEXT("GenerateMips"), FJsonValue(false));
        TEST_EXPECT(BuildOne(Factory, Fixtures + TEXT("layers_rgb8.psd"), Settings, Composite) && Composite.Format == ETextureFormat::R8G8B8A8_UNorm);

        // Paint runs off the canvas, so its transparency is kept; the reader's own pixels, as the RGBA texture keeps them
        FPSDImage               Expected;
        TArray64<uint8>         Bytes;
        TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Fixtures + TEXT("layers_rgb8.psd"));
        TEST_EXPECT(Handle && File::ReadFile(Handle.Get(), Bytes) && PSD::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, Expected, Error, FString(TEXT("Paint"))));
        Settings.AddMember(TEXT("Layer"), FJsonValue(TEXT("Paint")));
        TEST_EXPECT(BuildOne(Factory, Fixtures + TEXT("layers_rgb8.psd"), Settings, Layer) && Layer.Mips.Size() == 1 && Layer.Mips[0].Data.Size() == Expected.Pixels.Size());
        TEST_EXPECT(Layer.Mips.Size() == 1 && Memory::Memcmp(Layer.Mips[0].Data.Data(), Expected.Pixels.Data(), Expected.Pixels.Size()) == 0 && !HaveSameMips(Layer, Composite));
        TEST_EXPECT(HasWarning(BuildWarnings(Factory, Fixtures + TEXT("layers_rgb8.psd"), MakeSettings(TEXT("Layer"), FJsonValue(TEXT("Paint")))), TEXT("2 layers named 'Paint'"), TEXT("topmost")));
        TEST_EXPECT(!BuildOne(Factory, Fixtures + TEXT("layers_rgb8.psd"), MakeSettings(TEXT("Layer"), FJsonValue(TEXT("Smoke"))), Missing, &Error) && Error.Contains(TEXT("The layer 'Smoke'")) && Error.Contains(TEXT("only 'Background'")));

        FTextureAssetData Only;
        TEST_EXPECT(!BuildOne(Factory, Fixtures + TEXT("layers_nocomposite.psd"), FJsonValue(), Missing, &Error) && Error.Contains(TEXT("Maximize Compatibility")));
        TEST_EXPECT(BuildOne(Factory, Fixtures + TEXT("layers_nocomposite.psd"), MakeSettings(TEXT("Layer"), FJsonValue(TEXT("Only"))), Only));
    }

    TEST_SECTION(TEXT("Settings that aren't valid fail the import, naming the source"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        FString              Error;

        TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/Brick.png"), MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Banana"))), Texture, &Error));
        TEST_EXPECT(Error.Contains(TEXT("Brick.png")) && Error.Contains(TEXT("Usage")));

        TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/Brick.png"), MakeSettings(TEXT("MaxResolution"), FJsonValue(int64(-1))), Texture, &Error));
        TEST_EXPECT(Error.Contains(TEXT("MaxResolution")));

        TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/Brick.png"), MakeSettings(TEXT("SRGB"), FJsonValue(TEXT("yes"))), Texture, &Error));
        TEST_EXPECT(Error.Contains(TEXT("SRGB")));

        TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/Broken.png"), FJsonValue(), Texture, &Error));
        TEST_EXPECT(Error.Contains(TEXT("Broken.png")) && Error.Contains(TEXT("isn't an image")));

        FAssetImporter Importer(Mounts);
        Importer.RegisterFactory(MakeSharedPtr<FTextureAssetFactory>());

        FAssetImportOptions Options;
        Options.Settings = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Banana")));
        const FAssetImportResult Result = Importer.ImportFile(Sources + TEXT("/Checker.png"), TEXT("/Project/Textures"), Options);
        TEST_EXPECT(Result.Error == EAssetImportError::ImportFailed && Result.Message.Contains(TEXT("Usage")));
        TEST_EXPECT(!FPlatformFile::IsFile(*(ProjectDir + TEXT("/Content/Textures/Checker.dxrasset"))));
    }

    TEST_END();
}

bool FTextureAssetTest::TestUnusual()
{
    TEST_BEGIN();

    const FString ExrFixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/EXR/");

    TEST_SECTION(TEXT("An OpenEXR whose display window ends before it starts, or spans more than an image can, is refused as a texture and as a panorama"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        const int32         Low       = TNumericLimits<int32>::Min();
        const int32         High      = TNumericLimits<int32>::Max();
        const TArray<int32> Windows[] = { { 0, 0, -11, 99 }, { 0, 0, -1, 99 }, { 0, 0, -1, -1 }, { 0, 0, 7, -1 }, { Low, 0, High, 0 }, { 0, 0, High, High } };
        for (const TArray<int32>& Window : Windows)
        {
            const FString File = Sources + TEXT("/OddWindow.exr");
            TEST_EXPECT(WritePatchedEXR(ExrFixtures + TEXT("windows_inside.exr"), File, "displayWindow", "box2i", Window));
            for (const bool bPanorama : { false, true })
            {
                FString Error;
                TEST_EXPECT(!BuildOne(Factory, File, FJsonValue(), Texture, &Error, bPanorama) && Error.Contains(TEXT("OddWindow.exr")) && Error.Contains(TEXT("display window")) && Error.Contains(TEXT("isn't valid")));
            }
        }
    }

    TEST_SECTION(TEXT("Cube maps whose faces aren't square: a DDS's are refused, an OpenEXR's take the squares they hold with a warning, and one too small for six is refused"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        FString              Error;
        for (const bool bWide : { true, false })
        {
            TArray<uint8> Faces;
            Faces.Reset(8 * 4 * 4 * 6, 128);
            TEST_EXPECT(WriteBytes(Sources + TEXT("/Oblong.dds"), MakeDDS(28, bWide ? 8 : 4, bWide ? 4 : 8, 1, true, 1, Faces)));
            TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/Oblong.dds"), FJsonValue(), Texture, &Error, true) && Error.Contains(TEXT("aren't square")));
        }

        const FString Cube = Sources + TEXT("/ShortCube.exr");
        TEST_EXPECT(WritePatchedEXR(ExrFixtures + TEXT("envmap_cube.exr"), Cube, "displayWindow", "box2i", { 0, 0, 3, 3 }));
        TEST_EXPECT(!BuildOne(Factory, Cube, FJsonValue(), Texture, &Error, true) && Error.Contains(TEXT("4x4, too small for its six faces")));

        // 20 rows make faces of 3, as OpenEXR takes them
        TEST_EXPECT(WritePatchedEXR(ExrFixtures + TEXT("envmap_cube.exr"), Cube, "displayWindow", "box2i", { 0, 0, 3, 19 }));
        TEST_EXPECT(BuildOne(Factory, Cube, FJsonValue(), Texture, nullptr, true) && Texture.Mips[0].Width == 12 && Texture.Mips[0].Height == 6);
        TEST_EXPECT(HasWarning(BuildWarnings(Factory, Cube, FJsonValue(), true), TEXT("4x20"), TEXT("isn't six square faces")));
        TEST_EXPECT(BuildWarnings(Factory, ExrFixtures + TEXT("envmap_cube.exr"), FJsonValue(), true).IsEmpty());
    }

    TEST_SECTION(TEXT("Values that aren't finite, as renderers leave in a texel or two, are read as 0 or as the largest a half holds and said, so no mip spreads them"));
    {
        // Red isn't a number in the first texel, green is infinite in the second and blue minus infinity in the third, the rest 1
        const float NotANumber = BitCast<float>(0x7FC00000u);
        const float Infinite   = BitCast<float>(0x7F800000u);
        const auto  GetValue   = [NotANumber, Infinite](int32 X, int32 Y, int32 Channel)
        {
            return Y != 0 || X != Channel || Channel == 3 ? 1.0f : (Channel == 0 ? NotANumber : (Channel == 1 ? Infinite : -Infinite));
        };

        TArray<uint8> Pixels;
        TArray<uint8> Portable = { 'P', 'F', '\n', '4', ' ', '4', '\n', '-', '1', '.', '0', '\n' };
        for (int32 Texel = 0; Texel < 16; ++Texel)
        {
            for (int32 Channel = 0; Channel < 4; ++Channel)
            {
                // A PFM's rows go up from the bottom
                const float Value = GetValue(Texel % 4, Texel / 4, Channel);
                const float Up    = GetValue(Texel % 4, 3 - Texel / 4, Channel);
                Pixels.Append(reinterpret_cast<const uint8*>(&Value), 4);
                if (Channel < 3)
                {
                    Portable.Append(reinterpret_cast<const uint8*>(&Up), 4);
                }
            }
        }

        TEST_EXPECT(WriteBytes(Sources + TEXT("/Stray.pfm"), Portable) && WriteBytes(Sources + TEXT("/Stray.dds"), MakeDDS(2, 4, 4, 1, false, 1, Pixels)));
        TEST_EXPECT(WriteFloatEXR(Sources + TEXT("/Stray.exr"), 4, 4, GetValue));

        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        const float          Average[3] = { 15.0f / 16.0f, (15.0f + 65504.0f) / 16.0f, 0.0f };
        for (const CHAR_T* Extension : { TEXT(".pfm"), TEXT(".dds"), TEXT(".exr") })
        {
            const FString File = Sources + TEXT("/Stray") + Extension;
            TEST_EXPECT(BuildOne(Factory, File, FJsonValue(), Texture) && Texture.Mips.Size() == 3 && IsFinite(Texture));
            TEST_EXPECT(HasWarning(BuildWarnings(Factory, File, FJsonValue()), TEXT("Stray"), TEXT("holds 3 values that aren't finite numbers")));
            if (Texture.Mips.Size() == 3)
            {
                TEST_EXPECT(ReadHalfFloat(Texture.Mips[0], 0) == 0.0f && ReadHalfFloat(Texture.Mips[0], 5) == 65504.0f && ReadHalfFloat(Texture.Mips[0], 10) == 0.0f && ReadHalfFloat(Texture.Mips[0], 4) == 1.0f);
                TEST_EXPECT(ReadHalfFloat(Texture.Mips[2], 0) == Average[0] && Math::Abs(ReadHalfFloat(Texture.Mips[2], 1) - Average[1]) <= 2.0f && ReadHalfFloat(Texture.Mips[2], 2) == Average[2]);
            }

            TEST_EXPECT(BuildPanorama(File, 1, Texture) && Texture.Mips[0].Width == 1 && IsFinite(Texture));
        }

        // As a colour texture they're the darkest and the brightest there is
        FJsonValue Color = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Color")));
        for (const CHAR_T* Extension : { TEXT(".pfm"), TEXT(".dds"), TEXT(".exr") })
        {
            const FString File = Sources + TEXT("/Stray") + Extension;
            TEST_EXPECT(BuildOne(Factory, File, Color, Texture) && Texture.Format == ETextureFormat::R8G8B8A8_UNorm);
            TEST_EXPECT(!Texture.Mips.IsEmpty() && Texture.Mips[0].Data[0] == 0 && Texture.Mips[0].Data[5] == 255 && Texture.Mips[0].Data[10] == 0);
            TEST_EXPECT(HasWarning(BuildWarnings(Factory, File, Color), TEXT("Stray"), TEXT("holds 3 values that aren't finite numbers")));
        }

        FJsonValue ColorPage = Color;
        ColorPage.AddMember(TEXT("Page"), FJsonValue(1));
        TEST_EXPECT(WriteBytes(Sources + TEXT("/StrayPages.tif"), MakeGreyAndFloatPages({ 10, 20, 30, 40 }, { NotANumber, Infinite, -Infinite, 1.0f })));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/StrayPages.tif"), ColorPage, Texture) && Texture.Format == ETextureFormat::R8G8B8A8_UNorm);
        TEST_EXPECT(!Texture.Mips.IsEmpty() && Texture.Mips[0].Data[0] == 0 && Texture.Mips[0].Data[4] == 255 && Texture.Mips[0].Data[8] == 0 && Texture.Mips[0].Data[12] == 255);

        // A document of 4x1 pixels with a raw 32-bit composite and nothing else, its numbers big-endian
        TArray<uint8> Document = { '8', 'B', 'P', 'S', 0, 1, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, 1, 0, 0, 0, 4, 0, 32, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        for (int32 Value = 0; Value < 12; ++Value)
        {
            const uint32 Bits = BitCast<uint32>(GetValue(Value % 4, 0, Value / 4));
            Document.Append({ static_cast<uint8>(Bits >> 24), static_cast<uint8>(Bits >> 16), static_cast<uint8>(Bits >> 8), static_cast<uint8>(Bits) });
        }

        TEST_EXPECT(WriteBytes(Sources + TEXT("/Stray.psd"), Document) && BuildOne(Factory, Sources + TEXT("/Stray.psd"), Color, Texture) && Texture.Format == ETextureFormat::R8G8B8A8_UNorm);
        TEST_EXPECT(!Texture.Mips.IsEmpty() && Texture.Mips[0].Data[0] == 0 && Texture.Mips[0].Data[5] == 255 && Texture.Mips[0].Data[10] == 0 && Texture.Mips[0].Data[12] == 255);
    }

    TEST_SECTION(TEXT("A layer of an OpenEXR and a page of a TIFF are read by what they hold, not what the first does: a two-channel normal's z rebuilt, a float page kept as floats, one too wide refused"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        TEST_EXPECT(WriteFloatEXR(Sources + TEXT("/Layered.exr"), 4, 4, [](int32, int32, int32 Channel) { return Channel < 2 ? 0.5f : 0.0f; }, { "B", "G", "R", "normal.G", "normal.R" }));
        FJsonValue Layer = MakeSettings(TEXT("Layer"), FJsonValue(TEXT("normal")));
        Layer.AddMember(TEXT("Usage"), FJsonValue(TEXT("Normal")));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Layered.exr"), Layer, Texture) && Texture.Usage == ETextureUsage::Normal && Texture.Mips.Size() == 3);
        for (const FTextureMip& Mip : Texture.Mips)
        {
            TEST_EXPECT(Mip.Data.Size() == int64(Mip.Width) * Mip.Height * 4 && Mip.Data[0] == 128 && Mip.Data[1] == 128 && Mip.Data[2] == 255);
        }

        TEST_EXPECT(WriteBytes(Sources + TEXT("/Mixed.tif"), MakeGreyAndFloatPages({ 10, 20, 30, 40 }, { 0.5f, 2.0f, 40.0f, 0.0f })));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Mixed.tif"), FJsonValue(), Texture) && Texture.Usage == ETextureUsage::Single && Texture.Format == ETextureFormat::R8_UNorm);
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Mixed.tif"), MakeSettings(TEXT("Page"), FJsonValue(1)), Texture) && Texture.Usage == ETextureUsage::HDR);
        TEST_EXPECT(Texture.Format == ETextureFormat::R16G16B16A16_Float && !Texture.Mips.IsEmpty() && ReadHalfFloat(Texture.Mips[0], 8) == 40.0f);

        FString       Error;
        TArray<uint8> Row;
        Row.Reset(32769, 7);
        TEST_EXPECT(WriteBytes(Sources + TEXT("/WidePage.tif"), MakeGreyPages({ { 1, 2, 3, 4 }, Row })));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/WidePage.tif"), FJsonValue(), Texture) && Texture.Mips[0].Width == 4);
        TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/WidePage.tif"), MakeSettings(TEXT("Page"), FJsonValue(1)), Texture, &Error) && Error.Contains(TEXT("32769x1, larger than")));
        TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/WidePage.tif"), MakeSettings(TEXT("Page"), FJsonValue(2)), Texture, &Error) && Error.Contains(TEXT("settings")));
        for (const int64 Page : { int64(-1), (int64(1) << 32) + 1 })
        {
            TEST_EXPECT(!BuildOne(Factory, Sources + TEXT("/Mixed.tif"), MakeSettings(TEXT("Page"), FJsonValue(Page)), Texture, &Error) && Error.Contains(TEXT("Page isn't a page number")));
        }

        // An sRGB DDS read as HDR has its colour made linear, and its alpha, which is linear as it is, kept
        TArray<uint8> Halves;
        Halves.Reset(4 * 4 * 4, 128);
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Linear.dds"), MakeDDS(29, 4, 4, 1, false, 1, Halves)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Linear.dds"), MakeSettings(TEXT("Usage"), FJsonValue(TEXT("HDR"))), Texture) && Texture.Format == ETextureFormat::R16G16B16A16_Float);
        TEST_EXPECT(!Texture.Mips.IsEmpty() && Math::Abs(ReadHalfFloat(Texture.Mips[0], 0) - 0.21586f) < 1.0e-3f && Math::Abs(ReadHalfFloat(Texture.Mips[0], 3) - 128.0f / 255.0f) < 1.0e-3f);
    }

    TEST_SECTION(TEXT("A normal map flat along X with something else in its alpha isn't one with X in it, and an alpha test asked for only with enough of it clear leaves the rest as they are"));
    {
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        FTextureAssetData    Plain;
        FJsonValue           Normal = MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Normal")));
        Normal.AddMember(TEXT("Compress"), FJsonValue(false));
        const TArray<FBC3Block> Planks = { { 16, 32, 31, 200 }, { 16, 50, 28, 60 }, { 16, 14, 28, 120 } };
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Planks.dds"), MakeLegacyBC3DDS("DXT5", Planks)));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Planks.dds"), Normal, Texture) &&
            HasBlockTexels(Texture, { Expand5(16), Expand6(32), Expand5(31), 200, Expand5(16), Expand6(50), Expand5(28), 60, Expand5(16), Expand6(14), Expand5(28), 120 }));

        // One clear texel of 1024, then 16 of them, each of another colour than the solid ones about it
        FJsonValue Settings = MakeSettings(TEXT("Compress"), FJsonValue(false));
        FJsonValue Tested   = MakeSettings(TEXT("Compress"), FJsonValue(false));
        Tested.AddMember(TEXT("AlphaCutoff"), FJsonValue(0.5f));
        Tested.AddMember(TEXT("AlphaCutoffWhenClear"), FJsonValue(true));
        for (const int32 NumClear : { 1, 16 })
        {
            TArray<uint8> Pixels;
            for (int32 Index = 0; Index < 32 * 32; ++Index)
            {
                const bool bClear = Index < NumClear;
                Pixels.Append({ static_cast<uint8>(bClear ? 200 : 90), static_cast<uint8>(bClear ? 10 : 70), 50, static_cast<uint8>(bClear ? 0 : 255) });
            }

            TEST_EXPECT(WritePng(Sources + TEXT("/Marks.png"), 32, 32, Pixels));
            TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Marks.png"), Tested, Texture) && BuildOne(Factory, Sources + TEXT("/Marks.png"), Settings, Plain));
            TEST_EXPECT(HaveSameMips(Texture, Plain) == (NumClear == 1));
        }

        FTextureImportSettings Written;
        FTextureImportSettings Read;
        FString                Error;
        Written.AlphaCutoff           = 0.5f;
        Written.bAlphaCutoffWhenClear = true;
        TEST_EXPECT(FTextureAssetFactory::ReadSettings(FTextureAssetFactory::WriteSettings(Written), ETextureUsage::Color, false, Read, Error) && Read.bAlphaCutoffWhenClear && !Read.bAlphaCutoffWhenClean);
        Written.bAlphaCutoffWhenClear = false;
        TEST_EXPECT(FTextureAssetFactory::WriteSettings(Written).Find(TEXT("AlphaCutoffWhenClear")) == nullptr);
    }

    TEST_SECTION(TEXT("A size limit that isn't whole blocks is kept to when resizing to them, and a colour below zero has a black thumbnail"));
    {
        TSharedPtr<FTestBlockCompressor> Compressor = MakeSharedPtr<FTestBlockCompressor>();
        FTextureAssetFactory             Factory(Compressor);
        FTextureAssetData                Texture;
        TArray<uint8>                    Pixels;
        Pixels.Reset(1022 * 6 * 4, 200);
        TEST_EXPECT(WritePng(Sources + TEXT("/NearBlocks.png"), 1022, 6, Pixels));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/NearBlocks.png"), MakeSettings(TEXT("MaxResolution"), FJsonValue(1022)), Texture) && Texture.Mips[0].Width == 1020 && Texture.Mips[0].Height == 8);
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/NearBlocks.png"), FJsonValue(), Texture) && Texture.Mips[0].Width == 1024);

        TEST_EXPECT(WriteFloatEXR(Sources + TEXT("/Negative.exr"), 4, 4, [](int32, int32, int32 Channel) { return Channel == 0 ? -3.0f : 1.0f; }));
        TArray<FTextureBuildJob> Jobs;
        Jobs.Emplace().SourcePath = Sources + TEXT("/Negative.exr");
        FPNGImage Thumbnail;
        FString   Error;
        TEST_EXPECT(Factory.BuildTextures(Jobs) && PNG::Read(Jobs[0].Thumbnail.Data(), static_cast<uint64>(Jobs[0].Thumbnail.Size()), true, Thumbnail, Error));
        TEST_EXPECT(!Thumbnail.Pixels.IsEmpty() && Thumbnail.Pixels[0] == 0 && Thumbnail.Pixels[1] > 128);
    }

    TEST_END();
}

bool FTextureAssetTest::TestPayloads()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Several textures build in parallel, with the same results as one at a time"));
    {
        TSharedPtr<FTestBlockCompressor> Compressor = MakeSharedPtr<FTestBlockCompressor>();
        FTextureAssetFactory             Factory(Compressor);

        const TArray<FString> Names =
        {
            TEXT("Brick.png"), TEXT("Checker.png"), TEXT("Missing.png"), TEXT("Wall_normal.png"), TEXT("Grey.tga"),
            TEXT("Sky.hdr"), TEXT("Broken.png"), TEXT("Checker_ORM.png"), TEXT("Odd.png"),
        };

        TArray<FTextureBuildJob> Jobs;
        for (const FString& Name : Names)
        {
            Jobs.Emplace().SourcePath = Sources + TEXT("/") + Name;
        }

        TEST_EXPECT(!Factory.BuildTextures(Jobs));

        for (int32 Index = 0; Index < Jobs.Size(); ++Index)
        {
            TArray<FTextureBuildJob> Single;
            Single.Emplace().SourcePath = Jobs[Index].SourcePath;
            Factory.BuildTextures(Single);

            const bool bShouldFail = Names[Index].Equals(TEXT("Missing.png")) || Names[Index].Equals(TEXT("Broken.png"));
            TEST_EXPECT(Jobs[Index].Error.IsEmpty() != bShouldFail);
            TEST_EXPECT(Jobs[Index].Data == Single[0].Data && Jobs[Index].Thumbnail == Single[0].Thumbnail);
            TEST_EXPECT(Jobs[Index].Data.IsEmpty() == bShouldFail);
        }

        TEST_EXPECT(Jobs[2].Error.Contains(TEXT("Couldn't read")) && Jobs[2].Error.Contains(TEXT("Missing.png")));
    }

    TEST_SECTION(TEXT("Textures are encoded several at once, finished in turn with the blocks of each its own, and one that fails fails alone (3.27d)"));
    {
        // Each a colour of its own, two of them stored uncompressed among the rest
        static constexpr int32   NumTextures = 12;
        TArray<FTextureBuildJob> Jobs;
        for (int32 Index = 0; Index < NumTextures; ++Index)
        {
            TArray<uint8> Pixels;
            Pixels.Reset(16 * 16 * 4, static_cast<uint8>(100 + Index));
            FTextureBuildJob& Job = Jobs.Emplace();
            Job.SourcePath = Sources + FString::Printf(TEXT("/Queued%d.png"), Index);
            Job.Settings   = Index == 4 || Index == 5 ? MakeSettings(TEXT("Compress"), FJsonValue(false)) : FJsonValue();
            TEST_EXPECT(WritePng(Job.SourcePath, 16, 16, Pixels));
        }

        TSharedPtr<FTestBlockCompressor> Compressor = MakeSharedPtr<FTestBlockCompressor>();
        FTextureAssetFactory             Factory(Compressor);
        Compressor->FirstFinishDelay = 250;
        Compressor->FailFinishing    = 6;

        TArray<int32> Finished;
        TEST_EXPECT(!Factory.BuildTextures(Jobs, [&Finished](int32 Index) { Finished.Add(Index); }));
        TEST_EXPECT(Compressor->NumBegun == NumTextures - 2 && Compressor->NumFinished == NumTextures - 2 && Compressor->bInOrder && Compressor->NumUnderWay == 0);
        TEST_EXPECT(Compressor->MostUnderWay > 1);

        // The seventh encoded is the ninth texture, as two weren't
        bool bOwnBlocks = Finished.Size() == NumTextures;
        for (int32 Index = 0; bOwnBlocks && Index < NumTextures; ++Index)
        {
            FTextureAssetData Texture;
            FString           Error;
            bOwnBlocks = Finished[Index] == Index;
            if (Index == 8)
            {
                bOwnBlocks = bOwnBlocks && Jobs[Index].Data.IsEmpty() && Jobs[Index].Error.Contains(TEXT("Queued8.png")) && Jobs[Index].Error.Contains(TEXT("says to fail later"));
                continue;
            }

            bOwnBlocks = bOwnBlocks && Jobs[Index].Error.IsEmpty() && TextureAssets::Read(Jobs[Index].Data, Texture, Error) && Texture.Mips.Size() == 5;
            for (int32 Mip = 0; bOwnBlocks && Mip < 5; ++Mip)
            {
                bOwnBlocks = Texture.Format == (Index == 4 || Index == 5 ? ETextureFormat::R8G8B8A8_UNorm : ETextureFormat::BC7_UNorm) && Texture.Mips[Mip].Data.Last() == 100 + Index;
            }
        }

        TEST_EXPECT(bOwnBlocks);
    }

    TEST_SECTION(TEXT("A colour mip averages in linear light, alpha as it is, and a mask's all as they are"));
    {
        // Each channel 32, 96, 160 and 224 across the texels, whose average in linear light is far from their stored average (0 and 255
        // wouldn't do: the sRGB curve leaves them as they are)
        const TArray<uint8> Pixels = { 32, 224, 96, 160, 224, 32, 160, 96, 96, 160, 32, 224, 160, 96, 224, 32 };
        TEST_EXPECT(WritePng(Sources + TEXT("/Halves.png"), 2, 2, Pixels));

        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        const auto           GetMipTexel = [&Texture](int32 Mip, int32 Channel) { return Texture.Mips.Size() > Mip ? int32(Texture.Mips[Mip].Data[Channel]) : -1; };
        const auto           Expected    = [&Pixels](int32 Channel, bool bSRGB)
        {
            double Sum = 0.0;
            for (int32 Texel = 0; Texel < 4; ++Texel)
            {
                const double Value = Pixels[Texel * 4 + Channel] / 255.0;
                Sum += bSRGB && Channel < 3 ? DecodeSRGB(Value) : Value;
            }

            const double Average = Sum / 4.0;
            return static_cast<int32>((bSRGB && Channel < 3 ? EncodeSRGB(Average) : Average) * 255.0 + 0.5);
        };

        bool bColor = BuildOne(Factory, Sources + TEXT("/Halves.png"), MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Color"))), Texture) && Texture.bSRGB;
        for (int32 Channel = 0; bColor && Channel < 4; ++Channel)
        {
            bColor = GetMipTexel(1, Channel) == Expected(Channel, true);
        }

        bool bMask = BuildOne(Factory, Sources + TEXT("/Halves.png"), MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Mask"))), Texture) && !Texture.bSRGB;
        for (int32 Channel = 0; bMask && Channel < 4; ++Channel)
        {
            bMask = GetMipTexel(1, Channel) == Expected(Channel, false);
        }

        TEST_EXPECT(bColor);
        TEST_EXPECT(bMask);
    }

    TEST_SECTION(TEXT("A payload's padding between mips and after the last is zero, so the same mips always give the same bytes"));
    {
        FTextureAssetData Odd;
        Odd.Format = ETextureFormat::R8G8B8A8_UNorm;
        Odd.Usage  = ETextureUsage::Color;
        FTextureMip& Top = Odd.Mips.Emplace();
        Top.Width  = 3;
        Top.Height = 3;
        Top.Data.Reset(36, uint8(7));
        FTextureMip& Bottom = Odd.Mips.Emplace();
        Bottom.Width  = 1;
        Bottom.Height = 1;
        Bottom.Data.Reset(4, uint8(9));

        TArray64<uint8> Payload;
        TextureAssets::Write(Odd, Payload);
        bool   bZero = true;
        uint64 End   = 16 + 2 * 24;
        for (int32 Mip = 0; bZero && Mip < 2; ++Mip)
        {
            uint64 Offset = 0;
            Memory::Memcpy(&Offset, Payload.Data() + 16 + Mip * 24 + 8, sizeof(Offset));
            for (uint64 Byte = End; bZero && Byte < Offset; ++Byte)
            {
                bZero = Payload[static_cast<int32>(Byte)] == 0;
            }

            End = Offset + Odd.Mips[Mip].Data.Size();
        }

        for (uint64 Byte = End; bZero && Byte < uint64(Payload.Size()); ++Byte)
        {
            bZero = Payload[static_cast<int32>(Byte)] == 0;
        }

        TEST_EXPECT(bZero && uint64(Payload.Size()) > End);
    }

    TEST_SECTION(TEXT("A texture payload is read back only when every mip has the size its format gives"));
    {
        FTextureAssetData Texture;
        Texture.Format = ETextureFormat::BC7_UNorm;
        Texture.Usage  = ETextureUsage::Mask;
        Texture.bSRGB  = true;

        const int32 Widths[]  = { 8, 4, 2, 1 };
        const int32 Heights[] = { 4, 2, 1, 1 };
        for (int32 Index = 0; Index < 4; ++Index)
        {
            FTextureMip& Mip = Texture.Mips.Emplace();
            Mip.Width  = Widths[Index];
            Mip.Height = Heights[Index];
            Mip.Data.Reset(static_cast<int32>(TextureAssets::GetMipSize(Texture.Format, Mip.Width, Mip.Height)), static_cast<uint8>(Index + 1));
        }

        TEST_EXPECT(TextureAssets::GetMipSize(ETextureFormat::BC7_UNorm, 8, 4) == 32 && TextureAssets::GetMipSize(ETextureFormat::BC4_UNorm, 1, 1) == 8);
        TEST_EXPECT(TextureAssets::GetRowPitch(ETextureFormat::BC5_UNorm, 10) == 48 && TextureAssets::GetNumRows(ETextureFormat::BC5_UNorm, 10) == 3);

        TArray64<uint8>   Payload;
        FTextureAssetData Read;
        FString           Error;
        TextureAssets::Write(Texture, Payload);
        TEST_EXPECT(TextureAssets::Read(Payload, Read, Error));

        TEST_EXPECT(Read.Format == Texture.Format && Read.Usage == Texture.Usage && Read.bSRGB && Read.Mips.Size() == 4);
        TEST_EXPECT(Read.Mips.Size() == 4 && Read.Mips[1].Width == 4 && Read.Mips[1].Height == 2 && Read.Mips[1].Data == Texture.Mips[1].Data);

        TArray64<uint8> Truncated = Payload;
        Truncated.Resize(Payload.Size() - 8);
        TEST_EXPECT(!TextureAssets::Read(Truncated, Read, Error) && Error.Contains(TEXT("Mip 3")));

        TArray64<uint8> WrongSize = Payload;
        WrongSize[16] = 9;
        TEST_EXPECT(!TextureAssets::Read(WrongSize, Read, Error) && Error.Contains(TEXT("Mip 0")));

        TArray64<uint8> WrongMagic = Payload;
        WrongMagic[0] = 'X';
        TEST_EXPECT(!TextureAssets::Read(WrongMagic, Read, Error) && Error.Contains(TEXT("DXTX")));
    }

    TEST_END();
}

bool FTextureAssetTest::TestSizes()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("An image whose texels need more than 2 GB is decoded rather than refused, as B6 refused it before 3.20f"));
    {
        // A Radiance header claiming 12000 by 12000 float texels, 2.1 GB of them, which fails only at the scanlines it doesn't have
        const ANSICHAR HugeHeader[] = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 12000 +X 12000\n";
        TEST_EXPECT(WriteBytes(Sources + TEXT("/Huge.hdr"), TArray<uint8>(reinterpret_cast<const uint8*>(HugeHeader), static_cast<int32>(sizeof(HugeHeader) - 1))));

        FTextureAssetFactory     Factory;
        TArray<FTextureBuildJob> Jobs;
        Jobs.Emplace().SourcePath = Sources + TEXT("/Huge.hdr");
        TEST_EXPECT(!Factory.BuildTextures(Jobs));
        TEST_EXPECT(Jobs[0].Error.Contains(TEXT("Huge.hdr")) && Jobs[0].Error.Contains(TEXT("ends inside a scanline")));
    }

    TEST_SECTION(TEXT("A two-channel normal map gets its z before its mips are made, rather than averaging to -z (B8)"));
    {
        TEST_EXPECT(WriteRedGreenDDS(Sources + TEXT("/Bumpy_normal.dds"), 4, 4, 128, 128));
        FTextureAssetFactory     Factory;
        TArray<FTextureBuildJob> Jobs;
        Jobs.Emplace().SourcePath = Sources + TEXT("/Bumpy_normal.dds");
        FTextureAssetData Normal;
        FString           Error;
        TEST_EXPECT(Factory.BuildTextures(Jobs) && TextureAssets::Read(Jobs[0].Data, Normal, Error));
        TEST_EXPECT(Normal.Usage == ETextureUsage::Normal && Normal.Format == ETextureFormat::R8G8B8A8_UNorm && Normal.Mips.Size() == 3);
        for (const FTextureMip& Mip : Normal.Mips)
        {
            TEST_EXPECT(Mip.Data.Size() >= 4 && Mip.Data[2] >= 254);
        }
    }

    TEST_SECTION(TEXT("An 8-bit image imported as HDR is made linear by the sRGB curve, as TIFF and DDS are, not stb_image's gamma of 2.2 (B9)"));
    {
        TEST_EXPECT(WritePng(Sources + TEXT("/Grey128.png"), 2, 2, { 128, 128, 128, 255, 128, 128, 128, 255, 128, 128, 128, 255, 128, 128, 128, 255 }));
        FTextureImportSettings Settings;
        Settings.Usage = ETextureUsage::HDR;
        Settings.bSRGB = false;
        FTextureAssetFactory     Factory;
        TArray<FTextureBuildJob> Jobs;
        FTextureBuildJob&        Job = Jobs.Emplace();
        Job.SourcePath = Sources + TEXT("/Grey128.png");
        Job.Settings   = FTextureAssetFactory::WriteSettings(Settings);
        FTextureAssetData Grey;
        FString           Error;
        TEST_EXPECT(Factory.BuildTextures(Jobs) && TextureAssets::Read(Jobs[0].Data, Grey, Error));
        TEST_EXPECT(Grey.Format == ETextureFormat::R16G16B16A16_Float && !Grey.Mips.IsEmpty() && Grey.Mips[0].Data.Size() >= 8);
        if (!Grey.Mips.IsEmpty() && Grey.Mips[0].Data.Size() >= 8)
        {
            // 128 is 0.2158 by the sRGB curve and 0.2195 by gamma 2.2; a half holds either to within 0.0002
            FFloat16 Red;
            Memory::Memcpy(&Red.Encoded, Grey.Mips[0].Data.Data(), sizeof(uint16));
            TEST_EXPECT(Math::Abs(Red.GetFloat() - 0.21586f) < 0.0003f);
        }
    }

    TEST_SECTION(TEXT("An image wider or taller than 16384 imports from its first mip that fits, the largest every RHI loads (B7)"));
    {
        TEST_EXPECT(WritePng(Sources + TEXT("/Wide.png"), 16400, 2, MakeGradient(16400, 2)));
        FTextureAssetFactory     Factory;
        TArray<FTextureBuildJob> Jobs;
        Jobs.Emplace().SourcePath = Sources + TEXT("/Wide.png");
        FTextureAssetData Wide;
        FString           Error;
        TEST_EXPECT(Factory.BuildTextures(Jobs) && TextureAssets::Read(Jobs[0].Data, Wide, Error));
        TEST_EXPECT(!Wide.Mips.IsEmpty() && Wide.Mips[0].Width == 8200 && Wide.Mips[0].Height == 1);
    }

    TEST_SECTION(TEXT("A texture to be compressed whose size isn't a multiple of 4 is resampled to the nearest that is, by area and in linear light (3.20d)"));
    {
        TSharedPtr<FTestBlockCompressor> Compressor = MakeSharedPtr<FTestBlockCompressor>();
        FTextureAssetFactory             Factory(Compressor);
        FTextureAssetFactory             Plain;
        FTextureAssetData                Texture;

        // 1366 by 768, a laptop screen's size, and 1365 by 767, each texel unlike its neighbours
        const auto MakePixels = [](int32 Width, int32 Height)
        {
            TArray<uint8> Pixels;
            for (int32 Y = 0; Y < Height; ++Y)
            {
                for (int32 X = 0; X < Width; ++X)
                {
                    Pixels.Append({ static_cast<uint8>(X * 7 + Y * 3), static_cast<uint8>(X * 13 + Y * 29 + 50), static_cast<uint8>(X * X + Y), static_cast<uint8>(X + Y * 5) });
                }
            }

            return Pixels;
        };

        const TArray<uint8> Screen = MakePixels(1366, 768);
        const TArray<uint8> Uneven = MakePixels(1365, 767);
        TEST_EXPECT(WritePng(Sources + TEXT("/Screen.png"), 1366, 768, Screen));
        TEST_EXPECT(WritePng(Sources + TEXT("/Uneven.png"), 1365, 767, Uneven));

        TArray<FTextureBuildJob> Jobs;
        Jobs.Emplace().SourcePath = Sources + TEXT("/Screen.png");
        FString Error;
        TEST_EXPECT(Factory.BuildTextures(Jobs) && TextureAssets::Read(Jobs[0].Data, Texture, Error) && Jobs[0].Uncompressed.IsEmpty());
        TEST_EXPECT(Texture.Format == ETextureFormat::BC7_UNorm && Texture.Mips.Size() == 11 && Texture.Mips[0].Width == 1368 && Texture.Mips[0].Height == 768 && Texture.Mips[1].Width == 684);
        TEST_EXPECT(!Compressor->LastMips.IsEmpty() && Compressor->LastMips[0].Width == 1368 && MatchesResizedPixels(Compressor->LastMips[0], Screen, 1366, 768, true, 37));

        // Rounded to the nearest, down as well as up, and linear for a mask
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Uneven.png"), MakeSettings(TEXT("Usage"), FJsonValue(TEXT("Mask"))), Texture) && Texture.Mips[0].Width == 1364 && Texture.Mips[0].Height == 768);
        TEST_EXPECT(!Compressor->LastMips.IsEmpty() && MatchesResizedPixels(Compressor->LastMips[0], Uneven, 1365, 767, false, 37));

        // The top mip MaxResolution keeps is the one resized, and the mips below it are made from it
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Screen.png"), MakeSettings(TEXT("MaxResolution"), FJsonValue(int64(1000))), Texture));
        TEST_EXPECT(Texture.Format == ETextureFormat::BC7_UNorm && Texture.Mips.Size() == 10 && Texture.Mips[0].Width == 684 && Texture.Mips[0].Height == 384 && Texture.Mips[1].Width == 342);

        // A normal map stays unit vectors, and an HDR image resizes its floats
        TArray<uint8> Normals;
        for (int32 Texel = 0; Texel < 36; ++Texel)
        {
            Normals.Append({ static_cast<uint8>(Texel % 2 ? 218 : 38), 128, 218, 255 });
        }

        TEST_EXPECT(WritePng(Sources + TEXT("/Odd_normal.png"), 6, 6, Normals));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Odd_normal.png"), FJsonValue(), Texture) && Texture.Format == ETextureFormat::BC5_UNorm && Texture.Mips[0].Width == 8);
        bool bUnit = !Compressor->LastMips.IsEmpty() && Compressor->LastMips[0].Width == 8;
        for (int32 Texel = 0; bUnit && Texel < 64; ++Texel)
        {
            const uint8* Normal = &Compressor->LastMips[0].Data[Texel * 4];
            const double X      = Normal[0] / 127.5 - 1.0;
            const double Y      = Normal[1] / 127.5 - 1.0;
            const double Z      = Normal[2] / 127.5 - 1.0;
            const double Length = Math::Sqrt(X * X + Y * Y + Z * Z);
            bUnit = Math::Abs(Length - 1.0) < 0.02;
        }

        TEST_EXPECT(bUnit);

        TEST_EXPECT(WriteRadiance(Sources + TEXT("/Odd.hdr"), 6, 6, GetPanoramaTexel));
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Odd.hdr"), FJsonValue(), Texture) && Texture.Format == ETextureFormat::BC6H_UF16 && Texture.Mips[0].Width == 8);
        TEST_EXPECT(!Compressor->LastMips.IsEmpty() && MatchesShrunk(Compressor->LastMips[0], 6, 6, 1, GetTexelValue<GetPanoramaTexel>));

        // Not when it won't be compressed, nor when the setting is off
        Jobs.Clear();
        Jobs.Emplace().SourcePath = Sources + TEXT("/Screen.png");
        TEST_EXPECT(Plain.BuildTextures(Jobs) && TextureAssets::Read(Jobs[0].Data, Texture, Error) && Texture.Mips[0].Width == 1366 && Texture.Mips[0].Data == Screen);
        TEST_EXPECT(BuildOne(Factory, Sources + TEXT("/Screen.png"), MakeSettings(TEXT("ResizeToCompress"), FJsonValue(false)), Texture) && Texture.Format == ETextureFormat::R8G8B8A8_UNorm && Texture.Mips[0].Width == 1366);
    }

    TEST_SECTION(TEXT("A panorama wider than its PanoramaWidth is shrunk to it as it's decoded, keeping its shape, each texel its area's average (3.20c)"));
    {
        TEST_EXPECT(WriteRadiance(Sources + TEXT("/Wide.hdr"), 256, 128, GetPanoramaTexel));
        TEST_EXPECT(WriteRadiance(Sources + TEXT("/Uneven.hdr"), 250, 125, GetPanoramaTexel));

        FTextureAssetData Texture;
        TArray<FString>   Warnings;
        TEST_EXPECT(BuildPanorama(Sources + TEXT("/Wide.hdr"), 64, Texture, &Warnings) && Texture.Mips[0].Width == 64 && Texture.Mips[0].Height == 32 && Warnings.IsEmpty());
        TEST_EXPECT(!Texture.Mips.IsEmpty() && MatchesShrunk(Texture.Mips[0], 256, 128, 1, GetTexelValue<GetPanoramaTexel>));

        TEST_EXPECT(BuildPanorama(Sources + TEXT("/Uneven.hdr"), 64, Texture) && Texture.Mips[0].Width == 64 && Texture.Mips[0].Height == 32);
        TEST_EXPECT(!Texture.Mips.IsEmpty() && MatchesShrunk(Texture.Mips[0], 250, 125, 1, GetTexelValue<GetPanoramaTexel>));

        // One no wider than PanoramaWidth is kept as it is
        FTextureAssetData Kept;
        FTextureAssetData Whole;
        TEST_EXPECT(BuildPanorama(Sources + TEXT("/Wide.hdr"), 256, Kept) && BuildPanorama(Sources + TEXT("/Wide.hdr"), 0, Whole));
        TEST_EXPECT(!Kept.Mips.IsEmpty() && !Whole.Mips.IsEmpty() && Kept.Mips[0].Width == 256 && Kept.Mips[0].Data == Whole.Mips[0].Data);
    }

    TEST_SECTION(TEXT("A panorama decoded whole first, such as a DDS or an OpenEXR, is shrunk the same way once it's decoded (3.20c)"));
    {
        // R32G32B32A32_FLOAT, 37 by 21, of values above 0, since a texture keeps none below
        const auto GetValue = [](int32 X, int32 Y, int32 Channel)
        {
            return Channel == 3 ? 1.0 : double(float(X) * 0.375f + float(Y) * 0.125f + float(Channel) * 0.5f + 0.25f);
        };

        TArray<uint8> Payload;
        for (int32 Y = 0; Y < 21; ++Y)
        {
            for (int32 X = 0; X < 37; ++X)
            {
                for (int32 Channel = 0; Channel < 4; ++Channel)
                {
                    const float Value = static_cast<float>(GetValue(X, Y, Channel));
                    Payload.Append(reinterpret_cast<const uint8*>(&Value), 4);
                }
            }
        }

        TEST_EXPECT(WriteBytes(Sources + TEXT("/Strip.dds"), MakeDDS(2, 37, 21, 1, false, 1, Payload)));

        FTextureAssetData Shrunk;
        TArray<FString>   Warnings;
        TEST_EXPECT(BuildPanorama(Sources + TEXT("/Strip.dds"), 16, Shrunk, &Warnings) && Shrunk.Mips[0].Width == 16 && Shrunk.Mips[0].Height == 9);
        TEST_EXPECT(!Shrunk.Mips.IsEmpty() && MatchesShrunk(Shrunk.Mips[0], 37, 21, 1, GetValue));

        // It isn't twice as wide as it's tall
        TEST_EXPECT(Warnings.Size() == 1 && Warnings[0].Contains(TEXT("Strip.dds")) && Warnings[0].Contains(TEXT("37x21")));
    }

    TEST_SECTION(TEXT("A panorama that isn't twice as wide as it's tall warns, naming its size; an OpenEXR cube map unwrapped is (3.20c)"));
    {
        TEST_EXPECT(WriteRadiance(Sources + TEXT("/Square.hdr"), 32, 32, GetPanoramaTexel));

        FTextureAssetData Texture;
        TArray<FString>   Warnings;
        TEST_EXPECT(BuildPanorama(Sources + TEXT("/Square.hdr"), 0, Texture, &Warnings));
        TEST_EXPECT(Warnings.Size() == 1 && Warnings[0].Contains(TEXT("Square.hdr")) && Warnings[0].Contains(TEXT("32x32")));
        TEST_EXPECT(BuildPanorama(Sources + TEXT("/envmap_cube.exr"), 0, Texture, &Warnings) && Warnings.IsEmpty());
    }

    TEST_END();
}

bool TextureAsset_Test()
{
    FTextureAssetTest Test;
    return Test.Run();
}

bool PanoramaLarge_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("PanoramaLargeTests.Scratch"));
    File::DeleteDirectoryTree(Root);
    TEST_EXPECT(File::CreateDirectoryTree(Root));

    TEST_SECTION(TEXT("16384-, 20000-, 32768- and 40000-wide Radiance panoramas import, shrunk to 4096 by their area averages (3.20c, 3.20f)"));
    {
        // The last two's floats are more than an int32 array holds, and the last is wider than a texture can be, so they import only because
        // they're shrunk a row at a time from their texels
        const int32 Sizes[][2] = { { 16384, 8192 }, { 20000, 10000 }, { 32768, 16384 }, { 40000, 20000 } };
        for (const int32 (&Size)[2] : Sizes)
        {
            const FString Path = Root + FString::Printf(TEXT("/Sky%d.hdr"), Size[0]);
            TEST_EXPECT(WriteRadiance(Path, Size[0], Size[1], GetBandedTexel));

            FTextureAssetData Texture;
            TArray<FString>   Warnings;
            TEST_EXPECT(BuildPanorama(Path, 4096, Texture, &Warnings) && Texture.Mips[0].Width == 4096 && Texture.Mips[0].Height == 2048 && Warnings.IsEmpty());
            TEST_EXPECT(!Texture.Mips.IsEmpty() && MatchesShrunk(Texture.Mips[0], Size[0], Size[1], 97, GetTexelValue<GetBandedTexel>));
        }
    }

    File::DeleteDirectoryTree(Root);

    TEST_END();
}

bool TextureLarge_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("TextureLargeTests.Scratch"));
    File::DeleteDirectoryTree(Root);
    TEST_EXPECT(File::CreateDirectoryTree(Root));

    // Bands of values a half float holds exactly, 128 texels wide and 2048 tall, so each mip's texels can be worked out
    const auto GetValue = [](int32 X, int32 Y, int32 Channel)
    {
        switch (Channel)
        {
            case 0:  return 0.5 + 0.25 * ((X / 128) % 7);
            case 1:  return 0.25 + 0.5 * ((Y / 2048) % 5);
            case 2:  return 1.5;
            default: return 1.0;
        }
    };

    const auto MatchesValues = [&GetValue](const FTextureAssetData& Texture)
    {
        bool bTexels = Texture.Mips.Size() == 15 && Texture.Mips[0].Width == 16384 && Texture.Mips[0].Data.Size() == (int64(1) << 31);
        for (int32 Mip = 0; bTexels && Mip < 8; ++Mip)
        {
            const FTextureMip& Level = Texture.Mips[Mip];
            for (int32 Sample = 0; bTexels && Sample < 64; ++Sample)
            {
                const int32 X = (Sample * 1931) % Level.Width;
                const int32 Y = (Sample * 3037) % Level.Height;
                for (int32 Channel = 0; bTexels && Channel < 4; ++Channel)
                {
                    const int64 Index = (int64(Y) * Level.Width + X) * 4 + Channel;
                    FFloat16 Half;
                    Memory::Memcpy(&Half.Encoded, Level.Data.Data() + Index * 2, 2);
                    bTexels = Half.GetFloat() == static_cast<float>(GetValue(X << Mip, Y << Mip, Channel));
                }
            }
        }

        return bTexels;
    };

    TEST_SECTION(TEXT("A 16384 by 16384 RGBA32F OpenEXR of 4 GB imports with its mips: the file read, 4 GB of floats decoded, a payload past 2 GB written as an asset and read back (3.20f)"));
    {
        const FString Source = Root + TEXT("/Big.exr");
        TEST_EXPECT(WriteFloatEXR(Source, 16384, 16384, GetValue));

        TArray<FTextureBuildJob> Jobs;
        Jobs.Emplace().SourcePath = Source;
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        FString              Error;
        TEST_EXPECT(Factory.BuildTextures(Jobs) && TextureAssets::Read(Jobs[0].Data, Texture, Error));
        TEST_EXPECT(Jobs[0].Data.Size() > (int64(5) << 29) && Texture.Format == ETextureFormat::R16G16B16A16_Float && Texture.Mips.Size() == 15);

        TEST_EXPECT(MatchesValues(Texture));

        const uint32 PayloadCRC = CRC32::GenerateParallel(Jobs[0].Data.Data(), static_cast<uint64>(Jobs[0].Data.Size()));
        const int64  Size       = Jobs[0].Data.Size();
        Texture.Mips.Clear(true);

        FAssetFileWriter Writer(FGuid::Create(), EAssetType::Texture);
        Writer.SetChunk(AssetChunk::Data, ::Move(Jobs[0].Data));
        TEST_EXPECT(Writer.SaveToFile(Root + TEXT("/Big.dxrasset"), Error));

        FAssetFileReader Reader;
        TArray64<uint8>  Read;
        TEST_EXPECT(Reader.Open(Root + TEXT("/Big.dxrasset"), Error) && Reader.ReadChunk(AssetChunk::Data, Read, Error));
        TEST_EXPECT(Read.Size() == Size && CRC32::GenerateParallel(Read.Data(), static_cast<uint64>(Read.Size())) == PayloadCRC);
    }

    TEST_SECTION(TEXT("A 16384 by 16384 RGBA16F DDS with its mips, 2.7 GB, is written and imports with the mips it holds (3.28b)"));
    {
        FDDSFile File;
        FString  Error;
        File.Width   = 16384;
        File.Height  = 16384;
        File.NumMips = 15;
        File.Format  = 10;
        TEST_EXPECT(DDS::LayOutSurfaces(File, Error) && File.Surfaces.Size() == 15 && File.Data.Size() > (int64(5) << 29));

        for (int32 Mip = 0; Mip < File.Surfaces.Size(); ++Mip)
        {
            // Rows repeat within a band, so each is made once and copied
            const FDDSSurface& Surface = File.Surfaces[Mip];
            TArray<uint16>     Row;
            Row.Resize(Surface.Width * 4);
            for (int32 Y = 0; Y < Surface.Height; ++Y)
            {
                if (Y == 0 || ((Y << Mip) / 2048) != (((Y - 1) << Mip) / 2048))
                {
                    for (int32 Index = 0; Index < Row.Size(); ++Index)
                    {
                        Row[Index] = FFloat16(static_cast<float>(GetValue((Index / 4) << Mip, Y << Mip, Index % 4))).Encoded;
                    }
                }

                Memory::Memcpy(File.Data.Data() + Surface.Offset + Y * Surface.RowPitch, Row.Data(), static_cast<uint64>(Surface.RowPitch));
            }
        }

        const FString Source = Root + TEXT("/Big.dds");
        TEST_EXPECT(DDS::WriteFile(Source, File, Error));
        File = FDDSFile();

        TArray<FTextureBuildJob> Jobs;
        Jobs.Emplace().SourcePath = Source;
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        TEST_EXPECT(Factory.BuildTextures(Jobs) && TextureAssets::Read(Jobs[0].Data, Texture, Error));
        TEST_EXPECT(Texture.Format == ETextureFormat::R16G16B16A16_Float && MatchesValues(Texture));
    }

    TEST_SECTION(TEXT("Textures of 85 MB are encoded no more than three at once, 256 MB of pixels (3.27d)"));
    {
        TArray<uint8> Pixels;
        Pixels.Reset(4096 * 4096 * 4, 200);
        const FString Source = Root + TEXT("/Wide.png");
        TEST_EXPECT(WritePng(Source, 4096, 4096, Pixels));

        TArray<FTextureBuildJob> Jobs;
        for (int32 Index = 0; Index < 7; ++Index)
        {
            Jobs.Emplace().SourcePath = Source;
        }

        TSharedPtr<FTestBlockCompressor> Compressor = MakeSharedPtr<FTestBlockCompressor>();
        FTextureAssetFactory             Factory(Compressor);
        Compressor->FirstFinishDelay = 4000;
        TEST_EXPECT(Factory.BuildTextures(Jobs) && Compressor->NumFinished == 7 && Compressor->bInOrder);
        TEST_EXPECT(Compressor->MostUnderWay == 3 && Compressor->MostBytesUnderWay <= (int64(256) << 20));
    }

    // Rows of one value each, 2048 to a band, over images of more samples than 32 bits count
    static constexpr int32 BandRows = 2048;
    const auto MatchesBands = [](const FTextureAssetData& Texture, int32 Width, int32 Height, const auto& GetBand)
    {
        bool bMatches = !Texture.Mips.IsEmpty() && Texture.Mips[0].Width == Width && Texture.Mips[0].Height == Height;
        for (int32 Sample = 0; bMatches && Sample < 256; ++Sample)
        {
            const int32 X = Sample % 2 ? Width - 1 - Sample : Sample * 7;
            const int32 Y = static_cast<int32>(int64(Height - 1) * Sample / 255);
            bMatches = GetBand(Texture.Mips[0], (int64(Y) * Width + X) * 4, (Y * 2) / BandRows);
        }

        return bMatches;
    };

    TEST_SECTION(TEXT("A 32768 by 16384 OpenEXR of one half channel, 2^31 floats as RGBA, imports at half its size with its last rows in place (3.27d)"));
    {
        // Each line run-length encoded: its low bytes and its high ones, as the differences the format takes, 128 for no change
        const int32 Width  = 32768;
        const int32 Height = 16384;
        const auto  GetHalf = [](int32 Band) { return FFloat16(0.25f * static_cast<float>(Band + 1)).Encoded; };

        TArray<uint8> File = { 0x76, 0x2F, 0x31, 0x01, 2, 0, 0, 0 };
        const auto AppendAttribute = [&File](const char* Name, const char* Type, const TArray<uint8>& Value)
        {
            File.Append(reinterpret_cast<const uint8*>(Name), static_cast<int32>(strlen(Name)) + 1);
            File.Append(reinterpret_cast<const uint8*>(Type), static_cast<int32>(strlen(Type)) + 1);
            AppendUInt32(File, static_cast<uint32>(Value.Size()));
            File.Append(Value);
        };

        TArray<uint8> Window;
        for (uint32 Value : { 0u, 0u, static_cast<uint32>(Width - 1), static_cast<uint32>(Height - 1) })
        {
            AppendUInt32(Window, Value);
        }

        AppendAttribute("channels", "chlist", { 'Y', 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0 });
        AppendAttribute("compression", "compression", { 1 });
        AppendAttribute("dataWindow", "box2i", Window);
        AppendAttribute("displayWindow", "box2i", Window);
        AppendAttribute("lineOrder", "lineOrder", { 0 });
        AppendAttribute("pixelAspectRatio", "float", { 0, 0, 0x80, 0x3F });
        AppendAttribute("screenWindowCenter", "v2f", { 0, 0, 0, 0, 0, 0, 0, 0 });
        AppendAttribute("screenWindowWidth", "float", { 0, 0, 0x80, 0x3F });
        File.Add(0);

        TArray<TArray<uint8>> Lines;
        for (int32 Band = 0; Band < Height / BandRows; ++Band)
        {
            const uint8    Low  = static_cast<uint8>(GetHalf(Band));
            const uint8    High = static_cast<uint8>(GetHalf(Band) >> 8);
            TArray<uint8>& Line = Lines.Emplace();
            for (const uint8 First : { Low, static_cast<uint8>(High - Low + 128) })
            {
                Line.Append({ 0xFF, First });
                for (int32 Left = Width - 1; Left > 0; Left -= Math::Min(Left, 128))
                {
                    Line.Append({ static_cast<uint8>(Math::Min(Left, 128) - 1), 128 });
                }
            }
        }

        uint64 Offset = uint64(File.Size()) + uint64(Height) * 8;
        for (int32 Y = 0; Y < Height; ++Y)
        {
            AppendUInt32(File, static_cast<uint32>(Offset));
            AppendUInt32(File, static_cast<uint32>(Offset >> 32));
            Offset += 8 + uint64(Lines[Y / BandRows].Size());
        }

        for (int32 Y = 0; Y < Height; ++Y)
        {
            AppendUInt32(File, static_cast<uint32>(Y));
            AppendUInt32(File, static_cast<uint32>(Lines[Y / BandRows].Size()));
            File.Append(Lines[Y / BandRows]);
        }

        FJsonValue Settings = MakeSettings(TEXT("GenerateMips"), FJsonValue(false));
        Settings.AddMember(TEXT("Usage"), FJsonValue(TEXT("HDR")));
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        TEST_EXPECT(WriteBytes(Root + TEXT("/Wide.exr"), File) && BuildOne(Factory, Root + TEXT("/Wide.exr"), Settings, Texture) && Texture.Format == ETextureFormat::R16G16B16A16_Float);
        TEST_EXPECT(MatchesBands(Texture, Width / 2, Height / 2, [&GetHalf](const FTextureMip& Mip, int64 Index, int32 Band)
        {
            FFloat16 Half;
            Memory::Memcpy(&Half.Encoded, Mip.Data.Data() + Index * 2, 2);
            return Half.Encoded == GetHalf(Band);
        }));
    }

    TEST_SECTION(TEXT("A 32768 by 16400 RGBA TIFF of one PackBits strip, past 2^31 samples and a buffer of as many bytes, imports with its last rows in place (3.27d)"));
    {
        const int32   Width  = 32768;
        const int32   Height = 16400;
        const auto    GetByte = [](int32 Band) { return static_cast<uint8>(40 + Band * 20); };
        TArray<uint8> Strip;
        Strip.Reserve(Height * Width / 32);
        for (int32 Y = 0; Y < Height; ++Y)
        {
            // 128 of a byte, 1024 times
            for (int32 Run = 0; Run < Width * 4 / 128; ++Run)
            {
                Strip.Append({ 0x81, GetByte(Y / BandRows) });
            }
        }

        // The strip after the header, then the directory, whose bits per sample are four shorts after it
        TArray<uint8> File = { 'I', 'I', 42, 0 };
        const uint32  Directory = 8 + static_cast<uint32>(Strip.Size());
        AppendUInt32(File, Directory);
        File.Append(Strip);
        const uint32 Entries[][4] =
        {
            { 256, 4, 1, static_cast<uint32>(Width) }, { 257, 4, 1, static_cast<uint32>(Height) }, { 258, 3, 4, Directory + 2 + 10 * 12 + 4 }, { 259, 3, 1, 32773 }, { 262, 3, 1, 2 },
            { 273, 4, 1, 8 }, { 277, 3, 1, 4 }, { 278, 4, 1, static_cast<uint32>(Height) }, { 279, 4, 1, static_cast<uint32>(Strip.Size()) }, { 338, 3, 1, 2 },
        };

        File.Append({ 10, 0 });
        for (const uint32 (&Entry)[4] : Entries)
        {
            File.Append({ static_cast<uint8>(Entry[0]), static_cast<uint8>(Entry[0] >> 8), static_cast<uint8>(Entry[1]), 0 });
            AppendUInt32(File, Entry[2]);
            AppendUInt32(File, Entry[3]);
        }

        AppendUInt32(File, 0);
        File.Append({ 8, 0, 8, 0, 8, 0, 8, 0 });

        FJsonValue Settings = MakeSettings(TEXT("GenerateMips"), FJsonValue(false));
        Settings.AddMember(TEXT("Usage"), FJsonValue(TEXT("Color")));
        FTextureAssetFactory Factory;
        FTextureAssetData    Texture;
        TEST_EXPECT(WriteBytes(Root + TEXT("/Tall.tif"), File) && BuildOne(Factory, Root + TEXT("/Tall.tif"), Settings, Texture));
        TEST_EXPECT(MatchesBands(Texture, Width / 2, Height / 2, [&GetByte](const FTextureMip& Mip, int64 Index, int32 Band)
        {
            return Mip.Data[Index] == GetByte(Band) && Mip.Data[Index + 3] == GetByte(Band);
        }));
    }

    File::DeleteDirectoryTree(Root);

    TEST_END();
}
