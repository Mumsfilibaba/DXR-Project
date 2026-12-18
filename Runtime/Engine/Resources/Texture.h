#pragma once
#include "AssetCore/Asset.h"
#include "RHI/RHIResources.h"
#include "Engine/EngineModule.h"
#include "Core/Containers/SharedPtr.h"
#include "RendererCore/TextureResourceData.h"

class FTexture2D;

class ENGINE_API FTexture : public FAsset
{
public:
    virtual ~FTexture() = default;

    virtual FTexture2D* GetTexture2D() { return nullptr; }

    virtual bool CreateRHITexture(bool bGenerateMips) = 0;

    virtual void CreateData()  = 0;
    virtual void ReleaseData() = 0;

    virtual EFormat GetFormat() const = 0;
    virtual void SetDebugName(const FString& InName) = 0;

    void SetFilename(const FString& InFilename)
    {
        Filename = InFilename;
    }

    const FString& GetFilename() const
    {
        return Filename;
    }

    /** @return Returns a hash of the asset data the texture was loaded from, which changes when the asset is reimported, or zero */
    uint64 GetContentHash() const
    {
        return ContentHash;
    }

    void SetContentHash(uint64 InContentHash)
    {
        ContentHash = InContentHash;
    }

protected:
    FString Filename;
    uint64  ContentHash = 0;
};

template<>
struct TAssetTypeOf<FTexture>
{
    static constexpr EAssetType Value = EAssetType::Texture;
};

class ENGINE_API FTexture2D : public FTexture
{
public:
    FTexture2D();
    FTexture2D(EFormat InFormat, uint32 InWidth, uint32 InHeight, uint32 InNumMips);
    ~FTexture2D();

    virtual FTexture2D* GetTexture2D() override final { return this; }

    virtual bool CreateRHITexture(bool bGenerateMips) override final;

    virtual void CreateData() override final;
    virtual void ReleaseData() override final;

    virtual void SetDebugName(const FString& InName) override final;
    virtual EFormat GetFormat() const override final { return Format; }

    FRHITextureRef GetRHITexture() const { return TextureRHI; }
    FTextureResourceData* GetTextureResourceData() const { return TextureData; }

    uint32 GetWidth() const
    {
        return Width;
    }

    uint32 GetHeight() const
    {
        return Height;
    }

private:
    FRHITextureRef        TextureRHI;
    FTextureResourceData* TextureData;
    EFormat               Format;
    uint32                Width;
    uint32                Height;
    uint32                NumMips;
};
