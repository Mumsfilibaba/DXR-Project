#include "FormatsTests.h"

#include <Core/Compression/Inflate.h>
#include <Core/Filesystem/File.h>
#include <Core/Math/IntVector2.h>
#include <Core/Math/Math.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/CRC.h>
#include <Core/Platform/PlatformFile.h>
#include <Core/Templates/Utility/Swap.h>
#include <FormatPNG/PNG.h>

#include "TestCommon/TestMacros.h"

static void AppendBigEndian32(TArray<uint8>& Bytes, uint32 Value)
{
    Bytes.Append({ static_cast<uint8>(Value >> 24), static_cast<uint8>(Value >> 16), static_cast<uint8>(Value >> 8), static_cast<uint8>(Value) });
}

static void AppendChunk(TArray<uint8>& Bytes, const char* Type, const TArray<uint8>& Data)
{
    AppendBigEndian32(Bytes, static_cast<uint32>(Data.Size()));
    const int32 TypeAt = Bytes.Size();
    Bytes.Append(reinterpret_cast<const uint8*>(Type), 4);
    Bytes.Append(Data);
    AppendBigEndian32(Bytes, CRC32::Generate(Bytes.Data() + TypeAt, static_cast<uint64>(Data.Size()) + 4));
}

// A zlib stream of stored DEFLATE blocks, which needs no compressor
static TArray<uint8> MakeStoredZlib(const TArray<uint8>& Data)
{
    TArray<uint8> Stream = { 0x78, 0x01 };
    int32         Offset = 0;
    do
    {
        const int32 Length = Math::Min(Data.Size() - Offset, 65535);
        const bool  bFinal = Offset + Length >= Data.Size();
        Stream.Append({ static_cast<uint8>(bFinal ? 1 : 0), static_cast<uint8>(Length), static_cast<uint8>(Length >> 8), static_cast<uint8>(~Length), static_cast<uint8>(~Length >> 8) });
        Stream.Append(Data.Data() + Offset, Length);
        Offset += Length;
    } while (Offset < Data.Size());

    AppendBigEndian32(Stream, Inflate::Adler32(Data.Data(), static_cast<uint64>(Data.Size())));
    return Stream;
}

static TArray<uint8> MakeHeader(uint32 Width, uint32 Height, uint8 Depth, uint8 ColorType, uint8 Interlace = 0)
{
    TArray<uint8> Header;
    AppendBigEndian32(Header, Width);
    AppendBigEndian32(Header, Height);
    Header.Append({ Depth, ColorType, 0, 0, Interlace });
    return Header;
}

struct FExtraChunk
{
    const char*   Type;
    TArray<uint8> Data;
};

// A PNG of its header, the chunks given, then its rows (each with its filter byte) as one IDAT
static TArray<uint8> MakePNG(const TArray<uint8>& Header, const TArray<FExtraChunk>& Chunks, const TArray<uint8>& Rows)
{
    TArray<uint8> Bytes = { 137, 80, 78, 71, 13, 10, 26, 10 };
    AppendChunk(Bytes, "IHDR", Header);
    for (const FExtraChunk& Chunk : Chunks)
    {
        AppendChunk(Bytes, Chunk.Type, Chunk.Data);
    }

    AppendChunk(Bytes, "IDAT", MakeStoredZlib(Rows));
    AppendChunk(Bytes, "IEND", {});
    return Bytes;
}

static bool ReadPNG(const TArray<uint8>& Bytes, FPNGImage& OutImage, FString& OutError)
{
    return PNG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, OutImage, OutError);
}

static bool RefusesWith(const TArray<uint8>& Bytes, const CHAR_T* Expected)
{
    FPNGImage Image;
    FString   Error;
    return !ReadPNG(Bytes, Image, Error) && Error.Contains(Expected);
}

static uint8 Paeth(int32 Left, int32 Up, int32 UpLeft)
{
    const int32 Estimate = Left + Up - UpLeft;
    const int32 ToLeft   = Math::Abs(Estimate - Left);
    const int32 ToUp     = Math::Abs(Estimate - Up);
    const int32 ToCorner = Math::Abs(Estimate - UpLeft);
    return static_cast<uint8>(ToLeft <= ToUp && ToLeft <= ToCorner ? Left : (ToUp <= ToCorner ? Up : UpLeft));
}

// A row filtered as an encoder would, against the row above it
static void AppendFiltered(TArray<uint8>& Rows, uint8 Filter, const uint8* Row, const uint8* Above, int32 RowBytes, int32 PixelBytes)
{
    Rows.Add(Filter);
    for (int32 Index = 0; Index < RowBytes; ++Index)
    {
        const int32 Left   = Index >= PixelBytes ? Row[Index - PixelBytes] : 0;
        const int32 Up     = Above[Index];
        const int32 UpLeft = Index >= PixelBytes ? Above[Index - PixelBytes] : 0;
        int32       Predicted = 0;
        switch (Filter)
        {
            case 1: Predicted = Left; break;
            case 2: Predicted = Up; break;
            case 3: Predicted = (Left + Up) / 2; break;
            case 4: Predicted = Paeth(Left, Up, UpLeft); break;
        }

        Rows.Add(static_cast<uint8>(Row[Index] - Predicted));
    }
}

// Adam7's seven passes as the PNG specification lays them out: where each starts in a block of 8 by 8, and how far apart its pixels are
static constexpr int32 INTERLACE_PASSES[7][4] =
{
    // StartX, StartY, StepX, StepY
    { 0, 0, 8, 8 },
    { 4, 0, 8, 8 },
    { 0, 4, 4, 8 },
    { 2, 0, 4, 4 },
    { 0, 2, 2, 4 },
    { 1, 0, 2, 2 },
    { 0, 1, 1, 2 },
};

// The rows of an 8-bit grey image interlaced with Adam7, every row of every pass unfiltered; a pass with no pixels has no rows
static TArray<uint8> MakeInterlacedRows(const TArray<uint8>& Pixels, int32 Width, int32 Height)
{
    TArray<uint8> Rows;
    for (const int32* Pass : INTERLACE_PASSES)
    {
        if (Pass[0] >= Width || Pass[1] >= Height)
        {
            continue;
        }

        for (int32 Y = Pass[1]; Y < Height; Y += Pass[3])
        {
            Rows.Add(0);
            for (int32 X = Pass[0]; X < Width; X += Pass[2])
            {
                Rows.Add(Pixels[Y * Width + X]);
            }
        }
    }

    return Rows;
}

// An image of any format with a bit of everything a filter and a match search meet: flat rows, a gradient, noise and a repeated tile
static TArray<uint8> MakeWritePixels(EImageFormat Format, int32 Width, int32 Height, int64 RowPitch)
{
    const FImageView Layout(nullptr, Width, Height, Format);
    const int32      SampleBytes = Layout.GetBytesPerChannel();
    TArray<uint8>    Pixels;
    Pixels.Reset(static_cast<int32>(RowPitch * Height), uint8(0xCD));
    uint32 Noise = 12345;
    for (int32 Y = 0; Y < Height; ++Y)
    {
        for (int32 Sample = 0; Sample < Width * Layout.GetNumChannels(); ++Sample)
        {
            Noise = Noise * 1664525u + 1013904223u;
            uint32 Value = 0x4321u;
            switch ((Y / 4) % 4)
            {
                case 1: Value = static_cast<uint32>(Sample * 257 + Y * 771); break;
                case 2: Value = Noise >> 16; break;
                case 3: Value = static_cast<uint32>(((Sample % 24) * 1103 + (Y % 4) * 7919) & 0xFFFF); break;
            }

            const uint16 Deep  = static_cast<uint16>(Value);
            uint8* const Bytes = &Pixels[static_cast<int32>(Y * RowPitch + int64(Sample) * SampleBytes)];
            if (SampleBytes == 2)
            {
                Memory::Memcpy(Bytes, &Deep, sizeof(Deep));
            }
            else
            {
                *Bytes = static_cast<uint8>(Value >> 8);
            }
        }
    }

    return Pixels;
}

// Whether what was read back is what was written, as RGBA with the channels the format has
static bool IsWritten(const FImageView& Image, const FPNGImage& Read)
{
    static constexpr EPNGColorType ColorTypes[4] = { EPNGColorType::Grey, EPNGColorType::GreyAlpha, EPNGColorType::RGB, EPNGColorType::RGBA };
    const int32 NumChannels = Image.GetNumChannels();
    const bool  bDeep       = Image.GetBytesPerChannel() == 2;
    const int64 NumSamples  = int64(Image.Width) * Image.Height * 4;
    if (Read.Width != Image.Width || Read.Height != Image.Height || Read.NumChannels != NumChannels || Read.ColorType != ColorTypes[NumChannels - 1] ||
        Read.BitDepth != (bDeep ? 16 : 8) || Read.bInterlaced || Read.Pixels.Size() != (bDeep ? 0 : NumSamples) || Read.Samples.Size() != (bDeep ? NumSamples : 0))
    {
        return false;
    }

    for (int32 Y = 0; Y < Image.Height; ++Y)
    {
        for (int32 X = 0; X < Image.Width; ++X)
        {
            uint32 Stored[4] = { 0, 0, 0, bDeep ? 0xFFFFu : 0xFFu };
            for (int32 Channel = 0; Channel < NumChannels; ++Channel)
            {
                const uint8* Bytes = Image.GetRow(Y) + (int64(X) * NumChannels + Channel) * Image.GetBytesPerChannel();
                uint16       Deep  = 0;
                Memory::Memcpy(&Deep, Bytes, bDeep ? 2 : 1);
                Stored[Channel] = Deep;
            }

            const bool   bBlueFirst = Image.Format == EImageFormat::B8G8R8A8;
            const uint32 Red        = Stored[bBlueFirst ? 2 : 0];
            const uint32 Expected[4] =
            {
                Red,
                NumChannels < 3 ? Red : Stored[1],
                NumChannels < 3 ? Red : Stored[bBlueFirst ? 0 : 2],
                NumChannels == 2 ? Stored[1] : Stored[3],
            };

            for (int32 Channel = 0; Channel < 4; ++Channel)
            {
                const int64 Index = (int64(Y) * Image.Width + X) * 4 + Channel;
                if ((bDeep ? uint32(Read.Samples[Index]) : uint32(Read.Pixels[Index])) != Expected[Channel])
                {
                    return false;
                }
            }
        }
    }

    return true;
}

bool PNG_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Every filter undone: an RGB image of five rows, each row filtered its own way against the one above"));
    {
        static constexpr int32 Width = 7;
        uint8 Pixels[5][Width * 3];
        for (int32 Y = 0; Y < 5; ++Y)
        {
            for (int32 Index = 0; Index < Width * 3; ++Index)
            {
                Pixels[Y][Index] = static_cast<uint8>(Index * 37 + Y * 91 + (Index * Index) % 13);
            }
        }

        TArray<uint8> Rows;
        const uint8   Zero[Width * 3] = {};
        for (int32 Y = 0; Y < 5; ++Y)
        {
            AppendFiltered(Rows, static_cast<uint8>(Y), Pixels[Y], Y > 0 ? Pixels[Y - 1] : Zero, Width * 3, 3);
        }

        FPNGImage Image;
        FString   Error;
        TEST_EXPECT(ReadPNG(MakePNG(MakeHeader(Width, 5, 8, 2), {}, Rows), Image, Error) && Image.Width == Width && Image.Height == 5 && Image.NumChannels == 3);

        bool bMatches = Image.Pixels.Size() == Width * 5 * 4;
        for (int32 Y = 0; bMatches && Y < 5; ++Y)
        {
            for (int32 X = 0; bMatches && X < Width; ++X)
            {
                const uint8* Out = &Image.Pixels[(Y * Width + X) * 4];
                bMatches = Out[0] == Pixels[Y][X * 3] && Out[1] == Pixels[Y][X * 3 + 1] && Out[2] == Pixels[Y][X * 3 + 2] && Out[3] == 255;
            }
        }

        TEST_EXPECT(bMatches);
    }

    TEST_SECTION(TEXT("Paeth breaks its ties as the specification orders them: left before the corner, and above before the corner"));
    {
        // Rows 0 and 1 tie the left pixel with the corner (left 80, above 110, corner 100), rows 2 and 3 the pixel above (left 110, above 80, corner 100)
        const uint8 Pixels[4][2] = { { 100, 110 }, { 80, 37 }, { 100, 80 }, { 110, 201 } };
        TArray<uint8> Rows;
        const uint8   Zero[2] = {};
        for (int32 Y = 0; Y < 4; ++Y)
        {
            AppendFiltered(Rows, 4, Pixels[Y], Y > 0 ? Pixels[Y - 1] : Zero, 2, 1);
        }

        TEST_EXPECT(Paeth(80, 110, 100) == 80 && Paeth(110, 80, 100) == 80);

        FPNGImage Image;
        FString   Error;
        TEST_EXPECT(ReadPNG(MakePNG(MakeHeader(2, 4, 8, 0), {}, Rows), Image, Error) && Image.Pixels.Size() == 2 * 4 * 4);
        TEST_EXPECT(Image.Pixels.Size() == 32 && Image.Pixels[(1 * 2 + 1) * 4] == 37 && Image.Pixels[(3 * 2 + 1) * 4] == 201);
    }

    TEST_SECTION(TEXT("Adam7 interlacing: images of 1 by 1 to 11 by 10, so passes left empty are skipped, each pixel back where it belongs"));
    {
        bool bMatches = true;
        for (int32 Height = 1; Height <= 10; ++Height)
        {
            for (int32 Width = 1; Width <= 11; ++Width)
            {
                TArray<uint8> Pixels;
                for (int32 Index = 0; Index < Width * Height; ++Index)
                {
                    Pixels.Add(static_cast<uint8>(Index * 7 + 3));
                }

                FPNGImage Image;
                FString   Error;
                const bool bRead = ReadPNG(MakePNG(MakeHeader(Width, Height, 8, 0, 1), {}, MakeInterlacedRows(Pixels, Width, Height)), Image, Error);
                bMatches = bMatches && bRead && Image.bInterlaced && Image.Pixels.Size() == Width * Height * 4;
                for (int32 Index = 0; bMatches && Index < Width * Height; ++Index)
                {
                    bMatches = Image.Pixels[Index * 4] == Pixels[Index] && Image.Pixels[Index * 4 + 3] == 255;
                }
            }
        }

        TEST_EXPECT(bMatches);
    }

    TEST_SECTION(TEXT("16-bit samples are kept whole, and an RGB key colour in tRNS makes its pixels transparent"));
    {
        const TArray<uint8> Rows = { 0, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xFF, 0xFF, 0x00, 0x01, 0x80, 0x00 };
        const TArray<uint8> Key  = { 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC };
        FPNGImage Image;
        FString   Error;
        TEST_EXPECT(ReadPNG(MakePNG(MakeHeader(2, 1, 16, 2), { { "tRNS", Key } }, Rows), Image, Error) && Image.Pixels.IsEmpty() && Image.Samples.Size() == 8);
        TEST_EXPECT(Image.Samples.Size() == 8 && Image.Samples[0] == 0x1234 && Image.Samples[1] == 0x5678 && Image.Samples[2] == 0x9ABC && Image.Samples[3] == 0);
        TEST_EXPECT(Image.Samples.Size() == 8 && Image.Samples[4] == 0xFFFF && Image.Samples[5] == 0x0001 && Image.Samples[6] == 0x8000 && Image.Samples[7] == 0xFFFF);
        TEST_EXPECT(Image.NumChannels == 3);
    }

    TEST_SECTION(TEXT("Grey of fewer bits is scaled to 8, a grey key is transparent, and channels are counted as stb_image counts them"));
    {
        // Four 2-bit samples, 0 to 3, the key being 2
        FPNGImage Image;
        FString   Error;
        TEST_EXPECT(ReadPNG(MakePNG(MakeHeader(4, 1, 2, 0), { { "tRNS", { 0, 2 } } }, { 0, 0x1B }), Image, Error) && Image.Pixels.Size() == 16);
        TEST_EXPECT(Image.Pixels.Size() == 16 && Image.Pixels[0] == 0 && Image.Pixels[4] == 85 && Image.Pixels[8] == 170 && Image.Pixels[12] == 255);
        TEST_EXPECT(Image.Pixels.Size() == 16 && Image.Pixels[3] == 255 && Image.Pixels[7] == 255 && Image.Pixels[11] == 0 && Image.Pixels[15] == 255);
        TEST_EXPECT(Image.NumChannels == 1);

        // A palette with and without transparency for its entries
        const TArray<uint8> Palette = { 255, 0, 0, 0, 255, 0 };
        TEST_EXPECT(ReadPNG(MakePNG(MakeHeader(2, 1, 8, 3), { { "PLTE", Palette } }, { 0, 1, 0 }), Image, Error) && Image.NumChannels == 3);
        TEST_EXPECT(Image.Pixels.Size() == 8 && Image.Pixels[0] == 0 && Image.Pixels[1] == 255 && Image.Pixels[4] == 255 && Image.Pixels[7] == 255);
        TEST_EXPECT(ReadPNG(MakePNG(MakeHeader(2, 1, 8, 3), { { "PLTE", Palette }, { "tRNS", { 128 } } }, { 0, 1, 0 }), Image, Error) && Image.NumChannels == 4);
        TEST_EXPECT(Image.Pixels.Size() == 8 && Image.Pixels[3] == 255 && Image.Pixels[7] == 128);

        TEST_EXPECT(ReadPNG(MakePNG(MakeHeader(1, 1, 8, 4), {}, { 0, 200, 100 }), Image, Error) && Image.NumChannels == 2 && Image.Pixels.Size() == 4 && Image.Pixels[2] == 200 && Image.Pixels[3] == 100);

        // Only the header and what comes before the image data, without decoding
        const TArray<uint8> Bytes = MakePNG(MakeHeader(4, 1, 2, 0), { { "tRNS", { 0, 2 } } }, { 0, 0x1B });
        TEST_EXPECT(PNG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, Image, Error) && Image.Width == 4 && Image.BitDepth == 2 && Image.Pixels.IsEmpty());
    }

    TEST_SECTION(TEXT("Only a tRNS key's low bits count, as the specification has it"));
    {
        FPNGImage Image;
        FString   Error;
        TEST_EXPECT(ReadPNG(MakePNG(MakeHeader(2, 1, 8, 0), { { "tRNS", { 0xFF, 7 } } }, { 0, 7, 8 }), Image, Error) && Image.Pixels.Size() == 8 && Image.Pixels[3] == 0 && Image.Pixels[7] == 255);
        TEST_EXPECT(ReadPNG(MakePNG(MakeHeader(1, 1, 8, 2), { { "tRNS", { 0xFF, 7, 1, 8, 2, 9 } } }, { 0, 7, 8, 9 }), Image, Error) && Image.Pixels.Size() == 4 && Image.Pixels[3] == 0);
    }

    TEST_SECTION(TEXT("cICP's code points are kept, and an ICC profile that doesn't inflate is warned of"));
    {
        FPNGImage Image;
        FString   Error;
        TEST_EXPECT(ReadPNG(MakePNG(MakeHeader(1, 1, 8, 0), { { "cICP", { 9, 16, 0, 1 } } }, { 0, 7 }), Image, Error) && Image.CodingPoints.HasValue() && Image.Warnings.IsEmpty());
        const FPNGCodingPoints Points = Image.CodingPoints.HasValue() ? Image.CodingPoints.GetValue() : FPNGCodingPoints();
        TEST_EXPECT(Points.Primaries == 9 && Points.Transfer == 16 && Points.Matrix == 0 && Points.bFullRange);

        TEST_EXPECT(ReadPNG(MakePNG(MakeHeader(1, 1, 8, 0), { { "iCCP", { 'a', 0, 0, 1, 2, 3 } } }, { 0, 7 }), Image, Error) && !Image.CodingPoints.HasValue());
        TEST_EXPECT(Image.ICCProfile.IsEmpty() && Image.Warnings.Size() == 1 && Image.Warnings[0].Contains(TEXT("ICC profile doesn't inflate")));
    }

    TEST_SECTION(TEXT("The colour and metadata chunks are kept: gAMA, cHRM, sRGB, iCCP's name and inflated profile, eXIf, and acTL"));
    {
        TArray<uint8> Gamma;
        AppendBigEndian32(Gamma, 45455);
        TArray<uint8> Chromaticities;
        for (uint32 Value : { 31270u, 32900u, 64000u, 33000u, 30000u, 60000u, 15000u, 6000u })
        {
            AppendBigEndian32(Chromaticities, Value);
        }

        TArray<uint8> Profile = { 'S', 'c', 'a', 'n', 'n', 'e', 'r', 0, 0 };
        Profile.Append(MakeStoredZlib({ 1, 2, 3, 4, 5 }));
        const TArray<uint8> Animation = { 0, 0, 0, 2, 0, 0, 0, 0 };

        FPNGImage Image;
        FString   Error;
        TEST_EXPECT(ReadPNG(MakePNG(MakeHeader(1, 1, 8, 0), { { "gAMA", Gamma }, { "cHRM", Chromaticities }, { "sRGB", { 1 } }, { "iCCP", Profile }, { "eXIf", { 'M', 'M', 0, 42 } }, { "acTL", Animation } }, { 0, 7 }), Image, Error));
        TEST_EXPECT(Image.Gamma.HasValue() && Math::Abs(Image.Gamma.GetValue() - 0.45455f) < 1.0e-6f);
        TEST_EXPECT(Image.Chromaticities.HasValue() && Image.Chromaticities.GetValue().Red.X == 0.64f && Image.Chromaticities.GetValue().Blue.Y == 0.06f);
        TEST_EXPECT(Image.SRGBIntent.HasValue() && Image.SRGBIntent.GetValue() == 1 && Image.bAnimated);
        TEST_EXPECT(Image.ICCProfileName == TEXT("Scanner") && Image.ICCProfile == TArray<uint8>({ 1, 2, 3, 4, 5 }) && Image.Exif.Size() == 4);
    }

    TEST_SECTION(TEXT("Written and read back exactly: every format, from a single pixel up, with packed rows and padded ones"));
    {
        for (const EImageFormat Format : { EImageFormat::R8, EImageFormat::R8G8, EImageFormat::R8G8B8, EImageFormat::R8G8B8A8, EImageFormat::B8G8R8A8,
                                           EImageFormat::R16, EImageFormat::R16G16, EImageFormat::R16G16B16, EImageFormat::R16G16B16A16 })
        {
            for (const FIntVector2& Size : { FIntVector2(1, 1), FIntVector2(1, 9), FIntVector2(13, 1), FIntVector2(37, 21), FIntVector2(300, 130) })
            {
                for (const int64 Padding : { 0, 12 })
                {
                    const int64         RowPitch = FImageView(nullptr, Size.X, Size.Y, Format).GetRowBytes() + Padding;
                    const TArray<uint8> Pixels   = MakeWritePixels(Format, Size.X, Size.Y, RowPitch);
                    const FImageView    Image(Pixels.Data(), Size.X, Size.Y, Format, Padding > 0 ? RowPitch : 0);
                    TArray64<uint8>     Bytes;
                    FPNGImage           Read;
                    FString             Error;
                    TEST_EXPECT(PNG::Write(Image, Bytes, Error) && PNG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, Read, Error) && IsWritten(Image, Read));
                    TEST_EXPECT(!Read.Gamma.HasValue() && !Read.SRGBIntent.HasValue() && Read.ICCProfile.IsEmpty());
                }
            }
        }
    }

    TEST_SECTION(TEXT("Written colour chunks read back, each only when asked for, and what a PNG can't say is refused"));
    {
        const uint8     Pixels[4] = { 10, 20, 30, 40 };
        const FImageView Image(Pixels, 1, 1);
        TArray64<uint8> Bytes;
        FPNGImage       Read;
        FString         Error;

        FPNGWriteOptions Curve;
        Curve.Gamma      = 0.45455f;
        Curve.SRGBIntent = uint8(1);
        TEST_EXPECT(PNG::Write(Image, Bytes, Error, Curve) && PNG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, Read, Error));
        TEST_EXPECT(Read.Gamma.HasValue() && Math::Abs(Read.Gamma.GetValue() - 0.45455f) < 1.0e-6f && Read.SRGBIntent.HasValue() && Read.SRGBIntent.GetValue() == 1);

        FPNGWriteOptions Profile;
        Profile.ICCProfileName = TEXT("Scanner of ours");
        for (int32 Index = 0; Index < 3000; ++Index)
        {
            Profile.ICCProfile.Add(static_cast<uint8>((Index * Index) >> 5));
        }

        TEST_EXPECT(PNG::Write(Image, Bytes, Error, Profile) && PNG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, Read, Error));
        TEST_EXPECT(Read.ICCProfileName == Profile.ICCProfileName && Read.ICCProfile == Profile.ICCProfile && !Read.Gamma.HasValue() && !Read.SRGBIntent.HasValue());

        FPNGWriteOptions Both = Profile;
        Both.SRGBIntent = uint8(0);
        FPNGWriteOptions Intent;
        Intent.SRGBIntent = uint8(4);
        TEST_EXPECT(!PNG::Write(Image, Bytes, Error, Both) && Error.Contains(TEXT("beside an ICC profile")) && Bytes.IsEmpty());
        TEST_EXPECT(!PNG::Write(Image, Bytes, Error, Intent) && Error.Contains(TEXT("0 to 3")));

        FString Longest;
        for (int32 Index = 0; Index < 79; ++Index)
        {
            Longest.Append('n');
        }

        for (const FString& Name : { FString(), FString(TEXT("two\nlines")), Longest + TEXT("n") })
        {
            FPNGWriteOptions Named = Profile;
            Named.ICCProfileName = Name;
            TEST_EXPECT(!PNG::Write(Image, Bytes, Error, Named) && Error.Contains(TEXT("79 printable")));
        }

        Profile.ICCProfileName = Longest;
        TEST_EXPECT(PNG::Write(Image, Bytes, Error, Profile) && PNG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, Read, Error) && Read.ICCProfileName == Longest);

        TEST_EXPECT(!PNG::Write(FImageView(nullptr, 4, 4), Bytes, Error) && !PNG::Write(FImageView(Pixels, 0, 1), Bytes, Error));
        TEST_EXPECT(!PNG::Write(FImageView(Pixels, 4, 1, EImageFormat::R8G8B8A8, 15), Bytes, Error) && Error.Contains(TEXT("rows of 15 bytes")));
    }

    TEST_SECTION(TEXT("A row takes no filter unless one is smaller, and Sub rather than Up where they're the same"));
    {
        // The first row is its own difference from nothing above it, and the second is 3 off from the left once and from above once
        const uint8     Pixels[4] = { 0, 3, 3, 3 };
        TArray64<uint8> Bytes;
        TArray64<uint8> Rows;
        FString         Error;
        Rows.Resize(6);
        TEST_EXPECT(PNG::Write(FImageView(Pixels, 2, 2, EImageFormat::R8), Bytes, Error) && Bytes.Size() > 57);

        // The only IDAT follows the signature and IHDR, and the CRC of it and IEND come after
        TEST_EXPECT(Inflate::DecompressZlib(Bytes.Data() + 41, static_cast<uint64>(Bytes.Size() - 57), Rows.Data(), 6));
        TEST_EXPECT(Rows == TArray64<uint8>({ 0, 0, 3, 1, 3, 0 }));
    }

    TEST_SECTION(TEXT("Blue first is swapped from the first row on"));
    {
        const uint8     Pixels[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
        TArray64<uint8> Bytes;
        FPNGImage       Read;
        FString         Error;
        TEST_EXPECT(PNG::Write(FImageView(Pixels, 1, 2, EImageFormat::B8G8R8A8), Bytes, Error) && PNG::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, Read, Error));
        TEST_EXPECT(Read.Pixels == TArray64<uint8>({ 3, 2, 1, 4, 7, 6, 5, 8 }));
    }

    TEST_SECTION(TEXT("The bytes written are the ones FPngWriter wrote, so what was saved before compares equal"));
    {
        const TArray<uint8> Pixels = MakeWritePixels(EImageFormat::R8G8B8A8, 300, 130, 1200);
        TArray64<uint8>     Bytes;
        TArray64<uint8>     Swapped;
        FString             Error;
        TEST_EXPECT(PNG::Write(FImageView(Pixels.Data(), 300, 130), Bytes, Error) && Bytes.Size() == 41895);
        TEST_EXPECT(CRC32::Generate(Bytes.Data(), static_cast<uint64>(Bytes.Size())) == 0x969EF129u);

        // The same image stored blue first is the same file
        TArray<uint8> BlueFirst = Pixels;
        for (int32 Index = 0; Index < BlueFirst.Size(); Index += 4)
        {
            ::Swap(BlueFirst[Index], BlueFirst[Index + 2]);
        }

        TEST_EXPECT(PNG::Write(FImageView(BlueFirst.Data(), 300, 130, EImageFormat::B8G8R8A8), Swapped, Error) && Swapped == Bytes);
    }

    TEST_SECTION(TEXT("WriteFile writes the same bytes to a file in directories it makes, and says when it can't"));
    {
        const FString    Folder(TEXT("PNGTests.Written"));
        const FString    Filename  = Folder + TEXT("/a/image.png");
        const uint8      Pixels[4] = { 1, 2, 3, 4 };
        const FImageView Image(Pixels, 1, 1);
        TArray64<uint8>  Bytes;
        TArray64<uint8>  Read;
        FString          Error;
        TEST_EXPECT(PNG::Write(Image, Bytes, Error) && PNG::WriteFile(Filename, Image, Error));
        {
            TFileRef<IPlatformFile> Written = FPlatformFile::OpenForRead(Filename);
            TEST_EXPECT(Written && File::ReadFile(Written.Get(), Read) && Read == Bytes);
        }

        TEST_EXPECT(!PNG::WriteFile(Folder + TEXT("/a"), Image, Error) && Error.Contains(TEXT("couldn't be written")));
        TEST_EXPECT(File::DeleteDirectoryTree(Folder));
    }

    TEST_SECTION(TEXT("Refused by name: a chunk failing its CRC, an unknown critical chunk, CgBI, a filter PNG doesn't have, image data split by another chunk or missing, and too little of it; an unknown ancillary chunk is passed over"));
    {
        const TArray<uint8> Header = MakeHeader(1, 1, 8, 0);
        TArray<uint8>       Damaged = MakePNG(Header, {}, { 0, 7 });
        Damaged[Damaged.Size() - 16] ^= 0xFF;
        TEST_EXPECT(RefusesWith(Damaged, TEXT("IDAT chunk fails its CRC")));
        TEST_EXPECT(RefusesWith(MakePNG(Header, { { "ZZZZ", { 1 } } }, { 0, 7 }), TEXT("critical ZZZZ chunk")));

        FPNGImage Image;
        FString   Error;
        TEST_EXPECT(ReadPNG(MakePNG(Header, { { "zzZz", { 1 } } }, { 0, 7 }), Image, Error) && Image.Pixels.Size() == 4 && Image.Pixels[0] == 7);
        TEST_EXPECT(RefusesWith(MakePNG(Header, {}, { 5, 7 }), TEXT("filter 5")));
        TEST_EXPECT(RefusesWith(MakePNG(Header, {}, { 0 }), TEXT("doesn't inflate")));

        TArray<uint8> Apple = { 137, 80, 78, 71, 13, 10, 26, 10 };
        AppendChunk(Apple, "CgBI", { 0, 0, 0, 0 });
        AppendChunk(Apple, "IHDR", Header);
        TEST_EXPECT(RefusesWith(Apple, TEXT("CgBI")));

        TArray<uint8> Split = { 137, 80, 78, 71, 13, 10, 26, 10 };
        AppendChunk(Split, "IHDR", Header);
        const TArray<uint8> Stream = MakeStoredZlib({ 0, 7 });
        AppendChunk(Split, "IDAT", TArray<uint8>(Stream.Data(), 4));
        AppendChunk(Split, "tEXt", { 'a', 0, 'b' });
        AppendChunk(Split, "IDAT", TArray<uint8>(Stream.Data() + 4, Stream.Size() - 4));
        AppendChunk(Split, "IEND", {});
        TEST_EXPECT(RefusesWith(Split, TEXT("aren't one after another")));

        TArray<uint8> Empty = { 137, 80, 78, 71, 13, 10, 26, 10 };
        AppendChunk(Empty, "IHDR", Header);
        AppendChunk(Empty, "IEND", {});
        TEST_EXPECT(RefusesWith(Empty, TEXT("no image data")));
        TEST_EXPECT(RefusesWith(MakePNG(MakeHeader(1, 1, 3, 0), {}, { 0, 7 }), TEXT("colour type 0 at 3 bits")));
        TEST_EXPECT(RefusesWith(MakePNG(MakeHeader(2147483647, 2147483647, 8, 0), {}, { 0, 7 }), TEXT("isn't a size")));
        TEST_EXPECT(RefusesWith(MakePNG(MakeHeader(60000, 60000, 16, 6), {}, { 0, 7 }), TEXT("doesn't inflate")));
    }

    TEST_END();
}
