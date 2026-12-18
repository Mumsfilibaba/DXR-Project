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

    Default = ForceLeftHanded
};

ENUM_CLASS_OPERATORS(EMeshImportFlags);

struct IModelImporter
{
    virtual ~IModelImporter() = default;

    /** @return Returns false when the file can't be imported, with OutError saying why */
    virtual bool ImportFromFile(const FStringView& Filename, EMeshImportFlags Flags, FImportScene& OutScene, FString& OutError) = 0;
    virtual bool MatchExtenstion(const FStringView& FileName) = 0;
};
