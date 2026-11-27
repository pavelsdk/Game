#pragma once

/*
        Central Map Module - map format, loading and resource map management

        Rules
        ================================================================================
        - Call Memory_Initialize() first, then Map_Initialize(), from the main
                        thread. Map_Initialize() only needs the memory module; loading also
                        needs FileSystem_Initialize() (and Renderer_Initialize() plus
                        Shaders_Initialize() for the mesh upload of Map_Load /
                        MapJob_Finalize), and Map_LoadAsync additionally needs
                        Threading_Initialize(). Map_Shutdown() before the FileSystem,
                        Threading, Renderer and Memory shutdown.
        - The whole module is main thread only (like the renderer and the window
                        module): create and destroy maps, builders, trackers and jobs from
                        the thread that initialized it. MapJob_IsComplete is the one
                        exception and may be polled from any thread.
        - Every map, builder, tracker and job must be released before
                        Map_Shutdown() (survivors surface in the memory module's shutdown
                        report). Every Map must be destroyed before Renderer_Shutdown(),
                        because it owns RendererMesh handles.
        - A map file is validated whole before any of it is used: a corrupt or
                        truncated .pmap fails the load (Map_GetLastError carries the
                        reason), never a crash or a half-loaded map.
        - Triggers carry no behavior. The engine only reports overlap (queries,
                        the trigger tracker); changing maps and every other effect lives in
                        game logic - call Map_LoadAsync / Map_Load from the callback.
        - Jobs are one-shot: MapJob_Finalize and MapJob_Discard consume the job
                        object; using it again is undefined (same rule as a double free).
        - Failures never crash the process: functions return NULL / false / 0.
                        The module is silent; the reason of the last failure is available
                        from Map_GetLastError().

        Notes
        ================================================================================
        - Format (.pmap): one little-endian binary image, magic "PMAP",
                        MAP_FORMAT_VERSION. A fixed header carries the table counts and
                        the absolute byte offsets of eight tables (strings, materials,
                        meshes, entities, lights, triggers, spawns, properties) followed
                        by the vertex/index blob region. Strings are shared, NUL-terminated
                        in memory; every other table references them by index. Vertex
                        blobs are 16-byte aligned in the file, so the loader points the
                        renderer straight at the mapped file image.
        - The module gp is created with a 1 GiB large-object arena: the load path
                        and the builder allocate whole map images, which the default
                        64 MiB gp arenas cannot serve.
        - Materials are shared the Source way: a map has few materials and
                        many meshes, so the material parameters live in their own
                        table and every mesh references one by index. One renderer
                        mesh maps to exactly one map material. A material carries
                        three optional texture paths (diffuse, normal, packed
                        roughness-metallic); the finalize streams them (or, with
                        the streaming system inactive, decodes them synchronously
                        with stb_image, deduplicated by path and format role
                        across the whole map) into renderer textures the meshes
                        bind: the textured G-buffer variant samples them with the
                        flat factors on top, missing slots shade by factor alone.
                        A texture file that is missing or fails to decode fails
                        the load with the path in the error. The Alpha field is
                        the discard cutoff of the alpha tested materials.
        - Entities and triggers carry key/value properties (Source style):
                        the engine stores and reports them, the game logic interprets
                        them. Triggers additionally keep the Data shortcut string for
                        the common single-payload case ("maps/level02.pmap|start").
        - Entity classes (Kernel\Map\Entities, see MapEntities.h): a modular
                        registry of Source style entity templates. Map_Initialize
                        registers the engine built-ins (point / spot / environment
                        lights, skybox, player start, visibility control), game code
                        registers its own and JSON template files add more. Map
                        entities that carry a "classname" property become runtime
                        instances of that class at load: light classes add dynamic
                        lights, func_visibility hides render groups, the rest stays
                        data for the game. The engine built-in materials
                        (Map_FindBuiltInMaterial, e.g. "engine/nodraw" - the Source
                        NODRAW: solid for queries and ray casts, never rendered)
                        cover the untextured fallback look.
        - The async pipeline: the worker thread reads the file, validates it and
                        builds the BVH (it touches only the memory, threading and file
                        system modules, all documented thread safe). MapJob_Finalize
                        then uploads the material textures and the meshes on the
                        main thread (RendererTexture_Create and RendererMesh_Create
                        block per resource) and releases the file image. Map_Load is
                        the same pipeline run inline.
        - Entity world bounds are exact: computed at load by transforming every
                        vertex of the entity's mesh. The BVH is a median-split binary tree
                        over those bounds and is rebuilt at load time; queries are the box
                        overlap, the camera frustum cull (Map_DrawFrustum) and a ray cast
                        against entity bounds.
        - Map_DrawFrustum derives the aspect ratio from the output's current
                        render resolution (RendererOutput_GetStats) and falls back to
                        drawing everything when it cannot.
        - The trigger tracker keeps the overlap bitset of one moving volume and
                        fires Enter/Leave edges for map triggers; one tracker per mover
                        (player, vehicle, ...). Stateless queries are available for
                        anything else.
        - MapBuilder authors maps in memory (the future editor's backend) and
                        MapBuilder_Save writes the .pmap through one whole-file write.

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Map\Map*.c); include Map.h and link
                        Kernel.lib / import Kernel.dll.
*/

#include "../Utils/Types.h"

#include "../Memory/Memory.h"
#include "../Threading/Threading.h"
#include "../FileSystem/FileSystem.h"
#include "../Renderer/Renderer.h"

// File extension and magic of the map format ("PMAP" in file byte order).
#define MAP_EXTENSION ".pmap"
#define MAP_FORMAT_MAGIC 0x50414D50u

// Version of the on-disk layout this build reads and writes.
#define MAP_FORMAT_VERSION 3u

// Longest path (or string) the module copies into its own storage.
#define MAP_MAX_STRING 264

/* Large-object arena of the module gp: the load path and the builder hold
* whole map images (the .pmap file image, the builder mesh copies, the
* serialized save buffer), which the default 64 MiB gp arena cannot serve. */
#define MAP_GP_LARGE_ARENA_BYTES ((ISize)1024 * 1024 * 1024)

/* Engine material flags, stored beside the ShaderFlag* bits in the Flags
* field of a material (the renderer masks Flags down to the shader bits it
* supports, so the high bits never reach a pipeline). Meshes of a nodraw
* material render nothing but stay solid for the queries and the ray cast. */
#define MAP_MATERIAL_FLAG_NODRAW (1u << 31)

/* Well-known property keys the engine itself reads (Source convention:
* lowercase keys, compared case-sensitively). Game properties may use any
* other key freely. */
#define MAP_KEY_CLASSNAME "classname" // entity class of the load pass
#define MAP_KEY_GROUP "group" // render group of Map_SetGroupVisible

// Sentinels of the entity class system (see Entities/MapEntities.h).
#define MAP_ENTITY_NO_ENTITY 0xFFFFFFFFu // runtime-created instance
#define MAP_ENTITY_NO_LIGHT 0xFFFFFFFFu // returned by a failed Map_AddLight

typedef struct MapParams
{
        STR Name; // optional, copied into memory reports ("map" when NULL)
} MapParams;

/* Create the module's internal gp allocator. Returns false when the memory
* module is not initialized or the allocator cannot be created. Calling it
* again while initialized returns true without touching the state. */
Bool Map_Initialize(const MapParams* Params);

/* Destroy the internal allocator (every map, builder, tracker and job must be
* released by now; survivors surface in the memory module's shutdown report).
* Safe to call twice. */
void Map_Shutdown();

Bool Map_IsInitialized();

/* Human readable reason of the last failed load, save or query setup. Empty
* after a successful call; valid for the process lifetime. Async failures are
* reported through the path that consumed the job. */
const C8* Map_GetLastError();

// Runtime types (mirrors of the on-disk tables)

typedef struct Map Map;
typedef struct MapJob MapJob;
typedef struct MapBuilder MapBuilder;
typedef struct MapTriggerTracker MapTriggerTracker;

// One material of the map. Meshes share materials by index the Source way:
// few materials, many meshes. The values map one to one onto the renderer
// mesh params; the texture paths are carried for the future texture system
// (the renderer ignores them until it can sample).
typedef struct MapMaterialDefinition
{
        STR Name; // optional, copied
        F32 BaseColor[3]; // linear albedo, default white when all zero
        F32 Roughness; // 0..1, clamped by the renderer
        F32 Metallic; // 0..1, clamped by the renderer
        F32 Alpha; // alpha cutoff of the alpha tested variant (discard below it, the glTF alphaCutoff)
        ShaderFlags Flags; // ShaderFlag* bits plus MAP_MATERIAL_FLAG_* bits
        STR Diffuse; // optional texture path, copied, "" when NULL
        STR Normal; // optional normal map path, copied, "" when NULL
        STR RoughnessMetallic; // optional packed roughness/metallic path, copied
} MapMaterialDefinition;

// One authored mesh of the map (vertex/index data); the look is shared
// through the material table, the geometry is not.
typedef struct MapMeshDefinition
{
        STR Name; // optional, copied
        U32 Material; // index of a previously added material
        const RendererVertex* Vertices; // required, VertexCount entries
        U32 VertexCount; // required, > 0
        const U32* Indices; // required, IndexCount entries
        U32 IndexCount; // required, > 0
} MapMeshDefinition;

// One key/value pair of an entity or trigger. The engine stores and reports
// pairs verbatim; every interpretation lives in game logic.
typedef struct MapPropertyDefinition
{
        STR Key; // required, copied
        STR Value; // optional, copied, "" when NULL
} MapPropertyDefinition;

// One placed mesh instance. Transform is column-major 4x4.
typedef struct MapEntityDefinition
{
        STR Name; // optional, copied
        U32 Mesh; // index of a previously added mesh
        F32 Transform[16]; // column major, world space
        const MapPropertyDefinition* Properties; // optional, PropertyCount entries, copied
        U32 PropertyCount;
} MapEntityDefinition;

// One placed trigger volume. Data is the shortcut payload of the common case
// (e.g. "maps/level02.pmap|EntranceA"); Properties carry everything else.
typedef struct MapTriggerDefinition
{
        STR Name; // optional, copied
        STR Data; // optional, copied, "" when NULL
        F32 Min[3]; // world bounds
        F32 Max[3];
        const MapPropertyDefinition* Properties; // optional, PropertyCount entries, copied
        U32 PropertyCount;
} MapTriggerDefinition;

// One named spawn point.
typedef struct MapSpawnDefinition
{
        STR Name; // optional, copied
        F32 Position[3];
        F32 Yaw; // radians around the world up axis
} MapSpawnDefinition;

// Material as the engine sees it after a load.
typedef struct MapMaterialInfo
{
        STR Name; // engine string, valid until Map_Destroy
        F32 BaseColor[3]; // linear albedo
        F32 Roughness; // 0..1
        F32 Metallic; // 0..1
        F32 Alpha; // 0..1, the alpha cutoff of the alpha tested variant
        ShaderFlags Flags; // ShaderFlag* plus MAP_MATERIAL_FLAG_* bits
        Bool NoDraw; // MAP_MATERIAL_FLAG_NODRAW: never rendered, still solid
        STR Diffuse; // texture path, "" when absent
        STR Normal; // texture path, "" when absent
        STR RoughnessMetallic; // texture path, "" when absent
        RendererTexture* DiffuseTexture; // uploaded texture, NULL when absent or before the finalize
        RendererTexture* NormalTexture;
        RendererTexture* RoughnessMetallicTexture;
} MapMaterialInfo;

// Entity as the engine sees it after a load.
typedef struct MapEntityInfo
{
        U32 Mesh; // mesh index, Map_GetMeshHandle accepts it
        STR Name; // engine string, valid until Map_Destroy
        F32 Transform[16]; // column major, world space
        F32 Min[3]; // exact world bounds of the transformed mesh
        F32 Max[3];
} MapEntityInfo;

// Trigger as the engine sees it after a load.
typedef struct MapTriggerInfo
{
        STR Name; // engine string, valid until Map_Destroy
        STR Data; // game-defined payload, "" when absent
        F32 Min[3]; // world bounds
        F32 Max[3];
} MapTriggerInfo;

// Spawn point as the engine sees it after a load.
typedef struct MapSpawnInfo
{
        STR Name; // engine string, valid until Map_Destroy
        F32 Position[3];
        F32 Yaw;
} MapSpawnInfo;

// Closest entity bounds hit of Map_Raycast.
typedef struct MapRaycastHit
{
        U32 Entity; // entity index
        F32 Distance; // distance along the ray, in [0, MaxDistance]
        F32 Point[3]; // entry point on the entity bounds
} MapRaycastHit;

// Loading

/* Load Path synchronously: read, validate, build the BVH and upload every
* mesh, all on the calling (main) thread. Returns NULL on any failure (the
* reason lands in Map_GetLastError). */
Map* Map_Load(STR Path);

/* Start loading Path on a worker thread (read, validate, BVH). The job runs
* whether or not it is polled; finalize or discard it eventually. Returns NULL
* before initialization or when the thread cannot be started. */
MapJob* Map_LoadAsync(STR Path);

/* True once the worker finished (successfully or not); safe from any thread. */
Bool MapJob_IsComplete(const MapJob* Job);

/* Consume the job and finish the load on the main thread: wait for the
* worker, upload the meshes and release the file image. Returns the map, or
* NULL when the load failed (the worker's reason lands in Map_GetLastError). */
Map* MapJob_Finalize(MapJob* Job);

/* Consume the job without finishing it: wait for the worker and drop the
* parsed map. NULL-safe. */
void MapJob_Discard(MapJob* Job);

// Map instance

/* Destroy the map: the renderer meshes, the BVH and every table. NULL-safe;
* must happen before Renderer_Shutdown. */
void Map_Destroy(Map* MapData);

STR Map_GetPath(const Map* MapData); // path it was loaded from
void Map_GetBounds(const Map* MapData, F32 Min[3], F32 Max[3]); // union of all entity bounds

U32 Map_GetMaterialCount(const Map* MapData);
Bool Map_GetMaterial(const Map* MapData, U32 Index, MapMaterialInfo* Out);
Bool Map_FindMaterial(const Map* MapData, STR Name, MapMaterialInfo* Out); // first name match

U32 Map_GetMeshCount(const Map* MapData);
STR Map_GetMeshName(const Map* MapData, U32 Mesh); // NULL when out of range
RendererMesh* Map_GetMeshHandle(const Map* MapData, U32 Mesh); // NULL before finalize or out of range

/* Material index of one mesh (many meshes share a material the Source way);
 * the link the material editor needs to apply live edits to the renderer
 * meshes of a loaded world. Returns false for a NULL map or a bad index. */
Bool Map_GetMeshMaterial(const Map* MapData, U32 Mesh, U32* Out);

U32 Map_GetEntityCount(const Map* MapData);
Bool Map_GetEntity(const Map* MapData, U32 Index, MapEntityInfo* Out);

/* Key/value pairs of one entity (count first, then indexed access and the
* name lookup). Key and Value receive engine strings valid until
* Map_Destroy; the functions return false for a bad index or a missing key. */
U32 Map_GetEntityPropertyCount(const Map* MapData, U32 Entity);
Bool Map_GetEntityProperty(const Map* MapData, U32 Entity, U32 Property, STR* Key, STR* Value);
Bool Map_FindEntityProperty(const Map* MapData, U32 Entity, STR Key, STR* Value); // first key match

U32 Map_GetLightCount(const Map* MapData); // static plus dynamic lights
Bool Map_GetLight(const Map* MapData, U32 Index, RendererLight* Out);

// Dynamic lights (entity instances and game code add them at runtime)

/* Append one light to the map's dynamic lights. Returns its dynamic index
* (valid until a remove swaps another light into it) or MAP_ENTITY_NO_LIGHT
* on a bad input. */
U32 Map_AddLight(Map* MapData, const RendererLight* Light);

/* Remove one dynamic light (swap remove; the owning entity instance, if
* any, keeps tracking). Indices of later dynamic lights shift down. */
Bool Map_RemoveLight(Map* MapData, U32 DynamicIndex);

U32 Map_GetStaticLightCount(const Map* MapData); // lights of the file only

/* Copy the static plus dynamic lights into Out (at most Cap; NULL / 0 only
* counts) and return the total. Feed the result into
* RendererOutput_BeginFrame. */
U32 Map_CollectLights(const Map* MapData, RendererLight* Out, U32 Cap);

// Render groups (entities with a "group" property)

/* Show or hide every map entity of the group (created when unknown).
* Map_Draw and Map_DrawFrustum skip hidden groups; queries and ray casts do
* not. Returns false for a NULL map or an empty group name. */
Bool Map_SetGroupVisible(Map* MapData, STR Group, Bool Visible);

/* Visibility of one group; unknown groups and NULL map read as visible. */
Bool Map_GetGroupVisible(const Map* MapData, STR Group);

/* The "group" property of one map entity, false when it has none. */
Bool Map_GetEntityGroup(const Map* MapData, U32 Entity, STR* Group);

// Engine built-in materials

/* Count, indexed access and name lookup of the engine material table
* ("engine/nodraw", "engine/sky", the engine/dev set, "engine/metal"); feed a
* definition into MapBuilder_AddMaterial. Meshes using the nodraw material
* never render but stay solid for the queries and the ray cast. */
U32 Map_GetBuiltInMaterialCount();
Bool Map_GetBuiltInMaterial(U32 Index, MapMaterialDefinition* Out);
Bool Map_FindBuiltInMaterial(STR Name, MapMaterialDefinition* Out);

U32 Map_GetTriggerCount(const Map* MapData);
Bool Map_GetTrigger(const Map* MapData, U32 Index, MapTriggerInfo* Out);
Bool Map_FindTrigger(const Map* MapData, STR Name, MapTriggerInfo* Out); // first name match

/* Key/value pairs of one trigger, same contract as the entity versions. */
U32 Map_GetTriggerPropertyCount(const Map* MapData, U32 Trigger);
Bool Map_GetTriggerProperty(const Map* MapData, U32 Trigger, U32 Property, STR* Key, STR* Value);
Bool Map_FindTriggerProperty(const Map* MapData, U32 Trigger, STR Key, STR* Value); // first key match

U32 Map_GetSpawnCount(const Map* MapData);
Bool Map_GetSpawn(const Map* MapData, U32 Index, MapSpawnInfo* Out);
Bool Map_FindSpawn(const Map* MapData, STR Name, MapSpawnInfo* Out); // first name match

// Drawing

/* Submit every entity of the map to the output's current frame (between its
* BeginFrame and EndFrame). */
void Map_Draw(const Map* MapData, RendererOutput* Output);

/* Same, but entities whose bounds fall outside the camera frustum are culled
* through the map's BVH before they reach the draw list. */
void Map_DrawFrustum(const Map* MapData, RendererOutput* Output, const RendererCamera* Camera);

// Queries

/* Entity indices whose bounds overlap the query box. Returns the total number
* of matches; at most Cap of them are written to OutEntities (NULL / 0 allowed
* to just count). */
U32 Map_QueryEntitiesBox(const Map* MapData, const F32 Min[3], const F32 Max[3], U32* OutEntities, U32 Cap);

/* Trigger indices whose bounds overlap the query box (triggers are few, the
* scan is linear). Same fill rule as Map_QueryEntitiesBox. */
U32 Map_QueryTriggersBox(const Map* MapData, const F32 Min[3], const F32 Max[3], U32* OutTriggers, U32 Cap);

/* Cast a ray against the entity bounds and report the closest hit. Direction
* does not need to be normalized (distance is in world units either way).
* Returns false when nothing lies inside MaxDistance. */
Bool Map_Raycast(const Map* MapData, const F32 Origin[3], const F32 Direction[3], F32 MaxDistance, MapRaycastHit* Out);

// Trigger tracking (enter / leave edges of one moving volume)

/* Fired for every trigger the tracked volume entered (Entered true) or left
* (Entered false). Map is the map passed to MapTriggerTracker_Update. */
typedef void (*MapTriggerEventFn)(void* UserData, Map* MapData, U32 TriggerIndex, Bool Entered);

/* Create a tracker for one moving volume (the player, a vehicle, ...). One
* tracker tracks one volume against one map at a time. */
MapTriggerTracker* MapTriggerTracker_Create();

void MapTriggerTracker_Destroy(MapTriggerTracker* Tracker);

/* Forget the current overlap state; the next Update reports only new enters. */
void MapTriggerTracker_Reset(MapTriggerTracker* Tracker);

/* Overlap every trigger of MapData with the box [Min, Max] and fire EventFn
* for each edge against the previous update (a map change between updates
* resets the state the same way MapTriggerTracker_Reset does). Returns false
* for NULL arguments (no events fire). */
Bool MapTriggerTracker_Update(MapTriggerTracker* Tracker, Map* MapData, const F32 Min[3], const F32 Max[3], MapTriggerEventFn EventFn, void* UserData);

// Map authoring (the editor backend)

MapBuilder* MapBuilder_Create();
void MapBuilder_Destroy(MapBuilder* Builder);

/* Preallocate the growing builder tables for the given counts (any may be
* 0 to leave that table alone): authoring a large map then appends without
* the copy of a growth reallocation. Returns false on an allocation
* failure (the builder stays usable). */
Bool MapBuilder_Reserve(MapBuilder* Builder, U32 Materials, U32 Meshes, U32 Entities, U32 Properties);

/* Append one material (meshes reference it by index). IndexOut (optional)
* receives the material index. */
Bool MapBuilder_AddMaterial(MapBuilder* Builder, const MapMaterialDefinition* Params, U32* IndexOut);

/* Append one mesh (the vertex and index data is copied). IndexOut (optional)
* receives the mesh index entities reference. */
Bool MapBuilder_AddMesh(MapBuilder* Builder, const MapMeshDefinition* Params, U32* IndexOut);
Bool MapBuilder_AddEntity(MapBuilder* Builder, const MapEntityDefinition* Params, U32* IndexOut);
Bool MapBuilder_AddLight(MapBuilder* Builder, const RendererLight* Light, U32* IndexOut);
Bool MapBuilder_AddTrigger(MapBuilder* Builder, const MapTriggerDefinition* Params, U32* IndexOut);
Bool MapBuilder_AddSpawn(MapBuilder* Builder, const MapSpawnDefinition* Params, U32* IndexOut);

/* Place one entity template the Source way (the editor backend): light
* classes compile into the light table, player start classes into the spawn
* table, every other class becomes a map entity carrying "classname" and the
* class defaults merged with Extra (Mesh is the geometry the class is placed
* on, ignored for the compiled categories). */
Bool MapBuilder_AddClassEntity(MapBuilder* Builder, STR ClassName, STR Name, const F32 Transform[16], U32 Mesh, const MapPropertyDefinition* Extra, U32 ExtraCount);

/* Write the map to Path as one whole .pmap file (truncates an existing one).
* Returns false on a bad builder state, an invalid entity reference or an I/O
* error. */
Bool MapBuilder_Save(const MapBuilder* Builder, STR Path);

/* Rewrite the material table of an existing .pmap: SourcePath is read whole,
* validated and written to DestinationPath with every other table and the
* whole vertex blob carried over byte for byte (the mesh table's blob offsets
* are rebased). Count must cover every material index the meshes reference,
* so at least as many as the source had; the definitions' names and texture
* paths append to the string table. The editor's material save: patch, then
* reload the world. Returns false for a missing or corrupt source, a short
* material list or an I/O error (the reason lands in Map_GetLastError). */
Bool Map_WriteMaterials(STR SourcePath, STR DestinationPath, const MapMaterialDefinition* Materials, U32 Count);
