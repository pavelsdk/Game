#pragma once

/*
        Central Gltf Module - the Blender-centric glTF 2.0 content pipeline:
        scenes, geometry, materials and textures straight from the glTF the
        Blender exporter writes, into renderer meshes, material records and
        shared textures

        Rules
        ================================================================================
        - Call Memory_Initialize(), FileSystem_Initialize(),
                        Renderer_Initialize(), Textures_Initialize(),
                        Materials_Initialize() and Jobs_Initialize() first, then
                        Gltf_Initialize(), from the main thread. Gltf_Shutdown() before
                        those modules shut down (a pending asynchronous load must have
                        completed by then: the completion runs through
                        Jobs_RunCompletions, so quiesce the loads before the shutdown
                        like the Client ladder does - the game loop drains every
                        completion before the ladder unwinds).
        - Gltf_Load runs everything on the calling (main) thread and blocks;
                        create scenes at load time. Gltf_LoadAsync never blocks the
                        pool: a worker parses and decodes, the image decodes fan out
                        over the jobs pool, and the GPU objects are created in a
                        completion on the main thread (the renderer is main thread
                        only), which then runs the caller's Complete callback.
        - A scene owns everything it created: renderer meshes, texture and
                        material references. GltfScene_Destroy releases all of it
                        (through the renderer's deferred delete, no device stall);
                        Gltf_Shutdown destroys every live scene the same way.
        - Blender compatibility is the contract: the exporter's glTF output
                        maps 1:1 onto the material records (see the mapping table in
                        Materials.h), the geometry keeps the glTF vertex data exactly
                        (position, normal, texture coordinates), the +Y up right
                        handed glTF coordinates and the meter units load as authored
                        (the exporter already converted Blender's +Z up), and the
                        node names (the Blender object names) travel with the
                        instances. Nothing re-scales, re-orients or re-names content.
        - Failures never crash the process: functions return NULL / false / 0
                        and the module is silent. A failed load produces an empty
                        scene or an invalid handle; a failed texture decodes to a
                        skipped texture (the material renders with its factors).

        Notes
        ================================================================================
        - Geometry: one GltfMeshInstance per glTF mesh primitive (a multi
                        primitive mesh node yields several instances sharing the node
                        transform). Triangles only; points, lines, strips and fans
                        are skipped and counted in the stats, like primitives with
                        Draco compression. Vertices become the renderer's 32 byte
                        layout (Position, Normal, Uv); a primitive without normals
                        gets flat normals computed (the glTF spec's fallback), one
                        without texture coordinates gets zeros, one without indices
                        gets a generated sequential index buffer.
        - Materials: the exporter's metallic-roughness output fills the
                        MaterialParams record (see Materials.h for the Blender field
                        mapping). KHR_emissive_strength is honored;
                        KHR_materials_pbrSpecularGlossiness converts approximately
                        (metallic 0, roughness 1 - glossiness); the other
                        KHR material extensions (clearcoat, transmission, volume,
                        sheen, ior, iridescence, anisotropy, dispersion) are not
                        applied by the current deferred pipeline and are dropped.
                        Alpha blend materials render as opaque until the forward
                        pass lands.
        - Textures: images load from buffer views (embedded and .glb), from
                        files next to the .gltf and from data: URIs, decode through
                        the Textures module (content addressed, so the same image in
                        many materials uploads once) and publish on the renderer
                        with mipmaps. The base color and emission images decode
                        sRGB, the normal and metallic-roughness images stay
                        Non-Color, exactly like the exporter's color space tags.
        - Scenes and nodes: the file's default scene loads unless SceneIndex
                        picks another. Node transforms bake into the instances (world
                        matrices, column major, translation in elements 12..14 - the
                        engine's layout). Skins and animations load as the bind pose
                        (the weights and joints are not evaluated); morph targets
                        are ignored.
        - The parse tree and the image bytes live in the module's gp with the
                        Assets tag, so a leak surfaces in the memory report. cgltf's
                        allocations route through the same gp through its memory
                        callbacks, and external buffers and images read through the
                        file system module (thread safe, so the worker can read).

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Gltf\Gltf.c), built as the
                        static Kernel.lib. The single cgltf translation unit
                        (CGLTF_IMPLEMENTATION) lives here; see ThirdParty\Cgltf.
*/


#include "../Renderer/Renderer.h"
#include "../Textures/Textures.h"
#include "../Materials/Materials.h"

// The generational scene handle: GLTF_SCENE_INVALID after a failed load; a
// stale handle is ignored by every function instead of referencing a freed
// scene.
typedef U64 GltfSceneHandle;

#define GLTF_SCENE_INVALID 0

// The default scene index of GltfLoadParams (the file's own default scene).
#define GLTF_SCENE_DEFAULT ((U32)-1)

// The engine draw unit: one glTF mesh primitive with its node's world
// transform, its material and the Blender object name of the node.
typedef struct GltfMeshInstance
{
        C8 Name[64]; // the Blender object name (truncated at 63 chars, "" when the node had none)
        U64 NameHash; // Hash_String64 of the full name (find by name, the hash never truncates)
        RendererMeshHandle Mesh; // the renderer mesh of the primitive
        MaterialHandle Material; // the material record of the primitive (MATERIAL_INVALID when it had none)
        F32 Transform[16]; // the node's world transform, column major, +Y up as authored
} GltfMeshInstance;

typedef struct GltfSceneStats
{
        U32 MeshInstanceCount; // instances (one per loaded mesh primitive)
        U32 VertexCount; // vertices across every instance
        U32 IndexCount; // indices across every instance
        U32 TextureCount; // textures referenced by the scene's materials
        U32 MaterialCount; // deduped material records of the scene
        U32 SkippedPrimitiveCount; // primitives skipped (non-triangles, Draco, bad data)
} GltfSceneStats;

typedef struct GltfParams
{
        STR Name; // optional, copied into memory reports ("gltf" when NULL)
} GltfParams;

/* Create the module's internal gp allocator and containers. Returns false
* when the memory module is not initialized or an allocation fails. Calling
* it again while initialized returns true without touching the state. */
Bool Gltf_Initialize(const GltfParams* Params);

/* Destroy every live scene (meshes, texture and material references), then
* the module allocations. Safe to call twice. */
void Gltf_Shutdown();

Bool Gltf_IsInitialized();

// Loading

/* Runs when an asynchronous load finished (on the main thread, inside
* Jobs_RunCompletions): the scene handle, or GLTF_SCENE_INVALID when the
* load failed after the job was accepted. */
typedef void (*GltfCompleteFn)(GltfSceneHandle Scene, void* UserData);

typedef struct GltfLoadParams
{
        STR Path; // required, the .gltf or .glb file (plain ANSI path)
        U32 SceneIndex; // GLTF_SCENE_DEFAULT or a 0-based scene index (out of range -> the default scene)
        Bool Mipmaps; // generate the mip chains of the scene textures
        GltfCompleteFn Complete; // optional, the asynchronous completion (main thread)
        void* UserData; // optional, handed to Complete
} GltfLoadParams;

/* Load synchronously on the calling (main) thread: parse, decode, create the
* GPU objects, return the scene handle. Returns GLTF_SCENE_INVALID before
* initialization or when anything failed (nothing leaks on a failure). */
GltfSceneHandle Gltf_Load(const GltfLoadParams* Params);

/* Load asynchronously over the jobs pool, never blocking it: the file read,
* the parse, the geometry decode and the image decodes run on workers, the
* GPU objects are created in a completion on the main thread (which then
* runs Params->Complete). Returns false before initialization, for a bad
* Params, or when the work cannot be queued (the callback never runs then);
* a load that fails later reports through the callback with an invalid
* handle. */
Bool Gltf_LoadAsync(const GltfLoadParams* Params);

// Scenes (main thread only)

/* Destroy the scene: every renderer mesh, every texture and material
* reference, then the record. A stale or unknown handle is ignored. */
void GltfScene_Destroy(GltfSceneHandle Scene);

/* The instances in file order (NULL before initialization or for an unknown
* or stale handle). The buffer stays valid while the scene lives. */
const GltfMeshInstance* GltfScene_GetInstances(GltfSceneHandle Scene);

/* Instance count (0 for an unknown or stale handle). */
U32 GltfScene_GetInstanceCount(GltfSceneHandle Scene);

/* Find the first instance of the given Blender object name (the exact
* string, hashed). Returns false when the scene has no such name. */
Bool GltfScene_FindByName(GltfSceneHandle Scene, STR Name, const GltfMeshInstance** Out);

/* The stats of the load (zeroed for an unknown or stale handle). */
void GltfScene_GetStats(GltfSceneHandle Scene, GltfSceneStats* Out);

/* Live scenes and pending asynchronous loads (0 before initialization). */
typedef struct GltfStats
{
        U32 SceneCount;
        U32 PendingLoadCount;
} GltfStats;

void Gltf_GetStats(GltfStats* Out);
