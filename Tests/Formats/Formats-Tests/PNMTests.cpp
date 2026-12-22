#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatPIC/PIC.h>
#include <FormatPNM/PNM.h>

#include "TestCommon/TestMacros.h"

#include <cstring>

static FString GetPNMFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/PNM/") + Name;
}

static bool ReadPNMFixture(const FString& Name, TArray64<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(GetPNMFixturePath(Name));
    return Handle && File::ReadFile(Handle.Get(), OutBytes);
}

static TArray64<uint8> MakeBytes(const char* Text, const TArray<uint8>& Rest = {})
{
    TArray64<uint8> Bytes;
    Bytes.Reset(reinterpret_cast<const uint8*>(Text), static_cast<int64>(std::strlen(Text)));
    Bytes.Append(Rest.Data(), Rest.Size());
    return Bytes;
}

static bool ReadPNM(const TArray64<uint8>& Bytes, FPNMImage& OutImage, FString& OutError, bool bDecode = true)
{
    return PNM::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), bDecode, OutImage, OutError);
}

static bool PNMRefusesWith(const TArray64<uint8>& Bytes, const CHAR_T* Expected)
{
    FPNMImage Image;
    FString   Error;
    return !ReadPNM(Bytes, Image, Error) && Error.Contains(Expected);
}

static uint32 GetDecodeCRC(const FPNMImage& Image)
{
    if (!Image.Colors.IsEmpty())
    {
        return CRC32::Generate(Image.Colors.Data(), static_cast<uint64>(Image.Colors.Size()) * sizeof(float));
    }

    if (!Image.Samples.IsEmpty())
    {
        return CRC32::Generate(Image.Samples.Data(), static_cast<uint64>(Image.Samples.Size()) * sizeof(uint16));
    }

    return CRC32::Generate(Image.Pixels.Data(), static_cast<uint64>(Image.Pixels.Size()));
}

bool PNM_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Every Netpbm fixture write_pnm_pic_fixtures.py wrote reads as the samples it wrote: PBM, PGM and PPM plain and raw at any largest value, PAM's tuple types, PFM either byte order, and the first of two images"));
    {
        FJsonValue Fixtures;
        TEST_EXPECT(Json::LoadFromFile(GetPNMFixturePath(TEXT("pnm_pic_fixtures.json")), Fixtures));
        int32 Checked = 0;
        for (int32 Index = 0; Index < Fixtures.NumMembers(); ++Index)
        {
            const FString& Name = Fixtures.GetMemberName(Index);
            if (Name.EndsWith(TEXT(".pic")))
            {
                continue;
            }

            const FJsonValue& Expect = Fixtures.GetMemberValue(Index);
            TArray64<uint8>   Bytes;
            FPNMImage         Image;
            FString           Error;
            const bool bMatches = ReadPNMFixture(Name, Bytes) && PNM::IsPNM(Bytes.Data(), static_cast<uint64>(Bytes.Size())) && ReadPNM(Bytes, Image, Error)
                && Image.Width == Expect.Find(TEXT("width"))->GetInt64Or(-1) && Image.Height == Expect.Find(TEXT("height"))->GetInt64Or(-1)
                && Image.NumChannels == Expect.Find(TEXT("channels"))->GetInt64Or(-1) && Image.Warnings.IsEmpty()
                && GetDecodeCRC(Image) == static_cast<uint32>(Expect.Find(TEXT("crc"))->GetInt64Or(-1));
            if (!bMatches)
            {
                LOG_ERROR("'%s' doesn't read as written: %s (%d channels)", *Name, *Error, Image.NumChannels);
            }

            TEST_EXPECT(bMatches);
            ++Checked;
        }

        TEST_EXPECT(Checked == 16);
    }

    TEST_SECTION(TEXT("Only the header: the kind, size, largest value and channels"));
    {
        TArray64<uint8> Bytes;
        FPNMImage       Image;
        FString         Error;
        TEST_EXPECT(ReadPNMFixture(TEXT("grey_alpha_4095.pam"), Bytes) && ReadPNM(Bytes, Image, Error, false) && Image.Kind == EPNMKind::Arbitrary
            && Image.MaxValue == 4095 && Image.NumChannels == 2 && Image.Samples.IsEmpty());
        TEST_EXPECT(ReadPNM(MakeBytes("Pf\n3 2\n-1.0\n"), Image, Error, false) && Image.Kind == EPNMKind::FloatGrey && Image.Width == 3 && Image.NumChannels == 1);
    }

    TEST_SECTION(TEXT("Damage read past with a warning: samples cut short, and samples past the largest value"));
    {
        FPNMImage Image;
        FString   Error;
        TEST_EXPECT(ReadPNM(MakeBytes("P5\n2 2\n255\n", { 1, 2, 3 }), Image, Error) && Image.Warnings.Size() == 1 && Image.Warnings[0].Contains(TEXT("end early")));
        TEST_EXPECT(Image.Pixels.Size() == 16 && Image.Pixels[8] == 3 && Image.Pixels[12] == 0 && Image.Pixels[15] == 255);
        TEST_EXPECT(ReadPNM(MakeBytes("P2\n2 1\n15\n7 99\n"), Image, Error) && Image.Warnings.Size() == 1 && Image.Warnings[0].Contains(TEXT("past its largest")));
        TEST_EXPECT(Image.Pixels.Size() == 8 && Image.Pixels[0] == 119 && Image.Pixels[4] == 255);
    }

    TEST_SECTION(TEXT("Refused by name: not Netpbm, a PAM header without ENDHDR, of 5 samples or of a tuple type with other samples, a largest value outside 1 to 65535, no pixels, and a PFM scale of 0"));
    {
        TEST_EXPECT(PNMRefusesWith(MakeBytes("P8\n1 1\n"), TEXT("P1 to P7")));
        TEST_EXPECT(PNMRefusesWith(MakeBytes("P7\nWIDTH 1\nHEIGHT 1\nDEPTH 1\nMAXVAL 255\n"), TEXT("ENDHDR")));
        TEST_EXPECT(PNMRefusesWith(MakeBytes("P7\nWIDTH 1\nHEIGHT 1\nDEPTH 5\nMAXVAL 255\nENDHDR\n"), TEXT("5 samples")));
        TEST_EXPECT(PNMRefusesWith(MakeBytes("P7\nWIDTH 1\nHEIGHT 1\nDEPTH 1\nMAXVAL 255\nTUPLTYPE RGB\nENDHDR\n"), TEXT("RGB, with 1 samples rather than its 3")));
        TEST_EXPECT(PNMRefusesWith(MakeBytes("P7\nWIDTH 1\nHEIGHT 1\nDEPTH 3\nMAXVAL 255\nTUPLTYPE GRAYSCALE_ALPHA\nENDHDR\n"), TEXT("rather than its 2")));
        TEST_EXPECT(PNMRefusesWith(MakeBytes("P5\n1 1\n70000\n"), TEXT("70000")) && PNMRefusesWith(MakeBytes("P5\n1 1\n0\n"), TEXT("outside 1 to 65535")));
        TEST_EXPECT(PNMRefusesWith(MakeBytes("P5\n0 1\n255\n"), TEXT("0 x 1")));
        TEST_EXPECT(PNMRefusesWith(MakeBytes("P6 1048576 1048576 255\n"), TEXT("isn't a size")) && PNMRefusesWith(MakeBytes("PF\n1048576 1048576\n-1\n"), TEXT("isn't a size")));
        TEST_EXPECT(PNMRefusesWith(MakeBytes("PF\n1 1\n0\n"), TEXT("scale is 0")));
        TEST_EXPECT(!PNM::IsPNM(reinterpret_cast<const uint8*>("P6x"), 3) && PNM::IsPNM(reinterpret_cast<const uint8*>("P6\n"), 3));
    }

    TEST_END();
}
