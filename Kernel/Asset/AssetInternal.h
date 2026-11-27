#pragma once

/*
        AssetInternal.h - internal declarations for the asset module.
        Include only from the Asset*.c files; never from engine code.
*/

#include "Asset.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#define ASSET_UNUSED(X) ((void)(X))
#define ASSET_ARRAY_COUNT(A) (sizeof(A) / sizeof((A)[0]))

// Large-object arena of the module gp (whole JSON texts, JSON trees, binary
// buffers and converted primitive arrays live here during an import).
#define ASSET_GP_LARGE_ARENA_BYTES ((ISize)512 * 1024 * 1024)

// Module state (defined in Asset.c)

typedef struct AssetState
{
        volatile long Initialized;
        MemoryGp* Gp;
        C8 LastError[ASSET_MAX_STRING];
} AssetState;

extern AssetState GlobalAsset;

// One async load: the import worker of an imported source or the map module's
// job of a native map, consumed by the finalize.

struct AssetJob
{
        ThreadingThread* Thread; // import worker, NULL for native .pmap loads
        MapJob* Load; // map job of the engine-format file, set at Asset_LoadAsync (native) or Finalize (imported)
        volatile long Complete; // set by the import worker when Error is final
        C8 Path[ASSET_MAX_STRING]; // the requested source path
        C8 CachePath[ASSET_MAX_STRING]; // engine-format path of the source
        C8 Error[ASSET_MAX_STRING]; // the worker's failure reason, "" on success
};

// Shared helpers (Asset.c)

/* The module allocator (NULL before initialization). */
MemoryGp* AssetInternal_Gp();

/* Format into the module's last error buffer (printf style, truncated). */
void AssetInternal_SetError(const C8* Format, ...);

/* Growable array: allocates or doubles Capacity elements, copies the old
* content over and frees it. Returns NULL when the allocation fails. */
void* AssetInternal_GrowArray(void* Data, U32* Capacity, ISize ElementSize);

/* Lowercase extension of Path without the dot, or "" when it has none. */
STR AssetInternal_Extension(STR Path);

// glTF import (AssetGltf.c)

/* Import the glTF 2.0 scene at Path into the engine map beside it (see
* Asset_GetCachePath): read, convert, write. Safe to call from the load worker
* thread (memory, file system and map builder paths only). The reason of a
* failure lands in Error ("" on success); returns false without leaving a
* half-written cache behind. */
Bool AssetGltfImport(STR Path, C8* Error, ISize ErrorCap);
