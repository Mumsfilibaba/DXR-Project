#include "DoubleMatrixTests.h"

#include <Core/Math/DoubleMatrix.h>

#include "TestCommon/TestMacros.h"

#include <cmath>

static bool IsNear(const FDoubleMatrix& Left, const FDoubleMatrix& Right, double Tolerance)
{
    for (int32 Row = 0; Row < 4; ++Row)
    {
        for (int32 Column = 0; Column < 4; ++Column)
        {
            if (!(std::fabs(Left.M[Row][Column] - Right.M[Row][Column]) <= Tolerance))
            {
                return false;
            }
        }
    }

    return true;
}

bool DoubleMatrix_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A product transforms by its left matrix first, row vectors standing to the left"));
    {
        const FDoubleMatrix Scale  = { { { 2, 0, 0, 0 }, { 0, 3, 0, 0 }, { 0, 0, 4, 0 }, { 0, 0, 0, 1 } } };
        const FDoubleMatrix Move   = { { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 5, 6, 7, 1 } } };
        const FDoubleMatrix Scaled = { { { 2, 0, 0, 0 }, { 0, 3, 0, 0 }, { 0, 0, 4, 0 }, { 5, 6, 7, 1 } } };
        const FDoubleMatrix Moved  = { { { 2, 0, 0, 0 }, { 0, 3, 0, 0 }, { 0, 0, 4, 0 }, { 10, 18, 28, 1 } } };
        TEST_EXPECT(IsNear(DoubleMatrix::Multiply(Scale, Move), Scaled, 0.0) && IsNear(DoubleMatrix::Multiply(Move, Scale), Moved, 0.0));
        TEST_EXPECT(IsNear(DoubleMatrix::Multiply(Move, DoubleMatrix::MakeIdentity()), Move, 0.0) && IsNear(DoubleMatrix::Multiply(DoubleMatrix::MakeIdentity(), Move), Move, 0.0));
    }

    TEST_SECTION(TEXT("A quarter turn about each axis carries the next axis onto the one after it"));
    {
        const FDoubleMatrix Turns[] =
        {
            { { { 1, 0, 0, 0 }, { 0, 0, 1, 0 }, { 0, -1, 0, 0 }, { 0, 0, 0, 1 } } },
            { { { 0, 0, -1, 0 }, { 0, 1, 0, 0 }, { 1, 0, 0, 0 }, { 0, 0, 0, 1 } } },
            { { { 0, 1, 0, 0 }, { -1, 0, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } } },
        };
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            TEST_EXPECT(IsNear(DoubleMatrix::MakeAxisRotation(Axis, 90.0), Turns[Axis], 1.0e-15));
            TEST_EXPECT(IsNear(DoubleMatrix::MakeAxisRotation(Axis, -90.0), DoubleMatrix::Invert(Turns[Axis]), 1.0e-15));
        }
    }

    TEST_SECTION(TEXT("An inverse undoes its matrix, with zeros where elimination starts too, and a singular matrix has itself"));
    {
        const FDoubleMatrix General = { { { 1, 2, 3, 0 }, { 0, 4, 5, 0 }, { 1, 0, 6, 0 }, { 7, 8, 9, 1 } } };
        const FDoubleMatrix Turned  = { { { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 1, 0, 0, 0 }, { 5, 6, 7, 1 } } };
        const FDoubleMatrix Tiny    = { { { 1.0e-40, 0, 0, 0 }, { 0, 1.0e-40, 0, 0 }, { 0, 0, 1.0e-40, 0 }, { 0, 0, 0, 1 } } };
        for (const FDoubleMatrix& Matrix : { General, Turned, Tiny })
        {
            const FDoubleMatrix Inverse = DoubleMatrix::Invert(Matrix);
            TEST_EXPECT(IsNear(DoubleMatrix::Multiply(Matrix, Inverse), DoubleMatrix::MakeIdentity(), 1.0e-12) && IsNear(DoubleMatrix::Multiply(Inverse, Matrix), DoubleMatrix::MakeIdentity(), 1.0e-12));
        }

        const FDoubleMatrix Flat = { { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 0, 0 }, { 5, 6, 7, 1 } } };
        TEST_EXPECT(IsNear(DoubleMatrix::Invert(Flat), Flat, 0.0));
    }

    TEST_END();
}
