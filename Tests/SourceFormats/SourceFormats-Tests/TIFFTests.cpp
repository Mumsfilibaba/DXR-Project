#include "SourceFormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <SourceFormats/TIFF.h>

#include "TestCommon/TestMacros.h"

static constexpr int32 FixtureWidth  = 37;
static constexpr int32 FixtureHeight = 21;

static constexpr uint16 TypeShort = 3;
static constexpr uint16 TypeLong  = 4;

// The fixtures' 8-bit samples, as write_tiff_fixtures.py makes them
static uint8 GetPattern8(int32 X, int32 Y, int32 Channel)
{
    return static_cast<uint8>((X * 7 + Y * 13 + Channel * 61 + 5) & 255);
}

static bool ReadFixture(const CHAR_T* Name, FTIFFImage& OutImage, FString& OutError)
{
    TArray<uint8>           Bytes;
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/TIFF/") + Name);
    if (!FileHandle || !File::ReadFile(FileHandle.Get(), Bytes))
    {
        OutError = FString(TEXT("the fixture can't be read"));
        return false;
    }

    return TIFF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, OutImage, OutError);
}

// Whether an 8-bit fixture decoded to the pattern: grey repeated, RGB as written, and alpha from the last channel or opaque
static bool MatchesPattern8(const FTIFFImage& Image, int32 NumChannels, bool bAssociated)
{
    if (Image.Width != FixtureWidth || Image.Height != FixtureHeight || Image.NumChannels != NumChannels || Image.bDeep || Image.Pixels.Size() != FixtureWidth * FixtureHeight * 4)
    {
        return false;
    }

    const bool  bAlpha   = NumChannels == 2 || NumChannels == 4;
    const int32 NumColor = NumChannels >= 3 ? 3 : 1;
    for (int32 Y = 0; Y < FixtureHeight; ++Y)
    {
        for (int32 X = 0; X < FixtureWidth; ++X)
        {
            const uint8* Pixel = Image.Pixels.Data() + (Y * FixtureWidth + X) * 4;
            const uint32 Alpha = bAlpha ? GetPattern8(X, Y, NumColor) : 255;
            for (int32 Channel = 0; Channel < 3; ++Channel)
            {
                uint32 Value = GetPattern8(X, Y, NumColor == 3 ? Channel : 0);
                if (bAssociated)
                {
                    Value = Alpha == 0 ? 0 : Math::Min<uint32>(255, (Value * 255 + Alpha / 2) / Alpha);
                }

                if (Pixel[Channel] != Value)
                {
                    return false;
                }
            }

            if (Pixel[3] != Alpha)
            {
                return false;
            }
        }
    }

    return true;
}

struct FTestField
{
    uint16         Tag  = 0;
    uint16         Type = TypeShort;
    TArray<uint32> Values;
};

struct FTestPage
{
    TArray<FTestField>    Fields;
    TArray<TArray<uint8>> Strips;
};

// Builds a classic TIFF in either byte order: each page's strips, then its directory with StripOffsets and StripByteCounts added, its
// fields sorted by tag and the values that don't fit after it
class FTIFFWriter
{
public:
    explicit FTIFFWriter(bool bInBigEndian)
        : bBigEndian(bInBigEndian)
    {
    }

    TArray<uint8> Write(const TArray<FTestPage>& Pages, uint16 Magic = 42)
    {
        Bytes.Clear();
        Bytes.Add(bBigEndian ? 'M' : 'I');
        Bytes.Add(bBigEndian ? 'M' : 'I');
        Put16(Magic);
        Put32(0);

        int32 NextLink = 4;
        for (const FTestPage& Page : Pages)
        {
            FTestField Offsets;
            Offsets.Tag  = 273;
            Offsets.Type = TypeLong;
            FTestField Counts;
            Counts.Tag  = 279;
            Counts.Type = TypeLong;
            for (const TArray<uint8>& Strip : Page.Strips)
            {
                Offsets.Values.Add(static_cast<uint32>(Bytes.Size()));
                Counts.Values.Add(static_cast<uint32>(Strip.Size()));
                Bytes.Append(Strip);
            }

            TArray<FTestField> Fields = Page.Fields;
            if (!Page.Strips.IsEmpty())
            {
                Fields.Add(Offsets);
                Fields.Add(Counts);
            }

            Fields.SortWithPredicate([](const FTestField& Left, const FTestField& Right) { return Left.Tag < Right.Tag; });

            Patch32(NextLink, static_cast<uint32>(Bytes.Size()));
            Put16(static_cast<uint16>(Fields.Size()));
            TArray<int32> Pointers;
            for (const FTestField& Field : Fields)
            {
                Put16(Field.Tag);
                Put16(Field.Type);
                Put32(static_cast<uint32>(Field.Values.Size()));
                Pointers.Add(Bytes.Size());
                Put32(0);
            }

            NextLink = Bytes.Size();
            Put32(0);

            // Values in the entry when they fit, otherwise after the directory
            for (int32 Index = 0; Index < Fields.Size(); ++Index)
            {
                const FTestField& Field = Fields[Index];
                const int32       Size  = Field.Values.Size() * (Field.Type == TypeShort ? 2 : 4);
                int32             At    = Pointers[Index];
                if (Size > 4)
                {
                    Patch32(At, static_cast<uint32>(Bytes.Size()));
                    At = Bytes.Size();
                    Bytes.Resize(Bytes.Size() + Size);
                }

                for (const uint32 Value : Field.Values)
                {
                    if (Field.Type == TypeShort)
                    {
                        Patch16(At, static_cast<uint16>(Value));
                        At += 2;
                    }
                    else
                    {
                        Patch32(At, Value);
                        At += 4;
                    }
                }
            }

        }

        return Bytes;
    }

private:
    void Put16(uint16 Value)
    {
        Bytes.Resize(Bytes.Size() + 2);
        Patch16(Bytes.Size() - 2, Value);
    }

    void Put32(uint32 Value)
    {
        Bytes.Resize(Bytes.Size() + 4);
        Patch32(Bytes.Size() - 4, Value);
    }

    void Patch16(int32 At, uint16 Value)
    {
        Bytes[At]     = static_cast<uint8>(bBigEndian ? Value >> 8 : Value);
        Bytes[At + 1] = static_cast<uint8>(bBigEndian ? Value : Value >> 8);
    }

    void Patch32(int32 At, uint32 Value)
    {
        for (int32 Byte = 0; Byte < 4; ++Byte)
        {
            Bytes[At + Byte] = static_cast<uint8>(Value >> (8 * (bBigEndian ? 3 - Byte : Byte)));
        }
    }

    bool          bBigEndian;
    TArray<uint8> Bytes;
};

static FTestField MakeField(uint16 Tag, const TArray<uint32>& Values, uint16 Type = TypeShort)
{
    FTestField Field;
    Field.Tag    = Tag;
    Field.Type   = Type;
    Field.Values = Values;
    return Field;
}

// A one-strip page of 8-bit samples
static FTestPage MakePage(uint32 Width, uint32 Height, uint32 Samples, uint32 Photometric, const TArray<uint8>& Strip)
{
    FTestPage Page;
    Page.Fields.Add(MakeField(256, { Width }));
    Page.Fields.Add(MakeField(257, { Height }));
    TArray<uint32> Bits;
    Bits.Reset(static_cast<int32>(Samples), 8);
    Page.Fields.Add(MakeField(258, Bits));
    Page.Fields.Add(MakeField(262, { Photometric }));
    Page.Fields.Add(MakeField(277, { Samples }));
    Page.Fields.Add(MakeField(278, { Height }));
    Page.Strips.Add(Strip);
    return Page;
}

static void SetField(FTestPage& Page, const FTestField& Field)
{
    for (FTestField& Existing : Page.Fields)
    {
        if (Existing.Tag == Field.Tag)
        {
            Existing = Field;
            return;
        }
    }

    Page.Fields.Add(Field);
}

// TIFF's LZW with every byte its own code, which a decoder must take as any other stream: the width grows from 9 bits to 12 as the decoder's
// table fills, one code early, or on time for old-style LZW, whose codes also go the lowest bit first, and a clear code starts it over
static TArray<uint8> EncodeLiteralLZW(const TArray<uint8>& Bytes, bool bOldStyle)
{
    TArray<uint8> Output;
    uint64        Position = 0;
    const auto    Write    = [&](uint32 Code, uint32 Width)
    {
        for (uint32 Bit = 0; Bit < Width; ++Bit, ++Position)
        {
            if (Position / 8 >= uint64(Output.Size()))
            {
                Output.Add(0);
            }

            const uint32 Value = bOldStyle ? (Code >> Bit) & 1u : (Code >> (Width - 1 - Bit)) & 1u;
            Output[static_cast<int32>(Position / 8)] |= static_cast<uint8>(bOldStyle ? Value << (Position % 8) : Value << (7 - Position % 8));
        }
    };

    uint32 Next  = 258;
    uint32 Width = 9;
    bool   bFirst = true;
    Write(256, Width);
    for (const uint8 Byte : Bytes)
    {
        // Clear well before the table's last code, as encoders do
        if (Next >= 4000)
        {
            Write(256, Width);
            Next   = 258;
            Width  = 9;
            bFirst = true;
        }

        Write(Byte, Width);
        if (!bFirst)
        {
            ++Next;
        }

        bFirst = false;
        if (Width < 12 && (bOldStyle ? Next : Next + 1) >= (1u << Width))
        {
            ++Width;
        }
    }

    Write(257, Width);
    return Output;
}

static bool ReadBytes(const TArray<uint8>& Bytes, FTIFFImage& OutImage, FString& OutError)
{
    return TIFF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, OutImage, OutError);
}

static bool HasPixel(const FTIFFImage& Image, int32 Index, uint8 Red, uint8 Green, uint8 Blue, uint8 Alpha)
{
    return Image.Pixels.Size() >= (Index + 1) * 4 && Image.Pixels[Index * 4] == Red && Image.Pixels[Index * 4 + 1] == Green && Image.Pixels[Index * 4 + 2] == Blue &&
        Image.Pixels[Index * 4 + 3] == Alpha;
}

bool TIFF_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Uncompressed 8-bit grey, grey and alpha, RGB and RGBA as OpenImageIO writes them, in one strip or several"));
    {
        FTIFFImage Image;
        FString    Error;
        TEST_EXPECT(ReadFixture(TEXT("grey8.tif"), Image, Error) && MatchesPattern8(Image, 1, false));
        TEST_EXPECT(ReadFixture(TEXT("greyalpha8.tif"), Image, Error) && MatchesPattern8(Image, 2, false));
        TEST_EXPECT(ReadFixture(TEXT("rgb8.tif"), Image, Error) && MatchesPattern8(Image, 3, false));
        TEST_EXPECT(ReadFixture(TEXT("rgba8.tif"), Image, Error) && MatchesPattern8(Image, 4, false));
        TEST_EXPECT(ReadFixture(TEXT("rgb8_strips.tif"), Image, Error) && MatchesPattern8(Image, 3, false));

        // Associated alpha is unpremultiplied
        TEST_EXPECT(ReadFixture(TEXT("rgba8_assoc.tif"), Image, Error) && MatchesPattern8(Image, 4, true));

        // Without decoding only the size and channels are read
        TArray<uint8>           Bytes;
        TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/TIFF/rgba8.tif"));
        TEST_EXPECT(FileHandle && File::ReadFile(FileHandle.Get(), Bytes) && TIFF::IsTIFF(Bytes.Data(), static_cast<uint64>(Bytes.Size())));
        TEST_EXPECT(TIFF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, Image, Error) && Image.Width == FixtureWidth && Image.NumChannels == 4 && Image.Pixels.IsEmpty());
    }

    TEST_SECTION(TEXT("Either byte order, MinIsWhite, a missing photometric field, thumbnails before the image, and extra samples past alpha"));
    {
        FTIFFImage Image;
        FString    Error;

        TEST_EXPECT(ReadBytes(FTIFFWriter(true).Write({ MakePage(2, 1, 3, 2, { 1, 2, 3, 4, 5, 6 }) }), Image, Error) && HasPixel(Image, 0, 1, 2, 3, 255) && HasPixel(Image, 1, 4, 5, 6, 255));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ MakePage(1, 1, 1, 0, { 0x10 }) }), Image, Error) && HasPixel(Image, 0, 0xEF, 0xEF, 0xEF, 255) && Image.NumChannels == 1);

        FTestPage NoPhotometric = MakePage(1, 1, 3, 2, { 7, 8, 9 });
        NoPhotometric.Fields.RemoveAt(3);
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ NoPhotometric }), Image, Error) && HasPixel(Image, 0, 7, 8, 9, 255));

        // A reduced-resolution page first, as a thumbnail, then the image
        FTestPage Thumbnail = MakePage(1, 1, 1, 1, { 99 });
        Thumbnail.Fields.Add(MakeField(254, { 1 }, TypeLong));
        TEST_EXPECT(ReadBytes(FTIFFWriter(true).Write({ Thumbnail, MakePage(2, 1, 1, 1, { 10, 20 }) }), Image, Error) && Image.Width == 2 && HasPixel(Image, 1, 20, 20, 20, 255));

        // RGB, unassociated alpha and an unspecified extra sample
        FTestPage Extra = MakePage(1, 1, 5, 2, { 1, 2, 3, 4, 5 });
        Extra.Fields.Add(MakeField(338, { 2, 0 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ Extra }), Image, Error) && HasPixel(Image, 0, 1, 2, 3, 4) && Image.NumChannels == 4);
    }

    TEST_SECTION(TEXT("LZW, Deflate and PackBits with and without the horizontal predictor, in one strip or several"));
    {
        FTIFFImage Image;
        FString    Error;
        TEST_EXPECT(ReadFixture(TEXT("rgb8_lzw.tif"), Image, Error) && MatchesPattern8(Image, 3, false));
        TEST_EXPECT(ReadFixture(TEXT("rgba8_lzw.tif"), Image, Error) && MatchesPattern8(Image, 4, false));
        TEST_EXPECT(ReadFixture(TEXT("grey8_lzw_strips.tif"), Image, Error) && MatchesPattern8(Image, 1, false));
        TEST_EXPECT(ReadFixture(TEXT("rgb8_zip.tif"), Image, Error) && MatchesPattern8(Image, 3, false));
        TEST_EXPECT(ReadFixture(TEXT("greyalpha8_zip.tif"), Image, Error) && MatchesPattern8(Image, 2, false));
        TEST_EXPECT(ReadFixture(TEXT("rgb8_packbits.tif"), Image, Error) && MatchesPattern8(Image, 3, false));
        TEST_EXPECT(ReadFixture(TEXT("rgba8_packbits.tif"), Image, Error) && MatchesPattern8(Image, 4, false));

        // 80 x 64 grey bytes, more codes than 12 bits hold, as LZW and as old-style LZW, without a predictor
        TArray<uint8> Grey;
        for (int32 Index = 0; Index < 80 * 64; ++Index)
        {
            Grey.Add(static_cast<uint8>((Index * 37) >> 3));
        }

        for (const bool bOldStyle : { false, true })
        {
            FTestPage Page = MakePage(80, 64, 1, 1, EncodeLiteralLZW(Grey, bOldStyle));
            Page.Fields.Add(MakeField(259, { 5 }));
            bool bSame = ReadBytes(FTIFFWriter(false).Write({ Page }), Image, Error) && Image.Pixels.Size() == Grey.Size() * 4;
            for (int32 Index = 0; bSame && Index < Grey.Size(); ++Index)
            {
                bSame = Image.Pixels[Index * 4] == Grey[Index] && Image.Pixels[Index * 4 + 3] == 255;
            }

            TEST_EXPECT(bSame);
        }

        // PackBits: three literals, a run of five, a no-op and a run of two
        FTestPage PackBits = MakePage(10, 1, 1, 1, { 2, 1, 2, 3, 0xFC, 9, 0x80, 0xFF, 7 });
        PackBits.Fields.Add(MakeField(259, { 32773 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(true).Write({ PackBits }), Image, Error) && HasPixel(Image, 2, 3, 3, 3, 255) && HasPixel(Image, 7, 9, 9, 9, 255) && HasPixel(Image, 9, 7, 7, 7, 255));

        // A strip whose data stops short is refused
        FTestPage Short = MakePage(10, 1, 1, 1, { 2, 1, 2, 3 });
        Short.Fields.Add(MakeField(259, { 32773 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Short }), Image, Error) && Error.Contains(TEXT("strip 0's 4 bytes")));
    }

    TEST_SECTION(TEXT("What isn't read yet, and files that aren't valid, are refused naming why"));
    {
        FTIFFImage Image;
        FString    Error;

        FTestPage Page = MakePage(1, 1, 1, 1, { 1 });
        SetField(Page, MakeField(259, { 7 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Page }), Image, Error) && Error.Contains(TEXT("JPEG")));
        SetField(Page, MakeField(259, { 1 }));
        SetField(Page, MakeField(317, { 3 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Page }), Image, Error) && Error.Contains(TEXT("floating-point predictor")));
        SetField(Page, MakeField(317, { 1 }));
        SetField(Page, MakeField(259, { 34676 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Page }), Image, Error) && Error.Contains(TEXT("LogLuv")));

        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ MakePage(1, 1, 1, 1, { 1 }) }, 43), Image, Error) && Error.Contains(TEXT("BigTIFF")));

        FTestPage Tiled = MakePage(1, 1, 1, 1, { 1 });
        Tiled.Fields.Add(MakeField(322, { 16 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Tiled }), Image, Error) && Error.Contains(TEXT("tiled")));

        FTestPage Planar = MakePage(1, 1, 3, 2, { 1, 2, 3 });
        Planar.Fields.Add(MakeField(284, { 2 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Planar }), Image, Error) && Error.Contains(TEXT("separate planes")));

        FTestPage Deep = MakePage(1, 1, 1, 1, { 1, 2 });
        SetField(Deep, MakeField(258, { 16 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Deep }), Image, Error) && Error.Contains(TEXT("16-bit")));

        FTestPage Mixed = MakePage(1, 1, 3, 2, { 1, 2, 3 });
        SetField(Mixed, MakeField(258, { 8, 8, 16 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Mixed }), Image, Error) && Error.Contains(TEXT("differs between samples")));

        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ MakePage(1, 1, 4, 5, { 1, 2, 3, 4 }) }), Image, Error) && Error.Contains(TEXT("photometric interpretation is 5")));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ MakePage(2, 2, 1, 1, { 1, 2, 3 }) }), Image, Error) && Error.Contains(TEXT("strip 0's 3 bytes")));

        FTestPage OnlyThumbnail = MakePage(1, 1, 1, 1, { 1 });
        OnlyThumbnail.Fields.Add(MakeField(254, { 1 }, TypeLong));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ OnlyThumbnail }), Image, Error) && Error.Contains(TEXT("no full-resolution image")));

        TEST_EXPECT(!ReadBytes({ 'P', 'N', 'G', ' ', 0, 0, 0, 0 }, Image, Error) && Error.Contains(TEXT("TIFF header")));
    }

    TEST_END();
}
