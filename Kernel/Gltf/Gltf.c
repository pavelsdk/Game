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
        C8 Logic[GLTF_LOGIC_CHARS];
        U64 LogicHash;
        C8 LogicScene[GLTF_LOGIC_SCENE_CHARS];
        F32 BoundsMin[3];
        F32 BoundsMax[3];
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
        U8* ImageUsed; // one flag per image, set when a material references it (the failed-load count counts referenced images only)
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
        // a load holds the source image files, the parse tree and the decoded
        // geometry in the gp until its assembly ends (tens to hundreds of MiB
        // of a real Blender scene), so the arena dwarfs the gp's 64 MiB
        // default: the pages commit on use, the reservation is address space
        // only
        GpParams.LargeArenaSize = Params && Params->LargeArenaSize ? Params->LargeArenaSize : (ISize)512 << 20;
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
        if (Request->ImageUsed != NULL)
        {
                MemoryGp_Free(GlobalGltf.Gp, Request->ImageUsed);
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

        // the world bounds of the transformed vertices (the scene system's picking shape)
        {
                F32 WorldMin[3];
                F32 WorldMax[3];
                U32 K;

                for (K = 0; K < 3; ++K)
                {
                        WorldMin[K] = Primitive->Vertices[0].Position[K];
                        WorldMax[K] = Primitive->Vertices[0].Position[K];
                }
                for (I = 0; I < Primitive->VertexCount; ++I)
                {
                        F32 World[3];

                        MathTransformPoint(Transform, Primitive->Vertices[I].Position, World);
                        for (K = 0; K < 3; ++K)
                        {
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
                        if (!Request->HasSun)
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
                                Request->SunColor[0] = (F32)Light->color[0] * (F32)Light->intensity;
                                Request->SunColor[1] = (F32)Light->color[1] * (F32)Light->intensity;
                                Request->SunColor[2] = (F32)Light->color[2] * (F32)Light->intensity;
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
                                Out->Intensity = (F32)Light->intensity; // candela (the glTF unit, Blender's exporter writes W / 4pi)
                                Out->Radius = Light->range > 0.0 ? (F32)Light->range : 100.0f; // no range in the file: an effectively unbounded reach (Blender's default point light has no cutoff)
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

        // the image sources (buffer view slices, sibling files, data URIs)
        Request->ImageCount = (U32)Request->Data->images_count;
        if (Request->ImageCount > 0)
        {
                Request->ImageSources = (GltfImageSource*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Request->ImageCount * sizeof(GltfImageSource), MemoryTagAssets);
                Request->ImagePixels = (TexturePixels*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Request->ImageCount * sizeof(TexturePixels), MemoryTagAssets);
                Request->ImageUsed = (U8*)MemoryGp_Alloc(GlobalGltf.Gp, (ISize)Request->ImageCount * sizeof(U8), MemoryTagAssets);
                if (Request->ImageSources == NULL || Request->ImagePixels == NULL || Request->ImageUsed == NULL)
                {
                        Request->Failed = true;
                        return false;
                }
                memset(Request->ImagePixels, 0, (USize)Request->ImageCount * sizeof(TexturePixels));
                memset(Request->ImageUsed, 0, (USize)Request->ImageCount);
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

        // the scene camera and lights
        for (I = 0; I < Scene->nodes_count; ++I)
        {
                GltfScanNode(Request, Scene->nodes[I]);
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
        if (ImageIndex >= Request->ImageCount)
        {
                return TEXTURE_INVALID;
        }
        Request->ImageUsed[ImageIndex] = 1; // a referenced image that fails to load counts in the scene stats
        if (Request->ImagePixels[ImageIndex].Data == NULL)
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
                for (I = 0; I < Request->ImageCount; ++I) // a referenced image without pixels failed to read or decode
                {
                        if (Request->ImageUsed[I] && Request->ImagePixels[I].Data == NULL)
                        {
                                ++Scene->Stats.FailedTextureCount;
                        }
                }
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


