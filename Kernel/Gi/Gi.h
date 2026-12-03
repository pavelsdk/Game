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
        - The GPU side lives in the module (GiGpu.c): the irradiance probe
                        clipmap of the design document's radiance/irradiance grid
                        (sections 5.1, 6.4). Two level-stacked 3D textures hold each
                        probe's directional irradiance E(n) = A + B*n (A the mean,
                        B the linear direction term, the A texture's alpha the
                        convergence age); the update pass (GiProbeUpdate.comp) gathers
                        a stochastic subset of the frame's lit pixels per probe -
                        form factor weighted, one level rotating per frame - and
                        blends toward them; the lighting and forward passes gather
                        the covering level's eight nearest probes trilinearly and
                        replace the flat ambient with albedo / pi * E(n). The lit
                        HDR feeds the probes with its own indirect light, so the
                        bounces accumulate over frames. Initialize the module after
                        Memory and before the first output: the shading sets bind
                        the module's textures at target creation (neutral renderer
                        dummies stand in while it is off).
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

#include <vulkan/vulkan.h>

// Defaults of the design document's settings table (section 8), used when a
// GiParams field is left at zero.
#define GI_SDF_CLIPS_DEFAULT 5
#define GI_SDF_WIDTH_DEFAULT 128
#define GI_SDF_VOXEL_DEFAULT 0.15f
#define GI_RADIANCE_CLIPS_DEFAULT 3
#define GI_SURFACE_CACHE_ENTRIES_DEFAULT 393216
#define GI_SCREEN_PROBE_TILE_DEFAULT 16
#define GI_FEED_PIXELS_DEFAULT 32768
#define GI_PROBE_VOXEL_DEFAULT 1.0f
#define GI_PROBE_WIDTH_DEFAULT 32
#define GI_PROBE_CLIPS_MAX 3 // the GiGpuUniform origins are sized for this

typedef struct GiParams
{
        STR Name; // optional, copied into memory reports ("gi" when NULL)
        F32 Quality; // 0..1, the single quality value (section 8); 0 -> 1
        U32 SdfClips; // 0 -> 5
        U32 SdfWidth; // 0 -> 128 (texels per axis, a power of two)
        F32 SdfVoxelSize; // 0 -> 0.15 (meters, the finest clip's voxel)
        U32 RadianceClips; // 0 -> 3, the irradiance probe clipmap's levels (clamped to 3)
        U32 SurfaceCacheEntries; // 0 -> 393216
        U32 ScreenProbeTileSize; // 0 -> 16 (pixels)
        F32 ProbeVoxelSize; // 0 -> 1.0 (meters, the finest probe grid's voxel)
        U32 ProbeWidth; // 0 -> 16 (probes per axis, a power of two)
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

// The GPU side (the irradiance probe clipmap of the design document's
// radiance/irradiance grid: sections 5.1, 6.4 - every probe blends toward the
// lit world by gathering stochastic screen samples of the finished HDR
// image, the shading passes read the directional E(n) = A + B*n irradiance
// blended trilinearly over the probes of the covering level; the HDR feeds
// the probes with its own indirect light too, so bounces accumulate over
// frames)

/* The per-frame GPU uniform of the probe pass and the shading gathers. Keep
 * in sync with the GiData block of GiProbeUpdate.comp, Lighting.comp and
 * Forward.frag. */
typedef struct GiGpuUniform
{
        F32 Origin[GI_PROBE_CLIPS_MAX][4]; // per level: xyz = the min corner (world, snapped to the voxel), w = the voxel size
        F32 Params[4]; // x: active, y: the update level, z: the sample count, w: the frame seed (the jitter)
        F32 Gather[4]; // x: the gather intensity (1 neutral), y: the clips walked this frame (the update takes the fresh data whole), z,w unused
} GiGpuUniform;

/* One update pass: the frame's lit images the pass gathers from. The
 * renderer fills and records it between its lighting and its resolve. */
typedef struct GiGpuFrame
{
        VkImageView HdrView; // the lit HDR image, read-only after the lighting pass's handoff barrier
        VkImageView AlbedoView; // SHADER_READ_ONLY
        VkImageView NormalView; // SHADER_READ_ONLY
        VkImageView DepthView; // SHADER_READ_ONLY
        U32 Width; // the render resolution
        U32 Height;
        U32 FrameSlot; // the renderer's frame slot (the idle per-slot set is rewritten)
        VkDescriptorSet FrameSet; // set 0: the renderer's frame uniform
} GiGpuFrame;

/* Record the probe update pass (the pipeline, the sets and the handoff
 * barrier) into the frame's command buffer. Returns false without recording
 * anything when the module is off or its GPU objects could not be created;
 * the frame then just runs without GI. The frame slot's fence was waited on
 * at BeginFrame, so the per-slot uniform and set are idle to rewrite. */
Bool Gi_RecordUpdate(VkCommandBuffer Command, const GiGpuFrame* Frame);

/* Fill the probe pass's GPU uniform from the module state (the level
 * origins, the rotating update level, the sample count, the frame seed). */
void Gi_WriteProbeUniform(GiGpuUniform* Out);

/* The probe grid bindings for the shading passes (two 3D image views of the
 * level-stacked probe textures, sampled through the renderer's point
 * sampler) and the per-slot GPU uniform buffer. Returns false when the
 * module is off: the caller binds its own neutral fallbacks instead. */
Bool Gi_GetProbeViews(VkImageView OutViews[2]);
VkBuffer Gi_GetFrameUniformBuffer(U32 FrameSlot);

/* Switch the GPU side on or off at runtime (the probe update stops and the
 * shading passes fall back to the flat ambient). The initial state is on. */
void Gi_SetActive(Bool Active);

Bool Gi_GetActive();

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
        F32 ProbeVoxelSize;
        U32 ProbeWidth;
        U32 ProbeSamples; // the screen samples each updated probe gathers, 16..64 by the quality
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
