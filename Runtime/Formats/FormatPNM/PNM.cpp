#include "Core/Containers/StringConversion.h"
#include "Core/Image/ImageMemory.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/ByteOrder.h"
#include "Core/Misc/FrameProfiler.h"
#include "FormatPNM/PNM.h"

#include <cstdlib>

// After Netpbm's PBM, PGM, PPM and PAM specifications, and Paul Debevec's PFM

static constexpr int64  MAX_SIDE         = 1 << 20;
static constexpr uint32 MAX_SAMPLE_VALUE = 65535;

static bool IsSpace(uint8 Byte)
{
    return Byte == ' ' || Byte == '\t' || Byte == '\n' || Byte == '\r' || Byte == '\v' || Byte == '\f';
}

// A header's tokens: white space and comments, from '#' to the end of the line, passed over
class FHeaderReader
{
public:
    FHeaderReader(const uint8* InData, uint64 InSize, uint64 InPosition)
        : Data(InData)
        , Size(InSize)
        , Position(InPosition)
    {
    }

    void SkipSpace()
    {
        while (Position < Size)
        {
            if (Data[Position] == '#')
            {
                while (Position < Size && Data[Position] != '\n' && Data[Position] != '\r')
                {
                    ++Position;
                }
            }
            else if (IsSpace(Data[Position]))
            {
                ++Position;
            }
            else
            {
                break;
            }
        }
    }

    bool ReadInteger(uint64& OutValue)
    {
        SkipSpace();
        const uint64 Start = Position;
        OutValue = 0;
        while (Position < Size && Data[Position] >= '0' && Data[Position] <= '9' && OutValue <= (uint64(1) << 40))
        {
            OutValue = OutValue * 10 + (Data[Position++] - '0');
        }

        return Position > Start;
    }

    bool ReadWord(FAnsiString& OutWord)
    {
        SkipSpace();
        const uint64 Start = Position;
        while (Position < Size && !IsSpace(Data[Position]))
        {
            ++Position;
        }

        OutWord = FAnsiString(reinterpret_cast<const ANSICHAR*>(Data + Start), static_cast<int32>(Position - Start));
        return Position > Start;
    }

    // The rest of the line, for PAM's TUPLTYPE
    FAnsiString ReadLine()
    {
        while (Position < Size && (Data[Position] == ' ' || Data[Position] == '\t'))
        {
            ++Position;
        }

        const uint64 Start = Position;
        while (Position < Size && Data[Position] != '\n' && Data[Position] != '\r')
        {
            ++Position;
        }

        uint64 End = Position;
        while (End > Start && IsSpace(Data[End - 1]))
        {
            --End;
        }

        return FAnsiString(reinterpret_cast<const ANSICHAR*>(Data + Start), static_cast<int32>(End - Start));
    }

    // Past the single white space character that ends a binary format's header
    bool EndHeader()
    {
        if (Position >= Size || !IsSpace(Data[Position]))
        {
            return false;
        }

        ++Position;
        return true;
    }

    uint64 GetPosition() const
    {
        return Position;
    }

private:
    const uint8* Data;
    uint64       Size;
    uint64       Position;
};

bool PNM::IsPNM(const uint8* Data, uint64 Size)
{
    if (Size < 3 || Data[0] != 'P' || !IsSpace(Data[2]))
    {
        return false;
    }

    return (Data[1] >= '1' && Data[1] <= '7') || Data[1] == 'F' || Data[1] == 'f';
}

bool PNM::Read(const uint8* Data, uint64 Size, bool bDecode, FPNMImage& OutImage, FString& OutError)
{
    TRACE_SCOPE(TEXT("PNM: read"));

    OutImage = FPNMImage();
    if (!IsPNM(Data, Size))
    {
        OutError = FString(TEXT("it doesn't start with a Netpbm magic, P1 to P7, PF or Pf"));
        return false;
    }

    const uint8 Magic = Data[1];
    FHeaderReader Header(Data, Size, 2);
    uint64 Width             = 0;
    uint64 Height            = 0;
    uint64 MaxValue          = 1;
    int32  Depth             = 1;
    bool   bAlpha            = false;
    bool   bBitmapBlackIsOne = false;
    bool   bLittleEndian     = false;

    if (Magic == '7')
    {
        // PAM: named header fields to ENDHDR, the tuple type naming what the channels hold
        OutImage.Kind = EPNMKind::Arbitrary;
        FAnsiString TupleType;
        bool        bEnded = false;
        FAnsiString Field;
        while (Header.ReadWord(Field))
        {
            uint64 Value = 0;
            if (Field == "ENDHDR")
            {
                bEnded = true;
                break;
            }

            if (Field == "TUPLTYPE")
            {
                TupleType += Header.ReadLine();
                continue;
            }

            if (!Header.ReadInteger(Value))
            {
                OutError = FString::Printf(TEXT("its PAM header field %s has no value"), *StringCast<CHAR_T>(*Field).ToString());
                return false;
            }

            if (Field == "WIDTH")
            {
                Width = Value;
            }
            else if (Field == "HEIGHT")
            {
                Height = Value;
            }
            else if (Field == "DEPTH")
            {
                Depth = static_cast<int32>(Math::Min<uint64>(Value, 64));
            }
            else if (Field == "MAXVAL")
            {
                MaxValue = Value;
            }
        }

        if (!bEnded || !Header.EndHeader())
        {
            OutError = FString(TEXT("its PAM header doesn't end with ENDHDR"));
            return false;
        }

        if (Depth < 1 || Depth > 4)
        {
            OutError = FString::Printf(TEXT("its PAM tuples have %d samples, and only 1 to 4 (grey or RGB, each with or without alpha) can be read"), Depth);
            return false;
        }

        // A tuple type the specification names has its own number of samples; one of its own is taken by its depth: grey, grey and alpha,
        // RGB, RGB and alpha
        bAlpha = Depth == 2 || Depth == 4;
        int32 TypeDepth = 0;
        if (TupleType == "BLACKANDWHITE" || TupleType == "GRAYSCALE")
        {
            TypeDepth = 1;
        }
        else if (TupleType == "BLACKANDWHITE_ALPHA" || TupleType == "GRAYSCALE_ALPHA")
        {
            TypeDepth = 2;
        }
        else if (TupleType == "RGB")
        {
            TypeDepth = 3;
        }
        else if (TupleType == "RGB_ALPHA")
        {
            TypeDepth = 4;
        }

        if (TypeDepth != 0 && TypeDepth != Depth)
        {
            OutError = FString::Printf(TEXT("its PAM tuple type is %s, with %d samples rather than its %d"), *StringCast<CHAR_T>(*TupleType).ToString(), Depth, TypeDepth);
            return false;
        }
    }
    else if (Magic == 'F' || Magic == 'f')
    {
        // PFM: the scale's sign gives the byte order, little-endian when negative
        OutImage.Kind = Magic == 'F' ? EPNMKind::FloatColor : EPNMKind::FloatGrey;
        Depth         = Magic == 'F' ? 3 : 1;
        FAnsiString ScaleWord;
        if (!Header.ReadInteger(Width) || !Header.ReadInteger(Height) || !Header.ReadWord(ScaleWord) || !Header.EndHeader())
        {
            OutError = FString(TEXT("its PFM header is damaged"));
            return false;
        }

        const double Scale = std::atof(*ScaleWord);
        bLittleEndian = Scale < 0.0;
        MaxValue      = 0;
        if (Scale == 0.0)
        {
            OutError = FString(TEXT("its PFM scale is 0, so its byte order can't be told"));
            return false;
        }
    }
    else
    {
        const int32 Number = Magic - '0';
        OutImage.Kind      = static_cast<EPNMKind>(Number - 1);
        Depth              = (Number == 3 || Number == 6) ? 3 : 1;
        bBitmapBlackIsOne  = Number == 1 || Number == 4;
        if (!Header.ReadInteger(Width) || !Header.ReadInteger(Height) || (!bBitmapBlackIsOne && !Header.ReadInteger(MaxValue)))
        {
            OutError = FString(TEXT("its header is damaged"));
            return false;
        }

        if (Number >= 4 && !Header.EndHeader())
        {
            OutError = FString(TEXT("its header doesn't end with white space before the samples"));
            return false;
        }
    }

    if (Width < 1 || Height < 1 || Width > uint64(MAX_SIDE) || Height > uint64(MAX_SIDE))
    {
        OutError = FString::Printf(TEXT("it's %llu x %llu, outside 1 to %lld"), Width, Height, MAX_SIDE);
        return false;
    }

    if (OutImage.Kind != EPNMKind::FloatGrey && OutImage.Kind != EPNMKind::FloatColor && (MaxValue < 1 || MaxValue > MAX_SAMPLE_VALUE))
    {
        OutError = FString::Printf(TEXT("its largest value is %llu, outside 1 to 65535"), MaxValue);
        return false;
    }

    OutImage.Width       = static_cast<int32>(Width);
    OutImage.Height      = static_cast<int32>(Height);
    OutImage.MaxValue    = static_cast<int32>(MaxValue);
    OutImage.NumChannels = Depth;
    if (!bDecode)
    {
        return true;
    }

    const int64 NumPixels = int64(Width) * int64(Height);
    const int32 Colors    = bAlpha ? Depth - 1 : Depth;
    uint64      Position  = Header.GetPosition();
    bool        bShort    = false;
    bool        bTooLarge = false;

    if (OutImage.Kind == EPNMKind::FloatGrey || OutImage.Kind == EPNMKind::FloatColor)
    {
        // Rows bottom first; each sample 4 bytes in the scale's byte order
        if (!ImageMemory::AllocateFilled(int64(Width), int64(Height), 4, 0.0f, OutImage.Colors, OutError))
        {
            return false;
        }

        for (int64 Row = 0; Row < int64(Height); ++Row)
        {
            float* Out = OutImage.Colors.Data() + (int64(Height) - 1 - Row) * int64(Width) * 4;
            for (int64 X = 0; X < int64(Width); ++X)
            {
                for (int32 Channel = 0; Channel < Depth; ++Channel)
                {
                    float Value = 0.0f;
                    if (Position + 4 <= Size)
                    {
                        uint8 Bytes[4];
                        for (int32 Byte = 0; Byte < 4; ++Byte)
                        {
                            Bytes[Byte] = Data[Position + (bLittleEndian ? Byte : 3 - Byte)];
                        }

                        Memory::Memcpy(&Value, Bytes, sizeof(Value));
                        Position += 4;
                    }
                    else
                    {
                        bShort = true;
                    }

                    Out[X * 4 + Channel] = Value;
                }

                if (Depth == 1)
                {
                    Out[X * 4 + 1] = Out[X * 4 + 2] = Out[X * 4];
                }

                Out[X * 4 + 3] = 1.0f;
            }
        }

        if (bShort)
        {
            OutImage.Warnings.Add(FString(TEXT("Its samples end early, so the rest are left 0")));
        }

        return true;
    }

    // Integer samples: ASCII tokens, PBM's packed bits, or 1 or 2 bytes big-endian, scaled from the largest value to 8 or 16 bits
    const bool   bWide   = MaxValue > 255;
    const uint32 Target  = bWide ? 65535u : 255u;
    const bool   bASCII  = Magic == '1' || Magic == '2' || Magic == '3';
    const bool   bPacked = Magic == '4';
    if (!(bWide ? ImageMemory::AllocateFilled(int64(Width), int64(Height), 4, uint16(0), OutImage.Samples, OutError)
                : ImageMemory::AllocateFilled(int64(Width), int64(Height), 4, uint8(0), OutImage.Pixels, OutError)))
    {
        return false;
    }

    // A PBM is a bitmap whose 1 is black; everything else a sample from 0 to the largest value
    auto Scale = [&](uint64 Value) -> uint32
    {
        if (bBitmapBlackIsOne)
        {
            return Value != 0 ? 0u : Target;
        }

        if (Value > MaxValue)
        {
            bTooLarge = true;
            Value     = MaxValue;
        }

        return static_cast<uint32>((Value * Target + MaxValue / 2) / MaxValue);
    };

    FHeaderReader Tokens(Data, Size, Position);
    const int64   RowBytes    = bPacked ? (int64(Width) + 7) / 8 : 0;
    const int32   SampleBytes = bWide ? 2 : 1;
    for (int64 Pixel = 0; Pixel < NumPixels; ++Pixel)
    {
        uint32 Values[4] = { 0, 0, 0, Target };
        for (int32 Channel = 0; Channel < Depth; ++Channel)
        {
            uint64 Value = 0;
            if (bASCII)
            {
                if (Magic == '1')
                {
                    // Plain PBM's bits may run together without white space
                    Tokens.SkipSpace();
                    const uint64 At = Tokens.GetPosition();
                    if (At < Size && (Data[At] == '0' || Data[At] == '1'))
                    {
                        Value = Data[At] - '0';
                        Tokens = FHeaderReader(Data, Size, At + 1);
                    }
                    else
                    {
                        bShort = true;
                    }
                }
                else if (!Tokens.ReadInteger(Value))
                {
                    bShort = true;
                }
            }
            else if (bPacked)
            {
                const int64  Row = Pixel / int64(Width);
                const int64  X   = Pixel % int64(Width);
                const uint64 At  = Position + uint64(Row * RowBytes + X / 8);
                if (At < Size)
                {
                    Value = (Data[At] >> (7 - X % 8)) & 1;
                }
                else
                {
                    bShort = true;
                }
            }
            else
            {
                const uint64 At = Position + (uint64(Pixel) * Depth + Channel) * SampleBytes;
                if (At + SampleBytes <= Size)
                {
                    Value = bWide ? ByteOrder::ReadBigEndian<uint16>(Data + At) : Data[At];
                }
                else
                {
                    bShort = true;
                }
            }

            Values[Channel] = Scale(Value);
        }

        // Grey fills red, green and blue, and its alpha, the second sample, moves to the fourth
        if (Colors == 1)
        {
            if (bAlpha)
            {
                Values[3] = Values[1];
            }

            Values[1] = Values[2] = Values[0];
        }

        if (bWide)
        {
            for (int32 Channel = 0; Channel < 4; ++Channel)
            {
                OutImage.Samples[Pixel * 4 + Channel] = static_cast<uint16>(Values[Channel]);
            }
        }
        else
        {
            for (int32 Channel = 0; Channel < 4; ++Channel)
            {
                OutImage.Pixels[Pixel * 4 + Channel] = static_cast<uint8>(Values[Channel]);
            }
        }
    }

    if (bShort)
    {
        OutImage.Warnings.Add(FString(TEXT("Its samples end early, so the rest are left black")));
    }

    if (bTooLarge)
    {
        OutImage.Warnings.Add(FString(TEXT("Some of its samples are past its largest value, and are read as that value")));
    }

    return true;
}
