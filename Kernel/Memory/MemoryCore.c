/*
 MemoryCore.c - central manager: VirtualAlloc region, metadata allocator,
 chunk bookkeeping, leak registry, stats, reporting.
*/

#include "MemoryInternal.h"
#include <stdarg.h>

// Global state

typedef struct FreeNode
{
	U64 Off; // offset from the reserve base
	U64 Size; // page-rounded, symmetric with reserve
	struct FreeNode* Next; // address-ordered doubly-linked list
	struct FreeNode* Prev;
} FreeNode;

MEMORY_STATIC_ASSERT(FreeNodeLayout,
	sizeof(FreeNode) == 32 && offsetof(FreeNode, Next) == 16);

#define MEMORY_REG_FRAMES 8

typedef struct RegEntry
{
	void* Ptr;
	U64 Size;
	STR File; // __FILE__ of the allocation
	void* Frames[MEMORY_REG_FRAMES];
	const MemoryAllocatorNode* Owner; // owning allocator (may be NULL)
	C8 OwnerName[32];
	U32 Tag;
	U32 Line;
	U16 NFrames;
	U8 Kind; // MemoryKindXXX
	U8 State; // 0 = empty, 1 = used, 2 = tombstone
} RegEntry;

MEMORY_STATIC_ASSERT(RegEntryLayout, sizeof(RegEntry) <= 160);

#define MEMORY_REG_SHARDS 16
#define MEMORY_REG_SHARD_BITS 4

MEMORY_STATIC_ASSERT(ShardBitsMatch, MEMORY_REG_SHARDS == (1 << MEMORY_REG_SHARD_BITS));

typedef struct RegShard
{
	SRWLOCK Lock;
	RegEntry* Entries; // chunk-backed, power-of-two capacity
	ISize Capacity;
	ISize Count; // live entries
	ISize Tombs; // tombstones (reused on insert / rehash)
} RegShard;

typedef struct MemoryState
{
	volatile long Initialized;

	// report sink
	MemoryReportFn Sink; // NULL = default
	SRWLOCK ReportLock; // serializes the default sink

	// central reservation
	U8* ReserveBase;
	U64 ReserveSize;
	FreeNode* FreeList; // sorted by offset
	FreeNode* NodeCache; // recycled free-list nodes
	SRWLOCK ReserveLock;

	// metadata region (recycled small structures only)
	U8* MetaBase;
	U64 MetaSize;
	U64 MetaCommitted;
	U64 MetaBump; // offset of next free byte
	SRWLOCK MetaLock;

	/* init epoch: bumped on every successful init and on shutdown, so
	 * per-thread caches can detect that their metadata region is gone */
	volatile U64 Epoch;

	// leak registry (sharded by pointer hash)
	RegShard Registry[MEMORY_REG_SHARDS];

	// allocator list (shutdown sanity report)
	MemoryAllocatorNode Allocators;
	volatile U64 AllocatorsAlive;

	// stats
	volatile U64 CommittedBytes;
	volatile U64 PeakCommittedBytes;

#ifdef MEMORY_TESTING
	volatile U64 RegistryDropped;
	volatile long MetaFailAfter; // fault injection
#endif
} MemoryState;

static MemoryState GlobalMemory;

MemoryFeatures GlobalFeatures = { true, true, true, true, true };
U32 GlobalPageSize = 4096;
U32 GlobalAllocGran = 65536;

// Reporting (never emit while an internal lock is held; recursion-safe)

static MEMORY_THREAD_LOCAL int ThreadInSink;

static void DefaultSink(STR Msg)
{
	fprintf(stderr, "%s", Msg);
	OutputDebugStringA(Msg);
}

static void SinkLine(STR Msg)
{
	MemoryReportFn Sink = GlobalMemory.Sink;
	ThreadInSink = 1;
	if (Sink)
	{
		Sink(Msg);
	}
	else
	{
		AcquireSRWLockExclusive(&GlobalMemory.ReportLock);
		DefaultSink(Msg);
		ReleaseSRWLockExclusive(&GlobalMemory.ReportLock);
	}
	ThreadInSink = 0;
}

void Memory_Report(STR Fmt, ...)
{
	C8 Buf[1024];
	int N;
	va_list Ap;

	if (!GlobalFeatures.Report || ThreadInSink)
	{
		return;
	}

	va_start(Ap, Fmt);
	N = vsnprintf(Buf, sizeof(Buf) - 2, Fmt, Ap);
	va_end(Ap);

	if (N < 0)
	{
		return;
	}
	if (N > (int)sizeof(Buf) - 3)
	{
		N = (int)sizeof(Buf) - 3;
	}
	Buf[N] = '\n';
	Buf[N + 1] = '\0';

	SinkLine(Buf);
}

void Memory_SetReportSink(MemoryReportFn Fn)
{
	GlobalMemory.Sink = Fn;
}

void Memory_CopyName(C8 Dst[32], STR Src)
{
	ISize I = 0;
	if (Src)
	{
		for (; I < 31 && Src[I] != '\0'; ++I)
		{
			Dst[I] = Src[I];
		}
	}
	Dst[I] = '\0';
}

U32 Memory_CaptureStack(void** Frames, U32 Max)
{
	if (!GlobalFeatures.Stacks || Frames == NULL || Max == 0)
	{
		return 0;
	}
	// skip this helper frame; fall back to zero when the capture fails
	return CaptureStackBackTrace(1, Max, Frames, NULL);
}

/* Poisoning (8 or 16 bytes at a time; all sizes are multiples of 4).
 * All poison ranges are 4-byte aligned and sized (blocks are 16B aligned;
 * sizes are rounded up to 4) but NOT necessarily 8-byte aligned, so every
 * helper runs a 4-byte head until the pointer is 8-aligned, an 8- or
 * 16-byte middle, and a 4-byte tail. */

/* 128-bit poison helpers. SSE2 is architecturally guaranteed on x64 and NEON
 * on ARM64, so the wide paths need no runtime dispatch; every other target
 * compiles the plain 8-byte pairs. */

#if (defined(_M_X64_) || defined(__x86_64__)) && !defined(MEMORY_NO_SIMD)
#  define MEMORY_SIMD_SSE2
#elif (defined(_M_ARM64) || defined(__aarch64__)) && !defined(MEMORY_NO_SIMD)
#  define MEMORY_SIMD_NEON
#endif

#if defined(MEMORY_SIMD_SSE2)
#  if !defined(_MSC_VER)
#    include <emmintrin.h>
#  endif
static __inline void MemorySimdStore16(void* Dst, U64 Pat)
{
	_mm_storeu_si128((__m128i*)Dst, _mm_set1_epi64x((I64)Pat));
}

static __inline Bool MemorySimdEqual16(const void* Src, U64 Pat)
{
	__m128i V = _mm_loadu_si128((const __m128i*)Src);
	__m128i C = _mm_cmpeq_epi32(V, _mm_set1_epi64x((I64)Pat));
	C = _mm_and_si128(C, _mm_shuffle_epi32(C, _MM_SHUFFLE(2, 3, 0, 1)));
	return _mm_movemask_epi8(C) == 0xFFFF;
}

static __inline Bool MemorySimdReuse16(const void* Src, U64 Fresh, U64 Freed)
{
	__m128i V = _mm_loadu_si128((const __m128i*)Src);
	__m128i F = _mm_cmpeq_epi32(V, _mm_set1_epi64x((I64)Fresh));
	__m128i D = _mm_cmpeq_epi32(V, _mm_set1_epi64x((I64)Freed));
	__m128i M = _mm_or_si128(F, D);
	return _mm_movemask_epi8(M) == 0xFFFF;
}
#elif defined(MEMORY_SIMD_NEON)
#  include <arm_neon.h>
static __inline void MemorySimdStore16(void* Dst, U64 Pat)
{
	vst1q_u64((U64*)Dst, vdupq_n_u64(Pat));
}

static __inline Bool MemorySimdEqual16(const void* Src, U64 Pat)
{
	uint64x2_t V = vld1q_u64((const U64*)Src);
	uint64x2_t E = vceqq_u64(V, vdupq_n_u64(Pat));
	return (vgetq_lane_u64(E, 0) | vgetq_lane_u64(E, 1)) == ~(U64)0;
}

static __inline Bool MemorySimdReuse16(const void* Src, U64 Fresh, U64 Freed)
{
	uint64x2_t V = vld1q_u64((const U64*)Src);
	uint64x2_t E = vorrq_u64(vceqq_u64(V, vdupq_n_u64(Fresh)),
		vceqq_u64(V, vdupq_n_u64(Freed)));
	return (vgetq_lane_u64(E, 0) | vgetq_lane_u64(E, 1)) == ~(U64)0;
}
#else
static __inline void MemorySimdStore16(void* Dst, U64 Pat)
{
	((U64*)Dst)[0] = Pat;
	((U64*)Dst)[1] = Pat;
}

static __inline Bool MemorySimdEqual16(const void* Src, U64 Pat)
{
	const U64* W = (const U64*)Src;
	return W[0] == Pat && W[1] == Pat;
}

static __inline Bool MemorySimdReuse16(const void* Src, U64 Fresh, U64 Freed)
{
	const U64* W = (const U64*)Src;
	return (W[0] == Fresh || W[0] == Freed) && (W[1] == Fresh || W[1] == Freed);
}
#endif

void MemoryPoison_Fill(void* P, ISize N, U32 Pattern)
{
	U64 Pat64 = ((U64)Pattern << 32) | Pattern;
	UPointer A = (UPointer)P;
	ISize I = 0;

	if (!GlobalFeatures.Poison || N == 0)
	{
		return;
	}
	MEMORY_ASSERT((N & 3U) == 0 && (A & 3U) == 0);

	while (I < N && ((A + I) & 7U) != 0)
	{
		*(U32*)(A + I) = Pattern;
		I += 4;
	}
	while (I + 16 <= N)
	{
		MemorySimdStore16((void*)(A + I), Pat64);
		I += 16;
	}
	while (I + 8 <= N)
	{
		*(U64*)(A + I) = Pat64;
		I += 8;
	}
	if (I < N)
	{
		*(U32*)(A + I) = Pattern;
	}
}

/* Shared poison scan: true when every 4-byte word of the span still carries
 * Pattern. File != NULL reports the first modified offset; the silent form
 * (NULL) is used by the slab paths that check many objects and report a
 * batch. */
static Bool PoisonScan(const void* P, ISize N, U32 Pattern, STR File, int Line, STR What)
{
	UPointer A = (UPointer)P;
	ISize I = 0;

	if (!GlobalFeatures.Poison || N == 0)
	{
		return true;
	}
	MEMORY_ASSERT((N & 3U) == 0 && (A & 3U) == 0);

	while (I < N && ((A + I) & 7U) != 0)
	{
		if (*(const U32*)(A + I) != Pattern)
		{
			if (File != NULL)
			{
				Memory_Report("[MEMORY][CORRUPT] %s poison modified at +0x%llx (use-after-free write?) loc=%s:%d",
					What, (unsigned long long)I, File, Line);
			}
			return false;
		}
		I += 4;
	}
	while (I + 16 <= N)
	{
		if (!MemorySimdEqual16((const void*)(A + I), ((U64)Pattern << 32) | Pattern))
		{
			break;
		}
		I += 16;
	}
	while (I + 8 <= N)
	{
		if (*(const U64*)(A + I) != ((U64)Pattern << 32 | Pattern))
		{
			if (File != NULL)
			{
				ISize Off = I;
				if (*(const U32*)(A + I) == Pattern)
				{
					Off += 4;
				}
				Memory_Report("[MEMORY][CORRUPT] %s poison modified at +0x%llx (use-after-free write?) loc=%s:%d",
					What, (unsigned long long)Off, File, Line);
			}
			return false;
		}
		I += 8;
	}
	if (I < N && *(const U32*)(A + I) != Pattern)
	{
		if (File != NULL)
		{
			Memory_Report("[MEMORY][CORRUPT] %s poison modified at +0x%llx (use-after-free write?) loc=%s:%d",
				What, (unsigned long long)I, File, Line);
		}
		return false;
	}
	return true;
}

Bool MemoryPoison_Check(const void* P, ISize N, U32 Pattern, STR File, int Line, STR What)
{
	return PoisonScan(P, N, Pattern, File, Line, What);
}

Bool MemoryPoison_Valid(const void* P, ISize N, U32 Pattern)
{
	return PoisonScan(P, N, Pattern, NULL, 0, NULL);
}

// one 4-byte word is a legal reuse pattern?
static Bool PoisonHalfOk(U32 W)
{
	return W == MemoryPoisonFresh || W == MemoryPoisonFreed;
}

Bool MemoryPoison_ValidReuse(const void* P, ISize N)
{
	UPointer A = (UPointer)P;
	ISize I = 0;

	if (!GlobalFeatures.Poison || N == 0)
	{
		return true;
	}
	MEMORY_ASSERT((N & 3U) == 0 && (A & 3U) == 0);

	while (I < N && ((A + I) & 7U) != 0)
	{
		if (!PoisonHalfOk(*(const U32*)(A + I)))
		{
			return false;
		}
		I += 4;
	}
	while (I + 16 <= N)
	{
		if (!MemorySimdReuse16((const void*)(A + I),
			((U64)MemoryPoisonFresh << 32) | MemoryPoisonFresh,
			((U64)MemoryPoisonFreed << 32) | MemoryPoisonFreed))
		{
			break;
		}
		I += 16;
	}
	while (I + 8 <= N)
	{
		U64 W = *(const U64*)(A + I);
		if (W != ((U64)MemoryPoisonFresh << 32 | MemoryPoisonFresh)
			&& W != ((U64)MemoryPoisonFreed << 32 | MemoryPoisonFreed))
		{
			if (!PoisonHalfOk((U32)(W & 0xFFFFFFFFull))
				|| !PoisonHalfOk((U32)(W >> 32)))
			{
				return false;
			}
		}
		I += 8;
	}
	if (I < N && !PoisonHalfOk(*(const U32*)(A + I)))
	{
		return false;
	}
	return true;
}

Bool MemoryPoison_CheckReuse(const void* P, ISize N, STR File, int Line, STR What)
{
	if (!MemoryPoison_ValidReuse(P, N))
	{
		/* A block being handed out is either virgin memory (all FRESH) or
		 * recycled (all FREED); transitions between the two are legal (the
		 * free path poisons a 4-byte-aligned prefix, and blocks may
		 * straddle commit-page boundaries). Any other value is a
		 * write-after-free. */
		Memory_Report("[MEMORY][CORRUPT] %s poison modified (use-after-free write?) loc=%s:%d",
			What, File ? File : "?", Line);
		return false;
	}
	return true;
}

// Peak helper

static void BumpPeak(volatile U64* Peak, U64 V)
{
	U64 Cur = MEMORY_ACQ_LOAD64(Peak);
	while (V > Cur)
	{
		U64 Prev = MEMORY_CAS64(Peak, V, Cur);
		if (Prev == Cur)
		{
			break;
		}
		Cur = Prev;
	}
}

static void AddCommitted(U64 Delta)
{
	U64 Now;
	if (Delta == 0)
	{
		return;
	}
	Now = MEMORY_XADD64(&GlobalMemory.CommittedBytes, Delta) + Delta;
	BumpPeak(&GlobalMemory.PeakCommittedBytes, Now);
}

static void SubCommitted(U64 Delta)
{
	if (Delta == 0)
	{
		return;
	}
	MEMORY_XADD64(&GlobalMemory.CommittedBytes, (U64)0 - Delta);
}

// Page commit helpers

static U8* PageFloor(const void* P)
{
	return (U8*)((U64)(UPointer)P & ~((U64)GlobalPageSize - 1));
}

/* Commit one page-aligned run [start, start+len). The caller guarantees
 * that no live data lives in these pages. SILENT on failure (callers run
 * under allocator locks and must report after releasing them). */
static Bool CommitRun(U8* Start, ISize Len)
{
	if (VirtualAlloc(Start, Len, MEM_COMMIT, PAGE_READWRITE) != Start)
	{
		return false;
	}
	MemoryPoison_Fill(Start, Len, MemoryPoisonFresh);
	AddCommitted((U64)Len);
	return true;
}

Bool MemoryChunk_Decommit(void* Base, ISize Size)
{
	U8* Start;
	ISize Len;

	if (Base == NULL || Size == 0)
	{
		return false;
	}
	Start = PageFloor(Base);
	Len = (ISize)Memory_AlignUp((U64)(UPointer)Base + Size
		- (U64)(UPointer)Start,
		GlobalPageSize);
	VirtualFree(Start, Len, MEM_DECOMMIT);
	SubCommitted((U64)Len);
	return true;
}

// Metadata allocator: SILENT on every failure path (see MemoryInternal.h).

void* MemoryMeta_Alloc(ISize Size)
{
	U64 Off;
	U64 NeedCommitted;
	U8* Out;

	if (Size == 0 || Size > (ISize)GlobalMemory.MetaSize)
	{
		return NULL;
	}

#ifdef MEMORY_TESTING
	if (GlobalMemory.MetaFailAfter > 0)
	{
		InterlockedDecrement(&GlobalMemory.MetaFailAfter);
		return NULL;
	}
#endif

	AcquireSRWLockExclusive(&GlobalMemory.MetaLock);

	Off = Memory_AlignUp(GlobalMemory.MetaBump, 16);
	if (Off + Size > GlobalMemory.MetaSize)
	{
		ReleaseSRWLockExclusive(&GlobalMemory.MetaLock);
		return NULL;
	}

	NeedCommitted = Memory_AlignUp(Off + Size, 65536);
	if (NeedCommitted > GlobalMemory.MetaCommitted)
	{
		U8* Cstart = GlobalMemory.MetaBase + GlobalMemory.MetaCommitted;
		ISize Clen = (ISize)(NeedCommitted - GlobalMemory.MetaCommitted);
		if (VirtualAlloc(Cstart, Clen, MEM_COMMIT, PAGE_READWRITE) != Cstart)
		{
			ReleaseSRWLockExclusive(&GlobalMemory.MetaLock);
			return NULL;
		}
		AddCommitted((U64)Clen);
		GlobalMemory.MetaCommitted = NeedCommitted;
	}

	Out = GlobalMemory.MetaBase + Off;
	GlobalMemory.MetaBump = Off + Size;

	ReleaseSRWLockExclusive(&GlobalMemory.MetaLock);
	return Out;
}

Bool MemoryMeta_Contains(const void* P)
{
	return GlobalMemory.MetaBase != NULL
		&& (const U8*)P >= GlobalMemory.MetaBase
		&& (const U8*)P < GlobalMemory.MetaBase + GlobalMemory.MetaSize;
}

U64 Memory_Epoch()
{
	return MEMORY_ACQ_LOAD64(&GlobalMemory.Epoch);
}

// Free-list node cache (guarded by reserve_lock)

static FreeNode* NodeTake()
{
	FreeNode* N = GlobalMemory.NodeCache;
	if (N != NULL)
	{
		GlobalMemory.NodeCache = N->Next;
	}
	return N;
}

static void NodeGive(FreeNode* N)
{
	N->Prev = NULL;
	N->Next = GlobalMemory.NodeCache;
	GlobalMemory.NodeCache = N;
}

// Central reservation / chunks

void* MemoryChunk_Reserve(ISize Size, ISize Alignment)
{
	U64 Want;
	U64 Align;
	FreeNode* Node;
	void* Result = NULL;

	if (Size == 0)
	{
		return NULL;
	}
	if (Alignment == 0)
	{
		Alignment = 16;
	}
	if (!Memory_IsPow2((U64)Alignment))
	{
		return NULL;
	}

	Want = Memory_AlignUp((U64)Size, GlobalPageSize);
	Align = (U64)Alignment;

	AcquireSRWLockExclusive(&GlobalMemory.ReserveLock);

	for (Node = GlobalMemory.FreeList; Node != NULL; Node = Node->Next)
	{
		/* Alignment is a property of the absolute ADDRESS, not of the
		 * offset: the reserve base is only 64 KiB aligned. */
		UPointer NodeAddr = (UPointer)GlobalMemory.ReserveBase + Node->Off;
		UPointer StartAddr = Memory_AlignUpAddr(NodeAddr, (UPointer)Align);
		U64 Start = (U64)(StartAddr - (UPointer)GlobalMemory.ReserveBase);
		U64 NodeEnd = Node->Off + Node->Size;
		U64 Head = Start - Node->Off;
		U64 TailOff;
		U64 TailSize;

		if (Start >= NodeEnd || Want > NodeEnd - Start)
		{
			continue;
		}
		TailOff = Start + Want;
		TailSize = NodeEnd - TailOff;

		if (Head == 0)
		{
			/* consume the node from the front; the node itself becomes
			 * the tail remainder (no metadata allocation needed) */
			if (TailSize > 0)
			{
				Node->Off = TailOff;
				Node->Size = TailSize;
			}
			else
			{
				// fully consumed: unlink and cache the node
				if (Node->Prev)
				{
					Node->Prev->Next = Node->Next;
				}
				else
				{
					GlobalMemory.FreeList = Node->Next;
				}
				if (Node->Next)
				{
					Node->Next->Prev = Node->Prev;
				}
				NodeGive(Node);
			}
		}
		else
		{
			// front slack stays in this node
			Node->Size = Head;
			if (TailSize > 0)
			{
				FreeNode* Tail = NodeTake();
				if (Tail == NULL)
				{
					Tail = (FreeNode*)MemoryMeta_Alloc(sizeof(*Tail));
				}
				if (Tail != NULL)
				{
					Tail->Off = TailOff;
					Tail->Size = TailSize;
					Tail->Prev = Node;
					Tail->Next = Node->Next;
					if (Node->Next)
					{
						Node->Next->Prev = Tail;
					}
					Node->Next = Tail;
				}
				/* If we cannot record the tail it is simply leaked: the
				 * chunk we are about to return must NEVER go back on the
				 * free list (that would double-allocate it). */
			}
		}

		Result = GlobalMemory.ReserveBase + Start;
		break;
	}

	ReleaseSRWLockExclusive(&GlobalMemory.ReserveLock);
	return Result;
}

Bool MemoryChunk_Commit(void* Base, ISize Size)
{
	U8* Start = PageFloor(Base);
	U8* End = (U8*)Memory_AlignUp((U64)(UPointer)Base + Size, GlobalPageSize);
	ISize Len;

	if (Base == NULL || Size == 0)
	{
		return false;
	}
	Len = (ISize)(End - Start);
	return CommitRun(Start, Len);
}

// symmetric page-rounded length of [base, base+size)
static U64 ChunkSpan(const void* Base, ISize Size)
{
	U8* Start = PageFloor(Base);
	U8* End = (U8*)Memory_AlignUp((U64)(UPointer)Base + Size, GlobalPageSize);
	return (U64)(End - Start);
}

void MemoryChunk_Release(void* Base, ISize Size)
{
	MemoryChunk_ReleasePartial(Base, Size, ChunkSpan(Base, Size));
}

void MemoryChunk_ReleasePartial(void* Base, ISize Size, U64 Accounted)
{
	FreeNode* Fresh;
	U64 Off;
	ISize Span;

	if (Base == NULL || Size == 0)
	{
		return;
	}

	/* decommit the whole symmetric span; Windows treats pages that were
	 * never committed as a successful no-op */
	Span = (ISize)ChunkSpan(Base, Size);
	VirtualFree(PageFloor(Base), Span, MEM_DECOMMIT);
	SubCommitted(Accounted);

	/* the free node must describe exactly the page-rounded extent that
	 * was reserved, or it could never satisfy the same request again and
	 * would not coalesce with its neighbours. A foreign Base would poison
	 * the free list with a wild offset, so it is caught up front. */
	MEMORY_ASSERT(Base >= (void*)GlobalMemory.ReserveBase
		&& (U8*)Base < GlobalMemory.ReserveBase + GlobalMemory.ReserveSize);
	Off = (U64)((U8*)Base - GlobalMemory.ReserveBase);

	AcquireSRWLockExclusive(&GlobalMemory.ReserveLock);

	Fresh = NodeTake();
	if (Fresh == NULL)
	{
		Fresh = (FreeNode*)MemoryMeta_Alloc(sizeof(*Fresh));
	}
	if (Fresh != NULL)
	{
		Fresh->Off = Off;
		Fresh->Size = Memory_AlignUp((U64)Size, GlobalPageSize);
		Fresh->Prev = NULL;
		Fresh->Next = NULL;

		// insert sorted, coalesce with neighbours
		if (GlobalMemory.FreeList == NULL)
		{
			GlobalMemory.FreeList = Fresh;
		}
		else
		{
			FreeNode* Prev = NULL;
			FreeNode* It = GlobalMemory.FreeList;
			while (It != NULL && It->Off < Off)
			{
				Prev = It;
				It = It->Next;
			}
			Fresh->Prev = Prev;
			Fresh->Next = It;
			if (Prev)
			{
				Prev->Next = Fresh;
			}
			else
			{
				GlobalMemory.FreeList = Fresh;
			}
			if (It)
			{
				It->Prev = Fresh;
			}

			if (Fresh->Prev && Fresh->Prev->Off + Fresh->Prev->Size == Fresh->Off)
			{
				FreeNode* Absorbed = Fresh;
				Fresh = Fresh->Prev;
				Fresh->Size += Absorbed->Size;
				Fresh->Next = Absorbed->Next;
				if (Fresh->Next)
				{
					Fresh->Next->Prev = Fresh;
				}
				NodeGive(Absorbed);
			}
			if (Fresh->Next && Fresh->Off + Fresh->Size == Fresh->Next->Off)
			{
				FreeNode* Absorbed = Fresh->Next;
				Fresh->Size += Absorbed->Size;
				Fresh->Next = Absorbed->Next;
				if (Fresh->Next)
				{
					Fresh->Next->Prev = Fresh;
				}
				NodeGive(Absorbed);
			}
		}
	}

	ReleaseSRWLockExclusive(&GlobalMemory.ReserveLock);

	// reported with NO lock held: the sink may allocate through the memory module
	if (Fresh == NULL)
	{
		Memory_Report("[MEMORY][CHUNK] cannot record the release of %p (meta exhausted); range leaked", Base);
	}
}

Bool MemoryChunk_CommitPageRange(U8* Origin, ISize FirstPage, ISize PageCount, U32* Words, ISize WordCount)
{
	ISize Pi = 0;
	Bool Ok = true;

	if (PageCount == 0 || Origin == NULL)
	{
		return true;
	}
	MEMORY_ASSERT(((UPointer)Origin & (GlobalPageSize - 1)) == 0);

	while (Pi < PageCount)
	{
		ISize P = FirstPage + Pi;
		ISize Wi = P >> 5;
		ISize Run;
		ISize K;

		if (Wi >= WordCount)
		{
			break;
		}
		if (Words[Wi] & (1U << (P & 31)))
		{
			++Pi; // already committed
			continue;
		}

		// maximal run of uncommitted pages [run, pi)
		Run = Pi;
		while (Pi < PageCount)
		{
			P = FirstPage + Pi;
			if ((P >> 5) >= WordCount
				|| (Words[P >> 5] & (1U << (P & 31))) != 0)
			{
				break;
			}
			++Pi;
		}

		if (!CommitRun(Origin + (FirstPage + Run) * GlobalPageSize,
			(Pi - Run) * GlobalPageSize))
		{
			Ok = false;
			break;
		}
		// mark ONLY what was actually committed
		for (K = Run; K < Pi; ++K)
		{
			P = FirstPage + K;
			Words[P >> 5] |= (U32)(1U << (P & 31));
		}
	}
	return Ok;
}

void MemoryChunk_ClearPageRange(U32* Words, ISize FirstPage, ISize PageCount, U64* OutBytes)
{
	ISize I;
	U64 Bytes = 0;

	for (I = 0; I < PageCount; ++I)
	{
		ISize P = FirstPage + I;
		ISize Wi = P >> 5;
		U32 Bit = (U32)(1U << (P & 31));
		if ((Words[Wi] & Bit) != 0)
		{
			Words[Wi] &= ~Bit;
			Bytes += GlobalPageSize;
		}
	}
	if (OutBytes)
	{
		*OutBytes = Bytes;
	}
}

// Stats helpers (cheap no-ops when disabled)

void MemoryStat_Alloc(MemoryStatsCore* S, U64 Bytes)
{
	if (GlobalFeatures.Stats)
	{
		U64 A = MEMORY_XADD64(&S->LiveAllocs, 1) + 1;
		U64 B = MEMORY_XADD64(&S->LiveBytes, Bytes) + Bytes;
		BumpPeak(&S->PeakAllocs, A);
		BumpPeak(&S->PeakBytes, B);
	}
}

void MemoryStat_Free(MemoryStatsCore* S, U64 Bytes)
{
	if (GlobalFeatures.Stats)
	{
		MEMORY_XADD64(&S->LiveAllocs, (U64)0 - 1);
		MEMORY_XADD64(&S->LiveBytes, (U64)0 - Bytes);
	}
}

void MemoryStat_Read(const MemoryStatsCore* S, MemoryStats* Out)
{
	if (Out == NULL)
	{
		return;
	}
	Out->LiveAllocations = MEMORY_ACQ_LOAD64(&S->LiveAllocs);
	Out->LiveBytes = MEMORY_ACQ_LOAD64(&S->LiveBytes);
	Out->PeakAllocations = MEMORY_ACQ_LOAD64(&S->PeakAllocs);
	Out->PeakBytes = MEMORY_ACQ_LOAD64(&S->PeakBytes);
}

// Leak registry

static U64 RegHash(void* P)
{
	U64 H = (U64)(UPointer)P;
	H ^= H >> 33;
	H *= 0xff51afd7ed558ccdULL;
	H ^= H >> 33;
	H *= 0xc4ceb9fe1a85ec53ULL;
	H ^= H >> 33;
	return H;
}

static ISize RegShardOf(U64 H)
{
	return (ISize)(H & (MEMORY_REG_SHARDS - 1));
}

/* Slot index: bits ABOVE the shard bits, so the shard selection and the
 * probe start are independent (sharing the low bits clustered probes at
 * ~75% load). */
static ISize RegSlotOf(U64 H, ISize Capacity)
{
	return (ISize)((H >> MEMORY_REG_SHARD_BITS) & (U64)(Capacity - 1));
}

// Allocate a zeroed table of cap entries from the central reservation.
static RegEntry* RegTableAlloc(ISize Cap)
{
	ISize Bytes = Cap * sizeof(RegEntry);
	RegEntry* T = (RegEntry*)MemoryChunk_Reserve(Bytes, 4096);
	if (T == NULL)
	{
		return NULL;
	}
	if (!MemoryChunk_Commit(T, Bytes))
	{
		MemoryChunk_ReleasePartial(T, Bytes, 0); // nothing was committed
		return NULL;
	}
	memset(T, 0, Bytes);
	return T;
}

static void RegTableFree(RegEntry* T, ISize Cap)
{
	if (T != NULL)
	{
		MemoryChunk_Release(T, Cap * sizeof(RegEntry));
	}
}

/* Grow (or same-size rebuild to purge tombstones). Called with the shard
 * lock held; the OLD table is returned to the caller, who frees it AFTER
 * releasing the lock (the release path reports on failure, and reports
 * must never run under a lock). Growth decision:
 *   - combined load (count + tombs) above 75%  -> must do something
 *   - live entries above 37.5%                 -> double the capacity
 *   - otherwise tombstones dominate            -> rebuild in place size
 */
static Bool RegRehash(RegShard* R, RegEntry** OldOut, ISize* OldCapOut)
{
	ISize NewCap;
	RegEntry* T;
	ISize I;

	*OldOut = NULL;
	*OldCapOut = 0;

	if (R->Count * 8 > R->Capacity * 3)
	{
		NewCap = R->Capacity * 2;
	}
	else
	{
		NewCap = R->Capacity; // tombstone purge without growth
	}
	if (NewCap > ((ISize)1 << 32))
	{
		return false;
	}

	T = RegTableAlloc(NewCap);
	if (T == NULL)
	{
		return false; // keep the old table; inserters fall back to probing
	}

	for (I = 0; I < R->Capacity; ++I)
	{
		if (R->Entries[I].State == 1)
		{
			U64 H = RegHash(R->Entries[I].Ptr);
			ISize Idx = RegSlotOf(H, NewCap);
			while (T[Idx].State == 1)
			{
				Idx = (Idx + 1) & (NewCap - 1);
			}
			T[Idx] = R->Entries[I];
		}
	}

	*OldOut = R->Entries;
	*OldCapOut = R->Capacity;
	R->Entries = T;
	R->Capacity = NewCap;
	R->Tombs = 0;
	return true;
}

void MemoryReg_Insert(void* P, U64 Size, U32 Tag, STR File, int Line, const MemoryAllocatorNode* Owner, U8 Kind)
{
	U64 H;
	ISize Sh;
	RegShard* R;
	void* Frames[MEMORY_REG_FRAMES];
	U32 NFrames = 0;
	Bool Dropped = false;
	Bool Dup = false;
	RegEntry* OldTable = NULL;
	ISize OldCap = 0;

	if (!GlobalFeatures.Track || P == NULL)
	{
		return;
	}

	if (GlobalFeatures.Stacks)
	{
		NFrames = Memory_CaptureStack(Frames, MEMORY_REG_FRAMES);
	}

	H = RegHash(P);
	Sh = RegShardOf(H);
	R = &GlobalMemory.Registry[Sh];

	AcquireSRWLockExclusive(&R->Lock);

	if (R->Entries == NULL)
	{
		R->Entries = RegTableAlloc(256);
		if (R->Entries != NULL)
		{
			R->Capacity = 256;
			R->Count = 0;
			R->Tombs = 0;
		}
	}
	if (R->Entries != NULL
		&& (R->Count + R->Tombs + 1) * 4 > R->Capacity * 3)
	{
		RegRehash(R, &OldTable, &OldCap);
	}

	if (R->Entries == NULL)
	{
		Dropped = true;
	}
	else
	{
		ISize Mask = R->Capacity - 1;
		ISize Idx = RegSlotOf(H, R->Capacity);
		ISize FirstTomb = (ISize)-1;
		ISize Tries = 0;

		for (;;)
		{
			RegEntry* E = &R->Entries[Idx];

			if (E->State == 0)
			{
				ISize Use = (FirstTomb != (ISize)-1) ? FirstTomb : Idx;
				E = &R->Entries[Use];
				E->Ptr = P;
				E->Size = Size;
				E->Tag = Tag;
				E->Line = (U32)(Line > 0 ? Line : 0);
				E->Kind = Kind;
				E->NFrames = (U16)NFrames;
				E->State = 1;
				E->File = File;
				E->Owner = Owner;
				Memory_CopyName(E->OwnerName, Owner ? Owner->Name : NULL);
				if (NFrames != 0)
				{
					memcpy(E->Frames, Frames, NFrames * sizeof(void*));
				}
				if (Use == FirstTomb)
				{
					--R->Tombs;
				}
				++R->Count;
				break;
			}
			if (E->State == 2)
			{
				if (FirstTomb == (ISize)-1)
				{
					FirstTomb = Idx;
				}
			}
			else if (E->Ptr == P)
			{
				Dup = true;
				break;
			}
			if (++Tries > R->Capacity)
			{
				Dropped = true; // pathological; cannot happen post-rehash
				break;
			}
			Idx = (Idx + 1) & Mask;
		}
	}

	ReleaseSRWLockExclusive(&R->Lock);

	// the rehashed-out table is released with NO registry lock held
	RegTableFree(OldTable, OldCap);

	// reports happen with NO registry lock held (the sink may allocate)
	if (Dup)
	{
		Memory_Report("[MEMORY][TRACK] pointer %p already registered (internal error)", P);
	}
	else if (Dropped)
	{
#ifdef MEMORY_TESTING
		MEMORY_INC64(&GlobalMemory.RegistryDropped);
#endif
		Memory_Report("[MEMORY][TRACK] registry insert dropped for %p", P);
	}
}

Bool MemoryReg_Remove(void* P)
{
	U64 H;
	ISize Sh;
	RegShard* R;
	Bool Found = false;

	if (P == NULL)
	{
		return false;
	}
	if (!GlobalFeatures.Track)
	{
		return true; // not tracking: accept silently
	}

	H = RegHash(P);
	Sh = RegShardOf(H);
	R = &GlobalMemory.Registry[Sh];

	AcquireSRWLockExclusive(&R->Lock);

	if (R->Entries != NULL)
	{
		ISize Mask = R->Capacity - 1;
		ISize Idx = RegSlotOf(H, R->Capacity);
		ISize Tries = 0;

		for (;;)
		{
			RegEntry* E = &R->Entries[Idx];
			if (E->State == 0)
			{
				break;
			}
			if (E->State == 1 && E->Ptr == P)
			{
				E->State = 2; // tombstone
				--R->Count;
				++R->Tombs;
				Found = true;
				break;
			}
			if (++Tries > R->Capacity)
			{
				break;
			}
			Idx = (Idx + 1) & Mask;
		}
	}

	ReleaseSRWLockExclusive(&R->Lock);
	return Found;
}

void MemoryReg_PurgeOwner(const MemoryAllocatorNode* Owner)
{
	ISize I;

	if (!GlobalFeatures.Track || Owner == NULL)
	{
		return;
	}

	for (I = 0; I < MEMORY_REG_SHARDS; ++I)
	{
		RegShard* R = &GlobalMemory.Registry[I];
		ISize J;

		AcquireSRWLockExclusive(&R->Lock);
		for (J = 0; J < R->Capacity; ++J)
		{
			RegEntry* E = &R->Entries[J];
			if (E->State == 1 && E->Owner == Owner)
			{
				E->State = 2; // tombstone
				--R->Count;
				++R->Tombs;
			}
		}
		ReleaseSRWLockExclusive(&R->Lock);
	}
}

ISize MemoryReg_Count()
{
	ISize I;
	ISize N = 0;

	for (I = 0; I < MEMORY_REG_SHARDS; ++I)
	{
		AcquireSRWLockExclusive(&GlobalMemory.Registry[I].Lock);
		N += GlobalMemory.Registry[I].Count;
		ReleaseSRWLockExclusive(&GlobalMemory.Registry[I].Lock);
	}
	return N;
}

Bool MemoryReg_TagUsage(U32 Tag, U64* OutCount, U64* OutBytes)
{
	ISize I;
	U64 Count = 0;
	U64 Bytes = 0;

	if (!GlobalFeatures.Track)
	{
		return false;
	}

	for (I = 0; I < MEMORY_REG_SHARDS; ++I)
	{
		RegShard* R = &GlobalMemory.Registry[I];
		ISize J;

		AcquireSRWLockExclusive(&R->Lock);
		for (J = 0; J < R->Capacity; ++J)
		{
			if (R->Entries[J].State == 1 && R->Entries[J].Tag == Tag)
			{
				++Count;
				Bytes += R->Entries[J].Size;
			}
		}
		ReleaseSRWLockExclusive(&R->Lock);
	}
	if (OutCount)
	{
		*OutCount = Count;
	}
	if (OutBytes)
	{
		*OutBytes = Bytes;
	}
	return true;
}

// report: snapshot in batches, emit with no locks held

typedef struct TagSum
{
	U64 Count;
	U64 Bytes;
} TagSum;

typedef struct OwnerSum
{
	const MemoryAllocatorNode* Owner;
	U64 Count;
	U64 Bytes;
	C8 Name[32];
} OwnerSum;

#define MEMORY_REPORT_BATCH 24
#define MEMORY_REPORT_OWNERS 16

static void RegEmitBatch(const RegEntry* Batch, ISize N, TagSum* Tags, OwnerSum* Owners, ISize* OwnerCount)
{
	ISize I;
	ISize J;

	for (I = 0; I < N; ++I)
	{
		const RegEntry* E = &Batch[I];
		C8 Stack[160];
		ISize Off = 0;
		U32 F;

		Stack[0] = '\0';
		for (F = 0; F < E->NFrames && Off + 16 < sizeof(Stack); ++F)
		{
			int W = snprintf(Stack + Off, sizeof(Stack) - Off, "%s%p",
				F ? " " : "", E->Frames[F]);
			if (W < 0)
			{
				break;
			}
			Off += (ISize)W;
		}

		Memory_Report("[MEMORY][LEAK]   ptr=%p size=%llu tag=%s(%u) loc=%s:%d owner=%s stack=%s",
			E->Ptr, (unsigned long long)E->Size,
			Memory_TagName(E->Tag), E->Tag,
			E->File ? E->File : "?", (int)E->Line,
			E->OwnerName[0] ? E->OwnerName : "?",
			E->NFrames ? Stack : "n/a");

		// per-tag summary
		if (E->Tag <= MemoryTagTemp)
		{
			Tags[E->Tag].Count += 1;
			Tags[E->Tag].Bytes += E->Size;
		}
		else
		{
			Tags[MemoryTagTemp + 1].Count += 1;
			Tags[MemoryTagTemp + 1].Bytes += E->Size;
		}

		// per-owner summary
		for (J = 0; J < *OwnerCount; ++J)
		{
			if (Owners[J].Owner == E->Owner)
			{
				break;
			}
		}
		if (J == *OwnerCount && *OwnerCount < MEMORY_REPORT_OWNERS)
		{
			Owners[J].Owner = E->Owner;
			Memory_CopyName(Owners[J].Name, E->OwnerName[0] ? E->OwnerName : NULL);
			Owners[J].Count = 0;
			Owners[J].Bytes = 0;
			++(*OwnerCount);
		}
		if (J < MEMORY_REPORT_OWNERS)
		{
			Owners[J].Count += 1;
			Owners[J].Bytes += E->Size;
		}
	}
}

void MemoryReg_Report()
{
	static STR TagNames[MemoryTagTemp + 2] = {
		"UNKNOWN", "ENGINE", "RENDERER", "AUDIO", "PHYSICS",
		"GAMEPLAY", "SCRIPT", "ASSETS", "NETWORK", "TEMP", "USER*"
	};
	TagSum Tags[MemoryTagTemp + 2];
	OwnerSum Owners[MEMORY_REPORT_OWNERS];
	ISize OwnerCount = 0;
	U64 Total = 0;
	ISize Sh;

	if (!GlobalFeatures.Track)
	{
		return;
	}
	memset(Tags, 0, sizeof(Tags));
	memset(Owners, 0, sizeof(Owners));

	Total = MemoryReg_Count();
	if (Total == 0)
	{
		Memory_Report("[MEMORY][LEAK] no leaks detected");
		return;
	}
	Memory_Report("[MEMORY][LEAK] %llu outstanding allocations:",
		(unsigned long long)Total);

	for (Sh = 0; Sh < MEMORY_REG_SHARDS; ++Sh)
	{
		RegShard* R = &GlobalMemory.Registry[Sh];
		RegEntry Batch[MEMORY_REPORT_BATCH];
		ISize Start = 0;

		for (;;)
		{
			ISize Taken = 0;
			ISize Next = Start;
			ISize I;

			AcquireSRWLockExclusive(&R->Lock);
			for (I = Start; I < R->Capacity && Taken < MEMORY_REPORT_BATCH; ++I)
			{
				if (R->Entries[I].State == 1)
				{
					Batch[Taken++] = R->Entries[I];
				}
				Next = I + 1;
			}
			ReleaseSRWLockExclusive(&R->Lock);

			RegEmitBatch(Batch, Taken, Tags, Owners, &OwnerCount);
			if (Next >= R->Capacity && Taken < MEMORY_REPORT_BATCH)
			{
				break; // shard fully scanned
			}
			Start = Next;
		}
	}

	Memory_Report("[MEMORY][LEAK] usage by tag:");
	{
		ISize T;
		for (T = 0; T < MEMORY_ARRAY_COUNT(TagNames); ++T)
		{
			if (Tags[T].Count != 0)
			{
				Memory_Report("[MEMORY][LEAK]   %-8s %6llu allocs, %10llu bytes",
					TagNames[T],
					(unsigned long long)Tags[T].Count,
					(unsigned long long)Tags[T].Bytes);
			}
		}
	}
	Memory_Report("[MEMORY][LEAK] usage by owner:");
	{
		ISize O;
		for (O = 0; O < OwnerCount; ++O)
		{
			Memory_Report("[MEMORY][LEAK]   %-24s %6llu allocs, %10llu bytes",
				Owners[O].Name[0] ? Owners[O].Name : "?",
				(unsigned long long)Owners[O].Count,
				(unsigned long long)Owners[O].Bytes);
		}
	}
}

// Allocator registry

void Memory_AllocatorRegister(MemoryAllocatorNode* N, U8 Kind, STR Name)
{
	AcquireSRWLockExclusive(&GlobalMemory.ReserveLock);

	N->Kind = Kind;
	Memory_CopyName(N->Name, Name ? Name : "unnamed");
	N->Prev = &GlobalMemory.Allocators;
	N->Next = GlobalMemory.Allocators.Next;
	if (N->Next)
	{
		N->Next->Prev = N;
	}
	GlobalMemory.Allocators.Next = N;
	MEMORY_INC64(&GlobalMemory.AllocatorsAlive);

	ReleaseSRWLockExclusive(&GlobalMemory.ReserveLock);
}

void Memory_AllocatorUnregister(MemoryAllocatorNode* N)
{
	AcquireSRWLockExclusive(&GlobalMemory.ReserveLock);

	if (N->Prev)
	{
		N->Prev->Next = N->Next;
	}
	if (N->Next)
	{
		N->Next->Prev = N->Prev;
	}
	N->Prev = NULL;
	N->Next = NULL;
	MEMORY_DEC64(&GlobalMemory.AllocatorsAlive);

	ReleaseSRWLockExclusive(&GlobalMemory.ReserveLock);
}

// Fault injection (test builds only)

#ifdef MEMORY_TESTING
void Memory_TestMetaFailAfter(int N)
{
	GlobalMemory.MetaFailAfter = N;
}
U64 Memory_TestRegDropped()
{
	return MEMORY_ACQ_LOAD64(&GlobalMemory.RegistryDropped);
}
#endif

// Public API

STR Memory_TagName(U32 Tag)
{
	switch (Tag)
	{
	case MemoryTagUnknown:
		return "UNKNOWN";
	case MemoryTagEngine:
		return "ENGINE";
	case MemoryTagRenderer:
		return "RENDERER";
	case MemoryTagAudio:
		return "AUDIO";
	case MemoryTagPhysics:
		return "PHYSICS";
	case MemoryTagGameplay:
		return "GAMEPLAY";
	case MemoryTagScript:
		return "SCRIPT";
	case MemoryTagAssets:
		return "ASSETS";
	case MemoryTagNetwork:
		return "NETWORK";
	case MemoryTagTemp:
		return "TEMP";
	default:
		return (Tag >= MemoryTagUser) ? "USER" : "UNKNOWN";
	}
}

Bool Memory_IsInitialized()
{
	return InterlockedCompareExchange(&GlobalMemory.Initialized, 0, 0) != 0;
}

Bool Memory_Initialize(const MemoryInitParams* Params)
{
	MemoryInitParams Local;
	U64 ReserveBytes;
	U64 MetaBytes;
	SYSTEM_INFO Si;
	ISize I;

	if (Params == NULL)
	{
		Local.ReserveBytes = 0;
		Local.MetaBytes = 0;
		Local.Flags = MemoryFlagDefaults;
		Params = &Local;
	}

	if (Memory_IsInitialized())
	{
		Memory_Report("[MEMORY] Memory_Initialize called twice; ignoring");
		return false;
	}

	// features
	GlobalFeatures.Report = (Params->Flags & MemoryFlagNoReport) == 0;
	GlobalFeatures.Poison = MEMORY_DEBUG != 0 || (Params->Flags & MemoryFlagPoison) != 0;
	GlobalFeatures.Poison = GlobalFeatures.Poison && (Params->Flags & MemoryFlagNoPoison) == 0;
	GlobalFeatures.Track = MEMORY_DEBUG != 0 || (Params->Flags & MemoryFlagTrack) != 0;
	GlobalFeatures.Track = GlobalFeatures.Track && (Params->Flags & MemoryFlagNoTrack) == 0;
	GlobalFeatures.Stacks = GlobalFeatures.Track && (Params->Flags & MemoryFlagNoStacks) == 0;
	GlobalFeatures.Stats = (Params->Flags & MemoryFlagStats) != 0
		? true
		: ((Params->Flags & MemoryFlagNoStats) != 0
			? false
			: (MEMORY_DEBUG != 0));

	GetSystemInfo(&Si);
	GlobalPageSize = Si.dwPageSize > 0 ? Si.dwPageSize : 4096;
	GlobalAllocGran = Si.dwAllocationGranularity > 0 ? Si.dwAllocationGranularity : 65536;

	ReserveBytes = Params->ReserveBytes ? (U64)Params->ReserveBytes : ((U64)2 << 30);
	MetaBytes = Params->MetaBytes ? (U64)Params->MetaBytes : ((U64)4 << 20);
	ReserveBytes = Memory_AlignUp(ReserveBytes, 65536);
	MetaBytes = Memory_AlignUp(MetaBytes, 65536);

	if (ReserveBytes > ((U64)1 << 46) || MetaBytes > ((U64)1 << 34))
	{
		Memory_Report("[MEMORY] reserve/meta size is unreasonable");
		return false;
	}

	// locks & list anchors (static state is zeroed at load)
	InitializeSRWLock(&GlobalMemory.ReserveLock);
	InitializeSRWLock(&GlobalMemory.MetaLock);
	InitializeSRWLock(&GlobalMemory.ReportLock);
	for (I = 0; I < MEMORY_REG_SHARDS; ++I)
	{
		InitializeSRWLock(&GlobalMemory.Registry[I].Lock);
	}
	memset(&GlobalMemory.Allocators, 0, sizeof(GlobalMemory.Allocators));

	GlobalMemory.ReserveBase = (U8*)VirtualAlloc(NULL, (SIZE_T)ReserveBytes,
		MEM_RESERVE, PAGE_NOACCESS);
	if (GlobalMemory.ReserveBase == NULL)
	{
		Memory_Report("[MEMORY] VirtualAlloc reserve (%llu bytes) failed, gle=%lu",
			(unsigned long long)ReserveBytes,
			(unsigned long)GetLastError());
		return false;
	}

	GlobalMemory.MetaBase = (U8*)VirtualAlloc(NULL, (SIZE_T)MetaBytes,
		MEM_RESERVE, PAGE_NOACCESS);
	if (GlobalMemory.MetaBase == NULL)
	{
		Memory_Report("[MEMORY] VirtualAlloc meta (%llu bytes) failed, gle=%lu",
			(unsigned long long)MetaBytes,
			(unsigned long)GetLastError());
		VirtualFree(GlobalMemory.ReserveBase, 0, MEM_RELEASE);
		GlobalMemory.ReserveBase = NULL;
		return false;
	}

	GlobalMemory.ReserveSize = ReserveBytes;
	GlobalMemory.MetaSize = MetaBytes;
	GlobalMemory.NodeCache = NULL;

	// the whole reservation starts as one free range
	{
		FreeNode* Whole = (FreeNode*)MemoryMeta_Alloc(sizeof(*Whole));
		if (Whole == NULL)
		{
			Memory_Report("[MEMORY] cannot allocate the initial chunk-list node");
			VirtualFree(GlobalMemory.MetaBase, 0, MEM_RELEASE);
			VirtualFree(GlobalMemory.ReserveBase, 0, MEM_RELEASE);
			GlobalMemory.ReserveBase = NULL;
			GlobalMemory.MetaBase = NULL;
			return false;
		}
		Whole->Off = 0;
		Whole->Size = ReserveBytes;
		Whole->Prev = NULL;
		Whole->Next = NULL;
		GlobalMemory.FreeList = Whole;
	}

	/* a new epoch invalidates every per-thread cache from any previous
	 * init cycle (they point into the old, freed metadata region) */
	MEMORY_REL_STORE64(&GlobalMemory.Epoch, GlobalMemory.Epoch + 1);
	MemorySlab_GlobalReset(GlobalMemory.Epoch);

	InterlockedExchange(&GlobalMemory.Initialized, 1);

	Memory_Report("[MEMORY] initialized: reserve %llu MiB, meta %llu KiB, poison=%d track=%d stats=%d stacks=%d",
		(unsigned long long)(ReserveBytes >> 20),
		(unsigned long long)(MetaBytes >> 10),
		GlobalFeatures.Poison ? 1 : 0,
		GlobalFeatures.Track ? 1 : 0,
		GlobalFeatures.Stats ? 1 : 0,
		GlobalFeatures.Stacks ? 1 : 0);
	return true;
}

void Memory_Shutdown()
{
	static STR Kinds[5] = {
		"buddy", "pool", "slab", "linear", "gp"
	};
	typedef struct Survivor
	{
		U8 Kind;
		C8 Name[32];
	} Survivor;
	Survivor Survivors[32];
	ISize NSurvivors = 0;
	MemoryAllocatorNode* Node;
	ISize I;
	void* MetaBase;

	if (!Memory_IsInitialized())
	{
		return;
	}

	/* snapshot the survivors under the lock, report afterwards (the sink
	 * may allocate through the memory module) */
	AcquireSRWLockExclusive(&GlobalMemory.ReserveLock);
	for (Node = GlobalMemory.Allocators.Next;
		Node != NULL && NSurvivors < MEMORY_ARRAY_COUNT(Survivors);
		Node = Node->Next)
	{
		Survivors[NSurvivors].Kind = Node->Kind;
		Memory_CopyName(Survivors[NSurvivors].Name, Node->Name);
		++NSurvivors;
	}
	ReleaseSRWLockExclusive(&GlobalMemory.ReserveLock);

	for (I = 0; I < NSurvivors; ++I)
	{
		Memory_Report("[MEMORY][SHUTDOWN] %s allocator '%s' was still alive",
			Kinds[Survivors[I].Kind % 5], Survivors[I].Name);
	}

	Memory_ReportLeaks();

	/* free the registry tables: they live inside the reservation and
	 * their release needs the chunk machinery alive. Detach each table
	 * under its shard lock, then release it AFTER unlocking (the shard
	 * lock is the first member of the shard, so zeroing the shard under
	 * the lock and then releasing it would release a zeroed lock -
	 * undefined behaviour). */
	for (I = 0; I < MEMORY_REG_SHARDS; ++I)
	{
		RegEntry* Entries;
		ISize Capacity;

		AcquireSRWLockExclusive(&GlobalMemory.Registry[I].Lock);
		Entries = GlobalMemory.Registry[I].Entries;
		Capacity = GlobalMemory.Registry[I].Capacity;
		GlobalMemory.Registry[I].Entries = NULL;
		GlobalMemory.Registry[I].Capacity = 0;
		GlobalMemory.Registry[I].Count = 0;
		GlobalMemory.Registry[I].Tombs = 0;
		ReleaseSRWLockExclusive(&GlobalMemory.Registry[I].Lock);

		RegTableFree(Entries, Capacity);
	}

	/* invalidate per-thread caches BEFORE the memory they point into is
	 * released (the slab reset takes the module lock, so a concurrent FLS
	 * callback either finishes first or aborts on the new epoch; it also
	 * frees the FLS index so the callback cannot outlive this library,
	 * e.g. inside a hot-reloaded game DLL) */
	MEMORY_REL_STORE64(&GlobalMemory.Epoch, GlobalMemory.Epoch + 1);
	MemorySlab_GlobalReset(GlobalMemory.Epoch);

	/* null the meta span BEFORE its release: an in-flight FLS callback
	 * that passed the unlocked epoch checks must see a dead span under
	 * the lock, not a freed base (both epochs move together on a reset,
	 * so only the span check stops it from reading the released holder) */
	MetaBase = GlobalMemory.MetaBase;
	GlobalMemory.MetaBase = NULL;
	GlobalMemory.MetaSize = 0;
	GlobalMemory.MetaCommitted = 0;
	GlobalMemory.MetaBump = 0;
	VirtualFree(MetaBase, 0, MEM_RELEASE);
	VirtualFree(GlobalMemory.ReserveBase, 0, MEM_RELEASE);

	GlobalMemory.ReserveBase = NULL;
	GlobalMemory.ReserveSize = 0;
	GlobalMemory.FreeList = NULL;
	GlobalMemory.NodeCache = NULL;
	GlobalMemory.CommittedBytes = 0;
	GlobalMemory.PeakCommittedBytes = 0;
	GlobalMemory.AllocatorsAlive = 0;
	memset(&GlobalMemory.Allocators, 0, sizeof(GlobalMemory.Allocators));

	InterlockedExchange(&GlobalMemory.Initialized, 0);

	Memory_Report("[MEMORY] shut down");
}

void Memory_GetGlobalStats(MemoryGlobalStats* Out)
{
	if (Out == NULL)
	{
		return;
	}
	Out->ReservedBytes = GlobalMemory.ReserveSize;
	Out->CommittedBytes = MEMORY_ACQ_LOAD64(&GlobalMemory.CommittedBytes);
	Out->PeakCommittedBytes = MEMORY_ACQ_LOAD64(&GlobalMemory.PeakCommittedBytes);
	Out->MetaBytesUsed = GlobalMemory.MetaBump;
	Out->AllocatorsAlive = MEMORY_ACQ_LOAD64(&GlobalMemory.AllocatorsAlive);
	Out->LiveAllocations = (U64)MemoryReg_Count();
}

ISize Memory_GetLeakCount()
{
	return MemoryReg_Count();
}

void Memory_ReportLeaks()
{
	MemoryReg_Report();
}

Bool Memory_GetTagUsage(U32 Tag, U64* OutCount, U64* OutBytes)
{
	return MemoryReg_TagUsage(Tag, OutCount, OutBytes);
}
