/*
        RendererMemory.c - dedicated device allocations (buffers, images), the
        synchronous staging upload, the deferred mesh deletion queue and the
        mesh objects.
*/

#include "RendererInternal.h"

// Buffers and images

Bool RendererMemory_CreateBuffer(RendererBuffer* Out, VkDeviceSize Size, VkBufferUsageFlags Usage, VkMemoryPropertyFlags Properties)
{
        VkBufferCreateInfo BufferInfo;
        VkMemoryRequirements Requirements;
        VkMemoryAllocateInfo AllocInfo;
        VkResult Result;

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
        VkImageCreateInfo ImageInfo;
        VkMemoryRequirements Requirements;
        VkMemoryAllocateInfo AllocInfo;
        VkImageViewCreateInfo ViewInfo;
        VkResult Result;
        U32 MemoryType;

        if (!GlobalRenderer.Initialized || Out == NULL || Width == 0 || Height == 0)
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
        ImageInfo.mipLevels = 1;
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
        ViewInfo.subresourceRange.levelCount = 1;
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

// Synchronous staging upload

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

// Keep the upload fence invariant after a failed submit: an empty command
// buffer signals the fence (the frame path has RendererFrame_SignalFence for
// exactly this), so the next upload does not wait 5 s and fail.

static Bool RendererMemory_SignalUploadFence()
{
        VkCommandBufferBeginInfo BeginInfo;
        VkSubmitInfo SubmitInfo;
        VkResult Result;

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
        Vk.DeviceWaitIdle(GlobalRenderer.Device); // the scratch command buffer must not stay pending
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
        // a single submit-and-wait cycle (the fence starts signaled).
        while (Total > 0)
        {
                VkBufferCopy Copies[RENDERER_UPLOAD_MAX_REGIONS * 4]; // four chunks per region per pass at most
                U32 CopyRegion[RENDERER_UPLOAD_MAX_REGIONS * 4]; // owning region index of each copy record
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

// Deferred mesh destruction

// A destroyed mesh's buffers may still be referenced by the frame submissions
// that are in flight. Instead of a full device stall per mesh, the deletion
// is queued with a mark per live output (its submission serial at the queue
// moment) and retired once every output's frame slot fence waits advanced
// past it - see the CompletedSerial tracking in RendererFrame.c.

typedef struct RendererDeferredMark
{
        RendererOutput* Output;
        U32 Serial;
} RendererDeferredMark;

struct RendererDeferredDelete
{
        RendererBuffer Buffers[2]; // index buffer, vertex buffer
        void* Memory; // the RendererMesh allocation
        RendererDeferredDelete* Next;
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
        RendererMemory_DestroyBuffer(&Entry->Buffers[0]);
        RendererMemory_DestroyBuffer(&Entry->Buffers[1]);
        MemoryGp_Free(GlobalRenderer.Gp, Entry->Memory);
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
                RendererMemory_DestroyBuffer(&Mesh->IndexBuffer);
                RendererMemory_DestroyBuffer(&Mesh->VertexBuffer);
                MemoryGp_Free(GlobalRenderer.Gp, Mesh);
                return;
        }
        memset(Entry, 0, (USize)Size);
        Entry->Buffers[0] = Mesh->IndexBuffer;
        Entry->Buffers[1] = Mesh->VertexBuffer;
        Entry->Memory = Mesh;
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

void RendererMemory_FlushDeferred()
{
        RendererDeferredDelete* Previous = NULL;
        RendererDeferredDelete* Entry = GlobalRenderer.DeferredDeletes;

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
        U32 GBufferVariant;

        if (!GlobalRenderer.Initialized || Params == NULL
                || Params->Vertices == NULL || Params->VertexCount == 0
                || Params->Indices == NULL || Params->IndexCount == 0)
        {
                return NULL;
        }
        GBufferVariant = Shaders_ResolveVariantIndex(ShaderGBuffer, Params->Flags);
        if (GBufferVariant == (U32)-1)
        {
                return NULL; // the masked flags match no compiled G-buffer variant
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
        Mesh->Alpha = Params->Alpha <= 0.0f ? 1.0f : (Params->Alpha > 1.0f ? 1.0f : Params->Alpha);
        Mesh->Flags = Params->Flags;
        Mesh->GBufferVariant = GBufferVariant;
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
