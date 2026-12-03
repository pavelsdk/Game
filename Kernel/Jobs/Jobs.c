/*
        Jobs.c - worker pool over the Threading module: job submit with
        priorities, counters, wait handles, the parallel-for helper and the
        main-thread completion queue. Job and completion records live in one
        internal gp.
*/

#include "Jobs.h"

#include <windows.h>
#include <stdio.h>
#include <string.h>

// Module state

// Queue slots in drain order: high first, normal next, low last.
#define JOBS_QUEUE_COUNT 3

typedef struct JobsJob
{
        JobsEntryFn Entry;
        void* UserData;
        JobsCompleteFn Complete;
        JobsCounter* Counter;
        JobsWait* Wait;
        struct JobsJob* Next;
} JobsJob;

typedef struct JobsCompletion
{
        JobsCompleteFn Complete;
        void* UserData;
        struct JobsCompletion* Next;
} JobsCompletion;

struct JobsWait
{
        ThreadingMutex* Lock;
        ThreadingCondition* Cond;
        I64 Count; // outstanding jobs, guarded by Lock
};

typedef struct JobsParallelForWave
{
        JobsParallelForFn Entry;
        void* UserData;
        JobsCompleteFn Complete;
        volatile LONG64 Remaining; // chunks that have not returned yet
} JobsParallelForWave;

typedef struct JobsParallelForChunk
{
        JobsParallelForWave* Wave;
        U64 Index;
        U64 Count;
} JobsParallelForChunk;

typedef struct JobsState
{
        volatile long Initialized;
        volatile long Shutdown;
        U32 WorkerCount;
        ThreadingThread** Workers;
        MemoryGp* Gp;
        ThreadingMutex* QueueLock;
        ThreadingCondition* QueueCond;
        JobsJob* QueueHead[JOBS_QUEUE_COUNT]; // one FIFO per priority class, guarded by QueueLock
        JobsJob* QueueTail[JOBS_QUEUE_COUNT];
        I64 Pending; // queued + running jobs, guarded by QueueLock
        ThreadingMutex* CompletionLock;
        JobsCompletion* CompletionHead; // FIFO, guarded by CompletionLock
        JobsCompletion* CompletionTail;
        volatile LONG64 Submitted;
        volatile LONG64 Executed;
        volatile LONG64 Completed;
        volatile LONG64 Dropped;
} JobsState;

static JobsState GlobalJobs;

// Queue class helpers

static U32 JobsQueueSlot(JobsPriority Priority)
{
        if (Priority == JobsPriorityHigh)
        {
                return 0;
        }
        if (Priority == JobsPriorityLow)
        {
                return 2;
        }
        return 1; // normal and every out-of-range value
}

static Bool JobsQueueEmpty()
{
        U32 Slot;

        for (Slot = 0; Slot < JOBS_QUEUE_COUNT; ++Slot)
        {
                if (GlobalJobs.QueueHead[Slot] != NULL)
                {
                        return false;
                }
        }
        return true;
}

// Counter

static I32 JobsCounterRead(const JobsCounter* Counter)
{
        return (I32)InterlockedExchangeAdd((volatile long*)&Counter->Count, 0); // atomic read: workers dec concurrently
}

void JobsCounter_Add(JobsCounter* Counter, I32 Value)
{
        if (Counter != NULL)
        {
                InterlockedExchangeAdd(&Counter->Count, (long)Value);
        }
}

I32 JobsCounter_Value(const JobsCounter* Counter)
{
        return Counter ? JobsCounterRead(Counter) : 0;
}

Bool JobsCounter_WaitZero(JobsCounter* Counter, U32 Milliseconds)
{
        ULONGLONG Deadline = 0;
        U32 Spins = 0;

        if (Counter == NULL)
        {
                return false;
        }
        if (Milliseconds != JOBS_WAIT_INFINITE)
        {
                Deadline = GetTickCount64() + Milliseconds;
        }
        while (JobsCounterRead(Counter) != 0)
        {
                if (Milliseconds != JOBS_WAIT_INFINITE && GetTickCount64() >= Deadline)
                {
                        return false;
                }
                if (++Spins < JOBS_SPIN_YIELDS)
                {
                        Threading_Yield();
                }
                else
                {
                        Threading_Sleep(1);
                }
        }
        return true;
}

// Wait handle

static void JobsWaitAdd(JobsWait* Wait, I64 Value)
{
        ThreadingMutex_Lock(Wait->Lock);
        Wait->Count += Value;
        if (Wait->Count <= 0)
        {
                ThreadingCondition_WakeAll(Wait->Cond);
        }
        ThreadingMutex_Unlock(Wait->Lock);
}

JobsWait* JobsWait_Create()
{
        JobsWait* Wait;

        if (!GlobalJobs.Initialized)
        {
                return NULL;
        }
        Wait = (JobsWait*)MemoryGp_Alloc(GlobalJobs.Gp,
                (ISize)sizeof(JobsWait), MemoryTagEngine);
        if (Wait == NULL)
        {
                return NULL;
        }
        Wait->Lock = ThreadingMutex_Create();
        Wait->Cond = ThreadingCondition_Create();
        if (Wait->Lock == NULL || Wait->Cond == NULL)
        {
                ThreadingMutex_Destroy(Wait->Lock);
                ThreadingCondition_Destroy(Wait->Cond);
                MemoryGp_Free(GlobalJobs.Gp, Wait);
                return NULL;
        }
        Wait->Count = 0;
        return Wait;
}

void JobsWait_Destroy(JobsWait* Wait)
{
        if (Wait == NULL)
        {
                return;
        }
        ThreadingMutex_Destroy(Wait->Lock);
        ThreadingCondition_Destroy(Wait->Cond);
        MemoryGp_Free(GlobalJobs.Gp, Wait);
}

Bool JobsWait_Wait(JobsWait* Wait, U32 Milliseconds)
{
        if (Wait == NULL)
        {
                return false;
        }
        ThreadingMutex_Lock(Wait->Lock);
        while (Wait->Count != 0)
        {
                if (!ThreadingCondition_Wait(Wait->Cond, Wait->Lock, Milliseconds))
                {
                        ThreadingMutex_Unlock(Wait->Lock);
                        return false;
                }
        }
        ThreadingMutex_Unlock(Wait->Lock);
        return true;
}

// Workers

static void JobsEnqueueCompletion(JobsCompleteFn Complete, void* UserData)
{
        JobsCompletion* Record;

        Record = (JobsCompletion*)MemoryGp_Alloc(GlobalJobs.Gp,
                (ISize)sizeof(JobsCompletion), MemoryTagEngine);
        if (Record == NULL)
        {
                InterlockedIncrement64(&GlobalJobs.Dropped);
                return;
        }
        Record->Complete = Complete;
        Record->UserData = UserData;
        Record->Next = NULL;
        ThreadingMutex_Lock(GlobalJobs.CompletionLock);
        if (GlobalJobs.CompletionTail != NULL)
        {
                GlobalJobs.CompletionTail->Next = Record;
        }
        else
        {
                GlobalJobs.CompletionHead = Record;
        }
        GlobalJobs.CompletionTail = Record;
        ThreadingMutex_Unlock(GlobalJobs.CompletionLock);
}

static void JobsFinish(JobsJob* Job)
{
        JobsCounter_Add(Job->Counter, -1); // the entry returned
        if (Job->Complete != NULL)
        {
                JobsEnqueueCompletion(Job->Complete, Job->UserData);
        }
        if (Job->Wait != NULL)
        {
                JobsWaitAdd(Job->Wait, -1); // fully done: the completion is queued
        }
        InterlockedIncrement64(&GlobalJobs.Executed);
        ThreadingMutex_Lock(GlobalJobs.QueueLock);
        GlobalJobs.Pending--;
        if (GlobalJobs.Pending == 0)
        {
                ThreadingCondition_WakeAll(GlobalJobs.QueueCond); // WaitForAll waiters
        }
        ThreadingMutex_Unlock(GlobalJobs.QueueLock);
        MemoryGp_Free(GlobalJobs.Gp, Job);
}

static void JobsWorker(void* UserData)
{
        C8 Name[32];

        snprintf(Name, sizeof(Name), "jobs worker %u", (U32)(UPointer)UserData);
        Threading_SetCurrentThreadName(Name);
        for (;;)
        {
                JobsJob* Job;
                U32 Slot;

                ThreadingMutex_Lock(GlobalJobs.QueueLock);
                while (JobsQueueEmpty() && !GlobalJobs.Shutdown)
                {
                        ThreadingCondition_Wait(GlobalJobs.QueueCond, GlobalJobs.QueueLock, THREADING_WAIT_INFINITE);
                }
                if (GlobalJobs.Shutdown)
                {
                        ThreadingMutex_Unlock(GlobalJobs.QueueLock);
                        break;
                }
                Job = NULL;
                for (Slot = 0; Slot < JOBS_QUEUE_COUNT && Job == NULL; ++Slot) // highest priority class first
                {
                        Job = GlobalJobs.QueueHead[Slot];
                        if (Job != NULL)
                        {
                                GlobalJobs.QueueHead[Slot] = Job->Next;
                                if (GlobalJobs.QueueHead[Slot] == NULL)
                                {
                                        GlobalJobs.QueueTail[Slot] = NULL;
                                }
                        }
                }
                ThreadingMutex_Unlock(GlobalJobs.QueueLock);
                Job->Entry(Job->UserData);
                JobsFinish(Job);
        }
}

// Module lifetime

static void JobsDestroyObjects()
{
        ThreadingMutex_Destroy(GlobalJobs.CompletionLock);
        ThreadingCondition_Destroy(GlobalJobs.QueueCond);
        ThreadingMutex_Destroy(GlobalJobs.QueueLock);
        GlobalJobs.CompletionLock = NULL;
        GlobalJobs.QueueCond = NULL;
        GlobalJobs.QueueLock = NULL;
}

static void JobsRelease()
{
        JobsJob* Job;
        JobsCompletion* Completion;
        U32 I;
        U32 Slot;

        ThreadingMutex_Lock(GlobalJobs.QueueLock);
        GlobalJobs.Shutdown = 1;
        ThreadingMutex_Unlock(GlobalJobs.QueueLock);
        ThreadingCondition_WakeAll(GlobalJobs.QueueCond);
        for (I = 0; I < GlobalJobs.WorkerCount; ++I)
        {
                ThreadingThread_Join(GlobalJobs.Workers[I], THREADING_WAIT_INFINITE);
                GlobalJobs.Workers[I] = NULL;
        }
        ThreadingMutex_Lock(GlobalJobs.QueueLock);
        for (Slot = 0; Slot < JOBS_QUEUE_COUNT; ++Slot) // workers were joined: nobody can queue more
        {
                while (GlobalJobs.QueueHead[Slot] != NULL)
                {
                        Job = GlobalJobs.QueueHead[Slot];
                        GlobalJobs.QueueHead[Slot] = Job->Next;
                        MemoryGp_Free(GlobalJobs.Gp, Job);
                        InterlockedIncrement64(&GlobalJobs.Dropped);
                }
                GlobalJobs.QueueTail[Slot] = NULL;
        }
        GlobalJobs.Pending = 0;
        ThreadingMutex_Unlock(GlobalJobs.QueueLock);
        ThreadingMutex_Lock(GlobalJobs.CompletionLock);
        while (GlobalJobs.CompletionHead != NULL)
        {
                Completion = GlobalJobs.CompletionHead;
                GlobalJobs.CompletionHead = Completion->Next;
                MemoryGp_Free(GlobalJobs.Gp, Completion);
                InterlockedIncrement64(&GlobalJobs.Dropped);
        }
        GlobalJobs.CompletionTail = NULL;
        ThreadingMutex_Unlock(GlobalJobs.CompletionLock);
        JobsDestroyObjects();
        if (GlobalJobs.Workers != NULL)
        {
                MemoryGp_Free(GlobalJobs.Gp, GlobalJobs.Workers);
                GlobalJobs.Workers = NULL;
        }
        MemoryGp_Destroy(GlobalJobs.Gp);
        memset(&GlobalJobs, 0, sizeof(GlobalJobs));
}

Bool Jobs_Initialize(const JobsParams* Params)
{
        MemoryGpParams GpParams;
        ThreadingThreadParams ThreadParams;
        U32 Processors;
        U32 Requested;
        U32 I;
        Bool Ok = true;

        if (GlobalJobs.Initialized)
        {
                return true;
        }
        if (!Threading_IsInitialized())
        {
                return false;
        }
        memset(&GpParams, 0, sizeof(GpParams));
        GpParams.Name = (Params && Params->Name) ? Params->Name : "jobs";
        GlobalJobs.Gp = MemoryGp_Create(&GpParams);
        if (GlobalJobs.Gp == NULL)
        {
                return false;
        }
        GlobalJobs.QueueLock = ThreadingMutex_Create();
        GlobalJobs.QueueCond = ThreadingCondition_Create();
        GlobalJobs.CompletionLock = ThreadingMutex_Create();
        if (GlobalJobs.QueueLock == NULL || GlobalJobs.QueueCond == NULL || GlobalJobs.CompletionLock == NULL)
        {
                JobsDestroyObjects();
                MemoryGp_Destroy(GlobalJobs.Gp);
                GlobalJobs.Gp = NULL;
                return false;
        }
        if (Params && Params->WorkerCount > 0)
        {
                Requested = Params->WorkerCount;
        }
        else
        {
                Processors = Threading_GetProcessorCount();
                Requested = Processors > 1 ? Processors - 1 : 1; // the main thread keeps one core
        }
        if (Requested > JOBS_MAX_WORKERS)
        {
                Requested = JOBS_MAX_WORKERS;
        }
        GlobalJobs.Workers = (ThreadingThread**)MemoryGp_Alloc(GlobalJobs.Gp,
                (ISize)sizeof(ThreadingThread*) * (ISize)Requested, MemoryTagEngine);
        if (GlobalJobs.Workers == NULL)
        {
                JobsDestroyObjects();
                MemoryGp_Destroy(GlobalJobs.Gp);
                GlobalJobs.Gp = NULL;
                return false;
        }
        for (I = 0; I < Requested; ++I)
        {
                memset(&ThreadParams, 0, sizeof(ThreadParams));
                ThreadParams.Entry = JobsWorker;
                ThreadParams.UserData = (void*)(UPointer)I; // the worker names itself from the index
                GlobalJobs.Workers[I] = ThreadingThread_Create(&ThreadParams);
                if (GlobalJobs.Workers[I] == NULL)
                {
                        Ok = false;
                        break;
                }
                GlobalJobs.WorkerCount = I + 1;
        }
        if (!Ok)
        {
                JobsRelease();
                return false;
        }
        GlobalJobs.Initialized = 1; // submissions only pass once every worker runs
        return true;
}

void Jobs_Shutdown()
{
        if (!GlobalJobs.Initialized)
        {
                return;
        }
        JobsRelease();
}

Bool Jobs_IsInitialized()
{
        return GlobalJobs.Initialized != 0;
}

U32 Jobs_GetWorkerCount()
{
        return GlobalJobs.WorkerCount;
}

// Job submit

Bool Jobs_Submit(const JobsSubmit* Job)
{
        JobsJob* Record;
        U32 Slot;

        if (!GlobalJobs.Initialized || Job == NULL || Job->Entry == NULL)
        {
                return false;
        }
        // the counter and the wait handle see the job before it is queued, so a
        // wait started after this returns cannot miss it
        JobsCounter_Add(Job->Counter, 1);
        if (Job->Wait != NULL)
        {
                JobsWaitAdd(Job->Wait, 1);
        }
        Record = (JobsJob*)MemoryGp_Alloc(GlobalJobs.Gp,
                (ISize)sizeof(JobsJob), MemoryTagEngine);
        if (Record == NULL)
        {
                JobsCounter_Add(Job->Counter, -1);
                if (Job->Wait != NULL)
                {
                        JobsWaitAdd(Job->Wait, -1);
                }
                return false;
        }
        Record->Entry = Job->Entry;
        Record->UserData = Job->UserData;
        Record->Complete = Job->Complete;
        Record->Counter = Job->Counter;
        Record->Wait = Job->Wait;
        Record->Next = NULL;
        Slot = JobsQueueSlot(Job->Priority);
        ThreadingMutex_Lock(GlobalJobs.QueueLock);
        if (GlobalJobs.Shutdown) // the release joined or is draining the queues: never enqueue under it
        {
                ThreadingMutex_Unlock(GlobalJobs.QueueLock);
                MemoryGp_Free(GlobalJobs.Gp, Record);
                JobsCounter_Add(Job->Counter, -1);
                if (Job->Wait != NULL)
                {
                        JobsWaitAdd(Job->Wait, -1);
                }
                return false;
        }
        if (GlobalJobs.QueueTail[Slot] != NULL)
        {
                GlobalJobs.QueueTail[Slot]->Next = Record;
        }
        else
        {
                GlobalJobs.QueueHead[Slot] = Record;
        }
        GlobalJobs.QueueTail[Slot] = Record;
        GlobalJobs.Pending++;
        InterlockedIncrement64(&GlobalJobs.Submitted);
        ThreadingMutex_Unlock(GlobalJobs.QueueLock);
        ThreadingCondition_WakeOne(GlobalJobs.QueueCond);
        return true;
}

// Parallel for

static void JobsParallelForAccount(JobsParallelForWave* Wave, I64 Value)
{
        if (InterlockedAdd64(&Wave->Remaining, Value) == 0)
        {
                // the last chunk to return queues the completion, so nothing blocks on the wave
                if (Wave->Complete != NULL)
                {
                        JobsEnqueueCompletion(Wave->Complete, Wave->UserData);
                }
                MemoryGp_Free(GlobalJobs.Gp, Wave);
        }
}

static void JobsParallelForEntry(void* UserData)
{
        JobsParallelForChunk* Chunk = (JobsParallelForChunk*)UserData;

        Chunk->Wave->Entry(Chunk->Wave->UserData, Chunk->Index, Chunk->Count);
        JobsParallelForAccount(Chunk->Wave, -1);
        MemoryGp_Free(GlobalJobs.Gp, Chunk);
}

Bool Jobs_ParallelFor(const JobsParallelFor* For, Bool* OutCompletionPending)
{
        JobsParallelForWave* Wave;
        JobsParallelForChunk* Chunk;
        JobsSubmit Submit;
        U64 ChunkSize;
        U64 TotalChunks;
        U64 SubmittedChunks;
        U64 Index;
        Bool Ok = true;

        if (OutCompletionPending != NULL)
        {
                *OutCompletionPending = false; // set true below once a chunk is queued
        }
        if (!GlobalJobs.Initialized || For == NULL || For->Entry == NULL || For->Count == 0)
        {
                return false;
        }
        ChunkSize = For->ChunkSize;
        if (ChunkSize == 0)
        {
                ChunkSize = For->Count / ((U64)GlobalJobs.WorkerCount * JOBS_PARALLEL_FOR_CHUNKS_PER_WORKER);
                if (ChunkSize == 0)
                {
                        ChunkSize = 1;
                }
        }
        TotalChunks = For->Count / ChunkSize + (For->Count % ChunkSize != 0 ? 1 : 0);
        if (TotalChunks > (U64)INT64_MAX) // the wave count is a signed head-count
        {
                return false;
        }
        Wave = (JobsParallelForWave*)MemoryGp_Alloc(GlobalJobs.Gp,
                (ISize)sizeof(JobsParallelForWave), MemoryTagEngine);
        if (Wave == NULL)
        {
                return false;
        }
        Wave->Entry = For->Entry;
        Wave->UserData = For->UserData;
        Wave->Complete = For->Complete;
        Wave->Remaining = (LONG64)TotalChunks; // every chunk is counted before the first submit
        memset(&Submit, 0, sizeof(Submit));
        Submit.Entry = JobsParallelForEntry;
        Submit.Counter = For->Counter;
        Submit.Wait = For->Wait;
        Submit.Priority = For->Priority;
        Index = 0;
        while (Index < For->Count)
        {
                Chunk = (JobsParallelForChunk*)MemoryGp_Alloc(GlobalJobs.Gp,
                        (ISize)sizeof(JobsParallelForChunk), MemoryTagEngine);
                if (Chunk == NULL)
                {
                        Ok = false;
                        break;
                }
                U64 Count = For->Count - Index < ChunkSize ? For->Count - Index : ChunkSize;

                Chunk->Wave = Wave;
                Chunk->Index = Index;
                Chunk->Count = Count;
                Submit.UserData = Chunk;
                if (!Jobs_Submit(&Submit))
                {
                        MemoryGp_Free(GlobalJobs.Gp, Chunk);
                        Ok = false;
                        break;
                }
                Index += Count; // the record belongs to the worker from the submit on
        }
        if (!Ok)
        {
                SubmittedChunks = Index / ChunkSize; // every queued chunk advanced a full ChunkSize here
                if (SubmittedChunks == 0)
                {
                        // nothing was queued: no chunk references the wave, so it frees
                        // here without its completion (the caller handles the failure)
                        MemoryGp_Free(GlobalJobs.Gp, Wave);
                        return false;
                }
                // the failed chunk and the never submitted ones are accounted now, so the wave still completes
                JobsParallelForAccount(Wave, -((I64)TotalChunks - (I64)SubmittedChunks));
                if (OutCompletionPending != NULL)
                {
                        *OutCompletionPending = true; // the queued chunks deliver the completion
                }
        }
        else if (OutCompletionPending != NULL)
        {
                *OutCompletionPending = true; // every chunk was queued: the wave completes
        }
        return Ok;
}

// Main-thread completion queue

void Jobs_RunCompletions()
{
        JobsCompletion* List;
        JobsCompletion* Record;

        if (!GlobalJobs.Initialized)
        {
                return;
        }
        ThreadingMutex_Lock(GlobalJobs.CompletionLock);
        List = GlobalJobs.CompletionHead; // splice out, then run outside the lock
        GlobalJobs.CompletionHead = NULL;
        GlobalJobs.CompletionTail = NULL;
        ThreadingMutex_Unlock(GlobalJobs.CompletionLock);
        while (List != NULL)
        {
                Record = List;
                List = List->Next;
                Record->Complete(Record->UserData);
                MemoryGp_Free(GlobalJobs.Gp, Record);
                InterlockedIncrement64(&GlobalJobs.Completed);
        }
}

// Whole-pool wait

Bool Jobs_WaitForAll(U32 Milliseconds)
{
        if (!GlobalJobs.Initialized)
        {
                return false;
        }
        ThreadingMutex_Lock(GlobalJobs.QueueLock);
        while (GlobalJobs.Pending != 0)
        {
                if (!ThreadingCondition_Wait(GlobalJobs.QueueCond, GlobalJobs.QueueLock, Milliseconds))
                {
                        ThreadingMutex_Unlock(GlobalJobs.QueueLock);
                        return false;
                }
        }
        ThreadingMutex_Unlock(GlobalJobs.QueueLock);
        return true;
}

// Stats

void Jobs_GetStats(JobsStats* Out)
{
        if (Out == NULL)
        {
                return;
        }
        if (!GlobalJobs.Initialized)
        {
                memset(Out, 0, sizeof(JobsStats));
                return;
        }
        Out->WorkerCount = GlobalJobs.WorkerCount;
        Out->Submitted = (U64)InterlockedAdd64(&GlobalJobs.Submitted, 0);
        Out->Executed = (U64)InterlockedAdd64(&GlobalJobs.Executed, 0);
        Out->Completed = (U64)InterlockedAdd64(&GlobalJobs.Completed, 0);
        Out->Dropped = (U64)InterlockedAdd64(&GlobalJobs.Dropped, 0);
}
