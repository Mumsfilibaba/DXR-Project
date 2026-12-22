#pragma once
#include "Core/CoreDefines.h"
#include "Core/CoreTypes.h"

enum class EImageFormat
{
    R8,
    R8G8,
    R8G8B8,

    /** @brief Red in the lowest byte, which is the order PNG itself stores. */
    R8G8B8A8,

    /** @brief Blue in the lowest byte, which is the order a swap-chain readback usually is. */
    B8G8R8A8,

    /** @brief Sixteen bits a channel, in the machine's byte order. */
    R16,
    R16G16,
    R16G16B16,
    R16G16B16A16,
};

struct FImageView
{
    FImageView()
        : Pixels(nullptr)
        , Width(0)
        , Height(0)
        , RowPitch(0)
        , Format(EImageFormat::R8G8B8A8)
    {
    }

    /**
     * @brief Describes an image in memory.
     *
     * @param InPixels   The top row first. Must outlive the view.
     * @param InWidth    Width in pixels.
     * @param InHeight   Height in pixels.
     * @param InFormat   The channels the bytes are.
     * @param InRowPitch Bytes from the start of one row to the start of the next. Zero means the
     *                   rows are tightly packed.
     */
    FImageView(const uint8* InPixels, int32 InWidth, int32 InHeight, EImageFormat InFormat = EImageFormat::R8G8B8A8, int64 InRowPitch = 0)
        : Pixels(InPixels)
        , Width(InWidth)
        , Height(InHeight)
        , RowPitch(InRowPitch)
        , Format(InFormat)
    {
        if (RowPitch <= 0)
        {
            RowPitch = GetRowBytes();
        }
    }

    /** @return True when there are pixels to read and the pitch is wide enough to hold a row. */
    NODISCARD bool IsValid() const
    {
        return Pixels && Width > 0 && Height > 0 && RowPitch >= GetRowBytes();
    }

    /** @return The channels a pixel has. */
    NODISCARD int32 GetNumChannels() const
    {
        switch (Format)
        {
            case EImageFormat::R8:
            case EImageFormat::R16:       return 1;
            case EImageFormat::R8G8:
            case EImageFormat::R16G16:    return 2;
            case EImageFormat::R8G8B8:
            case EImageFormat::R16G16B16: return 3;
            default:                      return 4;
        }
    }

    /** @return The bytes of one channel, one or two. */
    NODISCARD int32 GetBytesPerChannel() const
    {
        return Format >= EImageFormat::R16 ? 2 : 1;
    }

    /** @return The bytes of a pixel. */
    NODISCARD int32 GetBytesPerPixel() const
    {
        return GetNumChannels() * GetBytesPerChannel();
    }

    /** @return The bytes of a row that carry pixels, which is short of the pitch when padded. */
    NODISCARD int64 GetRowBytes() const
    {
        return static_cast<int64>(Width) * GetBytesPerPixel();
    }

    /** @return The first byte of the given row, counting from the top. */
    NODISCARD const uint8* GetRow(int32 Y) const
    {
        return Pixels + (static_cast<int64>(Y) * RowPitch);
    }

    const uint8* Pixels;
    int32        Width;
    int32        Height;
    int64        RowPitch;
    EImageFormat Format;
};
