#include "Core/Math/Math.h"
#include "FormatFont/FontRasterizer.h"

#include <cmath>

// A curve is split in half this many times at most
static constexpr int32 MAX_CURVE_DEPTH = 16;

// A damaged glyph's points can be anywhere, and its bounds stay within this
static constexpr float MAX_PIXEL = 1.0e6f;

// A glyph's pixels as it's drawn. A line covers what's right of it, so each only says where that starts: Changes has, for every pixel, how much more
// of it is covered than of the one to its left, and adding a row's up gives how much of each is
class FCoverage
{
public:
    FCoverage(int32 InWidth, int32 InHeight)
        : Changes()
        , Width(InWidth)
        , Height(InHeight)
    {
        Changes.Resize((Width + 1) * Height);
        for (float& Change : Changes)
        {
            Change = 0.0f;
        }
    }

    void AddLine(const FVector2& From, const FVector2& To)
    {
        if (From.Y == To.Y)
        {
            return;
        }

        const bool     bDown  = To.Y > From.Y;
        const FVector2 Top    = bDown ? From : To;
        const FVector2 Bottom = bDown ? To : From;
        const float    Slope  = (Bottom.X - Top.X) / (Bottom.Y - Top.Y);
        const float    Sign   = bDown ? 1.0f : -1.0f;
        const float    Start  = Math::Max(Top.Y, 0.0f);
        const float    End    = Math::Min(Bottom.Y, static_cast<float>(Height));
        if (Start >= End)
        {
            return;
        }

        const int32 LastRow = Math::Min(static_cast<int32>(End), Height - 1);
        for (int32 Row = static_cast<int32>(Start); Row <= LastRow; ++Row)
        {
            const float RowStart = Math::Max(Start, static_cast<float>(Row));
            const float RowEnd   = Math::Min(End, static_cast<float>(Row + 1));
            if (RowEnd > RowStart)
            {
                AddPart(Row, Top.X + (RowStart - Top.Y) * Slope, Top.X + (RowEnd - Top.Y) * Slope, (RowEnd - RowStart) * Sign);
            }
        }
    }

    void Resolve(uint8* Output, int32 RowPitch) const
    {
        for (int32 Row = 0; Row < Height; ++Row)
        {
            const float* RowChanges = Changes.Data() + static_cast<int64>(Row) * (Width + 1);
            float        Covered    = 0.0f;
            for (int32 Column = 0; Column < Width; ++Column)
            {
                Covered += RowChanges[Column];
                Output[static_cast<int64>(Row) * RowPitch + Column] = static_cast<uint8>(Math::Min(std::abs(Covered) * 255.0f + 0.5f, 255.0f));
            }
        }
    }

private:

    // The part of a line in a row, which goes from one X to another over Cover of its height
    void AddPart(int32 Row, float FromX, float ToX, float Cover)
    {
        const float Left  = Math::Min(FromX, ToX);
        const float Right = Math::Max(FromX, ToX);
        float*      Cells = Changes.Data() + static_cast<int64>(Row) * (Width + 1);
        const float Edge  = static_cast<float>(Width);
        if (Left >= Edge)
        {
            return;
        }

        // What's left of the pixels covers all of the row, and what's right of them none
        const float Length = Right - Left;
        if (Right <= 0.0f)
        {
            Cells[0] += Cover;
            return;
        }

        const float Inside     = Math::Max(Left, 0.0f);
        const float InsideEnd  = Math::Min(Right, Edge);
        const int32 FirstCell  = static_cast<int32>(Inside);
        const int32 LastCell   = Math::Min(static_cast<int32>(InsideEnd), Width - 1);
        const float CoverPerX  = Length > 0.0f ? Cover / Length : 0.0f;
        if (Left < 0.0f)
        {
            Cells[0] += -Left * CoverPerX;
        }

        if (FirstCell >= LastCell)
        {
            const float Part = Length > 0.0f ? (InsideEnd - Inside) * CoverPerX : Cover;
            const float Mean = (Inside + InsideEnd) * 0.5f - static_cast<float>(FirstCell);
            Cells[FirstCell]     += Part * (1.0f - Mean);
            Cells[FirstCell + 1] += Part * Mean;
            return;
        }

        // In each pixel it crosses it covers what's right of its middle there, and all of the next one
        for (int32 Cell = FirstCell; Cell <= LastCell; ++Cell)
        {
            const float CellStart = Math::Max(Inside, static_cast<float>(Cell));
            const float CellEnd   = Math::Min(InsideEnd, static_cast<float>(Cell + 1));
            const float Part      = (CellEnd - CellStart) * CoverPerX;
            const float Mean      = (CellStart + CellEnd) * 0.5f - static_cast<float>(Cell);
            Cells[Cell]     += Part * (1.0f - Mean);
            Cells[Cell + 1] += Part * Mean;
        }
    }

    TArray<float> Changes;
    int32         Width;
    int32         Height;
};

// Draws a quadratic curve as lines, split in half until the middle of each half is near enough to the line between its ends
static void AddQuadratic(FCoverage& Coverage, const FVector2& Start, const FVector2& Control, const FVector2& End, float FlatnessSquared, int32 Depth)
{
    const FVector2 Middle   = (Start + Control * 2.0f + End) * 0.25f;
    const FVector2 Distance = (Start + End) * 0.5f - Middle;
    if (Depth < MAX_CURVE_DEPTH && Distance.GetLengthSquared() > FlatnessSquared)
    {
        AddQuadratic(Coverage, Start, (Start + Control) * 0.5f, Middle, FlatnessSquared, Depth + 1);
        AddQuadratic(Coverage, Middle, (Control + End) * 0.5f, End, FlatnessSquared, Depth + 1);
        return;
    }

    Coverage.AddLine(Start, End);
}

// Draws a cubic curve as lines, split in half until the way along its control points is near enough as short as the line between its ends
static void AddCubic(FCoverage& Coverage, const FVector2& Start, const FVector2& Control0, const FVector2& Control1, const FVector2& End, float FlatnessSquared, int32 Depth)
{
    const float Longest  = (Control0 - Start).GetLength() + (Control1 - Control0).GetLength() + (End - Control1).GetLength();
    const float Shortest = (End - Start).GetLength();
    if (Depth < MAX_CURVE_DEPTH && Longest * Longest - Shortest * Shortest > FlatnessSquared)
    {
        const FVector2 First       = (Start + Control0) * 0.5f;
        const FVector2 Second      = (Control0 + Control1) * 0.5f;
        const FVector2 Third       = (Control1 + End) * 0.5f;
        const FVector2 FirstSecond = (First + Second) * 0.5f;
        const FVector2 SecondThird = (Second + Third) * 0.5f;
        const FVector2 Middle      = (FirstSecond + SecondThird) * 0.5f;
        AddCubic(Coverage, Start, First, FirstSecond, Middle, FlatnessSquared, Depth + 1);
        AddCubic(Coverage, Middle, SecondThird, Third, End, FlatnessSquared, Depth + 1);
        return;
    }

    Coverage.AddLine(Start, End);
}

FFontPixelBounds FontRasterizer::GetPixelBounds(const FFontOutline& Outline, float Scale)
{
    FFontPixelBounds Bounds;
    if (Outline.Contours.IsEmpty())
    {
        return Bounds;
    }

    FVector2   Min(Outline.Contours[0].Start);
    FVector2   Max(Min);
    const auto AddPoint = [&Min, &Max](const FVector2& Point)
    {
        Min = FVector2::Min(Min, Point);
        Max = FVector2::Max(Max, Point);
    };

    // Each contour's start is where its last segment ends
    for (const FFontSegment& Segment : Outline.Segments)
    {
        AddPoint(Segment.End);
        if (Segment.Type != EFontSegment::Line)
        {
            AddPoint(Segment.Control0);
        }

        if (Segment.Type == EFontSegment::Cubic)
        {
            AddPoint(Segment.Control1);
        }
    }

    const auto ToPixel = [](float Value) { return static_cast<int32>(Math::Clamp(Value, -MAX_PIXEL, MAX_PIXEL)); };
    Bounds.Left   = ToPixel(std::floor(Min.X * Scale));
    Bounds.Top    = ToPixel(std::floor(-Max.Y * Scale));
    Bounds.Right  = ToPixel(std::ceil(Max.X * Scale));
    Bounds.Bottom = ToPixel(std::ceil(-Min.Y * Scale));
    return Bounds;
}

void FontRasterizer::Rasterize(const FFontOutline& Outline, float Scale, const FFontPixelBounds& Bounds, uint8* Output, int32 RowPitch, float Flatness)
{
    if (Bounds.GetWidth() <= 0 || Bounds.GetHeight() <= 0)
    {
        return;
    }

    const FVector2 Origin(static_cast<float>(Bounds.Left), static_cast<float>(Bounds.Top));
    const auto     ToPixels = [Scale, &Origin](const FVector2& Point)
    {
        return FVector2(Point.X * Scale - Origin.X, -Point.Y * Scale - Origin.Y);
    };

    FCoverage   Coverage(Bounds.GetWidth(), Bounds.GetHeight());
    const float FlatnessSquared = Flatness * Flatness;
    for (const FFontContour& Contour : Outline.Contours)
    {
        FVector2 Start = ToPixels(Contour.Start);
        for (int32 Index = Contour.FirstSegment; Index < Contour.FirstSegment + Contour.NumSegments; ++Index)
        {
            const FFontSegment& Segment = Outline.Segments[Index];
            const FVector2      End     = ToPixels(Segment.End);
            if (Segment.Type == EFontSegment::Line)
            {
                Coverage.AddLine(Start, End);
            }
            else if (Segment.Type == EFontSegment::Quadratic)
            {
                AddQuadratic(Coverage, Start, ToPixels(Segment.Control0), End, FlatnessSquared, 0);
            }
            else
            {
                AddCubic(Coverage, Start, ToPixels(Segment.Control0), ToPixels(Segment.Control1), End, FlatnessSquared, 0);
            }

            Start = End;
        }
    }

    Coverage.Resolve(Output, RowPitch);
}
