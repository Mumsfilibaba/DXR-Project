#pragma once
#include "Core/Math/Vector3.h"
#include "Core/Math/Vector4.h"
#include "AssetCore/AssetRef.h"

struct FInstanceListAssetData
{
    /** @brief The mesh asset each prototype is, baked in the instancer's space with its materials as slots */
    TArray<FAssetRef> Prototypes;

    /** @brief Per instance, in the instancer's space: the prototype it places, its position, its rotation as a quaternion (x, y, z, w) and its scale */
    TArray<int32>    ProtoIndices;
    TArray<FVector3> Positions;
    TArray<FVector4> Orientations;
    TArray<FVector3> Scales;
};

struct ASSETCORE_API InstanceListAssets
{
    /** @brief Write an instance list's DATA payload: its prototypes' references, then each instance's prototype, position, rotation and scale */
    static bool Write(const FInstanceListAssetData& List, TArray64<uint8>& OutPayload, FString& OutError);

    /** @brief Read an instance list's DATA payload, checking every size and every instance's prototype */
    static bool Read(const TArray64<uint8>& Payload, FInstanceListAssetData& OutList, FString& OutError);

    /** @return Returns the prototype meshes, once each, as the asset's dependencies */
    NODISCARD static TArray<FGuid> GetDependencies(const FInstanceListAssetData& List);
};
