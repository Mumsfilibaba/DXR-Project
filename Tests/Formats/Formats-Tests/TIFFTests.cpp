#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatJPEG/JPEG.h>
#include <FormatTIFF/TIFF.h>

#include "TestCommon/TestMacros.h"

static constexpr int32 FIXTURE_WIDTH  = 37;
static constexpr int32 FIXTURE_HEIGHT = 21;

static constexpr uint16 TYPE_SHORT = 3;
static constexpr uint16 TYPE_LONG  = 4;

// The fixtures' 8-bit samples, as write_tiff_fixtures.py makes them
static uint8 GetPattern8(int32 X, int32 Y, int32 Channel)
{
    return static_cast<uint8>((X * 7 + Y * 13 + Channel * 61 + 5) & 255);
}

// The fixtures' deeper samples: 16-bit unsigned or signed, or floats
static uint16 GetPattern16(int32 X, int32 Y, int32 Channel)
{
    return static_cast<uint16>((X * 1031 + Y * 2053 + Channel * 4099 + 17) & 65535);
}

static float GetPatternFloat(int32 X, int32 Y, int32 Channel)
{
    return (X - 10) * 0.25f + Y * 0.125f - Channel * 0.5f;
}

enum class EDeepPattern : uint8
{
    UInt16,
    Int16,
    Float,
};

static float GetDeepPattern(EDeepPattern Pattern, int32 X, int32 Y, int32 Channel)
{
    switch (Pattern)
    {
        case EDeepPattern::UInt16: return static_cast<float>(double(GetPattern16(X, Y, Channel)) / 65535.0);
        case EDeepPattern::Int16:  return Math::Max(static_cast<float>(double(static_cast<int16>(GetPattern16(X, Y, Channel))) / 32767.0), -1.0f);
        default:                   return GetPatternFloat(X, Y, Channel);
    }
}

// Whether a deeper fixture decoded to its pattern, as floats: grey repeated, and alpha from the last channel or 1
static bool MatchesDeepPattern(const FTIFFImage& Image, int32 NumChannels, EDeepPattern Pattern)
{
    if (Image.Width != FIXTURE_WIDTH || Image.Height != FIXTURE_HEIGHT || Image.NumChannels != NumChannels || !Image.bDeep || Image.bHDR != (Pattern == EDeepPattern::Float) ||
        Image.Colors.Size() != FIXTURE_WIDTH * FIXTURE_HEIGHT * 4)
    {
        return false;
    }

    const bool  bAlpha   = NumChannels == 2 || NumChannels == 4;
    const int32 NumColor = NumChannels >= 3 ? 3 : 1;
    for (int32 Y = 0; Y < FIXTURE_HEIGHT; ++Y)
    {
        for (int32 X = 0; X < FIXTURE_WIDTH; ++X)
        {
            const float* Color = Image.Colors.Data() + (Y * FIXTURE_WIDTH + X) * 4;
            for (int32 Channel = 0; Channel < 3; ++Channel)
            {
                if (Color[Channel] != GetDeepPattern(Pattern, X, Y, NumColor == 3 ? Channel : 0))
                {
                    return false;
                }
            }

            if (Color[3] != (bAlpha ? GetDeepPattern(Pattern, X, Y, NumColor) : 1.0f))
            {
                return false;
            }
        }
    }

    return true;
}

static bool ReadFixture(const CHAR_T* Name, FTIFFImage& OutImage, FString& OutError)
{
    TArray<uint8>           Bytes;
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/TIFF/") + Name);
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
    if (Image.Width != FIXTURE_WIDTH || Image.Height != FIXTURE_HEIGHT || Image.NumChannels != NumChannels || Image.bDeep || Image.Pixels.Size() != FIXTURE_WIDTH * FIXTURE_HEIGHT * 4)
    {
        return false;
    }

    const bool  bAlpha   = NumChannels == 2 || NumChannels == 4;
    const int32 NumColor = NumChannels >= 3 ? 3 : 1;
    for (int32 Y = 0; Y < FIXTURE_HEIGHT; ++Y)
    {
        for (int32 X = 0; X < FIXTURE_WIDTH; ++X)
        {
            const uint8* Pixel = Image.Pixels.Data() + (Y * FIXTURE_WIDTH + X) * 4;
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
    uint16         Type = TYPE_SHORT;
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
            Offsets.Type = TYPE_LONG;
            FTestField Counts;
            Counts.Tag  = 279;
            Counts.Type = TYPE_LONG;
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
                const int32       Size  = Field.Values.Size() * (Field.Type == TYPE_SHORT ? 2 : 4);
                int32             At    = Pointers[Index];
                if (Size > 4)
                {
                    Patch32(At, static_cast<uint32>(Bytes.Size()));
                    At = Bytes.Size();
                    Bytes.Resize(Bytes.Size() + Size);
                }

                for (const uint32 Value : Field.Values)
                {
                    if (Field.Type == TYPE_SHORT)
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

static FTestField MakeField(uint16 Tag, const TArray<uint32>& Values, uint16 Type = TYPE_SHORT)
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

// TIFF's LZW of a byte repeated, each code the string of one more than the last, so it's in the decoder's table only as it's read
static TArray<uint8> EncodeRunLZW(int32 NumBytes, uint8 Byte)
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

            Output[static_cast<int32>(Position / 8)] |= static_cast<uint8>(((Code >> (Width - 1 - Bit)) & 1u) << (7 - Position % 8));
        }
    };

    uint32 Width = 9;
    Write(256, Width);
    for (int32 Length = 1; NumBytes > 0; ++Length)
    {
        const int32 Taken = Math::Min(Length, NumBytes);
        Write(Taken == 1 ? Byte : static_cast<uint32>(256 + Taken), Width);
        NumBytes -= Taken;

        // The table holds a string for every code after the first, and grows one code early
        const uint32 Next = static_cast<uint32>(257 + Length);
        Width += Width < 12 && Next + 1 >= (1u << Width) ? 1 : 0;
    }

    Write(257, Width);
    return Output;
}

// A little-endian classic TIFF's first directory: where its entry for a tag starts, or where the next directory's offset is for tag 0
static int32 FindEntry(const TArray<uint8>& Bytes, uint16 Tag)
{
    const int32 Directory  = Bytes[4] | (Bytes[5] << 8) | (Bytes[6] << 16);
    const int32 NumEntries = Bytes[Directory] | (Bytes[Directory + 1] << 8);
    for (int32 Entry = 0; Entry < NumEntries; ++Entry)
    {
        const int32 At = Directory + 2 + Entry * 12;
        if ((Bytes[At] | (Bytes[At + 1] << 8)) == Tag)
        {
            return At;
        }
    }

    return Directory + 2 + NumEntries * 12;
}

static void RenameTag(TArray<uint8>& Bytes, uint16 From, uint16 To)
{
    const int32 At = FindEntry(Bytes, From);
    Bytes[At]     = static_cast<uint8>(To);
    Bytes[At + 1] = static_cast<uint8>(To >> 8);
}

// A Zstandard frame of raw blocks, which every decoder takes
static TArray<uint8> MakeZstdFrame(const TArray<uint8>& Content)
{
    TArray<uint8> Frame = { 0x28, 0xB5, 0x2F, 0xFD, 0xA0 };
    for (int32 Byte = 0; Byte < 4; ++Byte)
    {
        Frame.Add(static_cast<uint8>(Content.Size() >> (8 * Byte)));
    }

    const uint32 Header = (uint32(Content.Size()) << 3) | 1u;
    Frame.Append({ static_cast<uint8>(Header), static_cast<uint8>(Header >> 8), static_cast<uint8>(Header >> 16) });
    Frame.Append(Content);
    return Frame;
}

// The biggest difference between two fixtures' bytes
static int32 GetLargestDifference(const FTIFFImage& First, const FTIFFImage& Second)
{
    if (First.Pixels.Size() != Second.Pixels.Size() || First.Pixels.IsEmpty())
    {
        return 255;
    }

    int32 Largest = 0;
    for (int32 Index = 0; Index < First.Pixels.Size(); ++Index)
    {
        Largest = Math::Max(Largest, Math::Abs(int32(First.Pixels[Index]) - int32(Second.Pixels[Index])));
    }

    return Largest;
}

static bool HasGrey(const FTIFFImage& Image, const TArray<uint8>& Values)
{
    bool bSame = Image.Pixels.Size() == Values.Size() * 4;
    for (int32 Index = 0; bSame && Index < Values.Size(); ++Index)
    {
        bSame = Image.Pixels[Index * 4] == Values[Index] && Image.Pixels[Index * 4 + 1] == Values[Index] && Image.Pixels[Index * 4 + 3] == 255;
    }

    return bSame;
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
        TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/TIFF/rgba8.tif"));
        TEST_EXPECT(FileHandle && File::ReadFile(FileHandle.Get(), Bytes) && TIFF::IsTIFF(Bytes.Data(), static_cast<uint64>(Bytes.Size())));
        TEST_EXPECT(TIFF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, Image, Error) && Image.Width == FIXTURE_WIDTH && Image.NumChannels == 4 && Image.Pixels.IsEmpty());
    }

    TEST_SECTION(TEXT("A page by its number among the full-resolution ones, a reduced-resolution one between them passed over, and one past them refused"));
    {
        FTestPage Reduced = MakePage(1, 1, 1, 1, { 50 });
        SetField(Reduced, MakeField(254, { 1 }, TYPE_LONG));
        const TArray<uint8> Bytes = FTIFFWriter(false).Write({ MakePage(1, 1, 1, 1, { 10 }), Reduced, MakePage(1, 1, 1, 1, { 200 }) });

        FTIFFImage First;
        FTIFFImage Second;
        FTIFFImage Third;
        FString    Error;
        TEST_EXPECT(TIFF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, First, Error) && First.NumPages == 2 && HasPixel(First, 0, 10, 10, 10, 255));
        TEST_EXPECT(TIFF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, Second, Error, 1) && Second.NumPages == 2 && HasPixel(Second, 0, 200, 200, 200, 255));
        TEST_EXPECT(!TIFF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, Third, Error, 2) && Error.Contains(TEXT("2 full-resolution pages")));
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
        Thumbnail.Fields.Add(MakeField(254, { 1 }, TYPE_LONG));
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

    TEST_SECTION(TEXT("Tiles and planes, 16-bit integers signed and unsigned, and half, single and double floats with the floating-point predictor"));
    {
        FTIFFImage Image;
        FString    Error;
        TEST_EXPECT(ReadFixture(TEXT("rgb8_tiles.tif"), Image, Error) && MatchesPattern8(Image, 3, false));
        TEST_EXPECT(ReadFixture(TEXT("rgba8_tiles_lzw.tif"), Image, Error) && MatchesPattern8(Image, 4, false));
        TEST_EXPECT(ReadFixture(TEXT("rgb8_planar.tif"), Image, Error) && MatchesPattern8(Image, 3, false));
        TEST_EXPECT(ReadFixture(TEXT("rgb8_planar_lzw.tif"), Image, Error) && MatchesPattern8(Image, 3, false));
        TEST_EXPECT(ReadFixture(TEXT("rgba8_tiles_planar_zip.tif"), Image, Error) && MatchesPattern8(Image, 4, false));

        TEST_EXPECT(ReadFixture(TEXT("rgb16.tif"), Image, Error) && MatchesDeepPattern(Image, 3, EDeepPattern::UInt16));
        TEST_EXPECT(ReadFixture(TEXT("grey16_lzw.tif"), Image, Error) && MatchesDeepPattern(Image, 1, EDeepPattern::UInt16));
        TEST_EXPECT(ReadFixture(TEXT("rgba16_zip.tif"), Image, Error) && MatchesDeepPattern(Image, 4, EDeepPattern::UInt16));
        TEST_EXPECT(ReadFixture(TEXT("rgb16_tiles_lzw.tif"), Image, Error) && MatchesDeepPattern(Image, 3, EDeepPattern::UInt16));
        TEST_EXPECT(ReadFixture(TEXT("grey16s.tif"), Image, Error) && MatchesDeepPattern(Image, 1, EDeepPattern::Int16));

        TEST_EXPECT(ReadFixture(TEXT("rgbahalf.tif"), Image, Error) && MatchesDeepPattern(Image, 4, EDeepPattern::Float));
        TEST_EXPECT(ReadFixture(TEXT("rgbfloat.tif"), Image, Error) && MatchesDeepPattern(Image, 3, EDeepPattern::Float));
        TEST_EXPECT(ReadFixture(TEXT("rgbfloat_zip.tif"), Image, Error) && MatchesDeepPattern(Image, 3, EDeepPattern::Float));
        TEST_EXPECT(ReadFixture(TEXT("rgbafloat_lzw.tif"), Image, Error) && MatchesDeepPattern(Image, 4, EDeepPattern::Float));
        TEST_EXPECT(ReadFixture(TEXT("rgbhalf_tiles_zip.tif"), Image, Error) && MatchesDeepPattern(Image, 3, EDeepPattern::Float));
        TEST_EXPECT(ReadFixture(TEXT("greydouble_zip.tif"), Image, Error) && MatchesDeepPattern(Image, 1, EDeepPattern::Float));

        // 16 and 32-bit samples stored as differences in either byte order, wrapping at their size
        for (const bool bBigEndian : { false, true })
        {
            for (const uint32 Bits : { 16u, 32u })
            {
                const uint32  Values[4] = { 1, Bits == 16 ? 65535u : 0xFFFFFFFFu, 7, 0x8000 };
                TArray<uint8> Strip;
                uint32        Previous = 0;
                for (int32 Index = 0; Index < 4; ++Index)
                {
                    const uint32 Stored = Index == 0 ? Values[0] : Values[Index] - Previous;
                    Previous = Values[Index];
                    for (uint32 Byte = 0; Byte < Bits / 8; ++Byte)
                    {
                        Strip.Add(static_cast<uint8>(Stored >> (8 * (bBigEndian ? Bits / 8 - 1 - Byte : Byte))));
                    }
                }

                FTestPage Page = MakePage(4, 1, 1, 1, EncodeLiteralLZW(Strip, false));
                SetField(Page, MakeField(258, { Bits }));
                Page.Fields.Add(MakeField(259, { 5 }));
                Page.Fields.Add(MakeField(317, { 2 }));
                const double Largest = Bits == 16 ? 65535.0 : 4294967295.0;
                TEST_EXPECT(ReadBytes(FTIFFWriter(bBigEndian).Write({ Page }), Image, Error) && Image.bDeep && Image.Colors.Size() == 16);
                TEST_EXPECT(Image.Colors.Size() == 16 && Image.Colors[4] == 1.0f && Image.Colors[8] == static_cast<float>(7.0 / Largest) && Image.Colors[12] == static_cast<float>(32768.0 / Largest));
            }
        }
    }

    TEST_SECTION(TEXT("JPEG strips sharing their tables and whole JPEG tiles, ZSTD, and BigTIFF"));
    {
        FTIFFImage Image;
        FTIFFImage Reference;
        FString    Error;

        // FormatJPEG's decode against libjpeg-turbo's, which it matches to the bit
        for (const CHAR_T* Name : { TEXT("rgb8_jpeg_strips"), TEXT("rgb8_jpeg_tiles") })
        {
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("%s.tif"), Name), Image, Error) && ReadFixture(*FString::Printf(TEXT("%s_libjpeg.tif"), Name), Reference, Error));
            TEST_EXPECT(Image.NumChannels == 3 && GetLargestDifference(Image, Reference) == 0);
        }

        TEST_EXPECT(ReadFixture(TEXT("rgba8_bigtiff_lzw.tif"), Image, Error) && MatchesPattern8(Image, 4, false));

        FTestPage Zstd = MakePage(2, 1, 3, 2, MakeZstdFrame({ 1, 2, 3, 4, 5, 6 }));
        Zstd.Fields.Add(MakeField(259, { 50000 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ Zstd }), Image, Error) && HasPixel(Image, 0, 1, 2, 3, 255) && HasPixel(Image, 1, 4, 5, 6, 255));
    }

    TEST_SECTION(TEXT("Palettes, 1, 2 and 4-bit samples either fill order, CMYK as RGB with a warning, and every orientation"));
    {
        FTIFFImage Image;
        FString    Error;

        // 1-bit MinIsBlack, its bits filled from the highest or the lowest, and MinIsWhite
        const TArray<uint8> Bits = { 255, 0, 255, 255, 0, 0, 0, 0, 0, 255 };
        FTestPage OneBit = MakePage(10, 1, 1, 1, { 0xB0, 0x40 });
        SetField(OneBit, MakeField(258, { 1 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ OneBit }), Image, Error) && HasGrey(Image, Bits) && Image.NumChannels == 1);
        FTestPage Reversed = MakePage(10, 1, 1, 1, { 0x0D, 0x02 });
        SetField(Reversed, MakeField(258, { 1 }));
        Reversed.Fields.Add(MakeField(266, { 2 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(true).Write({ Reversed }), Image, Error) && HasGrey(Image, Bits));
        FTestPage White = MakePage(2, 1, 1, 0, { 0x80 });
        SetField(White, MakeField(258, { 1 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ White }), Image, Error) && HasGrey(Image, { 0, 255 }));

        FTestPage TwoBit = MakePage(4, 1, 1, 1, { 0x1B });
        SetField(TwoBit, MakeField(258, { 2 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ TwoBit }), Image, Error) && HasGrey(Image, { 0, 85, 170, 255 }));
        FTestPage FourBit = MakePage(3, 1, 1, 1, { 0x0F, 0x80 });
        SetField(FourBit, MakeField(258, { 4 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ FourBit }), Image, Error) && HasGrey(Image, { 0, 255, 136 }));
        FTestPage FourBitRGB = MakePage(1, 1, 3, 2, { 0xF0, 0x80 });
        SetField(FourBitRGB, MakeField(258, { 4, 4, 4 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ FourBitRGB }), Image, Error) && HasPixel(Image, 0, 255, 0, 136, 255));

        // A 2-bit palette of 16-bit entries, and an 8-bit one with alpha
        TArray<uint32> Map;
        for (int32 Channel = 0; Channel < 3; ++Channel)
        {
            for (uint32 Entry = 0; Entry < 4; ++Entry)
            {
                Map.Add(Channel == 0 ? Entry * 0x5555u : (Channel == 1 ? 0xFFFFu - Entry * 0x5555u : Entry * 0x1234u));
            }
        }

        const auto Narrow = [](uint32 Value) { return static_cast<uint8>((Value * 255u + 32767u) / 65535u); };
        FTestPage Palette = MakePage(3, 1, 1, 3, { 0x70 });
        SetField(Palette, MakeField(258, { 2 }));
        Palette.Fields.Add(MakeField(320, Map));
        TEST_EXPECT(ReadBytes(FTIFFWriter(true).Write({ Palette }), Image, Error) && Image.NumChannels == 3);
        TEST_EXPECT(HasPixel(Image, 0, Narrow(0x5555), Narrow(0xAAAA), Narrow(0x1234), 255) && HasPixel(Image, 1, 255, 0, Narrow(0x369C), 255) && HasPixel(Image, 2, 0, 255, 0, 255));

        TArray<uint32> Wide;
        Wide.Reset(768, 0);
        Wide[7]       = 0xFFFF;
        Wide[512 + 7] = 0x8080;
        FTestPage Indexed = MakePage(1, 1, 2, 3, { 7, 100 });
        Indexed.Fields.Add(MakeField(320, Wide));
        Indexed.Fields.Add(MakeField(338, { 2 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ Indexed }), Image, Error) && HasPixel(Image, 0, 255, 0, 128, 100) && Image.NumChannels == 4);

        // CMYK without colour management: each colour (1 - ink)(1 - black)
        FTestPage CMYK = MakePage(1, 1, 5, 5, { 0, 255, 128, 64, 200 });
        CMYK.Fields.Add(MakeField(338, { 2 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ CMYK }), Image, Error) && Image.NumChannels == 4 && !Image.Warning.IsEmpty());
        TEST_EXPECT(HasPixel(Image, 0, static_cast<uint8>((255 * 191 + 127) / 255), 0, static_cast<uint8>((127 * 191 + 127) / 255), 200));

        // A 3x2 image, its stored pixel (column c, row r) 10r + c, as each orientation shows it
        const TArray<uint8> Shown[8] =
        {
            { 0, 1, 2, 10, 11, 12 }, { 2, 1, 0, 12, 11, 10 }, { 12, 11, 10, 2, 1, 0 }, { 10, 11, 12, 0, 1, 2 },
            { 0, 10, 1, 11, 2, 12 }, { 10, 0, 11, 1, 12, 2 }, { 12, 2, 11, 1, 10, 0 }, { 2, 12, 1, 11, 0, 10 },
        };

        for (uint32 Orientation = 1; Orientation <= 8; ++Orientation)
        {
            FTestPage Turned = MakePage(3, 2, 1, 1, { 0, 1, 2, 10, 11, 12 });
            Turned.Fields.Add(MakeField(274, { Orientation }));
            const bool bSwapped = Orientation >= 5;
            TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ Turned }), Image, Error) && Image.Width == (bSwapped ? 2 : 3) && Image.Height == (bSwapped ? 3 : 2));
            TEST_EXPECT(HasGrey(Image, Shown[Orientation - 1]));
        }
    }

    TEST_SECTION(TEXT("What isn't read, and files that aren't valid, are refused naming why"));
    {
        FTIFFImage Image;
        FString    Error;

        FTestPage Page = MakePage(1, 1, 1, 1, { 1 });
        SetField(Page, MakeField(259, { 6 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Page }), Image, Error) && Error.Contains(TEXT("old-style JPEG")));
        SetField(Page, MakeField(259, { 4 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Page }), Image, Error) && Error.Contains(TEXT("CCITT fax 4")));
        SetField(Page, MakeField(259, { 5 }));
        SetField(Page, MakeField(317, { 3 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Page }), Image, Error) && Error.Contains(TEXT("predictor 3 on 8-bit integer")));
        SetField(Page, MakeField(317, { 1 }));
        SetField(Page, MakeField(259, { 34676 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Page }), Image, Error) && Error.Contains(TEXT("LogLuv")));

        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ MakePage(1, 1, 1, 1, { 1 }) }, 43), Image, Error) && Error.Contains(TEXT("BigTIFF header")));

        FTestPage Tiled = MakePage(1, 1, 1, 1, { 1 });
        Tiled.Fields.Add(MakeField(322, { 16 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Tiled }), Image, Error) && Error.Contains(TEXT("tiles")));

        FTestPage Planar = MakePage(1, 1, 3, 2, { 1, 2, 3 });
        Planar.Fields.Add(MakeField(284, { 3 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Planar }), Image, Error) && Error.Contains(TEXT("planar configuration 3")));

        FTestPage Deep = MakePage(1, 1, 1, 1, { 1, 2, 3 });
        SetField(Deep, MakeField(258, { 24 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Deep }), Image, Error) && Error.Contains(TEXT("24-bit")));

        FTestPage FloatDifferences = MakePage(1, 1, 1, 1, { 1, 2, 3, 4 });
        SetField(FloatDifferences, MakeField(258, { 32 }));
        FloatDifferences.Fields.Add(MakeField(259, { 5 }));
        FloatDifferences.Fields.Add(MakeField(339, { 3 }));
        FloatDifferences.Fields.Add(MakeField(317, { 2 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ FloatDifferences }), Image, Error) && Error.Contains(TEXT("predictor 2 on 32-bit float")));

        FTestPage Mixed = MakePage(1, 1, 3, 2, { 1, 2, 3 });
        SetField(Mixed, MakeField(258, { 8, 8, 16 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Mixed }), Image, Error) && Error.Contains(TEXT("differs between samples")));

        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ MakePage(1, 1, 3, 8, { 1, 2, 3 }) }), Image, Error) && Error.Contains(TEXT("CIELab")));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ MakePage(1, 1, 3, 32845, { 1, 2, 3 }) }), Image, Error) && Error.Contains(TEXT("LogLuv")));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ MakePage(1, 1, 3, 6, { 1, 2, 3 }) }), Image, Error) && Error.Contains(TEXT("YCbCr without JPEG")));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ MakePage(1, 1, 1, 3, { 1 }) }), Image, Error) && Error.Contains(TEXT("palette")));

        FTestPage Inks = MakePage(1, 1, 4, 5, { 1, 2, 3, 4 });
        Inks.Fields.Add(MakeField(332, { 2 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Inks }), Image, Error) && Error.Contains(TEXT("ink set 2")));

        FTestPage NibbleDifferences = MakePage(2, 1, 1, 1, { 0x12 });
        SetField(NibbleDifferences, MakeField(258, { 4 }));
        NibbleDifferences.Fields.Add(MakeField(259, { 5 }));
        NibbleDifferences.Fields.Add(MakeField(317, { 2 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ NibbleDifferences }), Image, Error) && Error.Contains(TEXT("predictor 2 on 4-bit")));

        FTestPage DeepJPEG = MakePage(1, 1, 1, 1, { 1, 2 });
        SetField(DeepJPEG, MakeField(258, { 16 }));
        DeepJPEG.Fields.Add(MakeField(259, { 7 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ DeepJPEG }), Image, Error) && Error.Contains(TEXT("as JPEG")));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ MakePage(2, 2, 1, 1, { 1, 2, 3 }) }), Image, Error) && Error.Contains(TEXT("strip 0's 3 bytes")));

        FTestPage OnlyThumbnail = MakePage(1, 1, 1, 1, { 1 });
        OnlyThumbnail.Fields.Add(MakeField(254, { 1 }, TYPE_LONG));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ OnlyThumbnail }), Image, Error) && Error.Contains(TEXT("no full-resolution image")));

        TEST_EXPECT(!ReadBytes({ 'P', 'N', 'G', ' ', 0, 0, 0, 0 }, Image, Error) && Error.Contains(TEXT("TIFF header")));
    }

    TEST_SECTION(TEXT("Of several strips that are cut short, decoded at once, the first is the one named (3.27d)"));
    {
        // 64 grey strips of 4 rows of 16384 pixels, each the same bytes, enough for several jobs
        static constexpr uint32 Width     = 16384;
        static constexpr uint32 NumStrips = 64;
        const auto MakeStrips = [](const TArray<int32>& Short, bool bPackBits)
        {
            TArray<uint8> File = { 'I', 'I', 42, 0 };
            const auto Append = [&File](uint32 Value, int32 Bytes)
            {
                for (int32 Byte = 0; Byte < Bytes; ++Byte)
                {
                    File.Add(static_cast<uint8>(Value >> (8 * Byte)));
                }
            };

            // The strips' bytes, as they are or as PackBits' literals of 128, their offsets and their counts, then the directory
            const uint32 StripBytes = Width * 4 + (bPackBits ? Width * 4 / 128 : 0);
            const uint32 Counts     = 8 + StripBytes + NumStrips * 4;
            Append(Counts + NumStrips * 4, 4);
            for (uint32 Pixel = 0; Pixel < Width * 4; ++Pixel)
            {
                if (bPackBits && Pixel % 128 == 0)
                {
                    File.Add(127);
                }

                File.Add(static_cast<uint8>(Pixel % 251));
            }

            for (uint32 Strip = 0; Strip < NumStrips; ++Strip)
            {
                Append(8, 4);
            }

            for (uint32 Strip = 0; Strip < NumStrips; ++Strip)
            {
                Append(Short.Contains(static_cast<int32>(Strip)) ? (bPackBits ? 2000 : 10) : StripBytes, 4);
            }

            const uint32 Entries[][4] =
            {
                { 256, 4, 1, Width }, { 257, 4, 1, NumStrips * 4 }, { 258, 3, 1, 8 }, { 259, 3, 1, bPackBits ? 32773u : 1u }, { 262, 3, 1, 1 },
                { 273, 4, NumStrips, 8 + StripBytes }, { 278, 4, 1, 4 }, { 279, 4, NumStrips, Counts },
            };

            Append(8, 2);
            for (const uint32 (&Entry)[4] : Entries)
            {
                Append(Entry[0], 2);
                Append(Entry[1], 2);
                Append(Entry[2], 4);
                Append(Entry[3], 4);
            }

            Append(0, 4);
            return File;
        };

        // Uncompressed the counts alone tell which fall short, and PackBits' only once they're decoded
        for (const bool bPackBits : { false, true })
        {
            FTIFFImage Image;
            FString    Error;
            TEST_EXPECT(ReadBytes(MakeStrips({}, bPackBits), Image, Error) && Image.Width == 16384 && Image.Height == 256);
            bool bInPlace = Image.Pixels.Size() == int64(Width) * NumStrips * 16;
            for (int64 Pixel = 0; bInPlace && Pixel < Image.Pixels.Size() / 4; Pixel += 97)
            {
                bInPlace = Image.Pixels[Pixel * 4] == static_cast<uint8>((Pixel % (Width * 4)) % 251);
            }

            TEST_EXPECT(bInPlace);
            TEST_EXPECT(!ReadBytes(MakeStrips({ 21, 22, 50, 63 }, bPackBits), Image, Error) && Error.Contains(TEXT("strip 21's")));
        }
    }

    TEST_SECTION(TEXT("A transparency mask isn't a page, and directories that lead back to one read already end there"));
    {
        for (const uint32 Kind : { 1u, 4u, 5u })
        {
            FTestPage Mask = MakePage(1, 1, 1, 1, { 50 });
            SetField(Mask, MakeField(254, { Kind }, TYPE_LONG));

            FTIFFImage Image;
            FString    Error;
            TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ Mask, MakePage(1, 1, 1, 1, { 10 }) }), Image, Error) && Image.NumPages == 1 && HasPixel(Image, 0, 10, 10, 10, 255));
        }

        // The second of three pages is of a document of several, which is one
        FTestPage Paged = MakePage(1, 1, 1, 1, { 20 });
        SetField(Paged, MakeField(254, { 2 }, TYPE_LONG));
        FTIFFImage Image;
        FString    Error;
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ MakePage(1, 1, 1, 1, { 10 }), Paged, MakePage(1, 1, 1, 1, { 30 }) }), Image, Error) && Image.NumPages == 3);

        // The first directory's next is itself, and the second's the first
        TArray<uint8> Loop = FTIFFWriter(false).Write({ MakePage(1, 1, 1, 1, { 10 }) });
        Memory::Memcpy(&Loop[FindEntry(Loop, 0)], &Loop[4], 4);
        TEST_EXPECT(ReadBytes(Loop, Image, Error) && Image.NumPages == 1 && HasPixel(Image, 0, 10, 10, 10, 255));

        TArray<uint8> Cycle = FTIFFWriter(false).Write({ MakePage(1, 1, 1, 1, { 10 }), MakePage(1, 1, 1, 1, { 30 }) });
        TArray<uint8> Turned = Cycle;
        Memory::Memcpy(&Turned[4], &Cycle[FindEntry(Cycle, 0)], 4);
        Memory::Memcpy(&Cycle[FindEntry(Turned, 0)], &Cycle[4], 4);
        TEST_EXPECT(ReadBytes(Cycle, Image, Error) && Image.NumPages == 2 && HasPixel(Image, 0, 10, 10, 10, 255));
    }

    TEST_SECTION(TEXT("A predictor beside a compression that has none, and a fill order beside JPEG, mean nothing"));
    {
        FTIFFImage Image;
        FTIFFImage Reference;
        FString    Error;

        const TArray<uint8> Literals[] = { { 5, 12, 19 }, { 2, 5, 12, 19 } };
        for (int32 Packed = 0; Packed < 2; ++Packed)
        {
            for (const uint32 Predictor : { 2u, 3u, 9u })
            {
                FTestPage Page = MakePage(3, 1, 1, 1, Literals[Packed]);
                Page.Fields.Add(MakeField(259, { Packed == 0 ? 1u : 32773u }));
                Page.Fields.Add(MakeField(317, { Predictor }));
                TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ Page }), Image, Error) && HasGrey(Image, { 5, 12, 19 }));
            }
        }

        // 0.5 as a little-endian float
        FTestPage Float = MakePage(1, 1, 1, 1, { 0, 0, 0, 0x3F });
        SetField(Float, MakeField(258, { 32 }));
        Float.Fields.Add(MakeField(317, { 2 }));
        Float.Fields.Add(MakeField(339, { 3 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ Float }), Image, Error) && Image.Colors.Size() == 4 && Image.Colors[0] == 0.5f);

        // A JPEG file as a strip
        TArray<uint8>           Strip;
        FJPEGImage              Source;
        TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/JPEG/oiio_411.jpg"));
        TEST_EXPECT(FileHandle && File::ReadFile(FileHandle.Get(), Strip) && JPEG::Read(Strip.Data(), static_cast<uint64>(Strip.Size()), false, Source, Error) && Source.NumComponents == 3);

        FTestPage Photo = MakePage(static_cast<uint32>(Source.Width), static_cast<uint32>(Source.Height), 3, 6, Strip);
        Photo.Fields.Add(MakeField(259, { 7 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ Photo }), Reference, Error) && Reference.Pixels.Size() > 0);
        Photo.Fields.Add(MakeField(266, { 2 }));
        Photo.Fields.Add(MakeField(317, { 2 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ Photo }), Image, Error) && GetLargestDifference(Image, Reference) == 0);
    }

    TEST_SECTION(TEXT("A page's only strip or tile needs no byte count, and each of several does"));
    {
        FTIFFImage    Image;
        FString       Error;
        TArray<uint8> One = FTIFFWriter(false).Write({ MakePage(2, 1, 1, 1, { 10, 20 }) });
        RenameTag(One, 279, 65000);
        TEST_EXPECT(ReadBytes(One, Image, Error) && HasGrey(Image, { 10, 20 }));

        FTestPage Packed = MakePage(3, 1, 1, 1, EncodeLiteralLZW({ 10, 20, 30 }, false));
        Packed.Fields.Add(MakeField(259, { 5 }));
        TArray<uint8> Compressed = FTIFFWriter(false).Write({ Packed });
        RenameTag(Compressed, 279, 65000);
        TEST_EXPECT(ReadBytes(Compressed, Image, Error) && HasGrey(Image, { 10, 20, 30 }));

        FTestPage Two = MakePage(1, 2, 1, 1, { 10 });
        SetField(Two, MakeField(278, { 1 }));
        Two.Strips.Add({ 20 });
        TArray<uint8> Several = FTIFFWriter(false).Write({ Two });
        TEST_EXPECT(ReadBytes(Several, Image, Error) && HasGrey(Image, { 10, 20 }));
        RenameTag(Several, 279, 65000);
        TEST_EXPECT(!ReadBytes(Several, Image, Error) && Error.Contains(TEXT("strips aren't valid")));

        // One whose offset is past the end
        TArray<uint8> Past = One;
        Past[FindEntry(Past, 273) + 11] = 0x7F;
        TEST_EXPECT(!ReadBytes(Past, Image, Error) && Error.Contains(TEXT("strips aren't valid")));
    }

    TEST_SECTION(TEXT("A palette whose entries are all 255 or less holds 8-bit values"));
    {
        TArray<uint32> Map;
        for (uint32 Entry = 0; Entry < 12; ++Entry)
        {
            Map.Add(Entry * 23);
        }

        FTIFFImage Image;
        FString    Error;
        FTestPage  Page = MakePage(2, 1, 1, 3, { 0x70 });
        SetField(Page, MakeField(258, { 2 }));
        Page.Fields.Add(MakeField(320, Map));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ Page }), Image, Error) && HasPixel(Image, 0, 23, 23 * 5, 23 * 9, 255) && HasPixel(Image, 1, 23 * 3, 23 * 7, 23 * 11, 255));

        // One entry above makes them all 16-bit
        Map[0] = 256;
        SetField(Page, MakeField(320, Map));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ Page }), Image, Error) && HasPixel(Image, 0, 0, 0, 1, 255));
    }

    TEST_SECTION(TEXT("Strips and tiles too short for their size are refused before there's memory made for it, and the most each compression packs is read"));
    {
        FTIFFImage     Image;
        FString        Error;
        TArray<uint32> Bits;
        Bits.Reset(64, 64);

        FTestPage Tiled = MakePage(16, 16, 64, 1, { 1 });
        SetField(Tiled, MakeField(258, Bits));
        Tiled.Fields.Add(MakeField(322, { 65536 }, TYPE_LONG));
        Tiled.Fields.Add(MakeField(323, { 65536 }, TYPE_LONG));
        Tiled.Fields.Add(MakeField(339, { 3 }));
        for (const uint32 Compression : { 1u, 5u, 8u, 32773u })
        {
            SetField(Tiled, MakeField(259, { Compression }));
            TArray<uint8> Bytes = FTIFFWriter(false).Write({ Tiled });
            RenameTag(Bytes, 273, 324);
            RenameTag(Bytes, 279, 325);
            TEST_EXPECT(!ReadBytes(Bytes, Image, Error) && Error.Contains(TEXT("tile 0's 1 bytes")));
        }

        FTestPage Large = MakePage(32768, 32768, 64, 1, { 1 });
        SetField(Large, MakeField(258, Bits));
        Large.Fields.Add(MakeField(339, { 3 }));
        TEST_EXPECT(!ReadBytes(FTIFFWriter(false).Write({ Large }), Image, Error) && Error.Contains(TEXT("strip 0's 1 bytes")));

        // PackBits' runs of 128, and LZW's strings each one longer than the last
        TArray<uint8> Runs;
        for (int32 Row = 0; Row < 64; ++Row)
        {
            Runs.Append({ 0x81, 9 });
        }

        FTestPage Run = MakePage(128, 64, 1, 1, Runs);
        Run.Fields.Add(MakeField(259, { 32773 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ Run }), Image, Error) && HasPixel(Image, 0, 9, 9, 9, 255) && HasPixel(Image, 128 * 64 - 1, 9, 9, 9, 255));

        FTestPage Strings = MakePage(4096, 1024, 1, 1, EncodeRunLZW(4096 * 1024, 9));
        Strings.Fields.Add(MakeField(259, { 5 }));
        TEST_EXPECT(ReadBytes(FTIFFWriter(false).Write({ Strings }), Image, Error) && HasPixel(Image, 0, 9, 9, 9, 255) && HasPixel(Image, 4096 * 1024 - 1, 9, 9, 9, 255));
    }

    TEST_SECTION(TEXT("BigTIFF offsets and counts that wrap around 64 bits are refused"));
    {
        const auto Append = [](TArray<uint8>& Bytes, uint64 Value, int32 NumBytes)
        {
            for (int32 Byte = 0; Byte < NumBytes; ++Byte)
            {
                Bytes.Add(static_cast<uint8>(Value >> (8 * Byte)));
            }
        };

        const auto MakeHeader = [&Append](uint64 Directory)
        {
            TArray<uint8> Bytes = { 'I', 'I', 43, 0, 8, 0, 0, 0 };
            Append(Bytes, Directory, 8);
            return Bytes;
        };

        FTIFFImage Image;
        FString    Error;

        // 2^62 entries of 20 bytes, 0 modulo 2^64
        TArray<uint8> Entries = MakeHeader(16);
        Append(Entries, 1ull << 62, 8);
        Append(Entries, 0, 8);
        TEST_EXPECT(!ReadBytes(Entries, Image, Error) && Error.Contains(TEXT("runs past the end")));

        // A directory 8 bytes before the file
        TArray<uint8> Before = MakeHeader(0xFFFFFFFFFFFFFFF8ull);
        Append(Before, 0, 16);
        TEST_EXPECT(!ReadBytes(Before, Image, Error) && Error.Contains(TEXT("beyond the end")));

        // 131073 8-byte values a megabyte before the file, whose end wraps to its eighth byte
        TArray<uint8> Values = MakeHeader(16);
        Append(Values, 1, 8);
        Append(Values, 256, 2);
        Append(Values, 16, 2);
        Append(Values, 131073, 8);
        Append(Values, 0xFFFFFFFFFFF00000ull, 8);
        Append(Values, 0, 8);
        Values.Resize(140000);
        TEST_EXPECT(!ReadBytes(Values, Image, Error) && Error.Contains(TEXT("tag 256's values lie beyond")));
    }

    TEST_END();
}
