#pragma once

/*
        Utils.h - shared helpers used by every kernel module. Header only:
        plain C, no allocation, no module calls, safe inside crash handlers.
*/

#include "Types.h"

#define UTILS_UNUSED(X) ((void)(X))
#define UTILS_ARRAY_COUNT(A) (sizeof(A) / sizeof((A)[0]))

#define UTILS_CLAMP(V, Lo, Hi) ((V) < (Lo) ? (Lo) : ((V) > (Hi) ? (Hi) : (V)))

// Bounded string copy; always NUL-terminated (strncpy triggers the /sdl secure-CRT error).
static inline void Utils_CopyString(C8* Dst, const C8* Src, ISize Capacity)
{
    ISize I = 0;

    if (Capacity <= 0) // never write past a zero-capacity destination
    {
        return;
    }
    while (I + 1 < Capacity && Src[I] != '\0')
    {
        Dst[I] = Src[I];
        ++I;
    }
    Dst[I] = '\0';
}
