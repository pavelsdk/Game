#pragma once

/*
	MemoryInternal.h - internal declarations for the memory module.
	Include only from the Memory*.c files; never from engine code.
*/

#include <windows.h>
#include <intrin.h>

#include "../Utils/Types.h"
#include <string.h>
#include <stdio.h>

#include "Memory.h"

// Small helpers

#define MEMORY_UNUSED(X) ((void)(X))
#define MEMORY_ARRAY_COUNT(A) (sizeof(A) / sizeof((A)[0]))
#define MEMORY_UNUSED_ARG(X) MEMORY_UNUSED(X)

// Compile-time assert (works in every C17 compiler incl. MSVC C mode).
#define MEMORY_STATIC_ASSERT(Name, Cond) \
	typedef C8 MemoryStaticAssert_##Name[(Cond) ? 1 : -1]

#if defined(_MSC_VER)
#  define MEMORY_THREAD_LOCAL __declspec(thread)
#else
#  define MEMORY_THREAD_LOCAL _Thread_local
#endif

// Member/struct alignment to a cache line.
#if defined(_MSC_VER)
#  define MEMORY_CACHE_ALIGN __declspec(align(64))
#else
#  define MEMORY_CACHE_ALIGN __attribute__((aligned(64)))
#endif

// Thread-local fast assert-style check macro. Disable with -DMEMORY_NO_ASSERT.
#if !defined(MEMORY_NO_ASSERT)
#  include <assert.h>
#  define MEMORY_ASSERT(X) assert(X)
#else
#  define MEMORY_ASSERT(X) ((void)0)
#endif

#if defined(__GNUC__) || defined(__clang__)
#  define MEMORY_LIKELY(X) __builtin_expect(!!(X), 1)
#  define MEMORY_UNLIKELY(X) __builtin_expect(!!(X), 0)
#else
#  define MEMORY_LIKELY(X) (X)
#  define MEMORY_UNLIKELY(X) (X)
#endif

/* Atomics (MSVC Interlocked* wrapped with clean signatures).
 * All operations have SEQ_CST semantics. */

#define MEMORY_CAS64(P, Exch, Cmp) \
	((U64)InterlockedCompareExchange64((volatile long long*)(P),      \
											(long long)(Exch),              \
											(long long)(Cmp)))

#define MEMORY_XADD64(P, V) \
	((U64)InterlockedExchangeAdd64((volatile long long*)(P),          \
										(long long)(V)))

#define MEMORY_INC64(P) \
	((U64)InterlockedIncrement64((volatile long long*)(P)))

#define MEMORY_DEC64(P) \
	((U64)InterlockedDecrement64((volatile long long*)(P)))

 /* Atomically test-and-set / test-and-reset bit b of a 32-bit word. Both
  * return the previous bit value (0 or 1). The intrinsic prototypes take
  * long volatile*, so the word pointer is cast to exactly that type (an
  * explicit cast keeps /W4 /WX quiet); the lock-prefixed instruction is
  * atomic regardless of the pointee signedness. */
#define MEMORY_BIT_SET(W, B) \
	((unsigned char)_interlockedbittestandset((long volatile*)(W), (long)(B)))

#define MEMORY_BIT_RESET(W, B) \
	((unsigned char)_interlockedbittestandreset((long volatile*)(W), (long)(B)))

  /* Atomic plain loads/stores.
   *
   * Relaxed loads (MEMORY_LOAD64) are plain aligned volatile accesses; they
   * cannot be torn on x64/ARM64 and any staleness is always validated by a
   * subsequent CAS. Acquire loads and release stores use Interlocked RMW
   * intrinsics on MSVC/ARM64 so the code is correct under /volatile:iso (a
   * plain volatile load is NOT acquire there). On MSVC/x64 an aligned plain
   * load/store already has acquire/release semantics in hardware, so the
   * wrappers below use a volatile access plus a compiler barrier only; the
   * locked RMW forms stay for ARM64. The non-MSVC branch exists ONLY for
   * the POSIX verification shim (scripts/shim) and mirrors the same
   * semantics with compiler builtins so ThreadSanitizer can model them. */

#if defined(_MSC_VER)
#  define MEMORY_LOAD64(P) (*(volatile U64*)(P))
#  if defined(_M_X64_)
#    define MEMORY_COMPILER_BARRIER() _ReadWriteBarrier()
static inline U64 Memory_AcquireLoad64(volatile U64* Address)
{
	U64 Value = *Address;
	MEMORY_COMPILER_BARRIER();
	return Value;
}
static inline U32 Memory_AcquireLoad32(volatile U32* Address)
{
	U32 Value = *Address;
	MEMORY_COMPILER_BARRIER();
	return Value;
}
static inline void Memory_ReleaseStore64(volatile U64* Address, U64 Value)
{
	MEMORY_COMPILER_BARRIER();
	*Address = Value;
}
static inline void Memory_ReleaseStore32(volatile U32* Address, U32 Value)
{
	MEMORY_COMPILER_BARRIER();
	*Address = Value;
}
#    define MEMORY_ACQ_LOAD64(P) Memory_AcquireLoad64((volatile U64*)(P))
#    define MEMORY_ACQ_LOAD32(P) Memory_AcquireLoad32((volatile U32*)(P))
#    define MEMORY_REL_STORE64(P, V) Memory_ReleaseStore64((volatile U64*)(P), (U64)(V))
#    define MEMORY_REL_STORE32(P, V) Memory_ReleaseStore32((volatile U32*)(P), (U32)(V))
#  else
#    define MEMORY_ACQ_LOAD64(P) \
		((U64)InterlockedCompareExchange64(                             \
			(volatile long long*)(P), 0, 0))
#    define MEMORY_ACQ_LOAD32(P) \
		((U32)InterlockedCompareExchange(                               \
			(volatile long*)(P), 0, 0))
#    define MEMORY_REL_STORE64(P, V) \
		((void)InterlockedExchange64((volatile long long*)(P),              \
									 (long long)(U64)(V)))
#    define MEMORY_REL_STORE32(P, V) \
		((void)InterlockedExchange((volatile long*)(P),                    \
								   (long)(U32)(V)))
#  endif
#else
#  define MEMORY_LOAD64(P) __atomic_load_n((P), __ATOMIC_RELAXED)
#  define MEMORY_ACQ_LOAD64(P) __atomic_load_n((P), __ATOMIC_ACQUIRE)
#  define MEMORY_REL_STORE64(P, V) __atomic_store_n((P), (U64)(V), __ATOMIC_RELEASE)
#  define MEMORY_ACQ_LOAD32(P) __atomic_load_n((P), __ATOMIC_ACQUIRE)
#  define MEMORY_REL_STORE32(P, V) __atomic_store_n((P), (U32)(V), __ATOMIC_RELEASE)
#endif

   // Ranges

static inline Bool Memory_IsPow2(U64 X)
{
	return X != 0 && (X & (X - 1)) == 0;
}

/* Smallest power of two >= x. Returns 0 when x > 2^63 (the caller MUST
 * check - never feed the result back into a loop). */
static inline U64 Memory_RoundUpPow2(U64 X)
{
	if (X <= 1)
	{
		return 1;
	}
	if (X > ((U64)1 << 63))
	{
		return 0; // would wrap
	}
#if defined(_MSC_VER)
	{
		unsigned long Idx;
		_BitScanReverse64(&Idx, X - 1);
		return (U64)1 << (Idx + 1);
	}
#else
	return (U64)1 << (64 - __builtin_clzll(X - 1));
#endif
}

static inline U64 Memory_AlignUp(U64 X, U64 A)
{
	MEMORY_ASSERT(Memory_IsPow2(A));
	return (X + A - 1) & ~(A - 1);
}

// Align an absolute address.
static inline UPointer Memory_AlignUpAddr(UPointer A, UPointer Align)
{
	MEMORY_ASSERT(Align != 0 && Memory_IsPow2((U64)Align));
	return (A + Align - 1) & ~(UPointer)(Align - 1);
}

// log2 floor of a nonzero value (intrinsic).
static inline U32 Memory_Log2U64(U64 X)
{
	MEMORY_ASSERT(X != 0);
#if defined(_MSC_VER)
	{
		unsigned long Idx;
		_BitScanReverse64(&Idx, X);
		return (U32)Idx;
	}
#else
	return (U32)(63 - __builtin_clzll(X));
#endif
}

// Reporting

/* printf-style, newline-terminated messages through the sink. Never call
 * while holding an internal memory module lock: collect the data under the lock,
 * emit after releasing. */
void Memory_Report(STR Fmt, ...);

// Copy Src into a fixed 32-byte name field (always NUL-terminated).
void Memory_CopyName(C8 Dst[32], STR Src);

/* Poison pattern fill: n must be a multiple of 4 (all memory blocks are).
 * Fills 8 or 16 bytes at a time. */
void MemoryPoison_Fill(void* P, ISize N, U32 Pattern);

// Verify n bytes all equal pattern; report + return false on mismatch.
Bool MemoryPoison_Check(const void* P, ISize N, U32 Pattern, STR File, int Line, STR What);

/* Verify n bytes all equal pattern WITHOUT reporting (for checks that
 * must run under a lock; the caller reports after releasing). */
Bool MemoryPoison_Valid(const void* P, ISize N, U32 Pattern);

/* Silent reuse check: every 4-byte half-word must be FRESH or FREED
 * (mixed transitions are legal); for under-lock overrun checks. */
Bool MemoryPoison_ValidReuse(const void* P, ISize N);

/* Verify every 4-byte word of a block being handed out is FRESH or FREED
 * (a page-straddling block may legitimately mix both); report on any
 * other value (write-after-free). */
Bool MemoryPoison_CheckReuse(const void* P, ISize N, STR File, int Line, STR What);

/* Capture up to max return addresses into frames; returns the count.
 * Returns 0 when callstack capture is disabled. */
U32 Memory_CaptureStack(void** Frames, U32 Max);

// Central state (MemoryCore.c)

enum
{
	MemoryPoisonFresh = 0xCDCDCDCDu, // freshly committed, never handed out
	MemoryPoisonFreed = 0xDEADBEEFu // handed back by the user
};

// Runtime feature flags, resolved from MemoryInitParams.Flags at init.
typedef struct MemoryFeatures
{
	Bool Poison; // fill/verify poison patterns
	Bool Track; // leak registry on
	Bool Report; // diagnostics on
	Bool Stats; // per-allocator counters on
	Bool Stacks; // callstack capture in the registry
} MemoryFeatures;

extern MemoryFeatures GlobalFeatures;

extern U32 GlobalPageSize; // 4096 on x64
extern U32 GlobalAllocGran; // 65536 on x64

/* Metadata allocator: 16-byte aligned bump over a dedicated reservation.
 * Never frees individual blocks (freed wholesale at Memory_Shutdown); only
 * long-lived recycled structures (chunk free-list nodes, thread magazines)
 * live here - allocator metadata itself lives inside each allocator's
 * chunk. Thread safe. SILENT on failure (callers may hold locks; they
 * report at a safe point themselves). */
void* MemoryMeta_Alloc(ISize Size);

/* True when p lies inside the *current* metadata region (used to validate
 * per-thread caches across shutdown/re-init cycles). */
Bool MemoryMeta_Contains(const void* P);

/* Bumped on every Memory_Initialize(); per-thread caches compare their copy
 * against this and drop stale pointers without dereferencing them. */
U64 Memory_Epoch();

/* Carve size bytes aligned to alignment out of the central reservation.
 * The alignment is applied to the absolute address (the reserve base is
 * 64 KiB aligned, so anything above that needs the address, not the
 * offset). The pages stay uncommitted (PAGE_NOACCESS). Returns NULL when
 * the reservation cannot satisfy the request. Thread safe. SILENT on
 * failure (some callers hold allocator locks and report themselves); a
 * tail that cannot be recorded is leaked, never double-allocated. */
void* MemoryChunk_Reserve(ISize Size, ISize Alignment);

/* Commit [base, base+size) (must lie inside one reserved chunk). Fills
 * with MemoryPoisonFresh when poisoning is on. SILENT on failure (callers
 * may hold locks). */
Bool MemoryChunk_Commit(void* Base, ISize Size);

/* Decommit and return [base, base+size) to the central reservation.
 * Accounting is symmetric with MemoryChunk_Reserve: the range is page-rounded
 * exactly like the reservation was. */
void MemoryChunk_Release(void* Base, ISize Size);

/* Same, but subtract Accounted from the committed counter instead of the
 * symmetric page-rounded length. Pass 0 when nothing was committed yet
 * (commit-failure paths) so the counter never underflows. */
void MemoryChunk_ReleasePartial(void* Base, ISize Size, U64 Accounted);

/* Decommit [base, base+size) without returning it to the free list and
 * without accounting (the owning allocator's page bitmap stays
 * authoritative). Used by buddy free-time decommit and linear trim. */
Bool MemoryChunk_Decommit(void* Base, ISize Size);

/* Commit pages [first_page, first_page + page_count) of origin, where
 * origin is page-aligned and words is a caller-owned bitmap with one bit
 * per page of origin (word_count words). Pages already marked in the
 * bitmap are skipped; each maximal run of uncommitted pages is committed
 * with a single VirtualAlloc. Bits are set ONLY for pages that were
 * actually committed, so a failed range leaves the bitmap accurate. All
 * bitmap access is done under the owning allocator's lock. SILENT.
 * Returns false on VirtualAlloc failure (successfully committed runs stay
 * marked). */
Bool MemoryChunk_CommitPageRange(U8* Origin, ISize FirstPage, ISize PageCount, U32* Words, ISize WordCount);

/* Clear + count the committed bits of [first_page, first_page+page_count):
 * returns the byte total via *out_bytes. Bitmap under the caller's lock. */
void MemoryChunk_ClearPageRange(U32* Words, ISize FirstPage, ISize PageCount, U64* OutBytes);

// Stats (no-ops when MemoryFlagNoStats / release default)

typedef struct MemoryStatsCore
{
	volatile U64 LiveAllocs;
	volatile U64 LiveBytes;
	volatile U64 PeakAllocs;
	volatile U64 PeakBytes;
} MemoryStatsCore;

void MemoryStat_Alloc(MemoryStatsCore* S, U64 Bytes);
void MemoryStat_Free(MemoryStatsCore* S, U64 Bytes);
void MemoryStat_Read(const MemoryStatsCore* S, MemoryStats* Out);

// Allocator registry (for the shutdown sanity report)

typedef struct MemoryAllocatorNode
{
	struct MemoryAllocatorNode* Next;
	struct MemoryAllocatorNode* Prev;
	U8 Kind; // MemoryKindXXX
	C8 Name[32];
} MemoryAllocatorNode;

// Leak registry (sharded by pointer hash; tables live in chunks)

enum
{
	MemoryKindBuddy = 0,
	MemoryKindPool = 1,
	MemoryKindSlab = 2,
	MemoryKindLinear = 3,
	MemoryKindGp = 4
};

/* Register a live allocation (no-op when tracking is off). Owner is the
 * owning allocator's MemoryAllocatorNode (its name groups leak-report lines
 * and its pointer keys the per-owner summary); may be NULL. */
void MemoryReg_Insert(void* P, U64 Size, U32 Tag, STR File, int Line, const MemoryAllocatorNode* Owner, U8 Kind);

/* Unregister. Returns false when the pointer was not tracked (bad free);
 * the caller reports. Returns true when tracking is off. */
Bool MemoryReg_Remove(void* P);

/* Drop every entry owned by Owner (an allocator with live allocations is
 * being destroyed; the entries would otherwise produce spurious
 * "already registered" reports when the address is reused). */
void MemoryReg_PurgeOwner(const MemoryAllocatorNode* Owner);

ISize MemoryReg_Count();
void MemoryReg_Report();

// Live usage of one tag (false when tracking is off).
Bool MemoryReg_TagUsage(U32 Tag, U64* OutCount, U64* OutBytes);

/* Allocator registry (for the shutdown sanity report).
 * Link/unlink are called under the core lock by the create/destroy paths. */
void Memory_AllocatorRegister(MemoryAllocatorNode* N, U8 Kind, STR Name);
void Memory_AllocatorUnregister(MemoryAllocatorNode* N);

/* Reset the slab module's global state for a new epoch (called by
 * Memory_Initialize and Memory_Shutdown so a fresh init starts with clean TLS-slot
 * state; shutdown also frees the FLS index so a hot-reloaded memory.dll
 * leaves no callback pointing at unloaded code). */
void MemorySlab_GlobalReset(U64 Epoch);

/* Map a pointer to the owning slab cache with one mask, given the uniform
 * slab size all GP class caches use. Returns NULL when the masked header
 * is not a slab header. The caller range-checks the pointer first (a
 * masked read on a foreign pointer could touch an unmapped page). */
MemorySlab* MemorySlab_OwnerAt(const void* Ptr, U64 SlabSize);

// Fault injection (test builds only, -DMEMORY_TESTING)

#ifdef MEMORY_TESTING
// Fail the next n MemoryMeta_Alloc calls (0 = never, -1 = reset).
void Memory_TestMetaFailAfter(int N);
// Number of registry inserts dropped by probe overflow (must stay 0).
U64 Memory_TestRegDropped();
#endif
