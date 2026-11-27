/*
        RendererMemory.c - device memory pools (buffers), dedicated images,
        the staging upload (submitted without a wait; the frame's transfer
        barrier orders the copies), the deferred mesh deletion queue and the
        mesh objects.
*/

#include "RendererInternal.h"

// Device memory pools

/* Buffers of a map share few materials - and a thousand meshes used to
* mean a thousand vkAllocateMemory calls, against the 4096 allocation
* limit most drivers enforce. Device-local buffers up to
* RENDERER_POOL_LARGE_BYTES are suballocated from shared blocks instead
* (first fit over a coalescing free list); bigger buffers and everything
* host visible keep their dedicated allocation. */

#define RENDERER_POOL_BLOCK_BYTES ((VkDeviceSize)64 * 1024 * 1024)
#define RENDERER_POOL_LARGE_BYTES ((VkDeviceSize)16 * 1024 * 1024)
#define RENDERER_POOL_MAX_BLOCKS 64

typedef struct RendererPoolRange
{
        VkDeviceSize Offset;
        VkDeviceSize Size;
} RendererPoolRange;

typedef struct RendererMemoryPoolBlock
{
        VkDeviceMemory Memory;
        U32 MemoryType;
        RendererPoolRange* Frees; // sorted by offset, coalesced
        U32 FreeCount;
        U32 FreeCapacity;
} RendererMemoryPoolBlock;

static RendererMemoryPoolBlock RendererPools[RENDERER_POOL_MAX_BLOCKS];
static U32 RendererPoolCount;

/* Insert one free range, coalescing with the neighbors. Returns false when
* the range table cannot grow (the range is then lost - the pool leaks, the
* caller fails its allocation). */

static Bool RendererPoolInsertFree(RendererMemoryPoolBlock* Block, VkDeviceSize Offset, VkDeviceSize Size)
{
        U32 I = 0;

        if (Size == 0)
        {
                return true;
        }
        while (I < Block->FreeCount && Block->Frees[I].Offset < Offset)
        {
                ++I;
        }
        if (I > 0 && Block->Frees[I - 1].Offset + Block->Frees[I - 1].Size == Offset)
        {
                Block->Frees[I - 1].Size += Size; // grows into the new range
                if (I < Block->FreeCount && Block->Frees[I - 1].Offset + Block->Frees[I - 1].Size == Block->Frees[I].Offset)
                {
                        Block->Frees[I - 1].Size += Block->Frees[I].Size; // and into the next one
                        memmove(&Block->Frees[I], &Block->Frees[I + 1], (USize)(Block->FreeCount - I - 1) * sizeof(RendererPoolRange));
                        --Block->FreeCount;
                }
                return true;
        }
        if (I < Block->FreeCount && Offset + Size == Block->Frees[I].Offset)
        {
                Block->Frees[I].Offset = Offset; // the new range grows into the next one
                Block->Frees[I].Size += Size;
                return true;
        }
        if (Block->FreeCount == Block->FreeCapacity)
        {
                U32 NewCapacity = Block->FreeCapacity ? Block->FreeCapacity * 2 : 32;
                RendererPoolRange* NewFrees = (RendererPoolRange*)MemoryGp_Alloc(GlobalRenderer.Gp,
                        (ISize)NewCapacity * (ISize)sizeof(RendererPoolRange), MemoryTagRenderer);

                if (NewFrees == NULL)
                {
                        return false;
                }
                if (Block->Frees)
                {
                        memcpy(NewFrees, Block->Frees, (USize)Block->FreeCount * sizeof(RendererPoolRange));
                        MemoryGp_Free(GlobalRenderer.Gp, Block->Frees);
                }
                Block->Frees = NewFrees;
                Block->FreeCapacity = NewCapacity;
        }
        memmove(&Block->Frees[I + 1], &Block->Frees[I], (USize)(Block->FreeCount - I) * sizeof(RendererPoolRange));
        Block->Frees[I].Offset = Offset;
        Block->Frees[I].Size = Size;
        ++Block->FreeCount;
        return true;
}

/* First fit over the sorted free list; the reserved range is Size bytes
* aligned up, the front and back remainders go back to the list. */

static Bool RendererPoolAllocRange(RendererMemoryPoolBlock* Block, VkDeviceSize Size, VkDeviceSize Align, VkDeviceSize* OutOffset)
{
        U32 I;

        for (I = 0; I < Block->FreeCount; ++I)
        {
                VkDeviceSize Start = (Block->Frees[I].Offset + Align - 1) & ~(Align - 1);
                VkDeviceSize End = Block->Frees[I].Offset + Block->Frees[I].Size;

                if (Start >= End || Start + Size > End)
                {
                        continue;
                }
                {
                        VkDeviceSize Front = Start - Block->Frees[I].Offset;
                        VkDeviceSize Back = End - (Start + Size);
                        RendererPoolRange Removed = Block->Frees[I];

                        memmove(&Block->Frees[I], &Block->Frees[I + 1], (USize)(Block->FreeCount - I - 1) * sizeof(RendererPoolRange));
                        --Block->FreeCount;
                        if (!RendererPoolInsertFree(Block, Start + Size, Back) // the back remainder first:
                                || !RendererPoolInsertFree(Block, Removed.Offset, Front)) // insert order keeps the list sorted
                        {
                                return false; // the remainders leaked; the block stays consistent
                        }
                }
                *OutOffset = Start;
                return true;
        }
        return false;
}

/* A pooled placement for a device local buffer: an existing block first, a
* fresh block (one vkAllocateMemory) when none fits. NULL when the pools
* are exhausted or the device is out of memory. */

static RendererMemoryPoolBlock* RendererPoolAcquire(U32 MemoryType, VkDeviceSize Size, VkDeviceSize Align, VkDeviceSize* OutOffset)
{
        U32 I;

        for (I = 0; I < RendererPoolCount; ++I)
        {
                if (RendererPools[I].MemoryType == MemoryType
                        && RendererPoolAllocRange(&RendererPools[I], Size, Align, OutOffset))
                {
                        return &RendererPools[I];
                }
        }
        if (RendererPoolCount >= RENDERER_POOL_MAX_BLOCKS)
        {
                return NULL;
        }
        {
                RendererMemoryPoolBlock* Block = &RendererPools[RendererPoolCount];
                VkMemoryAllocateInfo AllocInfo;

                memset(Block, 0, sizeof(*Block));
                memset(&AllocInfo, 0, sizeof(AllocInfo));
                AllocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                AllocInfo.allocationSize = RENDERER_POOL_BLOCK_BYTES;
                AllocInfo.memoryTypeIndex = MemoryType;
                if (Vk.AllocateMemory(GlobalRenderer.Device, &AllocInfo, NULL, &Block->Memory) != VK_SUCCESS)
                {
                        Block->Memory = VK_NULL_HANDLE;
                        return NULL;
                }
                Block->MemoryType = MemoryType;
                if (!RendererPoolInsertFree(Block, 0, RENDERER_POOL_BLOCK_BYTES))
                {
                        Vk.FreeMemory(GlobalRenderer.Device, Block->Memory, NULL);
                        Block->Memory = VK_NULL_HANDLE;
                        return NULL;
                }
                ++RendererPoolCount;
                RendererCore_NameObject(VK_OBJECT_TYPE_DEVICE_MEMORY, (U64)Block->Memory, "renderer buffer pool");
                if (RendererPoolAllocRange(Block, Size, Align, OutOffset))
                {
                        return Block;
                }
                return NULL; // unreachable: the fresh block is empty and Size fits the block
        }
}

void RendererMemory_DestroyPools()
{
        U32 I;

        for (I = 0; I < RendererPoolCount; ++I)
        {
                Vk.FreeMemory(GlobalRenderer.Device, RendererPools[I].Memory, NULL);
                MemoryGp_Free(GlobalRenderer.Gp, RendererPools[I].Frees);
        }
        memset(RendererPools, 0, sizeof(RendererPools));
        RendererPoolCount = 0;
}

// Buffers and images

Bool RendererMemory_CreateBuffer(RendererBuffer* Out, VkDeviceSize Size, VkBufferUsageFlags Usage, VkMemoryPropertyFlags Properties)
{
        VkBufferCreateInfo BufferInfo;
        VkMemoryRequirements Requirements;
        VkMemoryAllocateInfo AllocInfo;
        VkResult Result;
        U32 MemoryType;

        if (!GlobalRenderer.Initialized || Out == NULL || Size <= 0)
        {
                return false;
        }
        memset(Out, 0, sizeof(*Out));

        memset(&BufferInfo, 0, sizeof(BufferInfo));
        BufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        BufferInfo.size = Size;
        BufferInfo.usage = Usage;
        BufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        Result = Vk.CreateBuffer(GlobalRenderer.Device, &BufferInfo, NULL, &Out->Buffer);
        if (Result != VK_SUCCESS)
        {
                memset(Out, 0, sizeof(*Out));
                return false;
        }
        Vk.GetBufferMemoryRequirements(GlobalRenderer.Device, Out->Buffer, &Requirements);
        MemoryType = RendererCore_FindMemoryType(Requirements.memoryTypeBits, Properties);
        if (MemoryType == (U32)-1)
        {
                Vk.DestroyBuffer(GlobalRenderer.Device, Out->Buffer, NULL);
                memset(Out, 0, sizeof(*Out));
                return false;
        }

        // the pool path: plain device local buffers inside the large-buffer
        // threshold (mesh vertex and index buffers, cluster storage)
        if (Properties == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT && Requirements.size <= RENDERER_POOL_LARGE_BYTES)
        {
                RendererMemoryPoolBlock* Block = RendererPoolAcquire(MemoryType, Requirements.size, Requirements.alignment, &Out->PoolOffset);

                if (Block != NULL && Vk.BindBufferMemory(GlobalRenderer.Device, Out->Buffer, Block->Memory, Out->PoolOffset) == VK_SUCCESS)
                {
                        Out->Pool = Block;
                        Out->PoolSize = Requirements.size;
                        Out->Size = Size;
                        return true;
                }
                if (Block != NULL)
                {
                        RendererPoolInsertFree(Block, Out->PoolOffset, Requirements.size); // the bind failed: return the range
                }
                // fall through to a dedicated allocation
        }

        memset(&AllocInfo, 0, sizeof(AllocInfo));
        AllocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        AllocInfo.allocationSize = Requirements.size;
        AllocInfo.memoryTypeIndex = MemoryType;
        Result = Vk.AllocateMemory(GlobalRenderer.Device, &AllocInfo, NULL, &Out->Memory);
        if (Result != VK_SUCCESS)
        {
                Vk.DestroyBuffer(GlobalRenderer.Device, Out->Buffer, NULL);
                memset(Out, 0, sizeof(*Out));
                return false;
        }
        if (Vk.BindBufferMemory(GlobalRenderer.Device, Out->Buffer, Out->Memory, 0) != VK_SUCCESS)
        {
                Vk.DestroyBuffer(GlobalRenderer.Device, Out->Buffer, NULL);
                Vk.FreeMemory(GlobalRenderer.Device, Out->Memory, NULL);
                memset(Out, 0, sizeof(*Out));
                return false;
        }
        if ((Properties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0)
        {
                if (Vk.MapMemory(GlobalRenderer.Device, Out->Memory, 0, VK_WHOLE_SIZE, 0, &Out->Mapped) != VK_SUCCESS)
                {
                        Vk.DestroyBuffer(GlobalRenderer.Device, Out->Buffer, NULL);
                        Vk.FreeMemory(GlobalRenderer.Device, Out->Memory, NULL);
                        memset(Out, 0, sizeof(*Out));
                        return false;
                }
        }
        Out->Size = Size;
        return true;
}

void RendererMemory_DestroyBuffer(RendererBuffer* Buffer)
{
        if (Buffer == NULL)
        {
                return;
        }
        if (Buffer->Mapped)
        {
                Vk.UnmapMemory(GlobalRenderer.Device, Buffer->Memory);
        }
        if (Buffer->Buffer != VK_NULL_HANDLE)
        {
                Vk.DestroyBuffer(GlobalRenderer.Device, Buffer->Buffer, NULL);
        }
        if (Buffer->Pool != NULL)
        {
                // pooled: the buffer is gone, the range returns to its block
                // (the deferred delete queue waited out every reader already)
                RendererPoolInsertFree(Buffer->Pool, Buffer->PoolOffset, Buffer->PoolSize);
        }
        else if (Buffer->Memory != VK_NULL_HANDLE)
        {
                Vk.FreeMemory(GlobalRenderer.Device, Buffer->Memory, NULL); // freed only after the buffer is gone
        }
        memset(Buffer, 0, sizeof(*Buffer));
}

Bool RendererMemory_CreateImage(RendererImage* Out, U32 Width, U32 Height, U32 Levels, VkFormat Format, VkImageUsageFlags Usage, VkImageAspectFlags Aspect)
{
        VkImageCreateInfo ImageInfo;
        VkMemoryRequirements Requirements;
        VkMemoryAllocateInfo AllocInfo;
        VkImageViewCreateInfo ViewInfo;
        VkResult Result;
        U32 MemoryType;

        if (!GlobalRenderer.Initialized || Out == NULL || Width == 0 || Height == 0 || Levels == 0)
        {
                return false;
        }
        memset(Out, 0, sizeof(*Out));

        memset(&ImageInfo, 0, sizeof(ImageInfo));
        ImageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ImageInfo.imageType = VK_IMAGE_TYPE_2D;
        ImageInfo.format = Format;
        ImageInfo.extent.width = Width;
        ImageInfo.extent.height = Height;
        ImageInfo.extent.depth = 1;
        ImageInfo.mipLevels = Levels;
        ImageInfo.arrayLayers = 1;
        ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        ImageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        ImageInfo.usage = Usage;
        ImageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ImageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        Result = Vk.CreateImage(GlobalRenderer.Device, &ImageInfo, NULL, &Out->Image);
        if (Result != VK_SUCCESS)
        {
                return false;
        }

        Vk.GetImageMemoryRequirements(GlobalRenderer.Device, Out->Image, &Requirements);
        MemoryType = RendererCore_FindMemoryType(Requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (MemoryType == (U32)-1)
        {
                Vk.DestroyImage(GlobalRenderer.Device, Out->Image, NULL);
                return false;
        }
        memset(&AllocInfo, 0, sizeof(AllocInfo));
        AllocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        AllocInfo.allocationSize = Requirements.size;
        AllocInfo.memoryTypeIndex = MemoryType;
        Result = Vk.AllocateMemory(GlobalRenderer.Device, &AllocInfo, NULL, &Out->Memory);
        if (Result != VK_SUCCESS)
        {
                Vk.DestroyImage(GlobalRenderer.Device, Out->Image, NULL);
                return false;
        }
        if (Vk.BindImageMemory(GlobalRenderer.Device, Out->Image, Out->Memory, 0) != VK_SUCCESS)
        {
                Vk.DestroyImage(GlobalRenderer.Device, Out->Image, NULL);
                Vk.FreeMemory(GlobalRenderer.Device, Out->Memory, NULL);
                return false;
        }

        memset(&ViewInfo, 0, sizeof(ViewInfo));
        ViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ViewInfo.image = Out->Image;
        ViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ViewInfo.format = Format;
        ViewInfo.subresourceRange.aspectMask = Aspect;
        ViewInfo.subresourceRange.levelCount = Levels;
        ViewInfo.subresourceRange.layerCount = 1;
        Result = Vk.CreateImageView(GlobalRenderer.Device, &ViewInfo, NULL, &Out->View);
        if (Result != VK_SUCCESS)
        {
                Vk.DestroyImage(GlobalRenderer.Device, Out->Image, NULL);
                Vk.FreeMemory(GlobalRenderer.Device, Out->Memory, NULL);
                return false;
        }
        Out->Format = Format;
        Out->Width = Width;
        Out->Height = Height;
        Out->Levels = Levels;
        return true;
}

void RendererMemory_DestroyImage(RendererImage* Image)
{
        if (Image == NULL)
        {
                return;
        }
        if (Image->View != VK_NULL_HANDLE)
        {
                Vk.DestroyImageView(GlobalRenderer.Device, Image->View, NULL);
        }
        if (Image->Image != VK_NULL_HANDLE)
        {
                Vk.DestroyImage(GlobalRenderer.Device, Image->Image, NULL);
        }
        if (Image->Memory != VK_NULL_HANDLE)
        {
                Vk.FreeMemory(GlobalRenderer.Device, Image->Memory, NULL); // freed only after the image is gone
        }
        memset(Image, 0, sizeof(*Image));
}

// Staging upload (submitted without a wait)

/* The last upload batch may still be executing when the call returns: the
* staging buffer is only reused after the fence wait below, and the frame
* command buffer opens with a transfer barrier that makes the copies
* available to every vertex, index and shader read of the frame, whatever
* the submission boundaries. RendererFrame_SignalFence waits the pending
* batch before it reuses the upload command buffer as its scratch. The
* flag lives in the module state: the texture upload path
* (RendererTexture.c) shares the same staging machinery. */

// A lost device can leave a fence unsignaled forever, so the wait is
// bounded: on a timeout the device idle call surfaces VK_ERROR_DEVICE_LOST
// and the upload fails instead of hanging the process (the same policy as
// the frame slot wait in RendererFrame.c).

static Bool RendererMemory_WaitUploadFence()
{
        U32 Attempt;

        for (Attempt = 0; Attempt < 2; ++Attempt)
        {
                VkResult Result = Vk.WaitForFences(GlobalRenderer.Device, 1, &GlobalRenderer.UploadFence, VK_TRUE, (U64)5 * 1000 * 1000 * 1000);

                if (Result == VK_SUCCESS)
                {
                        return true;
                }
                if (Result == VK_TIMEOUT)
                {
                        if (Vk.DeviceWaitIdle(GlobalRenderer.Device) != VK_SUCCESS)
                        {
                                return false;
                        }
                        continue; // an idle device must have signaled the fence by now
                }
                return false;
        }
        return false;
}

Bool RendererMemory_WaitPendingUpload()
{
        if (!GlobalRenderer.UploadPending)
        {
                return true;
        }
        if (!RendererMemory_WaitUploadFence())
        {
                return false;
        }
        GlobalRenderer.UploadPending = false;
        return true;
}

// Keep the upload fence invariant after a failed submit: an empty command
// buffer signals the fence (the frame path has RendererFrame_SignalFence for
// exactly this), so the next upload does not wait 5 s and fail. The pending
// batch, if any, must finish first: the scratch command buffer below is the
// upload command buffer.

Bool RendererMemory_SignalUploadFence()
{
        VkCommandBufferBeginInfo BeginInfo;
        VkSubmitInfo SubmitInfo;
        VkResult Result;

        if (!RendererMemory_WaitPendingUpload())
        {
                return false;
        }
        memset(&BeginInfo, 0, sizeof(BeginInfo));
        BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (Vk.BeginCommandBuffer(GlobalRenderer.UploadCommand, &BeginInfo) != VK_SUCCESS)
        {
                return false;
        }
        if (Vk.EndCommandBuffer(GlobalRenderer.UploadCommand) != VK_SUCCESS)
        {
                return false;
        }
        memset(&SubmitInfo, 0, sizeof(SubmitInfo));
        SubmitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        SubmitInfo.commandBufferCount = 1;
        SubmitInfo.pCommandBuffers = &GlobalRenderer.UploadCommand;
        Result = Vk.QueueSubmit(GlobalRenderer.Queue, 1, &SubmitInfo, GlobalRenderer.UploadFence);
        GlobalRenderer.UploadPending = true; // the empty batch holds the fence until the next wait
        Vk.DeviceWaitIdle(GlobalRenderer.Device); // the scratch command buffer must not stay pending
        GlobalRenderer.UploadPending = false; // the idle device retired it
        return Result == VK_SUCCESS;
}

// Regions of one upload call (the vertex and index data of a mesh share a
// single submit-and-wait cycle while they fit into the staging buffer).
#define RENDERER_UPLOAD_MAX_REGIONS 8

Bool RendererMemory_UploadRegions(const RendererUploadRegion* Regions, U32 Count)
{
        VkCommandBufferBeginInfo BeginInfo;
        VkSubmitInfo SubmitInfo;
        VkDeviceSize Done[RENDERER_UPLOAD_MAX_REGIONS];
        VkDeviceSize Total = 0;
        U32 R;

        if (!GlobalRenderer.Initialized || Regions == NULL || Count == 0 || Count > RENDERER_UPLOAD_MAX_REGIONS)
        {
                return false;
        }
        memset(Done, 0, sizeof(Done));
        for (R = 0; R < Count; ++R)
        {
                if (Regions[R].Dst == NULL || Regions[R].Dst->Buffer == VK_NULL_HANDLE
                        || Regions[R].Src == NULL || Regions[R].Size <= 0)
                {
                        return false;
                }
                Total += (VkDeviceSize)Regions[R].Size;
        }

        // One pass per staging buffer fill: everything that fits is copied in
        // a single submit. The wait happens BEFORE the staging buffer is
        // reused (the previous batch must be done reading it); the submitted
        // batch itself is not waited on - the frame's transfer barrier and
        // the queue order carry it, and the next call's wait retires it.
        while (Total > 0)
        {
                VkBufferCopy Copies[RENDERER_UPLOAD_MAX_REGIONS * 4]; // four chunks per region per pass at most
                U32 CopyRegion[RENDERER_UPLOAD_MAX_REGIONS * 4]; // owning region index of each copy record
                VkDeviceSize StagingOffset = 0;
                U32 CopyCount = 0;
                Bool More = false;

                if (!RendererMemory_WaitPendingUpload())
                {
                        return false;
                }
                memset(&BeginInfo, 0, sizeof(BeginInfo));
                BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
                BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                if (Vk.BeginCommandBuffer(GlobalRenderer.UploadCommand, &BeginInfo) != VK_SUCCESS)
                {
                        return false;
                }
                for (R = 0; R < Count && CopyCount < RENDERER_ARRAY_COUNT(Copies); ++R)
                {
                        VkDeviceSize RegionSize = (VkDeviceSize)Regions[R].Size;

                        while (Done[R] < RegionSize && StagingOffset < GlobalRenderer.UploadStagingSize
                                && CopyCount < RENDERER_ARRAY_COUNT(Copies))
                        {
                                VkDeviceSize Chunk = RegionSize - Done[R];
                                VkDeviceSize Space = GlobalRenderer.UploadStagingSize - StagingOffset;

                                if (Chunk > Space)
                                {
                                        Chunk = Space;
                                }
                                memcpy((C8*)GlobalRenderer.UploadStagingMapped + StagingOffset,
                                        (const C8*)Regions[R].Src + Done[R], (USize)Chunk);
                                memset(&Copies[CopyCount], 0, sizeof(Copies[CopyCount]));
                                Copies[CopyCount].srcOffset = StagingOffset;
                                Copies[CopyCount].dstOffset = Regions[R].Offset + Done[R];
                                Copies[CopyCount].size = Chunk;
                                CopyRegion[CopyCount] = R; // the copy stays bound to its region, not to its slot
                                Done[R] += Chunk;
                                StagingOffset += Chunk;
                                Total -= Chunk;
                                ++CopyCount;
                        }
                }
                for (R = 0; R < Count; ++R)
                {
                        if (Done[R] < (VkDeviceSize)Regions[R].Size)
                        {
                                More = true; // a region larger than the staging buffer: tiled over passes
                                break;
                        }
                }
                for (R = 0; R < CopyCount; ++R)
                {
                        Vk.CmdCopyBuffer(GlobalRenderer.UploadCommand, GlobalRenderer.UploadStagingBuffer, Regions[CopyRegion[R]].Dst->Buffer, 1, &Copies[R]);
                }
                if (Vk.EndCommandBuffer(GlobalRenderer.UploadCommand) != VK_SUCCESS)
                {
                        return false;
                }
                memset(&SubmitInfo, 0, sizeof(SubmitInfo));
                SubmitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                SubmitInfo.commandBufferCount = 1;
                SubmitInfo.pCommandBuffers = &GlobalRenderer.UploadCommand;
                Vk.ResetFences(GlobalRenderer.Device, 1, &GlobalRenderer.UploadFence);
                if (Vk.QueueSubmit(GlobalRenderer.Queue, 1, &SubmitInfo, GlobalRenderer.UploadFence) != VK_SUCCESS)
                {
                        RendererMemory_SignalUploadFence();
                        return false;
                }
                GlobalRenderer.UploadPending = true; // retired by the next wait, the frame barrier covers the reads
                if (!More && Total > 0)
                {
                        return false; // unreachable: guards a stuck accounting bug from looping forever
                }
        }
        return true;
}

Bool RendererMemory_Upload(const RendererBuffer* Dst, VkDeviceSize DstOffset, const void* Src, ISize Size)
{
        RendererUploadRegion Region;

        Region.Dst = Dst;
        Region.Offset = DstOffset;
        Region.Src = Src;
        Region.Size = Size;
        return RendererMemory_UploadRegions(&Region, 1);
}

// Deferred destruction

// A destroyed mesh or texture may still be referenced by the frame submissions
// that are in flight. Instead of a full device stall per object, the deletion
// is queued with a mark per live output (its submission serial at the queue
// moment) and retired once every output's frame slot fence waits advanced
// past it - see the CompletedSerial tracking in RendererFrame.c. A mesh entry
// also retires its material descriptor set back into its pool, a texture
// entry the image and its view.

typedef enum
{
        RendererDeferredKindMesh = 0,
        RendererDeferredKindTexture = 1,
        RendererDeferredKindBuffer = 2
} RendererDeferredKind;

typedef struct RendererDeferredMark
{
        RendererOutput* Output;
        U32 Serial;
} RendererDeferredMark;

struct RendererDeferredDelete
{
        RendererDeferredDelete* Next;
        U32 Kind; // RendererDeferredKindMesh or RendererDeferredKindTexture
        RendererBuffer Buffers[2]; // mesh: index buffer, vertex buffer
        void* Memory; // the RendererMesh or RendererTexture allocation
        RendererDescriptorPool* SetPool; // mesh: the material set pool, NULL when untextured
        VkDescriptorSet Set; // mesh: the material set, VK_NULL_HANDLE when untextured
        RendererImage Image; // texture: the image and its view
        U32 MarkCount;
        RendererDeferredMark Marks[1];
};

static Bool RendererMemory_DeferredReady(RendererDeferredDelete* Entry)
{
        U32 I;

        for (I = 0; I < Entry->MarkCount; ++I)
        {
                if (Entry->Marks[I].Output->CompletedSerial < Entry->Marks[I].Serial)
                {
                        return false;
                }
        }
        return true;
}

static void RendererMemory_RetireDeferred(RendererDeferredDelete* Entry)
{
        if (Entry->Kind == RendererDeferredKindMesh)
        {
                RendererMemory_DestroyBuffer(&Entry->Buffers[0]);
                RendererMemory_DestroyBuffer(&Entry->Buffers[1]);
                if (Entry->Set != VK_NULL_HANDLE)
                {
                        RendererTexture_FreeMaterialSet(Entry->SetPool, Entry->Set);
                }
                MemoryGp_Free(GlobalRenderer.Gp, Entry->Memory);
        }
        else if (Entry->Kind == RendererDeferredKindBuffer)
        {
                RendererMemory_DestroyBuffer(&Entry->Buffers[0]);
                MemoryGp_Free(GlobalRenderer.Gp, Entry);
                return;
        }
        else
        {
                RendererMemory_DestroyImage(&Entry->Image);
                MemoryGp_Free(GlobalRenderer.Gp, Entry->Memory);
        }
        MemoryGp_Free(GlobalRenderer.Gp, Entry);
}

void RendererMemory_DeferMesh(RendererMesh* Mesh)
{
        RendererDeferredDelete* Entry;
        RendererOutput* Output;
        ISize Size;
        U32 Count = 0;
        U32 I = 0;

        if (Mesh == NULL)
        {
                return;
        }
        for (Output = GlobalRenderer.Outputs; Output != NULL; Output = Output->Next)
        {
                ++Count;
        }
        Size = (ISize)sizeof(RendererDeferredDelete) + (ISize)(Count > 0 ? Count - 1 : 0) * (ISize)sizeof(RendererDeferredMark);
        Entry = (RendererDeferredDelete*)MemoryGp_Alloc(GlobalRenderer.Gp, Size, MemoryTagRenderer);
        if (Entry == NULL)
        {
                // the queue allocation failed: fall back to the full stall, slow but correct
                Vk.DeviceWaitIdle(GlobalRenderer.Device);
                if (Mesh->MaterialSet != VK_NULL_HANDLE)
                {
                        RendererTexture_FreeMaterialSet(Mesh->MaterialPool, Mesh->MaterialSet);
                }
                RendererMemory_DestroyBuffer(&Mesh->IndexBuffer);
                RendererMemory_DestroyBuffer(&Mesh->VertexBuffer);
                MemoryGp_Free(GlobalRenderer.Gp, Mesh);
                return;
        }
        memset(Entry, 0, (USize)Size);
        Entry->Kind = RendererDeferredKindMesh;
        Entry->Buffers[0] = Mesh->IndexBuffer;
        Entry->Buffers[1] = Mesh->VertexBuffer;
        Entry->Memory = Mesh;
        Entry->SetPool = Mesh->MaterialPool;
        Entry->Set = Mesh->MaterialSet;
        Entry->MarkCount = Count;
        for (Output = GlobalRenderer.Outputs; Output != NULL; Output = Output->Next)
        {
                Entry->Marks[I].Output = Output;
                Entry->Marks[I].Serial = Output->SubmissionSerial;
                ++I;
        }
        Entry->Next = GlobalRenderer.DeferredDeletes;
        GlobalRenderer.DeferredDeletes = Entry;
}

void RendererMemory_DeferTexture(RendererTexture* Texture)
{
        RendererDeferredDelete* Entry;
        RendererOutput* Output;
        ISize Size;
        U32 Count = 0;
        U32 I = 0;

        if (Texture == NULL)
        {
                return;
        }
        for (Output = GlobalRenderer.Outputs; Output != NULL; Output = Output->Next)
        {
                ++Count;
        }
        Size = (ISize)sizeof(RendererDeferredDelete) + (ISize)(Count > 0 ? Count - 1 : 0) * (ISize)sizeof(RendererDeferredMark);
        Entry = (RendererDeferredDelete*)MemoryGp_Alloc(GlobalRenderer.Gp, Size, MemoryTagRenderer);
        if (Entry == NULL)
        {
                // the queue allocation failed: fall back to the full stall, slow but correct
                Vk.DeviceWaitIdle(GlobalRenderer.Device);
                RendererMemory_DestroyImage(&Texture->Image);
                MemoryGp_Free(GlobalRenderer.Gp, Texture);
                return;
        }
        memset(Entry, 0, (USize)Size);
        Entry->Kind = RendererDeferredKindTexture;
        Entry->Memory = Texture;
        Entry->Image = Texture->Image;
        Entry->MarkCount = Count;
        for (Output = GlobalRenderer.Outputs; Output != NULL; Output = Output->Next)
        {
                Entry->Marks[I].Output = Output;
                Entry->Marks[I].Serial = Output->SubmissionSerial;
                ++I;
        }
        Entry->Next = GlobalRenderer.DeferredDeletes;
        GlobalRenderer.DeferredDeletes = Entry;
}

void RendererMemory_DeferBuffer(const RendererBuffer* Buffer, RendererOutput* Output, U32 Serial)
{
        RendererDeferredDelete* Entry;

        if (Buffer == NULL || Output == NULL)
        {
                return;
        }
        Entry = (RendererDeferredDelete*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)sizeof(RendererDeferredDelete), MemoryTagRenderer);
        if (Entry == NULL)
        {
                // the queue allocation failed: fall back to the full stall, slow but correct
                Vk.DeviceWaitIdle(GlobalRenderer.Device);
                RendererMemory_DestroyBuffer((RendererBuffer*)Buffer);
                return;
        }
        memset(Entry, 0, sizeof(*Entry));
        Entry->Kind = RendererDeferredKindBuffer;
        Entry->Buffers[0] = *Buffer; // one mark only: the buffer's last use is Serial of Output
        Entry->MarkCount = 1;
        Entry->Marks[0].Output = Output;
        Entry->Marks[0].Serial = Serial;
        Entry->Next = GlobalRenderer.DeferredDeletes;
        GlobalRenderer.DeferredDeletes = Entry;
}

void RendererMemory_FlushDeferred()
{
        RendererDeferredDelete* Previous = NULL;
        RendererDeferredDelete* Entry = GlobalRenderer.DeferredDeletes;

        // an upload batch may still be writing a retiring mesh's buffers:
        // its fence wait is cheap when the batch already finished
        RendererMemory_WaitPendingUpload();
        while (Entry != NULL)
        {
                RendererDeferredDelete* Next = Entry->Next;

                if (RendererMemory_DeferredReady(Entry))
                {
                        RendererMemory_RetireDeferred(Entry);
                        if (Previous == NULL)
                        {
                                GlobalRenderer.DeferredDeletes = Next;
                        }
                        else
                        {
                                Previous->Next = Next;
                        }
                }
                else
                {
                        Previous = Entry;
                }
                Entry = Next;
        }
}

void RendererMemory_FlushAllDeferred()
{
        RendererDeferredDelete* Entry = GlobalRenderer.DeferredDeletes;

        RendererMemory_WaitPendingUpload(); // a pending batch may still write a retiring mesh
        while (Entry != NULL)
        {
                RendererDeferredDelete* Next = Entry->Next;

                RendererMemory_RetireDeferred(Entry);
                Entry = Next;
        }
        GlobalRenderer.DeferredDeletes = NULL;
}

// Meshes

RendererMesh* RendererMesh_Create(const RendererMeshParams* Params)
{
        RendererUploadRegion Regions[2];
        RendererMesh* Mesh;
        VkDeviceSize VertexSize;
        VkDeviceSize IndexSize;
        ShaderFlags Flags;
        U32 GBufferVariant;
        U32 ShadowVariant;

        if (!GlobalRenderer.Initialized || Params == NULL
                || Params->Vertices == NULL || Params->VertexCount == 0
                || Params->Indices == NULL || Params->IndexCount == 0)
        {
                return NULL;
        }
        // a textured material binds the material set: the Textured flag rides
        // along with any texture handle, the caller does not need to set it
        Flags = Params->Flags;
        if (Params->BaseColorTexture != NULL || Params->NormalTexture != NULL
                || Params->RoughnessMetallicTexture != NULL)
        {
                Flags |= ShaderFlagTextured;
        }
        GBufferVariant = Shaders_ResolveVariantIndex(ShaderGBuffer, Flags);
        ShadowVariant = Shaders_ResolveVariantIndex(ShaderShadow, Flags);
        if (GBufferVariant == (U32)-1 || ShadowVariant == (U32)-1)
        {
                return NULL; // the masked flags match no compiled variant
        }
        Mesh = (RendererMesh*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)sizeof(RendererMesh), MemoryTagRenderer);
        if (Mesh == NULL)
        {
                return NULL;
        }
        memset(Mesh, 0, sizeof(*Mesh));

        VertexSize = (VkDeviceSize)Params->VertexCount * sizeof(RendererVertex);
        IndexSize = (VkDeviceSize)Params->IndexCount * sizeof(U32);
        if (!RendererMemory_CreateBuffer(&Mesh->VertexBuffer, VertexSize,
                VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                || !RendererMemory_CreateBuffer(&Mesh->IndexBuffer, IndexSize,
                VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
        {
                RendererMemory_DestroyBuffer(&Mesh->IndexBuffer);
                RendererMemory_DestroyBuffer(&Mesh->VertexBuffer);
                MemoryGp_Free(GlobalRenderer.Gp, Mesh);
                return NULL;
        }
        // both uploads share one submit-and-wait cycle while they fit into the staging buffer
        Regions[0].Dst = &Mesh->VertexBuffer;
        Regions[0].Offset = 0;
        Regions[0].Src = Params->Vertices;
        Regions[0].Size = (ISize)VertexSize;
        Regions[1].Dst = &Mesh->IndexBuffer;
        Regions[1].Offset = 0;
        Regions[1].Src = Params->Indices;
        Regions[1].Size = (ISize)IndexSize;
        if (!RendererMemory_UploadRegions(Regions, 2))
        {
                RendererMemory_DestroyBuffer(&Mesh->IndexBuffer);
                RendererMemory_DestroyBuffer(&Mesh->VertexBuffer);
                MemoryGp_Free(GlobalRenderer.Gp, Mesh);
                return NULL;
        }
        Mesh->IndexCount = Params->IndexCount;
        // object space bounds of the vertices: the frame frustum cull
        // transforms them with each draw's model matrix
        Mesh->Min[0] = Mesh->Max[0] = Params->Vertices[0].Position[0];
        Mesh->Min[1] = Mesh->Max[1] = Params->Vertices[0].Position[1];
        Mesh->Min[2] = Mesh->Max[2] = Params->Vertices[0].Position[2];
        {
                U32 V;

                for (V = 1; V < Params->VertexCount; ++V)
                {
                        const F32* P = Params->Vertices[V].Position;

                        if (P[0] < Mesh->Min[0]) Mesh->Min[0] = P[0];
                        if (P[0] > Mesh->Max[0]) Mesh->Max[0] = P[0];
                        if (P[1] < Mesh->Min[1]) Mesh->Min[1] = P[1];
                        if (P[1] > Mesh->Max[1]) Mesh->Max[1] = P[1];
                        if (P[2] < Mesh->Min[2]) Mesh->Min[2] = P[2];
                        if (P[2] > Mesh->Max[2]) Mesh->Max[2] = P[2];
                }
        }
        Mesh->BaseColor[0] = Params->BaseColor[0] < 0.0f ? 1.0f : (Params->BaseColor[0] > 1.0f ? 1.0f : Params->BaseColor[0]);
        Mesh->BaseColor[1] = Params->BaseColor[1] < 0.0f ? 1.0f : (Params->BaseColor[1] > 1.0f ? 1.0f : Params->BaseColor[1]);
        Mesh->BaseColor[2] = Params->BaseColor[2] < 0.0f ? 1.0f : (Params->BaseColor[2] > 1.0f ? 1.0f : Params->BaseColor[2]);
        // a negative roughness picks the default 0.5; zero stays zero, so a
        // perfect mirror is expressible
        Mesh->Roughness = Params->Roughness < 0.0f ? 0.5f : (Params->Roughness > 1.0f ? 1.0f : Params->Roughness);
        Mesh->Metallic = Params->Metallic < 0.0f ? 0.0f : (Params->Metallic > 1.0f ? 1.0f : Params->Metallic);
        // the alpha tested variant discards below Alpha (the glTF
        // alphaCutoff); the default 0.5 keeps every texel
        Mesh->Alpha = Params->Alpha < 0.0f ? 0.5f : (Params->Alpha > 1.0f ? 1.0f : Params->Alpha);
        Mesh->Flags = Flags;
        Mesh->GBufferVariant = GBufferVariant;
        Mesh->ShadowVariant = ShadowVariant;
        if ((Flags & ShaderFlagTextured) != 0
                && !RendererTexture_CreateMaterialSet(Params->BaseColorTexture, Params->NormalTexture,
                        Params->RoughnessMetallicTexture, &Mesh->MaterialSet, &Mesh->MaterialPool))
        {
                RendererMemory_DestroyBuffer(&Mesh->IndexBuffer);
                RendererMemory_DestroyBuffer(&Mesh->VertexBuffer);
                MemoryGp_Free(GlobalRenderer.Gp, Mesh);
                return NULL; // a textured material without its descriptor set cannot render
        }
        return Mesh;
}

void RendererMesh_Destroy(RendererMesh* Mesh)
{
        if (Mesh == NULL)
        {
                return;
        }
        RendererMemory_DeferMesh(Mesh); // retired once the in-flight frames are done, no device stall
}

void RendererMesh_SetMaterialParams(RendererMesh* Mesh, const F32 BaseColor[3], F32 Roughness, F32 Metallic, F32 Alpha)
{
        if (Mesh == NULL || BaseColor == NULL)
        {
                return;
        }
        // the same clamps as RendererMesh_Create; the values are read when
        // the next frame records its pushes, so any main thread call is safe
        Mesh->BaseColor[0] = BaseColor[0] < 0.0f ? 1.0f : (BaseColor[0] > 1.0f ? 1.0f : BaseColor[0]);
        Mesh->BaseColor[1] = BaseColor[1] < 0.0f ? 1.0f : (BaseColor[1] > 1.0f ? 1.0f : BaseColor[1]);
        Mesh->BaseColor[2] = BaseColor[2] < 0.0f ? 1.0f : (BaseColor[2] > 1.0f ? 1.0f : BaseColor[2]);
        Mesh->Roughness = Roughness < 0.0f ? 0.5f : (Roughness > 1.0f ? 1.0f : Roughness);
        Mesh->Metallic = Metallic < 0.0f ? 0.0f : (Metallic > 1.0f ? 1.0f : Metallic);
        Mesh->Alpha = Alpha < 0.0f ? 0.5f : (Alpha > 1.0f ? 1.0f : Alpha);
}
