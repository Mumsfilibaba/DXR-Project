#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatGIF/GIF.h>

#include "TestCommon/TestMacros.h"

static FString GetGIFFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/GIF/") + Name;
}

static bool ReadGIFFixture(const FString& Name, TArray64<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(GetGIFFixturePath(Name));
    return Handle && File::ReadFile(Handle.Get(), OutBytes);
}

static bool ReadGIF(const TArray64<uint8>& Bytes, int32 Frame, FGIFImage& OutImage, FString& OutError, bool bDecode = true)
{
    return GIF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), bDecode, Frame, OutImage, OutError);
}

// A GIF89a of a 2 x 2 screen with a two-entry global table (black and white) and one 2 x 2 image coded with LZW code width 2: clear,
// the codes given, end
static TArray64<uint8> MakeTinyGIF(uint8 ScreenFlags = 0x80, uint8 CodeWidth = 2, const TArray<uint8>& Codes = { 0x0C, 0x5C })
{
    TArray64<uint8> Bytes = { 'G', 'I', 'F', '8', '9', 'a', 2, 0, 2, 0, ScreenFlags, 0, 0 };
    if (ScreenFlags & 0x80)
    {
        Bytes.Append({ 0, 0, 0, 255, 255, 255 });
    }

    Bytes.Append({ 0x2C, 0, 0, 0, 0, 2, 0, 2, 0, 0, CodeWidth, static_cast<uint8>(Codes.Size()) });
    Bytes.Append(Codes.Data(), Codes.Size());
    Bytes.Append({ 0, 0x3B });
    return Bytes;
}

static bool RefusesWith(const TArray64<uint8>& Bytes, int32 Frame, const CHAR_T* Expected)
{
    FGIFImage Image;
    FString   Error;
    return !ReadGIF(Bytes, Frame, Image, Error) && Error.Contains(Expected);
}

bool GIF_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Every frame of every fixture write_gif_fixtures.py wrote composes as written: LZW at every width, a full table kept and cleared often, interlacing, palettes, transparency and every disposal"));
    {
        FJsonValue Fixtures;
        TEST_EXPECT(Json::LoadFromFile(GetGIFFixturePath(TEXT("gif_fixtures.json")), Fixtures) && Fixtures.NumMembers() >= 9);
        for (int32 Index = 0; Index < Fixtures.NumMembers(); ++Index)
        {
            const FString&    Name   = Fixtures.GetMemberName(Index);
            const FJsonValue& Expect = Fixtures.GetMemberValue(Index);
            const FJsonValue& Frames = *Expect.Find(TEXT("frames"));

            TArray64<uint8> Bytes;
            TEST_EXPECT(ReadGIFFixture(Name, Bytes) && GIF::IsGIF(Bytes.Data(), static_cast<uint64>(Bytes.Size())));
            for (int32 Frame = 0; Frame < Frames.Num(); ++Frame)
            {
                FGIFImage  Image;
                FString    Error;
                const bool bMatches = ReadGIF(Bytes, Frame, Image, Error) && Image.Width == Expect.Find(TEXT("width"))->GetInt64Or(-1)
                    && Image.Height == Expect.Find(TEXT("height"))->GetInt64Or(-1) && Image.NumFrames == Frames.Num() && Image.Warnings.IsEmpty()
                    && Image.NumChannels == Frames[Frame].Find(TEXT("channels"))->GetInt64Or(-1)
                    && CRC32::Generate(Image.Pixels.Data(), static_cast<uint64>(Image.Pixels.Size())) == static_cast<uint32>(Frames[Frame].Find(TEXT("crc"))->GetInt64Or(-1));
                if (!bMatches)
                {
                    LOG_ERROR("'%s' frame %d doesn't compose as written: %s", *Name, Frame, *Error);
                }

                TEST_EXPECT(bMatches);
            }
        }
    }

    TEST_SECTION(TEXT("Only the frames counted without decoding, and whether the one taken can be transparent"));
    {
        TArray64<uint8> Bytes;
        FGIFImage       Image;
        FString         Error;
        TEST_EXPECT(ReadGIFFixture(TEXT("animated_disposal.gif"), Bytes) && ReadGIF(Bytes, 2, Image, Error, false) && Image.NumFrames == 4 && Image.Frame == 2
            && Image.NumChannels == 4 && Image.Pixels.IsEmpty());
        TEST_EXPECT(ReadGIFFixture(TEXT("global256.gif"), Bytes) && ReadGIF(Bytes, 0, Image, Error, false) && Image.NumFrames == 1 && Image.NumChannels == 3);
    }

    TEST_SECTION(TEXT("A tiny GIF decodes, and damage is read past with a warning: LZW data cut short or holding a code it can't have, and indices past the colour table"));
    {
        // Codes 4 (clear), 1, 0 and 6 (1 0) at 3 bits, then 5 (end) at 4 as the table reaches 8: white, black, white, black
        FGIFImage Image;
        FString   Error;
        TEST_EXPECT(ReadGIF(MakeTinyGIF(), 0, Image, Error) && Image.Pixels.Size() == 16 && Image.Warnings.IsEmpty());
        TEST_EXPECT(Image.Pixels.Size() == 16 && Image.Pixels[0] == 255 && Image.Pixels[4] == 0 && Image.Pixels[8] == 255 && Image.Pixels[12] == 0 && Image.Pixels[15] == 255);

        TEST_EXPECT(ReadGIF(MakeTinyGIF(0x80, 2, { 0x0C }), 0, Image, Error) && Image.Warnings.Size() == 1 && Image.Warnings[0].Contains(TEXT("ends early")));

        // Code 7, past the table's next code, straight after the first
        TEST_EXPECT(ReadGIF(MakeTinyGIF(0x80, 2, { 0xCC, 0x01 }), 0, Image, Error) && Image.Warnings.Size() == 1 && Image.Warnings[0].Contains(TEXT("can't have")));

        // Index 3 in a two-entry table: clear (4), 3, end (5)
        TEST_EXPECT(ReadGIF(MakeTinyGIF(0x80, 2, { 0x5C, 0x01 }), 0, Image, Error) && Image.Warnings.Size() == 2 && Image.Warnings[1].Contains(TEXT("past its colour table")));

        // A minimum code width of 1: clear (2) and 1 at 2 bits, then 0, 4 (1 0) and end (3) at 3, as the first entry added needs them
        TEST_EXPECT(ReadGIF(MakeTinyGIF(0x80, 1, { 0x06, 0x0E }), 0, Image, Error) && Image.Warnings.IsEmpty());
        TEST_EXPECT(Image.Pixels.Size() == 16 && Image.Pixels[0] == 255 && Image.Pixels[4] == 0 && Image.Pixels[8] == 255 && Image.Pixels[12] == 0);
    }

    TEST_SECTION(TEXT("Refused by name: not a GIF, no images, a frame past the last, no colour table and a code width LZW can't start at"));
    {
        TEST_EXPECT(RefusesWith({ 'G', 'I', 'F', '9', '0', 'a' }, 0, TEXT("\"GIF87a\"")));
        TEST_EXPECT(RefusesWith({ 'G', 'I', 'F', '8', '9', 'a', 2, 0, 2, 0, 0, 0, 0, 0x3B }, 0, TEXT("no images")));
        TEST_EXPECT(RefusesWith(MakeTinyGIF(), 1, TEXT("has 1 frames")));
        TEST_EXPECT(RefusesWith(MakeTinyGIF(0x00), 0, TEXT("no colour table")));
        TEST_EXPECT(RefusesWith(MakeTinyGIF(0x80, 12), 0, TEXT("code width is 12")));
    }

    TEST_END();
}
