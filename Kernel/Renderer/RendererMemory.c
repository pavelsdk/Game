/*
        RendererMemory.c - dedicated device allocations (buffers, images), the
        synchronous staging upload and the mesh objects.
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

Bool RendererMemory_Upload(const RendererBuffer* Dst, VkDeviceSize DstOffset, const void* Src, ISize Size)
{
        VkCommandBufferBeginInfo BeginInfo;
        VkSubmitInfo SubmitInfo;
        VkDeviceSize Offset = 0;

        if (!GlobalRenderer.Initialized || Dst == NULL || Dst->Buffer == VK_NULL_HANDLE || Src == NULL || Size <= 0)
        {
                return false;
        }
        while (Offset < (VkDeviceSize)Size)
        {
                VkBufferCopy Region;
                VkDeviceSize Chunk = (VkDeviceSize)Size - Offset;

                // the previous chunk must be done with the staging buffer (the fence starts signaled)
                if (!RendererMemory_WaitUploadFence())
                {
                        return false;
                }
                if (Chunk > GlobalRenderer.UploadStagingSize)
                {
                        Chunk = GlobalRenderer.UploadStagingSize;
                }
                memset(&BeginInfo, 0, sizeof(BeginInfo));
                BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
                BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                if (Vk.BeginCommandBuffer(GlobalRenderer.UploadCommand, &BeginInfo) != VK_SUCCESS)
                {
                        return false;
                }
                memcpy(GlobalRenderer.UploadStagingMapped, (const C8*)Src + Offset, (USize)Chunk);
                memset(&Region, 0, sizeof(Region));
                Region.srcOffset = 0;
                Region.dstOffset = DstOffset + Offset;
                Region.size = Chunk;
                Vk.CmdCopyBuffer(GlobalRenderer.UploadCommand, GlobalRenderer.UploadStagingBuffer, Dst->Buffer, 1, &Region);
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
                        return false;
                }
                if (!RendererMemory_WaitUploadFence())
                {
                        return false;
                }
                Offset += Chunk;
        }
        return true;
}

// Meshes

RendererMesh* RendererMesh_Create(const RendererMeshParams* Params)
{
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
                || !RendererMemory_Upload(&Mesh->VertexBuffer, 0, Params->Vertices, (ISize)VertexSize))
        {
                RendererMemory_DestroyBuffer(&Mesh->VertexBuffer);
                MemoryGp_Free(GlobalRenderer.Gp, Mesh);
                return NULL;
        }
        if (!RendererMemory_CreateBuffer(&Mesh->IndexBuffer, IndexSize,
                VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                || !RendererMemory_Upload(&Mesh->IndexBuffer, 0, Params->Indices, (ISize)IndexSize))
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
        Vk.DeviceWaitIdle(GlobalRenderer.Device);
        RendererMemory_DestroyBuffer(&Mesh->IndexBuffer);
        RendererMemory_DestroyBuffer(&Mesh->VertexBuffer);
        MemoryGp_Free(GlobalRenderer.Gp, Mesh);
}
