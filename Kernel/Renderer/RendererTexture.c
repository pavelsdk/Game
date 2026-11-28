/*
        RendererTexture.c - material textures: the RGBA8 upload with device
        generated mipmaps, the shared material sampler, the material
        descriptor sets of textured meshes and the module default textures.
*/

#include "RendererInternal.h"

// Sets per chunk of the material descriptor pool chain.
#define RENDERER_TEXTURE_POOL_SETS 256

// Anisotropy cap of the shared material sampler (drivers report 16 today).
#define RENDERER_TEXTURE_MAX_ANISOTROPY 16.0f

struct RendererDescriptorPool
{
        VkDescriptorPool Pool;
        U32 Used; // sets handed out of this chunk
        U32 Capacity; // sets of this chunk
        RendererDescriptorPool* Next;
};

// One image barrier (aspect color, one layer, the given mip range).
static void RendererTextureBarrier(VkCommandBuffer Command, VkImage Image, U32 BaseLevel, U32 LevelCount,
        VkPipelineStageFlags2 SrcStage, VkAccessFlags2 SrcAccess, VkPipelineStageFlags2 DstStage, VkAccessFlags2 DstAccess,
        VkImageLayout OldLayout, VkImageLayout NewLayout)
{
        VkImageMemoryBarrier2 Barrier;
        VkDependencyInfo Dependency;

        memset(&Barrier, 0, sizeof(Barrier));
        Barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        Barrier.srcStageMask = SrcStage;
        Barrier.srcAccessMask = SrcAccess;
        Barrier.dstStageMask = DstStage;
        Barrier.dstAccessMask = DstAccess;
        Barrier.oldLayout = OldLayout;
        Barrier.newLayout = NewLayout;
        Barrier.image = Image;
        Barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        Barrier.subresourceRange.baseMipLevel = BaseLevel;
        Barrier.subresourceRange.levelCount = LevelCount;
        Barrier.subresourceRange.layerCount = 1;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 1;
        Dependency.pImageMemoryBarriers = &Barrier;
        Vk.CmdPipelineBarrier2(Command, &Dependency);
}

static U32 RendererTextureLevelSize(U32 Size, U32 Level)
{
        while (Level > 0 && Size > 1)
        {
                Size >>= 1;
                --Level;
        }
        return Size;
}

static U32 RendererTextureLevelCount(U32 Width, U32 Height)
{
        U32 Levels = 1;

        while (Width > 1 || Height > 1)
        {
                if (Width > 1)
                {
                        Width >>= 1;
                }
                if (Height > 1)
                {
                        Height >>= 1;
                }
                ++Levels;
        }
        return Levels;
}

/* Upload level 0 row chunked through the module staging buffer (submits
 * without a wait, the same contract as the mesh uploads); the final chunk
 * also blits the mip chain level by level and hands the image to the shader
 * read layout. Every chunk of a larger texture refills the staging buffer,
 * so one submit covers one chunk. */

static Bool RendererTextureUpload(RendererTexture* Texture, const void* Pixels)
{
        VkCommandBufferBeginInfo BeginInfo;
        VkSubmitInfo SubmitInfo;
        VkBufferImageCopy Copy;
        VkDeviceSize RowBytes;
        VkDeviceSize RowsPerPass;
        const U8* Source = (const U8*)Pixels;
        U32 Row = 0;

        RowBytes = (VkDeviceSize)Texture->Width * 4;
        if (RowBytes > GlobalRenderer.UploadStagingSize)
        {
                return false; // a single row wider than the staging buffer
        }
        RowsPerPass = GlobalRenderer.UploadStagingSize / RowBytes;
        if (RowsPerPass == 0)
        {
                return false; // guarded by the RowBytes check above; belt and braces
        }
        while (Row < Texture->Height)
        {
                VkCommandBuffer Command = GlobalRenderer.UploadCommand;
                VkDeviceSize Rows = RowsPerPass;
                U32 Remaining = Texture->Height - Row;
                Bool Last;

                if (Rows > Remaining)
                {
                        Rows = Remaining;
                }
                Last = Row + (U32)Rows >= Texture->Height;
                if (!RendererMemory_WaitPendingUpload())
                {
                        return false;
                }
                memcpy(GlobalRenderer.UploadStagingMapped, Source + Row * RowBytes, (USize)(Rows * RowBytes));
                memset(&BeginInfo, 0, sizeof(BeginInfo));
                BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
                BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                if (Vk.BeginCommandBuffer(Command, &BeginInfo) != VK_SUCCESS)
                {
                        return false;
                }
                if (Row == 0)
                {
                        RendererTextureBarrier(Command, Texture->Image.Image, 0, Texture->Levels,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                }
                memset(&Copy, 0, sizeof(Copy));
                Copy.bufferOffset = 0;
                Copy.bufferRowLength = 0; // tightly packed: the image width
                Copy.bufferImageHeight = 0;
                Copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                Copy.imageSubresource.mipLevel = 0;
                Copy.imageSubresource.baseArrayLayer = 0;
                Copy.imageSubresource.layerCount = 1;
                Copy.imageOffset.y = (I32)Row;
                Copy.imageExtent.width = Texture->Width;
                Copy.imageExtent.height = (U32)Rows;
                Copy.imageExtent.depth = 1;
                Vk.CmdCopyBufferToImage(Command, GlobalRenderer.UploadStagingBuffer, Texture->Image.Image,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Copy);
                Row += (U32)Rows;
                if (Last && Texture->Levels > 1)
                {
                        U32 Level;

                        // every copy of this texture (this submit and the
                        // earlier chunk submits) becomes available to the
                        // blit reads; the empty chain levels switch into a
                        // blittable layout, then every level is halved down
                        RendererTextureBarrier(Command, Texture->Image.Image, 0, 1,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
                        RendererTextureBarrier(Command, Texture->Image.Image, 1, Texture->Levels - 1,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
                        for (Level = 1; Level < Texture->Levels; ++Level)
                        {
                                VkImageBlit Blit;

                                memset(&Blit, 0, sizeof(Blit));
                                Blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                                Blit.srcSubresource.mipLevel = Level - 1;
                                Blit.srcSubresource.baseArrayLayer = 0;
                                Blit.srcSubresource.layerCount = 1;
                                Blit.srcOffsets[1].x = (I32)RendererTextureLevelSize(Texture->Width, Level - 1);
                                Blit.srcOffsets[1].y = (I32)RendererTextureLevelSize(Texture->Height, Level - 1);
                                Blit.srcOffsets[1].z = 1;
                                Blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                                Blit.dstSubresource.mipLevel = Level;
                                Blit.dstSubresource.baseArrayLayer = 0;
                                Blit.dstSubresource.layerCount = 1;
                                Blit.dstOffsets[1].x = (I32)RendererTextureLevelSize(Texture->Width, Level);
                                Blit.dstOffsets[1].y = (I32)RendererTextureLevelSize(Texture->Height, Level);
                                Blit.dstOffsets[1].z = 1;
                                Vk.CmdBlitImage(Command, Texture->Image.Image, VK_IMAGE_LAYOUT_GENERAL,
                                        Texture->Image.Image, VK_IMAGE_LAYOUT_GENERAL, 1, &Blit, VK_FILTER_LINEAR);
                                if (Level + 1 < Texture->Levels)
                                {
                                        RendererTextureBarrier(Command, Texture->Image.Image, Level, 1,
                                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                                                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                                }
                        }
                }
                if (Last)
                {
                        RendererTextureBarrier(Command, Texture->Image.Image, 0, Texture->Levels,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                                Texture->Levels > 1 ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                }
                if (Vk.EndCommandBuffer(Command) != VK_SUCCESS)
                {
                        return false;
                }
                memset(&SubmitInfo, 0, sizeof(SubmitInfo));
                SubmitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                SubmitInfo.commandBufferCount = 1;
                SubmitInfo.pCommandBuffers = &Command;
                Vk.ResetFences(GlobalRenderer.Device, 1, &GlobalRenderer.UploadFence);
                if (Vk.QueueSubmit(GlobalRenderer.Queue, 1, &SubmitInfo, GlobalRenderer.UploadFence) != VK_SUCCESS)
                {
                        RendererMemory_SignalUploadFence();
                        return false;
                }
                GlobalRenderer.UploadPending = true; // retired by the next wait, the frame barrier covers the reads
        }
        return true;
}

// Textures

RendererTexture* RendererTexture_Create(const RendererTextureParams* Params)
{
        RendererTexture* Texture;

        if (!GlobalRenderer.Initialized || Params == NULL || Params->Pixels == NULL
                || Params->Width == 0 || Params->Height == 0
                || (U64)Params->Width * (U64)Params->Height > (U64)1 << 30)
        {
                return NULL;
        }
        Texture = (RendererTexture*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)sizeof(RendererTexture), MemoryTagRenderer);
        if (Texture == NULL)
        {
                return NULL;
        }
        memset(Texture, 0, sizeof(*Texture));
        Texture->Levels = Params->Mipmaps ? RendererTextureLevelCount(Params->Width, Params->Height) : 1;
        if (!RendererMemory_CreateImage(&Texture->Image, Params->Width, Params->Height, Texture->Levels,
                Params->Srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM,
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT))
        {
                MemoryGp_Free(GlobalRenderer.Gp, Texture);
                return NULL;
        }
        Texture->Width = Params->Width;
        Texture->Height = Params->Height;
        if (!RendererTextureUpload(Texture, Params->Pixels))
        {
                RendererMemory_DestroyImage(&Texture->Image);
                MemoryGp_Free(GlobalRenderer.Gp, Texture);
                return NULL;
        }
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)Texture->Image.Image, "material texture");
        return Texture;
}

// The streaming placeholder path: the image and its full mip chain exist (the
// meshes bind the view), every level just holds the neutral clear color until
// the decoded pixels arrive through RendererTexture_RecordReplace.

RendererTexture* RendererTexture_CreatePlaceholder(U32 Width, U32 Height, Bool Srgb, const F32 ClearColor[4])
{
        VkCommandBufferBeginInfo BeginInfo;
        VkSubmitInfo SubmitInfo;
        VkClearColorValue Color;
        VkImageSubresourceRange Range;
        RendererTexture* Texture;

        if (!GlobalRenderer.Initialized || Width == 0 || Height == 0 || ClearColor == NULL)
        {
                return NULL;
        }
        Texture = (RendererTexture*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)sizeof(RendererTexture), MemoryTagRenderer);
        if (Texture == NULL)
        {
                return NULL;
        }
        memset(Texture, 0, sizeof(*Texture));
        Texture->Levels = RendererTextureLevelCount(Width, Height);
        Texture->Width = Width;
        Texture->Height = Height;
        if (!RendererMemory_CreateImage(&Texture->Image, Width, Height, Texture->Levels,
                Srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM,
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT))
        {
                MemoryGp_Free(GlobalRenderer.Gp, Texture);
                return NULL;
        }
        if (!RendererMemory_WaitPendingUpload())
        {
                RendererMemory_DestroyImage(&Texture->Image);
                MemoryGp_Free(GlobalRenderer.Gp, Texture);
                return NULL;
        }
        memset(&BeginInfo, 0, sizeof(BeginInfo));
        BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (Vk.BeginCommandBuffer(GlobalRenderer.UploadCommand, &BeginInfo) != VK_SUCCESS)
        {
                RendererMemory_DestroyImage(&Texture->Image);
                MemoryGp_Free(GlobalRenderer.Gp, Texture);
                return NULL;
        }
        RendererTextureBarrier(GlobalRenderer.UploadCommand, Texture->Image.Image, 0, Texture->Levels,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        Color.float32[0] = ClearColor[0];
        Color.float32[1] = ClearColor[1];
        Color.float32[2] = ClearColor[2];
        Color.float32[3] = ClearColor[3];
        memset(&Range, 0, sizeof(Range));
        Range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        Range.levelCount = Texture->Levels; // every level: the whole chain is neutral
        Range.layerCount = 1;
        Vk.CmdClearColorImage(GlobalRenderer.UploadCommand, Texture->Image.Image,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &Color, 1, &Range);
        RendererTextureBarrier(GlobalRenderer.UploadCommand, Texture->Image.Image, 0, Texture->Levels,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (Vk.EndCommandBuffer(GlobalRenderer.UploadCommand) != VK_SUCCESS)
        {
                RendererMemory_DestroyImage(&Texture->Image);
                MemoryGp_Free(GlobalRenderer.Gp, Texture);
                return NULL;
        }
        memset(&SubmitInfo, 0, sizeof(SubmitInfo));
        SubmitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        SubmitInfo.commandBufferCount = 1;
        SubmitInfo.pCommandBuffers = &GlobalRenderer.UploadCommand;
        Vk.ResetFences(GlobalRenderer.Device, 1, &GlobalRenderer.UploadFence);
        if (Vk.QueueSubmit(GlobalRenderer.Queue, 1, &SubmitInfo, GlobalRenderer.UploadFence) != VK_SUCCESS)
        {
                RendererMemory_SignalUploadFence();
                RendererMemory_DestroyImage(&Texture->Image);
                MemoryGp_Free(GlobalRenderer.Gp, Texture);
                return NULL;
        }
        GlobalRenderer.UploadPending = true;
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)Texture->Image.Image, "streaming texture");
        return Texture;
}

/* Replace level 0 with Pixels and regenerate the mip chain, recorded into a
* frame command buffer: the first barrier orders against the frames still in
* flight that sample the image, the copy and the blit chain run inside the
* frame's submission, and the last barrier hands the image back to the shader
* reads of the passes recorded after this one. The pixels are staged through
* a host visible buffer that retires with the frame (RendererMemory_DeferBuffer),
* so the caller's pixels are consumed before the call returns. */

Bool RendererTexture_RecordReplace(RendererTexture* Texture, const void* Pixels, VkCommandBuffer Command, RendererOutput* Output)
{
        RendererBuffer Staging;
        VkBufferImageCopy Copy;
        U32 Level;

        if (!GlobalRenderer.Initialized || Texture == NULL || Pixels == NULL || Command == VK_NULL_HANDLE || Output == NULL)
        {
                return false;
        }
        memset(&Staging, 0, sizeof(Staging));
        if (!RendererMemory_CreateBuffer(&Staging, (VkDeviceSize)Texture->Width * Texture->Height * 4,
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        {
                return false;
        }
        memcpy(Staging.Mapped, Pixels, (USize)Texture->Width * Texture->Height * 4);
        // the src scopes cover the frames still in flight that sample the
        // image and any pending upload batch (the placeholder clear of this
        // texture) submitted earlier on the same queue, exactly like the
        // frame's own upload barrier below the shadow pass
        RendererTextureBarrier(Command, Texture->Image.Image, 0, Texture->Levels,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        memset(&Copy, 0, sizeof(Copy));
        Copy.bufferOffset = 0;
        Copy.bufferRowLength = 0; // tightly packed: the image width
        Copy.bufferImageHeight = 0;
        Copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        Copy.imageSubresource.mipLevel = 0;
        Copy.imageSubresource.baseArrayLayer = 0;
        Copy.imageSubresource.layerCount = 1;
        Copy.imageExtent.width = Texture->Width;
        Copy.imageExtent.height = Texture->Height;
        Copy.imageExtent.depth = 1;
        Vk.CmdCopyBufferToImage(Command, Staging.Buffer, Texture->Image.Image,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Copy);
        // the same level by level blit chain as the initial upload: level 0
        // becomes blit readable, the empty levels blittable, then every level
        // halves the one below it
        if (Texture->Levels > 1)
        {
                RendererTextureBarrier(Command, Texture->Image.Image, 0, 1,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
                RendererTextureBarrier(Command, Texture->Image.Image, 1, Texture->Levels - 1,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
                for (Level = 1; Level < Texture->Levels; ++Level)
                {
                        VkImageBlit Blit;

                        memset(&Blit, 0, sizeof(Blit));
                        Blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                        Blit.srcSubresource.mipLevel = Level - 1;
                        Blit.srcSubresource.baseArrayLayer = 0;
                        Blit.srcSubresource.layerCount = 1;
                        Blit.srcOffsets[1].x = (I32)RendererTextureLevelSize(Texture->Width, Level - 1);
                        Blit.srcOffsets[1].y = (I32)RendererTextureLevelSize(Texture->Height, Level - 1);
                        Blit.srcOffsets[1].z = 1;
                        Blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                        Blit.dstSubresource.mipLevel = Level;
                        Blit.dstSubresource.baseArrayLayer = 0;
                        Blit.dstSubresource.layerCount = 1;
                        Blit.dstOffsets[1].x = (I32)RendererTextureLevelSize(Texture->Width, Level);
                        Blit.dstOffsets[1].y = (I32)RendererTextureLevelSize(Texture->Height, Level);
                        Blit.dstOffsets[1].z = 1;
                        Vk.CmdBlitImage(Command, Texture->Image.Image, VK_IMAGE_LAYOUT_GENERAL,
                                Texture->Image.Image, VK_IMAGE_LAYOUT_GENERAL, 1, &Blit, VK_FILTER_LINEAR);
                        if (Level + 1 < Texture->Levels)
                        {
                                RendererTextureBarrier(Command, Texture->Image.Image, Level, 1,
                                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                        }
                }
                RendererTextureBarrier(Command, Texture->Image.Image, 0, Texture->Levels,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        else
        {
                RendererTextureBarrier(Command, Texture->Image.Image, 0, Texture->Levels,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        // the staging buffer retires with the submission this command buffer records
        RendererMemory_DeferBuffer(&Staging, Output, Output->SubmissionSerial + 1);
        return true;
}

void RendererTexture_Destroy(RendererTexture* Texture)
{
        if (Texture == NULL)
        {
                return;
        }
        RendererMemory_DeferTexture(Texture); // retired once the in-flight frames are done, no device stall
}

void RendererTexture_GetSize(const RendererTexture* Texture, U32* Width, U32* Height)
{
        if (Width != NULL)
        {
                *Width = 0;
        }
        if (Height != NULL)
        {
                *Height = 0;
        }
        if (Texture == NULL)
        {
                return;
        }
        if (Width != NULL)
        {
                *Width = Texture->Width;
        }
        if (Height != NULL)
        {
                *Height = Texture->Height;
        }
}

// Material descriptor sets

static Bool RendererTextureCreatePool(RendererDescriptorPool** Out)
{
        VkDescriptorPoolSize Size;
        VkDescriptorPoolCreateInfo Info;
        RendererDescriptorPool* Entry;

        Entry = (RendererDescriptorPool*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)sizeof(RendererDescriptorPool), MemoryTagRenderer);
        if (Entry == NULL)
        {
                return false;
        }
        memset(Entry, 0, sizeof(*Entry));
        memset(&Size, 0, sizeof(Size));
        Size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Size.descriptorCount = RENDERER_TEXTURE_POOL_SETS * 3;
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        Info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        Info.maxSets = RENDERER_TEXTURE_POOL_SETS;
        Info.poolSizeCount = 1;
        Info.pPoolSizes = &Size;
        if (Vk.CreateDescriptorPool(GlobalRenderer.Device, &Info, NULL, &Entry->Pool) != VK_SUCCESS)
        {
                MemoryGp_Free(GlobalRenderer.Gp, Entry);
                return false;
        }
        Entry->Capacity = RENDERER_TEXTURE_POOL_SETS;
        Entry->Next = GlobalRenderer.MaterialPools;
        GlobalRenderer.MaterialPools = Entry;
        *Out = Entry;
        return true;
}

Bool RendererTexture_CreateMaterialSet(const RendererTexture* BaseColor, const RendererTexture* Normal, const RendererTexture* RoughnessMetallic, VkDescriptorSet* OutSet, RendererDescriptorPool** OutPool)
{
        VkDescriptorSetAllocateInfo AllocInfo;
        VkWriteDescriptorSet Writes[3];
        VkDescriptorImageInfo ImageInfos[3];
        const RendererTexture* Textures[3];
        RendererDescriptorPool* Pool;
        U32 I;

        if (!GlobalRenderer.Initialized || OutSet == NULL || OutPool == NULL)
        {
                return false;
        }
        for (Pool = GlobalRenderer.MaterialPools; Pool != NULL; Pool = Pool->Next)
        {
                if (Pool->Used < Pool->Capacity)
                {
                        break;
                }
        }
        if (Pool == NULL && !RendererTextureCreatePool(&Pool))
        {
                return false;
        }
        memset(&AllocInfo, 0, sizeof(AllocInfo));
        AllocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        AllocInfo.descriptorPool = Pool->Pool;
        AllocInfo.descriptorSetCount = 1;
        AllocInfo.pSetLayouts = &GlobalRenderer.MaterialSetLayout;
        if (Vk.AllocateDescriptorSets(GlobalRenderer.Device, &AllocInfo, OutSet) != VK_SUCCESS)
        {
                return false;
        }
        Pool->Used++;
        *OutPool = Pool;
        // the module defaults fill the slots the material leaves empty (and
        // rescue a slot bound to an object without a view)
        Textures[0] = BaseColor != NULL && BaseColor->Image.View != VK_NULL_HANDLE ? BaseColor : GlobalRenderer.WhiteTexture;
        Textures[1] = Normal != NULL && Normal->Image.View != VK_NULL_HANDLE ? Normal : GlobalRenderer.FlatNormalTexture;
        Textures[2] = RoughnessMetallic != NULL && RoughnessMetallic->Image.View != VK_NULL_HANDLE ? RoughnessMetallic : GlobalRenderer.WhiteTexture;
        memset(ImageInfos, 0, sizeof(ImageInfos));
        memset(Writes, 0, sizeof(Writes));
        for (I = 0; I < 3; ++I)
        {
                ImageInfos[I].sampler = GlobalRenderer.TextureSampler;
                ImageInfos[I].imageView = Textures[I] != NULL ? Textures[I]->Image.View : VK_NULL_HANDLE;
                ImageInfos[I].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                Writes[I].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                Writes[I].dstSet = *OutSet;
                Writes[I].dstBinding = I;
                Writes[I].descriptorCount = 1;
                Writes[I].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                Writes[I].pImageInfo = &ImageInfos[I];
        }
        Vk.UpdateDescriptorSets(GlobalRenderer.Device, 3, Writes, 0, NULL);
        return true;
}

void RendererTexture_FreeMaterialSet(RendererDescriptorPool* Pool, VkDescriptorSet Set)
{
        if (Pool == NULL || Set == VK_NULL_HANDLE)
        {
                return;
        }
        Vk.FreeDescriptorSets(GlobalRenderer.Device, Pool->Pool, 1, &Set);
        if (Pool->Used > 0)
        {
                --Pool->Used;
        }
}

// Module lifetime

static RendererTexture* RendererTextureCreateDefault(const U8 Pixels[4], const C8* Name)
{
        RendererTextureParams Params;
        RendererTexture* Texture;

        memset(&Params, 0, sizeof(Params));
        Params.Pixels = Pixels;
        Params.Width = 1;
        Params.Height = 1;
        Texture = RendererTexture_Create(&Params);
        if (Texture != NULL)
        {
                RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)Texture->Image.Image, Name);
        }
        return Texture;
}

Bool RendererTexture_CreateModuleObjects()
{
        VkSamplerCreateInfo SamplerInfo;
        VkDescriptorSetLayoutBinding Bindings[3];
        VkDescriptorSetLayoutCreateInfo LayoutInfo;
        static const U8 White[4] = { 255, 255, 255, 255 };
        static const U8 FlatNormal[4] = { 128, 128, 255, 255 };
        U32 I;

        if (!GlobalRenderer.Initialized)
        {
                return false;
        }
        memset(&SamplerInfo, 0, sizeof(SamplerInfo));
        SamplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        SamplerInfo.magFilter = VK_FILTER_LINEAR;
        SamplerInfo.minFilter = VK_FILTER_LINEAR;
        SamplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        SamplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT; // tileable PBR textures
        SamplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        SamplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        SamplerInfo.maxLod = VK_LOD_CLAMP_NONE;
        if (GlobalRenderer.SamplerAnisotropy)
        {
                SamplerInfo.anisotropyEnable = VK_TRUE;
                SamplerInfo.maxAnisotropy = GlobalRenderer.MaxAnisotropy;
        }
        if (Vk.CreateSampler(GlobalRenderer.Device, &SamplerInfo, NULL, &GlobalRenderer.TextureSampler) != VK_SUCCESS)
        {
                return false;
        }
        memset(Bindings, 0, sizeof(Bindings));
        for (I = 0; I < 3; ++I)
        {
                Bindings[I].binding = I; // 0 base color, 1 normal, 2 packed roughness / metallic
                Bindings[I].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                Bindings[I].descriptorCount = 1;
                Bindings[I].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        memset(&LayoutInfo, 0, sizeof(LayoutInfo));
        LayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        LayoutInfo.bindingCount = 3;
        LayoutInfo.pBindings = Bindings;
        if (Vk.CreateDescriptorSetLayout(GlobalRenderer.Device, &LayoutInfo, NULL, &GlobalRenderer.MaterialSetLayout) != VK_SUCCESS)
        {
                Vk.DestroySampler(GlobalRenderer.Device, GlobalRenderer.TextureSampler, NULL);
                GlobalRenderer.TextureSampler = VK_NULL_HANDLE;
                return false;
        }
        GlobalRenderer.WhiteTexture = RendererTextureCreateDefault(White, "default white 1x1");
        GlobalRenderer.FlatNormalTexture = RendererTextureCreateDefault(FlatNormal, "default flat normal 1x1");
        if (GlobalRenderer.WhiteTexture == NULL || GlobalRenderer.FlatNormalTexture == NULL)
        {
                RendererTexture_DestroyModuleObjects();
                return false;
        }
        return true;
}

void RendererTexture_DestroyModuleObjects()
{
        RendererDescriptorPool* Pool;

        if (!GlobalRenderer.Initialized)
        {
                return;
        }
        if (GlobalRenderer.WhiteTexture != NULL)
        {
                RendererMemory_DestroyImage(&GlobalRenderer.WhiteTexture->Image);
                MemoryGp_Free(GlobalRenderer.Gp, GlobalRenderer.WhiteTexture);
                GlobalRenderer.WhiteTexture = NULL;
        }
        if (GlobalRenderer.FlatNormalTexture != NULL)
        {
                RendererMemory_DestroyImage(&GlobalRenderer.FlatNormalTexture->Image);
                MemoryGp_Free(GlobalRenderer.Gp, GlobalRenderer.FlatNormalTexture);
                GlobalRenderer.FlatNormalTexture = NULL;
        }
        Pool = GlobalRenderer.MaterialPools;
        while (Pool != NULL)
        {
                RendererDescriptorPool* Next = Pool->Next;

                Vk.DestroyDescriptorPool(GlobalRenderer.Device, Pool->Pool, NULL);
                MemoryGp_Free(GlobalRenderer.Gp, Pool);
                Pool = Next;
        }
        GlobalRenderer.MaterialPools = NULL;
        if (GlobalRenderer.MaterialSetLayout != VK_NULL_HANDLE)
        {
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, GlobalRenderer.MaterialSetLayout, NULL);
                GlobalRenderer.MaterialSetLayout = VK_NULL_HANDLE;
        }
        if (GlobalRenderer.TextureSampler != VK_NULL_HANDLE)
        {
                Vk.DestroySampler(GlobalRenderer.Device, GlobalRenderer.TextureSampler, NULL);
                GlobalRenderer.TextureSampler = VK_NULL_HANDLE;
        }
}
