#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

// Memory for an image whose size a file gives, so one that lies about it is refused rather than written to where there's no memory
struct CORE_API ImageMemory
{
    /** @brief The most texels an image holds: a square of 65536 */
    static constexpr int64 MAX_TEXELS = int64(1) << 32;

    /** @return Returns true when both sides are at least 1 and the image holds at most MAX_TEXELS; false with the reason in OutError */
    static bool CheckSize(int64 Width, int64 Height, FString& OutError);

    /**
     * @brief Make room for NumChannels elements a texel, at most 1024, without setting them
     * @return Returns false with the reason in OutError when the size isn't one an image can be or there isn't memory for it
     */
    template<typename ElementType>
    static bool Allocate(int64 Width, int64 Height, int32 NumChannels, TArray64<ElementType>& OutElements, FString& OutError)
    {
        OutElements.Clear();
        if (!CheckSize(Width, Height, OutError))
        {
            return false;
        }

        if (!OutElements.TryResizeUninitialized(Width * Height * NumChannels))
        {
            SetNoMemory(Width, Height, OutError);
            return false;
        }

        return true;
    }

    /** @brief Make room as Allocate does, with every element set to Value */
    template<typename ElementType>
    static bool AllocateFilled(int64 Width, int64 Height, int32 NumChannels, ElementType Value, TArray64<ElementType>& OutElements, FString& OutError)
    {
        if (!Allocate(Width, Height, NumChannels, OutElements, OutError))
        {
            return false;
        }

        OutElements.Fill(Value);
        return true;
    }

private:
    static void SetNoMemory(int64 Width, int64 Height, FString& OutError);
};
