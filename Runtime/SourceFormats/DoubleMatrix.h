#pragma once
#include "Core/Core.h"

// A transform as USD's Gf and FBX keep one, row by row in doubles, with row vectors multiplying it from the left
struct FDoubleMatrix
{
    double M[4][4];
};

struct SOURCEFORMATS_API DoubleMatrix
{
    NODISCARD static FDoubleMatrix MakeIdentity();

    /** @return Returns Left times Right, so a point is transformed by Left first */
    NODISCARD static FDoubleMatrix Multiply(const FDoubleMatrix& Left, const FDoubleMatrix& Right);

    /** @return Returns the inverse by Gauss-Jordan elimination with partial pivoting, or the matrix itself when it's singular */
    NODISCARD static FDoubleMatrix Invert(const FDoubleMatrix& Matrix);
};
