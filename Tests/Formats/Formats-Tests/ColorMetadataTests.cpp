#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Image/Exif.h>
#include <Core/Image/ICC.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatPNG/PNG.h>
#include <FormatTIFF/TIFF.h>

#include "TestCommon/TestMacros.h"

#include <cstring>

static void AppendBigEndian32(TArray<uint8>& Bytes, uint32 Value)
{
    for (int32 Shift = 24; Shift >= 0; Shift -= 8)
    {
        Bytes.Add(static_cast<uint8>(Value >> Shift));
    }
}

static void AppendText(TArray<uint8>& Bytes, const char* Text)
{
    for (int32 Index = 0; Text[Index]; ++Index)
    {
        Bytes.Add(static_cast<uint8>(Text[Index]));
    }
}

static void WriteBigEndian32(TArray<uint8>& Bytes, int32 Offset, uint32 Value)
{
    for (int32 Index = 0; Index < 4; ++Index)
    {
        Bytes[Offset + Index] = static_cast<uint8>(Value >> (24 - Index * 8));
    }
}

// An ICC profile of a header and one desc tag, written field by field: version 2's textDescriptionType, or version 4's
// multiLocalizedUnicodeType with a German record before the English one
static TArray<uint8> MakeProfile(uint8 MajorVersion, const char* ColorSpace, const char* Description)
{
    TArray<uint8> Tag;
    if (MajorVersion < 4)
    {
        AppendText(Tag, "desc");
        AppendBigEndian32(Tag, 0);
        AppendBigEndian32(Tag, static_cast<uint32>(std::strlen(Description) + 1));
        AppendText(Tag, Description);
        Tag.Add(0);
    }
    else
    {
        static constexpr const char* German = "Beschreibung";
        const uint32 GermanLength  = static_cast<uint32>(std::strlen(German)) * 2;
        const uint32 EnglishLength = static_cast<uint32>(std::strlen(Description)) * 2;
        AppendText(Tag, "mluc");
        AppendBigEndian32(Tag, 0);
        AppendBigEndian32(Tag, 2);
        AppendBigEndian32(Tag, 12);
        AppendText(Tag, "deDE");
        AppendBigEndian32(Tag, GermanLength);
        AppendBigEndian32(Tag, 40);
        AppendText(Tag, "enUS");
        AppendBigEndian32(Tag, EnglishLength);
        AppendBigEndian32(Tag, 40 + GermanLength);
        for (const char* Text : { German, Description })
        {
            for (int32 Index = 0; Text[Index]; ++Index)
            {
                Tag.Add(0);
                Tag.Add(static_cast<uint8>(Text[Index]));
            }
        }
    }

    TArray<uint8> Profile;
    Profile.Resize(128);
    Memory::Memzero(Profile.Data(), 128);
    Profile[8] = MajorVersion;
    for (int32 Index = 0; Index < 4; ++Index)
    {
        Profile[16 + Index] = static_cast<uint8>(ColorSpace[Index]);
        Profile[36 + Index] = static_cast<uint8>("acsp"[Index]);
    }

    AppendBigEndian32(Profile, 1);
    AppendText(Profile, "desc");
    AppendBigEndian32(Profile, 144);
    AppendBigEndian32(Profile, static_cast<uint32>(Tag.Size()));
    Profile.Append(Tag);
    WriteBigEndian32(Profile, 0, static_cast<uint32>(Profile.Size()));
    return Profile;
}

// An Exif block of a TIFF header and one IFD whose single entry is the orientation, in either byte order
static TArray<uint8> MakeExif(bool bBigEndian, uint16 Orientation, uint16 Type = 3)
{
    TArray<uint8> Bytes;
    const auto Append = [&Bytes, bBigEndian](uint32 Value, int32 Size)
    {
        for (int32 Index = 0; Index < Size; ++Index)
        {
            const int32 Shift = bBigEndian ? (Size - 1 - Index) * 8 : Index * 8;
            Bytes.Add(static_cast<uint8>(Value >> Shift));
        }
    };

    Bytes.Add(bBigEndian ? 'M' : 'I');
    Bytes.Add(bBigEndian ? 'M' : 'I');
    Append(42, 2);
    Append(8, 4);
    Append(1, 2);
    Append(0x0112, 2);
    Append(Type, 2);
    Append(1, 4);
    Append(Orientation, 2);
    Append(0, 2);
    Append(0, 4);
    return Bytes;
}

static bool ReadFixture(const FString& Path, TArray64<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Path);
    return Handle && File::ReadFile(Handle.Get(), OutBytes);
}

bool ColorMetadata_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("An ICC profile's version, colour space and description, from version 2's text and version 4's English record"));
    {
        FICCProfile Profile;
        FString     Error;
        TArray<uint8> Bytes = MakeProfile(2, "RGB ", "Adobe RGB (1998)");
        TEST_EXPECT(ICC::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Profile, Error));
        TEST_EXPECT(Profile.MajorVersion == 2 && Profile.ColorSpace == 0x52474220 && Profile.Description == TEXT("Adobe RGB (1998)"));
        TEST_EXPECT(!ICC::IsSRGB(Profile));

        Bytes = MakeProfile(4, "RGB ", "sRGB IEC61966-2.1");
        TEST_EXPECT(ICC::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Profile, Error));
        TEST_EXPECT(Profile.MajorVersion == 4 && Profile.Description == TEXT("sRGB IEC61966-2.1") && ICC::IsSRGB(Profile));

        Bytes = MakeProfile(2, "RGB ", "sRGB built-in");
        TEST_EXPECT(ICC::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Profile, Error) && ICC::IsSRGB(Profile));

        // Those whose names have sRGB or its standard's number in them without being it
        for (const char* Name : { "GIMP built-in Linear sRGB", "sRGB-elle-V2-g10.icc", "scRGB IEC61966-2-2", "opRGB IEC 61966-2-5" })
        {
            Bytes = MakeProfile(2, "RGB ", Name);
            TEST_EXPECT(ICC::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Profile, Error) && !ICC::IsSRGB(Profile));
        }

        Bytes = MakeProfile(2, "RGB ", "IEC 61966-2-1 Default RGB Colour Space");
        TEST_EXPECT(ICC::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Profile, Error) && ICC::IsSRGB(Profile));

        Bytes = MakeProfile(2, "GRAY", "sRGB-like grey");
        TEST_EXPECT(ICC::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Profile, Error) && Profile.ColorSpace == 0x47524159 && !ICC::IsSRGB(Profile));
    }

    TEST_SECTION(TEXT("Bytes that aren't a profile are refused; a description that runs past the end is left out"));
    {
        FICCProfile Profile;
        FString     Error;
        TArray<uint8> Bytes = MakeProfile(2, "RGB ", "Display P3");
        Bytes[36] = 'x';
        TEST_EXPECT(!ICC::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Profile, Error) && !Error.IsEmpty());

        Bytes = MakeProfile(2, "RGB ", "Display P3");
        WriteBigEndian32(Bytes, 128, 5000);
        TEST_EXPECT(!ICC::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Profile, Error));

        Bytes = MakeProfile(2, "RGB ", "Display P3");
        WriteBigEndian32(Bytes, 140, 4000);
        TEST_EXPECT(ICC::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Profile, Error) && Profile.Description.IsEmpty());

        Bytes = MakeProfile(4, "RGB ", "Display P3");
        WriteBigEndian32(Bytes, 144 + 16 + 12 + 8, 4000);
        TEST_EXPECT(ICC::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), Profile, Error) && Profile.Description == TEXT("Beschreibung"));

        TEST_EXPECT(!ICC::Read(Bytes.Data(), 100, Profile, Error));
        TEST_EXPECT(!ICC::Read(nullptr, 0, Profile, Error));
    }

    TEST_SECTION(TEXT("The real profiles in RockySoil's TIFF and PNG, as OpenImageIO reads them"));
    {
        const FString Textures = Paths::GetEngineDir() + TEXT("/Assets/Textures/");
        TArray64<uint8> Bytes;
        FString         Error;
        FICCProfile     Profile;

        FTIFFImage Height;
        TEST_EXPECT(ReadFixture(Textures + TEXT("RockySoil_Height.tif"), Bytes) && TIFF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, Height, Error));
        TEST_EXPECT(ICC::Read(Height.ICCProfile.Data(), static_cast<uint64>(Height.ICCProfile.Size()), Profile, Error));
        TEST_EXPECT(Profile.MajorVersion == 2 && Profile.ColorSpace == 0x47524159 && Profile.Description == TEXT("Dot Gain 15%") && !ICC::IsSRGB(Profile));

        FPNGImage Albedo;
        TEST_EXPECT(ReadFixture(Textures + TEXT("RockySoil_Albedo.png"), Bytes) && PNG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, Albedo, Error));
        TEST_EXPECT(ICC::Read(Albedo.ICCProfile.Data(), static_cast<uint64>(Albedo.ICCProfile.Size()), Profile, Error));
        TEST_EXPECT(Profile.Description == TEXT("sRGB display profile with display hardware configuration data derived from calibration") && ICC::IsSRGB(Profile));
    }

    TEST_SECTION(TEXT("Exif's orientation from its first IFD in either byte order; one out of range, of another type or past the end gives 0"));
    {
        for (bool bBigEndian : { false, true })
        {
            static constexpr uint16 Orientations[] = { 1, 3, 6, 8 };
            for (uint16 Orientation : Orientations)
            {
                const TArray<uint8> Bytes = MakeExif(bBigEndian, Orientation);
                TEST_EXPECT(Exif::ReadOrientation(Bytes.Data(), static_cast<uint64>(Bytes.Size())) == Orientation);
            }
        }

        TArray<uint8> Bytes = MakeExif(false, 9);
        TEST_EXPECT(Exif::ReadOrientation(Bytes.Data(), static_cast<uint64>(Bytes.Size())) == 0);
        Bytes = MakeExif(true, 6, 4);
        TEST_EXPECT(Exif::ReadOrientation(Bytes.Data(), static_cast<uint64>(Bytes.Size())) == 0);
        Bytes = MakeExif(true, 6);
        TEST_EXPECT(Exif::ReadOrientation(Bytes.Data(), 19) == 0);
        Bytes[0] = 'X';
        TEST_EXPECT(Exif::ReadOrientation(Bytes.Data(), static_cast<uint64>(Bytes.Size())) == 0);
        TEST_EXPECT(Exif::ReadOrientation(nullptr, 0) == 0);
        TEST_EXPECT(FString(Exif::DescribeOrientation(6)) == TEXT("turned 90 degrees clockwise"));
    }

    TEST_END();
}
