#include "AssetCore/AssetType.h"

static constexpr EAssetType NamedTypes[] =
{
    EAssetType::Texture,
    EAssetType::Mesh,
    EAssetType::Material,
    EAssetType::Model,
    EAssetType::Scene,
    EAssetType::Environment,
    EAssetType::InstanceList,
    EAssetType::Animation,
    EAssetType::GeometryCache,
    EAssetType::Volume,
    EAssetType::VolumeSequence,
    EAssetType::PointCloud,
};

const CHAR_T* AssetTypes::GetName(EAssetType Type)
{
    switch (Type)
    {
        case EAssetType::Texture:     return TEXT("Texture");
        case EAssetType::Mesh:        return TEXT("Mesh");
        case EAssetType::Material:    return TEXT("Material");
        case EAssetType::Model:       return TEXT("Model");
        case EAssetType::Scene:       return TEXT("Scene");
        case EAssetType::Environment: return TEXT("Environment");
        case EAssetType::InstanceList: return TEXT("InstanceList");
        case EAssetType::Animation:   return TEXT("Animation");
        case EAssetType::GeometryCache: return TEXT("GeometryCache");
        case EAssetType::Volume:      return TEXT("Volume");
        case EAssetType::VolumeSequence: return TEXT("VolumeSequence");
        case EAssetType::PointCloud:  return TEXT("PointCloud");
        default:                      return TEXT("Unknown");
    }
}

EAssetType AssetTypes::FindByName(const FString& Name)
{
    for (EAssetType Type : NamedTypes)
    {
        if (Name.Equals(GetName(Type)))
        {
            return Type;
        }
    }

    return EAssetType::Unknown;
}

const CHAR_T* AssetTypes::GetTextExtension(EAssetType Type)
{
    switch (Type)
    {
        case EAssetType::Material: return MaterialExtension;
        case EAssetType::Model:    return ModelExtension;
        case EAssetType::Scene:    return SceneExtension;
        case EAssetType::VolumeSequence: return VolumeSequenceExtension;
        default:                   return nullptr;
    }
}

EAssetType AssetTypes::FindByTextExtension(const FString& Extension)
{
    if (Extension.Equals(MaterialExtension, EStringCaseType::NoCase))
    {
        return EAssetType::Material;
    }

    if (Extension.Equals(ModelExtension, EStringCaseType::NoCase))
    {
        return EAssetType::Model;
    }

    if (Extension.Equals(SceneExtension, EStringCaseType::NoCase))
    {
        return EAssetType::Scene;
    }

    if (Extension.Equals(VolumeSequenceExtension, EStringCaseType::NoCase))
    {
        return EAssetType::VolumeSequence;
    }

    return EAssetType::Unknown;
}
