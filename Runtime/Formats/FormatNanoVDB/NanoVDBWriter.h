#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"
#include "FormatOpenVDB/OpenVDB.h"

// How a grid of floats or doubles is stored: as floats, quantized per leaf to 4, 8 or 16 bits, or to the fewest of 1, 2, 4, 8 or 16 bits that
// keep every value of the leaf within a tolerance
enum class ENanoVDBPrecision : uint8
{
    Float,
    Fp4,
    Fp8,
    Fp16,
    FpN,
};

struct FNanoVDBOptions
{
    ENanoVDBPrecision Precision = ENanoVDBPrecision::Float;

    /** @brief FpN's largest error; below 0, NanoVDB's own default for the grid's class: a tenth of a level set's background over its half
     *  width of 3, 0.01 for a fog volume, and none for anything else */
    float Tolerance = -1.0f;
};

struct FORMATNANOVDB_API NanoVDB
{
    /** @brief The NanoVDB version written, 32.9.0, packed as NanoVDB packs it: 11 bits of major, 11 of minor and 10 of patch */
    static constexpr uint32 MajorVersion  = 32;
    static constexpr uint32 MinorVersion  = 9;
    static constexpr uint32 PatchVersion  = 0;
    static constexpr uint32 PackedVersion = MajorVersion << 21 | MinorVersion << 10 | PatchVersion;

    /** @brief NanoVDB's grid types, as GridType numbers them */
    static constexpr uint32 TypeFloat   = 1;
    static constexpr uint32 TypeInt32   = 4;
    static constexpr uint32 TypeInt64   = 5;
    static constexpr uint32 TypeVec3f   = 6;
    static constexpr uint32 TypeMask    = 8;
    static constexpr uint32 TypeHalf    = 9;
    static constexpr uint32 TypeBoolean = 11;
    static constexpr uint32 TypeFp4     = 13;
    static constexpr uint32 TypeFp8     = 14;
    static constexpr uint32 TypeFp16    = 15;
    static constexpr uint32 TypeFpN     = 16;

    /** @return Returns the NanoVDB grid type a tree of an OpenVDB value type is written as, or 0 for one it isn't: float, double and half
     *  as floats or quantized, or half as halves; int32 and int64 as themselves; vectors of floats, doubles or ints as float vectors; bool
     *  and mask as themselves */
    NODISCARD static uint32 GetGridType(const FString& ValueType, const FNanoVDBOptions& Options);

    /**
     * @brief A grid as a NanoVDB grid buffer, NanoVDB 32.9's layout byte for byte: the grid and tree headers, the root and its tiles sorted by
     * key, then the upper, lower and leaf nodes breadth first, each with its bounding box and statistics as NanoVDB's GridStats makes them,
     * its checksum disabled. False for a tree whose nodes aren't 5-4-3, a frustum transform, or a point grid; what a written grid loses, such
     * as a quantized grid's infinite values, is added to OutWarnings
     */
    static bool WriteGrid(const FString& Name, const FString& GridClass, const FOpenVDBTransform& Transform, const FOpenVDBTree& Tree, const FNanoVDBOptions& Options,
                          TArray64<uint8>& OutBuffer, FString& OutError, TArray<FString>* OutWarnings = nullptr);
};
