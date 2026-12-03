#pragma once

/*
        GiClip.h - the pure toroidal clipmap math of PhosphorGI: the voxel
        ladders, origin snapping, the nested coverage invariant, the wrapped
        texel addressing and the refill boxes of a scrolled clip

        Rules
        ================================================================================
        - Header only, no module state, no allocation: plain math over floats,
                        safe anywhere (the tests compile and run it without the Kernel).
        - Every function takes the clip's parameters (voxel size, width) as
                        arguments: the module owns the state, this header owns the
                        formulas.

        Notes
        ================================================================================
        - The design document, section 6.1: N levels share the same texel
                        dimensions; the voxel size of level i is V0 * 2^i, each level is
                        centred on the camera and snapped to a multiple of its own
                        voxel size, and a finer level must lie fully inside the next
                        coarser one.
        - The snapping policy makes the nesting invariant structural: two levels
                        snapped from the same camera position sit at most
                        V_coarse / 2 + V_fine / 2 apart per axis, and the coarser
                        coverage is W / 2 * V_fine wider per side than the finer one,
                        so any width of at least 4 texels nests unconditionally.
        - The toroidal addressing wraps with modulo: a clip's texel storage never
                        moves when the camera does, only the newly exposed slabs are
                        rewritten (at most one box per axis side, and a move of less
                        than a voxel exposes nothing).
*/

#include "../Utils/Types.h"

#include <math.h>

// Voxel size of clip Level over the finest voxel size (V0 * 2^Level).
static inline F32 GiClipVoxelSize(F32 BaseVoxelSize, U32 Level)
{
        return BaseVoxelSize * (F32)(1ull << Level);
}

/* Clip the level ladder at the given level count (a plain clamp: the settings
 * table of the design document bounds the clip counts). */
static inline U32 GiClipClampLevel(U32 Level, U32 ClipCount)
{
        return Level < ClipCount ? Level : ClipCount - 1;
}

/* Half extent of one clip's coverage in world meters: Width texels wide at
 * VoxelSize, centred on the origin. */
static inline F32 GiClipHalfExtent(U32 Width, F32 VoxelSize)
{
        return (F32)Width * VoxelSize * 0.5f;
}

/* The clip level that covers a world point at Distance from the camera: the
 * level whose half extent first reaches the distance (level 0 near, one
 * coarser per doubling), clamped into the ladder. Keep in sync with the
 * GiGather level selection of Lighting.comp / Forward.frag. */
static inline U32 GiClipLevelForDistance(F32 Distance, U32 Width, F32 BaseVoxelSize, U32 ClipCount)
{
    F32 Reach = GiClipHalfExtent(Width, BaseVoxelSize);
    U32 Level = 0;

    if (ClipCount == 0)
    {
        return 0;
    }
    while (Level + 1 < ClipCount && Distance > Reach)
    {
        ++Level;
        Reach *= 2.0f;
    }
    return Level;
}

/* The clip origin (coverage centre) of a camera position: snapped to a
 * multiple of the clip's own voxel size, per axis. */
static inline void GiClipSnapOrigin(F32 Origin[3], const F32 CameraPosition[3], F32 VoxelSize)
{
        U32 K;

        for (K = 0; K < 3; ++K)
        {
                Origin[K] = floorf(CameraPosition[K] / VoxelSize) * VoxelSize;
        }
}

/* Whether the finer clip's coverage lies fully inside the coarser one (the
 * nesting invariant). Both origins must come from GiClipSnapOrigin of the
 * same camera position with the same width; equal widths of at least 4
 * texels make this unconditionally true (see the Notes). */
static inline Bool GiClipNested(const F32 FineOrigin[3], F32 FineVoxelSize, const F32 CoarseOrigin[3], F32 CoarseVoxelSize, U32 Width)
{
        F32 FineHalf = GiClipHalfExtent(Width, FineVoxelSize);
        F32 CoarseHalf = GiClipHalfExtent(Width, CoarseVoxelSize);
        U32 K;

        for (K = 0; K < 3; ++K)
        {
                F32 Distance = FineOrigin[K] - CoarseOrigin[K];

                if (fabsf(Distance) > CoarseHalf - FineHalf)
                {
                        return false;
                }
        }
        return true;
}

/* The wrapped texel index of a world coordinate along one axis: the clip's
 * coverage spans [Origin - Half, Origin + Half), a texel's storage address is
 * its voxel distance from the origin plus the half width, wrapped around the
 * width (the toroidal modulo addressing). */
static inline I32 GiClipWrapTexel(F32 World, F32 Origin, F32 VoxelSize, U32 Width)
{
        I32 Voxel = (I32)floorf((World - Origin) / VoxelSize) + (I32)(Width / 2);
        I32 Index = Voxel % (I32)Width;

        if (Index < 0)
        {
                Index += (I32)Width;
        }
        return Index;
}

// One world-space axis-aligned box of refill work (a newly exposed slab).
typedef struct GiClipRefillBox
{
        F32 Min[3];
        F32 Max[3];
} GiClipRefillBox;

// Refill boxes a single scrolled clip can expose at once (one per axis side).
#define GI_CLIP_MAX_REFILL_BOXES 6

/* The world boxes a clip move newly exposed: the new coverage minus the old
 * one, at most one box per axis side (a move of less than a whole voxel
 * exposes nothing). The boxes cover the full cross section of the clip on
 * the other axes, so an axis-parallel move can overlap its neighbours' boxes
 * at the corners - harmless for slab marking, the worst case re-marks a
 * texel twice. Returns the box count written into Out. */
static inline U32 GiClipRefillBoxes(const F32 OldOrigin[3], const F32 NewOrigin[3], F32 VoxelSize, U32 Width, GiClipRefillBox Out[GI_CLIP_MAX_REFILL_BOXES])
{
        F32 Half = GiClipHalfExtent(Width, VoxelSize);
        U32 Count = 0;
        U32 K;

        for (K = 0; K < 3; ++K)
        {
                F32 Shift = NewOrigin[K] - OldOrigin[K]; // a whole multiple of the voxel size

                if (Shift == 0.0f)
                {
                        continue;
                }
                Out[Count].Min[0] = NewOrigin[0] - Half;
                Out[Count].Max[0] = NewOrigin[0] + Half;
                Out[Count].Min[1] = NewOrigin[1] - Half;
                Out[Count].Max[1] = NewOrigin[1] + Half;
                Out[Count].Min[2] = NewOrigin[2] - Half;
                Out[Count].Max[2] = NewOrigin[2] + Half;
                if (Shift > 0.0f) // the clip walked towards +axis: the far side is new
                {
                        Out[Count].Min[K] = OldOrigin[K] + Half;
                        Out[Count].Max[K] = NewOrigin[K] + Half;
                }
                else // towards -axis: the near side is new
                {
                        Out[Count].Min[K] = NewOrigin[K] - Half;
                        Out[Count].Max[K] = OldOrigin[K] - Half;
                }
                ++Count;
        }
        return Count;
}

/* The full coverage box of a clip (the InvalidateAll refill: every texel of
 * the clip rewrites). */
static inline void GiClipCoverageBox(const F32 Origin[3], F32 VoxelSize, U32 Width, GiClipRefillBox* Out)
{
        F32 Half = GiClipHalfExtent(Width, VoxelSize);
        U32 K;

        for (K = 0; K < 3; ++K)
        {
                Out->Min[K] = Origin[K] - Half;
                Out->Max[K] = Origin[K] + Half;
        }
}
