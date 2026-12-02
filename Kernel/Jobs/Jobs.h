#pragma once

/*
        Central Jobs Module - the worker pool on top of Threading: job
        submit, counters, wait handles and the main-thread completion queue

        Rules
        ================================================================================
        - Call Memory_Initialize() and Threading_Initialize() first, then
                        Jobs_Initialize(), from the main thread. Jobs_Shutdown() joins
                        every worker (an entry that never returns blocks it forever),
                        frees the still queued jobs and completions without running them
                        and releases the module objects; call it before
                        Threading_Shutdown().
        - Submit from any thread, including job entries (a job may submit
                        jobs). Jobs_Submit only queues: a false return means the job
                        never ran and the caller decides what to do; entries are never
                        run inline.
        - Coarse dependencies only: never block a job entry on counters,
                        wait handles or Jobs_WaitForAll when the awaited work needs
                        another job of the same pool - with every worker blocked the
                        pool deadlocks. Release chains through completions instead.
        - A completion runs on the main thread inside Jobs_RunCompletions()
                        (call it once per frame, before the systems that consume the
                        results - the renderer is main thread only). Completions run in
                        finish order, not submit order; a completion may submit jobs.
        - A counter is +1 on submit (before the job is queued) and -1 when
                        the entry returns: zero means every entry returned, the
                        completions may still sit in the queue. A wait handle is +1 on
                        submit and -1 when the job is fully done (its completion is
                        queued): zero means that wave is fully done. Jobs_WaitForAll
                        returns when the queue is drained and every entry has returned
                        and queued its completion (not necessarily run).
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
        - Counter waits spin with Yield up to JOBS_SPIN_YIELDS times, then
                        pace with 1 ms sleeps; millisecond timeouts use the OS tick
                        counter. Wait handles block on the Threading condition pair in a
                        predicate loop (spurious wakes are safe).
        - The job queue is a FIFO under one mutex; one worker wakes per
                        submitted job. Job and completion records come from the module's
                        internal gp (the engine malloc fast path, thread safe).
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

typedef struct JobsSubmit
{
        JobsEntryFn Entry; // required, runs on a worker
        void* UserData; // optional, handed to Entry and Complete
        JobsCompleteFn Complete; // optional, runs on the main thread after Entry returns
        JobsCounter* Counter; // optional, +1 on submit, -1 when Entry returns
        JobsWait* Wait; // optional, +1 on submit, -1 when the job is fully done
} JobsSubmit;

/* Queue the job onto the worker pool (from any thread, workers included).
* Returns false before initialization, for a NULL Job or a NULL Entry, or
* when the job record cannot be allocated; the job is never run inline. */
Bool Jobs_Submit(const JobsSubmit* Job);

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
