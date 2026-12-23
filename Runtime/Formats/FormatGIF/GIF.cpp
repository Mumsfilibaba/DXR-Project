#include "Core/Image/ImageMemory.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/ByteOrder.h"
#include "Core/Misc/FrameProfiler.h"
#include "FormatGIF/GIF.h"

// After CompuServe's GIF89a specification (1990)

static constexpr uint64 HEADER_SIZE        = 13;
static constexpr int32  MAX_CODES          = 4096;
static constexpr int32  MAX_CODE_WIDTH     = 12;
static constexpr uint8  BLOCK_EXTENSION    = 0x21;
static constexpr uint8  BLOCK_IMAGE        = 0x2C;
static constexpr uint8  BLOCK_TRAILER      = 0x3B;
static constexpr uint8  LABEL_CONTROL      = 0xF9;
static constexpr uint8  LABEL_PLAIN_TEXT   = 0x01;
static constexpr int32  DISPOSE_BACKGROUND = 2;
static constexpr int32  DISPOSE_PREVIOUS   = 3;

// The rows of an interlaced image in the order they're stored: every 8th from 0, every 8th from 4, every 4th from 2, every 2nd from 1
struct FInterlacePass
{
    int32 Start;
    int32 Step;
};

static constexpr FInterlacePass INTERLACE_PASSES[4] = { { 0, 8 }, { 4, 8 }, { 2, 4 }, { 1, 2 } };

// Past a run of data sub-blocks and their zero-length terminator, or to the end of the data
static uint64 SkipSubBlocks(const uint8* Data, uint64 Size, uint64 Position)
{
    while (Position < Size)
    {
        const uint8 Length = Data[Position++];
        if (Length == 0)
        {
            break;
        }

        Position += Length;
    }

    return Math::Min(Position, Size);
}

// LZW codes from a run of sub-blocks, least significant bit first, the blocks' length bytes passed over
class FSubBlockReader
{
public:
    FSubBlockReader(const uint8* InData, uint64 InSize, uint64 InPosition)
        : Data(InData)
        , Size(InSize)
        , Position(InPosition)
        , BlockEnd(InPosition)
    {
    }

    bool ReadCode(int32 Width, int32& OutCode)
    {
        while (NumBits < Width)
        {
            if (Position >= BlockEnd)
            {
                if (bEnded || Position >= Size || Data[Position] == 0)
                {
                    bEnded = true;
                    return false;
                }

                BlockEnd = Math::Min(Position + 1 + Data[Position], Size);
                ++Position;
                continue;
            }

            Buffer  |= uint32(Data[Position++]) << NumBits;
            NumBits += 8;
        }

        OutCode = static_cast<int32>(Buffer & ((1u << Width) - 1));
        Buffer >>= Width;
        NumBits -= Width;
        return true;
    }

    // Past what's left of the image's data, to the block after it
    uint64 Finish() const
    {
        if (bEnded)
        {
            return Position < Size && Data[Position] == 0 ? Position + 1 : Position;
        }

        return SkipSubBlocks(Data, Size, BlockEnd);
    }

private:
    const uint8* Data;
    uint64       Size;
    uint64       Position;
    uint64       BlockEnd;
    uint32       Buffer  = 0;
    int32        NumBits = 0;
    bool         bEnded  = false;
};

// An image's LZW data as its palette indices in the order they're stored; false when the data ends early or holds a code it can't
static bool DecodeLZW(const uint8* Data, uint64 Size, uint64& InOutPosition, int32 MinCodeWidth, TArray64<uint8>& OutIndices)
{
    const int32 Clear = 1 << MinCodeWidth;
    const int32 End   = Clear + 1;

    int16  Prefix[MAX_CODES];
    uint8  Suffix[MAX_CODES];
    uint8  First[MAX_CODES];
    uint16 Length[MAX_CODES];
    for (int32 Code = 0; Code < Clear; ++Code)
    {
        Prefix[Code] = -1;
        Suffix[Code] = static_cast<uint8>(Code);
        First[Code]  = static_cast<uint8>(Code);
        Length[Code] = 1;
    }

    FSubBlockReader Reader(Data, Size, InOutPosition);
    const int64     NumIndices = OutIndices.Size();
    int64 Count     = 0;
    int32 Width     = MinCodeWidth + 1;
    int32 Next      = End + 1;
    int32 Previous  = -1;
    bool  bComplete = true;

    // A code's string written into its place, from its last index back to its first
    auto Emit = [&](int32 Code)
    {
        Count += Length[Code];
        for (int64 At = Count - 1; Code >= 0; --At, Code = Prefix[Code])
        {
            if (At < NumIndices)
            {
                OutIndices[At] = Suffix[Code];
            }
        }
    };

    while (Count < NumIndices)
    {
        int32 Code = 0;
        if (!Reader.ReadCode(Width, Code))
        {
            bComplete = false;
            break;
        }

        if (Code == Clear)
        {
            Width    = MinCodeWidth + 1;
            Next     = End + 1;
            Previous = -1;
            continue;
        }

        if (Code == End)
        {
            break;
        }

        if (Previous < 0)
        {
            if (Code > Clear)
            {
                bComplete = false;
                break;
            }

            Emit(Code);
            Previous = Code;

            // At a code width of 1 the first entry added already takes a bit more than the clear and end codes do
            if (Next == (1 << Width))
            {
                ++Width;
            }

            continue;
        }

        if (Code > Next || (Code == Next && Next >= MAX_CODES))
        {
            bComplete = false;
            break;
        }

        // A full table stays as it is, its codes 12 bits wide, until a clear code
        if (Next < MAX_CODES)
        {
            Prefix[Next] = static_cast<int16>(Previous);
            Suffix[Next] = First[Code == Next ? Previous : Code];
            First[Next]  = First[Previous];
            Length[Next] = static_cast<uint16>(Length[Previous] + 1);
            ++Next;
            if (Next == (1 << Width) && Width < MAX_CODE_WIDTH)
            {
                ++Width;
            }
        }

        Emit(Code);
        Previous = Code;
    }

    InOutPosition = Reader.Finish();
    return bComplete && Count >= NumIndices;
}

bool GIF::IsGIF(const uint8* Data, uint64 Size)
{
    return Size >= 6 && Memory::Memcmp(Data, "GIF8", 4) == 0 && (Data[4] == '7' || Data[4] == '9') && Data[5] == 'a';
}

bool GIF::Read(const uint8* Data, uint64 Size, bool bDecode, int32 Frame, FGIFImage& OutImage, FString& OutError)
{
    TRACE_SCOPE(TEXT("GIF: read"));

    OutImage = FGIFImage();
    if (!IsGIF(Data, Size))
    {
        OutError = FString(TEXT("it doesn't start with \"GIF87a\" or \"GIF89a\""));
        return false;
    }

    if (Size < HEADER_SIZE)
    {
        OutError = FString(TEXT("its logical screen descriptor is cut short"));
        return false;
    }

    int32        Width       = ByteOrder::ReadLittleEndian<uint16>(Data + 6);
    int32        Height      = ByteOrder::ReadLittleEndian<uint16>(Data + 8);
    const uint8  ScreenFlags = Data[10];
    const int32  GlobalSize  = (ScreenFlags & 0x80) ? 2 << (ScreenFlags & 7) : 0;
    const uint8* Global      = Data + HEADER_SIZE;
    uint64       Position    = HEADER_SIZE + uint64(GlobalSize) * 3;
    if (Position > Size)
    {
        OutError = FString(TEXT("its global colour table runs past the end of the file"));
        return false;
    }

    // The frames: where each image starts, and the graphic control extension before it
    struct FFrameInfo
    {
        uint64 At          = 0;
        int32  Disposal    = 0;
        int32  Transparent = -1;
    };

    TArray<FFrameInfo> Frames;
    FFrameInfo         Control;
    while (Position < Size && Data[Position] != BLOCK_TRAILER)
    {
        const uint8 Block = Data[Position];
        if (Block == BLOCK_EXTENSION && Position + 1 < Size)
        {
            const uint8 Label = Data[Position + 1];
            if (Label == LABEL_CONTROL && Position + 7 < Size && Data[Position + 2] >= 4)
            {
                const uint8 Packed  = Data[Position + 3];
                Control.Disposal    = (Packed >> 2) & 7;
                Control.Transparent = (Packed & 1) ? Data[Position + 6] : -1;
            }

            Position = SkipSubBlocks(Data, Size, Position + 2);

            // Plain text is drawn by the graphic control extension before it, which then no longer applies to an image
            if (Label == LABEL_PLAIN_TEXT)
            {
                Control = FFrameInfo();
            }

            continue;
        }

        if (Block != BLOCK_IMAGE)
        {
            if (Frames.IsEmpty())
            {
                OutError = FString::Printf(TEXT("it holds a block of type 0x%02X before its first image, which GIF doesn't have"), Block);
                return false;
            }

            OutImage.Warnings.Add(FString::Printf(TEXT("A block of type 0x%02X follows its frames, which GIF doesn't have, so the rest of the file is passed over"), Block));
            break;
        }

        if (Position + 10 > Size)
        {
            break;
        }

        Control.At = Position;
        Frames.Add(Control);
        Control = FFrameInfo();

        const uint8  Flags    = Data[Position + 9];
        const uint64 LocalEnd = Position + 10 + ((Flags & 0x80) ? uint64(2 << (Flags & 7)) * 3 : 0);
        Position = LocalEnd < Size ? SkipSubBlocks(Data, Size, LocalEnd + 1) : Size;
    }

    if (Frames.IsEmpty())
    {
        OutError = FString(TEXT("it holds no images"));
        return false;
    }

    if (Frame < 0 || Frame >= Frames.Size())
    {
        OutError = FString::Printf(TEXT("it has %d frames, so frame %d can't be taken"), Frames.Size(), Frame);
        return false;
    }

    // A logical screen of 0 takes the size the frames cover, as browsers take it
    if (Width == 0 || Height == 0)
    {
        for (const FFrameInfo& Info : Frames)
        {
            const uint8* Descriptor = Data + Info.At;
            Width  = Math::Max<int32>(Width, ByteOrder::ReadLittleEndian<uint16>(Descriptor + 1) + ByteOrder::ReadLittleEndian<uint16>(Descriptor + 5));
            Height = Math::Max<int32>(Height, ByteOrder::ReadLittleEndian<uint16>(Descriptor + 3) + ByteOrder::ReadLittleEndian<uint16>(Descriptor + 7));
        }
    }

    OutImage.Width     = Width;
    OutImage.Height    = Height;
    OutImage.NumFrames = Frames.Size();
    OutImage.Frame     = Frame;
    if (Width == 0 || Height == 0)
    {
        OutError = FString(TEXT("its frames are empty"));
        return false;
    }

    if (!bDecode)
    {
        // Transparency is possible where a frame up to the one taken has a transparent index or the first doesn't cover the canvas
        const uint8* First = Data + Frames[0].At;
        bool bTransparent = ByteOrder::ReadLittleEndian<uint16>(First + 1) != 0 || ByteOrder::ReadLittleEndian<uint16>(First + 3) != 0 ||
                            ByteOrder::ReadLittleEndian<uint16>(First + 5) < Width || ByteOrder::ReadLittleEndian<uint16>(First + 7) < Height;
        for (int32 Index = 0; Index <= Frame; ++Index)
        {
            bTransparent = bTransparent || Frames[Index].Transparent >= 0 || Frames[Index].Disposal >= DISPOSE_BACKGROUND;
        }

        OutImage.NumChannels = bTransparent ? 4 : 3;
        return true;
    }

    if (!ImageMemory::AllocateFilled(Width, Height, 4, uint8(0), OutImage.Pixels, OutError))
    {
        return false;
    }

    uint8*          Canvas = OutImage.Pixels.Data();
    TArray64<uint8> Before;
    TArray64<uint8> Indices;
    bool            bBadIndex = false;
    for (int32 Index = 0; Index <= Frame; ++Index)
    {
        const FFrameInfo& Info        = Frames[Index];
        const uint8*      Descriptor  = Data + Info.At;
        const int32       Left        = ByteOrder::ReadLittleEndian<uint16>(Descriptor + 1);
        const int32       Top         = ByteOrder::ReadLittleEndian<uint16>(Descriptor + 3);
        const int32       FrameWidth  = ByteOrder::ReadLittleEndian<uint16>(Descriptor + 5);
        const int32       FrameHeight = ByteOrder::ReadLittleEndian<uint16>(Descriptor + 7);
        const uint8       Flags       = Descriptor[9];
        const int32       LocalSize   = (Flags & 0x80) ? 2 << (Flags & 7) : 0;
        const uint8*      Table       = LocalSize ? Descriptor + 10 : Global;
        const int32       TableSize   = LocalSize ? LocalSize : GlobalSize;
        uint64            DataAt      = Info.At + 10 + uint64(LocalSize) * 3;
        if (TableSize == 0)
        {
            OutError = FString::Printf(TEXT("its frame %d has no colour table, neither its own nor a global one"), Index);
            return false;
        }

        if (DataAt >= Size || Data[DataAt] < 1 || Data[DataAt] > 11)
        {
            OutError = FString::Printf(TEXT("its frame %d's LZW code width is %d, not 1 to 11"), Index, DataAt < Size ? Data[DataAt] : -1);
            return false;
        }

        const int32 MinCodeWidth = Data[DataAt++];
        if (FrameWidth == 0 || FrameHeight == 0)
        {
            Indices.Clear();
        }
        else if (!ImageMemory::AllocateFilled(FrameWidth, FrameHeight, 1, uint8(0), Indices, OutError))
        {
            return false;
        }

        if (!DecodeLZW(Data, Size, DataAt, MinCodeWidth, Indices))
        {
            OutImage.Warnings.Add(FString::Printf(TEXT("Its frame %d's image data ends early or holds a code LZW can't have, so the rest of it is drawn with index 0"), Index));
        }

        if (Info.Disposal == DISPOSE_PREVIOUS && Index < Frame)
        {
            Before = OutImage.Pixels;
        }

        // Rows into their places, interlaced ones from their four passes
        int32 Pass    = 0;
        int32 PassRow = 0;
        for (int32 Stored = 0; Stored < FrameHeight; ++Stored)
        {
            int32 Row = Stored;
            if (Flags & 0x40)
            {
                while (Pass < 4 && INTERLACE_PASSES[Pass].Start + PassRow * INTERLACE_PASSES[Pass].Step >= FrameHeight)
                {
                    ++Pass;
                    PassRow = 0;
                }

                Row = INTERLACE_PASSES[Pass].Start + PassRow * INTERLACE_PASSES[Pass].Step;
                ++PassRow;
            }

            const int32 Y = Top + Row;
            if (Y >= Height)
            {
                continue;
            }

            for (int32 Column = 0; Column < FrameWidth && Left + Column < Width; ++Column)
            {
                const int32 Value = Indices[int64(Stored) * FrameWidth + Column];
                if (Value == Info.Transparent)
                {
                    continue;
                }

                uint8* Pixel = Canvas + (int64(Y) * Width + Left + Column) * 4;
                if (Value >= TableSize)
                {
                    Pixel[0] = Pixel[1] = Pixel[2] = 0;
                    bBadIndex = true;
                }
                else
                {
                    Pixel[0] = Table[Value * 3];
                    Pixel[1] = Table[Value * 3 + 1];
                    Pixel[2] = Table[Value * 3 + 2];
                }

                Pixel[3] = 255;
            }
        }

        // Before the next frame, this one's area is cleared or put back as its disposal asks
        if (Index < Frame && Info.Disposal == DISPOSE_BACKGROUND)
        {
            for (int32 Y = Top; Y < Math::Min(Top + FrameHeight, Height); ++Y)
            {
                const int32 Columns = Math::Min(FrameWidth, Width - Left);
                if (Columns > 0)
                {
                    Memory::Memzero(Canvas + (int64(Y) * Width + Left) * 4, uint64(Columns) * 4);
                }
            }
        }
        else if (Index < Frame && Info.Disposal == DISPOSE_PREVIOUS)
        {
            OutImage.Pixels = ::Move(Before);
            Canvas          = OutImage.Pixels.Data();
        }
    }

    if (bBadIndex)
    {
        OutImage.Warnings.Add(FString(TEXT("Some of its indices are past its colour table's end, and are drawn black")));
    }

    OutImage.NumChannels = 3;
    for (int64 Pixel = 0; Pixel < int64(Width) * Height; ++Pixel)
    {
        if (Canvas[Pixel * 4 + 3] == 0)
        {
            OutImage.NumChannels = 4;
            break;
        }
    }

    return true;
}
