#pragma once
#include "Core/Containers/Array.h"

// Packs rectangles into a larger one, each as low as it fits on the ones before it, whose tops make a skyline
class SOURCEFORMATS_API FRectanglePacker
{
public:
    FRectanglePacker(int32 InWidth, int32 InHeight);
    ~FRectanglePacker();

    /** @brief Find room for a rectangle, the lowest there is and the leftmost of those. False when there's none left for it, which leaves the others where they are */
    bool Insert(int32 Width, int32 Height, int32& OutX, int32& OutY);

private:

    // A stretch of the skyline at one height, up to the next one's start
    struct FStep
    {
        int32 X = 0;
        int32 Y = 0;
    };

    TArray<FStep> Steps;
    int32         TotalWidth;
    int32         TotalHeight;
};
