#pragma once

/*
        Central Renderer Module - Clustered Deferred Renderer over Vulkan 1.3

        Rules
        ================================================================================
        - Call Memory_Initialize(), Shaders_Initialize(),
                        Time_Initialize() and FileSystem_Initialize() first (the pipeline cache
                        is persisted through the file system module, the CPU frame stats are
                        stamped through the time module), then Renderer_Initialize(), from the
                        main thread. Renderer_Shutdown() before those modules shut down. Ui_Initialize()
                        is only needed before RendererOutput_Create (outputs bind to live windows).
        - The whole module is main thread only: initialize, create/destroy meshes
                        and outputs, and run the frame functions from the initializing thread.
        - Every mesh, every texture and every output must be destroyed before
                        Renderer_Shutdown(); survivors are leaked to the memory module's
                        shutdown report.
        - One frame is: RendererOutput_BeginFrame, any number of DrawMesh calls,
                        then RendererOutput_EndFrame. A missing EndFrame (or a second one) is
                        undefined, like a double free. Camera and lights are copied at BeginFrame.
        - A device below Vulkan 1.3 or without dynamic rendering, synchronization2,
                        shaderDemoteToHelperInvocation or the required format/storage support
                        fails Renderer_Initialize; the reason is in Renderer_GetLastError().
        - Failures never crash the process: functions return NULL / false / 0. The
                        module is silent; validation layer messages (RendererParams.Debug) are
                        its only output.

        Notes
        ================================================================================
        - Frame pipeline: (1) the sun shadow cascades (four orthographic
                        depth boxes fitted to the camera's frustum slices in light space,
                        snapped onto their own texel grid so a still sun keeps them still;
                        the cutout variants punch Blender's Alpha Hashed foliage through),
                        then the PhosphorShadows local light pages (a bounded refresh
                        budget of the page atlas's depth layers - a spot's cone as one
                        perspective page, a point light's full sphere as one octahedral
                        page per ranked light, the most important page every frame and
                        the rest staggered by age, the way PhosphorGI rotates its
                        clipmap levels), (2) G-buffer pass (albedo+metallic,
                        normal+roughness, emission (HDR), the M0 motion vector +
                        dynamic-pixel flag target, D32 depth; every draw's vertex stage
                        reprojects unjittered through its previous transform - the
                        renderer pairs the frame's draw list with the last one's - so
                        the velocity target carries camera motion and moving geometry
                        alike), (3) compute light binning into a 16x16x16-ish
                        view-space cluster grid (boxes derived in the shader), (4)
                        clustered deferred lighting (GGX + Lambert, the sun term carries
                        the shadow cascades' PCF with a normal offset, the clustered
                        lights carry their local shadow page's PCF - or, below
                        PhosphorGI's full quality, the per-cluster visibility bit the
                        binning pass bakes from the same pages, one fetch instead of the
                        per-pixel kernel - the emission added after the lights; the
                        background pixels render the analytic sky the GI's probe
                        misses read) into an RGBA16F HDR image, (5) the forward alpha
                        pass (the alpha blended materials - Blender's Alpha Blend -
                        shade with the same clustered lights and local shadow pages and
                        blend into the HDR image, sorted back to front, testing but not
                        writing depth), (6) the PhosphorGI world batch and probe update
                        (the box clear, the G-buffer feed that marks and carves the
                        world SDF and relights samples into the lit surface cache,
                        the relaxation sweeps, the request relight, then the traced
                        probe update - one or two rotating levels per frame - whose
                        miss term is the analytic sky; on an adapter with a
                        compute-only family the whole batch records onto a dedicated
                        async compute queue through one timeline semaphore, overlapping
                        the lighting, the forward pass and the resolve below, with the
                        probe textures ping-ponging per update so the batch rewrites
                        one pair while the gathers read the other; otherwise it records
                        inline between the forward pass and the resolve), (7) the
                        temporal antialiasing resolve (a subpixel-jittered projection,
                        motion-vector reprojection - a dynamic pixel trusts its history
                        half as far - and a neighborhood-clamped history blend;
                        disabling it turns the pass into a copy), (8) fullscreen tone
                        mapping (the Khronos PBR Neutral operator - Blender 4.2's view
                        transform, what the game layer selects - or AgX, ACES, the Hable
                        curve, linear) into the swapchain image.
        - Lights are glTF / KHR_lights_punctual lights: the loader converts
                        Blender's exported photometry to the radiometric units the
                        engine shades (a light's Intensity W/sr, the sun's color
                        W/m^2 - the exporter's candela and lux carry the 683 lm/W
                        luminous efficacy, which the parse divides out), the falloff
                        is window / d^2 with an effectively unbounded range for
                        Blender's cutoff-free default lights, so a scene authored
                        and lit in Blender renders with comparable brightness (the
                        tone map matches Blender's default view transform). Emissive
                        materials (Blender's Emission with its strength) ride the
                        G-buffer's emission channel, so a colored lamp mesh
                        renders its color even without a light object.
        - Lights cap at RENDERER_MAX_CLUSTER_LIGHTS per cluster and
                        RENDERER_MAX_LIGHTS per frame; overflows are silently dropped.
        - Vertices are 48 bytes (Position[3], Normal[3], Uv[2], Color[4], all
                        F32; the color is the glTF COLOR_0 vertex color, white
                        when the mesh has none), indices U32.
                        Mesh uploads run through a 16 MiB staging buffer and block; create
                        meshes at load time. Meshes are addressed by generational handles
                        (a destroyed mesh's handle goes stale: draws and destroys with it
                        are ignored) and RendererMesh_Destroy retires the buffers a few
                        frames later without stalling the device.
        - Textures are RGBA8 (an sRGB or a linear view) with an optional mip
                        chain, uploaded through the same blocking staging path; the
                        textured G-buffer variants sample the base color (sRGB), the
                        normal map (a derivative TBN, no tangent attribute needed) and
                        the glTF metallic-roughness packing (g roughness, b metallic).
                        The renderer owns no image decoding: hand it decoded pixels.
                        Textures follow the mesh shape (generational handles, deferred
                        retire) and must outlive every mesh whose material set binds
                        them.
        - vulkan-1.dll is resolved dynamically; nothing links vulkan-1.lib.
        - RendererOutput_BeginFrame handles resizing (recreates swapchain, targets
                        and cluster storage only) and minimization (skips frames); a failed
                        recreate restores the previous targets and retries at the next begin.
        - Present mode is FIFO (vsync) or MAILBOX / IMMEDIATE without it;
                        RendererOutput_SetVsync switches at runtime.
        - The pipeline cache is persisted to phosphor_pipeline_cache.bin next to
                        the executable through the file system module and reused by the next
                        start; a stale or foreign blob is silently rebuilt.

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Renderer\Renderer*.c), built as the
                        static Kernel.lib. Set the VULKAN_SDK environment variable so
                        $(VULKAN_SDK)\include is on the include path (wired into Kernel.vcxproj).
        - Shaders compile automatically as a pre-build step (Kernel\Shaders\
                        BuildShaders.bat): with glslc on the PATH it regenerates
                        ShadersGenerated.h / ShadersGeneratedData.h from Shaders.json and the
                        GLSL sources; without glslc the committed headers are used and the
                        build fails only when none were ever generated.
*/

#include "../Utils/Types.h"

#include "../Memory/Memory.h"
#include "../Shaders/Shaders.h"
#include "../UI/UI.h"

// Cluster tile size in pixels (squares of TILE x TILE pixels share a cluster in x/y).
#ifndef RENDERER_CLUSTER_TILE
#define RENDERER_CLUSTER_TILE 16
#endif

// Number of depth slices between the camera near and far planes.
#ifndef RENDERER_CLUSTER_SLICES
#define RENDERER_CLUSTER_SLICES 16
#endif

// Lights kept per cluster; the binning pass silently drops the overflow.
#ifndef RENDERER_MAX_CLUSTER_LIGHTS
#define RENDERER_MAX_CLUSTER_LIGHTS 32
#endif

// Lights per frame per output; RendererOutput_BeginFrame drops the overflow.
#ifndef RENDERER_MAX_LIGHTS
#define RENDERER_MAX_LIGHTS 512
#endif

// Frames in flight per output (clamped into [1, RENDERER_MAX_FRAMES]).
#define RENDERER_MAX_FRAMES 4

// Swapchain images kept per output.
#define RENDERER_MAX_SWAPCHAIN_IMAGES 8

// Mesh vertex layout (48 bytes): Position[3], Normal[3], Uv[2], Color[4], all
// F32. Color is the glTF COLOR_0 vertex color (linear, 0..1; white when the
// primitive carries none) and multiplies the material's base color, exactly
// like the baseColorFactor and the base color texture do.
typedef struct RendererVertex
{
        F32 Position[3];
        F32 Normal[3];
        F32 Uv[2];
        F32 Color[4];
} RendererVertex;

typedef struct RendererParams
{
        STR Name; // optional, copied into memory reports ("renderer" when NULL)
        Bool Debug; // enable the validation layer and a stderr debug messenger when possible
} RendererParams;

/* Load the Vulkan loader, create the instance and the device, and create the
* module's internal gp allocator. Returns false when the memory module is not
* initialized, vulkan-1.dll cannot be loaded, no adapter satisfies the rules
* above, or the allocator cannot be created. Calling it again while initialized
* returns true without touching the state. */
Bool Renderer_Initialize(const RendererParams* Params);

/* Destroy every module-level Vulkan object (meshes and outputs must be
* destroyed by now; survivors surface in the memory module's shutdown report).
* Safe to call twice. */
void Renderer_Shutdown();

Bool Renderer_IsInitialized();

/* Human readable reason of the last failed Renderer_Initialize (rejected
* adapters with their reasons, the failing Vulkan call, ...). Empty after a
* successful initialization. The string stays valid for the process lifetime. */
const C8* Renderer_GetLastError();

// Adapter the module picked at initialization; zeroed when not initialized.
typedef struct RendererAdapter
{
        C8 Name[256]; // device name as the driver reports it
        U32 VendorId;
        U32 DeviceId;
        U32 ApiVersion; // 10 * major + minor-ish packed Vulkan version
        U32 DriverVersion;
        U64 DedicatedVideoBytes; // sum of the DEVICE_LOCAL heaps
} RendererAdapter;

void Renderer_GetAdapter(RendererAdapter* Out);

/* Generational texture handle, the same shape as the mesh handle:
* RENDERER_TEXTURE_INVALID after a failed create; a stale handle is ignored
* by every function instead of referencing a freed texture. Defined here
* because RendererMeshParams carries texture references. */
typedef U64 RendererTextureHandle;

// The invalid texture handle: a failed create or an unknown / stale reference.
#define RENDERER_TEXTURE_INVALID 0

// Meshes (device-local vertex/index buffers plus inline material values)

typedef struct RendererMeshParams
{
        const RendererVertex* Vertices; // required, VertexCount entries
        U32 VertexCount; // required, > 0
        const U32* Indices; // required, IndexCount entries
        U32 IndexCount; // required, > 0
        F32 BaseColor[3]; // linear albedo, default white when all zero
        F32 Roughness; // 0..1, clamped, default 0.5 when zero
        F32 Metallic; // 0..1, clamped, default 0 when zero
        F32 Emissive[3]; // linear emission color (Blender's Emission), black when all zero; values above 1 are allowed
        F32 EmissiveStrength; // Blender's Emission Strength (KHR_emissive_strength), 0 -> 1
        ShaderFlags Flags; // ShaderFlag* bits; masked to the flags the G-buffer and forward shaders support (ShaderFlagAlphaBlend selects the forward pass)
        F32 Alpha; // opacity of the alpha tested and forward blended variants, 0 -> 1 (opaque)
        RendererTextureHandle BaseColorTexture; // optional, sRGB view; its presence selects the textured variants
        RendererTextureHandle NormalTexture; // optional, UNORM, tangent space (glTF / Blender packing)
        RendererTextureHandle MetallicRoughnessTexture; // optional, UNORM: g roughness * Roughness, b metallic * Metallic
        RendererTextureHandle EmissiveTexture; // optional, sRGB view: rgb multiplies Emissive (the glTF emissive formula)
        F32 NormalScale; // normal map strength of the textured variants, 0 -> 1
        F32 AlphaCutoff; // alpha test threshold of the AlphaTest variants, 0 -> 0.5
        F32 UvTransforms[4][8]; // the KHR_texture_transform (Blender's Mapping node) affine uv matrix per texture slot: two vec4s each, (a, b, offset.x, 0) and (c, d, offset.y, 0); all zero -> identity
        Bool DoubleSided; // the DoubleSided variants cull nothing and flip back-face normals (Blender's Backface Culling off)
        F32 BoundsMin[3]; // local-space AABB of the vertices, the frustum culling's shape; Min > Max on an axis means no bounds (the mesh never culls)
        F32 BoundsMax[3];
} RendererMeshParams;

/* Generational mesh handle (index and generation packed into one U64, the
* engine's GPU resource reference shape): RENDERER_MESH_INVALID after a
* failed create; a stale (already destroyed) handle draws and destroys as
* a no-op instead of referencing a freed mesh. */
typedef U64 RendererMeshHandle;

// The invalid mesh handle: a failed create or an unknown / stale reference.
#define RENDERER_MESH_INVALID 0

/* Upload the vertex and index data (a synchronous staging copy that blocks
* until the transfer finished) and return the mesh handle, or
* RENDERER_MESH_INVALID before initialization, on a bad/failed upload, or
* when the flags (masked to the flags the G-buffer shader supports) match no
* compiled variant. */
RendererMeshHandle RendererMesh_Create(const RendererMeshParams* Params);

/* Retire the buffers (a few frames later, without stalling the device) and
* release the handle. A stale or unknown handle is ignored. */
void RendererMesh_Destroy(RendererMeshHandle Mesh);

// Textures (device-local RGBA8 images sampled by the textured G-buffer variants)

// Wrap modes of a texture (the glTF sampler semantics, Blender's exporter defaults to repeat).
enum
{
        RendererTextureAddressRepeat = 0, // tile the texture (the default and the glTF fallback)
        RendererTextureAddressClampToEdge = 1, // clamp to the edge texels
        RendererTextureAddressMirroredRepeat = 2 // tile mirrored
};

typedef struct RendererTextureParams
{
        const U8* Pixels; // required, Width * Height * 4 bytes RGBA8, row-major, top row first (the stb_image / glTF order)
        U32 Width; // required, > 0
        U32 Height; // required, > 0
        Bool Srgb; // the view decodes sRGB (color data); false keeps raw UNORM (non-color data)
        Bool Mipmaps; // generate the full mip chain (linear filtered blits)
        Bool NearestFilter; // point sampling (pixel art); linear otherwise
        U32 AddressModeU; // RendererTextureAddress*, out-of-range maps to repeat
        U32 AddressModeV;
} RendererTextureParams;

/* Upload the pixels (a synchronous staging copy that blocks until the
* transfer and the optional mip blits finished) and return the texture
* handle, or RENDERER_TEXTURE_INVALID before initialization or on a bad or
* failed upload. */
RendererTextureHandle RendererTexture_Create(const RendererTextureParams* Params);

/* Retire the image and sampler (a few frames later, without stalling the
* device) and release the handle. Every mesh whose material set still binds
* the texture must be destroyed first. A stale or unknown handle is
* ignored. */
void RendererTexture_Destroy(RendererTextureHandle Texture);

// Per-frame values

/* Right-handed camera looking from Position to Target (Y+ up when the
* direction is vertical), FovY in radians, Vulkan NDC (depth 0..1). */
typedef struct RendererCamera
{
        F32 Position[3];
        F32 Target[3];
        F32 FovYRadians;
        F32 NearZ; // > 0, also drives the cluster depth split
        F32 FarZ; // > NearZ
} RendererCamera;

/* Point light in world space. Color is linear, Intensity is radiometric
* W/sr (Blender's exporter writes candela, W x 683 / 4pi; the loader
* divides the 683 out so a scene lit in Blender renders with comparable
* brightness), Radius is the light's reach: the falloff is a smootherstep
* window over the outer reach divided by d^2 (about 90 percent of 1/d^2 at a
* third of the reach, exactly zero at the reach itself; the loader maps an
* authored glTF range onto a third of the radius, so the fade band lands at
* three times the authored meters - an interior light then eases out over
* the walls around it instead of drawing its radius as a visible circle on
* them). EmitterRadius is
* the physical size of the emitter (Blender's light Radius; glTF does not
* carry it, so authored scenes leave it zero): it scales the local shadow
* page's penumbra, defaulting per light type (0.1 m point, 0.05 m spot). */
typedef struct RendererLight
{
        F32 Position[3];
        F32 Color[3];
        F32 Intensity;
        F32 Radius;
        F32 Direction[3]; // the spot's world-space aim (the node's -Z axis), zero for a point
        F32 InnerCone; // the spot's inner half angle in radians (the penumbra's inner edge)
        F32 OuterCone; // the spot's outer half angle in radians; > 0 marks a spot light
        F32 EmitterRadius; // the emitter's physical radius in meters (the page penumbra), 0 -> the per-type default
} RendererLight;

// Tone mapping of the composition pass (the view transform).
enum
{
        RendererToneMapAgX = 0, // Blender's view transform (the 4.x default; matches the Blender preview)
        RendererToneMapAces, // the ACES filmic approximation
        RendererToneMapHable, // the Hable (Uncharted 2) filmic curve, the Source 2 style look
        RendererToneMapNeutral, // the Khronos PBR Neutral operator (Blender 4.2's "Khronos PBR Neutral"): PBR content keeps its colour and saturation through the shoulder
        RendererToneMapLinear // no tone mapping, a plain clamp
};

/* Directional "sun" plus ambient; the direction is the way the light travels
* (from the scene towards the surfaces). Set AmbientColor to 0 for a pitch
* black sky. SunColor scales like a light's color and intensity combined (radiometric
* W/m^2; Blender's exporter writes lux, W/m^2 x 683, and the loader divides
* the 683 out). */
typedef struct RendererEnvironment
{
        F32 SunDirection[3]; // does not need to be normalized
        F32 SunColor[3];
        F32 AmbientColor[3];
        F32 Exposure; // linear exposure before tone mapping, 1 is neutral (Blender's 0 EV)
        U32 ToneMapping; // RendererToneMap*, out-of-range maps to AgX
        F32 SunAngularDiameter; // radians, the sun disc's angular size (Blender's Sun Angle): scales the shadow penumbra; 0 -> 0.526 degrees, Blender's default
} RendererEnvironment;

// Outputs (one swapchain per engine window)

typedef struct RendererOutputParams
{
        UiWindow* Window; // required, must stay alive until RendererOutput_Destroy
        U32 FramesInFlight; // 0 -> 2, clamped into [1, RENDERER_MAX_FRAMES]
        Bool Vsync; // FIFO present mode; false prefers MAILBOX when available
        Bool AntiAliasing; // temporal antialiasing (subpixel jitter + history resolve)
        Bool Shadows; // the sun shadow cascades render and shade
        Bool LocalShadows; // the PhosphorShadows pages of the point and spot lights render and shade
} RendererOutputParams;

typedef struct RendererOutput RendererOutput;

/* Create the Vulkan surface on the window's client area, the swapchain, the
* render targets, the pipelines and the per-frame command state. Returns NULL
* before initialization, for a NULL window or a zero client size, or when any
* Vulkan step fails (the window's queue family must support presentation,
* see Rules). */
RendererOutput* RendererOutput_Create(const RendererOutputParams* Params);

/* Destroy every object of the output and return the module allocation.
* NULL-safe. */
void RendererOutput_Destroy(RendererOutput* Output);

/* Wait for a free frame slot, rebuild whatever a resize invalidated, and
* acquire the next swapchain image (the lights and camera are copied here).
* Returns false when the output is NULL or rendering cannot continue this
* frame (e.g. the surface is lost); a minimized window returns true and skips
* drawing until it is visible again. Lights beyond RENDERER_MAX_LIGHTS are
* dropped, and a NULL Lights array with a nonzero count is treated as no
* lights instead of crashing. */
Bool RendererOutput_BeginFrame(RendererOutput* Output, const RendererCamera* Camera, const RendererEnvironment* Environment, const RendererLight* Lights, U32 LightCount);

/* Append one draw of Mesh with the given model matrix. Transform is column
* major 4x4 (translation in elements 12..14), world space. Returns false for
* NULL arguments, an invalid or stale mesh handle, before BeginFrame, or
* when the draw list cannot grow (the draw is skipped). */
Bool RendererOutput_DrawMesh(RendererOutput* Output, RendererMeshHandle Mesh, const F32 Transform[16]);

/* Record the frame (G-buffer, light binning, lighting, composition), submit it
* and present. Returns false on a NULL output or a submit/present failure the
* module cannot recover from; an out-of-date swapchain returns true and is
* recreated at the next BeginFrame. */
Bool RendererOutput_EndFrame(RendererOutput* Output);

/* Switch vsync on or off. The swapchain is rebuilt with the new present mode
* (FIFO when on, MAILBOX or IMMEDIATE when off, whatever the surface
* supports) at the next BeginFrame. Returns false for a NULL output. */
Bool RendererOutput_SetVsync(RendererOutput* Output, Bool Vsync);

/* Switch temporal antialiasing on or off at runtime (RendererOutputParams.
* AntiAliasing picks the initial state). The resolve keeps running either way
* (a pure copy while off), so toggling back on blends in seamlessly. Returns
* false for a NULL output. */
Bool RendererOutput_SetAntiAliasing(RendererOutput* Output, Bool Enabled);

/* Switch the sun shadow cascades on or off at runtime (RendererOutputParams.
* Shadows picks the initial state). While off the cascades stop rendering and
* the light passes stop sampling the map. Returns false for a NULL output. */
Bool RendererOutput_SetShadows(RendererOutput* Output, Bool Enabled);

/* Switch the PhosphorShadows local light pages on or off at runtime
* (RendererOutputParams.LocalShadows picks the initial state). While off the
* page refresh stops and the clustered lights shade unshadowed; turning it
* back on reassigns the pages fresh, their shadows fading in over the first
* frames. Returns false for a NULL output. */
Bool RendererOutput_SetLocalShadows(RendererOutput* Output, Bool Enabled);

// Snapshot of the last completed frame (or the last skipped one). The GPU
// timings come from timestamp queries and stay 0 on queues that cannot write
// them; the smoothed values are exponentially averaged over ~10 frames.
typedef struct RendererStats
{
        U64 FrameCount; // frames presented since the output was created
        F32 LastCpuFrameMs; // BeginFrame..EndFrame wall time of the last frame (waits included)
        F32 SmoothedCpuFrameMs; // exponentially smoothed CPU frame time
        F32 LastCpuFenceWaitMs; // frame slot fence wait inside BeginFrame of the last frame
        F32 SmoothedCpuFenceWaitMs; // exponentially smoothed fence wait
        F32 LastCpuAcquireWaitMs; // swapchain image acquire wait inside BeginFrame of the last frame
        F32 SmoothedCpuAcquireWaitMs; // exponentially smoothed acquire wait
        F32 LastGpuFrameMs; // GPU busy time of the last completed frame
        F32 SmoothedGpuFrameMs; // exponentially smoothed GPU frame time
        F32 GpuShadowsMs; // GPU time of the last shadow cascade passes (0 on frames without shadows)
        F32 GpuGBufferMs; // GPU time of the last G-buffer pass
        F32 GpuBinningMs; // GPU time of the last light binning dispatch
        F32 GpuLightingMs; // GPU time of the last lighting dispatch
        F32 GpuForwardMs; // GPU time of the last forward alpha pass (0 on frames without blended draws)
        F32 GpuGiMs; // GPU time of the last PhosphorGI probe update (0 while the GI is off)
        F32 GpuTaaMs; // GPU time of the last temporal antialiasing resolve
        F32 GpuCompositionMs; // GPU time of the last tone mapping pass
        U32 DrawCalls; // draws recorded by the last frame
        U32 CulledDraws; // recorded draws the last frame's culling skipped (outside the frustum, outside every cascade box)
        U32 LightCount; // lights accepted by the last frame
        U32 LocalShadowPages; // PhosphorShadows pages bound to lights of the last frame
        U32 LocalShadowRefreshes; // pages the last frame's refresh budget redrew
        U32 ClusterCount; // clusters of the current grid
        U32 Width; // current render resolution
        U32 Height;
} RendererStats;

Bool RendererOutput_GetStats(const RendererOutput* Output, RendererStats* Out);
