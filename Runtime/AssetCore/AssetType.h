#pragma once
#include "Core/Containers/String.h"

enum class EAssetType : uint32
{
    Unknown      = 0,
    Texture      = 1,
    Mesh         = 2,
    Material     = 3,
    Model        = 4,
    Scene        = 5,
    Environment  = 6,
    InstanceList = 7,

    /** @brief An animation, a stub until assets can hold one: its metadata's Details name what the source animates, with no payload */
    Animation    = 8,

    /** @brief A deforming mesh's frames, each its triangles and its vertices' positions, normals, UVs and velocities */
    GeometryCache = 9,

    /** @brief A volume's grids, each a NanoVDB buffer, such as an OpenVDB file's density and temperature */
    Volume        = 10,

    /** @brief A text asset listing an OpenVDB sequence's frames, each a volume asset or a point cloud or both, in order with their times */
    VolumeSequence = 11,

    /** @brief Point clouds, each its points' positions in world space and their named attributes, such as an OpenVDB file's point grids */
    PointCloud     = 12,
};

struct ASSETCORE_API AssetTypes
{
    static constexpr const CHAR_T* MaterialExtension = TEXT(".dxrmaterial");
    static constexpr const CHAR_T* ModelExtension    = TEXT(".dxrmodel");
    static constexpr const CHAR_T* SceneExtension    = TEXT(".dxrscene");
    static constexpr const CHAR_T* VolumeSequenceExtension = TEXT(".dxrvolumeseq");

    /** @return Returns the type's name, as text assets write it, such as "Material" */
    NODISCARD static const CHAR_T* GetName(EAssetType Type);

    /** @return Returns the type with Name, or EAssetType::Unknown */
    NODISCARD static EAssetType FindByName(const FString& Name);

    /** @return Returns the type a text asset with Extension holds, such as Material for ".dxrmaterial", or EAssetType::Unknown */
    NODISCARD static EAssetType FindByTextExtension(const FString& Extension);

    /** @return Returns the extension of the text files assets of Type are, such as ".dxrmaterial", or nullptr when they are .dxrasset files */
    NODISCARD static const CHAR_T* GetTextExtension(EAssetType Type);
};
