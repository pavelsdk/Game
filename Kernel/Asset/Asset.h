#pragma once

/*
        Central Asset Module - high level asset management over the low level modules

        Rules
        ================================================================================
        - Call Memory_Initialize() first, then Asset_Initialize(), from the main
                        thread. Asset_Shutdown() before the FileSystem, Threading, Map
                        and Memory shutdown.
        - Asset_Initialize() only needs the memory module; loading additionally
                        needs FileSystem_Initialize() and Map_Initialize() (and
                        Renderer_Initialize() through Map_Load for the mesh upload);
                        Asset_LoadAsync additionally needs Threading_Initialize().
        - The whole module is main thread only (like the map module): load,
                        create and consume jobs from the thread that initialized it.
                        AssetJob_IsComplete is the one exception and may be polled
                        from any thread.
        - Every job must be consumed (AssetJob_Finalize or AssetJob_Discard)
                        before Asset_Shutdown; every returned Map must be destroyed
                        with Map_Destroy before Map_Shutdown and Renderer_Shutdown
                        (the map owns the renderer meshes).
        - Jobs are one-shot: Finalize and Discard consume the job object; using
                        it again is undefined (same rule as a double free).
        - Failures never crash the process: functions return NULL / false / 0.
                        The module is silent; the reason of the last failure is
                        available from Asset_GetLastError().

        Notes
        ================================================================================
        - The module is the one import and load door of the engine: it detects the
                        source format by extension, loads native engine assets
                        (.pmap maps, through Map_Load unchanged) and imports foreign
                        sources into the engine formats first. Version 1 imports
                        glTF 2.0 scenes: .gltf files with external .bin buffers
                        and image files, binary .glb containers (the JSON chunk
                        plus the embedded BIN buffer), data: uris (base64), images
                        embedded in buffer views (extracted to cache files beside
                        the engine map) and percent-encoded uris. Unknown
                        extensions are AssetFormatUnknown.
        - Imported sources are built once and cached as engine assets beside the
                        source: same directory, same base name, MAP_EXTENSION
                        ("NewSponza_Main_glTF_003.gltf" becomes
                        "NewSponza_Main_glTF_003.pmap"). Asset_GetCachePath reports
                        that path. A load reuses the cache whenever it exists;
                        delete the .pmap to reimport an edited source. The first
                        load of a heavy source is the import (read, convert, write),
                        every later load reads the engine format directly.
        - The import runs on one worker thread (Asset_LoadAsync) or the calling
                        thread (Asset_Load) and touches only the memory, file system
                        and map builder paths - the same allocation surfaces the
                        map module's own load worker uses. The mesh upload itself
                        stays on the main thread through Map_Load.
        - AssetJob_Finalize of an imported scene joins the import worker, then runs
                        the map module's own async load of the cached .pmap (parse
                        and BVH on the map worker, mesh upload on the main thread),
                        so AssetJob_IsComplete of an import only covers the import
                        step. Native .pmap loads start the map job at
                        Asset_LoadAsync instead.
        - The module gp is created with a 512 MiB large-object arena: imports hold
                        the JSON text, the parsed JSON tree, the binary buffers and
                        the converted primitive arrays, so the default 64 MiB gp
                        arena cannot serve real world scenes.
        - glTF maps onto the engine one to one: right handed Y-up meters pass
                        through unchanged (the engine world space), one map mesh
                        per primitive (glTF meshes can mix materials only across
                        primitives), one map entity per node instance - the node
                        hierarchy is flattened into world transforms and instanced
                        nodes stay instanced. A primitive without normals gets
                        smooth generated normals; missing texture coordinates
                        default to (0, 0).
        - Materials map onto the engine material table the Source way (shared by
                        mesh): baseColorFactor / metallicFactor / roughnessFactor
                        (KHR_materials_pbrSpecularGlossiness diffuse and glossiness
                        map onto the same fields as a fallback, its diffuseTexture
                        becomes the base color; the packed spec-gloss texture has
                        no packed roughness-metallic equivalent and is skipped),
                        alphaMode MASK becomes the alpha tested G-buffer variant
                        that discards below the alphaCutoff, alphaMode BLEND is
                        approximated by the same variant at the 0.5 cutoff (the
                        deferred pipeline has no per pixel blend; baseColorFactor's
                        alpha channel does not map). The base color, normal and
                        packed roughness / metallic texture paths of the glTF are
                        carried into the material table (baseColorTexture and
                        metallicRoughnessTexture live inside
                        pbrMetallicRoughness, where the importer looks them up);
                        the map module uploads them at load and the textured
                        G-buffer variant samples them with the flat factors on
                        top.
        - KHR_lights_punctual point lights (root extension array, placed by node)
                        become map lights; directional and spot lights, morph
                        targets, skins, animations, cameras and sparse accessors
                        are skipped or rejected with a message in the error
                        string. Everything the engine cannot represent is ignored
                        unless ignoring it would corrupt the scene.

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Asset\Asset*.c); include Asset.h and
                        link Kernel.lib / import Kernel.dll.
*/

#include "../Utils/Types.h"

#include "../Memory/Memory.h"
#include "../Threading/Threading.h"
#include "../FileSystem/FileSystem.h"
#include "../Map/Map.h"

// Longest path (or error line) the module copies into its own storage.
#define ASSET_MAX_STRING 264

// Source formats the module recognizes (by file extension).
enum
{
        AssetFormatUnknown = 0, // not an asset this build understands
        AssetFormatMap = 1, // native engine map, MAP_EXTENSION, loaded as is
        AssetFormatGltf = 2 // glTF 2.0 scene, imported into a cached engine map
};

typedef struct AssetParams
{
        STR Name; // optional, copied into memory reports ("asset" when NULL)
} AssetParams;

/* Create the module's internal gp allocator (a 512 MiB large-object arena, see
* Notes). Returns false when the memory module is not initialized or the
* allocator cannot be created. Calling it again while initialized returns true
* without touching the state. */
Bool Asset_Initialize(const AssetParams* Params);

/* Destroy the internal allocator (every job must be consumed by now;
* survivors surface in the memory module's shutdown report). Safe to call
* twice. */
void Asset_Shutdown();

Bool Asset_IsInitialized();

/* Human readable reason of the last failed load, import or job finalize. Empty
* after a successful call; valid for the process lifetime. */
const C8* Asset_GetLastError();

// Format detection and the engine-format path of a source

/* Source format of Path by extension (AssetFormatXXX above); the file itself
* is not touched. */
U32 Asset_GetFormat(STR Path);

/* Engine-format path of Path copied into Out: the path itself for native .pmap
* sources, the cached .pmap beside the source for imported formats. Returns
* false for a NULL path, an unknown format or when Out is too small. */
Bool Asset_GetCachePath(STR Path, C8* Out, U32 Cap);

// Loading

/* Load Path synchronously: native .pmap maps load through Map_Load, imported
* formats import into the cache first (when the cache does not exist yet) and
* load that. Returns NULL on any failure (the reason lands in
* Asset_GetLastError). */
Map* Asset_Load(STR Path);

/* Start loading Path on a worker thread (see Asset_Load). The job runs whether
* or not it is polled; finalize or discard it eventually. Returns NULL before
* initialization or when the thread cannot be started. */
typedef struct AssetJob AssetJob;

AssetJob* Asset_LoadAsync(STR Path);

/* True once the load is ready to finalize: for imported sources when the
* import worker finished, for native maps when the map module's worker
* finished; safe from any thread. */
Bool AssetJob_IsComplete(const AssetJob* Job);

/* Consume the job and finish the load: join the worker, import (async path)
* and run the map pipeline of the engine-format file. Returns the map, or
* NULL when the load failed (the reason lands in Asset_GetLastError). */
Map* AssetJob_Finalize(AssetJob* Job);

/* Consume the job without finishing it: join the worker and drop everything
* it produced. NULL-safe. */
void AssetJob_Discard(AssetJob* Job);
