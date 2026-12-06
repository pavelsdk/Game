# Phosphor Engine: Real-Time Global Illumination (PhosphorGI)

Design document · Draft v0.1 · 24 November 2026

Status: proposal. Target: Windows, Vulkan, clustered deferred renderer, C codebase.

## 1. Overview

PhosphorGI adds dynamic diffuse global illumination (bounced light plus sky light) to the Phosphor renderer. It needs no baking, uses little memory, and is meant to cost a few milliseconds or less per frame on mid-range hardware.

It is an independent implementation of ideas published by Gaijin Entertainment for Dagor Engine: the 2019 GDC talk on scalable real-time GI, and the open-source daGI2 library. No Dagor code is copied. Numbers quoted from Dagor are reference values to tune against, not guarantees.

The core idea: keep a coarse, camera-centred, lit model of the world in nested clipmaps. Update it a little each frame from what the G-buffer already sees. Trace rays through it to fill light caches. Let each pixel read its indirect light from those caches.

## 2. Goals and non-goals

**Goals**

- Fully dynamic: time of day, moving lights, destruction and construction update lighting with no bake step.
- Multiple bounces and sky light, converging over a few frames.
- Large worlds: cost depends on the camera’s surroundings, not on world size.
- Scalable: quality presets that trade resolution and update rate, plus a cheap mode for when GPU time is short.
- No dependency on hardware ray tracing.
- Modular: GI lives in its own module behind a small C API.

**Non-goals for v1**

- Glossy or mirror reflections from GI data. Reflections stay with SSR and probes; GI only corrects their brightness.
- Caustics and accurate area-light GI.
- Instant response to teleports. A short convergence window is accepted.

## 3. References and licensing

- Gaijin Entertainment, GDC 2019: Scalable Real-Time Global Illumination for Large Scenes (also published as a written article on the Enlisted site).
- Dagor Engine open-source repository, `prog/gameLibs/daGI2` (BSD 3-Clause). Read for ideas and structure only.
- Related published techniques: DDGI (Majercik et al.), screen-space radiance caching (Wright, 2021), practical voxel GI (Panteleev, 2014), ambient cubes (Valve, 2004).

Policy: implement from this document, not from source files. If any Dagor code or shader text is ever copied, the BSD notice must be kept. Patents are not assessed here and should be reviewed before a commercial release.

## 4. Renderer prerequisites

PhosphorGI assumes these exist in the renderer. Items marked (new) must be added first.

| Requirement | Why it is needed |
| --- | --- |
| Deferred G-buffer: depth, normal, albedo, roughness, metalness | Pixel relighting and SDF marking |
| Motion vectors (new) | Reprojecting probe history |
| Per-pixel dynamic-object flag (new) | Keeps moving objects out of the static scene |
| Translucency or foliage channel (new) | Stops sparse grass from darkening the ground below it |
| Clustered deferred lighting as a compute function that accepts a list of pixels (new) | Relights arbitrary G-buffer pixels in one dispatch |
| Shadow term readable from compute | Lighting for the surface cache |
| Sky radiance function (analytic or LUT) | Rays that escape the scene |
| History textures | Temporal filtering |
| Compute indirect dispatch and barrier management | Almost every GI pass is compute |
| Blue-noise texture | Ray jitter without visible patterns |

## 5. Architecture

### 5.1 Data structures

| Structure | Purpose | Layout | Updated |
| --- | --- | --- | --- |
| World SDF | Ray tracing | 3D texture clipmap, quantized distance | From G-buffer and static geometry |
| Albedo scene (optional) | Surface colour at ray hits | 3D texture clipmap | From G-buffer |
| Surface cache | Lit radiance at hit points | Hashed buffer, 16 B entries | G-buffer feed and requested relights |
| Radiance grid | Stable, long-range radiance | Probe clipmap, octahedral radiance | Random subset per frame |
| Irradiance grid | Cheap sampling by pixels and dynamic objects | SH L1 or ambient cube per probe | Derived from radiance |
| Screen probes | Detailed per-pixel GI | One probe per 16x16 tile, 8x8 octahedral radiance | Every frame |
| Indirect result | Final indirect light | Per-pixel RGB | Every frame |

### 5.2 Frame flow

1. Move clip origins; refill newly exposed slabs.
2. Render the G-buffer and shadows.
3. Feed GI from the G-buffer: mark and carve the SDF, update albedo, refresh surface-cache cells.
4. Update the radiance grid and irradiance grid.
5. Place, trace, filter and resolve screen probes. Relight any surface-cache cells the traces requested, then patch the missed texels.
6. Light the scene, adding GI to the clustered deferred result.
7. Light transparent and dynamic objects from the irradiance grid.

## 6. Component design

### 6.1 Toroidal clipmaps

- N levels share the same texel dimensions. The voxel size of level i is V0 x 2^i, so detail is fine near the camera and coverage is wide far away.
- Each level is centred on the camera and snapped to a multiple of its own voxel size. A finer level must lie fully inside the next coarser one.
- Addressing wraps with modulo. When the camera moves, only the newly exposed slabs (at most three boxes per move) are rewritten. Nothing is copied.
- Refill new slabs from the coarser level where possible, so finer levels start with sensible data.
- At the border between levels, blend toward the coarser level over one or two texels to hide seams.

### 6.2 World SDF

The SDF is only a tracing aid. It must give a safe lower bound on the distance to the nearest surface so that sphere tracing never steps through geometry. It does not need to be an exact SDF.

Sources:

- Static geometry (or collision proxies) is rasterized into slabs as they scroll into the clipmap. This covers what is off-screen.
- Visible G-buffer surfaces mark their voxels as occupied. Use a random subset of pixels each frame.
- Depth carving clears voxels in front of the visible depth along view rays, so removed or destroyed geometry disappears.

After marking and carving, a few local relaxation passes over dirty regions repair the distance values.

Tracing: sphere trace with a step limit. Step out of the surface at the origin to avoid self-hits. Continue into coarser clips when leaving a level. Vertical resolution may be scaled down (a Dagor default is 0.5) for mostly flat worlds.

### 6.3 Lit surface cache

- Entry (16 B): quantized world position and level as a key, radiance, age and flags.
- Open-addressing hash with bounded linear probing. Evict by age. Count failed inserts as a statistic.
- Feed: a limited number of random G-buffer pixels per frame (the 2019 talk used 32768 or fewer) are lit with the pixel-list relight and averaged into their cell with an exponential weight.
- Requests: a trace hit that finds a missing or stale cell appends a request. The next relight pass lights those cells using cell position, SDF-derived normal and albedo-scene colour.
- Relighting adds direct light (sun with shadow, clustered lights) plus indirect light from the previous frame’s grid, which gives multiple bounces over time.
- Refresh: each cell has a small random chance per frame (1 over refresh age) of being relit, so slow lighting changes propagate.

### 6.4 Radiance grid

- A probe stores an 8x8 octahedral radiance map in R11G11B10F. Three clips by default.
- Selection: each frame processes one batch (1 over B of the probes) of one clip, rotating through clips. Skip probes outside the frustum, inside solids (per the SDF), or recently updated.
- Trace: every texel of a selected probe traces one jittered ray through the SDF. A hit reads the surface cache. A miss samples a coarser clip, or the sky outside all clips.
- Blend: new = lerp(history, traced, alpha), where alpha depends on probe age, so new probes converge fast and settled probes stay stable.
- Irradiance: project each probe to SH L1 or ambient cubes so pixels and dynamic objects can use cheap trilinear sampling.
- Leak control: offset probes out of solids, weight samples by visibility from the SDF, and shift the filtering position at convex borders.

### 6.5 Screen probes

- Placement: one probe per 16x16 tile at a blue-noise-jittered pixel, storing position, normal and depth. Add adaptive probes in tiles whose pixels deviate from the tile plane, within an allocation budget.
- Trace: 8x8 octahedral directions (a hemisphere oriented to the normal), jittered per frame. Trace order is a short screen-space ray cast, then the SDF to a distance limit, then the radiance grid.
- Hits read the surface cache. Misses queue relight requests. After the relight, missed texels are traced again (patched).
- Temporal: reproject the previous probes using motion vectors and depth, then blend with an age-based alpha. Reset on invalid history.
- Spatial: two or three edge-aware filter passes weighted by normal, depth and hit distance.
- Convert to irradiance (SH3 when the octahedral resolution is 8 or higher, otherwise direct integration).
- Upsample per pixel from the four nearest probes with plane, depth and normal weights. Pixels with no valid probe fall back to the radiance-grid irradiance.
- Ray budget at 1080p: 120 x 68 = 8,160 base probes x 64 rays = 522,240 rays per frame, before adaptive probes.

### 6.6 Shading integration

- Diffuse indirect = albedo x irradiance, optionally multiplied by SSAO for fine contact detail. Sky light is included in the irradiance.
- Direct lighting stays in the clustered deferred pass.
- Specular: GI does not produce glossy reflections. Use irradiance to correct the brightness of reflection probes.
- Transparent and dynamic objects sample the irradiance grid, blending between neighbouring clips.

### 6.7 Dynamic content and invalidation

- Pixels flagged as dynamic never write into the static SDF, albedo scene or cache. They receive GI from the grid.
- Destruction and construction: invalidate an axis-aligned box (clear SDF, albedo and cache cells, then refill).
- Teleport or level change: invalidate everything and refill one clip per frame, coarsest first.

## 7. Pass schedule

| Order | Pass | Type |
| --- | --- | --- |
| 1 | Clip update and slab refill | Compute |
| 2 | Static geometry into SDF slabs | Raster or compute |
| 3 | G-buffer, shadows | Renderer |
| 4 | SDF mark and carve, albedo update, cache feed | Compute |
| 5 | Radiance grid select, trace, blend, irradiance | Compute, indirect |
| 6 | Screen probe place, trace, relight, patch, filter, irradiance | Compute, indirect |
| 7 | Clustered deferred resolve with GI applied | Compute or fullscreen |
| 8 | Transparent and dynamic lighting | Renderer |

Passes 4 to 6 are candidates for the async compute queue in a later milestone.

## 8. Settings and quality scaling

Starting values, loosely based on Dagor defaults and to be tuned on target hardware:

| Setting | Starting value |
| --- | --- |
| SDF clips | 5, 128 texels wide, finest voxel 0.15 m, vertical scale 0.5 |
| Albedo scene clips | 2 |
| Surface cache | 384K entries (6 MiB), base cell 0.25 m |
| Radiance grid | 3 clips, 32 probes wide, 8x8 octahedral, 8 update batches |
| Screen probes | 16 px tiles, 8x8 octahedral, updated every frame |
| G-buffer feed | up to 32768 pixels per frame |

A single quality value (0 to 1) scales feed pixels, trace distance and filter passes. At 0 the same algorithm runs as cheaply as possible.

## 9. Memory and performance budget

Estimates assume R11G11B10F for radiance, 1 byte per SDF voxel, and a 16-deep grid. They will change as the design firms up.

| Item | Estimate |
| --- | --- |
| World SDF (5 clips of 128 x 128 x 64) | about 5 MiB |
| Radiance grid (32 x 32 x 16 probes, 3 clips, 64 texels, 4 B) | about 12 MiB |
| Surface cache | 6 MiB |
| Screen probe radiance at 1080p (per buffer, before adaptive probes) | about 2 MiB |

Reference from the 2019 talk: about 31 MB total, and roughly 0.7 ms (async or one bounce) to 1.6 ms (synchronous multi-bounce) on Xbox One.

Proposed Phosphor targets (not yet measured): at most 3 ms for the full pipeline at 1080p on a mid-range GPU, at most 1.5 ms for the low preset, and under 100 MB of GPU memory.

## 10. Vulkan requirements

- Vulkan 1.2 as a baseline, with synchronization2 barriers where available.
- Storage-image support for the formats used: R11G11B10\_UFLOAT, R16\_SFLOAT, R16G16B16A16\_SFLOAT, R8\_UNORM, including 3D storage images.
- `shaderStorageImageReadWithoutFormat` and `shaderStorageImageWriteWithoutFormat`, or explicit formats declared in shaders.
- Indirect dispatch (`vkCmdDispatchIndirect`) and 32-bit atomics for the hash cache.
- Optional: a dedicated async compute queue.
- Query these at startup. If a required capability is missing, fall back to a reduced mode (irradiance grid only) rather than failing.

## 11. Module layout and API

- New module outside the Kernel, for example `Renderer/Gi`, with a C API in the engine’s style.
- Shaders written in HLSL and compiled to SPIR-V with DXC.
- Persistent state allocated through the Kernel memory module (general-purpose and pool allocators); per-frame scratch through the linear allocator. Exact calls to be confirmed against the Kernel headers.

API sketch:

```c
typedef struct GiSettings
{
        U8 SdfClips;
        U16 SdfWidth;
        F32 SdfVoxelSize;
        U8 RadianceClips;
        U32 SurfaceCacheEntries;
        U8 ScreenProbeTileSize;
} GiSettings;

Bool Gi_Initialize(const GiSettings* Settings);
void Gi_Shutdown();
void Gi_BeginFrame(const GiFrameInfo* Frame);
void Gi_RecordFeed(VkCommandBuffer Cmd, const GiGBuffer* GBuffer);
void Gi_RecordTrace(VkCommandBuffer Cmd);
void Gi_InvalidateBox(const F32* Min, const F32* Max);
void Gi_InvalidateAll();
void Gi_SetQuality(F32 Quality);
```

## 12. Milestones

| Milestone | Scope | Exit criteria |
| --- | --- | --- |
| M0 | Renderer prerequisites: motion vectors, dynamic flag, pixel-list relight, history textures, debug overlay | Pixel-list relight matches the full-screen result exactly |
| M1 | Clipmaps and world SDF | Debug slice view works; sphere-traced debug image matches the scene; camera movement shows no seams |
| M2 | Radiance and irradiance grid with sky light | One bounce and sky light visible; converges in about a second; no flicker |
| M3 | Surface cache and multi-bounce | Test room ceiling lit by second and third bounces; cache stats exposed |
| M4 | Screen probes | Detailed contact GI, stable in motion, inside the cost budget |
| M5 | Dynamic content, presets, async compute | Destruction, teleport and dynamic objects behave; presets measured |

## 13. Risks and mitigations

| Risk | Mitigation |
| --- | --- |
| Light leaking through thin walls | Probe offsets, visibility weights, collision proxies for thin geometry |
| Flicker and ghosting | Blue noise, age-based alpha, history validation and clamping |
| SDF only sees visible surfaces | Static geometry rasterization, collision proxies, accept slow convergence for unseen areas |
| Surface cache exhaustion | Eviction by age, statistics, budget setting |
| Cost on low-end GPUs | Quality value, lower update rates, reduced mode |
| Missing storage-image formats | Format fallbacks and startup capability checks |
| Scope creep | Milestones with explicit exit criteria |

## 14. Debugging and validation

- Debug views: SDF slice, clip bounds, probe positions and radiance, screen probe tiles, cache occupancy heat map, probe age (convergence), GI only and GI off.
- GPU timers per pass and per-frame statistics (ray counts, cache hit rate, failed inserts).
- Vulkan validation layers in development builds; RenderDoc captures for pass inspection.
- Test scenes: Cornell box, corridor with coloured walls, large outdoor area, destruction test.
- Compare a few fixed views against an offline path-traced reference.

## 15. Open questions

1. What is the minimum supported GPU and Vulkan feature set?
2. Does the engine have collision meshes for SDF rasterization, or only render meshes?
3. Mostly flat open worlds or interiors? This sets the vertical SDF scale.
4. Exposure handling: trace in pre-exposed units or in absolute radiance?
5. Confirm HLSL through DXC as the shader language.

## 16. Implementation status

The foundation landed in the Kernel as the Gi module (`Kernel/Gi`):

- The clip ladder state, the quality settings and the invalidation queue
  behind the C API of section 11 (Gi_Initialize / Gi_BeginFrame /
  Gi_SetQuality / Gi_InvalidateBox / Gi_InvalidateAll / snapshots).
- The pure toroidal clipmap math in `GiClip.h` (voxel ladders, origin
  snapping, the nested coverage invariant, wrapped texel addressing, the
  refill boxes of a scrolled clip), unit tested by the GiTests project
  (Kernel/ThirdParty/Utest).
- Open question 5 is answered by the engine's established pipeline: GLSL
  compiled by glslc (BuildShaders.bat), the same as the rest of the
  renderer. DXC stays a possible later switch.
- The GPU passes (M0 prerequisites through M5) are not implemented yet:
  Gi_BeginFrame currently settles the CPU-side state of the frame; the
  passes will record through the renderer's command buffers as they land.
- The "shadow term readable from compute" prerequisite of section 4
  landed: the renderer shades the sun through four cascaded shadow maps
  (fitted, texel-snapped orthographic boxes, PCF with a normal offset and
  a penumbra scaled by Blender's Sun Angle), sampled by the deferred
  lighting compute and the forward pass alike - the surface cache
  relighting of section 7 will read the same map.
- The radiance/irradiance grid of sections 5.1 and 6.4 landed as the
  module's GPU side (Kernel/Gi/GiGpu.c): the probe clipmap ladder (3
  levels, 32^3 probes, 1 m base voxels, the origins snapped and walked by
  Gi_BeginFrame), the level-stacked A/B probe textures, the update pass
  (one level rotating per frame, age-blended history) and the trilinear
  E(n) = A + B*n gather that replaces the flat ambient in the deferred
  lighting and forward passes. The sky fallback of the gather is the flat
  ambient; the bounces accumulate over frames through the probe grid
  itself (the relights read the previous frame's grid as their indirect
  term). The screen probes of section 6.5 remain future work (with the
  motion vectors of the M0 prerequisites they need); the world model
  itself - the SDF of 6.2, the surface cache of 6.3 and the traced probe
  update of 6.4 - landed below.
- The world SDF of section 6.2 landed: a toroidal clipmap ladder of five
  128^3 unorm clips (0.15 m base voxels doubling per level, ~10.5 MB) that
  Gi_BeginFrame walks with the camera, exactly the clip math of GiClip.h.
  The G-buffer feed (GiFeed.comp, the design's pass 4 as one pass) marks
  the surface voxel of every covering clip from a stochastic subset of the
  frame's pixels (distance zero), carves the empty space along the view ray
  in front of the surface (a surface voxel is never erased by the guard -
  removed geometry stops occluding), writes the albedo scene clipmap (the
  two finest levels, the alpha as the written marker) and relights the
  samples into the surface cache. The relaxation sweeps (GiSdfRelax.comp,
  one rotating level per frame, 3..8 sweeps by the quality) run the
  chamfer min-propagation outward from the marks: an under-propagated field
  is a safe lower bound, the sphere trace simply steps smaller and
  converges over frames. The box clear (GiSdfClear.comp) resets the
  newly exposed slabs of a scrolled clip (the toroidal wrap would otherwise
  keep the stale distances of the region that scrolled out) and the
  invalidation boxes of section 6.7 - the refill and invalidation queues
  of the module state drain through it, bounded to eight boxes a frame,
  the rest waiting in the queue for their turn. The relaxation sweep is
  deliberately in place (invocations read neighbours other invocations of
  the same dispatch are writing): the min propagation is monotone, any
  interleaving of the racy reads converges.
- The hashed surface cache of section 6.3 landed: a fixed 256K entry
  power-of-two table (~4 MB - the section 8 estimate's 384K entries in 16
  B each, rounded to the power of two the probe chain masks into) of
  32-bit cell fingerprints, fp16 radiance pairs and frame stamps. The
  insert, the exponential average and the reads go through per-word
  atomics (the plain load of a word another invocation of the same
  dispatch writes would be a data race in the GLSL memory model, so the
  shared reads ride the no-op atomic RMW); the eviction is by age (a full
  four-deep probe chain gives its oldest entry way), the staleness of a
  cell is the frames since its last update, and a 32-bit fingerprint of
  the 0.25 m quantized cell position can alias a rare pair of distant
  cells - the probe blend damps the error, the same trade the CPU
  containers document for their hash maps. The cache starts zeroed (an
  upload at creation): a zero key is the empty slot, a zero stamp never
  reads fresh.
- The request relighting of section 6.3 landed (GiRelight.comp): the
  probe trace's misses queue a bounded request (8192 per frame slot, an
  atomic counter the feed resets on its first invocation and the trace
  appends into, one frame of latency - the relight of frame N reads the
  slot of frame N-1), and the pass lights the requested cells with the
  albedo scene's colour, the SDF gradient's normal, the sun with its
  shadow term, every punctual light with its PhosphorShadows page (the S5
  milestone of the shadows document: the pages reach the relighting) and
  the previous frame's grid as the indirect term, then stores them through
  the same atomic insert. The cells carry no emission of their own (the
  albedo scene stores none): emissive surfaces reach the cache through the
  screen-fed samples that see them.
- The probe update of section 6.4 is now the design's traced update, not
  the screen gather of the earlier v1: every probe of the rotating level
  traces 16..64 jittered uniform sphere directions (the quality value
  scales the count) through the world SDF, level by level with the
  camera-centred coverage selection, a bounded step budget and the
  quality-scaled trace distance; a hit reads the lit surface cache's cell,
  a missing or stale cell queues a request and falls back onto the
  previous frame's grid at the hit (an unseen surface starts from the
  ambient-ish estimate and converges as its request lands), a miss reads
  the sky term - the flat ambient the engine carries. The A and B terms
  fit the traced radiance over the sphere's Funk-Hecke moments exactly
  the way the screen path fit its samples (A = pi / J * sum(L),
  B = 2 pi / J * sum(L * D)), so the all-miss case reproduces the flat
  ambient's mean irradiance the gather falls back to. The screen no longer
  feeds the probes directly - what the camera merely looked at a second
  ago keeps feeding them through the cache, and the view-dependence the
  status section used to document is gone; the camera's own view of the
  world enters through the feed pass's relight (the same diffuse relight
  of section 6.3 the screen path used, moved into GiFeed.comp verbatim,
  clamp and all).
- The pass schedule of the frame follows the record order of
  RendererFrame.c: the world passes (the box clear, the feed, the
  relaxation sweeps, the request relight) and the probe update run between
  the forward pass and the TAA resolve, inside the gi span of the
  timestamp queries - everything they read (the G-buffer, the shadow maps,
  the cluster light lists) is handed off by the renderer's earlier
  barriers, and the module's own barriers order the SDF, the cache, the
  request queues and the probe textures between the passes.
- The probe feed's robustness of section 13 (the "history validation and
  clamping" mitigation of flicker and ghosting) landed with the screen-fed
  v1 and carries over: the relights (the screen feed's and the request
  pass's) clamp to the scene's plausible non-specular radiance - the
  pixel's own emission plus its albedo times the shadowless sun, the
  ambient and the punctual lights' per-frame peak (color * intensity *
  4 / pi, the renderer hands it over through the frame struct, the module
  itself does not know the lights) - over a tolerance that carries the
  accumulated bounces. The sun's view-dependent specular highlights never
  enter a probe (the relight never produces them). A clip that walks with
  the camera still damps its probes' convergence age to a quarter instead
  of resetting it: a single stochastic estimate never replaces a settled
  probe wholesale, so the camera motion no longer leaves contaminated
  history trails behind.
- The quality value and the active switch are player settings now: the
  client reads the Renderer section's `GlobalIllumination` (the active
  switch, default on - the shading gathers fall back to the flat ambient)
  and `GiQuality` (the single quality value of section 8, default 1) after
  Gi_Initialize, so the trace's ray count, the feed's pixel budget, the
  sweep count and the trace distance of the passes and - through
  PhosphorShadows' own section 8 - the local pages' visibility tier and
  refresh budget scale from the settings file the way the design's
  settings table asks; the runtime switches (`Gi_SetActive` /
  `Gi_SetQuality`) stay on the module's API for whatever interactive
  front end replaces the removed developer tools later.
- The frame entry's full-invalidation coverage boxes fill through the pure
  clip types now (`GiClipCoverageBox` writes a `GiClipRefillBox`, the
  Min / Max pair copies into the queued `GiBox` whose Level lands after -
  the scrolled-clip refill path always worked this way), and the world SDF
  view query (`Gi_GetSdfView`) hands its view out through a
  `VkImageView*` out-parameter the way the rest of the module's getters
  hand theirs.
- The GPU side's first run under the validation layer surfaced three
  violations, all fixed: the seven device-local buffers the creation
  uploads into (the three surface cache tables plus the per-slot request
  queues) now carry `VK_BUFFER_USAGE_TRANSFER_DST_BIT` beside the storage
  bit (the uploads copy through `vkCmdCopyBuffer`); the probe update pass
  no longer rewrites the per-slot set bindings - the world pass of the
  same frame and command buffer wrote them and already bound three of the
  four kinds, so the rewrite updated sets a recording command buffer held
  bound and invalidated it (the bindings point at the same objects every
  frame, so the rewrite was pure redundancy); and the probe textures now
  reach GENERAL at creation through a new one-shot
  `RendererMemory_TransitionImage` on the upload queue - the frame's
  lighting and forward passes gather the probes before any GI pass runs,
  so a record-time first-use transition would always sit after the
  earliest read (the first update's clear still defines the content, the
  gathers before it read the empty texture and fall back to the flat
  ambient).
- The M0 prerequisite of motion vectors landed (the last one standing after
  the pixel-list relight and the history textures): every draw's vertex stage
  reprojects its vertices unjittered through the previous frame's
  unjittered view-projection and the draw's previous transform (a per-frame
  mapped buffer of previous model matrices, indexed by a push-constant draw
  index; the renderer pairs the frame's draw list with the last one's index
  by index - the scene's stable draw order - a changed transform rides its
  true motion, a missing history stands still), writing a velocity target
  beside the G-buffer. The temporal resolve reprojects through it instead of
  its own depth reprojection (camera motion and moving geometry both exact
  now, where the old reprojection ghosted anything that moved), and the
  velocity's third channel carries the dynamic-pixel flag of section 6.7: a
  draw whose transform changed flags its pixels, the resolve halves its
  history feedback for them (the neighborhood clamp alone left trails), and
  the feed pass never writes a flagged pixel into the static world model -
  the SDF mark, the albedo scene and the surface cache receive only static
  surfaces, exactly as the section asks (a moving surface would smear the
  SDF along its motion and light its cell from a place it already left).
- The sky landed as real light (section 6.4's "a miss samples the sky"): the
  miss term is an analytic directional sky - a zenith-weighted gradient
  around the ambient's mean radiance (mean one under the cosine kernel, so
  the all-miss case still reproduces the flat ambient's mean irradiance the
  gathers fall back to) plus a tight forward-scatter aureole around the sun,
  rays below the horizon reading the flat mean (the ground's average
  bounce). The lighting pass renders the same sky as the background (the
  old dark stand-in fought the GI's sky light), so the visible sky and the
  sky light never disagree. The relights of the surface cache no longer add
  the flat ambient on top of the grid's indirect term (the grid's miss term
  already carries the sky, so the flat ambient double-counted it into every
  cell and lent the bounce chain a small gain per relay).
- The async compute of sections 7 and 10 landed (the M5 milestone's async
  half): the adapter's compute-only family, when it exposes one, runs the
  whole world batch as its own submission on a dedicated queue. The graphics
  frame splits after the light binning (everything the batch reads is done
  there), the batch waits the head's completion and the previous graphics
  tail, and the lighting, the forward pass and the resolve run beside it -
  the frame's critical path drops the GI's span instead of carrying it
  inline. One timeline semaphore orders the three hand-offs (three
  increasing values per frame), the frame's buffers and images are created
  CONCURRENT over both families (queue ownership would ping-pong them every
  frame), and the probe textures ping-pong per update so the batch rewrites
  one pair while the next frame's gathers still read the other - a slot's
  async batch gets its own fence the frame entry waits beside the main one.
  Without a compute-only family (most NVIDIA adapters expose none) the
  batch records inline exactly as before, nothing else changes.
- The probe update runs two rotating levels per frame above three quarters
  quality (the design's "one level per frame" halving its refresh period):
  the bounce chain rides the grid - a cell relit this frame feeds the next
  frame's trace - so every level refreshes half as often and the bounces
  converge in half the frames; the async queue absorbs the doubled update.
  The two dispatches write disjoint level slabs of the stacked probe
  textures, so they run back to back without a barrier between them.
- The radiance grid of sections 5.1 and 6.4 landed as its own storage: every
  probe owns an 8x8 octahedral radiance map in R11G11B10F (the
  level-stacked 3D texture packs a probe's map as a block, one ping-pong
  pair beside the A/B terms, about 24 MiB per parity at 32^3 probes and
  three levels), the map's fold the same octahedral mapping the
  PhosphorShadows point pages use. The update pass traces the design's
  per-texel rays: the quality's ray count covers a strided subset of the 64
  texels rotating with the frame's seed (every texel refreshes within
  ceil(64 / rays) updates), each ray jittered within its texel's square,
  and the traced radiance blends into its texel with the probe's age-based
  alpha - a texel without a ray this update keeps its value, so the
  directional history itself is the convergence. The irradiance grid
  became the SH L1 projection of the blended map, exactly the way 6.4 asks
  ("project each probe to SH L1 so pixels and dynamic objects can use
  cheap trilinear sampling"): A = 1/4 * sum(w * L) and B = 1/2 * sum(w *
  L * D) over the map's texels, the w the texels' solid angles - the
  octahedral parameterization is not equal-area (the diagonal directions
  weigh up to about 3.4 times the axis ones), the exact Jacobian 1/|p|^3
  at the texel centres, normalized so the 64 weights sum to 4 pi. The
  projection is exact for constant and linear radiance over the sphere
  (the earlier direct fit's Funk-Hecke moments in quadrature form); the
  gathers read the A/B terms unchanged (the flat-ambient fallback and the
  age fade-in stay), the traced hits' interim estimate still reads the
  grid's irradiance shaded like the mid-grey Lambertian, and the map's
  texels clamp to the same plausible radiance bound the feed and the
  relight apply (the A/B tolerance clamps stay as they were). The
  format's storage support is the one capability GiGpu queries at
  creation (section 10's list): a miss keeps the module's GPU side off
  through the creation-failure path, the frame then runs on the flat
  ambient. The map is what section 6.5's screen probes will trace into as
  their distance-limit fallback when they land.
- The creation code spelled the 11-11-10 packed float with a name the Vulkan
  headers do not declare (VK_FORMAT_R11G11B10_UFLOAT_PACK32 - the D3D-style
  spelling; the MSVC build rejected it as an undeclared identifier). Vulkan's
  own enum lists the channels from the high bits, VK_FORMAT_B10G11R11_UFLOAT_
  PACK32, the same four-byte layout the GLSL r11f_g11f_b10f storage qualifier
  and the D3D name describe - the fix is the rename alone (the shader side
  already matched), and the capability query now reads the format the image
  creation actually uses.
- The quality-neutral performance pass over the module: the probe update no
  longer holds the blended map in a private vec3[64] - a dynamically indexed
  array that size is 768 bytes of local memory per invocation, 48 KB per
  64-thread workgroup, deep enough to starve the whole dispatch's occupancy.
  The restructured pass keeps the map in the radiance texture: one loop
  clamps and stores every texel as the history leaves it while the SH L1
  accumulators ride along, and each traced ray overwrites its own texel and
  folds its delta into the same accumulators (verified numerically: the
  projection is algebraically the same, the fp32 accumulation-order drift
  sits under the rgba16f storage quantum of the A/B terms - sporadic single
  quanta on about one percent of probes, beneath the ray blend's own
  stochastic noise). The relaxation sweeps store only when a texel's value
  really dropped: a settled field is read-mostly and the write traffic was
  the sweep's cost (storing the unchanged value reads as the no-op it is).
  The module's hand-off barriers batch: every group of image and buffer
  barriers that guarded one point in the pass order lands as one
  vkCmdPipelineBarrier2 dependency instead of a chain of separate stalls -
  the world passes and the update went from about thirteen barrier calls to
  seven. The per-slot descriptor sets split their bindings: the stable
  objects (the uniform, the SDF, the albedo scene, the cache, the request
  queues of this and the previous slot) are written once at creation, the
  record path rewrites only the ten parity bindings that rotate with the
  ping-pong updates, and the frame bindings (the shadow maps, the lights,
  the G-buffer) compare cached handles and skip the rewrite until an object
  really changes - the steady state went from about forty descriptor writes
  a frame to ten. The update pass no longer rewrites the slot's uniform the
  world pass wrote earlier in the same command buffer (identical content,
  pure redundancy). The light radius convention audited end to end on the
  way: the loader triples the authored Custom Distance once, the uploaded
  PositionRadius.w carries it, and every consumer (the deferred lighting,
  the forward pass, both relights, the cluster binning and the PhosphorShadows
  page ranges) reads the same field with the same smootherstep window - no
  double scaling, no binning gap, the falloff and the culling agree.
- The async split's graphics tail left its first raster pass stateless: the
  forward alpha pass drew blended geometry on the fresh command buffer the
  split hands the tail without ever setting the dynamic viewport and scissor
  its pipeline declares (dynamic state never crosses a command buffer
  boundary - the validation layer flagged every blended draw, VUIDs
  07831/07832; the inline path worked by inheriting the G-buffer pass's
  state, which is why only the async adapters showed it). The pass sets its
  own viewport and scissor after vkCmdBeginRendering now, the same values
  the G-buffer pass sets: self-contained, immune to any future split, a
  no-op on the inline path.
- The box clear's dispatch shrank to the box: the pass used to light the
  whole stacked clipmap (five levels, 128^3 texels each - ten and a half
  million invocations) whenever a single thin refill slab queued, every
  invocation testing the eight boxes just to write nothing. The CPU now
  computes each drained box's stacked texel footprint (the world box's texel
  range per covered level, floor/ceil outward, clamped into the volume, the
  levels' ranges unioned for an every-level invalidation) and dispatches one
  box at a time through the clear's extended push constant (the mode, the
  box index, the footprint's texel base) - a typical one-voxel scroll drops
  the clear from 10.5M invocations to about 82K, a 128x cut, the footprint
  verified conservative (every texel whose center the box covers falls
  inside the dispatch; the shader's world-position containment stays the
  authority and filters the workgroup rounding overshoot). Overlapping
  boxes (an invalidation over refill slabs) write the same far sentinel,
  the benign kind of overlap, and the barrier after the loop still hands
  the SDF to the feed - one barrier whether the frame drained one box or
  eight.
