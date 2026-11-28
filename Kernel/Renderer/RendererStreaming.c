/*
        RendererStreaming.c - the texture streaming system: budget capped
        device textures that start as cheap neutral placeholders, background
        decode workers that fill them with downscaled pixels, a bounded
        decoded-pixel cache tier and frame-paced uploads recorded into the
        frame's own command buffer. The Vulkan side stays main thread only;
        the workers touch just the memory, threading and file system modules.
*/

#include "RendererInternal.h"
#include "../Threading/Threading.h"
#include "../ThirdParty/Stb/stb_image.h"
#include "../ThirdParty/Stb/stb_image_resize2.h"

#include <math.h>

// Longest texture path the system copies into its records.
#define RENDERER_STREAM_PATH 264

// Worker threads decoding textures off the main thread.
#define RENDERER_STREAM_MAX_WORKERS 4

// Smallest cap a texture shrinks to under device budget pressure.
#define RENDERER_STREAM_MIN_SIZE 64

// One streamed texture: the file it comes from, the capped device texture
// and the state of its background decode.
typedef struct RendererStreamRecord
{
        C8 Path[RENDERER_STREAM_PATH]; // the texture file, the .pmap texture path
        RendererTexture* Texture; // the placeholder until the replace lands, then the texture
        U32 CapWidth; // device texture size (the cap, not the file size)
        U32 CapHeight;
        U64 DeviceBytes; // bytes of the capped mip chain
        U32 State; // RendererStreamState below, transitions under Lock
        Bool Srgb; // the format role (base color vs data)
        Bool NormalMap; // renormalize the pixels after the downscale
        struct RendererStreamRecord* Next;
} RendererStreamRecord;

enum
{
        RendererStreamStateQueued = 0, // waiting for a worker
        RendererStreamStateDecoding = 1, // a worker owns the record's decode
        RendererStreamStateDecoded = 2, // the result waits for the frame pump
        RendererStreamStateResident = 3, // the capped pixels are on the device
        RendererStreamStateReleased = 4 // the texture is gone; the record waits for the drain
};

// One decode job of the workers.
typedef struct RendererStreamJob
{
        RendererStreamRecord* Record;
        struct RendererStreamJob* Next;
} RendererStreamJob;

// One decoded result waiting for the frame pump. Pixels is a module gp
// allocation the pump owns (uploaded and cached, or freed when the record
// was released meanwhile).
typedef struct RendererStreamResult
{
        RendererStreamRecord* Record;
        U8* Pixels;
        struct RendererStreamResult* Next;
} RendererStreamResult;

// One decoded cache entry (the system memory tier): the capped pixels of a
// file, so a re-request after a release skips the decode entirely.
typedef struct RendererStreamCacheEntry
{
        C8 Path[RENDERER_STREAM_PATH];
        U8* Pixels;
        U32 Width; // CapWidth at the time of the decode
        U32 Height;
        Bool Srgb;
        Bool NormalMap;
        U64 LastUse; // Stream.Frame at the last hit
        struct RendererStreamCacheEntry* Next; // LRU order: head is the most recent
        struct RendererStreamCacheEntry* Prev;
} RendererStreamCacheEntry;

// Module state. Every list below is guarded by Lock; the workers hold it
// only to pop jobs and push results, never during a decode or a resize.
typedef struct RendererStreamingState
{
        Bool Active;
        RendererStreamingParams Params;
        ThreadingMutex* Lock;
        ThreadingCondition* Wake;
        volatile long Stopping; // set by RendererStreaming_Stop under Lock
        RendererStreamJob* JobHead;
        RendererStreamJob* JobTail;
        RendererStreamResult* ResultHead;
        RendererStreamResult* ResultTail;
        RendererStreamRecord* Records;
        RendererStreamCacheEntry* CacheHead;
        RendererStreamCacheEntry* CacheTail;
        U64 CacheBytes;
        U64 DeviceBytes; // device bytes of the live streamed textures
        U64 Frame; // the LRU clock
        // stats snapshot (Renderer_GetStreamingStats)
        U32 Decodes;
        U32 CacheHits;
        U32 PendingCount; // queued plus decoding plus decoded, not yet resident
        U32 ResidentCount;
        U32 PlaceholderCount; // live but still showing the placeholder
        U64 Uploads;
        U64 UploadedBytes;
        ThreadingThread* Workers[RENDERER_STREAM_MAX_WORKERS];
        U32 WorkerCount;
} RendererStreamingState;

static RendererStreamingState Stream;

/* Bytes of a full mip chain of a W x H RGBA8 texture. */
static U64 RendererStreamChainBytes(U32 Width, U32 Height)
{
        U64 Total = 0;

        while (Width > 1 || Height > 1)
        {
                Total += (U64)Width * Height * 4;
                if (Width > 1)
                {
                        Width >>= 1;
                }
                if (Height > 1)
                {
                        Height >>= 1;
                }
        }
        Total += (U64)Width * Height * 4;
        return Total;
}

/* The cap of a W x H file: the largest size that keeps the aspect and stays
* inside Params.MaxTextureSize. */
static void RendererStreamCapSize(U32* Width, U32* Height)
{
        U32 Largest = *Width > *Height ? *Width : *Height;
        F32 Scale = Largest > Stream.Params.MaxTextureSize ? (F32)Stream.Params.MaxTextureSize / (F32)Largest : 1.0f;

        *Width = (U32)(*Width * Scale);
        *Height = (U32)(*Height * Scale);
        if (*Width < 1)
        {
                *Width = 1;
        }
        if (*Height < 1)
        {
                *Height = 1;
        }
}

/* Decode Record->Path into the record's capped pixels (a module gp
* allocation, free with MemoryGp_Free). Returns NULL when the file is
* missing or cannot be decoded; runs on a worker thread. */
static U8* RendererStreamDecode(const RendererStreamRecord* Record)
{
        U8* Decoded;
        U8* Pixels;
        int Width;
        int Height;
        int Components;

        Decoded = stbi_load(Record->Path, &Width, &Height, &Components, 4);
        if (Decoded == NULL)
        {
                return NULL;
        }
        Pixels = (U8*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)Record->CapWidth * Record->CapHeight * 4, MemoryTagRenderer);
        if (Pixels == NULL)
        {
                stbi_image_free(Decoded);
                return NULL;
        }
        if ((U32)Width == Record->CapWidth && (U32)Height == Record->CapHeight)
        {
                memcpy(Pixels, Decoded, (USize)Record->CapWidth * Record->CapHeight * 4);
        }
        else
        {
                void* Resized = stbir_resize(Decoded, Width, Height, 0,
                        Pixels, (int)Record->CapWidth, (int)Record->CapHeight, 0,
                        STBIR_4CHANNEL, STBIR_TYPE_UINT8, STBIR_EDGE_CLAMP, STBIR_FILTER_DEFAULT);

                if (Resized == NULL)
                {
                        MemoryGp_Free(GlobalRenderer.Gp, Pixels);
                        stbi_image_free(Decoded);
                        return NULL;
                }
        }
        stbi_image_free(Decoded);
        // a resized normal map is slightly denormalized: put the unit length
        // back so the bumps keep their strength (the shader normalizes the
        // sample anyway, the direction is what is restored here)
        if (Record->NormalMap)
        {
                U8* P = Pixels;
                U64 Count = (U64)Record->CapWidth * Record->CapHeight;

                while (Count-- > 0)
                {
                        F32 X = (F32)P[0] / 255.0f * 2.0f - 1.0f;
                        F32 Y = (F32)P[1] / 255.0f * 2.0f - 1.0f;
                        F32 Z = (F32)P[2] / 255.0f * 2.0f - 1.0f;
                        F32 Length = sqrtf(X * X + Y * Y + Z * Z);

                        if (Length > 0.0000001f)
                        {
                                P[0] = (U8)((X / Length * 0.5f + 0.5f) * 255.0f);
                                P[1] = (U8)((Y / Length * 0.5f + 0.5f) * 255.0f);
                                P[2] = (U8)((Z / Length * 0.5f + 0.5f) * 255.0f);
                        }
                        P += 4;
                }
        }
        return Pixels;
}

// The cache tier

/* Look up a cached decode of the record's key; a hit is moved to the LRU
 * head. Returns NULL on a miss. Lock held. */
static RendererStreamCacheEntry* RendererStreamCacheFind(const RendererStreamRecord* Record)
{
        RendererStreamCacheEntry* Entry;

        for (Entry = Stream.CacheHead; Entry != NULL; Entry = Entry->Next)
        {
                if (strcmp(Entry->Path, Record->Path) == 0
                        && Entry->Srgb == Record->Srgb && Entry->NormalMap == Record->NormalMap
                        && Entry->Width == Record->CapWidth && Entry->Height == Record->CapHeight)
                {
                        break;
                }
        }
        if (Entry == NULL)
        {
                return NULL;
        }
        Entry->LastUse = Stream.Frame;
        if (Entry->Prev != NULL)
        {
                Entry->Prev->Next = Entry->Next;
        }
        else
        {
                Stream.CacheHead = Entry->Next;
        }
        if (Entry->Next != NULL)
        {
                Entry->Next->Prev = Entry->Prev;
        }
        else
        {
                Stream.CacheTail = Entry->Prev;
        }
        Entry->Prev = NULL;
        Entry->Next = Stream.CacheHead;
        if (Stream.CacheHead != NULL)
        {
                Stream.CacheHead->Prev = Entry;
        }
        Stream.CacheHead = Entry;
        if (Stream.CacheTail == NULL)
        {
                Stream.CacheTail = Entry;
        }
        return Entry;
}

/* Insert Pixels as the newest cache entry of the record's key and evict the
 * least recently used entries over the cache budget (the fresh entry never
 * evicts itself). Takes the ownership of Pixels. Lock held. */
static void RendererStreamCacheInsert(const RendererStreamRecord* Record, U8* Pixels)
{
        RendererStreamCacheEntry* Entry;

        if ((U64)Record->CapWidth * Record->CapHeight * 4 > Stream.Params.CacheBudgetBytes)
        {
                MemoryGp_Free(GlobalRenderer.Gp, Pixels); // too big to cache
                return;
        }
        Entry = (RendererStreamCacheEntry*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)sizeof(RendererStreamCacheEntry), MemoryTagRenderer);
        if (Entry == NULL)
        {
                MemoryGp_Free(GlobalRenderer.Gp, Pixels);
                return;
        }
        memset(Entry, 0, sizeof(*Entry));
        snprintf(Entry->Path, sizeof(Entry->Path), "%s", Record->Path);
        Entry->Pixels = Pixels;
        Entry->Width = Record->CapWidth;
        Entry->Height = Record->CapHeight;
        Entry->Srgb = Record->Srgb;
        Entry->NormalMap = Record->NormalMap;
        Entry->LastUse = Stream.Frame;
        Entry->Next = Stream.CacheHead;
        if (Stream.CacheHead != NULL)
        {
                Stream.CacheHead->Prev = Entry;
        }
        Stream.CacheHead = Entry;
        if (Stream.CacheTail == NULL)
        {
                Stream.CacheTail = Entry;
        }
        Stream.CacheBytes += (U64)Record->CapWidth * Record->CapHeight * 4;
        while (Stream.CacheBytes > Stream.Params.CacheBudgetBytes && Stream.CacheTail != NULL && Stream.CacheTail != Entry)
        {
                RendererStreamCacheEntry* Oldest = Stream.CacheTail;

                Stream.CacheTail = Oldest->Prev;
                if (Oldest->Prev != NULL)
                {
                        Oldest->Prev->Next = NULL;
                }
                else
                {
                        Stream.CacheHead = NULL;
                }
                Stream.CacheBytes -= (U64)Oldest->Width * Oldest->Height * 4;
                MemoryGp_Free(GlobalRenderer.Gp, Oldest->Pixels);
                MemoryGp_Free(GlobalRenderer.Gp, Oldest);
        }
}

// The frame pump (main thread, called by RendererFrame_Record)

void RendererStreaming_Record(RendererOutput* Output, VkCommandBuffer Command)
{
        RendererStreamResult* Batch = NULL;
        RendererStreamResult** BatchTail = &Batch;
        RendererStreamResult* Result;
        Bool First = true;
        U64 Budget;

        if (!Stream.Active || Output == NULL || Command == VK_NULL_HANDLE)
        {
                return;
        }
        ThreadingMutex_Lock(Stream.Lock);
        ++Stream.Frame;
        Budget = Stream.Params.UploadBytesPerFrame;
        // pop a batch inside the per-frame upload budget: the rest waits for
        // the next frame, so one heavy frame of decodes never hitches one
        // frame's recording. The first result always goes through, so one
        // texture larger than the whole budget cannot block the queue head
        while (Stream.ResultHead != NULL && (First || Budget >= (U64)Stream.ResultHead->Record->CapWidth * Stream.ResultHead->Record->CapHeight * 4))
        {
                Result = Stream.ResultHead;
                Stream.ResultHead = Result->Next;
                if (Stream.ResultHead == NULL)
                {
                        Stream.ResultTail = NULL;
                }
                First = false;
                if (Result->Record->State == RendererStreamStateDecoded)
                {
                        *BatchTail = Result;
                        BatchTail = &Result->Next;
                        Budget -= (U64)Result->Record->CapWidth * Result->Record->CapHeight * 4;
                }
                else
                {
                        // released while the decode ran: nobody samples it anymore
                        if (Result->Pixels != NULL)
                        {
                                MemoryGp_Free(GlobalRenderer.Gp, Result->Pixels);
                        }
                        MemoryGp_Free(GlobalRenderer.Gp, Result);
                        if (Stream.PendingCount > 0)
                        {
                                --Stream.PendingCount;
                        }
                }
        }
        ThreadingMutex_Unlock(Stream.Lock);
        while (Batch != NULL)
        {
                RendererStreamRecord* Record = Batch->Record;
                RendererStreamResult* Next = Batch->Next;

                if (RendererTexture_RecordReplace(Record->Texture, Batch->Pixels, Command, Output))
                {
                        ++Stream.Uploads;
                        Stream.UploadedBytes += (U64)Record->CapWidth * Record->CapHeight * 4;
                }
                Record->State = RendererStreamStateResident; // a failed staging keeps the placeholder, no retry loop
                ThreadingMutex_Lock(Stream.Lock);
                if (Stream.PendingCount > 0)
                {
                        --Stream.PendingCount;
                }
                ++Stream.ResidentCount;
                if (Stream.PlaceholderCount > 0)
                {
                        --Stream.PlaceholderCount;
                }
                RendererStreamCacheInsert(Record, Batch->Pixels); // owns the pixels: cached or freed
                ThreadingMutex_Unlock(Stream.Lock);
                MemoryGp_Free(GlobalRenderer.Gp, Batch);
                Batch = Next;
        }
}

// The workers

static void RendererStreamWorker(void* UserData)
{
        RENDERER_UNUSED(UserData);

        Threading_SetCurrentThreadName("texture stream");
        for (;;)
        {
                RendererStreamJob* Job = NULL;
                RendererStreamResult* Result;
                Bool Released = false;

                ThreadingMutex_Lock(Stream.Lock);
                while (Stream.JobHead == NULL && !Stream.Stopping)
                {
                        ThreadingCondition_Wait(Stream.Wake, Stream.Lock, THREADING_WAIT_INFINITE);
                }
                if (Stream.JobHead != NULL)
                {
                        Job = Stream.JobHead;
                        Stream.JobHead = Job->Next;
                        if (Stream.JobHead == NULL)
                        {
                                Stream.JobTail = NULL;
                        }
                        if (Job->Record->State != RendererStreamStateReleased)
                        {
                                Job->Record->State = RendererStreamStateDecoding;
                        }
                        else
                        {
                                // the texture was destroyed while the job waited:
                                // nobody wants the pixels anymore
                                Released = true;
                                if (Stream.PendingCount > 0)
                                {
                                        --Stream.PendingCount;
                                }
                        }
                }
                ThreadingMutex_Unlock(Stream.Lock);
                if (Job == NULL)
                {
                        return; // stopping: the join in RendererStreaming_Stop drains the rest
                }
                if (Released)
                {
                        MemoryGp_Free(GlobalRenderer.Gp, Job);
                        continue;
                }
                Result = (RendererStreamResult*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)sizeof(RendererStreamResult), MemoryTagRenderer);
                if (Result != NULL)
                {
                        memset(Result, 0, sizeof(*Result));
                        Result->Record = Job->Record;
                        Result->Pixels = RendererStreamDecode(Job->Record);
                }
                ThreadingMutex_Lock(Stream.Lock);
                ++Stream.Decodes;
                if (Job->Record->State == RendererStreamStateReleased)
                {
                        // released while the decode ran: drop the pixels
                        if (Result != NULL)
                        {
                                if (Result->Pixels != NULL)
                                {
                                        MemoryGp_Free(GlobalRenderer.Gp, Result->Pixels);
                                }
                                MemoryGp_Free(GlobalRenderer.Gp, Result);
                                Result = NULL;
                        }
                        if (Stream.PendingCount > 0)
                        {
                                --Stream.PendingCount;
                        }
                }
                else if (Result != NULL)
                {
                        Result->Next = NULL;
                        if (Result->Pixels != NULL)
                        {
                                Job->Record->State = RendererStreamStateDecoded;
                                if (Stream.ResultTail != NULL)
                                {
                                        Stream.ResultTail->Next = Result;
                                }
                                else
                                {
                                        Stream.ResultHead = Result;
                                }
                                Stream.ResultTail = Result;
                        }
                        else
                        {
                                // a failed decode resolves the request: the
                                // placeholder stays, nothing retries
                                Job->Record->State = RendererStreamStateResident;
                                if (Stream.PendingCount > 0)
                                {
                                        --Stream.PendingCount;
                                }
                                ++Stream.ResidentCount;
                                MemoryGp_Free(GlobalRenderer.Gp, Result);
                        }
                }
                else
                {
                        // the result allocation failed: the placeholder stays
                        Job->Record->State = RendererStreamStateResident;
                        if (Stream.PendingCount > 0)
                        {
                                --Stream.PendingCount;
                        }
                }
                MemoryGp_Free(GlobalRenderer.Gp, Job);
                ThreadingMutex_Unlock(Stream.Lock);
        }
}

// Public API

Bool RendererStreaming_Start(const RendererStreamingParams* Params)
{
        RendererStreamingParams Merged;
        U32 Processors;
        U32 I;

        if (!GlobalRenderer.Initialized)
        {
                return false;
        }
        if (Stream.Active)
        {
                return true;
        }
        if (!Threading_IsInitialized())
        {
                return false;
        }
        memset(&Merged, 0, sizeof(Merged));
        if (Params != NULL)
        {
                Merged = *Params;
        }
        if (Merged.MaxTextureSize == 0)
        {
                Merged.MaxTextureSize = 2048;
        }
        if (Merged.DeviceBudgetBytes == 0)
        {
                Merged.DeviceBudgetBytes = (U64)512 * 1024 * 1024;
        }
        if (Merged.CacheBudgetBytes == 0)
        {
                Merged.CacheBudgetBytes = (U64)256 * 1024 * 1024;
        }
        if (Merged.UploadBytesPerFrame == 0)
        {
                Merged.UploadBytesPerFrame = (U64)16 * 1024 * 1024;
        }
        if (Merged.WorkerCount == 0)
        {
                Processors = Threading_GetProcessorCount();
                Merged.WorkerCount = Processors / 2;
        }
        if (Merged.WorkerCount > RENDERER_STREAM_MAX_WORKERS)
        {
                Merged.WorkerCount = RENDERER_STREAM_MAX_WORKERS;
        }
        if (Merged.WorkerCount == 0)
        {
                Merged.WorkerCount = 1;
        }
        memset(&Stream, 0, sizeof(Stream));
        Stream.Params = Merged;
        Stream.Lock = ThreadingMutex_Create();
        Stream.Wake = ThreadingCondition_Create();
        if (Stream.Lock == NULL || Stream.Wake == NULL)
        {
                if (Stream.Lock != NULL)
                {
                        ThreadingMutex_Destroy(Stream.Lock);
                }
                if (Stream.Wake != NULL)
                {
                        ThreadingCondition_Destroy(Stream.Wake);
                }
                memset(&Stream, 0, sizeof(Stream));
                return false;
        }
        for (I = 0; I < Merged.WorkerCount; ++I)
        {
                ThreadingThreadParams ThreadParams;

                memset(&ThreadParams, 0, sizeof(ThreadParams));
                ThreadParams.Entry = RendererStreamWorker;
                ThreadParams.Name = "texture stream";
                Stream.Workers[I] = ThreadingThread_Create(&ThreadParams);
                if (Stream.Workers[I] != NULL)
                {
                        ++Stream.WorkerCount;
                }
        }
        if (Stream.WorkerCount == 0)
        {
                ThreadingMutex_Destroy(Stream.Lock);
                ThreadingCondition_Destroy(Stream.Wake);
                memset(&Stream, 0, sizeof(Stream));
                return false;
        }
        Stream.Active = true;
        return true;
}

void RendererStreaming_Stop()
{
        RendererStreamJob* Job;
        RendererStreamResult* Result;
        RendererStreamRecord* Record;
        RendererStreamCacheEntry* Entry;
        U32 I;

        if (!Stream.Active)
        {
                return;
        }
        ThreadingMutex_Lock(Stream.Lock);
        Stream.Stopping = 1;
        ThreadingCondition_WakeAll(Stream.Wake);
        ThreadingMutex_Unlock(Stream.Lock);
        for (I = 0; I < Stream.WorkerCount; ++I)
        {
                ThreadingThread_Join(Stream.Workers[I], THREADING_WAIT_INFINITE);
        }
        // the workers are gone: drain everything they left behind
        Job = Stream.JobHead;
        while (Job != NULL)
        {
                RendererStreamJob* Next = Job->Next;

                MemoryGp_Free(GlobalRenderer.Gp, Job);
                Job = Next;
        }
        Result = Stream.ResultHead;
        while (Result != NULL)
        {
                RendererStreamResult* Next = Result->Next;

                if (Result->Pixels != NULL)
                {
                        MemoryGp_Free(GlobalRenderer.Gp, Result->Pixels);
                }
                MemoryGp_Free(GlobalRenderer.Gp, Result);
                Result = Next;
        }
        Entry = Stream.CacheHead;
        while (Entry != NULL)
        {
                RendererStreamCacheEntry* Next = Entry->Next;

                MemoryGp_Free(GlobalRenderer.Gp, Entry->Pixels);
                MemoryGp_Free(GlobalRenderer.Gp, Entry);
                Entry = Next;
        }
        Record = Stream.Records;
        while (Record != NULL)
        {
                RendererStreamRecord* Next = Record->Next;

                MemoryGp_Free(GlobalRenderer.Gp, Record);
                Record = Next;
        }
        ThreadingMutex_Destroy(Stream.Lock);
        ThreadingCondition_Destroy(Stream.Wake);
        memset(&Stream, 0, sizeof(Stream));
}

Bool RendererStreaming_IsActive()
{
        return Stream.Active;
}

RendererTexture* RendererStreaming_RequestTexture(STR Path, Bool Srgb, Bool NormalMap)
{
        static const F32 ClearBaseColor[4] = { 0.5f, 0.5f, 0.5f, 1.0f }; // sRGB mid gray
        static const F32 ClearNormal[4] = { 128.0f / 255.0f, 128.0f / 255.0f, 1.0f, 1.0f }; // +Z
        static const F32 ClearRoughnessMetallic[4] = { 1.0f, 0.5f, 0.0f, 1.0f }; // roughness 0.5, metallic 0
        RendererStreamRecord* Record;
        RendererStreamCacheEntry* Entry;
        RendererTexture* Texture;
        int Width;
        int Height;
        int Components;
        Bool Served;

        if (!Stream.Active || !GlobalRenderer.Initialized || Path == NULL || Path[0] == '\0')
        {
                return NULL;
        }
        // the same file in the same role streams exactly once: the map
        // module shares one texture object across its materials
        ThreadingMutex_Lock(Stream.Lock);
        for (Record = Stream.Records; Record != NULL; Record = Record->Next)
        {
                if (strcmp(Record->Path, Path) == 0 && Record->Srgb == Srgb && Record->NormalMap == NormalMap
                        && Record->State != RendererStreamStateReleased)
                {
                        ThreadingMutex_Unlock(Stream.Lock);
                        return Record->Texture;
                }
        }
        ThreadingMutex_Unlock(Stream.Lock);
        // the header probe picks the cap and the placeholder size without
        // decoding the file (a full decode runs on a worker, off this thread)
        if (!stbi_info(Path, &Width, &Height, &Components))
        {
                return NULL;
        }
        Record = (RendererStreamRecord*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)sizeof(RendererStreamRecord), MemoryTagRenderer);
        if (Record == NULL)
        {
                return NULL;
        }
        memset(Record, 0, sizeof(*Record));
        snprintf(Record->Path, sizeof(Record->Path), "%s", Path);
        Record->Srgb = Srgb;
        Record->NormalMap = NormalMap;
        if (Width <= 0 || Height <= 0 || Width > 65535 || Height > 65535)
        {
                MemoryGp_Free(GlobalRenderer.Gp, Record);
                return NULL; // a bogus header must not become a 4 GiB placeholder
        }
        Record->CapWidth = (U32)Width;
        Record->CapHeight = (U32)Height;
        RendererStreamCapSize(&Record->CapWidth, &Record->CapHeight);
        // device budget adaptivity: a texture that does not fit the budget
        // halves its cap (never below the minimum) until it does, so one
        // heavy scene degrades the newest textures instead of overflowing
        Record->DeviceBytes = RendererStreamChainBytes(Record->CapWidth, Record->CapHeight);
        while (Stream.DeviceBytes + Record->DeviceBytes > Stream.Params.DeviceBudgetBytes
                && (Record->CapWidth > RENDERER_STREAM_MIN_SIZE || Record->CapHeight > RENDERER_STREAM_MIN_SIZE))
        {
                if (Record->CapWidth > RENDERER_STREAM_MIN_SIZE)
                {
                        Record->CapWidth >>= 1;
                }
                if (Record->CapHeight > RENDERER_STREAM_MIN_SIZE)
                {
                        Record->CapHeight >>= 1;
                }
                Record->DeviceBytes = RendererStreamChainBytes(Record->CapWidth, Record->CapHeight);
        }
        Texture = RendererTexture_CreatePlaceholder(Record->CapWidth, Record->CapHeight, Srgb,
                NormalMap ? ClearNormal : (Srgb ? ClearBaseColor : ClearRoughnessMetallic));
        if (Texture == NULL)
        {
                MemoryGp_Free(GlobalRenderer.Gp, Record);
                return NULL;
        }
        Record->Texture = Texture;
        Record->State = RendererStreamStateQueued;
        ThreadingMutex_Lock(Stream.Lock);
        Record->Next = Stream.Records;
        Stream.Records = Record;
        Stream.DeviceBytes += Record->DeviceBytes;
        ++Stream.PendingCount;
        ++Stream.PlaceholderCount;
        // the cache tier first: a re-request after a release skips the decode
        Served = false;
        Entry = RendererStreamCacheFind(Record);
        if (Entry != NULL)
        {
                RendererStreamResult* Result = (RendererStreamResult*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)sizeof(RendererStreamResult), MemoryTagRenderer);
                U8* Pixels = Result != NULL ? (U8*)MemoryGp_Alloc(GlobalRenderer.Gp,
                        (ISize)Record->CapWidth * Record->CapHeight * 4, MemoryTagRenderer) : NULL;

                if (Result != NULL && Pixels != NULL)
                {
                        memcpy(Pixels, Entry->Pixels, (USize)Record->CapWidth * Record->CapHeight * 4);
                        Result->Record = Record;
                        Result->Pixels = Pixels;
                        Result->Next = NULL;
                        Record->State = RendererStreamStateDecoded;
                        if (Stream.ResultTail != NULL)
                        {
                                Stream.ResultTail->Next = Result;
                        }
                        else
                        {
                                Stream.ResultHead = Result;
                        }
                        Stream.ResultTail = Result;
                        ++Stream.CacheHits;
                        Served = true;
                }
                else
                {
                        if (Result != NULL)
                        {
                                MemoryGp_Free(GlobalRenderer.Gp, Result);
                        }
                        // the copy allocation failed: decode on a worker instead
                }
        }
        if (!Served)
        {
                RendererStreamJob* Job = (RendererStreamJob*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)sizeof(RendererStreamJob), MemoryTagRenderer);

                if (Job != NULL)
                {
                        Job->Record = Record;
                        Job->Next = NULL;
                        if (Stream.JobTail != NULL)
                        {
                                Stream.JobTail->Next = Job;
                        }
                        else
                        {
                                Stream.JobHead = Job;
                        }
                        Stream.JobTail = Job;
                        ThreadingCondition_WakeOne(Stream.Wake);
                }
                else
                {
                        // the job allocation failed: the placeholder stays, the request resolves like a failed decode
                        Record->State = RendererStreamStateResident;
                        if (Stream.PendingCount > 0)
                        {
                                --Stream.PendingCount;
                        }
                        ++Stream.ResidentCount;
                        if (Stream.PlaceholderCount > 0)
                        {
                                --Stream.PlaceholderCount;
                        }
                }
        }
        ThreadingMutex_Unlock(Stream.Lock);
        return Texture;
}

void RendererStreaming_ReleaseTexture(RendererTexture* Texture)
{
        RendererStreamRecord* Record;

        if (Texture == NULL)
        {
                return;
        }
        if (Stream.Active)
        {
                ThreadingMutex_Lock(Stream.Lock);
                for (Record = Stream.Records; Record != NULL; Record = Record->Next)
                {
                        if (Record->Texture == Texture && Record->State != RendererStreamStateReleased)
                        {
                                Record->State = RendererStreamStateReleased;
                                Stream.DeviceBytes -= Record->DeviceBytes;
                                if (Stream.ResidentCount > 0)
                                {
                                        --Stream.ResidentCount;
                                }
                                if (Stream.PlaceholderCount > 0)
                                {
                                        --Stream.PlaceholderCount;
                                }
                                break;
                        }
                }
                ThreadingMutex_Unlock(Stream.Lock);
        }
        // a streamed texture destroys exactly like a plain one (the deferred
        // image retirement); the record just stops matching future requests
        // of the same file, which re-request through the cache tier
        RendererTexture_Destroy(Texture);
}

void Renderer_GetStreamingStats(RendererStreamingStats* Out)
{
        if (Out == NULL)
        {
                return;
        }
        memset(Out, 0, sizeof(*Out));
        if (!Stream.Active)
        {
                return;
        }
        Out->WorkerCount = Stream.WorkerCount;
        Out->MaxTextureSize = Stream.Params.MaxTextureSize;
        Out->DeviceBytes = Stream.DeviceBytes;
        Out->DeviceBudgetBytes = Stream.Params.DeviceBudgetBytes;
        Out->CacheBytes = Stream.CacheBytes;
        Out->CacheBudgetBytes = Stream.Params.CacheBudgetBytes;
        Out->UploadBytesPerFrame = Stream.Params.UploadBytesPerFrame;
        Out->PendingCount = Stream.PendingCount;
        Out->ResidentCount = Stream.ResidentCount;
        Out->PlaceholderCount = Stream.PlaceholderCount;
        Out->Decodes = Stream.Decodes;
        Out->CacheHits = Stream.CacheHits;
        Out->Uploads = Stream.Uploads;
        Out->UploadedBytes = Stream.UploadedBytes;
}
