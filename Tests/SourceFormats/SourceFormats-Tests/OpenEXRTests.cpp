#include "SourceFormatsTests.h"

#include <Core/Containers/StringConversion.h>
#include <Core/Filesystem/File.h>
#include <Core/Math/Float.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <Core/Templates/NumericLimits.h>
#include <SourceFormats/OpenEXR.h>

#include "TestCommon/TestMacros.h"

// The fixtures' image, written by Fixtures/EXR/write_exr_fixtures.py with Blender 5.2: 37 x 21 pixels, its rows bottom-up in Blender and so
// flipped in the file
static constexpr int32 FixtureWidth  = 37;
static constexpr int32 FixtureHeight = 21;

static float GetFixtureValue(int32 X, int32 Row, int32 Channel)
{
    const int32 Y = FixtureHeight - 1 - Row;
    switch (Channel)
    {
        case 0:  return float(X) / float(FixtureWidth - 1);
        case 1:  return float(Y) / float(FixtureHeight - 1);
        case 2:  return float((X * 7 + Y * 13) % 17) / 16.0f * 4.0f - 1.0f;
        default: return 0.25f + 0.5f * float((X + Y) % 2);
    }
}

static FString GetFixturePath(const CHAR_T* Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/EXR/") + Name;
}

static bool ReadFixture(const CHAR_T* Name, FEXRImage& OutImage, FString& OutError)
{
    TArray<uint8>           Bytes;
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(GetFixturePath(Name));
    if (!FileHandle || !File::ReadFile(FileHandle.Get(), Bytes))
    {
        OutError = FString(TEXT("the fixture can't be read"));
        return false;
    }

    return OpenEXR::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), OutImage, OutError);
}

// The fixture's R, G, B and A, which the file stores as A, B, G, R
static bool MatchesFixture(const FEXRImage& Image, float Tolerance)
{
    const CHAR_T* Names[4] = { TEXT("R"), TEXT("G"), TEXT("B"), TEXT("A") };
    for (int32 Channel = 0; Channel < 4; ++Channel)
    {
        const int32 Index = OpenEXR::FindChannel(Image, Names[Channel]);
        if (Index < 0)
        {
            return false;
        }

        TArray<float> Values;
        OpenEXR::GetChannelFloats(Image, Index, Values);
        for (int32 Row = 0; Row < FixtureHeight; ++Row)
        {
            for (int32 X = 0; X < FixtureWidth; ++X)
            {
                const float Expected = GetFixtureValue(X, Row, Channel);
                if (Math::Abs(Values[Row * FixtureWidth + X] - Expected) > Tolerance * Math::Max(1.0f, Math::Abs(Expected)))
                {
                    return false;
                }
            }
        }
    }

    return true;
}

// The largest difference between the named channel of two images, relative for values above 1
static float GetLargestDifference(const FEXRImage& First, const FEXRImage& Second, const CHAR_T* Name)
{
    const int32 FirstIndex  = OpenEXR::FindChannel(First, FString(Name));
    const int32 SecondIndex = OpenEXR::FindChannel(Second, FString(Name));
    if (FirstIndex < 0 || SecondIndex < 0)
    {
        return TNumericLimits<float>::Max();
    }

    TArray<float> FirstValues;
    TArray<float> SecondValues;
    OpenEXR::GetChannelFloats(First, FirstIndex, FirstValues);
    OpenEXR::GetChannelFloats(Second, SecondIndex, SecondValues);
    if (FirstValues.Size() != SecondValues.Size())
    {
        return TNumericLimits<float>::Max();
    }

    float Largest = 0.0f;
    for (int32 Index = 0; Index < FirstValues.Size(); ++Index)
    {
        Largest = Math::Max(Largest, Math::Abs(FirstValues[Index] - SecondValues[Index]) / Math::Max(1.0f, Math::Abs(SecondValues[Index])));
    }

    return Largest;
}

static bool HasSameSamples(const FEXRImage& First, const FEXRImage& Second)
{
    if (First.ChannelData.Size() != Second.ChannelData.Size())
    {
        return false;
    }

    for (int32 Index = 0; Index < First.ChannelData.Size(); ++Index)
    {
        if (First.ChannelData[Index].Size() != Second.ChannelData[Index].Size() ||
            Memory::Memcmp(First.ChannelData[Index].Data(), Second.ChannelData[Index].Data(), First.ChannelData[Index].Size()) != 0)
        {
            return false;
        }
    }

    return true;
}

// Builds a small scanline EXR with no compression, for what Blender doesn't write
class FEXRWriter
{
public:
    void AddChannel(const ANSICHAR* Name, EEXRPixelType Type, int32 XSampling = 1, int32 YSampling = 1)
    {
        AppendString(ChannelList, Name);
        AppendInt(ChannelList, int32(Type));
        ChannelList.Append({ 0, 0, 0, 0 });
        AppendInt(ChannelList, XSampling);
        AppendInt(ChannelList, YSampling);
    }

    TArray<uint8> Write(int32 MinX, int32 MinY, int32 MaxX, int32 MaxY, uint32 Flags, const TArray<TArray<uint8>>& Lines)
    {
        TArray<uint8> File;
        AppendInt(File, 20000630);
        AppendInt(File, int32(2 | Flags));

        TArray<uint8> Channels = ChannelList;
        Channels.Add(0);

        TArray<uint8> Box;
        for (int32 Value : { MinX, MinY, MaxX, MaxY })
        {
            AppendInt(Box, Value);
        }

        AppendAttribute(File, "channels", "chlist", Channels);
        AppendAttribute(File, "compression", "compression", { 0 });
        AppendAttribute(File, "dataWindow", "box2i", Box);
        AppendAttribute(File, "displayWindow", "box2i", Box);
        AppendAttribute(File, "lineOrder", "lineOrder", { 0 });
        File.Add(0);

        uint64 Offset = uint64(File.Size()) + uint64(Lines.Size()) * 8;
        for (const TArray<uint8>& Line : Lines)
        {
            for (int32 Byte = 0; Byte < 8; ++Byte)
            {
                File.Add(static_cast<uint8>(Offset >> (Byte * 8)));
            }

            Offset += 8 + uint64(Line.Size());
        }

        for (int32 Index = 0; Index < Lines.Size(); ++Index)
        {
            AppendInt(File, MinY + Index);
            AppendInt(File, Lines[Index].Size());
            File.Append(Lines[Index]);
        }

        return File;
    }

    static void AppendInt(TArray<uint8>& Bytes, int32 Value)
    {
        for (int32 Byte = 0; Byte < 4; ++Byte)
        {
            Bytes.Add(static_cast<uint8>(uint32(Value) >> (Byte * 8)));
        }
    }

    static void AppendHalf(TArray<uint8>& Bytes, float Value)
    {
        const FFloat16 Half(Value);
        Bytes.Add(static_cast<uint8>(Half.Encoded & 0xFF));
        Bytes.Add(static_cast<uint8>(Half.Encoded >> 8));
    }

private:
    static void AppendString(TArray<uint8>& Bytes, const ANSICHAR* Text)
    {
        while (*Text)
        {
            Bytes.Add(static_cast<uint8>(*Text++));
        }

        Bytes.Add(0);
    }

    static void AppendAttribute(TArray<uint8>& Bytes, const ANSICHAR* Name, const ANSICHAR* Type, const TArray<uint8>& Value)
    {
        AppendString(Bytes, Name);
        AppendString(Bytes, Type);
        AppendInt(Bytes, Value.Size());
        Bytes.Append(Value);
    }

    TArray<uint8> ChannelList;
};

static bool ReadBytes(const TArray<uint8>& Bytes, FEXRImage& OutImage, FString& OutError)
{
    return OpenEXR::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), OutImage, OutError);
}

bool OpenEXR_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Blender's uncompressed half and float files hold the image it was given"));
    {
        FEXRImage Half;
        FEXRImage Float;
        FString   Error;
        TEST_EXPECT(ReadFixture(TEXT("rgba_half_none.exr"), Half, Error) && Error.IsEmpty());
        TEST_EXPECT(Half.Width == FixtureWidth && Half.Height == FixtureHeight && Half.Header.Channels.Size() == 4);
        TEST_EXPECT(Half.Header.Channels[0].Name.Equals(TEXT("A")) && Half.Header.Channels[3].Name.Equals(TEXT("R")) && Half.Header.Channels[0].Type == EEXRPixelType::Half);
        TEST_EXPECT(Half.Header.Compression == EEXRCompression::None && Half.Header.DataWindow.MaxX == FixtureWidth - 1);
        TEST_EXPECT(MatchesFixture(Half, 1.0e-3f));

        TEST_EXPECT(ReadFixture(TEXT("rgba_float_none.exr"), Float, Error));
        TEST_EXPECT(Float.Header.Channels[0].Type == EEXRPixelType::Float && MatchesFixture(Float, 1.0e-6f));
    }

    TEST_SECTION(TEXT("RLE, ZIPS, ZIP and PIZ files decode to the same samples as the uncompressed copy, in half and in float"));
    {
        const CHAR_T* Depths[] = { TEXT("half"), TEXT("float") };
        const CHAR_T* Codecs[] = { TEXT("rle"), TEXT("zips"), TEXT("zip"), TEXT("piz") };
        for (const CHAR_T* Depth : Depths)
        {
            FEXRImage Uncompressed;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("rgba_%s_none.exr"), Depth), Uncompressed, Error));

            for (const CHAR_T* Codec : Codecs)
            {
                FEXRImage Compressed;
                const bool bRead = ReadFixture(*FString::Printf(TEXT("rgba_%s_%s.exr"), Depth, Codec), Compressed, Error);
                TEST_EXPECT(bRead && HasSameSamples(Uncompressed, Compressed));

                FEXRImage Grey;
                FEXRImage GreyUncompressed;
                TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("bw_%s_%s.exr"), Depth, Codec), Grey, Error) && ReadFixture(*FString::Printf(TEXT("bw_%s_none.exr"), Depth), GreyUncompressed, Error));
                TEST_EXPECT(Grey.Header.Channels.Size() == 3 && HasSameSamples(GreyUncompressed, Grey));
            }
        }
    }

    TEST_SECTION(TEXT("Noise, with more distinct values than PIZ's 14-bit wavelet takes, decodes the same in every lossless codec"));
    {
        const CHAR_T* Depths[] = { TEXT("half"), TEXT("float") };
        const CHAR_T* Codecs[] = { TEXT("rle"), TEXT("zips"), TEXT("zip"), TEXT("piz") };
        for (const CHAR_T* Depth : Depths)
        {
            FEXRImage Uncompressed;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("noise_%s_none.exr"), Depth), Uncompressed, Error) && Uncompressed.Width == 256 && Uncompressed.Height == 32);

            for (const CHAR_T* Codec : Codecs)
            {
                FEXRImage Compressed;
                TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("noise_%s_%s.exr"), Depth, Codec), Compressed, Error) && HasSameSamples(Uncompressed, Compressed));
            }
        }
    }

    TEST_SECTION(TEXT("DWAA and DWAB decode close to the uncompressed copy, with the run-length coded alpha exact"));
    {
        const CHAR_T* Depths[] = { TEXT("half"), TEXT("float") };
        const CHAR_T* Codecs[] = { TEXT("dwaa"), TEXT("dwab") };
        for (const CHAR_T* Depth : Depths)
        {
            FEXRImage Uncompressed;
            FEXRImage GreyUncompressed;
            FEXRImage NoiseUncompressed;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("rgba_%s_none.exr"), Depth), Uncompressed, Error));
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("bw_%s_none.exr"), Depth), GreyUncompressed, Error));
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("noise_%s_none.exr"), Depth), NoiseUncompressed, Error));

            for (const CHAR_T* Codec : Codecs)
            {
                FEXRImage Lossy;
                FEXRImage GreyLossy;
                FEXRImage NoiseLossy;
                TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("rgba_%s_%s.exr"), Depth, Codec), Lossy, Error));
                TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("bw_%s_%s.exr"), Depth, Codec), GreyLossy, Error));
                TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("noise_%s_%s.exr"), Depth, Codec), NoiseLossy, Error));

                // Blender writes DWA at its default level, which keeps these within about 2%
                TEST_EXPECT(GetLargestDifference(Lossy, Uncompressed, TEXT("R")) < 0.05f && GetLargestDifference(Lossy, Uncompressed, TEXT("G")) < 0.05f);
                TEST_EXPECT(GetLargestDifference(Lossy, Uncompressed, TEXT("B")) < 0.05f && GetLargestDifference(GreyLossy, GreyUncompressed, TEXT("G")) < 0.05f);
                TEST_EXPECT(GetLargestDifference(NoiseLossy, NoiseUncompressed, TEXT("R")) < 0.05f);
                TEST_EXPECT(GetLargestDifference(Lossy, Uncompressed, TEXT("A")) == 0.0f && GetLargestDifference(NoiseLossy, NoiseUncompressed, TEXT("A")) == 0.0f);
            }
        }
    }

    TEST_SECTION(TEXT("DWA decodes as OpenEXR does, to the rounding of its inverse DCT"));
    {
        // Each *_openexr.exr is OpenEXR's own decode of the fixture, written by decode_with_openexr.py. OpenEXR's SIMD inverse DCT orders its
        // float operations differently from the scalar one this reader follows, so a few samples round to a neighbouring half
        const CHAR_T* Names[] = { TEXT("rgba_half_dwaa"), TEXT("rgba_half_dwab"), TEXT("rgba_float_dwaa"), TEXT("bw_float_dwaa"), TEXT("noise_half_dwaa") };
        for (const CHAR_T* Name : Names)
        {
            FEXRImage Ours;
            FEXRImage Theirs;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("%s.exr"), Name), Ours, Error) && ReadFixture(*FString::Printf(TEXT("%s_openexr.exr"), Name), Theirs, Error));

            for (const CHAR_T* Channel : { TEXT("R"), TEXT("G"), TEXT("B") })
            {
                TArray<float> OurValues;
                TArray<float> TheirValues;
                OpenEXR::GetChannelFloats(Ours, OpenEXR::FindChannel(Ours, FString(Channel)), OurValues);
                OpenEXR::GetChannelFloats(Theirs, OpenEXR::FindChannel(Theirs, FString(Channel)), TheirValues);
                TEST_EXPECT(OurValues.Size() == TheirValues.Size() && !OurValues.IsEmpty());

                int32 NumDifferent = 0;
                bool  bClose       = true;
                for (int32 Index = 0; Index < Math::Min(OurValues.Size(), TheirValues.Size()); ++Index)
                {
                    NumDifferent += OurValues[Index] != TheirValues[Index] ? 1 : 0;
                    bClose        = bClose && Math::Abs(OurValues[Index] - TheirValues[Index]) <= 0.004f * Math::Max(1.0f, Math::Abs(TheirValues[Index]));
                }

                TEST_EXPECT(bClose && NumDifferent * 100 <= OurValues.Size());
            }
        }
    }

    TEST_SECTION(TEXT("A compression the reader doesn't decode yet is refused by name"));
    {
        FEXRImage Image;
        FString   Error;
        TEST_EXPECT(!ReadFixture(TEXT("rgba_half_pxr24.exr"), Image, Error) && Error.Contains(TEXT("PXR24")));
        TEST_EXPECT(!ReadFixture(TEXT("rgba_half_b44.exr"), Image, Error) && Error.Contains(TEXT("B44")));
    }

    TEST_SECTION(TEXT("Luminance, unsigned and subsampled channels in a data window away from the origin"));
    {
        // Y half, ID uint, and a chroma channel at half resolution in both directions, over x 4..7 and y -2..1
        FEXRWriter Writer;
        Writer.AddChannel("C", EEXRPixelType::Half, 2, 2);
        Writer.AddChannel("ID", EEXRPixelType::UInt);
        Writer.AddChannel("Y", EEXRPixelType::Half);

        TArray<TArray<uint8>> Lines;
        for (int32 Y = -2; Y <= 1; ++Y)
        {
            TArray<uint8>& Line = Lines.Emplace();
            if (Y % 2 == 0)
            {
                FEXRWriter::AppendHalf(Line, 0.5f + float(Y));
                FEXRWriter::AppendHalf(Line, 0.75f + float(Y));
            }

            for (int32 X = 4; X <= 7; ++X)
            {
                FEXRWriter::AppendInt(Line, 1000000 + X * 10 + (Y + 2));
            }

            for (int32 X = 4; X <= 7; ++X)
            {
                FEXRWriter::AppendHalf(Line, float(X) * 0.125f + float(Y));
            }
        }

        FEXRImage Image;
        FString   Error;
        TEST_EXPECT(ReadBytes(Writer.Write(4, -2, 7, 1, 0, Lines), Image, Error) && Error.IsEmpty());
        TEST_EXPECT(Image.Width == 4 && Image.Height == 4 && Image.Header.DataWindow.MinY == -2);

        TArray<float> Luminance;
        TArray<float> Chroma;
        TArray<float> Ids;
        OpenEXR::GetChannelFloats(Image, OpenEXR::FindChannel(Image, FString(TEXT("Y"))), Luminance);
        OpenEXR::GetChannelFloats(Image, OpenEXR::FindChannel(Image, FString(TEXT("C"))), Chroma);
        OpenEXR::GetChannelFloats(Image, OpenEXR::FindChannel(Image, FString(TEXT("ID"))), Ids);

        TEST_EXPECT(Luminance.Size() == 16 && Luminance[0] == 0.5f - 2.0f && Luminance[15] == 7.0f * 0.125f + 1.0f);
        TEST_EXPECT(Chroma.Size() == 4 && Chroma[0] == -1.5f && Chroma[1] == -1.25f && Chroma[2] == 0.5f && Chroma[3] == 0.75f);
        TEST_EXPECT(Ids.Size() == 16 && Ids[0] == 1000040.0f && Ids[15] == 1000073.0f);
        TEST_EXPECT(OpenEXR::FindChannel(Image, FString(TEXT("R"))) == -1);
    }

    TEST_SECTION(TEXT("An unfinished offset table is rebuilt from the chunks"));
    {
        FEXRWriter Writer;
        Writer.AddChannel("Y", EEXRPixelType::Half);

        TArray<TArray<uint8>> Lines;
        for (int32 Y = 0; Y < 3; ++Y)
        {
            FEXRWriter::AppendHalf(Lines.Emplace(), float(Y));
        }

        TArray<uint8> Bytes = Writer.Write(0, 0, 0, 2, 0, Lines);
        const int32 TableStart = Bytes.Size() - 3 * (8 + 2) - 3 * 8;
        for (int32 Byte = TableStart + 8; Byte < TableStart + 24; ++Byte)
        {
            Bytes[Byte] = 0;
        }

        FEXRImage Image;
        FString   Error;
        TEST_EXPECT(ReadBytes(Bytes, Image, Error));

        TArray<float> Values;
        OpenEXR::GetChannelFloats(Image, 0, Values);
        TEST_EXPECT(Values.Size() == 3 && Values[0] == 0.0f && Values[1] == 1.0f && Values[2] == 2.0f);
    }

    TEST_SECTION(TEXT("Parts, deep data and tiles are refused by name, and damaged files with what is wrong"));
    {
        FEXRWriter Writer;
        Writer.AddChannel("Y", EEXRPixelType::Half);

        TArray<TArray<uint8>> Lines;
        FEXRWriter::AppendHalf(Lines.Emplace(), 1.0f);

        FEXRImage Image;
        FString   Error;
        TEST_EXPECT(!ReadBytes(Writer.Write(0, 0, 0, 0, 0x1000, Lines), Image, Error) && Error.Contains(TEXT("several parts")));
        TEST_EXPECT(!ReadBytes(Writer.Write(0, 0, 0, 0, 0x800, Lines), Image, Error) && Error.Contains(TEXT("deep")));
        TEST_EXPECT(!ReadBytes(Writer.Write(0, 0, 0, 0, 0x200, Lines), Image, Error) && Error.Contains(TEXT("tiled")));

        TArray<uint8> Truncated = Writer.Write(0, 0, 0, 0, 0, Lines);
        Truncated.Resize(Truncated.Size() - 1);
        TEST_EXPECT(!ReadBytes(Truncated, Image, Error) && !Error.IsEmpty());

        const uint8 Png[] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
        TEST_EXPECT(!OpenEXR::IsEXR(Png, sizeof(Png)) && !OpenEXR::Read(Png, sizeof(Png), Image, Error) && Error.Contains(TEXT("isn't an OpenEXR file")));

        TArray<uint8> Valid = Writer.Write(0, 0, 0, 0, 0, Lines);
        TEST_EXPECT(OpenEXR::IsEXR(Valid.Data(), static_cast<uint64>(Valid.Size())));
    }

    TEST_END();
}
