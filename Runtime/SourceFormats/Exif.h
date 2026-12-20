#pragma once
#include "Core/Containers/String.h"

struct SOURCEFORMATS_API Exif
{
    /**
     * @brief The orientation tag of an Exif block's first IFD: 1 as stored, 2 to 8 mirrored or turned as the Exif specification lists them
     * @param Data The block from its TIFF header ("II" or "MM"), as JPEG's APP1 after "Exif\0\0" and PNG's eXIf hold it
     * @return Returns 1 to 8, or 0 when the block names no valid orientation
     */
    NODISCARD static uint16 ReadOrientation(const uint8* Data, uint64 Size);

    /** @return Returns what an orientation does to the stored image, such as "turned 90 degrees clockwise", for a warning */
    NODISCARD static const CHAR_T* DescribeOrientation(uint16 Orientation);
};
