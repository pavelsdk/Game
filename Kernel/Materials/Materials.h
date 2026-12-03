#pragma once

/*
        Central Materials Module - the engine's material records, 1:1 with
        Blender's Principled BSDF as the glTF exporter maps it

        Rules
        ================================================================================
        - Call Memory_Initialize() first, then Materials_Initialize(), from
                        the main thread (the renderer and the textures module need no
                        initialization order against this module: a MaterialParams
                        carries TextureHandle values, resolved only when a mesh is
                        created). Materials_Shutdown() before Memory_Shutdown().
        - The whole module is main thread only, like the containers it uses.
        - Materials are refcounted and content addressed: two identical
                        parameter records share one MaterialHandle (Blender kit pieces
                        reuse the same material everywhere), a hit hands out another
                        reference without allocating. Release every handle you own.
        - The fields are Blender's material UI, not glTF's: the glTF loader
                        fills them from the exporter's output (see the mapping in the
                        Notes), game code reads and tweaks them by name.
        - Failures never crash the process: functions return NULL / false / 0.
                        The module is silent.

        Notes
        ================================================================================
        - The Blender mapping (Khronos glTF exporter, metallic-roughness):
                        Base Color socket -> BaseColorTexture + BaseColor (sRGB),
                        Alpha -> BaseColor alpha, Blend Mode Opaque / Clip / Blend /
                        Hashed -> AlphaMode Opaque / Mask / Blend / Mask with
                        AlphaCutoff = the Clip Threshold, Backface Culling off ->
                        DoubleSided, Metallic -> Metallic (b channel of the
                        metallic-roughness texture), Roughness -> Roughness (g
                        channel), the Normal Map node -> NormalTexture with its
                        Strength -> NormalScale, the Mapping node
                        (Offset / Rotation / Scale) -> KHR_texture_transform
                        per texture slot -> UvTransforms, Emission -> Emissive +
                        EmissiveTexture (sRGB), Emission Strength -> EmissiveStrength
                        (KHR_emissive_strength). The metallic-roughness texture packs
                        occlusion in r, roughness in g, metallic in b exactly as the
                        exporter writes it.
        - The deferred pipeline renders AlphaModeMask through the alpha tested
                        G-buffer variants with the material's cutoff; AlphaModeBlend
                        renders through the forward alpha pass after the deferred
                        lights (blended into the HDR target, sorted back to front).
        - Emissive and EmissiveStrength ride with EmissiveTexture into the
                        mesh: the G-buffer emission channel carries the glTF
                        emissive formula (factor * texture * strength) and the
                        lighting pass adds it after the lights, so a lamp mesh
                        with a colored Emission renders its authored color.
        - The dedup key hashes the whole record (factors, flags and texture
                        handles) through the Hash module; a hash collision costs a
                        second record, never a wrong material (the record comparison
                        catches it).
        - Factors keep their glTF ranges (0..1 for metallic / roughness,
                        0..1 alpha, colors linear 0..1); the renderer clamps at mesh
                        creation like it always did.

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Materials\Materials.c), built as
                        the static Kernel.lib.
*/


#include "../Textures/Textures.h"

// The generational material handle (the module record, not a GPU object:
// the mesh creation reads the record into RendererMeshParams).
typedef U64 MaterialHandle;

#define MATERIAL_INVALID 0

// Blender's Blend Mode (the glTF alpha mode the exporter writes).
typedef enum MaterialAlphaMode
{
        MaterialAlphaModeOpaque = 0, // Blender "Opaque"
        MaterialAlphaModeMask = 1, // Blender "Alpha Clip" and "Alpha Hashed"
        MaterialAlphaModeBlend = 2 // Blender "Alpha Blend" (rendered as a cutout until the forward pass lands)
} MaterialAlphaMode;

typedef struct MaterialsParams
{
        STR Name; // optional, copied into memory reports ("materials" when NULL)
} MaterialsParams;

/* Create the module's internal gp allocator and containers. Returns false
* when the memory module is not initialized or an allocation fails. Calling
* it again while initialized returns true without touching the state. */
Bool Materials_Initialize(const MaterialsParams* Params);

/* Release every live record, then the module allocations. Safe to call
* twice. */
void Materials_Shutdown();

Bool Materials_IsInitialized();

// The material record: Blender's Principled BSDF slots plus the texture
// bindings (all optional, TEXTURE_INVALID when the slot is unused).
typedef struct MaterialParams
{
        TextureHandle BaseColorTexture; // Base Color image (sRGB)
        TextureHandle NormalTexture; // Normal Map image (Non-Color)
        TextureHandle MetallicRoughnessTexture; // the exporter's packed occlusion / roughness / metallic image (Non-Color)
        TextureHandle EmissiveTexture; // Emission image (sRGB)
        F32 BaseColor[4]; // Base Color * Alpha, linear
        F32 Metallic; // Metallic
        F32 Roughness; // Roughness
        F32 NormalScale; // Normal Map Strength
        F32 Emissive[3]; // Emission color, linear
        F32 EmissiveStrength; // Emission Strength
        MaterialAlphaMode AlphaMode; // Blend Mode
        F32 AlphaCutoff; // Clip Threshold (0.5 when left at zero)
        F32 UvTransforms[4][8]; // the Mapping node's KHR_texture_transform per texture slot: two vec4s each, (a, b, offset.x, 0) and (c, d, offset.y, 0), uv' = R * S * uv + offset; all zero -> identity (the renderer maps it back)
        Bool DoubleSided; // Backface Culling off (Blender's default)
        STR Name; // optional, copied into the record (truncated at 63 chars)
} MaterialParams;

/* Create (or share) the material record: dedups against the parameter
* content, so identical records return the same handle with a new reference.
* Returns MATERIAL_INVALID before initialization, for a NULL Params, or when
* the record cannot be allocated. */
MaterialHandle Materials_Create(const MaterialParams* Params);

/* Take another reference of the material (MATERIAL_INVALID for an unknown
* or stale handle). */
MaterialHandle Materials_Retain(MaterialHandle Material);

/* Drop a reference; the last one releases the record. NULL-safe for every
* invalid handle. */
void Materials_Release(MaterialHandle Material);

/* The read-only record of the material (NULL for an unknown or stale
* handle). The pointer stays valid while the material lives; do not edit
* through it (the dedup key would go stale) - create a new material. */
const MaterialParams* Materials_Get(MaterialHandle Material);

/* Live material records and references (0 before initialization). */
typedef struct MaterialsStats
{
        U32 MaterialCount; // deduped records alive
        U32 ReferenceCount; // outstanding references (>= MaterialCount)
} MaterialsStats;

void Materials_GetStats(MaterialsStats* Out);
