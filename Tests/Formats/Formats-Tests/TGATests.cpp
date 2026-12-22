#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatTGA/TGA.h>

#include "TestCommon/TestMacros.h"

static FString GetTGAFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/TGA/") + Name;
}

static bool ReadTGAFixture(const FString& Name, TArray64<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(GetTGAFixturePath(Name));
    return Handle && File::ReadFile(Handle.Get(), OutBytes);
}

static bool ReadTGA(const TArray64<uint8>& Bytes, FTGAImage& OutImage, FString& OutError, bool bDecode = true)
{
    return TGA::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), bDecode, OutImage, OutError);
}

// An 18-byte header and the bytes after it
static TArray64<uint8> MakeTGA(uint8 ColorMapType, uint8 ImageType, uint16 MapLength, uint8 MapDepth, uint16 Width, uint16 Height, uint8 Depth, uint8 Descriptor,
    const TArray<uint8>& Rest)
{
    TArray64<uint8> Bytes = { 0, ColorMapType, ImageType, 0, 0, static_cast<uint8>(MapLength), static_cast<uint8>(MapLength >> 8), MapDepth, 0, 0, 0, 0,
        static_cast<uint8>(Width), static_cast<uint8>(Width >> 8), static_cast<uint8>(Height), static_cast<uint8>(Height >> 8), Depth, Descriptor };
    Bytes.Append(Rest.Data(), Rest.Size());
    return Bytes;
}

static bool RefusesWith(const TArray64<uint8>& Bytes, const CHAR_T* Expected)
{
    FTGAImage Image;
    FString   Error;
    return !ReadTGA(Bytes, Image, Error) && Error.Contains(Expected);
}

bool TGA_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Every fixture write_tga_fixtures.py wrote reads as the pixels it wrote: each image type raw and RLE, every depth, origin and colour map, and the extension area's alpha"));
    {
        FJsonValue Fixtures;
        TEST_EXPECT(Json::LoadFromFile(GetTGAFixturePath(TEXT("tga_fixtures.json")), Fixtures) && Fixtures.NumMembers() >= 30);
        for (int32 Index = 0; Index < Fixtures.NumMembers(); ++Index)
        {
            const FString&    Name   = Fixtures.GetMemberName(Index);
            const FJsonValue& Expect = Fixtures.GetMemberValue(Index);

            TArray64<uint8> Bytes;
            FTGAImage       Image;
            FString         Error;
            const bool bMatches = ReadTGAFixture(Name, Bytes) && TGA::IsTGA(Bytes.Data(), static_cast<uint64>(Bytes.Size())) && ReadTGA(Bytes, Image, Error)
                && Image.Width == Expect.Find(TEXT("width"))->GetInt64Or(-1) && Image.Height == Expect.Find(TEXT("height"))->GetInt64Or(-1)
                && Image.NumChannels == Expect.Find(TEXT("channels"))->GetInt64Or(-1) && Image.Warnings.IsEmpty()
                && CRC32::Generate(Image.Pixels.Data(), static_cast<uint64>(Image.Pixels.Size())) == static_cast<uint32>(Expect.Find(TEXT("crc"))->GetInt64Or(-1));
            if (!bMatches)
            {
                LOG_ERROR("'%s' doesn't read as written: %s (%d channels)", *Name, *Error, Image.NumChannels);
            }

            TEST_EXPECT(bMatches);
        }
    }

    TEST_SECTION(TEXT("Only the header and extension area without decoding: the type, depths, alpha bits, attribute type and channels"));
    {
        TArray64<uint8> Bytes;
        FTGAImage       Image;
        FString         Error;
        TEST_EXPECT(ReadTGAFixture(TEXT("map8_bgra32_rle.tga"), Bytes) && ReadTGA(Bytes, Image, Error, false) && Image.ImageType == 9 && Image.PixelDepth == 8
            && Image.MapEntryDepth == 32 && Image.AlphaBits == 8 && Image.AttributeType == -1 && Image.NumChannels == 4 && Image.Pixels.IsEmpty());
        TEST_EXPECT(ReadTGAFixture(TEXT("rgba32_attribute4.tga"), Bytes) && ReadTGA(Bytes, Image, Error, false) && Image.AttributeType == 4 && Image.NumChannels == 4);
        TEST_EXPECT(ReadTGAFixture(TEXT("rgba32_attribute1.tga"), Bytes) && ReadTGA(Bytes, Image, Error, false) && Image.AttributeType == 1 && Image.NumChannels == 3);
    }

    TEST_SECTION(TEXT("Damage read past with a warning: image data cut short, and colour map indices past the map's end"));
    {
        TArray64<uint8> Bytes;
        FTGAImage       Image;
        FString         Error;
        TEST_EXPECT(ReadTGAFixture(TEXT("rgb24_tl.tga"), Bytes));
        Bytes.Resize(Bytes.Size() - 30);
        TEST_EXPECT(ReadTGA(Bytes, Image, Error) && Image.Warnings.Size() == 1 && Image.Warnings[0].Contains(TEXT("ends after")));
        TEST_EXPECT(Image.Pixels.Size() == 23 * 13 * 4 && Image.Pixels[Image.Pixels.Size() - 4] == 0 && Image.Pixels[Image.Pixels.Size() - 1] == 255);

        // Two 8-bit indices into a two-entry map starting at 5: 6 is the second entry, 9 is past the end
        const TArray64<uint8> Mapped = MakeTGA(1, 1, 2, 24, 2, 1, 8, 0x20, { 10, 20, 30, 40, 50, 60, 6, 9 });
        TArray64<uint8> First5 = Mapped;
        First5[3] = 5;
        TEST_EXPECT(ReadTGA(First5, Image, Error) && Image.Warnings.Size() == 1 && Image.Warnings[0].Contains(TEXT("past the map's end")));
        TEST_EXPECT(Image.Pixels.Size() == 8 && Image.Pixels[0] == 60 && Image.Pixels[1] == 50 && Image.Pixels[2] == 40 && Image.Pixels[4] == 0 && Image.Pixels[7] == 255);

        // A 32-bit map without alpha and an index past its end, which doesn't make the zero in the map alpha
        TEST_EXPECT(ReadTGA(MakeTGA(1, 1, 1, 32, 2, 1, 8, 0x20, { 10, 20, 30, 0, 0, 5 }), Image, Error) && Image.Warnings.Size() == 1 && Image.NumChannels == 3);
        TEST_EXPECT(Image.Pixels.Size() == 8 && Image.Pixels[0] == 30 && Image.Pixels[3] == 255 && Image.Pixels[7] == 255);
    }

    TEST_SECTION(TEXT("Refused by name: no image data, the obsolete Huffman and quadtree types, a colour-mapped image without a map, depths a type can't have, no pixels and interleaved rows; IsTGA turns down what isn't a header"));
    {
        TEST_EXPECT(RefusesWith(MakeTGA(0, 0, 0, 0, 1, 1, 8, 0, { 0 }), TEXT("image type 0")));
        TEST_EXPECT(RefusesWith(MakeTGA(0, 32, 0, 0, 1, 1, 8, 0, { 0 }), TEXT("Huffman")));
        TEST_EXPECT(RefusesWith(MakeTGA(0, 1, 0, 0, 1, 1, 8, 0, { 0 }), TEXT("without a colour map")));
        TEST_EXPECT(RefusesWith(MakeTGA(1, 1, 1, 20, 1, 1, 8, 0, { 0, 0, 0, 0 }), TEXT("20 bits")));
        TEST_EXPECT(RefusesWith(MakeTGA(0, 2, 0, 0, 1, 1, 8, 0, { 0 }), TEXT("8 bits")));
        TEST_EXPECT(RefusesWith(MakeTGA(0, 3, 0, 0, 1, 1, 24, 0, { 0, 0, 0 }), TEXT("24 bits")));
        TEST_EXPECT(RefusesWith(MakeTGA(0, 2, 0, 0, 0, 1, 24, 0, { 0, 0, 0 }), TEXT("without pixels")));
        TEST_EXPECT(RefusesWith(MakeTGA(0, 2, 0, 0, 1, 1, 24, 0x40, { 0, 0, 0 }), TEXT("interleaved")));
        TEST_EXPECT(RefusesWith(MakeTGA(1, 1, 300, 24, 1, 1, 8, 0, { 0 }), TEXT("runs past the end")));

        const TArray64<uint8> Valid = MakeTGA(0, 2, 0, 0, 1, 1, 24, 0, { 1, 2, 3 });
        TEST_EXPECT(TGA::IsTGA(Valid.Data(), static_cast<uint64>(Valid.Size())) && !TGA::IsTGA(Valid.Data(), 17));
        const uint8 PNG[18] = { 137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82, 0, 0 };
        TEST_EXPECT(!TGA::IsTGA(PNG, sizeof(PNG)));
    }

    TEST_END();
}
