#pragma once
#include "AssetCore/TextureAssetFactory.h"
#include "Engine/EngineModule.h"

/** @brief Compresses imported textures on the GPU with FTextureCompressor, and reads the blocks back */
struct ENGINE_API FGPUTextureBlockCompressor final : public ITextureBlockCompressor
{
    /** @brief Call it, and finish what it begins, from the main thread */
    virtual TUniquePtr<ITextureBlockEncode> Begin(ETextureFormat SourceFormat, const TArray<FTextureMip>& Mips, ETextureFormat Format, FString& OutError) override;
};
