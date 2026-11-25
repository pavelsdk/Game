/*
 MemoryGp.c - general-purpose allocator: size classes over slab caches plus a
 buddy arena for large blocks. The engine "malloc".

 Small sizes (<= MEMORY_GP_MAX_SMALL) round up to the nearest of 20 size
 classes (16 .. 16384 bytes) and are served by a magazine-backed slab
 cache per class - the alloc/free fast path is lock-free. Every class
 cache uses the SAME uniform slab size (MEMORY_GP_SLAB_BYTES), so the free
 path resolves the owning cache with a single mask and one header read.
 Sizes above the largest class (and small blocks needing an alignment
 above 16) come from an internal lazily-created buddy arena with a
 24-byte header at a FIXED offset (user - 32):

	 [ GpLargeHdr at block+hdr_off-32 ][ ...padding... ][ user data ]

 MemoryGp_Free() maps a pointer back to its owner without any global table:
 the large arena is range-checked FIRST (a pure pointer compare - probing
 a large pointer against the class caches first could mask it down to an
 uncommitted page inside the arena and fault on a valid pointer); the
 class-caches' grow-only [lo, hi) spans are then checked (plain loads)
 before the one masked header read that names the owning cache.

 A gp instance consumes MEMORY_GP_CLASS_COUNT of the process-wide
 MEMORY_MAX_SLAB_CACHES magazine slots.
*/

#include "MemoryInternal.h"

/* The public header maps the plain names to the Dbg variants when
 * MEMORY_DEBUG is on; undo that here so this TU can define the real
 * (unmapped) entry points. Both symbol sets are always exported. */
#undef MemoryGp_Alloc
#undef MemoryGp_AllocAligned
#undef MemoryGp_Free

#define MEMORY_GP_LARGE_MAGIC 0x47504C47u // "GPLG"
#define MEMORY_GP_LARGE_MIN_BLOCK 512u // small aligned requests do not burn a 4 KiB block
/* Largest alignment the small classes serve: a class whose stride is a
 * multiple of the alignment hands out naturally aligned objects (slab bases
 * are page aligned), so 32 and 64 byte alignments stop falling back to the
 * 512 byte minimum buddy blocks. */
#define MEMORY_GP_SMALL_MAX_ALIGN 64u

MEMORY_STATIC_ASSERT(GpClassCount, MEMORY_GP_CLASS_COUNT == 20);

static const U32 GpClasses[MEMORY_GP_CLASS_COUNT] = {
	16, 32, 48, 64, 96, 128, 192, 256,
	384, 512, 768, 1024, 1536, 2048, 3072, 4096,
	6144, 8192, 12288, 16384
};

typedef struct GpLargeHdr
{
	U32 Magic; // MEMORY_GP_LARGE_MAGIC
	U32 HdrOff; // user = block + hdr_off (>= 32, power of 2)
	U64 SizeArg; // size + hdr_off, for MemoryBuddy_FreeAligned
	MemoryGp* Gp;
} GpLargeHdr;

MEMORY_STATIC_ASSERT(GpLargeHdrFits, sizeof(GpLargeHdr) == 24);

typedef struct GpClass
{
	MemorySlab* Cache; // created lazily under g->lock
	MemorySlab* CacheA[2]; // 32 and 64 byte aligned variants, lazily and
					only for the classes a request actually aligns to
	U32 Stride;
} GpClass;

struct MemoryGp
{
	MemoryAllocatorNode Node;
	SRWLOCK Lock; // class-cache + large-arena publication
	U8* Chunk; // struct + class lookup
	U64 ChunkSpan;
	MemoryBuddy* Large; // created lazily
	U64 LargeArena;
	Bool LargeDisabled;
	U8 ClassOf[MEMORY_GP_MAX_SMALL + 1];
	GpClass Classes[MEMORY_GP_CLASS_COUNT];
};

/* Lazy class / large-arena creation.
 * The cache is created OUTSIDE g->lock (the create paths report on
 * failure, and reports must never run under a lock - a sink that
 * allocates through this gp would deadlock on the non-recursive SRWLOCK).
 * Two racing creators publish one cache; the loser destroys its fully
 * constructed but never used copy. Publication is a release-store, so
 * lock-free readers never see a partially constructed cache. */

static MemorySlab* GpClassEnsure(MemoryGp* G, U32 Idx)
{
	GpClass* C = &G->Classes[Idx];
	MemorySlab* Cache = (MemorySlab*)MEMORY_ACQ_LOAD64((U64*)&C->Cache);
	MemorySlab* Mine;
	MemorySlab* Lost;

	if (Cache != NULL)
	{
		return Cache;
	}

	{
		MemorySlabParams Sp;
		C8 Name[32];

		memset(&Sp, 0, sizeof(Sp));
		Sp.ObjectSize = C->Stride;
		Sp.Alignment = 16;
		Sp.SlabBytes = MEMORY_GP_SLAB_BYTES; // uniform: O(1) header lookup on free
		snprintf(Name, sizeof(Name), "gp.%u", (unsigned)C->Stride);
		Sp.Name = Name;
		Sp.User = G; // the free path resolves this cache back to its gp with one compare
		Mine = MemorySlab_Create(&Sp);
	}
	if (Mine == NULL)
	{
		return NULL;
	}
	if (MemorySlab_GetSlabSize(Mine) != MEMORY_GP_SLAB_BYTES)
	{
		/* the class table must always fit the uniform slab; the free-path
		 * mask depends on it */
		MemorySlab_Destroy(Mine);
		Memory_Report("[MEMORY][GP] class cache slab size mismatch");
		return NULL;
	}

	Lost = NULL;
	AcquireSRWLockExclusive(&G->Lock);
	if (C->Cache == NULL)
	{
		MEMORY_REL_STORE64((U64*)&C->Cache, (U64)(UPointer)Mine);
	}
	else
	{
		Lost = Mine; // lost the race
		Mine = NULL;
	}
	ReleaseSRWLockExclusive(&G->Lock);

	if (Lost != NULL)
	{
		/* never published and never used: give its slot and chunk back
		 * outside g->lock (the destroy path reports and locks the module) */
		MemorySlab_Destroy(Lost);
	}

	if (Mine != NULL)
	{
		return Mine;
	}
	return (MemorySlab*)MEMORY_ACQ_LOAD64((U64*)&C->Cache);
}


/* Aligned variant of GpClassEnsure for the 32 and 64 byte classes: the
 * cache alignment (not just the stride) is the requested alignment, so
 * the first object of every slab - and every stride step after it, the
 * stride being a multiple of the alignment - is aligned. Same lazy
 * publication protocol as GpClassEnsure. */
static MemorySlab* GpClassEnsureAligned(MemoryGp* G, U32 Idx, U32 Alignment)
{
		GpClass* C = &G->Classes[Idx];
		MemorySlab** Slot = &C->CacheA[Alignment == 32u ? 0 : 1];
		MemorySlab* Cache = (MemorySlab*)MEMORY_ACQ_LOAD64((U64*)Slot);
		MemorySlab* Mine;
		MemorySlab* Lost;

		if (Cache != NULL)
		{
			return Cache;
		}
		{
			MemorySlabParams Sp;
			C8 Name[32];

			memset(&Sp, 0, sizeof(Sp));
			Sp.ObjectSize = C->Stride;
			Sp.Alignment = Alignment;
			Sp.SlabBytes = MEMORY_GP_SLAB_BYTES; // uniform: O(1) header lookup on free
			snprintf(Name, sizeof(Name), "gp.%u.a%u", (unsigned)C->Stride, (unsigned)Alignment);
			Sp.Name = Name;
			Sp.User = G;
			Mine = MemorySlab_Create(&Sp);
		}
		if (Mine == NULL)
		{
			return NULL;
		}
		if (MemorySlab_GetSlabSize(Mine) != MEMORY_GP_SLAB_BYTES)
		{
			MemorySlab_Destroy(Mine);
			Memory_Report("[MEMORY][GP] class cache slab size mismatch");
			return NULL;
		}
		Lost = NULL;
		AcquireSRWLockExclusive(&G->Lock);
		if (*Slot == NULL)
		{
			MEMORY_REL_STORE64((U64*)Slot, (U64)(UPointer)Mine);
		}
		else
		{
			Lost = Mine; // lost the race
			Mine = NULL;
		}
		ReleaseSRWLockExclusive(&G->Lock);
		if (Lost != NULL)
		{
			MemorySlab_Destroy(Lost); // never published, never used
		}
		if (Mine != NULL)
		{
			return Mine;
		}
		return (MemorySlab*)MEMORY_ACQ_LOAD64((U64*)Slot);
}

static MemoryBuddy* GpLargeEnsure(MemoryGp* G)
{
	MemoryBuddy* B = (MemoryBuddy*)MEMORY_ACQ_LOAD64((U64*)&G->Large);
	MemoryBuddy* Mine;
	MemoryBuddy* Lost;

	if (G->LargeDisabled)
	{
		return NULL;
	}
	if (B != NULL)
	{
		return B;
	}

	{
		MemoryBuddyParams Bp;
		memset(&Bp, 0, sizeof(Bp));
		Bp.ArenaSize = G->LargeArena;
		Bp.MinBlock = MEMORY_GP_LARGE_MIN_BLOCK;
		Bp.Name = "gp.large";
		Mine = MemoryBuddy_Create(&Bp);
	}
	if (Mine == NULL)
	{
		return NULL;
	}

	Lost = NULL;
	AcquireSRWLockExclusive(&G->Lock);
	if (G->Large == NULL)
	{
		MEMORY_REL_STORE64((U64*)&G->Large, (U64)(UPointer)Mine);
	}
	else
	{
		Lost = Mine; // lost the race
		Mine = NULL;
	}
	ReleaseSRWLockExclusive(&G->Lock);

	if (Lost != NULL)
	{
		/* never published and never used: release its reservation outside
		 * g->lock (the destroy path reports) */
		MemoryBuddy_Destroy(Lost);
	}

	if (Mine != NULL)
	{
		return Mine;
	}
	return (MemoryBuddy*)MEMORY_ACQ_LOAD64((U64*)&G->Large);
}

// Large path

static void* GpLargeAlloc(MemoryGp* G, ISize Size, ISize Alignment, U32 Tag, STR File, int Line)
{
	MemoryBuddy* B = GpLargeEnsure(G);
	U32 HdrOff;
	U64 Total;
	U8* Block;
	GpLargeHdr* Hdr;

	if (B == NULL)
	{
		Memory_Report("[MEMORY][GP] '%s' large path disabled and %llu bytes requested loc=%s:%d",
			G->Node.Name, (unsigned long long)Size,
			File ? File : "?", Line);
		return NULL;
	}

	HdrOff = Alignment > 32 ? (U32)Alignment : 32; // pow2, >= 32
	/* total = size + hdr_off must not wrap: with size = SIZE_MAX the sum
	 * wraps to a tiny value and the buddy would happily return a small
	 * block for a 2^64-byte request. Reject what the arena cannot even
	 * hold before any rounding. */
	if ((U64)Size > G->LargeArena - HdrOff)
	{
		Memory_Report("[MEMORY][GP] '%s' cannot satisfy size=%llu loc=%s:%d",
			G->Node.Name, (unsigned long long)Size,
			File ? File : "?", Line);
		return NULL;
	}
	Total = (U64)Size + HdrOff;
	Block = (U8*)MemoryBuddy_AllocAlignedDbg(B, (ISize)Total, HdrOff, Tag, File, Line);
	if (Block == NULL)
	{
		return NULL;
	}

	/* the header sits at a FIXED offset (user - 32), always inside the
	 * block's committed first page, so the free path needs exactly ONE
	 * safe read to find it (probing p-64 .. p-4096 could fault when the
	 * neighbouring buddy block was already freed and decommitted). */
	Hdr = (GpLargeHdr*)(Block + HdrOff - 32);
	Hdr->Magic = MEMORY_GP_LARGE_MAGIC;
	Hdr->HdrOff = HdrOff;
	Hdr->SizeArg = Total;
	Hdr->Gp = G;
	/* the block is buddy-block aligned (>= hdr_off for large sizes), so
	 * block + hdr_off keeps the requested alignment */
	return Block + HdrOff;
}

static Bool GpLargeFree(MemoryGp* G, void* P, STR File, int Line)
{
	MemoryBuddy* B = (MemoryBuddy*)MEMORY_ACQ_LOAD64((U64*)&G->Large);
	U8* Base;
	ISize Span;
	GpLargeHdr* Hdr;

	if (B == NULL)
	{
		return false;
	}
	MemoryBuddy_GetSpan(B, (void**)&Base, &Span);
	/* p >= base + 32 keeps the single header read inside the arena and
	 * inside the block's committed first page */
	if (P < (void*)(Base + 32) || P >= (void*)(Base + Span))
	{
		return false;
	}

	Hdr = (GpLargeHdr*)((U8*)P - 32);
	if (Hdr->Magic == MEMORY_GP_LARGE_MAGIC && Hdr->Gp == G
		&& Hdr->HdrOff >= 32 && Hdr->HdrOff <= MEMORY_GP_MAX_ALIGN
		&& Memory_IsPow2(Hdr->HdrOff))
	{
		return MemoryBuddy_FreeAlignedDbg(B, (U8*)P - Hdr->HdrOff,
			(ISize)Hdr->SizeArg, Hdr->HdrOff,
			File, Line);
	}
	return false;
}

// Internal implementation

static void* GpAllocImpl(MemoryGp* G, ISize Size, ISize Alignment, U32 Tag, STR File, int Line)
{
	if (G == NULL)
	{
		return NULL;
	}
	if (Size == 0)
	{
		Memory_Report("[MEMORY][GP] '%s' invalid alloc (size=0) loc=%s:%d",
			G->Node.Name, File ? File : "?", Line);
		return NULL;
	}
	if (Alignment != 0 && (!Memory_IsPow2((U64)Alignment)
		|| Alignment > MEMORY_GP_MAX_ALIGN))
	{
		Memory_Report("[MEMORY][GP] '%s' alignment %llu is invalid (max %u) loc=%s:%d",
			G->Node.Name, (unsigned long long)Alignment,
			(unsigned)MEMORY_GP_MAX_ALIGN, File ? File : "?", Line);
		return NULL;
	}

	/* small path: an alignment a size class can carry rides along for
	 * free - slab bases are page aligned, so every object of a class whose
	 * stride is a multiple of the alignment is aligned. Walk up to the first
	 * such class (always inside the table for 32 and 64); larger alignments
	 * keep the large path (header + buddy). */
	if (Size <= MEMORY_GP_MAX_SMALL)
	{
		U32 Idx = G->ClassOf[Size];
		MemorySlab* Cache;

		if (Alignment > 16)
		{
			if (Alignment > MEMORY_GP_SMALL_MAX_ALIGN)
			{
				return GpLargeAlloc(G, Size, Alignment, Tag, File, Line);
			}
			while (GpClasses[Idx] % (U32)Alignment != 0)
			{
				++Idx;
			}
			Cache = GpClassEnsureAligned(G, Idx, (U32)Alignment); // the cache alignment, not just the stride
		}
		else
		{
			Cache = GpClassEnsure(G, Idx);
		}
		if (Cache == NULL)
		{
			return NULL;
		}
		return MemorySlab_AllocDbg(Cache, Tag, File, Line);
	}
	return GpLargeAlloc(G, Size, Alignment, Tag, File, Line);
}

static Bool GpFreeImpl(MemoryGp* G, void* P, STR File, int Line)
{
	MemoryBuddy* Large;
	U32 K;

	if (G == NULL || P == NULL)
	{
		return false;
	}

	/* the large arena FIRST: the range check is a pure pointer compare.
	 * The class caches' [lo,hi) spans overlap the arena (all chunks come
	 * from one reservation), so probing a large pointer against the slab
	 * caches first could mask it down to an uncommitted page inside the
	 * arena and fault on a VALID pointer. */
	Large = (MemoryBuddy*)MEMORY_ACQ_LOAD64((U64*)&G->Large);
	if (Large != NULL)
	{
		U8* Base = NULL;
		ISize Span = 0;
		MemoryBuddy_GetSpan(Large, (void**)&Base, &Span);
		if (P >= (void*)Base && P < (void*)(Base + Span))
		{
			return GpLargeFree(G, P, File, Line);
		}
	}

	/* small path: read a slab header only when p lies inside one of the
	 * class caches' spans (a masked read on a wild pointer could hit an
	 * uncommitted page); the uniform slab size then resolves the owner
	 * with one mask + one header read */
	{
		Bool InSpan = false;
		for (K = 0; K < MEMORY_GP_CLASS_COUNT; ++K)
		{
			MemorySlab* Cache = (MemorySlab*)MEMORY_ACQ_LOAD64((U64*)&G->Classes[K].Cache);
			void* Lo = NULL;
			void* Hi = NULL;
			if (Cache == NULL)
			{
				continue;
			}
			MemorySlab_GetSpan(Cache, &Lo, &Hi);
			if (P >= Lo && P < Hi)
			{
				InSpan = true;
				break;
			}
		}
		if (InSpan)
		{
			/* the header names the owning cache, its User backpointer names
			 * this gp: one mask, one header read, one compare - no class
			 * table scan */
			MemorySlab* Owner = MemorySlab_OwnerAt(P, MEMORY_GP_SLAB_BYTES);
			if (Owner != NULL && MemorySlab_GetUser(Owner) == G)
			{
				return MemorySlab_FreeDbg(Owner, P, File, Line);
			}
			/* a foreign cache or a stale header falls through to the
			 * foreign pointer report below */
		}
	}

	Memory_Report("[MEMORY][GP] '%s' free of foreign pointer %p loc=%s:%d",
		G->Node.Name, P, File ? File : "?", Line);
	return false;
}

// Public API

MemoryGp* MemoryGp_Create(const MemoryGpParams* Params)
{
	MemoryGpParams Local;
	MemoryGp* G;
	U8* Chunk;
	U64 ChunkTotal;
	U32 K;
	U32 S;

	if (!Memory_IsInitialized())
	{
		Memory_Report("[MEMORY][GP] Memory_Initialize() was not called");
		return NULL;
	}
	if (Params == NULL)
	{
		Local.LargeArenaSize = 0;
		Local.Name = NULL;
		Params = &Local;
	}

	ChunkTotal = Memory_AlignUp(sizeof(MemoryGp), GlobalPageSize);
	Chunk = (U8*)MemoryChunk_Reserve((ISize)ChunkTotal, 4096);
	if (Chunk == NULL)
	{
		Memory_Report("[MEMORY][GP] cannot reserve %llu bytes",
			(unsigned long long)ChunkTotal);
		return NULL;
	}
	if (!MemoryChunk_Commit(Chunk, (ISize)ChunkTotal))
	{
		MemoryChunk_ReleasePartial(Chunk, (ISize)ChunkTotal, 0); // nothing was committed
		return NULL;
	}

	G = (MemoryGp*)Chunk;
	memset(G, 0, sizeof(*G));
	G->Chunk = Chunk;
	G->ChunkSpan = ChunkTotal;
	InitializeSRWLock(&G->Lock);

	for (K = 0; K < MEMORY_GP_CLASS_COUNT; ++K)
	{
		G->Classes[K].Stride = GpClasses[K];
	}
	// size -> class lookup table (two-pointer scan; classes are sorted)
	{
		U32 Idx = 0;
		for (S = 1; S <= MEMORY_GP_MAX_SMALL; ++S)
		{
			while (GpClasses[Idx] < S)
			{
				++Idx;
			}
			G->ClassOf[S] = (U8)Idx;
		}
	}

	if (Params->LargeArenaSize == (ISize)-1)
	{
		G->LargeDisabled = true;
		G->LargeArena = 0;
	}
	else
	{
		U64 Arena = Params->LargeArenaSize
			? (U64)Params->LargeArenaSize
			: (64ull << 20);
		Arena = Memory_RoundUpPow2(Arena);
		if (Arena == 0 || Arena < (1ull << 20))
		{
			Arena = 1ull << 20;
		}
		G->LargeArena = Arena;
	}

	Memory_AllocatorRegister(&G->Node, MemoryKindGp, Params->Name);
	return G;
}

void MemoryGp_Destroy(MemoryGp* G)
{
	U32 K;

	if (G == NULL)
	{
		return;
	}
	/* the class caches and the large buddy unregister their own registry
	 * entries (including any still-live allocations) */
	for (K = 0; K < MEMORY_GP_CLASS_COUNT; ++K)
	{
		U32 A;

		if (G->Classes[K].Cache != NULL)
		{
			MemorySlab_Destroy(G->Classes[K].Cache);
			G->Classes[K].Cache = NULL;
		}
		for (A = 0; A < 2; ++A) // the aligned variants follow
		{
			if (G->Classes[K].CacheA[A] != NULL)
			{
				MemorySlab_Destroy(G->Classes[K].CacheA[A]);
				G->Classes[K].CacheA[A] = NULL;
			}
		}
	}
	if (G->Large != NULL)
	{
		MemoryBuddy_Destroy(G->Large);
		G->Large = NULL;
	}
	Memory_AllocatorUnregister(&G->Node);
	MemoryChunk_Release(G->Chunk, (ISize)G->ChunkSpan);
}

void MemoryGp_Trim(MemoryGp* G, U32 KeepEmpty)
{
	U32 K;

	if (G == NULL)
	{
		return;
	}
	for (K = 0; K < MEMORY_GP_CLASS_COUNT; ++K)
	{
		if (G->Classes[K].Cache != NULL)
		{
			MemorySlab_Trim(G->Classes[K].Cache, KeepEmpty);
		}
	}
}

void MemoryGp_GetStats(MemoryGp* G, MemoryStats* Out)
{
	U32 K;

	if (Out == NULL)
	{
		return;
	}
	memset(Out, 0, sizeof(*Out));
	if (G == NULL)
	{
		return;
	}
	for (K = 0; K < MEMORY_GP_CLASS_COUNT; ++K)
	{
		MemoryStats St;
		if (G->Classes[K].Cache != NULL)
		{
			MemorySlab_GetStats(G->Classes[K].Cache, &St);
			Out->LiveAllocations += St.LiveAllocations;
			Out->LiveBytes += St.LiveBytes;
			Out->PeakAllocations += St.PeakAllocations;
			Out->PeakBytes += St.PeakBytes;
		}
	}
	if (G->Large != NULL)
	{
		MemoryStats St;
		MemoryBuddy_GetStats(G->Large, &St);
		Out->LiveAllocations += St.LiveAllocations;
		Out->LiveBytes += St.LiveBytes;
		Out->PeakAllocations += St.PeakAllocations;
		Out->PeakBytes += St.PeakBytes;
	}
}

// Debug facade: both symbol sets are always exported

void* MemoryGp_AllocDbg(MemoryGp* G, ISize Size, U32 Tag, STR File, int Line)
{
	return GpAllocImpl(G, Size, 0, Tag, File, Line);
}

void* MemoryGp_AllocAlignedDbg(MemoryGp* G, ISize Size, ISize Alignment, U32 Tag, STR File, int Line)
{
	return GpAllocImpl(G, Size, Alignment, Tag, File, Line);
}

Bool MemoryGp_FreeDbg(MemoryGp* G, void* P, STR File, int Line)
{
	return GpFreeImpl(G, P, File, Line);
}

void* MemoryGp_Alloc(MemoryGp* G, ISize Size, U32 Tag)
{
	return GpAllocImpl(G, Size, 0, Tag, NULL, 0);
}

void* MemoryGp_AllocAligned(MemoryGp* G, ISize Size, ISize Alignment, U32 Tag)
{
	return GpAllocImpl(G, Size, Alignment, Tag, NULL, 0);
}

Bool MemoryGp_Free(MemoryGp* G, void* P)
{
	return GpFreeImpl(G, P, NULL, 0);
}
