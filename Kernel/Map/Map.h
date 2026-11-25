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
                        the absolute byte offsets of six tables (strings, meshes, entities,
                        lights, triggers, spawns) followed by the vertex/index blob region.
                        Strings are shared, NUL-terminated in memory; meshes, entities,
                        lights and triggers reference them by index. Vertex blobs are
                        16-byte aligned in the file, so the loader points the renderer
                        straight at the mapped file image.
        - The async pipeline: the worker thread reads the file, validates it and
                        builds the BVH (it touches only the memory, threading and file
                        system modules, all documented thread safe). MapJob_Finalize then
                        uploads the meshes on the main thread (RendererMesh_Create blocks
                        per mesh) and releases the file image. Map_Load is the same
                        pipeline run inline.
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
#define MAP_FORMAT_VERSION 1u

// Longest path (or string) the module copies into its own storage.
#define MAP_MAX_STRING 264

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

// One authored mesh of the map (vertex/index data plus inline material).
typedef struct MapMeshDefinition
{
        STR Name; // optional, copied
        const RendererVertex* Vertices; // required, VertexCount entries
        U32 VertexCount; // required, > 0
        const U32* Indices; // required, IndexCount entries
        U32 IndexCount; // required, > 0
        F32 BaseColor[3]; // linear albedo, default white when all zero
        F32 Roughness; // 0..1, clamped by the renderer
        F32 Metallic; // 0..1, clamped by the renderer
        F32 Alpha; // opacity of the alpha tested variant, 0 -> 1 (opaque)
        ShaderFlags Flags; // ShaderFlag* bits, masked by the renderer
} MapMeshDefinition;

// One placed mesh instance. Transform is column-major 4x4.
typedef struct MapEntityDefinition
{
        STR Name; // optional, copied
        U32 Mesh; // index of a previously added mesh
        F32 Transform[16]; // column major, world space
} MapEntityDefinition;

// One placed trigger volume. Data is a game-defined payload the engine never
// interprets (e.g. "maps/level02.pmap|EntranceA").
typedef struct MapTriggerDefinition
{
        STR Name; // optional, copied
        STR Data; // optional, copied, "" when NULL
        F32 Min[3]; // world bounds
        F32 Max[3];
} MapTriggerDefinition;

// One named spawn point.
typedef struct MapSpawnDefinition
{
        STR Name; // optional, copied
        F32 Position[3];
        F32 Yaw; // radians around the world up axis
} MapSpawnDefinition;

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

U32 Map_GetMeshCount(const Map* MapData);
STR Map_GetMeshName(const Map* MapData, U32 Mesh); // NULL when out of range
RendererMesh* Map_GetMeshHandle(const Map* MapData, U32 Mesh); // NULL before finalize or out of range

U32 Map_GetEntityCount(const Map* MapData);
Bool Map_GetEntity(const Map* MapData, U32 Index, MapEntityInfo* Out);

U32 Map_GetLightCount(const Map* MapData);
Bool Map_GetLight(const Map* MapData, U32 Index, RendererLight* Out);

U32 Map_GetTriggerCount(const Map* MapData);
Bool Map_GetTrigger(const Map* MapData, U32 Index, MapTriggerInfo* Out);
Bool Map_FindTrigger(const Map* MapData, STR Name, MapTriggerInfo* Out); // first name match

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

/* Append one mesh (the vertex and index data is copied). IndexOut (optional)
* receives the mesh index entities reference. */
Bool MapBuilder_AddMesh(MapBuilder* Builder, const MapMeshDefinition* Params, U32* IndexOut);
Bool MapBuilder_AddEntity(MapBuilder* Builder, const MapEntityDefinition* Params, U32* IndexOut);
Bool MapBuilder_AddLight(MapBuilder* Builder, const RendererLight* Light, U32* IndexOut);
Bool MapBuilder_AddTrigger(MapBuilder* Builder, const MapTriggerDefinition* Params, U32* IndexOut);
Bool MapBuilder_AddSpawn(MapBuilder* Builder, const MapSpawnDefinition* Params, U32* IndexOut);

/* Write the map to Path as one whole .pmap file (truncates an existing one).
* Returns false on a bad builder state, an invalid entity reference or an I/O
* error. */
Bool MapBuilder_Save(const MapBuilder* Builder, STR Path);
