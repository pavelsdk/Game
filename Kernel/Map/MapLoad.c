/*
        MapLoad.c - the load pipeline: synchronous load, the async job worker
        and the material texture upload, mesh upload and full teardown shared by
        both paths.
*/

#include "MapInternal.h"

#include "../ThirdParty/Stb/stb_image.h"

static void MapLoad_DestroyTextures(Map* MapData)
{
        U32 M;

        if (MapData->Materials == NULL)
        {
                return;
        }
        for (M = 0; M < MapData->MaterialCount; ++M)
        {
                MapMaterialData* Material = &MapData->Materials[M];
                RendererTexture* Textures[3];
                U32 S;

                Textures[0] = Material->DiffuseTexture;
                Textures[1] = Material->NormalTexture;
                Textures[2] = Material->RoughnessMetallicTexture;
                for (S = 0; S < 3; ++S)
                {
                        RendererTexture* Texture = Textures[S];
                        Bool Shared = false;
                        U32 P;

                        if (Texture == NULL)
                        {
                                continue;
                        }
                        // the path dedupe of the upload left earlier materials
                        // pointing at the same object: destroy it exactly once
                        for (P = 0; P < M; ++P)
                        {
                                MapMaterialData* Earlier = &MapData->Materials[P];

                                if (Earlier->DiffuseTexture == Texture || Earlier->NormalTexture == Texture
                                        || Earlier->RoughnessMetallicTexture == Texture)
                                {
                                        Shared = true;
                                        break;
                                }
                        }
                        if (!Shared)
                        {
                                // streamed textures release through the streaming
                                // module; plain ones retire the same way through it
                                RendererStreaming_ReleaseTexture(Texture);
                        }
                }
        }
}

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
        MapLoad_DestroyTextures(MapData); // after the meshes: textures must outlive the meshes that sample them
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

/* One deduplicated texture of a load: materials share paths, and every path
 * loads and uploads exactly once. The key includes the format role: the
 * same file used as base color (sRGB) and as data (linear) streams as two
 * textures with the right formats. */
typedef struct MapLoadTexture
{
        STR Path; // the map string (the path the materials carry)
        Bool Srgb; // the format role of this use
        Bool NormalMap; // the normal map role (renormalize after the streaming downscale)
        RendererTexture* Texture;
} MapLoadTexture;

static RendererTexture* MapLoad_LoadTexture(MapLoadTexture* Cache, U32* Count, STR Path, Bool Srgb, Bool NormalMap)
{
        RendererTextureParams Params;
        RendererTexture* Texture;
        U8* Pixels;
        int Width;
        int Height;
        int Components;
        U32 I;

        for (I = 0; I < *Count; ++I)
        {
                if (strcmp(Cache[I].Path, Path) == 0 && Cache[I].Srgb == Srgb && Cache[I].NormalMap == NormalMap)
                {
                        return Cache[I].Texture;
                }
        }
        if (RendererStreaming_IsActive())
        {
                // the streaming path: an instant placeholder, the decode runs
                // on a background worker and the frame pump refines the texture
                Texture = RendererStreaming_RequestTexture(Path, Srgb, NormalMap);
                if (Texture == NULL)
                {
                        MapInternal_SetError("texture '%s' could not be streamed (missing or unsupported image)", Path);
                        return NULL;
                }
        }
        else
        {
                Pixels = stbi_load(Path, &Width, &Height, &Components, 4); // decode to RGBA8
                if (Pixels == NULL)
                {
                        MapInternal_SetError("texture '%s' could not be decoded (missing or unsupported image)", Path);
                        return NULL;
                }
                memset(&Params, 0, sizeof(Params));
                Params.Pixels = Pixels;
                Params.Width = (U32)Width;
                Params.Height = (U32)Height;
                Params.Srgb = Srgb;
                Params.Mipmaps = true; // distant surfaces filter cleanly
                Texture = RendererTexture_Create(&Params);
                stbi_image_free(Pixels);
                if (Texture == NULL)
                {
                        MapInternal_SetError("texture '%s' could not be uploaded to the renderer", Path);
                        return NULL;
                }
        }
        Cache[*Count].Path = Path;
        Cache[*Count].Srgb = Srgb;
        Cache[*Count].NormalMap = NormalMap;
        Cache[*Count].Texture = Texture;
        ++*Count;
        return Texture;
}

/* Upload every texture path the mesh-used materials carry (main thread, the
 * same step as the mesh upload). Paths dedupe by string and format role, so
 * materials sharing an image share one device texture; the same file in
 * different roles (color and data) streams separately with the right
 * format. With the streaming system started the call only creates the
 * placeholders (the decodes run on the workers). Returns false when a file is
 * missing or its upload fails (the map load fails with the path in the
 * error); materials without any path stay untextured. */
static Bool MapLoad_UploadTextures(Map* MapData)
{
        MemoryGp* Gp = MapInternal_Gp();
        MapLoadTexture* Cache;
        U32 CacheCount = 0;
        Bool* Used;
        U32 M;

        if (MapData->MaterialCount == 0)
        {
                return true;
        }
        // only materials a mesh references load their textures
        Used = (Bool*)MemoryGp_Alloc(Gp, (ISize)MapData->MaterialCount * (ISize)sizeof(Bool), MemoryTagEngine);
        Cache = (MapLoadTexture*)MemoryGp_Alloc(Gp, (ISize)MapData->MaterialCount * 3 * (ISize)sizeof(MapLoadTexture), MemoryTagEngine);
        if (Used == NULL || Cache == NULL)
        {
                if (Used != NULL)
                {
                        MemoryGp_Free(Gp, Used);
                }
                if (Cache != NULL)
                {
                        MemoryGp_Free(Gp, Cache);
                }
                MapInternal_SetError("texture load allocation failed");
                return false;
        }
        memset(Used, 0, (USize)MapData->MaterialCount * sizeof(Bool));
        for (M = 0; M < MapData->MeshCount; ++M)
        {
                if (MapData->Meshes[M].Material < MapData->MaterialCount)
                {
                        Used[MapData->Meshes[M].Material] = true;
                }
        }
        for (M = 0; M < MapData->MaterialCount; ++M)
        {
                MapMaterialData* Material = &MapData->Materials[M];
                RendererTexture** Handles[3];
                U32 Indices[3];
                Bool Srgb[3];
                Bool NormalMap[3];
                U32 S;

                Handles[0] = &Material->DiffuseTexture;
                Indices[0] = Material->Diffuse;
                Srgb[0] = true; // base color: sRGB, the sampler decodes to linear
                NormalMap[0] = false;
                Handles[1] = &Material->NormalTexture;
                Indices[1] = Material->Normal;
                Srgb[1] = false;
                NormalMap[1] = true; // renormalize after the streaming downscale
                Handles[2] = &Material->RoughnessMetallicTexture;
                Indices[2] = Material->RoughnessMetallic;
                Srgb[2] = false;
                NormalMap[2] = false;
                if (!Used[M])
                {
                        continue;
                }
                for (S = 0; S < 3; ++S)
                {
                        STR Path = MapInternal_GetString(MapData, Indices[S]);

                        if (Path == NULL || Path[0] == '\0')
                        {
                                continue;
                        }
                        *Handles[S] = MapLoad_LoadTexture(Cache, &CacheCount, Path, Srgb[S], NormalMap[S]);
                        if (*Handles[S] == NULL)
                        {
                                MemoryGp_Free(Gp, Used);
                                MemoryGp_Free(Gp, Cache);
                                return false;
                        }
                }
        }
        MemoryGp_Free(Gp, Used);
        MemoryGp_Free(Gp, Cache);
        return true;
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
        if (!MapLoad_UploadTextures(MapData))
        {
                return false; // the caller's teardown destroys the textures that made it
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
                Params.BaseColorTexture = Material->DiffuseTexture;
                Params.NormalTexture = Material->NormalTexture;
                Params.RoughnessMetallicTexture = Material->RoughnessMetallicTexture;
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
