#pragma once

/*
        Central Textures Module - the engine's texture store: image decoding,
        content addressed sharing and the GPU upload on the renderer

        Rules
        ================================================================================
        - Call Memory_Initialize() and Renderer_Initialize() first, then
                        Textures_Initialize(), from the main thread. Textures_Shutdown()
                        before Renderer_Shutdown() and Memory_Shutdown(). Textures carry
                        renderer texture handles, so nothing may outlive the renderer.
        - The whole module is main thread only, except Textures_Decode (see
                        below): every TextureHandle lives and dies on the main thread.
        - Textures are refcounted and content addressed: Textures_Create
                        decodes nothing on a hit, it hands out another reference to the
                        shared record (the same image in two materials or two scenes
                        uploads once). Release every handle you own; the GPU texture
                        retires when the last reference drops (through the renderer's
                        deferred delete, no device stall).
        - Blender color spaces map to the Srgb flag: Base Color and Emission
                        images are sRGB, everything else (normal, metallic-roughness,
                        occlusion) is Non-Color. The flag is part of the content key,
                        because the same file can legitimately appear in both roles
                        with different decode views.
        - Textures_Decode is the worker-thread entry of the module: it decodes
                        encoded image bytes into RGBA8 through the vendored stb_image
                        (thread safe) and tags the allocation for the leak report. It
                        never touches module state, the renderer or any handle. Pair it
                        with Textures_Create on the main thread (the asynchronous glTF
                        load decodes on jobs and publishes on the completion).
        - Failures never crash the process: functions return NULL / false / 0.
                        The module is silent.

        Notes
        ================================================================================
        - The decode accepts everything stb_image does (PNG, JPEG, TGA, BMP,
                        PSD, GIF, HDR, PIC, the formats Blender's glTF exporter writes)
                        and always produces RGBA8: the renderer texture path is one
                        format, and normal maps keep their exact channel values.
        - The content key hashes the decoded RGBA8 bytes (not the encoded
                        file) with the color space role and the sampler shape, so the
                        same image saved as PNG and as JPEG still shares one GPU
                        texture when the pixels match, while the same pixels with a
                        different wrap or filter mode upload twice (two renderer
                        textures).
        - The dedup map is a Containers map keyed by the content hash; key 0
                        (a NULL or empty decode) never inserts, a hash collision costs a
                        second upload, never a wrong texture (the record comparison
                        catches it).
        - A record whose last reference was released stays out of the map
                        until the next create: the next user re-uploads through the
                        renderer, like the first time.
        - The module's gp backs the records, the decode buffers and the map;
                        the renderer owns the GPU side (device-local image, sampler,
                        descriptor bindings).
        - Scene textures stream under a device-memory budget: a scene with
                        more image bytes than the budget downscales each oversize image to
                        its fair share at the decode (an area average on the load job), so
                        the whole set fits without the renderer failing allocations or
                        spilling into shared memory. The loader reads each image file only
                        for its decode job, so no stage of the load pins the scene's whole
                        image set in memory.

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Textures\Textures.c), built as
                        the static Kernel.lib.
*/


#include "../Renderer/Renderer.h"

// The generational texture handle of the module (not the renderer handle:
// the record owns one, this is the shared reference).
typedef U64 TextureHandle;

#define TEXTURE_INVALID 0

typedef struct TexturesParams
{
        STR Name; // optional, copied into memory reports ("textures" when NULL)
        ISize LargeArenaSize; // optional, the gp buddy arena of the decode buffers, 0 -> 1 GiB, (ISize)-1 disables the large path
        U64 StreamingBudgetBytes; // optional, the device-local bytes a scene's texture set streams into, 0 -> automatic (90% of the adapter's dedicated video memory, never leaving less than a 512 MiB reserve for the renderer and the desktop, floored at 1 GiB; the fixed default without dedicated memory)
} TexturesParams;

/* Create the module's internal gp allocator and containers. Returns false
* when the memory module is not initialized or an allocation fails. Calling
* it again while initialized returns true without touching the state. */
Bool Textures_Initialize(const TexturesParams* Params);

/* Release every live record (renderer textures retired through the
* renderer's deferred delete), then the module allocations. Call before
* Renderer_Shutdown. Safe to call twice. */
void Textures_Shutdown();

Bool Textures_IsInitialized();

// Decoded image (the bridge between the worker threads and the main thread)

typedef struct TexturePixels
{
        U8* Data; // RGBA8, Width * Height * 4 bytes, row-major, top row first (the glTF order)
        U32 Width;
        U32 Height;
        U64 ContentHash; // Hash_Data64 of the RGBA8 bytes (0 when the decode failed)
} TexturePixels;

/* Decode the encoded image bytes (PNG, JPEG, ...) into RGBA8 (worker thread
* safe: no module state, no renderer calls, pure stb_image plus one tagged
* gp allocation). Returns false when the bytes are not a decodable image or
* the allocation fails; on success free the pixels with Textures_FreePixels
* (or hand them to Textures_Create, which consumes them). */
Bool Textures_Decode(const void* SourceData, ISize SourceSize, U32 MaxPixels, TexturePixels* OutPixels);

/* The per-image pixel share of the streaming budget: the budget spread
* evenly over the scene's image count (a device pixel costs 4 bytes of RGBA8
* plus a third again for the mip chain), clamped so a small scene keeps full
* resolution (2048x2048) and a huge one never starves below 256x256. Pass the
* result to Textures_Decode as MaxPixels; 0 images returns the clamp ceiling
* (nothing streams, nothing downscales). */
U32 Textures_GetStreamingSharePixels(U32 ImageCount);

/* Free a decode buffer (main thread; NULL-safe). */
void Textures_FreePixels(TexturePixels* Pixels);

// Texture records (main thread only)

// The sampler shape of a texture, straight from the glTF sampler block
// (Blender's exporter defaults: linear filtering, repeat wrap).
typedef struct TextureSampler
{
        Bool NearestFilter; // point sampling (glTF 9728 / 9985 style); linear otherwise
        U32 AddressModeU; // RendererTextureAddress*, out-of-range maps to repeat
        U32 AddressModeV;
} TextureSampler;

typedef struct TextureParams
{
        TexturePixels Pixels; // required, a successful Textures_Decode result (borrowed for the upload, never freed by the module)
        Bool Srgb; // color data (Base Color / Emission): the renderer view decodes sRGB
        Bool Mipmaps; // generate the full mip chain
        TextureSampler Sampler; // the wrap and filter shape of the renderer texture
        STR Name; // optional, copied into the record (truncated at 63 chars)
} TextureParams;

/* Publish the decoded pixels as a shared texture record: dedups against the
* content key (pixels, color space role, sampler shape), uploads through the
* renderer on a miss and hands out a new reference on a hit. The pixels are
* borrowed, never consumed: free them yourself once every create of the
* load is done. Returns TEXTURE_INVALID before initialization, for empty
* pixels, or when the renderer upload fails. */
TextureHandle Textures_Create(const TextureParams* Params);

/* Take another reference of the texture (returns TEXTURE_INVALID for an
* unknown or stale handle). */
TextureHandle Textures_Retain(TextureHandle Texture);

/* Drop a reference; the last one releases the renderer texture (deferred,
* no device stall) and the record. NULL-safe for every invalid handle. */
void Textures_Release(TextureHandle Texture);

// The renderer texture handle of the record (RENDERER_TEXTURE_INVALID for an
// unknown or stale handle). Bind it into RendererMeshParams slots.
RendererTextureHandle Textures_GetRendererTexture(TextureHandle Texture);

/* The record's name ("" when it had none); NULL for an unknown or stale
* handle. The pointer stays valid while the texture lives. */
STR Textures_GetName(TextureHandle Texture);

/* Live texture records and references (0 before initialization). */
typedef struct TexturesStats
{
        U32 TextureCount; // deduped records alive
        U32 ReferenceCount; // outstanding references (>= TextureCount)
} TexturesStats;

void Textures_GetStats(TexturesStats* Out);
