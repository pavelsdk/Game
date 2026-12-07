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

/* A scrolled clip's retained texels are stale by the snap amount (the storage
 * window scrolls with the snapped origin, the data does not move): a snap
 * past this many voxels fully refills the clip instead of its exposed slabs -
 * the safety-scaled trace absorbs a small snap's error, a big one (a fast
 * move) would overshoot surfaces and leak through the stale field. */
#define GI_REFILL_FULL_SNAP 4

typedef struct GiClip
{
        F32 VoxelSize;
        F32 Origin[3]; // snapped to VoxelSize, the coverage centre
        Bool Snapped; // false until the first BeginFrame placed it
} GiClip;

// One queued slab of refill or invalidation work (a box plus the clip level
// it belongs to; Level = (F32)(U32)-1 marks every level: a user invalidation).
typedef struct GiBox
{
        F32 Min[3];
        F32 Max[3];
        U32 Level;
} GiBox;

typedef struct GiState
{
        Bool Initialized;
        MemoryGp* Gp;
        GiParams Params; // the configured values (defaults filled in)
        GiClip Clips[GI_SDF_CLIPS_MAX];
        U32 ClipCount;
        GiClip ProbeClips[GI_PROBE_CLIPS_MAX]; // the irradiance probe clipmap ladder: no refill queue, the update pass rotates whole levels, so every level refreshes within LevelCount frames
        U32 ProbeClipCount;
        U32 ProbesMovedMask; // the probe clips that walked this frame, one bit per level: the update damps exactly those levels' probe ages (the history keeps a quarter of its trust)
        I32 ProbeScroll[GI_PROBE_CLIPS_MAX][2][3]; // per probe level and parity: the accumulated origin snap in probe cells since that parity's slab of the level was written (every probe fetch of that parity shifts by it, so the stored probes stay attached to the world as the clipmap walks)
        ContainerArray* Refills; // GiBox elements (the slab refill work)
        ContainerArray* Invalidations; // GiBox elements (the marked boxes)
        U32 RefillHead; // the drained prefix of the refill queue
        U32 InvalidationHead; // the drained prefix of the invalidation queue
        GiBox ClearBoxes[GI_SDF_CLEAR_BOXES]; // this frame's drained boxes (the world uniform copies them)
        U32 ClearCount;
        Bool FullyInvalidated; // InvalidateAll: every clip refills
        Bool Active; // the GPU side's on/off switch
        U64 FrameCount;
} GiState;

static GiState GlobalGi;

// the GPU side's release (GiGpu.c: the probe textures and the update pass)
void GiGpu_Shutdown();
U32 GiGpu_GetUpdateParity(); // the pair the next update writes
U32 GiGpu_GetGatherParity(); // the pair the next update's history and the frame's gathers read

// The pending entries of the drained queues (the helpers live below the
// frame entry that reads them).
static U32 GiPendingRefills();
static U32 GiPendingInvalidations();
static void GiDrainBoxes();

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
        if (Params->SdfClips > GI_SDF_CLIPS_GPU_MAX)
        {
                Params->SdfClips = GI_SDF_CLIPS_GPU_MAX; // the GPU uniform's SDF origin ladder is sized for five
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
        if (Params->ProbeVoxelSize <= 0.0f)
        {
                Params->ProbeVoxelSize = GI_PROBE_VOXEL_DEFAULT;
        }
        if (Params->ProbeWidth < 4)
        {
                Params->ProbeWidth = GI_PROBE_WIDTH_DEFAULT;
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
        GlobalGi.Refills = ContainerArray_Create(GlobalGi.Gp, (ISize)sizeof(GiBox), MemoryTagRenderer);
        GlobalGi.Invalidations = ContainerArray_Create(GlobalGi.Gp, (ISize)sizeof(GiBox), MemoryTagRenderer);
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
        if (GlobalGi.Params.RadianceClips > GI_PROBE_CLIPS_MAX) // the GPU uniform's origins stop there
        {
                GlobalGi.Params.RadianceClips = GI_PROBE_CLIPS_MAX;
        }
        GlobalGi.ProbeClipCount = GlobalGi.Params.RadianceClips;
        for (I = 0; I < GlobalGi.ProbeClipCount; ++I)
        {
                GlobalGi.ProbeClips[I].VoxelSize = GiClipVoxelSize(GlobalGi.Params.ProbeVoxelSize, I);
                memset(GlobalGi.ProbeClips[I].Origin, 0, sizeof(GlobalGi.ProbeClips[I].Origin));
                GlobalGi.ProbeClips[I].Snapped = false;
        }
        GlobalGi.FullyInvalidated = true; // the first frame refills everything
        GlobalGi.Active = true;
        GlobalGi.Initialized = true;
        return true;
}

void Gi_Shutdown()
{
        GiGpu_Shutdown(); // the probe textures and the update pass (the device is still alive at this point)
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
        GlobalGi.ProbesMovedMask = 0;
        if (GlobalGi.FullyInvalidated)
        {
                // a full invalidation refills every clip around the new
                // position: the coverage boxes of all clips queue at once
                for (I = 0; I < GlobalGi.ClipCount; ++I)
                {
                        GiClip* Clip = &GlobalGi.Clips[I];
                        GiClipRefillBox Coverage;
                        GiBox Box;

                        GiClipSnapOrigin(Clip->Origin, Frame->ViewPosition, Clip->VoxelSize);
                        Clip->Snapped = true;
                        GiClipCoverageBox(Clip->Origin, Clip->VoxelSize, GlobalGi.Params.SdfWidth, &Coverage);
                        memset(&Box, 0, sizeof(Box));
                        memcpy(&Box, &Coverage, sizeof(Coverage)); // the Min / Max pair; the Level lands next
                        Box.Level = I;
                        if (GiPendingRefills() < GI_REFILL_QUEUE_MAX
                                && ContainerArray_Push(GlobalGi.Refills, &Box) == NULL)
                        {
                                // the queue keeps what it has: the clear pass
                                // resets what landed, the next frame re-queues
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
                        F32 Snap;
                        U32 BoxCount;
                        U32 B;
                        U32 K;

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
                        // the snap magnitude decides the refill: a small one
                        // queues the exposed slabs (the retained texels are
                        // stale by a snap the safety-scaled trace absorbs), a
                        // big one fully refills - the exposed slabs alone
                        // would keep a lie the trace leaks through
                        Snap = 0.0f;
                        for (K = 0; K < 3; ++K)
                        {
                                F32 Axis = fabsf(NewOrigin[K] - Clip->Origin[K]);

                                if (Axis > Snap)
                                {
                                        Snap = Axis;
                                }
                        }
                        if (Snap > Clip->VoxelSize * (F32)GI_REFILL_FULL_SNAP)
                        {
                                GiClipRefillBox Coverage;
                                GiBox Box;

                                GiClipCoverageBox(NewOrigin, Clip->VoxelSize, GlobalGi.Params.SdfWidth, &Coverage);
                                memset(&Box, 0, sizeof(Box));
                                memcpy(&Box, &Coverage, sizeof(Coverage)); // the Min / Max pair; the Level lands next
                                Box.Level = I;
                                if (GiPendingRefills() >= GI_REFILL_QUEUE_MAX
                                        || ContainerArray_Push(GlobalGi.Refills, &Box) == NULL)
                                {
                                        Gi_InvalidateAll(); // the box cannot queue: the documented degradation, every clip refills
                                        memcpy(Clip->Origin, NewOrigin, sizeof(NewOrigin));
                                        Clip->Snapped = true;
                                        break;
                                }
                        }
                        else
                        {
                                BoxCount = GiClipRefillBoxes(Clip->Origin, NewOrigin, Clip->VoxelSize, GlobalGi.Params.SdfWidth, Boxes);
                                for (B = 0; B < BoxCount; ++B)
                                {
                                        GiBox Box;

                                        if (GiPendingRefills() >= GI_REFILL_QUEUE_MAX)
                                        {
                                                break; // bounded: the covered slabs clear when the passes catch up
                                        }
                                        memcpy(&Box, &Boxes[B], sizeof(*Boxes)); // the Min / Max pair; the Level lands next
                                        Box.Level = I;
                                        if (ContainerArray_Push(GlobalGi.Refills, &Box) == NULL)
                                        {
                                                break;
                                        }
                                }
                        }
                        memcpy(Clip->Origin, NewOrigin, sizeof(NewOrigin));
                        Clip->Snapped = true;
                }
        }
        // the irradiance probe clipmap walks with the camera the same way (the
        // snapped origins ride the GPU uniform; the update pass rotates whole
        // levels, so a moved clip needs no refill queue - its slabs' probes
        // blend toward the fresh lighting within the rotation). A walked
        // level's stored history sits displaced by the snap: the displacement
        // accumulates per level and per parity until a rewrite of that parity
        // consumes it into its fetches (the probe scroll) - both parities
        // accumulate, because the pair a frame reads alternates while a
        // level's two slabs are one rotation apart in age
        for (I = 0; I < GlobalGi.ProbeClipCount; ++I)
        {
                GiClip* Clip = &GlobalGi.ProbeClips[I];
                F32 NewOrigin[3];
                U32 K;

                GiClipSnapOrigin(NewOrigin, Frame->ViewPosition, Clip->VoxelSize);
                if (memcmp(NewOrigin, Clip->Origin, sizeof(NewOrigin)) != 0)
                {
                        // the clip walked with the camera: every probe position
                        // of THIS level is one voxel from its history's, the
                        // update dampens exactly the walked levels' aged
                        // history instead of discarding it
                        GlobalGi.ProbesMovedMask |= 1u << I;
                        for (K = 0; K < 3; ++K)
                        {
                                I32 Snap = (I32)floorf((NewOrigin[K] - Clip->Origin[K]) / Clip->VoxelSize + 0.5f);

                                GlobalGi.ProbeScroll[I][0][K] += Snap;
                                GlobalGi.ProbeScroll[I][1][K] += Snap;
                        }
                }
                memcpy(Clip->Origin, NewOrigin, sizeof(NewOrigin));
                Clip->Snapped = true;
        }
        // the drained boxes of the frame: the invalidations first (explicit
        // user events), then the refill slabs, at most the uniform's capacity -
        // the box clear pass resets them this frame, the rest wait in the
        // queues for their turn
        GiDrainBoxes();
        ++GlobalGi.FrameCount;
}

// The pending entries of a queue (the drained prefix excluded).
static U32 GiPending(ContainerArray* Array, U32 Head)
{
        U32 Count = ContainerArray_GetCount(Array);

        return Head < Count ? Count - Head : 0;
}

static U32 GiPendingRefills()
{
        return GiPending(GlobalGi.Refills, GlobalGi.RefillHead);
}

static U32 GiPendingInvalidations()
{
        return GiPending(GlobalGi.Invalidations, GlobalGi.InvalidationHead);
}

/* Drain up to GI_SDF_CLEAR_BOXES queued boxes into the frame's clear list
 * (the invalidations first, then the refills) and compact the queues when
 * they fully drain. */
static void GiDrainBoxes()
{
        GlobalGi.ClearCount = 0;
        while (GiPendingInvalidations() > 0 && GlobalGi.ClearCount < GI_SDF_CLEAR_BOXES)
        {
                const GiBox* Box = (const GiBox*)ContainerArray_Get(GlobalGi.Invalidations, GlobalGi.InvalidationHead);

                GlobalGi.ClearBoxes[GlobalGi.ClearCount] = *Box;
                ++GlobalGi.ClearCount;
                ++GlobalGi.InvalidationHead;
        }
        while (GiPendingRefills() > 0 && GlobalGi.ClearCount < GI_SDF_CLEAR_BOXES)
        {
                const GiBox* Box = (const GiBox*)ContainerArray_Get(GlobalGi.Refills, GlobalGi.RefillHead);

                GlobalGi.ClearBoxes[GlobalGi.ClearCount] = *Box;
                ++GlobalGi.ClearCount;
                ++GlobalGi.RefillHead;
        }
        if (GiPendingInvalidations() == 0)
        {
                ContainerArray_Clear(GlobalGi.Invalidations);
                GlobalGi.InvalidationHead = 0;
        }
        if (GiPendingRefills() == 0)
        {
                ContainerArray_Clear(GlobalGi.Refills);
                GlobalGi.RefillHead = 0;
        }
}

/* Fill the GPU uniform of the world and probe passes: the two ladders'
 * snapped origins with the voxel sizes, the rotating update level, the
 * quality-scaled ray count, the frame seed and stamp, the budgets and the
 * drained boxes. A NULL Out is ignored; an uninitialized module zeroes it
 * (the shading passes fall back to the flat ambient through Params.x = 0). */
void Gi_WriteProbeUniform(GiGpuUniform* Out)
{
        U32 I;

        if (Out == NULL)
        {
                return;
        }
        memset(Out, 0, sizeof(*Out));
        if (!GlobalGi.Initialized || !GlobalGi.Active)
        {
                return; // Params.x stays 0: the shading gathers fall back to the ambient
        }
        for (I = 0; I < GlobalGi.ProbeClipCount && I < GI_PROBE_CLIPS_MAX; ++I)
        {
                const GiClip* Clip = &GlobalGi.ProbeClips[I];
                U32 K;

                for (K = 0; K < 3; ++K)
                {
                        // the clip's origin is the coverage CENTRE (the
                        // snapped camera position, see GiClipSnapOrigin): the
                        // uniform carries the min corner the shaders index
                        // from - the grid stays centred on the camera
                        Out->Origin[I][K] = Clip->Origin[K]
                                - (F32)(GlobalGi.Params.ProbeWidth / 2) * Clip->VoxelSize;
                }
                Out->Origin[I][3] = Clip->VoxelSize;
        }
        for (I = 0; I < GlobalGi.ClipCount && I < GI_SDF_CLIPS_GPU_MAX; ++I)
        {
                const GiClip* Clip = &GlobalGi.Clips[I];
                U32 K;

                for (K = 0; K < 3; ++K)
                {
                        Out->SdfOrigin[I][K] = Clip->Origin[K]
                                - (F32)(GlobalGi.Params.SdfWidth / 2) * Clip->VoxelSize;
                }
                Out->SdfOrigin[I][3] = Clip->VoxelSize;
        }
        {
                GiSettings Settings;
                U32 Stamp = (U32)GlobalGi.FrameCount;

                Gi_GetSettings(&Settings);
                Out->Params[0] = 1.0f; // active
                Out->Params[1] = (F32)(GlobalGi.FrameCount % GlobalGi.ProbeClipCount); // the update level rotates
                Out->Params[2] = (F32)Settings.ProbeRays;
                Out->Params[3] = (F32)(Stamp & 0xffff); // the jitter seed
                memcpy(&Out->World[0], &Stamp, sizeof(F32)); // the frame stamp as its bit pattern
                Out->World[1] = Settings.TraceDistance;
                Out->World[2] = (F32)GI_CACHE_ENTRIES_GPU;
                Out->World[3] = (F32)Settings.RelaxPasses;
                Out->Gather[2] = (F32)Settings.FeedPixels;
        }
        for (I = 0; I < GI_SDF_CLEAR_BOXES; ++I)
        {
                if (I < GlobalGi.ClearCount)
                {
                        const GiBox* Box = &GlobalGi.ClearBoxes[I];
                        U32 All = 0xFFFFFFFFu;
                        F32 Every = -1.0f;

                        memcpy(Out->Clear[I], Box->Min, sizeof(F32) * 3);
                        memcpy(Out->ClearMax[I], Box->Max, sizeof(F32) * 3);
                        if (Box->Level == All)
                        {
                                Out->Clear[I][3] = Every; // an invalidation: every level
                        }
                        else
                        {
                                Out->Clear[I][3] = (F32)Box->Level;
                        }
                }
                else
                {
                        Out->Clear[I][3] = -2.0f; // the empty sentinel: an unused slot clears nothing
                }
        }
        Out->Gather[0] = 1.0f; // the gather intensity, 1 neutral
        Out->Gather[1] = (F32)GlobalGi.ProbesMovedMask; // the walked levels' bitmask: the update damps exactly those levels' probe ages
        // the per-level probe scroll rides the uniform's tail: the value is
        // the parity the frame's gathers read (the pair the last update
        // wrote - the same pair the relight and the update's history read),
        // and exactly the levels this frame's rotation updates reset the
        // accumulator of the parity they rewrite: that parity's content
        // becomes fresh, the read parity's keeps accumulating until its own
        // rewrite. Every consumer of the grid - the shading gathers, the
        // relight and the update's history - reads that one pair, so one
        // accumulator per level and parity describes them all
        {
                GiSettings Settings;
                U32 UpdateLevel;
                U32 ReadParity = GiGpu_GetGatherParity();
                U32 WriteParity = GiGpu_GetUpdateParity();
                U32 Level;

                Gi_GetSettings(&Settings);
                UpdateLevel = (U32)Out->Params[1]; // the rotation this uniform carries
                for (I = 0; I < GlobalGi.ProbeClipCount && I < GI_PROBE_CLIPS_MAX; ++I)
                {
                        Out->Scroll[I][0] = (F32)GlobalGi.ProbeScroll[I][ReadParity][0];
                        Out->Scroll[I][1] = (F32)GlobalGi.ProbeScroll[I][ReadParity][1];
                        Out->Scroll[I][2] = (F32)GlobalGi.ProbeScroll[I][ReadParity][2];
                        Out->Scroll[I][3] = 0.0f;
                }
                for (Level = 0; Level < Settings.UpdateLevels; ++Level)
                {
                        U32 Rotating = (UpdateLevel + Level) % GlobalGi.ProbeClipCount;

                        GlobalGi.ProbeScroll[Rotating][WriteParity][0] = 0;
                        GlobalGi.ProbeScroll[Rotating][WriteParity][1] = 0;
                        GlobalGi.ProbeScroll[Rotating][WriteParity][2] = 0;
                }
        }
}

// The active switch

void Gi_SetActive(Bool Active)
{
        if (!GlobalGi.Initialized)
        {
                return;
        }
        GlobalGi.Active = Active;
}

Bool Gi_GetActive()
{
        return GlobalGi.Initialized && GlobalGi.Active;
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
        GiBox Box;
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
        if (GiPendingInvalidations() >= GI_INVALIDATION_QUEUE_MAX)
        {
                Gi_InvalidateAll(); // the queue is full: degrade to the full invalidation
                return;
        }
        memset(&Box, 0, sizeof(Box));
        for (K = 0; K < 3; ++K)
        {
                Box.Min[K] = Min[K];
                Box.Max[K] = Max[K];
        }
        Box.Level = 0xFFFFFFFFu; // every clip level: the clear pass applies the box to the whole ladder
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
        GlobalGi.RefillHead = 0;
        GlobalGi.InvalidationHead = 0;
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
        Out->ProbeVoxelSize = Params->ProbeVoxelSize;
        Out->ProbeWidth = Params->ProbeWidth;
        // the quality-scaled budgets (the design document section 8: the
        // value scales the feed pixels, the rays, the trace distance, the relax
        // sweeps and the filter passes; at 0 the same algorithm runs as cheaply
        // as possible - the feed keeps a floor or the cache would starve)
        Out->FeedPixels = GI_FEED_PIXELS_MIN + (U32)((F32)(GI_FEED_PIXELS_DEFAULT - GI_FEED_PIXELS_MIN) * Params->Quality);
        Out->ProbeRays = 16 + (U32)(Params->Quality * 48.0f + 0.5f); // 16 at 0, 64 at 1
        Out->TraceDistance = GiClipHalfExtent(Params->SdfWidth,
                GiClipVoxelSize(Params->SdfVoxelSize, GiClipClampLevel(Params->SdfClips - 1, Params->SdfClips))) * Params->Quality;
        Out->FilterPasses = 1 + (U32)(Params->Quality * 2.0f + 0.5f); // 1 at 0, 3 at 1
        Out->RelaxPasses = 3 + (U32)(Params->Quality * 5.0f + 0.5f); // 3 at 0, 8 at 1
        // two levels per update above three quarters quality: the bounce chain
        // rides the grid (a cell relit this frame feeds the next trace), so
        // every level refreshes half as often - the bounces converge in half
        // the frames; the async compute queue absorbs the doubled update
        Out->UpdateLevels = Params->Quality >= 0.75f ? 2 : 1;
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
        Out->PendingRefills = GiPendingRefills();
        Out->PendingInvalidations = GiPendingInvalidations();
        Out->FullyInvalidated = GlobalGi.FullyInvalidated;
}
