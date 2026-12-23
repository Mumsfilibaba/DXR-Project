#include "Core/Math/DoubleMatrix.h"

#include <cmath>

FDoubleMatrix DoubleMatrix::MakeIdentity()
{
    FDoubleMatrix Result = {};
    for (int32 Index = 0; Index < 4; ++Index)
    {
        Result.M[Index][Index] = 1.0;
    }

    return Result;
}

FDoubleMatrix DoubleMatrix::MakeAxisRotation(int32 Axis, double Degrees)
{
    static constexpr double DegreesToRadians = 3.14159265358979323846 / 180.0;

    const double Cosine = std::cos(Degrees * DegreesToRadians);
    const double Sine   = std::sin(Degrees * DegreesToRadians);
    const int32  First  = (Axis + 1) % 3;
    const int32  Second = (Axis + 2) % 3;

    FDoubleMatrix Result = MakeIdentity();
    Result.M[First][First]   = Cosine;
    Result.M[First][Second]  = Sine;
    Result.M[Second][First]  = -Sine;
    Result.M[Second][Second] = Cosine;
    return Result;
}

FDoubleMatrix DoubleMatrix::Multiply(const FDoubleMatrix& Left, const FDoubleMatrix& Right)
{
    FDoubleMatrix Result = {};
    for (int32 Row = 0; Row < 4; ++Row)
    {
        for (int32 Column = 0; Column < 4; ++Column)
        {
            for (int32 Index = 0; Index < 4; ++Index)
            {
                Result.M[Row][Column] += Left.M[Row][Index] * Right.M[Index][Column];
            }
        }
    }

    return Result;
}

FDoubleMatrix DoubleMatrix::Invert(const FDoubleMatrix& Matrix)
{
    double Work[4][8];
    for (int32 Row = 0; Row < 4; ++Row)
    {
        for (int32 Column = 0; Column < 4; ++Column)
        {
            Work[Row][Column]     = Matrix.M[Row][Column];
            Work[Row][Column + 4] = Row == Column ? 1.0 : 0.0;
        }
    }

    for (int32 Column = 0; Column < 4; ++Column)
    {
        int32 Pivot = Column;
        for (int32 Row = Column + 1; Row < 4; ++Row)
        {
            Pivot = std::fabs(Work[Row][Column]) > std::fabs(Work[Pivot][Column]) ? Row : Pivot;
        }

        if (std::fabs(Work[Pivot][Column]) < 1.0e-300)
        {
            return Matrix;
        }

        for (int32 Index = 0; Index < 8; ++Index)
        {
            const double Swap = Work[Column][Index];
            Work[Column][Index] = Work[Pivot][Index];
            Work[Pivot][Index]  = Swap;
        }

        const double Scale = 1.0 / Work[Column][Column];
        for (int32 Index = 0; Index < 8; ++Index)
        {
            Work[Column][Index] *= Scale;
        }

        for (int32 Row = 0; Row < 4; ++Row)
        {
            if (Row != Column && Work[Row][Column] != 0.0)
            {
                const double Factor = Work[Row][Column];
                for (int32 Index = 0; Index < 8; ++Index)
                {
                    Work[Row][Index] -= Factor * Work[Column][Index];
                }
            }
        }
    }

    FDoubleMatrix Result;
    for (int32 Row = 0; Row < 4; ++Row)
    {
        for (int32 Column = 0; Column < 4; ++Column)
        {
            Result.M[Row][Column] = Work[Row][Column + 4];
        }
    }

    return Result;
}
