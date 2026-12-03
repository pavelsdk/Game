/*
        Gi.c - the PhosphorGI module state (see Gi.h): the clip ladder, the
        quality settings, the invalidation queue and the per-frame refill work.
*/

#include "Gi.h"
#include "GiClip.h"

#include "../Containers/Containers.h"
#include "../Utils/Utils.h"

#include <string.h>

// Bounds of the clip ladder (the design document's starting values).
#define GI_SDF_CLIPS_MAX 16
#define GI_SDF_WIDTH_MIN 4

/* The refill / invalidation queue is bounded: an overflow degrades to a full
 * invalidation rather than growing without limit (the slab passes consume
 * the queues, so a bounded producer keeps the memory flat). */
#define GI_REFILL_QUEUE_MAX 256
#define GI_INVALIDATION_QUEUE_MAX 64

typedef struct GiClip
{
        F32 VoxelSize;
        F32 Origin[3]; // snapped to VoxelSize, the coverage centre
        Bool Snapped; // false until the first BeginFrame placed it
} GiClip;

typedef struct GiState
{
        Bool Initialized;
        MemoryGp* Gp;
        GiParams Params; // the configured values (defaults filled in)
        GiClip Clips[GI_SDF_CLIPS_MAX];
        U32 ClipCount;
        ContainerArray* Refills; // GiClipRefillBox elements (the slab refill work)
        ContainerArray* Invalidations; // GiClipRefillBox elements (the marked boxes)
        Bool FullyInvalidated; // InvalidateAll: every clip refills
        U64 FrameCount;
} GiState;

static GiState GlobalGi;

// Lifetime

static void GiFillDefaults(GiParams* Params)
{
        if (Params->Name == NULL)
        {
                Params->Name = "gi";
        }
        if (Params->Quality <= 0.0f)
        {
                Params->Quality = 1.0f;
        }
        if (Params->Quality > 1.0f)
        {
                Params->Quality = 1.0f;
        }
        if (Params->SdfClips == 0)
        {
                Params->SdfClips = GI_SDF_CLIPS_DEFAULT;
        }
        if (Params->SdfClips > GI_SDF_CLIPS_MAX)
        {
                Params->SdfClips = GI_SDF_CLIPS_MAX;
        }
        if (Params->SdfWidth < GI_SDF_WIDTH_MIN)
        {
                Params->SdfWidth = GI_SDF_WIDTH_DEFAULT;
        }
        if (Params->SdfVoxelSize <= 0.0f)
        {
                Params->SdfVoxelSize = GI_SDF_VOXEL_DEFAULT;
        }
        if (Params->RadianceClips == 0)
        {
                Params->RadianceClips = GI_RADIANCE_CLIPS_DEFAULT;
        }
        if (Params->SurfaceCacheEntries == 0)
        {
                Params->SurfaceCacheEntries = GI_SURFACE_CACHE_ENTRIES_DEFAULT;
        }
        if (Params->ScreenProbeTileSize == 0)
        {
                Params->ScreenProbeTileSize = GI_SCREEN_PROBE_TILE_DEFAULT;
        }
}

Bool Gi_Initialize(const GiParams* Params)
{
        MemoryGpParams GpParams;
        GiParams Local;
        U32 I;

        if (GlobalGi.Initialized)
        {
                return true;
        }
        if (!Memory_IsInitialized())
        {
                return false;
        }
        if (Params == NULL)
        {
                memset(&Local, 0, sizeof(Local));
                Params = &Local;
        }
        memset(&GlobalGi, 0, sizeof(GlobalGi));
        GlobalGi.Params = *Params;
        GiFillDefaults(&GlobalGi.Params);

        memset(&GpParams, 0, sizeof(GpParams));
        GpParams.Name = GlobalGi.Params.Name;
        GlobalGi.Gp = MemoryGp_Create(&GpParams);
        GlobalGi.Refills = ContainerArray_Create(GlobalGi.Gp, (ISize)sizeof(GiClipRefillBox), MemoryTagRenderer);
        GlobalGi.Invalidations = ContainerArray_Create(GlobalGi.Gp, (ISize)sizeof(GiClipRefillBox), MemoryTagRenderer);
        if (GlobalGi.Gp == NULL || GlobalGi.Refills == NULL || GlobalGi.Invalidations == NULL)
        {
                Gi_Shutdown();
                return false;
        }

        GlobalGi.ClipCount = GlobalGi.Params.SdfClips;
        for (I = 0; I < GlobalGi.ClipCount; ++I)
        {
                GlobalGi.Clips[I].VoxelSize = GiClipVoxelSize(GlobalGi.Params.SdfVoxelSize, I);
                memset(GlobalGi.Clips[I].Origin, 0, sizeof(GlobalGi.Clips[I].Origin));
                GlobalGi.Clips[I].Snapped = false;
        }
        GlobalGi.FullyInvalidated = true; // the first frame refills everything
        GlobalGi.Initialized = true;
        return true;
}

void Gi_Shutdown()
{
        ContainerArray_Destroy(GlobalGi.Refills);
        ContainerArray_Destroy(GlobalGi.Invalidations);
        if (GlobalGi.Gp != NULL)
        {
                MemoryGp_Destroy(GlobalGi.Gp);
        }
        memset(&GlobalGi, 0, sizeof(GlobalGi));
}

Bool Gi_IsInitialized()
{
        return GlobalGi.Initialized;
}

// The frame

void Gi_BeginFrame(const GiFrameInfo* Frame)
{
        U32 I;

        if (!GlobalGi.Initialized || Frame == NULL)
        {
                return;
        }
        if (GlobalGi.FullyInvalidated)
        {
                // a full invalidation refills every clip around the new
                // position: the coverage boxes of all clips queue at once
                for (I = 0; I < GlobalGi.ClipCount; ++I)
                {
                        GiClip* Clip = &GlobalGi.Clips[I];
                        GiClipRefillBox Box;

                        GiClipSnapOrigin(Clip->Origin, Frame->ViewPosition, Clip->VoxelSize);
                        Clip->Snapped = true;
                        GiClipCoverageBox(Clip->Origin, Clip->VoxelSize, GlobalGi.Params.SdfWidth, &Box);
                        if (ContainerArray_GetCount(GlobalGi.Refills) < GI_REFILL_QUEUE_MAX
                                && ContainerArray_Push(GlobalGi.Refills, &Box) == NULL)
                        {
                                // the queue keeps what it has: the slab passes
                                // refill what landed, the next frame re-queues
                                break;
                        }
                }
                GlobalGi.FullyInvalidated = false;
        }
        else
        {
                // the origins walk with the camera: every moved clip queues
                // the refill boxes of its newly exposed slabs (a move of less
                // than a voxel queues nothing)
                for (I = 0; I < GlobalGi.ClipCount; ++I)
                {
                        GiClip* Clip = &GlobalGi.Clips[I];
                        F32 NewOrigin[3];
                        GiClipRefillBox Boxes[GI_CLIP_MAX_REFILL_BOXES];
                        U32 BoxCount;
                        U32 B;

                        GiClipSnapOrigin(NewOrigin, Frame->ViewPosition, Clip->VoxelSize);
                        if (memcmp(NewOrigin, Clip->Origin, sizeof(NewOrigin)) == 0)
                        {
                                if (!Clip->Snapped)
                                {
                                        memcpy(Clip->Origin, NewOrigin, sizeof(NewOrigin));
                                        Clip->Snapped = true; // the first frame of a still camera moves nothing
                                }
                                continue;
                        }
                        BoxCount = GiClipRefillBoxes(Clip->Origin, NewOrigin, Clip->VoxelSize, GlobalGi.Params.SdfWidth, Boxes);
                        memcpy(Clip->Origin, NewOrigin, sizeof(NewOrigin));
                        Clip->Snapped = true;
                        for (B = 0; B < BoxCount; ++B)
                        {
                                if (ContainerArray_GetCount(GlobalGi.Refills) >= GI_REFILL_QUEUE_MAX)
                                {
                                        break; // bounded: the covered slabs refill when the passes catch up
                                }
                                if (ContainerArray_Push(GlobalGi.Refills, &Boxes[B]) == NULL)
                                {
                                        break;
                                }
                        }
                }
        }
        ++GlobalGi.FrameCount;
}

// Quality and invalidation

void Gi_SetQuality(F32 Quality)
{
        if (!GlobalGi.Initialized)
        {
                return;
        }
        if (Quality < 0.0f)
        {
                Quality = 0.0f;
        }
        if (Quality > 1.0f)
        {
                Quality = 1.0f;
        }
        GlobalGi.Params.Quality = Quality;
}

F32 Gi_GetQuality()
{
        return GlobalGi.Initialized ? GlobalGi.Params.Quality : 0.0f;
}

void Gi_InvalidateBox(const F32 Min[3], const F32 Max[3])
{
        GiClipRefillBox Box;
        U32 K;

        if (!GlobalGi.Initialized || Min == NULL || Max == NULL)
        {
                return;
        }
        for (K = 0; K < 3; ++K)
        {
                if (!(Min[K] < Max[K]))
                {
                        return; // an empty or inverted box invalidates nothing
                }
        }
        if (ContainerArray_GetCount(GlobalGi.Invalidations) >= GI_INVALIDATION_QUEUE_MAX)
        {
                Gi_InvalidateAll(); // the queue is full: degrade to the full invalidation
                return;
        }
        for (K = 0; K < 3; ++K)
        {
                Box.Min[K] = Min[K];
                Box.Max[K] = Max[K];
        }
        if (ContainerArray_Push(GlobalGi.Invalidations, &Box) == NULL)
        {
                Gi_InvalidateAll(); // the push cannot fail quietly: every clip refills
        }
}

void Gi_InvalidateAll()
{
        if (!GlobalGi.Initialized)
        {
                return;
        }
        ContainerArray_Clear(GlobalGi.Refills); // a full refill subsumes the queued slabs
        ContainerArray_Clear(GlobalGi.Invalidations);
        GlobalGi.FullyInvalidated = true;
}

// Snapshots

void Gi_GetSettings(GiSettings* Out)
{
        const GiParams* Params;

        if (Out == NULL)
        {
                return;
        }
        memset(Out, 0, sizeof(*Out));
        if (!GlobalGi.Initialized)
        {
                return;
        }
        Params = &GlobalGi.Params;
        Out->Quality = Params->Quality;
        Out->SdfClips = Params->SdfClips;
        Out->SdfWidth = Params->SdfWidth;
        Out->SdfVoxelSize = Params->SdfVoxelSize;
        Out->RadianceClips = Params->RadianceClips;
        Out->SurfaceCacheEntries = Params->SurfaceCacheEntries;
        Out->ScreenProbeTileSize = Params->ScreenProbeTileSize;
        // the quality-scaled budgets (the design document section 8: the
        // value scales the feed pixels, the trace distance and the filter
        // passes; at 0 the same algorithm runs as cheaply as possible)
        Out->FeedPixels = (U32)((F32)GI_FEED_PIXELS_DEFAULT * Params->Quality);
        Out->TraceDistance = GiClipHalfExtent(Params->SdfWidth,
                GiClipVoxelSize(Params->SdfVoxelSize, GiClipClampLevel(Params->SdfClips - 1, Params->SdfClips))) * Params->Quality;
        Out->FilterPasses = 1 + (U32)(Params->Quality * 2.0f + 0.5f); // 1 at 0, 3 at 1
}

void Gi_GetStats(GiStats* Out)
{
        if (Out == NULL)
        {
                return;
        }
        memset(Out, 0, sizeof(*Out));
        if (!GlobalGi.Initialized)
        {
                return;
        }
        Out->FrameCount = GlobalGi.FrameCount;
        Out->ClipCount = GlobalGi.ClipCount;
        memcpy(Out->FinestOrigin, GlobalGi.Clips[0].Origin, sizeof(Out->FinestOrigin));
        Out->PendingRefills = ContainerArray_GetCount(GlobalGi.Refills);
        Out->PendingInvalidations = ContainerArray_GetCount(GlobalGi.Invalidations);
        Out->FullyInvalidated = GlobalGi.FullyInvalidated;
}
