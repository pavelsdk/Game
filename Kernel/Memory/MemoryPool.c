/*
 MemoryPool.c - fixed-capacity, fixed-object-size pool.

 Lock-free alloc/free: a Treiber free stack of object indices (side array,
 ABA-safe via a 32-bit tag packed into the 64-bit head) plus a state bitmap
 (one bit per object) that rejects double frees and foreign pointers on the
 spot. The control struct, the free-stack side array and the state bitmap
 all live inside the pool's own chunk of the central reservation and are
 returned with it.

 The whole object region is committed up front: the free stack hands out
 arbitrary indices, so lazy commit would fault; the cost is commit charge
 only (Windows backs committed pages lazily). The hot head/exhausted pair
 and the stats block each sit on their own cache line.
*/

#include "MemoryInternal.h"

/* The public header maps the plain names to the Dbg variants when
 * MEMORY_DEBUG is on; undo that here so this TU can define the real
 * (unmapped) entry points. Both symbol sets are always exported. */
#undef MemoryPool_Alloc
#undef MemoryPool_Free

#define MEMORY_POOL_EMPTY_INDEX 0xFFFFFFFFu
#define MEMORY_POOL_MAX_OBJECT (3u << 20) // matches the slab cap

typedef struct MemoryPool
{
	MemoryAllocatorNode Node;
	U8* Base; // object region start (aligned)
	U8* Chunk; // chunk start (meta sits here)
	U64 ChunkSpan; // page-rounded whole chunk
	U64 MetaSpan; // page-rounded meta prefix
	U64 Stride; // aligned object pitch
	U64 ObjectSize; // user-requested size
	U32 Capacity;
	U32* Next; // free stack side array
	U32* State; // 1 bit per object: 1 = allocated

	MEMORY_CACHE_ALIGN volatile U64 Head; // (tag<<32)|index
	volatile U64 ExhaustedFlag; // report gate
	MEMORY_CACHE_ALIGN MemoryStatsCore Stats;
} MemoryPool;

MEMORY_STATIC_ASSERT(PoolHeadIsAtomic8, sizeof(((MemoryPool*)0)->Head) == 8);
MEMORY_STATIC_ASSERT(PoolHeadLayout,
	offsetof(MemoryPool, Head) % 64 == 0
	&& offsetof(MemoryPool, Stats) % 64 == 0
	&& offsetof(MemoryPool, Stats) >= offsetof(MemoryPool, Head) + 64);

static U32 PoolHeadIndex(U64 Head)
{
	return (U32)(Head & 0xFFFFFFFFull);
}

static U64 PoolMakeHead(U32 Tag, U32 Index)
{
	return ((U64)Tag << 32) | (U64)Index;
}

// Internal implementation (file/line always provided by the macros)

static void* PoolAllocImpl(MemoryPool* P, U32 Tag, STR File, int Line)
{
	if (P == NULL)
	{
		return NULL;
	}

	for (;;)
	{
		U64 Head = MEMORY_LOAD64(&P->Head);
		U32 Idx = PoolHeadIndex(Head);
		U32 Nxt;
		U64 NewHead;
		U8* Out;

		if (Idx == MEMORY_POOL_EMPTY_INDEX)
		{
			if (MEMORY_CAS64(&P->ExhaustedFlag, 1, 0) == 0)
			{
				Memory_Report("[MEMORY][POOL] '%s' exhausted (%u objects)",
					P->Node.Name, (unsigned)P->Capacity);
			}
			return NULL;
		}

		Nxt = MEMORY_ACQ_LOAD32(&P->Next[Idx]);
		NewHead = PoolMakeHead((U32)(Head >> 32) + 1, Nxt);

		if (MEMORY_CAS64(&P->Head, NewHead, Head) != Head)
		{
			continue; // lost the race, retry
		}

		Out = P->Base + (U64)Idx * P->Stride;

		/* mark allocated; the stack only holds free indices, so the bit
		 * must currently be 0 - otherwise the stack is corrupt */
		if (MEMORY_BIT_SET(&P->State[Idx >> 5], (U32)(Idx & 31)))
		{
			Memory_Report("[MEMORY][POOL] '%s' internal corruption: index %u was already allocated loc=%s:%d",
				P->Node.Name, (unsigned)Idx, File ? File : "?", Line);
			return NULL;
		}

		/* use-after-free detection: every word must be FRESH (virgin) or
		 * FREED (poisoned on the last free); anything else means someone
		 * wrote to the object while it was free */
		MemoryPoison_CheckReuse(Out, (ISize)P->Stride, File, Line, "pool object");

		MemoryStat_Alloc(&P->Stats, P->ObjectSize);
		MemoryReg_Insert(Out, P->ObjectSize, Tag, File, Line, &P->Node, MemoryKindPool);
		return Out;
	}
}

static Bool PoolFreeImpl(MemoryPool* P, void* Obj, STR File, int Line)
{
	U64 Off;
	U32 Idx;

	if (P == NULL || Obj == NULL)
	{
		return false;
	}

	Off = (U64)((U8*)Obj - P->Base);
	if (Off >= (U64)P->Capacity * P->Stride || (Off % P->Stride) != 0)
	{
		Memory_Report("[MEMORY][POOL] '%s' free of foreign pointer %p loc=%s:%d",
			P->Node.Name, Obj, File ? File : "?", Line);
		return false;
	}
	Idx = (U32)(Off / P->Stride);

	// must currently be allocated
	if (!MEMORY_BIT_RESET(&P->State[Idx >> 5], (U32)(Idx & 31)))
	{
		Memory_Report("[MEMORY][POOL] '%s' double free of index %u (ptr %p) loc=%s:%d",
			P->Node.Name, (unsigned)Idx, Obj, File ? File : "?", Line);
		return false;
	}

	if (!MemoryReg_Remove(Obj))
	{
		Memory_Report("[MEMORY][POOL] '%s' free of untracked pointer %p loc=%s:%d",
			P->Node.Name, Obj, File ? File : "?", Line);
		// the bitmap already validated the object is ours; continue
	}

	MemoryPoison_Fill(Obj, (ISize)P->Stride, MemoryPoisonFreed);
	MemoryStat_Free(&P->Stats, P->ObjectSize);

	// re-arm the exhaustion report gate only when it actually fired: the
	// flag sits on the hot free path, and an unconditional store dirties
	// its cache line on every single free for nothing
	if (MEMORY_LOAD64(&P->ExhaustedFlag) != 0)
	{
		MEMORY_REL_STORE64(&P->ExhaustedFlag, 0);
	}

	// push onto the free stack
	for (;;)
	{
		U64 Head = MEMORY_LOAD64(&P->Head);
		U32 Top = PoolHeadIndex(Head);

		MEMORY_REL_STORE32(&P->Next[Idx], Top);
		if (MEMORY_CAS64(&P->Head,
			PoolMakeHead((U32)(Head >> 32) + 1, Idx),
			Head) == Head)
		{
			return true;
		}
	}
}

// Public API

MemoryPool* MemoryPool_Create(const MemoryPoolParams* Params)
{
	MemoryPoolParams Local;
	MemoryPool* P;
	U8* Chunk;
	U64 Stride;
	U64 Total;
	U64 ChunkTotal;
	U64 ObjOff;
	ISize StateWords;
	ISize MetaSpan;
	ISize Align;
	U32 I;

	if (!Memory_IsInitialized())
	{
		Memory_Report("[MEMORY][POOL] Memory_Initialize() was not called");
		return NULL;
	}
	if (Params == NULL)
	{
		Local.ObjectSize = 0;
		Local.Alignment = 0;
		Local.Capacity = 0;
		Local.Name = NULL;
		Params = &Local;
	}

	if (Params->ObjectSize == 0 || Params->ObjectSize > MEMORY_POOL_MAX_OBJECT
		|| Params->Capacity == 0 || Params->Capacity >= MEMORY_POOL_EMPTY_INDEX)
	{
		Memory_Report("[MEMORY][POOL] invalid ObjectSize/Capacity (max object %u)",
			(unsigned)MEMORY_POOL_MAX_OBJECT);
		return NULL;
	}
	if (Params->Alignment == 0)
	{
		Local = *Params;
		Local.Alignment = MEMORY_DEFAULT_ALIGNMENT;
		Params = &Local;
	}
	if (!Memory_IsPow2((U64)Params->Alignment)
		|| Params->Alignment < 4 || Params->Alignment > 65536)
	{
		Memory_Report("[MEMORY][POOL] alignment %llu is invalid",
			(unsigned long long)Params->Alignment);
		return NULL;
	}

	Stride = Memory_AlignUp((U64)Params->ObjectSize, (U64)Params->Alignment);
	Total = Stride * (U64)Params->Capacity;
	if (Total > (1ull << 44))
	{
		Memory_Report("[MEMORY][POOL] pool too large");
		return NULL;
	}

	// one chunk: [struct][next array][state bitmap] [objects]
	StateWords = ((ISize)Params->Capacity + 31) / 32;
	MetaSpan = Memory_AlignUp(sizeof(MemoryPool)
		+ (U64)Params->Capacity * 4
		+ (U64)StateWords * 4,
		GlobalPageSize);
	ObjOff = Memory_AlignUp(MetaSpan, (U64)Params->Alignment);
	ChunkTotal = ObjOff + Total;

	Align = (ISize)Params->Alignment;
	if (Align < 64)
	{
		Align = 64; // keep the hot head on its own cache line
	}
	Chunk = (U8*)MemoryChunk_Reserve((ISize)ChunkTotal, Align);
	if (Chunk == NULL)
	{
		Memory_Report("[MEMORY][POOL] cannot reserve %llu bytes",
			(unsigned long long)ChunkTotal);
		return NULL;
	}
	if (!MemoryChunk_Commit(Chunk, (ISize)ChunkTotal))
	{
		MemoryChunk_ReleasePartial(Chunk, (ISize)ChunkTotal, 0); // nothing was committed
		return NULL;
	}

	P = (MemoryPool*)Chunk;
	memset(P, 0, sizeof(*P));
	P->Chunk = Chunk;
	P->ChunkSpan = Memory_AlignUp(ChunkTotal, GlobalPageSize);
	P->MetaSpan = MetaSpan;
	P->Base = Chunk + ObjOff;
	P->Next = (U32*)(Chunk + sizeof(MemoryPool));
	P->State = (U32*)((U8*)P->Next + (ISize)Params->Capacity * 4);
	memset(P->State, 0, StateWords * sizeof(U32));

	P->Stride = Stride;
	P->ObjectSize = Params->ObjectSize;
	P->Capacity = (U32)Params->Capacity;
	P->Head = PoolMakeHead(0, 0);

	for (I = 0; I + 1 < P->Capacity; ++I)
	{
		P->Next[I] = I + 1;
	}
	P->Next[P->Capacity - 1] = MEMORY_POOL_EMPTY_INDEX;

	Memory_AllocatorRegister(&P->Node, MemoryKindPool, Params->Name);
	return P;
}

void MemoryPool_Destroy(MemoryPool* P)
{
	if (P == NULL)
	{
		return;
	}
	if (P->Stats.LiveAllocs != 0)
	{
		Memory_Report("[MEMORY][POOL] destroying '%s' with %llu live objects",
			P->Node.Name, (unsigned long long)P->Stats.LiveAllocs);
	}
	/* drop the registry entries of any live object now: the chunk is
	 * about to be released and its address reused */
	MemoryReg_PurgeOwner(&P->Node);

	Memory_AllocatorUnregister(&P->Node);
	// everything (struct + side arrays + objects) is one chunk
	MemoryChunk_Release(P->Chunk, (ISize)P->ChunkSpan);
}

void MemoryPool_GetStats(MemoryPool* P, MemoryStats* Out)
{
	if (P == NULL)
	{
		if (Out)
		{
			memset(Out, 0, sizeof(*Out));
		}
		return;
	}
	MemoryStat_Read(&P->Stats, Out);
}

// Debug facade: both symbol sets are always exported

void* MemoryPool_AllocDbg(MemoryPool* P, U32 Tag, STR File, int Line)
{
	return PoolAllocImpl(P, Tag, File, Line);
}

Bool MemoryPool_FreeDbg(MemoryPool* P, void* Obj, STR File, int Line)
{
	return PoolFreeImpl(P, Obj, File, Line);
}

void* MemoryPool_Alloc(MemoryPool* P, U32 Tag)
{
	return PoolAllocImpl(P, Tag, NULL, 0);
}

Bool MemoryPool_Free(MemoryPool* P, void* Obj)
{
	return PoolFreeImpl(P, Obj, NULL, 0);
}
