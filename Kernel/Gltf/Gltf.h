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
                        create scenes at load time. Gltf_LoadAsync never blocks
                        the pool: a worker parses and pre-scans, then the image
                        decodes and uploads stream in small chained batches
                        over the jobs pool (at most a handful of decode buffers
                        alive at once, whatever the scene's image count), the
                        GPU objects are created on the main thread in the
                        batch completions (the renderer is main thread only),
                        and the last completion runs the assembly, which then
                        runs the caller's Complete callback.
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
                        skipped texture (the material renders with its factors,
                        and a failed metallic-roughness texture also drops the
                        metallic factor to 0, because the exporter writes 1.0
                        factors next to a connected texture - a fully metallic
                        surface must not be the failure look; the failures count
                        in GltfSceneStats.FailedTextureCount).

        Notes
        ================================================================================
        - Geometry: one GltfMeshInstance per glTF mesh primitive (a multi
                        primitive mesh node yields several instances sharing the node
                        transform). Triangles only; points, lines, strips and fans
                        are skipped and counted in the stats, like primitives with
                        Draco compression. Vertices become the renderer's 48 byte
                        layout (Position, Normal, Uv, Color); a primitive without
                        normals gets flat normals computed (the glTF spec's
                        fallback), one without texture coordinates gets zeros, one
                        without indices gets a generated sequential index buffer,
                        and the COLOR_0 vertex color (Blender's color attribute:
                        vertex painting, a Color Attribute node, or a Mix over it)
                        multiplies into the base color - white (1,1,1,1) when the
                        primitive carries none, so meshes without it render
                        exactly as before.
        - Materials: the exporter's metallic-roughness output fills the
                        MaterialParams record (see Materials.h for the Blender field
                        mapping). KHR_emissive_strength is honored: the emission
                        (factor, texture and strength) rides the G-buffer's HDR
                        emission channel and the lighting pass adds it after the
                        lights, so a colored lamp mesh glows its color;
                        KHR_materials_pbrSpecularGlossiness converts approximately
                        (metallic 0, roughness 1 - glossiness); the other
                        KHR material extensions (clearcoat, transmission, volume,
                        sheen, ior, iridescence, anisotropy, dispersion) are not
                        applied by the current deferred pipeline and are dropped.
                        Alpha blend materials render through the forward alpha
                        pass after the deferred lights (sorted back to front,
                        blended into the HDR target).
                        Blender shading graph: glTF has no Mix node, so only the
                        configurations Blender's exporter can express survive the
                        export and all of those load here - a constant color mix
                        baked into the base color factor, a Mix node with Factor 1
                        using Color2 (B) as the tint factor over a texture (the
                        documented exporter pattern: baseColorFactor multiplies
                        baseColorTexture), Math multiply nodes as scalar factors,
                        and color attributes as COLOR_0 vertex colors (multiplied
                        in, above). A Mix between a texture and a color at an
                        intermediate factor is not representable in glTF: bake it
                        to an image in Blender (Cycles bake) or use Factor 1.
        - Textures: images load from buffer views (embedded and .glb), from
                        files next to the .gltf and from data: URIs, decode through
                        the Textures module (content addressed, so the same image in
                        many materials uploads once) and publish on the renderer
                        with mipmaps. Every (color space role, sampler) pair a
                        material view uses on an image uploads once in the
                        streaming batches, so the decode buffers alive at once
                        stay bounded by the batch size and the same pixels with
                        another sampler or role upload as their own texture. The
                        base color and emission images decode sRGB, the normal
                        and metallic-roughness images stay Non-Color, exactly
                        like the exporter's color space tags. The Mapping node
                        (KHR_texture_transform: Offset / Rotation / Scale, per
                        texture slot) rides the material records into the
                        per-slot uv matrices the shaders apply.
        - Scenes and nodes: the file's default scene loads unless SceneIndex
                        picks another. Node transforms bake into the instances (world
                        matrices, column major, translation in elements 12..14 - the
                        engine's layout). Skins and animations load as the bind pose
                        (the weights and joints are not evaluated); morph targets
                        are ignored.
        - Logic: a mesh node carries the game logic tag of the scene system
                        (Kernel\Scenes): the extras "logic" string (a Blender custom
                        property exported as extras) or a node name with the
                        "Logic_" / "Logic." prefix. The companion extras "scene"
                        string rides along in the instance (the target of the
                        built-in LoadScene action). Empties carry no geometry, so
                        the tag belongs on the visible mesh object itself.
        - Cameras: the first perspective camera node of the scene (file order)
                        loads as the scene camera - the Blender camera as authored:
                        its world transform becomes position and view direction
                        (glTF cameras look down -Z, +Y up), yfov the field of view,
                        znear / zfar the clip planes (0.1 / 1000 when the file gives
                        none). Orthographic cameras are skipped.
        - Lights: KHR_lights_punctual loads point and spot lights into the
                        scene's light array (a spot renders as a point: the pipeline
                        has no cone yet) and the first directional light becomes
                        the sun (direction from the node transform, color scaled
                        by the intensity). The glTF range maps to the light radius
                        (100 when the file gives none); overflows past
                        RENDERER_MAX_LIGHTS are dropped like the renderer does.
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

// The logic name and its LoadScene target copied into an instance (NUL included).
#define GLTF_LOGIC_CHARS 64
#define GLTF_LOGIC_SCENE_CHARS 128

// The engine draw unit: one glTF mesh primitive with its node's world
// transform, its material and the Blender object name of the node.
typedef struct GltfMeshInstance
{
        C8 Name[64]; // the Blender object name (truncated at 63 chars, "" when the node had none)
        U64 NameHash; // Hash_String64 of the full name (find by name, the hash never truncates)
        RendererMeshHandle Mesh; // the renderer mesh of the primitive
        MaterialHandle Material; // the material record of the primitive (MATERIAL_INVALID when it had none)
        F32 Transform[16]; // the node's world transform, column major, +Y up as authored
        C8 Logic[GLTF_LOGIC_CHARS]; // the logic tag of the node ("" when it has none), see the Notes
        U64 LogicHash; // Hash_String64 of the logic tag (0 when it has none)
        C8 Scene[GLTF_LOGIC_SCENE_CHARS]; // the extras "scene" string ("" when absent): the LoadScene target
        F32 BoundsMin[3]; // the world space bounds of the primitive's transformed vertices
        F32 BoundsMax[3];
} GltfMeshInstance;

typedef struct GltfSceneStats
{
        U32 MeshInstanceCount; // instances (one per loaded mesh primitive)
        U32 VertexCount; // vertices across every instance
        U32 IndexCount; // indices across every instance
        U32 TextureCount; // textures referenced by the scene's materials
        U32 FailedTextureCount; // referenced images that failed to read or decode (those material slots render with the factors)
        U32 MaterialCount; // deduped material records of the scene
        U32 SkippedPrimitiveCount; // primitives skipped (non-triangles, Draco, bad data)
        U64 StreamedTextureBytes; // estimated device bytes of the created textures (RGBA8 plus mips, after the streaming downscale)
} GltfSceneStats;

typedef struct GltfParams
{
        STR Name; // optional, copied into memory reports ("gltf" when NULL)
        ISize LargeArenaSize; // optional, the gp buddy arena of the load buffers (source files, geometry), 0 -> 1 GiB, (ISize)-1 disables the large path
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

/* The scene's Blender camera (the first perspective camera node, file order;
 * see the Notes). Returns false when the scene has none or the handle is
 * unknown or stale. */
Bool GltfScene_GetCamera(GltfSceneHandle Scene, RendererCamera* Out);

/* The scene's directional light (the first one, file order): the direction it
 * travels and its color scaled by the intensity. Returns false when the scene
 * has no directional light or the handle is unknown or stale. */
Bool GltfScene_GetSun(GltfSceneHandle Scene, F32 Direction[3], F32 Color[3]);

/* The scene's point and spot lights (spots approximate as points). The buffer
 * stays valid while the scene lives; NULL and a zero count for an unknown or
 * stale handle or a scene without lights. */
const RendererLight* GltfScene_GetLights(GltfSceneHandle Scene, U32* OutCount);

/* Live scenes and pending asynchronous loads (0 before initialization). */
typedef struct GltfStats
{
        U32 SceneCount;
        U32 PendingLoadCount;
} GltfStats;

void Gltf_GetStats(GltfStats* Out);
