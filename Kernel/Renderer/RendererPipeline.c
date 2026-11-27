/*
        RendererPipeline.c - the size-independent pipeline objects (samplers,
        descriptor set layouts and pool, the descriptor sets, the pipeline
        layouts and the pipelines: one G-buffer pipeline per compiled shader
        variant, plus light binning compute, lighting compute and composition
        graphics), created once per output, and the size-dependent descriptor
        writes redone whenever the render targets are recreated.
*/

#include "RendererInternal.h"

// Samplers

static Bool RendererPipeline_CreateSamplers(RendererOutput* Output)
{
        VkSamplerCreateInfo Info;

        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        Info.magFilter = VK_FILTER_NEAREST;
        Info.minFilter = VK_FILTER_NEAREST;
        Info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        Info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        Info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        Info.maxLod = VK_LOD_CLAMP_NONE;
        if (Vk.CreateSampler(GlobalRenderer.Device, &Info, NULL, &Output->PointSampler) != VK_SUCCESS)
        {
                return false;
        }
        Info.magFilter = VK_FILTER_LINEAR;
        Info.minFilter = VK_FILTER_LINEAR;
        if (Vk.CreateSampler(GlobalRenderer.Device, &Info, NULL, &Output->LinearSampler) != VK_SUCCESS)
        {
                Vk.DestroySampler(GlobalRenderer.Device, Output->PointSampler, NULL);
                Output->PointSampler = VK_NULL_HANDLE;
                return false;
        }
        // the shadow map sampler compares instead of filtering: hardware
        // percentage-closer filtering through sampler2DShadow in the shader
        Info.compareEnable = VK_TRUE;
        Info.compareOp = VK_COMPARE_OP_LESS;
        if (Vk.CreateSampler(GlobalRenderer.Device, &Info, NULL, &Output->ShadowSampler) != VK_SUCCESS)
        {
                Vk.DestroySampler(GlobalRenderer.Device, Output->LinearSampler, NULL);
                Output->LinearSampler = VK_NULL_HANDLE;
                Vk.DestroySampler(GlobalRenderer.Device, Output->PointSampler, NULL);
                Output->PointSampler = VK_NULL_HANDLE;
                return false;
        }
        return true;
}

// Descriptor set layouts

static Bool RendererPipeline_CreateSetLayouts(RendererOutput* Output)
{
        VkDescriptorSetLayoutBinding FrameBindings[1];
        VkDescriptorSetLayoutBinding ComputeBindings[7];
        VkDescriptorSetLayoutBinding CompositionBindings[1];
        VkDescriptorSetLayoutBinding UiBindings[1];
        VkDescriptorSetLayoutCreateInfo Info;

        memset(FrameBindings, 0, sizeof(FrameBindings));
        FrameBindings[0].binding = 0;
        FrameBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        FrameBindings[0].descriptorCount = 1;
        FrameBindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        Info.bindingCount = 1;
        Info.pBindings = FrameBindings;
        if (Vk.CreateDescriptorSetLayout(GlobalRenderer.Device, &Info, NULL, &Output->FrameSetLayout) != VK_SUCCESS)
        {
                return false;
        }

        memset(ComputeBindings, 0, sizeof(ComputeBindings));
        ComputeBindings[0].binding = 0; // albedo
        ComputeBindings[1].binding = 1; // normal + roughness + metallic
        ComputeBindings[2].binding = 2; // depth
        ComputeBindings[3].binding = 3; // lights (frame in flight)
        ComputeBindings[4].binding = 4; // cluster light lists
        ComputeBindings[5].binding = 5; // hdr storage image
        ComputeBindings[6].binding = 6; // sun shadow map (comparison sampler)
        ComputeBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ComputeBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ComputeBindings[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ComputeBindings[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        ComputeBindings[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        ComputeBindings[5].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        ComputeBindings[6].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        {
                U32 I;
                for (I = 0; I < 7; ++I)
                {
                        ComputeBindings[I].descriptorCount = 1;
                        ComputeBindings[I].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                }
        }
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        Info.bindingCount = 7;
        Info.pBindings = ComputeBindings;
        if (Vk.CreateDescriptorSetLayout(GlobalRenderer.Device, &Info, NULL, &Output->ComputeSetLayout) != VK_SUCCESS)
        {
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->FrameSetLayout, NULL);
                Output->FrameSetLayout = VK_NULL_HANDLE;
                return false;
        }

        memset(CompositionBindings, 0, sizeof(CompositionBindings));
        CompositionBindings[0].binding = 0;
        CompositionBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        CompositionBindings[0].descriptorCount = 1;
        CompositionBindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        Info.bindingCount = 1;
        Info.pBindings = CompositionBindings;
        if (Vk.CreateDescriptorSetLayout(GlobalRenderer.Device, &Info, NULL, &Output->CompositionSetLayout) != VK_SUCCESS)
        {
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->ComputeSetLayout, NULL);
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->FrameSetLayout, NULL);
                Output->ComputeSetLayout = VK_NULL_HANDLE;
                Output->FrameSetLayout = VK_NULL_HANDLE;
                return false;
        }

        // the UI overlay samples one texture per batch (the module white
        // default covers the plain color quads)
        memset(UiBindings, 0, sizeof(UiBindings));
        UiBindings[0].binding = 0;
        UiBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        UiBindings[0].descriptorCount = 1;
        UiBindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        Info.bindingCount = 1;
        Info.pBindings = UiBindings;
        if (Vk.CreateDescriptorSetLayout(GlobalRenderer.Device, &Info, NULL, &Output->UiSetLayout) != VK_SUCCESS)
        {
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->CompositionSetLayout, NULL);
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->ComputeSetLayout, NULL);
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->FrameSetLayout, NULL);
                Output->CompositionSetLayout = VK_NULL_HANDLE;
                Output->ComputeSetLayout = VK_NULL_HANDLE;
                Output->FrameSetLayout = VK_NULL_HANDLE;
                return false;
        }
        return true;
}

// Descriptor pool and sets (allocated once; the size-dependent writes are
// redone by RendererPipeline_UpdateDescriptors whenever the targets change)

static Bool RendererPipeline_CreateDescriptorSets(RendererOutput* Output)
{
        VkDescriptorPoolSize Sizes[4];
        VkDescriptorPoolCreateInfo PoolInfo;
        VkDescriptorSetLayout Layouts[RENDERER_MAX_FRAMES * 2 + 1];
        VkDescriptorSetAllocateInfo AllocInfo;
        VkWriteDescriptorSet Writes[1];
        VkDescriptorBufferInfo BufferInfos[1];
        U32 I;

        memset(Sizes, 0, sizeof(Sizes));
        Sizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        Sizes[0].descriptorCount = Output->FrameSlotCount;
        Sizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Sizes[1].descriptorCount = Output->FrameSlotCount * 4 + 1; // g-buffer triplet plus the shadow map, per frame, plus composition
        Sizes[2].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        Sizes[2].descriptorCount = Output->FrameSlotCount * 2;
        Sizes[3].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        Sizes[3].descriptorCount = Output->FrameSlotCount;
        memset(&PoolInfo, 0, sizeof(PoolInfo));
        PoolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        PoolInfo.maxSets = Output->FrameSlotCount * 2 + 1;
        PoolInfo.poolSizeCount = 4;
        PoolInfo.pPoolSizes = Sizes;
        if (Vk.CreateDescriptorPool(GlobalRenderer.Device, &PoolInfo, NULL, &Output->DescriptorPool) != VK_SUCCESS)
        {
                return false;
        }

        memset(Layouts, 0, sizeof(Layouts));
        for (I = 0; I < Output->FrameSlotCount * 2 + 1; ++I)
        {
                Layouts[I] = (I < Output->FrameSlotCount) ? Output->FrameSetLayout
                        : (I < Output->FrameSlotCount * 2) ? Output->ComputeSetLayout : Output->CompositionSetLayout;
        }
        memset(&AllocInfo, 0, sizeof(AllocInfo));
        AllocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        AllocInfo.descriptorPool = Output->DescriptorPool;
        AllocInfo.descriptorSetCount = Output->FrameSlotCount * 2 + 1;
        AllocInfo.pSetLayouts = Layouts;
        {
                VkDescriptorSet Sets[RENDERER_MAX_FRAMES * 2 + 1];

                if (Vk.AllocateDescriptorSets(GlobalRenderer.Device, &AllocInfo, Sets) != VK_SUCCESS)
                {
                        Vk.DestroyDescriptorPool(GlobalRenderer.Device, Output->DescriptorPool, NULL);
                        Output->DescriptorPool = VK_NULL_HANDLE;
                        return false;
                }
                for (I = 0; I < Output->FrameSlotCount; ++I)
                {
                        Output->Frames[I].FrameSet = Sets[I];
                        Output->ComputeSets[I] = Sets[Output->FrameSlotCount + I];
                }
                Output->CompositionSet = Sets[Output->FrameSlotCount * 2];
        }

        // Frame uniform sets (one per frame in flight, size independent)
        memset(&BufferInfos, 0, sizeof(BufferInfos));
        memset(Writes, 0, sizeof(Writes));
        Writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        Writes[0].dstBinding = 0;
        Writes[0].descriptorCount = 1;
        Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        Writes[0].pBufferInfo = &BufferInfos[0];
        for (I = 0; I < Output->FrameSlotCount; ++I)
        {
                BufferInfos[0].buffer = Output->Frames[I].FrameUniform.Buffer;
                BufferInfos[0].offset = 0;
                BufferInfos[0].range = sizeof(RendererGpuFrame);
                Writes[0].dstSet = Output->Frames[I].FrameSet;
                Vk.UpdateDescriptorSets(GlobalRenderer.Device, 1, Writes, 0, NULL);
        }
        return true;
}

// UI overlay descriptor pool: one combined image sampler set per (frame
// slot, batch), rewritten every frame before the overlay records (the sets
// of a slot are only reused once that slot's fence was waited on).

static Bool RendererPipeline_CreateUiDescriptorSets(RendererOutput* Output)
{
        VkDescriptorPoolSize Sizes[1];
        VkDescriptorPoolCreateInfo PoolInfo;
        VkDescriptorSetLayout Layouts[RENDERER_MAX_FRAMES * RENDERER_UI_MAX_BATCHES];
        VkDescriptorSetAllocateInfo AllocInfo;
        VkDescriptorSet Sets[RENDERER_MAX_FRAMES * RENDERER_UI_MAX_BATCHES];
        U32 Count = Output->FrameSlotCount * RENDERER_UI_MAX_BATCHES;
        U32 I;

        memset(Sizes, 0, sizeof(Sizes));
        Sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Sizes[0].descriptorCount = Count;
        memset(&PoolInfo, 0, sizeof(PoolInfo));
        PoolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        PoolInfo.maxSets = Count;
        PoolInfo.poolSizeCount = 1;
        PoolInfo.pPoolSizes = Sizes;
        if (Vk.CreateDescriptorPool(GlobalRenderer.Device, &PoolInfo, NULL, &Output->UiDescriptorPool) != VK_SUCCESS)
        {
                return false;
        }
        for (I = 0; I < Count; ++I)
        {
                Layouts[I] = Output->UiSetLayout;
        }
        memset(&AllocInfo, 0, sizeof(AllocInfo));
        AllocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        AllocInfo.descriptorPool = Output->UiDescriptorPool;
        AllocInfo.descriptorSetCount = Count;
        AllocInfo.pSetLayouts = Layouts;
        if (Vk.AllocateDescriptorSets(GlobalRenderer.Device, &AllocInfo, Sets) != VK_SUCCESS)
        {
                Vk.DestroyDescriptorPool(GlobalRenderer.Device, Output->UiDescriptorPool, NULL);
                Output->UiDescriptorPool = VK_NULL_HANDLE;
                return false;
        }
        for (I = 0; I < Count; ++I)
        {
                Output->UiSets[I / RENDERER_UI_MAX_BATCHES][I % RENDERER_UI_MAX_BATCHES] = Sets[I];
        }
        return true;
}

// Size-dependent descriptor writes: the g-buffer images, the cluster light
// lists and the HDR image of the current targets.

void RendererPipeline_UpdateDescriptors(RendererOutput* Output)
{
        VkWriteDescriptorSet Writes[7];
        VkDescriptorBufferInfo BufferInfos[2];
        VkDescriptorImageInfo ImageInfos[5];
        U32 I;

        memset(&ImageInfos, 0, sizeof(ImageInfos));
        memset(&BufferInfos, 0, sizeof(BufferInfos));
        memset(Writes, 0, sizeof(Writes));
        ImageInfos[0].sampler = Output->PointSampler;
        ImageInfos[0].imageView = Output->Albedo.View;
        ImageInfos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[1].sampler = Output->PointSampler;
        ImageInfos[1].imageView = Output->Normal.View;
        ImageInfos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[2].sampler = Output->PointSampler;
        ImageInfos[2].imageView = Output->Depth.View;
        ImageInfos[2].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[3].imageView = Output->Hdr.View;
        ImageInfos[3].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageInfos[4].sampler = Output->ShadowSampler;
        ImageInfos[4].imageView = Output->Shadow.View;
        ImageInfos[4].imageLayout = VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
        BufferInfos[0].offset = 0;
        BufferInfos[0].range = VK_WHOLE_SIZE;
        BufferInfos[1].buffer = Output->Cluster.Lights.Buffer;
        BufferInfos[1].offset = 0;
        BufferInfos[1].range = VK_WHOLE_SIZE;
        for (I = 0; I < 7; ++I)
        {
                Writes[I].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                Writes[I].dstBinding = I;
                Writes[I].descriptorCount = 1;
        }
        Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        Writes[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        Writes[5].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        Writes[6].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[0].pImageInfo = &ImageInfos[0];
        Writes[1].pImageInfo = &ImageInfos[1];
        Writes[2].pImageInfo = &ImageInfos[2];
        Writes[5].pImageInfo = &ImageInfos[3];
        Writes[6].pImageInfo = &ImageInfos[4];
        Writes[4].pBufferInfo = &BufferInfos[1];

        // Compute sets (one per frame in flight: the lights buffer differs)
        for (I = 0; I < Output->FrameSlotCount; ++I)
        {
                U32 W;

                BufferInfos[0].buffer = Output->Frames[I].LightBuffer.Buffer;
                Writes[3].pBufferInfo = &BufferInfos[0];
                for (W = 0; W < 7; ++W)
                {
                        Writes[W].dstSet = Output->ComputeSets[I];
                }
                Vk.UpdateDescriptorSets(GlobalRenderer.Device, 7, Writes, 0, NULL);
        }

        // Composition set (HDR as a combined image sampler)
        memset(&ImageInfos[0], 0, sizeof(ImageInfos[0]));
        memset(&Writes[0], 0, sizeof(Writes[0]));
        ImageInfos[0].sampler = Output->LinearSampler;
        ImageInfos[0].imageView = Output->Hdr.View;
        ImageInfos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        Writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        Writes[0].dstSet = Output->CompositionSet;
        Writes[0].dstBinding = 0;
        Writes[0].descriptorCount = 1;
        Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[0].pImageInfo = &ImageInfos[0];
        Vk.UpdateDescriptorSets(GlobalRenderer.Device, 1, Writes, 0, NULL);
}

// Pipeline layouts

static Bool RendererPipeline_CreatePipelineLayouts(RendererOutput* Output)
{
        VkPushConstantRange PushRanges[2];
        VkDescriptorSetLayout GBufferSets[2];
        VkDescriptorSetLayout LightingSets[2];
        VkPipelineLayoutCreateInfo Info;

        // the vertex block (model matrix plus the packed 3x3 normal matrix,
        // 100 bytes) and the fragment block (material params, 24 bytes after
        // it, at offset 100) are non-overlapping per-stage ranges: bytes
        // shared by two ranges would need every push to name both stages,
        // and the depth-only shadow pass reuses the vertex range for its
        // model matrix. 124 bytes total, inside the 128 byte minimum of
        // maxPushConstantsSize every Vulkan device guarantees (checked at
        // initialization; see RendererInternal.h for the layout)
        memset(PushRanges, 0, sizeof(PushRanges));
        PushRanges[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        PushRanges[0].offset = 0;
        PushRanges[0].size = sizeof(F32) * RENDERER_PUSH_VERTEX_FLOATS; // model matrix (16) + packed normal matrix (9)
        PushRanges[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        PushRanges[1].offset = sizeof(F32) * RENDERER_PUSH_VERTEX_FLOATS; // after the vertex block
        PushRanges[1].size = sizeof(F32) * RENDERER_PUSH_FRAGMENT_FLOATS; // base color rgb, roughness, metallic, alpha cutoff
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        Info.setLayoutCount = 2; // set 0 frame uniform, set 1 the material textures of textured meshes
        GBufferSets[0] = Output->FrameSetLayout;
        GBufferSets[1] = GlobalRenderer.MaterialSetLayout;
        Info.pSetLayouts = GBufferSets;
        Info.pushConstantRangeCount = 2;
        Info.pPushConstantRanges = PushRanges;
        if (Vk.CreatePipelineLayout(GlobalRenderer.Device, &Info, NULL, &Output->GBufferPipelineLayout) != VK_SUCCESS)
        {
                return false;
        }

        LightingSets[0] = Output->FrameSetLayout;
        LightingSets[1] = Output->ComputeSetLayout;
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        Info.setLayoutCount = 2;
        Info.pSetLayouts = LightingSets;
        if (Vk.CreatePipelineLayout(GlobalRenderer.Device, &Info, NULL, &Output->LightingPipelineLayout) != VK_SUCCESS)
        {
                Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->GBufferPipelineLayout, NULL);
                Output->GBufferPipelineLayout = VK_NULL_HANDLE;
                return false;
        }

        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        Info.setLayoutCount = 1;
        Info.pSetLayouts = &Output->CompositionSetLayout;
        if (Vk.CreatePipelineLayout(GlobalRenderer.Device, &Info, NULL, &Output->CompositionPipelineLayout) != VK_SUCCESS)
        {
                Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->LightingPipelineLayout, NULL);
                Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->GBufferPipelineLayout, NULL);
                Output->LightingPipelineLayout = VK_NULL_HANDLE;
                Output->GBufferPipelineLayout = VK_NULL_HANDLE;
                return false;
        }

        // the overlay pushes the pixel -> NDC transform (vertex stage) and
        // the clip rect (fragment stage); one range, both stages, 32 bytes
        memset(&PushRanges, 0, sizeof(PushRanges));
        PushRanges[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        PushRanges[0].offset = 0;
        PushRanges[0].size = sizeof(F32) * 8;
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        Info.setLayoutCount = 1;
        Info.pSetLayouts = &Output->UiSetLayout;
        Info.pushConstantRangeCount = 1;
        Info.pPushConstantRanges = PushRanges;
        if (Vk.CreatePipelineLayout(GlobalRenderer.Device, &Info, NULL, &Output->UiPipelineLayout) != VK_SUCCESS)
        {
                Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->CompositionPipelineLayout, NULL);
                Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->LightingPipelineLayout, NULL);
                Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->GBufferPipelineLayout, NULL);
                Output->CompositionPipelineLayout = VK_NULL_HANDLE;
                Output->LightingPipelineLayout = VK_NULL_HANDLE;
                Output->GBufferPipelineLayout = VK_NULL_HANDLE;
                return false;
        }
        return true;
}

// Pipelines

/* One compute pipeline from variant 0 of a shader (they have no flag
 * variants today; the manifest would grow them the same way). */
static Bool RendererPipeline_CreateComputePipeline(U32 Shader, VkPipelineLayout Layout, VkPipeline* Out)
{
        ShaderVariantInfo Variant;
        VkPipelineShaderStageCreateInfo Stage;
        VkComputePipelineCreateInfo ComputeInfo;
        VkShaderModule Module;
        VkResult Result;

        if (!Shaders_GetVariantByIndex(Shader, 0, &Variant) || Variant.Stages[ShaderStageCompute] == NULL)
        {
                return false;
        }
        Module = RendererCore_CreateShaderModule(Variant.Stages[ShaderStageCompute]);
        if (Module == VK_NULL_HANDLE)
        {
                return false;
        }
        memset(&Stage, 0, sizeof(Stage));
        Stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        Stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        Stage.module = Module;
        Stage.pName = "main";
        memset(&ComputeInfo, 0, sizeof(ComputeInfo));
        ComputeInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        ComputeInfo.layout = Layout;
        ComputeInfo.stage = Stage;
        Result = Vk.CreateComputePipelines(GlobalRenderer.Device, GlobalRenderer.PipelineCache, 1, &ComputeInfo, NULL, Out);
        Vk.DestroyShaderModule(GlobalRenderer.Device, Module, NULL);
        return Result == VK_SUCCESS;
}

/* One graphics pipeline from a variant's vertex and fragment stages, with the
 * G-buffer vertex format and a depth attachment. */
static Bool RendererPipeline_CreateGBufferPipeline(RendererOutput* Output, const ShaderVariantInfo* Variant, VkPipeline* Out, const VkPipelineVertexInputStateCreateInfo* VertexInput, const VkPipelineInputAssemblyStateCreateInfo* InputAssembly, const VkPipelineViewportStateCreateInfo* ViewportState, const VkPipelineRasterizationStateCreateInfo* Rasterization, const VkPipelineMultisampleStateCreateInfo* Multisample, const VkPipelineDepthStencilStateCreateInfo* DepthStencil, const VkPipelineColorBlendStateCreateInfo* ColorBlend, const VkPipelineDynamicStateCreateInfo* DynamicState)
{
        VkPipelineShaderStageCreateInfo Stages[2];
        VkPipelineRenderingCreateInfo RenderingInfo;
        VkGraphicsPipelineCreateInfo GraphicsInfo;
        VkShaderModule Modules[2];
        VkResult Result;

        Modules[0] = RendererCore_CreateShaderModule(Variant->Stages[ShaderStageVertex]);
        Modules[1] = RendererCore_CreateShaderModule(Variant->Stages[ShaderStageFragment]);
        if (Modules[0] == VK_NULL_HANDLE || Modules[1] == VK_NULL_HANDLE)
        {
                Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[0], NULL);
                Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[1], NULL);
                return false;
        }
        memset(Stages, 0, sizeof(Stages));
        Stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        Stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        Stages[0].module = Modules[0];
        Stages[0].pName = "main";
        Stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        Stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        Stages[1].module = Modules[1];
        Stages[1].pName = "main";
        memset(&RenderingInfo, 0, sizeof(RenderingInfo));
        RenderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        RenderingInfo.colorAttachmentCount = 2;
        RenderingInfo.pColorAttachmentFormats = (VkFormat[2]){ GlobalRenderer.AlbedoFormat, GlobalRenderer.NormalFormat };
        RenderingInfo.depthAttachmentFormat = GlobalRenderer.DepthFormat;
        memset(&GraphicsInfo, 0, sizeof(GraphicsInfo));
        GraphicsInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        GraphicsInfo.pNext = &RenderingInfo;
        GraphicsInfo.stageCount = 2;
        GraphicsInfo.pStages = Stages;
        GraphicsInfo.pVertexInputState = VertexInput;
        GraphicsInfo.pInputAssemblyState = InputAssembly;
        GraphicsInfo.pViewportState = ViewportState;
        GraphicsInfo.pRasterizationState = Rasterization;
        GraphicsInfo.pMultisampleState = Multisample;
        GraphicsInfo.pDepthStencilState = DepthStencil;
        GraphicsInfo.pColorBlendState = ColorBlend;
        GraphicsInfo.pDynamicState = DynamicState;
        GraphicsInfo.layout = Output->GBufferPipelineLayout;
        GraphicsInfo.renderPass = VK_NULL_HANDLE;
        Result = Vk.CreateGraphicsPipelines(GlobalRenderer.Device, GlobalRenderer.PipelineCache, 1, &GraphicsInfo, NULL, Out);
        Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[0], NULL);
        Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[1], NULL);
        return Result == VK_SUCCESS;
}

/* Composition pipeline (fullscreen triangle, no vertex input, no depth) for
 * the given swapchain color format; extracted so a format change can rebuild
 * it without touching anything else. */
static Bool RendererPipeline_CreateCompositionPipeline(RendererOutput* Output, VkFormat ColorFormat, VkPipeline* Out)
{
        ShaderVariantInfo Variant;
        VkPipelineShaderStageCreateInfo Stages[2];
        VkPipelineRenderingCreateInfo RenderingInfo;
        VkPipelineVertexInputStateCreateInfo VertexInput;
        VkPipelineInputAssemblyStateCreateInfo InputAssembly;
        VkPipelineViewportStateCreateInfo ViewportState;
        VkPipelineRasterizationStateCreateInfo Rasterization;
        VkPipelineMultisampleStateCreateInfo Multisample;
        VkPipelineDepthStencilStateCreateInfo DepthStencil;
        VkPipelineColorBlendStateCreateInfo ColorBlend;
        VkPipelineColorBlendAttachmentState BlendAttachments[1];
        VkPipelineDynamicStateCreateInfo DynamicState;
        VkDynamicState DynamicStates[2];
        VkGraphicsPipelineCreateInfo GraphicsInfo;
        VkShaderModule Modules[2];
        VkResult Result;

        if (!Shaders_GetVariantByIndex(ShaderComposition, 0, &Variant))
        {
                return false;
        }
        Modules[0] = RendererCore_CreateShaderModule(Variant.Stages[ShaderStageVertex]);
        Modules[1] = RendererCore_CreateShaderModule(Variant.Stages[ShaderStageFragment]);
        if (Modules[0] == VK_NULL_HANDLE || Modules[1] == VK_NULL_HANDLE)
        {
                Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[0], NULL);
                Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[1], NULL);
                return false;
        }
        memset(Stages, 0, sizeof(Stages));
        Stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        Stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        Stages[0].module = Modules[0];
        Stages[0].pName = "main";
        Stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        Stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        Stages[1].module = Modules[1];
        Stages[1].pName = "main";
        memset(&VertexInput, 0, sizeof(VertexInput));
        VertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        memset(&InputAssembly, 0, sizeof(InputAssembly));
        InputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        InputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        memset(&ViewportState, 0, sizeof(ViewportState));
        ViewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        ViewportState.viewportCount = 1;
        ViewportState.scissorCount = 1;
        memset(&Rasterization, 0, sizeof(Rasterization));
        Rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        Rasterization.polygonMode = VK_POLYGON_MODE_FILL;
        Rasterization.cullMode = VK_CULL_MODE_NONE;
        Rasterization.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        Rasterization.lineWidth = 1.0f;
        memset(&Multisample, 0, sizeof(Multisample));
        Multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        Multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        memset(&DepthStencil, 0, sizeof(DepthStencil));
        DepthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        DepthStencil.minDepthBounds = 0.0f;
        DepthStencil.maxDepthBounds = 1.0f;
        memset(BlendAttachments, 0, sizeof(BlendAttachments));
        BlendAttachments[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        memset(&ColorBlend, 0, sizeof(ColorBlend));
        ColorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        ColorBlend.attachmentCount = 1;
        ColorBlend.pAttachments = BlendAttachments;
        DynamicStates[0] = VK_DYNAMIC_STATE_VIEWPORT;
        DynamicStates[1] = VK_DYNAMIC_STATE_SCISSOR;
        memset(&DynamicState, 0, sizeof(DynamicState));
        DynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        DynamicState.dynamicStateCount = 2;
        DynamicState.pDynamicStates = DynamicStates;
        memset(&RenderingInfo, 0, sizeof(RenderingInfo));
        RenderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        RenderingInfo.colorAttachmentCount = 1;
        RenderingInfo.pColorAttachmentFormats = (VkFormat[1]){ ColorFormat };
        memset(&GraphicsInfo, 0, sizeof(GraphicsInfo));
        GraphicsInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        GraphicsInfo.pNext = &RenderingInfo;
        GraphicsInfo.stageCount = 2;
        GraphicsInfo.pStages = Stages;
        GraphicsInfo.pVertexInputState = &VertexInput;
        GraphicsInfo.pInputAssemblyState = &InputAssembly;
        GraphicsInfo.pViewportState = &ViewportState;
        GraphicsInfo.pRasterizationState = &Rasterization;
        GraphicsInfo.pMultisampleState = &Multisample;
        GraphicsInfo.pColorBlendState = &ColorBlend;
        GraphicsInfo.pDynamicState = &DynamicState;
        GraphicsInfo.layout = Output->CompositionPipelineLayout;
        GraphicsInfo.renderPass = VK_NULL_HANDLE;
        Result = Vk.CreateGraphicsPipelines(GlobalRenderer.Device, GlobalRenderer.PipelineCache, 1, &GraphicsInfo, NULL, Out);
        Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[0], NULL);
        Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[1], NULL);
        return Result == VK_SUCCESS;
}

/* Screen-space UI overlay pipeline: the Ui shader pair over the 20 byte
 * quad vertex (position, uv, color), straight-alpha blending into the
 * swapchain, no depth, the whole render area (the fragment stage clips
 * against the pushed rect). */
Bool RendererPipeline_CreateUiPipeline(RendererOutput* Output, VkFormat ColorFormat, VkPipeline* Out)
{
        ShaderVariantInfo Variant;
        VkPipelineShaderStageCreateInfo Stages[2];
        VkPipelineRenderingCreateInfo RenderingInfo;
        VkPipelineVertexInputStateCreateInfo VertexInput;
        VkVertexInputBindingDescription VertexBinding;
        VkVertexInputAttributeDescription VertexAttributes[3];
        VkPipelineInputAssemblyStateCreateInfo InputAssembly;
        VkPipelineViewportStateCreateInfo ViewportState;
        VkPipelineRasterizationStateCreateInfo Rasterization;
        VkPipelineMultisampleStateCreateInfo Multisample;
        VkPipelineDepthStencilStateCreateInfo DepthStencil;
        VkPipelineColorBlendStateCreateInfo ColorBlend;
        VkPipelineColorBlendAttachmentState BlendAttachments[1];
        VkPipelineDynamicStateCreateInfo DynamicState;
        VkDynamicState DynamicStates[2];
        VkGraphicsPipelineCreateInfo GraphicsInfo;
        VkShaderModule Modules[2];
        VkResult Result;

        if (!Shaders_GetVariantByIndex(ShaderUi, 0, &Variant))
        {
                return false;
        }
        Modules[0] = RendererCore_CreateShaderModule(Variant.Stages[ShaderStageVertex]);
        Modules[1] = RendererCore_CreateShaderModule(Variant.Stages[ShaderStageFragment]);
        if (Modules[0] == VK_NULL_HANDLE || Modules[1] == VK_NULL_HANDLE)
        {
                Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[0], NULL);
                Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[1], NULL);
                return false;
        }
        memset(Stages, 0, sizeof(Stages));
        Stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        Stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        Stages[0].module = Modules[0];
        Stages[0].pName = "main";
        Stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        Stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        Stages[1].module = Modules[1];
        Stages[1].pName = "main";
        memset(&VertexBinding, 0, sizeof(VertexBinding));
        VertexBinding.binding = 0;
        VertexBinding.stride = sizeof(RendererUiVertex);
        VertexBinding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        memset(VertexAttributes, 0, sizeof(VertexAttributes));
        VertexAttributes[0].location = 0;
        VertexAttributes[0].binding = 0;
        VertexAttributes[0].format = VK_FORMAT_R32G32_SFLOAT;
        VertexAttributes[0].offset = 0;
        VertexAttributes[1].location = 1;
        VertexAttributes[1].binding = 0;
        VertexAttributes[1].format = VK_FORMAT_R32G32_SFLOAT;
        VertexAttributes[1].offset = sizeof(F32) * 2;
        VertexAttributes[2].location = 2;
        VertexAttributes[2].binding = 0;
        VertexAttributes[2].format = VK_FORMAT_R8G8B8A8_UNORM;
        VertexAttributes[2].offset = sizeof(F32) * 4;
        memset(&VertexInput, 0, sizeof(VertexInput));
        VertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        VertexInput.vertexBindingDescriptionCount = 1;
        VertexInput.pVertexBindingDescriptions = &VertexBinding;
        VertexInput.vertexAttributeDescriptionCount = 3;
        VertexInput.pVertexAttributeDescriptions = VertexAttributes;
        memset(&InputAssembly, 0, sizeof(InputAssembly));
        InputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        InputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        memset(&ViewportState, 0, sizeof(ViewportState));
        ViewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        ViewportState.viewportCount = 1;
        ViewportState.scissorCount = 1;
        memset(&Rasterization, 0, sizeof(Rasterization));
        Rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        Rasterization.polygonMode = VK_POLYGON_MODE_FILL;
        Rasterization.cullMode = VK_CULL_MODE_NONE;
        Rasterization.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        Rasterization.lineWidth = 1.0f;
        memset(&Multisample, 0, sizeof(Multisample));
        Multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        Multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        memset(&DepthStencil, 0, sizeof(DepthStencil));
        DepthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        DepthStencil.minDepthBounds = 0.0f;
        DepthStencil.maxDepthBounds = 1.0f;
        memset(BlendAttachments, 0, sizeof(BlendAttachments));
        BlendAttachments[0].blendEnable = VK_TRUE;
        BlendAttachments[0].srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        BlendAttachments[0].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        BlendAttachments[0].colorBlendOp = VK_BLEND_OP_ADD;
        BlendAttachments[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        BlendAttachments[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        BlendAttachments[0].alphaBlendOp = VK_BLEND_OP_ADD;
        BlendAttachments[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        memset(&ColorBlend, 0, sizeof(ColorBlend));
        ColorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        ColorBlend.attachmentCount = 1;
        ColorBlend.pAttachments = BlendAttachments;
        DynamicStates[0] = VK_DYNAMIC_STATE_VIEWPORT;
        DynamicStates[1] = VK_DYNAMIC_STATE_SCISSOR;
        memset(&DynamicState, 0, sizeof(DynamicState));
        DynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        DynamicState.dynamicStateCount = 2;
        DynamicState.pDynamicStates = DynamicStates;
        memset(&RenderingInfo, 0, sizeof(RenderingInfo));
        RenderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        RenderingInfo.colorAttachmentCount = 1;
        RenderingInfo.pColorAttachmentFormats = (VkFormat[1]){ ColorFormat };
        memset(&GraphicsInfo, 0, sizeof(GraphicsInfo));
        GraphicsInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        GraphicsInfo.pNext = &RenderingInfo;
        GraphicsInfo.stageCount = 2;
        GraphicsInfo.pStages = Stages;
        GraphicsInfo.pVertexInputState = &VertexInput;
        GraphicsInfo.pInputAssemblyState = &InputAssembly;
        GraphicsInfo.pViewportState = &ViewportState;
        GraphicsInfo.pRasterizationState = &Rasterization;
        GraphicsInfo.pMultisampleState = &Multisample;
        GraphicsInfo.pColorBlendState = &ColorBlend;
        GraphicsInfo.pDynamicState = &DynamicState;
        GraphicsInfo.layout = Output->UiPipelineLayout;
        GraphicsInfo.renderPass = VK_NULL_HANDLE;
        Result = Vk.CreateGraphicsPipelines(GlobalRenderer.Device, GlobalRenderer.PipelineCache, 1, &GraphicsInfo, NULL, Out);
        Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[0], NULL);
        Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[1], NULL);
        return Result == VK_SUCCESS;
}

/* Depth-only shadow pipeline of the sun cascade: the Shadow shader's vertex
 * stage (empty fragment) over the mesh vertex binding, position only (the
 * depth pass consumes no other attribute), no color attachments, reusing
 * the G-buffer pipeline layout (its vertex push range covers the model
 * matrix the shadow pass pushes). */
static Bool RendererPipeline_CreateShadowPipeline(RendererOutput* Output, const ShaderVariantInfo* Variant, const VkPipelineVertexInputStateCreateInfo* VertexInput, const VkPipelineInputAssemblyStateCreateInfo* InputAssembly, const VkPipelineViewportStateCreateInfo* ViewportState, const VkPipelineRasterizationStateCreateInfo* Rasterization, const VkPipelineMultisampleStateCreateInfo* Multisample, const VkPipelineDepthStencilStateCreateInfo* DepthStencil, const VkPipelineDynamicStateCreateInfo* DynamicState, VkPipeline* Out)
{
        VkPipelineShaderStageCreateInfo Stages[2];
        VkPipelineRenderingCreateInfo RenderingInfo;
        VkPipelineColorBlendStateCreateInfo ColorBlend;
        VkGraphicsPipelineCreateInfo GraphicsInfo;
        VkShaderModule Modules[2];
        VkResult Result;

        Modules[0] = RendererCore_CreateShaderModule(Variant->Stages[ShaderStageVertex]);
        Modules[1] = RendererCore_CreateShaderModule(Variant->Stages[ShaderStageFragment]);
        if (Modules[0] == VK_NULL_HANDLE || Modules[1] == VK_NULL_HANDLE)
        {
                Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[0], NULL);
                Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[1], NULL);
                return false;
        }
        memset(Stages, 0, sizeof(Stages));
        Stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        Stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        Stages[0].module = Modules[0];
        Stages[0].pName = "main";
        Stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        Stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        Stages[1].module = Modules[1];
        Stages[1].pName = "main";
        memset(&RenderingInfo, 0, sizeof(RenderingInfo));
        RenderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        RenderingInfo.colorAttachmentCount = 0;
        RenderingInfo.pColorAttachmentFormats = NULL;
        RenderingInfo.depthAttachmentFormat = GlobalRenderer.DepthFormat;
        memset(&ColorBlend, 0, sizeof(ColorBlend));
        ColorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        ColorBlend.attachmentCount = 0; // depth only: some validators dislike a NULL blend state
        memset(&GraphicsInfo, 0, sizeof(GraphicsInfo));
        GraphicsInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        GraphicsInfo.pNext = &RenderingInfo;
        GraphicsInfo.stageCount = 2;
        GraphicsInfo.pStages = Stages;
        GraphicsInfo.pVertexInputState = VertexInput;
        GraphicsInfo.pInputAssemblyState = InputAssembly;
        GraphicsInfo.pViewportState = ViewportState;
        GraphicsInfo.pRasterizationState = Rasterization;
        GraphicsInfo.pMultisampleState = Multisample;
        GraphicsInfo.pDepthStencilState = DepthStencil;
        GraphicsInfo.pColorBlendState = &ColorBlend;
        GraphicsInfo.pDynamicState = DynamicState;
        GraphicsInfo.layout = Output->GBufferPipelineLayout;
        GraphicsInfo.renderPass = VK_NULL_HANDLE;
        Result = Vk.CreateGraphicsPipelines(GlobalRenderer.Device, GlobalRenderer.PipelineCache, 1, &GraphicsInfo, NULL, Out);
        Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[0], NULL);
        Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[1], NULL);
        return Result == VK_SUCCESS;
}

static Bool RendererPipeline_CreatePipelines(RendererOutput* Output)
{
        ShaderVariantInfo Variant;
        VkPipelineVertexInputStateCreateInfo VertexInput;
        VkPipelineVertexInputStateCreateInfo ShadowVertexInput;
        VkPipelineVertexInputStateCreateInfo ShadowTexturedVertexInput;
        VkVertexInputBindingDescription VertexBinding;
        VkVertexInputAttributeDescription VertexAttributes[3];
        VkVertexInputAttributeDescription ShadowVertexAttributes[1];
        VkVertexInputAttributeDescription ShadowTexturedVertexAttributes[2];
        VkPipelineInputAssemblyStateCreateInfo InputAssembly;
        VkPipelineViewportStateCreateInfo ViewportState;
        VkPipelineRasterizationStateCreateInfo Rasterization;
        VkPipelineMultisampleStateCreateInfo Multisample;
        VkPipelineDepthStencilStateCreateInfo DepthStencil;
        VkPipelineColorBlendStateCreateInfo ColorBlend;
        VkPipelineColorBlendAttachmentState BlendAttachments[2];
        VkPipelineDynamicStateCreateInfo DynamicState;
        VkDynamicState DynamicStates[2];
        U32 I;
        Bool Success = true;

        // Shared G-buffer state (the viewport and scissor are dynamic, so the
        // pipelines never depend on the output size)
        memset(&VertexBinding, 0, sizeof(VertexBinding));
        VertexBinding.binding = 0;
        VertexBinding.stride = sizeof(RendererVertex);
        VertexBinding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        memset(VertexAttributes, 0, sizeof(VertexAttributes));
        VertexAttributes[0].location = 0;
        VertexAttributes[0].binding = 0;
        VertexAttributes[0].format = VK_FORMAT_R32G32B32_SFLOAT;
        VertexAttributes[0].offset = 0;
        VertexAttributes[1].location = 1;
        VertexAttributes[1].binding = 0;
        VertexAttributes[1].format = VK_FORMAT_R32G32B32_SFLOAT;
        VertexAttributes[1].offset = sizeof(F32) * 3;
        VertexAttributes[2].location = 2;
        VertexAttributes[2].binding = 0;
        VertexAttributes[2].format = VK_FORMAT_R32G32_SFLOAT;
        VertexAttributes[2].offset = sizeof(F32) * 6;
        memset(&VertexInput, 0, sizeof(VertexInput));
        VertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        VertexInput.vertexBindingDescriptionCount = 1;
        VertexInput.pVertexBindingDescriptions = &VertexBinding;
        VertexInput.vertexAttributeDescriptionCount = 3;
        VertexInput.pVertexAttributeDescriptions = VertexAttributes;
        // the depth-only shadow stage consumes just the position: its own
        // attribute table keeps the unused normal and uv out of the pipeline
        memset(ShadowVertexAttributes, 0, sizeof(ShadowVertexAttributes));
        ShadowVertexAttributes[0].location = 0;
        ShadowVertexAttributes[0].binding = 0;
        ShadowVertexAttributes[0].format = VK_FORMAT_R32G32B32_SFLOAT;
        ShadowVertexAttributes[0].offset = 0;
        memset(&ShadowVertexInput, 0, sizeof(ShadowVertexInput));
        ShadowVertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        ShadowVertexInput.vertexBindingDescriptionCount = 1;
        ShadowVertexInput.pVertexBindingDescriptions = &VertexBinding;
        ShadowVertexInput.vertexAttributeDescriptionCount = 1;
        ShadowVertexInput.pVertexAttributeDescriptions = ShadowVertexAttributes;
        // the textured shadow stage consumes the position and the uv only:
        // its own table keeps the unused normal out of the pipeline
        memset(ShadowTexturedVertexAttributes, 0, sizeof(ShadowTexturedVertexAttributes));
        ShadowTexturedVertexAttributes[0].location = 0;
        ShadowTexturedVertexAttributes[0].binding = 0;
        ShadowTexturedVertexAttributes[0].format = VK_FORMAT_R32G32B32_SFLOAT;
        ShadowTexturedVertexAttributes[0].offset = 0;
        ShadowTexturedVertexAttributes[1].location = 2;
        ShadowTexturedVertexAttributes[1].binding = 0;
        ShadowTexturedVertexAttributes[1].format = VK_FORMAT_R32G32_SFLOAT;
        ShadowTexturedVertexAttributes[1].offset = sizeof(F32) * 6;
        memset(&ShadowTexturedVertexInput, 0, sizeof(ShadowTexturedVertexInput));
        ShadowTexturedVertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        ShadowTexturedVertexInput.vertexBindingDescriptionCount = 1;
        ShadowTexturedVertexInput.pVertexBindingDescriptions = &VertexBinding;
        ShadowTexturedVertexInput.vertexAttributeDescriptionCount = 2;
        ShadowTexturedVertexInput.pVertexAttributeDescriptions = ShadowTexturedVertexAttributes;
        memset(&InputAssembly, 0, sizeof(InputAssembly));
        InputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        InputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        memset(&ViewportState, 0, sizeof(ViewportState));
        ViewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        ViewportState.viewportCount = 1;
        ViewportState.scissorCount = 1;
        memset(&Rasterization, 0, sizeof(Rasterization));
        Rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        Rasterization.polygonMode = VK_POLYGON_MODE_FILL;
        Rasterization.cullMode = VK_CULL_MODE_BACK_BIT;
        // The spec computes a triangle's area in y-down framebuffer
        // coordinates with a leading minus sign (a = -1/2 * shoelace), so a
        // triangle that is counter-clockwise in the authored, y-up geometry
        // (the GL convention the client's meshes use) stays positive-area
        // after the projection's Y flip and is front-facing for
        // COUNTER_CLOCKWISE. CLOCKWISE here classified every outward face as
        // back and showed the mesh interiors instead.
        Rasterization.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        Rasterization.lineWidth = 1.0f;
        memset(&Multisample, 0, sizeof(Multisample));
        Multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        Multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        memset(&DepthStencil, 0, sizeof(DepthStencil));
        DepthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        DepthStencil.depthTestEnable = VK_TRUE;
        DepthStencil.depthWriteEnable = VK_TRUE;
        DepthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
        DepthStencil.minDepthBounds = 0.0f;
        DepthStencil.maxDepthBounds = 1.0f;
        memset(BlendAttachments, 0, sizeof(BlendAttachments));
        BlendAttachments[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        BlendAttachments[1].colorWriteMask = BlendAttachments[0].colorWriteMask;
        memset(&ColorBlend, 0, sizeof(ColorBlend));
        ColorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        ColorBlend.attachmentCount = 2;
        ColorBlend.pAttachments = BlendAttachments;
        DynamicStates[0] = VK_DYNAMIC_STATE_VIEWPORT;
        DynamicStates[1] = VK_DYNAMIC_STATE_SCISSOR;
        memset(&DynamicState, 0, sizeof(DynamicState));
        DynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        DynamicState.dynamicStateCount = 2;
        DynamicState.pDynamicStates = DynamicStates;

        // G-buffer pipelines, one per compiled variant (see the shaders module)
        for (I = 0; I < Shaders_GetVariantCount(ShaderGBuffer); ++I)
        {
                C8 Name[48];

                if (!Shaders_GetVariantByIndex(ShaderGBuffer, I, &Variant)
                        || !RendererPipeline_CreateGBufferPipeline(Output, &Variant, &Output->GBufferPipelines[I], &VertexInput, &InputAssembly, &ViewportState, &Rasterization, &Multisample, &DepthStencil, &ColorBlend, &DynamicState))
                {
                        Success = false;
                        break;
                }
                snprintf(Name, sizeof(Name), "G-buffer (flags 0x%x)", (unsigned)Variant.Flags);
                RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)Output->GBufferPipelines[I], Name);
        }

        // Binning and lighting compute pipelines (shared layout)
        if (Success && !RendererPipeline_CreateComputePipeline(ShaderClusterBinning, Output->LightingPipelineLayout, &Output->BinningPipeline))
        {
                Success = false;
        }
        else if (Success)
        {
                RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)Output->BinningPipeline, "cluster light binning");
        }
        if (Success && !RendererPipeline_CreateComputePipeline(ShaderLighting, Output->LightingPipelineLayout, &Output->LightingPipeline))
        {
                Success = false;
        }
        else if (Success)
        {
                RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)Output->LightingPipeline, "clustered deferred lighting");
        }

        // Sun shadow pipelines, one per compiled shadow variant (the textured
        // one samples the base color alpha so cutouts cast perforated shadows;
        // it consumes the full vertex format for the uv)
        for (I = 0; Success && I < Shaders_GetVariantCount(ShaderShadow); ++I)
        {
                C8 Name[48];

                if (!Shaders_GetVariantByIndex(ShaderShadow, I, &Variant)
                        || !RendererPipeline_CreateShadowPipeline(Output, &Variant,
                                (Variant.Flags & ShaderFlagTextured) != 0 ? &ShadowTexturedVertexInput : &ShadowVertexInput,
                                &InputAssembly, &ViewportState, &Rasterization, &Multisample, &DepthStencil, &DynamicState,
                                &Output->ShadowPipelines[I]))
                {
                        Success = false;
                        break;
                }
                snprintf(Name, sizeof(Name), "sun shadow depth (flags 0x%x)", (unsigned)Variant.Flags);
                RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)Output->ShadowPipelines[I], Name);
        }

        // Composition pipeline for the current swapchain format
        if (Success && !RendererPipeline_CreateCompositionPipeline(Output, Output->SwapchainFormat, &Output->CompositionPipeline))
        {
                Success = false;
        }
        else if (Success)
        {
                RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)Output->CompositionPipeline, "tone map composition");
        }

        // UI overlay pipeline for the same format, plus its descriptor sets
        if (Success && !RendererPipeline_CreateUiPipeline(Output, Output->SwapchainFormat, &Output->UiPipeline))
        {
                Success = false;
        }
        else if (Success)
        {
                RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)Output->UiPipeline, "ui overlay");
        }
        if (Success && !RendererPipeline_CreateUiDescriptorSets(Output))
        {
                Success = false;
        }
        if (Success)
        {
                Output->PipelineFormat = Output->SwapchainFormat;
        }
        return Success;
}

// Entry points

Bool RendererPipeline_CreateStaticObjects(RendererOutput* Output)
{
        // the shadow map is size independent: one cascade, fixed resolution.
        // The view samples depth only (the D24S8 fallback's stencil stays out);
        // the frame barriers carry both aspects.
        if (!RendererMemory_CreateImage(&Output->Shadow, RENDERER_SHADOW_SIZE, RENDERER_SHADOW_SIZE, 1, GlobalRenderer.DepthFormat,
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_DEPTH_BIT))
        {
                return false;
        }
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)Output->Shadow.Image, "sun shadow cascade");
        if (!RendererPipeline_CreateSamplers(Output)
                || !RendererPipeline_CreateSetLayouts(Output)
                || !RendererPipeline_CreateDescriptorSets(Output)
                || !RendererPipeline_CreatePipelineLayouts(Output)
                || !RendererPipeline_CreatePipelines(Output))
        {
                RendererPipeline_DestroyStaticObjects(Output);
                return false;
        }
        return true;
}

void RendererPipeline_DestroyStaticObjects(RendererOutput* Output)
{
        U32 I;

        RendererPipeline_DestroyUiObjects(Output);
        for (I = 0; I < SHADER_MAX_VARIANTS; ++I)
        {
                Vk.DestroyPipeline(GlobalRenderer.Device, Output->GBufferPipelines[I], NULL);
                Output->GBufferPipelines[I] = VK_NULL_HANDLE;
        }
        for (I = 0; I < SHADER_MAX_VARIANTS; ++I)
        {
                Vk.DestroyPipeline(GlobalRenderer.Device, Output->ShadowPipelines[I], NULL);
                Output->ShadowPipelines[I] = VK_NULL_HANDLE;
        }
        Vk.DestroyPipeline(GlobalRenderer.Device, Output->UiPipeline, NULL);
        Vk.DestroyPipeline(GlobalRenderer.Device, Output->CompositionPipeline, NULL);
        Vk.DestroyPipeline(GlobalRenderer.Device, Output->LightingPipeline, NULL);
        Vk.DestroyPipeline(GlobalRenderer.Device, Output->BinningPipeline, NULL);
        Output->UiPipeline = VK_NULL_HANDLE;
        Output->CompositionPipeline = VK_NULL_HANDLE;
        Output->LightingPipeline = VK_NULL_HANDLE;
        Output->BinningPipeline = VK_NULL_HANDLE;
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->UiPipelineLayout, NULL);
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->CompositionPipelineLayout, NULL);
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->LightingPipelineLayout, NULL);
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->GBufferPipelineLayout, NULL);
        Output->UiPipelineLayout = VK_NULL_HANDLE;
        Output->CompositionPipelineLayout = VK_NULL_HANDLE;
        Output->LightingPipelineLayout = VK_NULL_HANDLE;
        Output->GBufferPipelineLayout = VK_NULL_HANDLE;
        Vk.DestroyDescriptorPool(GlobalRenderer.Device, Output->UiDescriptorPool, NULL);
        Vk.DestroyDescriptorPool(GlobalRenderer.Device, Output->DescriptorPool, NULL);
        Output->UiDescriptorPool = VK_NULL_HANDLE;
        Output->DescriptorPool = VK_NULL_HANDLE;
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->UiSetLayout, NULL);
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->CompositionSetLayout, NULL);
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->ComputeSetLayout, NULL);
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->FrameSetLayout, NULL);
        Output->UiSetLayout = VK_NULL_HANDLE;
        Output->CompositionSetLayout = VK_NULL_HANDLE;
        Output->ComputeSetLayout = VK_NULL_HANDLE;
        Output->FrameSetLayout = VK_NULL_HANDLE;
        Vk.DestroySampler(GlobalRenderer.Device, Output->LinearSampler, NULL);
        Vk.DestroySampler(GlobalRenderer.Device, Output->PointSampler, NULL);
        Vk.DestroySampler(GlobalRenderer.Device, Output->ShadowSampler, NULL);
        Output->LinearSampler = VK_NULL_HANDLE;
        Output->PointSampler = VK_NULL_HANDLE;
        Output->ShadowSampler = VK_NULL_HANDLE;
        RendererMemory_DestroyImage(&Output->Shadow);
        for (I = 0; I < Output->FrameSlotCount; ++I)
        {
                Output->ComputeSets[I] = VK_NULL_HANDLE;
                Output->Frames[I].FrameSet = VK_NULL_HANDLE;
        }
}

Bool RendererPipeline_RecreateCompositionPipeline(RendererOutput* Output, VkFormat ColorFormat)
{
        VkPipeline Pipeline = VK_NULL_HANDLE;

        if (!RendererPipeline_CreateCompositionPipeline(Output, ColorFormat, &Pipeline))
        {
                return false; // the old pipeline stays valid
        }
        Vk.DestroyPipeline(GlobalRenderer.Device, Output->CompositionPipeline, NULL);
        Output->CompositionPipeline = Pipeline;
        Output->PipelineFormat = ColorFormat;
        RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)Pipeline, "tone map composition");
        return true;
}

Bool RendererPipeline_RecreateUiPipeline(RendererOutput* Output, VkFormat ColorFormat)
{
        VkPipeline Pipeline = VK_NULL_HANDLE;

        if (!RendererPipeline_CreateUiPipeline(Output, ColorFormat, &Pipeline))
        {
                return false; // the old pipeline stays valid
        }
        Vk.DestroyPipeline(GlobalRenderer.Device, Output->UiPipeline, NULL);
        Output->UiPipeline = Pipeline;
        RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)Pipeline, "ui overlay");
        return true;
}

// UI overlay objects owned by the output alone: the per-frame-slot staging
// buffers (grown at record time) and the host staging arrays. The pipeline,
// layout, set layout and descriptor pool belong to the static objects and
// are destroyed by RendererPipeline_DestroyStaticObjects, which calls here
// first.

void RendererPipeline_DestroyUiObjects(RendererOutput* Output)
{
        U32 I;

        for (I = 0; I < RENDERER_MAX_FRAMES; ++I)
        {
                RendererMemory_DestroyBuffer(&Output->UiIndexBuffers[I]);
                RendererMemory_DestroyBuffer(&Output->UiVertexBuffers[I]);
                Output->UiVertexCapacityOnDevice[I] = 0;
                Output->UiIndexCapacityOnDevice[I] = 0;
                memset(&Output->UiSets[I], 0, sizeof(Output->UiSets[I]));
        }
        if (Output->UiBatches)
        {
                MemoryGp_Free(GlobalRenderer.Gp, Output->UiBatches);
                Output->UiBatches = NULL;
        }
        if (Output->UiVertices)
        {
                MemoryGp_Free(GlobalRenderer.Gp, Output->UiVertices);
                Output->UiVertices = NULL;
        }
        if (Output->UiIndices)
        {
                MemoryGp_Free(GlobalRenderer.Gp, Output->UiIndices);
                Output->UiIndices = NULL;
        }
        Output->UiBatchCount = 0;
        Output->UiBatchCapacity = 0;
        Output->UiVertexCount = 0;
        Output->UiVertexCapacity = 0;
        Output->UiIndexCount = 0;
        Output->UiIndexCapacity = 0;
}
