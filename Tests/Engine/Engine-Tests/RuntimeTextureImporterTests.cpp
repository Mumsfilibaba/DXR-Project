#include "RuntimeTextureImporterTests.h"

#include <Core/Containers/SharedPtr.h>
#include <Core/Filesystem/File.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <Engine/Assets/AssetImporters/TextureImporterBase.h>
#include <Engine/Assets/AssetImporters/TextureImporterDDS.h>
#include <Engine/Resources/Texture.h>
#include <RendererCore/TextureResourceData.h>
#include <AssetCore/ImageFile.h>

#include "TestCommon/TestFile.h"
#include "TestCommon/TestMacros.h"

static constexpr uint32 DDS_HEADER_SIZE = 128;
static constexpr uint32 DDS_FLAGS_MIPS  = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000;
static constexpr uint32 DDS_FOURCC      = 0x4;
static constexpr uint32 DDSRGB          = 0x40;
static constexpr uint32 DDS_ALPHA       = 0x1;
static constexpr uint32 DDS_LUMINANCE   = 0x20000;
static constexpr uint32 DDS_BUMP_DUDV   = 0x80000;

static void WriteLittle32(TArray<uint8>& Bytes, int32 Offset, uint32 Value)
{
    for (int32 Index = 0; Index < 4; ++Index)
    {
        Bytes[Offset + Index] = static_cast<uint8>(Value >> (Index * 8));
    }
}

// A DDS header written field by field, so the test doesn't read its files with the reader it checks
static TArray<uint8> MakeDDSHeader(uint32 Width, uint32 Height, uint32 NumMips, uint32 PixelFlags, uint32 FourCC, uint32 BitCount, const uint32 (&Masks)[4])
{
    TArray<uint8> Bytes;
    Bytes.Resize(DDS_HEADER_SIZE);
    Memory::Memzero(Bytes.Data(), DDS_HEADER_SIZE);
    WriteLittle32(Bytes, 0, 0x20534444);
    WriteLittle32(Bytes, 4, 124);
    WriteLittle32(Bytes, 8, DDS_FLAGS_MIPS);
    WriteLittle32(Bytes, 12, Height);
    WriteLittle32(Bytes, 16, Width);
    WriteLittle32(Bytes, 28, NumMips);
    WriteLittle32(Bytes, 76, 32);
    WriteLittle32(Bytes, 80, PixelFlags);
    WriteLittle32(Bytes, 84, FourCC);
    WriteLittle32(Bytes, 88, BitCount);
    for (int32 Index = 0; Index < 4; ++Index)
    {
        WriteLittle32(Bytes, 92 + Index * 4, Masks[Index]);
    }

    WriteLittle32(Bytes, 108, 0x1000 | (NumMips > 1 ? 0x400000 | 0x8 : 0));
    return Bytes;
}

static void AppendDX10Header(TArray<uint8>& Bytes, uint32 Format, uint32 MiscFlags)
{
    const int32 Offset = Bytes.Size();
    Bytes.Resize(Offset + 20);
    Memory::Memzero(Bytes.Data() + Offset, 20);
    WriteLittle32(Bytes, Offset, Format);
    WriteLittle32(Bytes, Offset + 4, 3);
    WriteLittle32(Bytes, Offset + 8, MiscFlags);
    WriteLittle32(Bytes, Offset + 12, 1);
}

// Mip bytes that differ from mip to mip and byte to byte
static void AppendMip(TArray<uint8>& Bytes, int32 Size, uint8 Seed)
{
    for (int32 Index = 0; Index < Size; ++Index)
    {
        Bytes.Add(static_cast<uint8>(Seed * 31 + Index * 7));
    }
}

// The texture's mip as the file holds it from Offset: its pitches and its bytes
static bool MatchesMip(const FTexture2D& Texture, uint32 Mip, const TArray<uint8>& File, int32 Offset, int64 RowPitch, int64 SlicePitch)
{
    const FTextureResourceData* Data = Texture.GetTextureResourceData();
    if (!Data || !Data->GetMipData(Mip) || Data->GetMipRowPitch(Mip) != RowPitch || Data->GetMipSlicePitch(Mip) != SlicePitch || Offset + SlicePitch > File.Size())
    {
        return false;
    }

    return Memory::Memcmp(Data->GetMipData(Mip), File.Data() + Offset, static_cast<uint64>(SlicePitch)) == 0;
}

// What the base importer must give for an image: the decoder's RGBA cut to the channels the image has, grey from red and its alpha from the fourth
template<typename SampleType>
static bool MatchesImage(const FTexture2D& Texture, const TArray64<SampleType>& RGBA, int32 Width, int32 Height, int32 Channels)
{
    const FTextureResourceData* Data = Texture.GetTextureResourceData();
    const int64 RowPitch = int64(Width) * Channels * sizeof(SampleType);
    if (!Data || !Data->GetMipData(0) || RGBA.Size() != int64(Width) * Height * 4 || Texture.GetWidth() != uint32(Width) || Texture.GetHeight() != uint32(Height) ||
        Data->GetMipRowPitch(0) != RowPitch || Data->GetMipSlicePitch(0) != RowPitch * Height || Data->GetMipData(1))
    {
        return false;
    }

    const SampleType* Samples = static_cast<const SampleType*>(Data->GetMipData(0));
    for (int64 Pixel = 0; Pixel < int64(Width) * Height; ++Pixel)
    {
        for (int32 Channel = 0; Channel < Channels; ++Channel)
        {
            const int32 Source = Channels == 2 && Channel == 1 ? 3 : Channel;
            if (Samples[Pixel * Channels + Channel] != RGBA[Pixel * 4 + Source])
            {
                return false;
            }
        }
    }

    return true;
}

bool RuntimeTextureImporters_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("RuntimeTextureImporterTests.Scratch"));
    File::DeleteDirectoryTree(Root);
    File::CreateDirectoryTree(Root);
    FTextureImporterDDS  DDSImporter;
    FTextureImporterBase BaseImporter;

    TEST_SECTION(TEXT("A DDS loads in the format it names, with every mip's pitches and bytes as the file holds them"));
    {
        static constexpr uint32 NoMasks[4] = { 0, 0, 0, 0 };
        TArray<uint8> File = MakeDDSHeader(8, 8, 4, DDS_FOURCC, 0x31545844, 0, NoMasks);
        AppendMip(File, 32, 1);
        AppendMip(File, 8, 2);
        AppendMip(File, 8, 3);
        AppendMip(File, 8, 4);
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/BC1.dds"), File));

        TSharedPtr<FTexture> Texture = DDSImporter.ImportFromFile(FStringView(Root + TEXT("/BC1.dds")));
        TEST_EXPECT(Texture && Texture->GetFormat() == EFormat::BC1_UNorm);
        if (Texture)
        {
            const FTexture2D& Texture2D = *Texture->GetTexture2D();
            TEST_EXPECT(Texture2D.GetWidth() == 8 && Texture2D.GetHeight() == 8);
            TEST_EXPECT(MatchesMip(Texture2D, 0, File, DDS_HEADER_SIZE, 16, 32));
            TEST_EXPECT(MatchesMip(Texture2D, 1, File, DDS_HEADER_SIZE + 32, 8, 8));
            TEST_EXPECT(MatchesMip(Texture2D, 2, File, DDS_HEADER_SIZE + 40, 8, 8));
            TEST_EXPECT(MatchesMip(Texture2D, 3, File, DDS_HEADER_SIZE + 48, 8, 8));
            TEST_EXPECT(!Texture2D.GetTextureResourceData()->GetMipData(4));
        }

        File = MakeDDSHeader(4, 4, 1, DDS_FOURCC, 0x30315844, 0, NoMasks);
        AppendDX10Header(File, 99, 0);
        AppendMip(File, 16, 5);
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/BC7.dds"), File));
        Texture = DDSImporter.ImportFromFile(FStringView(Root + TEXT("/BC7.dds")));
        TEST_EXPECT(Texture && Texture->GetFormat() == EFormat::BC7_UNorm_SRGB && MatchesMip(*Texture->GetTexture2D(), 0, File, DDS_HEADER_SIZE + 20, 16, 16));
    }

    TEST_SECTION(TEXT("A DDS with more mips than a texture resource holds isn't loaded, and one with as many is"));
    {
        static constexpr uint32 NoMasks[4] = { 0, 0, 0, 0 };
        for (const uint32 NumMips : { uint32(MAX_TEXTURE_MIPS), uint32(MAX_TEXTURE_MIPS + 1) })
        {
            const uint32  Width = 1u << (NumMips - 1);
            TArray<uint8> File  = MakeDDSHeader(Width, 4, NumMips, DDS_FOURCC, 0x31545844, 0, NoMasks);
            for (uint32 Mip = 0; Mip < NumMips; ++Mip)
            {
                AppendMip(File, static_cast<int32>(Math::Max(Width >> (Mip + 2), 1u) * 8), static_cast<uint8>(Mip));
            }

            TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/Mips.dds"), File));
            const TSharedPtr<FTexture> Texture = DDSImporter.ImportFromFile(FStringView(Root + TEXT("/Mips.dds")));
            TEST_EXPECT((Texture != nullptr) == (NumMips == MAX_TEXTURE_MIPS));
            TEST_EXPECT(!Texture || Memory::Memcmp(Texture->GetTexture2D()->GetTextureResourceData()->GetMipData(NumMips - 1), File.Data() + File.Size() - 8, 8) == 0);
        }
    }

    TEST_SECTION(TEXT("A legacy DDS given by bit masks loads in the format tinyddsloader took it as"));
    {
        static constexpr uint32 RGBAMasks[4]      = { 0xFF, 0xFF00, 0xFF0000, 0xFF000000 };
        static constexpr uint32 LuminanceMasks[4] = { 0xFF, 0, 0, 0 };
        TArray<uint8> File = MakeDDSHeader(2, 2, 2, DDSRGB | DDS_ALPHA, 0, 32, RGBAMasks);
        AppendMip(File, 16, 6);
        AppendMip(File, 4, 7);
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/RGBA.dds"), File));
        TSharedPtr<FTexture> Texture = DDSImporter.ImportFromFile(FStringView(Root + TEXT("/RGBA.dds")));
        TEST_EXPECT(Texture && Texture->GetFormat() == EFormat::R8G8B8A8_Unorm);
        TEST_EXPECT(Texture && MatchesMip(*Texture->GetTexture2D(), 0, File, DDS_HEADER_SIZE, 8, 16) && MatchesMip(*Texture->GetTexture2D(), 1, File, DDS_HEADER_SIZE + 16, 4, 4));

        File = MakeDDSHeader(3, 2, 1, DDS_LUMINANCE, 0, 8, LuminanceMasks);
        AppendMip(File, 6, 8);
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/L8.dds"), File));
        Texture = DDSImporter.ImportFromFile(FStringView(Root + TEXT("/L8.dds")));
        TEST_EXPECT(Texture && Texture->GetFormat() == EFormat::R8_Unorm && MatchesMip(*Texture->GetTexture2D(), 0, File, DDS_HEADER_SIZE, 3, 6));

        // Q8W8V8U8 as Direct3D wrote it, without the flag for alpha
        File = MakeDDSHeader(2, 2, 1, DDS_BUMP_DUDV, 0, 32, RGBAMasks);
        AppendMip(File, 16, 9);
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/Bump.dds"), File));
        Texture = DDSImporter.ImportFromFile(FStringView(Root + TEXT("/Bump.dds")));
        TEST_EXPECT(Texture && Texture->GetFormat() == EFormat::R8G8B8A8_Snorm && MatchesMip(*Texture->GetTexture2D(), 0, File, DDS_HEADER_SIZE, 8, 16));
    }

    TEST_SECTION(TEXT("A cube map DDS, or one in a format the engine has none of, isn't loaded"));
    {
        static constexpr uint32 NoMasks[4] = { 0, 0, 0, 0 };
        TArray<uint8> File = MakeDDSHeader(4, 4, 1, DDS_FOURCC, 0x30315844, 0, NoMasks);
        AppendDX10Header(File, 98, 0x4);
        for (int32 Face = 0; Face < 6; ++Face)
        {
            AppendMip(File, 16, static_cast<uint8>(Face));
        }

        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/Cube.dds"), File));
        TEST_EXPECT(!DDSImporter.ImportFromFile(FStringView(Root + TEXT("/Cube.dds"))));

        File = MakeDDSHeader(4, 4, 1, DDS_FOURCC, 0x30315844, 0, NoMasks);
        AppendDX10Header(File, 130, 0);
        AppendMip(File, 32, 9);
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/YUV.dds"), File));
        TEST_EXPECT(!DDSImporter.ImportFromFile(FStringView(Root + TEXT("/YUV.dds"))));
    }

    TEST_SECTION(TEXT("An image loads in the channels it has, grey as R and grey with alpha as RG, colour as RGBA, at 8 or 16 bits as stored"));
    {
        struct FCase
        {
            const CHAR_T* Name;
            EFormat       Format;
            int32         Channels;
        };

        static constexpr FCase Cases[] =
        {
            { TEXT("basn0g08.png"), EFormat::R8_Unorm,           1 },
            { TEXT("basn4a08.png"), EFormat::R8G8_Unorm,         2 },
            { TEXT("basn2c08.png"), EFormat::R8G8B8A8_Unorm,     4 },
            { TEXT("basn3p08.png"), EFormat::R8G8B8A8_Unorm,     4 },
            { TEXT("basn6a08.png"), EFormat::R8G8B8A8_Unorm,     4 },
            { TEXT("basn0g16.png"), EFormat::R16_Unorm,          1 },
            { TEXT("basn6a16.png"), EFormat::R16G16B16A16_Unorm, 4 },
        };

        const FString Suite = Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/Corpus/Images/PngSuite/");
        for (const FCase& Case : Cases)
        {
            const FString Path = Suite + Case.Name;
            TArray64<uint8> Bytes;
            {
                TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Path);
                TEST_EXPECT(FileHandle && File::ReadFile(FileHandle.Get(), Bytes));
            }

            FDecodedImage Image;
            FString       Error;
            TEST_EXPECT(ImageFile::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Image, Error));

            TSharedPtr<FTexture> Texture = BaseImporter.ImportFromFile(FStringView(Path));
            TEST_EXPECT(Texture && Texture->GetFormat() == Case.Format);
            if (Texture)
            {
                const bool bWide = Case.Format == EFormat::R16_Unorm || Case.Format == EFormat::R16G16B16A16_Unorm;
                TEST_EXPECT(bWide ? MatchesImage(*Texture->GetTexture2D(), Image.Samples, Image.Width, Image.Height, Case.Channels) : MatchesImage(*Texture->GetTexture2D(), Image.Pixels, Image.Width, Image.Height, Case.Channels));
            }
        }
    }

    TEST_SECTION(TEXT("A Radiance picture loads as RGBA floats, each mantissa times two to its exponent less 136, alpha 1"));
    {
        const char Header[] = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 2\n";
        TArray<uint8> File;
        for (int32 Index = 0; Header[Index]; ++Index)
        {
            File.Add(static_cast<uint8>(Header[Index]));
        }

        static constexpr uint8 Pixels[] = { 128, 64, 32, 129, 0, 0, 0, 0 };
        for (uint8 Byte : Pixels)
        {
            File.Add(Byte);
        }

        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/Flat.hdr"), File));
        TSharedPtr<FTexture> Texture = BaseImporter.ImportFromFile(FStringView(Root + TEXT("/Flat.hdr")));
        TEST_EXPECT(Texture && Texture->GetFormat() == EFormat::R32G32B32A32_Float);
        if (Texture)
        {
            static constexpr float Expected[] = { 1.0f, 0.5f, 0.25f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f };
            const FTextureResourceData* Data = Texture->GetTexture2D()->GetTextureResourceData();
            TEST_EXPECT(Data->GetMipRowPitch(0) == 32 && Memory::Memcmp(Data->GetMipData(0), Expected, sizeof(Expected)) == 0);
        }
    }

    TEST_SECTION(TEXT("A file that isn't an image isn't loaded, and each importer takes only its own extensions"));
    {
        TArray<uint8> File;
        AppendMip(File, 64, 10);
        TEST_EXPECT(TestFile::WriteBytes(Root + TEXT("/Noise.png"), File));
        TEST_EXPECT(!BaseImporter.ImportFromFile(FStringView(Root + TEXT("/Noise.png"))));
        TEST_EXPECT(!BaseImporter.ImportFromFile(FStringView(Root + TEXT("/Missing.png"))));

        for (const CHAR_T* Name : { TEXT("a.PNG"), TEXT("a.jpeg"), TEXT("a.psb"), TEXT("a.pic"), TEXT("a.pam"), TEXT("a.pfm"), TEXT("a.hdr"), TEXT("a.gif") })
        {
            TEST_EXPECT(BaseImporter.MatchExtenstion(Name) && !DDSImporter.MatchExtenstion(Name));
        }

        TEST_EXPECT(DDSImporter.MatchExtenstion(TEXT("a.DDS")) && !BaseImporter.MatchExtenstion(TEXT("a.dds")));
        TEST_EXPECT(!BaseImporter.MatchExtenstion(TEXT("a.exr")) && !BaseImporter.MatchExtenstion(TEXT("a.tif")));
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
