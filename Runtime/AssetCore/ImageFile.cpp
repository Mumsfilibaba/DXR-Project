#include "Core/Misc/FrameProfiler.h"
#include "AssetCore/ImageFile.h"
#include "FormatBMP/BMP.h"
#include "FormatGIF/GIF.h"
#include "FormatJPEG/JPEG.h"
#include "FormatPIC/PIC.h"
#include "FormatPNG/PNG.h"
#include "FormatPNM/PNM.h"
#include "FormatPSD/PSD.h"
#include "FormatRadiance/Radiance.h"
#include "FormatTGA/TGA.h"

EImageFileFormat ImageFile::Identify(const uint8* Data, uint64 Size)
{
    if (PNG::IsPNG(Data, Size))
    {
        return EImageFileFormat::PNG;
    }

    if (JPEG::IsJPEG(Data, Size))
    {
        return EImageFileFormat::JPEG;
    }

    if (BMP::IsBMP(Data, Size))
    {
        return EImageFileFormat::BMP;
    }

    if (GIF::IsGIF(Data, Size))
    {
        return EImageFileFormat::GIF;
    }

    if (PSD::IsPSD(Data, Size))
    {
        return EImageFileFormat::PSD;
    }

    if (PIC::IsPIC(Data, Size))
    {
        return EImageFileFormat::PIC;
    }

    if (PNM::IsPNM(Data, Size))
    {
        return EImageFileFormat::PNM;
    }

    if (Radiance::IsRadiance(Data, Size))
    {
        return EImageFileFormat::Radiance;
    }

    return TGA::IsTGA(Data, Size) ? EImageFileFormat::TGA : EImageFileFormat::Unknown;
}

// Whichever of bytes, 16-bit samples or floats a reader gave, moved into the image, naming which it is
static void TakeSamples(TArray64<uint8>&& Pixels, TArray64<uint16>&& Samples, TArray64<float>&& Colors, FDecodedImage& OutImage)
{
    if (!Colors.IsEmpty())
    {
        OutImage.SampleType = EImageSampleType::Floats;
        OutImage.Colors     = ::Move(Colors);
    }
    else if (!Samples.IsEmpty())
    {
        OutImage.SampleType = EImageSampleType::Shorts;
        OutImage.Samples    = ::Move(Samples);
    }
    else
    {
        OutImage.SampleType = EImageSampleType::Bytes;
        OutImage.Pixels     = ::Move(Pixels);
    }
}

bool ImageFile::Read(const uint8* Data, uint64 Size, FDecodedImage& OutImage, FString& OutError)
{
    TRACE_SCOPE(TEXT("ImageFile: read"));

    OutImage        = FDecodedImage();
    OutImage.Format = Identify(Data, Size);
    TArray64<uint16> NoSamples;
    TArray64<float>  NoColors;
    switch (OutImage.Format)
    {
        case EImageFileFormat::PNG:
        {
            FPNGImage Image;
            if (!PNG::Read(Data, Size, true, Image, OutError))
            {
                return false;
            }

            OutImage.Width       = Image.Width;
            OutImage.Height      = Image.Height;
            OutImage.NumChannels = Image.NumChannels;
            OutImage.Warnings    = ::Move(Image.Warnings);
            TakeSamples(::Move(Image.Pixels), ::Move(Image.Samples), ::Move(NoColors), OutImage);
            return true;
        }

        case EImageFileFormat::JPEG:
        {
            FJPEGImage Image;
            if (!JPEG::Read(Data, Size, true, Image, OutError))
            {
                return false;
            }

            // Samples of more than 8 bits scaled to the full 16
            const uint32 MaxSample = (1u << Image.Precision) - 1;
            for (uint16& Sample : Image.Samples)
            {
                Sample = static_cast<uint16>((uint32(Sample) * 65535u + MaxSample / 2) / MaxSample);
            }

            OutImage.Width       = Image.Width;
            OutImage.Height      = Image.Height;
            OutImage.NumChannels = Image.NumChannels;
            OutImage.Warnings    = ::Move(Image.Warnings);
            TakeSamples(::Move(Image.Pixels), ::Move(Image.Samples), ::Move(NoColors), OutImage);
            return true;
        }

        case EImageFileFormat::BMP:
        {
            FBMPImage Image;
            if (!BMP::Read(Data, Size, true, Image, OutError))
            {
                return false;
            }

            OutImage.Width       = Image.Width;
            OutImage.Height      = Image.Height;
            OutImage.NumChannels = Image.NumChannels;
            OutImage.Warnings    = ::Move(Image.Warnings);
            TakeSamples(::Move(Image.Pixels), ::Move(NoSamples), ::Move(NoColors), OutImage);
            return true;
        }

        case EImageFileFormat::GIF:
        {
            FGIFImage Image;
            if (!GIF::Read(Data, Size, true, 0, Image, OutError))
            {
                return false;
            }

            OutImage.Width       = Image.Width;
            OutImage.Height      = Image.Height;
            OutImage.NumChannels = Image.NumChannels;
            OutImage.Warnings    = ::Move(Image.Warnings);
            TakeSamples(::Move(Image.Pixels), ::Move(NoSamples), ::Move(NoColors), OutImage);
            return true;
        }

        case EImageFileFormat::PSD:
        {
            FPSDImage Image;
            if (!PSD::Read(Data, Size, true, Image, OutError))
            {
                return false;
            }

            OutImage.Width       = Image.Width;
            OutImage.Height      = Image.Height;
            OutImage.NumChannels = Image.NumChannels;
            OutImage.Warnings    = ::Move(Image.Warnings);
            TakeSamples(::Move(Image.Pixels), ::Move(Image.Samples), ::Move(Image.Colors), OutImage);
            return true;
        }

        case EImageFileFormat::PIC:
        {
            FPICImage Image;
            if (!PIC::Read(Data, Size, true, Image, OutError))
            {
                return false;
            }

            OutImage.Width       = Image.Width;
            OutImage.Height      = Image.Height;
            OutImage.NumChannels = Image.NumChannels;
            OutImage.Warnings    = ::Move(Image.Warnings);
            TakeSamples(::Move(Image.Pixels), ::Move(NoSamples), ::Move(NoColors), OutImage);
            return true;
        }

        case EImageFileFormat::PNM:
        {
            FPNMImage Image;
            if (!PNM::Read(Data, Size, true, Image, OutError))
            {
                return false;
            }

            OutImage.Width       = Image.Width;
            OutImage.Height      = Image.Height;
            OutImage.NumChannels = Image.NumChannels;
            OutImage.Warnings    = ::Move(Image.Warnings);
            TakeSamples(::Move(Image.Pixels), ::Move(Image.Samples), ::Move(Image.Colors), OutImage);
            return true;
        }

        case EImageFileFormat::Radiance:
        {
            FRadianceImage Image;
            if (!Radiance::Read(Data, Size, true, Image, OutError))
            {
                return false;
            }

            OutImage.Width       = Image.Width;
            OutImage.Height      = Image.Height;
            OutImage.NumChannels = 3;
            OutImage.SampleType  = EImageSampleType::Floats;
            OutImage.Colors.ResizeUninitialized(int64(Image.Width) * Image.Height * 4);
            for (int32 Row = 0; Row < Image.Height; ++Row)
            {
                Radiance::GetRowColors(Image, Row, OutImage.Colors.Data() + int64(Row) * Image.Width * 4);
            }

            return true;
        }

        case EImageFileFormat::TGA:
        {
            FTGAImage Image;
            if (!TGA::Read(Data, Size, true, Image, OutError))
            {
                return false;
            }

            OutImage.Width       = Image.Width;
            OutImage.Height      = Image.Height;
            OutImage.NumChannels = Image.NumChannels;
            OutImage.Warnings    = ::Move(Image.Warnings);
            TakeSamples(::Move(Image.Pixels), ::Move(NoSamples), ::Move(NoColors), OutImage);
            return true;
        }

        case EImageFileFormat::Unknown:
            break;
    }

    OutError = FString(TEXT("it isn't an image in a format that can be read: PNG, JPEG, BMP, GIF, PSD, PIC, Netpbm, Radiance HDR or TGA"));
    return false;
}
