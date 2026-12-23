#pragma once
#include "AssetCore/AssetFactory.h"
#include "AssetCore/TextureAsset.h"
#include "Core/Containers/SharedPtr.h"
#include "Core/Containers/UniquePtr.h"

struct ITextureBlockEncode
{
    virtual ~ITextureBlockEncode() = default;

    /**
     * @brief Wait for the encode and take its blocks, once
     * @param OutMips Receives each mip's dimensions and its rows of blocks
     */
    virtual bool Finish(TArray<FTextureMip>& OutMips, FString& OutError) = 0;
};

struct ITextureBlockCompressor
{
    virtual ~ITextureBlockCompressor() = default;

    /**
     * @brief Begin encoding the mips of a texture into the 4x4 blocks of Format: BC4, BC5, BC6H or BC7. Several can be under way at once
     * @param SourceFormat R8_UNorm for BC4, R8G8B8A8_UNorm for BC5 and BC7, whose sRGB values are encoded as they are, and
     * R16G16B16A16_Float for BC6H
     * @param Mips A chain, each mip half the size of the one before; it isn't needed once this returns
     * @return Returns null, with OutError saying why, if it can't be encoded
     */
    virtual TUniquePtr<ITextureBlockEncode> Begin(ETextureFormat SourceFormat, const TArray<FTextureMip>& Mips, ETextureFormat Format, FString& OutError) = 0;
};

enum class ETextureSourceAlpha : uint8
{
    /** @brief As the source says: OpenEXR's and a DDS of the premultiplied alpha mode premultiplied, and the rest straight */
    Source = 0,

    Straight      = 1,
    Premultiplied = 2,
};

struct FTextureImportSettings
{
    ETextureUsage Usage = ETextureUsage::Color;

    /** @brief Store the colour as sRGB; only Color and Mask textures can be */
    bool bSRGB = true;

    /** @brief Compress to the usage's BCn format, when a compressor is set and the size is a multiple of 4 */
    bool bCompress = true;

    /** @brief Resample a texture to be compressed whose size isn't a multiple of 4, as blocks need, to the nearest that is, so it compresses */
    bool bResizeToCompress = true;

    /** @brief The largest width or height to keep, halving the image until it fits, or 0 for the source's size */
    int32 MaxResolution = 0;

    bool bGenerateMips = true;

    /**
     * @brief Take the mips from the source instead of generating them, when it stores every one at the size a texture's mip has: an OpenEXR
     * file with mipmap or ripmap levels whose sizes round down, or halve evenly, or a DDS with its whole chain, whose blocks are then kept
     * as they are when the usage takes their format. A DDS defaults to it, other sources don't
     */
    bool bUseSourceMips = false;

    /**
     * @brief The picture to take from an OpenEXR file with several: a layer's name, such as "diffuse", its part's name, or both joined by a
     * dot. Empty takes the default view's unnamed R, G, B channels, or else its first picture. In a Photoshop document, a layer by its
     * name, the topmost of several; empty takes the composite
     */
    FString Layer;

    /** @brief The frame to take from an animated GIF, its canvas composed up to it as browsers compose it; 0 takes the first */
    int32 Frame = 0;

    /** @brief The view to take from a stereo or multi-view OpenEXR file, by name, or empty for its default view */
    FString View;

    /** @brief The page to take from a TIFF of several, counting full-resolution pages from 0 */
    int32 Page = 0;

    /**
     * @brief The layer to take from a DDS array or cube map, six to a cube, faces +X, -X, +Y, -Y, +Z, -Z; -1 takes an array's first and
     * leaves a cube map to the environment import
     */
    int32 ArrayLayer = -1;

    /** @brief How the source's colour stands to its alpha; premultiplied colour is divided by alpha, as the asset holds straight alpha */
    ETextureSourceAlpha SourceAlpha = ETextureSourceAlpha::Source;

    /** @brief Drop the alpha channel: the texture is opaque, its alpha 1 everywhere, so it compresses with every bit on its colour */
    bool bIgnoreAlpha = false;

    /** @brief Turn the green channel over, as converting a normal map between green-up and green-down does */
    bool bFlipGreen = false;

    /**
     * @brief The value at which a masked material alpha-tests AlphaCutoffChannel, from 0 to 1, or 0 when it isn't alpha-tested. Each mip
     * keeps the share of texels at or above it that the top one has, and when the channel is alpha the colour of texels below it is filled
     * from the ones around that pass, so neither mips nor filtering bring in colour the test hides
     */
    float AlphaCutoff = 0.0f;

    /** @brief The channel AlphaCutoff tests, 0 to 3 for red to alpha */
    int32 AlphaCutoffChannel = 3;

    /** @brief Alpha-test only when the channel is mostly clear or solid, as the model factory's Auto blend mode masks such a texture's material */
    bool bAlphaCutoffWhenClean = false;

    /** @brief Alpha-test only when more than MinClearAlphaShare of the channel is clear, as a material whose alpha its source didn't declare is masked then */
    bool bAlphaCutoffWhenClear = false;
};

// How much of each of a texture's channels is clear, as its build measures it from the decoded image, for a model telling a mask from a blend
struct FTextureAlpha
{
    /** @brief The share of the channel's texels between 0.1 and 0.9, neither nearly clear nor nearly solid, or -1 when it wasn't measured */
    float Partial[4] = { -1.0f, -1.0f, -1.0f, -1.0f };

    /** @brief The share of the channel's texels below a half, clear to an alpha test, or -1 */
    float Clear[4] = { -1.0f, -1.0f, -1.0f, -1.0f };
};

struct FTextureBuildJob
{
    FString SourcePath;

    /** @brief The encoded image, read instead of SourcePath when set, for one embedded in another file; SourcePath then only names it. Freed once decoded */
    TArray64<uint8> SourceBytes;

    /** @brief The settings asked for, a JSON object; empty for the defaults, which depend on the source */
    FJsonValue Settings;

    /** @brief Build an environment's panorama: an OpenEXR cube map's faces are unwrapped into latitude-longitude */
    bool bPanorama = false;

    /** @brief For a panorama, the width it's shrunk to as it's decoded, keeping its shape, when it's wider; 0 keeps it as it is */
    int32 PanoramaWidth = 0;

    /** @brief Measure each channel into Alpha from the decoded image, or for a DDS whose blocks are kept from its thumbnail */
    bool          bMeasureAlpha = false;
    FTextureAlpha Alpha;

    /** @brief The size of the picture decoded, a cube map's once unwrapped into a panorama, before mips are dropped or a panorama shrunk */
    int32 SourceWidth  = 0;
    int32 SourceHeight = 0;

    /** @brief What the import should warn of, each naming the source */
    TArray<FString> Warnings;

    /** @brief Why it failed, naming the source, or empty when it succeeded */
    FString Error;

    /** @brief Why it was stored uncompressed though compression was asked for, naming the source, or empty: the import warns of it and records it */
    FString Uncompressed;

    /** @brief The DATA payload */
    TArray64<uint8> Data;

    /** @brief The PNG thumbnail, at most ThumbnailSize on its longest side */
    TArray<uint8> Thumbnail;

    /** @brief The settings that were used, with the defaults filled in */
    FJsonValue UsedSettings;
};

class ASSETCORE_API FTextureAssetFactory final : public IAssetFactory
{
public:
    static constexpr int32 ThumbnailSize = 256;

    /** @brief The largest share of an opacity's texels between nearly clear and nearly solid that still makes it a mask rather than a blend */
    static constexpr float CleanAlphaShare = 0.25f;

    /** @brief The smallest share of a base colour's texels that must be clear for its alpha to count as transparency the source didn't declare */
    static constexpr float MinClearAlphaShare = 0.005f;

    /**
     * @return Returns the usage to default to: HDR for a float image, else what the name's last telling word says under the naming
     * conventions of Poly Haven, ambientCG, Substance and Megascans (Normal for "_nor_gl_4k", Mask for "_ORM", Single for "_Roughness",
     * Color for "_BaseColor"), and without one Single for one channel and Color otherwise
     */
    NODISCARD static ETextureUsage GuessUsage(const FString& SourcePath, int32 NumChannels, bool bHDR);

    /** @brief Read the settings of an import, taking Usage from DefaultUsage and sRGB from the usage when they are left out */
    static bool ReadSettings(const FJsonValue& Value, ETextureUsage DefaultUsage, bool bDefaultUseSourceMips, FTextureImportSettings& OutSettings, FString& OutError);

    NODISCARD static FJsonValue WriteSettings(const FTextureImportSettings& Settings);

    /**
     * @brief Hand a finished build's warnings to the import, and when it was stored uncompressed though asked to be compressed, warn of it
     * and record why in its asset's Details (B11)
     */
    static void ReportBuild(FAssetImportContext& Context, const FTextureBuildJob& Job, FImportedAsset& InOutAsset);

    /**
     * @return Returns whether an image is one whose own mips are taken unless its settings say otherwise, a DDS, by the first bytes of
     * SourceBytes, or of the file when that's empty
     */
    NODISCARD static bool HasSourceMips(const FString& SourcePath, const TArray64<uint8>& SourceBytes);

    /**
     * @return Returns the settings a texture is built with in the one form any two of the same settings share, with whether the build
     * measures its alpha, which a built texture is found by (see FAssetImportContext::FindBuiltAsset); null where they can't be read
     */
    NODISCARD static FJsonValue MakeBuildKey(const FJsonValue& Settings, bool bMeasureAlpha);

    /**
     * @return Returns what a finished build of Key's settings was built from, for its asset's BuiltFrom: its file, Key, and the alpha it
     * measured; null for a null Key, as an image embedded in another file takes
     */
    NODISCARD static FJsonValue MakeBuiltFrom(const FTextureBuildJob& Job, const FJsonValue& Key);

    /** @return Returns the alpha a BuiltFrom's Measured holds, -1 throughout without any */
    NODISCARD static FTextureAlpha ReadMeasured(const FJsonValue& Measured);

    /** @param InCompressor Encodes compressed textures; without one, every texture is stored uncompressed */
    explicit FTextureAssetFactory(const TSharedPtr<ITextureBlockCompressor>& InCompressor = nullptr);
    ~FTextureAssetFactory();

    virtual const CHAR_T* GetName() const override;
    virtual TArray<FString> GetExtensions() const override;
    virtual TArray<EAssetType> GetAssetTypes() const override;
    virtual bool Import(FAssetImportContext& Context, TArray<FImportedAsset>& OutAssets, FJsonValue& OutSettings, FString& OutError) override;

    /**
     * @brief Build the payloads and thumbnails of several textures. Decoding, resizing, mips and thumbnails run in parallel, and several
     * textures are encoded at once. OnFinished, when given, is called on the calling thread with each job's index in order once its payload
     * is written or it has failed, so the caller can take each payload before the next is written
     * @return Returns true if every job succeeded, and otherwise each failed job says why in its Error
     */
    bool BuildTextures(TArray<FTextureBuildJob>& Jobs, TFunction<void(int32)> OnFinished = TFunction<void(int32)>()) const;

private:
    TSharedPtr<ITextureBlockCompressor> Compressor;
};
