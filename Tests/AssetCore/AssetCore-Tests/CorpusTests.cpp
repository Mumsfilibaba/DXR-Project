#include "CorpusTests.h"

#include <AssetCore/TextureAsset.h>
#include <AssetCore/TextureAssetFactory.h>
#include <Core/Json/Json.h>
#include <Core/Math/Float.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/CRC.h>
#include <Core/Misc/Paths.h>

#include "TestCommon/TestMacros.h"

#include <cmath>

// Real files of every format the importers take, written by other programs (Fixtures/Corpus): each imported and checked against what an
// independent reader makes of the same file

static FString GetCorpusPath(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/Corpus/") + Name;
}

static bool DecodeHex(const FString& Hex, TArray<uint8>& OutBytes)
{
    OutBytes.Clear();
    const auto Digit = [](CHAR_T Character) { return Character >= TEXT('0') && Character <= TEXT('9') ? Character - TEXT('0') : Character >= TEXT('a') && Character <= TEXT('f') ? Character - TEXT('a') + 10 : -1; };
    for (int32 Index = 0; Index + 1 < Hex.Length(); Index += 2)
    {
        const int32 High = Digit(Hex[Index]);
        const int32 Low  = Digit(Hex[Index + 1]);
        if (High < 0 || Low < 0)
        {
            return false;
        }

        OutBytes.Add(static_cast<uint8>(High * 16 + Low));
    }

    return Hex.Length() % 2 == 0;
}

// An image of images.json built by the texture factory as data, uncompressed and without mips, against Blender's decode of the same file
static bool MatchesImage(const FTextureAssetFactory& Factory, const FJsonValue& Image, FString& OutDifference)
{
    const FString File  = Image.Find(TEXT("file"))->GetStringOr(TEXT(""));
    const FString Check = Image.Find(TEXT("check"))->GetStringOr(TEXT(""));
    FJsonValue    Settings = FJsonValue::MakeObject();
    Settings.AddMember(TEXT("Usage"), FJsonValue(FString(Check == TEXT("float") ? TEXT("HDR") : TEXT("Mask"))));
    Settings.AddMember(TEXT("SRGB"), FJsonValue(false));
    Settings.AddMember(TEXT("Compress"), FJsonValue(false));
    Settings.AddMember(TEXT("GenerateMips"), FJsonValue(false));

    TArray<FTextureBuildJob> Jobs;
    Jobs.Emplace().SourcePath = GetCorpusPath(TEXT("Images/") + File);
    Jobs[0].Settings          = Settings;
    FTextureAssetData Texture;
    FString           Error;
    const bool        bBuilt = Factory.BuildTextures(Jobs) && TextureAssets::Read(Jobs[0].Data, Texture, Error);
    if (Check == TEXT("refused"))
    {
        if (bBuilt || Jobs[0].Error.IsEmpty())
        {
            OutDifference = FString::Printf(TEXT("%s imports, where it should be refused"), *File);
            return false;
        }

        return true;
    }

    const int32 Width  = static_cast<int32>(Image.Find(TEXT("width"))->GetInt64Or(0));
    const int32 Height = static_cast<int32>(Image.Find(TEXT("height"))->GetInt64Or(0));
    if (!bBuilt || Texture.Mips.Size() != 1 || Texture.Mips[0].Width != Width || Texture.Mips[0].Height != Height)
    {
        OutDifference = FString::Printf(TEXT("%s doesn't build as a %dx%d image: %s"), *File, Width, Height, *Jobs[0].Error);
        return false;
    }

    const TArray<uint8>& Pixels = Texture.Mips[0].Data;
    if (Check == TEXT("crc"))
    {
        const uint32 Expected = static_cast<uint32>(Image.Find(TEXT("crc"))->GetInt64Or(0));
        if (Texture.Format != ETextureFormat::R8G8B8A8_UNorm || CRC32::Generate(Pixels.Data(), static_cast<uint64>(Pixels.Size())) != Expected)
        {
            OutDifference = FString::Printf(TEXT("%s decodes to other pixels than Blender's reading"), *File);
            return false;
        }

        return true;
    }

    if (Check == TEXT("near") || Check == TEXT("masked"))
    {
        TArray<uint8> Expected;
        const int32   Tolerance = static_cast<int32>(Image.Find(TEXT("tolerance"))->GetInt64Or(0));
        int32         Largest   = 0;
        if (!DecodeHex(Image.Find(TEXT("pixels"))->GetStringOr(TEXT("")), Expected) || Expected.Size() != Pixels.Size())
        {
            OutDifference = FString::Printf(TEXT("%s's reference pixels don't fit its %d bytes"), *File, Pixels.Size());
            return false;
        }

        for (int32 Index = 0; Index < Pixels.Size(); ++Index)
        {
            // A transparent pixel's colour is the decoder's choice
            if (Check == TEXT("masked") && Index % 4 != 3 && Expected[Index - Index % 4 + 3] == 0)
            {
                continue;
            }

            const int32 Difference = Pixels[Index] > Expected[Index] ? Pixels[Index] - Expected[Index] : Expected[Index] - Pixels[Index];
            Largest = Difference > Largest ? Difference : Largest;
        }

        if (Largest > Tolerance)
        {
            OutDifference = FString::Printf(TEXT("%s differs from Blender's decode by %d, more than %d"), *File, Largest, Tolerance);
            return false;
        }

        return true;
    }

    // Radiance HDR as half floats against Blender's floats, within a half's precision of the larger
    const FJsonValue& Expected = *Image.Find(TEXT("pixels"));
    if (Texture.Format != ETextureFormat::R16G16B16A16_Float || Expected.Num() * 2 != Pixels.Size())
    {
        OutDifference = FString::Printf(TEXT("%s isn't built as half floats of its %d values"), *File, Expected.Num());
        return false;
    }

    for (int32 Index = 0; Index < Expected.Num(); ++Index)
    {
        FFloat16 Half;
        Memory::Memcpy(&Half.Encoded, Pixels.Data() + Index * 2, sizeof(uint16));
        const double Want = Expected[Index].GetDoubleOr(1.0e300);
        if (std::fabs(Half.GetFloat() - Want) > (std::fabs(Want) + 1.0e-3) / 128.0)
        {
            OutDifference = FString::Printf(TEXT("%s's value %d is %f where Blender reads %f"), *File, Index, Half.GetFloat(), Want);
            return false;
        }
    }

    return true;
}

bool Corpus_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Images (write_image_corpus.py): PngSuite, Blender's JPEG, TGA, BMP, PNG and HDR, and PSDs and GIFs built by the format, each decoded as Blender's own readers decode it, 16-bit samples to their top 8 bits, JPEG within 4 of libjpeg-turbo, a transparent GIF pixel's colour left out, HDR within a half's precision; damaged PNGs refused, and 16-bit PackBits and grey PSDs until 3.21"));
    {
        FJsonValue Manifest;
        TEST_EXPECT(Json::LoadFromFile(GetCorpusPath(TEXT("Images/images.json")), Manifest) && Manifest.Find(TEXT("images")));
        const FJsonValue*    Images = Manifest.Find(TEXT("images"));
        FTextureAssetFactory Factory;
        int32                Checked = 0;
        for (int32 Index = 0; Images && Index < Images->Num(); ++Index)
        {
            FString Difference;
            TEST_EXPECT(MatchesImage(Factory, (*Images)[Index], Difference));
            if (!Difference.IsEmpty())
            {
                LOG_ERROR("%s", *Difference);
            }

            ++Checked;
        }

        TEST_EXPECT(Checked == 190);
    }

    TEST_END();
}
