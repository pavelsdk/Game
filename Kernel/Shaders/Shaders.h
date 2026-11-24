#pragma once

/*
        Central Shader Management Module

        Rules
        ================================================================================
        - Offline compiled, embedded SPIR-V only: nothing is compiled, loaded or
                        resolved at runtime. Kernel\Shaders\BuildShaders.bat (run as the
                        Kernel pre-build event) compiles Source\*.vert/frag/comp with glslc
                        for every variant declared in Shaders.json and generates
                        ShadersGenerated.h (ids, flags and counts, included below) and
                        ShadersGeneratedData.h (the binaries, included by Shaders.c only).
        - Call Shaders_Initialize() once at engine startup, from the main thread,
                        after Memory_Initialize(); Shaders_Shutdown() before Memory_Shutdown()
                        (any order relative to the other modules). Initialization allocates
                        nothing: it only validates the generated tables, so initializing
                        again after a shutdown is always safe.
        - Shaders are addressed by id (ShaderGBuffer, ..., manifest order) plus a
                        ShaderFlags bitfield (one bit per feature, ShaderFlag*). A variant
                        is one (shader, flags) combination compiled offline. Lookups mask
                        the flags with the flags the shader supports (unknown bits are
                        ignored) and fail when the masked combination has no compiled
                        variant, which means Shaders.json and the caller disagree.
        - After initialization every query is read-only and safe from any thread.

        Notes
        ================================================================================
        - The variant model follows the Creation Engine shader flags: a material
                        carries a small flag bitfield (like the NIF SLSF1/SLSF2 bits) and
                        the engine resolves (shader, flags) to one precompiled blob;
                        combinations that were never compiled simply do not exist, and
                        no runtime compilation ever happens.
        - ShadersGenerated.h / ShadersGeneratedData.h are committed: the build works
                        without the Vulkan SDK wherever the headers exist (see BuildShaders.bat).

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Shaders\Shaders.c); include Shaders.h
                        and link Kernel.lib / import Kernel.dll.
        - Shaders compile automatically: every Kernel build runs Kernel\Shaders\
                        BuildShaders.bat as a pre-build step. With glslc on the PATH (the
                        Vulkan SDK adds it) it regenerates the two headers when Shaders.json
                        or any source changed. Without glslc it keeps the generated headers
                        and fails only when none were ever generated; the build error then
                        says to install the SDK.
*/

#include "../Utils/Types.h"

// Feature bits a shader can be specialized with (one per manifest flag).
typedef U32 ShaderFlags;

// Pipeline stages a shader is built from.
enum
{
        ShaderStageVertex = 0,
        ShaderStageFragment = 1,
        ShaderStageCompute = 2,
        ShaderStageCount = 3
};

// One embedded SPIR-V binary.
typedef struct ShaderBinary
{
        const U32* Code;
        ISize Size; // bytes, always a multiple of 4
} ShaderBinary;

// Generated ids, flags and counts (ShadersGenerated.h, do not edit).
#include "ShadersGenerated.h"

// One compiled (shader, flags) variant.
typedef struct ShaderVariantInfo
{
        ShaderFlags Flags; // exact flags of this variant
        ShaderFlags Supported; // every flag the shader supports
        const ShaderBinary* Stages[ShaderStageCount]; // NULL where the shader has no such stage
} ShaderVariantInfo;

/* Validate the generated tables (shader ids, stage masks, SPIR-V magic, sort
 * order, variant limits). Allocates nothing; the module owns no state beyond
 * the initialized flag and the last error. Returns false on a corrupt table. */
Bool Shaders_Initialize();

/* Clear the initialized flag; lookups fail afterwards. Safe to call twice. */
void Shaders_Shutdown();

Bool Shaders_IsInitialized();

/* Human readable reason of the last failed Shaders_Initialize. Empty after a
 * successful initialization; valid for the process lifetime. */
const C8* Shaders_GetLastError();

// Queries (pure table reads; safe on any thread once initialized)

U32 Shaders_GetShaderCount();

/* Manifest name of the shader ("GBuffer", ...), NULL when out of range. */
STR Shaders_GetShaderName(U32 Shader);

/* Number of compiled variants of the shader, 0 when out of range. */
U32 Shaders_GetVariantCount(U32 Shader);

/* Variant at position [0, Shaders_GetVariantCount(Shader)), ascending flags
 * order. Returns false for a bad shader or index, or before initialization. */
Bool Shaders_GetVariantByIndex(U32 Shader, U32 Index, ShaderVariantInfo* Out);

/* Variant for a material's flags: the flags are masked with the flags the
 * shader supports (unknown bits are ignored), then the compiled variant of
 * that combination is returned. Returns false when that combination was never
 * compiled or before initialization. */
Bool Shaders_GetVariant(U32 Shader, ShaderFlags Flags, ShaderVariantInfo* Out);

/* Same lookup as Shaders_GetVariant but returns the variant position (for
 * pipeline array indexing) instead of the full record; (U32)-1 when the
 * combination was never compiled or before initialization. */
U32 Shaders_ResolveVariantIndex(U32 Shader, ShaderFlags Flags);
