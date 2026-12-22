#include "Core/Image/ImageMemory.h"

bool ImageMemory::CheckSize(int64 Width, int64 Height, FString& OutError)
{
    if (Width < 1 || Height < 1 || Width > MAX_TEXELS / Height)
    {
        OutError = FString::Printf(TEXT("it's %lld x %lld, which isn't a size an image can be read at"), Width, Height);
        return false;
    }

    return true;
}

void ImageMemory::SetNoMemory(int64 Width, int64 Height, FString& OutError)
{
    OutError = FString::Printf(TEXT("there isn't memory for its %lld x %lld texels"), Width, Height);
}
