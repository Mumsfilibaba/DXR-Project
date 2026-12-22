#include "Core/Math/Math.h"
#include "SourceFormats/RectanglePacker.h"

FRectanglePacker::FRectanglePacker(int32 InWidth, int32 InHeight)
    : Steps()
    , TotalWidth(InWidth)
    , TotalHeight(InHeight)
{
    Steps.AddDefault();
}

FRectanglePacker::~FRectanglePacker() = default;

bool FRectanglePacker::Insert(int32 Width, int32 Height, int32& OutX, int32& OutY)
{
    if (Width <= 0 || Height <= 0)
    {
        return false;
    }

    // From each step's start it rests on the highest of the steps under it
    int32 BestStep = -1;
    int32 BestY    = TotalHeight - Height + 1;
    for (int32 First = 0; First < Steps.Size() && Steps[First].X + Width <= TotalWidth; ++First)
    {
        int32 Y = 0;
        for (int32 Step = First; Step < Steps.Size() && Steps[Step].X < Steps[First].X + Width; ++Step)
        {
            Y = Math::Max(Y, Steps[Step].Y);
        }

        if (Y < BestY)
        {
            BestStep = First;
            BestY    = Y;
        }
    }

    if (BestStep < 0)
    {
        return false;
    }

    OutX = Steps[BestStep].X;
    OutY = BestY;

    // The steps it covers go, but for what's left of the last one past its right side
    const int32 Right = OutX + Width;
    int32       End   = BestStep;
    int32       LastY = 0;
    while (End < Steps.Size() && Steps[End].X < Right)
    {
        LastY = Steps[End].Y;
        ++End;
    }

    const bool bRest = Right < TotalWidth && (End == Steps.Size() || Steps[End].X > Right);
    Steps.RemoveAt(BestStep, End - BestStep);
    if (bRest)
    {
        Steps.Insert(BestStep, FStep{ Right, LastY });
    }

    Steps.Insert(BestStep, FStep{ OutX, OutY + Height });
    return true;
}
