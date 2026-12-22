#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatPIC/PIC.h>

#include "TestCommon/TestMacros.h"

static bool ReadPICFixture(const FString& Name, TArray64<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/PNM/") + Name);
    return Handle && File::ReadFile(Handle.Get(), OutBytes);
}

static bool ReadPIC(const TArray64<uint8>& Bytes, FPICImage& OutImage, FString& OutError, bool bDecode = true)
{
    return PIC::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), bDecode, OutImage, OutError);
}

// A PIC header for a Width x 1 image, its packets (each chained but the last), then Rest
static TArray64<uint8> MakePIC(uint16 Width, const TArray<uint8>& Packets, const TArray<uint8>& Rest)
{
    TArray64<uint8> Bytes = { 0x53, 0x80, 0xF6, 0x34 };
    while (Bytes.Size() < 88)
    {
        Bytes.Add(0);
    }

    Bytes.Append({ 'P', 'I', 'C', 'T', static_cast<uint8>(Width >> 8), static_cast<uint8>(Width), 0, 1, 0, 0, 0, 0, 0, 3, 0, 0 });
    Bytes.Append(Packets.Data(), Packets.Size());
    Bytes.Append(Rest.Data(), Rest.Size());
    return Bytes;
}

static bool PICRefusesWith(const TArray64<uint8>& Bytes, const CHAR_T* Expected)
{
    FPICImage Image;
    FString   Error;
    return !ReadPIC(Bytes, Image, Error) && Error.Contains(Expected);
}

bool PIC_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Every PIC fixture write_pnm_pic_fixtures.py wrote reads as the pixels it wrote: uncompressed, pure and mixed runs (16-bit counts too), channels split across packets, alpha"));
    {
        FJsonValue Fixtures;
        TEST_EXPECT(Json::LoadFromFile(Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/PNM/pnm_pic_fixtures.json"), Fixtures));
        int32 Checked = 0;
        for (int32 Index = 0; Index < Fixtures.NumMembers(); ++Index)
        {
            const FString& Name = Fixtures.GetMemberName(Index);
            if (!Name.EndsWith(TEXT(".pic")))
            {
                continue;
            }

            const FJsonValue& Expect = Fixtures.GetMemberValue(Index);
            TArray64<uint8>   Bytes;
            FPICImage         Image;
            FString           Error;
            const bool bMatches = ReadPICFixture(Name, Bytes) && PIC::IsPIC(Bytes.Data(), static_cast<uint64>(Bytes.Size())) && ReadPIC(Bytes, Image, Error)
                && Image.Width == Expect.Find(TEXT("width"))->GetInt64Or(-1) && Image.Height == Expect.Find(TEXT("height"))->GetInt64Or(-1)
                && Image.NumChannels == Expect.Find(TEXT("channels"))->GetInt64Or(-1) && Image.Warnings.IsEmpty()
                && CRC32::Generate(Image.Pixels.Data(), static_cast<uint64>(Image.Pixels.Size())) == static_cast<uint32>(Expect.Find(TEXT("crc"))->GetInt64Or(-1));
            if (!bMatches)
            {
                LOG_ERROR("'%s' doesn't read as written: %s (%d channels)", *Name, *Error, Image.NumChannels);
            }

            TEST_EXPECT(bMatches);
            ++Checked;
        }

        TEST_EXPECT(Checked == 4);
    }

    TEST_SECTION(TEXT("Only the header and packets: the packets' compression and channels"));
    {
        TArray64<uint8> Bytes;
        FPICImage       Image;
        FString         Error;
        TEST_EXPECT(ReadPICFixture(TEXT("rg_mixed_b_uncompressed.pic"), Bytes) && ReadPIC(Bytes, Image, Error, false) && Image.Packets.Size() == 2
            && Image.Packets[0].Compression == 2 && Image.Packets[0].Channels == 0xC0 && Image.Packets[1].Channels == 0x20 && Image.NumChannels == 3 && Image.Pixels.IsEmpty());
    }

    TEST_SECTION(TEXT("Damage read past with a warning: data cut short, and a run past its row's end"));
    {
        FPICImage Image;
        FString   Error;
        TEST_EXPECT(ReadPIC(MakePIC(2, { 0, 8, 0, 0xE0 }, { 1, 2, 3 }), Image, Error) && Image.Warnings.Size() == 1 && Image.Warnings[0].Contains(TEXT("ends early")));
        TEST_EXPECT(ReadPIC(MakePIC(2, { 0, 8, 2, 0x80 }, { 130, 9 }), Image, Error) && Image.Warnings.Size() == 1 && Image.Warnings[0].Contains(TEXT("past the end of their row")));
        TEST_EXPECT(Image.Pixels.Size() == 8 && Image.Pixels[0] == 9 && Image.Pixels[4] == 9 && Image.Pixels[5] == 255);
        TEST_EXPECT(ReadPIC(MakePIC(4, { 0, 8, 1, 0x80 }, { 10, 9 }), Image, Error) && Image.Warnings.Size() == 1 && Image.Warnings[0].Contains(TEXT("past the end of their row")));
    }

    TEST_SECTION(TEXT("Refused by name: not a PIC, channels of other than 8 bits, a compression PIC doesn't have, no pixels, and packets running past the end"));
    {
        TEST_EXPECT(PICRefusesWith({ 0x53, 0x80, 0xF6, 0x35 }, TEXT("PICT")));
        TEST_EXPECT(PICRefusesWith(MakePIC(1, { 0, 16, 0, 0xE0 }, { 0 }), TEXT("16 bits")));
        TEST_EXPECT(PICRefusesWith(MakePIC(1, { 0, 8, 3, 0xE0 }, { 0 }), TEXT("compression is 3")));
        TEST_EXPECT(PICRefusesWith(MakePIC(0, { 0, 8, 0, 0xE0 }, {}), TEXT("without pixels")));
        TEST_EXPECT(PICRefusesWith(MakePIC(1, { 1, 8, 0 }, {}), TEXT("run past the end")));
    }

    TEST_END();
}
