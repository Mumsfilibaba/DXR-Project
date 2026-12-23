#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Math/Math.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatJPEG/JPEG.h>

#include "TestCommon/TestMacros.h"

static FString GetJPEGFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/JPEG/") + Name;
}

static bool ReadJPEGFixture(const FString& Name, TArray64<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(GetJPEGFixturePath(Name));
    return Handle && File::ReadFile(Handle.Get(), OutBytes);
}

static bool ReadJPEG(const TArray64<uint8>& Bytes, FJPEGImage& OutImage, FString& OutError, const FJPEGDecodeOptions& Options = FJPEGDecodeOptions())
{
    return JPEG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, OutImage, OutError, Options);
}

// The decode's RGBA as write_jpeg_fixtures.py takes its CRC: bytes, or 16-bit samples little-endian as they're held
static uint32 GetDecodeCRC(const FJPEGImage& Image)
{
    return Image.Precision > 8 ? CRC32::Generate(Image.Samples.Data(), static_cast<uint64>(Image.Samples.Size()) * sizeof(uint16))
                               : CRC32::Generate(Image.Pixels.Data(), static_cast<uint64>(Image.Pixels.Size()));
}

static bool RefusesWith(const TArray64<uint8>& Bytes, const CHAR_T* Expected)
{
    FJPEGImage Image;
    FString    Error;
    return !ReadJPEG(Bytes, Image, Error) && Error.Contains(Expected);
}

static void AppendMarker(TArray64<uint8>& Bytes, uint8 Marker, const TArray<uint8>& Payload)
{
    const int32 Length = Payload.Size() + 2;
    Bytes.Append({ 0xFF, Marker, static_cast<uint8>(Length >> 8), static_cast<uint8>(Length) });
    Bytes.Append(Payload.Data(), Payload.Size());
}

// A grey 8 x 8 baseline stream with a quantization table of ones, a one-code DC table and an end-of-band-only AC table, its scan the
// single block DC 0 and EOB; Marker and Frame change its frame header
static TArray64<uint8> MakeTinyJPEG(uint8 Marker = 0xC0, TArray<uint8> Frame = { 8, 0, 8, 0, 8, 1, 1, 0x11, 0 })
{
    TArray64<uint8> Bytes = { 0xFF, 0xD8 };
    TArray<uint8>   Quant = { 0 };
    for (int32 Index = 0; Index < 64; ++Index)
    {
        Quant.Add(1);
    }

    AppendMarker(Bytes, 0xDB, Quant);
    AppendMarker(Bytes, Marker, Frame);

    // DC: symbol 0 as code '0'; AC: symbol 0x00 (end of band) as code '0'
    TArray<uint8> Tables = { 0x00, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x10, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x00 };
    AppendMarker(Bytes, 0xC4, Tables);
    AppendMarker(Bytes, 0xDA, { 1, 1, 0x00, 0, 63, 0 });
    Bytes.Append({ 0x3F, 0xFF, 0xD9 });
    return Bytes;
}

// A lossless stream of Frame, its tables' one DC table given as the 16 counts and symbols of a DHT, and its one scan's components
static TArray64<uint8> MakeLosslessJPEG(const TArray<uint8>& Frame, const TArray<uint8>& Table, const TArray<uint8>& Scan, const TArray<uint8>& Data, bool bJFIF = false)
{
    TArray64<uint8> Bytes = { 0xFF, 0xD8 };
    if (bJFIF)
    {
        AppendMarker(Bytes, 0xE0, { 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0 });
    }

    AppendMarker(Bytes, 0xC3, Frame);
    AppendMarker(Bytes, 0xC4, Table);
    AppendMarker(Bytes, 0xDA, Scan);
    Bytes.Append(Data.Data(), Data.Size());
    Bytes.Append({ 0xFF, 0xD9 });
    return Bytes;
}

bool JPEG_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Every fixture write_jpeg_fixtures.py wrote decodes as it says: libjpeg-turbo's decode exactly, a lossless one's samples exactly, and a 12-bit one within its tolerance of a floating-point decode"));
    {
        FJsonValue Fixtures;
        TEST_EXPECT(Json::LoadFromFile(GetJPEGFixturePath(TEXT("jpeg_fixtures.json")), Fixtures) && Fixtures.NumMembers() >= 26);
        for (int32 Index = 0; Index < Fixtures.NumMembers(); ++Index)
        {
            const FString&    Name   = Fixtures.GetMemberName(Index);
            const FJsonValue& Expect = Fixtures.GetMemberValue(Index);

            TArray64<uint8> Bytes;
            FJPEGImage      Image;
            FString         Error;
            const bool bRead = ReadJPEGFixture(Name, Bytes) && ReadJPEG(Bytes, Image, Error);
            bool bMatches = bRead && Image.Width == Expect.Find(TEXT("width"))->GetInt64Or(-1) && Image.Height == Expect.Find(TEXT("height"))->GetInt64Or(-1)
                && Image.NumChannels == Expect.Find(TEXT("channels"))->GetInt64Or(-1);

            const FString Check = Expect.Find(TEXT("check"))->GetStringOr(TEXT(""));
            if (bMatches && Check == TEXT("near"))
            {
                TArray64<uint8> Reference;
                const int64 Tolerance = Expect.Find(TEXT("tolerance"))->GetInt64Or(0);
                bMatches = ReadJPEGFixture(Name + TEXT(".ref"), Reference) && Reference.Size() == Image.Samples.Size() * 2;
                for (int64 Sample = 0; bMatches && Sample < Image.Samples.Size(); ++Sample)
                {
                    const int64 Want = int64(Reference[Sample * 2]) | (int64(Reference[Sample * 2 + 1]) << 8);
                    bMatches = Math::Abs(int64(Image.Samples[Sample]) - Want) <= Tolerance;
                }
            }
            else if (bMatches)
            {
                bMatches = GetDecodeCRC(Image) == static_cast<uint32>(Expect.Find(TEXT("crc"))->GetInt64Or(-1));
            }

            if (const FJsonValue* Warned = Expect.Find(TEXT("warnings")))
            {
                bMatches = bMatches && Warned->GetBoolOr(false) == !Image.Warnings.IsEmpty();
            }
            else
            {
                bMatches = bMatches && Image.Warnings.IsEmpty();
            }

            if (const FJsonValue* Orientation = Expect.Find(TEXT("orientation")))
            {
                bMatches = bMatches && Image.Orientation == Orientation->GetInt64Or(-1) && Image.ICCProfile.Size() == Expect.Find(TEXT("icc_size"))->GetInt64Or(-1)
                    && CRC32::Generate(Image.ICCProfile.Data(), static_cast<uint64>(Image.ICCProfile.Size())) == static_cast<uint32>(Expect.Find(TEXT("icc_crc"))->GetInt64Or(-1));
            }

            if (!bMatches)
            {
                LOG_ERROR("'%s' doesn't decode as it should: %s", *Name, *Error);
            }

            TEST_EXPECT(bMatches);
        }
    }

    TEST_SECTION(TEXT("Each fixture's process, precision and colour space, as its frame and markers say"));
    {
        struct FExpectedHeader
        {
            const CHAR_T*   Name;
            EJPEGProcess    Process;
            int32           Precision;
            EJPEGColorSpace ColorSpace;
        };

        const FExpectedHeader Headers[] =
        {
            { TEXT("oiio_progressive.jpg"),         EJPEGProcess::ProgressiveHuffman,    8,  EJPEGColorSpace::YCbCr },
            { TEXT("extended_mixed_noninterleaved.jpg"), EJPEGProcess::ExtendedHuffman, 8,  EJPEGColorSpace::YCbCr },
            { TEXT("arithmetic_sequential.jpg"),    EJPEGProcess::ExtendedArithmetic,    8,  EJPEGColorSpace::YCbCr },
            { TEXT("arithmetic_progressive.jpg"),   EJPEGProcess::ProgressiveArithmetic, 8,  EJPEGColorSpace::YCbCr },
            { TEXT("lossless16_grey_p5.jpg"),       EJPEGProcess::LosslessHuffman,       16, EJPEGColorSpace::Grey },
            { TEXT("lossless16_grey_halves.jpg"),   EJPEGProcess::LosslessHuffman,       16, EJPEGColorSpace::Grey },
            { TEXT("lossless8_rgb_predictors.jpg"), EJPEGProcess::LosslessHuffman,       8,  EJPEGColorSpace::RGB },
            { TEXT("adobe_rgb.jpg"),                EJPEGProcess::Baseline,              8,  EJPEGColorSpace::RGB },
            { TEXT("adobe_cmyk.jpg"),               EJPEGProcess::Baseline,              8,  EJPEGColorSpace::CMYK },
            { TEXT("adobe_ycck.jpg"),               EJPEGProcess::Baseline,              8,  EJPEGColorSpace::YCCK },
            { TEXT("extended12_444.jpg"),           EJPEGProcess::ExtendedHuffman,       12, EJPEGColorSpace::YCbCr },
        };

        for (const FExpectedHeader& Expected : Headers)
        {
            TArray64<uint8> Bytes;
            FJPEGImage      Image;
            FString         Error;
            const bool bRead = ReadJPEGFixture(Expected.Name, Bytes) && JPEG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, Image, Error);
            TEST_EXPECT(bRead && Image.Process == Expected.Process && Image.Precision == Expected.Precision && Image.ColorSpace == Expected.ColorSpace
                && Image.Pixels.IsEmpty() && Image.Samples.IsEmpty() && Image.Width > 0);
        }
    }

    TEST_SECTION(TEXT("Our 12-bit decodes stay as they were when testorig12.jpg's decode matched libjpeg-turbo's published checksum on the same code"));
    {
        struct FExpectedDecode
        {
            const CHAR_T* Name;
            uint32        CRC;
        };

        const FExpectedDecode Decodes[] =
        {
            { TEXT("extended12_444.jpg"),     0x6EC0E08Fu },
            { TEXT("progressive12_grey.jpg"), 0x2799CBF2u },
            { TEXT("arithmetic12_444.jpg"),   0x4385C3D2u },
        };

        for (const FExpectedDecode& Decode : Decodes)
        {
            TArray64<uint8> Bytes;
            FJPEGImage      Image;
            FString         Error;
            const bool bRead = ReadJPEGFixture(Decode.Name, Bytes) && ReadJPEG(Bytes, Image, Error);
            if (bRead && GetDecodeCRC(Image) != Decode.CRC)
            {
                LOG_ERROR("'%s' now decodes to CRC 0x%08X", Decode.Name, GetDecodeCRC(Image));
            }

            TEST_EXPECT(bRead && GetDecodeCRC(Image) == Decode.CRC);
        }
    }

    TEST_SECTION(TEXT("Tables in a stream of their own, as a TIFF's JPEGTables holds them, and the image's stream without them decode as the whole file does"));
    {
        TArray64<uint8> Whole;
        FJPEGImage      Expected;
        FString         Error;
        TEST_EXPECT(ReadJPEGFixture(TEXT("baseline_4x2.jpg"), Whole) && ReadJPEG(Whole, Expected, Error));

        // Split the DQT and DHT segments out into a tables stream, SOI to EOI, leaving the rest as the abbreviated image
        TArray64<uint8> Tables = { 0xFF, 0xD8 };
        TArray64<uint8> Image  = { 0xFF, 0xD8 };
        int64 Position = 2;
        while (Position + 4 <= Whole.Size() && Whole[Position] == 0xFF && Whole[Position + 1] != 0xDA)
        {
            const int64 Length = (int64(Whole[Position + 2]) << 8) | Whole[Position + 3];
            TArray64<uint8>& Target = Whole[Position + 1] == 0xDB || Whole[Position + 1] == 0xC4 ? Tables : Image;
            Target.Append(Whole.Data() + Position, Length + 2);
            Position += Length + 2;
        }

        Image.Append(Whole.Data() + Position, Whole.Size() - Position);
        Tables.Append({ 0xFF, 0xD9 });

        FJPEGDecodeOptions Options;
        Options.Tables     = Tables.Data();
        Options.TablesSize = static_cast<uint64>(Tables.Size());
        FJPEGImage Split;
        TEST_EXPECT(Tables.Size() > 100 && ReadJPEG(Image, Split, Error, Options) && Split.Pixels == Expected.Pixels);
        TEST_EXPECT(RefusesWith(Image, TEXT("isn't defined")));

        // A caller saying what the components hold: the same frame's YCbCr read as RGB comes out as its components unconverted
        Options.ColorSpace = EJPEGColorSpace::RGB;
        TEST_EXPECT(ReadJPEG(Image, Split, Error, Options) && Split.ColorSpace == EJPEGColorSpace::RGB && Split.Pixels.Size() == Expected.Pixels.Size()
            && Split.Pixels != Expected.Pixels);
    }

    TEST_SECTION(TEXT("Damage in the image data costs what it touches: a marker made inside a scan ends it with a warning, and after a lost restart marker the next one is back in step"));
    {
        TArray64<uint8> Bytes;
        FJPEGImage      Whole;
        FJPEGImage      Image;
        FString         Error;

        // A stuffed zero after 0xFF turned into a marker, whose length would be the image data after it
        TEST_EXPECT(ReadJPEGFixture(TEXT("oiio_422.jpg"), Bytes) && ReadJPEG(Bytes, Whole, Error) && Bytes.Size() > 1744 && Bytes[1743] == 0xFF && Bytes[1744] == 0);
        Bytes[1744] = 0x5A;
        TEST_EXPECT(ReadJPEG(Bytes, Image, Error) && !Image.Warnings.IsEmpty() && Image.Pixels.Size() == Whole.Pixels.Size());
        TEST_EXPECT(Image.Pixels.Size() == Whole.Pixels.Size() && Memory::Memcmp(Image.Pixels.Data(), Whole.Pixels.Data(), int64(Whole.Width) * 8 * 4) == 0);

        // RST0 lost: the second interval is gone, and the rows from the sixth on are as they were
        TEST_EXPECT(ReadJPEGFixture(TEXT("baseline_440_restart_std.jpg"), Bytes) && ReadJPEG(Bytes, Whole, Error) && Bytes.Size() > 399 && Bytes[398] == 0xFF && Bytes[399] == 0xD0);
        Bytes[398] = 0;
        TEST_EXPECT(ReadJPEG(Bytes, Image, Error) && !Image.Warnings.IsEmpty() && Image.Pixels.Size() == Whole.Pixels.Size() && Image.Pixels != Whole.Pixels);
        const int64 Rows34 = int64(Whole.Width) * 34 * 4;
        TEST_EXPECT(Image.Pixels.Size() == Whole.Pixels.Size() && Memory::Memcmp(Image.Pixels.Data() + Rows34, Whole.Pixels.Data() + Rows34, Whole.Pixels.Size() - Rows34) == 0);

        // The same marker turned into one no scan can have, which is passed over
        Bytes[398] = 0xFF;
        Bytes[399] = 0x5A;
        TEST_EXPECT(ReadJPEG(Bytes, Image, Error) && Image.Pixels.Size() == Whole.Pixels.Size()
            && Memory::Memcmp(Image.Pixels.Data() + Rows34, Whole.Pixels.Data() + Rows34, Whole.Pixels.Size() - Rows34) == 0);
    }

    TEST_SECTION(TEXT("Lossless samples stay within their precision whatever the differences, and those of fewer than 8 bits are scaled to 8"));
    {
        // Every difference 32768, on 12 bits
        const TArray<uint8> Frame = { 12, 0, 8, 0, 8, 3, 1, 0x11, 0, 2, 0x11, 0, 3, 0x11, 0 };
        const TArray<uint8> Table = { 0x00, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 16 };
        const TArray<uint8> Scan  = { 3, 1, 0, 2, 0, 3, 0, 1, 0, 0 };
        TArray<uint8>       Zeros;
        Zeros.Resize(24);

        FJPEGImage Image;
        FString    Error;
        for (const bool bJFIF : { false, true })
        {
            TEST_EXPECT(ReadJPEG(MakeLosslessJPEG(Frame, Table, Scan, Zeros, bJFIF), Image, Error) && Image.Samples.Size() == 256
                && Image.ColorSpace == (bJFIF ? EJPEGColorSpace::YCbCr : EJPEGColorSpace::RGB));
            bool bWithin = true;
            for (const uint16 Sample : Image.Samples)
            {
                bWithin = bWithin && Sample <= 4095;
            }

            TEST_EXPECT(bWithin);
        }

        // 4-bit grey: 8 and a difference of 7, then none, so white
        const TArray<uint8> Table4 = { 0x00, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0 };
        TEST_EXPECT(ReadJPEG(MakeLosslessJPEG({ 4, 0, 1, 0, 8, 1, 1, 0x11, 0 }, Table4, { 1, 1, 0, 1, 0, 0 }, { 0x7A, 0xAA, 0xBF }), Image, Error) && Image.Precision == 4 && Image.Pixels.Size() == 32);
        bool bWhite = true;
        for (const uint8 Value : Image.Pixels)
        {
            bWhite = bWhite && Value == 255;
        }

        TEST_EXPECT(bWhite);
    }

    TEST_SECTION(TEXT("Refused by name: not a JPEG, hierarchical and lossless arithmetic frames, a height left to DNL, two components, fractional sampling, a missing quantization table, a Huffman table with more codes than room, and a bad progression"));
    {
        TEST_EXPECT(RefusesWith({ 0x89, 0x50, 0x4E, 0x47 }, TEXT("SOI")));
        TEST_EXPECT(!JPEG::IsJPEG(reinterpret_cast<const uint8*>("\x89PNG"), 4) && JPEG::IsJPEG(MakeTinyJPEG().Data(), 4));

        FJPEGImage Image;
        FString    Error;
        TEST_EXPECT(ReadJPEG(MakeTinyJPEG(), Image, Error) && Image.Width == 8 && Image.Pixels.Size() == 256 && Image.Pixels[0] == 128 && Image.Warnings.IsEmpty());

        TEST_EXPECT(RefusesWith(MakeTinyJPEG(0xC5), TEXT("hierarchical")));
        TEST_EXPECT(RefusesWith(MakeTinyJPEG(0xCB), TEXT("SOF11")));
        TEST_EXPECT(RefusesWith(MakeTinyJPEG(0xC0, { 8, 0, 0, 0, 8, 1, 1, 0x11, 0 }), TEXT("DNL")));
        TEST_EXPECT(RefusesWith(MakeTinyJPEG(0xC0, { 8, 0, 8, 0, 8, 2, 1, 0x11, 0, 2, 0x11, 0 }), TEXT("2 components")));
        TEST_EXPECT(RefusesWith(MakeTinyJPEG(0xC0, { 8, 0, 8, 0, 8, 3, 1, 0x31, 0, 2, 0x21, 0, 3, 0x11, 0 }), TEXT("fraction")));
        TEST_EXPECT(RefusesWith(MakeTinyJPEG(0xC0, { 8, 0, 8, 0, 8, 1, 1, 0x11, 2 }), TEXT("quantization table 2 isn't defined")));
        TEST_EXPECT(RefusesWith(MakeTinyJPEG(0xC0, { 9, 0, 8, 0, 8, 1, 1, 0x11, 0 }), TEXT("9 bits")));

        // Two codes of one bit would leave a code of all ones, which libjpeg refuses
        TArray64<uint8> Bogus = MakeTinyJPEG();
        for (int64 Index = 0; Index + 1 < Bogus.Size(); ++Index)
        {
            if (Bogus[Index] == 0xFF && Bogus[Index + 1] == 0xC4)
            {
                Bogus[Index + 5] = 2;
                break;
            }
        }

        TEST_EXPECT(RefusesWith(Bogus, TEXT("more codes")));

        // 255 codes of one bit, which filling the lookup before counting would write far past its end
        TArray<uint8> TooMany = { 0x00, 255, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        TooMany.Resize(17 + 255);
        TArray64<uint8> Overfull = { 0xFF, 0xD8 };
        AppendMarker(Overfull, 0xC4, TooMany);
        Overfull.Append({ 0xFF, 0xD9 });
        TEST_EXPECT(RefusesWith(Overfull, TEXT("more codes")));

        // One component read as the three a caller says it has, as a TIFF's strips are
        for (const EJPEGColorSpace ColorSpace : { EJPEGColorSpace::RGB, EJPEGColorSpace::YCbCr, EJPEGColorSpace::CMYK })
        {
            FJPEGDecodeOptions Options;
            Options.ColorSpace = ColorSpace;
            Error.Clear();
            TEST_EXPECT(!ReadJPEG(MakeTinyJPEG(), Image, Error, Options) && Error.Contains(TEXT("1 components rather than")));
        }

        // A progressive AC scan of two components
        TArray64<uint8> Progressive = MakeTinyJPEG(0xC2, { 8, 0, 8, 0, 8, 3, 1, 0x11, 0, 2, 0x11, 0, 3, 0x11, 0 });
        for (int64 Index = 0; Index + 1 < Progressive.Size(); ++Index)
        {
            if (Progressive[Index] == 0xFF && Progressive[Index + 1] == 0xDA)
            {
                Progressive.Resize(Index);
                AppendMarker(Progressive, 0xDA, { 2, 1, 0, 2, 0, 1, 63, 0 });
                Progressive.Append({ 0x00, 0xFF, 0xD9 });
                break;
            }
        }

        TEST_EXPECT(RefusesWith(Progressive, TEXT("isn't a progression")));
        TEST_EXPECT(RefusesWith({ 0xFF, 0xD8, 0xFF, 0xD9 }, TEXT("frame header")));
    }

    TEST_END();
}
