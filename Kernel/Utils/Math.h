#pragma once

/*
        Math.h - column-major 4x4 matrix helpers (right-handed view, Vulkan
        NDC: y down, depth 0..1). Matrices are 16 floats: m[Column * 4 + Row];
        translation in m[12..14]. Header only, no state.
*/

#include "Types.h"

#include <string.h>
#include <math.h>

static inline void MathIdentity(F32 Out[16])
{
    memset(Out, 0, 16 * sizeof(F32));
    Out[0] = 1.0f;
    Out[5] = 1.0f;
    Out[10] = 1.0f;
    Out[15] = 1.0f;
}

static inline void MathMultiply(F32 Out[16], const F32 A[16], const F32 B[16])
{
    F32 Result[16];
    U32 Column;
    U32 Row;
    U32 K;

    for (Column = 0; Column < 4; ++Column)
    {
        for (Row = 0; Row < 4; ++Row)
        {
            F32 Sum = 0.0f;
            for (K = 0; K < 4; ++K)
            {
                Sum += A[K * 4 + Row] * B[Column * 4 + K];
            }
            Result[Column * 4 + Row] = Sum;
        }
    }
    memcpy(Out, Result, sizeof(Result));
}

static inline void MathLookAt(F32 Out[16], const F32 Eye[3], const F32 Target[3], const F32 Up[3])
{
    F32 Forward[3];
    F32 Side[3];
    F32 TrueUp[3];
    F32 Length;
    I32 I;

    for (I = 0; I < 3; ++I)
    {
        Forward[I] = Target[I] - Eye[I];
    }
    Length = sqrtf(Forward[0] * Forward[0] + Forward[1] * Forward[1] + Forward[2] * Forward[2]);
    if (Length < 1e-6f)
    {
        MathIdentity(Out);
        return;
    }
    for (I = 0; I < 3; ++I)
    {
        Forward[I] /= Length;
    }
    // Side = normalize(Forward x Up)
    Side[0] = Forward[1] * Up[2] - Forward[2] * Up[1];
    Side[1] = Forward[2] * Up[0] - Forward[0] * Up[2];
    Side[2] = Forward[0] * Up[1] - Forward[1] * Up[0];
    Length = sqrtf(Side[0] * Side[0] + Side[1] * Side[1] + Side[2] * Side[2]);
    if (Length < 1e-6f)
    {
        MathIdentity(Out);
        return;
    }
    for (I = 0; I < 3; ++I)
    {
        Side[I] /= Length;
    }
    // TrueUp = Side x Forward
    TrueUp[0] = Side[1] * Forward[2] - Side[2] * Forward[1];
    TrueUp[1] = Side[2] * Forward[0] - Side[0] * Forward[2];
    TrueUp[2] = Side[0] * Forward[1] - Side[1] * Forward[0];

    memset(Out, 0, 16 * sizeof(F32));
    Out[0] = Side[0];
    Out[4] = Side[1];
    Out[8] = Side[2];
    Out[1] = TrueUp[0];
    Out[5] = TrueUp[1];
    Out[9] = TrueUp[2];
    Out[2] = -Forward[0];
    Out[6] = -Forward[1];
    Out[10] = -Forward[2];
    Out[12] = -(Side[0] * Eye[0] + Side[1] * Eye[1] + Side[2] * Eye[2]);
    Out[13] = -(TrueUp[0] * Eye[0] + TrueUp[1] * Eye[1] + TrueUp[2] * Eye[2]);
    Out[14] = Forward[0] * Eye[0] + Forward[1] * Eye[1] + Forward[2] * Eye[2];
    Out[15] = 1.0f;
}

static inline void MathPerspective(F32 Out[16], F32 FovYRadians, F32 Aspect, F32 NearZ, F32 FarZ)
{
    F32 Focal = 1.0f / tanf(FovYRadians * 0.5f);

    memset(Out, 0, 16 * sizeof(F32));
    Out[0] = Focal / Aspect;
    Out[5] = -Focal; // Vulkan NDC: y points down
    Out[10] = FarZ / (NearZ - FarZ);
    Out[11] = -1.0f;
    Out[14] = NearZ * FarZ / (NearZ - FarZ);
}

/* Orthographic projection: the axis-aligned box [Left, Right] x [Bottom,
 * Top] x [NearZ, FarZ] (view space, z negative in front) mapped to the
 * Vulkan clip volume (x, y in [-1, 1], depth in [0, 1], y down). */
static inline void MathOrtho(F32 Out[16], F32 Left, F32 Right, F32 Bottom, F32 Top, F32 NearZ, F32 FarZ)
{
    F32 InvRight = 1.0f / (Right - Left);
    F32 InvTop = 1.0f / (Top - Bottom);
    F32 InvDepth = 1.0f / (FarZ - NearZ);

    memset(Out, 0, 16 * sizeof(F32));
    Out[0] = 2.0f * InvRight;
    Out[5] = -2.0f * InvTop;
    Out[10] = InvDepth;
    Out[12] = -(Right + Left) * InvRight;
    Out[13] = (Top + Bottom) * InvTop;
    Out[14] = -NearZ * InvDepth;
    Out[15] = 1.0f;
}

static inline Bool MathInverse(F32 Out[16], const F32 M[16])
{
    F32 A00 = M[0], A01 = M[1], A02 = M[2], A03 = M[3];
    F32 A10 = M[4], A11 = M[5], A12 = M[6], A13 = M[7];
    F32 A20 = M[8], A21 = M[9], A22 = M[10], A23 = M[11];
    F32 A30 = M[12], A31 = M[13], A32 = M[14], A33 = M[15];
    F32 B00 = A00 * A11 - A01 * A10;
    F32 B01 = A00 * A12 - A02 * A10;
    F32 B02 = A00 * A13 - A03 * A10;
    F32 B03 = A01 * A12 - A02 * A11;
    F32 B04 = A01 * A13 - A03 * A11;
    F32 B05 = A02 * A13 - A03 * A12;
    F32 B06 = A20 * A31 - A21 * A30;
    F32 B07 = A20 * A32 - A22 * A30;
    F32 B08 = A20 * A33 - A23 * A30;
    F32 B09 = A21 * A32 - A22 * A31;
    F32 B10 = A21 * A33 - A23 * A31;
    F32 B11 = A22 * A33 - A23 * A32;
    F32 Determinant = B00 * B11 - B01 * B10 + B02 * B09 + B03 * B08 - B04 * B07 + B05 * B06;

    if (fabsf(Determinant) < 1e-12f)
    {
        return false;
    }
    Determinant = 1.0f / Determinant;
    Out[0] = (A11 * B11 - A12 * B10 + A13 * B09) * Determinant;
    Out[1] = (A02 * B10 - A01 * B11 - A03 * B09) * Determinant;
    Out[2] = (A31 * B05 - A32 * B04 + A33 * B03) * Determinant;
    Out[3] = (A22 * B04 - A21 * B05 - A23 * B03) * Determinant;
    Out[4] = (A12 * B08 - A10 * B11 - A13 * B07) * Determinant;
    Out[5] = (A00 * B11 - A02 * B08 + A03 * B07) * Determinant;
    Out[6] = (A32 * B02 - A30 * B05 - A33 * B01) * Determinant;
    Out[7] = (A20 * B05 - A22 * B02 + A23 * B01) * Determinant;
    Out[8] = (A10 * B10 - A11 * B08 + A13 * B06) * Determinant;
    Out[9] = (A01 * B08 - A00 * B10 - A03 * B06) * Determinant;
    Out[10] = (A30 * B04 - A31 * B02 + A33 * B00) * Determinant;
    Out[11] = (A21 * B02 - A20 * B04 - A23 * B00) * Determinant;
    Out[12] = (A11 * B07 - A10 * B09 - A12 * B06) * Determinant;
    Out[13] = (A00 * B09 - A01 * B07 + A02 * B06) * Determinant;
    Out[14] = (A31 * B01 - A30 * B03 - A32 * B00) * Determinant;
    Out[15] = (A20 * B03 - A21 * B01 + A22 * B00) * Determinant;
    return true;
}

static inline void MathTransformPoint(const F32 M[16], const F32 Point[3], F32 Out[3])
{
    Out[0] = M[0] * Point[0] + M[4] * Point[1] + M[8] * Point[2] + M[12];
    Out[1] = M[1] * Point[0] + M[5] * Point[1] + M[9] * Point[2] + M[13];
    Out[2] = M[2] * Point[0] + M[6] * Point[1] + M[10] * Point[2] + M[14];
}
