# Phosphor Engine: Local Light Shadows (PhosphorShadows)

Design document · Draft v0.1 · 3 December 2026

Status: proposal. Target: Windows, Vulkan, clustered deferred renderer, C codebase.

## 1. Overview

PhosphorShadows adds shadows for the punctual lights - point lights and spotlights - to the Phosphor renderer. It follows the same design philosophy as PhosphorGI: bounded memory, a bounded per-frame cost, updates spread stochastically over frames, no per-light scene replication, and no dependency on hardware ray tracing.

The core idea: one small depth atlas of fixed pages. Every frame the renderer ranks the scene's lights by screen-space importance and assigns pages to the winners; a page is a perspective map for a spot (the cone exactly), an octahedral map for a point light (the full sphere in one page). Pages refresh at a bounded rate - the most important light every frame, the rest staggered by age, exactly the way PhosphorGI rotates one clipmap level per frame. The clustered deferred lighting and the forward alpha pass sample the pages per pixel next to the sun's cascades, and a cheap per-cluster visibility tier covers the lights that did not win a page. The shadow term stays readable from compute, so the future surface cache relighting of PhosphorGI reads the same maps.

## 2. Goals and non-goals

**Goals**

- Shadows for any number of punctual lights: the cost follows the visible, important lights, not the light count.
- Sun-cascade quality bar: percentage-closer filtered, penumbra scaled by the light's emitter radius, normal-offset acne control - one shadow look across the engine.
- Fits PhosphorGI without constraining it: the probes gather the already-lit HDR, so local shadows reach the GI for free; the page refreshes sit in the same pass order the GI already tolerates.
- Bounded: a fixed page count, a fixed refresh budget per frame, no allocations after startup, no readbacks, no fences the CPU waits on.
- Modular: the pages live in the Renderer (they are frame-pass state like the sun cascades, not world state), behind the renderer's existing light and environment APIs.

**Non-goals for v1**

- Shadows for alpha blended materials as casters (they stay receivers, like the sun's cascades).
- Volumetric shadowing of the future SDF (a later milestone reads the same pages).
- Hardware ray traced shadows (out of scope: the engine targets GPUs without ray tracing hardware; the page layout leaves the sampling swappable for any future tier).
- Translucency-aware shadows (colored shadows through glass).

## 3. References and licensing

- The engine's shipped sun shadow implementation (`Kernel/Renderer/RendererFrame.c`, `Kernel/Shaders/Source/Shadow.vert`, `Lighting.comp`, `Forward.frag`): the fitting, snapping, PCF and fade conventions this document reuses per light type.
- PhosphorGI design document (same repository): the update philosophy this document mirrors - bounded stochastic refresh, age-based staggering, quality presets.
- Majercik et al., "Dynamic Diffuse Global Illumination with Ray-Traced Irradiance Fields" (DDGI): octahedral parameterization of directions per probe, applied here to depth.
- de la Cerda et al. and Oliveira, "Real-time Shadows for Many Lights" style light importance; Frostbite's grid shadow atlas and Unreal's whole-scene directional + per-light atlas pragmatics.
- Valve's ambient cube tiering and the clustered deferred literature (Olsson et al.): coarse visibility before per-pixel work.

Policy: implement from this document and the published techniques it names; no third-party code is copied.

## 4. Renderer prerequisites

All exist today. The parts this design adds are marked (new).

| Requirement | Where it stands |
| --- | --- |
| Clustered light binning with per-cluster light lists | `ClusterBinning.comp`, 32 lights per cluster, 16 px tiles |
| Per-pixel light loop that can host a per-light shadow term | `Lighting.comp`, `Forward.frag` |
| Comparison-sampled depth with hardware PCF | `ShadowSampler` of the sun cascades |
| Draw-list iteration with per-pass frustum culling | the sun cascade pass loop in `RendererFrame_Record` |
| Light data per frame in a mapped buffer | `RendererGpuLight` array (`Frame->LightBuffer`) |
| Shadow term readable from compute | `Lighting.comp`'s `ShadowFactor` (the GI's surface cache relighting will read it) |
| The screen-fed GI probes | `GiProbeUpdate.comp` gathers the lit HDR, shadows included |
| Light importance ranking (new) | CPU, from the camera and the light list |
| Page atlas, page table, age tracking (new) | Renderer static objects, like the sun cascade image |

## 5. Architecture

### 5.1 Data structures

| Structure | Purpose | Layout | Updated |
| --- | --- | --- | --- |
| Shadow page atlas | Depth per page | 2D array, `RENDERER_LOCAL_SHADOW_SIZE` square per layer, `RENDERER_LOCAL_SHADOW_PAGES` layers, D32_SFLOAT | The refresh pass, whole pages discarded and redrawn |
| Page table | Light to page binding | `RendererGpuLocalPage` array in a mapped per-frame buffer: world-to-page matrix, page layer, light range, penumbra, page age | CPU, per frame |
| Page assignment state | Hysteresis and age | Fixed arrays beside the page table (light index, age, importance history) | CPU, per frame |
| Cluster visibility | The cheap tier | One U32 mask per cluster per page group, storage buffer | A compute pass after the refresh |

A page belongs to one light for as long as the light stays above the eviction threshold (section 6.2). The atlas never reallocates: the page count is fixed at startup, like the sun cascade array.

### 5.2 Frame flow

1. The CPU ranks the lights (section 6.2), assigns pages with hysteresis, fills the page table and the per-light page indices.
2. The sun shadow cascades render as today.
3. The page refresh renders: each due page one rendering pass over the draw list, culled by the page's own volume (section 6.3/6.4), at most `RENDERER_LOCAL_SHADOW_REFRESH` pages per frame.
4. One barrier hands the atlas to the shaders (the sun map's existing handoff barrier, one image, all layers).
5. The cluster visibility pass (optional tier) bakes per-cluster masks.
6. The G-buffer, binning, lighting, forward alpha and GI passes run unchanged; `Lighting.comp` and `Forward.frag` multiply each cluster light's color by its page's shadow term.

Steps 3 and 5 are candidates for the async compute queue together with the GI passes of the design document's later milestones; v1 keeps them inline for barrier simplicity.

## 6. Component design

### 6.1 Light importance and page assignment

Every frame the CPU computes one score per light: the screen tile rectangle the light's sphere covers (the position projected through the view, inflated by the radius), times the peak shade contribution `Intensity / max(DistanceToCamera, Radius)^2`, with a bonus for a spot aimed at the camera. The score uses only the camera and the light list - no readback, no sync, the same "bounded, camera-centred" reasoning as the probe clipmap origins.

Assignment keeps a page when the light's score stays above the (Pages + 4)-th light's score - hysteresis stops two nearby lights from swapping a page every frame and flickering their shadows. A light that loses its page keeps a zero index; the shaders treat it through the visibility tier or leave it unshadowed.

### 6.2 Refresh policy

Pages carry an age in frames. Each frame the refresh pass draws the pages whose age reached their interval: the top-ranked light's page every frame, the second every second frame, and so on down a schedule that spends at most `RENDERER_LOCAL_SHADOW_REFRESH` (default 8) pages per frame. This is PhosphorGI's rotating-level discipline applied to shadow maps: a still scene pays a fraction of the full cost, a moving one still bounds the worst case. A newly assigned page refreshes immediately and its shadow term fades in over the first frames (the probes' convergence fade-in pattern) so a page hand-over never pops.

### 6.3 Spot pages

One page per spotlight: the light's view (`MathLookAt` from the position along the aim) and a perspective projection with a vertical fov of twice the outer cone half angle, aspect one, near at a small epsilon, far at the light's `Radius`. The page covers the cone exactly, and the falloff's smootherstep window already ends the light's contribution at `Radius`, so nothing outside the page needs shadowing. Casters cull through the cone frustum's six clip planes - the `RendererFrame_ClipPlanes` code path the sun cascades already use on their fitted boxes. The receiver side is the sun's `ShadowFactor` with the cascade replaced by the page: project into the page's clip space, normal offset in page texels, 3x3 PCF, `Radius`-scaled fade never needed (the falloff handles it).

### 6.4 Point pages

One octahedral page per point light: the full sphere of directions in one square page, the DDGI parameterization applied to depth. The vertex stage warps each vertex into the light's frame, maps its direction to the octahedral square, and writes the light-space distance (divided by `Radius`) as depth; the page renders in a single drawing loop per light, no cube faces, no six passes. Sampling inverts the warp: the receiver's direction to the light maps to page uv, the reference is the distance to the light over `Range`. The octahedral fold line lands where the geometry is least dense (straight up and down for a Blender-authored scene), and the PCF kernel dithers across it. The light's `Radius` bounds the far plane exactly like the spot's.

### 6.5 Penumbra

The sun's penumbra is `tan(SunAngularDiameter / 2) * distance / texel`, read per cascade. Local lights take the same formula with the light's emitter radius: a new optional `EmitterRadius` on `RendererLight` (Blender's light Radius, default 0.1 m) drives `penumbra texels = EmitterRadius * receiver distance to light / page texel`, clamped like the sun's kernel. One shadow look across sun and local lights; a zero radius degenerates to the hard kernel floor.

### 6.6 The cluster visibility tier

With more shadow-worthy lights than pages, or at the low quality preset, a compute pass right after the refresh samples every page once per cluster that page's light touches (the cluster bounding sphere's center, the cluster's depth slice midpoint) and writes a one-bit mask into a `uint` per cluster per page group. `Lighting.comp`'s light loop reads the bit and multiplies the light's contribution - one fetch, no branching per pixel. The mask is deliberately coarse: it exists so a page-less light still darkens the rooms it cannot reach, not to draw shadow edges. It is the GI's "cheap mode" discipline: the same algorithm, one tier cheaper.

### 6.7 Shading integration

- `RendererGpuLight`'s `SpotParams` z carries the page index (0xFFFFFFFF: unshadowed); the page data rides a small `std140` block in the frame set: per page the world-to-page matrix, the layer, the range, the penumbra parameters and the fade-in age.
- The lighting and forward shaders evaluate the term inside the existing per-cluster light loop, after the cone and falloff tests - a light that contributes nothing samples nothing.
- The forward alpha pass uses the same page block; blended materials shadow exactly like the deferred ones, the way they reuse the sun's `ShadowFactor` today.
- PhosphorGI needs no change in v1: the probe update gathers the finished HDR, so lit and shadowed regions feed the probes identically. When the design document's surface cache lands, its relighting reads the pages through the same "shadow term readable from compute" prerequisite the sun cascades already satisfy - one visibility system, two consumers.

### 6.8 Dynamic content

Every refresh redraws its page wholesale, so moving casters are exact within the page's staleness window (one frame for the top light, the stagger interval for the rest). A light that moves or changes its cone keeps its page and refreshes every frame while ranked - the score already spikes for lights near the camera. Level switches invalidate the page table (the light indices die with the scene), the atlas simply rewrites.

## 7. Pass schedule

| Order | Pass | Type |
| --- | 1 | Light ranking, page assignment, page table fill | CPU |
| 2 | Sun shadow cascades (as today) | Renderer |
| 3 | Page refresh (at most the refresh budget) | Renderer |
| 4 | Atlas handoff barrier | Barrier |
| 5 | Cluster visibility masks | Compute |
| 6 | G-buffer, binning, clustered lighting with per-light shadow terms, forward alpha, GI probe update (as today) | Mixed |

## 8. Settings and quality scaling

A single quality value, joined to PhosphorGI's (the settings' Renderer.GiQuality entry), scales the tier:

| Setting | Starting value |
| --- | --- |
| Page size | 256 (128 at quality 0) |
| Pages | 16 (8 at quality 0, 32 at quality 1) |
| Refresh budget | 8 pages per frame (4 at quality 0) |
| Cluster visibility tier | Off at quality 1, on below |
| PCF kernel | 3x3 (1 tap at quality 0) |

`RendererOutputParams` gains `LocalShadows` (initial state, the settings' Renderer.LocalShadows entry). A failed page refresh degrades to unshadowed for that light only - never a frame failure.

## 9. Memory and performance budget

| Item | Estimate |
| --- | --- |
| Page atlas, 16 pages of 256^2 D32 | 4 MiB (the sun's four 2048^2 cascades: 64 MiB) |
| Cluster masks, 16^3 clusters x 4 groups x 4 B | 16 KiB |
| Page table + state | a few KiB of host-visible memory per frame slot |

Reference cost: one page refresh loop is one sun-cascade-class drawing pass over a tightly culled draw list. The refresh budget bounds the worst case at 8 such loops; a settled scene refreshes 1-2. Target: under 0.5 ms GPU and under 0.2 ms CPU record time at the default preset on mid-range hardware, measured through the existing timestamp query slots (the shadow span today covers the sun cascades; the page refresh lands in the same span).

## 10. Vulkan requirements

- Everything the renderer already requires (Vulkan 1.3, synchronization2, dynamic rendering).
- `maxImageArrayLayers` >= 32 for the page atlas (16 pages plus headroom; the sun cascade array already uses 4 layers).
- The existing comparison sampler and D32 support; no new features, no extensions.

## 11. Module layout and API

The pages live in the Renderer, not a new module: they are per-frame pass state over the renderer's own draw list, exactly like the sun cascades. `Kernel/Renderer` grows the constants (`RENDERER_LOCAL_SHADOW_SIZE`, `RENDERER_LOCAL_SHADOW_PAGES`, `RENDERER_LOCAL_SHADOW_REFRESH`), the atlas in `RendererOutput`, the ranking in `RendererFrame.c` beside `RendererFrame_WriteShadows`, and one `LocalShadow.vert/frag` variant pair beside the sun's. `RendererLight` gains `EmitterRadius`. The GI module is untouched. The scene module is untouched (glTF's KHR_lights_punctual carries the radius where the author set one).

API sketch (the renderer's public header):

```c
typedef struct RendererOutputParams
{
        // ... the existing fields ...
        Bool LocalShadows; // point and spot pages render and shade (default on)
} RendererOutputParams;

Bool RendererOutput_SetLocalShadows(RendererOutput* Output, Bool Enabled);
```

## 12. Milestones

| Milestone | Scope | Exit criteria |
| --- | --- | --- |
| S0 | One spotlight page, per-pixel PCF in `Lighting.comp` | The shadow matches the sun cascades' look beside it in the Sponza scene |
| S1 | The atlas, importance ranking, hysteresis, refresh staggering | Six lights in view, no page flicker while orbiting, the stats line reports the page count |
| S2 | Octahedral point pages | A point light in a room shadows all six wall directions from one page |
| S3 | Cluster visibility tier, quality presets, the settings entry | The low preset holds the frame budget; the LocalShadows entry lands in the settings |
| S4 | The forward alpha pass and the penumbra parameters | Blended materials shadow identically to the deferred ones |
| S5 (with the GI's surface cache) | Relighting reads the pages | The cache's relit cells match the per-pixel lighting within the cache's tolerance |
| S6 (optional) | Async compute refresh | Decided after the GI's M5 |

## 13. Risks and mitigations

| Risk | Mitigation |
| --- | --- |
| Page thrash between similar lights | Hysteresis in the assignment, the fade-in on a fresh page |
| Stale shadows on fast-moving casters | The top-ranked page refreshes every frame; the score spikes for near lights |
| Octahedral distortion at the folds | The fold line avoids dense geometry in Blender-authored scenes; PCF dithers across it; the spot path has no fold |
| CPU record cost of many page loops | The refresh budget; the pages cull tighter than a cascade (a cone or a radius, not a frustum slice) |
| 256^2 too coarse for a hero light | The importance ranking gives the top light a page every frame at the head of the stagger; a later 512 tier can slot into the same atlas layout |
| Shadow acne on grazing receivers | The sun's normal-offset and slope-bias conventions carry over per page |

## 14. Debugging and validation

- Debug views: page atlas heatmap (layer occupancy), page age, the cluster visibility masks, "local shadows only".
- The stats line: pages in use, refreshed this frame, the refresh pass's span inside the shadow timestamp.
- Test scenes: the Sponza atrium with its authored spots, a six-point-light night scene, one moving caster under a staggered page.
- RenderDoc captures compare a page's depth against the sun cascade of the same view.

## 15. Open questions

1. Does glTF content in practice carry light radii (Blender's Radius exports only through extensions), or should the engine default per light type (0.1 m point, 0.05 m spot)?
2. Should the octahedral fold orient to the light's up (Blender-authored scenes are Y-up dense) or stay world-aligned?
3. Do the forward alpha pass's sorted draws need the pages' fade-in masked per pixel, or is the per-light fade enough?
4. When the GI's screen probes land, do they sample the pages directly at probe placement, or keep gathering the lit HDR (v1's free path)?

## 16. Implementation status

- The sun shadow term the local pages sit beside is landed and now complete: the cascade boxes fit the frustum slices, and the near plane of every box reaches past the slice toward the sun - the scene's extent taken from the previous frame's draw bounds, bounded by the shadow distance - so a caster between the sun and the receivers (a wall outside the view, the top of a column) no longer clips out of the map. A 20 m caster above the receiver rendered in 84 of 858 swept camera poses before the fix, 858 of 858 after (the engine math reproduced and verified outside the codebase).
- The local light pages of sections 5 and 6 landed (S0 through S2 plus the forward pass and the penumbra of S4): the page atlas (16 layers of 256x256 D32, shared comparison sampler with the sun map), the CPU light ranking (the screen tile rectangle times the peak shade, the spot-aimed-at-camera bonus), the (pages + 4)-th score hysteresis, the rank-staggered refresh under the 8 page budget with the fade-in, and the moved-light detection that keeps a light's page refreshing while it moves. A spot's cone renders as one perspective page through the sun cascade pipelines themselves (the matrix rides the same push constants); a point light's full sphere renders as one octahedral page through the new LocalShadow.vert/frag pipelines - the fold rides the world up axis, nothing ever culls (the warp is not orientation preserving), the depth is the light-space distance over the range. `Lighting.comp`, `Forward.frag` and the GI cache feed of `GiFeed.comp` sample the pages next to the sun's cascades (normal offset in page texels, 3x3 PCF, the emitter radius penumbra, the fade-in); the page table rides set 0 binding 1 of the frame set, `RendererGpuLight.SpotParams.z` carries the page index, `RendererLight` grew `EmitterRadius`, and the settings' Renderer.LocalShadows entry switches the system while the renderer's stats snapshot reports the pages in use and refreshed. The debug views of section 14 remain future work, as does the async compute refresh of S6 (the quality presets and the cluster visibility tier of section 6.6 landed below).
- PhosphorGI needed no change for v1 as section 6.7 promised - and with the GI's world model landed, the S5 milestone stands delivered: the surface cache's request relighting (GiRelight.comp, the surfaces the probe trace's rays hit but the camera never saw) reads the pages through the same page table and the same `LocalShadowFactor` the deferred lighting resolves, beside the sun's cascades - the "shadow term readable from compute" prerequisite serving both consumers, exactly the way section 5 promised. The screen-fed cache samples (GiFeed.comp) sample the pages the same way the probe relight of the earlier v1 did.
- The in-game developer tools are gone (their hotkey toggles were the only runtime switches left): every visual system - the sun cascades, the local light pages, PhosphorGI, the temporal antialiasing - is a player setting in the Renderer section of `Bin\Settings\Settings.json`, read once at startup. The joined quality value rides `GiQuality` (the cluster visibility tier and the halved refresh budget of section 8 follow it at load), the pages follow `LocalShadows`, and the renderer's `RendererOutput_GetStats` snapshot keeps the pages-in-use and refresh counts the tools' stats line used to print.
- The cluster visibility tier of section 6.6 landed as the cheap mode of S3, resolved to one coherent reading of the design: the binning pass bakes the masks (one U32 word per cluster, one bit per bound page - a 16-page atlas needs a single word, the section 9 estimate's four groups were sized for a 128-page headroom the fixed atlas never reaches) by sampling every page once at the cluster's box center for each of the cluster's lights that holds one, and `Lighting.comp` / `Forward.frag` read the bit instead of the per-pixel 3x3 PCF while the tier flag rides the page table's LocalParams.z. Riding the binning pass costs no dispatch of its own: the page atlas and the frame set's page table ride bindings the compute set already carried, and the masks land with the light lists the same pass writes (the design's step-5 placement after the refresh is honored in data flow: the masks are baked from the already-refreshed pages before any consumer runs). The tier is deliberately coarse - it exists to darken the rooms a page cannot reach, not to draw shadow edges - so the mask's single reference shrinks slightly toward the light (a volume sample errs lit; a false shadow across a whole cluster would read far worse).
- The quality presets of section 8 landed, joined to PhosphorGI's single quality value as the design asks: below full quality the tier shades the local lights and the refresh budget halves (8 to 4 pages per frame); at full quality the per-pixel PCF and the full budget run unchanged. The preset's page size and page count stay the build's fixed constants (the atlas is a startup object), so the runtime quality scales what can scale.
- The record path of the page refresh tightened: the spot page's six clip planes and the page's matrix and range are extracted once per page (they were recomputed per draw per page), and the octahedral variant is resolved once at mesh creation into the mesh record beside the sun's ShadowVariant (the record path resolved it per draw per page, and the raw flag combination of a textured opaque mesh matched no compiled octahedral variant - most of a Blender-authored scene never rendered into a point light's page; the solid-cast resolution through the cutout-stripped flags now matches the sun cascade path exactly).
- The shadow span's timestamp now covers the pages whenever the sun is off (a sunless frame with pages due reports their span instead of folding it into the G-buffer column), and the forward and GI query slots were swapped against the documented order - the stats line's "gi" column read negative and "forward" carried both spans - now each reports its own pass.
- An authored glTF light range now rides as the fade band, not the cliff: the loader triples it, so the falloff keeps about 90% of 1/d^2 at the authored meters and a smootherstep window eases to zero at three times them (the earlier quartic window saved its drop for the last tenth of the range and drew the radius as a visible circle on the walls of a dark interior; the fade now spreads across the whole outer reach) - an interior light then reaches the walls around it without drawing its radius on them. The page range, the cluster binning sphere, the shading cutoff and the GI probe relight all read the same `RendererLight.Radius`, so the tripling flows through every consumer unchanged; the composition pass's view transform grew the Hable (Uncharted 2) filmic curve beside AgX, ACES and the plain clamp (the later Khronos PBR Neutral operator replaced it as the engine's default: the Source 2 style look the widened interior lighting lands in keeps its colour through the shoulder).
