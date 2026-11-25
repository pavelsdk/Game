/*
 MemorySlab.c - growable object cache with per-thread magazines.

 Layout: a MemorySlab is a cache of fixed-size objects packed into
 power-of-two slabs. The slab header - free list side array AND a
 one-bit-per-object allocation bitmap - lives INSIDE the slab, at its
 start, so a pointer maps back to its slab with a single mask:

	 hdr = (SlabHdr*)((UPointer)p & ~(slab_size - 1))

 and slab metadata is reclaimed together with the slab (no side tables,
 no per-slab metadata leaks). The first object is aligned to the cache's
 requested alignment (up to 64 KiB); the free-list side array uses 16-bit
 cells when the slab holds at most 65535 objects (halves the per-object
 overhead of small-object caches), 32-bit cells otherwise.

 Threading model:
   * fast path: every thread owns one magazine per slab cache - a small
	 array of free object pointers in thread-local storage. alloc pops,
	 free pushes: no locks (one interlocked bitmap bit per op for
	 double-free detection). A per-slot generation id invalidates
	 magazines whose cache was destroyed; an epoch counter invalidates
	 every per-thread structure across Memory_Shutdown()/Memory_Initialize()
	 cycles without touching freed memory.
   * slow path (magazine empty/full): exchange half a magazine with the
	 shared per-slab free lists under the cache's SRWLOCK.
   * magazines are recycled; an FLS callback returns them when a thread
	 exits (MemorySlab_ThreadDetach is optional). MemorySlab_GlobalReset frees
	 the FLS index at shutdown so the callback cannot outlive the library
	 (hot-reload safe).

 Validation (release builds too): every free checks the slab header,
 the slot alignment/index and the allocation bitmap, so double frees and
 misaligned interior pointers are rejected even with tracking disabled.
*/

#include "MemoryInternal.h"

/* The public header maps the plain names to the Dbg variants when
 * MEMORY_DEBUG is on; undo that here so this TU can define the real
 * (unmapped) entry points. Both symbol sets are always exported. */
#undef MemorySlab_Alloc
#undef MemorySlab_Free

#define MEMORY_SLAB_MAGIC 0x51ABD00Du
#define MEMORY_SLAB_FREE_NONE 0xFFFFFFFFu
#define MEMORY_SLAB_FREE_NONE_U16 0xFFFFu
#define MEMORY_SLAB_MIN_SLAB 4096u
#define MEMORY_SLAB_MAX_SLAB (4u << 20) // 4 MiB
#define MEMORY_SLAB_MAX_OBJECT (3u << 20) // largest object a slab can hold

MEMORY_STATIC_ASSERT(MagazineNonempty, MEMORY_SLAB_MAGAZINE_SIZE >= 2);
MEMORY_STATIC_ASSERT(SlotsSane,
	MEMORY_MAX_SLAB_CACHES >= 1 && MEMORY_MAX_SLAB_CACHES <= 4096);

// Slab header (fixed part; bitmap + free_next + objects follow in-slab)

typedef struct SlabHdr
{
	U32 Magic; // MEMORY_SLAB_MAGIC
	U32 Objects; // capacity
	U32 FreeCount; // objects on the shared list (locked)
	U32 FreeHead; // first shared-list index or FREE_NONE
	struct MemorySlab* Cache; // owning cache
	struct SlabHdr* AllNext; // every slab of the cache (locked)
	struct SlabHdr* AllPrev;
	struct SlabHdr* PartialNext; // partial FIFO (locked)
	struct SlabHdr* PartialPrev;
} SlabHdr;

MEMORY_STATIC_ASSERT(SlabHdrSize, sizeof(SlabHdr) == 56);

// variable tail: [bitmap words][free_next[objects]][padding][objects...]

static inline U32* SlabBitmap(SlabHdr* H)
{
	return (U32*)((U8*)H + sizeof(*H));
}

static inline U8* SlabFreeNextBase(SlabHdr* H, ISize Words)
{
	return (U8*)H + sizeof(*H) + Words * 4;
}

// Thread magazines

typedef struct SlabMagazine
{
	struct SlabMagazine* AllNext; // GlobalMagazinesAll list (module lock)
	struct SlabMagazine* AllPrev;
	struct SlabMagazine* FreeNext; // recycle freelist (module lock)
	MemorySlab* Owner;
	U32 CacheId; // must match GlobalSlotIds[slot]
	U32 Count;
	void* Slots[MEMORY_SLAB_MAGAZINE_SIZE];
} SlabMagazine;

typedef struct ThreadSlabs
{
	U64 Epoch; // epoch this holder belongs to
	struct ThreadSlabs* RecycleNext; // GlobalHolderFree link (locked)
	SlabMagazine* Mags[MEMORY_MAX_SLAB_CACHES];
} ThreadSlabs;

MEMORY_STATIC_ASSERT(HolderSize,
	sizeof(ThreadSlabs) >= sizeof(U64)
	+ MEMORY_MAX_SLAB_CACHES * sizeof(void*));

// Cache

struct MemorySlab
{
	MemoryAllocatorNode Node;
	SRWLOCK Lock; // shared free lists + slab lists
	U64 ObjectSize; // user-requested size
	U64 Stride; // aligned pitch
	U64 SlabSize; // power of two
	U32 ObjectsPerSlab;
	U32 BitmapWords;
	U32 FreeNextBytes; // 2 or 4 (see above)
	U64 Alignment;
	SlabHdr* SlabsHead; // every slab (locked)
	U32 SlabCount;
	SlabHdr* PartialHead; // slabs with free objects, FIFO (locked)
	SlabHdr* PartialTail;
	U8* Base; // cache chunk (this struct lives here)
	U64 BaseSpan; // page-rounded chunk size
	U8* volatile LoGuard; // lowest slab base ever (grow-only)
	U8* volatile HiGuard; // highest slab end ever (grow-only)
	void* User; // the creation params' User, never interpreted
	U32 TlsSlot;
	MemoryStatsCore Stats;
};

/* The free-list side array cells hold an index or the width-specific
 * "end of list" sentinel; the header's free_head always uses the 32-bit
 * MEMORY_SLAB_FREE_NONE. */
static inline U32 SlabFreeNextGet(const MemorySlab* S, SlabHdr* H, U32 Idx)
{
	U8* Base = SlabFreeNextBase(H, S->BitmapWords);
	U32 Value = (S->FreeNextBytes == 2)
		? ((U16*)Base)[Idx]
		: ((U32*)Base)[Idx];
	return (S->FreeNextBytes == 2 && Value == MEMORY_SLAB_FREE_NONE_U16)
		? MEMORY_SLAB_FREE_NONE
		: Value;
}

static inline void SlabFreeNextSet(const MemorySlab* S, SlabHdr* H, U32 Idx, U32 Value)
{
	U8* Base = SlabFreeNextBase(H, S->BitmapWords);
	if (Value == MEMORY_SLAB_FREE_NONE)
	{
		Value = (S->FreeNextBytes == 2) ? MEMORY_SLAB_FREE_NONE_U16 : MEMORY_SLAB_FREE_NONE;
	}
	if (S->FreeNextBytes == 2)
	{
		((U16*)Base)[Idx] = (U16)Value;
	}
	else
	{
		((U32*)Base)[Idx] = Value;
	}
}

/* First object address: aligned to the cache alignment (the slab base is
 * slab-size aligned and slab_size >= alignment after the fit loop, so
 * every object inherits the alignment). */
static inline U8* SlabData(const MemorySlab* S, SlabHdr* H)
{
	UPointer Off = (UPointer)H + sizeof(*H) + S->BitmapWords * 4
		+ (UPointer)S->ObjectsPerSlab * S->FreeNextBytes;
	return (U8*)Memory_AlignUpAddr(Off, (UPointer)S->Alignment);
}

// module globals (GlobalSlabLock)

static SRWLOCK GlobalSlabLock;
static Bool GlobalSlotBusy[MEMORY_MAX_SLAB_CACHES];
static MemorySlab* GlobalSlabSlots[MEMORY_MAX_SLAB_CACHES];
static volatile U32 GlobalSlotIds[MEMORY_MAX_SLAB_CACHES]; // 0 = free/dead
static U32 GlobalNextCacheId = 1;
static SlabMagazine* GlobalMagazinesAll; // every live magazine
static SlabMagazine* GlobalMagazineFree; // recycled magazines
static ThreadSlabs* GlobalHolderFree; // recycled thread holders
static volatile U64 GlobalSlabEpoch = 1;
static volatile I32 GlobalFlsIndex = -1; // FlsAlloc index, -1 = none

static MEMORY_THREAD_LOCAL ThreadSlabs* ThreadSlabHolder;
static MEMORY_THREAD_LOCAL U64 ThreadSlabEpoch;

// forward decls (the FLS callback uses the drain path)
static void SlabDrainMagazineLocked(MemorySlab* S, SlabMagazine* Mag, void* Bad[4], U32* BadCount, U32* InternalErrors);
static void SlabReportBad(void* const* Bad, U32 BadCount);

// Module reset (called by Memory_Initialize AND Memory_Shutdown via MemoryCore)

void MemorySlab_GlobalReset(U64 Epoch)
{
	I32 FlsToFree = -1;

	AcquireSRWLockExclusive(&GlobalSlabLock);
	/* everything on these lists belongs to the previous metadata region,
	 * which is gone (or about to be released): drop the lists wholesale */
	memset(GlobalSlotBusy, 0, sizeof(GlobalSlotBusy));
	memset(GlobalSlabSlots, 0, sizeof(GlobalSlabSlots));
	memset((void*)GlobalSlotIds, 0, sizeof(GlobalSlotIds));
	GlobalNextCacheId = 1;
	GlobalMagazinesAll = NULL;
	GlobalMagazineFree = NULL;
	GlobalHolderFree = NULL;
	/* free the FLS slot so the registered callback cannot outlive this
	 * library (e.g. memory.lib inside a hot-reloaded game DLL); done OUTSIDE
	 * the lock because FlsFree may run the callback, which takes it */
	if ((I32)MEMORY_ACQ_LOAD32(&GlobalFlsIndex) >= 0)
	{
		FlsToFree = (I32)MEMORY_ACQ_LOAD32(&GlobalFlsIndex);
		MEMORY_REL_STORE32(&GlobalFlsIndex, 0xFFFFFFFFu);
	}
	MEMORY_REL_STORE64(&GlobalSlabEpoch, Epoch);
	ReleaseSRWLockExclusive(&GlobalSlabLock);

	if (FlsToFree >= 0)
	{
		FlsFree((DWORD)FlsToFree);
	}
}

// List helpers (cache lock held)

static void SlabAllPush(MemorySlab* S, SlabHdr* H)
{
	H->AllPrev = NULL;
	H->AllNext = S->SlabsHead;
	if (S->SlabsHead)
	{
		S->SlabsHead->AllPrev = H;
	}
	S->SlabsHead = H;
	++S->SlabCount;
}

static void SlabAllUnlink(MemorySlab* S, SlabHdr* H)
{
	if (H->AllPrev)
	{
		H->AllPrev->AllNext = H->AllNext;
	}
	else
	{
		S->SlabsHead = H->AllNext;
	}
	if (H->AllNext)
	{
		H->AllNext->AllPrev = H->AllPrev;
	}
	H->AllNext = NULL;
	H->AllPrev = NULL;
	--S->SlabCount;
}

/* FIFO append: new free objects go to the back so refill drains the
 * oldest partial slab first, concentrating free objects and helping trim */
static void SlabPartialPush(MemorySlab* S, SlabHdr* H)
{
	H->PartialPrev = S->PartialTail;
	H->PartialNext = NULL;
	if (S->PartialTail)
	{
		S->PartialTail->PartialNext = H;
	}
	else
	{
		S->PartialHead = H;
	}
	S->PartialTail = H;
}

static void SlabPartialUnlink(MemorySlab* S, SlabHdr* H)
{
	if (H->PartialPrev)
	{
		H->PartialPrev->PartialNext = H->PartialNext;
	}
	else
	{
		S->PartialHead = H->PartialNext;
	}
	if (H->PartialNext)
	{
		H->PartialNext->PartialPrev = H->PartialPrev;
	}
	else
	{
		S->PartialTail = H->PartialPrev;
	}
	H->PartialNext = NULL;
	H->PartialPrev = NULL;
}

// Per-thread caches: holder + magazines

static void SlabFlsCallback(void* Value)
{
	ThreadSlabs* Holder = (ThreadSlabs*)Value;

	if (Holder == NULL)
	{
		return;
	}
	/* The holder may belong to a previous epoch whose metadata region is
	 * gone: never dereference it in that case (range check first, epoch
	 * re-check under the lock). */
	if (!MemoryMeta_Contains(Holder))
	{
		return;
	}
	if (MEMORY_ACQ_LOAD64(&GlobalSlabEpoch) != Memory_Epoch())
	{
		return;
	}

	AcquireSRWLockExclusive(&GlobalSlabLock);
	if (MEMORY_ACQ_LOAD64(&GlobalSlabEpoch) != Memory_Epoch()
		|| !MemoryMeta_Contains(Holder)
		|| Holder->Epoch != Memory_Epoch())
	{
		ReleaseSRWLockExclusive(&GlobalSlabLock);
		return;
	}

	{
		void* Bad[16];
		U32 BadCount = 0;
		U32 InternalErrors = 0;
		U32 Slot;

		for (Slot = 0; Slot < MEMORY_MAX_SLAB_CACHES; ++Slot)
		{
			SlabMagazine* Mag = Holder->Mags[Slot];
			if (Mag == NULL)
			{
				continue;
			}
			if (Mag->CacheId != 0
				&& Mag->CacheId == MEMORY_ACQ_LOAD32(&GlobalSlotIds[Slot]))
			{
				MemorySlab* S = GlobalSlabSlots[Slot];
				if (S != NULL)
				{
					void* Sbad[4];
					U32 SbadCount = 0;
					U32 Sinternal = 0;
					// drain (lock order: GlobalSlabLock -> s->lock)
					AcquireSRWLockExclusive(&S->Lock);
					SlabDrainMagazineLocked(S, Mag, Sbad, &SbadCount, &Sinternal);
					ReleaseSRWLockExclusive(&S->Lock);
					InternalErrors += Sinternal;
					while (SbadCount != 0 && BadCount < 16)
					{
						Bad[BadCount++] = Sbad[--SbadCount];
					}
				}
			}
			// unlink from GlobalMagazinesAll
			if (Mag->AllPrev)
			{
				Mag->AllPrev->AllNext = Mag->AllNext;
			}
			else
			{
				GlobalMagazinesAll = Mag->AllNext;
			}
			if (Mag->AllNext)
			{
				Mag->AllNext->AllPrev = Mag->AllPrev;
			}
			Mag->AllNext = NULL;
			Mag->AllPrev = NULL;
			// recycle
			if (MemoryMeta_Contains(Mag))
			{
				Mag->FreeNext = GlobalMagazineFree;
				GlobalMagazineFree = Mag;
			}
			Holder->Mags[Slot] = NULL;
		}

		// recycle the holder itself
		memset(Holder->Mags, 0, sizeof(Holder->Mags));
		Holder->Epoch = 0;
		Holder->RecycleNext = GlobalHolderFree;
		GlobalHolderFree = Holder;
		ReleaseSRWLockExclusive(&GlobalSlabLock);

		// no locks held
		SlabReportBad(Bad, BadCount);
		if (InternalErrors != 0)
		{
			Memory_Report("[MEMORY][SLAB] internal: %u invalid magazine pointer(s) during thread exit",
				(unsigned)InternalErrors);
		}
	}
}

static void SlabEnsureFls()
{
	if ((I32)MEMORY_ACQ_LOAD32(&GlobalFlsIndex) < 0)
	{
		AcquireSRWLockExclusive(&GlobalSlabLock);
		if ((I32)MEMORY_ACQ_LOAD32(&GlobalFlsIndex) < 0)
		{
			// FLS_OUT_OF_INDEXES (0xFFFFFFFF) stores back as -1
			MEMORY_REL_STORE32(&GlobalFlsIndex, (U32)FlsAlloc(SlabFlsCallback));
		}
		ReleaseSRWLockExclusive(&GlobalSlabLock);
	}
}

static ThreadSlabs* SlabHolderEnsure()
{
	ThreadSlabs* Holder;
	U64 Epoch = Memory_Epoch();

	if (ThreadSlabHolder != NULL && ThreadSlabEpoch == Epoch)
	{
		return ThreadSlabHolder;
	}

	// stale TLS pointers are dropped WITHOUT dereferencing them
	ThreadSlabHolder = NULL;
	ThreadSlabEpoch = Epoch;
	SlabEnsureFls();

	if ((I32)MEMORY_ACQ_LOAD32(&GlobalFlsIndex) >= 0)
	{
		void* V = FlsGetValue((DWORD)MEMORY_ACQ_LOAD32(&GlobalFlsIndex));
		if (V != NULL)
		{
			/* The range check alone is not enough: the OS may map the new
			 * metadata region at the SAME address as the freed one, so a
			 * stale holder would pass it. Reading the holder is safe (the
			 * range is mapped); its stored epoch decides. */
			if (MemoryMeta_Contains(V)
				&& ((ThreadSlabs*)V)->Epoch == Epoch)
			{
				ThreadSlabHolder = (ThreadSlabs*)V;
				return ThreadSlabHolder;
			}
			FlsSetValue((DWORD)MEMORY_ACQ_LOAD32(&GlobalFlsIndex), NULL); // stale: abandon
		}
	}

	AcquireSRWLockExclusive(&GlobalSlabLock);
	Holder = GlobalHolderFree;
	if (Holder != NULL)
	{
		GlobalHolderFree = Holder->RecycleNext;
	}
	else
	{
		Holder = (ThreadSlabs*)MemoryMeta_Alloc(sizeof(*Holder));
	}
	if (Holder != NULL)
	{
		memset(Holder, 0, sizeof(*Holder));
		Holder->Epoch = Epoch;
		if ((I32)MEMORY_ACQ_LOAD32(&GlobalFlsIndex) >= 0)
		{
			FlsSetValue((DWORD)MEMORY_ACQ_LOAD32(&GlobalFlsIndex), Holder);
		}
	}
	ReleaseSRWLockExclusive(&GlobalSlabLock);

	ThreadSlabHolder = Holder;
	return Holder;
}

static SlabMagazine* SlabMagazineRecycle(SlabMagazine* Mag)
{
	// unlink + push to the recycle freelist (GlobalSlabLock held)
	if (Mag->AllPrev)
	{
		Mag->AllPrev->AllNext = Mag->AllNext;
	}
	else
	{
		GlobalMagazinesAll = Mag->AllNext;
	}
	if (Mag->AllNext)
	{
		Mag->AllNext->AllPrev = Mag->AllPrev;
	}
	Mag->FreeNext = GlobalMagazineFree;
	GlobalMagazineFree = Mag;
	return NULL;
}

static SlabMagazine* SlabMagazineEnsure(MemorySlab* S)
{
	ThreadSlabs* Holder = SlabHolderEnsure();
	SlabMagazine* Mag;
	U32 Slot = S->TlsSlot;
	U32 Id;
	Bool Destroyed = false;

	if (Holder == NULL)
	{
		Memory_Report("[MEMORY][SLAB] '%s' cannot allocate thread state",
			S->Node.Name);
		return NULL;
	}

	Mag = Holder->Mags[Slot];
	if (Mag != NULL && Mag->CacheId == MEMORY_ACQ_LOAD32(&GlobalSlotIds[Slot]))
	{
		return Mag; // still valid
	}

	AcquireSRWLockExclusive(&GlobalSlabLock);

	Id = MEMORY_ACQ_LOAD32(&GlobalSlotIds[Slot]);
	if (Mag != NULL)
	{
		/* stale magazine (its cache was destroyed): never drained, just
		 * recycled - its objects were already released with the cache */
		Mag = SlabMagazineRecycle(Mag);
	}
	if (Id == 0)
	{
		Destroyed = true;
	}
	else
	{
		Mag = GlobalMagazineFree;
		if (Mag != NULL)
		{
			GlobalMagazineFree = Mag->FreeNext;
		}
		else
		{
			Mag = (SlabMagazine*)MemoryMeta_Alloc(sizeof(*Mag));
		}
		if (Mag != NULL)
		{
			Mag->Owner = S;
			Mag->CacheId = Id;
			Mag->Count = 0;
			Mag->FreeNext = NULL;
			Mag->AllPrev = NULL;
			Mag->AllNext = GlobalMagazinesAll;
			if (GlobalMagazinesAll)
			{
				GlobalMagazinesAll->AllPrev = Mag;
			}
			GlobalMagazinesAll = Mag;
			Holder->Mags[Slot] = Mag;
		}
	}

	ReleaseSRWLockExclusive(&GlobalSlabLock);

	// reported with NO lock held (the sink may allocate through the memory module)
	if (Destroyed)
	{
		Memory_Report("[MEMORY][SLAB] '%s' allocator was destroyed (alloc/free after destroy)",
			S->Node.Name);
		return NULL;
	}
	if (Mag == NULL)
	{
		Memory_Report("[MEMORY][SLAB] '%s' cannot allocate a thread magazine",
			S->Node.Name);
	}
	return Mag;
}

// Shared-list exchange (cache lock held)

/* Push every magazine object onto its slab's shared free list. Poison
 * violations and internal anomalies are collected into bad/bad_n and
 * internal_errors; the caller reports AFTER the lock is released (the
 * sink must never run under a lock). */
static void SlabDrainMagazineLocked(MemorySlab* S, SlabMagazine* Mag, void* Bad[4], U32* BadCount, U32* InternalErrors)
{
	U32 I;

	*BadCount = 0;
	*InternalErrors = 0;
	for (I = 0; I < Mag->Count; ++I)
	{
		void* P = Mag->Slots[I];
		SlabHdr* H = (SlabHdr*)((UPointer)P & ~(S->SlabSize - 1));
		U32 Idx;

		if (H->Magic != MEMORY_SLAB_MAGIC || H->Cache != S)
		{
			++(*InternalErrors);
			continue;
		}

		Idx = (U32)(((U8*)P - SlabData(S, H)) / S->Stride);
		if (Idx >= H->Objects)
		{
			++(*InternalErrors);
			continue;
		}

		/* free objects must still carry the freed poison pattern; check
		 * unconditionally (a modified FIRST word is exactly the most
		 * likely corruption and must not be skipped) */
		if (!MemoryPoison_Valid(P, (ISize)S->Stride, MemoryPoisonFreed))
		{
			if (*BadCount < 4)
			{
				Bad[(*BadCount)++] = P;
			}
		}

		if (H->FreeCount == 0)
		{
			SlabPartialPush(S, H);
		}
		SlabFreeNextSet(S, H, Idx, H->FreeHead);
		H->FreeHead = Idx;
		++H->FreeCount;
	}
	Mag->Count = 0;
}

static void SlabReportBad(void* const* Bad, U32 BadCount)
{
	U32 I;
	for (I = 0; I < BadCount; ++I)
	{
		Memory_Report("[MEMORY][CORRUPT] slab object %p was written after free",
			Bad[I]);
	}
}

/* Flush HALF the magazine (the oldest half) to the shared lists so an
 * alloc/free pattern hovering at the boundary does not ping-pong between
 * full flush and full refill. */
static void SlabFlushHalf(MemorySlab* S, SlabMagazine* Mag, void* Bad[4], U32* BadCount, U32* InternalErrors)
{
	U32 Half = MEMORY_SLAB_MAGAZINE_SIZE / 2;
	U32 I;

	MEMORY_ASSERT(Mag->Count == MEMORY_SLAB_MAGAZINE_SIZE);
	*BadCount = 0;
	*InternalErrors = 0;

	for (I = 0; I < Half; ++I)
	{
		void* P = Mag->Slots[I];
		SlabHdr* H = (SlabHdr*)((UPointer)P & ~(S->SlabSize - 1));
		U32 Idx;

		if (H->Magic != MEMORY_SLAB_MAGIC || H->Cache != S)
		{
			++(*InternalErrors); // validated when it entered the magazine
			continue;
		}
		Idx = (U32)(((U8*)P - SlabData(S, H)) / S->Stride);
		if (!MemoryPoison_Valid(P, (ISize)S->Stride, MemoryPoisonFreed))
		{
			if (*BadCount < 4)
			{
				Bad[(*BadCount)++] = P;
			}
		}
		if (H->FreeCount == 0)
		{
			SlabPartialPush(S, H);
		}
		SlabFreeNextSet(S, H, Idx, H->FreeHead);
		H->FreeHead = Idx;
		++H->FreeCount;
	}
	memmove(Mag->Slots, Mag->Slots + Half,
		(Mag->Count - Half) * sizeof(Mag->Slots[0]));
	Mag->Count -= Half;
}

/* Pop objects from the shared free lists into the magazine.
 * Called with s->lock held. */
static void SlabFillFromShared(MemorySlab* S, SlabMagazine* Mag)
{
	while (Mag->Count < MEMORY_SLAB_MAGAZINE_SIZE && S->PartialHead != NULL)
	{
		SlabHdr* H = S->PartialHead; // FIFO: oldest partial first
		U8* Data = SlabData(S, H);

		while (Mag->Count < MEMORY_SLAB_MAGAZINE_SIZE
			&& H->FreeHead != MEMORY_SLAB_FREE_NONE)
		{
			U32 Idx = H->FreeHead;
			H->FreeHead = SlabFreeNextGet(S, H, Idx);
			--H->FreeCount;
			Mag->Slots[Mag->Count++] = Data + (U64)Idx * S->Stride;
		}
		if (H->FreeCount == 0)
		{
			SlabPartialUnlink(S, H);
		}
	}
}

/* Create one new slab and append it to the partial list.
 * Called with s->lock held; SILENT on failure (the caller reports after
 * releasing the lock). */
static Bool SlabGrow(MemorySlab* S)
{
	SlabHdr* H;
	U8* Base;
	U32 I;
	U32* Bm;
	U8* Data;

	Base = (U8*)MemoryChunk_Reserve((ISize)S->SlabSize, (ISize)S->SlabSize);
	if (Base == NULL)
	{
		return false;
	}
	if (!MemoryChunk_Commit(Base, (ISize)S->SlabSize))
	{
		MemoryChunk_ReleasePartial(Base, (ISize)S->SlabSize, 0); // nothing was committed
		return false;
	}

	H = (SlabHdr*)Base;
	Bm = SlabBitmap(H);
	Data = SlabData(S, H);

	memset(H, 0, sizeof(*H));
	memset(Bm, 0, S->BitmapWords * sizeof(U32));
	/* free slots (shared list AND magazines) always carry the freed
	 * poison pattern so any write-after-free is detectable */
	MemoryPoison_Fill(Data, (ISize)((U8*)Base + S->SlabSize - Data),
		MemoryPoisonFreed);

	H->Magic = MEMORY_SLAB_MAGIC;
	H->Objects = S->ObjectsPerSlab;
	H->FreeCount = S->ObjectsPerSlab;
	H->FreeHead = MEMORY_SLAB_FREE_NONE;
	H->Cache = S;

	for (I = 0; I < S->ObjectsPerSlab; ++I)
	{
		SlabFreeNextSet(S, H, I, H->FreeHead);
		H->FreeHead = I;
	}

	if (S->LoGuard == NULL || Base < S->LoGuard)
	{
		MEMORY_REL_STORE64(&S->LoGuard, (U64)(UPointer)Base);
	}
	if (Base + S->SlabSize > S->HiGuard)
	{
		MEMORY_REL_STORE64(&S->HiGuard,
			(U64)(UPointer)(Base + S->SlabSize));
	}

	SlabAllPush(S, H);
	SlabPartialPush(S, H);
	return true;
}

/* Refill the magazine from the shared free lists; creates a slab when
 * everything is empty. Called with s->lock held. */
static Bool SlabRefillMagazine(MemorySlab* S, SlabMagazine* Mag)
{
	SlabFillFromShared(S, Mag);
	if (Mag->Count > 0)
	{
		return true;
	}
	if (!SlabGrow(S))
	{
		return false;
	}
	SlabFillFromShared(S, Mag);
	return Mag->Count > 0;
}

// Validation helpers (lock-free; called on the user fast path)

/* Map a pointer to its slab header + slot index. Returns false (and
 * reports nothing - the caller reports) when the pointer is foreign. */
static Bool SlabLocate(MemorySlab* S, void* P, SlabHdr** HdrOut, U32* IdxOut)
{
	SlabHdr* H;
	U8* Data;
	UPointer Off;

	if (P < (void*)MEMORY_ACQ_LOAD64(&S->LoGuard)
		|| P >= (void*)MEMORY_ACQ_LOAD64(&S->HiGuard))
	{
		return false;
	}
	H = (SlabHdr*)((UPointer)P & ~(S->SlabSize - 1));
	if (H->Magic != MEMORY_SLAB_MAGIC || H->Cache != S)
	{
		return false;
	}
	Data = SlabData(S, H);
	if ((U8*)P < Data)
	{
		return false;
	}
	Off = (UPointer)P - (UPointer)Data;
	if (Off >= (UPointer)S->ObjectsPerSlab * S->Stride
		|| (Off % S->Stride) != 0)
	{
		return false;
	}
	*HdrOut = H;
	*IdxOut = (U32)(Off / S->Stride);
	return true;
}

// Internal implementation

static void* SlabAllocImpl(MemorySlab* S, U32 Tag, STR File, int Line)
{
	SlabMagazine* Mag;
	void* P;
	ThreadSlabs* H;

	if (S == NULL)
	{
		return NULL;
	}

	// fast magazine lookup: TLS pointer + generation id
	H = ThreadSlabHolder;
	if (MEMORY_LIKELY(H != NULL && ThreadSlabEpoch == MEMORY_ACQ_LOAD64(&GlobalSlabEpoch)))
	{
		Mag = H->Mags[S->TlsSlot];
		if (MEMORY_UNLIKELY(Mag == NULL
			|| Mag->CacheId
			!= MEMORY_ACQ_LOAD32(&GlobalSlotIds[S->TlsSlot])))
		{
			Mag = SlabMagazineEnsure(S);
		}
	}
	else
	{
		Mag = SlabMagazineEnsure(S);
	}
	if (Mag == NULL)
	{
		return NULL;
	}

	if (Mag->Count == 0)
	{
		AcquireSRWLockExclusive(&S->Lock);
		if (!SlabRefillMagazine(S, Mag))
		{
			ReleaseSRWLockExclusive(&S->Lock);
			Memory_Report("[MEMORY][SLAB] '%s' cannot grow (out of memory) loc=%s:%d",
				S->Node.Name, File ? File : "?", Line);
			return NULL;
		}
		ReleaseSRWLockExclusive(&S->Lock);
	}

	P = Mag->Slots[--Mag->Count];

	/* mark handed-to-user; the bitmap catches double frees in release
	 * builds too (one interlocked bit op) */
	{
		SlabHdr* Hd = (SlabHdr*)((UPointer)P & ~(S->SlabSize - 1));
		U32 Idx = (U32)(((U8*)P - SlabData(S, Hd)) / S->Stride);
		U32* Bm = SlabBitmap(Hd);
		if (MEMORY_BIT_SET(&Bm[Idx >> 5], Idx & 31))
		{
			Memory_Report("[MEMORY][SLAB] '%s' internal: object %p already allocated loc=%s:%d",
				S->Node.Name, P, File ? File : "?", Line);
			return NULL;
		}
	}

	MemoryPoison_CheckReuse(P, (ISize)S->Stride, File, Line, "slab object");

	MemoryStat_Alloc(&S->Stats, S->ObjectSize);
	MemoryReg_Insert(P, S->ObjectSize, Tag, File, Line, &S->Node, MemoryKindSlab);
	return P;
}

static Bool SlabFreeImpl(MemorySlab* S, void* P, STR File, int Line)
{
	SlabMagazine* Mag;
	SlabHdr* H;
	U32 Idx;
	U32* Bm;
	ThreadSlabs* Th;

	if (S == NULL || P == NULL)
	{
		return false;
	}

	// validate BEFORE anything else: header, slot alignment, index
	if (!SlabLocate(S, P, &H, &Idx))
	{
		Memory_Report("[MEMORY][SLAB] '%s' free of foreign or misaligned pointer %p loc=%s:%d",
			S->Node.Name, P, File ? File : "?", Line);
		return false;
	}

	// double-free check: the bit must currently be "allocated"
	Bm = SlabBitmap(H);
	if (!MEMORY_BIT_RESET(&Bm[Idx >> 5], Idx & 31))
	{
		Memory_Report("[MEMORY][SLAB] '%s' double free of %p loc=%s:%d",
			S->Node.Name, P, File ? File : "?", Line);
		return false;
	}

	// registry cross-check (report only; the bitmap is authoritative)
	if (!MemoryReg_Remove(P))
	{
		Memory_Report("[MEMORY][SLAB] '%s' free of untracked pointer %p (internal tracking anomaly) loc=%s:%d",
			S->Node.Name, P, File ? File : "?", Line);
	}

	MemoryPoison_Fill(P, (ISize)S->Stride, MemoryPoisonFreed);
	MemoryStat_Free(&S->Stats, S->ObjectSize);

	// push into this thread's magazine
	Th = ThreadSlabHolder;
	if (MEMORY_LIKELY(Th != NULL
		&& ThreadSlabEpoch == MEMORY_ACQ_LOAD64(&GlobalSlabEpoch)))
	{
		Mag = Th->Mags[S->TlsSlot];
		if (MEMORY_UNLIKELY(Mag == NULL
			|| Mag->CacheId
			!= MEMORY_ACQ_LOAD32(&GlobalSlotIds[S->TlsSlot])))
		{
			Mag = SlabMagazineEnsure(S);
		}
	}
	else
	{
		Mag = SlabMagazineEnsure(S);
	}

	if (Mag != NULL && Mag->Count < MEMORY_SLAB_MAGAZINE_SIZE)
	{
		Mag->Slots[Mag->Count++] = P;
		return true;
	}
	if (Mag != NULL)
	{
		// magazine full: flush the oldest half, then keep the object
		void* Bad[4];
		U32 BadCount = 0;
		U32 InternalErrors = 0;
		AcquireSRWLockExclusive(&S->Lock);
		SlabFlushHalf(S, Mag, Bad, &BadCount, &InternalErrors);
		ReleaseSRWLockExclusive(&S->Lock);
		SlabReportBad(Bad, BadCount);
		if (InternalErrors != 0)
		{
			Memory_Report("[MEMORY][SLAB] '%s' internal: %u invalid magazine pointer(s)",
				S->Node.Name, (unsigned)InternalErrors);
		}
		Mag->Slots[Mag->Count++] = P;
		return true;
	}

	// no magazine available: put it straight onto the shared list
	AcquireSRWLockExclusive(&S->Lock);
	{
		if (H->FreeCount == 0)
		{
			SlabPartialPush(S, H);
		}
		SlabFreeNextSet(S, H, Idx, H->FreeHead);
		H->FreeHead = Idx;
		++H->FreeCount;
	}
	ReleaseSRWLockExclusive(&S->Lock);
	return true;
}

// Public API

MemorySlab* MemorySlab_Create(const MemorySlabParams* Params)
{
	MemorySlabParams Local;
	MemorySlab* S;
	U64 Stride;
	U64 SlabSize;
	U32 Cap;
	U32 Words;
	U32 FreeNextBytes;
	U64 Fixed;
	U32 I;

	if (!Memory_IsInitialized())
	{
		Memory_Report("[MEMORY][SLAB] Memory_Initialize() was not called");
		return NULL;
	}
	if (Params == NULL)
	{
		Local.ObjectSize = 0;
		Local.Alignment = 0;
		Local.SlabBytes = 0;
		Local.Name = NULL;
		Params = &Local;
	}

	if (Params->ObjectSize == 0 || Params->ObjectSize > MEMORY_SLAB_MAX_OBJECT)
	{
		Memory_Report("[MEMORY][SLAB] ObjectSize %llu is invalid (max %u)",
			(unsigned long long)Params->ObjectSize,
			(unsigned)MEMORY_SLAB_MAX_OBJECT);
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
		Memory_Report("[MEMORY][SLAB] alignment %llu is invalid",
			(unsigned long long)Params->Alignment);
		return NULL;
	}

	Stride = Memory_AlignUp((U64)Params->ObjectSize, (U64)Params->Alignment);

	// slabs are power-of-two sized and aligned (header-in-slab mask)
	SlabSize = Params->SlabBytes ? (U64)Params->SlabBytes : (64ull << 10);
	if (SlabSize < MEMORY_SLAB_MIN_SLAB)
	{
		SlabSize = MEMORY_SLAB_MIN_SLAB;
	}
	SlabSize = Memory_RoundUpPow2(SlabSize);
	if (SlabSize == 0 || SlabSize > MEMORY_SLAB_MAX_SLAB)
	{
		Memory_Report("[MEMORY][SLAB] SlabBytes %llu is invalid",
			(unsigned long long)Params->SlabBytes);
		return NULL;
	}
	/* Find the largest capacity whose side arrays AND all objects fit
	 * inside the slab: data_off + cap*stride <= slab_size, where data_off
	 * = align(hdr + bitmap_words*4 + cap*freenext_bytes, alignment). The
	 * estimate is an upper bound; shrink until everything fits, growing
	 * the slab when even one object would not fit. */
	Fixed = sizeof(SlabHdr);
	Cap = 0;
	Words = 0;
	FreeNextBytes = 4;
	for (;;)
	{
		U64 Room = (SlabSize > Fixed + Params->Alignment)
			? (SlabSize - Fixed - Params->Alignment)
			: 0;
		U64 Estimate = Room / (Stride + 5);
		FreeNextBytes = Estimate > 65535 ? 4 : 2;
		Cap = Estimate > 0xFFFFFFFFu ? 0xFFFFFFFFu : (U32)Estimate;
		while (Cap >= 1)
		{
			Words = (Cap + 31) / 32;
			if (Memory_AlignUp(Fixed + (U64)Words * 4
				+ (U64)Cap * FreeNextBytes,
				(U64)Params->Alignment)
				+ (U64)Cap * Stride
				<= SlabSize)
			{
				break;
			}
			--Cap;
		}
		if (Cap >= 1)
		{
			break; // layout fits
		}
		if (SlabSize >= MEMORY_SLAB_MAX_SLAB)
		{
			Memory_Report("[MEMORY][SLAB] object of %llu bytes needs a slab larger than %u",
				(unsigned long long)Stride,
				(unsigned)MEMORY_SLAB_MAX_SLAB);
			return NULL;
		}
		SlabSize <<= 1;
	}

	// the cache struct lives in its own (page) chunk, returned at destroy
	{
		U8* Base = (U8*)MemoryChunk_Reserve(sizeof(*S), 4096);
		if (Base == NULL)
		{
			Memory_Report("[MEMORY][SLAB] cannot reserve the cache chunk");
			return NULL;
		}
		if (!MemoryChunk_Commit(Base, sizeof(*S)))
		{
			MemoryChunk_ReleasePartial(Base, sizeof(*S), 0); // nothing was committed
			return NULL;
		}
		S = (MemorySlab*)Base;
		memset(S, 0, sizeof(*S));
		S->Base = Base;
		S->BaseSpan = Memory_AlignUp(sizeof(*S), GlobalPageSize);
	}

	S->ObjectSize = Params->ObjectSize;
	S->Stride = Stride;
	S->SlabSize = SlabSize;
	S->ObjectsPerSlab = Cap;
	S->BitmapWords = Words;
	S->FreeNextBytes = FreeNextBytes;
	S->Alignment = Params->Alignment;
	S->User = Params->User;
	InitializeSRWLock(&S->Lock);

	// acquire a TLS slot + generation id
	AcquireSRWLockExclusive(&GlobalSlabLock);
	for (I = 0; I < MEMORY_MAX_SLAB_CACHES; ++I)
	{
		if (!GlobalSlotBusy[I])
		{
			GlobalSlotBusy[I] = true;
			GlobalSlabSlots[I] = S;
			S->TlsSlot = I;
			MEMORY_REL_STORE32(&GlobalSlotIds[I], GlobalNextCacheId);
			GlobalNextCacheId += 1;
			break;
		}
	}
	ReleaseSRWLockExclusive(&GlobalSlabLock);
	if (I == MEMORY_MAX_SLAB_CACHES)
	{
		Memory_Report("[MEMORY][SLAB] too many slab caches (max %d)",
			MEMORY_MAX_SLAB_CACHES);
		MemoryChunk_Release(S->Base, (ISize)S->BaseSpan);
		return NULL;
	}

	Memory_AllocatorRegister(&S->Node, MemoryKindSlab, Params->Name);
	return S;
}

void MemorySlab_Destroy(MemorySlab* S)
{
	SlabMagazine* M;
	SlabHdr* Doomed;

	if (S == NULL)
	{
		return;
	}
	if (S->Stats.LiveAllocs != 0)
	{
		Memory_Report("[MEMORY][SLAB] destroying '%s' with %llu live objects",
			S->Node.Name, (unsigned long long)S->Stats.LiveAllocs);
	}
	/* drop the registry entries of any live object now: the chunks are
	 * about to be released and their addresses reused */
	MemoryReg_PurgeOwner(&S->Node);

	/* mark the slot dead: any thread still holding a magazine of this
	 * cache drops it on next use / at exit without dereferencing it */
	AcquireSRWLockExclusive(&GlobalSlabLock);
	GlobalSlotBusy[S->TlsSlot] = false;
	GlobalSlabSlots[S->TlsSlot] = NULL;
	MEMORY_REL_STORE32(&GlobalSlotIds[S->TlsSlot], 0);

	/* drain every visible magazine of this cache (destroy is externally
	 * synchronized: no other thread is concurrently using the cache) */
	{
		void* Bad[16];
		U32 BadCount = 0;
		U32 InternalErrors = 0;
		for (M = GlobalMagazinesAll; M != NULL; )
		{
			SlabMagazine* Mnext = M->AllNext;
			if (M->Owner == S)
			{
				void* Sbad[4];
				U32 SbadCount = 0;
				U32 Sinternal = 0;
				AcquireSRWLockExclusive(&S->Lock);
				SlabDrainMagazineLocked(S, M, Sbad, &SbadCount, &Sinternal);
				ReleaseSRWLockExclusive(&S->Lock);
				InternalErrors += Sinternal;
				while (SbadCount != 0 && BadCount < 16)
				{
					Bad[BadCount++] = Sbad[--SbadCount];
				}
				M->CacheId = 0; // dead; owner thread recycles it later
			}
			M = Mnext;
		}
		ReleaseSRWLockExclusive(&GlobalSlabLock);
		SlabReportBad(Bad, BadCount);
		if (InternalErrors != 0)
		{
			Memory_Report("[MEMORY][SLAB] '%s' internal: %u invalid magazine pointer(s) during destroy",
				S->Node.Name, (unsigned)InternalErrors);
		}
	}

	/* unlink every slab under the lock, thread them on a local list, then
	 * release the chunks AFTER unlocking (the release path reports, and
	 * reports must never run under a lock) */
	Doomed = NULL;
	AcquireSRWLockExclusive(&S->Lock);
	while (S->SlabsHead != NULL)
	{
		SlabHdr* H = S->SlabsHead;
		SlabAllUnlink(S, H);
		if (H->FreeCount > 0)
		{
			SlabPartialUnlink(S, H); // in the partial list
		}
		H->AllNext = Doomed;
		Doomed = H;
	}
	ReleaseSRWLockExclusive(&S->Lock);

	while (Doomed != NULL)
	{
		SlabHdr* Next = Doomed->AllNext;
		MemoryChunk_Release(Doomed, (ISize)S->SlabSize); // headers included
		Doomed = Next;
	}

	Memory_AllocatorUnregister(&S->Node);
	MemoryChunk_Release(S->Base, (ISize)S->BaseSpan);
}

void MemorySlab_Trim(MemorySlab* S, U32 KeepEmpty)
{
	SlabHdr* H;
	SlabHdr* Doomed;
	U32 Kept = 0;
	U32 Released = 0;

	if (S == NULL)
	{
		return;
	}

	Doomed = NULL;
	AcquireSRWLockExclusive(&S->Lock);

	H = S->SlabsHead;
	while (H != NULL)
	{
		SlabHdr* Next = H->AllNext;
		/* fully free = every object is on the shared list (none is in a
		 * magazine or with the user) */
		if (H->FreeCount == H->Objects)
		{
			if (Kept < KeepEmpty)
			{
				++Kept;
			}
			else
			{
				SlabAllUnlink(S, H);
				SlabPartialUnlink(S, H);
				H->AllNext = Doomed;
				Doomed = H;
				++Released;
			}
		}
		H = Next;
	}

	ReleaseSRWLockExclusive(&S->Lock);

	/* release outside the lock: O(1) per slab, and the release path is
	 * free to report */
	while (Doomed != NULL)
	{
		SlabHdr* Next = Doomed->AllNext;
		MemoryChunk_Release(Doomed, (ISize)S->SlabSize);
		Doomed = Next;
	}

	if (Released != 0)
	{
		Memory_Report("[MEMORY][SLAB] '%s' trim released %u slab(s)",
			S->Node.Name, (unsigned)Released);
	}
}

void MemorySlab_ThreadDetach()
{
	ThreadSlabs* Holder = ThreadSlabHolder;
	U32 Slot;

	if (Holder == NULL || ThreadSlabEpoch != Memory_Epoch())
	{
		ThreadSlabHolder = NULL; // stale: drop without touching
		return;
	}

	for (Slot = 0; Slot < MEMORY_MAX_SLAB_CACHES; ++Slot)
	{
		SlabMagazine* Mag = Holder->Mags[Slot];
		U32 Id;
		MemorySlab* S = NULL;
		void* Bad[4];
		U32 BadCount = 0;
		U32 InternalErrors = 0;

		if (Mag == NULL)
		{
			continue;
		}

		AcquireSRWLockExclusive(&GlobalSlabLock);
		Id = MEMORY_ACQ_LOAD32(&GlobalSlotIds[Slot]);
		if (Id != 0 && Mag->CacheId == Id)
		{
			S = GlobalSlabSlots[Slot];
		}
		ReleaseSRWLockExclusive(&GlobalSlabLock);

		if (S != NULL)
		{
			AcquireSRWLockExclusive(&S->Lock);
			SlabDrainMagazineLocked(S, Mag, Bad, &BadCount, &InternalErrors);
			ReleaseSRWLockExclusive(&S->Lock);
		}

		AcquireSRWLockExclusive(&GlobalSlabLock);
		if (MemoryMeta_Contains(Mag))
		{
			SlabMagazineRecycle(Mag);
		}
		Holder->Mags[Slot] = NULL;
		ReleaseSRWLockExclusive(&GlobalSlabLock);

		SlabReportBad(Bad, BadCount);
		if (InternalErrors != 0)
		{
			Memory_Report("[MEMORY][SLAB] '%s' internal: %u invalid magazine pointer(s) during detach",
				S ? S->Node.Name : "?", (unsigned)InternalErrors);
		}
	}
}

void MemorySlab_GetStats(MemorySlab* S, MemoryStats* Out)
{
	if (S == NULL)
	{
		if (Out)
		{
			memset(Out, 0, sizeof(*Out));
		}
		return;
	}
	MemoryStat_Read(&S->Stats, Out);
}

void* MemorySlab_GetUser(const MemorySlab* Slab)
{
	return Slab ? Slab->User : NULL;
}

void MemorySlab_GetSpan(const MemorySlab* S, void** Lo, void** Hi)
{
	if (Lo)
	{
		*Lo = S ? (void*)MEMORY_ACQ_LOAD64(&S->LoGuard) : NULL;
	}
	if (Hi)
	{
		*Hi = S ? (void*)MEMORY_ACQ_LOAD64(&S->HiGuard) : NULL;
	}
}

ISize MemorySlab_GetSlabSize(const MemorySlab* S)
{
	return S ? (ISize)S->SlabSize : 0;
}

Bool MemorySlab_Owns(const MemorySlab* S, const void* P)
{
	SlabHdr* H;
	U32 Idx;

	if (S == NULL || P == NULL)
	{
		return false;
	}
	return SlabLocate((MemorySlab*)S, (void*)P, &H, &Idx);
}

MemorySlab* MemorySlab_OwnerAt(const void* Ptr, U64 SlabSize)
{
	SlabHdr* H;

	if (Ptr == NULL || SlabSize == 0 || !Memory_IsPow2(SlabSize))
	{
		return NULL;
	}
	H = (SlabHdr*)((UPointer)Ptr & ~(UPointer)(SlabSize - 1));
	if (H->Magic != MEMORY_SLAB_MAGIC)
	{
		return NULL;
	}
	return H->Cache;
}

// Debug facade: both symbol sets are always exported

void* MemorySlab_AllocDbg(MemorySlab* S, U32 Tag, STR File, int Line)
{
	return SlabAllocImpl(S, Tag, File, Line);
}

Bool MemorySlab_FreeDbg(MemorySlab* S, void* P, STR File, int Line)
{
	return SlabFreeImpl(S, P, File, Line);
}

void* MemorySlab_Alloc(MemorySlab* S, U32 Tag)
{
	return SlabAllocImpl(S, Tag, NULL, 0);
}

Bool MemorySlab_Free(MemorySlab* S, void* P)
{
	return SlabFreeImpl(S, P, NULL, 0);
}
