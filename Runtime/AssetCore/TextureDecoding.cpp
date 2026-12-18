#include "Core/Math/Float.h"
#include "Core/Memory/Memory.h"
#include "AssetCore/TextureDecoding.h"

// Generated from the BPTC chapter (bptc.txt) of the Khronos Data Format Specification, Copyright The Khronos Group Inc., licensed under
// CC-BY 4.0 (https://github.com/KhronosGroup/DataFormat): partition and anchor tables, and BC6H block layouts

static constexpr uint8 BPTCPartitions2[64][16] =
{
    { 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1 },
    { 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1 },
    { 0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1 },
    { 0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 1, 1, 1 },
    { 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 1, 1 },
    { 0, 0, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1 },
    { 0, 0, 0, 1, 0, 0, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1 },
    { 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 1, 0, 1, 1, 1 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 1 },
    { 0, 0, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 },
    { 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 1, 1, 1, 1, 1, 1 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 1, 1 },
    { 0, 0, 0, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1 },
    { 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1 },
    { 0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 1, 0, 1, 1, 1, 1 },
    { 0, 1, 1, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 1, 0 },
    { 0, 1, 1, 1, 0, 0, 1, 1, 0, 0, 0, 1, 0, 0, 0, 0 },
    { 0, 0, 1, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0, 1, 1, 1, 0 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0 },
    { 0, 1, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 0, 1 },
    { 0, 0, 1, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0 },
    { 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0 },
    { 0, 0, 1, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1, 1, 0, 0 },
    { 0, 0, 0, 1, 0, 1, 1, 1, 1, 1, 1, 0, 1, 0, 0, 0 },
    { 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0 },
    { 0, 1, 1, 1, 0, 0, 0, 1, 1, 0, 0, 0, 1, 1, 1, 0 },
    { 0, 0, 1, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 1, 0, 0 },
    { 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1 },
    { 0, 0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1 },
    { 0, 1, 0, 1, 1, 0, 1, 0, 0, 1, 0, 1, 1, 0, 1, 0 },
    { 0, 0, 1, 1, 0, 0, 1, 1, 1, 1, 0, 0, 1, 1, 0, 0 },
    { 0, 0, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 0, 0 },
    { 0, 1, 0, 1, 0, 1, 0, 1, 1, 0, 1, 0, 1, 0, 1, 0 },
    { 0, 1, 1, 0, 1, 0, 0, 1, 0, 1, 1, 0, 1, 0, 0, 1 },
    { 0, 1, 0, 1, 1, 0, 1, 0, 1, 0, 1, 0, 0, 1, 0, 1 },
    { 0, 1, 1, 1, 0, 0, 1, 1, 1, 1, 0, 0, 1, 1, 1, 0 },
    { 0, 0, 0, 1, 0, 0, 1, 1, 1, 1, 0, 0, 1, 0, 0, 0 },
    { 0, 0, 1, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 1, 0, 0 },
    { 0, 0, 1, 1, 1, 0, 1, 1, 1, 1, 0, 1, 1, 1, 0, 0 },
    { 0, 1, 1, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0, 1, 1, 0 },
    { 0, 0, 1, 1, 1, 1, 0, 0, 1, 1, 0, 0, 0, 0, 1, 1 },
    { 0, 1, 1, 0, 0, 1, 1, 0, 1, 0, 0, 1, 1, 0, 0, 1 },
    { 0, 0, 0, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 0, 0, 0 },
    { 0, 1, 0, 0, 1, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0 },
    { 0, 0, 1, 0, 0, 1, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 1, 1, 0, 0, 1, 0 },
    { 0, 0, 0, 0, 0, 1, 0, 0, 1, 1, 1, 0, 0, 1, 0, 0 },
    { 0, 1, 1, 0, 1, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 1 },
    { 0, 0, 1, 1, 0, 1, 1, 0, 1, 1, 0, 0, 1, 0, 0, 1 },
    { 0, 1, 1, 0, 0, 0, 1, 1, 1, 0, 0, 1, 1, 1, 0, 0 },
    { 0, 0, 1, 1, 1, 0, 0, 1, 1, 1, 0, 0, 0, 1, 1, 0 },
    { 0, 1, 1, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 0, 0, 1 },
    { 0, 1, 1, 0, 0, 0, 1, 1, 0, 0, 1, 1, 1, 0, 0, 1 },
    { 0, 1, 1, 1, 1, 1, 1, 0, 1, 0, 0, 0, 0, 0, 0, 1 },
    { 0, 0, 0, 1, 1, 0, 0, 0, 1, 1, 1, 0, 0, 1, 1, 1 },
    { 0, 0, 0, 0, 1, 1, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1 },
    { 0, 0, 1, 1, 0, 0, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0 },
    { 0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0 },
    { 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 1, 1, 0, 1, 1, 1 },
};

static constexpr uint8 BPTCPartitions3[64][16] =
{
    { 0, 0, 1, 1, 0, 0, 1, 1, 0, 2, 2, 1, 2, 2, 2, 2 },
    { 0, 0, 0, 1, 0, 0, 1, 1, 2, 2, 1, 1, 2, 2, 2, 1 },
    { 0, 0, 0, 0, 2, 0, 0, 1, 2, 2, 1, 1, 2, 2, 1, 1 },
    { 0, 2, 2, 2, 0, 0, 2, 2, 0, 0, 1, 1, 0, 1, 1, 1 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 2, 2, 1, 1, 2, 2 },
    { 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 2, 2, 0, 0, 2, 2 },
    { 0, 0, 2, 2, 0, 0, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1 },
    { 0, 0, 1, 1, 0, 0, 1, 1, 2, 2, 1, 1, 2, 2, 1, 1 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2 },
    { 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2 },
    { 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2 },
    { 0, 0, 1, 2, 0, 0, 1, 2, 0, 0, 1, 2, 0, 0, 1, 2 },
    { 0, 1, 1, 2, 0, 1, 1, 2, 0, 1, 1, 2, 0, 1, 1, 2 },
    { 0, 1, 2, 2, 0, 1, 2, 2, 0, 1, 2, 2, 0, 1, 2, 2 },
    { 0, 0, 1, 1, 0, 1, 1, 2, 1, 1, 2, 2, 1, 2, 2, 2 },
    { 0, 0, 1, 1, 2, 0, 0, 1, 2, 2, 0, 0, 2, 2, 2, 0 },
    { 0, 0, 0, 1, 0, 0, 1, 1, 0, 1, 1, 2, 1, 1, 2, 2 },
    { 0, 1, 1, 1, 0, 0, 1, 1, 2, 0, 0, 1, 2, 2, 0, 0 },
    { 0, 0, 0, 0, 1, 1, 2, 2, 1, 1, 2, 2, 1, 1, 2, 2 },
    { 0, 0, 2, 2, 0, 0, 2, 2, 0, 0, 2, 2, 1, 1, 1, 1 },
    { 0, 1, 1, 1, 0, 1, 1, 1, 0, 2, 2, 2, 0, 2, 2, 2 },
    { 0, 0, 0, 1, 0, 0, 0, 1, 2, 2, 2, 1, 2, 2, 2, 1 },
    { 0, 0, 0, 0, 0, 0, 1, 1, 0, 1, 2, 2, 0, 1, 2, 2 },
    { 0, 0, 0, 0, 1, 1, 0, 0, 2, 2, 1, 0, 2, 2, 1, 0 },
    { 0, 1, 2, 2, 0, 1, 2, 2, 0, 0, 1, 1, 0, 0, 0, 0 },
    { 0, 0, 1, 2, 0, 0, 1, 2, 1, 1, 2, 2, 2, 2, 2, 2 },
    { 0, 1, 1, 0, 1, 2, 2, 1, 1, 2, 2, 1, 0, 1, 1, 0 },
    { 0, 0, 0, 0, 0, 1, 1, 0, 1, 2, 2, 1, 1, 2, 2, 1 },
    { 0, 0, 2, 2, 1, 1, 0, 2, 1, 1, 0, 2, 0, 0, 2, 2 },
    { 0, 1, 1, 0, 0, 1, 1, 0, 2, 0, 0, 2, 2, 2, 2, 2 },
    { 0, 0, 1, 1, 0, 1, 2, 2, 0, 1, 2, 2, 0, 0, 1, 1 },
    { 0, 0, 0, 0, 2, 0, 0, 0, 2, 2, 1, 1, 2, 2, 2, 1 },
    { 0, 0, 0, 0, 0, 0, 0, 2, 1, 1, 2, 2, 1, 2, 2, 2 },
    { 0, 2, 2, 2, 0, 0, 2, 2, 0, 0, 1, 2, 0, 0, 1, 1 },
    { 0, 0, 1, 1, 0, 0, 1, 2, 0, 0, 2, 2, 0, 2, 2, 2 },
    { 0, 1, 2, 0, 0, 1, 2, 0, 0, 1, 2, 0, 0, 1, 2, 0 },
    { 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 0, 0, 0, 0 },
    { 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0 },
    { 0, 1, 2, 0, 2, 0, 1, 2, 1, 2, 0, 1, 0, 1, 2, 0 },
    { 0, 0, 1, 1, 2, 2, 0, 0, 1, 1, 2, 2, 0, 0, 1, 1 },
    { 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 0, 0, 0, 0, 1, 1 },
    { 0, 1, 0, 1, 0, 1, 0, 1, 2, 2, 2, 2, 2, 2, 2, 2 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 2, 1, 2, 1, 2, 1, 2, 1 },
    { 0, 0, 2, 2, 1, 1, 2, 2, 0, 0, 2, 2, 1, 1, 2, 2 },
    { 0, 0, 2, 2, 0, 0, 1, 1, 0, 0, 2, 2, 0, 0, 1, 1 },
    { 0, 2, 2, 0, 1, 2, 2, 1, 0, 2, 2, 0, 1, 2, 2, 1 },
    { 0, 1, 0, 1, 2, 2, 2, 2, 2, 2, 2, 2, 0, 1, 0, 1 },
    { 0, 0, 0, 0, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1 },
    { 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 2, 2, 2, 2 },
    { 0, 2, 2, 2, 0, 1, 1, 1, 0, 2, 2, 2, 0, 1, 1, 1 },
    { 0, 0, 0, 2, 1, 1, 1, 2, 0, 0, 0, 2, 1, 1, 1, 2 },
    { 0, 0, 0, 0, 2, 1, 1, 2, 2, 1, 1, 2, 2, 1, 1, 2 },
    { 0, 2, 2, 2, 0, 1, 1, 1, 0, 1, 1, 1, 0, 2, 2, 2 },
    { 0, 0, 0, 2, 1, 1, 1, 2, 1, 1, 1, 2, 0, 0, 0, 2 },
    { 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 2, 2, 2, 2 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 2, 1, 1, 2, 2, 1, 1, 2 },
    { 0, 1, 1, 0, 0, 1, 1, 0, 2, 2, 2, 2, 2, 2, 2, 2 },
    { 0, 0, 2, 2, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 2, 2 },
    { 0, 0, 2, 2, 1, 1, 2, 2, 1, 1, 2, 2, 0, 0, 2, 2 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 1, 1, 2 },
    { 0, 0, 0, 2, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 1 },
    { 0, 2, 2, 2, 1, 2, 2, 2, 0, 2, 2, 2, 1, 2, 2, 2 },
    { 0, 1, 0, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2 },
    { 0, 1, 1, 1, 2, 0, 1, 1, 2, 2, 0, 1, 2, 2, 2, 0 },
};

static constexpr uint8 BPTCAnchors2[64] =
{
    15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
    15,  2,  8,  2,  2,  8,  8, 15,  2,  8,  2,  2,  8,  8,  2,  2,
    15, 15,  6,  8,  2,  8, 15, 15,  2,  8,  2,  2,  2, 15, 15,  6,
     6,  2,  6,  8, 15, 15,  2,  2, 15, 15, 15, 15, 15,  2,  2, 15,
};

static constexpr uint8 BPTCAnchors32[64] =
{
     3,  3, 15, 15,  8,  3, 15, 15,  8,  8,  6,  6,  6,  5,  3,  3,
     3,  3,  8, 15,  3,  3,  6, 10,  5,  8,  8,  6,  8,  5, 15, 15,
     8, 15,  3,  5,  6, 10,  8, 15, 15,  3, 15,  5, 15, 15, 15, 15,
     3, 15,  5,  5,  5,  8,  5, 10,  5, 10,  8, 13, 15, 12,  3,  3,
};

static constexpr uint8 BPTCAnchors33[64] =
{
    15,  8,  8,  3, 15, 15,  3,  8, 15, 15, 15, 15, 15, 15, 15,  8,
    15,  8, 15,  3, 15,  8, 15,  8,  3, 15,  6, 10, 15, 15, 10,  8,
    15,  3, 15, 10, 10,  8,  9, 10,  6, 15,  8, 15,  3,  6,  6,  8,
    15,  3, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,  3, 15, 15,  8,
};

// A field moves bits of the block, LSB first, into Variable from bit Last toward bit First: 0 is the mode, 1 the partition, then R, G and B of endpoints 0 to 3
struct FBC6HField
{
    uint8 Variable;
    uint8 First;
    uint8 Last;
};

struct FBC6HLayout
{
    uint8       Mode;
    uint8       NumFields;
    FBC6HField Fields[32];
};

static constexpr FBC6HLayout BC6HLayouts[] =
{
    { 0, 21, { { 0, 1, 0 }, { 9, 4, 4 }, { 10, 4, 4 }, { 13, 4, 4 }, { 2, 9, 0 }, { 3, 9, 0 }, { 4, 9, 0 }, { 5, 4, 0 }, { 12, 4, 4 }, { 9, 3, 0 }, { 6, 4, 0 }, { 13, 0, 0 }, { 12, 3, 0 }, { 7, 4, 0 }, { 13, 1, 1 }, { 10, 3, 0 }, { 8, 4, 0 }, { 13, 2, 2 }, { 11, 4, 0 }, { 13, 3, 3 }, { 1, 4, 0 } } },
    { 1, 25, { { 0, 1, 0 }, { 9, 5, 5 }, { 12, 4, 4 }, { 12, 5, 5 }, { 2, 6, 0 }, { 13, 0, 0 }, { 13, 1, 1 }, { 10, 4, 4 }, { 3, 6, 0 }, { 10, 5, 5 }, { 13, 2, 2 }, { 9, 4, 4 }, { 4, 6, 0 }, { 13, 3, 3 }, { 13, 5, 5 }, { 13, 4, 4 }, { 5, 5, 0 }, { 9, 3, 0 }, { 6, 5, 0 }, { 12, 3, 0 }, { 7, 5, 0 }, { 10, 3, 0 }, { 8, 5, 0 }, { 11, 5, 0 }, { 1, 4, 0 } } },
    { 2, 20, { { 0, 4, 0 }, { 2, 9, 0 }, { 3, 9, 0 }, { 4, 9, 0 }, { 5, 4, 0 }, { 2, 10, 10 }, { 9, 3, 0 }, { 6, 3, 0 }, { 3, 10, 10 }, { 13, 0, 0 }, { 12, 3, 0 }, { 7, 3, 0 }, { 4, 10, 10 }, { 13, 1, 1 }, { 10, 3, 0 }, { 8, 4, 0 }, { 13, 2, 2 }, { 11, 4, 0 }, { 13, 3, 3 }, { 1, 4, 0 } } },
    { 6, 22, { { 0, 4, 0 }, { 2, 9, 0 }, { 3, 9, 0 }, { 4, 9, 0 }, { 5, 3, 0 }, { 2, 10, 10 }, { 12, 4, 4 }, { 9, 3, 0 }, { 6, 4, 0 }, { 3, 10, 10 }, { 12, 3, 0 }, { 7, 3, 0 }, { 4, 10, 10 }, { 13, 1, 1 }, { 10, 3, 0 }, { 8, 3, 0 }, { 13, 0, 0 }, { 13, 2, 2 }, { 11, 3, 0 }, { 9, 4, 4 }, { 13, 3, 3 }, { 1, 4, 0 } } },
    { 10, 22, { { 0, 4, 0 }, { 2, 9, 0 }, { 3, 9, 0 }, { 4, 9, 0 }, { 5, 3, 0 }, { 2, 10, 10 }, { 10, 4, 4 }, { 9, 3, 0 }, { 6, 3, 0 }, { 3, 10, 10 }, { 13, 0, 0 }, { 12, 3, 0 }, { 7, 4, 0 }, { 4, 10, 10 }, { 10, 3, 0 }, { 8, 3, 0 }, { 13, 1, 1 }, { 13, 2, 2 }, { 11, 3, 0 }, { 13, 4, 4 }, { 13, 3, 3 }, { 1, 4, 0 } } },
    { 14, 21, { { 0, 4, 0 }, { 2, 8, 0 }, { 10, 4, 4 }, { 3, 8, 0 }, { 9, 4, 4 }, { 4, 8, 0 }, { 13, 4, 4 }, { 5, 4, 0 }, { 12, 4, 4 }, { 9, 3, 0 }, { 6, 4, 0 }, { 13, 0, 0 }, { 12, 3, 0 }, { 7, 4, 0 }, { 13, 1, 1 }, { 10, 3, 0 }, { 8, 4, 0 }, { 13, 2, 2 }, { 11, 4, 0 }, { 13, 3, 3 }, { 1, 4, 0 } } },
    { 18, 21, { { 0, 4, 0 }, { 2, 7, 0 }, { 12, 4, 4 }, { 10, 4, 4 }, { 3, 7, 0 }, { 13, 2, 2 }, { 9, 4, 4 }, { 4, 7, 0 }, { 13, 3, 3 }, { 13, 4, 4 }, { 5, 5, 0 }, { 9, 3, 0 }, { 6, 4, 0 }, { 13, 0, 0 }, { 12, 3, 0 }, { 7, 4, 0 }, { 13, 1, 1 }, { 10, 3, 0 }, { 8, 5, 0 }, { 11, 5, 0 }, { 1, 4, 0 } } },
    { 22, 23, { { 0, 4, 0 }, { 2, 7, 0 }, { 13, 0, 0 }, { 10, 4, 4 }, { 3, 7, 0 }, { 9, 5, 5 }, { 9, 4, 4 }, { 4, 7, 0 }, { 12, 5, 5 }, { 13, 4, 4 }, { 5, 4, 0 }, { 12, 4, 4 }, { 9, 3, 0 }, { 6, 5, 0 }, { 12, 3, 0 }, { 7, 4, 0 }, { 13, 1, 1 }, { 10, 3, 0 }, { 8, 4, 0 }, { 13, 2, 2 }, { 11, 4, 0 }, { 13, 3, 3 }, { 1, 4, 0 } } },
    { 26, 23, { { 0, 4, 0 }, { 2, 7, 0 }, { 13, 1, 1 }, { 10, 4, 4 }, { 3, 7, 0 }, { 10, 5, 5 }, { 9, 4, 4 }, { 4, 7, 0 }, { 13, 5, 5 }, { 13, 4, 4 }, { 5, 4, 0 }, { 12, 4, 4 }, { 9, 3, 0 }, { 6, 4, 0 }, { 13, 0, 0 }, { 12, 3, 0 }, { 7, 5, 0 }, { 10, 3, 0 }, { 8, 4, 0 }, { 13, 2, 2 }, { 11, 4, 0 }, { 13, 3, 3 }, { 1, 4, 0 } } },
    { 30, 25, { { 0, 4, 0 }, { 2, 5, 0 }, { 12, 4, 4 }, { 13, 0, 0 }, { 13, 1, 1 }, { 10, 4, 4 }, { 3, 5, 0 }, { 9, 5, 5 }, { 10, 5, 5 }, { 13, 2, 2 }, { 9, 4, 4 }, { 4, 5, 0 }, { 12, 5, 5 }, { 13, 3, 3 }, { 13, 5, 5 }, { 13, 4, 4 }, { 5, 5, 0 }, { 9, 3, 0 }, { 6, 5, 0 }, { 12, 3, 0 }, { 7, 5, 0 }, { 10, 3, 0 }, { 8, 5, 0 }, { 11, 5, 0 }, { 1, 4, 0 } } },
    { 3, 7, { { 0, 4, 0 }, { 2, 9, 0 }, { 3, 9, 0 }, { 4, 9, 0 }, { 5, 9, 0 }, { 6, 9, 0 }, { 7, 9, 0 } } },
    { 7, 10, { { 0, 4, 0 }, { 2, 9, 0 }, { 3, 9, 0 }, { 4, 9, 0 }, { 5, 8, 0 }, { 2, 10, 10 }, { 6, 8, 0 }, { 3, 10, 10 }, { 7, 8, 0 }, { 4, 10, 10 } } },
    { 11, 10, { { 0, 4, 0 }, { 2, 9, 0 }, { 3, 9, 0 }, { 4, 9, 0 }, { 5, 7, 0 }, { 2, 10, 11 }, { 6, 7, 0 }, { 3, 10, 11 }, { 7, 7, 0 }, { 4, 10, 11 } } },
    { 15, 10, { { 0, 4, 0 }, { 2, 9, 0 }, { 3, 9, 0 }, { 4, 9, 0 }, { 5, 3, 0 }, { 2, 10, 15 }, { 6, 3, 0 }, { 3, 10, 15 }, { 7, 3, 0 }, { 4, 10, 15 } } },
};

// The BC7 modes' fields, in the order the Khronos Data Format Specification lists them
struct FBC7Mode
{
    uint8 NumSubsets;
    uint8 PartitionBits;
    uint8 RotationBits;
    uint8 IndexSelectionBits;
    uint8 ColorBits;
    uint8 AlphaBits;
    uint8 EndpointPBits;
    uint8 SharedPBits;
    uint8 IndexBits;
    uint8 SecondaryIndexBits;
};

static constexpr FBC7Mode BC7Modes[8] =
{
    { 3, 4, 0, 0, 4, 0, 1, 0, 3, 0 },
    { 2, 6, 0, 0, 6, 0, 0, 1, 3, 0 },
    { 3, 6, 0, 0, 5, 0, 0, 0, 2, 0 },
    { 2, 6, 0, 0, 7, 0, 1, 0, 2, 0 },
    { 1, 0, 2, 1, 5, 6, 0, 0, 2, 3 },
    { 1, 0, 2, 0, 7, 8, 0, 0, 2, 2 },
    { 1, 0, 0, 0, 7, 7, 1, 0, 4, 0 },
    { 2, 6, 0, 0, 5, 5, 1, 0, 2, 0 },
};

// The BC6H modes by their mode number: whether the other endpoints are deltas from the first, the partition bits, the endpoint bits and
// the delta bits of R, G and B
struct FBC6HMode
{
    uint8 Mode;
    bool  bTransformed;
    uint8 PartitionBits;
    uint8 EndpointBits;
    uint8 DeltaBits[3];
};

static constexpr FBC6HMode BC6HModes[] =
{
    {  0, true,  5, 10, {  5,  5,  5 } },
    {  1, true,  5,  7, {  6,  6,  6 } },
    {  2, true,  5, 11, {  5,  4,  4 } },
    {  6, true,  5, 11, {  4,  5,  4 } },
    { 10, true,  5, 11, {  4,  4,  5 } },
    { 14, true,  5,  9, {  5,  5,  5 } },
    { 18, true,  5,  8, {  6,  5,  5 } },
    { 22, true,  5,  8, {  5,  6,  5 } },
    { 26, true,  5,  8, {  5,  5,  6 } },
    { 30, false, 5,  6, {  6,  6,  6 } },
    {  3, false, 0, 10, { 10, 10, 10 } },
    {  7, true,  0, 11, {  9,  9,  9 } },
    { 11, true,  0, 12, {  8,  8,  8 } },
    { 15, true,  0, 16, {  4,  4,  4 } },
};

static constexpr uint8 BPTCWeights2[4]  = { 0, 21, 43, 64 };
static constexpr uint8 BPTCWeights3[8]  = { 0, 9, 18, 27, 37, 46, 55, 64 };
static constexpr uint8 BPTCWeights4[16] = { 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 };

static constexpr int32 BlockTexels = TextureAssets::BlockSize * TextureAssets::BlockSize;

// Reads a 128-bit block's bits from the lowest up
class FBlockBitReader
{
public:
    explicit FBlockBitReader(const uint8* Block)
        : Bits()
        , Offset(0)
    {
        Memory::Memcpy(Bits, Block, sizeof(Bits));
    }

    uint32 Read(uint32 NumBits)
    {
        uint32 Value = 0;
        for (uint32 Bit = 0; Bit < NumBits; ++Bit, ++Offset)
        {
            Value |= static_cast<uint32>((Bits[Offset >> 6] >> (Offset & 63)) & 1u) << Bit;
        }

        return Value;
    }

    void Seek(uint32 InOffset)
    {
        Offset = InOffset;
    }

private:
    uint64 Bits[2];
    uint32 Offset;
};

static uint32 GetBPTCWeight(uint32 IndexBits, uint32 Index)
{
    switch (IndexBits)
    {
        case 2:  return BPTCWeights2[Index];
        case 3:  return BPTCWeights3[Index];
        default: return BPTCWeights4[Index];
    }
}

static uint32 GetBPTCSubset(uint32 NumSubsets, uint32 Partition, uint32 Texel)
{
    if (NumSubsets == 1)
    {
        return 0;
    }

    return NumSubsets == 2 ? BPTCPartitions2[Partition][Texel] : BPTCPartitions3[Partition][Texel];
}

// The texel of a subset whose index has its top bit left out, as it is always zero
static uint32 GetBPTCAnchor(uint32 NumSubsets, uint32 Partition, uint32 Subset)
{
    if (Subset == 0)
    {
        return 0;
    }

    if (NumSubsets == 2)
    {
        return BPTCAnchors2[Partition];
    }

    return Subset == 1 ? BPTCAnchors32[Partition] : BPTCAnchors33[Partition];
}

static uint32 InterpolateBPTC(uint32 Endpoint0, uint32 Endpoint1, uint32 Weight)
{
    return ((64 - Weight) * Endpoint0 + Weight * Endpoint1 + 32) >> 6;
}

static float LinearizeSRGB(uint8 Value)
{
    static const TArray<float> Table = []()
    {
        TArray<float> Values;
        Values.Reserve(256);
        for (int32 Index = 0; Index < 256; ++Index)
        {
            const double Encoded = double(Index) / 255.0;
            Values.Add(static_cast<float>(Encoded <= 0.04045 ? Encoded / 12.92 : Math::Pow((Encoded + 0.055) / 1.055, 2.4)));
        }

        return Values;
    }();

    return Table[Value];
}

static float WidenHalf(uint16 Bits)
{
    FFloat16 Half;
    Half.Encoded = Bits;
    return Half.GetFloat();
}

static int32 SignExtend(int32 Value, uint32 Bits)
{
    const int32 Shift = 32 - static_cast<int32>(Bits);
    return (Value << Shift) >> Shift;
}

static int32 UnquantizeBC6H(int32 Value, uint32 Bits)
{
    if (Bits >= 15)
    {
        return Value;
    }

    if (Value == 0)
    {
        return 0;
    }

    if (Value == static_cast<int32>((1u << Bits) - 1u))
    {
        return 0xFFFF;
    }

    return ((Value << 15) + 0x4000) >> (Bits - 1);
}

void TextureDecoding::DecodeBC4Block(const uint8* Block, float (&OutTexels)[16])
{
    const float Red0 = static_cast<float>(Block[0]) / 255.0f;
    const float Red1 = static_cast<float>(Block[1]) / 255.0f;

    float Palette[8];
    Palette[0] = Red0;
    Palette[1] = Red1;

    if (Block[0] > Block[1])
    {
        for (int32 Index = 2; Index < 8; ++Index)
        {
            Palette[Index] = (static_cast<float>(8 - Index) * Red0 + static_cast<float>(Index - 1) * Red1) / 7.0f;
        }
    }
    else
    {
        for (int32 Index = 2; Index < 6; ++Index)
        {
            Palette[Index] = (static_cast<float>(6 - Index) * Red0 + static_cast<float>(Index - 1) * Red1) / 5.0f;
        }

        Palette[6] = 0.0f;
        Palette[7] = 1.0f;
    }

    uint64 Codes = 0;
    for (int32 Byte = 0; Byte < 6; ++Byte)
    {
        Codes |= static_cast<uint64>(Block[2 + Byte]) << (8 * Byte);
    }

    for (int32 Texel = 0; Texel < BlockTexels; ++Texel)
    {
        OutTexels[Texel] = Palette[(Codes >> (3 * Texel)) & 7u];
    }
}

void TextureDecoding::DecodeBC6HBlock(const uint8* Block, uint16 (&OutTexels)[16][3])
{
    FBlockBitReader Reader(Block);

    uint32 ModeNumber = Reader.Read(2);
    if (ModeNumber >= 2)
    {
        Reader.Seek(0);
        ModeNumber = Reader.Read(5);
    }

    const FBC6HMode*   Mode   = nullptr;
    const FBC6HLayout* Layout = nullptr;
    for (int32 Index = 0; Index < static_cast<int32>(ARRAY_COUNT(BC6HModes)); ++Index)
    {
        Mode   = BC6HModes[Index].Mode == ModeNumber ? &BC6HModes[Index] : Mode;
        Layout = BC6HLayouts[Index].Mode == ModeNumber ? &BC6HLayouts[Index] : Layout;
    }

    // Reserved modes decode to black
    Memory::Memzero(OutTexels, sizeof(OutTexels));
    if (!Mode || !Layout)
    {
        return;
    }

    // The mode, the partition, then R, G and B of endpoints 0 to 3
    int32 Variables[14] = {};
    Reader.Seek(0);
    for (uint32 FieldIndex = 0; FieldIndex < Layout->NumFields; ++FieldIndex)
    {
        const FBC6HField& Field = Layout->Fields[FieldIndex];
        const int32       Step  = Field.First >= Field.Last ? 1 : -1;
        for (int32 Bit = Field.Last;; Bit += Step)
        {
            Variables[Field.Variable] |= static_cast<int32>(Reader.Read(1)) << Bit;
            if (Bit == Field.First)
            {
                break;
            }
        }
    }

    const uint32 NumSubsets   = Mode->PartitionBits != 0 ? 2 : 1;
    const uint32 Partition    = static_cast<uint32>(Variables[1]);
    const int32  EndpointMask = static_cast<int32>((1u << Mode->EndpointBits) - 1u);

    int32 Endpoints[4][3];
    for (uint32 Endpoint = 0; Endpoint < NumSubsets * 2; ++Endpoint)
    {
        for (uint32 Channel = 0; Channel < 3; ++Channel)
        {
            int32 Value = Variables[2 + Endpoint * 3 + Channel];
            if (Mode->bTransformed && Endpoint > 0)
            {
                Value = (Variables[2 + Channel] + SignExtend(Value, Mode->DeltaBits[Channel])) & EndpointMask;
            }

            Endpoints[Endpoint][Channel] = UnquantizeBC6H(Value, Mode->EndpointBits);
        }
    }

    const uint32 IndexBits = NumSubsets == 2 ? 3 : 4;
    Reader.Seek(NumSubsets == 2 ? 82 : 65);

    for (uint32 Texel = 0; Texel < BlockTexels; ++Texel)
    {
        const uint32 Subset  = NumSubsets == 2 ? BPTCPartitions2[Partition][Texel] : 0;
        const bool   bAnchor = Texel == GetBPTCAnchor(NumSubsets, Partition, Subset);
        const uint32 Index   = Reader.Read(IndexBits - (bAnchor ? 1 : 0));
        const uint32 Weight  = GetBPTCWeight(IndexBits, Index);

        for (uint32 Channel = 0; Channel < 3; ++Channel)
        {
            const int32 Interpolated = ((64 - static_cast<int32>(Weight)) * Endpoints[Subset * 2][Channel] + static_cast<int32>(Weight) * Endpoints[Subset * 2 + 1][Channel] + 32) >> 6;
            OutTexels[Texel][Channel] = static_cast<uint16>((Interpolated * 31) >> 6);
        }
    }
}

void TextureDecoding::DecodeBC7Block(const uint8* Block, uint8 (&OutTexels)[16][4])
{
    uint32 ModeIndex = 0;
    while (ModeIndex < 8 && (Block[0] & (1u << ModeIndex)) == 0)
    {
        ++ModeIndex;
    }

    // A block whose low byte is zero is reserved and decodes to zero
    Memory::Memzero(OutTexels, sizeof(OutTexels));
    if (ModeIndex == 8)
    {
        return;
    }

    const FBC7Mode& Mode = BC7Modes[ModeIndex];

    FBlockBitReader Reader(Block);
    Reader.Read(ModeIndex + 1);

    const uint32 Partition      = Reader.Read(Mode.PartitionBits);
    const uint32 Rotation       = Reader.Read(Mode.RotationBits);
    const uint32 IndexSelection = Reader.Read(Mode.IndexSelectionBits);
    const uint32 NumEndpoints   = Mode.NumSubsets * 2u;

    // Each channel stores every endpoint of every subset in turn, colour before alpha
    uint32 Endpoints[6][4] = {};
    for (uint32 Channel = 0; Channel < 3; ++Channel)
    {
        for (uint32 Endpoint = 0; Endpoint < NumEndpoints; ++Endpoint)
        {
            Endpoints[Endpoint][Channel] = Reader.Read(Mode.ColorBits);
        }
    }

    for (uint32 Endpoint = 0; Endpoint < NumEndpoints; ++Endpoint)
    {
        Endpoints[Endpoint][3] = Mode.AlphaBits != 0 ? Reader.Read(Mode.AlphaBits) : 255u;
    }

    // P-bits sit below the stored bits, one per endpoint or one shared by a subset's two
    uint32 PBits[6] = {};
    for (uint32 Endpoint = 0; Endpoint < NumEndpoints && Mode.EndpointPBits != 0; ++Endpoint)
    {
        PBits[Endpoint] = Reader.Read(1);
    }

    for (uint32 Subset = 0; Subset < Mode.NumSubsets && Mode.SharedPBits != 0; ++Subset)
    {
        PBits[Subset * 2] = PBits[Subset * 2 + 1] = Reader.Read(1);
    }

    const bool bHasPBits = Mode.EndpointPBits != 0 || Mode.SharedPBits != 0;
    for (uint32 Endpoint = 0; Endpoint < NumEndpoints; ++Endpoint)
    {
        for (uint32 Channel = 0; Channel < 4; ++Channel)
        {
            uint32 Bits = Channel < 3 ? Mode.ColorBits : Mode.AlphaBits;
            if (Bits == 0)
            {
                continue;
            }

            uint32 Value = Endpoints[Endpoint][Channel];
            if (bHasPBits)
            {
                Value = (Value << 1) | PBits[Endpoint];
                ++Bits;
            }

            // The stored bits become the top of the byte, and the top bits fill the rest
            Value <<= 8 - Bits;
            Endpoints[Endpoint][Channel] = Value | (Value >> Bits);
        }
    }

    uint32 PrimaryIndices[16];
    for (uint32 Texel = 0; Texel < BlockTexels; ++Texel)
    {
        const uint32 Subset = GetBPTCSubset(Mode.NumSubsets, Partition, Texel);
        PrimaryIndices[Texel] = Reader.Read(Mode.IndexBits - (Texel == GetBPTCAnchor(Mode.NumSubsets, Partition, Subset) ? 1u : 0u));
    }

    uint32 SecondaryIndices[16] = {};
    for (uint32 Texel = 0; Texel < BlockTexels && Mode.SecondaryIndexBits != 0; ++Texel)
    {
        SecondaryIndices[Texel] = Reader.Read(Mode.SecondaryIndexBits - (Texel == 0 ? 1u : 0u));
    }

    for (uint32 Texel = 0; Texel < BlockTexels; ++Texel)
    {
        const uint32  Subset    = GetBPTCSubset(Mode.NumSubsets, Partition, Texel);
        const uint32* Endpoint0 = Endpoints[Subset * 2];
        const uint32* Endpoint1 = Endpoints[Subset * 2 + 1];

        uint32 ColorIndex = PrimaryIndices[Texel];
        uint32 ColorBits  = Mode.IndexBits;
        uint32 AlphaIndex = PrimaryIndices[Texel];
        uint32 AlphaBits  = Mode.IndexBits;

        // The index selection bit swaps which indices colour and alpha take
        if (Mode.SecondaryIndexBits != 0 && IndexSelection != 0)
        {
            ColorIndex = SecondaryIndices[Texel];
            ColorBits  = Mode.SecondaryIndexBits;
        }
        else if (Mode.SecondaryIndexBits != 0)
        {
            AlphaIndex = SecondaryIndices[Texel];
            AlphaBits  = Mode.SecondaryIndexBits;
        }

        for (uint32 Channel = 0; Channel < 4; ++Channel)
        {
            const uint32 Weight = Channel < 3 ? GetBPTCWeight(ColorBits, ColorIndex) : GetBPTCWeight(AlphaBits, AlphaIndex);
            OutTexels[Texel][Channel] = static_cast<uint8>(InterpolateBPTC(Endpoint0[Channel], Endpoint1[Channel], Weight));
        }

        if (Rotation != 0)
        {
            const uint8 Alpha = OutTexels[Texel][3];
            OutTexels[Texel][3]            = OutTexels[Texel][Rotation - 1];
            OutTexels[Texel][Rotation - 1] = Alpha;
        }
    }
}

bool TextureDecoding::DecodeChannel(const FTextureAssetData& Texture, int32 MipIndex, uint32 Channel, TArray<float>& OutValues)
{
    if (!Texture.Mips.IsValidIndex(MipIndex) || Channel > 3)
    {
        return false;
    }

    const FTextureMip& Mip    = Texture.Mips[MipIndex];
    const int32        Width  = Mip.Width;
    const int32        Height = Mip.Height;

    if (Width <= 0 || Height <= 0 || int64(Mip.Data.Size()) < TextureAssets::GetMipSize(Texture.Format, Width, Height))
    {
        return false;
    }

    OutValues.Resize(Width * Height);

    const uint8* Data        = Mip.Data.Data();
    const bool   bLinearize  = Texture.bSRGB && Channel < 3;
    const float  MissingValue = Channel == 3 ? 1.0f : 0.0f;

    switch (Texture.Format)
    {
        case ETextureFormat::R8_UNorm:
        {
            for (int32 Index = 0; Index < Width * Height; ++Index)
            {
                OutValues[Index] = Channel == 0 ? static_cast<float>(Data[Index]) / 255.0f : MissingValue;
            }

            return true;
        }

        case ETextureFormat::R8G8B8A8_UNorm:
        {
            for (int32 Index = 0; Index < Width * Height; ++Index)
            {
                const uint8 Value = Data[Index * 4 + Channel];
                OutValues[Index] = bLinearize ? LinearizeSRGB(Value) : static_cast<float>(Value) / 255.0f;
            }

            return true;
        }

        case ETextureFormat::R16G16B16A16_Float:
        {
            for (int32 Index = 0; Index < Width * Height; ++Index)
            {
                uint16 Bits = 0;
                Memory::Memcpy(&Bits, Data + (Index * 4 + Channel) * sizeof(uint16), sizeof(uint16));
                OutValues[Index] = WidenHalf(Bits);
            }

            return true;
        }

        case ETextureFormat::BC4_UNorm:
        case ETextureFormat::BC5_UNorm:
        case ETextureFormat::BC6H_UF16:
        case ETextureFormat::BC7_UNorm:
        {
            const int32 BlockBytes = TextureAssets::GetElementSize(Texture.Format);
            const int32 BlocksX    = (Width + TextureAssets::BlockSize - 1) / TextureAssets::BlockSize;
            const int32 BlocksY    = TextureAssets::GetNumRows(Texture.Format, Height);

            for (int32 BlockY = 0; BlockY < BlocksY; ++BlockY)
            {
                for (int32 BlockX = 0; BlockX < BlocksX; ++BlockX)
                {
                    const uint8* Block = Data + (int64(BlockY) * BlocksX + BlockX) * BlockBytes;

                    float Texels[16];
                    if (Texture.Format == ETextureFormat::BC4_UNorm || Texture.Format == ETextureFormat::BC5_UNorm)
                    {
                        const bool bSecondChannel = Texture.Format == ETextureFormat::BC5_UNorm && Channel == 1;
                        if (Channel == 0 || bSecondChannel)
                        {
                            DecodeBC4Block(Block + (bSecondChannel ? 8 : 0), Texels);
                        }
                        else
                        {
                            for (float& Texel : Texels)
                            {
                                Texel = MissingValue;
                            }
                        }
                    }
                    else if (Texture.Format == ETextureFormat::BC6H_UF16)
                    {
                        uint16 Halves[16][3];
                        DecodeBC6HBlock(Block, Halves);
                        for (int32 Texel = 0; Texel < BlockTexels; ++Texel)
                        {
                            Texels[Texel] = Channel < 3 ? WidenHalf(Halves[Texel][Channel]) : 1.0f;
                        }
                    }
                    else
                    {
                        uint8 Colors[16][4];
                        DecodeBC7Block(Block, Colors);
                        for (int32 Texel = 0; Texel < BlockTexels; ++Texel)
                        {
                            const uint8 Value = Colors[Texel][Channel];
                            Texels[Texel] = bLinearize ? LinearizeSRGB(Value) : static_cast<float>(Value) / 255.0f;
                        }
                    }

                    for (int32 Texel = 0; Texel < BlockTexels; ++Texel)
                    {
                        const int32 X = BlockX * TextureAssets::BlockSize + Texel % TextureAssets::BlockSize;
                        const int32 Y = BlockY * TextureAssets::BlockSize + Texel / TextureAssets::BlockSize;
                        if (X < Width && Y < Height)
                        {
                            OutValues[Y * Width + X] = Texels[Texel];
                        }
                    }
                }
            }

            return true;
        }

        default:
        {
            return false;
        }
    }
}
