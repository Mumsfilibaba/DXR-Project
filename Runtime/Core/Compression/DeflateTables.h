#pragma once
#include "Core/CoreTypes.h"

// What DEFLATE (RFC 1951) has the compressor and the decompressor agree on: a match is 3 to 258 bytes from at most 32 KiB back, its length
// and its distance each a code and the extra bits past the code's base, and the length's codes follow the literals and the end of a block
static constexpr int32 DEFLATE_MIN_MATCH      = 3;
static constexpr int32 DEFLATE_MAX_MATCH      = 258;
static constexpr int32 DEFLATE_LENGTH_CODES   = 29;
static constexpr int32 DEFLATE_DISTANCE_CODES = 30;
static constexpr int32 DEFLATE_END_OF_BLOCK   = 256;
static constexpr int32 DEFLATE_FIRST_LENGTH   = 257;

static constexpr uint16 DEFLATE_LENGTH_BASE[DEFLATE_LENGTH_CODES] =
{
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};

static constexpr uint8 DEFLATE_LENGTH_EXTRA_BITS[DEFLATE_LENGTH_CODES] =
{
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};

static constexpr uint16 DEFLATE_DISTANCE_BASE[DEFLATE_DISTANCE_CODES] =
{
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};

static constexpr uint8 DEFLATE_DISTANCE_EXTRA_BITS[DEFLATE_DISTANCE_CODES] =
{
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};
