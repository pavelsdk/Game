#pragma once

/*
        Central Gi Module - PhosphorGI, the engine's real-time global
        illumination: dynamic diffuse bounced light and sky light from a
        coarse, camera-centred model of the world in nested clipmaps (see the
        design document "Phosphor Engine Real-Time Global Illumination
        (PhosphorGI)", the implementation follows its sections)

        Rules
        ================================================================================
        - Call Memory_Initialize() first, then Gi_Initialize(), from the main
                        thread. Gi_Shutdown() before Memory_Shutdown().
        - The whole module is main thread only, like every engine module: the
                        frame entry (Gi_BeginFrame) runs before the renderer's frame so
                        the GI state of the frame is settled when the passes record.
        - The module owns no Vulkan objects and no shaders yet: this is the
                        foundation (the clipmap state, the quality settings, the
                        invalidation queue and the refill work of the frame) that the
                        SDF, surface cache and probe passes of the design document's
                        milestones build on. The GPU passes will record through the
                        renderer's command buffers when they land.
        - Failures never crash the process: functions return false / 0. The
                        module is silent.

        Notes
        ================================================================================
        - The clip state: every SDF clip is a toroidal clipmap of SdfWidth^3
                        texels, the finest voxel size SdfVoxelSize doubling per level, each
                        origin snapped to its own voxel size (the pure math lives in
                        GiClip.h, unit tested by the GiTests project). Gi_BeginFrame walks
                        the origins with the camera and collects the newly exposed slabs
                        of every moved clip as refill boxes - the work the slab refill
                        pass of section 7 will consume.
        - The single quality value (0 to 1, the design document section 8)
                        scales the feed pixel budget, the trace distance and the filter
                        pass count of the passes; the effective values land in the
                        Gi_GetSettings snapshot.
        - Invalidation: destruction and construction mark an axis-aligned box
                        (the queue is bounded, an overflow degrades to a full
                        invalidation), a teleport or level change invalidates everything.
                        The boxes wait for the slab passes, exactly like the refills.
        - The module's gp (a 64 MiB large arena default: only the small book
                        keeping allocates today, the SDF and probe storage will join the
                        renderer's device memory) carries the clip state and the queues
                        with the Renderer memory tag.

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Gi\Gi.c plus the pure math of
                        GiClip.h), built as the static Kernel.lib. The pure clip math is
                        also compiled standalone by the GiTests project (utest).
*/

#include "../Utils/Types.h"
#include "../Memory/Memory.h"

// Defaults of the design document's settings table (section 8), used when a
// GiParams field is left at zero.
#define GI_SDF_CLIPS_DEFAULT 5
#define GI_SDF_WIDTH_DEFAULT 128
#define GI_SDF_VOXEL_DEFAULT 0.15f
#define GI_RADIANCE_CLIPS_DEFAULT 3
#define GI_SURFACE_CACHE_ENTRIES_DEFAULT 393216
#define GI_SCREEN_PROBE_TILE_DEFAULT 16
#define GI_FEED_PIXELS_DEFAULT 32768

typedef struct GiParams
{
        STR Name; // optional, copied into memory reports ("gi" when NULL)
        F32 Quality; // 0..1, the single quality value (section 8); 0 -> 1
        U32 SdfClips; // 0 -> 5
        U32 SdfWidth; // 0 -> 128 (texels per axis, a power of two)
        F32 SdfVoxelSize; // 0 -> 0.15 (meters, the finest clip's voxel)
        U32 RadianceClips; // 0 -> 3
        U32 SurfaceCacheEntries; // 0 -> 393216
        U32 ScreenProbeTileSize; // 0 -> 16 (pixels)
} GiParams;

/* Create the module's gp allocator, the clip state and the queues. Returns
* false when the memory module is not initialized or an allocation fails.
* Calling it again while initialized returns true without touching the
* state. */
Bool Gi_Initialize(const GiParams* Params);

/* Release the clip state and the module allocations. Safe to call twice. */
void Gi_Shutdown();

Bool Gi_IsInitialized();

/* One frame of the GI state: the camera drives the clip origins (each clip
 * snaps to its own voxel size), a moved clip queues the refill boxes of its
 * newly exposed slabs. Call once per frame from the main thread, before the
 * renderer's frame. NULL is ignored. */
typedef struct GiFrameInfo
{
        F32 ViewPosition[3]; // the world space camera position
        U32 Width; // the render resolution (the screen probe budget base)
        U32 Height;
} GiFrameInfo;

void Gi_BeginFrame(const GiFrameInfo* Frame);

// Quality and invalidation

/* Switch the single quality value (0..1, clamped): it scales the feed pixel
 * budget, the trace distance and the filter pass count of the passes. */
void Gi_SetQuality(F32 Quality);

F32 Gi_GetQuality();

/* Mark an axis-aligned world box invalid (destruction, construction): the
 * slab passes of the affected clips rewrite it. A NULL / empty box is
 * ignored; the queue is bounded and an overflow degrades to a full
 * invalidation. */
void Gi_InvalidateBox(const F32 Min[3], const F32 Max[3]);

/* Invalidate everything (a teleport or a level change): every clip refills. */
void Gi_InvalidateAll();

// Snapshots

/* The effective settings: the configured values and the quality-scaled
 * derived budgets the passes will consume. */
typedef struct GiSettings
{
        F32 Quality; // the single quality value (0..1)
        U32 SdfClips;
        U32 SdfWidth;
        F32 SdfVoxelSize;
        U32 RadianceClips;
        U32 SurfaceCacheEntries;
        U32 ScreenProbeTileSize;
        U32 FeedPixels; // the G-buffer feed budget of the frame, 32768 at quality 1
        F32 TraceDistance; // the coarsest clip's coverage radius, scaled by the quality
        U32 FilterPasses; // the edge-aware filter pass count, 1..3
} GiSettings;

void Gi_GetSettings(GiSettings* Out);

/* The module stats: the frame counter, the pending slab work and the origin
 * of the finest clip (the debug overlay of the design document section 14
 * grows from here). */
typedef struct GiStats
{
        U64 FrameCount;
        U32 ClipCount;
        F32 FinestOrigin[3]; // the finest clip's snapped origin
        U32 PendingRefills; // refill boxes waiting for the slab passes
        U32 PendingInvalidations; // queued invalidation boxes
        Bool FullyInvalidated; // InvalidateAll landed and no pass drained it yet
} GiStats;

void Gi_GetStats(GiStats* Out);
