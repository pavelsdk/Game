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
        - The GPU side lives in the module (GiGpu.c): the world SDF clipmaps,
                        the lit surface cache, the albedo scene clipmap, the request
                        queues and the radiance/irradiance probe clipmap of the
                        design document's grid (sections 5.1, 6.2,
                        6.3, 6.4). Every probe owns an 8x8 octahedral
                        radiance map (GI_MAP_WIDTH, R11G11B10F, the
                        level-stacked 3D texture packs a probe's map as a
                        block) - the radiance grid - and the update pass
                        (GiProbeUpdate.comp) traces a jittered ray per
                        refreshed map texel of the rotating level through the
                        world SDF - one level rotating
                        per frame - reads each hit's radiance from the hashed
                        surface cache, queues a request for the missing or stale
                        cells (the relight pass fills them next frame) and falls
                        back onto the previous frame's grid, and blends the
                        rays into the map's texels (the miss term is the
                        analytic sky). The irradiance the shading gathers is
                        the SH L1 projection of the blended map (section
                        6.4): the level-stacked E(n) = A + B*n textures (A
                        the mean,
                        B the linear direction term, the A texture's alpha the
                        convergence age) carry A = 1/4 * sum(w * L) and
                        B = 1/2 * sum(w * L * D) over the map's texels, the w
                        the texels' octahedral solid angles. The world
                        passes that feed the model
                        (Gi_RecordWorld): the box clear (GiSdfClear.comp)
                        resets the newly exposed slabs of a scrolled clip and the
                        invalidated boxes, the G-buffer feed (GiFeed.comp) marks
                        and carves the SDF from a stochastic subset of the
                        frame's pixels, writes the albedo scene and relights
                        the samples into the cache (the diffuse relight of the
                        design's section 6.3 - the sample's own emission plus
                        its albedo times the sun with its shadow term, the local
                        light pages, the punctual lights of its cluster and the
                        previous frame's grid, so the bounces accumulate), the
                        relaxation sweeps (GiSdfRelax.comp, one rotating level
                        per frame) propagate the lower-bound distance field
                        outward from the marks, and the request relight
                        (GiRelight.comp) lights the cells the rays asked for
                        (the albedo scene's colour, the SDF gradient's normal,
                        the sun with its shadow and every punctual light with
                        its PhosphorShadows page). The lighting and forward
                        passes gather the covering level's eight nearest probes
                        trilinearly and replace the flat ambient with
                        albedo / pi * E(n). Initialize the module after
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
                        of every moved clip as refill boxes; up to
                        GI_SDF_CLEAR_BOXES of them (the invalidation boxes
                        first) drain per frame into the world uniform and the
                        box clear pass resets the covered texels - the rest wait
                        in the bounded queue for their turn. The surface cache
                        cells of a destroyed box age out through the eviction
                        (the cache carries no spatial index to sweep a box).
        - The single quality value (0 to 1, the design document section 8)
                        scales the feed pixel budget, the trace distance, the relax
                        sweep count and the filter pass count of the passes; the
                        effective values land in the Gi_GetSettings snapshot.
        - Invalidation: destruction and construction mark an axis-aligned box
                        (the queue is bounded, an overflow degrades to a full
                        invalidation), a teleport or level change invalidates everything.
                        The boxes drain through the box clear pass, exactly like the
                        refills.
        - The module's gp (a 64 MiB large arena default: the small book
                        keeping allocates through it; the SDF, the cache and the
                        probe storage live in the renderer's device memory)
                        carries the clip state and the queues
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
#define GI_FEED_PIXELS_MIN 1024
#define GI_PROBE_VOXEL_DEFAULT 1.0f
#define GI_PROBE_WIDTH_DEFAULT 32
#define GI_PROBE_CLIPS_MAX 3 // the GiGpuUniform origins are sized for this
#define GI_SDF_CLIPS_GPU_MAX 5 // the GiGpuUniform's SDF origins are sized for this (SdfClips clamps)
#define GI_SDF_CLEAR_BOXES 8 // the per-frame refill / invalidation boxes the world uniform carries
#define GI_ALBEDO_CLIPS_GPU 2 // the albedo scene clipmap's levels (the SDF ladder's finest two)
#define GI_CACHE_ENTRIES_GPU 262144 // the surface cache's fixed power-of-two capacity (the atomics mask into it)
#define GI_CACHE_REQUESTS_MAX 8192 // the request queue's entries per frame slot
#define GI_MAP_WIDTH 8 // the radiance grid's octahedral map resolution per axis (the design's 8x8, R11G11B10F)

typedef struct GiParams
{
        STR Name; // optional, copied into memory reports ("gi" when NULL)
        F32 Quality; // 0..1, the single quality value (section 8); 0 -> 1
        U32 SdfClips; // 0 -> 5 (clamped to GI_SDF_CLIPS_GPU_MAX: the GPU uniform's ladder)
        U32 SdfWidth; // 0 -> 128 (texels per axis, a power of two)
        F32 SdfVoxelSize; // 0 -> 0.15 (meters, the finest clip's voxel)
        U32 RadianceClips; // 0 -> 3, the irradiance probe clipmap's levels (clamped to 3)
        U32 SurfaceCacheEntries; // 0 -> 393216 (informational: the GPU cache is the fixed GPU capacity)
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

// The GPU side (the radiance/irradiance probe clipmap of the design
// document's grid: sections 5.1, 6.4 - every probe blends a per-texel
// octahedral radiance map toward the lit world, a traced hit reading the lit
// surface cache (a missing or stale cell queues a request and leans on the
// previous frame's grid, so bounces accumulate over frames), and the
// E(n) = A + B*n irradiance the shading passes gather trilinearly is the
// SH L1 projection of the blended map - the design's "irradiance grid
// derived from radiance")

/* The per-frame GPU uniform of the world and probe passes. Keep in sync with
 * the GiData block of GiSdfClear.comp, GiSdfRelax.comp, GiFeed.comp,
 * GiRelight.comp and GiProbeUpdate.comp (the shading passes declare the
 * shorter prefix up to Feed - a valid prefix of the same buffer). */
typedef struct GiGpuUniform
{
        F32 Origin[GI_PROBE_CLIPS_MAX][4]; // per probe level: xyz = the min corner (world, snapped to the voxel), w = the voxel size
        F32 Params[4]; // x: active, y: the update level, z: the ray count, w: the frame seed (the jitter)
        F32 Gather[4]; // x: the gather intensity (1 neutral), y: the walked levels' bitmask (the update damps exactly those levels' probe ages), z: the feed sample budget of the frame (the stratified sample grid), w unused
        F32 Feed[4]; // xyz: the punctual feed bound (the lights' peak diffuse radiance, the relight's outlier clamp), w unused
        F32 SdfOrigin[GI_SDF_CLIPS_GPU_MAX][4]; // per SDF clip: xyz = the min corner, w = the voxel size
        F32 World[4]; // x: the frame stamp (u32 bits), y: the trace distance, z: the cache entries, w: the SDF relaxation sweeps of the frame
        F32 Clear[GI_SDF_CLEAR_BOXES][4]; // xyz: the box min, w: the clip level (-1 every level, -2 the empty sentinel)
        F32 ClearMax[GI_SDF_CLEAR_BOXES][4]; // xyz: the box max, w unused
        F32 Scroll[GI_PROBE_CLIPS_MAX][4]; // per probe level: xyz = the accumulated origin snap in probe cells since the pair the frame reads was written (every probe fetch shifts by it, so the stored probes stay attached to the world as the clipmap walks), w unused - the value of the parity the frame's gathers read
} GiGpuUniform;

/* One update pass: the frame's images and buffers the pass's relight reads.
 * The renderer fills and records it between its lighting and its resolve (or
 * onto the async compute queue's batch, when the adapter exposes a compute-only
 * family). */
typedef struct GiGpuFrame
{
        VkImageView SunShadowView; // the sun shadow cascade array, comparison sampled (the relight's sun term)
        VkSampler ShadowSampler; // the renderer's comparison sampler of both shadow maps
        VkImageView LocalShadowView; // the PhosphorShadows page atlas, comparison sampled (the relight's punctual term)
        VkBuffer LightBuffer; // the frame's lights (the relight's punctual term, view space)
        VkBuffer ClusterLights; // the frame's cluster light lists (the relight looks each sample's cluster up)
        VkImageView AlbedoView; // SHADER_READ_ONLY
        VkImageView NormalView; // SHADER_READ_ONLY
        VkImageView VelocityView; // SHADER_READ_ONLY: the M0 motion vector target, z the dynamic-pixel flag the feed skips (the design's 6.7; 2 marks a pixel the previous frame put behind its camera - no trustworthy history sample)
        VkImageView DepthView; // SHADER_READ_ONLY
        VkImageView EmissiveView; // SHADER_READ_ONLY: the relight's own emission term
        F32 PunctualPeak[3]; // the lights' peak diffuse radiance (color * intensity * 4 / pi per channel): the feed clamp's punctual bound
        U32 Width; // the render resolution
        U32 Height;
        U32 FrameSlot; // the renderer's frame slot (the idle per-slot set is rewritten)
        VkDescriptorSet FrameSet; // set 0: the renderer's frame uniform and the local shadow page table
        Bool Async; // the batch records onto the async compute queue (the pass barriers scope the compute stages alone, the timeline semaphore carries the cross-queue hand-offs)
} GiGpuFrame;

/* Record the world passes of the frame (the box clear, the G-buffer feed,
 * the SDF relaxation sweeps and the request relight) into the frame's
 * command buffer, before Gi_RecordUpdate - the probe trace reads what they
 * leave behind. Returns false without recording anything when the module is
 * off or its GPU objects could not be created; the frame then runs without
 * GI. The frame slot's fence was waited on at BeginFrame, so the per-slot
 * uniform and sets are idle to rewrite. */
Bool Gi_RecordWorld(VkCommandBuffer Command, const GiGpuFrame* Frame);

/* Record the probe update pass (the pipeline, the sets and the handoff
 * barrier) into the frame's command buffer, after Gi_RecordWorld of the same
 * frame and command buffer (the world pass writes the per-slot set bindings
 * this pass binds; a rewrite here would update sets the command buffer
 * already bound, invalidating it). Returns false without recording
 * anything when the module is off or its GPU objects could not be created;
 * the frame then just runs without GI. The frame slot's fence was waited on
 * at BeginFrame, so the per-slot uniform is idle to rewrite. */
Bool Gi_RecordUpdate(VkCommandBuffer Command, const GiGpuFrame* Frame);

/* Fill the world and probe passes' GPU uniform from the module state (the
 * level ladders' origins, the rotating update level, the ray count, the
 * frame seed and stamp, the quality budgets and the drained boxes); the
 * feed bound of the Feed vec4 is the renderer's per-frame knowledge, so
 * Gi_RecordWorld writes it from the GiGpuFrame after this call (the update
 * pass of the same frame reads the uniform the world pass left - the same
 * command buffer, the same content). */
void Gi_WriteProbeUniform(GiGpuUniform* Out);

/* The probe grid bindings for the shading gathers of the frame being
 * recorded: the pair the last completed update wrote, the same pair the world
 * passes' relight and the update's history read (the update rewrites the other
 * pair of the ping-pong, so the gathers never share a buffer with it, and the
 * frame's GiGpuUniform.Scroll describes exactly this pair). Updated says
 * whether this frame's update already recorded and flipped the parity (the
 * async batch records before the frame's probe bindings, the inline one after
 * them). Returns false when the module is off: the caller binds its own
 * neutral fallbacks instead. */
Bool Gi_GetGatherViews(Bool Updated, VkImageView OutViews[2]);

/* The probe grid bindings for the shading passes (two 3D image views of the
 * level-stacked probe textures, sampled through the renderer's point
 * sampler) and the per-slot GPU uniform buffer. Returns false when the
 * module is off: the caller binds its own neutral fallbacks instead. */
Bool Gi_GetProbeViews(VkImageView OutViews[2]);
VkBuffer Gi_GetFrameUniformBuffer(U32 FrameSlot);

/* The world SDF clipmap's view (the level-stacked 3D texture, GENERAL) for
 * whatever debugging front end grows next; false when the module is off. */
Bool Gi_GetSdfView(VkImageView* OutView);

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
        U32 ProbeRays; // the rays each updated probe traces, 16..64 by the quality
        U32 FeedPixels; // the G-buffer feed budget of the frame, 1024..32768 by the quality
        F32 TraceDistance; // the coarsest clip's coverage radius, scaled by the quality
        U32 FilterPasses; // the edge-aware filter pass count, 1..3
        U32 RelaxPasses; // the SDF relaxation sweeps per rotating level, 3..8 by the quality
        U32 UpdateLevels; // the probe levels updated per frame, 2 above three quarters quality (faster bounce convergence), else 1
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
