/*
        Textures.c - the texture store (see Textures.h).
*/

#include "Textures.h"

#include "../Hash/Hash.h"
#include "../Containers/Containers.h"
#include "../Utils/Utils.h"

#include <math.h>
#include <string.h>

#define STB_IMAGE_IMPLEMENTATION
#include "../ThirdParty/Stb/stb_image.h"

// The largest name copied into a record (NUL included).
#define TEXTURES_NAME_CHARS 64

// The streaming budget default (device-local bytes) and the bounds of one
// image's fair share (pixels).
#define TEXTURES_STREAMING_BUDGET_DEFAULT ((U64)3 << 30)
#define TEXTURES_SHARE_PIXELS_MIN (256u * 256u)
#define TEXTURES_SHARE_PIXELS_MAX (2048u * 2048u)

typedef struct TextureRecord
{
        U32 ReferenceCount;
        U64 ContentHash; // of the decoded RGBA8 bytes
        Bool Srgb;
        RendererTextureHandle RendererTexture;
        TextureSampler Sampler;
        C8 Name[TEXTURES_NAME_CHARS];
} TextureRecord;

typedef struct TexturesState
{
        Bool Initialized;
        U64 StreamingBudgetBytes;
        MemoryGp* Gp;
        HandlePool* Records; // TextureRecord objects, generational TextureHandle
        ContainerMap* ByContent; // content key -> TextureHandle
        ContainerArray* LiveRecords; // TextureHandle elements (a released slot holds TEXTURE_INVALID, reused by the next create)
        U32 LiveCount; // records with a reference (the live entries of LiveRecords)
        U32 ReferenceTotal; // sum of every record's reference count
} TexturesState;

static TexturesState GlobalTextures;

// Lifetime

Bool Textures_Initialize(const TexturesParams* Params)
{
        MemoryGpParams GpParams;

        if (GlobalTextures.Initialized)
        {
                return true;
        }
        if (!Memory_IsInitialized())
        {
                return false;
        }
        memset(&GlobalTextures, 0, sizeof(GlobalTextures));
        GlobalTextures.StreamingBudgetBytes = Params && Params->StreamingBudgetBytes ? Params->StreamingBudgetBytes : TEXTURES_STREAMING_BUDGET_DEFAULT;
        memset(&GpParams, 0, sizeof(GpParams));
        GpParams.Name = Params && Params->Name ? Params->Name : "textures";
        // the decode buffers are large and transient (a 2K image is 16 MiB of
        // RGBA8, a 4K is 64 MiB, every one a buddy block of the next power of
        // two), so the arena dwarfs the gp's 64 MiB default: the pages commit
        // on use, the reservation is address space only. The glTF loader
        // streams its images in small batches (a handful of decode buffers
        // alive at once), so the arena bounds the batch, not the scene
        GpParams.LargeArenaSize = Params && Params->LargeArenaSize ? Params->LargeArenaSize : (ISize)1 << 30;
        GlobalTextures.Gp = MemoryGp_Create(&GpParams);
        GlobalTextures.Records = HandlePool_Create(GlobalTextures.Gp, (ISize)sizeof(TextureRecord), 16, MemoryTagAssets);
        GlobalTextures.ByContent = ContainerMap_Create(GlobalTextures.Gp, sizeof(TextureHandle), 64, MemoryTagAssets);
        GlobalTextures.LiveRecords = ContainerArray_Create(GlobalTextures.Gp, sizeof(TextureHandle), MemoryTagAssets);
        if (GlobalTextures.Gp == NULL || GlobalTextures.Records == NULL || GlobalTextures.ByContent == NULL || GlobalTextures.LiveRecords == NULL)
        {
                Textures_Shutdown();
                return false;
        }
        GlobalTextures.Initialized = true;
        return true;
}

void Textures_Shutdown()
{
        TextureHandle* Live;
        U32 Count;
        U32 I;

        if (GlobalTextures.LiveRecords != NULL)
        {
                Live = (TextureHandle*)ContainerArray_GetBuffer(GlobalTextures.LiveRecords);
                Count = ContainerArray_GetCount(GlobalTextures.LiveRecords);
                for (I = 0; I < Count; ++I)
                {
                        TextureRecord* Record = (TextureRecord*)HandlePool_Resolve(GlobalTextures.Records, Live[I]);

                        if (Record != NULL && Record->RendererTexture != RENDERER_TEXTURE_INVALID)
                        {
                                RendererTexture_Destroy(Record->RendererTexture); // deferred retire inside the renderer
                                Record->RendererTexture = RENDERER_TEXTURE_INVALID;
                        }
                }
        }
        HandlePool_Destroy(GlobalTextures.Records);
        ContainerMap_Destroy(GlobalTextures.ByContent);
        ContainerArray_Destroy(GlobalTextures.LiveRecords);
        if (GlobalTextures.Gp != NULL)
        {
                MemoryGp_Destroy(GlobalTextures.Gp);
        }
        memset(&GlobalTextures, 0, sizeof(GlobalTextures));
}

Bool Textures_IsInitialized()
{
        return GlobalTextures.Initialized;
}

/* The effective streaming budget: the configured bytes, or the automatic
 * share of the adapter's dedicated video memory (90%, never leaving less
 * than a 512 MiB reserve for the render targets, the swapchain and the
 * desktop, floored at 1 GiB; the fixed default without dedicated memory).
 * Resolved once, at the first share query - the renderer is up by then and
 * the adapter does not change mid-run. The budget is a downscale target
 * (the share math bounds the bytes a scene's set actually uploads), not a
 * runtime allocation limit, so a full budget sharpens textures without
 * stalling the GPU. */
static U64 Textures_StreamingBudget()
{
        if (GlobalTextures.StreamingBudgetBytes == 0)
        {
                RendererAdapter Adapter;

                Renderer_GetAdapter(&Adapter);
                if (Adapter.DedicatedVideoBytes > 0)
                {
                        U64 Budget = Adapter.DedicatedVideoBytes * 90 / 100;
                        U64 Reserve = (U64)512 << 20; // the renderer's targets and the desktop's share

                        if (Budget > Adapter.DedicatedVideoBytes - Reserve)
                        {
                                Budget = Adapter.DedicatedVideoBytes - Reserve;
                        }
                        if (Budget < ((U64)1 << 30))
                        {
                                Budget = (U64)1 << 30;
                        }
                        GlobalTextures.StreamingBudgetBytes = Budget;
                }
                else
                {
                        GlobalTextures.StreamingBudgetBytes = TEXTURES_STREAMING_BUDGET_DEFAULT; // shared memory: the fixed default
                }
        }
        return GlobalTextures.StreamingBudgetBytes;
}

// The streaming share of the budget (see Textures_GetStreamingSharePixels)

U32 Textures_GetStreamingSharePixels(U32 ImageCount)
{
        U64 Share;

        if (!GlobalTextures.Initialized || ImageCount == 0)
        {
                return TEXTURES_SHARE_PIXELS_MAX;
        }
        Share = Textures_StreamingBudget() * 3 / 16 / ImageCount; // RGBA8 plus the full mip chain: 4 * 4/3 bytes per pixel
        if (Share < TEXTURES_SHARE_PIXELS_MIN)
        {
                return TEXTURES_SHARE_PIXELS_MIN;
        }
        if (Share > TEXTURES_SHARE_PIXELS_MAX)
        {
                return TEXTURES_SHARE_PIXELS_MAX;
        }
        return (U32)Share;
}

/* Area-average downscale of an RGBA8 image: every destination pixel averages
 * its source rectangle exactly over integer pixels, no interpolation
 * weights, so channels keep their meaning (normals stay normals). */
static void TexturesDownscale(const U8* Source, U32 SourceWidth, U32 SourceHeight, U8* Destination, U32 DestinationWidth, U32 DestinationHeight)
{
        U32 Y;

        for (Y = 0; Y < DestinationHeight; ++Y)
        {
                U32 SourceY0 = Y * SourceHeight / DestinationHeight;
                U32 SourceY1 = (Y + 1) * SourceHeight / DestinationHeight;
                U32 X;

                if (SourceY1 <= SourceY0)
                {
                        SourceY1 = SourceY0 + 1; // a one-pixel-tall destination row never divides to zero
                }
                for (X = 0; X < DestinationWidth; ++X)
                {
                        U32 SourceX0 = X * SourceWidth / DestinationWidth;
                        U32 SourceX1 = (X + 1) * SourceWidth / DestinationWidth;
                        U32 Sums[4];
                        U64 Samples = 0;
                        U32 SourceY;
                        U32 SourceX;
                        U32 Channel;

                        if (SourceX1 <= SourceX0)
                        {
                                SourceX1 = SourceX0 + 1;
                        }
                        Sums[0] = Sums[1] = Sums[2] = Sums[3] = 0;
                        for (SourceY = SourceY0; SourceY < SourceY1; ++SourceY)
                        {
                                const U8* Row = Source + (((U64)SourceY * SourceWidth) + SourceX0) * 4;

                                for (SourceX = SourceX0; SourceX < SourceX1; ++SourceX)
                                {
                                        Sums[0] += Row[0];
                                        Sums[1] += Row[1];
                                        Sums[2] += Row[2];
                                        Sums[3] += Row[3];
                                        Samples += 1;
                                        Row += 4;
                                }
                        }
                        for (Channel = 0; Channel < 4; ++Channel)
                        {
                                *Destination++ = (U8)(Sums[Channel] / Samples);
                        }
                }
        }
}

// Decode (worker thread safe)

Bool Textures_Decode(const void* SourceData, ISize SourceSize, U32 MaxPixels, TexturePixels* OutPixels)
{
        ISize Bytes;
        U8* Pixels;
        int Width;
        int Height;
        int Channels;

        if (OutPixels == NULL)
        {
                return false;
        }
        memset(OutPixels, 0, sizeof(*OutPixels));
        if (SourceData == NULL || SourceSize <= 0 || !GlobalTextures.Initialized)
        {
                return false;
        }
        // stb_image's scratch allocations are CRT internal and balanced before
        // the call returns; the long-lived pixel buffer below is the only
        // allocation that outlives the decode, so it goes through the module gp
        Pixels = (U8*)stbi_load_from_memory((const stbi_uc*)SourceData, (int)SourceSize, &Width, &Height, &Channels, 4);
        if (Pixels == NULL || Width <= 0 || Height <= 0)
        {
                return false;
        }
        if (MaxPixels > 0 && (U64)Width * (U64)Height > (U64)MaxPixels)
        {
                // the streaming share: the decode downscales to the share, so
                // neither the decode buffer nor the device texture ever holds
                // the oversize image
                F64 Scale = sqrt((F64)(U64)MaxPixels / ((F64)Width * (F64)Height));
                U32 ScaledWidth = (U32)((F64)Width * Scale);
                U32 ScaledHeight;

                if (ScaledWidth < 1)
                {
                        ScaledWidth = 1;
                }
                ScaledHeight = (U32)((U64)MaxPixels / ScaledWidth);
                if (ScaledHeight < 1)
                {
                        ScaledHeight = 1;
                }
                Bytes = (ISize)ScaledWidth * ScaledHeight * 4;
                OutPixels->Data = (U8*)MemoryGp_Alloc(GlobalTextures.Gp, Bytes, MemoryTagAssets);
                if (OutPixels->Data == NULL)
                {
                        STBI_FREE(Pixels);
                        return false;
                }
                TexturesDownscale(Pixels, (U32)Width, (U32)Height, OutPixels->Data, ScaledWidth, ScaledHeight);
                STBI_FREE(Pixels);
                OutPixels->Width = ScaledWidth;
                OutPixels->Height = ScaledHeight;
                OutPixels->ContentHash = Hash_Data64(OutPixels->Data, Bytes);
                return true;
        }
        Bytes = (ISize)Width * Height * 4;
        OutPixels->Data = (U8*)MemoryGp_Alloc(GlobalTextures.Gp, Bytes, MemoryTagAssets);
        if (OutPixels->Data == NULL)
        {
                STBI_FREE(Pixels);
                return false;
        }
        memcpy(OutPixels->Data, Pixels, (USize)Bytes);
        STBI_FREE(Pixels);
        OutPixels->Width = (U32)Width;
        OutPixels->Height = (U32)Height;
        OutPixels->ContentHash = Hash_Data64(OutPixels->Data, Bytes);
        return true;
}

void Textures_FreePixels(TexturePixels* Pixels)
{
        if (Pixels == NULL || Pixels->Data == NULL)
        {
                return;
        }
        MemoryGp_Free(GlobalTextures.Gp, Pixels->Data);
        memset(Pixels, 0, sizeof(*Pixels));
}

// Records (main thread only)

/* The content key of a decode: the pixel hash, the color space role and
 * the sampler shape (the same pixels with another wrap or filter mode are a
 * distinct renderer texture). */
static U64 Textures_ContentKey(U64 ContentHash, Bool Srgb, const TextureSampler* Sampler)
{
        U64 Fields[4];

        Fields[0] = ContentHash;
        Fields[1] = Srgb ? 1 : 0;
        Fields[2] = ((U64)Sampler->NearestFilter << 32) | (U64)Sampler->AddressModeU;
        Fields[3] = (U64)Sampler->AddressModeV;
        return Hash_Data64(Fields, sizeof(Fields));
}

/* The live-record slot of a fresh create: a released slot when one exists,
 * a pushed one otherwise. Returns -1 when the slot cannot be found. */
static I32 Textures_FindFreeSlot()
{
        TextureHandle* Live = (TextureHandle*)ContainerArray_GetBuffer(GlobalTextures.LiveRecords);
        U32 Count = ContainerArray_GetCount(GlobalTextures.LiveRecords);
        U32 I;

        for (I = 0; I < Count; ++I)
        {
                if (Live[I] == TEXTURE_INVALID)
                {
                        return (ISize)I;
                }
        }
        return -1;
}

TextureHandle Textures_Create(const TextureParams* Params)
{
        TextureRecord* Record;
        TextureHandle Handle;
        TextureHandle Existing;
        U64 Key;
        RendererTextureParams RendererArguments;
        ISize Slot;

        if (!GlobalTextures.Initialized || Params == NULL || Params->Pixels.Data == NULL
                || Params->Pixels.Width == 0 || Params->Pixels.Height == 0 || !Renderer_IsInitialized())
        {
                return TEXTURE_INVALID;
        }
        Key = Textures_ContentKey(Params->Pixels.ContentHash, Params->Srgb, &Params->Sampler);
        if (Key != 0)
        {
                Existing = TEXTURE_INVALID;
                TextureHandle* Mapped = (TextureHandle*)ContainerMap_Find(GlobalTextures.ByContent, Key);
                if (Mapped != NULL)
                {
                        Existing = *Mapped;
                }
                Record = (TextureRecord*)HandlePool_Resolve(GlobalTextures.Records, Existing);
                if (Record != NULL && Record->ContentHash == Params->Pixels.ContentHash && Record->Srgb == Params->Srgb
                        && Record->Sampler.NearestFilter == Params->Sampler.NearestFilter
                        && Record->Sampler.AddressModeU == Params->Sampler.AddressModeU
                        && Record->Sampler.AddressModeV == Params->Sampler.AddressModeV)
                {
                        ++Record->ReferenceCount;
                        ++GlobalTextures.ReferenceTotal;
                        return Existing;
                }
                // a genuine hash collision (different content, same key): fall
                // through to a fresh record without touching the map entry
        }
        memset(&RendererArguments, 0, sizeof(RendererArguments));
        RendererArguments.Pixels = Params->Pixels.Data;
        RendererArguments.Width = Params->Pixels.Width;
        RendererArguments.Height = Params->Pixels.Height;
        RendererArguments.Srgb = Params->Srgb;
        RendererArguments.Mipmaps = Params->Mipmaps;
        RendererArguments.NearestFilter = Params->Sampler.NearestFilter;
        RendererArguments.AddressModeU = Params->Sampler.AddressModeU;
        RendererArguments.AddressModeV = Params->Sampler.AddressModeV;
        Record = (TextureRecord*)HandlePool_Acquire(GlobalTextures.Records, &Handle);
        if (Record == NULL)
        {
                return TEXTURE_INVALID;
        }
        Record->RendererTexture = RendererTexture_Create(&RendererArguments);
        if (Record->RendererTexture == RENDERER_TEXTURE_INVALID)
        {
                HandlePool_Release(GlobalTextures.Records, Handle);
                return TEXTURE_INVALID;
        }
        Record->ReferenceCount = 1;
        Record->ContentHash = Params->Pixels.ContentHash;
        Record->Srgb = Params->Srgb;
        Record->Sampler = Params->Sampler;
        Utils_CopyString(Record->Name, Params->Name != NULL ? Params->Name : "", (ISize)sizeof(Record->Name));
        Slot = Textures_FindFreeSlot();
        if (Slot >= 0)
        {
                *(TextureHandle*)ContainerArray_Get(GlobalTextures.LiveRecords, (U32)Slot) = Handle;
        }
        else if (ContainerArray_Push(GlobalTextures.LiveRecords, &Handle) == NULL)
        {
                RendererTexture_Destroy(Record->RendererTexture);
                HandlePool_Release(GlobalTextures.Records, Handle);
                return TEXTURE_INVALID;
        }
        if (Key != 0)
        {
                ContainerMap_Insert(GlobalTextures.ByContent, Key, &Handle);
        }
        ++GlobalTextures.LiveCount;
        ++GlobalTextures.ReferenceTotal;
        return Handle;
}

TextureHandle Textures_Retain(TextureHandle Texture)
{
        TextureRecord* Record = (TextureRecord*)HandlePool_Resolve(GlobalTextures.Records, Texture);

        if (Record == NULL)
        {
                return TEXTURE_INVALID;
        }
        ++Record->ReferenceCount;
        ++GlobalTextures.ReferenceTotal;
        return Texture;
}

void Textures_Release(TextureHandle Texture)
{
        TextureRecord* Record = (TextureRecord*)HandlePool_Resolve(GlobalTextures.Records, Texture);
        U64 Key;

        if (Record == NULL)
        {
                return;
        }
        if (Record->ReferenceCount > 1)
        {
                --Record->ReferenceCount;
                --GlobalTextures.ReferenceTotal;
                return;
        }
        Key = Textures_ContentKey(Record->ContentHash, Record->Srgb, &Record->Sampler);
        if (Key != 0)
        {
                ContainerMap_Remove(GlobalTextures.ByContent, Key);
        }
        RendererTexture_Destroy(Record->RendererTexture); // deferred retire inside the renderer
        {
                TextureHandle* Live = (TextureHandle*)ContainerArray_GetBuffer(GlobalTextures.LiveRecords);
                U32 Count = ContainerArray_GetCount(GlobalTextures.LiveRecords);
                U32 I;

                for (I = 0; I < Count; ++I)
                {
                        if (Live[I] == Texture)
                        {
                                Live[I] = TEXTURE_INVALID; // a tombstone the next create reuses
                                break;
                        }
                }
        }
        HandlePool_Release(GlobalTextures.Records, Texture);
        --GlobalTextures.LiveCount;
        --GlobalTextures.ReferenceTotal;
}

RendererTextureHandle Textures_GetRendererTexture(TextureHandle Texture)
{
        TextureRecord* Record = (TextureRecord*)HandlePool_Resolve(GlobalTextures.Records, Texture);

        if (Record == NULL)
        {
                return RENDERER_TEXTURE_INVALID;
        }
        return Record->RendererTexture;
}

STR Textures_GetName(TextureHandle Texture)
{
        TextureRecord* Record = (TextureRecord*)HandlePool_Resolve(GlobalTextures.Records, Texture);

        if (Record == NULL)
        {
                return NULL;
        }
        return Record->Name;
}

void Textures_GetStats(TexturesStats* Out)
{
        if (Out == NULL)
        {
                return;
        }
        Out->TextureCount = GlobalTextures.Initialized ? GlobalTextures.LiveCount : 0;
        Out->ReferenceCount = GlobalTextures.Initialized ? GlobalTextures.ReferenceTotal : 0;
}
