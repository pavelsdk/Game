/*
        Materials.c - the material records (see Materials.h).
*/

#include "Materials.h"

#include "../Hash/Hash.h"
#include "../Containers/Containers.h"
#include "../Utils/Utils.h"

#include <string.h>

// The largest name copied into a record (NUL included).
#define MATERIALS_NAME_CHARS 64

typedef struct MaterialRecord
{
        MaterialParams Params; // Name inside points at NameCopy, never freed separately
        C8 NameCopy[MATERIALS_NAME_CHARS];
        U32 ReferenceCount;
        U64 ContentHash; // of the comparable part of Params
} MaterialRecord;

typedef struct MaterialsState
{
        Bool Initialized;
        MemoryGp* Gp;
        HandlePool* Records; // MaterialRecord objects, generational MaterialHandle
        ContainerMap* ByContent; // content hash -> MaterialHandle
        ContainerArray* LiveRecords; // MaterialHandle elements (a released slot holds MATERIAL_INVALID, reused by the next create)
        U32 LiveCount;
        U32 ReferenceTotal;
} MaterialsState;

static MaterialsState GlobalMaterials;

/* The comparable content of a record: everything except the Name pointer
 * (the name is cosmetic, it does not join the dedup key). */
static void Materials_HashRecord(const MaterialParams* Params, U64* OutHash)
{
        MaterialParams Copy = *Params;

        Copy.Name = NULL;
        *OutHash = Hash_Data64(&Copy, sizeof(Copy));
}

/* Byte-wise comparison of two records' comparable content. */
static Bool Materials_SameRecord(const MaterialParams* A, const MaterialParams* B)
{
        MaterialParams CopyA = *A;
        MaterialParams CopyB = *B;

        CopyA.Name = NULL;
        CopyB.Name = NULL;
        return memcmp(&CopyA, &CopyB, sizeof(CopyA)) == 0;
}

// Lifetime

Bool Materials_Initialize(const MaterialsParams* Params)
{
        MemoryGpParams GpParams;

        if (GlobalMaterials.Initialized)
        {
                return true;
        }
        if (!Memory_IsInitialized())
        {
                return false;
        }
        memset(&GlobalMaterials, 0, sizeof(GlobalMaterials));
        memset(&GpParams, 0, sizeof(GpParams));
        GpParams.Name = Params && Params->Name ? Params->Name : "materials";
        GlobalMaterials.Gp = MemoryGp_Create(&GpParams);
        GlobalMaterials.Records = HandlePool_Create(GlobalMaterials.Gp, (ISize)sizeof(MaterialRecord), 16, MemoryTagAssets);
        GlobalMaterials.ByContent = ContainerMap_Create(GlobalMaterials.Gp, sizeof(MaterialHandle), 64, MemoryTagAssets);
        GlobalMaterials.LiveRecords = ContainerArray_Create(GlobalMaterials.Gp, sizeof(MaterialHandle), MemoryTagAssets);
        if (GlobalMaterials.Gp == NULL || GlobalMaterials.Records == NULL || GlobalMaterials.ByContent == NULL || GlobalMaterials.LiveRecords == NULL)
        {
                Materials_Shutdown();
                return false;
        }
        GlobalMaterials.Initialized = true;
        return true;
}

void Materials_Shutdown()
{
        HandlePool_Destroy(GlobalMaterials.Records);
        ContainerMap_Destroy(GlobalMaterials.ByContent);
        ContainerArray_Destroy(GlobalMaterials.LiveRecords);
        if (GlobalMaterials.Gp != NULL)
        {
                MemoryGp_Destroy(GlobalMaterials.Gp);
        }
        memset(&GlobalMaterials, 0, sizeof(GlobalMaterials));
}

Bool Materials_IsInitialized()
{
        return GlobalMaterials.Initialized;
}

// Records

static ISize Materials_FindFreeSlot()
{
        MaterialHandle* Live = (MaterialHandle*)ContainerArray_GetBuffer(GlobalMaterials.LiveRecords);
        U32 Count = ContainerArray_GetCount(GlobalMaterials.LiveRecords);
        U32 I;

        for (I = 0; I < Count; ++I)
        {
                if (Live[I] == MATERIAL_INVALID)
                {
                        return (ISize)I;
                }
        }
        return -1;
}

MaterialHandle Materials_Create(const MaterialParams* Params)
{
        MaterialRecord* Record;
        MaterialHandle Handle;
        MaterialHandle Existing;
        U64 Key;
        ISize Slot;

        if (!GlobalMaterials.Initialized || Params == NULL)
        {
                return MATERIAL_INVALID;
        }
        Materials_HashRecord(Params, &Key);
        if (Key != 0)
        {
                Existing = MATERIAL_INVALID;
                MaterialHandle* Mapped = (MaterialHandle*)ContainerMap_Find(GlobalMaterials.ByContent, Key);
                if (Mapped != NULL)
                {
                        Existing = *Mapped;
                }
                Record = (MaterialRecord*)HandlePool_Resolve(GlobalMaterials.Records, Existing);
                if (Record != NULL && Materials_SameRecord(&Record->Params, Params))
                {
                        ++Record->ReferenceCount;
                        ++GlobalMaterials.ReferenceTotal;
                        return Existing;
                }
                // a genuine hash collision: a fresh record without touching the map entry
        }
        Record = (MaterialRecord*)HandlePool_Acquire(GlobalMaterials.Records, &Handle);
        if (Record == NULL)
        {
                return MATERIAL_INVALID;
        }
        Record->Params = *Params;
        Utils_CopyString(Record->NameCopy, Params->Name != NULL ? Params->Name : "", (ISize)sizeof(Record->NameCopy));
        Record->Params.Name = Record->NameCopy;
        Record->ReferenceCount = 1;
        Record->ContentHash = Key;
        Slot = Materials_FindFreeSlot();
        if (Slot >= 0)
        {
                *(MaterialHandle*)ContainerArray_Get(GlobalMaterials.LiveRecords, (U32)Slot) = Handle;
        }
        else if (ContainerArray_Push(GlobalMaterials.LiveRecords, &Handle) == NULL)
        {
                HandlePool_Release(GlobalMaterials.Records, Handle);
                return MATERIAL_INVALID;
        }
        if (Key != 0)
        {
                ContainerMap_Insert(GlobalMaterials.ByContent, Key, &Handle);
        }
        ++GlobalMaterials.LiveCount;
        ++GlobalMaterials.ReferenceTotal;
        return Handle;
}

MaterialHandle Materials_Retain(MaterialHandle Material)
{
        MaterialRecord* Record = (MaterialRecord*)HandlePool_Resolve(GlobalMaterials.Records, Material);

        if (Record == NULL)
        {
                return MATERIAL_INVALID;
        }
        ++Record->ReferenceCount;
        ++GlobalMaterials.ReferenceTotal;
        return Material;
}

void Materials_Release(MaterialHandle Material)
{
        MaterialRecord* Record = (MaterialRecord*)HandlePool_Resolve(GlobalMaterials.Records, Material);
        U64 Key;

        if (Record == NULL)
        {
                return;
        }
        if (Record->ReferenceCount > 1)
        {
                --Record->ReferenceCount;
                --GlobalMaterials.ReferenceTotal;
                return;
        }
        Key = Record->ContentHash;
        if (Key != 0)
        {
                ContainerMap_Remove(GlobalMaterials.ByContent, Key);
        }
        {
                MaterialHandle* Live = (MaterialHandle*)ContainerArray_GetBuffer(GlobalMaterials.LiveRecords);
                U32 Count = ContainerArray_GetCount(GlobalMaterials.LiveRecords);
                U32 I;

                for (I = 0; I < Count; ++I)
                {
                        if (Live[I] == Material)
                        {
                                Live[I] = MATERIAL_INVALID; // a tombstone the next create reuses
                                break;
                        }
                }
        }
        HandlePool_Release(GlobalMaterials.Records, Material);
        --GlobalMaterials.LiveCount;
        --GlobalMaterials.ReferenceTotal;
}

const MaterialParams* Materials_Get(MaterialHandle Material)
{
        MaterialRecord* Record = (MaterialRecord*)HandlePool_Resolve(GlobalMaterials.Records, Material);

        if (Record == NULL)
        {
                return NULL;
        }
        return &Record->Params;
}

void Materials_GetStats(MaterialsStats* Out)
{
        if (Out == NULL)
        {
                return;
        }
        Out->MaterialCount = GlobalMaterials.Initialized ? GlobalMaterials.LiveCount : 0;
        Out->ReferenceCount = GlobalMaterials.Initialized ? GlobalMaterials.ReferenceTotal : 0;
}
