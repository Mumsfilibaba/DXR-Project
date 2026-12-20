#include "Core/Filesystem/File.h"
#include "Core/Misc/OutputDeviceManager.h"
#include "Core/Platform/PlatformFile.h"
#include "Engine/Assets/AssetImporters/TextureImporterBase.h"
#include "Engine/Resources/Texture.h"
#include "SourceFormats/ImageFile.h"

// The format an image's samples and channels load as: grey as R, grey and alpha as RG, and colour, with or without alpha, as RGBA, since
// three-channel formats aren't loaded
static EFormat GetFormat(EImageSampleType SampleType, int32 Channels)
{
    switch (SampleType)
    {
        case EImageSampleType::Bytes:  return Channels == 1 ? EFormat::R8_Unorm : (Channels == 2 ? EFormat::R8G8_Unorm : EFormat::R8G8B8A8_Unorm);
        case EImageSampleType::Shorts: return Channels == 1 ? EFormat::R16_Unorm : (Channels == 2 ? EFormat::R16G16_Unorm : EFormat::R16G16B16A16_Unorm);
        case EImageSampleType::Floats: return Channels == 1 ? EFormat::R32_Float : (Channels == 2 ? EFormat::R32G32_Float : EFormat::R32G32B32A32_Float);
    }

    return EFormat::Unknown;
}

// The decoder's RGBA cut to the channels the format holds: grey from red, its alpha from the fourth
template<typename SampleType>
static void SelectChannels(TArray64<SampleType>& InOutSamples, int32 Channels)
{
    if (Channels > 2)
    {
        return;
    }

    const int64 NumPixels = InOutSamples.Size() / 4;
    for (int64 Pixel = 0; Pixel < NumPixels; ++Pixel)
    {
        const SampleType Grey  = InOutSamples[Pixel * 4];
        const SampleType Alpha = InOutSamples[Pixel * 4 + 3];
        InOutSamples[Pixel * Channels] = Grey;
        if (Channels == 2)
        {
            InOutSamples[Pixel * 2 + 1] = Alpha;
        }
    }

    InOutSamples.Resize(NumPixels * Channels);
}

TSharedPtr<FTexture> FTextureImporterBase::ImportFromFile(const FStringView& FileName)
{
    TArray64<uint8> FileData;
    {
        TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(FString(FileName));
        if (!FileHandle || !File::ReadFile(FileHandle.Get(), FileData) || FileData.IsEmpty())
        {
            LOG_ERROR("[FTextureImporterBase]: Failed to open '%s'", *FileName);
            return nullptr;
        }
    }

    FDecodedImage Image;
    FString       Error;
    if (!ImageFile::Read(FileData.Data(), static_cast<uint64>(FileData.Size()), Image, Error))
    {
        LOG_ERROR("[FTextureImporterBase]: Failed to load image '%s': %s", *FileName, *Error);
        return nullptr;
    }

    for (const FString& Warning : Image.Warnings)
    {
        LOG_WARNING("[FTextureImporterBase]: '%s': %s", *FileName, *Warning);
    }

    const int32   Channels = Image.NumChannels <= 2 ? Image.NumChannels : 4;
    const EFormat Format   = GetFormat(Image.SampleType, Channels);
    const void*   Pixels   = nullptr;
    switch (Image.SampleType)
    {
        case EImageSampleType::Bytes:
            SelectChannels(Image.Pixels, Channels);
            Pixels = Image.Pixels.Data();
            break;

        case EImageSampleType::Shorts:
            SelectChannels(Image.Samples, Channels);
            Pixels = Image.Samples.Data();
            break;

        case EImageSampleType::Floats:
            SelectChannels(Image.Colors, Channels);
            Pixels = Image.Colors.Data();
            break;
    }

    const int64 RowPitch   = int64(Image.Width) * GetByteStrideFromFormat(Format);
    const int64 SlicePitch = RowPitch * Image.Height;

    TSharedPtr<FTexture2D> NewTexture = MakeSharedPtr<FTexture2D>(Format, Image.Width, Image.Height, 1);
    NewTexture->CreateData();

    FTextureResourceData* TextureData = NewTexture->GetTextureResourceData();
    TextureData->InitMipData(Pixels, RowPitch, SlicePitch);
    return NewTexture;
}

bool FTextureImporterBase::MatchExtenstion(const FStringView& FileName)
{
    static const CHAR_T* Extensions[] =
    {
        TEXT(".jpeg"), TEXT(".jpg"), TEXT(".png"), TEXT(".bmp"), TEXT(".psd"), TEXT(".psb"), TEXT(".gif"), TEXT(".tga"), TEXT(".hdr"), TEXT(".pic"),
        TEXT(".pbm"), TEXT(".pgm"), TEXT(".ppm"), TEXT(".pnm"), TEXT(".pam"), TEXT(".pfm"),
    };

    for (const CHAR_T* Extension : Extensions)
    {
        if (FileName.EndsWith(Extension, EStringCaseType::NoCase))
        {
            return true;
        }
    }

    return false;
}
