#pragma once
#include "Core/CoreTypes.h"

// What DEFLATE (RFC 1951) has the compressor and the decompressor agree on: a match is 3 to 258 bytes from at most 32 KiB back, its length
// and its distance each a code and the extra bits past the code's base, and the length's codes follow the literals and the end of a block
static constexpr int32 DeflateMinMatch      = 3;
static constexpr int32 DeflateMaxMatch      = 258;
static constexpr int32 DeflateLengthCodes   = 29;
static constexpr int32 DeflateDistanceCodes = 30;
static constexpr int32 DeflateEndOfBlock    = 256;
static constexpr int32 DeflateFirstLength   = 257;

static constexpr uint16 DeflateLengthBase[DeflateLengthCodes] =
{
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};

static constexpr uint8 DeflateLengthExtraBits[DeflateLengthCodes] =
{
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};

static constexpr uint16 DeflateDistanceBase[DeflateDistanceCodes] =
{
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};

static constexpr uint8 DeflateDistanceExtraBits[DeflateDistanceCodes] =
{
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};
