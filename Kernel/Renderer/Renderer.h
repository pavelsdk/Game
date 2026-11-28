#pragma once

/*
        Central Renderer Module - Clustered Deferred Renderer over Vulkan 1.3

        Rules
        ================================================================================
        - Call Memory_Initialize() and Shaders_Initialize() first, then
                        Renderer_Initialize(), from the main thread. Renderer_Shutdown() before
                        Shaders_Shutdown() and Memory_Shutdown(). Ui_Initialize() is not needed by
                        the module itself, only before RendererOutput_Create (it binds outputs
                        to live Ui windows).
        - The whole module is main thread only: initialize, create/destroy meshes
                        and outputs, and run the frame functions from the thread that
                        initialized the module (Vulkan objects, the internal gp and the
                        window module are all used from there).
        - Every mesh and every output must be destroyed before Renderer_Shutdown();
                        survivors are leaked to the memory module's shutdown report.
        - One frame is: RendererOutput_BeginFrame (also acquires the swapchain
                        image), any number of RendererOutput_DrawMesh calls, then
                        RendererOutput_EndFrame (records, submits and presents). Missing the
                        EndFrame call of a begun frame, or calling EndFrame twice, is
                        undefined (same rule as a double free).
        - Lights and camera state are copied during BeginFrame; changes after it
                        return are ignored by that frame.
        - Rendering happens on one queue that supports graphics, compute and
                        presentation; a device without such a family (or below Vulkan 1.3,
                        or without dynamic rendering, synchronization2,
                        shaderDemoteToHelperInvocation or the required format/storage
                        support) fails Renderer_Initialize and the module stays
                        uninitialized.
        - The texture streaming system (RendererStreaming_Start) runs background
                        decode workers: they touch only the memory, threading and file
                        system modules (all documented thread safe), never Vulkan.
                        Everything else in the module is main thread only. Renderer_Shutdown
                        joins the workers itself, so Threading_Shutdown must come after it.
        - Failures never crash the process: functions return NULL / false / 0.
                        The module is silent; validation-layer messages (optional, see
                        RendererParams.Debug) are the only thing it ever prints. The reason
                        Renderer_Initialize failed is available from Renderer_GetLastError().

        Notes
        ================================================================================
        - Pipeline per frame: (1) G-buffer pass fills albedo+metallic (sRGB RGBA8,
                        the sampler decodes back to linear so 8 bit albedo does not band in
                        the darks, metallic stays linear in alpha) and normal+roughness
                        (RGBA8) plus a D32 depth buffer; (2) a compute
                        pass bins the frame's point lights into a 16x16x16-ish view-space
                        cluster grid; (3) a compute lighting pass reads the G-buffer and
                        evaluates the lights of the pixel's cluster (GGX + Lambert) into an
                        RGBA16F HDR image; (4) a fullscreen pass tone-maps (ACES filmic)
                        into the swapchain image. Textured meshes run the Textured
                        G-buffer variant: it samples the material's base color (sRGB),
                        normal (tangent space, mapped through a screen-space derivative
                        TBN - the vertex format carries no tangents) and packed
                        roughness/metallic (g/b) textures, multiplying the flat
                        factors on top; the sun shadow pass carries a matching cutout
                        variant that samples the base color alpha.
        - The cluster grid is ClusterX x ClusterY x RENDERER_CLUSTER_SLICES with
                        16 pixel tiles and a logarithmic depth split between the camera
                        near and far planes. The cluster bounding boxes are derived
                        analytically inside the binning shader from the projection and
                        the tile bounds, so no box buffer exists and camera or size
                        changes never stall the device. The light lists are tile-major
                        (one workgroup covers two tiles), the counts one contiguous
                        array.
        - Light binning caps at RENDERER_MAX_CLUSTER_LIGHTS lights per cluster and
                        silently drops the overflow; the light array itself is capped at
                        RENDERER_MAX_LIGHTS and the overflow is dropped the same way.
        - Vertex data is 32 bytes: Position[3], Normal[3], Uv[2] (all F32), and
                        indices are U32. Mesh uploads run through a 16 MiB staging buffer
                        (tiled in chunks for larger meshes, the vertex and index data
                        share one submit-and-wait cycle) and block until the copy
                        finishes; create meshes at load time, not per frame. Texture
                        uploads share the same staging machinery (row chunks) and the
                        same submit-without-a-wait contract; a texture's mip chain is
                        blitted on the device into VK_IMAGE_USAGE_TRANSFER_SRC + DST
                        images, so no CPU resize pass exists. Textures must be created
                        before the meshes that bind them (mesh creation binds the
                        material set) and destroyed after those meshes are gone.
        - RendererMesh_Destroy does not stall the device: the buffers retire
                        a few frames later, once every submission that was in flight
                        at the destroy call has finished (keyed to the frame slot
                        fences). A mesh must not be drawn after its destroy call.
        - Each buffer and image owns one dedicated VkDeviceMemory (no suballocation
                        v1); the module never reserves device memory beyond the resources
                        the caller creates.
        - Textures: one shared sampler (REPEAT for tileable PBR sets, linear +
                        mip-linear, anisotropy when the adapter supports it, capped at
                        16x), one module-level descriptor set layout (set 1 of the
                        G-buffer and shadow pipelines: base color / normal / packed
                        roughness-metallic) and a pool chain that grows a chunk every
                        256 textured meshes. The 1x1 module defaults (white, flat
                        normal) fill the slots a material leaves empty, so partially
                        textured materials shade their missing channels by factor. A
                        textured mesh keeps its descriptor set until the deferred
                        delete retires it with the buffers.
        - Push constants are 124 bytes total (model matrix + packed normal
                        matrix in the vertex stage, base color + roughness + metallic +
                        alpha cutoff in the fragment stage), inside the 128 byte
                        minimum of maxPushConstantsSize every device guarantees;
                        the check runs at Renderer_Initialize. Alpha tested materials
                        discard below the pushed alpha cutoff (the glTF alphaCutoff),
                        the base color factor stays separate from it.
        - Texture streaming (RendererStreaming_Start): the id Tech-style answer
                        to big worlds - device textures are capped by the budget
                        (adaptive per texture, never above MaxTextureSize),
                        requested instantly as neutral placeholders, decoded by
                        background workers (multi-threaded, off the load path),
                        paced into the frame's own command buffer (bounded bytes
                        per frame, no hitching), and backed by a bounded LRU
                        decoded-pixel cache tier (the system memory between the
                        device and the files on disk). A requested texture never
                        moves (the meshes' descriptor sets stay valid): its
                        contents refine in place. Streaming requests also
                        deduplicate by file + format role, and the map module
                        routes its material textures through it when started.
        - The Vulkan loader (vulkan-1.dll) is resolved dynamically at
                        Renderer_Initialize; nothing is linked against vulkan-1.lib and the
                        process runs on any machine with the Vulkan runtime (Windows 10+).
        - Shaders come from the shaders module (Kernel\Shaders): offline
                        compiled, embedded SPIR-V, one variant per (shader, flags)
                        combination declared in Shaders.json. The renderer creates one
                        G-buffer pipeline per compiled G-buffer variant and picks it per
                        draw from the mesh flags; nothing is ever compiled at runtime.
        - RendererOutput_BeginFrame handles window resizing and minimization: a
                        resize recreates only the swapchain, the render targets and the
                        cluster storage at the next begin (the pipelines, layouts and
                        pools stay; the previous swapchain is passed as oldSwapchain), a
                        minimized window skips frames until it is visible again. A failed
                        recreate restores the previous targets and retries at the next
                        begin, so one transient error never breaks the output for good.
        - Present mode is FIFO (vsync) or MAILBOX / IMMEDIATE without vsync,
                        whatever the surface supports; RendererOutput_SetVsync switches at runtime.
        - RendererStats carries GPU pass timings from timestamp queries
                        (frame total, G-buffer, binning, lighting, composition) next to the
                        CPU frame time and the fence / acquire waits it includes, smoothed
                        and raw; they stay 0 on queues without timestamp support. The frame
                        is submitted in two batches: everything up to lighting runs
                        unblocked, only the composition batch waits on the swapchain
                        acquire.
        - The pipeline cache is persisted to phosphor_pipeline_cache.bin next to
                        the executable and reused by the next start; a stale or foreign blob
                        is rejected by the driver and silently rebuilt.
        - With RendererParams.Debug and VK_EXT_debug_utils available, every
                        major object (pipelines, render targets, swapchain images, query
                        pool) carries a debug name for RenderDoc / Nsight captures.

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Renderer\Renderer*.c); include
                        Renderer.h and link Kernel.lib / import Kernel.dll.
        - Needs the Vulkan SDK headers: set the VULKAN_SDK environment variable
                        (e.g. "C:\VulkanSDK\1.3.290.0") so $(VULKAN_SDK)\include is on the
                        include path (already wired into Kernel.vcxproj).
        - Shaders compile automatically: every Kernel build runs Kernel\Shaders\
                        BuildShaders.bat as a pre-build step. With glslc on the PATH (the
                        Vulkan SDK adds it) it compiles the GLSL sources in Kernel\Shaders\
                        Source for every variant in Kernel\Shaders\Shaders.json and writes
                        ShadersGenerated.h / ShadersGeneratedData.h, rewriting them only
                        when the content changed so unchanged shaders do not rebuild
                        Shaders.c. Without glslc it keeps the generated headers and fails
                        only when none were ever generated; the build error then says to
                        install the SDK.
        - RendererShaders.c is gone: Shaders.c is the only translation unit that
                        includes the generated SPIR-V database.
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

// Mesh vertex layout (32 bytes): Position[3], Normal[3], Uv[2], all F32.
typedef struct RendererVertex
{
        F32 Position[3];
        F32 Normal[3];
        F32 Uv[2];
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

// Meshes (device-local vertex/index buffers plus inline material values) and
// textures (sampled material images)

typedef struct RendererTexture RendererTexture; // opaque, completed below

typedef struct RendererMeshParams
{
        const RendererVertex* Vertices; // required, VertexCount entries
        U32 VertexCount; // required, > 0
        const U32* Indices; // required, IndexCount entries
        U32 IndexCount; // required, > 0
        F32 BaseColor[3]; // linear albedo, clamped into [0,1]; a negative channel picks white (the default), (0,0,0) renders black
        F32 Roughness; // 0..1, clamped, a perfect mirror at 0; negative picks 0.5 (the default)
        F32 Metallic; // 0..1, clamped, negative picks 0 (the default)
        ShaderFlags Flags; // ShaderFlag* bits; masked to the flags the G-buffer shader supports
        F32 Alpha; // alpha cutoff of the alpha tested variant (discard below it, the glTF alphaCutoff); negative picks 0.5, 0 keeps every texel
        RendererTexture* BaseColorTexture; // optional, sRGB albedo + alpha, multiplied with BaseColor
        RendererTexture* NormalTexture; // optional, tangent space normal map (glTF +Y up)
        RendererTexture* RoughnessMetallicTexture; // optional, g roughness, b metallic, multiplied with the factors
} RendererMeshParams;

/* Upload the vertex and index data (a synchronous staging copy that blocks
* until the transfer finished) and return the mesh object, or NULL before
* initialization, on a bad/failed upload, or when the flags (masked to the
* flags the G-buffer shader supports) match no compiled variant. Any texture
* handle adds the Textured flag automatically: the mesh then renders through
* the textured G-buffer and shadow variants, which sample the bound
* textures and multiply the flat factors on top; the module's 1x1 defaults
* fill the slots left NULL, so a texture-less slot shades by factor alone. */
typedef struct RendererMesh RendererMesh;

RendererMesh* RendererMesh_Create(const RendererMeshParams* Params);

// Destroy the buffers and return the object. NULL-safe.
void RendererMesh_Destroy(RendererMesh* Mesh);

/* Update the material values the mesh pushes per draw (BaseColor, Roughness,
* Metallic, Alpha), so live edits of a loaded world show without re-uploading
* geometry. The values clamp exactly like RendererMesh_Create; the texture
* bindings and flags stay (change those through a rebuild). Safe any time on
* the main thread: the values are read when the next frame is recorded.
* NULL-safe. */
void RendererMesh_SetMaterialParams(RendererMesh* Mesh, const F32 BaseColor[3], F32 Roughness, F32 Metallic, F32 Alpha);

// Textures (sampled material images, 8 bit RGBA)

/* One texture to upload. Pixels is Width * Height tightly packed RGBA8
* rows. Srgb picks R8G8B8A8_SRGB (base color images, the sampler decodes to
* linear) over R8G8B8A8_UNORM (normal maps, packed roughness/metallic).
* Mipmaps generates the full mip chain on the device (blit chain) after the
* level 0 upload, so distant surfaces filter cleanly. */
typedef struct RendererTextureParams
{
        const void* Pixels; // required, Width * Height * 4 bytes
        U32 Width; // required, > 0
        U32 Height; // required, > 0
        Bool Srgb; // true: R8G8B8A8_SRGB (color textures), false: UNORM (data textures)
        Bool Mipmaps; // true: device generated full mip chain
} RendererTextureParams;

/* Upload the pixels (a synchronous staging upload in row chunks, submitted
* without a wait exactly like mesh uploads) and return the texture object,
* or NULL before initialization, on a bad input or a failed upload. */
RendererTexture* RendererTexture_Create(const RendererTextureParams* Params);

/* Destroy the image and return the object (retired with the frame fences,
* no device stall). Textures must outlive the meshes that sample them: the
* map module guarantees it by destroying its meshes first. NULL-safe. */
void RendererTexture_Destroy(RendererTexture* Texture);

/* Pixel dimensions of the texture (0,0 for a NULL texture); a streamed
* texture reports the size it currently shows, placeholder or refined. */
void RendererTexture_GetSize(const RendererTexture* Texture, U32* Width, U32* Height);

// Texture streaming (the id Tech-style multi-memory system; see Notes)

typedef struct RendererStreamingParams
{
        U32 MaxTextureSize; // cap of the longest texture side, 0 -> 2048
        U64 DeviceBudgetBytes; // device bytes of the streamed textures, 0 -> 512 MiB
        U64 CacheBudgetBytes; // decoded-pixel cache tier, 0 -> 256 MiB
        U64 UploadBytesPerFrame; // upload pacing budget, 0 -> 16 MiB
        U32 WorkerCount; // decode workers, 0 -> half the logical processors, at most 4
} RendererStreamingParams;

/* Start the streaming workers after Renderer_Initialize (needs the memory,
* threading and file system modules). Returns false before the renderer is
* initialized, when Threading_Initialize has not run, or when no worker
* could be started; the engine then simply streams nothing (callers fall
* back to loading textures whole, see the map module). Calling it again
* while started returns true without touching the state. */
Bool RendererStreaming_Start(const RendererStreamingParams* Params);

/* Wake and join every worker, then free the records, the pending jobs and
* the cache tier (live streamed textures stay valid until their owner
* destroys them; Renderer_Shutdown calls this first). Safe to call twice. */
void RendererStreaming_Stop();

Bool RendererStreaming_IsActive();

/* Request Path as a streamed texture and return it at once: a neutral
* placeholder image (sized by the adaptive cap, never above
* Params.MaxTextureSize, shrunk while the device budget is full) whose
* contents refine once the background decode lands. Srgb picks the base
* color format role, NormalMap picks the placeholder contents and the
* post-downscale renormalization. The same file in the same role returns
* the same texture object; the file is read by header first, so a missing
* or undecodable image fails here. Release it (after the meshes that bind
* it are gone) with RendererStreaming_ReleaseTexture. */
RendererTexture* RendererStreaming_RequestTexture(STR Path, Bool Srgb, Bool NormalMap);

/* Release a streamed texture: the image retires through the same deferred
* path as RendererTexture_Destroy (which a plain, non-streamed texture
* takes through this call instead). NULL-safe. */
void RendererStreaming_ReleaseTexture(RendererTexture* Texture);

// Snapshot of the streaming system; zeros while it is not started.
typedef struct RendererStreamingStats
{
        U32 WorkerCount; // decode workers
        U32 MaxTextureSize; // the cap the requests use
        U32 PendingCount; // queued, decoding or decoded, not yet on the device
        U32 ResidentCount; // live streamed textures (placeholder or real)
        U32 PlaceholderCount; // still showing the placeholder contents
        U64 DeviceBytes; // device bytes of the streamed textures
        U64 DeviceBudgetBytes;
        U64 CacheBytes; // decoded-pixel cache tier
        U64 CacheBudgetBytes;
        U64 UploadBytesPerFrame; // the pacing budget
        U32 Decodes; // finished worker decodes
        U32 CacheHits; // requests served without a decode
        U64 Uploads; // textures uploaded through the frame pump
        U64 UploadedBytes;
} RendererStreamingStats;

/* Copy the streaming snapshot into Out (all zeros when the system never
* started). NULL-safe. */
void Renderer_GetStreamingStats(RendererStreamingStats* Out);

// Per-frame values

/* Right-handed camera looking from Position to Target (Y+ up when the
* direction is vertical), FovY in radians, Vulkan NDC (depth 0..1).
* CenterOffset shifts the projection center in NDC (x right, y down, the
* Vulkan corners): 0,0 keeps the view axis on the window center. The editor
* sets it so the orbit target sits in the middle of the visible viewport
* while the world keeps rendering across the whole window. */
typedef struct RendererCamera
{
        F32 Position[3];
        F32 Target[3];
        F32 FovYRadians;
        F32 NearZ; // > 0, also drives the cluster depth split
        F32 FarZ; // > NearZ
        F32 CenterOffset[2]; // NDC shift of the projection center, 0,0 = centered
} RendererCamera;

/* Point light in world space. Color is linear, Intensity scales it, Radius is
* the light's reach (quadratic-ish windowed falloff). */
typedef struct RendererLight
{
        F32 Position[3];
        F32 Color[3];
        F32 Intensity;
        F32 Radius;
} RendererLight;

/* Directional "sun" plus ambient; the direction is the way the light travels
* (from the scene towards the surfaces). Set AmbientColor to 0 for a pitch
* black sky. SunColor scales like a light's color and intensity combined. */
typedef struct RendererEnvironment
{
        F32 SunDirection[3]; // does not need to be normalized
        F32 SunColor[3];
        F32 AmbientColor[3];
        F32 Exposure; // linear exposure before tone mapping, 1 is neutral
} RendererEnvironment;

// Outputs (one swapchain per engine window)

typedef struct RendererOutputParams
{
        UiWindow* Window; // required, must stay alive until RendererOutput_Destroy
        U32 FramesInFlight; // 0 -> 2, clamped into [1, RENDERER_MAX_FRAMES]
        Bool Vsync; // FIFO present mode; false prefers MAILBOX when available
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
* NULL arguments, before BeginFrame, or when the draw list cannot grow (the
* draw is skipped). */
Bool RendererOutput_DrawMesh(RendererOutput* Output, const RendererMesh* Mesh, const F32 Transform[16]);

// UI overlay (screen-space quads composed over the rendered frame)

/* Clip rect of one UI batch: a top-left rect in pixel coordinates. A zero
* width or height clips to the whole output. */
typedef struct RendererUiRect
{
        I32 X;
        I32 Y;
        I32 Width;
        I32 Height;
} RendererUiRect;

/* One UI quad vertex: Position in pixels from the top-left of the output,
* Uv in texture space (0..1), Color packed 0xAABBGGRR (the R byte is the
* lowest) with straight alpha and display-space rgb (the Ui shader
* linearizes it for the sRGB swapchain). 20 bytes. */
typedef struct RendererUiVertex
{
        F32 Position[2];
        F32 Uv[2];
        U32 Color;
} RendererUiVertex;

/* Pack 0..255 channel values into a RendererUiVertex color. */
#define RENDERER_UI_COLOR(Red, Green, Blue, Alpha) ((U32)(Red) | ((U32)(Green) << 8) | ((U32)(Blue) << 16) | ((U32)(Alpha) << 24))

/* Append one batch of UI quads to the current frame (between BeginFrame and
* EndFrame): the vertices and indices are copied into the frame's staging,
* Texture is sampled as uploaded (the module's white 1x1 default when NULL,
* so plain color quads need no texture) and Clip bounds the batch (a zero
* rect clips to the whole output). Consecutive calls with the same texture
* and clip merge into one batch; the incoming indices are rebased onto the
* vertices already in it, so a caller may always pass zero-based indices.
* The overlay renders after the tone-mapped composition with straight-alpha
* blending, in submission order, so opaque panels first, then thumbnails,
* then text and icons layer correctly. The swapchain is sRGB, so the color
* bytes must hold linear values (the hardware encodes on write).
* Returns false before a valid frame, on a bad input, or when the frame's
* batch table is full (the batch is skipped). */
Bool RendererOutput_DrawUiQuads(RendererOutput* Output, const RendererUiVertex* Vertices, U32 VertexCount, const U32* Indices, U32 IndexCount, RendererTexture* Texture, RendererUiRect Clip);

/* Record the frame (G-buffer, light binning, lighting, composition), submit it
* and present. Returns false on a NULL output or a submit/present failure the
* module cannot recover from; an out-of-date swapchain returns true and is
* recreated at the next BeginFrame. */
Bool RendererOutput_EndFrame(RendererOutput* Output);

/* Switch vsync on or off. The swapchain is rebuilt with the new present mode
* (FIFO when on, MAILBOX or IMMEDIATE when off, whatever the surface
* supports) at the next BeginFrame. Returns false for a NULL output. */
Bool RendererOutput_SetVsync(RendererOutput* Output, Bool Vsync);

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
        F32 LastGpuFrameMs; // GPU busy time of the last completed frame (sum of the pass times; the swapchain acquire stall between the batches is not part of it, it is reported as LastCpuAcquireWaitMs)
        F32 SmoothedGpuFrameMs; // exponentially smoothed GPU frame time
        F32 GpuGBufferMs; // GPU time of the last G-buffer pass
        F32 GpuBinningMs; // GPU time of the last light binning dispatch
        F32 GpuLightingMs; // GPU time of the last lighting dispatch
        F32 GpuCompositionMs; // GPU time of the last tone mapping pass, measured inside the composition batch after the swapchain image became available
        U32 DrawCalls; // draws recorded by the last frame
        U32 LightCount; // lights accepted by the last frame
        U32 ClusterCount; // clusters of the current grid
        U32 Width; // current render resolution
        U32 Height;
} RendererStats;

Bool RendererOutput_GetStats(const RendererOutput* Output, RendererStats* Out);
