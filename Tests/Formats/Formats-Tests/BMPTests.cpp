#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatBMP/BMP.h>
#include <FormatPNG/PNG.h>

#include "TestCommon/TestMacros.h"

static FString GetBMPFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/BMP/") + Name;
}

static bool ReadBMPFixture(const FString& Name, TArray64<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(GetBMPFixturePath(Name));
    return Handle && File::ReadFile(Handle.Get(), OutBytes);
}

static bool ReadBMP(const TArray64<uint8>& Bytes, FBMPImage& OutImage, FString& OutError, bool bDecode = true)
{
    return BMP::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), bDecode, OutImage, OutError);
}

static void AppendLittleEndian(TArray64<uint8>& Bytes, uint32 Value, int32 Size)
{
    for (int32 Index = 0; Index < Size; ++Index)
    {
        Bytes.Add(static_cast<uint8>(Value >> (Index * 8)));
    }
}

// A file header and a BITMAPINFOHEADER-sized header of HeaderSize bytes for a Width x Height bitmap, then Rest
static TArray64<uint8> MakeBMP(const char* Magic, uint32 HeaderSize, int32 Width, int32 Height, uint16 Bits, uint32 Compression, const TArray<uint8>& Rest)
{
    TArray64<uint8> Bytes = { static_cast<uint8>(Magic[0]), static_cast<uint8>(Magic[1]) };
    AppendLittleEndian(Bytes, 14 + HeaderSize + Rest.Size(), 4);
    AppendLittleEndian(Bytes, 0, 4);
    AppendLittleEndian(Bytes, 14 + HeaderSize, 4);
    AppendLittleEndian(Bytes, HeaderSize, 4);
    AppendLittleEndian(Bytes, static_cast<uint32>(Width), 4);
    AppendLittleEndian(Bytes, static_cast<uint32>(Height), 4);
    AppendLittleEndian(Bytes, 1, 2);
    AppendLittleEndian(Bytes, Bits, 2);
    AppendLittleEndian(Bytes, Compression, 4);
    while (Bytes.Size() < 14 + int64(HeaderSize))
    {
        Bytes.Add(0);
    }

    Bytes.Append(Rest.Data(), Rest.Size());
    return Bytes;
}

static bool RefusesWith(const TArray64<uint8>& Bytes, const CHAR_T* Expected)
{
    FBMPImage Image;
    FString   Error;
    return !ReadBMP(Bytes, Image, Error) && Error.Contains(Expected);
}

bool BMP_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Every fixture write_bmp_fixtures.py wrote reads as the pixels it wrote: each header, depth, bitfield layout and RLE, either way up, and a PNG and JPEG inside"));
    {
        FJsonValue Fixtures;
        TEST_EXPECT(Json::LoadFromFile(GetBMPFixturePath(TEXT("bmp_fixtures.json")), Fixtures) && Fixtures.NumMembers() >= 22);
        for (int32 Index = 0; Index < Fixtures.NumMembers(); ++Index)
        {
            const FString&    Name   = Fixtures.GetMemberName(Index);
            const FJsonValue& Expect = Fixtures.GetMemberValue(Index);

            TArray64<uint8> Bytes;
            FBMPImage       Image;
            FString         Error;
            bool bMatches = ReadBMPFixture(Name, Bytes) && BMP::IsBMP(Bytes.Data(), static_cast<uint64>(Bytes.Size())) && ReadBMP(Bytes, Image, Error)
                && Image.Width == Expect.Find(TEXT("width"))->GetInt64Or(-1) && Image.Height == Expect.Find(TEXT("height"))->GetInt64Or(-1)
                && Image.NumChannels == Expect.Find(TEXT("channels"))->GetInt64Or(-1) && Image.Warnings.IsEmpty()
                && CRC32::Generate(Image.Pixels.Data(), static_cast<uint64>(Image.Pixels.Size())) == static_cast<uint32>(Expect.Find(TEXT("crc"))->GetInt64Or(-1));
            if (const FJsonValue* ProfileSize = Expect.Find(TEXT("icc_size")))
            {
                bMatches = bMatches && Image.ICCProfile.Size() == ProfileSize->GetInt64Or(-1)
                    && CRC32::Generate(Image.ICCProfile.Data(), static_cast<uint64>(Image.ICCProfile.Size())) == static_cast<uint32>(Expect.Find(TEXT("icc_crc"))->GetInt64Or(-1));
            }

            if (!bMatches)
            {
                LOG_ERROR("'%s' doesn't read as written: %s (%d channels)", *Name, *Error, Image.NumChannels);
            }

            TEST_EXPECT(bMatches);
        }
    }

    TEST_SECTION(TEXT("Only the headers without decoding: the header, depth, compression, row order and channels, an embedded PNG's from the PNG"));
    {
        TArray64<uint8> Bytes;
        FBMPImage       Image;
        FString         Error;
        TEST_EXPECT(ReadBMPFixture(TEXT("rgb24_topdown.bmp"), Bytes) && ReadBMP(Bytes, Image, Error, false) && Image.Header == EBMPHeader::Info && Image.bTopDown
            && Image.BitsPerPixel == 24 && Image.NumChannels == 3 && Image.Pixels.IsEmpty());
        TEST_EXPECT(ReadBMPFixture(TEXT("pal8_os2v1.bmp"), Bytes) && ReadBMP(Bytes, Image, Error, false) && Image.Header == EBMPHeader::OS2V1 && !Image.bTopDown);
        TEST_EXPECT(ReadBMPFixture(TEXT("rle24_os2v2.bmp"), Bytes) && ReadBMP(Bytes, Image, Error, false) && Image.Header == EBMPHeader::OS2V2 && Image.Compression == 4);
        TEST_EXPECT(ReadBMPFixture(TEXT("argb4444_v3.bmp"), Bytes) && ReadBMP(Bytes, Image, Error, false) && Image.Header == EBMPHeader::V3 && Image.NumChannels == 4);
        TEST_EXPECT(ReadBMPFixture(TEXT("embedded_png.bmp"), Bytes) && ReadBMP(Bytes, Image, Error, false) && Image.Compression == 5 && Image.NumChannels == 3
            && Image.Width == 37 && Image.Pixels.IsEmpty());
    }

    TEST_SECTION(TEXT("Damage read past with a warning: rows cut short, an RLE stream without its end, and palette indices past the palette's end"));
    {
        TArray64<uint8> Bytes;
        FBMPImage       Image;
        FString         Error;
        TEST_EXPECT(ReadBMPFixture(TEXT("rgb24_bottomup.bmp"), Bytes));
        Bytes.Resize(Bytes.Size() - 200);
        TEST_EXPECT(ReadBMP(Bytes, Image, Error) && Image.Warnings.Size() == 1 && Image.Warnings[0].Contains(TEXT("ends after")) && Image.Pixels[3] == 255 && Image.Pixels[0] == 0);

        TEST_EXPECT(ReadBMPFixture(TEXT("rle8.bmp"), Bytes));
        Bytes.Resize(Bytes.Size() - 40);
        TEST_EXPECT(ReadBMP(Bytes, Image, Error) && Image.Warnings.Size() == 1 && Image.Warnings[0].Contains(TEXT("end-of-bitmap")));

        // A 2 x 1 8-bit bitmap with a one-entry palette whose second pixel is index 7
        TArray64<uint8> Indexed = MakeBMP("BM", 40, 2, 1, 8, 0, { 10, 20, 30, 0, 0, 7, 0, 0 });
        Indexed[46] = 1;
        Indexed[10] = 14 + 40 + 4;
        TEST_EXPECT(ReadBMP(Indexed, Image, Error) && Image.Warnings.Size() == 1 && Image.Warnings[0].Contains(TEXT("past the palette's end")));
        TEST_EXPECT(Image.Pixels.Size() == 8 && Image.Pixels[0] == 30 && Image.Pixels[1] == 20 && Image.Pixels[2] == 10 && Image.Pixels[4] == 0 && Image.Pixels[7] == 255);

        // A 32-bit bitmap missing its last row, its fourth bytes all zero in the row it has, so they aren't alpha
        TEST_EXPECT(ReadBMP(MakeBMP("BM", 40, 2, 2, 32, 0, { 1, 2, 3, 0, 4, 5, 6, 0 }), Image, Error) && Image.Warnings.Size() == 1 && Image.NumChannels == 3 && Image.Pixels.Size() == 16);
        TEST_EXPECT(Image.Pixels.Size() == 16 && Image.Pixels[3] == 255 && Image.Pixels[7] == 255 && Image.Pixels[8] == 3 && Image.Pixels[11] == 255 && Image.Pixels[15] == 255);
    }

    TEST_SECTION(TEXT("Bitfields leaving a channel out give it zero, and those with gaps take the bits up to the highest"));
    {
        FBMPImage Image;
        FString   Error;
        TArray64<uint8> RedOnly = MakeBMP("BM", 40, 1, 1, 32, 3, { 0, 0, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0 });
        RedOnly[10] = 14 + 40 + 12;
        TEST_EXPECT(ReadBMP(RedOnly, Image, Error) && Image.Pixels.Size() == 4 && Image.Pixels[0] == 255 && Image.Pixels[1] == 0 && Image.Pixels[2] == 0 && Image.Pixels[3] == 255);

        // Red's mask is binary 1011, its largest value 11, so 1010 is 10 of 11
        TArray64<uint8> Gapped = MakeBMP("BM", 40, 1, 1, 32, 3, { 0x0B, 0, 0, 0, 0, 0xFF, 0, 0, 0, 0, 0xFF, 0, 0x0A, 0, 0, 0 });
        Gapped[10] = 14 + 40 + 12;
        TEST_EXPECT(ReadBMP(Gapped, Image, Error) && Image.Pixels.Size() == 4 && Image.Pixels[0] > 100 && Image.Pixels[1] == 0 && Image.Pixels[2] == 0);
    }

    TEST_SECTION(TEXT("An embedded PNG's ICC profile and orientation come with it"));
    {
        const uint8      Pixel[] = { 10, 20, 30 };
        const FImageView View(Pixel, 1, 1, EImageFormat::R8G8B8);

        FPNGWriteOptions Options;
        Options.ICCProfileName = TEXT("Scanner");
        Options.ICCProfile     = { 1, 2, 3, 4, 5 };

        TArray64<uint8> PNGBytes;
        FString         Error;
        TEST_EXPECT(PNG::Write(View, PNGBytes, Error, Options));

        FBMPImage       Image;
        TArray64<uint8> Bytes = MakeBMP("BM", 40, 1, 1, 0, 5, {});
        Bytes.Append(PNGBytes.Data(), PNGBytes.Size());
        TEST_EXPECT(ReadBMP(Bytes, Image, Error) && Image.ICCProfile == Options.ICCProfile && Image.Orientation == 0 && Image.Pixels.Size() == 4 && Image.Pixels[0] == 10);

        // An Exif orientation of 6 and a profile put into the fixture's JPEG after its SOI
        const uint8 Segments[] = { 0xFF, 0xE1, 0, 34, 'E', 'x', 'i', 'f', 0, 0, 'M', 'M', 0, 42, 0, 0, 0, 8, 0, 1, 0x01, 0x12, 0, 3, 0, 0, 0, 1, 0, 6, 0, 0, 0, 0, 0, 0,
            0xFF, 0xE2, 0, 19, 'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E', 0, 1, 1, 7, 8, 9 };
        TArray64<uint8> Whole;
        TEST_EXPECT(ReadBMPFixture(TEXT("embedded_jpeg.bmp"), Whole) && Whole.Size() > 100);
        const int64 SOI = Whole.Size() > 100 ? int64(Whole[10]) | (int64(Whole[11]) << 8) : 0;
        Bytes.Clear();
        Bytes.Append(Whole.Data(), SOI + 2);
        Bytes.Append(Segments, ARRAY_COUNT(Segments));
        Bytes.Append(Whole.Data() + SOI + 2, Whole.Size() - SOI - 2);
        TEST_EXPECT(ReadBMP(Bytes, Image, Error) && Image.Orientation == 6 && Image.ICCProfile == TArray<uint8>({ 7, 8, 9 }) && Image.Warnings.IsEmpty());
    }

    TEST_SECTION(TEXT("Refused by name: OS/2 bitmap arrays and icons, header sizes BMP doesn't have, CMYK, 64-bit scRGB, OS/2's Huffman fax bitmaps, depths a compression can't have and no pixels"));
    {
        TEST_EXPECT(RefusesWith(MakeBMP("BA", 40, 1, 1, 24, 0, { 0, 0, 0, 0 }), TEXT("bitmap array")));
        TEST_EXPECT(RefusesWith(MakeBMP("CI", 40, 1, 1, 24, 0, { 0, 0, 0, 0 }), TEXT("icon or pointer")));
        TEST_EXPECT(RefusesWith(MakeBMP("BM", 100, 1, 1, 24, 0, { 0, 0, 0, 0 }), TEXT("100 bytes")));
        TEST_EXPECT(RefusesWith(MakeBMP("BM", 40, 1, 1, 32, 11, { 0, 0, 0, 0 }), TEXT("CMYK")));
        TEST_EXPECT(RefusesWith(MakeBMP("BM", 40, 1, 1, 64, 0, { 0, 0, 0, 0, 0, 0, 0, 0 }), TEXT("scRGB")));
        TEST_EXPECT(RefusesWith(MakeBMP("BM", 64, 1, 1, 1, 3, { 0, 0, 0, 0 }), TEXT("Huffman")));
        TEST_EXPECT(RefusesWith(MakeBMP("BM", 40, 1, 1, 4, 1, { 0, 0, 0, 0 }), TEXT("4 bits a pixel with compression 1")));
        TEST_EXPECT(RefusesWith(MakeBMP("BM", 40, 0, 1, 24, 0, { 0, 0, 0, 0 }), TEXT("without pixels")));
        TEST_EXPECT(RefusesWith(MakeBMP("BM", 40, 2147483647, 2147483647, 24, 0, {}), TEXT("isn't a size")));
        TEST_EXPECT(RefusesWith({ 0x89, 0x50, 0x4E, 0x47 }, TEXT("\"BM\"")));

        const TArray64<uint8> Valid = MakeBMP("BM", 40, 1, 1, 24, 0, { 1, 2, 3, 0 });
        TEST_EXPECT(BMP::IsBMP(Valid.Data(), static_cast<uint64>(Valid.Size())) && !BMP::IsBMP(Valid.Data(), 10));
    }

    TEST_END();
}
