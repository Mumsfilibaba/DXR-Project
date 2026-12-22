#include "Core/Containers/StringConversion.h"
#include "Core/Image/Chromaticities.h"
#include "Core/Math/Math.h"
#include "Core/Math/Matrix3.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Templates/NumericLimits.h"
#include "FormatRadiance/Radiance.h"

#include <cmath>
#include <cstdlib>
#include <string>

// A header line longer than this isn't a Radiance header, whatever follows
static constexpr int32 MaxHeaderLine = 4096;

// New-style run-length scanlines are between these lengths; any other is stored a texel at a time
static constexpr int32 MinEncodedLength = 8;
static constexpr int32 MaxEncodedLength = 0x7FFF;

// Radiance's own primaries and its equal-energy white (color.h's CIE_x_r and the rest), which an XYZE picture is converted through
static constexpr FChromaticities RadiancePrimaries = { { 0.640f, 0.330f }, { 0.290f, 0.600f }, { 0.150f, 0.060f }, { 1.0f / 3.0f, 1.0f / 3.0f } };

// A header's PRIMARIES within this of a set's are taken as that set, since writers round them to three or four places
static constexpr float PrimariesTolerance = 1.0e-3f;

class FRadianceCursor
{
public:
    FRadianceCursor(const uint8* InData, uint64 InSize)
        : Data(InData)
        , Size(InSize)
    {
    }

    bool ReadLine(std::string& OutLine)
    {
        OutLine.clear();
        while (Offset < Size && Data[Offset] != '\n')
        {
            if (OutLine.size() >= static_cast<size_t>(MaxHeaderLine))
            {
                return false;
            }

            OutLine.push_back(static_cast<char>(Data[Offset++]));
        }

        if (Offset >= Size)
        {
            return false;
        }

        ++Offset;
        if (!OutLine.empty() && OutLine.back() == '\r')
        {
            OutLine.pop_back();
        }

        return true;
    }

    bool ReadBytes(uint8* OutBytes, uint64 Count)
    {
        if (Size - Offset < Count)
        {
            return false;
        }

        Memory::Memcpy(OutBytes, Data + Offset, Count);
        Offset += Count;
        return true;
    }

    bool ReadByte(uint8& OutByte)
    {
        if (Offset >= Size)
        {
            return false;
        }

        OutByte = Data[Offset++];
        return true;
    }

private:
    const uint8* Data;
    uint64       Size;
    uint64       Offset = 0;
};

static bool StartsWith(const std::string& Line, const char* Prefix)
{
    return Line.compare(0, std::char_traits<char>::length(Prefix), Prefix) == 0;
}

// Reads Count numbers after a variable's name, as atof reads each
static bool ReadNumbers(const std::string& Line, size_t Start, float* OutValues, int32 Count)
{
    const char* Cursor = Line.c_str() + Start;
    for (int32 Index = 0; Index < Count; ++Index)
    {
        char*        End   = nullptr;
        const double Value = std::strtod(Cursor, &End);
        if (End == Cursor)
        {
            return false;
        }

        OutValues[Index] = static_cast<float>(Value);
        Cursor           = End;
    }

    return true;
}

// Primaries that make a triangle, every y above 0; Photoshop and Blender write PRIMARIES=0 0 0 0 0 0 0 0 for none
static bool IsTriangle(const float* Primaries)
{
    const float Area = (Primaries[2] - Primaries[0]) * (Primaries[5] - Primaries[1]) - (Primaries[4] - Primaries[0]) * (Primaries[3] - Primaries[1]);
    return Primaries[1] > 0.0f && Primaries[3] > 0.0f && Primaries[5] > 0.0f && Primaries[7] > 0.0f && Math::Abs(Area) > 1.0e-6f;
}

static bool IsSamePrimaries(const TArray<float>& Primaries, const FChromaticities& Set)
{
    const FChromaticity* Points[] = { &Set.Red, &Set.Green, &Set.Blue, &Set.White };
    for (int32 Index = 0; Index < 4; ++Index)
    {
        if (Math::Abs(Primaries[Index * 2] - Points[Index]->X) > PrimariesTolerance || Math::Abs(Primaries[Index * 2 + 1] - Points[Index]->Y) > PrimariesTolerance)
        {
            return false;
        }
    }

    return true;
}

// One token of the resolution line, such as -Y 512
struct FResolutionAxis
{
    bool  bPositive = false;
    char  Axis      = 0;
    int64 Count     = 0;
};

static bool ReadResolutionAxis(const char*& Cursor, FResolutionAxis& OutAxis)
{
    while (*Cursor == ' ' || *Cursor == '\t')
    {
        ++Cursor;
    }

    if ((Cursor[0] != '-' && Cursor[0] != '+') || (Cursor[1] != 'X' && Cursor[1] != 'Y'))
    {
        return false;
    }

    OutAxis.bPositive = Cursor[0] == '+';
    OutAxis.Axis      = Cursor[1];
    Cursor += 2;

    char* End = nullptr;
    OutAxis.Count = std::strtoll(Cursor, &End, 10);
    if (End == Cursor)
    {
        return false;
    }

    Cursor = End;
    return true;
}

// A scanline stored a texel at a time, where a texel of mantissas 1, 1, 1 repeats the one before it its exponent's times, shifted 8 bits
// further for each such texel in a row, as Radiance's oldreadcolrs reads it
static bool ReadFlatScanline(FRadianceCursor& Cursor, const uint8* FirstTexel, int32 Length, uint8* OutTexels, FString& OutError)
{
    int32 Shift = 0;
    for (int32 X = 0; X < Length;)
    {
        uint8 Texel[4];
        if (FirstTexel)
        {
            Memory::Memcpy(Texel, FirstTexel, 4);
            FirstTexel = nullptr;
        }
        else if (!Cursor.ReadBytes(Texel, 4))
        {
            OutError = FString(TEXT("it ends inside a scanline"));
            return false;
        }

        if (Texel[0] == 1 && Texel[1] == 1 && Texel[2] == 1)
        {
            const int64 Count = Shift < 32 ? int64(Texel[3]) << Shift : TNumericLimits<int64>::Max();
            if (X == 0 || Count > int64(Length - X))
            {
                OutError = FString::Printf(TEXT("a run repeats %s"), X == 0 ? TEXT("a texel before the scanline starts") : TEXT("past the scanline's end"));
                return false;
            }

            for (int64 Repeat = 0; Repeat < Count; ++Repeat, ++X)
            {
                Memory::Memcpy(OutTexels + int64(X) * 4, OutTexels + int64(X - 1) * 4, 4);
            }

            Shift += 8;
            continue;
        }

        Memory::Memcpy(OutTexels + int64(X) * 4, Texel, 4);
        Shift = 0;
        ++X;
    }

    return true;
}

// A scanline as Radiance's freadcolrs reads it: new-style, each of the four bytes run-length encoded on its own after a 2, 2, length
// marker, when its length allows; otherwise, or when the marker isn't there, flat
static bool ReadScanline(FRadianceCursor& Cursor, int32 Length, uint8* OutTexels, FString& OutError)
{
    if (Length < MinEncodedLength || Length > MaxEncodedLength)
    {
        return ReadFlatScanline(Cursor, nullptr, Length, OutTexels, OutError);
    }

    uint8 Marker[4];
    if (!Cursor.ReadBytes(Marker, 4))
    {
        OutError = FString(TEXT("it ends inside a scanline"));
        return false;
    }

    if (Marker[0] != 2 || Marker[1] != 2 || (Marker[2] & 0x80) != 0)
    {
        return ReadFlatScanline(Cursor, Marker, Length, OutTexels, OutError);
    }

    if (((int32(Marker[2]) << 8) | Marker[3]) != Length)
    {
        OutError = FString::Printf(TEXT("a scanline says it's %d texels long rather than %d"), (int32(Marker[2]) << 8) | Marker[3], Length);
        return false;
    }

    for (int32 Component = 0; Component < 4; ++Component)
    {
        for (int32 X = 0; X < Length;)
        {
            uint8 Code = 0;
            if (!Cursor.ReadByte(Code))
            {
                OutError = FString(TEXT("it ends inside a scanline"));
                return false;
            }

            const bool  bRun  = Code > 128;
            const int32 Count = bRun ? Code - 128 : Code;
            if (Count > Length - X)
            {
                OutError = FString(TEXT("a run goes past its scanline's end"));
                return false;
            }

            uint8 Value = 0;
            if (bRun && !Cursor.ReadByte(Value))
            {
                OutError = FString(TEXT("it ends inside a scanline"));
                return false;
            }

            for (int32 Index = 0; Index < Count; ++Index, ++X)
            {
                if (!bRun && !Cursor.ReadByte(Value))
                {
                    OutError = FString(TEXT("it ends inside a scanline"));
                    return false;
                }

                OutTexels[int64(X) * 4 + Component] = Value;
            }
        }
    }

    return true;
}

bool Radiance::IsRadiance(const uint8* Data, uint64 Size)
{
    return Size >= 3 && Data[0] == '#' && Data[1] == '?' && Data[2] > ' ' && Data[2] < 127;
}

bool Radiance::Read(const uint8* Data, uint64 Size, bool bDecode, FRadianceImage& OutImage, FString& OutError)
{
    TRACE_SCOPE(TEXT("Radiance: read"));
    OutImage = FRadianceImage();
    if (!IsRadiance(Data, Size))
    {
        OutError = FString(TEXT("it doesn't start with a Radiance header"));
        return false;
    }

    FRadianceCursor Cursor(Data, Size);
    std::string     Line;
    bool            bEnded = false;
    while (Cursor.ReadLine(Line))
    {
        if (Line.empty())
        {
            bEnded = true;
            break;
        }

        if (StartsWith(Line, "FORMAT="))
        {
            size_t Start = 7;
            while (Start < Line.size() && (Line[Start] == ' ' || Line[Start] == '\t'))
            {
                ++Start;
            }

            const std::string Format = Line.substr(Start, Line.find_last_not_of(" \t") + 1 - Start);
            if (Format != "32-bit_rle_rgbe" && Format != "32-bit_rle_xyze")
            {
                OutError = FString::Printf(TEXT("its format is '%s' rather than 32-bit_rle_rgbe or 32-bit_rle_xyze"), *StringCast<CHAR_T>(Format.c_str()).ToString());
                return false;
            }

            OutImage.bXYZ = Format == "32-bit_rle_xyze";
        }
        else if (StartsWith(Line, "EXPOSURE="))
        {
            float Exposure = 1.0f;
            if (ReadNumbers(Line, 9, &Exposure, 1))
            {
                OutImage.Exposure *= Exposure;
            }
        }
        else if (StartsWith(Line, "COLORCORR="))
        {
            float Correction[3] = { 1.0f, 1.0f, 1.0f };
            if (ReadNumbers(Line, 10, Correction, 3))
            {
                OutImage.ColorCorrection = OutImage.ColorCorrection * FVector3(Correction[0], Correction[1], Correction[2]);
            }
        }
        else if (StartsWith(Line, "PIXASPECT="))
        {
            float Aspect = 1.0f;
            if (ReadNumbers(Line, 10, &Aspect, 1))
            {
                OutImage.PixelAspect *= Aspect;
            }
        }
        else if (StartsWith(Line, "PRIMARIES="))
        {
            float Primaries[8];
            if (ReadNumbers(Line, 10, Primaries, 8) && IsTriangle(Primaries))
            {
                OutImage.Primaries.Reset(Primaries, 8);
            }
        }
    }

    if (!bEnded || !Cursor.ReadLine(Line))
    {
        OutError = FString(TEXT("its header doesn't end with an empty line and a resolution line"));
        return false;
    }

    // The resolution line gives the axis scanlines step along first, then the one each scanline runs along
    FResolutionAxis Major;
    FResolutionAxis Minor;
    const char*     Resolution = Line.c_str();
    if (!ReadResolutionAxis(Resolution, Major) || !ReadResolutionAxis(Resolution, Minor) || Major.Axis == Minor.Axis)
    {
        OutError = FString::Printf(TEXT("its resolution line '%s' isn't two axes such as -Y 512 +X 768"), *StringCast<CHAR_T>(Line.c_str()).ToString());
        return false;
    }

    const bool  bRows  = Major.Axis == 'Y';
    const int64 Width  = bRows ? Minor.Count : Major.Count;
    const int64 Height = bRows ? Major.Count : Minor.Count;
    if (Width < 1 || Height < 1 || Width > TNumericLimits<int32>::Max() || Height > TNumericLimits<int32>::Max())
    {
        OutError = FString::Printf(TEXT("it's %lldx%lld, which isn't a size its texels can be held at"), Width, Height);
        return false;
    }

    OutImage.Width  = static_cast<int32>(Width);
    OutImage.Height = static_cast<int32>(Height);
    if (!bDecode)
    {
        return true;
    }

    OutImage.Texels.ResizeUninitialized(Width * Height);
    uint8* Texels = reinterpret_cast<uint8*>(OutImage.Texels.Data());

    // Scanlines that run left to right along a row go straight into place; any other order is gathered first
    const bool    bInPlace = bRows && Minor.bPositive;
    TArray<uint8> Scanline;
    if (!bInPlace)
    {
        Scanline.ResizeUninitialized(static_cast<int32>(Minor.Count * 4));
    }

    for (int64 Index = 0; Index < Major.Count; ++Index)
    {
        // The row, or column, this scanline fills
        const int64 Scan = Major.bPositive != bRows ? Index : Major.Count - 1 - Index;
        uint8*      Into = bInPlace ? Texels + Scan * Width * 4 : Scanline.Data();
        if (!ReadScanline(Cursor, static_cast<int32>(Minor.Count), Into, OutError))
        {
            OutError = FString::Printf(TEXT("scanline %lld of %lld can't be read: %s"), Index, Major.Count, *OutError);
            OutImage.Texels.Clear();
            return false;
        }

        if (bInPlace)
        {
            continue;
        }

        for (int64 Along = 0; Along < Minor.Count; ++Along)
        {
            // Rows count down from the top, which +Y, Radiance's up, makes the last
            const int64 Position = Minor.bPositive != (Minor.Axis == 'Y') ? Along : Minor.Count - 1 - Along;
            const int64 X        = bRows ? Position : Scan;
            const int64 Y        = bRows ? Scan : Position;
            Memory::Memcpy(Texels + (Y * Width + X) * 4, Scanline.Data() + Along * 4, 4);
        }
    }

    return true;
}

void Radiance::GetRowColors(const FRadianceImage& Image, int32 Row, float* OutColors)
{
    FMatrix3 ToRGB    = FMatrix3::Identity();
    bool     bConvert = false;
    if (Image.bXYZ)
    {
        ToRGB    = Chromaticities::GetRGBToXYZ(RadiancePrimaries).GetInverse();
        bConvert = true;
    }
    else if (Image.Primaries.Size() == 8 && !IsSamePrimaries(Image.Primaries, RadiancePrimaries) && !IsSamePrimaries(Image.Primaries, FChromaticities()))
    {
        FChromaticities Primaries;
        Primaries.Red   = { Image.Primaries[0], Image.Primaries[1] };
        Primaries.Green = { Image.Primaries[2], Image.Primaries[3] };
        Primaries.Blue  = { Image.Primaries[4], Image.Primaries[5] };
        Primaries.White = { Image.Primaries[6], Image.Primaries[7] };
        ToRGB    = Chromaticities::GetRGBToXYZ(Primaries) * Chromaticities::GetRGBToXYZ(FChromaticities()).GetInverse();
        bConvert = true;
    }

    const uint8* Texel = reinterpret_cast<const uint8*>(Image.Texels.Data() + int64(Row) * Image.Width);
    for (int32 X = 0; X < Image.Width; ++X, Texel += 4)
    {
        float* Color = OutColors + int64(X) * 4;
        if (Texel[3] == 0)
        {
            Color[0] = Color[1] = Color[2] = 0.0f;
        }
        else
        {
            const float Scale = std::ldexp(1.0f, int32(Texel[3]) - 136);
            Color[0] = Texel[0] * Scale;
            Color[1] = Texel[1] * Scale;
            Color[2] = Texel[2] * Scale;
            if (bConvert)
            {
                const FVector3 Converted = ToRGB * FVector3(Color[0], Color[1], Color[2]);
                Color[0] = Converted.X;
                Color[1] = Converted.Y;
                Color[2] = Converted.Z;
            }
        }

        Color[3] = 1.0f;
    }
}
