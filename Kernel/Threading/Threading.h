#pragma once

/*
        Central Threading Module

        Rules
        ================================================================================
        - Call Memory_Initialize() first, then Threading_Initialize(), from
                        the main thread. Threading_Shutdown() before Memory_Shutdown().
        - Every thread created through this module must have exited (joined or
                        finished on its own) before Threading_Shutdown(): worker
                        trampolines free their startup block through the module's
                        allocator after Entry returns.
        - Module objects (threads, mutexes, conditions, semaphores) come from
                        one internal gp; ThreadJoin / ThreadDetach / the Destroy
                        functions hand them back. Destroying the module while objects
                        are alive leaks them to the memory module's shutdown report.
        - Join, Detach and the Destroy functions are one-shot: using an already
                        released object is undefined (same rule as a double free).
        - Mutexes are not recursive: locking twice from one thread is a
                        deadlock. Unlocking a mutex the calling thread does not hold is
                        undefined (same rules as the underlying SRW locks).
        - Conditions pair with ThreadingMutex only. Wait can wake spuriously;
                        always wait in a predicate loop.
        - Timeouts are in milliseconds; THREADING_WAIT_INFINITE waits forever.
        - Failures never crash the process: functions return NULL / false / 0.
                        This module is silent; errors are not routed through the memory
                        module's report sink.

        Notes
        ================================================================================
        - Sleep, Yield, CurrentId and GetProcessorCount are plain OS helpers;
                        they need no initialization.
        - Thread names are best effort (SetThreadDescription, Windows 10
                        1607+); where the OS cannot name threads the name is silently
                        skipped. Names are plain ANSI; non-ASCII bytes map to '?'.
        - ThreadJoin frees the thread object on success; a timeout leaves it
                        valid so it can be joined again. ThreadDetach releases the
                        object immediately; the thread keeps running and its startup
                        block frees itself.
        - A once object is a small embeddable value: initialize it in place
                        with THREADING_ONCE_INIT. A false return from the init function
                        resets the once object so a later call runs it again; waiters
                        block on the OS futex (WaitOnAddress family, resolved at
                        runtime; spin with Yield where the OS has none).

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Threading\Threading.c); include
                        Threading.h and link Kernel.lib / import Kernel.dll.
*/

#include "../Memory/Memory.h"

// Timeout for every wait function: wait forever.
#define THREADING_WAIT_INFINITE 0xFFFFFFFFu

typedef struct ThreadingParams
{
        STR Name; // optional, copied into memory reports ("threading" when NULL)
} ThreadingParams;

/* Create the module's internal gp allocator and resolve the thread-name
* entry point. Returns false when the memory module is not initialized or
* the allocator cannot be created. Calling it again while initialized
* returns true without touching the state. */
Bool Threading_Initialize(const ThreadingParams* Params);

/* Destroy the internal allocator (every thread must have exited and every
* object must be released by now; survivors surface in the memory module's
* shutdown report). Safe to call twice. */
void Threading_Shutdown();

Bool Threading_IsInitialized();

// Current thread helpers (no initialization required)

// OS id of the calling thread; unique while the thread lives.
U32 Threading_CurrentId();

// Suspend the calling thread for the given milliseconds (0 still yields).
void Threading_Sleep(U32 Milliseconds);

// Yield the calling thread to one other ready thread (returns at once when there is none).
void Threading_Yield();

// Number of logical processors available to the process.
U32 Threading_GetProcessorCount();

/* Name the calling thread for debuggers (best effort; needs the module
* initialized, silently skipped where the OS cannot name threads). */
void Threading_SetCurrentThreadName(STR Name);

// Threads

typedef void (*ThreadingThreadEntry)(void* UserData);

typedef struct ThreadingThreadParams
{
        ThreadingThreadEntry Entry; // required
        void* UserData; // optional, handed to Entry
        STR Name; // optional debugger name, best effort
        ISize StackSize; // 0 -> OS default, otherwise the reserve in bytes
} ThreadingThreadParams;

typedef struct ThreadingThread ThreadingThread;

/* Start a thread that runs Entry(UserData). Returns NULL before
* initialization, when Params or Entry is NULL, or when the OS thread or a
* module allocation fails. */
ThreadingThread* ThreadingThread_Create(const ThreadingThreadParams* Params);

/* Wait up to Milliseconds for the thread to finish; on success close the
* handle and free the object (it must not be used again). Returns false on
* a NULL thread or a timeout (the object stays valid and can be re-joined). */
Bool ThreadingThread_Join(ThreadingThread* Thread, U32 Milliseconds);

/* Release the thread object without waiting: the thread keeps running
* with its startup block freed by its own trampoline. NULL-safe. */
void ThreadingThread_Detach(ThreadingThread* Thread);

// True while the thread has not exited; false for NULL or a finished thread.
Bool ThreadingThread_IsRunning(const ThreadingThread* Thread);

// OS id of the thread; 0 for a NULL thread.
U32 ThreadingThread_GetId(const ThreadingThread* Thread);

// Mutex - exclusive or shared lock, not recursive

typedef struct ThreadingMutex ThreadingMutex;

/* Create an unlocked mutex. Returns NULL before initialization or when
* the allocation fails. */
ThreadingMutex* ThreadingMutex_Create();

// Destroy and return the object. NULL-safe.
void ThreadingMutex_Destroy(ThreadingMutex* Mutex);

void ThreadingMutex_Lock(ThreadingMutex* Mutex);

// False when the mutex is held (exclusive or shared) by anyone.
Bool ThreadingMutex_TryLock(ThreadingMutex* Mutex);

void ThreadingMutex_Unlock(ThreadingMutex* Mutex);

// Shared (reader) mode; shared holders block exclusive lockers and vice versa.
void ThreadingMutex_LockShared(ThreadingMutex* Mutex);
Bool ThreadingMutex_TryLockShared(ThreadingMutex* Mutex);
void ThreadingMutex_UnlockShared(ThreadingMutex* Mutex);

// Condition variable - pairs with ThreadingMutex only

typedef struct ThreadingCondition ThreadingCondition;

/* Create a condition variable. Returns NULL before initialization or
* when the allocation fails. */
ThreadingCondition* ThreadingCondition_Create();

// Destroy and return the object. NULL-safe.
void ThreadingCondition_Destroy(ThreadingCondition* Condition);

/* Atomically unlock Mutex (held in exclusive mode) and wait; relock
* before returning. Returns false on a timeout or a NULL argument, true
* otherwise (spurious wakes included: wait in a predicate loop). */
Bool ThreadingCondition_Wait(ThreadingCondition* Condition, ThreadingMutex* Mutex, U32 Milliseconds);

void ThreadingCondition_WakeOne(ThreadingCondition* Condition);
void ThreadingCondition_WakeAll(ThreadingCondition* Condition);

// Semaphore - counted resource

typedef struct ThreadingSemaphore ThreadingSemaphore;

/* Create with the given initial count (at most 0x7FFFFFFF). Returns NULL
* before initialization, for an out-of-range count, or when the OS object
* or the allocation fails. */
ThreadingSemaphore* ThreadingSemaphore_Create(U32 InitialCount);

// Destroy and return the object. NULL-safe.
void ThreadingSemaphore_Destroy(ThreadingSemaphore* Semaphore);

/* Decrement the count; block up to Milliseconds while it is zero.
* Returns false on a NULL semaphore or a timeout. */
Bool ThreadingSemaphore_Acquire(ThreadingSemaphore* Semaphore, U32 Milliseconds);

/* Add Count (1..0x7FFFFFFF) to the count. Returns false for a NULL
* semaphore, an out-of-range Count, or when the release would overflow. */
Bool ThreadingSemaphore_Release(ThreadingSemaphore* Semaphore, U32 Count);

// One-time initialization - embeddable value type

typedef Bool (*ThreadingOnceFn)(void* Param);

typedef struct ThreadingOnce
{
        void* volatile State; // internal, leave initialized to THREADING_ONCE_INIT
} ThreadingOnce;

#define THREADING_ONCE_INIT { NULL }

/* Run Fn(Param) exactly once per once object across every caller: the
* first caller runs it, the others wait for it and return its result. A
* false return resets the once object so a later call runs Fn again.
* Returns false for NULL arguments. */
Bool Threading_OnceCall(ThreadingOnce* Once, ThreadingOnceFn Fn, void* Param);
