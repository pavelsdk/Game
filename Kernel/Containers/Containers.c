/*
        Containers.c - the growable array, the U64 key map and the generational
        handle pool on the gp allocator (see Containers.h).
*/

#include "Containers.h"

#include <string.h>

typedef struct ContainerArray
{
        MemoryGp* Gp;
        U32 Tag;
        ISize ElementSize;
        void* Buffer;
        U32 Count;
        U32 Capacity;
} ContainerArray;

typedef struct ContainerMap
{
        MemoryGp* Gp;
        U32 Tag;
        ISize ValueSize;
        U64* Keys;
        C8* States; // 0 empty, 1 alive, 2 tombstone
        C8* Values;
        U32 Capacity;
        U32 Count; // live entries
        U32 Filled; // live entries + tombstones
} ContainerMap;

typedef struct HandlePoolSlot
{
        U32 Generation; // starts at 1, bumped on release (0 wraps back to 1)
        U32 Next; // free list link of a free slot
        Bool Active;
} HandlePoolSlot;

typedef struct HandlePool
{
        MemoryGp* Gp;
        U32 Tag;
        ISize ObjectSize;
        C8* Objects;
        HandlePoolSlot* Slots;
        U32 Capacity;
        U32 Count; // live (acquired) objects
        U32 FreeHead; // first free slot, (U32)-1 when none
} HandlePool;

enum
{
        ContainerMapEmpty = 0,
        ContainerMapAlive = 1,
        ContainerMapTombstone = 2
};

// Round up to the power of two capacity floor (16 minimum), 0 on overflow.
static U32 ContainersRoundCapacity(U32 Capacity)
{
        U32 Result = 16;

        if (Capacity >= 0x80000000u)
        {
                return 0;
        }
        while (Result < Capacity)
        {
                Result *= 2;
        }
        return Result;
}

// Growable array

ContainerArray* ContainerArray_Create(MemoryGp* Gp, ISize ElementSize, U32 Tag)
{
        ContainerArray* Array;

        if (!Memory_IsInitialized() || Gp == NULL || ElementSize <= 0)
        {
                return NULL;
        }
        Array = (ContainerArray*)MemoryGp_Alloc(Gp, sizeof(ContainerArray), Tag);
        if (Array == NULL)
        {
                return NULL;
        }
        memset(Array, 0, sizeof(*Array));
        Array->Gp = Gp;
        Array->Tag = Tag;
        Array->ElementSize = ElementSize;
        return Array;
}

void ContainerArray_Destroy(ContainerArray* Array)
{
        if (Array == NULL)
        {
                return;
        }
        if (Array->Buffer != NULL)
        {
                MemoryGp_Free(Array->Gp, Array->Buffer);
        }
        MemoryGp_Free(Array->Gp, Array);
}

void* ContainerArray_Push(ContainerArray* Array, const void* Element)
{
        C8* Slot;

        if (Array == NULL || Element == NULL)
        {
                return NULL;
        }
        if (Array->Count >= Array->Capacity)
        {
                U32 NewCapacity = Array->Capacity > 0 ? Array->Capacity * 2 : 16;
                void* NewBuffer = MemoryGp_Alloc(Array->Gp, (ISize)NewCapacity * Array->ElementSize, Array->Tag);

                if (NewBuffer == NULL)
                {
                        return NULL; // the array keeps its previous state
                }
                if (Array->Buffer != NULL)
                {
                        memcpy(NewBuffer, Array->Buffer, (ISize)Array->Count * Array->ElementSize);
                        MemoryGp_Free(Array->Gp, Array->Buffer);
                }
                Array->Buffer = NewBuffer;
                Array->Capacity = NewCapacity;
        }
        Slot = (C8*)Array->Buffer + (ISize)Array->Count * Array->ElementSize;
        memcpy(Slot, Element, Array->ElementSize);
        Array->Count++;
        return Slot;
}

void* ContainerArray_Get(ContainerArray* Array, U32 Index)
{
        if (Array == NULL || Index >= Array->Count)
        {
                return NULL;
        }
        return (C8*)Array->Buffer + (ISize)Index * Array->ElementSize;
}

U32 ContainerArray_GetCount(ContainerArray* Array)
{
        return Array != NULL ? Array->Count : 0;
}

void* ContainerArray_GetBuffer(ContainerArray* Array)
{
        return Array != NULL ? Array->Buffer : NULL;
}

void ContainerArray_Clear(ContainerArray* Array)
{
        if (Array != NULL)
        {
                Array->Count = 0; // the buffer and the capacity stay
        }
}

// Map

// Splitmix64 finalizer: spreads the key over the whole power-of-two table.
static U32 ContainerMapHashKey(U64 Key)
{
        Key ^= Key >> 33;
        Key *= 0xff51afd7ed558ccdull;
        Key ^= Key >> 33;
        Key *= 0xc4ceb9fe1a85ec53ull;
        Key ^= Key >> 33;
        return (U32)Key;
}

/* Rehash the live entries into a doubled table, dropping the tombstones.
* Returns false without touching the map when an allocation fails. */
static Bool ContainerMapGrow(ContainerMap* Map)
{
        U32 NewCapacity = Map->Capacity * 2;
        U64* NewKeys = (U64*)MemoryGp_Alloc(Map->Gp, (ISize)NewCapacity * sizeof(U64), Map->Tag);
        C8* NewStates = (C8*)MemoryGp_Alloc(Map->Gp, (ISize)NewCapacity, Map->Tag);
        C8* NewValues = (C8*)MemoryGp_Alloc(Map->Gp, (ISize)NewCapacity * Map->ValueSize, Map->Tag);
        U32 I;

        if (NewKeys == NULL || NewStates == NULL || NewValues == NULL)
        {
                if (NewKeys != NULL)
                {
                        MemoryGp_Free(Map->Gp, NewKeys);
                }
                if (NewStates != NULL)
                {
                        MemoryGp_Free(Map->Gp, NewStates);
                }
                if (NewValues != NULL)
                {
                        MemoryGp_Free(Map->Gp, NewValues);
                }
                return false;
        }
        memset(NewStates, 0, (size_t)NewCapacity);
        for (I = 0; I < Map->Capacity; I++)
        {
                if (Map->States[I] == ContainerMapAlive)
                {
                        U32 J = ContainerMapHashKey(Map->Keys[I]) & (NewCapacity - 1);

                        while (NewStates[J] == ContainerMapAlive)
                        {
                                J = (J + 1) & (NewCapacity - 1);
                        }
                        NewStates[J] = ContainerMapAlive;
                        NewKeys[J] = Map->Keys[I];
                        memcpy(NewValues + (ISize)J * Map->ValueSize, Map->Values + (ISize)I * Map->ValueSize, Map->ValueSize);
                }
        }
        MemoryGp_Free(Map->Gp, Map->Keys);
        MemoryGp_Free(Map->Gp, Map->States);
        MemoryGp_Free(Map->Gp, Map->Values);
        Map->Keys = NewKeys;
        Map->States = NewStates;
        Map->Values = NewValues;
        Map->Capacity = NewCapacity;
        Map->Filled = Map->Count; // the tombstones are gone
        return true;
}

ContainerMap* ContainerMap_Create(MemoryGp* Gp, ISize ValueSize, U32 InitialCapacity, U32 Tag)
{
        ContainerMap* Map;
        U32 Capacity = ContainersRoundCapacity(InitialCapacity);

        if (!Memory_IsInitialized() || Gp == NULL || ValueSize <= 0 || Capacity == 0)
        {
                return NULL;
        }
        Map = (ContainerMap*)MemoryGp_Alloc(Gp, sizeof(ContainerMap), Tag);
        if (Map == NULL)
        {
                return NULL;
        }
        memset(Map, 0, sizeof(*Map));
        Map->Gp = Gp;
        Map->Tag = Tag;
        Map->ValueSize = ValueSize;
        Map->Capacity = Capacity;
        Map->Keys = (U64*)MemoryGp_Alloc(Gp, (ISize)Capacity * sizeof(U64), Tag);
        Map->States = (C8*)MemoryGp_Alloc(Gp, (ISize)Capacity, Tag);
        Map->Values = (C8*)MemoryGp_Alloc(Gp, (ISize)Capacity * ValueSize, Tag);
        if (Map->Keys == NULL || Map->States == NULL || Map->Values == NULL)
        {
                ContainerMap_Destroy(Map);
                return NULL;
        }
        memset(Map->States, 0, Capacity);
        return Map;
}

void ContainerMap_Destroy(ContainerMap* Map)
{
        if (Map == NULL)
        {
                return;
        }
        if (Map->Keys != NULL)
        {
                MemoryGp_Free(Map->Gp, Map->Keys);
        }
        if (Map->States != NULL)
        {
                MemoryGp_Free(Map->Gp, Map->States);
        }
        if (Map->Values != NULL)
        {
                MemoryGp_Free(Map->Gp, Map->Values);
        }
        MemoryGp_Free(Map->Gp, Map);
}

void* ContainerMap_Insert(ContainerMap* Map, U64 Key, const void* Value)
{
        U32 Home;
        U32 I;
        U32 Steps;
        Bool Free;
        U32 Tombstone = (U32)-1;

        if (Map == NULL || Value == NULL || Key == 0)
        {
                return NULL;
        }
        if ((Map->Filled + 1) * 4 > Map->Capacity * 3)
        {
                ContainerMapGrow(Map); // a failed growth is not fatal: a slot may still be free
        }
        Home = ContainerMapHashKey(Key) & (Map->Capacity - 1);
        Free = false;
        for (I = Home, Steps = 0; Steps < Map->Capacity; Steps++, I = (I + 1) & (Map->Capacity - 1))
        {
                if (Map->States[I] == ContainerMapEmpty)
                {
                        Free = true;
                        break; // the key is not in the table
                }
                if (Map->States[I] == ContainerMapTombstone)
                {
                        if (Tombstone == (U32)-1)
                        {
                                Tombstone = I;
                        }
                        continue;
                }
                if (Map->Keys[I] == Key)
                {
                        memcpy(Map->Values + (ISize)I * Map->ValueSize, Value, Map->ValueSize);
                        return Map->Values + (ISize)I * Map->ValueSize; // overwrite
                }
        }
        if (Tombstone != (U32)-1)
        {
                I = Tombstone; // reuse the tombstone, Filled already counts it
        }
        else if (Free)
        {
                Map->Filled++;
        }
        else
        {
                return NULL; // the table is full and the growth failed
        }
        Map->States[I] = ContainerMapAlive;
        Map->Keys[I] = Key;
        memcpy(Map->Values + (ISize)I * Map->ValueSize, Value, Map->ValueSize);
        Map->Count++;
        return Map->Values + (ISize)I * Map->ValueSize;
}

void* ContainerMap_Find(ContainerMap* Map, U64 Key)
{
        U32 Home;
        U32 I;
        U32 Steps;

        if (Map == NULL || Key == 0)
        {
                return NULL;
        }
        Home = ContainerMapHashKey(Key) & (Map->Capacity - 1);
        for (I = Home, Steps = 0; Steps < Map->Capacity; Steps++, I = (I + 1) & (Map->Capacity - 1))
        {
                if (Map->States[I] == ContainerMapEmpty)
                {
                        return NULL;
                }
                if (Map->States[I] == ContainerMapAlive && Map->Keys[I] == Key)
                {
                        return Map->Values + (ISize)I * Map->ValueSize;
                }
        }
        return NULL;
}

Bool ContainerMap_Remove(ContainerMap* Map, U64 Key)
{
        U32 Home;
        U32 I;
        U32 Steps;

        if (Map == NULL || Key == 0)
        {
                return false;
        }
        Home = ContainerMapHashKey(Key) & (Map->Capacity - 1);
        for (I = Home, Steps = 0; Steps < Map->Capacity; Steps++, I = (I + 1) & (Map->Capacity - 1))
        {
                if (Map->States[I] == ContainerMapEmpty)
                {
                        return false;
                }
                if (Map->States[I] == ContainerMapAlive && Map->Keys[I] == Key)
                {
                        Map->States[I] = ContainerMapTombstone;
                        Map->Count--;
                        return true;
                }
        }
        return false;
}

U32 ContainerMap_GetCount(ContainerMap* Map)
{
        return Map != NULL ? Map->Count : 0;
}

// Handle pool

HandlePool* HandlePool_Create(MemoryGp* Gp, ISize ObjectSize, U32 InitialCapacity, U32 Tag)
{
        HandlePool* Pool;
        U32 Capacity = ContainersRoundCapacity(InitialCapacity);
        U32 I;

        if (!Memory_IsInitialized() || Gp == NULL || ObjectSize <= 0 || Capacity == 0)
        {
                return NULL;
        }
        Pool = (HandlePool*)MemoryGp_Alloc(Gp, sizeof(HandlePool), Tag);
        if (Pool == NULL)
        {
                return NULL;
        }
        memset(Pool, 0, sizeof(*Pool));
        Pool->Gp = Gp;
        Pool->Tag = Tag;
        Pool->ObjectSize = ObjectSize;
        Pool->Capacity = Capacity;
        Pool->FreeHead = (U32)-1;
        Pool->Objects = (C8*)MemoryGp_Alloc(Gp, (ISize)Capacity * ObjectSize, Tag);
        Pool->Slots = (HandlePoolSlot*)MemoryGp_Alloc(Gp, (ISize)Capacity * sizeof(HandlePoolSlot), Tag);
        if (Pool->Objects == NULL || Pool->Slots == NULL)
        {
                HandlePool_Destroy(Pool);
                return NULL;
        }
        memset(Pool->Objects, 0, (size_t)Capacity * ObjectSize);
        for (I = 0; I < Capacity; I++)
        {
                Pool->Slots[I].Generation = 1;
                Pool->Slots[I].Next = I + 1 == Capacity ? (U32)-1 : I + 1;
        }
        return Pool;
}

void HandlePool_Destroy(HandlePool* Pool)
{
        if (Pool == NULL)
        {
                return;
        }
        if (Pool->Objects != NULL)
        {
                MemoryGp_Free(Pool->Gp, Pool->Objects);
        }
        if (Pool->Slots != NULL)
        {
                MemoryGp_Free(Pool->Gp, Pool->Slots);
        }
        MemoryGp_Free(Pool->Gp, Pool);
}

/* Grow the object and slot arrays and chain the new slots in front of the
* free list. Returns false without touching the pool when an allocation
* fails. */
static Bool HandlePoolGrow(HandlePool* Pool)
{
        U32 NewCapacity = Pool->Capacity * 2;
        C8* NewObjects = (C8*)MemoryGp_Alloc(Pool->Gp, (ISize)NewCapacity * Pool->ObjectSize, Pool->Tag);
        HandlePoolSlot* NewSlots = (HandlePoolSlot*)MemoryGp_Alloc(Pool->Gp, (ISize)NewCapacity * sizeof(HandlePoolSlot), Pool->Tag);
        U32 I;

        if (NewObjects == NULL || NewSlots == NULL)
        {
                if (NewObjects != NULL)
                {
                        MemoryGp_Free(Pool->Gp, NewObjects);
                }
                if (NewSlots != NULL)
                {
                        MemoryGp_Free(Pool->Gp, NewSlots);
                }
                return false;
        }
        memcpy(NewObjects, Pool->Objects, (size_t)Pool->Capacity * Pool->ObjectSize);
        memcpy(NewSlots, Pool->Slots, (size_t)Pool->Capacity * sizeof(HandlePoolSlot));
        for (I = Pool->Capacity; I < NewCapacity; I++)
        {
                NewSlots[I].Generation = 1;
                NewSlots[I].Next = I + 1 == NewCapacity ? Pool->FreeHead : I + 1;
        }
        Pool->FreeHead = Pool->Capacity; // the new slots are taken first
        MemoryGp_Free(Pool->Gp, Pool->Objects);
        MemoryGp_Free(Pool->Gp, Pool->Slots);
        Pool->Objects = NewObjects;
        Pool->Slots = NewSlots;
        Pool->Capacity = NewCapacity;
        return true;
}

void* HandlePool_Acquire(HandlePool* Pool, ContainerHandle* OutHandle)
{
        HandlePoolSlot* Slot;
        U32 Index;

        if (Pool == NULL || OutHandle == NULL)
        {
                return NULL;
        }
        if (Pool->FreeHead == (U32)-1 && !HandlePoolGrow(Pool))
        {
                return NULL;
        }
        Index = Pool->FreeHead;
        Slot = &Pool->Slots[Index];
        Pool->FreeHead = Slot->Next;
        Slot->Active = true;
        Pool->Count++;
        *OutHandle = ((ContainerHandle)Slot->Generation << 32) | Index;
        return Pool->Objects + (ISize)Index * Pool->ObjectSize;
}

void* HandlePool_Resolve(HandlePool* Pool, ContainerHandle Handle)
{
        U32 Index = (U32)Handle;
        U32 Generation = (U32)(Handle >> 32);

        if (Pool == NULL || Handle == CONTAINER_HANDLE_INVALID || Index >= Pool->Capacity)
        {
                return NULL;
        }
        if (!Pool->Slots[Index].Active || Pool->Slots[Index].Generation != Generation)
        {
                return NULL; // released, or a stale generation handle
        }
        return Pool->Objects + (ISize)Index * Pool->ObjectSize;
}

void HandlePool_Release(HandlePool* Pool, ContainerHandle Handle)
{
        HandlePoolSlot* Slot;
        U32 Index = (U32)Handle;
        U32 Generation = (U32)(Handle >> 32);

        if (Pool == NULL || Handle == CONTAINER_HANDLE_INVALID || Index >= Pool->Capacity)
        {
                return;
        }
        Slot = &Pool->Slots[Index];
        if (!Slot->Active || Slot->Generation != Generation)
        {
                return; // unknown or stale handle: ignored
        }
        Slot->Active = false;
        Slot->Generation++; // a stale handle resolves to NULL from here on
        if (Slot->Generation == 0)
        {
                Slot->Generation = 1; // generation 0 is the invalid handle's half
        }
        Slot->Next = Pool->FreeHead;
        Pool->FreeHead = Index;
        Pool->Count--;
}

U32 HandlePool_GetCount(HandlePool* Pool)
{
        return Pool != NULL ? Pool->Count : 0;
}
