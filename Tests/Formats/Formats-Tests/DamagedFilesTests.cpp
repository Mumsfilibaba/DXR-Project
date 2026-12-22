#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Image/ImageView.h>
#include <Core/Math/Math.h>
#include <Core/Math/Random.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <Core/Platform/PlatformMisc.h>
#include <FormatBMP/BMP.h>
#include <FormatDDS/DDS.h>
#include <FormatGIF/GIF.h>
#include <FormatJPEG/JPEG.h>
#include <FormatOpenEXR/OpenEXR.h>
#include <FormatPIC/PIC.h>
#include <FormatPNG/PNG.h>
#include <FormatPNM/PNM.h>
#include <FormatPSD/PSD.h>
#include <FormatRadiance/Radiance.h>
#include <FormatTGA/TGA.h>
#include <FormatTIFF/TIFF.h>

#include "TestCommon/TestMacros.h"

// How many damaged copies of each file are read, which DXR_DAMAGE_ROUNDS raises for a longer run
static constexpr int32 DEFAULT_ROUNDS = 6;

// A size damaged into more pixels than this is one a file can truly have, too slow to decode here
static constexpr int64 MAX_PIXELS = 1ll << 22;

// The layers and surfaces decoded of a file, as damage can count them in the thousands
static constexpr int32 MAX_IMAGES = 16;

// The part of a file most of the damage goes to, where its headers are
static constexpr int64 HEADER_BYTES = 1024;

// Reads a file, returning false with an error when it's refused. Neither is a failure: only what a refusal must say is checked
using DamagedReader = bool (*)(const TArray64<uint8>& Bytes, FString& OutError);

struct FDamagedFormat
{
    const CHAR_T* Directory;
    const CHAR_T* Extension;
    DamagedReader Read;
};

template<typename FormatType, typename ImageType>
static bool ReadImage(const TArray64<uint8>& Bytes, FString& OutError)
{
    ImageType Header;
    if (!FormatType::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, Header, OutError))
    {
        return false;
    }

    ImageType Image;
    return int64(Header.Width) * Header.Height > MAX_PIXELS || FormatType::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, Image, OutError);
}

static bool ReadGIF(const TArray64<uint8>& Bytes, FString& OutError)
{
    FGIFImage Header;
    if (!GIF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, 0, Header, OutError))
    {
        return false;
    }

    FGIFImage Image;
    return int64(Header.Width) * Header.Height > MAX_PIXELS || GIF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, 0, Image, OutError);
}

// The composite, then each layer, one of which is enough: a document may have been saved without a composite
static bool ReadPSD(const TArray64<uint8>& Bytes, FString& OutError)
{
    const uint64 Size      = static_cast<uint64>(Bytes.Size());
    int32        NumLayers = 1;
    bool         bRead     = false;
    for (int32 Layer = -1; Layer < NumLayers; ++Layer)
    {
        FPSDImage Header;
        if (PSD::Read(Bytes.Data(), Size, false, Header, OutError, Layer))
        {
            FPSDImage Image;
            bRead     = int64(Header.Width) * Header.Height > MAX_PIXELS || PSD::Read(Bytes.Data(), Size, true, Image, OutError, Layer) || bRead;
            NumLayers = Math::Max(NumLayers, Math::Min(Header.Layers.Size(), MAX_IMAGES));
        }
    }

    return bRead;
}

static bool ReadDDS(const TArray64<uint8>& Bytes, FString& OutError)
{
    FDDSFile File;
    if (!DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, OutError))
    {
        return false;
    }

    for (int32 Index = 0; Index < Math::Min(File.Surfaces.Size(), MAX_IMAGES); ++Index)
    {
        const FDDSSurface& Surface = File.Surfaces[Index];
        TArray64<float>    Colors;
        if (int64(Surface.Width) * Surface.Height * Surface.Depth <= MAX_PIXELS && !DDS::DecodeSurface(File, Index, Colors, OutError))
        {
            return false;
        }
    }

    return true;
}

static bool ReadEXR(const TArray64<uint8>& Bytes, FString& OutError)
{
    FEXRFile File;
    if (!OpenEXR::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, OutError))
    {
        return false;
    }

    // As the texture factory does: deep parts composited, then every picture as floats
    for (FEXRImage& Part : File.Parts)
    {
        if (Part.Header.Type == EEXRPartType::DeepScanline || Part.Header.Type == EEXRPartType::DeepTiled)
        {
            FEXRImage Flat;
            if (!OpenEXR::Flatten(Part, Flat, OutError))
            {
                return false;
            }

            Part = ::Move(Flat);
        }

        FMatrix3 ToRec709;
        OpenEXR::GetRec709Matrix(Part.Header, ToRec709);
    }

    for (const FEXRLayer& Layer : OpenEXR::FindLayers(File))
    {
        const FEXRLevel& Level = File.Parts[Layer.PartIndex].Levels[0];
        if (int64(Level.Width) * Level.Height <= MAX_PIXELS)
        {
            TArray64<float> Colors;
            OpenEXR::GetLayerColors(File, Layer, 0, Colors);
        }
    }

    return true;
}

// A few bytes or 32-bit words changed, mostly near the start and mostly to values at the ends of what they can hold, or the end cut off
static TArray64<uint8> Damage(const TArray64<uint8>& Bytes, FRandom& Random)
{
    TArray64<uint8> Damaged = Bytes;
    if (Random.RandInt(0, 7) == 0)
    {
        Damaged.Resize(Random.RandInt(0, Bytes.Size() - 1));
        return Damaged;
    }

    static constexpr uint8 EDGES[] = { 0x00, 0x01, 0x7F, 0x80, 0xFE, 0xFF };
    const int64 NumChanges = Random.RandInt(1, 4);
    for (int64 Change = 0; Change < NumChanges; ++Change)
    {
        const int64 Range    = Random.RandInt(0, 3) == 0 ? Damaged.Size() : Math::Min(Damaged.Size(), HEADER_BYTES);
        const int64 Position = Random.RandInt(0, Range - 1);
        const int64 Kind     = Random.RandInt(0, 3);
        if (Kind == 0)
        {
            Damaged[Position] = static_cast<uint8>(Random.Rand() >> 32);
        }
        else if (Kind == 1)
        {
            Damaged[Position] = EDGES[Random.RandInt(0, ARRAY_COUNT(EDGES) - 1)];
        }
        else if (Kind == 2)
        {
            Damaged[Position] ^= static_cast<uint8>(1 << Random.RandInt(0, 7));
        }
        else
        {
            // A whole word of one byte, or a little- or big-endian number a little either side of 2^31 or 0
            const uint32 Word      = Random.RandInt(0, 1) == 0 ? EDGES[Random.RandInt(0, ARRAY_COUNT(EDGES) - 1)] * 0x01010101u : (Random.RandInt(0, 1) == 0 ? 0x80000000u : 0u) + static_cast<uint32>(Random.RandInt(-2, 2));
            const bool   bBigEnded = Random.RandInt(0, 1) == 0;
            for (int64 Byte = 0; Byte < 4 && Position + Byte < Damaged.Size(); ++Byte)
            {
                Damaged[Position + Byte] = static_cast<uint8>(Word >> (8 * (bBigEnded ? 3 - Byte : Byte)));
            }
        }
    }

    return Damaged;
}

// Reads a file's damaged copies, which has to end in an image or an error that says why there's none
static bool ReadDamaged(const FString& Name, const TArray64<uint8>& Bytes, DamagedReader Read, int32 NumRounds)
{
    if (NumRounds > DEFAULT_ROUNDS)
    {
        LOG_INFO("Damaging %s", *Name);
    }

    // The same copies in every run and build
    uint32 Seed = 2166136261u;
    for (int32 Index = 0; Index < Name.Length(); ++Index)
    {
        Seed = (Seed ^ static_cast<uint32>(Name[Index])) * 16777619u;
    }

    FString Error;
    if (!Read(Bytes, Error))
    {
        LOG_ERROR("%s isn't read as it is: %s", *Name, *Error);
        return false;
    }

    FRandom Random(Seed);
    for (int32 Round = 0; Round < NumRounds; ++Round)
    {
        // Its own allocation of exactly its size, so a read past its end is one past the memory's too
        const TArray64<uint8> Damaged = Damage(Bytes, Random);
        Error.Clear();
        if (!Read(Damaged, Error) && Error.IsEmpty())
        {
            LOG_ERROR("%s's damaged copy %d is refused without saying why", *Name, Round);
            return false;
        }
    }

    return true;
}

// A Radiance picture of run-length encoded scanlines
static TArray64<uint8> MakeRadiance()
{
    const ANSICHAR  Header[] = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\nEXPOSURE=2\n\n-Y 6 +X 40\n";
    TArray64<uint8> Bytes;
    Bytes.Append(reinterpret_cast<const uint8*>(Header), sizeof(Header) - 1);
    for (int32 Row = 0; Row < 6; ++Row)
    {
        Bytes.Append({ 2, 2, 0, 40 });
        for (int32 Component = 0; Component < 4; ++Component)
        {
            // A run of 30 and 10 as they are
            Bytes.Append({ 128 + 30, static_cast<uint8>(128 + Row) });
            Bytes.Add(10);
            for (int32 Value = 0; Value < 10; ++Value)
            {
                Bytes.Add(static_cast<uint8>(120 + Value + Component));
            }
        }
    }

    return Bytes;
}

bool DamagedFiles_Test()
{
    TEST_BEGIN();

    FString Setting;
    int32   NumRounds = DEFAULT_ROUNDS;
    if (FPlatformMisc::GetEnvironmentVariable(TEXT("DXR_DAMAGE_ROUNDS"), Setting) && !Setting.IsEmpty())
    {
        TEST_EXPECT(TTypeFromString<int32>::FromString(Setting, NumRounds));
    }

    TEST_SECTION(TEXT("Copies of every image fixture with bytes changed or the end cut off are read or refused with a reason"));
    {
        const FDamagedFormat Formats[] =
        {
            { TEXT("BMP"),  TEXT(".bmp"), ReadImage<BMP, FBMPImage>   },
            { TEXT("EXR"),  TEXT(".exr"), ReadEXR                     },
            { TEXT("GIF"),  TEXT(".gif"), ReadGIF                     },
            { TEXT("JPEG"), TEXT(".jpg"), ReadImage<JPEG, FJPEGImage> },
            { TEXT("PNM"),  TEXT(".pic"), ReadImage<PIC, FPICImage>   },
            { TEXT("PNM"),  TEXT(".pam"), ReadImage<PNM, FPNMImage>   },
            { TEXT("PNM"),  TEXT(".pbm"), ReadImage<PNM, FPNMImage>   },
            { TEXT("PNM"),  TEXT(".pfm"), ReadImage<PNM, FPNMImage>   },
            { TEXT("PNM"),  TEXT(".pgm"), ReadImage<PNM, FPNMImage>   },
            { TEXT("PNM"),  TEXT(".ppm"), ReadImage<PNM, FPNMImage>   },
            { TEXT("PSD"),  TEXT(".psb"), ReadPSD                     },
            { TEXT("PSD"),  TEXT(".psd"), ReadPSD                     },
            { TEXT("TGA"),  TEXT(".tga"), ReadImage<TGA, FTGAImage>   },
            { TEXT("TIFF"), TEXT(".tif"), ReadImage<TIFF, FTIFFImage> },
        };

        for (const FDamagedFormat& Format : Formats)
        {
            TArray<FString> Paths;
            const FString   Directory = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/") + Format.Directory;
            TEST_EXPECT(File::IterateDirectoryTree(Directory, [&Paths, &Format](const FString& Path, bool bIsDirectory)
            {
                if (!bIsDirectory && Path.EndsWith(Format.Extension))
                {
                    Paths.Add(Path);
                }

                return true;
            }));

            TEST_EXPECT(!Paths.IsEmpty());
            for (const FString& Path : Paths)
            {
                TArray64<uint8>         Bytes;
                TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Path);
                TEST_EXPECT(Handle && File::ReadFile(Handle.Get(), Bytes) && ReadDamaged(File::ExtractFilename(Path), Bytes, Format.Read, NumRounds));
            }
        }
    }

    TEST_SECTION(TEXT("So are a DDS file's, a PNG's and a Radiance picture's, which have no fixtures of their own"));
    {
        TArray<uint8> Pixels;
        for (int32 Value = 0; Value < 24 * 9 * 4; ++Value)
        {
            Pixels.Add(static_cast<uint8>(Value * 7));
        }

        TArray64<uint8> Bytes;
        FString         Error;
        TEST_EXPECT(PNG::Write(FImageView(Pixels.Data(), 24, 9), Bytes, Error) && ReadDamaged(TEXT("Written.png"), Bytes, ReadImage<PNG, FPNGImage>, NumRounds * 20));
        TEST_EXPECT(ReadDamaged(TEXT("Written.hdr"), MakeRadiance(), ReadImage<Radiance, FRadianceImage>, NumRounds * 20));

        // Every fifth format of the DX10 header, as an array, a cube map or a volume with mips
        for (uint32 Format = 1; Format < 100; Format += 5)
        {
            FDDSFile File;
            File.Format    = Format;
            File.Dimension = Format % 3 == 0 ? EDDSDimension::Texture3D : EDDSDimension::Texture2D;
            File.Width     = 12;
            File.Height    = 12;
            File.Depth     = Format % 3 == 0 ? 3 : 1;
            File.NumMips   = 3;
            File.ArraySize = Format % 3 == 1 ? 2 : 1;
            File.bCube     = Format % 3 == 2;
            if (!DDS::LayOutSurfaces(File, Error))
            {
                continue;
            }

            for (int64 Index = 0; Index < File.Data.Size(); ++Index)
            {
                File.Data[Index] = static_cast<uint8>(Index * 37 + Index / 11);
            }

            TEST_EXPECT(DDS::Write(File, Bytes, Error) && ReadDamaged(FString::Printf(TEXT("Format%u.dds"), Format), Bytes, ReadDDS, NumRounds * 4));
        }
    }

    TEST_END();
}
