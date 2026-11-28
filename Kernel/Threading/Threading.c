/*
        Threading.c - Win32 threads and synchronization primitives on top of
        the memory module. Module objects (threads, mutexes, conditions,
        semaphores) live in one internal gp.
*/

#include "Threading.h"

#include <windows.h>
#include <string.h>

// Module state

// WaitOnAddress family, resolved at runtime like SetThreadDescription below:
// some import libraries do not carry the Windows 8 futex exports (LNK2001
// on WaitOnAddress / WakeByAddressAll), and resolving them through
// GetProcAddress keeps the module linkable against every SDK.
typedef BOOL (WINAPI *ThreadingWaitOnAddressFn)(volatile VOID* Address, PVOID CompareAddress, SIZE_T AddressSize, DWORD Milliseconds);
typedef VOID (WINAPI *ThreadingWakeByAddressFn)(PVOID Address);
typedef long (*ThreadingSetDescriptionFn)(void* Handle, const U16* Name);

typedef struct ThreadingState
{
        volatile long Initialized;
        MemoryGp* Gp;
        ThreadingSetDescriptionFn SetDescription;
        ThreadingWaitOnAddressFn WaitOnAddress;
        ThreadingWakeByAddressFn WakeByAddressAll;
} ThreadingState;

static ThreadingState GlobalThreading;

enum
{
        ThreadingOnceIdle = 0,
        ThreadingOnceRunning = 1,
        ThreadingOnceDone = 2
};

struct ThreadingThread
{
        HANDLE Handle;
        U32 Id;
};

typedef struct ThreadingThreadStart
{
        ThreadingThreadEntry Entry;
        void* UserData;
} ThreadingThreadStart;

struct ThreadingMutex
{
        SRWLOCK Lock;
};

struct ThreadingCondition
{
        CONDITION_VARIABLE Cond;
};

struct ThreadingSemaphore
{
        HANDLE Handle;
};

// Module lifetime

Bool Threading_Initialize(const ThreadingParams* Params)
{
        MemoryGpParams GpParams;
        HMODULE Module;

        if (GlobalThreading.Initialized)
        {
                return true;
        }
        if (!Memory_IsInitialized())
        {
                return false;
        }
        memset(&GpParams, 0, sizeof(GpParams));
        GpParams.Name = (Params && Params->Name) ? Params->Name : "threading";
        GlobalThreading.Gp = MemoryGp_Create(&GpParams);
        if (GlobalThreading.Gp == NULL)
        {
                return false;
        }
        Module = GetModuleHandleA("kernel32.dll");
        if (Module)
        {
                GlobalThreading.SetDescription = (ThreadingSetDescriptionFn)(UPointer)GetProcAddress(Module, "SetThreadDescription");
                GlobalThreading.WaitOnAddress = (ThreadingWaitOnAddressFn)(UPointer)GetProcAddress(Module, "WaitOnAddress");
                GlobalThreading.WakeByAddressAll = (ThreadingWakeByAddressFn)(UPointer)GetProcAddress(Module, "WakeByAddressAll");
        }
        GlobalThreading.Initialized = 1;
        return true;
}

void Threading_Shutdown()
{
        if (!GlobalThreading.Initialized)
        {
                return;
        }
        MemoryGp_Destroy(GlobalThreading.Gp);
        GlobalThreading.Gp = NULL;
        GlobalThreading.SetDescription = NULL;
        GlobalThreading.WaitOnAddress = NULL;
        GlobalThreading.WakeByAddressAll = NULL;
        GlobalThreading.Initialized = 0;
}

Bool Threading_IsInitialized()
{
        return GlobalThreading.Initialized != 0;
}

// Current thread helpers

U32 Threading_CurrentId()
{
        return (U32)GetCurrentThreadId();
}

void Threading_Sleep(U32 Milliseconds)
{
        Sleep(Milliseconds);
}

void Threading_Yield()
{
        SwitchToThread();
}

U32 Threading_GetProcessorCount()
{
        SYSTEM_INFO Info;

        GetSystemInfo(&Info);
        return (U32)Info.dwNumberOfProcessors;
}

static void ThreadingNameThread(HANDLE Handle, STR Name)
{
        U16 Wide[256];
        ISize I;

        if (GlobalThreading.SetDescription == NULL || Name == NULL)
        {
                return;
        }
        for (I = 0; I < (ISize)(sizeof(Wide) / sizeof(Wide[0])) - 1 && Name[I] != '\0'; ++I)
        {
                U8 Ch = (U8)Name[I];
                Wide[I] = (Ch < 0x80) ? (U16)Ch : (U16)'?';
        }
        Wide[I] = 0;
        GlobalThreading.SetDescription(Handle, Wide);
}

void Threading_SetCurrentThreadName(STR Name)
{
        ThreadingNameThread(GetCurrentThread(), Name);
}

// Threads

static DWORD WINAPI ThreadingThreadTrampoline(void* Arg)
{
        ThreadingThreadStart Start = *(ThreadingThreadStart*)Arg;

        MemoryGp_Free(GlobalThreading.Gp, Arg);
        Start.Entry(Start.UserData);
        return 0;
}

ThreadingThread* ThreadingThread_Create(const ThreadingThreadParams* Params)
{
        ThreadingThreadStart* Start;
        ThreadingThread* Thread;
        HANDLE Handle;
        DWORD Id;

        if (!GlobalThreading.Initialized || Params == NULL || Params->Entry == NULL)
        {
                return NULL;
        }
        Start = (ThreadingThreadStart*)MemoryGp_Alloc(GlobalThreading.Gp,
                (ISize)sizeof(ThreadingThreadStart), MemoryTagEngine);
        if (Start == NULL)
        {
                return NULL;
        }
        Start->Entry = Params->Entry;
        Start->UserData = Params->UserData;
        Thread = (ThreadingThread*)MemoryGp_Alloc(GlobalThreading.Gp,
                (ISize)sizeof(ThreadingThread), MemoryTagEngine);
        if (Thread == NULL)
        {
                MemoryGp_Free(GlobalThreading.Gp, Start);
                return NULL;
        }
        Handle = CreateThread(NULL, Params->StackSize > 0 ? (SIZE_T)Params->StackSize : 0,
                ThreadingThreadTrampoline, Start, 0, &Id);
        if (Handle == NULL)
        {
                MemoryGp_Free(GlobalThreading.Gp, Thread);
                MemoryGp_Free(GlobalThreading.Gp, Start);
                return NULL;
        }
        Thread->Handle = Handle;
        Thread->Id = Id;
        ThreadingNameThread(Handle, Params->Name);
        return Thread;
}

Bool ThreadingThread_Join(ThreadingThread* Thread, U32 Milliseconds)
{
        if (Thread == NULL)
        {
                return false;
        }
        if (WaitForSingleObject(Thread->Handle, Milliseconds) != WAIT_OBJECT_0)
        {
                return false; // timed out: the handle and the object stay alive for a retry
        }
        CloseHandle(Thread->Handle);
        return MemoryGp_Free(GlobalThreading.Gp, Thread);
}

void ThreadingThread_Detach(ThreadingThread* Thread)
{
        if (Thread == NULL)
        {
                return;
        }
        CloseHandle(Thread->Handle);
        MemoryGp_Free(GlobalThreading.Gp, Thread);
}

Bool ThreadingThread_IsRunning(const ThreadingThread* Thread)
{
        if (Thread == NULL)
        {
                return false;
        }
        return WaitForSingleObject(Thread->Handle, 0) != WAIT_OBJECT_0;
}

U32 ThreadingThread_GetId(const ThreadingThread* Thread)
{
        return Thread ? Thread->Id : 0;
}

// Mutex

ThreadingMutex* ThreadingMutex_Create()
{
        ThreadingMutex* Mutex;

        if (!GlobalThreading.Initialized)
        {
                return NULL;
        }
        Mutex = (ThreadingMutex*)MemoryGp_Alloc(GlobalThreading.Gp,
                (ISize)sizeof(ThreadingMutex), MemoryTagEngine);
        if (Mutex == NULL)
        {
                return NULL;
        }
        InitializeSRWLock(&Mutex->Lock);
        return Mutex;
}

void ThreadingMutex_Destroy(ThreadingMutex* Mutex)
{
        if (Mutex == NULL)
        {
                return;
        }
        MemoryGp_Free(GlobalThreading.Gp, Mutex);
}

void ThreadingMutex_Lock(ThreadingMutex* Mutex)
{
        if (Mutex)
        {
                AcquireSRWLockExclusive(&Mutex->Lock);
        }
}

Bool ThreadingMutex_TryLock(ThreadingMutex* Mutex)
{
        return Mutex != NULL && TryAcquireSRWLockExclusive(&Mutex->Lock) != 0;
}

void ThreadingMutex_Unlock(ThreadingMutex* Mutex)
{
        if (Mutex)
        {
                ReleaseSRWLockExclusive(&Mutex->Lock);
        }
}

void ThreadingMutex_LockShared(ThreadingMutex* Mutex)
{
        if (Mutex)
        {
                AcquireSRWLockShared(&Mutex->Lock);
        }
}

Bool ThreadingMutex_TryLockShared(ThreadingMutex* Mutex)
{
        return Mutex != NULL && TryAcquireSRWLockShared(&Mutex->Lock) != 0;
}

void ThreadingMutex_UnlockShared(ThreadingMutex* Mutex)
{
        if (Mutex)
        {
                ReleaseSRWLockShared(&Mutex->Lock);
        }
}

// Condition variable

ThreadingCondition* ThreadingCondition_Create()
{
        ThreadingCondition* Condition;

        if (!GlobalThreading.Initialized)
        {
                return NULL;
        }
        Condition = (ThreadingCondition*)MemoryGp_Alloc(GlobalThreading.Gp,
                (ISize)sizeof(ThreadingCondition), MemoryTagEngine);
        if (Condition == NULL)
        {
                return NULL;
        }
        InitializeConditionVariable(&Condition->Cond);
        return Condition;
}

void ThreadingCondition_Destroy(ThreadingCondition* Condition)
{
        if (Condition == NULL)
        {
                return;
        }
        MemoryGp_Free(GlobalThreading.Gp, Condition);
}

Bool ThreadingCondition_Wait(ThreadingCondition* Condition, ThreadingMutex* Mutex, U32 Milliseconds)
{
        if (Condition == NULL || Mutex == NULL)
        {
                return false;
        }
        return SleepConditionVariableSRW(&Condition->Cond, &Mutex->Lock, Milliseconds, 0) != 0;
}

void ThreadingCondition_WakeOne(ThreadingCondition* Condition)
{
        if (Condition)
        {
                WakeConditionVariable(&Condition->Cond);
        }
}

void ThreadingCondition_WakeAll(ThreadingCondition* Condition)
{
        if (Condition)
        {
                WakeAllConditionVariable(&Condition->Cond);
        }
}

// Semaphore

ThreadingSemaphore* ThreadingSemaphore_Create(U32 InitialCount)
{
        ThreadingSemaphore* Semaphore;
        HANDLE Handle;

        if (!GlobalThreading.Initialized || InitialCount > 0x7FFFFFFF)
        {
                return NULL;
        }
        Handle = CreateSemaphoreA(NULL, (LONG)InitialCount, 0x7FFFFFFF, NULL);
        if (Handle == NULL)
        {
                return NULL;
        }
        Semaphore = (ThreadingSemaphore*)MemoryGp_Alloc(GlobalThreading.Gp,
                (ISize)sizeof(ThreadingSemaphore), MemoryTagEngine);
        if (Semaphore == NULL)
        {
                CloseHandle(Handle);
                return NULL;
        }
        Semaphore->Handle = Handle;
        return Semaphore;
}

void ThreadingSemaphore_Destroy(ThreadingSemaphore* Semaphore)
{
        if (Semaphore == NULL)
        {
                return;
        }
        CloseHandle(Semaphore->Handle);
        MemoryGp_Free(GlobalThreading.Gp, Semaphore);
}

Bool ThreadingSemaphore_Acquire(ThreadingSemaphore* Semaphore, U32 Milliseconds)
{
        if (Semaphore == NULL)
        {
                return false;
        }
        return WaitForSingleObject(Semaphore->Handle, Milliseconds) == WAIT_OBJECT_0;
}

Bool ThreadingSemaphore_Release(ThreadingSemaphore* Semaphore, U32 Count)
{
        if (Semaphore == NULL || Count == 0 || Count > 0x7FFFFFFF)
        {
                return false;
        }
        return ReleaseSemaphore(Semaphore->Handle, (LONG)Count, NULL) != 0;
}

// One-time initialization

Bool Threading_OnceCall(ThreadingOnce* Once, ThreadingOnceFn Fn, void* Param)
{
        void* State;

        if (Once == NULL || Fn == NULL)
        {
                return false;
        }
        for (;;)
        {
                State = InterlockedCompareExchangePointer(&Once->State,
                        (void*)ThreadingOnceRunning, (void*)ThreadingOnceIdle);
                if (State == (void*)ThreadingOnceDone)
                {
                        return true;
                }
                if (State == (void*)ThreadingOnceRunning)
                {
                        // another caller is inside Fn: block on the state instead of
                        // spinning - the init function may take arbitrarily long
                        while (Once->State == (void*)ThreadingOnceRunning)
                        {
                                if (GlobalThreading.WaitOnAddress != NULL)
                                {
                                        void* Compare = (void*)ThreadingOnceRunning;

                                        GlobalThreading.WaitOnAddress(&Once->State, &Compare, sizeof(Compare), INFINITE);
                                }
                                else
                                {
                                        Threading_Yield(); // pre Windows 8: the futex is unavailable, spin politely
                                }
                        }
                        continue;
                }
                {
                        Bool Ok = Fn(Param);

                        InterlockedExchangePointer(&Once->State,
                                Ok ? (void*)ThreadingOnceDone : (void*)ThreadingOnceIdle);
                        if (GlobalThreading.WakeByAddressAll != NULL)
                        {
                                GlobalThreading.WakeByAddressAll((void*)&Once->State); // release everyone blocked on it
                        }
                        return Ok;
                }
        }
}
