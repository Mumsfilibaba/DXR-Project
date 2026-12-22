#include "FormatsTests.h"

#include <Core/Math/Math.h>
#include <Core/Memory/Memory.h>
#include <FormatOpenEXR/OpenEXR.h>
#include <FormatRadiance/Radiance.h>

#include <cmath>

#include "TestCommon/TestMacros.h"

static constexpr int32 PictureWidth  = 23;
static constexpr int32 PictureHeight = 9;

// The test picture's texel at a position from the top left: mantissas of 128 or more, as Radiance normalises them, so none reads as an
// old-style run, and a stretch of each row the same, so the encoder makes runs
static void GetTexel(int32 X, int32 Y, uint8* OutTexel)
{
    const int32 Column = X >= 6 && X < 17 ? 6 : X;
    OutTexel[0] = static_cast<uint8>(128 + (Column * 7 + Y * 13) % 128);
    OutTexel[1] = static_cast<uint8>(128 + (Column * 11 + Y * 5 + 40) % 128);
    OutTexel[2] = static_cast<uint8>(128 + (Column * 3 + Y * 29 + 90) % 128);
    OutTexel[3] = static_cast<uint8>(120 + (Column + Y) % 20);
}

static void AppendText(TArray<uint8>& Out, const char* Text)
{
    while (*Text)
    {
        Out.Add(static_cast<uint8>(*Text++));
    }
}

// New-style: the 2, 2, length marker, then each component's runs of three or more and literals between them
static void AppendEncodedScanline(TArray<uint8>& Out, const TArray<uint8>& Texels)
{
    const int32 Length = Texels.Size() / 4;
    Out.Add(2);
    Out.Add(2);
    Out.Add(static_cast<uint8>(Length >> 8));
    Out.Add(static_cast<uint8>(Length & 255));
    for (int32 Component = 0; Component < 4; ++Component)
    {
        int32 X = 0;
        while (X < Length)
        {
            int32 Run = 1;
            while (X + Run < Length && Run < 127 && Texels[(X + Run) * 4 + Component] == Texels[X * 4 + Component])
            {
                ++Run;
            }

            if (Run >= 3)
            {
                Out.Add(static_cast<uint8>(128 + Run));
                Out.Add(Texels[X * 4 + Component]);
                X += Run;
                continue;
            }

            int32 Literal = 0;
            while (X + Literal < Length && Literal < 128)
            {
                const int32 At = X + Literal;
                if (At + 2 < Length && Texels[At * 4 + Component] == Texels[(At + 1) * 4 + Component] && Texels[At * 4 + Component] == Texels[(At + 2) * 4 + Component])
                {
                    break;
                }

                ++Literal;
            }

            Out.Add(static_cast<uint8>(Literal));
            for (int32 Index = 0; Index < Literal; ++Index)
            {
                Out.Add(Texels[(X + Index) * 4 + Component]);
            }

            X += Literal;
        }
    }
}

// Old-style: texels as they are, a texel repeating the one before it written as 1, 1, 1 and its count, 8 bits at a time
static void AppendFlatScanline(TArray<uint8>& Out, const TArray<uint8>& Texels)
{
    const int32 Length = Texels.Size() / 4;
    for (int32 X = 0; X < Length;)
    {
        for (int32 Component = 0; Component < 4; ++Component)
        {
            Out.Add(Texels[X * 4 + Component]);
        }

        int32 Repeats = 0;
        while (X + 1 + Repeats < Length && Memory::Memcmp(&Texels[(X + 1 + Repeats) * 4], &Texels[X * 4], 4) == 0)
        {
            ++Repeats;
        }

        X += 1 + Repeats;
        for (int32 Count = Repeats; Count > 0; Count >>= 8)
        {
            Out.Add(1);
            Out.Add(1);
            Out.Add(1);
            Out.Add(static_cast<uint8>(Count & 255));
        }
    }
}

// The picture, Width by Height, written in the order a resolution line gives, such as "+X 23 -Y 9"
static TArray<uint8> MakePicture(const char* Header, const char* Resolution, int32 Width, int32 Height, bool bFlat)
{
    TArray<uint8> File;
    AppendText(File, Header);
    AppendText(File, "\n");
    AppendText(File, Resolution);
    AppendText(File, "\n");

    const bool  bRows      = Resolution[1] == 'Y';
    const bool  bMajorUp   = Resolution[0] == '+';
    const char* Second     = Resolution + 3;
    while (*Second != '+' && *Second != '-')
    {
        ++Second;
    }

    const bool  bMinorUp   = Second[0] == '+';
    const int32 NumScans   = bRows ? Height : Width;
    const int32 ScanLength = bRows ? Width : Height;
    for (int32 Scan = 0; Scan < NumScans; ++Scan)
    {
        TArray<uint8> Texels;
        for (int32 Along = 0; Along < ScanLength; ++Along)
        {
            // +Y runs up, from the bottom row; +X runs right
            const int32 Major = bRows ? (bMajorUp ? Height - 1 - Scan : Scan) : (bMajorUp ? Scan : Width - 1 - Scan);
            const int32 Minor = bRows ? (bMinorUp ? Along : Width - 1 - Along) : (bMinorUp ? Height - 1 - Along : Along);
            uint8       Texel[4];
            GetTexel(bRows ? Minor : Major, bRows ? Major : Minor, Texel);
            for (uint8 Value : Texel)
            {
                Texels.Add(Value);
            }
        }

        if (bFlat)
        {
            AppendFlatScanline(File, Texels);
        }
        else
        {
            AppendEncodedScanline(File, Texels);
        }
    }

    return File;
}

static bool MatchesPicture(const FRadianceImage& Image, int32 Width, int32 Height)
{
    if (Image.Width != Width || Image.Height != Height || Image.Texels.Size() != Width * Height)
    {
        return false;
    }

    const uint8* Texels = reinterpret_cast<const uint8*>(Image.Texels.Data());
    for (int32 Y = 0; Y < Height; ++Y)
    {
        for (int32 X = 0; X < Width; ++X)
        {
            uint8 Expected[4];
            GetTexel(X, Y, Expected);
            if (Memory::Memcmp(Texels + (Y * Width + X) * 4, Expected, 4) != 0)
            {
                return false;
            }
        }
    }

    return true;
}

static bool ReadPicture(const TArray<uint8>& File, FRadianceImage& OutImage, FString& OutError)
{
    return Radiance::Read(File.Data(), static_cast<uint64>(File.Size()), true, OutImage, OutError);
}

// One texel's colours, read through GetRowColors from a one-texel picture with the given header lines
static FVector3 ReadOneTexel(const char* Header, uint8 First, uint8 Second, uint8 Third, uint8 Exponent)
{
    TArray<uint8> File;
    AppendText(File, Header);
    AppendText(File, "\n-Y 1 +X 1\n");
    File.Add(First);
    File.Add(Second);
    File.Add(Third);
    File.Add(Exponent);

    FRadianceImage Image;
    FString        Error;
    float          Colors[4] = { -1.0f, -1.0f, -1.0f, -1.0f };
    if (ReadPicture(File, Image, Error))
    {
        Radiance::GetRowColors(Image, 0, Colors);
    }

    return Colors[3] == 1.0f ? FVector3(Colors[0], Colors[1], Colors[2]) : FVector3(-1.0f, -1.0f, -1.0f);
}

// FVector3's == allows a threshold and takes NaN as equal; these don't
static bool IsNear(const FVector3& Value, const FVector3& Expected, float Tolerance)
{
    const float Values[]    = { Value.X, Value.Y, Value.Z };
    const float Expecteds[] = { Expected.X, Expected.Y, Expected.Z };
    for (int32 Index = 0; Index < 3; ++Index)
    {
        if (!std::isfinite(Values[Index]) || Math::Abs(Values[Index] - Expecteds[Index]) > Tolerance)
        {
            return false;
        }
    }

    return true;
}

static bool IsExactly(const FVector3& Value, const FVector3& Expected)
{
    return IsNear(Value, Expected, 0.0f);
}

static bool RefusesWith(const char* Text, const TArray<uint8>& Tail, const CHAR_T* Reason)
{
    TArray<uint8> File;
    AppendText(File, Text);
    File.Append(Tail);

    FRadianceImage Image;
    FString        Error;
    return !ReadPicture(File, Image, Error) && Error.Contains(Reason) && Image.Texels.IsEmpty();
}

bool Radiance_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("The magic: a #? line, as Radiance writes #?RADIANCE and other programs #?RGBE"));
    {
        const uint8 Radiance[] = { '#', '?', 'R', 'A' };
        const uint8 Png[]      = { 0x89, 'P', 'N', 'G' };
        const uint8 Bare[]     = { '#', '?', '\n', 'X' };
        TEST_EXPECT(Radiance::IsRadiance(Radiance, 4));
        TEST_EXPECT(!Radiance::IsRadiance(Png, 4) && !Radiance::IsRadiance(Bare, 4) && !Radiance::IsRadiance(Radiance, 2));
    }

    TEST_SECTION(TEXT("New-style run-length scanlines, runs and literals, read into place"));
    {
        FRadianceImage Image;
        FString        Error;
        const TArray<uint8> File = MakePicture("#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n", "-Y 9 +X 23", PictureWidth, PictureHeight, false);
        TEST_EXPECT(ReadPicture(File, Image, Error) && MatchesPicture(Image, PictureWidth, PictureHeight));
        TEST_EXPECT(!Image.bXYZ && Image.Exposure == 1.0f && Image.Primaries.IsEmpty());

        FRadianceImage Header;
        TEST_EXPECT(Radiance::Read(File.Data(), static_cast<uint64>(File.Size()), false, Header, Error) && Header.Width == PictureWidth && Header.Height == PictureHeight &&
                    Header.Texels.IsEmpty());
    }

    TEST_SECTION(TEXT("Every order a resolution line can give, new-style and flat, read to the same picture"));
    {
        const char* Orders[] = { "-Y 9 +X 23", "-Y 9 -X 23", "+Y 9 +X 23", "+Y 9 -X 23", "+X 23 -Y 9", "+X 23 +Y 9", "-X 23 -Y 9", "-X 23 +Y 9" };
        for (const char* Order : Orders)
        {
            for (bool bFlat : { false, true })
            {
                FRadianceImage Image;
                FString        Error;
                const bool     bRead = ReadPicture(MakePicture("#?RGBE\n", Order, PictureWidth, PictureHeight, bFlat), Image, Error);
                TEST_EXPECT(bRead && MatchesPicture(Image, PictureWidth, PictureHeight));
            }
        }
    }

    TEST_SECTION(TEXT("Flat scanlines: lengths below 8, a run marker's count shifted 8 bits for each marker after it, and CR LF header lines"));
    {
        FRadianceImage Image;
        FString        Error;
        TEST_EXPECT(ReadPicture(MakePicture("#?RADIANCE\r\nFORMAT=32-bit_rle_rgbe\r\n\r", "-Y 9 +X 6", 6, PictureHeight, true), Image, Error) && MatchesPicture(Image, 6, PictureHeight));

        // 300 repeats are a marker of 44 and one of 1, which counts 256
        TArray<uint8> File;
        AppendText(File, "#?RADIANCE\n\n-Y 1 +X 301\n");
        const uint8 Texel[]  = { 200, 150, 130, 140 };
        const uint8 Marker[] = { 1, 1, 1, 44, 1, 1, 1, 1 };
        File.Append(Texel, 4);
        File.Append(Marker, 8);
        TEST_EXPECT(ReadPicture(File, Image, Error) && Image.Width == 301);

        bool bRepeated = Image.Texels.Size() == 301;
        for (int32 X = 0; bRepeated && X < 301; ++X)
        {
            bRepeated = Memory::Memcmp(&Image.Texels[X], Texel, 4) == 0;
        }

        TEST_EXPECT(bRepeated);

        // A first texel of 2, 2 and a byte with its high bit set isn't a run-length marker, so the scanline is flat
        TArray<uint8> Marked;
        AppendText(Marked, "#?RADIANCE\n\n-Y 1 +X 8\n");
        const uint8 Texels[] = { 2, 2, 200, 130, 140, 150, 160, 131 };
        for (int32 Copy = 0; Copy < 4; ++Copy)
        {
            Marked.Append(Texels, 8);
        }

        TEST_EXPECT(ReadPicture(Marked, Image, Error) && Image.Width == 8 && Memory::Memcmp(Image.Texels.Data(), Marked.Data() + Marked.Size() - 32, 32) == 0);
    }

    TEST_SECTION(TEXT("Colours: each mantissa times two to its exponent less 136, as stb_image takes them; exponent 0 is black; alpha is 1"));
    {
        TEST_EXPECT(IsExactly(ReadOneTexel("#?RADIANCE\n", 128, 64, 255, 129), FVector3(1.0f, 0.5f, 1.9921875f)));
        TEST_EXPECT(IsExactly(ReadOneTexel("#?RADIANCE\n", 200, 100, 50, 0), FVector3(0.0f, 0.0f, 0.0f)));
        TEST_EXPECT(IsExactly(ReadOneTexel("#?RADIANCE\n", 255, 1, 2, 255), FVector3(255.0f, 1.0f, 2.0f) * 6.64613997892457936e35f));
    }

    TEST_SECTION(TEXT("EXPOSURE, COLORCORR and PIXASPECT multiply over their lines, and the colours keep them"));
    {
        TArray<uint8> File;
        AppendText(File, "#?RADIANCE\nEXPOSURE=2\nEXPOSURE= 1.5\nCOLORCORR= 1 2 3\nCOLORCORR=2 2 2\nPIXASPECT=0.5\n\n-Y 1 +X 1\n");
        const uint8 Texel[] = { 128, 128, 128, 129 };
        File.Append(Texel, 4);

        FRadianceImage Image;
        FString        Error;
        TEST_EXPECT(ReadPicture(File, Image, Error) && Image.Exposure == 3.0f && IsExactly(Image.ColorCorrection, FVector3(2.0f, 4.0f, 6.0f)) && Image.PixelAspect == 0.5f);
        TEST_EXPECT(IsExactly(ReadOneTexel("#?RADIANCE\nEXPOSURE=4\n", 128, 128, 128, 129), FVector3(1.0f, 1.0f, 1.0f)));
    }

    TEST_SECTION(TEXT("XYZE turns into RGB in Radiance's primaries, whose white is equal energy, so XYZ 1, 1, 1 is white"));
    {
        TEST_EXPECT(IsNear(ReadOneTexel("#?RADIANCE\nFORMAT=32-bit_rle_xyze\n", 128, 128, 128, 129), FVector3(1.0f, 1.0f, 1.0f), 1.0e-5f));

        // X alone becomes the first column of Radiance's own xyz2rgbmat in color.c
        const FVector3 FromX = ReadOneTexel("#?RADIANCE\nFORMAT=32-bit_rle_xyze\n", 128, 0, 0, 129);
        TEST_EXPECT(IsNear(FromX, FVector3(2.565f, -1.022f, 0.075f), 2.0e-3f));
    }

    TEST_SECTION(TEXT("PRIMARIES: Rec. 709's and Radiance's own are taken as they are, any others converted into Rec. 709's"));
    {
        TEST_EXPECT(IsExactly(ReadOneTexel("#?RADIANCE\nPRIMARIES= 0.640 0.330 0.290 0.600 0.150 0.060 0.333 0.333\n", 128, 64, 32, 129), FVector3(1.0f, 0.5f, 0.25f)));
        TEST_EXPECT(IsExactly(ReadOneTexel("#?RADIANCE\nPRIMARIES= 0.64 0.33 0.30 0.60 0.15 0.06 0.3127 0.3290\n", 128, 64, 32, 129), FVector3(1.0f, 0.5f, 0.25f)));

        // Photoshop and Blender write all zeros for none
        TEST_EXPECT(IsExactly(ReadOneTexel("#?RADIANCE\nGAMMA=1\nPRIMARIES=0 0 0 0 0 0 0 0\n", 128, 64, 32, 129), FVector3(1.0f, 0.5f, 0.25f)));

        // Rec. 2020's red in Rec. 709, as ITU-R BT.2087 gives it
        const FVector3 Red = ReadOneTexel("#?RADIANCE\nPRIMARIES= 0.708 0.292 0.170 0.797 0.131 0.046 0.3127 0.3290\n", 128, 0, 0, 129);
        TEST_EXPECT(IsNear(Red, FVector3(1.6605f, -0.1246f, -0.0182f), 2.0e-3f));
        TEST_EXPECT(IsNear(ReadOneTexel("#?RADIANCE\nPRIMARIES= 0.708 0.292 0.170 0.797 0.131 0.046 0.3127 0.3290\n", 128, 128, 128, 129), FVector3(1.0f, 1.0f, 1.0f), 1.0e-4f));
    }

    TEST_SECTION(TEXT("Refused by name: another format, a header without its end, a resolution line that isn't two axes, and damaged scanlines"));
    {
        const TArray<uint8> None;
        TEST_EXPECT(RefusesWith("#?RADIANCE\nFORMAT=32-bit_rle_xyzw\n\n-Y 1 +X 1\n", None, TEXT("32-bit_rle_xyzw")));
        TEST_EXPECT(RefusesWith("#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n", None, TEXT("doesn't end")));
        TEST_EXPECT(RefusesWith("#?RADIANCE\n\n-Y 2 -Y 3\n", None, TEXT("isn't two axes")));
        TEST_EXPECT(RefusesWith("#?RADIANCE\n\n-Y 0 +X 3\n", None, TEXT("0x3")) || RefusesWith("#?RADIANCE\n\n-Y 0 +X 3\n", None, TEXT("3x0")));

        // 2^30 + 4 texels a scanline, whose bytes would wrap to 16 in 32 bits
        TArray<uint8> Texels;
        Texels.Reset(64, uint8(1));
        TEST_EXPECT(RefusesWith("#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 8 -X 1073741828\n", Texels, TEXT("isn't a size")));

        const TArray<uint8> Short = { 2, 2, 0, 8, 136, 50 };
        TEST_EXPECT(RefusesWith("#?RADIANCE\n\n-Y 1 +X 8\n", Short, TEXT("ends inside a scanline")));

        const TArray<uint8> LongRun = { 2, 2, 0, 8, 137, 50 };
        TEST_EXPECT(RefusesWith("#?RADIANCE\n\n-Y 1 +X 8\n", LongRun, TEXT("past its scanline's end")));

        const TArray<uint8> WrongLength = { 2, 2, 0, 9 };
        TEST_EXPECT(RefusesWith("#?RADIANCE\n\n-Y 1 +X 8\n", WrongLength, TEXT("9 texels long rather than 8")));

        const TArray<uint8> FirstRepeats = { 1, 1, 1, 2 };
        TEST_EXPECT(RefusesWith("#?RADIANCE\n\n-Y 1 +X 3\n", FirstRepeats, TEXT("before the scanline starts")));

        const TArray<uint8> RepeatsPast = { 200, 200, 200, 130, 1, 1, 1, 5 };
        TEST_EXPECT(RefusesWith("#?RADIANCE\n\n-Y 1 +X 3\n", RepeatsPast, TEXT("past the scanline's end")));
    }

    TEST_END();
}
