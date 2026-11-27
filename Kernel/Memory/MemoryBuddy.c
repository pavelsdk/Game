/*
 Power-of-two buddy allocator over one lazily-committed arena.

 Design: headerless blocks + a per-node "largest free block" segment tree
 (one byte per tree node, heap-indexed from 1).

   val[i] = log2 of the largest free block inside node i's subtree,
			or 255 when the subtree has no free space (fully busy).

 Consequences:
   * zero per-allocation overhead - the returned pointer is the raw block,
	 aligned to its own (power-of-two) size, hence at least MinBlock bytes;
   * O(log n) alloc/free with exact coalescing;
   * frees can be validated exactly: the freed node must be "allocated"
	 (val == 255 with non-busy children), catching bad sizes, double frees
	 and misaligned pointers without any header.

 The whole allocator - arena, control struct, segment tree and page bitmap
 - lives in ONE chunk of the central reservation: the arena sits at the
 chunk start (aligned to the arena size, so every block is naturally
 aligned to its size) and the metadata follows it, so destroying the
 allocator returns everything at once.

 Memory policy: only ceil(size/page) pages are committed per allocation
 (not the power-of-two-rounded block size). A free that produces a fully
 free region of 64 KiB or more first feeds a small retention queue
 (MEMORY_BUDDY_DECOMMIT_BUDGET); the queue is decommitted in bulk once the
 budget is exceeded, so tight alloc/free loops no longer pay VirtualFree,
 recommit and zero-fill on every iteration while the footprint still
 tracks live data. Allocation picks the smallest sufficient subtree (best
 fit) so exact-fit blocks are not split needlessly.
*/

#include "MemoryInternal.h"

/* The public header maps the plain names to the Dbg variants when
 * MEMORY_DEBUG is on; undo that here so this TU can define the real
 * (unmapped) entry points. Both symbol sets are always exported. */
#undef MemoryBuddy_Alloc
#undef MemoryBuddy_AllocAligned
#undef MemoryBuddy_Free
#undef MemoryBuddy_FreeAligned

#define MEMORY_BUDDY_NONE 255u
#define MEMORY_BUDDY_DECOMMIT_MIN (64u * 1024u) // retain/decommit regions >= this
#define MEMORY_BUDDY_DECOMMIT_QUEUE 8           // max retained regions
#define MEMORY_BUDDY_DECOMMIT_BUDGET (4u << 20) // max retained bytes
#define MEMORY_BUDDY_MAX_DEPTH 26               // segment tree <= 128 MiB

typedef struct BuddyPending
{
	U64 Off;
	U64 Size;
} BuddyPending;

typedef struct MemoryBuddy
{
	MemoryAllocatorNode Node;
	SRWLOCK Lock;
	U8* Base; // arena base (arena-size aligned)
	U64 Arena;
	U64 MinBlock;
	U32 RootLog; // log2(arena)
	U32 MinLog; // log2(min_block)
	U32 DepthMax; // root_log - min_log
	U32 PageLog;
	U8* Val; // segment tree, index 1 is the root
	U32* PageWords; // committed-page bitmap
	ISize PageWordCount;
	U8* Meta; // chunk start (arena == base)
	U64 MetaSpan; // bytes after the arena, page-rounded
	BuddyPending Pending[MEMORY_BUDDY_DECOMMIT_QUEUE]; // free regions retained
	U32 PendingCount;
	U64 PendingBytes;
	MemoryStatsCore Stats;
} MemoryBuddy;

// Tree helpers

// log2 of the block size covered by tree node i
static inline U32 BuddyNodeLog(const MemoryBuddy* B, U32 I)
{
	return B->RootLog - Memory_Log2U64(I);
}

// Recompute val[] from `node` upwards (coalescing included).
static void BuddyUpdateUp(MemoryBuddy* B, U32 Node)
{
	U32 A = Node >> 1;
	while (A >= 1)
	{
		U32 L = A << 1;
		U32 R = L | 1;
		U32 Vl = B->Val[L];
		U32 Vr = B->Val[R];
		U32 ALog = BuddyNodeLog(B, A);
		U32 Nv;

		if (Vl == MEMORY_BUDDY_NONE && Vr == MEMORY_BUDDY_NONE)
		{
			Nv = MEMORY_BUDDY_NONE;
		}
		else if (Vl == ALog - 1 && Vr == ALog - 1)
		{
			// both children fully free: they coalesce into this node
			Nv = ALog;
		}
		else
		{
			U32 Mx = 0;
			if (Vl != MEMORY_BUDDY_NONE && Vl > Mx)
			{
				Mx = Vl;
			}
			if (Vr != MEMORY_BUDDY_NONE && Vr > Mx)
			{
				Mx = Vr;
			}
			Nv = Mx;
		}
		B->Val[A] = (U8)Nv;
		A >>= 1;
	}
}

/* Decommit every committed page inside the free block [off, off+size).
 * The range is rounded to whole pages (start up, end down) so a non page
 * aligned caller can never decommit a page that is partially live. Called
 * with b->lock held. */
static void BuddyDecommitFree(MemoryBuddy* B, U64 Off, U64 Size)
{
	ISize FirstPage = (ISize)((Off + (U64)GlobalPageSize - 1) >> B->PageLog);
	ISize Pages = (ISize)(((Off + Size) & ~((U64)GlobalPageSize - 1)) >> B->PageLog) - FirstPage;
	ISize Pi = 0;

	if (Pages <= 0)
	{
		return;
	}

	while (Pi < Pages)
	{
		ISize P = FirstPage + Pi;
		if ((B->PageWords[P >> 5] & (1U << (P & 31))) == 0)
		{
			++Pi;
			continue;
		}
		// run of committed pages
		{
			ISize Run = Pi;
			U64 Bytes;
			while (Pi < Pages)
			{
				P = FirstPage + Pi;
				if ((B->PageWords[P >> 5] & (1U << (P & 31))) == 0)
				{
					break;
				}
				++Pi;
			}
			MemoryChunk_ClearPageRange(B->PageWords, FirstPage + Run, Pi - Run, &Bytes);
			MemoryChunk_Decommit(B->Base + (FirstPage + Run) * GlobalPageSize,
				(Pi - Run) * GlobalPageSize);
		}
	}
}

/* Retention queue: fully free >= 64 KiB regions stay committed until the
 * byte budget is exceeded, then they are decommitted in bulk. Called with
 * b->lock held. */
static void BuddyPendingFlush(MemoryBuddy* B)
{
	U32 I;
	for (I = 0; I < B->PendingCount; ++I)
	{
		BuddyDecommitFree(B, B->Pending[I].Off, B->Pending[I].Size);
	}
	B->PendingCount = 0;
	B->PendingBytes = 0;
}

static void BuddyPendingAdd(MemoryBuddy* B, U64 Off, U64 Size)
{
	if (B->PendingCount < MEMORY_BUDDY_DECOMMIT_QUEUE
		&& B->PendingBytes + Size <= MEMORY_BUDDY_DECOMMIT_BUDGET)
	{
		B->Pending[B->PendingCount].Off = Off;
		B->Pending[B->PendingCount].Size = Size;
		++B->PendingCount;
		B->PendingBytes += Size;
		return;
	}
	/* queue full or the budget would be exceeded: decommit what is
	 * queued, then retain the new region if it fits the emptied queue
	 * (a single region larger than the budget is decommitted at once so
	 * the footprint still tracks live data) */
	BuddyPendingFlush(B);
	if (Size <= MEMORY_BUDDY_DECOMMIT_BUDGET)
	{
		B->Pending[B->PendingCount].Off = Off;
		B->Pending[B->PendingCount].Size = Size;
		++B->PendingCount;
		B->PendingBytes += Size;
	}
	else
	{
		BuddyDecommitFree(B, Off, Size);
	}
}

/* Remove [off, off+size) from the retention queue (it is being carved
 * up); leftover tails that are still fully free and >= 64 KiB are
 * re-queued (or decommitted directly when the queue is full). Called with
 * b->lock held. */
static void BuddyPendingCarve(MemoryBuddy* B, U64 Off, U64 Size)
{
	U32 I = 0;
	while (I < B->PendingCount)
	{
		BuddyPending* E = &B->Pending[I];
		U64 EOff = E->Off; // saved: the swap-remove below overwrites the slot
		U64 EEnd = E->Off + E->Size;
		U64 CEnd = Off + Size;
		U64 LeftSize = (Off > EOff) ? Off - EOff : 0;
		U64 RightSize = (EEnd > CEnd) ? EEnd - CEnd : 0;

		if (EEnd <= Off || CEnd <= EOff)
		{
			++I; // no overlap
			continue;
		}

		B->PendingBytes -= E->Size;
		*E = B->Pending[--B->PendingCount]; // swap-remove; re-check i
		{
			// tails are re-queued on whole pages only: the partial pages
			// around the carved range may hold the new live allocation
			U64 LeftEnd = Off & ~((U64)GlobalPageSize - 1);
			U64 RightStart = (CEnd + (U64)GlobalPageSize - 1) & ~((U64)GlobalPageSize - 1);

			LeftSize = LeftEnd > EOff ? LeftEnd - EOff : 0;
			RightSize = EEnd > RightStart ? EEnd - RightStart : 0;
			if (LeftSize >= MEMORY_BUDDY_DECOMMIT_MIN)
			{
				BuddyPendingAdd(B, EOff, LeftSize);
			}
			if (RightSize >= MEMORY_BUDDY_DECOMMIT_MIN)
			{
				BuddyPendingAdd(B, RightStart, RightSize);
			}
		}
	}
}

// Internal implementation

/* Effective block size for (size, alignment): a power of two that is
 * >= size, >= min_block and >= alignment. Returns 0 when impossible.
 * Huge sizes are rejected BEFORE any rounding (RoundUpPow2 would
 * overflow and hang a naive loop). */
static U64 BuddyEffective(const MemoryBuddy* B, ISize Size, ISize Alignment, U64* EffOut)
{
	U64 Eff;

	if (Size == 0 || (U64)Size > B->Arena)
	{
		return 0; // covers (ISize)-1 and friends without rounding
	}
	if (Alignment != 0 && !Memory_IsPow2((U64)Alignment))
	{
		return 0;
	}
	if (Alignment == 0)
	{
		Alignment = MEMORY_DEFAULT_ALIGNMENT;
	}
	if ((U64)Alignment > B->Arena)
	{
		return 0;
	}

	Eff = (U64)Size > B->MinBlock ? (U64)Size : B->MinBlock;
	if (Eff > ((U64)1 << 63))
	{
		return 0; // RoundUpPow2 would overflow
	}
	Eff = Memory_RoundUpPow2(Eff);
	if (Eff == 0 || Eff > B->Arena)
	{
		return 0;
	}
	if ((U64)Alignment > Eff)
	{
		Eff = (U64)Alignment; // both powers of two
	}
	*EffOut = Eff;
	return Eff;
}

static void* BuddyAllocImpl(MemoryBuddy* B, ISize Size, ISize Alignment, U32 Tag, STR File, int Line)
{
	U64 Eff = 0;
	U64 Size4;
	U32 K;
	U32 Node;
	U64 Offset;
	U8* Out;
	ISize FirstPage;
	ISize PageCount;

	if (B == NULL || Size == 0)
	{
		Memory_Report("[MEMORY][BUDDY] invalid alloc (b=%p size=%llu)",
			(void*)B, (unsigned long long)Size);
		return NULL;
	}
	if (BuddyEffective(B, Size, Alignment, &Eff) == 0)
	{
		Memory_Report("[MEMORY][BUDDY] '%s' cannot satisfy size=%llu align=%llu loc=%s:%d",
			B->Node.Name, (unsigned long long)Size,
			(unsigned long long)(Alignment ? Alignment : 16),
			File ? File : "?", Line);
		return NULL;
	}
	K = Memory_Log2U64(Eff);

	AcquireSRWLockExclusive(&B->Lock);

	if (B->Val[1] == MEMORY_BUDDY_NONE || B->Val[1] < K)
	{
		U32 Largest = (B->Val[1] == MEMORY_BUDDY_NONE) ? 0 : B->Val[1];
		ReleaseSRWLockExclusive(&B->Lock);
		Memory_Report("[MEMORY][BUDDY] '%s' out of space for %llu bytes (largest free block: %llu) loc=%s:%d",
			B->Node.Name, (unsigned long long)Eff,
			(unsigned long long)((U64)1 << Largest),
			File ? File : "?", Line);
		return NULL;
	}

	/* descend, splitting fully-free nodes on the way down; prefer the
	 * SMALLER sufficient child (best fit: an exact fit is taken before a
	 * splittable bigger block) */
	Node = 1;
	{
		U32 M = B->RootLog;
		while (M > K)
		{
			U32 L = Node << 1;
			U32 R = L | 1;
			U32 Vl = B->Val[L];
			U32 Vr = B->Val[R];
			int LeftOk = (Vl != MEMORY_BUDDY_NONE && Vl >= K);
			int RightOk = (Vr != MEMORY_BUDDY_NONE && Vr >= K);
			U32 Child;

			if (LeftOk && (!RightOk || Vl <= Vr))
			{
				Child = L;
			}
			else
			{
				Child = R; // invariant: at least one child is sufficient
			}

			if (B->Val[Child] == M - 1 && M - 1 > K)
			{
				/* child is free-whole and larger than needed: split it.
				 * Both halves are free-whole of size 2^(m-2). */
				B->Val[Child << 1] = (U8)(M - 2);
				B->Val[(Child << 1) | 1] = (U8)(M - 2);
				B->Val[Child] = (U8)(M - 2);
			}
			Node = Child;
			--M;
		}
	}

	// node is free-whole at size 2^k: take it
	B->Val[Node] = (U8)MEMORY_BUDDY_NONE;
	BuddyUpdateUp(B, Node);

	Offset = (U64)(Node - (1U << (B->RootLog - K))) << K;
	Out = B->Base + Offset;

	/* the block leaves the fully-free state: drop it from the retention
	 * queue so a later flush can never decommit live pages */
	BuddyPendingCarve(B, Offset, Eff);

	// commit only the requested span (page-rounded), not eff
	Size4 = Memory_AlignUp((U64)Size, 4);
	FirstPage = (ISize)(Offset >> B->PageLog);
	PageCount = (ISize)(((Offset + Size4 + GlobalPageSize - 1)
		>> B->PageLog) - FirstPage);
	if (!MemoryChunk_CommitPageRange(B->Base, FirstPage, PageCount,
		B->PageWords, B->PageWordCount))
	{
		/* out of physical memory: roll the tree change back (report after
		 * the lock is released) */
		B->Val[Node] = (U8)K;
		BuddyUpdateUp(B, Node);
		ReleaseSRWLockExclusive(&B->Lock);
		Memory_Report("[MEMORY][BUDDY] '%s' commit failed for %llu bytes (out of memory?) loc=%s:%d",
			B->Node.Name, (unsigned long long)Size,
			File ? File : "?", Line);
		return NULL;
	}

	ReleaseSRWLockExclusive(&B->Lock);

	/* poison verification outside the lock: the block is exclusively
	 * ours; a page-straddling block may mix FRESH and FREED. The check
	 * span is covered by the committed pages by construction. */
	MemoryPoison_CheckReuse(Out, (ISize)Size4, File, Line, "buddy block");

	MemoryStat_Alloc(&B->Stats, Eff);
	MemoryReg_Insert(Out, Size, Tag, File, Line, &B->Node, MemoryKindBuddy);
	return Out;
}

static Bool BuddyFreeImpl(MemoryBuddy* B, void* P, ISize Size, ISize Alignment, STR File, int Line)
{
	U64 Eff = 0;
	U64 Off;
	U32 K;
	U32 Depth;
	U32 Node;
	ISize FirstPage;
	ISize MaxPages;
	Bool Untracked = false;

	if (B == NULL || P == NULL)
	{
		return false;
	}
	if (BuddyEffective(B, Size, Alignment, &Eff) == 0)
	{
		Memory_Report("[MEMORY][BUDDY] '%s' invalid free size=%llu ptr=%p loc=%s:%d",
			B->Node.Name, (unsigned long long)Size, P,
			File ? File : "?", Line);
		return false;
	}
	K = Memory_Log2U64(Eff);

	Off = (U64)((U8*)P - B->Base);
	if (P < (void*)B->Base || Off >= B->Arena || (Off & (Eff - 1)) != 0)
	{
		Memory_Report("[MEMORY][BUDDY] '%s' foreign or misaligned pointer %p loc=%s:%d",
			B->Node.Name, P, File ? File : "?", Line);
		return false;
	}

	AcquireSRWLockExclusive(&B->Lock);

	Depth = B->RootLog - K;
	Node = (U32)((1U << Depth) + (U32)(Off >> K));

	/* validate BEFORE touching the tree so a rejected free leaves no
	 * side effects; the tree is the authoritative allocation state */
	if (B->Val[Node] != MEMORY_BUDDY_NONE)
	{
		ReleaseSRWLockExclusive(&B->Lock);
		Memory_Report("[MEMORY][BUDDY] '%s' double free or wrong size: %p (size %llu) loc=%s:%d",
			B->Node.Name, P, (unsigned long long)Eff,
			File ? File : "?", Line);
		return false;
	}
	if (Node < (1U << B->DepthMax))
	{
		U32 L = Node << 1;
		U32 R = L | 1;
		if (B->Val[L] == MEMORY_BUDDY_NONE && B->Val[R] == MEMORY_BUDDY_NONE)
		{
			ReleaseSRWLockExclusive(&B->Lock);
			Memory_Report("[MEMORY][BUDDY] '%s' wrong size for %p: block was split below this size loc=%s:%d",
				B->Node.Name, P, File ? File : "?", Line);
			return false;
		}
	}

	/* poison only the pages that are actually committed: the committed
	 * pages of a live block form a prefix of [off, off+eff), so stop at
	 * the first uncommitted page. The block's PADDING (between the
	 * requested size and the power-of-two block size) must still carry
	 * a poison pattern - anything else is a buffer OVERRUN. */
	FirstPage = (ISize)(Off >> B->PageLog);
	MaxPages = (ISize)((Eff + GlobalPageSize - 1) >> B->PageLog);
	{
		ISize Last = FirstPage;
		U64 Size4 = Memory_AlignUp((U64)Size, 4);
		U64 CommittedEnd;
		U64 PoisonLen;
		Bool Overrun = false;

		while (Last < FirstPage + MaxPages
			&& (B->PageWords[Last >> 5] & (1U << (Last & 31))) != 0)
		{
			++Last;
		}
		CommittedEnd = (U64)Last * GlobalPageSize; // arena-relative

		/* overrun check on the in-block padding (silent; report later).
		 * The padding may legitimately mix FRESH and FREED. */
		if (Size4 < Eff && Off + Size4 < CommittedEnd)
		{
			U64 Pad = CommittedEnd - (Off + Size4);
			if (Pad > Eff - Size4)
			{
				Pad = Eff - Size4;
			}
			if (!MemoryPoison_ValidReuse((U8*)P + Size4, (ISize)Pad))
			{
				Overrun = true;
			}
		}

		if (Overrun)
		{
			// reject the free: the block stays allocated and tracked
			ReleaseSRWLockExclusive(&B->Lock);
			Memory_Report("[MEMORY][CORRUPT] buddy block %p: %llu byte(s) past the requested size were written (buffer overrun) loc=%s:%d",
				P, (unsigned long long)(Eff - Size4),
				File ? File : "?", Line);
			return false;
		}

		/* unregister while the block is still marked allocated in the
		 * tree, BEFORE it becomes available for reallocation: removing
		 * after unlocking let another thread re-allocate the same
		 * address and insert first (false "already registered", dropped
		 * insert, then "untracked pointer" on its free). Pool and slab
		 * already remove before republishing; the buddy now does too.
		 * The shard lock nests strictly inside b->lock (never the
		 * reverse), and MemoryReg_Remove never reports. */
		Untracked = !MemoryReg_Remove(P);

		PoisonLen = Size4;
		if (CommittedEnd < Off + PoisonLen)
		{
			PoisonLen = CommittedEnd > Off ? CommittedEnd - Off : 0; // guard against corrupted commit state
		}
		if (PoisonLen != 0)
		{
			MemoryPoison_Fill(P, (ISize)PoisonLen, MemoryPoisonFreed);
		}
	}

	B->Val[Node] = (U8)K;
	BuddyUpdateUp(B, Node);

	/* find the merged block this free produced (walk up while the
	 * sibling is free-whole) and retain or decommit it if it is big
	 * enough */
	{
		U32 M = Node;
		U32 LevelLog = K;
		while (M > 1)
		{
			U32 Sib = M ^ 1U;
			if (B->Val[Sib] == LevelLog)
			{
				M = M >> 1;
				++LevelLog;
			}
			else
			{
				break;
			}
		}
		if ((U64)1 << LevelLog >= MEMORY_BUDDY_DECOMMIT_MIN)
		{
			U64 Msize = (U64)1 << LevelLog;
			U64 Moff = Off & ~(Msize - 1);
			// the merged region subsumes any queued overlap
			BuddyPendingCarve(B, Moff, Msize);
			BuddyPendingAdd(B, Moff, Msize);
		}
	}

	ReleaseSRWLockExclusive(&B->Lock);

	/* tree already validated this block: a registry miss here can only be
	 * an internal anomaly (e.g. the insert was dropped when full) */
	if (Untracked)
	{
		Memory_Report("[MEMORY][BUDDY] '%s' free of untracked pointer %p (internal tracking anomaly) loc=%s:%d",
			B->Node.Name, P, File ? File : "?", Line);
	}

	MemoryStat_Free(&B->Stats, Eff);
	return true;
}

// Public API

MemoryBuddy* MemoryBuddy_Create(const MemoryBuddyParams* Params)
{
	MemoryBuddyParams Local;
	MemoryBuddy* B;
	U8* Chunk;
	U64 Arena;
	U64 MinBlock;
	U32 RootLog;
	U32 MinLog;
	U32 DepthMax;
	U64 ValCount;
	U64 PageWordCount;
	U64 MetaBytes;
	U64 Total;
	U32 D;

	if (!Memory_IsInitialized())
	{
		Memory_Report("[MEMORY][BUDDY] Memory_Initialize() was not called");
		return NULL;
	}
	if (Params == NULL)
	{
		Local.ArenaSize = 0;
		Local.MinBlock = 0;
		Local.Name = NULL;
		Params = &Local;
	}

	Arena = Params->ArenaSize ? (U64)Params->ArenaSize : (64ull << 20);
	if (!Memory_IsPow2(Arena) || Arena < 65536 || Arena >(1ull << 44))
	{
		Memory_Report("[MEMORY][BUDDY] ArenaSize %llu is invalid (power of two in [64 KiB, 16 TiB])",
			(unsigned long long)Arena);
		return NULL;
	}

	MinBlock = Params->MinBlock ? (U64)Params->MinBlock : 64;
	if (!Memory_IsPow2(MinBlock) || MinBlock < 16 || MinBlock > Arena / 2)
	{
		Memory_Report("[MEMORY][BUDDY] MinBlock %llu is invalid (power of two in [16, arena/2])",
			(unsigned long long)MinBlock);
		return NULL;
	}

	RootLog = Memory_Log2U64(Arena);
	MinLog = Memory_Log2U64(MinBlock);
	DepthMax = RootLog - MinLog;
	if (DepthMax > MEMORY_BUDDY_MAX_DEPTH)
	{
		Memory_Report("[MEMORY][BUDDY] MinBlock %llu too small for arena %llu (segment tree would exceed %u MiB)",
			(unsigned long long)MinBlock, (unsigned long long)Arena,
			(unsigned)(2U << MEMORY_BUDDY_MAX_DEPTH) >> 20);
		return NULL;
	}

	// one chunk holds everything: [arena][struct][val tree][page bitmap]
	ValCount = (U64)2 << DepthMax; // nodes 1..val_count-1
	PageWordCount = ((Arena >> Memory_Log2U64(GlobalPageSize)) + 31) / 32;
	MetaBytes = Memory_AlignUp(sizeof(MemoryBuddy) + ValCount
		+ PageWordCount * sizeof(U32),
		4096);
	Total = Arena + MetaBytes;

	/* the arena must be aligned to its own size; with the chunk aligned
	 * to the arena size and placed first, every block inherits that */
	Chunk = (U8*)MemoryChunk_Reserve((ISize)Total, (ISize)Arena);
	if (Chunk == NULL)
	{
		Memory_Report("[MEMORY][BUDDY] cannot reserve a %llu byte arena",
			(unsigned long long)Arena);
		return NULL;
	}
	if (!MemoryChunk_Commit(Chunk + Arena, (ISize)MetaBytes))
	{
		MemoryChunk_ReleasePartial(Chunk, (ISize)Total, 0); // nothing was committed
		return NULL;
	}

	B = (MemoryBuddy*)(Chunk + Arena);
	memset(B, 0, sizeof(*B));

	B->Meta = Chunk;
	B->MetaSpan = MetaBytes;
	B->Base = Chunk; // arena at the chunk start
	B->Arena = Arena;
	B->MinBlock = MinBlock;
	B->RootLog = RootLog;
	B->MinLog = MinLog;
	B->DepthMax = DepthMax;
	B->PageLog = Memory_Log2U64(GlobalPageSize);
	B->Val = (U8*)(B + 1);
	B->PageWords = (U32*)(B->Val + ValCount);
	B->PageWordCount = (ISize)PageWordCount;
	B->PendingCount = 0;
	B->PendingBytes = 0;

	/* init the tree level by level: node i at depth d covers
	 * 2^(root_log-d) bytes and starts fully free */
	for (D = 0; D <= DepthMax; ++D)
	{
		U32 Lo = 1U << D;
		U32 Hi = (D == DepthMax) ? (U32)ValCount : (Lo << 1);
		U8 V = (U8)(RootLog - D);
		U32 I;
		for (I = Lo; I < Hi; ++I)
		{
			B->Val[I] = V;
		}
	}
	memset(B->PageWords, 0, (ISize)PageWordCount * sizeof(U32));

	InitializeSRWLock(&B->Lock);

	Memory_AllocatorRegister(&B->Node, MemoryKindBuddy, Params->Name);
	return B;
}

void MemoryBuddy_Destroy(MemoryBuddy* B)
{
	U64 Committed = 0;
	U64 W64;

	if (B == NULL)
	{
		return;
	}
	if (B->Stats.LiveAllocs != 0)
	{
		Memory_Report("[MEMORY][BUDDY] destroying '%s' with %llu live blocks",
			B->Node.Name, (unsigned long long)B->Stats.LiveAllocs);
	}
	/* retained (queued) regions are still marked committed in the page
	 * bitmap, so the accounting below covers them */

	 // only the pages the bitmap actually committed were counted
	for (W64 = 0; W64 < (U64)B->PageWordCount; ++W64)
	{
		U32 Bits = B->PageWords[W64];
		while (Bits)
		{
			Bits &= Bits - 1;
			++Committed;
		}
	}
	Committed *= GlobalPageSize;
	Committed += B->MetaSpan; // metadata committed at create

	/* drop the registry entries of any live block now: the chunk is
	 * about to be released and its address reused (a stale entry would
	 * produce a spurious "already registered" later) */
	MemoryReg_PurgeOwner(&B->Node);

	Memory_AllocatorUnregister(&B->Node);
	MemoryChunk_ReleasePartial(B->Meta, (ISize)(B->Arena + B->MetaSpan), Committed);
}

void MemoryBuddy_GetStats(MemoryBuddy* B, MemoryStats* Out)
{
	if (B == NULL)
	{
		if (Out)
		{
			memset(Out, 0, sizeof(*Out));
		}
		return;
	}
	MemoryStat_Read(&B->Stats, Out);
}

void MemoryBuddy_GetSpan(const MemoryBuddy* B, void** Base, ISize* Size)
{
	if (Base)
	{
		*Base = B ? (void*)B->Base : NULL;
	}
	if (Size)
	{
		*Size = B ? (ISize)B->Arena : 0;
	}
}

/* Debug facade: both symbol sets are always exported (MEMORY_DEBUG only picks
 * which one the Memory* macros forward to, so release and debug TUs link
 * against either library build). */

void* MemoryBuddy_AllocDbg(MemoryBuddy* B, ISize Size, U32 Tag, STR File, int Line)
{
	return BuddyAllocImpl(B, Size, 0, Tag, File, Line);
}

void* MemoryBuddy_AllocAlignedDbg(MemoryBuddy* B, ISize Size, ISize Alignment, U32 Tag, STR File, int Line)
{
	return BuddyAllocImpl(B, Size, Alignment, Tag, File, Line);
}

Bool MemoryBuddy_FreeDbg(MemoryBuddy* B, void* P, ISize Size, STR File, int Line)
{
	return BuddyFreeImpl(B, P, Size, 0, File, Line);
}

Bool MemoryBuddy_FreeAlignedDbg(MemoryBuddy* B, void* P, ISize Size, ISize Alignment, STR File, int Line)
{
	return BuddyFreeImpl(B, P, Size, Alignment, File, Line);
}

void* MemoryBuddy_Alloc(MemoryBuddy* B, ISize Size, U32 Tag)
{
	return BuddyAllocImpl(B, Size, 0, Tag, NULL, 0);
}

void* MemoryBuddy_AllocAligned(MemoryBuddy* B, ISize Size, ISize Alignment, U32 Tag)
{
	return BuddyAllocImpl(B, Size, Alignment, Tag, NULL, 0);
}

Bool MemoryBuddy_Free(MemoryBuddy* B, void* P, ISize Size)
{
	return BuddyFreeImpl(B, P, Size, 0, NULL, 0);
}

Bool MemoryBuddy_FreeAligned(MemoryBuddy* B, void* P, ISize Size, ISize Alignment)
{
	return BuddyFreeImpl(B, P, Size, Alignment, NULL, 0);
}