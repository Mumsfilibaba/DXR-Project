#pragma once
#include "Core/Core.h"

// A transform as USD's Gf and FBX keep one, row by row in doubles, with row vectors multiplying it from the left
struct FDoubleMatrix
{
    double M[4][4];
};

struct CORE_API DoubleMatrix
{
    NODISCARD static FDoubleMatrix MakeIdentity();

    /** @return Returns the turn by an angle about X (0), Y (1) or Z (2), counterclockwise in a right-handed space seen from the axis's positive end */
    NODISCARD static FDoubleMatrix MakeAxisRotation(int32 Axis, double Degrees);

    /** @return Returns Left times Right, so a point is transformed by Left first */
    NODISCARD static FDoubleMatrix Multiply(const FDoubleMatrix& Left, const FDoubleMatrix& Right);

    /** @return Returns the inverse by Gauss-Jordan elimination with partial pivoting, or the matrix itself when it's singular */
    NODISCARD static FDoubleMatrix Invert(const FDoubleMatrix& Matrix);
};
