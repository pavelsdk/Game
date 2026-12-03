#pragma once

/*
        Central Jobs Module - the worker pool on top of Threading: job submit
        with priorities, counters, wait handles, the parallel-for helper and
        the main-thread completion queue

        Rules
        ================================================================================
        - Call Memory_Initialize() and Threading_Initialize() first, then
                        Jobs_Initialize(), from the main thread. Jobs_Shutdown() joins
                        every worker (an entry that never returns blocks it forever),
                        frees the still queued jobs and completions without running them
                        and releases the module objects; call it before
                        Threading_Shutdown(). Stop submitting before the shutdown:
                        a submit that races it is refused, not queued.
        - Submit from any thread, including job entries (a job may submit
                        jobs). Jobs_Submit only queues: a false return means the job
                        never ran and the caller decides what to do; entries are never
                        run inline.
        - Priorities are a scheduling hint: a job lands in the queue class
                        of its submit (an out-of-range value maps to normal) and a
                        worker always takes the highest priority non-empty queue, so
                        within one class FIFO order holds while classes may overtake
                        each other. There is no preemption: an entry that already runs
                        is never interrupted, so a low job can finish while high jobs
                        wait behind it.
        - Coarse dependencies only: never block a job entry on counters,
                        wait handles or Jobs_WaitForAll when the awaited work needs
                        another job of the same pool - with every worker blocked the
                        pool deadlocks. Release chains through completions instead.
                        Jobs_ParallelFor is the pool friendly shape of that rule: it
                        never blocks (the wave completion is queued by the last chunk
                        to return), so it is safe to start from a job entry.
        - A completion runs on the main thread inside Jobs_RunCompletions()
                        (call it once per frame, before the systems that consume the
                        results - the renderer is main thread only). Completions run in
                        finish order, not submit order; a completion may submit jobs.
        - A counter is +1 on submit (before the job is queued) and -1 when
                        the entry returns: zero means every entry returned, the
                        completions may still sit in the queue. A wait handle is +1 on
                        submit and -1 when the job is fully done (its completion is
                        queued): zero means that wave is fully done. For a parallel
                        for wave the counter and the wait handle count per chunk, and
                        the wave completion is queued before the last chunk reports
                        done. Jobs_WaitForAll returns when the queue is drained and
                        every entry has returned and queued its completion (not
                        necessarily run).
        - Counters are embeddable values. Wait handles are module objects
                        and one-shot like the Threading objects: destroy one only after
                        the jobs that reference it are done. Destroying the module while
                        wait handles are alive leaks them to the memory module's
                        shutdown report.
        - Failures never crash the process: functions return NULL /
                        false / 0. The module is silent.

        Notes
        ================================================================================
        - The default worker count is the logical processor count - 1 (at
                        least 1; the main thread keeps one core busy for itself), capped
                        at JOBS_MAX_WORKERS. Workers are named "jobs worker N" for
                        debuggers, best effort like every thread name.
        - Jobs_Submit counts the job into the counter and the wait handle
                        before it is queued, so a wait started after the submit returns
                        always sees the pending job.
        - The job queues are one FIFO per priority class under one mutex;
                        a worker wakes per submitted job and drains high before normal
                        before low. Job and completion records come from the module's
                        internal gp (the engine malloc fast path, thread safe).
        - Jobs_ParallelFor aims at JOBS_PARALLEL_FOR_CHUNKS_PER_WORKER
                        chunks per worker when ChunkSize is 0, so workers that finish
                        early steal the next chunk. A failed chunk submit aborts the
                        rest of the wave: the chunks already queued still run, the
                        counter and the wait handle stay balanced and the completion
                        still fires when they are done (OutCompletionPending reports
                        it, so the caller never queues a second completion).
        - Counter waits spin with Yield up to JOBS_SPIN_YIELDS times, then
                        pace with 1 ms sleeps; millisecond timeouts use the OS tick
                        counter. Wait handles block on the Threading condition pair in a
                        predicate loop (spurious wakes are safe).
        - Stats are advisory atomics (submitted, executed, completed,
                        dropped) and reset at shutdown.

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Jobs\Jobs.c), built as the
                        static Kernel.lib.
*/


#include "../Threading/Threading.h"

// Timeout for every wait function: wait forever (same value as Threading).
#define JOBS_WAIT_INFINITE THREADING_WAIT_INFINITE

// Largest worker pool the module starts (the default count clamps here).
#define JOBS_MAX_WORKERS 256

// Pure Yield spins of a counter wait before it starts pacing with 1 ms sleeps.
#define JOBS_SPIN_YIELDS 4096

// Chunks per worker the parallel-for helper aims for when ChunkSize is 0.
#define JOBS_PARALLEL_FOR_CHUNKS_PER_WORKER 8

typedef struct JobsParams
{
        U32 WorkerCount; // 0 -> logical processors - 1 (at least 1), capped at JOBS_MAX_WORKERS
        STR Name; // optional, copied into memory reports ("jobs" when NULL)
} JobsParams;

/* Start the worker pool. Returns false when the threading module is not
* initialized or a module object or worker thread cannot be created (the
* pool is then fully released). Calling it again while initialized returns
* true without touching the state. */
Bool Jobs_Initialize(const JobsParams* Params);

/* Join every worker (a stuck entry blocks this forever), free the queued
* jobs and completions without running them and release the module
* objects. Safe to call twice. */
void Jobs_Shutdown();

Bool Jobs_IsInitialized();

// Workers of the live pool; 0 before initialization and after shutdown.
U32 Jobs_GetWorkerCount();

// Job entry and completion

/* Runs on a worker thread. Must not block on this pool's waits (see the
* rules above) and must not touch main-thread-only systems. */
typedef void (*JobsEntryFn)(void* UserData);

/* Runs on the main thread through Jobs_RunCompletions, after the entry of
* the same job returned. */
typedef void (*JobsCompleteFn)(void* UserData);

// Counter - embeddable atomic head-count of outstanding work

typedef struct JobsCounter
{
        volatile long Count; // internal, leave it initialized to JOBS_COUNTER_INIT
} JobsCounter;

#define JOBS_COUNTER_INIT { 0 }

/* Atomically add Value (negative allowed) to the count. NULL-safe. */
void JobsCounter_Add(JobsCounter* Counter, I32 Value);

// Current count; 0 for a NULL counter.
I32 JobsCounter_Value(const JobsCounter* Counter);

/* Spin until the count reaches zero. Returns false for a NULL counter or
* on a timeout (Milliseconds, JOBS_WAIT_INFINITE waits forever). */
Bool JobsCounter_WaitZero(JobsCounter* Counter, U32 Milliseconds);

// Wait handle - allocated blocking handle over outstanding work

typedef struct JobsWait JobsWait;

/* Create an idle (already done) wait handle. Returns NULL before
* initialization or when the module objects cannot be allocated. */
JobsWait* JobsWait_Create();

/* Destroy and release the object. One-shot: the jobs that reference it
* must be done already. NULL-safe. */
void JobsWait_Destroy(JobsWait* Wait);

/* Block until the handle is fully done (no submitted job references it).
* Returns false for a NULL handle or on a timeout. */
Bool JobsWait_Wait(JobsWait* Wait, U32 Milliseconds);

// Job submit

// Queue class of a submitted job: the scheduling hint of the worker pool.
typedef enum JobsPriority
{
        JobsPriorityNormal = 0, // the default class, also for every out-of-range value
        JobsPriorityLow = 1, // background work, drained last
        JobsPriorityHigh = 2, // time critical work, drained first
        JobsPriorityCount = 3
} JobsPriority;

typedef struct JobsSubmit
{
        JobsEntryFn Entry; // required, runs on a worker
        void* UserData; // optional, handed to Entry and Complete
        JobsCompleteFn Complete; // optional, runs on the main thread after Entry returns
        JobsCounter* Counter; // optional, +1 on submit, -1 when Entry returns
        JobsWait* Wait; // optional, +1 on submit, -1 when the job is fully done
        JobsPriority Priority; // optional queue class, out-of-range maps to normal
} JobsSubmit;

/* Queue the job onto the worker pool (from any thread, workers included).
* Returns false before initialization, once the shutdown started, for a
* NULL Job or a NULL Entry, or when the job record cannot be allocated;
* the job is never run inline. */
Bool Jobs_Submit(const JobsSubmit* Job);

// Parallel for

/* Runs on a worker thread once per chunk with the half-open range
* [Index, Index + Count) of the parallel loop. Same rules as JobsEntryFn. */
typedef void (*JobsParallelForFn)(void* UserData, U64 Index, U64 Count);

typedef struct JobsParallelFor
{
        JobsParallelForFn Entry; // required, runs on a worker for every chunk
        void* UserData; // optional, handed to Entry and Complete
        JobsCompleteFn Complete; // optional, runs on the main thread after every chunk returned
        JobsCounter* Counter; // optional, +1 per chunk on submit, -1 when the chunk entry returns
        JobsWait* Wait; // optional, +1 per chunk on submit, -1 when the chunk is fully done
        JobsPriority Priority; // optional queue class of every chunk
        U64 Count; // required, the element count of the range
        U64 ChunkSize; // 0 -> derived from the worker count, at least 1
} JobsParallelFor;

/* Split the range into chunks, submit one job per chunk onto the worker
* pool and return at once. Never blocks the pool: the last chunk to return
* queues Complete on the main-thread completion queue. Returns false
* before initialization, for a NULL For, a NULL Entry or a zero Count
* (nothing was submitted), or when a chunk cannot be allocated or
* submitted; the already queued chunks still run either way.
* OutCompletionPending (optional, set to false first) tells the caller
* which failure shape happened: true when at least one chunk was queued -
* the wave then delivers its completion exactly once, partial or not - and
* false when nothing was submitted, so the caller must handle the failure
* itself (queueing its own completion as well would run it twice). */
Bool Jobs_ParallelFor(const JobsParallelFor* For, Bool* OutCompletionPending);

// Main-thread completion queue

/* Run and free every completion queued so far, in finish order. Call once
* per frame from the main thread (completions may submit more jobs). */
void Jobs_RunCompletions();

// Whole-pool wait

/* Block until every submitted entry has returned and queued its
* completion (the completions are not run by this). Returns false before
* initialization or on a timeout. Do not call this from a job entry. */
Bool Jobs_WaitForAll(U32 Milliseconds);

// Stats (advisory atomics)

typedef struct JobsStats
{
        U32 WorkerCount; // workers of the live pool
        U64 Submitted; // jobs accepted by submit
        U64 Executed; // entries that returned
        U64 Completed; // completions run on the main thread
        U64 Dropped; // jobs, completions and lost records freed without running
} JobsStats;

/* Snapshot of the counters above (all zero when not initialized). NULL-safe. */
void Jobs_GetStats(JobsStats* Out);
