/*
        GiGpu.c - the GPU side of PhosphorGI's irradiance probe clipmap (see
        Gi.h): the level-stacked probe textures, the probe update pass and the
        bindings the shading passes sample. The state is module global (the
        probes span the world, not a single output); the per-output frame
        images arrive through GiGpuFrame at record time.
*/

#include "../Renderer/RendererInternal.h" // first: the platform defines and the no-prototype Vulkan setup
#include "Gi.h"
#include "../Shaders/Shaders.h"
#include "../Utils/Utils.h"

#include <string.h>

// The update pass's local size: Width / 4 workgroups per axis.
#define GI_GPU_LOCAL 4

typedef struct GiGpuState
{
        Bool Initialized; // the GPU objects exist
        Bool Failed; // a creation failed once: the module stays off, no retry storm
        Bool LayoutGeneral; // the probe textures reached GENERAL (their working layout)
        RendererImage ProbesA; // 3D rgba16f: rgb = the A term (mean irradiance), a = the convergence age
        RendererImage ProbesB; // 3D rgba16f: rgb = the B term (the linear direction)
        VkDescriptorSetLayout FrameSetLayout; // set 0: the frame uniform (a compatible copy of the renderer's layout)
        VkDescriptorSetLayout SetLayout; // set 1: the update pass bindings
        VkPipelineLayout PipelineLayout;
        VkPipeline Pipeline;
        VkDescriptorPool Pool;
        VkSampler PointSampler; // the combined bindings need one; the update pass only fetches texels through it
        VkDescriptorSet Sets[RENDERER_MAX_FRAMES]; // one per renderer frame slot, rewritten at record time (the slot is idle: its fence was waited on)
        RendererBuffer Uniforms[RENDERER_MAX_FRAMES]; // the GiGpuUniform per frame slot, host visible and mapped
        U32 LevelCount;
        U32 Width; // probes per axis
} GiGpuState;

static GiGpuState GlobalGiGpu;

/* Destroy the GPU objects (the device is still alive at Gi_Shutdown time:
 * the client shuts the Gi module down before the renderer). */
static void GiGpu_DestroyObjects()
{
        U32 I;

        if (GlobalRenderer.Device != VK_NULL_HANDLE)
        {
                Vk.DeviceWaitIdle(GlobalRenderer.Device);
        }
        for (I = 0; I < RENDERER_MAX_FRAMES; ++I)
        {
                RendererMemory_DestroyBuffer(&GlobalGiGpu.Uniforms[I]);
        }
        if (GlobalGiGpu.Pool != VK_NULL_HANDLE)
        {
                Vk.DestroyDescriptorPool(GlobalRenderer.Device, GlobalGiGpu.Pool, NULL);
        }
        Vk.DestroyPipeline(GlobalRenderer.Device, GlobalGiGpu.Pipeline, NULL);
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, GlobalGiGpu.PipelineLayout, NULL);
        Vk.DestroySampler(GlobalRenderer.Device, GlobalGiGpu.PointSampler, NULL);
        GlobalGiGpu.PointSampler = VK_NULL_HANDLE;
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, GlobalGiGpu.SetLayout, NULL);
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, GlobalGiGpu.FrameSetLayout, NULL);
        RendererMemory_DestroyImage(&GlobalGiGpu.ProbesB);
        RendererMemory_DestroyImage(&GlobalGiGpu.ProbesA);
        memset(&GlobalGiGpu, 0, sizeof(GlobalGiGpu));
}

/* Create every GPU object once. The Gi module's settings fix the shape; the
 * renderer must be initialized (the shaders and the device). */
static Bool GiGpu_CreateObjects()
{
        VkDescriptorSetLayoutBinding Bindings[9];
        VkDescriptorSetLayoutCreateInfo LayoutInfo;
        VkDescriptorPoolSize PoolSizes[3];
        VkDescriptorPoolCreateInfo PoolInfo;
        VkDescriptorSetLayout SetLayouts[2];
        VkPipelineLayoutCreateInfo PipelineLayoutInfo;
        VkPushConstantRange PushRange[1];
        ShaderVariantInfo Variant;
        VkPipelineShaderStageCreateInfo Stage;
        VkComputePipelineCreateInfo ComputeInfo;
        VkDescriptorSetAllocateInfo SetInfo;
        VkDescriptorSetLayout FrameSetLayouts[RENDERER_MAX_FRAMES];
        VkResult Result;
        U32 Width;
        U32 Depth;
        U32 Levels;
        U32 I;

        if (GlobalGiGpu.Failed)
        {
                return false; // a creation failed before: the module stays off
        }
        if (!Gi_IsInitialized() || !GlobalRenderer.Initialized || !Shaders_IsInitialized())
        {
                return false;
        }
        {
                GiSettings Settings;

                Gi_GetSettings(&Settings);
                Width = Settings.ProbeWidth;
                Levels = Settings.RadianceClips;
        }
        memset(&GlobalGiGpu, 0, sizeof(GlobalGiGpu));
        GlobalGiGpu.Width = Width;
        GlobalGiGpu.LevelCount = Levels;
        Depth = Width * Levels; // the levels stack along the depth axis

        // the two probe terms: sampled by the update pass's history reads and
        // the shading gathers, written by the update pass's image stores -
        // GENERAL is the one layout that carries both
        if (!RendererMemory_CreateImage3D(&GlobalGiGpu.ProbesA, Width, Width, Depth,
                VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
                || !RendererMemory_CreateImage3D(&GlobalGiGpu.ProbesB, Width, Width, Depth,
                VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT))
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }
        {
                VkSamplerCreateInfo SamplerInfo;

                memset(&SamplerInfo, 0, sizeof(SamplerInfo));
                SamplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
                SamplerInfo.magFilter = VK_FILTER_NEAREST;
                SamplerInfo.minFilter = VK_FILTER_NEAREST;
                SamplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
                SamplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                SamplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                SamplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                SamplerInfo.maxLod = 0.0f;
                if (Vk.CreateSampler(GlobalRenderer.Device, &SamplerInfo, NULL, &GlobalGiGpu.PointSampler) != VK_SUCCESS)
                {
                        GiGpu_DestroyObjects();
                        GlobalGiGpu.Failed = true;
                        return false;
                }
        }
        for (I = 0; I < RENDERER_MAX_FRAMES; ++I)
        {
                if (!RendererMemory_CreateBuffer(&GlobalGiGpu.Uniforms[I], (VkDeviceSize)sizeof(GiGpuUniform),
                        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
                {
                        GiGpu_DestroyObjects();
                        GlobalGiGpu.Failed = true;
                        return false;
                }
        }

        // set 0: the frame uniform - a copy of the renderer's own layout, so
        // the renderer's per-frame sets bind here unchanged (the descriptor
        // set layouts are compatible: the same single uniform buffer binding)
        memset(Bindings, 0, sizeof(Bindings));
        Bindings[0].binding = 0;
        Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        Bindings[0].descriptorCount = 1;
        Bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
        memset(&LayoutInfo, 0, sizeof(LayoutInfo));
        LayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        LayoutInfo.bindingCount = 1;
        LayoutInfo.pBindings = Bindings;
        if (Vk.CreateDescriptorSetLayout(GlobalRenderer.Device, &LayoutInfo, NULL, &GlobalGiGpu.FrameSetLayout) != VK_SUCCESS)
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }

        // set 1: the update pass bindings - the Gi uniform, the two probe
        // terms as storage writes and as history reads (the same views,
        // GENERAL), and the frame's lit images as sampled reads
        memset(Bindings, 0, sizeof(Bindings));
        Bindings[0].binding = 0; // the GiGpuUniform
        Bindings[1].binding = 1; // probes A, storage write
        Bindings[2].binding = 2; // probes B, storage write
        Bindings[3].binding = 3; // probes A, the history read
        Bindings[4].binding = 4; // probes B, the history read
        Bindings[5].binding = 5; // the lit HDR image
        Bindings[6].binding = 6; // the albedo G-buffer
        Bindings[7].binding = 7; // the normal G-buffer
        Bindings[8].binding = 8; // the depth
        Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        Bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        Bindings[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Bindings[4].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Bindings[5].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Bindings[6].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Bindings[7].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Bindings[8].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        for (I = 0; I < 9; ++I)
        {
                Bindings[I].descriptorCount = 1;
                Bindings[I].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        memset(&LayoutInfo, 0, sizeof(LayoutInfo));
        LayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        LayoutInfo.bindingCount = 9;
        LayoutInfo.pBindings = Bindings;
        if (Vk.CreateDescriptorSetLayout(GlobalRenderer.Device, &LayoutInfo, NULL, &GlobalGiGpu.SetLayout) != VK_SUCCESS)
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }

        // the pipeline: the two sets and one push constant - the level the
        // dispatch updates, with -1 as the first-use clear sentinel (the
        // whole stacked texture zeroes before any probe reads a history
        // texel that was never written)
        SetLayouts[0] = GlobalGiGpu.FrameSetLayout;
        SetLayouts[1] = GlobalGiGpu.SetLayout;
        memset(PushRange, 0, sizeof(PushRange));
        PushRange[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        PushRange[0].offset = 0;
        PushRange[0].size = sizeof(F32) * 1;
        memset(&PipelineLayoutInfo, 0, sizeof(PipelineLayoutInfo));
        PipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        PipelineLayoutInfo.setLayoutCount = 2;
        PipelineLayoutInfo.pSetLayouts = SetLayouts;
        PipelineLayoutInfo.pushConstantRangeCount = 1;
        PipelineLayoutInfo.pPushConstantRanges = PushRange;
        if (Vk.CreatePipelineLayout(GlobalRenderer.Device, &PipelineLayoutInfo, NULL, &GlobalGiGpu.PipelineLayout) != VK_SUCCESS)
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }
        if (!Shaders_GetVariantByIndex(ShaderGiProbeUpdate, 0, &Variant) || Variant.Stages[ShaderStageCompute] == NULL)
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }
        {
                VkShaderModule Module = RendererCore_CreateShaderModule(Variant.Stages[ShaderStageCompute]);

                if (Module == VK_NULL_HANDLE)
                {
                        GiGpu_DestroyObjects();
                        GlobalGiGpu.Failed = true;
                        return false;
                }
                memset(&Stage, 0, sizeof(Stage));
                Stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                Stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                Stage.module = Module;
                Stage.pName = "main";
                memset(&ComputeInfo, 0, sizeof(ComputeInfo));
                ComputeInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
                ComputeInfo.layout = GlobalGiGpu.PipelineLayout;
                ComputeInfo.stage = Stage;
                Result = Vk.CreateComputePipelines(GlobalRenderer.Device, GlobalRenderer.PipelineCache, 1, &ComputeInfo, NULL, &GlobalGiGpu.Pipeline);
                Vk.DestroyShaderModule(GlobalRenderer.Device, Module, NULL);
                if (Result != VK_SUCCESS)
                {
                        GiGpu_DestroyObjects();
                        GlobalGiGpu.Failed = true;
                        return false;
                }
        }

        // one set per renderer frame slot, allocated up front and rewritten
        // at record time (the slot's fence was waited on at BeginFrame, so
        // its previous submission - the only user of the set - is done)
        memset(PoolSizes, 0, sizeof(PoolSizes));
        PoolSizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        PoolSizes[0].descriptorCount = RENDERER_MAX_FRAMES;
        PoolSizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        PoolSizes[1].descriptorCount = RENDERER_MAX_FRAMES * 2;
        PoolSizes[2].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        PoolSizes[2].descriptorCount = RENDERER_MAX_FRAMES * 6;
        memset(&PoolInfo, 0, sizeof(PoolInfo));
        PoolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        PoolInfo.maxSets = RENDERER_MAX_FRAMES;
        PoolInfo.poolSizeCount = 3;
        PoolInfo.pPoolSizes = PoolSizes;
        if (Vk.CreateDescriptorPool(GlobalRenderer.Device, &PoolInfo, NULL, &GlobalGiGpu.Pool) != VK_SUCCESS)
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }
        for (I = 0; I < RENDERER_MAX_FRAMES; ++I)
        {
                FrameSetLayouts[I] = GlobalGiGpu.SetLayout;
        }
        memset(&SetInfo, 0, sizeof(SetInfo));
        SetInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        SetInfo.descriptorPool = GlobalGiGpu.Pool;
        SetInfo.descriptorSetCount = RENDERER_MAX_FRAMES;
        SetInfo.pSetLayouts = FrameSetLayouts;
        if (Vk.AllocateDescriptorSets(GlobalRenderer.Device, &SetInfo, GlobalGiGpu.Sets) != VK_SUCCESS)
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }

        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)GlobalGiGpu.ProbesA.Image, "gi probes A (A term + age)");
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)GlobalGiGpu.ProbesB.Image, "gi probes B (B term)");
        RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)GlobalGiGpu.Pipeline, "gi probe update");
        GlobalGiGpu.Initialized = true;
        return true;
}

// Lifetime (called from Gi_Shutdown: the device is still alive there)

void GiGpu_Shutdown()
{
        if (GlobalGiGpu.Initialized || GlobalGiGpu.Failed)
        {
                GiGpu_DestroyObjects();
        }
}

/* Create the objects on first use (the renderer initializes after the Gi
 * module, so the first record attempt - or the first descriptor update of
 * the shading passes - is the earliest moment they can exist). */
static Bool GiGpu_Ensure()
{
        if (GlobalGiGpu.Initialized)
        {
                return true;
        }
        return GiGpu_CreateObjects();
}

// The bindings of the shading passes

Bool Gi_GetProbeViews(VkImageView OutViews[2])
{
        if (OutViews == NULL || !Gi_GetActive() || !GiGpu_Ensure())
        {
                return false;
        }
        OutViews[0] = GlobalGiGpu.ProbesA.View;
        OutViews[1] = GlobalGiGpu.ProbesB.View;
        return true;
}

VkBuffer Gi_GetFrameUniformBuffer(U32 FrameSlot)
{
        if (!Gi_GetActive() || !GiGpu_Ensure() || FrameSlot >= RENDERER_MAX_FRAMES)
        {
                return VK_NULL_HANDLE;
        }
        return GlobalGiGpu.Uniforms[FrameSlot].Buffer;
}

// The update pass

Bool Gi_RecordUpdate(VkCommandBuffer Command, const GiGpuFrame* Frame)
{
        VkWriteDescriptorSet Writes[9];
        VkDescriptorBufferInfo BufferInfos[1];
        VkDescriptorImageInfo ImageInfos[8];
        VkImageMemoryBarrier2 Barrier;
        VkDependencyInfo Dependency;
        GiGpuUniform* Uniform;
        U32 UpdateLevel;
        U32 I;

        if (Command == VK_NULL_HANDLE || Frame == NULL || Frame->Width == 0 || Frame->Height == 0
                || Frame->FrameSlot >= RENDERER_MAX_FRAMES || Frame->FrameSet == VK_NULL_HANDLE
                || !Gi_GetActive() || !GiGpu_Ensure())
        {
                return false;
        }

        // the slot's uniform: the probe origins of the level ladder, the
        // rotating update level and the quality-scaled sample count
        Uniform = (GiGpuUniform*)GlobalGiGpu.Uniforms[Frame->FrameSlot].Mapped;
        Gi_WriteProbeUniform(Uniform);
        UpdateLevel = (U32)Uniform->Params[1];

        // the slot's set: the stable objects (the probe terms, the uniform
        // buffer) plus this frame's output images (they change with the
        // size, and the output's views change only under a resize - the
        // rewrite per record covers both cheaply)
        memset(BufferInfos, 0, sizeof(BufferInfos));
        BufferInfos[0].buffer = GlobalGiGpu.Uniforms[Frame->FrameSlot].Buffer;
        BufferInfos[0].offset = 0;
        BufferInfos[0].range = VK_WHOLE_SIZE;
        memset(ImageInfos, 0, sizeof(ImageInfos));
        ImageInfos[0].imageView = GlobalGiGpu.ProbesA.View;
        ImageInfos[1].imageView = GlobalGiGpu.ProbesB.View;
        ImageInfos[2].imageView = GlobalGiGpu.ProbesA.View;
        ImageInfos[3].imageView = GlobalGiGpu.ProbesB.View;
        ImageInfos[4].imageView = Frame->HdrView;
        ImageInfos[5].imageView = Frame->AlbedoView;
        ImageInfos[6].imageView = Frame->NormalView;
        ImageInfos[7].imageView = Frame->DepthView;
        ImageInfos[2].imageLayout = VK_IMAGE_LAYOUT_GENERAL; // the history read of the same view the pass writes
        ImageInfos[3].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageInfos[4].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // the lit HDR after the lighting pass's handoff barrier
        ImageInfos[5].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[6].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[7].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[0].imageLayout = VK_IMAGE_LAYOUT_GENERAL; // storage images only carry GENERAL
        ImageInfos[1].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        memset(Writes, 0, sizeof(Writes));
        for (I = 0; I < 9; ++I)
        {
                Writes[I].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                Writes[I].dstSet = GlobalGiGpu.Sets[Frame->FrameSlot];
                Writes[I].dstBinding = I;
                Writes[I].descriptorCount = 1;
        }
        Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        Writes[0].pBufferInfo = &BufferInfos[0];
        Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        Writes[1].pImageInfo = &ImageInfos[0];
        Writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        Writes[2].pImageInfo = &ImageInfos[1];
        Writes[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[3].pImageInfo = &ImageInfos[2];
        Writes[4].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[4].pImageInfo = &ImageInfos[3];
        Writes[5].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[5].pImageInfo = &ImageInfos[4];
        Writes[6].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[6].pImageInfo = &ImageInfos[5];
        Writes[7].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[7].pImageInfo = &ImageInfos[6];
        Writes[8].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[8].pImageInfo = &ImageInfos[7];
        // the samplers ride the combined entries: the update pass fetches
        // texels only, so the module's point sampler fits (it never
        // interpolates through it)
        {
                U32 K;

                for (K = 3; K <= 8; ++K)
                {
                        ImageInfos[K - 1].sampler = GlobalGiGpu.PointSampler;
                }
        }
        Vk.UpdateDescriptorSets(GlobalRenderer.Device, 9, Writes, 0, NULL);

        // the update level dispatches: the level's slab of the stacked
        // textures. First the probes reach their working layout (GENERAL:
        // the storage writes and the sampled history reads of the update
        // pass and the sampled gathers of the shading passes all live
        // there), then every dispatch orders its write after the reads of
        // the shading passes that already ran this frame.
        memset(&Barrier, 0, sizeof(Barrier));
        Barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        Barrier.image = GlobalGiGpu.ProbesA.Image;
        Barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        Barrier.subresourceRange.levelCount = 1;
        Barrier.subresourceRange.layerCount = 1;
        if (!GlobalGiGpu.LayoutGeneral)
        {
                Barrier.srcStageMask = 0;
                Barrier.srcAccessMask = 0;
                Barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                Barrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
                Barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; // discard: the first update defines the content
                Barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        }
        else
        {
                Barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT; // this frame's gathers read the probes
                Barrier.srcAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
                Barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                Barrier.dstAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
                Barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                Barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        }
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 1;
        Dependency.pImageMemoryBarriers = &Barrier;
        Vk.CmdPipelineBarrier2(Command, &Dependency);
        if (!GlobalGiGpu.LayoutGeneral)
        {
                // the two probe terms transition together (the same lifetime)
                Barrier.image = GlobalGiGpu.ProbesB.Image;
                Vk.CmdPipelineBarrier2(Command, &Dependency);
                GlobalGiGpu.LayoutGeneral = true;
        }

        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.Pipeline);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.PipelineLayout, 0, 1, &Frame->FrameSet, 0, NULL);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.PipelineLayout, 1, 1, &GlobalGiGpu.Sets[Frame->FrameSlot], 0, NULL);
        if (!GlobalGiGpu.LayoutGeneral)
        {
                // the first use defines the content: the clear invocation
                // spans every level's depth of the stacked textures
                F32 ClearPush[1] = { -1.0f };

                Vk.CmdPushConstants(Command, GlobalGiGpu.PipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(F32) * 1, ClearPush);
                Vk.CmdDispatch(Command, GlobalGiGpu.Width / GI_GPU_LOCAL, GlobalGiGpu.Width / GI_GPU_LOCAL,
                        GlobalGiGpu.LevelCount * GlobalGiGpu.Width / GI_GPU_LOCAL);
        }
        {
                F32 LevelPush[1] = { (F32)UpdateLevel };

                Vk.CmdPushConstants(Command, GlobalGiGpu.PipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(F32) * 1, LevelPush);
        }
        Vk.CmdDispatch(Command, GlobalGiGpu.Width / GI_GPU_LOCAL, GlobalGiGpu.Width / GI_GPU_LOCAL, GlobalGiGpu.Width / GI_GPU_LOCAL);

        // the written probes hand off to the reads of the next frame's
        // shading passes (the lighting compute and the forward fragment
        // stage; the frame's own gathers already ran before this pass)
        memset(&Barrier, 0, sizeof(Barrier));
        Barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        Barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        Barrier.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        Barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        Barrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        Barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        Barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        Barrier.image = GlobalGiGpu.ProbesA.Image;
        Barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        Barrier.subresourceRange.levelCount = 1;
        Barrier.subresourceRange.layerCount = 1;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 1;
        Dependency.pImageMemoryBarriers = &Barrier;
        Vk.CmdPipelineBarrier2(Command, &Dependency);
        Barrier.image = GlobalGiGpu.ProbesB.Image;
        Vk.CmdPipelineBarrier2(Command, &Dependency);
        return true;
}
