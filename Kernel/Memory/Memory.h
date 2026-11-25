#pragma once

/*
        Central Memory Management Module

        Rules
        ================================================================================
        - Call Memory_Initialize() before anything else, from the main thread.
        - Create/destroy are NOT thread safe per allocator instance (create
                        allocators during startup, or externally synchronize). Alloc/free ARE
                        thread safe.
        - Buddy allocations are freed with the size (and alignment) they were
                        allocated with: the price of a zero-overhead headerless buddy.
        - Freeing a pointer that was never handed out by that allocator but falls
                        inside its span is undefined behaviour (as with free()); it usually
                        trips a validation check, but may crash if the memory is not mapped.
        - Sizes are never zero; misaligned/invalid parameters return NULL / false
                        and are reported through the report sink.

        Limits
        ================================================================================
        - The default 2 GiB reservation is shared by every allocator, and a buddy
                        arena is aligned to its own size: a 1 GiB buddy needs 1 GiB of
                        alignment inside the reservation, so huge arenas can fail to place even
                        when raw bytes remain.
        - MEMORY_MAX_SLAB_CACHES bounds the live magazine-backed caches. A gp
                        consumes MEMORY_GP_CLASS_COUNT (20) of them, so at most 16 gp instances
                        are alive at once by default. The engine itself already runs five (memory,
                        filesystem, threading, renderer, ui) and the map module a sixth; slots are
                        claimed lazily, so a gp over the limit fails on its first allocation from a
                        fresh size class rather than at creation. Raise the define when adding
                        more engine modules.
        - Gp has no realloc or usable-size query; sizes are exact at alloc time.
        - Debug callstack capture (MemoryFlagNoStacks off) pays one
                        CaptureStackBackTrace per tracked allocation.

        Build (standalone static library)
        - From an "x64 Native Tools Command Prompt for VS", in Kernel/Memory:
                        Build.bat             release memory.lib (/O2 /MT)
                        Build.bat debug       debug memory.lib (MEMORY_DEBUG, /MTd)
                        Build.bat release md  release memory.lib against the DLL CRT
        - Both the plain and the Dbg entry points are always exported; MEMORY_DEBUG
                        only picks which one the Memory* macros forward to.

        Allocators
        ================================================================================
        - Buddy: power-of-two variable blocks, zero per-allocation overhead, best
                        fit, coalescing; per-call alignment up to the arena size.
        - Slab: growable fixed-object caches with per-thread lock-free magazines;
                        alignment fixed at create time. Magazines are returned automatically
                        when a thread exits (FLS callback); MemorySlab_ThreadDetach() is
                        optional.
        - Pool: fixed capacity, fixed object size, fully lock-free.
        - Linear/frame: atomic bump pointer with mark/rewind; memory is never
                        returned per allocation.
        - Gp: general purpose, the engine "malloc" - 20 size classes over slab
                        caches plus an internal buddy arena for large blocks.
        - Every pointer is at least 16-byte aligned by default
                        (MEMORY_DEFAULT_ALIGNMENT); gp serves alignments up to
                        MEMORY_GP_MAX_ALIGN.
        - Debug (on when NDEBUG is not defined, runtime flags in MemoryInitParams):
                        leak registry with tag/file/line/owner/callstack, poison fill and
                        use-after-free detection, per-tag usage.
*/

#include "../Utils/Types.h"

// Default alignment for every allocation. Must be a power of two.
#ifndef MEMORY_DEFAULT_ALIGNMENT
#define MEMORY_DEFAULT_ALIGNMENT 16
#endif

// Cache line size, useful for hot per-frame data.
#define MEMORY_CACHE_LINE 64

// Number of object pointers buffered per thread in a slab cache.
#ifndef MEMORY_SLAB_MAGAZINE_SIZE
#define MEMORY_SLAB_MAGAZINE_SIZE 32
#endif

/* Maximum number of live slab caches that use thread magazines. Each
 * MemoryGp_Create() consumes MEMORY_GP_CLASS_COUNT (20) of them, plus up
 * to two aligned variants per class - but only for the (class, alignment)
 * pairs a gp actually allocates, so the 320 slots still hold five engine
 * gps with every class in use. */
#ifndef MEMORY_MAX_SLAB_CACHES
#define MEMORY_MAX_SLAB_CACHES 320
#endif

 /* MEMORY_DEBUG turns on the leak registry, callstack capture and poisoning by
  * default. It is enabled automatically unless NDEBUG is defined. Define
  * MEMORY_DEBUG=1 or 0 yourself to override; the runtime flags in
  * MemoryInitParams can switch the features off individually. The exported
  * symbol set is the same either way. */
#if !defined(MEMORY_DEBUG)
#  if !defined(NDEBUG)
#    define MEMORY_DEBUG 1
#  else
#    define MEMORY_DEBUG 0
#  endif
#endif

  // Memory tags (for the leak report; add your own >= MemoryTagUser)
enum
{
        MemoryTagUnknown = 0,
        MemoryTagEngine = 1,
        MemoryTagRenderer = 2,
        MemoryTagAudio = 3,
        MemoryTagPhysics = 4,
        MemoryTagGameplay = 5,
        MemoryTagScript = 6,
        MemoryTagAssets = 7,
        MemoryTagNetwork = 8,
        MemoryTagTemp = 9,
        MemoryTagUser = 1024 // and above: custom engine tags
};

// Printable name for a tag ("USER" / "UNKNOWN" for anything else).
STR Memory_TagName(U32 Tag);

// Central manager

/* Runtime flags for MemoryInitParams.Flags (0 = defaults).
 * Defaults: with MEMORY_DEBUG: poison + track + stacks + stats are ON. In
 * release builds everything except reporting is OFF; pass the positive
 * flags to enable features selectively, or the No flags to switch debug
 * features off. */
enum
{
        MemoryFlagDefaults = 0,
        MemoryFlagNoPoison = 1U << 0, // disable poison fill/verify
        MemoryFlagNoTrack = 1U << 1, // disable the leak registry
        MemoryFlagNoReport = 1U << 2, // disable all reports (silent failure)
        MemoryFlagStats = 1U << 3, // enable per-allocator counters
        MemoryFlagNoStats = 1U << 4, // disable per-allocator counters
        MemoryFlagNoStacks = 1U << 5, // disable callstack capture (registry)
        MemoryFlagPoison = 1U << 6, // enable poison even in release builds
        MemoryFlagTrack = 1U << 7 // enable the registry even in release
};

typedef struct MemoryInitParams
{
        ISize ReserveBytes; // 0 -> 2 GiB total VirtualAlloc reservation
        ISize MetaBytes; // 0 -> 4 MiB internal metadata region
        U32 Flags; // MemoryFlagXXX, 0 = defaults
} MemoryInitParams;

// Global counters (snapshot).
typedef struct MemoryGlobalStats
{
        U64 ReservedBytes;
        U64 CommittedBytes;
        U64 PeakCommittedBytes;
        U64 MetaBytesUsed;
        U64 AllocatorsAlive;
        U64 LiveAllocations;
} MemoryGlobalStats;

/* Reserve the central region. Call once at engine startup (main thread).
 * Passing NULL uses defaults. Returns false and reports on failure. */
Bool Memory_Initialize(const MemoryInitParams* Params);

/* Leak report (if tracking enabled), then release the whole reservation.
 * All allocators must be destroyed by now; survivors are reported. Safe
 * to Memory_Initialize() again afterwards. */
void Memory_Shutdown();

Bool Memory_IsInitialized();
void Memory_GetGlobalStats(MemoryGlobalStats* Out);

/* All diagnostics (invalid frees, poison violations, leak report, ...) are
 * funneled through one callback. The default prints to stderr and to the
 * debugger. The callback must be thread safe; it may allocate through the
 * memory module (reports are never emitted while an internal lock is held,
 * and reports made from inside a sink are suppressed). */
typedef void (*MemoryReportFn)(STR Msg);
void Memory_SetReportSink(MemoryReportFn Fn);

// Per-allocator snapshot. Zero when stats are disabled.
typedef struct MemoryStats
{
        U64 LiveAllocations;
        U64 LiveBytes;
        U64 PeakAllocations;
        U64 PeakBytes;
} MemoryStats;

// Buddy allocator - variable size, power-of-two blocks, coalescing

typedef struct MemoryBuddy MemoryBuddy;

typedef struct MemoryBuddyParams
{
        ISize ArenaSize; // 0 -> 64 MiB; must be a power of two
        ISize MinBlock; // 0 -> 64 B; power of two in [16, arena/2]
        STR Name; // optional, copied, shown in reports
} MemoryBuddyParams;

MemoryBuddy* MemoryBuddy_Create(const MemoryBuddyParams* Params);
void MemoryBuddy_Destroy(MemoryBuddy* Buddy);

// Arena [base, base+size) of this buddy (for containment tests).
void MemoryBuddy_GetSpan(const MemoryBuddy* Buddy, void** Base, ISize* Size);

/* Allocate Size bytes rounded up to a power of two >= MinBlock. The result
 * is aligned to its block size (>= 16). Only ceil(size/page) pages are
 * committed. Frees must pass back the same size. */
void* MemoryBuddy_Alloc(MemoryBuddy* Buddy, ISize Size, U32 Tag);
void* MemoryBuddy_AllocDbg(MemoryBuddy* Buddy, ISize Size, U32 Tag, STR File, int Line);

/* Same, but the block is additionally aligned to Alignment (power of two,
 * up to the arena size). Free with MemoryBuddy_FreeAligned() passing the same
 * size and alignment. */
void* MemoryBuddy_AllocAligned(MemoryBuddy* Buddy, ISize Size, ISize Alignment, U32 Tag);
void* MemoryBuddy_AllocAlignedDbg(MemoryBuddy* Buddy, ISize Size, ISize Alignment, U32 Tag, STR File, int Line);

/* Returns true on success; false (and a report) on a bad pointer/size, a
 * double free, or a size that does not match the original allocation. */
Bool MemoryBuddy_Free(MemoryBuddy* Buddy, void* Ptr, ISize Size);
Bool MemoryBuddy_FreeDbg(MemoryBuddy* Buddy, void* Ptr, ISize Size, STR File, int Line);
Bool MemoryBuddy_FreeAligned(MemoryBuddy* Buddy, void* Ptr, ISize Size, ISize Alignment);
Bool MemoryBuddy_FreeAlignedDbg(MemoryBuddy* Buddy, void* Ptr, ISize Size, ISize Alignment, STR File, int Line);

void MemoryBuddy_GetStats(MemoryBuddy* Buddy, MemoryStats* Out);

#if MEMORY_DEBUG
#define MemoryBuddy_Alloc(Buddy, Size, Tag) MemoryBuddy_AllocDbg((Buddy), (Size), (Tag), __FILE__, __LINE__)
#define MemoryBuddy_AllocAligned(Buddy, Size, Alignment, Tag) MemoryBuddy_AllocAlignedDbg((Buddy), (Size), (Alignment), (Tag), __FILE__, __LINE__)
#define MemoryBuddy_Free(Buddy, Ptr, Size) MemoryBuddy_FreeDbg((Buddy), (Ptr), (Size), __FILE__, __LINE__)
#define MemoryBuddy_FreeAligned(Buddy, Ptr, Size, Alignment) MemoryBuddy_FreeAlignedDbg((Buddy), (Ptr), (Size), (Alignment), __FILE__, __LINE__)
#endif

// Slab allocator - growable object cache with per-thread magazines

typedef struct MemorySlab MemorySlab;

typedef struct MemorySlabParams
{
        ISize ObjectSize; // required, > 0
        ISize Alignment; // 0 -> MEMORY_DEFAULT_ALIGNMENT (16); power of two
        ISize SlabBytes; // 0 -> 64 KiB; rounded up to a power of two
        STR Name; // optional, copied, shown in reports
        void* User; // optional, read back with MemorySlab_GetUser (never interpreted)
} MemorySlabParams;

MemorySlab* MemorySlab_Create(const MemorySlabParams* Params);
void MemorySlab_Destroy(MemorySlab* Slab);

/* Lowest and highest+1 address ever handed out by this cache. Grows only;
 * a pointer outside the span is rejected without touching memory. */
void MemorySlab_GetSpan(const MemorySlab* Slab, void** Lo, void** Hi);

// Size (power of two) of this cache's slabs.
ISize MemorySlab_GetSlabSize(const MemorySlab* Slab);

/* The User field of the creation params (NULL when unset): owners resolve a
 * cache back to themselves with one compare, no table scan. */
void* MemorySlab_GetUser(const MemorySlab* Slab);

/* Quiet ownership test: true when Ptr is a slot-aligned object of this
 * cache (no report on failure, no state change). */
Bool MemorySlab_Owns(const MemorySlab* Slab, const void* Ptr);

// Lock-free fast path (thread magazine); falls back to the shared list.
void* MemorySlab_Alloc(MemorySlab* Slab, U32 Tag);
void* MemorySlab_AllocDbg(MemorySlab* Slab, U32 Tag, STR File, int Line);

/* Returns true on success; false (and a report) on a double free, a
 * misaligned interior pointer, or a pointer outside the cache's span. */
Bool MemorySlab_Free(MemorySlab* Slab, void* Ptr);
Bool MemorySlab_FreeDbg(MemorySlab* Slab, void* Ptr, STR File, int Line);

/* Return fully-free slabs to the central manager, keeping KeepEmpty of
 * them as a warm spare. Slabs whose objects still sit in some thread's
 * magazine cannot be reclaimed until that thread detaches or allocates
 * again. Slab metadata lives inside the slab, so it is reclaimed too. */
void MemorySlab_Trim(MemorySlab* Slab, U32 KeepEmpty);

/* Flush this thread's slab magazines back to the shared free lists and
 * recycle them. Optional: an FLS callback does this automatically when a
 * thread exits. */
void MemorySlab_ThreadDetach();

void MemorySlab_GetStats(MemorySlab* Slab, MemoryStats* Out);

#if MEMORY_DEBUG
#define MemorySlab_Alloc(Slab, Tag) MemorySlab_AllocDbg((Slab), (Tag), __FILE__, __LINE__)
#define MemorySlab_Free(Slab, Ptr) MemorySlab_FreeDbg((Slab), (Ptr), __FILE__, __LINE__)
#endif

// Pool allocator - fixed capacity, fixed object size, fully lock-free

typedef struct MemoryPool MemoryPool;

typedef struct MemoryPoolParams
{
        ISize ObjectSize; // required, > 0, <= 3 MiB
        ISize Alignment; // 0 -> MEMORY_DEFAULT_ALIGNMENT (16); power of two
        ISize Capacity; // required, > 0 (number of objects)
        STR Name; // optional, copied, shown in reports
} MemoryPoolParams;

MemoryPool* MemoryPool_Create(const MemoryPoolParams* Params);
void MemoryPool_Destroy(MemoryPool* Pool);

/* Returns NULL when the pool is exhausted (reported once, then again after
 * the next successful free). */
void* MemoryPool_Alloc(MemoryPool* Pool, U32 Tag);
void* MemoryPool_AllocDbg(MemoryPool* Pool, U32 Tag, STR File, int Line);

/* Returns true on success; false (and a report) on a double free or a
 * pointer that does not belong to this pool. */
Bool MemoryPool_Free(MemoryPool* Pool, void* Object);
Bool MemoryPool_FreeDbg(MemoryPool* Pool, void* Object, STR File, int Line);

void MemoryPool_GetStats(MemoryPool* Pool, MemoryStats* Out);

#if MEMORY_DEBUG
#define MemoryPool_Alloc(Pool, Tag) MemoryPool_AllocDbg((Pool), (Tag), __FILE__, __LINE__)
#define MemoryPool_Free(Pool, Object) MemoryPool_FreeDbg((Pool), (Object), __FILE__, __LINE__)
#endif

// Linear / frame allocator - bump pointer with mark & rewind

typedef struct MemoryLinear MemoryLinear;

typedef struct MemoryLinearParams
{
        ISize SizeBytes; // 0 -> 256 MiB reservation (lazily committed)
        STR Name; // optional, copied, shown in reports
} MemoryLinearParams;

MemoryLinear* MemoryLinear_Create(const MemoryLinearParams* Params);
void MemoryLinear_Destroy(MemoryLinear* Linear);

/* Bump-allocate (thread-safe, atomic). Memory is never returned per
 * allocation; use mark/rewind or reset. A commit failure abandons the
 * range (it is skipped until the next rewind/reset). */
void* MemoryLinear_Alloc(MemoryLinear* Linear, ISize Size);
void* MemoryLinear_AllocAligned(MemoryLinear* Linear, ISize Size, ISize Alignment);

// Mark the current top (an opaque offset).
U64 MemoryLinear_Mark(MemoryLinear* Linear);

/* Rewind to a mark previously returned by MemoryLinear_Mark(). The rewound
 * range is poisoned; a write after rewind is caught by the next
 * allocation's poison check. Rewinding below the current top requires that
 * no thread is concurrently allocating beyond the mark (rewind from the
 * owning thread only). */
void MemoryLinear_RewindTo(MemoryLinear* Linear, U64 Mark);
void MemoryLinear_Reset(MemoryLinear* Linear); // rewind to 0

/* Decommit everything above the current top page. Like rewind, trim must
 * be externally synchronized with concurrent allocations (call it from the
 * owning thread at a frame boundary). */
void MemoryLinear_Trim(MemoryLinear* Linear);

void MemoryLinear_GetStats(MemoryLinear* Linear, MemoryStats* Out);

// GP allocator - general-purpose size classes over slabs + buddy

typedef struct MemoryGp MemoryGp;

#define MEMORY_GP_CLASS_COUNT 20 // slab-cache slots used per gp instance
#define MEMORY_GP_MAX_SMALL 16384 // largest size served from a size class
#define MEMORY_GP_MAX_ALIGN 4096 // largest alignment served by GpAllocAligned
/* Uniform slab size of every class: the free path masks a pointer down
 * with this one size, so every class must use it. 128 KiB keeps the tail
 * remainder of the big classes bounded (the 16 KiB class fits 7 objects
 * instead of 3 - a 64 KiB slab wasted a quarter of itself on every slab
 * of that class) while the small classes still pack thousands of objects. */
#define MEMORY_GP_SLAB_BYTES (128u * 1024u) // uniform slab size of every class

typedef struct MemoryGpParams
{
        /* Buddy arena for allocations above MEMORY_GP_MAX_SMALL and for aligned
         * requests above 16. 0 -> 64 MiB default; (ISize)-1 disables the
         * large path. */
        ISize LargeArenaSize;
        STR Name; // optional, copied, shown in reports
} MemoryGpParams;

MemoryGp* MemoryGp_Create(const MemoryGpParams* Params);
void MemoryGp_Destroy(MemoryGp* Gp);

/* Small sizes (<= MEMORY_GP_MAX_SMALL) round up to the next class and come
 * from a magazine-backed slab cache (lock-free fast path). Larger sizes
 * come from the internal buddy arena and commit only the requested pages.
 * 16-byte aligned. */
void* MemoryGp_Alloc(MemoryGp* Gp, ISize Size, U32 Tag);
void* MemoryGp_AllocDbg(MemoryGp* Gp, ISize Size, U32 Tag, STR File, int Line);

// Alignment up to MEMORY_GP_MAX_ALIGN (larger: use MemoryBuddy_Alloc directly).
void* MemoryGp_AllocAligned(MemoryGp* Gp, ISize Size, ISize Alignment, U32 Tag);
void* MemoryGp_AllocAlignedDbg(MemoryGp* Gp, ISize Size, ISize Alignment, U32 Tag, STR File, int Line);

/* Returns true on success; false (and a report) on a double free or a
 * pointer outside the gp's span. Size-class pointers are always validated
 * (per-slab bitmap). Large-buddy pointers are validated while their pages
 * stay committed; once the buddy decommits a freed large region its header
 * page is gone, and freeing such a pointer again is undefined behaviour
 * (as with free()). */
Bool MemoryGp_Free(MemoryGp* Gp, void* Ptr);
Bool MemoryGp_FreeDbg(MemoryGp* Gp, void* Ptr, STR File, int Line);

// Return fully-free slabs of every size class to the central manager.
void MemoryGp_Trim(MemoryGp* Gp, U32 KeepEmpty);

void MemoryGp_GetStats(MemoryGp* Gp, MemoryStats* Out);

#if MEMORY_DEBUG
#define MemoryGp_Alloc(Gp, Size, Tag) MemoryGp_AllocDbg((Gp), (Size), (Tag), __FILE__, __LINE__)
#define MemoryGp_AllocAligned(Gp, Size, Alignment, Tag) MemoryGp_AllocAlignedDbg((Gp), (Size), (Alignment), (Tag), __FILE__, __LINE__)
#define MemoryGp_Free(Gp, Ptr) MemoryGp_FreeDbg((Gp), (Ptr), __FILE__, __LINE__)
#endif

// Debug helpers

// Number of tracked, not-yet-freed allocations (0 when tracking is off).
ISize Memory_GetLeakCount();

/* Print the current leak report through the report sink: every live
 * allocation with tag / owner / loc / callstack, plus per-tag and
 * per-owner summaries. */
void Memory_ReportLeaks();

/* Live usage of one tag across all allocators. Returns false when the leak
 * registry is disabled. */
Bool Memory_GetTagUsage(U32 Tag, U64* OutCount, U64* OutBytes);