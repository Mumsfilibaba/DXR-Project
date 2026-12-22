#pragma once
#include "AssetCore/AssetExporter.h"
#include "AssetCore/EnvironmentAsset.h"
#include "Core/Containers/Function.h"
#include "Core/Image/ImageView.h"

struct FPNGWriteOptions;

struct ASSETCORE_API TextureExport
{
    /** @brief The options a PNG of sRGB-encoded colour is written with, or of linear values, whose samples say nothing of a gamma */
    NODISCARD static FPNGWriteOptions MakePNGOptions(bool bSRGB);

    /** @return Returns the DXGI_FORMAT of a texture's data */
    NODISCARD static uint32 GetDXGIFormat(ETextureFormat Format, bool bSRGB);

    /** @return Returns true for a format of values outside [0, 1] */
    NODISCARD static bool IsHDR(ETextureFormat Format);

    /** @return Returns a value from 0 to 1 as the nearest byte, clamped, and a NaN as 0 */
    NODISCARD static uint8 ToByte(float Value);

    /**
     * @brief Decode an image a few rows at a time, calling VisitRow with each row's RGBA as it's stored, sRGB colour encoded, without holding
     * the whole of it in floats
     * @param Data Holds the image from Offset on, tightly packed; borrowed while decoding and given back
     * @return Returns false with the reason in OutError when there isn't memory for the rows
     */
    static bool DecodeRows(ETextureFormat Format, int32 Width, int32 Height, TArray64<uint8>& Data, int64 Offset, TFunction<void(int32 Y, const float* Row)> VisitRow, FString& OutError);

    /** @brief A normal's blue channel, which a two-channel format leaves out, from its red and green, all from 0 to 1 */
    NODISCARD static float GetNormalBlue(float Red, float Green);

    /** @brief Drop the alpha of RGBA bytes that are all opaque, in place. Returns true if it did */
    static bool DropOpaqueAlpha(TArray64<uint8>& Pixels);
};

// Exports a texture to .dds, its mips as they are, or to .png, one mip decoded (the setting Mip), and an environment to .dds, one of its
// cube maps as it is (the setting Cube: Sky, Specular or Diffuse), or to .png, one face of one of its mips (Face and Mip too)
class ASSETCORE_API FTextureAssetExporter : public IAssetExporter
{
public:
    virtual const CHAR_T* GetName() const override;
    virtual TArray<FString> GetExtensions(EAssetType Type) const override;
    virtual bool Export(FAssetExportContext& Context, FString& OutError) override;

private:
    bool ExportTexture(FAssetExportContext& Context, bool bPNG, FString& OutError) const;
    bool ExportEnvironment(FAssetExportContext& Context, bool bPNG, FString& OutError) const;
};
