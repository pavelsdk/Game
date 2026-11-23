/*
 MemoryLinear.c - linear / frame allocator (bump pointer with mark & rewind).

 The workhorse for per-frame scratch memory: allocation is one atomic
 compare-and-swap loop that bounds-checks BEFORE committing the bump, so
 the arena can never hand out overlapping ranges (a failure never rolls
 the top back: another thread may have allocated in between). Aligned
 allocations may leave small holes below the aligned result - the standard
 trade-off of linear allocators. Memory is never returned per allocation;
 instead the owner rewinds to a mark taken with MemoryLinear_Mark(), or resets
 the whole arena.

 Pages are committed lazily in 64 KiB steps (a prefix of the region, so no
 bitmap is needed) and MemoryLinear_Trim() decommits everything above the
 current top. Rewinding poisons the discarded range (0xDEADBEEF) so
 use-after-rewind writes are caught by the next allocation's poison check.

 The control struct lives in its own page chunk (NOT in the shared 4 MiB
 metadata region, which never frees: a per-frame create/destroy cycle
 would exhaust it after ~29k cycles) and the arena chunk is reserved
 64 KiB aligned so that offset alignment equals address alignment for
 every alignment the allocator supports (<= 64 KiB).

 Thread safety: allocation is lock-free and safe from any thread. Rewind,
 reset and trim must be externally synchronized with allocations beyond
 the mark (in practice: only the owning thread rewinds/trims, at a frame
 boundary). Linear allocations are not individually tracked in the leak
 registry - a frame allocator that outlives its frame is a usage bug, and
 the allocator shows up in the shutdown report instead.
*/

#include "MemoryInternal.h"

typedef struct MemoryLinear
{
	MemoryAllocatorNode Node;
	SRWLOCK CommitLock; // guards the commit frontier
	U8* SelfBase; // struct chunk (released at destroy)
	U64 SelfSpan;
	U8* Base; // arena chunk start (64 KiB aligned)
	U64 Size; // page-rounded reservation
	volatile U64 Committed; // committed prefix (atomic, grows)
	MEMORY_CACHE_ALIGN volatile U64 Top; // bump offset (own cache line)
	MemoryStatsCore Stats;
} MemoryLinear;

/* Commit enough of the prefix to cover [0, need). Returns false when the
 * process is out of commit; the failure is reported by the caller (this
 * function may hold commit_lock, and reports must never run under a
 * lock). */
static Bool LinearEnsureCommitted(MemoryLinear* L, U64 Need, U64* WantOut)
{
	Bool Ok = true;

	*WantOut = 0;
	if (Need <= MEMORY_ACQ_LOAD64(&L->Committed))
	{
		return true; // fast unlocked check (committed only grows)
	}

	AcquireSRWLockExclusive(&L->CommitLock);
	{
		U64 Want = Memory_AlignUp(Need, 65536);
		if (Want > L->Size)
		{
			Want = L->Size;
		}
		if (Want > L->Committed
			&& !MemoryChunk_Commit(L->Base + L->Committed,
				(ISize)(Want - L->Committed)))
		{
			Ok = false;
		}
		else if (Want > L->Committed)
		{
			MEMORY_REL_STORE64(&L->Committed, Want);
		}
		*WantOut = Want;
	}
	ReleaseSRWLockExclusive(&L->CommitLock);
	return Ok;
}

// Public API

MemoryLinear* MemoryLinear_Create(const MemoryLinearParams* Params)
{
	MemoryLinearParams Local;
	MemoryLinear* L;
	U8* SelfChunk;
	U64 SelfSpan;
	U8* Chunk;
	U64 Size;

	if (!Memory_IsInitialized())
	{
		Memory_Report("[MEMORY][LINEAR] Memory_Initialize() was not called");
		return NULL;
	}
	if (Params == NULL)
	{
		Local.SizeBytes = 0;
		Local.Name = NULL;
		Params = &Local;
	}

	Size = Params->SizeBytes ? (U64)Params->SizeBytes : (256ull << 20);
	if (Size < GlobalPageSize)
	{
		Size = GlobalPageSize;
	}
	Size = Memory_AlignUp(Size, GlobalPageSize);
	if (Size > (1ull << 44))
	{
		Memory_Report("[MEMORY][LINEAR] SizeBytes %llu is unreasonable",
			(unsigned long long)Params->SizeBytes);
		return NULL;
	}

	// the control struct lives in its own chunk, returned at destroy
	SelfSpan = Memory_AlignUp(sizeof(*L), GlobalPageSize);
	SelfChunk = (U8*)MemoryChunk_Reserve((ISize)SelfSpan, 4096);
	if (SelfChunk == NULL)
	{
		Memory_Report("[MEMORY][LINEAR] cannot reserve %llu bytes", (unsigned long long)SelfSpan);
		return NULL;
	}
	if (!MemoryChunk_Commit(SelfChunk, (ISize)SelfSpan))
	{
		MemoryChunk_ReleasePartial(SelfChunk, (ISize)SelfSpan, 0); // nothing was committed
		return NULL;
	}

	L = (MemoryLinear*)SelfChunk;
	memset(L, 0, sizeof(*L));
	L->SelfBase = SelfChunk;
	L->SelfSpan = SelfSpan;

	/* the arena chunk is 64 KiB aligned so an alignment applied to the
	 * OFFSET equals the same alignment of the absolute ADDRESS for every
	 * supported alignment (<= 64 KiB) */
	Chunk = (U8*)MemoryChunk_Reserve((ISize)Size, 65536);
	if (Chunk == NULL)
	{
		Memory_Report("[MEMORY][LINEAR] cannot reserve %llu bytes", Size);
		MemoryChunk_Release(SelfChunk, (ISize)SelfSpan);
		return NULL;
	}
	L->Base = Chunk;
	L->Size = Size;
	InitializeSRWLock(&L->CommitLock);

	Memory_AllocatorRegister(&L->Node, MemoryKindLinear, Params->Name);
	return L;
}

void MemoryLinear_Destroy(MemoryLinear* L)
{
	if (L == NULL)
	{
		return;
	}
	if (MEMORY_ACQ_LOAD64(&L->Top) != 0)
	{
		Memory_Report("[MEMORY][LINEAR] destroying '%s' with %llu bytes still bumped (missing rewind/reset?)",
			L->Node.Name, (unsigned long long)L->Top);
	}
	Memory_AllocatorUnregister(&L->Node);
	MemoryChunk_ReleasePartial(L->Base, (ISize)L->Size, L->Committed);
	MemoryChunk_Release(L->SelfBase, (ISize)L->SelfSpan);
}

void* MemoryLinear_Alloc(MemoryLinear* L, ISize Size)
{
	return MemoryLinear_AllocAligned(L, Size, 16);
}

void* MemoryLinear_AllocAligned(MemoryLinear* L, ISize Size, ISize Alignment)
{
	U64 Padded;
	U64 Off;
	U64 Want = 0;

	if (L == NULL || Size == 0)
	{
		return NULL;
	}
	if (Alignment == 0)
	{
		Alignment = MEMORY_DEFAULT_ALIGNMENT;
	}
	if (!Memory_IsPow2((U64)Alignment) || Alignment > 65536)
	{
		Memory_Report("[MEMORY][LINEAR] '%s' alignment %llu is invalid",
			L->Node.Name, (unsigned long long)Alignment);
		return NULL;
	}
	if ((U64)Size > L->Size)
	{
		Memory_Report("[MEMORY][LINEAR] '%s' request of %llu bytes exceeds the %llu byte arena",
			L->Node.Name, (unsigned long long)Size,
			(unsigned long long)L->Size);
		return NULL;
	}

	Padded = Memory_AlignUp((U64)Size, 16);

	/* One CAS loop for every request: the bounds are checked BEFORE the
	 * bump is committed, and a failure never rolls the top back (with
	 * XADD + rollback, a concurrent allocation between the bump and the
	 * rollback would drop the top below live allocations and hand out
	 * overlapping memory). The skip between cur and the aligned result
	 * is lost (documented trade-off). */
	for (;;)
	{
		U64 Cur = MEMORY_LOAD64(&L->Top);
		U64 Next;

		Off = (Alignment > 16) ? Memory_AlignUp(Cur, (U64)Alignment) : Cur;
		Next = Off + Padded;
		if (Next < Off || Next > L->Size)
		{
			Memory_Report("[MEMORY][LINEAR] '%s' exhausted (%llu bytes)",
				L->Node.Name, (unsigned long long)L->Size);
			return NULL;
		}
		if (MEMORY_CAS64(&L->Top, Next, Cur) == Cur)
		{
			break;
		}
	}

	if (!LinearEnsureCommitted(L, Off + Padded, &Want))
	{
		/* no rollback: the abandoned range stays skipped until the next
		 * rewind/reset (top is monotonic, so it is never handed out) */
		Memory_Report("[MEMORY][LINEAR] '%s' commit failed at %llu/%llu bytes",
			L->Node.Name, (unsigned long long)Want,
			(unsigned long long)L->Size);
		return NULL;
	}

	/* write-after-rewind detection: the handed-out range must carry the
	 * fresh or the freed poison pattern (mixed is legal: a page-straddling
	 * range may have been committed at different times) */
	MemoryPoison_CheckReuse(L->Base + Off, (ISize)Padded, NULL, 0, "linear block");

	MemoryStat_Alloc(&L->Stats, Size);
	return L->Base + Off;
}

U64 MemoryLinear_Mark(MemoryLinear* L)
{
	if (L == NULL)
	{
		return 0;
	}
	return MEMORY_ACQ_LOAD64(&L->Top);
}

void MemoryLinear_RewindTo(MemoryLinear* L, U64 Mark)
{
	U64 OldTop;
	U64 PoisonEnd;

	if (L == NULL || Mark > L->Size)
	{
		return;
	}
	OldTop = MEMORY_ACQ_LOAD64(&L->Top);
	if (Mark > OldTop)
	{
		return; // rewinding forward is a no-op
	}

	/* poison the discarded range before it becomes allocatable again - but
	 * only the committed prefix: a failed commit can leave the top beyond
	 * the committed frontier, and writing there would fault */
	PoisonEnd = MEMORY_ACQ_LOAD64(&L->Committed);
	if (PoisonEnd > OldTop)
	{
		PoisonEnd = OldTop;
	}
	if (Mark < PoisonEnd)
	{
		MemoryPoison_Fill(L->Base + Mark, (ISize)(PoisonEnd - Mark), MemoryPoisonFreed);
	}

	MEMORY_REL_STORE64(&L->Top, Mark);
	if (GlobalFeatures.Stats)
	{
		MEMORY_REL_STORE64(&L->Stats.LiveAllocs, 0);
		MEMORY_REL_STORE64(&L->Stats.LiveBytes, 0);
	}
}

void MemoryLinear_Reset(MemoryLinear* L)
{
	MemoryLinear_RewindTo(L, 0);
}

void MemoryLinear_Trim(MemoryLinear* L)
{
	U64 Keep;
	U64 Top;

	if (L == NULL)
	{
		return;
	}
	AcquireSRWLockExclusive(&L->CommitLock);
	Top = MEMORY_ACQ_LOAD64(&L->Top);
	Keep = Memory_AlignUp(Top + 1, GlobalPageSize); // page containing top
	if (Keep > L->Size)
	{
		Keep = L->Size;
	}
	if (Keep < L->Committed)
	{
		MemoryChunk_Decommit(L->Base + Keep, (ISize)(L->Committed - Keep));
		MEMORY_REL_STORE64(&L->Committed, Keep);
	}
	ReleaseSRWLockExclusive(&L->CommitLock);
}

void MemoryLinear_GetStats(MemoryLinear* L, MemoryStats* Out)
{
	if (L == NULL)
	{
		if (Out)
		{
			memset(Out, 0, sizeof(*Out));
		}
		return;
	}
	MemoryStat_Read(&L->Stats, Out);
	if (Out)
	{
		// linear "bytes" reflect the bump offset, not frees
		Out->LiveBytes = MEMORY_ACQ_LOAD64(&L->Top);
		if (Out->LiveBytes > Out->PeakBytes)
		{
			Out->PeakBytes = Out->LiveBytes;
		}
	}
}
