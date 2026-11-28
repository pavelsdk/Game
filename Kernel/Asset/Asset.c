/*
        Asset.c - module lifetime, format detection, the engine-format cache
        path and the load pipeline with its async jobs. The glTF importer lives
        in AssetGltf.c.
*/

#include "AssetInternal.h"

#include <stdarg.h>

AssetState GlobalAsset;

// Module lifetime

Bool Asset_Initialize(const AssetParams* Params)
{
        MemoryGpParams GpParams;

        if (GlobalAsset.Initialized)
        {
                return true;
        }
        if (!Memory_IsInitialized())
        {
                return false;
        }
        memset(&GpParams, 0, sizeof(GpParams));
        GpParams.Name = (Params && Params->Name) ? Params->Name : "asset";
        GpParams.LargeArenaSize = ASSET_GP_LARGE_ARENA_BYTES;
        GlobalAsset.Gp = MemoryGp_Create(&GpParams);
        if (GlobalAsset.Gp == NULL)
        {
                return false;
        }
        GlobalAsset.LastError[0] = '\0';
        GlobalAsset.Initialized = 1;
        return true;
}

void Asset_Shutdown()
{
        if (!GlobalAsset.Initialized)
        {
                return;
        }
        MemoryGp_Destroy(GlobalAsset.Gp);
        GlobalAsset.Gp = NULL;
        GlobalAsset.Initialized = 0;
}

Bool Asset_IsInitialized()
{
        return GlobalAsset.Initialized != 0;
}

const C8* Asset_GetLastError()
{
        return GlobalAsset.LastError;
}

// Shared helpers

MemoryGp* AssetInternal_Gp()
{
        return GlobalAsset.Initialized ? GlobalAsset.Gp : NULL;
}

void AssetInternal_SetError(const C8* Format, ...)
{
        va_list Arguments;

        va_start(Arguments, Format);
        vsnprintf(GlobalAsset.LastError, sizeof(GlobalAsset.LastError), Format, Arguments);
        va_end(Arguments);
}

void* AssetInternal_GrowArray(void* Data, U32* Capacity, ISize ElementSize)
{
        void* NewData;
        U32 NewCapacity;

        NewCapacity = *Capacity ? *Capacity * 2 : 16;
        NewData = MemoryGp_Alloc(AssetInternal_Gp(), (ISize)NewCapacity * ElementSize, MemoryTagAssets);
        if (NewData == NULL)
        {
                return NULL;
        }
        if (Data)
        {
                memcpy(NewData, Data, (ISize)*Capacity * ElementSize);
                MemoryGp_Free(AssetInternal_Gp(), Data);
        }
        *Capacity = NewCapacity;
        return NewData;
}

/* Lowercase copy of the extension of Path into the module's static buffer of
* one call; "" when the last component has no extension. */

static void AssetLowerExtension(C8* Out, U32 Cap, STR Path)
{
        STR Extension = AssetInternal_Extension(Path);
        U32 I;

        for (I = 0; I + 1 < Cap && Extension[I] != '\0'; ++I)
        {
                C8 C = Extension[I];

                Out[I] = (C >= 'A' && C <= 'Z') ? (C8)(C - 'A' + 'a') : C;
        }
        Out[I] = '\0';
}

// Format detection and the engine-format path of a source

U32 Asset_GetFormat(STR Path)
{
        C8 Extension[16];

        if (Path == NULL || Path[0] == '\0')
        {
                return AssetFormatUnknown;
        }
        AssetLowerExtension(Extension, sizeof(Extension), Path);
        if (strcmp(Extension, "pmap") == 0)
        {
                return AssetFormatMap;
        }
        if (strcmp(Extension, "gltf") == 0 || strcmp(Extension, "glb") == 0)
        {
                return AssetFormatGltf;
        }
        return AssetFormatUnknown;
}

STR AssetInternal_Extension(STR Path)
{
        ISize Last;
        ISize I;

        if (Path == NULL)
        {
                return "";
        }
        Last = -1;
        for (I = 0; Path[I] != '\0'; ++I)
        {
                if (Path[I] == '\\' || Path[I] == '/')
                {
                        Last = -1;
                }
                else if (Path[I] == '.')
                {
                        Last = I;
                }
        }
        if (Last < 0 || Path[Last + 1] == '\0')
        {
                return "";
        }
        return &Path[Last + 1];
}

Bool Asset_GetCachePath(STR Path, C8* Out, U32 Cap)
{
        ISize Last;
        ISize I;

        if (Path == NULL || Path[0] == '\0' || Out == NULL || Cap == 0)
        {
                return false;
        }
        switch (Asset_GetFormat(Path))
        {
        case AssetFormatMap:
                if ((ISize)Cap <= (ISize)strlen(Path))
                {
                        return false;
                }
                snprintf(Out, Cap, "%s", Path);
                return true;
        case AssetFormatGltf:
                break;
        default:
                return false;
        }
        if ((ISize)Cap <= (ISize)strlen(Path))
        {
                return false;
        }
        snprintf(Out, Cap, "%s", Path);
        Last = -1;
        for (I = 0; Out[I] != '\0'; ++I)
        {
                if (Out[I] == '\\' || Out[I] == '/')
                {
                        Last = -1;
                }
                else if (Out[I] == '.')
                {
                        Last = I;
                }
        }
        if (Last <= 0 || (ISize)Cap < Last + 1 + (ISize)strlen(MAP_EXTENSION))
        {
                return false;
        }
        snprintf(&Out[Last], (USize)(Cap - (U32)Last), "%s", MAP_EXTENSION);
        return true;
}

// Loading

/* True when the engine cache of a glTF source is missing or older than the
 * source itself, so the importer must run again. */

static Bool AssetCacheStale(STR Path, STR CachePath)
{
        U64 SourceTime = 0;
        U64 CacheTime = 0;

        if (!FileSystem_GetLastWriteTime(Path, &SourceTime))
        {
                return true; // an unreadable source reimports and reports the real error there
        }
        if (!FileSystem_GetLastWriteTime(CachePath, &CacheTime))
        {
                return true; // no cache yet
        }
        return SourceTime > CacheTime;
}

Map* Asset_Load(STR Path)
{
        C8 CachePath[ASSET_MAX_STRING];
        Map* MapData;

        if (AssetInternal_Gp() == NULL)
        {
                AssetInternal_SetError("asset module is not initialized");
                return NULL;
        }
        switch (Asset_GetFormat(Path))
        {
        case AssetFormatMap:
                MapData = Map_Load(Path);
                if (MapData == NULL)
                {
                        AssetInternal_SetError("map load failed: %s", Map_GetLastError());
                }
                return MapData;
        case AssetFormatGltf:
                break;
        default:
                AssetInternal_SetError("'%s' is not a supported asset (.pmap, .gltf)", Path ? Path : "");
                return NULL;
        }
        if (!Asset_GetCachePath(Path, CachePath, sizeof(CachePath)))
        {
                AssetInternal_SetError("'%s' has no valid cache path", Path);
                return NULL;
        }
        if (AssetCacheStale(Path, CachePath))
        {
                C8 Error[ASSET_MAX_STRING];

                if (!AssetGltfImport(Path, Error, sizeof(Error)))
                {
                        AssetInternal_SetError("%s", Error);
                        return NULL;
                }
        }
        MapData = Map_Load(CachePath);
        if (MapData == NULL)
        {
                AssetInternal_SetError("map load of '%s' failed: %s", CachePath, Map_GetLastError());
        }
        return MapData;
}

static void AssetImportWorker(void* UserData)
{
        AssetJob* Job = (AssetJob*)UserData;

        Threading_SetCurrentThreadName("asset import");
        if (AssetCacheStale(Job->Path, Job->CachePath) && !AssetGltfImport(Job->Path, Job->Error, sizeof(Job->Error)))
        {
                if (Job->Error[0] == '\0')
                {
                        snprintf(Job->Error, sizeof(Job->Error), "import failed");
                }
        }
        Job->Complete = 1;
}

AssetJob* Asset_LoadAsync(STR Path)
{
        MemoryGp* Gp = AssetInternal_Gp();
        ThreadingThreadParams ThreadParams;
        AssetJob* Job;
        U32 Format;

        if (Gp == NULL)
        {
                AssetInternal_SetError("asset module is not initialized");
                return NULL;
        }
        if (!FileSystem_IsInitialized() || !Map_IsInitialized())
        {
                AssetInternal_SetError("file system and map modules must be initialized");
                return NULL;
        }
        Format = Asset_GetFormat(Path);
        if (Format == AssetFormatUnknown)
        {
                AssetInternal_SetError("'%s' is not a supported asset (.pmap, .gltf)", Path ? Path : "");
                return NULL;
        }
        if (Format == AssetFormatGltf && !Threading_IsInitialized())
        {
                AssetInternal_SetError("threading module is not initialized");
                return NULL;
        }
        Job = (AssetJob*)MemoryGp_Alloc(Gp, (ISize)sizeof(AssetJob), MemoryTagAssets);
        if (Job == NULL)
        {
                AssetInternal_SetError("job allocation failed");
                return NULL;
        }
        memset(Job, 0, sizeof(*Job));
        snprintf(Job->Path, sizeof(Job->Path), "%s", Path ? Path : "");
        if (!Asset_GetCachePath(Path, Job->CachePath, sizeof(Job->CachePath)))
        {
                MemoryGp_Free(Gp, Job);
                AssetInternal_SetError("'%s' has no valid cache path", Path);
                return NULL;
        }
        if (Format == AssetFormatMap)
        {
                Job->Load = Map_LoadAsync(Path);
                if (Job->Load == NULL)
                {
                        MemoryGp_Free(Gp, Job);
                        AssetInternal_SetError("map load failed: %s", Map_GetLastError());
                        return NULL;
                }
                return Job;
        }
        memset(&ThreadParams, 0, sizeof(ThreadParams));
        ThreadParams.Entry = AssetImportWorker;
        ThreadParams.UserData = Job;
        ThreadParams.Name = "asset import";
        Job->Thread = ThreadingThread_Create(&ThreadParams);
        if (Job->Thread == NULL)
        {
                MemoryGp_Free(Gp, Job);
                AssetInternal_SetError("starting the import thread failed");
                return NULL;
        }
        return Job;
}

Bool AssetJob_IsComplete(const AssetJob* Job)
{
        if (Job == NULL)
        {
                return false;
        }
        if (Job->Thread)
        {
                return Job->Complete != 0;
        }
        return MapJob_IsComplete(Job->Load);
}

Map* AssetJob_Finalize(AssetJob* Job)
{
        MemoryGp* Gp = AssetInternal_Gp();
        Map* MapData;

        if (Job == NULL)
        {
                return NULL;
        }
        if (Job->Thread)
        {
                ThreadingThread_Join(Job->Thread, THREADING_WAIT_INFINITE);
                Job->Thread = NULL;
                if (Job->Error[0] != '\0')
                {
                        AssetInternal_SetError("%s", Job->Error);
                        MemoryGp_Free(Gp, Job);
                        return NULL;
                }
        }
        if (Job->Load == NULL)
        {
                Job->Load = Map_LoadAsync(Job->CachePath);
                if (Job->Load == NULL)
                {
                        AssetInternal_SetError("map load of '%s' failed: %s", Job->CachePath, Map_GetLastError());
                        MemoryGp_Free(Gp, Job);
                        return NULL;
                }
        }
        MapData = MapJob_Finalize(Job->Load);
        Job->Load = NULL;
        if (MapData == NULL)
        {
                AssetInternal_SetError("map load of '%s' failed: %s", Job->CachePath, Map_GetLastError());
        }
        MemoryGp_Free(Gp, Job);
        return MapData;
}

void AssetJob_Discard(AssetJob* Job)
{
        if (Job == NULL)
        {
                return;
        }
        if (Job->Thread)
        {
                ThreadingThread_Join(Job->Thread, THREADING_WAIT_INFINITE);
                Job->Thread = NULL;
        }
        MapJob_Discard(Job->Load);
        MemoryGp_Free(AssetInternal_Gp(), Job);
}
