/*
        MapLoad.c - the load pipeline: synchronous load, the async job worker
        and the mesh upload / full teardown shared by both paths.
*/

#include "MapInternal.h"

void MapLoad_DestroyMap(Map* MapData)
{
        U32 I;

        if (MapData == NULL)
        {
                return;
        }
        MapEntities_Detach(MapData); // Destroy callbacks still see a live map
        if (MapData->Meshes)
        {
                for (I = 0; I < MapData->MeshCount; ++I)
                {
                        if (MapData->Meshes[I].Handle)
                        {
                                RendererMesh_Destroy(MapData->Meshes[I].Handle);
                        }
                }
                MemoryGp_Free(MapInternal_Gp(), MapData->Meshes);
        }
        if (MapData->Materials)
        {
                MemoryGp_Free(MapInternal_Gp(), MapData->Materials);
        }
        if (MapData->Entities)
        {
                MemoryGp_Free(MapInternal_Gp(), MapData->Entities);
        }
        if (MapData->Lights)
        {
                MemoryGp_Free(MapInternal_Gp(), MapData->Lights);
        }
        if (MapData->Triggers)
        {
                MemoryGp_Free(MapInternal_Gp(), MapData->Triggers);
        }
        if (MapData->Spawns)
        {
                MemoryGp_Free(MapInternal_Gp(), MapData->Spawns);
        }
        if (MapData->Properties)
        {
                MemoryGp_Free(MapInternal_Gp(), MapData->Properties);
        }
        if (MapData->StringData)
        {
                MemoryGp_Free(MapInternal_Gp(), MapData->StringData);
        }
        if (MapData->StringOffsets)
        {
                MemoryGp_Free(MapInternal_Gp(), MapData->StringOffsets);
        }
        if (MapData->FileData)
        {
                MemoryGp_Free(MapInternal_Gp(), MapData->FileData);
        }
        MapBvh_Destroy(&MapData->Bvh);
        MemoryGp_Free(MapInternal_Gp(), MapData);
}

Bool MapLoad_UploadMeshes(Map* MapData)
{
        U32 I;

        if (MapData == NULL || MapData->FileData == NULL)
        {
                return false;
        }
        if (!Renderer_IsInitialized())
        {
                MapInternal_SetError("renderer module is not initialized");
                return false;
        }
        for (I = 0; I < MapData->MeshCount; ++I)
        {
                MapMeshData* Mesh = &MapData->Meshes[I];
                const MapMaterialData* Material = &MapData->Materials[Mesh->Material];
                RendererMeshParams Params;

                memset(&Params, 0, sizeof(Params));
                Params.Vertices = Mesh->Vertices;
                Params.VertexCount = Mesh->VertexCount;
                Params.Indices = Mesh->Indices;
                Params.IndexCount = Mesh->IndexCount;
                memcpy(Params.BaseColor, Material->BaseColor, sizeof(Material->BaseColor));
                Params.Roughness = Material->Roughness;
                Params.Metallic = Material->Metallic;
                Params.Flags = Material->Flags;
                Params.Alpha = Material->Alpha;
                Mesh->Handle = RendererMesh_Create(&Params);
                if (Mesh->Handle == NULL)
                {
                        MapInternal_SetError("uploading mesh %u of '%s' failed", I, MapData->Path);
                        while (I > 0)
                        {
                                --I;
                                RendererMesh_Destroy(MapData->Meshes[I].Handle);
                                MapData->Meshes[I].Handle = NULL;
                        }
                        return false;
                }
        }

        // the file image backs the vertex and index pointers, retire it
        for (I = 0; I < MapData->MeshCount; ++I)
        {
                MapData->Meshes[I].Vertices = NULL;
                MapData->Meshes[I].Indices = NULL;
        }
        MemoryGp_Free(MapInternal_Gp(), MapData->FileData);
        MapData->FileData = NULL;
        MapData->FileSize = 0;
        return true;
}

Map* Map_Load(STR Path)
{
        Map* MapData;
        C8 Error[MAP_MAX_STRING];

        if (MapInternal_Gp() == NULL)
        {
                MapInternal_SetError("map module is not initialized");
                return NULL;
        }
        if (!Renderer_IsInitialized())
        {
                MapInternal_SetError("renderer module is not initialized");
                return NULL;
        }
        MapData = MapFormat_Load(Path, Error, sizeof(Error));
        if (MapData == NULL)
        {
                MapInternal_SetError("%s", Error);
                return NULL;
        }
        if (!MapLoad_UploadMeshes(MapData))
        {
                MapLoad_DestroyMap(MapData);
                return NULL;
        }
        MapEntities_Attach(MapData);
        return MapData;
}

static void MapLoadWorker(void* UserData)
{
        MapJob* Job = (MapJob*)UserData;

        Threading_SetCurrentThreadName("map load");
        Job->Parsed = MapFormat_Load(Job->Path, Job->Error, (ISize)sizeof(Job->Error));
        Job->Complete = 1;
}

MapJob* Map_LoadAsync(STR Path)
{
        MemoryGp* Gp = MapInternal_Gp();
        ThreadingThreadParams ThreadParams;
        MapJob* Job;

        if (Gp == NULL)
        {
                MapInternal_SetError("map module is not initialized");
                return NULL;
        }
        if (!Threading_IsInitialized())
        {
                MapInternal_SetError("threading module is not initialized");
                return NULL;
        }
        if (Path == NULL || Path[0] == '\0')
        {
                MapInternal_SetError("invalid path");
                return NULL;
        }
        Job = (MapJob*)MemoryGp_Alloc(Gp, (ISize)sizeof(MapJob), MemoryTagEngine);
        if (Job == NULL)
        {
                MapInternal_SetError("job allocation failed");
                return NULL;
        }
        memset(Job, 0, sizeof(*Job));
        snprintf(Job->Path, sizeof(Job->Path), "%s", Path);
        memset(&ThreadParams, 0, sizeof(ThreadParams));
        ThreadParams.Entry = MapLoadWorker;
        ThreadParams.UserData = Job;
        ThreadParams.Name = "map load";
        Job->Thread = ThreadingThread_Create(&ThreadParams);
        if (Job->Thread == NULL)
        {
                MemoryGp_Free(Gp, Job);
                MapInternal_SetError("starting the load thread failed");
                return NULL;
        }
        return Job;
}

Bool MapJob_IsComplete(const MapJob* Job)
{
        return Job != NULL && Job->Complete != 0;
}

Map* MapJob_Finalize(MapJob* Job)
{
        Map* MapData;

        if (Job == NULL)
        {
                return NULL;
        }
        if (Job->Thread)
        {
                ThreadingThread_Join(Job->Thread, THREADING_WAIT_INFINITE);
                Job->Thread = NULL;
        }
        MapData = Job->Parsed;
        if (MapData == NULL)
        {
                MapInternal_SetError("%s", Job->Error);
                MemoryGp_Free(MapInternal_Gp(), Job);
                return NULL;
        }
        if (!MapLoad_UploadMeshes(MapData))
        {
                MapLoad_DestroyMap(MapData);
                MemoryGp_Free(MapInternal_Gp(), Job);
                return NULL;
        }
        MapEntities_Attach(MapData);
        MemoryGp_Free(MapInternal_Gp(), Job);
        return MapData;
}

void MapJob_Discard(MapJob* Job)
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
        MapLoad_DestroyMap(Job->Parsed);
        MemoryGp_Free(MapInternal_Gp(), Job);
}
