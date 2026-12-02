/*
        Gltf.c - the glTF content pipeline (see Gltf.h).
*/

// the vendored cgltf implementation uses strncpy/strcpy; defined before every
// include so the CRT declarations below it never trigger the MSVC deprecation
#define _CRT_SECURE_NO_WARNINGS

#include "Gltf.h"

#include "../Hash/Hash.h"
#include "../Containers/Containers.h"
#include "../Utils/Utils.h"
#include "../FileSystem/FileSystem.h"
#include "../Jobs/Jobs.h"

#include <string.h>
#include <math.h>

#define CGLTF_IMPLEMENTATION
#include "../ThirdParty/Cgltf/cgltf.h"

// Path buffer of a request (the .gltf path and the resolved image paths).
#define GLTF_PATH_CHARS 512

// The largest node name copied into an instance (NUL included).
#define GLTF_NAME_CHARS 64

// One encoded image of the file: a slice of the parse tree's buffer memory
// (not owned) or bytes the loader read itself (owned).
typedef struct GltfImageSource
{
        const U8* Data;
        ISize Size;
        Bool Owned;
} GltfImageSource;

// One decoded mesh primitive with its node's world transform and material.
typedef struct GltfPrimitive
{
        RendererVertex* Vertices;
        U32 VertexCount;
        U32* Indices;
        U32 IndexCount;
        C8 NodeName[GLTF_NAME_CHARS];
        U64 NodeNameHash;
        F32 Transform[16];
        const cgltf_material* Material;
} GltfPrimitive;

// One load: the shared state of the worker stages and the assembly.
typedef struct GltfRequest
{
        C8 Path[GLTF_PATH_CHARS];
        U32 SceneIndex;
        Bool Mipmaps;
        GltfCompleteFn Complete;
        void* UserData;
        Bool Failed;
        cgltf_data* Data;
        void* FileBytes; // the .gltf / .glb file itself
        ISize FileSize;
        GltfImageSource* ImageSources;
        U32 ImageCount;
        TexturePixels* ImagePixels; // one per image, Data NULL until decoded (a failed decode stays NULL)
        GltfPrimitive* Primitives;
        U32 PrimitiveCount;
        U32 SkippedPrimitiveCount;
} GltfRequest;

// One loaded scene: everything it owns, released by GltfScene_Destroy.
typedef struct GltfSceneRecord
{
        GltfMeshInstance* Instances;
        U32 InstanceCount;
        RendererMeshHandle* Meshes;
        U32 MeshCount;
        TextureHandle* Textures;
        U32 TextureCount;
        MaterialHandle* Materials;
        U32 MaterialCount;
        GltfSceneStats Stats;
} GltfSceneRecord;

typedef struct GltfState
{
        Bool Initialized;
        MemoryGp* Gp;
        HandlePool* Scenes; // GltfSceneRecord objects, generational GltfSceneHandle
        ContainerArray* LiveScenes; // GltfSceneHandle elements (a destroyed slot holds GLTF_SCENE_INVALID, reused)
        U32 SceneCount;
        ContainerArray* Requests; // GltfRequest* elements (a finished slot holds NULL, reused)
        U32 PendingCount;
} GltfState;

static GltfState GlobalGltf;

// Forward declarations of the stage helpers (the async flow crosses them)

static void GltfFreeRequest(GltfRequest* Request);
static void GltfUnregisterRequest(GltfRequest* Request);
static GltfSceneHandle GltfAssembleRequest(GltfRequest* Request);
static Bool GltfParseStage(GltfRequest* Request);
static void GltfQueueAssembly(GltfRequest* Request);

// cgltf adapters (route the parse tree and its file reads through the engine)

static void* GltfCgltfAlloc(void* User, cgltf_size Size)
{
        return MemoryGp_Alloc((MemoryGp*)User, (ISize)Size, MemoryTagAssets);
}

static void GltfCgltfFree(void* User, void* Ptr)
{
        MemoryGp_Free((MemoryGp*)User, Ptr);
}

static cgltf_result GltfCgltfFileRead(const cgltf_memory_options* MemoryOptions, const cgltf_file_options* FileOptions, const char* Path, cgltf_size* Size, void** Data)
{
        UTILS_UNUSED(FileOptions);
        if (!FileSystem_ReadFile((MemoryGp*)MemoryOptions->user_data, Path, (ISize*)Size, Data, MemoryTagAssets))
        {
                return cgltf_result_io_error;
        }
        return cgltf_result_success;
}

static void GltfCgltfFileRelease(const cgltf_memory_options* MemoryOptions, const cgltf_file_options* FileOptions, void* Data)
{
        UTILS_UNUSED(FileOptions);
        MemoryGp_Free((MemoryGp*)MemoryOptions->user_data, Data);
}

// Lifetime

Bool Gltf_Initialize(const GltfParams* Params)
{
        MemoryGpParams GpParams;

        if (GlobalGltf.Initialized)
        {
                return true;
        }
        if (!Memory_IsInitialized())
        {
                return false;
        }
        memset(&GlobalGltf, 0, sizeof(GlobalGltf));
        memset(&GpParams, 0, sizeof(GpParams));
        GpParams.Name = Params && Params->Name ? Params->Name : "gltf";
        GlobalGltf.Gp = MemoryGp_Create(&GpParams);
        GlobalGltf.Scenes = HandlePool_Create(GlobalGltf.Gp, (ISize)sizeof(GltfSceneRecord), 16, MemoryTagAssets);
        GlobalGltf.LiveScenes = ContainerArray_Create(GlobalGltf.Gp, sizeof(GltfSceneHandle), MemoryTagAssets);
        GlobalGltf.Requests = ContainerArray_Create(GlobalGltf.Gp, sizeof(GltfRequest*), MemoryTagAssets);
        if (GlobalGltf.Gp == NULL || GlobalGltf.Scenes == NULL || GlobalGltf.LiveScenes == NULL || GlobalGltf.Requests == NULL)
        {
                Gltf_Shutdown();
                return false;
        }
        GlobalGltf.Initialized = true;
        return true;
}

void Gltf_Shutdown()
{
        GltfRequest** Requests;
        GltfSceneHandle* Scenes;
        U32 Count;
        U32 I;

        if (GlobalGltf.Requests != NULL)
        {
                // a pending load must have completed by now (see the Rules); a
                // survivor is freed like a completed one and its callback never
                // fires
                Requests = (GltfRequest**)ContainerArray_GetBuffer(GlobalGltf.Requests);
                Count = ContainerArray_GetCount(GlobalGltf.Requests);
                for (I = 0; I < Count; ++I)
                {
                        GltfFreeRequest(Requests[I]);
                        Requests[I] = NULL;
                }
        }
        if (GlobalGltf.LiveScenes != NULL)
        {
                // destroy every live scene: meshes, texture and material references
                Scenes = (GltfSceneHandle*)ContainerArray_GetBuffer(GlobalGltf.LiveScenes);
                Count = ContainerArray_GetCount(GlobalGltf.LiveScenes);
                for (I = 0; I < Count; ++I)
                {
                        GltfScene_Destroy(Scenes[I]);
                }
        }
        HandlePool_Destroy(GlobalGltf.Scenes);
        ContainerArray_Destroy(GlobalGltf.LiveScenes);
        ContainerArray_Destroy(GlobalGltf.Requests);
        if (GlobalGltf.Gp != NULL)
        {
                MemoryGp_Destroy(GlobalGltf.Gp);
        }
        memset(&GlobalGltf, 0, sizeof(GlobalGltf));
}

Bool Gltf_IsInitialized()
{
        return GlobalGltf.Initialized;
}

// Request plumbing

/* A free registry slot: a finished request's NULL entry, or a pushed one.
 * Returns -1 when the slot cannot be found. */
static ISize GltfFindRequestSlot()
{
        GltfRequest** Requests = (GltfRequest**)ContainerArray_GetBuffer(GlobalGltf.Requests);
        U32 Count = ContainerArray_GetCount(GlobalGltf.Requests);
        U32 I;

        for (I = 0; I < Count; ++I)
        {
                if (Requests[I] == NULL)
                {
                        return (ISize)I;
                }
        }
        return -1;
}

/* Register a fresh request; false when the registry cannot take it. */
static Bool GltfRegisterRequest(GltfRequest* Request)
{
        ISize Slot = GltfFindRequestSlot();

        if (Slot >= 0)
        {
                *(GltfRequest**)ContainerArray_Get(GlobalGltf.Requests, (U32)Slot) = Request;
        }
        else if (ContainerArray_Push(GlobalGltf.Requests, &Request) == NULL)
        {
                return false;
        }
        ++GlobalGltf.PendingCount;
        return true;
}

/* Drop a request from the registry (finished, failed or given up). */
static void GltfUnregisterRequest(GltfRequest* Request)
{
        GltfRequest** Requests = (GltfRequest**)ContainerArray_GetBuffer(GlobalGltf.Requests);
        U32 Count = ContainerArray_GetCount(GlobalGltf.Requests);
        U32 I;

        for (I = 0; I < Count; ++I)
        {
                if (Requests[I] == Request)
                {
                        Requests[I] = NULL;
                        --GlobalGltf.PendingCount;
                        return;
                }
        }
}

/* Free every allocation of a request (the parse tree, the file bytes, the
 * image sources it owns, the decoded pixels, the decoded geometry). The
 * caller unregisters it. NULL-safe. */
static void GltfFreeRequest(GltfRequest* Request)
{
        U32 I;

        if (Request == NULL)
        {
                return;
        }
        if (Request->Data != NULL)
        {
                cgltf_free(Request->Data); // also releases the buffer data it owns
        }
        if (Request->FileBytes != NULL)
        {
                MemoryGp_Free(GlobalGltf.Gp, Request->FileBytes);
        }
        if (Request->ImageSources != NULL)
        {
                for (I = 0; I < Request->ImageCount; ++I)
                {
                        if (Request->ImageSources[I].Owned && Request->ImageSources[I].Data != NULL)
                        {
                                MemoryGp_Free(GlobalGltf.Gp, (void*)Request->ImageSources[I].Data);
                        }
                }
                MemoryGp_Free(GlobalGltf.Gp, Request->ImageSources);
        }
        if (Request->ImagePixels != NULL)
        {
                for (I = 0; I < Request->ImageCount; ++I)
                {
                        Textures_FreePixels(&Request->ImagePixels[I]);
                }
                MemoryGp_Free(GlobalGltf.Gp, Request->ImagePixels);
        }
        if (Request->Primitives != NULL)
        {
                for (I = 0; I < Request->PrimitiveCount; ++I)
                {
                        if (Request->Primitives[I].Vertices != NULL)
                        {
                                MemoryGp_Free(GlobalGltf.Gp, Request->Primitives[I].Vertices);
                        }
                        if (Request->Primitives[I].Indices != NULL)
                        {
                                MemoryGp_Free(GlobalGltf.Gp, Request->Primitives[I].Indices);
                        }
                }
                MemoryGp_Free(GlobalGltf.Gp, Request->Primitives);
        }
        MemoryGp_Free(GlobalGltf.Gp, Request);
}

// Parse stage (worker thread or the main thread of the synchronous load)

/* The decoded byte count of a base64 run before its first padding character:
 * cgltf's decoder consumes exactly this many bytes and stops at the '='. */
static ISize GltfBase64DecodedSize(const C8* Base64)
{
        ISize Run = 0;
        ISize I;

        for (I = 0; Base64[I] != '\0'; ++I)
        {
                C8 Ch = Base64[I];

                if (Ch == '=')
                {
                        break;
                }
                if ((Ch >= 'A' && Ch <= 'Z') || (Ch >= 'a' && Ch <= 'z') || (Ch >= '0' && Ch <= '9') || Ch == '+' || Ch == '/')
                {
                        ++Run;
                }
        }
        return Run * 6 / 8;
}

/* Read one image's encoded bytes: a buffer view slice (embedded or .glb), a
 * file next to the .gltf, or a data: URI. Returns false when the image has
 * no readable source (the decode slot stays empty, the material falls back
 * to its factors). */
static Bool GltfReadImageSource(GltfRequest* Request, cgltf_size ImageIndex, GltfImageSource* Source)
{
        const cgltf_image* Image = &Request->Data->images[ImageIndex];
        cgltf_options Options;

        memset(Source, 0, sizeof(*Source));
        if (Image->buffer_view != NULL && Image->buffer_view->buffer != NULL && Image->buffer_view->buffer->data != NULL)
        {
                const C8* Base = (const C8*)Image->buffer_view->buffer->data;

                Source->Data = (const U8*)(Base + Image->buffer_view->offset);
                Source->Size = (ISize)Image->buffer_view->size;
                Source->Owned = false; // owned by the parse tree
                return Source->Size > 0;
        }
        if (Image->uri == NULL)
        {
                return false;
        }
        if (strncmp(Image->uri, "data:", 5) == 0)
        {
                const C8* Comma = strchr(Image->uri, ',');

                if (Comma == NULL || Comma - Image->uri < 7 || strncmp(Comma - 7, ";base64", 7) != 0)
                {
                        return false; // a non-base64 data URI has no decoder here
                }
                memset(&Options, 0, sizeof(Options));
                Options.memory.alloc_func = GltfCgltfAlloc;
                Options.memory.free_func = GltfCgltfFree;
                Options.memory.user_data = GlobalGltf.Gp;
                {
                        ISize DecodedSize = GltfBase64DecodedSize(Comma + 1);
                        void* Decoded = NULL;

                        if (DecodedSize <= 0 || cgltf_load_buffer_base64(&Options, (cgltf_size)DecodedSize, Comma + 1, &Decoded) != cgltf_result_success)
                        {
                                return false;
                        }
                        Source->Data = (const U8*)Decoded;
                        Source->Size = DecodedSize;
                }
                Source->Owned = true;
                return true;
        }
        {
                C8 Uri[GLTF_PATH_CHARS];
                C8 Dir[GLTF_PATH_CHARS];
                C8 Path[GLTF_PATH_CHARS];
                STR FileName;

                Utils_CopyString(Uri, Image->uri, (ISize)sizeof(Uri));
                cgltf_decode_uri(Uri); // percent decoding in place
                // the image sits next to the .gltf: the file's directory (a
                // bare file name resolves against the working directory)
                FileName = FileSystem_PathFileName(Request->Path);
                if (FileName != NULL && FileName != Request->Path)
                {
                        ISize DirLength = (ISize)(FileName - Request->Path) - 1; // drop the separator

                        if (DirLength <= 0 || DirLength >= (ISize)sizeof(Dir))
                        {
                                return false;
                        }
                        memcpy(Dir, Request->Path, (USize)DirLength);
                        Dir[DirLength] = '\0';
                }
                else
                {
                        Dir[0] = '\0';
                }
                if (FileSystem_PathJoin(Path, (ISize)sizeof(Path), Dir, Uri) == (ISize)-1)
                {
                        return false;
                }
                if (!FileSystem_ReadFile(GlobalGltf.Gp, Path, &Source->Size, (void**)&Source->Data, MemoryTagAssets))
                {
                        Source->Data = NULL;
                        return false;
                }
                Source->Owned = true;
                return true;
        }
}

/* Flat normals of a primitive that shipped none (the glTF spec's fallback):
 * accumulate the triangle face normals per vertex, then normalize. */
static void GltfComputeFlatNormals(GltfPrimitive* Primitive)
{
        F32* Normals = (F32*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Primitive->VertexCount * 3 * sizeof(F32), MemoryTagAssets);
        U32 I;

        if (Normals == NULL)
        {
                return; // stays zeroed: the degenerate normals render, just wrong
        }
        memset(Normals, 0, (USize)Primitive->VertexCount * 3 * sizeof(F32));
        for (I = 0; I + 2 < Primitive->IndexCount; I += 3)
        {
                U32 A = Primitive->Indices[I];
                U32 B = Primitive->Indices[I + 1];
                U32 C = Primitive->Indices[I + 2];
                const F32* Pa = Primitive->Vertices[A].Position;
                const F32* Pb = Primitive->Vertices[B].Position;
                const F32* Pc = Primitive->Vertices[C].Position;
                F32 U[3];
                F32 V[3];
                F32 N[3];
                U32 K;

                for (K = 0; K < 3; ++K)
                {
                        U[K] = Pb[K] - Pa[K];
                        V[K] = Pc[K] - Pa[K];
                }
                N[0] = U[1] * V[2] - U[2] * V[1];
                N[1] = U[2] * V[0] - U[0] * V[2];
                N[2] = U[0] * V[1] - U[1] * V[0];
                for (K = 0; K < 3; ++K)
                {
                        Normals[A * 3 + K] += N[K];
                        Normals[B * 3 + K] += N[K];
                        Normals[C * 3 + K] += N[K];
                }
        }
        for (I = 0; I < Primitive->VertexCount; ++I)
        {
                F32 X = Normals[I * 3 + 0];
                F32 Y = Normals[I * 3 + 1];
                F32 Z = Normals[I * 3 + 2];
                F32 Length = X * X + Y * Y + Z * Z;

                if (Length > 0.0f)
                {
                        F32 Inv = 1.0f / sqrtf(Length);

                        Primitive->Vertices[I].Normal[0] = X * Inv;
                        Primitive->Vertices[I].Normal[1] = Y * Inv;
                        Primitive->Vertices[I].Normal[2] = Z * Inv;
                }
                else
                {
                        Primitive->Vertices[I].Normal[0] = 0.0f;
                        Primitive->Vertices[I].Normal[1] = 1.0f;
                        Primitive->Vertices[I].Normal[2] = 0.0f;
                }
        }
        MemoryGp_Free(GlobalGltf.Gp, Normals);
}

/* Decode one primitive into the request's primitive array (triangles, the
 * renderer's vertex layout, generated or read indices). Returns false when
 * the primitive is skipped (counted by the caller). */
static Bool GltfDecodePrimitive(GltfRequest* Request, const cgltf_primitive* Source, const char* NodeName, const F32 Transform[16], const cgltf_material* Material)
{
        const cgltf_accessor* Position = NULL;
        const cgltf_accessor* Normal = NULL;
        const cgltf_accessor* TexCoord = NULL;
        cgltf_size A;
        U32 I;
        GltfPrimitive* Primitive;

        if (Source->type != cgltf_primitive_type_triangles
                || Source->has_draco_mesh_compression // the Draco codec is not vendored
                || Source->attributes_count == 0)
        {
                return false;
        }
        for (A = 0; A < Source->attributes_count; ++A)
        {
                const cgltf_attribute* Attribute = &Source->attributes[A];

                if (Attribute->data == NULL)
                {
                        continue;
                }
                if (Attribute->type == cgltf_attribute_type_position)
                {
                        Position = Attribute->data;
                }
                else if (Attribute->type == cgltf_attribute_type_normal)
                {
                        Normal = Attribute->data;
                }
                else if (Attribute->type == cgltf_attribute_type_texcoord && Attribute->index == 0)
                {
                        TexCoord = Attribute->data;
                }
        }
        if (Position == NULL || Position->count == 0 || Position->count > 0x40000000u)
        {
                return false;
        }
        if (Normal != NULL && Normal->count != Position->count)
        {
                return false; // mismatched attributes: bad data, not a partial load
        }
        if (TexCoord != NULL && TexCoord->count != Position->count)
        {
                return false;
        }
        Primitive = &Request->Primitives[Request->PrimitiveCount];
        memset(Primitive, 0, sizeof(*Primitive));
        Primitive->VertexCount = (U32)Position->count;
        Primitive->Vertices = (RendererVertex*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Primitive->VertexCount * sizeof(RendererVertex), MemoryTagAssets);
        if (Primitive->Vertices == NULL)
        {
                return false;
        }
        Utils_CopyString(Primitive->NodeName, NodeName != NULL ? NodeName : "", (ISize)sizeof(Primitive->NodeName));
        Primitive->NodeNameHash = Hash_String64(NodeName);
        memcpy(Primitive->Transform, Transform, sizeof(F32) * 16);
        Primitive->Material = Material;

        // positions (required), normals and texture coordinates (optional)
        {
                F32* Scratch = (F32*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Primitive->VertexCount * 3 * sizeof(F32), MemoryTagAssets);

                if (Scratch == NULL)
                {
                        MemoryGp_Free(GlobalGltf.Gp, Primitive->Vertices);
                        Primitive->Vertices = NULL;
                        return false;
                }
                cgltf_accessor_unpack_floats(Position, Scratch, (cgltf_size)Primitive->VertexCount * 3);
                for (I = 0; I < Primitive->VertexCount; ++I)
                {
                        Primitive->Vertices[I].Position[0] = Scratch[I * 3 + 0];
                        Primitive->Vertices[I].Position[1] = Scratch[I * 3 + 1];
                        Primitive->Vertices[I].Position[2] = Scratch[I * 3 + 2];
                }
                if (Normal != NULL)
                {
                        cgltf_accessor_unpack_floats(Normal, Scratch, (cgltf_size)Primitive->VertexCount * 3);
                        for (I = 0; I < Primitive->VertexCount; ++I)
                        {
                                Primitive->Vertices[I].Normal[0] = Scratch[I * 3 + 0];
                                Primitive->Vertices[I].Normal[1] = Scratch[I * 3 + 1];
                                Primitive->Vertices[I].Normal[2] = Scratch[I * 3 + 2];
                        }
                }
                if (TexCoord != NULL)
                {
                        cgltf_accessor_unpack_floats(TexCoord, Scratch, (cgltf_size)Primitive->VertexCount * 2);
                        for (I = 0; I < Primitive->VertexCount; ++I)
                        {
                                Primitive->Vertices[I].Uv[0] = Scratch[I * 2 + 0];
                                Primitive->Vertices[I].Uv[1] = Scratch[I * 2 + 1];
                        }
                }
                MemoryGp_Free(GlobalGltf.Gp, Scratch);
        }

        // indices: the accessor's, or a generated sequential buffer
        if (Source->indices != NULL && Source->indices->count > 0 && Source->indices->count <= 0xFFFFFFFFu)
        {
                Primitive->IndexCount = (U32)Source->indices->count;
                Primitive->Indices = (U32*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Primitive->IndexCount * sizeof(U32), MemoryTagAssets);
                if (Primitive->Indices == NULL)
                {
                        MemoryGp_Free(GlobalGltf.Gp, Primitive->Vertices);
                        Primitive->Vertices = NULL;
                        return false;
                }
                cgltf_accessor_unpack_indices(Source->indices, Primitive->Indices, 4, (cgltf_size)Primitive->IndexCount);
                for (I = 0; I < Primitive->IndexCount; ++I)
                {
                        if (Primitive->Indices[I] >= Primitive->VertexCount)
                        {
                                MemoryGp_Free(GlobalGltf.Gp, Primitive->Indices); // an index out of range is bad data
                                MemoryGp_Free(GlobalGltf.Gp, Primitive->Vertices);
                                Primitive->Indices = NULL;
                                Primitive->Vertices = NULL;
                                return false;
                        }
                }
        }
        else
        {
                Primitive->IndexCount = Primitive->VertexCount;
                Primitive->Indices = (U32*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Primitive->IndexCount * sizeof(U32), MemoryTagAssets);
                if (Primitive->Indices == NULL)
                {
                        MemoryGp_Free(GlobalGltf.Gp, Primitive->Vertices);
                        Primitive->Vertices = NULL;
                        return false;
                }
                for (I = 0; I < Primitive->IndexCount; ++I)
                {
                        Primitive->Indices[I] = I;
                }
        }
        if (Normal == NULL)
        {
                GltfComputeFlatNormals(Primitive); // the glTF spec's flat normal fallback
        }
        return true;
}

/* Walk the node tree, decoding every mesh primitive with its world
 * transform. */
static void GltfWalkNode(GltfRequest* Request, const cgltf_node* Node, cgltf_size* CapacityLeft)
{
        cgltf_size P;

        if (Node == NULL || *CapacityLeft == 0)
        {
                return;
        }
        if (Node->mesh != NULL)
        {
                cgltf_float World[16];
                U32 Skipped = 0;

                cgltf_node_transform_world(Node, World);
                for (P = 0; P < Node->mesh->primitives_count; ++P)
                {
                        if (GltfDecodePrimitive(Request, &Node->mesh->primitives[P], Node->name, World, Node->mesh->primitives[P].material))
                        {
                                ++Request->PrimitiveCount;
                                --*CapacityLeft;
                        }
                        else
                        {
                                ++Skipped;
                        }
                }
                Request->SkippedPrimitiveCount += Skipped;
        }
        for (P = 0; P < Node->children_count; ++P)
        {
                GltfWalkNode(Request, Node->children[P], CapacityLeft);
        }
}

/* Count the mesh primitives under a node (the decode pass allocates exactly). */
static cgltf_size GltfCountPrimitives(const cgltf_node* Node)
{
        cgltf_size Count = 0;
        cgltf_size I;

        if (Node == NULL)
        {
                return 0;
        }
        if (Node->mesh != NULL)
        {
                Count += Node->mesh->primitives_count;
        }
        for (I = 0; I < Node->children_count; ++I)
        {
                Count += GltfCountPrimitives(Node->children[I]);
        }
        return Count;
}

/* Read the file, parse it, load the buffers, read the image sources and
 * decode the geometry. Runs on a worker (async) or the main thread (sync).
 * Sets Request->Failed on any error. */
static Bool GltfParseStage(GltfRequest* Request)
{
        cgltf_options Options;
        const cgltf_scene* Scene = NULL;
        cgltf_size PrimitiveCapacity = 0;
        cgltf_size I;

        if (!FileSystem_ReadFile(GlobalGltf.Gp, Request->Path, &Request->FileSize, &Request->FileBytes, MemoryTagAssets)
                || Request->FileBytes == NULL || Request->FileSize <= 0)
        {
                Request->Failed = true;
                return false;
        }
        memset(&Options, 0, sizeof(Options));
        Options.memory.alloc_func = GltfCgltfAlloc;
        Options.memory.free_func = GltfCgltfFree;
        Options.memory.user_data = GlobalGltf.Gp;
        Options.file.read = GltfCgltfFileRead;
        Options.file.release = GltfCgltfFileRelease;
        Options.file.user_data = NULL;
        if (cgltf_parse(&Options, Request->FileBytes, (cgltf_size)Request->FileSize, &Request->Data) != cgltf_result_success)
        {
                Request->Failed = true;
                return false;
        }
        if (cgltf_load_buffers(&Options, Request->Data, Request->Path) != cgltf_result_success)
        {
                Request->Failed = true;
                return false;
        }

        // the scene: the file's default, or the requested index
        if (Request->SceneIndex != GLTF_SCENE_DEFAULT && Request->SceneIndex < Request->Data->scenes_count)
        {
                Scene = &Request->Data->scenes[Request->SceneIndex];
        }
        else if (Request->Data->scene != NULL)
        {
                Scene = Request->Data->scene;
        }
        else if (Request->Data->scenes_count > 0)
        {
                Scene = &Request->Data->scenes[0];
        }
        if (Scene == NULL)
        {
                Request->Failed = true; // a glTF without any scene loads nothing
                return false;
        }

        // the image sources (buffer view slices, sibling files, data URIs)
        Request->ImageCount = (U32)Request->Data->images_count;
        if (Request->ImageCount > 0)
        {
                Request->ImageSources = (GltfImageSource*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Request->ImageCount * sizeof(GltfImageSource), MemoryTagAssets);
                Request->ImagePixels = (TexturePixels*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Request->ImageCount * sizeof(TexturePixels), MemoryTagAssets);
                if (Request->ImageSources == NULL || Request->ImagePixels == NULL)
                {
                        Request->Failed = true;
                        return false;
                }
                memset(Request->ImagePixels, 0, (USize)Request->ImageCount * sizeof(TexturePixels));
                for (I = 0; I < Request->Data->images_count; ++I)
                {
                        // a failed source keeps an empty slot: that texture is
                        // skipped, the material falls back to its factors
                        GltfReadImageSource(Request, I, &Request->ImageSources[I]);
                }
        }

        // the geometry
        for (I = 0; I < Scene->nodes_count; ++I)
        {
                PrimitiveCapacity += GltfCountPrimitives(Scene->nodes[I]);
        }
        if (PrimitiveCapacity > 0)
        {
                Request->Primitives = (GltfPrimitive*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)PrimitiveCapacity * sizeof(GltfPrimitive), MemoryTagAssets);
                if (Request->Primitives == NULL)
                {
                        Request->Failed = true;
                        return false;
                }
        }
        for (I = 0; I < Scene->nodes_count; ++I)
        {
                GltfWalkNode(Request, Scene->nodes[I], &PrimitiveCapacity);
        }
        return !Request->Failed;
}

// The jobs plumbing of the asynchronous load

/* The parallel-for entry: decode a chunk of the file's images. */
static void GltfWorkerDecodeImages(void* UserData, U64 Index, U64 Count)
{
        GltfRequest* Request = (GltfRequest*)UserData;
        U64 I;

        for (I = Index; I < Index + Count && I < Request->ImageCount; ++I)
        {
                if (Request->ImageSources[I].Data != NULL)
                {
                        Textures_Decode(Request->ImageSources[I].Data, Request->ImageSources[I].Size, &Request->ImagePixels[I]);
                        // a failed decode leaves the slot zeroed: the texture is
                        // skipped, the material falls back to its factors
                }
        }
}

/* The assembly completion: runs on the main thread through
 * Jobs_RunCompletions. */
static void GltfAssemblyComplete(void* UserData)
{
        GltfRequest* Request = (GltfRequest*)UserData;

        GltfAssembleRequest(Request);
}

/* A no-op entry: the trampoline exists only to carry the assembly
 * completion to the main thread when the parallel-for path cannot run (no
 * images, or the wave could not be submitted). */
static void GltfAssemblyTrampoline(void* UserData)
{
        UTILS_UNUSED(UserData);
}

/* Queue the assembly completion onto the main thread. A failed submit gives
 * the request up: its callback never fires and the request is freed. */
static void GltfQueueAssembly(GltfRequest* Request)
{
        JobsSubmit Job;

        memset(&Job, 0, sizeof(Job));
        Job.Entry = GltfAssemblyTrampoline;
        Job.UserData = Request;
        Job.Complete = GltfAssemblyComplete;
        if (!Jobs_Submit(&Job))
        {
                // the jobs module is gone: nothing can reach the main thread,
                // the request dies here without its callback
                GltfUnregisterRequest(Request);
                GltfFreeRequest(Request);
        }
}

/* The first worker entry: parse and decode, then fan the image decodes out
 * over the pool (or queue the assembly directly when there is nothing to
 * parallelize). Never blocks: the assembly lands through a completion. */
static void GltfWorkerParse(void* UserData)
{
        GltfRequest* Request = (GltfRequest*)UserData;

        GltfParseStage(Request);
        if (Request->Failed || Request->ImageCount == 0)
        {
                GltfQueueAssembly(Request);
                return;
        }
        {
                JobsParallelFor For;

                memset(&For, 0, sizeof(For));
                For.Entry = GltfWorkerDecodeImages;
                For.UserData = Request;
                For.Complete = GltfAssemblyComplete;
                For.Count = Request->ImageCount;
                For.ChunkSize = 0; // the helper derives it from the worker count
                if (!Jobs_ParallelFor(&For))
                {
                        // the wave could not start: the trampoline job carries
                        // the assembly (a broken jobs module drops it)
                        GltfQueueAssembly(Request);
                }
        }
}

// Assembly (main thread only)

/* The sampler shape of a glTF texture (the exporter defaults: linear
 * filtering, repeat wrap). */
static void GltfFillSampler(const cgltf_texture* Texture, TextureSampler* Out)
{
        memset(Out, 0, sizeof(*Out));
        if (Texture != NULL && Texture->sampler != NULL)
        {
                Out->NearestFilter = Texture->sampler->mag_filter == 9728; // glTF NEAREST
                Out->AddressModeU = Texture->sampler->wrap_s == 33071 ? RendererTextureAddressClampToEdge
                        : Texture->sampler->wrap_s == 33648 ? RendererTextureAddressMirroredRepeat : RendererTextureAddressRepeat;
                Out->AddressModeV = Texture->sampler->wrap_t == 33071 ? RendererTextureAddressClampToEdge
                        : Texture->sampler->wrap_t == 33648 ? RendererTextureAddressMirroredRepeat : RendererTextureAddressRepeat;
        }
}

/* Create (or share) the texture of one material texture view. The image
 * decodes to nothing (a failed source or decode) or the slot is absent:
 * TEXTURE_INVALID, the material falls back to its factors. */
static TextureHandle GltfTextureForView(GltfRequest* Request, const cgltf_texture_view* View, Bool Srgb, TextureHandle* SceneTextures, U32* SceneTextureCount)
{
        cgltf_size ImageIndex;
        TextureParams Params;
        TextureHandle Texture;

        if (View == NULL || View->texture == NULL || View->texture->image == NULL)
        {
                return TEXTURE_INVALID;
        }
        ImageIndex = cgltf_image_index(Request->Data, View->texture->image);
        if (ImageIndex >= Request->ImageCount || Request->ImagePixels[ImageIndex].Data == NULL)
        {
                return TEXTURE_INVALID;
        }
        memset(&Params, 0, sizeof(Params));
        Params.Pixels = Request->ImagePixels[ImageIndex];
        Params.Srgb = Srgb;
        Params.Mipmaps = Request->Mipmaps;
        GltfFillSampler(View->texture, &Params.Sampler);
        Params.Name = Request->Data->images[ImageIndex].name;
        Texture = Textures_Create(&Params);
        if (Texture != TEXTURE_INVALID)
        {
                SceneTextures[*SceneTextureCount] = Texture;
                ++*SceneTextureCount;
        }
        return Texture;
}

/* The material record of one glTF material: the Blender Principled mapping
 * of Materials.h. A NULL material maps to the sensible neutral record. */
static MaterialHandle GltfMaterialForPrimitive(GltfRequest* Request, const cgltf_material* Material, TextureHandle* SceneTextures, U32* SceneTextureCount)
{
        MaterialParams Params;

        memset(&Params, 0, sizeof(Params));
        Params.BaseColor[0] = 1.0f;
        Params.BaseColor[1] = 1.0f;
        Params.BaseColor[2] = 1.0f;
        Params.BaseColor[3] = 1.0f;
        Params.Roughness = 1.0f;
        Params.NormalScale = 1.0f;
        Params.EmissiveStrength = 1.0f;
        if (Material != NULL)
        {
                Params.Name = Material->name;
                if (Material->has_pbr_specular_glossiness)
                {
                        // the legacy extension, approximated: metallic 0,
                        // roughness 1 - glossiness (Blender exports
                        // metallic-roughness, this is foreign content)
                        Params.BaseColor[0] = Material->pbr_specular_glossiness.diffuse_factor[0];
                        Params.BaseColor[1] = Material->pbr_specular_glossiness.diffuse_factor[1];
                        Params.BaseColor[2] = Material->pbr_specular_glossiness.diffuse_factor[2];
                        Params.BaseColor[3] = Material->pbr_specular_glossiness.diffuse_factor[3];
                        Params.Roughness = 1.0f - Material->pbr_specular_glossiness.glossiness_factor;
                        if (Params.Roughness < 0.0f)
                        {
                                Params.Roughness = 0.0f;
                        }
                }
                else
                {
                        Params.BaseColor[0] = Material->pbr_metallic_roughness.base_color_factor[0];
                        Params.BaseColor[1] = Material->pbr_metallic_roughness.base_color_factor[1];
                        Params.BaseColor[2] = Material->pbr_metallic_roughness.base_color_factor[2];
                        Params.BaseColor[3] = Material->pbr_metallic_roughness.base_color_factor[3];
                        Params.Metallic = Material->pbr_metallic_roughness.metallic_factor;
                        Params.Roughness = Material->pbr_metallic_roughness.roughness_factor;
                }
                Params.Emissive[0] = Material->emissive_factor[0];
                Params.Emissive[1] = Material->emissive_factor[1];
                Params.Emissive[2] = Material->emissive_factor[2];
                if (Material->has_emissive_strength)
                {
                        Params.EmissiveStrength = Material->emissive_strength.emissive_strength;
                }
                Params.NormalScale = Material->normal_texture.scale != 0.0f ? Material->normal_texture.scale : 1.0f;
                Params.AlphaMode = Material->alpha_mode == cgltf_alpha_mode_mask ? MaterialAlphaModeMask
                        : Material->alpha_mode == cgltf_alpha_mode_blend ? MaterialAlphaModeBlend : MaterialAlphaModeOpaque;
                Params.AlphaCutoff = Material->alpha_cutoff;
                Params.DoubleSided = Material->double_sided != 0;
                Params.BaseColorTexture = GltfTextureForView(Request, &Material->pbr_metallic_roughness.base_color_texture, true, SceneTextures, SceneTextureCount);
                Params.MetallicRoughnessTexture = GltfTextureForView(Request, &Material->pbr_metallic_roughness.metallic_roughness_texture, false, SceneTextures, SceneTextureCount);
                Params.NormalTexture = GltfTextureForView(Request, &Material->normal_texture, false, SceneTextures, SceneTextureCount);
                Params.EmissiveTexture = GltfTextureForView(Request, &Material->emissive_texture, true, SceneTextures, SceneTextureCount);
        }
        return Materials_Create(&Params);
}

/* Create the scene from a parsed and decoded request (main thread), free the
* request and fire the caller's completion. Returns the handle the caller's
* completion sees. */
static GltfSceneHandle GltfAssembleRequest(GltfRequest* Request)
{
        GltfSceneRecord* Scene = NULL;
        GltfSceneHandle Handle = GLTF_SCENE_INVALID;
        GltfCompleteFn Complete = Request->Complete;
        void* UserData = Request->UserData;
        U32 TextureCapacity = 0;
        U32 MaterialCapacity = 0;
        U32 I;

        if (!Request->Failed && Renderer_IsInitialized() && Textures_IsInitialized() && Materials_IsInitialized())
        {
                Scene = (GltfSceneRecord*)HandlePool_Acquire(GlobalGltf.Scenes, &Handle);
        }
        if (Scene != NULL)
        {
                memset(Scene, 0, sizeof(*Scene));
                TextureCapacity = Request->PrimitiveCount * 4; // the four slots of a material, at most
                MaterialCapacity = Request->PrimitiveCount;
                // every array allocates only when it has entries: the memory
                // module refuses zero sizes and an empty scene stays empty
                if (TextureCapacity > 0)
                {
                        Scene->Textures = (TextureHandle*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)TextureCapacity * sizeof(TextureHandle), MemoryTagAssets);
                }
                if (MaterialCapacity > 0)
                {
                        Scene->Materials = (MaterialHandle*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)MaterialCapacity * sizeof(MaterialHandle), MemoryTagAssets);
                }
                if (Request->PrimitiveCount > 0)
                {
                        Scene->Meshes = (RendererMeshHandle*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Request->PrimitiveCount * sizeof(RendererMeshHandle), MemoryTagAssets);
                        Scene->Instances = (GltfMeshInstance*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Request->PrimitiveCount * sizeof(GltfMeshInstance), MemoryTagAssets);
                }
                if ((TextureCapacity > 0 && Scene->Textures == NULL)
                        || (MaterialCapacity > 0 && Scene->Materials == NULL)
                        || (Request->PrimitiveCount > 0 && (Scene->Meshes == NULL || Scene->Instances == NULL)))
                {
                        MemoryGp_Free(GlobalGltf.Gp, Scene->Textures);
                        MemoryGp_Free(GlobalGltf.Gp, Scene->Materials);
                        MemoryGp_Free(GlobalGltf.Gp, Scene->Meshes);
                        MemoryGp_Free(GlobalGltf.Gp, Scene->Instances);
                        HandlePool_Release(GlobalGltf.Scenes, Handle);
                        Scene = NULL;
                        Handle = GLTF_SCENE_INVALID;
                }
                else
                {
                        // register the scene before it owns anything (a released
                        // slot of the live array is reused; an unregistered scene
                        // would be unreachable at shutdown, so it dies now)
                        GltfSceneHandle* Live = (GltfSceneHandle*)ContainerArray_GetBuffer(GlobalGltf.LiveScenes);
                        U32 LiveCount = ContainerArray_GetCount(GlobalGltf.LiveScenes);
                        U32 Slot;
                        Bool Placed = false;

                        for (Slot = 0; Slot < LiveCount; ++Slot)
                        {
                                if (Live[Slot] == GLTF_SCENE_INVALID)
                                {
                                        Live[Slot] = Handle;
                                        Placed = true;
                                        break;
                                }
                        }
                        if (!Placed)
                        {
                                Placed = ContainerArray_Push(GlobalGltf.LiveScenes, &Handle) != NULL;
                        }
                        if (Placed)
                        {
                                ++GlobalGltf.SceneCount;
                        }
                        else
                        {
                                MemoryGp_Free(GlobalGltf.Gp, Scene->Textures);
                                MemoryGp_Free(GlobalGltf.Gp, Scene->Materials);
                                MemoryGp_Free(GlobalGltf.Gp, Scene->Meshes);
                                MemoryGp_Free(GlobalGltf.Gp, Scene->Instances);
                                HandlePool_Release(GlobalGltf.Scenes, Handle);
                                Scene = NULL;
                                Handle = GLTF_SCENE_INVALID;
                        }
                }
        }
        if (Scene != NULL)
        {
                for (I = 0; I < Request->PrimitiveCount; ++I)
                {
                        const GltfPrimitive* Primitive = &Request->Primitives[I];
                        MaterialHandle Material = GltfMaterialForPrimitive(Request, Primitive->Material, Scene->Textures, &Scene->TextureCount);
                        RendererMeshParams MeshParams;
                        RendererMeshHandle Mesh;

                        if (Material == MATERIAL_INVALID)
                        {
                                ++Request->SkippedPrimitiveCount;
                                continue;
                        }
                        Scene->Materials[Scene->MaterialCount] = Material;
                        ++Scene->MaterialCount;
                        memset(&MeshParams, 0, sizeof(MeshParams));
                        MeshParams.Vertices = Primitive->Vertices;
                        MeshParams.VertexCount = Primitive->VertexCount;
                        MeshParams.Indices = Primitive->Indices;
                        MeshParams.IndexCount = Primitive->IndexCount;
                        {
                                const MaterialParams* Record = Materials_Get(Material);

                                MeshParams.BaseColor[0] = Record->BaseColor[0];
                                MeshParams.BaseColor[1] = Record->BaseColor[1];
                                MeshParams.BaseColor[2] = Record->BaseColor[2];
                                MeshParams.Roughness = Record->Roughness;
                                MeshParams.Metallic = Record->Metallic;
                                MeshParams.NormalScale = Record->NormalScale;
                                MeshParams.DoubleSided = Record->DoubleSided;
                                MeshParams.BaseColorTexture = Textures_GetRendererTexture(Record->BaseColorTexture);
                                MeshParams.NormalTexture = Textures_GetRendererTexture(Record->NormalTexture);
                                MeshParams.MetallicRoughnessTexture = Textures_GetRendererTexture(Record->MetallicRoughnessTexture);
                                if (Record->AlphaMode == MaterialAlphaModeMask) // the cutout path: Blender's Alpha Clip / Alpha Hashed
                                {
                                        MeshParams.Flags = ShaderFlagAlphaTest;
                                        MeshParams.Alpha = Record->BaseColor[3] > 0.0f ? Record->BaseColor[3] : 1.0f;
                                        MeshParams.AlphaCutoff = Record->AlphaCutoff;
                                }
                        }
                        Mesh = RendererMesh_Create(&MeshParams);
                        if (Mesh == RENDERER_MESH_INVALID)
                        {
                                ++Request->SkippedPrimitiveCount;
                                continue;
                        }
                        Scene->Meshes[Scene->MeshCount] = Mesh;
                        ++Scene->MeshCount;
                        Utils_CopyString(Scene->Instances[Scene->InstanceCount].Name, Primitive->NodeName, (ISize)sizeof(Scene->Instances[Scene->InstanceCount].Name));
                        Scene->Instances[Scene->InstanceCount].NameHash = Primitive->NodeNameHash;
                        Scene->Instances[Scene->InstanceCount].Mesh = Mesh;
                        Scene->Instances[Scene->InstanceCount].Material = Material;
                        memcpy(Scene->Instances[Scene->InstanceCount].Transform, Primitive->Transform, sizeof(F32) * 16);
                        ++Scene->InstanceCount;
                        Scene->Stats.VertexCount += Primitive->VertexCount;
                        Scene->Stats.IndexCount += Primitive->IndexCount;
                }
                Scene->Stats.MeshInstanceCount = Scene->InstanceCount;
                Scene->Stats.TextureCount = Scene->TextureCount;
                Scene->Stats.MaterialCount = Scene->MaterialCount;
                Scene->Stats.SkippedPrimitiveCount = Request->SkippedPrimitiveCount;
        }
        GltfUnregisterRequest(Request);
        GltfFreeRequest(Request);
        if (Complete != NULL)
        {
                Complete(Handle, UserData);
        }
        return Handle;
}

// Loading

/* Allocate and register a request from the load params (NULL when the
 * registry cannot take it). */
static GltfRequest* GltfNewRequest(const GltfLoadParams* Params)
{
        GltfRequest* Request = (GltfRequest*)MemoryGp_Alloc(GlobalGltf.Gp, sizeof(GltfRequest), MemoryTagAssets);

        if (Request == NULL)
        {
                return NULL;
        }
        memset(Request, 0, sizeof(*Request));
        Utils_CopyString(Request->Path, Params->Path, (ISize)sizeof(Request->Path));
        Request->SceneIndex = Params->SceneIndex;
        Request->Mipmaps = Params->Mipmaps;
        Request->Complete = Params->Complete;
        Request->UserData = Params->UserData;
        if (!GltfRegisterRequest(Request))
        {
                MemoryGp_Free(GlobalGltf.Gp, Request);
                return NULL;
        }
        return Request;
}

GltfSceneHandle Gltf_Load(const GltfLoadParams* Params)
{
        GltfRequest* Request;
        U32 I;

        if (!GlobalGltf.Initialized || Params == NULL || Params->Path == NULL || Params->Path[0] == '\0')
        {
                return GLTF_SCENE_INVALID;
        }
        Request = GltfNewRequest(Params);
        if (Request == NULL)
        {
                return GLTF_SCENE_INVALID;
        }
        GltfParseStage(Request);
        for (I = 0; I < Request->ImageCount; ++I) // the synchronous path decodes inline
        {
                if (Request->ImageSources[I].Data != NULL)
                {
                        Textures_Decode(Request->ImageSources[I].Data, Request->ImageSources[I].Size, &Request->ImagePixels[I]);
                }
        }
        return GltfAssembleRequest(Request);
}

Bool Gltf_LoadAsync(const GltfLoadParams* Params)
{
        GltfRequest* Request;
        JobsSubmit Job;

        if (!GlobalGltf.Initialized || Params == NULL || Params->Path == NULL || Params->Path[0] == '\0'
                || !Jobs_IsInitialized() || !FileSystem_IsInitialized())
        {
                return false;
        }
        Request = GltfNewRequest(Params);
        if (Request == NULL)
        {
                return false;
        }
        memset(&Job, 0, sizeof(Job));
        Job.Entry = GltfWorkerParse;
        Job.UserData = Request;
        if (!Jobs_Submit(&Job))
        {
                GltfUnregisterRequest(Request);
                GltfFreeRequest(Request);
                return false;
        }
        return true;
}

// Scenes

void GltfScene_Destroy(GltfSceneHandle Scene)
{
        GltfSceneRecord* Record;
        GltfSceneHandle* Live;
        U32 Count;
        U32 I;

        if (Scene == GLTF_SCENE_INVALID)
        {
                return;
        }
        Record = (GltfSceneRecord*)HandlePool_Resolve(GlobalGltf.Scenes, Scene);
        if (Record == NULL)
        {
                return; // stale or already destroyed: ignored like every unknown handle
        }
        for (I = 0; I < Record->MeshCount; ++I)
        {
                RendererMesh_Destroy(Record->Meshes[I]); // deferred retire inside the renderer
        }
        for (I = 0; I < Record->TextureCount; ++I)
        {
                Textures_Release(Record->Textures[I]);
        }
        for (I = 0; I < Record->MaterialCount; ++I)
        {
                Materials_Release(Record->Materials[I]);
        }
        MemoryGp_Free(GlobalGltf.Gp, Record->Meshes);
        MemoryGp_Free(GlobalGltf.Gp, Record->Textures);
        MemoryGp_Free(GlobalGltf.Gp, Record->Materials);
        MemoryGp_Free(GlobalGltf.Gp, Record->Instances);
        Live = (GltfSceneHandle*)ContainerArray_GetBuffer(GlobalGltf.LiveScenes);
        Count = ContainerArray_GetCount(GlobalGltf.LiveScenes);
        for (I = 0; I < Count; ++I)
        {
                if (Live[I] == Scene)
                {
                        Live[I] = GLTF_SCENE_INVALID; // a tombstone the next assembly reuses
                        break;
                }
        }
        HandlePool_Release(GlobalGltf.Scenes, Scene);
        if (GlobalGltf.SceneCount > 0)
        {
                --GlobalGltf.SceneCount;
        }
}

const GltfMeshInstance* GltfScene_GetInstances(GltfSceneHandle Scene)
{
        GltfSceneRecord* Record = (GltfSceneRecord*)HandlePool_Resolve(GlobalGltf.Scenes, Scene);

        if (Record == NULL)
        {
                return NULL;
        }
        return Record->Instances;
}

U32 GltfScene_GetInstanceCount(GltfSceneHandle Scene)
{
        GltfSceneRecord* Record = (GltfSceneRecord*)HandlePool_Resolve(GlobalGltf.Scenes, Scene);

        if (Record == NULL)
        {
                return 0;
        }
        return Record->InstanceCount;
}

Bool GltfScene_FindByName(GltfSceneHandle Scene, STR Name, const GltfMeshInstance** Out)
{
        GltfSceneRecord* Record = (GltfSceneRecord*)HandlePool_Resolve(GlobalGltf.Scenes, Scene);
        U64 NameHash;
        U32 I;

        if (Record == NULL || Name == NULL)
        {
                return false;
        }
        NameHash = Hash_String64(Name);
        for (I = 0; I < Record->InstanceCount; ++I)
        {
                if (Record->Instances[I].NameHash == NameHash && strcmp(Record->Instances[I].Name, Name) == 0)
                {
                        if (Out != NULL)
                        {
                                *Out = &Record->Instances[I];
                        }
                        return true;
                }
        }
        return false;
}

void GltfScene_GetStats(GltfSceneHandle Scene, GltfSceneStats* Out)
{
        GltfSceneRecord* Record = (GltfSceneRecord*)HandlePool_Resolve(GlobalGltf.Scenes, Scene);

        if (Out == NULL)
        {
                return;
        }
        if (Record == NULL)
        {
                memset(Out, 0, sizeof(*Out));
                return;
        }
        *Out = Record->Stats;
}

void Gltf_GetStats(GltfStats* Out)
{
        if (Out == NULL)
        {
                return;
        }
        Out->SceneCount = GlobalGltf.Initialized ? GlobalGltf.SceneCount : 0;
        Out->PendingLoadCount = GlobalGltf.Initialized ? GlobalGltf.PendingCount : 0;
}


