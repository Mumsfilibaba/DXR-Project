#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Math/Math.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatPSD/PSD.h>

#include "TestCommon/TestMacros.h"

static FString GetPSDFixturePath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/PSD/") + Name;
}

static bool ReadPSDFixture(const FString& Name, TArray64<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(GetPSDFixturePath(Name));
    return Handle && File::ReadFile(Handle.Get(), OutBytes);
}

static bool ReadPSD(const TArray64<uint8>& Bytes, FPSDImage& OutImage, FString& OutError, bool bDecode = true, int32 LayerIndex = -1)
{
    return PSD::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), bDecode, OutImage, OutError, LayerIndex);
}

// The decode as write_psd_fixtures.py takes its bytes: RGBA bytes, 16-bit samples or floats, little-endian as they're held
static const uint8* GetDecodeBytes(const FPSDImage& Image, uint64& OutSize)
{
    if (!Image.Colors.IsEmpty())
    {
        OutSize = static_cast<uint64>(Image.Colors.Size()) * sizeof(float);
        return reinterpret_cast<const uint8*>(Image.Colors.Data());
    }

    if (!Image.Samples.IsEmpty())
    {
        OutSize = static_cast<uint64>(Image.Samples.Size()) * sizeof(uint16);
        return reinterpret_cast<const uint8*>(Image.Samples.Data());
    }

    OutSize = static_cast<uint64>(Image.Pixels.Size());
    return Image.Pixels.Data();
}

static void AppendBigEndian(TArray64<uint8>& Bytes, uint64 Value, int32 Size)
{
    for (int32 Index = Size - 1; Index >= 0; --Index)
    {
        Bytes.Add(static_cast<uint8>(Value >> (Index * 8)));
    }
}

// A raw 2 x 1 document: its header, empty colour mode data (or Palette), the resources given, an empty layer section, then Rest
static TArray64<uint8> MakePSD(uint16 Version, uint16 Channels, uint16 Depth, uint16 Mode, const TArray<uint8>& Resources, const TArray<uint8>& Rest, uint32 ModeData = 0)
{
    TArray64<uint8> Bytes = { '8', 'B', 'P', 'S' };
    AppendBigEndian(Bytes, Version, 2);
    AppendBigEndian(Bytes, 0, 6);
    AppendBigEndian(Bytes, Channels, 2);
    AppendBigEndian(Bytes, 1, 4);
    AppendBigEndian(Bytes, 2, 4);
    AppendBigEndian(Bytes, Depth, 2);
    AppendBigEndian(Bytes, Mode, 2);
    AppendBigEndian(Bytes, ModeData, 4);
    AppendBigEndian(Bytes, 0, ModeData);
    AppendBigEndian(Bytes, Resources.Size(), 4);
    Bytes.Append(Resources.Data(), Resources.Size());
    AppendBigEndian(Bytes, 0, Version == 2 ? 8 : 4);
    Bytes.Append(Rest.Data(), Rest.Size());
    return Bytes;
}

static TArray64<uint8> MakeBigEndian(uint64 Value, int32 Size)
{
    TArray64<uint8> Bytes;
    AppendBigEndian(Bytes, Value, Size);
    return Bytes;
}

static TArray64<uint8> Join(std::initializer_list<TArray64<uint8>> Parts)
{
    TArray64<uint8> Bytes;
    for (const TArray64<uint8>& Part : Parts)
    {
        Bytes.Append(Part.Data(), Part.Size());
    }

    return Bytes;
}

// A document without colour mode data or resources, whose layer and mask section says it's SectionSize bytes: Rest is what follows that
static TArray64<uint8> MakeDocument(uint16 Version, uint32 Width, uint32 Height, uint16 Depth, uint64 SectionSize, const TArray64<uint8>& Rest)
{
    TArray64<uint8> Bytes = { '8', 'B', 'P', 'S', 0, static_cast<uint8>(Version), 0, 0, 0, 0, 0, 0, 0, 3 };
    AppendBigEndian(Bytes, Height, 4);
    AppendBigEndian(Bytes, Width, 4);
    AppendBigEndian(Bytes, Depth, 2);
    AppendBigEndian(Bytes, 3, 2);
    AppendBigEndian(Bytes, 0, 8);
    AppendBigEndian(Bytes, SectionSize, Version == 2 ? 8 : 4);
    Bytes.Append(Rest.Data(), Rest.Size());
    return Bytes;
}

// Layer info of one layer from the canvas's corner, each of its three channels holding Channel, its extra data ending in Blocks
static TArray64<uint8> MakeLayerInfo(uint16 Version, uint32 Width, uint32 Height, const TArray64<uint8>& Channel, const TArray64<uint8>& Blocks = {})
{
    TArray64<uint8> Bytes = MakeBigEndian(1, 2);
    AppendBigEndian(Bytes, 0, 8);
    AppendBigEndian(Bytes, Height, 4);
    AppendBigEndian(Bytes, Width, 4);
    AppendBigEndian(Bytes, 3, 2);
    for (uint16 Id = 0; Id < 3; ++Id)
    {
        AppendBigEndian(Bytes, Id, 2);
        AppendBigEndian(Bytes, static_cast<uint64>(Channel.Size()), Version == 2 ? 8 : 4);
    }

    // The blend mode and flags, then the extra data: no mask, no blending ranges, a name of 1 letter
    Bytes.Append({ '8', 'B', 'I', 'M', 'n', 'o', 'r', 'm', 255, 0, 0, 0 });
    AppendBigEndian(Bytes, static_cast<uint64>(12 + Blocks.Size()), 4);
    Bytes.Append({ 0, 0, 0, 0, 0, 0, 0, 0, 1, 'A', 0, 0 });
    Bytes.Append(Blocks.Data(), Blocks.Size());
    for (int32 Index = 0; Index < 3; ++Index)
    {
        Bytes.Append(Channel.Data(), Channel.Size());
    }

    return Bytes;
}

// A document of one such layer and no image data
static TArray64<uint8> MakeLayerDocument(uint16 Version, uint32 Width, uint32 Height, uint32 LayerWidth, uint32 LayerHeight, const TArray64<uint8>& Channel, const TArray64<uint8>& Blocks = {})
{
    const TArray64<uint8> Info  = MakeLayerInfo(Version, LayerWidth, LayerHeight, Channel, Blocks);
    const int32           Bytes = Version == 2 ? 8 : 4;
    return MakeDocument(Version, Width, Height, 8, static_cast<uint64>(Info.Size() + Bytes), Join({ MakeBigEndian(static_cast<uint64>(Info.Size()), Bytes), Info }));
}

static bool RefusesWith(const TArray64<uint8>& Bytes, const CHAR_T* Expected)
{
    FPSDImage Image;
    FString   Error;
    return !ReadPSD(Bytes, Image, Error) && Error.Contains(Expected);
}

bool PSD_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Every fixture write_psd_fixtures.py wrote reads as the samples it wrote: each mode and depth, every compression and prediction, transparency marked anywhere and unmatted, and PSB"));
    {
        FJsonValue Fixtures;
        TEST_EXPECT(Json::LoadFromFile(GetPSDFixturePath(TEXT("psd_fixtures.json")), Fixtures) && Fixtures.NumMembers() >= 50);
        for (int32 Index = 0; Index < Fixtures.NumMembers(); ++Index)
        {
            const FString&    Name   = Fixtures.GetMemberName(Index);
            const FJsonValue& Expect = Fixtures.GetMemberValue(Index);

            TArray64<uint8> Bytes;
            FPSDImage       Image;
            FString         Error;
            bool bMatches = ReadPSDFixture(Name, Bytes) && PSD::IsPSD(Bytes.Data(), static_cast<uint64>(Bytes.Size())) && ReadPSD(Bytes, Image, Error)
                && Image.Width == Expect.Find(TEXT("width"))->GetInt64Or(-1) && Image.Height == Expect.Find(TEXT("height"))->GetInt64Or(-1)
                && Image.NumChannels == Expect.Find(TEXT("channels"))->GetInt64Or(-1) && Image.Warnings.IsEmpty();

            uint64       Size    = 0;
            const uint8* Decoded = bMatches ? GetDecodeBytes(Image, Size) : nullptr;
            if (bMatches && Expect.Find(TEXT("check"))->GetStringOr(TEXT("")) == TEXT("near"))
            {
                // Lab, within the tolerance of the script's own conversion, sample by sample. Unmatted floats, within it before their division
                // by alpha, which magnifies how a compiler rounds what comes before
                TArray64<uint8> Reference;
                const double Tolerance = Expect.Find(TEXT("tolerance"))->GetDoubleOr(0.0);
                const bool   b16       = !Image.Samples.IsEmpty();
                const bool   bFloat    = !Image.Colors.IsEmpty();
                bMatches = ReadPSDFixture(Name + TEXT(".ref"), Reference) && uint64(Reference.Size()) == Size;
                for (uint64 Sample = 0; bMatches && bFloat && Sample < Size / sizeof(float); ++Sample)
                {
                    float Want  = 0.0f;
                    float Have  = 0.0f;
                    float Alpha = 1.0f;
                    Memory::Memcpy(&Want, Reference.Data() + Sample * sizeof(float), sizeof(float));
                    Memory::Memcpy(&Have, Decoded + Sample * sizeof(float), sizeof(float));
                    if (Sample % 4 != 3)
                    {
                        Memory::Memcpy(&Alpha, Reference.Data() + (Sample | 3) * sizeof(float), sizeof(float));
                    }

                    bMatches = Alpha > 0.0f ? Math::Abs(static_cast<double>(Have) - Want) * Alpha <= Tolerance : Have == Want;
                }
                for (uint64 Sample = 0; bMatches && !bFloat && Sample < Size / (b16 ? 2 : 1); ++Sample)
                {
                    const int64 Want = b16 ? int64(Reference[Sample * 2]) | (int64(Reference[Sample * 2 + 1]) << 8) : int64(Reference[Sample]);
                    const int64 Have = b16 ? int64(Image.Samples[Sample]) : int64(Image.Pixels[Sample]);
                    bMatches = static_cast<double>(Math::Abs(Have - Want)) <= Tolerance;
                }
            }
            else if (bMatches)
            {
                bMatches = CRC32::Generate(Decoded, Size) == static_cast<uint32>(Expect.Find(TEXT("crc"))->GetInt64Or(-1));
            }

            if (const FJsonValue* ProfileSize = Expect.Find(TEXT("icc_size")))
            {
                bMatches = bMatches && Image.ICCProfile.Size() == ProfileSize->GetInt64Or(-1)
                    && CRC32::Generate(Image.ICCProfile.Data(), static_cast<uint64>(Image.ICCProfile.Size())) == static_cast<uint32>(Expect.Find(TEXT("icc_crc"))->GetInt64Or(-1));
            }

            if (!bMatches)
            {
                LOG_ERROR("'%s' doesn't read as written: %s (%d channels)", *Name, *Error, Image.NumChannels);
            }

            TEST_EXPECT(bMatches);
        }
    }

    TEST_SECTION(TEXT("Only the header and sections before the image data: mode, depth, PSB, compression, the layer count from an Lr16 block, and the channels"));
    {
        TArray64<uint8> Bytes;
        FPSDImage       Image;
        FString         Error;
        TEST_EXPECT(ReadPSDFixture(TEXT("rgba16_c3_Lr16.psb"), Bytes) && ReadPSD(Bytes, Image, Error, false) && Image.bLargeDocument && Image.Depth == 16
            && Image.ColorMode == EPSDColorMode::RGB && Image.Compression == 3 && Image.LayerCount == -1 && Image.bTransparent && Image.NumChannels == 4 && Image.Samples.IsEmpty());
        TEST_EXPECT(ReadPSDFixture(TEXT("rgba8_positive_layers.psd"), Bytes) && ReadPSD(Bytes, Image, Error, false) && Image.LayerCount == 1 && !Image.bTransparent
            && Image.NumStoredChannels == 4 && Image.NumChannels == 3);
        TEST_EXPECT(ReadPSDFixture(TEXT("lab8_c1.psd"), Bytes) && ReadPSD(Bytes, Image, Error, false) && Image.ColorMode == EPSDColorMode::Lab && Image.NumChannels == 3);
    }

    TEST_SECTION(TEXT("Damage read past with a warning: image data cut short"));
    {
        TArray64<uint8> Bytes;
        FPSDImage       Image;
        FString         Error;
        TEST_EXPECT(ReadPSDFixture(TEXT("rgb8_c1.psd"), Bytes));
        Bytes.Resize(Bytes.Size() - 40);
        TEST_EXPECT(ReadPSD(Bytes, Image, Error) && Image.Warnings.Size() == 1 && Image.Warnings[0].Contains(TEXT("cut short")));

        // ZIP without the last byte of its checksum still has every pixel
        for (const CHAR_T* Name : { TEXT("rgb8_c2.psd"), TEXT("rgb8_c3.psd") })
        {
            FPSDImage Whole;
            TEST_EXPECT(ReadPSDFixture(Name, Bytes) && ReadPSD(Bytes, Whole, Error) && Whole.Warnings.IsEmpty());
            Bytes.Resize(Bytes.Size() - 1);
            TEST_EXPECT(ReadPSD(Bytes, Image, Error) && Image.Warnings.Size() == 1 && !Image.Pixels.IsEmpty() && Image.Pixels == Whole.Pixels);
        }
    }

    TEST_SECTION(TEXT("Sections and blocks whose sizes are more than there is, or nearly 2^64, are read to where they end"));
    {
        static constexpr uint64 HUGE_SIZE = 0xFFFFFFFFFFFFFFF0ull;
        const CHAR_T* const     NoImage   = TEXT("ends before its image data");

        // A block of 2^64 - 16 bytes, which with its header's 16 comes back to where it starts
        const TArray64<uint8> Mask = Join({ MakeBigEndian(0, 12), { '8', 'B', 'I', 'M', 'L', 'M', 's', 'k' }, MakeBigEndian(HUGE_SIZE, 8) });
        TEST_EXPECT(RefusesWith(MakeDocument(2, 2, 1, 8, 28, Mask), NoImage));

        FPSDImage Image;
        FString   Error;
        TEST_EXPECT(!ReadPSD(MakeDocument(2, 2, 1, 8, 28, Mask), Image, Error, false));

        // A section too small for its first size, one nearly 2^64 long, layer info that long, and a block without all of its size
        TEST_EXPECT(RefusesWith(MakeDocument(1, 2, 1, 8, 1, { 0 }), NoImage));
        TEST_EXPECT(RefusesWith(MakeDocument(2, 2, 1, 8, 0xFFFFFFFFFFFFFFF8ull, {}), TEXT("runs past the end of the file")));
        TEST_EXPECT(RefusesWith(MakeDocument(2, 2, 1, 8, 8, MakeBigEndian(0 - 52ull, 8)), NoImage));
        TEST_EXPECT(RefusesWith(MakeDocument(2, 2, 1, 8, 24, Join({ MakeBigEndian(0, 12), { '8', 'B', 'I', 'M', 'L', 'M', 's', 'k', 0, 0, 0, 0 } })), NoImage));

        // Layer info a byte longer than its section, whose last channel would end in the byte after it
        const TArray64<uint8> Info = MakeLayerInfo(1, 1, 1, { 0, 0, 7 });
        const TArray64<uint8> Long = Join({ MakeBigEndian(static_cast<uint64>(Info.Size()), 4), Info });
        TEST_EXPECT(ReadPSD(MakeDocument(1, 1, 1, 8, static_cast<uint64>(Long.Size()), Long), Image, Error, true, 0));
        TEST_EXPECT(!ReadPSD(MakeDocument(1, 1, 1, 8, static_cast<uint64>(Long.Size() - 1), Long), Image, Error, true, 0) && Error.Contains(TEXT("past the end of their section")));
    }

    TEST_SECTION(TEXT("Memory is asked for as the bytes there are can fill, not as a size says, and an image larger than one can be is refused"));
    {
        FPSDImage Image;
        FString   Error;
        TEST_EXPECT(RefusesWith(MakeDocument(2, 300000, 300000, 8, 0, { 0, 0 }), TEXT("isn't a size")));

        // A layer of 90 GB on a canvas of one pixel, without data and with 5 raw bytes of it
        TEST_EXPECT(ReadPSD(MakeLayerDocument(2, 1, 1, 300000, 300000, {}), Image, Error, true, 0) && Image.Warnings.Size() == 1 && Image.Pixels == TArray64<uint8>({ 0, 0, 0, 255 }));
        TEST_EXPECT(ReadPSD(MakeLayerDocument(2, 1, 1, 300000, 300000, { 0, 0, 9, 8, 7, 6, 5 }), Image, Error, true, 0) && Image.Warnings.Size() == 1);
        TEST_EXPECT(Image.Pixels == TArray64<uint8>({ 9, 9, 9, 255 }));

        // The rows there are, raw and as PackBits, the rest black
        for (const TArray64<uint8>& Channel : { TArray64<uint8>({ 0, 0, 10, 20 }), TArray64<uint8>({ 0, 1, 0, 2, 0, 2, 0, 0, 0, 0, 0, 10, 0, 20 }) })
        {
            TEST_EXPECT(ReadPSD(MakeLayerDocument(1, 1, 4, 1, 4, Channel), Image, Error, true, 0) && Image.Warnings.Size() == 1);
            TEST_EXPECT(Image.Pixels == TArray64<uint8>({ 10, 10, 10, 255, 20, 20, 20, 255, 0, 0, 0, 255, 0, 0, 0, 255 }));
        }

        // Rows of 128 pixels in 2 bytes each, as tight as PackBits gets
        const TArray64<uint8> Tight = { 0, 1, 0, 2, 0, 2, 0, 2, 0, 2, 0x81, 10, 0x81, 20, 0x81, 30, 0x81, 40 };
        TEST_EXPECT(ReadPSD(MakeLayerDocument(1, 128, 4, 128, 4, Tight), Image, Error, true, 0) && Image.Warnings.IsEmpty() && Image.Pixels.Size() == 128 * 4 * 4);
        for (int32 Row = 0; Image.Pixels.Size() == 128 * 4 * 4 && Row < 4; ++Row)
        {
            TEST_EXPECT(Image.Pixels[Row * 512] == 10 + Row * 10 && Image.Pixels[Row * 512 + 508] == 10 + Row * 10);
        }

        // One ZIP stream holds the channels the image doesn't need too, a fourth here that isn't transparency
        const TArray<uint8> Stream = { 0, 2, 0x78, 0x01, 0x01, 8, 0, 0xF7, 0xFF, 1, 2, 3, 4, 5, 6, 7, 8, 0x00, 0x80, 0x00, 0x25 };
        TEST_EXPECT(ReadPSD(MakePSD(1, 4, 8, 3, {}, Stream), Image, Error) && Image.Warnings.IsEmpty() && Image.Pixels == TArray64<uint8>({ 1, 3, 5, 255, 2, 4, 6, 255 }));

        TEST_EXPECT(!ReadPSD(MakeLayerDocument(1, 1, 1, 1, 1, { 0, 4, 1 }), Image, Error, true, 0) && Error.Contains(TEXT("its layer 'A'")) && Error.Contains(TEXT("compressed as 4")));
    }

    TEST_SECTION(TEXT("Blocks are found past the padding after one of an odd length, in a layer and in the document"));
    {
        FPSDImage             Image;
        FString               Error;
        const TArray64<uint8> Odd  = { '8', 'B', 'I', 'M', 'P', 'a', 't', 't', 0, 0, 0, 5, 1, 2, 3, 4, 5, 0, 0, 0 };
        const TArray64<uint8> Name = { '8', 'B', 'I', 'M', 'l', 'u', 'n', 'i', 0, 0, 0, 8, 0, 0, 0, 2, 0, 'O', 0, 'k' };
        TEST_EXPECT(ReadPSD(MakeLayerDocument(1, 1, 1, 1, 1, { 0, 0, 7 }, Join({ Odd, Name })), Image, Error, true, 0) && Image.Layers.Size() == 1 && Image.Layers[0].Name == TEXT("Ok"));

        // A 16-bit document keeps its layers in a block of their own, its layer info empty
        const TArray64<uint8> Info   = MakeLayerInfo(1, 1, 1, { 0, 0, 0x12, 0x34 });
        const TArray64<uint8> Blocks = Join({ MakeBigEndian(0, 8), Odd, { '8', 'B', 'I', 'M', 'L', 'r', '1', '6' }, MakeBigEndian(static_cast<uint64>(Info.Size()), 4), Info });
        TEST_EXPECT(ReadPSD(MakeDocument(1, 1, 1, 16, static_cast<uint64>(Blocks.Size()), Blocks), Image, Error, true, 0) && Image.LayerCount == 1 && Image.Layers.Size() == 1);
        TEST_EXPECT(Image.Samples == TArray64<uint16>({ 0x1234, 0x1234, 0x1234, 0xFFFF }));
    }

    TEST_SECTION(TEXT("16-bit Lab's neutral a and b are 32768, so white and grey have no tint"));
    {
        FPSDImage Image;
        FString   Error;
        TEST_EXPECT(ReadPSD(MakePSD(1, 3, 16, 9, {}, { 0, 0, 0xFF, 0xFF, 0x80, 0x00, 0x80, 0x00, 0x80, 0x00, 0x80, 0x00, 0x80, 0x00 }), Image, Error) && Image.Samples.Size() == 8);
        for (int32 Pixel = 0; Image.Samples.Size() == 8 && Pixel < 2; ++Pixel)
        {
            const uint16* Sample = &Image.Samples[Pixel * 4];
            TEST_EXPECT(Math::Abs(int32(Sample[0]) - Sample[1]) <= 1 && Math::Abs(int32(Sample[1]) - Sample[2]) <= 1);
        }

        TEST_EXPECT(Image.Samples.Size() == 8 && Image.Samples[0] == 65535 && Image.Samples[4] > 30000 && Image.Samples[4] < 31000);
    }

    TEST_SECTION(TEXT("Refused by name: no composite (\"Maximize Compatibility\"), modes and depths Photoshop doesn't have, too large a side, too few channels, an indexed document without its palette, and an unknown compression"));
    {
        // Resource 1057, version info, with hasRealMergedData clear
        const TArray<uint8> NoComposite = { '8', 'B', 'I', 'M', 0x04, 0x21, 0, 0, 0, 0, 0, 5, 0, 0, 0, 1, 0, 0 };
        TEST_EXPECT(RefusesWith(MakePSD(1, 3, 8, 3, NoComposite, { 0, 0, 1, 2, 3, 4, 5, 6 }), TEXT("Maximize Compatibility")));
        TEST_EXPECT(RefusesWith(MakePSD(1, 3, 8, 5, {}, { 0, 0 }), TEXT("colour mode is 5")));
        TEST_EXPECT(RefusesWith(MakePSD(1, 4, 32, 4, {}, { 0, 0 }), TEXT("32-bit CMYK")));
        TEST_EXPECT(RefusesWith(MakePSD(1, 1, 16, 2, {}, { 0, 0 }), TEXT("16-bit indexed")));
        TEST_EXPECT(RefusesWith(MakePSD(1, 2, 8, 3, {}, { 0, 0 }), TEXT("fewer than its colour needs")));
        TEST_EXPECT(RefusesWith(MakePSD(1, 1, 8, 2, {}, { 0, 0 }), TEXT("palette is missing")));
        TEST_EXPECT(RefusesWith(MakePSD(1, 3, 8, 3, {}, { 0, 4 }), TEXT("compressed as 4")));
        TEST_EXPECT(RefusesWith({ '8', 'B', 'P', 'S', 0, 3 }, TEXT("version 1 or 2")));

        TArray64<uint8> Wide = MakePSD(1, 3, 8, 3, {}, { 0, 0 });
        Wide[18] = 0;
        Wide[19] = 0;
        Wide[20] = 0x75;
        Wide[21] = 0x31;
        TEST_EXPECT(RefusesWith(Wide, TEXT("30000")) && !RefusesWith(MakePSD(1, 3, 8, 3, {}, { 0, 0, 1, 2, 3, 4, 5, 6 }), TEXT("")));
    }

    TEST_SECTION(TEXT("Every layered fixture's records, groups and hidden layers among them, and each layer on the canvas as written: raw, PackBits, ZIP with and without prediction, a layer mask left out, Lr16 and Lr32 blocks, PSB, grey, CMYK and Lab"));
    {
        FJsonValue Fixtures;
        TEST_EXPECT(Json::LoadFromFile(GetPSDFixturePath(TEXT("psd_layers.json")), Fixtures) && Fixtures.NumMembers() == 10);
        for (int32 Index = 0; Index < Fixtures.NumMembers(); ++Index)
        {
            const FString&    Name   = Fixtures.GetMemberName(Index);
            const FJsonValue* Layers = Fixtures.GetMemberValue(Index).Find(TEXT("layers"));

            // The header pass for its first pixel layer, as one without a composite can only be read for a layer, lists the records, bottom first
            int32 First = 0;
            while (Layers && First < Layers->Num() && (*Layers)[First].Find(TEXT("group"))->GetBoolOr(false))
            {
                ++First;
            }

            TArray64<uint8> Bytes;
            FPSDImage       Header;
            FString         Error;
            bool bMatches = Layers && ReadPSDFixture(Name, Bytes) && ReadPSD(Bytes, Header, Error, false, First) && Header.Layers.Size() == Layers->Num();
            if (!bMatches)
            {
                LOG_ERROR("'%s' lists %d layers rather than %d: %s", *Name, Header.Layers.Size(), Layers ? Layers->Num() : -1, *Error);
            }
            for (int32 Layer = 0; bMatches && Layer < Layers->Num(); ++Layer)
            {
                const FJsonValue& Expect = (*Layers)[Layer];
                const FPSDLayer&  Record = Header.Layers[Layer];
                bMatches = Record.Name == Expect.Find(TEXT("name"))->GetStringOr(TEXT("")) && Record.bGroup == Expect.Find(TEXT("group"))->GetBoolOr(false)
                    && Record.bVisible == Expect.Find(TEXT("visible"))->GetBoolOr(true);
                if (!bMatches)
                {
                    LOG_ERROR("'%s' layer %d reads as '%s', group %d, visible %d", *Name, Layer, *Record.Name, Record.bGroup, Record.bVisible);
                }

                // A group has no pixels; a layer reads as its canvas
                FPSDImage Image;
                if (bMatches && Record.bGroup)
                {
                    bMatches = !ReadPSD(Bytes, Image, Error, true, Layer) && Error.Contains(TEXT("group"));
                }
                else if (bMatches)
                {
                    uint64 Size = 0;
                    bMatches = ReadPSD(Bytes, Image, Error, true, Layer) && Image.Width == Header.Width && Image.Height == Header.Height && Image.Warnings.IsEmpty()
                        && Image.Layers.Size() == Header.Layers.Size();
                    const uint8*      Decoded   = bMatches ? GetDecodeBytes(Image, Size) : nullptr;
                    const FJsonValue* Reference = Expect.Find(TEXT("ref"));
                    if (bMatches && Reference)
                    {
                        // Lab, 8-bit, within the tolerance of the script's own conversion, transparent black beyond the layer
                        TArray64<uint8> Bytes8;
                        const int64     Tolerance = Expect.Find(TEXT("tolerance"))->GetInt64Or(0);
                        bMatches = ReadPSDFixture(Reference->GetStringOr(TEXT("")), Bytes8) && uint64(Bytes8.Size()) == Size;
                        for (uint64 Sample = 0; bMatches && Sample < Size; ++Sample)
                        {
                            bMatches = Math::Abs(int64(Decoded[Sample]) - int64(Bytes8[Sample])) <= Tolerance;
                        }
                    }
                    else
                    {
                        bMatches = bMatches && CRC32::Generate(Decoded, Size) == static_cast<uint32>(Expect.Find(TEXT("crc"))->GetInt64Or(-1));
                    }
                    if (!bMatches)
                    {
                        LOG_ERROR("'%s' layer %d ('%s') doesn't read as written: %s", *Name, Layer, *Record.Name, *Error);
                    }
                }
            }

            TEST_EXPECT(bMatches);
        }
    }

    TEST_SECTION(TEXT("A layer's channels and transparency in the header pass, the composite still read beside layers, and a layer read from a document without a composite"));
    {
        TArray64<uint8> Bytes;
        FPSDImage       Image;
        FString         Error;

        // layers_rgb8: a background without transparency over the whole canvas, Paint with it, and the composite, read as before
        TEST_EXPECT(ReadPSDFixture(TEXT("layers_rgb8.psd"), Bytes) && ReadPSD(Bytes, Image, Error, false, 0) && Image.NumChannels == 3 && !Image.bTransparent);
        TEST_EXPECT(ReadPSD(Bytes, Image, Error, false, 2) && Image.NumChannels == 4 && Image.bTransparent && Image.Layers[2].bTransparent);
        TEST_EXPECT(ReadPSD(Bytes, Image, Error) && Image.NumChannels == 3 && Image.Pixels.Size() == int64(Image.Width) * Image.Height * 4 && Image.Layers.Size() == 6);
        TEST_EXPECT(Image.Layers[2].Left == -3 && Image.Layers[2].Top == 2 && Image.Layers[2].Right == 15 && Image.Layers[2].Bottom == 10 && Image.Layers[4].Opacity == 128);

        // A grey layer is grey, transparent where it doesn't reach though it has no transparency channel; a layer past the last is refused
        TEST_EXPECT(ReadPSDFixture(TEXT("layers_grey8.psd"), Bytes) && ReadPSD(Bytes, Image, Error, false, 0) && Image.NumChannels == 2 && Image.bTransparent);
        TEST_EXPECT(Image.Layers.Size() == 1 && !Image.Layers[0].bTransparent);
        TEST_EXPECT(!ReadPSD(Bytes, Image, Error, true, 1) && Error.Contains(TEXT("no layer 1")));

        // A negative layer count, marking the composite's transparency, still counts its records
        TEST_EXPECT(ReadPSDFixture(TEXT("rgba8_c1.psd"), Bytes) && ReadPSD(Bytes, Image, Error, false) && Image.LayerCount == -1 && Image.Layers.Size() == 1);

        // Without a composite only a layer can be read
        TEST_EXPECT(ReadPSDFixture(TEXT("layers_nocomposite.psd"), Bytes) && !ReadPSD(Bytes, Image, Error) && Error.Contains(TEXT("Maximize Compatibility")));
        TEST_EXPECT(ReadPSD(Bytes, Image, Error, true, 0) && !Image.Pixels.IsEmpty());
        TEST_EXPECT(PSD::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, Image, Error, FString(TEXT("Only"))) && !Image.Pixels.IsEmpty());
    }

    TEST_SECTION(TEXT("A layer picked by its name: the topmost of several, said of, a group's name passed over, a name none has refused listing them, and an empty one the composite"));
    {
        TArray64<uint8> Bytes;
        FPSDImage       ByName;
        FPSDImage       ByIndex;
        FString         Error;
        const auto Named = [&](const CHAR_T* Name, FPSDImage& OutImage)
        {
            return PSD::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, OutImage, Error, FString(Name));
        };

        // layers_rgb8: Paint at 2 and again at 5, the topmost
        TEST_EXPECT(ReadPSDFixture(TEXT("layers_rgb8.psd"), Bytes) && Named(TEXT("Paint"), ByName) && ReadPSD(Bytes, ByIndex, Error, true, 5));
        TEST_EXPECT(ByName.Pixels == ByIndex.Pixels && ByName.Warnings.Size() == 1 && ByName.Warnings[0].Contains(TEXT("2 layers named 'Paint'")));
        TEST_EXPECT(Named(TEXT("Background"), ByName) && ReadPSD(Bytes, ByIndex, Error, true, 0) && ByName.Pixels == ByIndex.Pixels && ByName.Warnings.IsEmpty());
        TEST_EXPECT(!Named(TEXT("Folder"), ByName) && Error.Contains(TEXT("no layer named 'Folder', only 'Background', 'Paint'")) && !Error.Contains(TEXT("Layer group")));
        TEST_EXPECT(Named(TEXT(""), ByName) && ReadPSD(Bytes, ByIndex, Error) && ByName.Pixels == ByIndex.Pixels);

        // A document without layers says so
        TEST_EXPECT(ReadPSDFixture(TEXT("rgb8_c1.psd"), Bytes) && !Named(TEXT("Paint"), ByName) && Error.Contains(TEXT("no layers")));
    }

    TEST_END();
}
