#pragma once

/*
	Central Containers Module - the typed runtime containers on the gp
	allocator

	Rules
	================================================================================
	- Call Memory_Initialize() first. Every container allocates through the
					caller's MemoryGp with the caller's tag, so the leak report shows
					container memory under its owner; Destroy returns every allocation.
	- Not thread safe per instance (like the allocators): a container used
					from job threads needs external synchronization; distinct containers
					are independent.
	- Create / destroy are owner thread only. An element moved by value
					(byte copy): the container never owns, calls or interprets it.
	- Pointers handed out (Get, GetBuffer, Find, Acquire, the Insert slot) stay valid
					until the next growth of that container (array push, map insert)
					or the next Acquire of the pool - copy out of them or hold indices.
	- Keys are U64, best paired with Hash_String64; key 0 is a valid key
					except for the map (see below). Values are compared byte-wise.
	- Failures never crash: NULL / false / 0. The module is silent.

	Notes
	================================================================================
	- The array grows by doubling from 16 elements; Clear keeps the buffer.
	- The map is open addressing with linear probing over a power-of-two
					capacity: insert grows (and drops tombstones) past 75% load; remove
					leaves a tombstone that a later insert reuses. A failed growth is
					not fatal - the insert still lands while a free slot exists.
					Map iteration is deliberately not offered (keep a side array of keys
					when needed).
	- The handle pool packs index (low 32 bits) and generation (high 32 bits)
					into one U64 handle. Acquire hands out a slot, Release bumps its
					generation, so a stale handle resolves to NULL instead of a
					destroyed object - the shape of asset, entity and GPU resource
					references. The pool grows by doubling; generations start at 1 and
					wrap after 2^32 releases of one slot (then a handle from 2^32
					releases ago matches again).

	Build
	================================================================================
	- Part of the Kernel project (Kernel\Containers\Containers.c), built as
					the static Kernel.lib.
*/


#include "../Memory/Memory.h"

// The generational handle: index (low 32 bits) + generation (high 32 bits).
typedef U64 ContainerHandle;

#define CONTAINER_HANDLE_INVALID 0

// Growable array of fixed size elements

typedef struct ContainerArray ContainerArray;

/* Create the array for elements of ElementSize bytes. Returns NULL before
* initialization, for a non-positive ElementSize, or when the header
* allocation fails. Nothing is allocated until the first push. */
ContainerArray* ContainerArray_Create(MemoryGp* Gp, ISize ElementSize, U32 Tag);

/* Free the buffer and the header. NULL-safe. */
void ContainerArray_Destroy(ContainerArray* Array);

/* Append a copy of Element and return its slot, or NULL when the growth
* allocation fails (the array keeps its previous state). */
void* ContainerArray_Push(ContainerArray* Array, const void* Element);

/* The Index'th element, NULL when out of range. */
void* ContainerArray_Get(ContainerArray* Array, U32 Index);

/* Element count (0 for a NULL array). */
U32 ContainerArray_GetCount(ContainerArray* Array);

/* The element buffer for direct iteration (pair it with the element count),
* NULL for a NULL array or one without a buffer yet (a cleared array keeps
* its buffer). The pointer stays valid until the next growth of the array,
* like the Get pointers. */
void* ContainerArray_GetBuffer(ContainerArray* Array);

/* Drop every element without freeing the buffer. NULL-safe. */
void ContainerArray_Clear(ContainerArray* Array);

// Open addressing map: U64 key -> value

typedef struct ContainerMap ContainerMap;

/* Create the map for ValueSize byte values. InitialCapacity rounds up to a
* power of two (16 minimum). Returns NULL before initialization, for a
* non-positive ValueSize, or when the allocation fails. */
ContainerMap* ContainerMap_Create(MemoryGp* Gp, ISize ValueSize, U32 InitialCapacity, U32 Tag);

/* Free the map. NULL-safe. */
void ContainerMap_Destroy(ContainerMap* Map);

/* Insert (or overwrite) the Key with a copy of Value and return its slot, or
* NULL when a slot cannot be found or the growth allocation fails. Key 0 is
* the invalid key: inserting it returns NULL. */
void* ContainerMap_Insert(ContainerMap* Map, U64 Key, const void* Value);

/* The value slot of Key, NULL when the map does not hold it. */
void* ContainerMap_Find(ContainerMap* Map, U64 Key);

/* Remove Key (true) or report it missing (false). The slot becomes a
* tombstone; a later insert can reuse it. */
Bool ContainerMap_Remove(ContainerMap* Map, U64 Key);

/* Live entry count (0 for a NULL map). */
U32 ContainerMap_GetCount(ContainerMap* Map);

// Generational handle pool

typedef struct HandlePool HandlePool;

/* Create the pool for ObjectSize byte objects; InitialCapacity rounds up to
* a power of two (16 minimum). Returns NULL before initialization, for a
* non-positive ObjectSize, or when the allocation fails. */
HandlePool* HandlePool_Create(MemoryGp* Gp, ISize ObjectSize, U32 InitialCapacity, U32 Tag);

/* Free the pool. NULL-safe. */
void HandlePool_Destroy(HandlePool* Pool);

/* Take the next free slot: store its handle into *OutHandle and return the
* object. Both must be non-NULL; returns NULL when the growth allocation
* fails (the pool keeps its previous state). */
void* HandlePool_Acquire(HandlePool* Pool, ContainerHandle* OutHandle);

/* Resolve a handle into its object, NULL for the invalid handle, a released
* or stale generation handle, or an out-of-range index. */
void* HandlePool_Resolve(HandlePool* Pool, ContainerHandle Handle);

/* Release the handle's slot and bump its generation (a stale handle then
* resolves to NULL). Unknown and stale handles are ignored. */
void HandlePool_Release(HandlePool* Pool, ContainerHandle Handle);

/* Live (acquired) object count (0 for a NULL pool). */
U32 HandlePool_GetCount(HandlePool* Pool);
