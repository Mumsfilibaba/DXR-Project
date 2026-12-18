#pragma once
#include "Core/Core.h"
#include "Core/Containers/String.h"
#include "Core/Containers/SharedPtr.h"

struct FImportScene;

enum class EMeshImportFlags : uint8
{
    None = 0,

    ApplyScaleFactor    = BIT(1),
    ForceLeftHanded     = BIT(2),
    InvertAxisX         = BIT(3),
    RecalculateTangents = BIT(4),

    /** Look beside a material's base colour for maps the source doesn't name, such as a _Translucency map */
    FindCompanionMaps   = BIT(5),

    /** Keep what the source marks as a proxy or a guide, such as USD's proxy and guide purposes, which are otherwise left out */
    KeepProxiesAndGuides = BIT(6),

    /** Keep what the source marks invisible, which is otherwise left out */
    KeepInvisible       = BIT(7),

    Default = ForceLeftHanded | FindCompanionMaps
};

ENUM_CLASS_OPERATORS(EMeshImportFlags);

struct IModelImporter
{
    virtual ~IModelImporter() = default;

    /** @return Returns false when the file can't be imported, with OutError saying why */
    virtual bool ImportFromFile(const FStringView& Filename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError) = 0;
    virtual bool MatchExtenstion(const FStringView& FileName) = 0;
};
