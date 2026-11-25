#pragma once

/*
        MapInternal.h - internal declarations for the map module.
        Include only from the Map*.c files; never from engine code.
*/

#include "Map.h"

#include <string.h>
#include <stdio.h>
#include <math.h>

#define MAP_UNUSED(X) ((void)(X))
#define MAP_ARRAY_COUNT(A) (sizeof(A) / sizeof((A)[0]))

// Module state (defined in Map.c)

typedef struct MapState
{
        volatile long Initialized;
        MemoryGp* Gp;
        C8 LastError[MAP_MAX_STRING];
} MapState;

extern MapState GlobalMap;

// Shared helpers (Map.c)

/* The module allocator (NULL before initialization). */
MemoryGp* MapInternal_Gp();

/* Format into the module's last error buffer (printf style, truncated). */
void MapInternal_SetError(const C8* Format, ...);

/* Growable array: allocates or doubles Capacity elements, copies the old
* content over and frees it. Returns NULL when the allocation fails. */
void* MapInternal_GrowArray(void* Data, U32* Capacity, ISize ElementSize);

/* World bounds of a transformed mesh: transforms every vertex of Vertices
* with the column-major matrix and accumulates the min/max. */
void MapInternal_TransformBounds(const F32 Transform[16], const RendererVertex* Vertices, U32 VertexCount, F32 Min[3], F32 Max[3]);

// Runtime tables

typedef struct MapMeshData
{
        U32 Name; // string index
        ShaderFlags Flags;
        F32 BaseColor[3];
        F32 Roughness;
        F32 Metallic;
        F32 Alpha;
        U32 VertexCount;
        U32 IndexCount;
        const RendererVertex* Vertices; // points into FileData until the upload
        const U32* Indices; // points into FileData until the upload
        RendererMesh* Handle; // created by the finalize, NULL until then
} MapMeshData;

typedef struct MapEntityData
{
        U32 Mesh; // mesh index
        U32 Name; // string index
        F32 Transform[16]; // column major, world space
        F32 Min[3]; // exact world bounds
        F32 Max[3];
} MapEntityData;

typedef struct MapTriggerData
{
        U32 Name; // string index
        U32 Data; // string index, always valid ("" when absent)
        F32 Min[3];
        F32 Max[3];
} MapTriggerData;

typedef struct MapSpawnData
{
        U32 Name; // string index
        F32 Position[3];
        F32 Yaw;
} MapSpawnData;

// Bvh node layout (MapBvh.c builds and queries it)

typedef struct MapBvhNode
{
        F32 Min[3];
        F32 Max[3];
        U32 Left; // leaf: first Order index; internal: left child node index
        U32 Count; // leaf: entity count; internal: 0
} MapBvhNode;

typedef struct MapBvh
{
        MapBvhNode* Nodes;
        U32 NodeCount;
        U32* Order; // entity indices in leaf order, EntityCount entries
} MapBvh;

// One loaded map: the parsed tables plus the file image they point into.

struct Map
{
        C8 Path[MAP_MAX_STRING];
        U8* FileData; // the whole .pmap image, NULL once the meshes were uploaded
        ISize FileSize;
        U32 StringCount;
        C8* StringData; // NUL-terminated strings, back to back
        U32* StringOffsets; // StringCount + 1 offsets into StringData
        U32 MeshCount;
        MapMeshData* Meshes;
        U32 EntityCount;
        MapEntityData* Entities;
        U32 LightCount;
        RendererLight* Lights;
        U32 TriggerCount;
        MapTriggerData* Triggers;
        U32 SpawnCount;
        MapSpawnData* Spawns;
        F32 Min[3]; // union of the entity bounds
        F32 Max[3];
        MapBvh Bvh;
};

// One async load: parsed by the worker, finalized on the main thread.

struct MapJob
{
        ThreadingThread* Thread;
        Map* Parsed; // the CPU-side map, NULL when the worker failed
        volatile long Complete; // set by the worker when Parsed and Error are final
        C8 Path[MAP_MAX_STRING]; // the requested map path
        C8 Error[MAP_MAX_STRING]; // the worker's failure reason, "" on success
};

// Map builder tables (Map.c implements the Add functions, MapFormat.c writes)

typedef struct MapBuilderString
{
        C8* Text;
        U32 Length;
} MapBuilderString;

typedef struct MapBuilderMesh
{
        U32 Name;
        ShaderFlags Flags;
        F32 BaseColor[3];
        F32 Roughness;
        F32 Metallic;
        F32 Alpha;
        U32 VertexCount;
        U32 IndexCount;
        RendererVertex* Vertices;
        U32* Indices;
} MapBuilderMesh;

typedef struct MapBuilderEntity
{
        U32 Mesh;
        U32 Name;
        F32 Transform[16];
} MapBuilderEntity;

typedef struct MapBuilderTrigger
{
        U32 Name;
        U32 Data;
        F32 Min[3];
        F32 Max[3];
} MapBuilderTrigger;

typedef struct MapBuilderSpawn
{
        U32 Name;
        F32 Position[3];
        F32 Yaw;
} MapBuilderSpawn;

struct MapBuilder
{
        MapBuilderString* Strings;
        U32 StringCount;
        U32 StringCapacity;
        MapBuilderMesh* Meshes;
        U32 MeshCount;
        U32 MeshCapacity;
        MapBuilderEntity* Entities;
        U32 EntityCount;
        U32 EntityCapacity;
        RendererLight* Lights;
        U32 LightCount;
        U32 LightCapacity;
        MapBuilderTrigger* Triggers;
        U32 TriggerCount;
        U32 TriggerCapacity;
        MapBuilderSpawn* Spawns;
        U32 SpawnCount;
        U32 SpawnCapacity;
};

// Bvh (MapBvh.c)

/* Entities per leaf before the build stops splitting. */
#define MAP_BVH_LEAF 4

/* Build a median-split BVH over the entity bounds. Allocates from the module
* gp; an empty entity set produces an empty (all zero) Bvh. Returns false on
* an allocation failure (Bvh stays empty). */
Bool MapBvh_Build(MapBvh* Bvh, const MapEntityData* Entities, U32 EntityCount);

void MapBvh_Destroy(MapBvh* Bvh);

/* Entity indices whose bounds overlap [Min, Max]. Returns the total match
* count; at most Cap indices are written to Out. */
U32 MapBvh_QueryBox(const MapBvh* Bvh, const MapEntityData* Entities, const F32 Min[3], const F32 Max[3], U32* Out, U32 Cap);

/* Same traversal against six frustum planes laid out as 24 floats (six
 * planes of a, b, c, d, normalized; the positive vertex test culls).
 * Returns the total match count. */
U32 MapBvh_QueryFrustum(const MapBvh* Bvh, const MapEntityData* Entities, const F32* Planes, U32* Out, U32 Cap);

/* Closest ray hit against the entity bounds. Returns false when no bounds lie
* inside MaxDistance. */
Bool MapBvh_Raycast(const MapBvh* Bvh, const MapEntityData* Entities, const F32 Origin[3], const F32 Direction[3], F32 MaxDistance, MapRaycastHit* Out);

// Format (MapFormat.c)

/* Read and validate the .pmap at Path: strings, tables, entity bounds and the
* BVH, with every mesh handle still NULL. The returned map owns the file
* image. Failures are reported into Error ("" on success) and NULL is
* returned; safe to call from the load worker thread. */
Map* MapFormat_Load(STR Path, C8* Error, ISize ErrorCap);

/* Serialize the builder into one .pmap buffer written to Path. Returns false
* on a bad builder state, an invalid entity reference or an I/O error. */
Bool MapFormat_Save(const MapBuilder* Builder, STR Path);

// Loading (MapLoad.c)

/* Create the renderer meshes of every map mesh (main thread) and release the
* file image afterwards. Returns false when an upload failed (the meshes
* created so far are destroyed again). */
Bool MapLoad_UploadMeshes(Map* MapData);

/* Full teardown of a parsed or finalized map (renderer meshes included). */
void MapLoad_DestroyMap(Map* MapData);
