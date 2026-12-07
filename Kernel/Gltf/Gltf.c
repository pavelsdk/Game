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
#include "../Utils/Math.h"
#include "../FileSystem/FileSystem.h"
#include "../Jobs/Jobs.h"

#include <string.h>
#include <math.h>

#define CGLTF_IMPLEMENTATION
#include "../ThirdParty/Cgltf/cgltf.h"

// Path buffer of a request (the .gltf path and the resolved image paths).
#define GLTF_PATH_CHARS 512

// The largest name copied into an instance (NUL included).
#define GLTF_NAME_CHARS 64

/* Images decode and upload in chained batches of this many: every decode
 * buffer is a large gp block of the next power of two (a 4096x4096 RGBA8
 * decode is exactly 64 MiB of pixels and takes a 128 MiB block), so the
 * buffers alive at once must stay bounded no matter how many images the
 * scene references. The last completion of a batch submits the next one. */
#define GLTF_IMAGE_BATCH 4

// One encoded image of the file: a slice of the parse tree's buffer memory
// (not owned) or bytes the loader read itself (owned).
typedef struct GltfImageSource
{
        const U8* Data;
        ISize Size;
        Bool Owned;
} GltfImageSource;

/* One (color space role, sampler shape) pair a material texture view uses on
 * an image: the upload creates the renderer texture of the pair once, every
 * view with the same pair shares the handle. */
typedef struct GltfImageCombo
{
        Bool Srgb;
        TextureSampler Sampler;
        TextureHandle Texture; // TEXTURE_INVALID until the upload ran (or when it failed)
} GltfImageCombo;

// One decoded mesh primitive with its node's world transform and material.
typedef struct GltfPrimitive
{
        RendererVertex* Vertices;
        U32 VertexCount;
        U32* Indices;
        U32 IndexCount;
        C8 NodeName[GLTF_NAME_CHARS];
        U64 NodeNameHash;
        C8 Logic[GLTF_LOGIC_CHARS];
        U64 LogicHash;
        C8 LogicScene[GLTF_LOGIC_SCENE_CHARS];
        F32 BoundsMin[3];
        F32 BoundsMax[3];
        F32 LocalBoundsMin[3]; // the local box of the raw vertices (the mesh's culling shape)
        F32 LocalBoundsMax[3];
        F32 Transform[16];
        const cgltf_material* Material;
} GltfPrimitive;

// One decode-and-upload job of the streaming image pipeline: the pair rides
// in the module gp because a job carries one UserData pointer.
typedef struct GltfRequest GltfRequest;

typedef struct GltfImageJob
{
        GltfRequest* Request;
        U32 Image;
} GltfImageJob;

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
        U32 ImageCount;
        U32 StreamPixels; // the per-image streaming share of the texture budget (0 without images)
        U64 StreamedTextureBytes; // estimated device bytes of the textures the uploads created
        TexturePixels* ImagePixels; // one per image, Data NULL until decoded (a failed decode stays NULL)
        GltfImageCombo** ImageCombos; // one array per image, NULL when no material references it
        U32* ImageComboCounts;
        U32 ReferencedImageCount; // images with at least one combo
        U32 SubmittedImages; // decode jobs queued by the batches (main thread only)
        U32 CompletedImages; // image completions that ran (main thread only)
        U32 NextImage; // the next image a batch submits
        Bool Abandoned; // a batch submit failed mid-load: the queued work winds down without the callback
        GltfPrimitive* Primitives;
        U32 PrimitiveCount;
        U32 SkippedPrimitiveCount;
        Bool HasCamera; // the first perspective camera node filled Camera
        RendererCamera Camera;
        Bool HasSun; // the first directional light filled the sun
        F32 SunDirection[3];
        F32 SunColor[3];
        RendererLight* Lights; // the point and spot lights, capped at RENDERER_MAX_LIGHTS
        U32 LightCount;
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
        Bool HasCamera;
        RendererCamera Camera;
        Bool HasSun;
        F32 SunDirection[3];
        F32 SunColor[3];
        RendererLight* Lights;
        U32 LightCount;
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
static Bool GltfScanCombos(GltfRequest* Request);
static void GltfQueueAssembly(GltfRequest* Request);
static void GltfFillSampler(const cgltf_texture* Texture, TextureSampler* Out);
static void GltfSubmitBatch(GltfRequest* Request);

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
        // a load holds the source image files, the parse tree and the decoded
        // geometry in the gp until its assembly ends (tens to hundreds of MiB
        // of a real Blender scene), so the arena dwarfs the gp's 64 MiB
        // default: the pages commit on use, the reservation is address space
        // only
        GpParams.LargeArenaSize = Params && Params->LargeArenaSize ? Params->LargeArenaSize : (ISize)1 << 30;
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
        if (Request->ImagePixels != NULL)
        {
                for (I = 0; I < Request->ImageCount; ++I)
                {
                        Textures_FreePixels(&Request->ImagePixels[I]);
                }
                MemoryGp_Free(GlobalGltf.Gp, Request->ImagePixels);
        }
        if (Request->ImageCombos != NULL)
        {
                // the combos hold the uploads' initial references: the scene
                // took its own (a retain per view) at the assembly
                for (I = 0; I < Request->ImageCount; ++I)
                {
                        U32 C;

                        if (Request->ImageCombos[I] == NULL)
                        {
                                continue;
                        }
                        for (C = 0; C < Request->ImageComboCounts[I]; ++C)
                        {
                                if (Request->ImageCombos[I][C].Texture != TEXTURE_INVALID)
                                {
                                        Textures_Release(Request->ImageCombos[I][C].Texture);
                                }
                        }
                        MemoryGp_Free(GlobalGltf.Gp, Request->ImageCombos[I]);
                }
                MemoryGp_Free(GlobalGltf.Gp, Request->ImageCombos);
        }
        if (Request->ImageComboCounts != NULL)
        {
                MemoryGp_Free(GlobalGltf.Gp, Request->ImageComboCounts);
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
        if (Request->Lights != NULL)
        {
                MemoryGp_Free(GlobalGltf.Gp, Request->Lights);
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

/* Copy the string value of Key from a node's extras JSON (where the Blender
 * exporter writes the custom properties) into Dst. Returns false when the key
 * or its string value is absent. */
static Bool GltfExtrasString(const cgltf_extras* Extras, STR Key, C8* Dst, ISize Capacity)
{
        const C8* Json;
        ISize KeyLength;
        ISize I;

        if (Extras == NULL || Extras->data == NULL || Key == NULL || Key[0] == '\0' || Dst == NULL || Capacity <= 0)
        {
                return false;
        }
        Json = Extras->data;
        KeyLength = (ISize)strlen(Key);
        for (I = 0; Json[I] != '\0'; ++I)
        {
                ISize J;

                if (Json[I] != '"' || strncmp(&Json[I + 1], Key, (USize)KeyLength) != 0 || Json[I + 1 + KeyLength] != '"')
                {
                        continue; // not this key
                }
                J = I + KeyLength + 2; // past the key's closing quote
                while (Json[J] == ' ' || Json[J] == '\t' || Json[J] == '\r' || Json[J] == '\n')
                {
                        ++J;
                }
                if (Json[J] != ':')
                {
                        continue; // a value string that happens to equal the key
                }
                ++J;
                while (Json[J] == ' ' || Json[J] == '\t' || Json[J] == '\r' || Json[J] == '\n')
                {
                        ++J;
                }
                if (Json[J] != '"')
                {
                        continue; // a non-string value: not what we look for
                }
                ++J;
                {
                        ISize Out = 0;

                        while (Json[J] != '\0' && Json[J] != '"')
                        {
                                C8 Ch = Json[J];

                                if (Ch == '\\' && Json[J + 1] != '\0')
                                {
                                        Ch = Json[J + 1]; // an escaped quote or backslash lands as its character, the rest as written
                                        ++J;
                                }
                                if (Out + 1 < Capacity)
                                {
                                        Dst[Out] = Ch;
                                        ++Out;
                                }
                                ++J;
                        }
                        if (Json[J] != '"')
                        {
                                continue; // an unterminated string: keep scanning
                        }
                        Dst[Out] = '\0';
                        return true;
                }
        }
        return false;
}

/* The logic tag of a node (see the header Notes): the extras "logic" custom
 * property wins, the "Logic_" / "Logic." name prefix follows. Returns false
 * when the node carries no logic. */
static Bool GltfNodeLogic(const cgltf_node* Node, C8* Dst, ISize Capacity)
{
        if (Node == NULL || Dst == NULL || Capacity <= 0)
        {
                return false;
        }
        if (GltfExtrasString(&Node->extras, "logic", Dst, Capacity))
        {
                return Dst[0] != '\0';
        }
        if (Node->name != NULL && (strncmp(Node->name, "Logic_", 6) == 0 || strncmp(Node->name, "Logic.", 6) == 0))
        {
                Utils_CopyString(Dst, Node->name + 6, Capacity);
                return Dst[0] != '\0';
        }
        return false;
}

/* The scale of a COLOR_0 accessor's values into 0..1: cgltf divides
 * normalized integer components already, but a file that leaves the flag off
 * (Blender always writes it) hands raw integers to the multiplier - the base
 * color would blow out to white. Divide those by the component maximum; a
 * float accessor needs no scaling either way. */
static F32 GltfColorScale(const cgltf_accessor* Color)
{
        if (Color->normalized)
        {
                return 1.0f;
        }
        switch (Color->component_type)
        {
                case cgltf_component_type_r_8u:
                        return 1.0f / 255.0f;
                case cgltf_component_type_r_16u:
                        return 1.0f / 65535.0f;
                case cgltf_component_type_r_8:
                        return 1.0f / 127.0f;
                case cgltf_component_type_r_16:
                        return 1.0f / 32767.0f;
                default:
                        return 1.0f;
        }
}

/* Decode one primitive into the request's primitive array (triangles, the
 * renderer's vertex layout, generated or read indices). Returns false when
 * the primitive is skipped (counted by the caller). */
static Bool GltfDecodePrimitive(GltfRequest* Request, const cgltf_primitive* Source, const cgltf_node* Node, const F32 Transform[16], const cgltf_material* Material)
{
        const cgltf_accessor* Position = NULL;
        const cgltf_accessor* Normal = NULL;
        const cgltf_accessor* TexCoord = NULL;
        const cgltf_accessor* Color = NULL;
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
                else if (Attribute->type == cgltf_attribute_type_color && Attribute->index == 0)
                {
                        Color = Attribute->data;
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
        // COLOR_0 (vec3 or vec4, any component format the accessor decodes);
        // anything else keeps the white default and renders untinted
        if (Color != NULL && (Color->count != Position->count
                || (Color->type != cgltf_type_vec3 && Color->type != cgltf_type_vec4)))
        {
                Color = NULL;
        }
        Primitive = &Request->Primitives[Request->PrimitiveCount];
        memset(Primitive, 0, sizeof(*Primitive));
        Primitive->VertexCount = (U32)Position->count;
        Primitive->Vertices = (RendererVertex*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Primitive->VertexCount * sizeof(RendererVertex), MemoryTagAssets);
        if (Primitive->Vertices == NULL)
        {
                return false;
        }
        Utils_CopyString(Primitive->NodeName, Node != NULL && Node->name != NULL ? Node->name : "", (ISize)sizeof(Primitive->NodeName));
        Primitive->NodeNameHash = Hash_String64(Node != NULL ? Node->name : NULL);
        if (GltfNodeLogic(Node, Primitive->Logic, (ISize)sizeof(Primitive->Logic)))
        {
                Primitive->LogicHash = Hash_String64(Primitive->Logic);
        }
        Primitive->LogicScene[0] = '\0';
        if (Node != NULL)
        {
                GltfExtrasString(&Node->extras, "scene", Primitive->LogicScene, (ISize)sizeof(Primitive->LogicScene));
        }
        memcpy(Primitive->Transform, Transform, sizeof(F32) * 16);
        Primitive->Material = Material;

        // positions (required), normals and texture coordinates (optional),
        // vertex colors (optional, the glTF COLOR_0 attribute Blender's
        // exporter writes for color attributes: the base color formula is
        // factor * texture * vertex color, so white means no effect)
        {
                F32* Scratch = (F32*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Primitive->VertexCount * 4 * sizeof(F32), MemoryTagAssets);

                if (Scratch == NULL)
                {
                        MemoryGp_Free(GlobalGltf.Gp, Primitive->Vertices);
                        Primitive->Vertices = NULL;
                        return false;
                }
                for (I = 0; I < Primitive->VertexCount; ++I)
                {
                        Primitive->Vertices[I].Color[0] = 1.0f;
                        Primitive->Vertices[I].Color[1] = 1.0f;
                        Primitive->Vertices[I].Color[2] = 1.0f;
                        Primitive->Vertices[I].Color[3] = 1.0f;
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
                if (Color != NULL)
                {
                        cgltf_size Components = cgltf_num_components(Color->type);
                        F32 Scale = GltfColorScale(Color);

                        cgltf_accessor_unpack_floats(Color, Scratch, (cgltf_size)Primitive->VertexCount * Components);
                        for (I = 0; I < Primitive->VertexCount; ++I)
                        {
                                Primitive->Vertices[I].Color[0] = Scratch[I * Components + 0] * Scale;
                                Primitive->Vertices[I].Color[1] = Scratch[I * Components + 1] * Scale;
                                Primitive->Vertices[I].Color[2] = Scratch[I * Components + 2] * Scale;
                                Primitive->Vertices[I].Color[3] = (Components > 3 ? Scratch[I * Components + 3] : 1.0f) * Scale;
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

        // the world bounds of the transformed vertices (the scene system's
        // picking shape) and the local bounds of the raw vertices (the
        // mesh's culling shape)
        {
                F32 WorldMin[3];
                F32 WorldMax[3];
                U32 K;

                for (K = 0; K < 3; ++K)
                {
                        WorldMin[K] = Primitive->Vertices[0].Position[K];
                        WorldMax[K] = Primitive->Vertices[0].Position[K];
                        Primitive->LocalBoundsMin[K] = Primitive->Vertices[0].Position[K];
                        Primitive->LocalBoundsMax[K] = Primitive->Vertices[0].Position[K];
                }
                for (I = 0; I < Primitive->VertexCount; ++I)
                {
                        F32 World[3];

                        MathTransformPoint(Transform, Primitive->Vertices[I].Position, World);
                        for (K = 0; K < 3; ++K)
                        {
                                if (Primitive->Vertices[I].Position[K] < Primitive->LocalBoundsMin[K])
                                {
                                        Primitive->LocalBoundsMin[K] = Primitive->Vertices[I].Position[K];
                                }
                                if (Primitive->Vertices[I].Position[K] > Primitive->LocalBoundsMax[K])
                                {
                                        Primitive->LocalBoundsMax[K] = Primitive->Vertices[I].Position[K];
                                }
                                if (World[K] < WorldMin[K])
                                {
                                        WorldMin[K] = World[K];
                                }
                                if (World[K] > WorldMax[K])
                                {
                                        WorldMax[K] = World[K];
                                }
                        }
                }
                memcpy(Primitive->BoundsMin, WorldMin, sizeof(WorldMin));
                memcpy(Primitive->BoundsMax, WorldMax, sizeof(WorldMax));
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
                        if (GltfDecodePrimitive(Request, &Node->mesh->primitives[P], Node, World, Node->mesh->primitives[P].material))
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

/* Walk the node tree collecting the scene camera and lights: the first
 * perspective camera node, the first directional light (the sun), and the
 * point and spot lights (capped at RENDERER_MAX_LIGHTS, dropped like the
 * renderer drops its own overflow). */
static void GltfScanNode(GltfRequest* Request, const cgltf_node* Node)
{
        cgltf_size I;

        if (Node == NULL)
        {
                return;
        }
        if (Node->camera != NULL && !Request->HasCamera && Node->camera->type == cgltf_camera_type_perspective)
        {
                const cgltf_camera_perspective* Perspective = &Node->camera->data.perspective;
                cgltf_float World[16];
                F32 Forward[3];
                F32 Length;

                cgltf_node_transform_world(Node, World);
                Request->Camera.Position[0] = (F32)World[12];
                Request->Camera.Position[1] = (F32)World[13];
                Request->Camera.Position[2] = (F32)World[14];
                // glTF cameras look down their local -Z with +Y up: the world -Z column is the view direction
                Length = (F32)sqrt(World[8] * World[8] + World[9] * World[9] + World[10] * World[10]);
                if (Length > 1e-6)
                {
                        Forward[0] = -(F32)World[8] / Length;
                        Forward[1] = -(F32)World[9] / Length;
                        Forward[2] = -(F32)World[10] / Length;
                }
                else
                {
                        Forward[0] = 0.0f;
                        Forward[1] = 0.0f;
                        Forward[2] = -1.0f;
                }
                Request->Camera.Target[0] = Request->Camera.Position[0] + Forward[0];
                Request->Camera.Target[1] = Request->Camera.Position[1] + Forward[1];
                Request->Camera.Target[2] = Request->Camera.Position[2] + Forward[2];
                Request->Camera.FovYRadians = Perspective->yfov > 0.0 && Perspective->yfov < 3.14159265 ? (F32)Perspective->yfov : 1.0472f; // 60 degrees when the file gives none
                Request->Camera.NearZ = Perspective->znear > 0.0 ? (F32)Perspective->znear : 0.1f;
                Request->Camera.FarZ = Perspective->has_zfar && Perspective->zfar > (cgltf_float)Request->Camera.NearZ ? (F32)Perspective->zfar : 1000.0f;
                Request->HasCamera = true;
        }
        if (Node->light != NULL)
        {
                const cgltf_light* Light = Node->light;

                if (Light->type == cgltf_light_type_directional)
                {
                        // a disabled sun (zero intensity or a black color) must not
                        // override the engine's default sun with darkness
                        if (!Request->HasSun && Light->intensity > 0.0
                                && (Light->color[0] > 0.0 || Light->color[1] > 0.0 || Light->color[2] > 0.0))
                        {
                                cgltf_float World[16];
                                F32 Length;

                                cgltf_node_transform_world(Node, World);
                                Length = (F32)sqrt(World[8] * World[8] + World[9] * World[9] + World[10] * World[10]);
                                if (Length > 1e-6)
                                {
                                        Request->SunDirection[0] = -(F32)World[8] / Length;
                                        Request->SunDirection[1] = -(F32)World[9] / Length;
                                        Request->SunDirection[2] = -(F32)World[10] / Length;
                                }
                                else
                                {
                                        Request->SunDirection[0] = 0.0f;
                                        Request->SunDirection[1] = -1.0f;
                                        Request->SunDirection[2] = 0.0f;
                                }
                                // Blender's exporter writes the sun's intensity in lux
                                // (W/m^2 x 683, the luminous efficacy); the engine shades
                                // radiometric W/m^2 like Blender's viewport, so the 683 goes
                                Request->SunColor[0] = (F32)Light->color[0] * (F32)Light->intensity / 683.0f;
                                Request->SunColor[1] = (F32)Light->color[1] * (F32)Light->intensity / 683.0f;
                                Request->SunColor[2] = (F32)Light->color[2] * (F32)Light->intensity / 683.0f;
                                Request->HasSun = true;
                        }
                }
                else if (Light->type == cgltf_light_type_point || Light->type == cgltf_light_type_spot)
                {
                        if (Request->LightCount < RENDERER_MAX_LIGHTS)
                        {
                                cgltf_float World[16];
                                RendererLight* Out = &Request->Lights[Request->LightCount];

                                cgltf_node_transform_world(Node, World);
                                Out->Position[0] = (F32)World[12];
                                Out->Position[1] = (F32)World[13];
                                Out->Position[2] = (F32)World[14];
                                Out->Color[0] = (F32)Light->color[0];
                                Out->Color[1] = (F32)Light->color[1];
                                Out->Color[2] = (F32)Light->color[2];
                                // Blender's exporter writes candela (W x 683 / 4pi); the engine
                                // shades radiometric W/sr like Blender's viewport, so the 683 goes
                                Out->Intensity = (F32)Light->intensity / 683.0f;
                                // an authored range rides as the fade band's
                                // reach, not its cliff: the loader sextuples
                                // it and the window keeps within a rounding of
                                // 1/d^2 across the reach's inner half (past
                                // twice the authored meters), easing to zero
                                // with a zero slope at the reach itself - an
                                // interior light reaches the walls around it
                                // without drawing its radius as a visible
                                // circle on them; no range in the file: a
                                // reach so wide the window falloff stays
                                // within a rounding of 1/d^2 everywhere it
                                // can matter
                                Out->Radius = Light->range > 0.0 ? (F32)Light->range * 6.0f : 10000.0f;
                                // glTF carries no emitter size: zero leaves the renderer's
                                // per-type default of the page penumbra (Blender's Radius
                                // would ride an extension)
                                Out->EmitterRadius = 0.0f;
                                if (Light->type == cgltf_light_type_spot)
                                {
                                        // the spot's aim and cone: glTF shines along the
                                        // node's -Z. Blender's Spot Size is the full cone
                                        // angle (the exporter writes the half), Blend widens
                                        // the penumbra inward (the exporter writes the inner
                                        // half angle); the defaults match Blender's
                                        // unconfigured spot (Size 45 deg, Blend 0.15)
                                        F32 Length = (F32)sqrt(World[8] * World[8] + World[9] * World[9] + World[10] * World[10]);

                                        Out->OuterCone = Light->spot_outer_cone_angle > 0.0 ? (F32)Light->spot_outer_cone_angle : 0.3926991f; // 45 deg full cone
                                        if (Out->OuterCone > 1.5707963f)
                                        {
                                                Out->OuterCone = 1.5707963f; // a hemisphere at the widest
                                        }
                                        Out->InnerCone = Light->spot_inner_cone_angle > 0.0 ? (F32)Light->spot_inner_cone_angle : Out->OuterCone * 0.85f;
                                        if (Out->InnerCone > Out->OuterCone * 0.995f)
                                        {
                                                Out->InnerCone = Out->OuterCone * 0.995f; // the penumbra keeps a width (a hard edge degenerates the smoothstep)
                                        }
                                        if (Length > 1e-6f)
                                        {
                                                Out->Direction[0] = -(F32)World[8] / Length;
                                                Out->Direction[1] = -(F32)World[9] / Length;
                                                Out->Direction[2] = -(F32)World[10] / Length;
                                        }
                                        else
                                        {
                                                Out->Direction[0] = 0.0f;
                                                Out->Direction[1] = 0.0f;
                                                Out->Direction[2] = -1.0f; // an unrotated node aims down -Z anyway
                                        }
                                }
                                else
                                {
                                        // a point light carries the neutral cone (a zero
                                        // outer cone marks it for the renderer) and no aim;
                                        // the record fields must never stay uninitialized
                                        Out->Direction[0] = 0.0f;
                                        Out->Direction[1] = 0.0f;
                                        Out->Direction[2] = -1.0f;
                                        Out->InnerCone = 0.0f;
                                        Out->OuterCone = 0.0f;
                                }
                                ++Request->LightCount;
                        }
                }
        }
        for (I = 0; I < Node->children_count; ++I)
        {
                GltfScanNode(Request, Node->children[I]);
        }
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

        // the lights (capped like the renderer's own frame limit)
        if (Request->Data->lights_count > 0)
        {
                cgltf_size LightCapacity = Request->Data->lights_count < (cgltf_size)RENDERER_MAX_LIGHTS ? Request->Data->lights_count : (cgltf_size)RENDERER_MAX_LIGHTS;

                Request->Lights = (RendererLight*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)LightCapacity * sizeof(RendererLight), MemoryTagAssets);
                if (Request->Lights == NULL)
                {
                        Request->Failed = true;
                        return false;
                }
        }

        // the decoded pixels and the (color space role, sampler)
        // combinations the materials use on them (the streaming upload
        // creates one renderer texture per pair, every view with the same
        // pair shares it); each image's source bytes stream into its decode
        // job below, nothing pins them here
        Request->ImageCount = (U32)Request->Data->images_count;
        if (Request->ImageCount > 0)
        {
                Request->ImagePixels = (TexturePixels*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Request->ImageCount * sizeof(TexturePixels), MemoryTagAssets);
                Request->ImageCombos = (GltfImageCombo**)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Request->ImageCount * sizeof(GltfImageCombo*), MemoryTagAssets);
                Request->ImageComboCounts = (U32*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Request->ImageCount * sizeof(U32), MemoryTagAssets);
                if (Request->ImagePixels == NULL
                        || Request->ImageCombos == NULL || Request->ImageComboCounts == NULL)
                {
                        Request->Failed = true;
                        return false;
                }
                memset(Request->ImagePixels, 0, (USize)Request->ImageCount * sizeof(TexturePixels));
                memset(Request->ImageCombos, 0, (USize)Request->ImageCount * sizeof(GltfImageCombo*));
                memset(Request->ImageComboCounts, 0, (USize)Request->ImageCount * sizeof(U32));
                if (!GltfScanCombos(Request))
                {
                        Request->Failed = true;
                        return false;
                }
                // the per-image streaming share: the texture budget spread
                // over the referenced images (every decode down from its
                // share keeps the scene's whole set inside the budget)
                Request->StreamPixels = Textures_GetStreamingSharePixels(Request->ReferencedImageCount);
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

        // the scene camera and lights
        for (I = 0; I < Scene->nodes_count; ++I)
        {
                GltfScanNode(Request, Scene->nodes[I]);
        }
        return !Request->Failed;
}

// The jobs plumbing of the asynchronous load

/* The combinations every material texture view uses on its image: for each
 * (image, color space role, sampler shape) pair the file's materials
 * reference, one combo entry. The upload creates the renderer texture of a
 * pair once and every view with the same pair shares the handle (identical
 * pairs duplicate, the texture store's content addressing collapses them).
 * The parse tree is complete when this runs, so the whole material set is
 * known before the first image decodes. */
static Bool GltfScanCombos(GltfRequest* Request)
{
        U32* Cursors;
        cgltf_size M;
        U32 I;

        // count per image first, so every combo array allocates exactly
        for (M = 0; M < Request->Data->materials_count; ++M)
        {
                const cgltf_material* Material = &Request->Data->materials[M];
                cgltf_size V;

                for (V = 0; V < 4; ++V)
                {
                        const cgltf_texture_view* View = V == 0 ? &Material->pbr_metallic_roughness.base_color_texture
                                : V == 1 ? &Material->pbr_metallic_roughness.metallic_roughness_texture
                                : V == 2 ? &Material->normal_texture : &Material->emissive_texture;

                        if (View->texture != NULL && View->texture->image != NULL
                                && cgltf_image_index(Request->Data, View->texture->image) < Request->ImageCount)
                        {
                                ++Request->ImageComboCounts[cgltf_image_index(Request->Data, View->texture->image)];
                        }
                }
        }
        Request->ReferencedImageCount = 0;
        for (I = 0; I < Request->ImageCount; ++I)
        {
                if (Request->ImageComboCounts[I] > 0)
                {
                        ++Request->ReferencedImageCount;
                        Request->ImageCombos[I] = (GltfImageCombo*)MemoryGp_Alloc(GlobalGltf.Gp,
                                (ISize)Request->ImageComboCounts[I] * sizeof(GltfImageCombo), MemoryTagAssets);
                        if (Request->ImageCombos[I] == NULL)
                        {
                                return false;
                        }
                }
        }

        Cursors = (U32*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Request->ImageCount * sizeof(U32), MemoryTagAssets);
        if (Cursors == NULL)
        {
                return false;
        }
        memset(Cursors, 0, (USize)Request->ImageCount * sizeof(U32));
        for (M = 0; M < Request->Data->materials_count; ++M)
        {
                const cgltf_material* Material = &Request->Data->materials[M];
                cgltf_size V;

                for (V = 0; V < 4; ++V)
                {
                        // the color space roles of the four slots, exactly the
                        // sRGB flags the assembly resolves them with
                        const cgltf_texture_view* View = V == 0 ? &Material->pbr_metallic_roughness.base_color_texture
                                : V == 1 ? &Material->pbr_metallic_roughness.metallic_roughness_texture
                                : V == 2 ? &Material->normal_texture : &Material->emissive_texture;
                        Bool Srgb = V == 0 || V == 3; // base color and emission decode sRGB
                        cgltf_size ImageIndex;

                        if (View->texture == NULL || View->texture->image == NULL)
                        {
                                continue;
                        }
                        ImageIndex = cgltf_image_index(Request->Data, View->texture->image);
                        if (ImageIndex >= Request->ImageCount)
                        {
                                continue;
                        }
                        {
                                GltfImageCombo* Combo = &Request->ImageCombos[ImageIndex][Cursors[ImageIndex]];

                                ++Cursors[ImageIndex];
                                Combo->Srgb = Srgb;
                                GltfFillSampler(View->texture, &Combo->Sampler);
                                Combo->Texture = TEXTURE_INVALID;
                        }
                }
        }
        MemoryGp_Free(GlobalGltf.Gp, Cursors);
        return true;
}

/* Decode one image: its source bytes stream in here (a file read on this
 * worker, or a slice of the parse tree's buffer) and die right after the
 * decode, so no stage of the load pins the scene's whole image set in
 * memory. A decode over the streaming share arrives downscaled. Worker
 * thread safe. */
static void GltfDecodeImage(GltfRequest* Request, U32 Image)
{
        GltfImageSource Source;

        GltfReadImageSource(Request, Image, &Source);
        if (Source.Data != NULL && Source.Size > 0)
        {
                Textures_Decode(Source.Data, Source.Size, Request->StreamPixels, &Request->ImagePixels[Image]);
                // a failed decode leaves the slot zeroed: the texture is
                // skipped, the material falls back to its factors
        }
        if (Source.Owned && Source.Data != NULL)
        {
                MemoryGp_Free(GlobalGltf.Gp, (void*)Source.Data);
        }
}

/* Upload one decoded image's combinations to the texture store and free the
 * decode buffer (the peak live decode memory is the batch size, not the
 * scene's image count). Main thread only. */
static void GltfUploadImage(GltfRequest* Request, U32 Image)
{
        if (Request->ImagePixels[Image].Data == NULL)
        {
                return;
        }
        {
                U32 C;

                for (C = 0; C < Request->ImageComboCounts[Image]; ++C)
                {
                        GltfImageCombo* Combo = &Request->ImageCombos[Image][C];
                        TextureParams Params;

                        memset(&Params, 0, sizeof(Params));
                        Params.Pixels = Request->ImagePixels[Image];
                        Params.Srgb = Combo->Srgb;
                        Params.Mipmaps = Request->Mipmaps;
                        Params.Sampler = Combo->Sampler;
                        Params.Name = Request->Data->images[Image].name;
                        Combo->Texture = Textures_Create(&Params); // content addressed: identical pairs share
                        if (Combo->Texture != TEXTURE_INVALID)
                        {
                                // RGBA8 plus the full mip chain: a third again
                                Request->StreamedTextureBytes += (U64)Request->ImagePixels[Image].Width * Request->ImagePixels[Image].Height * 16 / 3;
                        }
                }
                Textures_FreePixels(&Request->ImagePixels[Image]);
        }
}

/* The worker entry of one image: GltfDecodeImage in the jobs plumbing shape. */
static void GltfWorkerDecodeImage(void* UserData)
{
        GltfImageJob* Job = (GltfImageJob*)UserData;

        GltfDecodeImage(Job->Request, Job->Image);
}

/* The main-thread completion of one image: upload it, then drive the batch
 * chain: the last completion of a batch submits the next one, the last of
 * the last batch runs the assembly (which frees the request and fires the
 * caller's callback). An abandoned request (a submit failed mid-load) only
 * winds down. Main thread only. */
static void GltfImageComplete(void* UserData)
{
        GltfImageJob* Job = (GltfImageJob*)UserData;
        GltfRequest* Request = Job->Request;

        GltfUploadImage(Request, Job->Image);
        MemoryGp_Free(GlobalGltf.Gp, Job);
        ++Request->CompletedImages;
        if (Request->CompletedImages != Request->SubmittedImages)
        {
                return; // more of this batch is still in flight
        }
        if (Request->Abandoned)
        {
                // a submit failed: nothing else can arrive, the request dies
                // here without its callback (the established give-up shape)
                GltfUnregisterRequest(Request);
                GltfFreeRequest(Request);
                return;
        }
        if (Request->NextImage < Request->ImageCount)
        {
                GltfSubmitBatch(Request); // the next batch chains from here
                return;
        }
        GltfAssembleRequest(Request);
}

/* The assembly completion: runs on the main thread through
 * Jobs_RunCompletions. */
static void GltfAssemblyComplete(void* UserData)
{
        GltfRequest* Request = (GltfRequest*)UserData;

        GltfAssembleRequest(Request);
}

/* A no-op entry: the trampoline exists only to carry a completion to the
 * main thread (the assembly of a failed parse or an imageless scene, and the
 * first decode batch: its bookkeeping - the submitted / completed counters -
 * is main thread only, so every batch submits from the main thread). */
static void GltfAssemblyTrampoline(void* UserData)
{
        UTILS_UNUSED(UserData);
}

/* The first decode batch: the completion lands on the main thread, so the
 * request bookkeeping never touches a worker. */
static void GltfBatchComplete(void* UserData)
{
        GltfRequest* Request = (GltfRequest*)UserData;

        GltfSubmitBatch(Request);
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

/* Submit the next decode batch of at most GLTF_IMAGE_BATCH referenced images
 * (unreferenced ones are skipped without a job). Safe from the worker (the
 * first batch) and the completions (every following one). */
static void GltfSubmitBatch(GltfRequest* Request)
{
        U32 Batch = 0;

        while (!Request->Abandoned && Batch < GLTF_IMAGE_BATCH && Request->NextImage < Request->ImageCount)
        {
                GltfImageJob* Job;
                JobsSubmit Submit;

                if (Request->ImageComboCounts[Request->NextImage] == 0)
                {
                        ++Request->NextImage; // no material references it: nothing to decode
                        continue;
                }
                Job = (GltfImageJob*)MemoryGp_Alloc(GlobalGltf.Gp, sizeof(GltfImageJob), MemoryTagAssets);
                if (Job == NULL)
                {
                        Request->Abandoned = true;
                        break;
                }
                Job->Request = Request;
                Job->Image = Request->NextImage;
                memset(&Submit, 0, sizeof(Submit));
                Submit.Entry = GltfWorkerDecodeImage;
                Submit.UserData = Job;
                Submit.Complete = GltfImageComplete;
                if (!Jobs_Submit(&Submit))
                {
                        MemoryGp_Free(GlobalGltf.Gp, Job);
                        Request->Abandoned = true; // the queued work winds down in the completions
                        break;
                }
                ++Request->SubmittedImages;
                ++Request->NextImage;
                ++Batch;
        }
        if (Request->Abandoned && Request->SubmittedImages == 0)
        {
                // nothing was queued, so no completion can arrive: the request
                // dies here without its callback
                GltfUnregisterRequest(Request);
                GltfFreeRequest(Request);
                return;
        }
        if (!Request->Abandoned && Request->NextImage >= Request->ImageCount
                && Request->CompletedImages == Request->SubmittedImages)
        {
                // the walk reached the end without queueing anything new (a
                // tail of unreferenced images): nothing else can arrive, the
                // assembly runs from here
                GltfAssembleRequest(Request);
        }
}

/* The first worker entry: parse and pre-scan, then hand the streaming to
 * the main thread (every batch - the first one included - submits from a
 * completion, so the request bookkeeping stays main thread only; or queue
 * the assembly directly when there is nothing to stream). Never blocks: the
 * assembly lands through a completion. */
static void GltfWorkerParse(void* UserData)
{
        GltfRequest* Request = (GltfRequest*)UserData;
        JobsSubmit Job;

        GltfParseStage(Request);
        memset(&Job, 0, sizeof(Job));
        Job.Entry = GltfAssemblyTrampoline;
        Job.UserData = Request;
        Job.Complete = Request->Failed || Request->ReferencedImageCount == 0 ? GltfAssemblyComplete : GltfBatchComplete;
        if (!Jobs_Submit(&Job))
        {
                // the jobs module is gone: the request dies here without its
                // callback (the established give-up shape)
                GltfUnregisterRequest(Request);
                GltfFreeRequest(Request);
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

/* The KHR_texture_transform (Blender's Mapping node: Offset / Rotation /
 * Scale) of one material texture slot, as the shader's affine uv matrix: two
 * vec4s, (a, b, offset.x, 0) and (c, d, offset.y, 0), with
 * uv' = R * S * uv + offset (the glTF order: scale, then rotation, then
 * offset). Identity when the view carries no transform. */
static void GltfFillUvTransform(const cgltf_texture_view* View, F32 Out[8])
{
        F32 Cos;
        F32 Sin;
        F32 ScaleX = 1.0f;
        F32 ScaleY = 1.0f;

        Out[0] = 1.0f;
        Out[1] = 0.0f;
        Out[2] = 0.0f;
        Out[3] = 0.0f;
        Out[4] = 0.0f;
        Out[5] = 1.0f;
        Out[6] = 0.0f;
        Out[7] = 0.0f;
        if (View == NULL || !View->has_transform)
        {
                return;
        }
        if (View->transform.scale[0] != 0.0f) // zero is never authored: the exporter writes 1
        {
                ScaleX = View->transform.scale[0];
        }
        if (View->transform.scale[1] != 0.0f)
        {
                ScaleY = View->transform.scale[1];
        }
        Cos = cosf(View->transform.rotation);
        Sin = sinf(View->transform.rotation);
        Out[0] = Cos * ScaleX;
        Out[1] = -Sin * ScaleY;
        Out[2] = View->transform.offset[0];
        Out[3] = 0.0f;
        Out[4] = Sin * ScaleX;
        Out[5] = Cos * ScaleY;
        Out[6] = View->transform.offset[1];
        Out[7] = 0.0f;
}

/* Resolve one material texture view against the image's pre-scanned combo
 * table: the pair's uploaded texture, retained for the scene (a new reference
 * per view, released at the scene destroy). The view is absent, its image is
 * out of range, or the upload failed: TEXTURE_INVALID, the material falls
 * back to its factors. */
static TextureHandle GltfTextureForView(GltfRequest* Request, const cgltf_texture_view* View, Bool Srgb, TextureHandle* SceneTextures, U32* SceneTextureCount)
{
        cgltf_size ImageIndex;
        TextureSampler Sampler;
        U32 I;

        if (View == NULL || View->texture == NULL || View->texture->image == NULL)
        {
                return TEXTURE_INVALID;
        }
        ImageIndex = cgltf_image_index(Request->Data, View->texture->image);
        if (ImageIndex >= Request->ImageCount)
        {
                return TEXTURE_INVALID;
        }
        GltfFillSampler(View->texture, &Sampler);
        for (I = 0; I < Request->ImageComboCounts[ImageIndex]; ++I)
        {
                const GltfImageCombo* Combo = &Request->ImageCombos[ImageIndex][I];

                if (Combo->Srgb == Srgb
                        && Combo->Sampler.NearestFilter == Sampler.NearestFilter
                        && Combo->Sampler.AddressModeU == Sampler.AddressModeU
                        && Combo->Sampler.AddressModeV == Sampler.AddressModeV)
                {
                        if (Combo->Texture == TEXTURE_INVALID)
                        {
                                return TEXTURE_INVALID; // the upload failed: the slot renders with its factor
                        }
                        SceneTextures[*SceneTextureCount] = Textures_Retain(Combo->Texture);
                        ++*SceneTextureCount;
                        return SceneTextures[*SceneTextureCount - 1];
                }
        }
        return TEXTURE_INVALID;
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
                // the Mapping node's transform per texture slot, in the four
                // slots' order
                GltfFillUvTransform(&Material->pbr_metallic_roughness.base_color_texture, Params.UvTransforms[0]);
                GltfFillUvTransform(&Material->pbr_metallic_roughness.metallic_roughness_texture, Params.UvTransforms[1]);
                GltfFillUvTransform(&Material->normal_texture, Params.UvTransforms[2]);
                GltfFillUvTransform(&Material->emissive_texture, Params.UvTransforms[3]);
                // a connected metallic-roughness texture that failed to load must
                // not stay fully metallic under the renderer's white fallback: the
                // exporter writes 1.0 factors next to a connected texture, so the
                // factor itself cannot carry the loss
                if (Params.MetallicRoughnessTexture == TEXTURE_INVALID
                        && Material->pbr_metallic_roughness.metallic_roughness_texture.texture != NULL)
                {
                        Params.Metallic = 0.0f;
                }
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
                TextureCapacity = Request->PrimitiveCount * 4; // the four texture slots of a material, at most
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
                if (Request->LightCount > 0)
                {
                        Scene->Lights = (RendererLight*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Request->LightCount * sizeof(RendererLight), MemoryTagAssets);
                }
                if ((TextureCapacity > 0 && Scene->Textures == NULL)
                        || (MaterialCapacity > 0 && Scene->Materials == NULL)
                        || (Request->PrimitiveCount > 0 && (Scene->Meshes == NULL || Scene->Instances == NULL))
                        || (Request->LightCount > 0 && Scene->Lights == NULL))
                {
                        MemoryGp_Free(GlobalGltf.Gp, Scene->Textures);
                        MemoryGp_Free(GlobalGltf.Gp, Scene->Materials);
                        MemoryGp_Free(GlobalGltf.Gp, Scene->Meshes);
                        MemoryGp_Free(GlobalGltf.Gp, Scene->Instances);
                        MemoryGp_Free(GlobalGltf.Gp, Scene->Lights);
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
                                MemoryGp_Free(GlobalGltf.Gp, Scene->Lights);
                                HandlePool_Release(GlobalGltf.Scenes, Handle);
                                Scene = NULL;
                                Handle = GLTF_SCENE_INVALID;
                        }
                }
        }
        if (Scene != NULL)
        {
                Scene->HasCamera = Request->HasCamera;
                Scene->Camera = Request->Camera;
                Scene->HasSun = Request->HasSun;
                memcpy(Scene->SunDirection, Request->SunDirection, sizeof(F32) * 3);
                memcpy(Scene->SunColor, Request->SunColor, sizeof(F32) * 3);
                if (Request->LightCount > 0)
                {
                        memcpy(Scene->Lights, Request->Lights, (USize)Request->LightCount * sizeof(RendererLight));
                        Scene->LightCount = Request->LightCount;
                }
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
                                MeshParams.Emissive[0] = Record->Emissive[0];
                                MeshParams.Emissive[1] = Record->Emissive[1];
                                MeshParams.Emissive[2] = Record->Emissive[2];
                                MeshParams.EmissiveStrength = Record->EmissiveStrength; // Blender's Emission: the emissive G-buffer channel carries it into the lighting pass
                                memcpy(MeshParams.UvTransforms, Record->UvTransforms, sizeof(MeshParams.UvTransforms)); // the Mapping node's transform per texture slot
                                memcpy(MeshParams.BoundsMin, Primitive->LocalBoundsMin, sizeof(MeshParams.BoundsMin)); // the culling shape
                                memcpy(MeshParams.BoundsMax, Primitive->LocalBoundsMax, sizeof(MeshParams.BoundsMax));
                                MeshParams.BaseColorTexture = Textures_GetRendererTexture(Record->BaseColorTexture);
                                MeshParams.NormalTexture = Textures_GetRendererTexture(Record->NormalTexture);
                                MeshParams.MetallicRoughnessTexture = Textures_GetRendererTexture(Record->MetallicRoughnessTexture);
                                MeshParams.EmissiveTexture = Textures_GetRendererTexture(Record->EmissiveTexture);
                                if (Record->AlphaMode == MaterialAlphaModeMask) // the cutout path: Blender's Alpha Clip / Alpha Hashed
                                {
                                        MeshParams.Flags = ShaderFlagAlphaTest;
                                        MeshParams.Alpha = Record->BaseColor[3] > 0.0f ? Record->BaseColor[3] : 1.0f;
                                        MeshParams.AlphaCutoff = Record->AlphaCutoff;
                                }
                                else if (Record->AlphaMode == MaterialAlphaModeBlend) // the forward path: Blender's Alpha Blend
                                {
                                        MeshParams.Flags = ShaderFlagAlphaBlend;
                                        MeshParams.Alpha = Record->BaseColor[3] > 0.0f ? Record->BaseColor[3] : 1.0f; // Blender's Alpha socket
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
                        Utils_CopyString(Scene->Instances[Scene->InstanceCount].Logic, Primitive->Logic, (ISize)sizeof(Scene->Instances[Scene->InstanceCount].Logic));
                        Scene->Instances[Scene->InstanceCount].LogicHash = Primitive->LogicHash;
                        Utils_CopyString(Scene->Instances[Scene->InstanceCount].Scene, Primitive->LogicScene, (ISize)sizeof(Scene->Instances[Scene->InstanceCount].Scene));
                        memcpy(Scene->Instances[Scene->InstanceCount].BoundsMin, Primitive->BoundsMin, sizeof(F32) * 3);
                        memcpy(Scene->Instances[Scene->InstanceCount].BoundsMax, Primitive->BoundsMax, sizeof(F32) * 3);
                        ++Scene->InstanceCount;
                        Scene->Stats.VertexCount += Primitive->VertexCount;
                        Scene->Stats.IndexCount += Primitive->IndexCount;
                }
                Scene->Stats.MeshInstanceCount = Scene->InstanceCount;
                Scene->Stats.TextureCount = Scene->TextureCount;
                Scene->Stats.MaterialCount = Scene->MaterialCount;
                Scene->Stats.SkippedPrimitiveCount = Request->SkippedPrimitiveCount;
                for (I = 0; I < Request->ImageCount; ++I) // a referenced image whose upload produced no texture
                {
                        if (Request->ImageComboCounts[I] > 0 && Request->ImageCombos[I][0].Texture == TEXTURE_INVALID)
                        {
                                ++Scene->Stats.FailedTextureCount;
                        }
                }
                Scene->Stats.StreamedTextureBytes = Request->StreamedTextureBytes;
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
        for (I = 0; I < Request->ImageCount; ++I) // the synchronous path decodes and uploads inline
        {
                if (Request->ImageComboCounts[I] > 0)
                {
                        GltfDecodeImage(Request, I);
                        GltfUploadImage(Request, I);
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
        MemoryGp_Free(GlobalGltf.Gp, Record->Lights);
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

Bool GltfScene_GetCamera(GltfSceneHandle Scene, RendererCamera* Out)
{
        GltfSceneRecord* Record = (GltfSceneRecord*)HandlePool_Resolve(GlobalGltf.Scenes, Scene);

        if (Record == NULL || !Record->HasCamera || Out == NULL)
        {
                return false;
        }
        *Out = Record->Camera;
        return true;
}

Bool GltfScene_GetSun(GltfSceneHandle Scene, F32 Direction[3], F32 Color[3])
{
        GltfSceneRecord* Record = (GltfSceneRecord*)HandlePool_Resolve(GlobalGltf.Scenes, Scene);

        if (Record == NULL || !Record->HasSun || Direction == NULL || Color == NULL)
        {
                return false;
        }
        memcpy(Direction, Record->SunDirection, sizeof(F32) * 3);
        memcpy(Color, Record->SunColor, sizeof(F32) * 3);
        return true;
}

const RendererLight* GltfScene_GetLights(GltfSceneHandle Scene, U32* OutCount)
{
        GltfSceneRecord* Record = (GltfSceneRecord*)HandlePool_Resolve(GlobalGltf.Scenes, Scene);

        if (OutCount != NULL)
        {
                *OutCount = 0;
        }
        if (Record == NULL || Record->LightCount == 0)
        {
                return NULL;
        }
        if (OutCount != NULL)
        {
                *OutCount = Record->LightCount;
        }
        return Record->Lights;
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


