/*
        RendererMemory.c - dedicated device allocations (buffers, images), the
        synchronous staging upload (buffers and textures), the deferred mesh and
        texture deletion queue, and the mesh and texture objects.
*/

#include "RendererInternal.h"

// Buffers and images

Bool RendererMemory_CreateBuffer(RendererBuffer* Out, VkDeviceSize Size, VkBufferUsageFlags Usage, VkMemoryPropertyFlags Properties)
{
        VkBufferCreateInfo BufferInfo;
        VkMemoryRequirements Requirements;
        VkMemoryAllocateInfo AllocInfo;
        VkResult Result;

        if (!GlobalRenderer.Initialized || Out == NULL || Size == 0)
        {
                return false;
        }
        memset(Out, 0, sizeof(*Out));

        memset(&BufferInfo, 0, sizeof(BufferInfo));
        BufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        BufferInfo.size = Size;
        BufferInfo.usage = Usage;
        // concurrent over the graphics and the async compute family while one
        // exists: the GI batch reads the frame's buffers from its own queue, and
        // queue ownership would ping-pong them between the two every frame
        BufferInfo.sharingMode = GlobalRenderer.SharingFamilyCount > 1 ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
        BufferInfo.queueFamilyIndexCount = GlobalRenderer.SharingFamilyCount;
        BufferInfo.pQueueFamilyIndices = GlobalRenderer.SharingFamilies;
        Result = Vk.CreateBuffer(GlobalRenderer.Device, &BufferInfo, NULL, &Out->Buffer);
        if (Result != VK_SUCCESS)
        {
                memset(Out, 0, sizeof(*Out));
                return false;
        }
        Vk.GetBufferMemoryRequirements(GlobalRenderer.Device, Out->Buffer, &Requirements);
        if (RendererCore_FindMemoryType(Requirements.memoryTypeBits, Properties) == (U32)-1)
        {
                Vk.DestroyBuffer(GlobalRenderer.Device, Out->Buffer, NULL);
                memset(Out, 0, sizeof(*Out));
                return false;
        }

        memset(&AllocInfo, 0, sizeof(AllocInfo));
        AllocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        AllocInfo.allocationSize = Requirements.size;
        AllocInfo.memoryTypeIndex = RendererCore_FindMemoryType(Requirements.memoryTypeBits, Properties);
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
        if (Buffer->Memory != VK_NULL_HANDLE)
        {
                Vk.FreeMemory(GlobalRenderer.Device, Buffer->Memory, NULL); // freed only after the buffer is gone
        }
        memset(Buffer, 0, sizeof(*Buffer));
}

Bool RendererMemory_CreateImage(RendererImage* Out, U32 Width, U32 Height, VkFormat Format, VkImageUsageFlags Usage, VkImageAspectFlags Aspect)
{
        return RendererMemory_CreateImageMips(Out, Width, Height, 1, Format, Usage, Aspect);
}

/* The 2D image creation every shape funnels through: ArrayLayers > 1 builds
 * a 2D array with a whole-array 2D_ARRAY view (the caller creates per-layer
 * views itself when it needs them, like the shadow cascades). */
static Bool RendererMemory_CreateImageEx(RendererImage* Out, U32 Width, U32 Height, U32 ArrayLayers, U32 MipLevels, VkFormat Format, VkImageUsageFlags Usage, VkImageAspectFlags Aspect, VkImageViewType ViewType)
{
        VkImageCreateInfo ImageInfo;
        VkMemoryRequirements Requirements;
        VkMemoryAllocateInfo AllocInfo;
        VkImageViewCreateInfo ViewInfo;
        VkResult Result;
        U32 MemoryType;

        if (!GlobalRenderer.Initialized || Out == NULL || Width == 0 || Height == 0 || ArrayLayers == 0 || MipLevels == 0)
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
        ImageInfo.mipLevels = MipLevels;
        ImageInfo.arrayLayers = ArrayLayers;
        ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        ImageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        ImageInfo.usage = Usage;
        // concurrent over the graphics and the async compute family while one
        // exists: the GI batch reads and writes the frame's images from its own
        // queue, and queue ownership would ping-pong them between the two
        // every frame
        ImageInfo.sharingMode = GlobalRenderer.SharingFamilyCount > 1 ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
        ImageInfo.queueFamilyIndexCount = GlobalRenderer.SharingFamilyCount;
        ImageInfo.pQueueFamilyIndices = GlobalRenderer.SharingFamilies;
        ImageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        Result = Vk.CreateImage(GlobalRenderer.Device, &ImageInfo, NULL, &Out->Image);
        if (Result != VK_SUCCESS)
        {
                memset(Out, 0, sizeof(*Out)); // the caller destroys on failure: no stale handles
                return false;
        }

        Vk.GetImageMemoryRequirements(GlobalRenderer.Device, Out->Image, &Requirements);
        MemoryType = RendererCore_FindMemoryType(Requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (MemoryType == (U32)-1)
        {
                Vk.DestroyImage(GlobalRenderer.Device, Out->Image, NULL);
                memset(Out, 0, sizeof(*Out));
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
                memset(Out, 0, sizeof(*Out));
                return false;
        }
        if (Vk.BindImageMemory(GlobalRenderer.Device, Out->Image, Out->Memory, 0) != VK_SUCCESS)
        {
                Vk.DestroyImage(GlobalRenderer.Device, Out->Image, NULL);
                Vk.FreeMemory(GlobalRenderer.Device, Out->Memory, NULL);
                memset(Out, 0, sizeof(*Out));
                return false;
        }

        memset(&ViewInfo, 0, sizeof(ViewInfo));
        ViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ViewInfo.image = Out->Image;
        ViewInfo.viewType = ViewType;
        ViewInfo.format = Format;
        ViewInfo.subresourceRange.aspectMask = Aspect;
        ViewInfo.subresourceRange.levelCount = MipLevels;
        ViewInfo.subresourceRange.layerCount = ArrayLayers;
        Result = Vk.CreateImageView(GlobalRenderer.Device, &ViewInfo, NULL, &Out->View);
        if (Result != VK_SUCCESS)
        {
                Vk.DestroyImage(GlobalRenderer.Device, Out->Image, NULL);
                Vk.FreeMemory(GlobalRenderer.Device, Out->Memory, NULL);
                memset(Out, 0, sizeof(*Out));
                return false;
        }
        Out->Format = Format;
        Out->Width = Width;
        Out->Height = Height;
        Out->MipLevels = MipLevels;
        return true;
}

/* The 3D image creation (the GI probe grids): Depth slices through one
 * whole-volume 3D view. */
static Bool RendererMemory_CreateImageEx3D(RendererImage* Out, U32 Width, U32 Height, U32 Depth, U32 MipLevels, VkFormat Format, VkImageUsageFlags Usage, VkImageAspectFlags Aspect, VkImageViewType ViewType)
{
        VkImageCreateInfo ImageInfo;
        VkMemoryRequirements Requirements;
        VkMemoryAllocateInfo AllocInfo;
        VkImageViewCreateInfo ViewInfo;
        VkResult Result;
        U32 MemoryType;

        if (!GlobalRenderer.Initialized || Out == NULL || Width == 0 || Height == 0 || Depth == 0 || MipLevels == 0)
        {
                return false;
        }
        memset(Out, 0, sizeof(*Out));

        memset(&ImageInfo, 0, sizeof(ImageInfo));
        ImageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ImageInfo.imageType = VK_IMAGE_TYPE_3D;
        ImageInfo.format = Format;
        ImageInfo.extent.width = Width;
        ImageInfo.extent.height = Height;
        ImageInfo.extent.depth = Depth;
        ImageInfo.mipLevels = MipLevels;
        ImageInfo.arrayLayers = 1;
        ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        ImageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        ImageInfo.usage = Usage;
        // concurrent over the graphics and the async compute family while one
        // exists: the GI batch reads and writes the frame's images from its own
        // queue, and queue ownership would ping-pong them between the two
        // every frame
        ImageInfo.sharingMode = GlobalRenderer.SharingFamilyCount > 1 ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
        ImageInfo.queueFamilyIndexCount = GlobalRenderer.SharingFamilyCount;
        ImageInfo.pQueueFamilyIndices = GlobalRenderer.SharingFamilies;
        ImageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        Result = Vk.CreateImage(GlobalRenderer.Device, &ImageInfo, NULL, &Out->Image);
        if (Result != VK_SUCCESS)
        {
                memset(Out, 0, sizeof(*Out)); // the caller destroys on failure: no stale handles
                return false;
        }

        Vk.GetImageMemoryRequirements(GlobalRenderer.Device, Out->Image, &Requirements);
        MemoryType = RendererCore_FindMemoryType(Requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (MemoryType == (U32)-1)
        {
                Vk.DestroyImage(GlobalRenderer.Device, Out->Image, NULL);
                memset(Out, 0, sizeof(*Out));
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
                memset(Out, 0, sizeof(*Out));
                return false;
        }
        if (Vk.BindImageMemory(GlobalRenderer.Device, Out->Image, Out->Memory, 0) != VK_SUCCESS)
        {
                Vk.DestroyImage(GlobalRenderer.Device, Out->Image, NULL);
                Vk.FreeMemory(GlobalRenderer.Device, Out->Memory, NULL);
                memset(Out, 0, sizeof(*Out));
                return false;
        }

        memset(&ViewInfo, 0, sizeof(ViewInfo));
        ViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ViewInfo.image = Out->Image;
        ViewInfo.viewType = ViewType;
        ViewInfo.format = Format;
        ViewInfo.subresourceRange.aspectMask = Aspect;
        ViewInfo.subresourceRange.levelCount = MipLevels;
        ViewInfo.subresourceRange.layerCount = 1; // the 3D view spans the depth through its extent
        Result = Vk.CreateImageView(GlobalRenderer.Device, &ViewInfo, NULL, &Out->View);
        if (Result != VK_SUCCESS)
        {
                Vk.DestroyImage(GlobalRenderer.Device, Out->Image, NULL);
                Vk.FreeMemory(GlobalRenderer.Device, Out->Memory, NULL);
                memset(Out, 0, sizeof(*Out));
                return false;
        }
        Out->Format = Format;
        Out->Width = Width;
        Out->Height = Height;
        Out->MipLevels = MipLevels;
        return true;
}

Bool RendererMemory_CreateImageMips(RendererImage* Out, U32 Width, U32 Height, U32 MipLevels, VkFormat Format, VkImageUsageFlags Usage, VkImageAspectFlags Aspect)
{
        return RendererMemory_CreateImageEx(Out, Width, Height, 1, MipLevels, Format, Usage, Aspect, VK_IMAGE_VIEW_TYPE_2D);
}

Bool RendererMemory_CreateImageArray(RendererImage* Out, U32 Width, U32 Height, U32 ArrayLayers, VkFormat Format, VkImageUsageFlags Usage, VkImageAspectFlags Aspect)
{
        return RendererMemory_CreateImageEx(Out, Width, Height, ArrayLayers, 1, Format, Usage, Aspect, VK_IMAGE_VIEW_TYPE_2D_ARRAY);
}

Bool RendererMemory_CreateImage3D(RendererImage* Out, U32 Width, U32 Height, U32 Depth, VkFormat Format, VkImageUsageFlags Usage, VkImageAspectFlags Aspect)
{
        return RendererMemory_CreateImageEx3D(Out, Width, Height, Depth, 1, Format, Usage, Aspect, VK_IMAGE_VIEW_TYPE_3D);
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

// Synchronous staging upload

static Bool RendererMemory_WaitUploadFence()
{
        return RendererCore_WaitFenceBounded(GlobalRenderer.UploadFence);
}

static Bool RendererMemory_SignalUploadFence()
{
        return RendererCore_SignalFenceBounded(GlobalRenderer.UploadFence, VK_NULL_HANDLE);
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
        // a single submit-and-wait cycle (the fence starts signaled).
        while (Total > 0)
        {
                VkBufferCopy Copies[RENDERER_UPLOAD_MAX_REGIONS * 4]; // four chunks per region per pass at most
                VkBuffer CopyDst[RENDERER_UPLOAD_MAX_REGIONS * 4]; // the region a chunk belongs to shifts once earlier regions finish
                VkDeviceSize StagingOffset = 0;
                U32 CopyCount = 0;
                Bool More = false;

                if (!RendererMemory_WaitUploadFence())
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
                for (R = 0; R < Count && CopyCount < UTILS_ARRAY_COUNT(Copies); ++R)
                {
                        VkDeviceSize RegionSize = (VkDeviceSize)Regions[R].Size;

                        while (Done[R] < RegionSize && StagingOffset < GlobalRenderer.UploadStagingSize
                                && CopyCount < UTILS_ARRAY_COUNT(Copies))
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
                                CopyDst[CopyCount] = Regions[R].Dst->Buffer;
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
                        Vk.CmdCopyBuffer(GlobalRenderer.UploadCommand, GlobalRenderer.UploadStagingBuffer, CopyDst[R], 1, &Copies[R]);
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
                if (!RendererMemory_WaitUploadFence())
                {
                        return false;
                }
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

// Deferred mesh and texture destruction

// A destroyed mesh's or texture's resources may still be referenced by the
// frame submissions that are in flight. Instead of a full device stall per
// object, the deletion is queued with a mark per live output (its submission
// serial at the queue moment) and retired once every output's frame slot
// fence waits advanced past it - see the CompletedSerial tracking in
// RendererFrame.c.

typedef struct RendererDeferredMark
{
        RendererOutput* Output;
        U32 Serial;
} RendererDeferredMark;

typedef enum RendererDeferredKind
{
        RendererDeferredKindMesh = 0, // index + vertex buffers and the material descriptor set
        RendererDeferredKindTexture = 1 // the image (with its mip chain) and the sampler
} RendererDeferredKind;

struct RendererDeferredDelete
{
        RendererDeferredKind Kind;
        RendererBuffer Buffers[2]; // mesh: index buffer, vertex buffer
        RendererImage Image; // texture
        VkSampler Sampler; // texture
        VkDescriptorSet Set; // mesh: its material set; the shared module default set is never freed individually
        VkDescriptorPool SetPool; // mesh: the pool to free the set back into (NULL with the shared default set)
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
                if (Entry->Set != VK_NULL_HANDLE && Entry->SetPool != VK_NULL_HANDLE)
                {
                        Vk.FreeDescriptorSets(GlobalRenderer.Device, Entry->SetPool, 1, &Entry->Set);
                }
                RendererMemory_DestroyBuffer(&Entry->Buffers[0]);
                RendererMemory_DestroyBuffer(&Entry->Buffers[1]);
        }
        else
        {
                Vk.DestroySampler(GlobalRenderer.Device, Entry->Sampler, NULL);
                RendererMemory_DestroyImage(&Entry->Image);
        }
        MemoryGp_Free(GlobalRenderer.Gp, Entry);
}

/* Allocate the queue entry and stamp the per-output marks. Returns NULL when
 * the allocation fails (the caller falls back to the full stall). */
static RendererDeferredDelete* RendererMemory_NewDeferred(RendererDeferredKind Kind)
{
        RendererDeferredDelete* Entry;
        RendererOutput* Output;
        ISize Size;
        U32 Count = 0;
        U32 I = 0;

        for (Output = GlobalRenderer.Outputs; Output != NULL; Output = Output->Next)
        {
                ++Count;
        }
        Size = (ISize)sizeof(RendererDeferredDelete) + (ISize)(Count > 0 ? Count - 1 : 0) * (ISize)sizeof(RendererDeferredMark);
        Entry = (RendererDeferredDelete*)MemoryGp_Alloc(GlobalRenderer.Gp, Size, MemoryTagRenderer);
        if (Entry != NULL)
        {
                memset(Entry, 0, (USize)Size);
                Entry->Kind = Kind;
                Entry->MarkCount = Count;
                for (Output = GlobalRenderer.Outputs; Output != NULL; Output = Output->Next)
                {
                        Entry->Marks[I].Output = Output;
                        Entry->Marks[I].Serial = Output->SubmissionSerial;
                        ++I;
                }
        }
        return Entry;
}

/* Queue the entry, or fall back to the full stall when the queue allocation
 * fails (slow but correct). */
static void RendererMemory_QueueDeferred(RendererDeferredDelete* Entry, RendererMesh* StallMesh, RendererTexture* StallTexture)
{
        if (Entry == NULL || ContainerArray_Push(GlobalRenderer.DeferredDeletes, &Entry) == NULL)
        {
                // the queue allocation failed: fall back to the full stall, slow but correct
                if (Entry != NULL)
                {
                        MemoryGp_Free(GlobalRenderer.Gp, Entry);
                }
                Vk.DeviceWaitIdle(GlobalRenderer.Device);
                if (StallMesh != NULL)
                {
                        if (StallMesh->MaterialSet != VK_NULL_HANDLE && StallMesh->MaterialSetPool != VK_NULL_HANDLE)
                        {
                                Vk.FreeDescriptorSets(GlobalRenderer.Device, StallMesh->MaterialSetPool, 1, &StallMesh->MaterialSet);
                        }
                        RendererMemory_DestroyBuffer(&StallMesh->IndexBuffer);
                        RendererMemory_DestroyBuffer(&StallMesh->VertexBuffer);
                }
                if (StallTexture != NULL)
                {
                        Vk.DestroySampler(GlobalRenderer.Device, StallTexture->Sampler, NULL);
                        RendererMemory_DestroyImage(&StallTexture->Image);
                }
        }
}

void RendererMemory_DeferMesh(RendererMesh* Mesh, VkDescriptorSet Set, VkDescriptorPool SetPool)
{
        RendererDeferredDelete* Entry;

        if (Mesh == NULL)
        {
                return;
        }
        Entry = RendererMemory_NewDeferred(RendererDeferredKindMesh);
        if (Entry != NULL)
        {
                Entry->Buffers[0] = Mesh->IndexBuffer;
                Entry->Buffers[1] = Mesh->VertexBuffer;
                Entry->Set = Set;
                Entry->SetPool = SetPool;
        }
        RendererMemory_QueueDeferred(Entry, Mesh, NULL);
}

void RendererMemory_DeferTexture(RendererTexture* Texture)
{
        RendererDeferredDelete* Entry;

        if (Texture == NULL)
        {
                return;
        }
        Entry = RendererMemory_NewDeferred(RendererDeferredKindTexture);
        if (Entry != NULL)
        {
                Entry->Image = Texture->Image;
                Entry->Sampler = Texture->Sampler;
        }
        RendererMemory_QueueDeferred(Entry, NULL, Texture);
}

void RendererMemory_FlushDeferred()
{
        RendererDeferredDelete** Entries;
        U32 Count;
        U32 I;

        Entries = (RendererDeferredDelete**)ContainerArray_GetBuffer(GlobalRenderer.DeferredDeletes);
        Count = ContainerArray_GetCount(GlobalRenderer.DeferredDeletes);
        for (I = 0; I < Count; ++I)
        {
                if (RendererMemory_DeferredReady(Entries[I]))
                {
                        RendererMemory_RetireDeferred(Entries[I]);
                        Entries[I] = NULL; // retired, compacted out below
                }
        }
        ContainerArray_Clear(GlobalRenderer.DeferredDeletes); // keeps the buffer, so the requeue never grows
        for (I = 0; I < Count; ++I)
        {
                if (Entries[I] != NULL) // survived this flush: requeued for a later frame
                {
                        ContainerArray_Push(GlobalRenderer.DeferredDeletes, &Entries[I]);
                }
        }
}

void RendererMemory_FlushAllDeferred()
{
        RendererDeferredDelete** Entries;
        U32 Count;
        U32 I;

        Entries = (RendererDeferredDelete**)ContainerArray_GetBuffer(GlobalRenderer.DeferredDeletes);
        Count = ContainerArray_GetCount(GlobalRenderer.DeferredDeletes);
        for (I = 0; I < Count; ++I)
        {
                RendererMemory_RetireDeferred(Entries[I]);
        }
        ContainerArray_Clear(GlobalRenderer.DeferredDeletes);
}

// Textures

// Wrap mode of a RendererTextureAddress* value (repeat for anything out of range).
static VkSamplerAddressMode RendererMemory_AddressMode(U32 Mode)
{
        if (Mode == RendererTextureAddressClampToEdge)
        {
                return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        }
        if (Mode == RendererTextureAddressMirroredRepeat)
        {
                return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        }
        return VK_SAMPLER_ADDRESS_MODE_REPEAT;
}

/* One image layout transition of a mip level range of a texture, between the
 * transfer and sampling layouts. */
static void RendererMemory_TextureBarrier(VkImageMemoryBarrier2* Barrier, VkImage Image, U32 BaseLevel, U32 LevelCount, VkImageLayout OldLayout, VkImageLayout NewLayout, VkPipelineStageFlags2 SrcStage, VkAccessFlags2 SrcAccess, VkPipelineStageFlags2 DstStage, VkAccessFlags2 DstAccess)
{
        memset(Barrier, 0, sizeof(*Barrier));
        Barrier->sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        Barrier->srcStageMask = SrcStage;
        Barrier->srcAccessMask = SrcAccess;
        Barrier->dstStageMask = DstStage;
        Barrier->dstAccessMask = DstAccess;
        Barrier->oldLayout = OldLayout;
        Barrier->newLayout = NewLayout;
        Barrier->image = Image;
        Barrier->subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        Barrier->subresourceRange.baseMipLevel = BaseLevel;
        Barrier->subresourceRange.levelCount = LevelCount;
        Barrier->subresourceRange.layerCount = 1;
}

/* Synchronously move an image's whole subresource into its working layout
 * (one submit-and-wait on the upload queue; the content is discarded - the
 * call only establishes the layout, for images a frame reads before any pass
 * of that frame writes them). Returns false on a Vulkan failure. */
Bool RendererMemory_TransitionImage(const RendererImage* Image, VkImageLayout NewLayout)
{
        VkCommandBufferBeginInfo BeginInfo;
        VkSubmitInfo SubmitInfo;
        VkImageMemoryBarrier2 Barrier;
        VkDependencyInfo Dependency;

        if (!GlobalRenderer.Initialized || Image == NULL || Image->Image == VK_NULL_HANDLE)
        {
                return false;
        }
        if (!RendererMemory_WaitUploadFence())
        {
                return false;
        }
        RendererMemory_TextureBarrier(&Barrier, Image->Image, 0, Image->MipLevels,
                VK_IMAGE_LAYOUT_UNDEFINED, NewLayout, 0, 0,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 1;
        Dependency.pImageMemoryBarriers = &Barrier;
        memset(&BeginInfo, 0, sizeof(BeginInfo));
        BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (Vk.BeginCommandBuffer(GlobalRenderer.UploadCommand, &BeginInfo) != VK_SUCCESS)
        {
                return false;
        }
        Vk.CmdPipelineBarrier2(GlobalRenderer.UploadCommand, &Dependency);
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
        return RendererMemory_WaitUploadFence();
}

/* Copy the tightly packed RGBA8 pixels into mip level 0 (row-band chunks
 * through the shared staging buffer) and build the mip chain with linear
 * blits, leaving every level in the shader read only layout. Returns false
 * on a staging or submit failure (the caller destroys the image). */
static Bool RendererMemory_UploadTextureImage(const RendererImage* Image, const U8* Pixels)
{
        VkCommandBufferBeginInfo BeginInfo;
        VkSubmitInfo SubmitInfo;
        VkImageMemoryBarrier2 Barriers[2];
        VkDependencyInfo Dependency;
        VkBufferImageCopy Copy;
        VkImageBlit Blit;
        VkDeviceSize RowBytes = (VkDeviceSize)Image->Width * 4;
        U32 RowsPerPass;
        U32 DoneRows = 0;
        U32 Level;
        Bool FirstPass = true;

        RowsPerPass = (U32)(GlobalRenderer.UploadStagingSize / RowBytes);
        if (RowsPerPass == 0)
        {
                return false; // one row exceeds the staging buffer
        }
        if (RowsPerPass > Image->Height)
        {
                RowsPerPass = Image->Height;
        }

        // (1) copy the pixel rows into level 0, one staging fill per band
        while (DoneRows < Image->Height)
        {
                U32 Rows = Image->Height - DoneRows;

                if (Rows > RowsPerPass)
                {
                        Rows = RowsPerPass;
                }
                if (!RendererMemory_WaitUploadFence())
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
                if (FirstPass)
                {
                        // the image is fresh: no previous access to synchronize against
                        RendererMemory_TextureBarrier(&Barriers[0], Image->Image, 0, Image->MipLevels,
                                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                        memset(&Dependency, 0, sizeof(Dependency));
                        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                        Dependency.imageMemoryBarrierCount = 1;
                        Dependency.pImageMemoryBarriers = &Barriers[0];
                        Vk.CmdPipelineBarrier2(GlobalRenderer.UploadCommand, &Dependency);
                        FirstPass = false;
                }
                memcpy(GlobalRenderer.UploadStagingMapped, Pixels + DoneRows * RowBytes, (USize)(Rows * RowBytes));
                memset(&Copy, 0, sizeof(Copy));
                Copy.bufferRowLength = Image->Width; // tightly packed bands of full rows
                Copy.bufferImageHeight = 0;
                Copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                Copy.imageSubresource.mipLevel = 0;
                Copy.imageSubresource.layerCount = 1;
                Copy.imageOffset.y = DoneRows;
                Copy.imageExtent.width = Image->Width;
                Copy.imageExtent.height = Rows;
                Copy.imageExtent.depth = 1;
                Vk.CmdCopyBufferToImage(GlobalRenderer.UploadCommand, GlobalRenderer.UploadStagingBuffer, Image->Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Copy);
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
                if (!RendererMemory_WaitUploadFence())
                {
                        return false;
                }
                DoneRows += Rows;
        }

        // (2) build the mip chain: each blit reads the level below it
        if (!RendererMemory_WaitUploadFence())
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
        for (Level = 1; Level < Image->MipLevels; ++Level)
        {
                U32 SourceWidth = Image->Width >> (Level - 1);
                U32 SourceHeight = Image->Height >> (Level - 1);
                U32 TargetWidth = Image->Width >> Level;
                U32 TargetHeight = Image->Height >> Level;

                // a dimension clamps at one texel, so non-square chains keep
                // blitting their shrunken side down to the last level
                if (SourceWidth == 0)
                {
                        SourceWidth = 1;
                }
                if (SourceHeight == 0)
                {
                        SourceHeight = 1;
                }
                if (TargetWidth == 0)
                {
                        TargetWidth = 1;
                }
                if (TargetHeight == 0)
                {
                        TargetHeight = 1;
                }
                RendererMemory_TextureBarrier(&Barriers[0], Image->Image, Level - 1, 1,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                memset(&Dependency, 0, sizeof(Dependency));
                Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                Dependency.imageMemoryBarrierCount = 1;
                Dependency.pImageMemoryBarriers = &Barriers[0];
                Vk.CmdPipelineBarrier2(GlobalRenderer.UploadCommand, &Dependency);
                memset(&Blit, 0, sizeof(Blit));
                Blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                Blit.srcSubresource.mipLevel = Level - 1;
                Blit.srcSubresource.layerCount = 1;
                Blit.srcOffsets[1].x = SourceWidth;
                Blit.srcOffsets[1].y = SourceHeight;
                Blit.srcOffsets[1].z = 1;
                Blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                Blit.dstSubresource.mipLevel = Level;
                Blit.dstSubresource.layerCount = 1;
                Blit.dstOffsets[1].x = TargetWidth;
                Blit.dstOffsets[1].y = TargetHeight;
                Blit.dstOffsets[1].z = 1;
                Vk.CmdBlitImage(GlobalRenderer.UploadCommand, Image->Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        Image->Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Blit, VK_FILTER_LINEAR);
        }

        // (3) every level into the sampling layout: the blitted sources above
        // the last level, the last level itself straight from the copy layout
        if (Image->MipLevels > 1)
        {
                RendererMemory_TextureBarrier(&Barriers[0], Image->Image, 0, Image->MipLevels - 1,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
                RendererMemory_TextureBarrier(&Barriers[1], Image->Image, Image->MipLevels - 1, 1,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
                memset(&Dependency, 0, sizeof(Dependency));
                Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                Dependency.imageMemoryBarrierCount = 2;
                Dependency.pImageMemoryBarriers = Barriers;
                Vk.CmdPipelineBarrier2(GlobalRenderer.UploadCommand, &Dependency);
        }
        else
        {
                RendererMemory_TextureBarrier(&Barriers[0], Image->Image, 0, 1,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
                memset(&Dependency, 0, sizeof(Dependency));
                Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                Dependency.imageMemoryBarrierCount = 1;
                Dependency.pImageMemoryBarriers = &Barriers[0];
                Vk.CmdPipelineBarrier2(GlobalRenderer.UploadCommand, &Dependency);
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
        return RendererMemory_WaitUploadFence();
}

RendererTextureHandle RendererTexture_Create(const RendererTextureParams* Params)
{
        RendererTexture* Texture;
        RendererTextureHandle Handle;
        VkSamplerCreateInfo SamplerInfo;
        U32 MipLevels = 1;
        U32 Largest;

        if (!GlobalRenderer.Initialized || Params == NULL || Params->Pixels == NULL || Params->Width == 0 || Params->Height == 0)
        {
                return RENDERER_TEXTURE_INVALID;
        }
        Largest = Params->Width > Params->Height ? Params->Width : Params->Height;
        if (Params->Mipmaps)
        {
                U32 Shift = 0;

                while ((Largest >> Shift) > 1)
                {
                        ++Shift;
                }
                MipLevels = Shift + 1;
        }
        Texture = (RendererTexture*)HandlePool_Acquire(GlobalRenderer.TexturePool, &Handle);
        if (Texture == NULL)
        {
                return RENDERER_TEXTURE_INVALID;
        }
        memset(Texture, 0, sizeof(*Texture));
        if (!RendererMemory_CreateImageMips(&Texture->Image, Params->Width, Params->Height, MipLevels,
                Params->Srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM,
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
                || !RendererMemory_UploadTextureImage(&Texture->Image, Params->Pixels))
        {
                RendererMemory_DestroyImage(&Texture->Image);
                HandlePool_Release(GlobalRenderer.TexturePool, Handle);
                return RENDERER_TEXTURE_INVALID;
        }
        memset(&SamplerInfo, 0, sizeof(SamplerInfo));
        SamplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        SamplerInfo.magFilter = Params->NearestFilter ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        SamplerInfo.minFilter = Params->NearestFilter ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        SamplerInfo.mipmapMode = Params->NearestFilter ? VK_SAMPLER_MIPMAP_MODE_NEAREST : VK_SAMPLER_MIPMAP_MODE_LINEAR;
        SamplerInfo.addressModeU = RendererMemory_AddressMode(Params->AddressModeU);
        SamplerInfo.addressModeV = RendererMemory_AddressMode(Params->AddressModeV);
        SamplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        SamplerInfo.maxLod = VK_LOD_CLAMP_NONE;
        if (Vk.CreateSampler(GlobalRenderer.Device, &SamplerInfo, NULL, &Texture->Sampler) != VK_SUCCESS)
        {
                RendererMemory_DestroyImage(&Texture->Image);
                HandlePool_Release(GlobalRenderer.TexturePool, Handle);
                return RENDERER_TEXTURE_INVALID;
        }
        return Handle;
}

void RendererTexture_Destroy(RendererTextureHandle Texture)
{
        RendererTexture* Resolved;

        if (Texture == RENDERER_TEXTURE_INVALID)
        {
                return;
        }
        Resolved = (RendererTexture*)HandlePool_Resolve(GlobalRenderer.TexturePool, Texture);
        if (Resolved == NULL)
        {
                return; // stale or already destroyed: ignored like every unknown handle
        }
        RendererMemory_DeferTexture(Resolved); // retires the image and sampler once the in-flight frames are done, no device stall
        HandlePool_Release(GlobalRenderer.TexturePool, Texture); // the slot is reusable, the deferred entry holds the resource copies
}

// Meshes

/* Resolve a texture handle for a mesh slot: a real texture stays, an invalid
 * or stale handle maps to the module default of the slot (NULL only before
 * the module finished initializing, which fails the create). */
static const RendererTexture* RendererMemory_ResolveTextureOr(RendererTextureHandle Handle, RendererTextureHandle Fallback)
{
        const RendererTexture* Resolved = (const RendererTexture*)HandlePool_Resolve(GlobalRenderer.TexturePool, Handle);

        if (Resolved != NULL)
        {
                return Resolved;
        }
        return (const RendererTexture*)HandlePool_Resolve(GlobalRenderer.TexturePool, Fallback);
}

RendererMeshHandle RendererMesh_Create(const RendererMeshParams* Params)
{
        RendererUploadRegion Regions[2];
        RendererMesh* Mesh;
        RendererMeshHandle Handle;
        const RendererTexture* AlbedoTexture;
        const RendererTexture* NormalTexture;
        const RendererTexture* MetallicRoughnessTexture;
        const RendererTexture* EmissiveTexture;
        VkDeviceSize VertexSize;
        VkDeviceSize IndexSize;
        ShaderFlags Flags;
        U32 GBufferVariant;
        U32 ForwardVariant;
        U32 ShadowVariant;
        U32 LocalShadowVariant;
        Bool Textured;

        if (!GlobalRenderer.Initialized || Params == NULL
                || Params->Vertices == NULL || Params->VertexCount == 0
                || Params->Indices == NULL || Params->IndexCount == 0)
        {
                return RENDERER_MESH_INVALID;
        }
        // the texture slots resolve against the module defaults: an invalid or
        // stale handle maps to the neutral fallback of its slot
        AlbedoTexture = RendererMemory_ResolveTextureOr(Params->BaseColorTexture, GlobalRenderer.DefaultWhiteTexture);
        MetallicRoughnessTexture = RendererMemory_ResolveTextureOr(Params->MetallicRoughnessTexture, GlobalRenderer.DefaultWhiteTexture);
        NormalTexture = RendererMemory_ResolveTextureOr(Params->NormalTexture, GlobalRenderer.DefaultNormalTexture);
        EmissiveTexture = RendererMemory_ResolveTextureOr(Params->EmissiveTexture, GlobalRenderer.DefaultWhiteTexture); // white: the emission stays the factor color
        if (AlbedoTexture == NULL || NormalTexture == NULL || MetallicRoughnessTexture == NULL || EmissiveTexture == NULL)
        {
                return RENDERER_MESH_INVALID; // the module defaults are missing (early initialization): no textured mesh yet
        }
        Textured = Params->BaseColorTexture != RENDERER_TEXTURE_INVALID
                || Params->NormalTexture != RENDERER_TEXTURE_INVALID
                || Params->MetallicRoughnessTexture != RENDERER_TEXTURE_INVALID
                || Params->EmissiveTexture != RENDERER_TEXTURE_INVALID;
        Flags = Params->Flags;
        if (Textured)
        {
                Flags |= ShaderFlagTextures;
        }
        if (Params->DoubleSided)
        {
                Flags |= ShaderFlagDoubleSided;
        }
        GBufferVariant = Shaders_ResolveVariantIndex(ShaderGBuffer, Flags);
        if (GBufferVariant == (U32)-1)
        {
                return RENDERER_MESH_INVALID; // the masked flags match no compiled G-buffer variant
        }
        ForwardVariant = (U32)-1;
        if ((Flags & ShaderFlagAlphaBlend) != 0) // the blended materials render forward, after the deferred lights
        {
                ForwardVariant = Shaders_ResolveVariantIndex(ShaderForward, Flags);
                if (ForwardVariant == (U32)-1)
                {
                        return RENDERER_MESH_INVALID; // the masked flags match no compiled forward variant
                }
        }
        // every opaque and cutout mesh casts a shadow (the cutout through its
        // alpha tested shadow variant: Blender's Alpha Hashed foliage punches
        // holes); blended glass does not. An untextured cutout casts solid:
        // its alpha is one number for the whole surface (the record drops the
        // draw when it fails the cutoff), and the shadow shader's cutout
        // variants sample the base color texture
        {
                // only the alpha tested cutout variants sample the base color:
                // a solid shadow needs neither the texture nor the cutout
                ShaderFlags ShadowFlags = Flags;

                if (!Textured || (Flags & ShaderFlagAlphaTest) == 0)
                {
                        ShadowFlags &= ~(ShaderFlagTextures | ShaderFlagAlphaTest);
                }
                ShadowVariant = (ShadowFlags & ShaderFlagAlphaBlend) != 0 ? (U32)-1
                        : Shaders_ResolveVariantIndex(ShaderShadow, ShadowFlags);
                if ((ShadowFlags & ShaderFlagAlphaBlend) == 0 && ShadowVariant == (U32)-1)
                {
                        return RENDERER_MESH_INVALID; // the masked flags match no compiled shadow variant
                }
                // the octahedral point pages resolve through the same cutout
                // logic (the same variant set as the cascades): a textured
                // opaque mesh casts solid, not skipped - the raw flags would
                // match no compiled variant of the shader. A miss only skips
                // the point page draws (the record path's guard), the mesh
                // still casts through the spot pages and the sun cascades.
                LocalShadowVariant = (ShadowFlags & ShaderFlagAlphaBlend) != 0 ? (U32)-1
                        : Shaders_ResolveVariantIndex(ShaderLocalShadow, ShadowFlags);
        }
        Mesh = (RendererMesh*)HandlePool_Acquire(GlobalRenderer.MeshPool, &Handle);
        if (Mesh == NULL)
        {
                return RENDERER_MESH_INVALID;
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
                HandlePool_Release(GlobalRenderer.MeshPool, Handle);
                return RENDERER_MESH_INVALID;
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
                HandlePool_Release(GlobalRenderer.MeshPool, Handle);
                return RENDERER_MESH_INVALID;
        }
        // the material set binds the resolved textures; an untextured mesh
        // shares the module default set (never freed individually)
        if (Textured)
        {
                if (!RendererPipeline_AllocateMaterialSet(&Mesh->MaterialSet, &Mesh->MaterialSetPool, AlbedoTexture, NormalTexture, MetallicRoughnessTexture, EmissiveTexture))
                {
                        RendererMemory_DestroyBuffer(&Mesh->IndexBuffer);
                        RendererMemory_DestroyBuffer(&Mesh->VertexBuffer);
                        HandlePool_Release(GlobalRenderer.MeshPool, Handle);
                        return RENDERER_MESH_INVALID;
                }
        }
        else
        {
                Mesh->MaterialSet = GlobalRenderer.DefaultMaterialSet;
                Mesh->MaterialSetPool = VK_NULL_HANDLE;
        }
        Mesh->IndexCount = Params->IndexCount;
        // the culling shape: an inverted box (Min > Max on an axis) marks
        // "no bounds" and an all-axes-equal box is a point (a params the
        // caller left zeroed) - both keep the sentinel and never cull; a
        // flat box (equal on one axis only) is a valid shape
        {
                Bool Unset = Params->BoundsMin[0] > Params->BoundsMax[0] || Params->BoundsMin[1] > Params->BoundsMax[1]
                        || Params->BoundsMin[2] > Params->BoundsMax[2];
                U32 K;

                for (K = 0; K < 3; ++K)
                {
                        if (Params->BoundsMin[K] != Params->BoundsMax[K])
                        {
                                break;
                        }
                }
                if (K == 3)
                {
                        Unset = true;
                }
                if (Unset)
                {
                        Mesh->BoundsMin[0] = 1.0f;
                        Mesh->BoundsMax[0] = -1.0f;
                        Mesh->BoundsMin[1] = Mesh->BoundsMin[2] = Mesh->BoundsMax[1] = Mesh->BoundsMax[2] = 0.0f;
                }
                else
                {
                        memcpy(Mesh->BoundsMin, Params->BoundsMin, sizeof(Mesh->BoundsMin));
                        memcpy(Mesh->BoundsMax, Params->BoundsMax, sizeof(Mesh->BoundsMax));
                }
        }
        if (Params->BaseColor[0] == 0.0f && Params->BaseColor[1] == 0.0f && Params->BaseColor[2] == 0.0f)
        {
                Mesh->BaseColor[0] = 1.0f;
                Mesh->BaseColor[1] = 1.0f;
                Mesh->BaseColor[2] = 1.0f;
        }
        else
        {
                Mesh->BaseColor[0] = Params->BaseColor[0];
                Mesh->BaseColor[1] = Params->BaseColor[1];
                Mesh->BaseColor[2] = Params->BaseColor[2];
        }
        Mesh->Roughness = Params->Roughness <= 0.0f ? 0.5f : (Params->Roughness > 1.0f ? 1.0f : Params->Roughness);
        Mesh->Metallic = Params->Metallic < 0.0f ? 0.0f : (Params->Metallic > 1.0f ? 1.0f : Params->Metallic);
        // emission keeps its HDR range (a strength above 1 brightens past white
        // before the tone map); only negatives clamp, black stays black
        Mesh->Emissive[0] = Params->Emissive[0] > 0.0f ? Params->Emissive[0] : 0.0f;
        Mesh->Emissive[1] = Params->Emissive[1] > 0.0f ? Params->Emissive[1] : 0.0f;
        Mesh->Emissive[2] = Params->Emissive[2] > 0.0f ? Params->Emissive[2] : 0.0f;
        Mesh->EmissiveStrength = Params->EmissiveStrength <= 0.0f ? 1.0f : Params->EmissiveStrength;
        Mesh->Alpha = Params->Alpha <= 0.0f ? 1.0f : (Params->Alpha > 1.0f ? 1.0f : Params->Alpha);
        Mesh->NormalScale = Params->NormalScale <= 0.0f ? 1.0f : (Params->NormalScale > 16.0f ? 16.0f : Params->NormalScale);
        Mesh->AlphaCutoff = Params->AlphaCutoff <= 0.0f ? 0.5f : (Params->AlphaCutoff > 1.0f ? 1.0f : Params->AlphaCutoff);
        Mesh->BaseColorTexture = Params->BaseColorTexture;
        Mesh->NormalTexture = Params->NormalTexture;
        Mesh->MetallicRoughnessTexture = Params->MetallicRoughnessTexture;
        Mesh->EmissiveTexture = Params->EmissiveTexture;
        {
                // the Mapping node uv transforms: an all-zero slot is identity
                // (a missing KHR_texture_transform leaves the fields zeroed,
                // and a zero matrix would collapse every uv to the offset)
                U32 Slot;

                for (Slot = 0; Slot < 4; ++Slot)
                {
                        const F32* In = Params->UvTransforms[Slot];

                        if (In[0] == 0.0f && In[1] == 0.0f && In[4] == 0.0f && In[5] == 0.0f)
                        {
                                Mesh->UvTransforms[Slot][0] = 1.0f;
                                Mesh->UvTransforms[Slot][1] = 0.0f;
                                Mesh->UvTransforms[Slot][2] = 0.0f;
                                Mesh->UvTransforms[Slot][3] = 0.0f;
                                Mesh->UvTransforms[Slot][4] = 0.0f;
                                Mesh->UvTransforms[Slot][5] = 1.0f;
                                Mesh->UvTransforms[Slot][6] = 0.0f;
                                Mesh->UvTransforms[Slot][7] = 0.0f;
                        }
                        else
                        {
                                memcpy(Mesh->UvTransforms[Slot], In, sizeof(F32) * 8);
                        }
                }
        }
        Mesh->Flags = Flags;
        Mesh->GBufferVariant = GBufferVariant;
        Mesh->ForwardVariant = ForwardVariant;
        Mesh->ShadowVariant = ShadowVariant;
        Mesh->LocalShadowVariant = LocalShadowVariant;
        return Handle;
}

void RendererMesh_Destroy(RendererMeshHandle Mesh)
{
        RendererMesh* Resolved;

        if (Mesh == RENDERER_MESH_INVALID)
        {
                return;
        }
        Resolved = (RendererMesh*)HandlePool_Resolve(GlobalRenderer.MeshPool, Mesh);
        if (Resolved == NULL)
        {
                return; // stale or already destroyed: ignored like every unknown handle
        }
        RendererMemory_DeferMesh(Resolved, Resolved->MaterialSet, Resolved->MaterialSetPool); // retires the buffers and the set once the in-flight frames are done, no device stall
        HandlePool_Release(GlobalRenderer.MeshPool, Mesh); // the slot is reusable, the deferred entry holds buffer copies
}
