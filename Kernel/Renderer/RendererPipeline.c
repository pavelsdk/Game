/*
        RendererPipeline.c - the module-level material set layout and pool
        chain, the size-independent pipeline objects (samplers, descriptor set
        layouts and pool, the descriptor sets, the pipeline layouts and the
        pipelines: one G-buffer pipeline per compiled shader variant, plus
        light binning compute, lighting compute, TAA resolve compute and
        composition graphics), created once per output, and the size-dependent
        descriptor writes redone whenever the render targets are recreated.
*/

#include "RendererInternal.h"
#include "../Gi/Gi.h" // the probe grid bindings of the light passes (the Gi module, or the neutral dummies)

// Material sets of one descriptor pool of the module chain (a new pool joins
// the chain whenever every set of the previous one is allocated).
#define RENDERER_MATERIAL_SETS_PER_POOL 256

// Module-level objects (shared by every output)

Bool RendererPipeline_CreateModuleObjects()
{
        VkDescriptorSetLayoutBinding MaterialBindings[4];
        VkDescriptorSetLayoutCreateInfo LayoutInfo;

        memset(MaterialBindings, 0, sizeof(MaterialBindings));
        MaterialBindings[0].binding = 0; // base color (sRGB view)
        MaterialBindings[1].binding = 1; // normal map
        MaterialBindings[2].binding = 2; // metallic (b) roughness (g)
        MaterialBindings[3].binding = 3; // emission (sRGB view)
        MaterialBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        MaterialBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        MaterialBindings[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        MaterialBindings[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        MaterialBindings[0].descriptorCount = 1;
        MaterialBindings[1].descriptorCount = 1;
        MaterialBindings[2].descriptorCount = 1;
        MaterialBindings[3].descriptorCount = 1;
        MaterialBindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        MaterialBindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        MaterialBindings[2].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        MaterialBindings[3].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        memset(&LayoutInfo, 0, sizeof(LayoutInfo));
        LayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        LayoutInfo.bindingCount = 4;
        LayoutInfo.pBindings = MaterialBindings;
        if (Vk.CreateDescriptorSetLayout(GlobalRenderer.Device, &LayoutInfo, NULL, &GlobalRenderer.MaterialSetLayout) != VK_SUCCESS)
        {
                return false;
        }
        GlobalRenderer.SetPools = ContainerArray_Create(GlobalRenderer.Gp, sizeof(VkDescriptorPool), MemoryTagRenderer);
        if (GlobalRenderer.SetPools == NULL)
        {
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, GlobalRenderer.MaterialSetLayout, NULL);
                GlobalRenderer.MaterialSetLayout = VK_NULL_HANDLE;
                return false;
        }
        return true;
}

void RendererPipeline_DestroyModuleObjects()
{
        VkDescriptorPool* Pools;
        U32 Count;
        U32 I;

        if (GlobalRenderer.SetPools != NULL)
        {
                Pools = (VkDescriptorPool*)ContainerArray_GetBuffer(GlobalRenderer.SetPools);
                Count = ContainerArray_GetCount(GlobalRenderer.SetPools);
                for (I = 0; I < Count; ++I)
                {
                        Vk.DestroyDescriptorPool(GlobalRenderer.Device, Pools[I], NULL);
                }
                ContainerArray_Destroy(GlobalRenderer.SetPools);
                GlobalRenderer.SetPools = NULL;
        }
        GlobalRenderer.DefaultMaterialSet = VK_NULL_HANDLE;
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, GlobalRenderer.MaterialSetLayout, NULL);
        GlobalRenderer.MaterialSetLayout = VK_NULL_HANDLE;
}

/* One fresh pool of the chain: free-able sets so the mesh retire path can
 * return them. Returns VK_NULL_HANDLE when the pool cannot be created. */
static VkDescriptorPool RendererPipeline_NewSetPool()
{
        VkDescriptorPoolSize Sizes[1];
        VkDescriptorPoolCreateInfo PoolInfo;
        VkDescriptorPool Pool;

        memset(Sizes, 0, sizeof(Sizes));
        Sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Sizes[0].descriptorCount = RENDERER_MATERIAL_SETS_PER_POOL * 4;
        memset(&PoolInfo, 0, sizeof(PoolInfo));
        PoolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        PoolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        PoolInfo.maxSets = RENDERER_MATERIAL_SETS_PER_POOL;
        PoolInfo.poolSizeCount = 1;
        PoolInfo.pPoolSizes = Sizes;
        if (Vk.CreateDescriptorPool(GlobalRenderer.Device, &PoolInfo, NULL, &Pool) != VK_SUCCESS)
        {
                return VK_NULL_HANDLE;
        }
        if (ContainerArray_Push(GlobalRenderer.SetPools, &Pool) == NULL)
        {
                Vk.DestroyDescriptorPool(GlobalRenderer.Device, Pool, NULL);
                return VK_NULL_HANDLE;
        }
        return Pool;
}

Bool RendererPipeline_AllocateMaterialSet(VkDescriptorSet* OutSet, VkDescriptorPool* OutPool, const RendererTexture* Albedo, const RendererTexture* Normal, const RendererTexture* MetallicRoughness, const RendererTexture* Emissive)
{
        VkDescriptorPool Pool;
        VkDescriptorSetAllocateInfo AllocInfo;
        VkDescriptorSet Set = VK_NULL_HANDLE;
        VkDescriptorImageInfo ImageInfos[4];
        VkWriteDescriptorSet Writes[4];
        U32 I;

        if (OutSet == NULL || OutPool == NULL || Albedo == NULL || Normal == NULL || MetallicRoughness == NULL || Emissive == NULL)
        {
                return false;
        }
        Pool = VK_NULL_HANDLE;
        if (GlobalRenderer.SetPools != NULL && ContainerArray_GetCount(GlobalRenderer.SetPools) > 0)
        {
                VkDescriptorPool* Pools = (VkDescriptorPool*)ContainerArray_GetBuffer(GlobalRenderer.SetPools);
                U32 PoolCount = ContainerArray_GetCount(GlobalRenderer.SetPools);
                U32 PoolIndex;

                // walk newest first: a freed set returns its pool's capacity,
                // so an earlier pool may serve the next create (the chain only
                // grows when every pool is full)
                for (PoolIndex = PoolCount; PoolIndex > 0; --PoolIndex)
                {
                        Pool = Pools[PoolIndex - 1];
                        memset(&AllocInfo, 0, sizeof(AllocInfo));
                        AllocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
                        AllocInfo.descriptorPool = Pool;
                        AllocInfo.descriptorSetCount = 1;
                        AllocInfo.pSetLayouts = &GlobalRenderer.MaterialSetLayout;
                        if (Vk.AllocateDescriptorSets(GlobalRenderer.Device, &AllocInfo, &Set) == VK_SUCCESS)
                        {
                                break;
                        }
                        Pool = VK_NULL_HANDLE; // full: try the next older pool
                }
        }
        if (Pool == VK_NULL_HANDLE)
        {
                Pool = RendererPipeline_NewSetPool();
                if (Pool == VK_NULL_HANDLE)
                {
                        return false;
                }
                memset(&AllocInfo, 0, sizeof(AllocInfo));
                AllocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
                AllocInfo.descriptorPool = Pool;
                AllocInfo.descriptorSetCount = 1;
                AllocInfo.pSetLayouts = &GlobalRenderer.MaterialSetLayout;
                if (Vk.AllocateDescriptorSets(GlobalRenderer.Device, &AllocInfo, &Set) != VK_SUCCESS)
                {
                        return false;
                }
        }
        memset(ImageInfos, 0, sizeof(ImageInfos));
        ImageInfos[0].sampler = Albedo->Sampler;
        ImageInfos[0].imageView = Albedo->Image.View;
        ImageInfos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[1].sampler = Normal->Sampler;
        ImageInfos[1].imageView = Normal->Image.View;
        ImageInfos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[2].sampler = MetallicRoughness->Sampler;
        ImageInfos[2].imageView = MetallicRoughness->Image.View;
        ImageInfos[2].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[3].sampler = Emissive->Sampler;
        ImageInfos[3].imageView = Emissive->Image.View;
        ImageInfos[3].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        memset(Writes, 0, sizeof(Writes));
        for (I = 0; I < 4; ++I)
        {
                Writes[I].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                Writes[I].dstSet = Set;
                Writes[I].dstBinding = I;
                Writes[I].descriptorCount = 1;
                Writes[I].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                Writes[I].pImageInfo = &ImageInfos[I];
        }
        Vk.UpdateDescriptorSets(GlobalRenderer.Device, 4, Writes, 0, NULL);
        *OutSet = Set;
        *OutPool = Pool;
        return true;
}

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
        return true;
}

// Descriptor set layouts

static Bool RendererPipeline_CreateSetLayouts(RendererOutput* Output)
{
        VkDescriptorSetLayoutBinding FrameBindings[2];
        VkDescriptorSetLayoutBinding ComputeBindings[13];
        VkDescriptorSetLayoutBinding ForwardBindings[8];
        VkDescriptorSetLayoutBinding TaaBindings[5];
        VkDescriptorSetLayoutBinding DrawBindings[1];
        VkDescriptorSetLayoutBinding CompositionBindings[1];
        VkDescriptorSetLayoutCreateInfo Info;

        memset(FrameBindings, 0, sizeof(FrameBindings));
        FrameBindings[0].binding = 0;
        FrameBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        FrameBindings[0].descriptorCount = 1;
        FrameBindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT; // the forward fragment stage reads the frame uniform too
        FrameBindings[1].binding = 1;
        FrameBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        FrameBindings[1].descriptorCount = 1;
        FrameBindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT; // the PhosphorShadows page table of the lighting, forward and GI relight passes
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        Info.bindingCount = 2;
        Info.pBindings = FrameBindings;
        if (Vk.CreateDescriptorSetLayout(GlobalRenderer.Device, &Info, NULL, &Output->FrameSetLayout) != VK_SUCCESS)
        {
                return false;
        }

        memset(ComputeBindings, 0, sizeof(ComputeBindings));
        ComputeBindings[0].binding = 0; // albedo
        ComputeBindings[1].binding = 1; // normal + roughness
        ComputeBindings[2].binding = 2; // depth
        ComputeBindings[3].binding = 3; // lights (frame in flight)
        ComputeBindings[4].binding = 4; // cluster light lists
        ComputeBindings[5].binding = 5; // hdr storage image
        ComputeBindings[6].binding = 6; // emission (the lighting pass adds it after the lights)
        ComputeBindings[7].binding = 7; // the sun shadow cascade array (the sun term of the lighting pass)
        ComputeBindings[8].binding = 8; // the GI probe grid's A term
        ComputeBindings[9].binding = 9; // the GI probe grid's B term
        ComputeBindings[10].binding = 10; // the GI frame data (the probe origins and the update state)
        ComputeBindings[11].binding = 11; // the PhosphorShadows page atlas (the local light term of the lighting pass)
        ComputeBindings[12].binding = 12; // the PhosphorShadows cluster visibility masks (the binning pass writes them, the lighting pass reads them)
        ComputeBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ComputeBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ComputeBindings[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ComputeBindings[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        ComputeBindings[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        ComputeBindings[5].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        ComputeBindings[6].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ComputeBindings[7].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ComputeBindings[8].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ComputeBindings[9].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ComputeBindings[10].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        ComputeBindings[11].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ComputeBindings[12].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        {
                U32 I;
                for (I = 0; I < 13; ++I)
                {
                        ComputeBindings[I].descriptorCount = 1;
                        ComputeBindings[I].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                }
        }
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        Info.bindingCount = 13;
        Info.pBindings = ComputeBindings;
        if (Vk.CreateDescriptorSetLayout(GlobalRenderer.Device, &Info, NULL, &Output->ComputeSetLayout) != VK_SUCCESS)
        {
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->FrameSetLayout, NULL);
                Output->FrameSetLayout = VK_NULL_HANDLE;
                return false;
        }

        // the forward pass shades with the same light data the deferred pass
        // resolves: the frame's lights, the cluster light lists, the sun
        // shadow cascade array and the local light page atlas
        memset(ForwardBindings, 0, sizeof(ForwardBindings));
        ForwardBindings[0].binding = 0; // lights (frame in flight)
        ForwardBindings[1].binding = 1; // cluster light lists
        ForwardBindings[2].binding = 2; // the sun shadow cascade array
        ForwardBindings[3].binding = 3; // the GI probe grid's A term
        ForwardBindings[4].binding = 4; // the GI probe grid's B term
        ForwardBindings[5].binding = 5; // the GI frame data
        ForwardBindings[6].binding = 6; // the PhosphorShadows page atlas
        ForwardBindings[7].binding = 7; // the PhosphorShadows cluster visibility masks (the cheap tier below full quality)
        ForwardBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        ForwardBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        ForwardBindings[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ForwardBindings[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ForwardBindings[4].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ForwardBindings[5].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        ForwardBindings[6].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ForwardBindings[7].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        ForwardBindings[0].descriptorCount = 1;
        ForwardBindings[1].descriptorCount = 1;
        ForwardBindings[2].descriptorCount = 1;
        ForwardBindings[3].descriptorCount = 1;
        ForwardBindings[4].descriptorCount = 1;
        ForwardBindings[5].descriptorCount = 1;
        ForwardBindings[6].descriptorCount = 1;
        ForwardBindings[7].descriptorCount = 1;
        ForwardBindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        ForwardBindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        ForwardBindings[2].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        ForwardBindings[3].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        ForwardBindings[4].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        ForwardBindings[5].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        ForwardBindings[6].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        ForwardBindings[7].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        Info.bindingCount = 8;
        Info.pBindings = ForwardBindings;
        if (Vk.CreateDescriptorSetLayout(GlobalRenderer.Device, &Info, NULL, &Output->ForwardSetLayout) != VK_SUCCESS)
        {
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->ComputeSetLayout, NULL);
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->FrameSetLayout, NULL);
                Output->ComputeSetLayout = VK_NULL_HANDLE;
                Output->FrameSetLayout = VK_NULL_HANDLE;
                return false;
        }

        memset(TaaBindings, 0, sizeof(TaaBindings));
        TaaBindings[0].binding = 0; // this frame's HDR (jittered)
        TaaBindings[1].binding = 1; // the previous resolve (the history)
        TaaBindings[2].binding = 2; // depth
        TaaBindings[3].binding = 3; // the resolve storage image
        TaaBindings[4].binding = 4; // the M0 motion vector + the dynamic-pixel flag
        TaaBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        TaaBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        TaaBindings[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        TaaBindings[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        TaaBindings[4].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        {
                U32 I;

                for (I = 0; I < 5; ++I)
                {
                        TaaBindings[I].descriptorCount = 1;
                        TaaBindings[I].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                }
        }
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        Info.bindingCount = 5;
        Info.pBindings = TaaBindings;
        if (Vk.CreateDescriptorSetLayout(GlobalRenderer.Device, &Info, NULL, &Output->TaaSetLayout) != VK_SUCCESS)
        {
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->ForwardSetLayout, NULL);
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->ComputeSetLayout, NULL);
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->FrameSetLayout, NULL);
                Output->ForwardSetLayout = VK_NULL_HANDLE;
                Output->ComputeSetLayout = VK_NULL_HANDLE;
                Output->FrameSetLayout = VK_NULL_HANDLE;
                return false;
        }

        // set 2 of the G-buffer and forward pipelines: the per-draw previous
        // model transforms (the M0 motion vectors) - a storage buffer the
        // shared G-buffer vertex stage reads
        memset(DrawBindings, 0, sizeof(DrawBindings));
        DrawBindings[0].binding = 0;
        DrawBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        DrawBindings[0].descriptorCount = 1;
        DrawBindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        Info.bindingCount = 1;
        Info.pBindings = DrawBindings;
        if (Vk.CreateDescriptorSetLayout(GlobalRenderer.Device, &Info, NULL, &Output->DrawSetLayout) != VK_SUCCESS)
        {
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->TaaSetLayout, NULL);
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->ForwardSetLayout, NULL);
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->ComputeSetLayout, NULL);
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->FrameSetLayout, NULL);
                Output->TaaSetLayout = VK_NULL_HANDLE;
                Output->ForwardSetLayout = VK_NULL_HANDLE;
                Output->ComputeSetLayout = VK_NULL_HANDLE;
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
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->DrawSetLayout, NULL);
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->TaaSetLayout, NULL);
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->ForwardSetLayout, NULL);
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->ComputeSetLayout, NULL);
                Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->FrameSetLayout, NULL);
                Output->DrawSetLayout = VK_NULL_HANDLE;
                Output->TaaSetLayout = VK_NULL_HANDLE;
                Output->ForwardSetLayout = VK_NULL_HANDLE;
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
        VkDescriptorSetLayout Layouts[RENDERER_MAX_FRAMES * 4 + 4];
        VkDescriptorSetAllocateInfo AllocInfo;
        VkWriteDescriptorSet Writes[2];
        VkDescriptorBufferInfo BufferInfos[2];
        VkWriteDescriptorSet DrawWrite;
        VkDescriptorBufferInfo DrawInfo;
        U32 I;
        U32 SetCount;

        // FrameSlotCount frame, compute, forward and draw sets, two TAA sets
        // (one per resolve parity) and two composition sets (one per resolve
        // parity)
        SetCount = Output->FrameSlotCount * 4 + 4;
        memset(Sizes, 0, sizeof(Sizes));
        Sizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        Sizes[0].descriptorCount = Output->FrameSlotCount * 4; // the frame uniform, the local shadow page table of the frame sets, the Gi frame data of the compute sets and of the forward sets
        Sizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Sizes[1].descriptorCount = Output->FrameSlotCount * 12 + 10; // compute: 8 each (albedo, normal, depth, emission, shadows, the local page atlas, two GI probe grids), forward: 4 each (shadows, the local page atlas, two GI probe grids), the two TAA parities: 4 each, the two composition parities: 1 each
        Sizes[2].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        Sizes[2].descriptorCount = Output->FrameSlotCount * 7; // compute: lights, clusters, the PhosphorShadows visibility masks; forward: lights, clusters, the masks again; the draw sets: the per-draw previous transforms
        Sizes[3].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        Sizes[3].descriptorCount = Output->FrameSlotCount + 2; // compute HDR + TAA resolve
        memset(&PoolInfo, 0, sizeof(PoolInfo));
        PoolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        PoolInfo.maxSets = SetCount;
        PoolInfo.poolSizeCount = 4;
        PoolInfo.pPoolSizes = Sizes;
        if (Vk.CreateDescriptorPool(GlobalRenderer.Device, &PoolInfo, NULL, &Output->DescriptorPool) != VK_SUCCESS)
        {
                return false;
        }

        memset(Layouts, 0, sizeof(Layouts));
        for (I = 0; I < SetCount; ++I)
        {
                Layouts[I] = (I < Output->FrameSlotCount) ? Output->FrameSetLayout
                        : (I < Output->FrameSlotCount * 2) ? Output->ComputeSetLayout
                        : (I < Output->FrameSlotCount * 3) ? Output->ForwardSetLayout
                        : (I < Output->FrameSlotCount * 4) ? Output->DrawSetLayout
                        : (I < Output->FrameSlotCount * 4 + 2) ? Output->TaaSetLayout : Output->CompositionSetLayout;
        }
        memset(&AllocInfo, 0, sizeof(AllocInfo));
        AllocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        AllocInfo.descriptorPool = Output->DescriptorPool;
        AllocInfo.descriptorSetCount = SetCount;
        AllocInfo.pSetLayouts = Layouts;
        {
                VkDescriptorSet Sets[RENDERER_MAX_FRAMES * 4 + 4];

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
                        Output->ForwardSets[I] = Sets[Output->FrameSlotCount * 2 + I];
                        Output->DrawSets[I] = Sets[Output->FrameSlotCount * 3 + I];
                }
                Output->TaaSets[0] = Sets[Output->FrameSlotCount * 4];
                Output->TaaSets[1] = Sets[Output->FrameSlotCount * 4 + 1];
                Output->CompositionSets[0] = Sets[Output->FrameSlotCount * 4 + 2];
                Output->CompositionSets[1] = Sets[Output->FrameSlotCount * 4 + 3];
        }

        // Frame uniform sets (one per frame in flight, size independent):
        // the frame uniform and the local shadow page table
        memset(&BufferInfos, 0, sizeof(BufferInfos));
        memset(Writes, 0, sizeof(Writes));
        Writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        Writes[0].dstBinding = 0;
        Writes[0].descriptorCount = 1;
        Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        Writes[0].pBufferInfo = &BufferInfos[0];
        Writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        Writes[1].dstBinding = 1;
        Writes[1].descriptorCount = 1;
        Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        Writes[1].pBufferInfo = &BufferInfos[1];
        for (I = 0; I < Output->FrameSlotCount; ++I)
        {
                BufferInfos[0].buffer = Output->Frames[I].FrameUniform.Buffer;
                BufferInfos[0].offset = 0;
                BufferInfos[0].range = sizeof(RendererGpuFrame);
                BufferInfos[1].buffer = Output->Frames[I].LocalShadowBuffer.Buffer;
                BufferInfos[1].offset = 0;
                BufferInfos[1].range = sizeof(RendererGpuLocalShadows);
                Writes[0].dstSet = Output->Frames[I].FrameSet;
                Writes[1].dstSet = Output->Frames[I].FrameSet;
                Vk.UpdateDescriptorSets(GlobalRenderer.Device, 2, Writes, 0, NULL);
        }

        // the draw sets (one per frame in flight, size independent): the
        // per-draw previous model transforms the M0 motion vectors read
        memset(&DrawWrite, 0, sizeof(DrawWrite));
        DrawWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        DrawWrite.dstBinding = 0;
        DrawWrite.descriptorCount = 1;
        DrawWrite.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        DrawWrite.pBufferInfo = &DrawInfo;
        for (I = 0; I < Output->FrameSlotCount; ++I)
        {
                DrawInfo.buffer = Output->Frames[I].DrawTransforms.Buffer;
                DrawInfo.offset = 0;
                DrawInfo.range = VK_WHOLE_SIZE;
                DrawWrite.dstSet = Output->DrawSets[I];
                Vk.UpdateDescriptorSets(GlobalRenderer.Device, 1, &DrawWrite, 0, NULL);
        }
        return true;
}

// Size-dependent descriptor writes: the g-buffer images, the cluster light
// lists and the HDR image of the current targets (the compute sets), the TAA
// resolve bindings (two sets, one per ping-pong parity) and the composition
// samplers of both resolve images.

void RendererPipeline_UpdateDescriptors(RendererOutput* Output)
{
        VkWriteDescriptorSet Writes[13];
        VkDescriptorBufferInfo BufferInfos[4];
        VkDescriptorImageInfo ImageInfos[9];
        U32 I;
        U32 P;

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
        ImageInfos[4].sampler = Output->PointSampler;
        ImageInfos[4].imageView = Output->Emissive.View;
        ImageInfos[4].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[5].sampler = Output->ShadowSampler;
        ImageInfos[5].imageView = Output->Shadow.View; // the whole cascade array, the layer is the shader's cascade index
        ImageInfos[5].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[8].sampler = Output->ShadowSampler;
        ImageInfos[8].imageView = Output->LocalShadow.View; // the whole page atlas, the layer is the shader's page index
        ImageInfos[8].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        // the GI probe grid: the Gi module's textures while it is on, the
        // neutral dummies while it is off (the shaders never sample through
        // the off state's zeroed uniform, but the descriptors must exist)
        ImageInfos[6].sampler = Output->PointSampler; // the gathers fetch texels only
        ImageInfos[7].sampler = Output->PointSampler;
        {
                VkImageView GiViews[2];

                if (!Gi_GetProbeViews(GiViews))
                {
                        GiViews[0] = Output->GiDummyA.View;
                        GiViews[1] = Output->GiDummyB.View;
                }
                ImageInfos[6].imageView = GiViews[0];
                ImageInfos[7].imageView = GiViews[1];
        }
        ImageInfos[6].imageLayout = VK_IMAGE_LAYOUT_GENERAL; // the probe grids live and die in GENERAL (storage writes and sampled fetches)
        ImageInfos[7].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        BufferInfos[0].offset = 0;
        BufferInfos[0].range = VK_WHOLE_SIZE;
        BufferInfos[1].buffer = Output->Cluster.Lights.Buffer;
        BufferInfos[1].offset = 0;
        BufferInfos[1].range = VK_WHOLE_SIZE;
        BufferInfos[3].buffer = Output->Cluster.Visibility.Buffer; // the PhosphorShadows cluster visibility masks (the binning writes, the lighting and forward passes read)
        BufferInfos[3].offset = 0;
        BufferInfos[3].range = VK_WHOLE_SIZE;
        for (I = 0; I < 13; ++I)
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
        Writes[7].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[8].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[9].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[10].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        Writes[11].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[12].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        Writes[0].pImageInfo = &ImageInfos[0];
        Writes[1].pImageInfo = &ImageInfos[1];
        Writes[2].pImageInfo = &ImageInfos[2];
        Writes[5].pImageInfo = &ImageInfos[3];
        Writes[6].pImageInfo = &ImageInfos[4];
        Writes[7].pImageInfo = &ImageInfos[5];
        Writes[8].pImageInfo = &ImageInfos[6];
        Writes[9].pImageInfo = &ImageInfos[7];
        Writes[10].pBufferInfo = &BufferInfos[2]; // the GI frame data (its own info: [1] is the clusters storage buffer)
        Writes[11].pImageInfo = &ImageInfos[8];
        Writes[12].pBufferInfo = &BufferInfos[3];
        Writes[4].pBufferInfo = &BufferInfos[1];

        // Compute sets (one per frame in flight: the lights buffer and the GI
        // frame data differ)
        for (I = 0; I < Output->FrameSlotCount; ++I)
        {
                U32 W;

                BufferInfos[0].buffer = Output->Frames[I].LightBuffer.Buffer;
                Writes[3].pBufferInfo = &BufferInfos[0];
                BufferInfos[2].buffer = Gi_GetFrameUniformBuffer(I); // the per-slot GI uniform, or the zeroed dummy while the module is off
                BufferInfos[2].offset = 0;
                BufferInfos[2].range = VK_WHOLE_SIZE;
                if (BufferInfos[2].buffer == VK_NULL_HANDLE)
                {
                        BufferInfos[2].buffer = Output->GiDummyUniform.Buffer;
                }
                for (W = 0; W < 13; ++W)
                {
                        Writes[W].dstSet = Output->ComputeSets[I];
                }
                Vk.UpdateDescriptorSets(GlobalRenderer.Device, 13, Writes, 0, NULL);
        }

        // Forward sets (one per frame in flight: the lights buffer differs):
        // the frame's lights, the cluster light lists, the cluster visibility
        // masks, the sun shadow cascade array and the local light page atlas
        for (I = 0; I < Output->FrameSlotCount; ++I)
        {
                VkWriteDescriptorSet ForwardWrites[8];
                VkDescriptorBufferInfo ForwardBuffers[4];
                VkDescriptorImageInfo ShadowInfo;
                VkDescriptorImageInfo LocalShadowInfo;
                VkDescriptorImageInfo GiInfos[2];
                U32 W;

                memset(ForwardBuffers, 0, sizeof(ForwardBuffers));
                ForwardBuffers[0].buffer = Output->Frames[I].LightBuffer.Buffer;
                ForwardBuffers[0].offset = 0;
                ForwardBuffers[0].range = VK_WHOLE_SIZE;
                ForwardBuffers[1].buffer = Output->Cluster.Lights.Buffer;
                ForwardBuffers[1].offset = 0;
                ForwardBuffers[1].range = VK_WHOLE_SIZE;
                ForwardBuffers[3].buffer = Output->Cluster.Visibility.Buffer; // the PhosphorShadows cluster visibility masks
                ForwardBuffers[3].offset = 0;
                ForwardBuffers[3].range = VK_WHOLE_SIZE;
                memset(&ShadowInfo, 0, sizeof(ShadowInfo));
                ShadowInfo.sampler = Output->ShadowSampler;
                ShadowInfo.imageView = Output->Shadow.View;
                ShadowInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                memset(&LocalShadowInfo, 0, sizeof(LocalShadowInfo));
                LocalShadowInfo.sampler = Output->ShadowSampler;
                LocalShadowInfo.imageView = Output->LocalShadow.View;
                LocalShadowInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                memset(GiInfos, 0, sizeof(GiInfos));
                {
                        VkImageView GiViews[2];

                        if (!Gi_GetProbeViews(GiViews))
                        {
                                GiViews[0] = Output->GiDummyA.View;
                                GiViews[1] = Output->GiDummyB.View;
                        }
                        GiInfos[0].sampler = Output->PointSampler;
                        GiInfos[1].sampler = Output->PointSampler;
                        GiInfos[0].imageView = GiViews[0];
                        GiInfos[1].imageView = GiViews[1];
                        GiInfos[0].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                        GiInfos[1].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                }
                memset(ForwardWrites, 0, sizeof(ForwardWrites));
                for (W = 0; W < 8; ++W)
                {
                        ForwardWrites[W].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                        ForwardWrites[W].dstSet = Output->ForwardSets[I];
                        ForwardWrites[W].dstBinding = W;
                        ForwardWrites[W].descriptorCount = 1;
                }
                ForwardWrites[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                ForwardWrites[0].pBufferInfo = &ForwardBuffers[0];
                ForwardWrites[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                ForwardWrites[1].pBufferInfo = &ForwardBuffers[1];
                ForwardWrites[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                ForwardWrites[2].pImageInfo = &ShadowInfo;
                ForwardWrites[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                ForwardWrites[3].pImageInfo = &GiInfos[0];
                ForwardWrites[4].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                ForwardWrites[4].pImageInfo = &GiInfos[1];
                ForwardWrites[5].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                ForwardWrites[5].pBufferInfo = &ForwardBuffers[2];
                ForwardWrites[6].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                ForwardWrites[6].pImageInfo = &LocalShadowInfo;
                ForwardWrites[7].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                ForwardWrites[7].pBufferInfo = &ForwardBuffers[3];
                ForwardBuffers[2].buffer = Gi_GetFrameUniformBuffer(I);
                ForwardBuffers[2].offset = 0;
                ForwardBuffers[2].range = VK_WHOLE_SIZE;
                if (ForwardBuffers[2].buffer == VK_NULL_HANDLE)
                {
                        ForwardBuffers[2].buffer = Output->GiDummyUniform.Buffer;
                }
                Vk.UpdateDescriptorSets(GlobalRenderer.Device, 8, ForwardWrites, 0, NULL);
        }

        // TAA sets, one per resolve parity: set P resolves into Resolve[P]
        // and reads Resolve[1 - P] as the history
        for (P = 0; P < 2; ++P)
        {
                VkDescriptorImageInfo TaaInfos[5];
                VkWriteDescriptorSet TaaWrites[5];

                memset(TaaInfos, 0, sizeof(TaaInfos));
                TaaInfos[0].sampler = Output->PointSampler;
                TaaInfos[0].imageView = Output->Hdr.View;
                TaaInfos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                TaaInfos[1].sampler = Output->LinearSampler; // the reprojected history sample is bilinear
                TaaInfos[1].imageView = Output->Resolve[1 - P].View;
                TaaInfos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                TaaInfos[2].sampler = Output->PointSampler;
                TaaInfos[2].imageView = Output->Depth.View;
                TaaInfos[2].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                TaaInfos[3].imageView = Output->Resolve[P].View;
                TaaInfos[3].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                TaaInfos[4].sampler = Output->PointSampler;
                TaaInfos[4].imageView = Output->Velocity.View; // the M0 motion vector + the dynamic-pixel flag
                TaaInfos[4].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                memset(TaaWrites, 0, sizeof(TaaWrites));
                for (I = 0; I < 5; ++I)
                {
                        TaaWrites[I].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                        TaaWrites[I].dstSet = Output->TaaSets[P];
                        TaaWrites[I].dstBinding = I;
                        TaaWrites[I].descriptorCount = 1;
                        TaaWrites[I].descriptorType = (I < 3 || I == 4) ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                        TaaWrites[I].pImageInfo = &TaaInfos[I];
                }
                Vk.UpdateDescriptorSets(GlobalRenderer.Device, 5, TaaWrites, 0, NULL);
        }

        // Composition sets (one per resolve parity: each samples the image
        // the TAA pass just resolved)
        for (P = 0; P < 2; ++P)
        {
                VkDescriptorImageInfo CompositionInfo;
                VkWriteDescriptorSet CompositionWrite;

                memset(&CompositionInfo, 0, sizeof(CompositionInfo));
                CompositionInfo.sampler = Output->LinearSampler;
                CompositionInfo.imageView = Output->Resolve[P].View;
                CompositionInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                memset(&CompositionWrite, 0, sizeof(CompositionWrite));
                CompositionWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                CompositionWrite.dstSet = Output->CompositionSets[P];
                CompositionWrite.dstBinding = 0;
                CompositionWrite.descriptorCount = 1;
                CompositionWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                CompositionWrite.pImageInfo = &CompositionInfo;
                Vk.UpdateDescriptorSets(GlobalRenderer.Device, 1, &CompositionWrite, 0, NULL);
        }
}

// Pipeline layouts

static Bool RendererPipeline_CreatePipelineLayouts(RendererOutput* Output)
{
        VkPushConstantRange PushRanges[2];
        VkDescriptorSetLayout GBufferSets[3];
        VkDescriptorSetLayout LightingSets[2];
        VkDescriptorSetLayout TaaSets[2];
        VkPipelineLayoutCreateInfo Info;

        // both stages declare the whole 244 byte block, so one range must cover
        // it for both; vkCmdPushConstants must then update the full block with
        // both stage flags (VUID-vkCmdPushConstants-offset-01796)
        memset(PushRanges, 0, sizeof(PushRanges));
        PushRanges[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        PushRanges[0].offset = 0;
        PushRanges[0].size = sizeof(F32) * 61; // model matrix, base color, material params (roughness, metallic, normal scale, alpha cutoff), emission (rgb color, w strength), the four Mapping node uv transforms and the motion vectors' draw index
        GBufferSets[0] = Output->FrameSetLayout;
        GBufferSets[1] = GlobalRenderer.MaterialSetLayout; // set 1: the four material textures, output independent
        GBufferSets[2] = Output->DrawSetLayout; // set 2: the per-draw previous transforms (the M0 motion vectors)
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        Info.setLayoutCount = 3;
        Info.pSetLayouts = GBufferSets;
        Info.pushConstantRangeCount = 1;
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

        // the shadow cascade pass: the mesh's material set (set 0, the same
        // module layout the G-buffer pipelines bind as set 1; the alpha
        // tested cutout variants sample the base color) plus its own push
        // constants - the cascade matrix and the base color slot's uv transform
        // (the affine transform applies exactly in the vertex stage). The spot
        // pages of PhosphorShadows render through these pipelines too: the
        // page's own perspective matrix rides the same push constant block
        {
                VkDescriptorSetLayout ShadowSets[1];
                VkPushConstantRange ShadowRanges[1];

                ShadowSets[0] = GlobalRenderer.MaterialSetLayout;
                memset(ShadowRanges, 0, sizeof(ShadowRanges));
                ShadowRanges[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
                ShadowRanges[0].offset = 0;
                ShadowRanges[0].size = sizeof(F32) * 28; // cascade light view-projection, alpha cutoff + flags, the base color Mapping node transform (two vec4s)
                memset(&Info, 0, sizeof(Info));
                Info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
                Info.setLayoutCount = 1;
                Info.pSetLayouts = ShadowSets;
                Info.pushConstantRangeCount = 1;
                Info.pPushConstantRanges = ShadowRanges;
                if (Vk.CreatePipelineLayout(GlobalRenderer.Device, &Info, NULL, &Output->ShadowPipelineLayout) != VK_SUCCESS)
                {
                        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->GBufferPipelineLayout, NULL);
                        Output->GBufferPipelineLayout = VK_NULL_HANDLE;
                        return false;
                }
        }

        // the octahedral point pages of PhosphorShadows: the same material
        // set, but the vertex stage needs the raw model matrix (the warp
        // happens in world space) and the light's world position and range
        {
                VkDescriptorSetLayout LocalSets[1];
                VkPushConstantRange LocalRanges[1];

                LocalSets[0] = GlobalRenderer.MaterialSetLayout;
                memset(LocalRanges, 0, sizeof(LocalRanges));
                LocalRanges[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
                LocalRanges[0].offset = 0;
                LocalRanges[0].size = sizeof(F32) * 32; // model matrix, the light's world position and range, alpha cutoff + flags, the base color Mapping node transform
                memset(&Info, 0, sizeof(Info));
                Info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
                Info.setLayoutCount = 1;
                Info.pSetLayouts = LocalSets;
                Info.pushConstantRangeCount = 1;
                Info.pPushConstantRanges = LocalRanges;
                if (Vk.CreatePipelineLayout(GlobalRenderer.Device, &Info, NULL, &Output->LocalShadowPipelineLayout) != VK_SUCCESS)
                {
                        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->ShadowPipelineLayout, NULL);
                        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->GBufferPipelineLayout, NULL);
                        Output->ShadowPipelineLayout = VK_NULL_HANDLE;
                        Output->GBufferPipelineLayout = VK_NULL_HANDLE;
                        return false;
                }
        }

        // the forward pass: the frame uniform, the light data, the per-draw
        // previous transforms (set 2, the same M0 motion-vector set the G-buffer
        // pipelines bind - the shared G-buffer vertex stage reads it) and the
        // mesh's material set (set 3)
        {
                VkDescriptorSetLayout ForwardSets[4];

                ForwardSets[0] = Output->FrameSetLayout;
                ForwardSets[1] = Output->ForwardSetLayout;
                ForwardSets[2] = Output->DrawSetLayout;
                ForwardSets[3] = GlobalRenderer.MaterialSetLayout;
                memset(&Info, 0, sizeof(Info));
                Info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
                Info.setLayoutCount = 4;
                Info.pSetLayouts = ForwardSets;
                Info.pushConstantRangeCount = 1;
                Info.pPushConstantRanges = PushRanges; // the same material block the G-buffer pipelines use, the motion vectors' draw index included
                if (Vk.CreatePipelineLayout(GlobalRenderer.Device, &Info, NULL, &Output->ForwardPipelineLayout) != VK_SUCCESS)
                {
                        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->LightingPipelineLayout, NULL);
                        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->GBufferPipelineLayout, NULL);
                        Output->LightingPipelineLayout = VK_NULL_HANDLE;
                        Output->GBufferPipelineLayout = VK_NULL_HANDLE;
                        return false;
                }
        }

        TaaSets[0] = Output->FrameSetLayout;
        TaaSets[1] = Output->TaaSetLayout;
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        Info.setLayoutCount = 2;
        Info.pSetLayouts = TaaSets;
        if (Vk.CreatePipelineLayout(GlobalRenderer.Device, &Info, NULL, &Output->TaaPipelineLayout) != VK_SUCCESS)
        {
                Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->ForwardPipelineLayout, NULL);
                Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->LightingPipelineLayout, NULL);
                Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->GBufferPipelineLayout, NULL);
                Output->ForwardPipelineLayout = VK_NULL_HANDLE;
                Output->LightingPipelineLayout = VK_NULL_HANDLE;
                Output->GBufferPipelineLayout = VK_NULL_HANDLE;
                return false;
        }

        // the composition picks its tone map through a 4 byte push constant
        PushRanges[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        PushRanges[1].offset = 0;
        PushRanges[1].size = sizeof(U32);
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        Info.setLayoutCount = 1;
        Info.pSetLayouts = &Output->CompositionSetLayout;
        Info.pushConstantRangeCount = 1;
        Info.pPushConstantRanges = &PushRanges[1];
        if (Vk.CreatePipelineLayout(GlobalRenderer.Device, &Info, NULL, &Output->CompositionPipelineLayout) != VK_SUCCESS)
        {
                Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->TaaPipelineLayout, NULL);
                Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->ForwardPipelineLayout, NULL);
                Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->LightingPipelineLayout, NULL);
                Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->GBufferPipelineLayout, NULL);
                Output->TaaPipelineLayout = VK_NULL_HANDLE;
                Output->ForwardPipelineLayout = VK_NULL_HANDLE;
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

/* The vertex + fragment shader stages of a variant; on failure the modules
 * are already destroyed. The caller destroys them after its create call
 * (a VK_NULL_HANDLE destroy is a no-op). */
static Bool RendererPipeline_LoadGraphicsStages(const ShaderVariantInfo* Variant, VkPipelineShaderStageCreateInfo Stages[2], VkShaderModule Modules[2])
{
        Modules[0] = RendererCore_CreateShaderModule(Variant->Stages[ShaderStageVertex]);
        Modules[1] = RendererCore_CreateShaderModule(Variant->Stages[ShaderStageFragment]);
        if (Modules[0] == VK_NULL_HANDLE || Modules[1] == VK_NULL_HANDLE)
        {
                Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[0], NULL);
                Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[1], NULL);
                return false;
        }
        memset(Stages, 0, sizeof(Stages[0]) * 2);
        Stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        Stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        Stages[0].module = Modules[0];
        Stages[0].pName = "main";
        Stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        Stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        Stages[1].module = Modules[1];
        Stages[1].pName = "main";
        return true;
}

static void RendererPipeline_DestroyModules(VkShaderModule Modules[2])
{
        Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[0], NULL);
        Vk.DestroyShaderModule(GlobalRenderer.Device, Modules[1], NULL);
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

        if (!RendererPipeline_LoadGraphicsStages(Variant, Stages, Modules))
        {
                return false;
        }
        memset(&RenderingInfo, 0, sizeof(RenderingInfo));
        RenderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        RenderingInfo.colorAttachmentCount = 4;
        RenderingInfo.pColorAttachmentFormats = (VkFormat[4]){ GlobalRenderer.AlbedoFormat, GlobalRenderer.NormalFormat, GlobalRenderer.EmissiveFormat, GlobalRenderer.NormalFormat }; // the fourth is the velocity target's rgba16f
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
        RendererPipeline_DestroyModules(Modules);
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
        if (!RendererPipeline_LoadGraphicsStages(&Variant, Stages, Modules))
        {
                return false;
        }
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
        RendererPipeline_DestroyModules(Modules);
        return Result == VK_SUCCESS;
}

/* The sun shadow cascade pipeline of one variant: the G-buffer vertex
 * format (the cutout variants sample the base color's alpha in the fragment
 * stage), a depth-only rendering (no color attachments) with the slope-scaled
 * depth bias the caller set on Rasterization. */
static Bool RendererPipeline_CreateShadowPipeline(RendererOutput* Output, const ShaderVariantInfo* Variant, VkPipeline* Out, const VkPipelineVertexInputStateCreateInfo* VertexInput, const VkPipelineInputAssemblyStateCreateInfo* InputAssembly, const VkPipelineViewportStateCreateInfo* ViewportState, const VkPipelineRasterizationStateCreateInfo* Rasterization, const VkPipelineMultisampleStateCreateInfo* Multisample, const VkPipelineDynamicStateCreateInfo* DynamicState)
{
        VkPipelineShaderStageCreateInfo Stages[2];
        VkPipelineRenderingCreateInfo RenderingInfo;
        VkPipelineDepthStencilStateCreateInfo DepthStencil;
        VkPipelineColorBlendStateCreateInfo ColorBlend;
        VkGraphicsPipelineCreateInfo GraphicsInfo;
        VkShaderModule Modules[2];
        VkResult Result;

        if (!RendererPipeline_LoadGraphicsStages(Variant, Stages, Modules))
        {
                return false;
        }
        memset(&DepthStencil, 0, sizeof(DepthStencil));
        DepthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        DepthStencil.depthTestEnable = VK_TRUE;
        DepthStencil.depthWriteEnable = VK_TRUE;
        DepthStencil.depthCompareOp = VK_COMPARE_OP_LESS; // the comparison sampler's op: the PCF and the pass agree
        DepthStencil.minDepthBounds = 0.0f;
        DepthStencil.maxDepthBounds = 1.0f;
        memset(&ColorBlend, 0, sizeof(ColorBlend));
        ColorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO; // depth only: no attachments
        memset(&RenderingInfo, 0, sizeof(RenderingInfo));
        RenderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        RenderingInfo.depthAttachmentFormat = GlobalRenderer.ShadowFormat;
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
        GraphicsInfo.pDepthStencilState = &DepthStencil;
        GraphicsInfo.pColorBlendState = &ColorBlend;
        GraphicsInfo.pDynamicState = DynamicState;
        GraphicsInfo.layout = Output->ShadowPipelineLayout;
        GraphicsInfo.renderPass = VK_NULL_HANDLE;
        Result = Vk.CreateGraphicsPipelines(GlobalRenderer.Device, GlobalRenderer.PipelineCache, 1, &GraphicsInfo, NULL, Out);
        RendererPipeline_DestroyModules(Modules);
        return Result == VK_SUCCESS;
}

/* The octahedral point page pipeline of one variant (PhosphorShadows): the
 * same depth-only shape as the sun cascade pipelines over the local page
 * layout, but nothing ever culls - the octahedral warp is not orientation
 * preserving, a triangle's winding says nothing about its facing in the
 * page. */
static Bool RendererPipeline_CreateLocalShadowPipeline(RendererOutput* Output, const ShaderVariantInfo* Variant, VkPipeline* Out, const VkPipelineVertexInputStateCreateInfo* VertexInput, const VkPipelineInputAssemblyStateCreateInfo* InputAssembly, const VkPipelineViewportStateCreateInfo* ViewportState, const VkPipelineRasterizationStateCreateInfo* Rasterization, const VkPipelineMultisampleStateCreateInfo* Multisample, const VkPipelineDynamicStateCreateInfo* DynamicState)
{
        VkPipelineShaderStageCreateInfo Stages[2];
        VkPipelineRenderingCreateInfo RenderingInfo;
        VkPipelineDepthStencilStateCreateInfo DepthStencil;
        VkPipelineColorBlendStateCreateInfo ColorBlend;
        VkGraphicsPipelineCreateInfo GraphicsInfo;
        VkShaderModule Modules[2];
        VkResult Result;

        if (!RendererPipeline_LoadGraphicsStages(Variant, Stages, Modules))
        {
                return false;
        }
        memset(&DepthStencil, 0, sizeof(DepthStencil));
        DepthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        DepthStencil.depthTestEnable = VK_TRUE;
        DepthStencil.depthWriteEnable = VK_TRUE;
        DepthStencil.depthCompareOp = VK_COMPARE_OP_LESS; // the comparison sampler's op: the PCF and the pass agree
        DepthStencil.minDepthBounds = 0.0f;
        DepthStencil.maxDepthBounds = 1.0f;
        memset(&ColorBlend, 0, sizeof(ColorBlend));
        ColorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO; // depth only: no attachments
        memset(&RenderingInfo, 0, sizeof(RenderingInfo));
        RenderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        RenderingInfo.depthAttachmentFormat = GlobalRenderer.ShadowFormat;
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
        GraphicsInfo.pDepthStencilState = &DepthStencil;
        GraphicsInfo.pColorBlendState = &ColorBlend;
        GraphicsInfo.pDynamicState = DynamicState;
        GraphicsInfo.layout = Output->LocalShadowPipelineLayout;
        GraphicsInfo.renderPass = VK_NULL_HANDLE;
        Result = Vk.CreateGraphicsPipelines(GlobalRenderer.Device, GlobalRenderer.PipelineCache, 1, &GraphicsInfo, NULL, Out);
        RendererPipeline_DestroyModules(Modules);
        return Result == VK_SUCCESS;
}

/* The forward alpha pipeline of one variant: the G-buffer vertex format and
 * push constants, a depth test without writes against the G-buffer's depth
 * (the blended surfaces never change it), and the glTF alpha blend formula
 * into the HDR target. */
static Bool RendererPipeline_CreateForwardPipeline(RendererOutput* Output, const ShaderVariantInfo* Variant, VkPipeline* Out, const VkPipelineVertexInputStateCreateInfo* VertexInput, const VkPipelineInputAssemblyStateCreateInfo* InputAssembly, const VkPipelineViewportStateCreateInfo* ViewportState, const VkPipelineRasterizationStateCreateInfo* Rasterization, const VkPipelineMultisampleStateCreateInfo* Multisample, const VkPipelineDynamicStateCreateInfo* DynamicState)
{
        VkPipelineShaderStageCreateInfo Stages[2];
        VkPipelineRenderingCreateInfo RenderingInfo;
        VkPipelineDepthStencilStateCreateInfo DepthStencil;
        VkPipelineColorBlendStateCreateInfo ColorBlend;
        VkPipelineColorBlendAttachmentState BlendAttachment;
        VkGraphicsPipelineCreateInfo GraphicsInfo;
        VkShaderModule Modules[2];
        VkResult Result;

        if (!RendererPipeline_LoadGraphicsStages(Variant, Stages, Modules))
        {
                return false;
        }
        memset(&DepthStencil, 0, sizeof(DepthStencil));
        DepthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        DepthStencil.depthTestEnable = VK_TRUE;
        DepthStencil.depthWriteEnable = VK_FALSE; // the blended surfaces never change the G-buffer's depth
        DepthStencil.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL; // a translucent surface sharing the opaque one's depth still draws
        DepthStencil.minDepthBounds = 0.0f;
        DepthStencil.maxDepthBounds = 1.0f;
        memset(&BlendAttachment, 0, sizeof(BlendAttachment));
        BlendAttachment.blendEnable = VK_TRUE;
        BlendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA; // the glTF blend formula: c' = c * a + c' * (1 - a)
        BlendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        BlendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
        BlendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        BlendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        BlendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
        BlendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        memset(&ColorBlend, 0, sizeof(ColorBlend));
        ColorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        ColorBlend.attachmentCount = 1;
        ColorBlend.pAttachments = &BlendAttachment;
        memset(&RenderingInfo, 0, sizeof(RenderingInfo));
        RenderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        RenderingInfo.colorAttachmentCount = 1;
        RenderingInfo.pColorAttachmentFormats = (VkFormat[1]){ GlobalRenderer.NormalFormat }; // the HDR target's rgba16f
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
        GraphicsInfo.pDepthStencilState = &DepthStencil;
        GraphicsInfo.pColorBlendState = &ColorBlend;
        GraphicsInfo.pDynamicState = DynamicState;
        GraphicsInfo.layout = Output->ForwardPipelineLayout;
        GraphicsInfo.renderPass = VK_NULL_HANDLE;
        Result = Vk.CreateGraphicsPipelines(GlobalRenderer.Device, GlobalRenderer.PipelineCache, 1, &GraphicsInfo, NULL, Out);
        RendererPipeline_DestroyModules(Modules);
        return Result == VK_SUCCESS;
}

static Bool RendererPipeline_CreatePipelines(RendererOutput* Output)
{
        ShaderVariantInfo Variant;
        VkPipelineVertexInputStateCreateInfo VertexInput;
        VkVertexInputBindingDescription VertexBinding;
        VkVertexInputAttributeDescription VertexAttributes[4];
        VkPipelineInputAssemblyStateCreateInfo InputAssembly;
        VkPipelineViewportStateCreateInfo ViewportState;
        VkPipelineRasterizationStateCreateInfo Rasterization;
        VkPipelineMultisampleStateCreateInfo Multisample;
        VkPipelineDepthStencilStateCreateInfo DepthStencil;
        VkPipelineColorBlendStateCreateInfo ColorBlend;
        VkPipelineColorBlendAttachmentState BlendAttachments[4];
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
        VertexAttributes[3].location = 3; // glTF COLOR_0, white when the primitive has none
        VertexAttributes[3].binding = 0;
        VertexAttributes[3].format = VK_FORMAT_R32G32B32A32_SFLOAT;
        VertexAttributes[3].offset = sizeof(F32) * 8;
        memset(&VertexInput, 0, sizeof(VertexInput));
        VertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        VertexInput.vertexBindingDescriptionCount = 1;
        VertexInput.pVertexBindingDescriptions = &VertexBinding;
        VertexInput.vertexAttributeDescriptionCount = 4;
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
        BlendAttachments[2].colorWriteMask = BlendAttachments[0].colorWriteMask;
        BlendAttachments[3].colorWriteMask = BlendAttachments[0].colorWriteMask; // the velocity + dynamic flag target
        memset(&ColorBlend, 0, sizeof(ColorBlend));
        ColorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        ColorBlend.attachmentCount = 4;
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

                if (!Shaders_GetVariantByIndex(ShaderGBuffer, I, &Variant))
                {
                        Success = false;
                        break;
                }
                // the DoubleSided variants cull nothing (Blender's Backface
                // Culling off); the shader flips the back-face normals
                Rasterization.cullMode = (Variant.Flags & ShaderFlagDoubleSided) != 0 ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
                if (!RendererPipeline_CreateGBufferPipeline(Output, &Variant, &Output->GBufferPipelines[I], &VertexInput, &InputAssembly, &ViewportState, &Rasterization, &Multisample, &DepthStencil, &ColorBlend, &DynamicState))
                {
                        Success = false;
                        break;
                }
                snprintf(Name, sizeof(Name), "G-buffer (flags 0x%x)", (unsigned)Variant.Flags);
                RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)Output->GBufferPipelines[I], Name);
        }

        // Forward alpha pipelines, one per compiled variant of the forward
        // shader (the blended materials render after the deferred lights;
        // the DoubleSided variants cull nothing like the G-buffer's)
        for (I = 0; Success && I < Shaders_GetVariantCount(ShaderForward); ++I)
        {
                C8 Name[48];

                if (!Shaders_GetVariantByIndex(ShaderForward, I, &Variant))
                {
                        Success = false;
                        break;
                }
                Rasterization.cullMode = (Variant.Flags & ShaderFlagDoubleSided) != 0 ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
                if (!RendererPipeline_CreateForwardPipeline(Output, &Variant, &Output->ForwardPipelines[I], &VertexInput, &InputAssembly, &ViewportState, &Rasterization, &Multisample, &DynamicState))
                {
                        Success = false;
                        break;
                }
                snprintf(Name, sizeof(Name), "forward alpha (flags 0x%x)", (unsigned)Variant.Flags);
                RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)Output->ForwardPipelines[I], Name);
        }

        // Shadow cascade pipelines, one per compiled variant of the shadow
        // shader: the DoubleSided variants cull nothing, the Textures
        // AlphaTest variants are the cutout shadows (Blender's Alpha Hashed
        // foliage). Every variant carries the slope-scaled depth bias; the
        // shader's normal offset adds the rest.
        for (I = 0; Success && I < Shaders_GetVariantCount(ShaderShadow); ++I)
        {
                VkPipelineVertexInputStateCreateInfo ShadowVertexInput;
                VkVertexInputAttributeDescription ShadowAttributes[2];
                U32 AttributeCount;

                C8 Name[48];

                if (!Shaders_GetVariantByIndex(ShaderShadow, I, &Variant))
                {
                        Success = false;
                        break;
                }
                // the shadow vertex stage consumes the position alone (the uv
                // only in the cutout variants, which sample the base color's
                // alpha): binding the full G-buffer vertex input here leaves
                // attributes 1..3 unconsumed, which the validation layer
                // reports and some drivers reject
                memset(ShadowAttributes, 0, sizeof(ShadowAttributes));
                ShadowAttributes[0].location = 0;
                ShadowAttributes[0].binding = 0;
                ShadowAttributes[0].format = VK_FORMAT_R32G32B32_SFLOAT;
                ShadowAttributes[0].offset = 0;
                AttributeCount = 1;
                if ((Variant.Flags & ShaderFlagTextures) != 0)
                {
                        ShadowAttributes[1].location = 2; // the renderer's fixed vertex layout: location 2 is the uv
                        ShadowAttributes[1].binding = 0;
                        ShadowAttributes[1].format = VK_FORMAT_R32G32_SFLOAT;
                        ShadowAttributes[1].offset = sizeof(F32) * 6;
                        AttributeCount = 2;
                }
                memset(&ShadowVertexInput, 0, sizeof(ShadowVertexInput));
                ShadowVertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
                ShadowVertexInput.vertexBindingDescriptionCount = 1;
                ShadowVertexInput.pVertexBindingDescriptions = &VertexBinding;
                ShadowVertexInput.vertexAttributeDescriptionCount = AttributeCount;
                ShadowVertexInput.pVertexAttributeDescriptions = ShadowAttributes;
                Rasterization.cullMode = (Variant.Flags & ShaderFlagDoubleSided) != 0 ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
                Rasterization.depthBiasEnable = VK_TRUE;
                Rasterization.depthBiasConstantFactor = 2.0f;
                Rasterization.depthBiasSlopeFactor = 2.0f;
                if (!RendererPipeline_CreateShadowPipeline(Output, &Variant, &Output->ShadowPipelines[I], &ShadowVertexInput, &InputAssembly, &ViewportState, &Rasterization, &Multisample, &DynamicState))
                {
                        Success = false;
                        break;
                }
                snprintf(Name, sizeof(Name), "sun shadow cascade (flags 0x%x)", (unsigned)Variant.Flags);
                RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)Output->ShadowPipelines[I], Name);
        }
        Rasterization.depthBiasEnable = VK_FALSE;
        Rasterization.depthBiasConstantFactor = 0.0f;
        Rasterization.depthBiasSlopeFactor = 0.0f;

        // Local light page pipelines (PhosphorShadows), one per compiled
        // variant of the local shadow shader: the octahedral point pages. The
        // same vertex input shape as the sun cascade pipelines (the position,
        // the uv of the cutout variants), the same slope-scaled depth bias,
        // but nothing ever culls - the octahedral warp breaks the winding.
        for (I = 0; Success && I < Shaders_GetVariantCount(ShaderLocalShadow); ++I)
        {
                VkPipelineVertexInputStateCreateInfo LocalVertexInput;
                VkVertexInputAttributeDescription LocalAttributes[2];
                U32 AttributeCount;

                C8 Name[48];

                if (!Shaders_GetVariantByIndex(ShaderLocalShadow, I, &Variant))
                {
                        Success = false;
                        break;
                }
                memset(LocalAttributes, 0, sizeof(LocalAttributes));
                LocalAttributes[0].location = 0;
                LocalAttributes[0].binding = 0;
                LocalAttributes[0].format = VK_FORMAT_R32G32B32_SFLOAT;
                LocalAttributes[0].offset = 0;
                AttributeCount = 1;
                if ((Variant.Flags & ShaderFlagTextures) != 0)
                {
                        LocalAttributes[1].location = 2; // the renderer's fixed vertex layout: location 2 is the uv
                        LocalAttributes[1].binding = 0;
                        LocalAttributes[1].format = VK_FORMAT_R32G32_SFLOAT;
                        LocalAttributes[1].offset = sizeof(F32) * 6;
                        AttributeCount = 2;
                }
                memset(&LocalVertexInput, 0, sizeof(LocalVertexInput));
                LocalVertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
                LocalVertexInput.vertexBindingDescriptionCount = 1;
                LocalVertexInput.pVertexBindingDescriptions = &VertexBinding;
                LocalVertexInput.vertexAttributeDescriptionCount = AttributeCount;
                LocalVertexInput.pVertexAttributeDescriptions = LocalAttributes;
                Rasterization.cullMode = VK_CULL_MODE_NONE; // the warp is not orientation preserving
                Rasterization.depthBiasEnable = VK_TRUE;
                Rasterization.depthBiasConstantFactor = 2.0f;
                Rasterization.depthBiasSlopeFactor = 2.0f;
                if (!RendererPipeline_CreateLocalShadowPipeline(Output, &Variant, &Output->LocalShadowPipelines[I], &LocalVertexInput, &InputAssembly, &ViewportState, &Rasterization, &Multisample, &DynamicState))
                {
                        Success = false;
                        break;
                }
                snprintf(Name, sizeof(Name), "local shadow page (flags 0x%x)", (unsigned)Variant.Flags);
                RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)Output->LocalShadowPipelines[I], Name);
        }
        Rasterization.depthBiasEnable = VK_FALSE;
        Rasterization.depthBiasConstantFactor = 0.0f;
        Rasterization.depthBiasSlopeFactor = 0.0f;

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

        // TAA resolve (ping-pong parity sets are bound per frame)
        if (Success && !RendererPipeline_CreateComputePipeline(ShaderTaa, Output->TaaPipelineLayout, &Output->TaaPipeline))
        {
                Success = false;
        }
        else if (Success)
        {
                RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)Output->TaaPipeline, "temporal antialiasing resolve");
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
        if (Success)
        {
                Output->PipelineFormat = Output->SwapchainFormat;
        }
        return Success;
}

// Entry points

Bool RendererPipeline_CreateStaticObjects(RendererOutput* Output)
{
        // the neutral GI fallbacks: the lighting and forward sets always bind
        // the probe grid and the GI frame data, so a shutdown or never started
        // Gi module needs valid stand-ins (the shaders never sample them - the
        // active flag stays 0 - but the descriptors must exist)
        if (!RendererMemory_CreateImage3D(&Output->GiDummyA, 1, 1, 1,
                VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
                || !RendererMemory_CreateImage3D(&Output->GiDummyB, 1, 1, 1,
                VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
                || !RendererMemory_CreateBuffer(&Output->GiDummyUniform, (VkDeviceSize)sizeof(GiGpuUniform),
                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        {
                RendererPipeline_DestroyStaticObjects(Output);
                return false;
        }
        if (Output->GiDummyUniform.Mapped != NULL)
        {
                memset(Output->GiDummyUniform.Mapped, 0, (ISize)sizeof(GiGpuUniform)); // Params.x = 0: the GI stays off
        }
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

        RendererMemory_DestroyBuffer(&Output->GiDummyUniform);
        RendererMemory_DestroyImage(&Output->GiDummyB);
        RendererMemory_DestroyImage(&Output->GiDummyA);
        for (I = 0; I < SHADER_MAX_VARIANTS; ++I)
        {
                Vk.DestroyPipeline(GlobalRenderer.Device, Output->GBufferPipelines[I], NULL);
                Output->GBufferPipelines[I] = VK_NULL_HANDLE;
                Vk.DestroyPipeline(GlobalRenderer.Device, Output->ForwardPipelines[I], NULL);
                Output->ForwardPipelines[I] = VK_NULL_HANDLE;
                Vk.DestroyPipeline(GlobalRenderer.Device, Output->ShadowPipelines[I], NULL);
                Output->ShadowPipelines[I] = VK_NULL_HANDLE;
                Vk.DestroyPipeline(GlobalRenderer.Device, Output->LocalShadowPipelines[I], NULL);
                Output->LocalShadowPipelines[I] = VK_NULL_HANDLE;
        }
        Vk.DestroyPipeline(GlobalRenderer.Device, Output->CompositionPipeline, NULL);
        Vk.DestroyPipeline(GlobalRenderer.Device, Output->TaaPipeline, NULL);
        Vk.DestroyPipeline(GlobalRenderer.Device, Output->LightingPipeline, NULL);
        Vk.DestroyPipeline(GlobalRenderer.Device, Output->BinningPipeline, NULL);
        Output->CompositionPipeline = VK_NULL_HANDLE;
        Output->TaaPipeline = VK_NULL_HANDLE;
        Output->LightingPipeline = VK_NULL_HANDLE;
        Output->BinningPipeline = VK_NULL_HANDLE;
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->CompositionPipelineLayout, NULL);
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->TaaPipelineLayout, NULL);
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->ForwardPipelineLayout, NULL);
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->LightingPipelineLayout, NULL);
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->GBufferPipelineLayout, NULL);
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->ShadowPipelineLayout, NULL);
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, Output->LocalShadowPipelineLayout, NULL);
        Output->CompositionPipelineLayout = VK_NULL_HANDLE;
        Output->TaaPipelineLayout = VK_NULL_HANDLE;
        Output->ForwardPipelineLayout = VK_NULL_HANDLE;
        Output->LightingPipelineLayout = VK_NULL_HANDLE;
        Output->GBufferPipelineLayout = VK_NULL_HANDLE;
        Output->ShadowPipelineLayout = VK_NULL_HANDLE;
        Output->LocalShadowPipelineLayout = VK_NULL_HANDLE;
        Vk.DestroyDescriptorPool(GlobalRenderer.Device, Output->DescriptorPool, NULL);
        Output->DescriptorPool = VK_NULL_HANDLE;
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->CompositionSetLayout, NULL);
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->TaaSetLayout, NULL);
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->DrawSetLayout, NULL);
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->ForwardSetLayout, NULL);
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->ComputeSetLayout, NULL);
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, Output->FrameSetLayout, NULL);
        Output->CompositionSetLayout = VK_NULL_HANDLE;
        Output->TaaSetLayout = VK_NULL_HANDLE;
        Output->DrawSetLayout = VK_NULL_HANDLE;
        Output->ForwardSetLayout = VK_NULL_HANDLE;
        Output->ComputeSetLayout = VK_NULL_HANDLE;
        Output->FrameSetLayout = VK_NULL_HANDLE;
        Vk.DestroySampler(GlobalRenderer.Device, Output->LinearSampler, NULL);
        Vk.DestroySampler(GlobalRenderer.Device, Output->PointSampler, NULL);
        Output->LinearSampler = VK_NULL_HANDLE;
        Output->PointSampler = VK_NULL_HANDLE;
        for (I = 0; I < Output->FrameSlotCount; ++I)
        {
                Output->ComputeSets[I] = VK_NULL_HANDLE;
                Output->ForwardSets[I] = VK_NULL_HANDLE;
                Output->DrawSets[I] = VK_NULL_HANDLE;
                Output->Frames[I].FrameSet = VK_NULL_HANDLE;
        }
        Output->TaaSets[0] = VK_NULL_HANDLE;
        Output->TaaSets[1] = VK_NULL_HANDLE;
        Output->CompositionSets[0] = VK_NULL_HANDLE;
        Output->CompositionSets[1] = VK_NULL_HANDLE;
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
