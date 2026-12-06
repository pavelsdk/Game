/*
        GiGpu.c - the GPU side of PhosphorGI (see Gi.h): the world SDF
        clipmaps, the lit surface cache, the albedo scene clipmap, the request
        queues, the level-stacked irradiance probe textures, the world passes
        (the box clear, the G-buffer feed, the relaxation sweeps, the request
        relight), the probe update pass and the bindings the shading passes
        sample. The state is module global (the world model spans the world,
        not a single output); the per-output frame images arrive through
        GiGpuFrame at record time.
*/

#include "../Renderer/RendererInternal.h" // first: the platform defines and the no-prototype Vulkan setup
#include "Gi.h"
#include "../Shaders/Shaders.h"
#include "../Utils/Utils.h"

#include <string.h>

// The 4^3 dispatch local size of the volume passes (the probe update, the
// SDF clear and the relaxation sweeps).
#define GI_GPU_LOCAL 4
// The 64 wide dispatch local size of the pixel / request passes.
#define GI_GPU_LOCAL_1D 64

typedef struct GiGpuState
{
        Bool Initialized; // the GPU objects exist
        Bool Failed; // a creation failed once: the module stays off, no retry storm
        Bool LayoutGeneral; // the probe textures' first update ran (they reach GENERAL at creation through the one-shot transition; the first update's clear defines the content of both parities)
        Bool SdfLayoutGeneral; // the world SDF reached GENERAL (cleared to the far sentinel on the first use)
        Bool AlbedoLayoutGeneral; // the albedo scene reached GENERAL (cleared to the unwritten marker on the first use)
        RendererImage ProbesA[2]; // 3D rgba16f, ping-pong pair: rgb = the A term (mean irradiance), a = the convergence age - one parity updates while the shading gathers read the other
        RendererImage ProbesB[2]; // 3D rgba16f, ping-pong pair: rgb = the B term (the linear direction)
        RendererImage Radiance[2]; // 3D r11g11b10 ufloat, ping-pong pair: the radiance grid, each probe's 8x8 octahedral map packed as a block (x = probe x * 8 + texel x, y likewise, z the probe's stacked depth) - the update blends the traced rays into it and projects the SH L1 A/B terms from the blended map
        U32 UpdateParity; // the parity the NEXT update writes
        U32 GatherParity; // the parity the NEXT frame's shading gathers read (the last update's; the async batch rewrites the other while the gathers run)
        RendererImage Sdf; // 3D r8 unorm: the level-stacked world SDF (the distance in voxels / 255, 0 occupied)
        RendererImage AlbedoScene; // 3D rgba8: the level-stacked albedo scene clipmap (the two finest levels, the alpha the written marker)
        RendererBuffer CacheKeys; // the surface cache's cell fingerprints (0 = the empty slot)
        RendererBuffer CacheValues; // two fp16 halves per entry: rg and b0
        RendererBuffer CacheAges; // the frame stamp of each entry's last update
        RendererBuffer Requests[RENDERER_MAX_FRAMES]; // the per-slot request queues: the count, then the world positions
        VkDescriptorSetLayout FrameSetLayout; // set 0: the frame uniform (a compatible copy of the renderer's layout)
        VkDescriptorSetLayout SdfSetLayout; // set 1: the clear and relax passes
        VkDescriptorSetLayout FeedSetLayout; // set 1: the G-buffer feed
        VkDescriptorSetLayout RelightSetLayout; // set 1: the request relight
        VkDescriptorSetLayout SetLayout; // set 1: the probe update pass
        VkPipelineLayout SdfPipelineLayout; // the clear and relax pipelines (the clear's mode push constant)
        VkPipelineLayout FeedPipelineLayout;
        VkPipelineLayout RelightPipelineLayout;
        VkPipelineLayout PipelineLayout; // the probe update
        VkPipeline ClearPipeline;
        VkPipeline RelaxPipeline;
        VkPipeline FeedPipeline;
        VkPipeline RelightPipeline;
        VkPipeline Pipeline; // the probe update
        VkDescriptorPool Pool;
        VkSampler PointSampler; // the combined bindings need one; the passes only fetch texels through it
        VkDescriptorSet SdfSets[RENDERER_MAX_FRAMES]; // one per renderer frame slot, rewritten at record time (the slot is idle: its fence was waited on)
        VkDescriptorSet FeedSets[RENDERER_MAX_FRAMES];
        VkDescriptorSet RelightSets[RENDERER_MAX_FRAMES];
        VkDescriptorSet Sets[RENDERER_MAX_FRAMES]; // the probe update pass
        RendererBuffer Uniforms[RENDERER_MAX_FRAMES]; // the GiGpuUniform per frame slot, host visible and mapped
        U32 LevelCount; // the irradiance probe clipmap's levels
        U32 Width; // probes per axis
        U32 SdfWidth; // the SDF's texels per axis
        U32 SdfLevels; // the SDF clipmap's levels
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
                RendererMemory_DestroyBuffer(&GlobalGiGpu.Requests[I]);
        }
        RendererMemory_DestroyBuffer(&GlobalGiGpu.CacheAges);
        RendererMemory_DestroyBuffer(&GlobalGiGpu.CacheValues);
        RendererMemory_DestroyBuffer(&GlobalGiGpu.CacheKeys);
        if (GlobalGiGpu.Pool != VK_NULL_HANDLE)
        {
                Vk.DestroyDescriptorPool(GlobalRenderer.Device, GlobalGiGpu.Pool, NULL);
        }
        Vk.DestroyPipeline(GlobalRenderer.Device, GlobalGiGpu.RelightPipeline, NULL);
        Vk.DestroyPipeline(GlobalRenderer.Device, GlobalGiGpu.FeedPipeline, NULL);
        Vk.DestroyPipeline(GlobalRenderer.Device, GlobalGiGpu.RelaxPipeline, NULL);
        Vk.DestroyPipeline(GlobalRenderer.Device, GlobalGiGpu.ClearPipeline, NULL);
        Vk.DestroyPipeline(GlobalRenderer.Device, GlobalGiGpu.Pipeline, NULL);
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, GlobalGiGpu.PipelineLayout, NULL);
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, GlobalGiGpu.RelightPipelineLayout, NULL);
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, GlobalGiGpu.FeedPipelineLayout, NULL);
        Vk.DestroyPipelineLayout(GlobalRenderer.Device, GlobalGiGpu.SdfPipelineLayout, NULL);
        Vk.DestroySampler(GlobalRenderer.Device, GlobalGiGpu.PointSampler, NULL);
        GlobalGiGpu.PointSampler = VK_NULL_HANDLE;
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, GlobalGiGpu.SetLayout, NULL);
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, GlobalGiGpu.RelightSetLayout, NULL);
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, GlobalGiGpu.FeedSetLayout, NULL);
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, GlobalGiGpu.SdfSetLayout, NULL);
        Vk.DestroyDescriptorSetLayout(GlobalRenderer.Device, GlobalGiGpu.FrameSetLayout, NULL);
        RendererMemory_DestroyImage(&GlobalGiGpu.AlbedoScene);
        RendererMemory_DestroyImage(&GlobalGiGpu.Sdf);
        RendererMemory_DestroyImage(&GlobalGiGpu.Radiance[1]);
        RendererMemory_DestroyImage(&GlobalGiGpu.Radiance[0]);
        RendererMemory_DestroyImage(&GlobalGiGpu.ProbesB[1]);
        RendererMemory_DestroyImage(&GlobalGiGpu.ProbesB[0]);
        RendererMemory_DestroyImage(&GlobalGiGpu.ProbesA[1]);
        RendererMemory_DestroyImage(&GlobalGiGpu.ProbesA[0]);
        memset(&GlobalGiGpu, 0, sizeof(GlobalGiGpu));
}

// One compute pipeline of the module (a single stage from the shaders table).

static Bool GiGpu_CreateCompute(VkPipelineLayout Layout, U32 Shader, VkPipeline* Out)
{
        ShaderVariantInfo Variant;
        VkComputePipelineCreateInfo ComputeInfo;
        VkPipelineShaderStageCreateInfo Stage;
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

/* One set layout of uniform, image and buffer bindings, filled from the
 * arrays of (type, stage) pairs the callers declare inline. */
static Bool GiGpu_CreateSetLayout(VkDescriptorSetLayout* Out, const VkDescriptorType* Types, U32 Count)
{
        VkDescriptorSetLayoutBinding Bindings[20];
        VkDescriptorSetLayoutCreateInfo LayoutInfo;
        U32 I;

        memset(Bindings, 0, sizeof(Bindings));
        for (I = 0; I < Count && I < UTILS_ARRAY_COUNT(Bindings); ++I)
        {
                Bindings[I].binding = I;
                Bindings[I].descriptorType = Types[I];
                Bindings[I].descriptorCount = 1;
                Bindings[I].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        memset(&LayoutInfo, 0, sizeof(LayoutInfo));
        LayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        LayoutInfo.bindingCount = Count;
        LayoutInfo.pBindings = Bindings;
        return Vk.CreateDescriptorSetLayout(GlobalRenderer.Device, &LayoutInfo, NULL, Out) == VK_SUCCESS;
}

/* One pipeline layout: the frame set, the pass's own set and an optional
 * push constant range. */
static Bool GiGpu_CreatePipelineLayout(VkPipelineLayout* Out, VkDescriptorSetLayout Own, VkDeviceSize PushSize)
{
        VkDescriptorSetLayout SetLayouts[2];
        VkPipelineLayoutCreateInfo PipelineLayoutInfo;
        VkPushConstantRange PushRange[1];

        SetLayouts[0] = GlobalGiGpu.FrameSetLayout;
        SetLayouts[1] = Own;
        memset(PushRange, 0, sizeof(PushRange));
        PushRange[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        PushRange[0].offset = 0;
        PushRange[0].size = (U32)PushSize;
        memset(&PipelineLayoutInfo, 0, sizeof(PipelineLayoutInfo));
        PipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        PipelineLayoutInfo.setLayoutCount = 2;
        PipelineLayoutInfo.pSetLayouts = SetLayouts;
        PipelineLayoutInfo.pushConstantRangeCount = PushSize > 0 ? 1 : 0;
        PipelineLayoutInfo.pPushConstantRanges = PushRange;
        return Vk.CreatePipelineLayout(GlobalRenderer.Device, &PipelineLayoutInfo, NULL, Out) == VK_SUCCESS;
}

/* Create every GPU object once. The Gi module's settings fix the shape; the
 * renderer must be initialized (the shaders and the device). */
static Bool GiGpu_CreateObjects()
{
        static const VkDescriptorType SdfTypes[3] =
        {
                VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, // 0: the GiGpuUniform
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, // 1: the world SDF
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE // 2: the albedo scene (the first-use clear writes it)
        };
        static const VkDescriptorType FeedTypes[18] =
        {
                VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, // 0: the GiGpuUniform
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, // 1: the world SDF
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, // 2: the albedo scene
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, // 3: probes A, the history
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, // 4: probes B
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, // 5: the sun shadow cascades
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, // 6: the local light pages
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 7: the lights
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 8: the cluster light lists
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, // 9: the albedo G-buffer
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, // 10: the normal G-buffer
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, // 11: the depth
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, // 12: the emissive G-buffer
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 13: the cache keys
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 14: the cache values
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 15: the cache ages
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 16: the request queue (the counter reset)
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER // 17: the velocity G-buffer (the dynamic-pixel flag)
        };
        static const VkDescriptorType RelightTypes[12] =
        {
                VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, // 0: the GiGpuUniform
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, // 1: probes A
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, // 2: probes B
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, // 3: the world SDF (the gradient normal)
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, // 4: the albedo scene
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, // 5: the sun shadow cascades
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, // 6: the local light pages
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 7: the lights
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 8: the request queue
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 9: the cache keys
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 10: the cache values
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER // 11: the cache ages
        };
        static const VkDescriptorType UpdateTypes[12] =
        {
                VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, // 0: the GiGpuUniform
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, // 1: probes A, storage write (this update's parity)
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, // 2: probes B, storage write
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, // 3: probes A, the history read (the ping-pong pair's other parity)
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, // 4: probes B, the history read
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, // 5: the world SDF
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 6: the cache keys
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 7: the cache values
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 8: the request queue (the trace appends)
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 9: the cache ages
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, // 10: the radiance map, storage write (this update's parity)
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER // 11: the radiance map, the history read
        };
        VkDescriptorSetLayoutBinding FrameBindings[2];
        VkDescriptorSetLayoutCreateInfo FrameLayoutInfo;
        VkDescriptorPoolSize PoolSizes[4];
        VkDescriptorPoolCreateInfo PoolInfo;
        VkDescriptorSetLayout SetLayouts[RENDERER_MAX_FRAMES * 4];
        VkDescriptorSetAllocateInfo SetInfo;
        VkSamplerCreateInfo SamplerInfo;
        void* Zero;
        U32 Width;
        U32 Depth;
        U32 Levels;
        U32 SdfWidth;
        U32 SdfDepth;
        U32 SdfLevels;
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
                SdfWidth = Settings.SdfWidth;
                SdfLevels = Settings.SdfClips;
        }
        memset(&GlobalGiGpu, 0, sizeof(GlobalGiGpu));
        GlobalGiGpu.Width = Width;
        GlobalGiGpu.LevelCount = Levels;
        GlobalGiGpu.SdfWidth = SdfWidth;
        GlobalGiGpu.SdfLevels = SdfLevels;
        GlobalGiGpu.GatherParity = 1; // no update ran: the first frame's gathers read the untouched parity (the first update writes the other)
        Depth = Width * Levels; // the levels stack along the depth axis
        SdfDepth = SdfWidth * SdfLevels;

        // the two probe terms, a ping-pong pair of each (the async compute
        // hand-over: the update writes one parity while the shading gathers
        // read the other; sampled by the history reads of the update and
        // relight passes and the shading gathers, written by the update
        // pass's image stores - GENERAL is the one layout that carries both)
        if (!RendererMemory_CreateImage3D(&GlobalGiGpu.ProbesA[0], Width, Width, Depth,
                VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
                || !RendererMemory_CreateImage3D(&GlobalGiGpu.ProbesB[0], Width, Width, Depth,
                VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
                || !RendererMemory_CreateImage3D(&GlobalGiGpu.ProbesA[1], Width, Width, Depth,
                VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
                || !RendererMemory_CreateImage3D(&GlobalGiGpu.ProbesB[1], Width, Width, Depth,
                VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT))
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }
        // the radiance grid of the design's sections 5.1 and 6.4: the map's
        // R11G11B10F storage is the one capability the module queries at
        // creation (the design's section 10 asks for it explicitly, the
        // other formats it lists are the ones the module already uses) - a
        // miss keeps the GPU side off through the creation-failure path, the
        // frame then runs on the flat ambient exactly like any other
        // creation failure
        {
                VkFormatProperties FormatProperties;

                memset(&FormatProperties, 0, sizeof(FormatProperties));
                Vk.GetPhysicalDeviceFormatProperties(GlobalRenderer.PhysicalDevice, VK_FORMAT_R11G11B10_UFLOAT_PACK32, &FormatProperties);
                if ((FormatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) == 0)
                {
                        GiGpu_DestroyObjects();
                        GlobalGiGpu.Failed = true;
                        return false;
                }
        }
        if (!RendererMemory_CreateImage3D(&GlobalGiGpu.Radiance[0], Width * GI_MAP_WIDTH, Width * GI_MAP_WIDTH, Depth,
                VK_FORMAT_R11G11B10_UFLOAT_PACK32, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
                || !RendererMemory_CreateImage3D(&GlobalGiGpu.Radiance[1], Width * GI_MAP_WIDTH, Width * GI_MAP_WIDTH, Depth,
                VK_FORMAT_R11G11B10_UFLOAT_PACK32, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT))
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }
        // the probes reach their working layout at creation: the frame's
        // lighting and forward passes gather them before any GI pass of that
        // frame runs, so a record-time first-use transition would sit after
        // the earliest read (the first update's clear still defines the
        // content of both parities, reads before that see the empty texture)
        if (!RendererMemory_TransitionImage(&GlobalGiGpu.ProbesA[0], VK_IMAGE_LAYOUT_GENERAL)
                || !RendererMemory_TransitionImage(&GlobalGiGpu.ProbesB[0], VK_IMAGE_LAYOUT_GENERAL)
                || !RendererMemory_TransitionImage(&GlobalGiGpu.ProbesA[1], VK_IMAGE_LAYOUT_GENERAL)
                || !RendererMemory_TransitionImage(&GlobalGiGpu.ProbesB[1], VK_IMAGE_LAYOUT_GENERAL)
                || !RendererMemory_TransitionImage(&GlobalGiGpu.Radiance[0], VK_IMAGE_LAYOUT_GENERAL)
                || !RendererMemory_TransitionImage(&GlobalGiGpu.Radiance[1], VK_IMAGE_LAYOUT_GENERAL))
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }
        // the world SDF: one unorm byte per voxel (the distance in voxels /
        // 255, zero occupied, one the far sentinel) and the albedo scene
        // clipmap over the two finest levels
        if (!RendererMemory_CreateImage3D(&GlobalGiGpu.Sdf, SdfWidth, SdfWidth, SdfDepth,
                VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
                || !RendererMemory_CreateImage3D(&GlobalGiGpu.AlbedoScene, SdfWidth, SdfWidth, SdfWidth * GI_ALBEDO_CLIPS_GPU,
                VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT))
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }
        // the surface cache and the per-slot request queues; the cache starts
        // zeroed (an empty key is the free slot sentinel, a zero age never
        // reads fresh) and the request counters start zeroed so the first
        // relight pass reads nothing; the copies ride the transfer destinations
        // of the usage flags above
        if (!RendererMemory_CreateBuffer(&GlobalGiGpu.CacheKeys, (VkDeviceSize)GI_CACHE_ENTRIES_GPU * 4,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                || !RendererMemory_CreateBuffer(&GlobalGiGpu.CacheValues, (VkDeviceSize)GI_CACHE_ENTRIES_GPU * 8,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                || !RendererMemory_CreateBuffer(&GlobalGiGpu.CacheAges, (VkDeviceSize)GI_CACHE_ENTRIES_GPU * 4,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }
        for (I = 0; I < RENDERER_MAX_FRAMES; ++I)
        {
                if (!RendererMemory_CreateBuffer(&GlobalGiGpu.Requests[I], (VkDeviceSize)(16 + GI_CACHE_REQUESTS_MAX * 16),
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                {
                        GiGpu_DestroyObjects();
                        GlobalGiGpu.Failed = true;
                        return false;
                }
        }
        Zero = MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)2097152, MemoryTagRenderer);
        if (Zero == NULL)
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }
        memset(Zero, 0, (ISize)2097152);
        if (!RendererMemory_Upload(&GlobalGiGpu.CacheKeys, 0, Zero, (ISize)GI_CACHE_ENTRIES_GPU * 4)
                || !RendererMemory_Upload(&GlobalGiGpu.CacheValues, 0, Zero, (ISize)GI_CACHE_ENTRIES_GPU * 8)
                || !RendererMemory_Upload(&GlobalGiGpu.CacheAges, 0, Zero, (ISize)GI_CACHE_ENTRIES_GPU * 4))
        {
                MemoryGp_Free(GlobalRenderer.Gp, Zero);
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }
        for (I = 0; I < RENDERER_MAX_FRAMES; ++I)
        {
                if (!RendererMemory_Upload(&GlobalGiGpu.Requests[I], 0, Zero, (ISize)8))
                {
                        break;
                }
        }
        MemoryGp_Free(GlobalRenderer.Gp, Zero);
        if (I < RENDERER_MAX_FRAMES)
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }
        {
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

        // set 0: the renderer's frame set - a copy of the renderer's own
        // layout (the frame uniform plus the PhosphorShadows page table), so
        // the renderer's per-frame sets bind here unchanged (the descriptor
        // set layouts are compatible: the same two uniform buffer bindings)
        memset(FrameBindings, 0, sizeof(FrameBindings));
        FrameBindings[0].binding = 0;
        FrameBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        FrameBindings[0].descriptorCount = 1;
        FrameBindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
        FrameBindings[1].binding = 1;
        FrameBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        FrameBindings[1].descriptorCount = 1;
        FrameBindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT; // the page table of the relights
        memset(&FrameLayoutInfo, 0, sizeof(FrameLayoutInfo));
        FrameLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        FrameLayoutInfo.bindingCount = 2;
        FrameLayoutInfo.pBindings = FrameBindings;
        if (Vk.CreateDescriptorSetLayout(GlobalRenderer.Device, &FrameLayoutInfo, NULL, &GlobalGiGpu.FrameSetLayout) != VK_SUCCESS)
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }

        // set 1 of every pass (the bindings match the shaders' declarations)
        if (!GiGpu_CreateSetLayout(&GlobalGiGpu.SdfSetLayout, SdfTypes, 3)
                || !GiGpu_CreateSetLayout(&GlobalGiGpu.FeedSetLayout, FeedTypes, 18)
                || !GiGpu_CreateSetLayout(&GlobalGiGpu.RelightSetLayout, RelightTypes, 12)
                || !GiGpu_CreateSetLayout(&GlobalGiGpu.SetLayout, UpdateTypes, 12))
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }

        // the pipeline layouts (the clear pass carries the mode push constant)
        if (!GiGpu_CreatePipelineLayout(&GlobalGiGpu.SdfPipelineLayout, GlobalGiGpu.SdfSetLayout, sizeof(F32))
                || !GiGpu_CreatePipelineLayout(&GlobalGiGpu.FeedPipelineLayout, GlobalGiGpu.FeedSetLayout, 0)
                || !GiGpu_CreatePipelineLayout(&GlobalGiGpu.RelightPipelineLayout, GlobalGiGpu.RelightSetLayout, 0)
                || !GiGpu_CreatePipelineLayout(&GlobalGiGpu.PipelineLayout, GlobalGiGpu.SetLayout, sizeof(F32)))
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }
        if (!GiGpu_CreateCompute(GlobalGiGpu.SdfPipelineLayout, ShaderGiSdfClear, &GlobalGiGpu.ClearPipeline)
                || !GiGpu_CreateCompute(GlobalGiGpu.SdfPipelineLayout, ShaderGiSdfRelax, &GlobalGiGpu.RelaxPipeline)
                || !GiGpu_CreateCompute(GlobalGiGpu.FeedPipelineLayout, ShaderGiFeed, &GlobalGiGpu.FeedPipeline)
                || !GiGpu_CreateCompute(GlobalGiGpu.RelightPipelineLayout, ShaderGiRelight, &GlobalGiGpu.RelightPipeline)
                || !GiGpu_CreateCompute(GlobalGiGpu.PipelineLayout, ShaderGiProbeUpdate, &GlobalGiGpu.Pipeline))
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }

        // one set per pass per renderer frame slot, allocated up front and
        // rewritten at record time (the slot's fence was waited on at
        // BeginFrame, so its previous submission - the only user of the set -
        // is done)
        memset(PoolSizes, 0, sizeof(PoolSizes));
        PoolSizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        PoolSizes[0].descriptorCount = 4 * RENDERER_MAX_FRAMES; // one per set
        PoolSizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        PoolSizes[1].descriptorCount = 12 * RENDERER_MAX_FRAMES; // the probe pair and the radiance map (both parities), the SDF and the albedo scene of the four sets
        PoolSizes[2].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        PoolSizes[2].descriptorCount = 18 * RENDERER_MAX_FRAMES; // the histories (the probes and the radiance map), the shadow maps and the G-buffer reads
        PoolSizes[3].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        PoolSizes[3].descriptorCount = 16 * RENDERER_MAX_FRAMES; // the lights, the lists, the cache and the requests
        memset(&PoolInfo, 0, sizeof(PoolInfo));
        PoolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        PoolInfo.maxSets = 4 * RENDERER_MAX_FRAMES;
        PoolInfo.poolSizeCount = 4;
        PoolInfo.pPoolSizes = PoolSizes;
        if (Vk.CreateDescriptorPool(GlobalRenderer.Device, &PoolInfo, NULL, &GlobalGiGpu.Pool) != VK_SUCCESS)
        {
                GiGpu_DestroyObjects();
                GlobalGiGpu.Failed = true;
                return false;
        }
        for (I = 0; I < RENDERER_MAX_FRAMES; ++I)
        {
                SetLayouts[I * 4 + 0] = GlobalGiGpu.SdfSetLayout;
                SetLayouts[I * 4 + 1] = GlobalGiGpu.FeedSetLayout;
                SetLayouts[I * 4 + 2] = GlobalGiGpu.RelightSetLayout;
                SetLayouts[I * 4 + 3] = GlobalGiGpu.SetLayout;
        }
        {
                VkDescriptorSet All[RENDERER_MAX_FRAMES * 4];
                U32 S;

                memset(&SetInfo, 0, sizeof(SetInfo));
                SetInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
                SetInfo.descriptorPool = GlobalGiGpu.Pool;
                SetInfo.descriptorSetCount = RENDERER_MAX_FRAMES * 4;
                SetInfo.pSetLayouts = SetLayouts;
                if (Vk.AllocateDescriptorSets(GlobalRenderer.Device, &SetInfo, All) != VK_SUCCESS)
                {
                        GiGpu_DestroyObjects();
                        GlobalGiGpu.Failed = true;
                        return false;
                }
                // the contiguous run distributes into the per-kind per-slot arrays
                for (S = 0; S < RENDERER_MAX_FRAMES; ++S)
                {
                        GlobalGiGpu.SdfSets[S] = All[S * 4 + 0];
                        GlobalGiGpu.FeedSets[S] = All[S * 4 + 1];
                        GlobalGiGpu.RelightSets[S] = All[S * 4 + 2];
                        GlobalGiGpu.Sets[S] = All[S * 4 + 3];
                }
        }

        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)GlobalGiGpu.ProbesA[0].Image, "gi probes A, parity 0 (A term + age)");
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)GlobalGiGpu.ProbesB[0].Image, "gi probes B, parity 0 (B term)");
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)GlobalGiGpu.ProbesA[1].Image, "gi probes A, parity 1 (A term + age)");
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)GlobalGiGpu.ProbesB[1].Image, "gi probes B, parity 1 (B term)");
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)GlobalGiGpu.Radiance[0].Image, "gi radiance grid, parity 0 (octahedral maps)");
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)GlobalGiGpu.Radiance[1].Image, "gi radiance grid, parity 1 (octahedral maps)");
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)GlobalGiGpu.Sdf.Image, "gi world sdf");
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)GlobalGiGpu.AlbedoScene.Image, "gi albedo scene");
        RendererCore_NameObject(VK_OBJECT_TYPE_BUFFER, (U64)GlobalGiGpu.CacheKeys.Buffer, "gi surface cache keys");
        RendererCore_NameObject(VK_OBJECT_TYPE_BUFFER, (U64)GlobalGiGpu.CacheValues.Buffer, "gi surface cache values");
        RendererCore_NameObject(VK_OBJECT_TYPE_BUFFER, (U64)GlobalGiGpu.CacheAges.Buffer, "gi surface cache ages");
        RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)GlobalGiGpu.ClearPipeline, "gi sdf clear");
        RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)GlobalGiGpu.RelaxPipeline, "gi sdf relax");
        RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)GlobalGiGpu.FeedPipeline, "gi gbuffer feed");
        RendererCore_NameObject(VK_OBJECT_TYPE_PIPELINE, (U64)GlobalGiGpu.RelightPipeline, "gi cache relight");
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
        // the gather parity: the last update's buffer - the async batch may
        // still be rewriting the other pair while the shading reads this one
        OutViews[0] = GlobalGiGpu.ProbesA[GlobalGiGpu.GatherParity].View;
        OutViews[1] = GlobalGiGpu.ProbesB[GlobalGiGpu.GatherParity].View;
        return true;
}

Bool Gi_GetGatherViews(Bool Async, VkImageView OutViews[2])
{
        U32 Parity;

        if (OutViews == NULL || !Gi_GetActive() || !GiGpu_Ensure())
        {
                return false;
        }
        // inline, the frame's update records after the gathers, so the last
        // update's parity is the one to read; async, this frame's update
        // already recorded onto the compute queue (rewriting the fresh pair
        // beside the frame's tail), so the gathers read one update back
        Parity = Async ? (GlobalGiGpu.GatherParity ^ 1u) : GlobalGiGpu.GatherParity;
        OutViews[0] = GlobalGiGpu.ProbesA[Parity].View;
        OutViews[1] = GlobalGiGpu.ProbesB[Parity].View;
        return true;
}

Bool Gi_GetSdfView(VkImageView* OutView)
{
        if (OutView == NULL || !Gi_GetActive() || !GiGpu_Ensure())
        {
                return false;
        }
        *OutView = GlobalGiGpu.Sdf.View;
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

// The write helpers of the per-slot descriptor sets

static void GiGpu_WriteBuffer(VkWriteDescriptorSet* Write, VkDescriptorSet Set, U32 Binding, VkDescriptorType Type, const VkDescriptorBufferInfo* Info)
{
        memset(Write, 0, sizeof(*Write));
        Write->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        Write->dstSet = Set;
        Write->dstBinding = Binding;
        Write->descriptorCount = 1;
        Write->descriptorType = Type;
        Write->pBufferInfo = Info;
}

static void GiGpu_WriteImage(VkWriteDescriptorSet* Write, VkDescriptorSet Set, U32 Binding, VkDescriptorType Type, const VkDescriptorImageInfo* Info)
{
        memset(Write, 0, sizeof(*Write));
        Write->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        Write->dstSet = Set;
        Write->dstBinding = Binding;
        Write->descriptorCount = 1;
        Write->descriptorType = Type;
        Write->pImageInfo = Info;
}

/* The uniform and the stable object bindings of the frame's sets: the
 * SDF / albedo / cache / request bindings the world passes and the probe
 * update read, the probe bindings at this frame's ping-pong parities (the
 * histories read the last update's pair, the update writes the fresh one).
 * The per-frame images (the shadow maps, the G-buffer) land in
 * the record functions. */
static void GiGpu_WriteWorldSets(U32 Slot)
{
        VkWriteDescriptorSet Writes[36];
        VkDescriptorBufferInfo BufferInfos[6];
        VkDescriptorImageInfo ImageInfos[8];
        U32 WriteParity;
        U32 ReadParity;
        U32 Count = 0;

        WriteParity = GlobalGiGpu.UpdateParity; // the pair this frame's update writes
        ReadParity = GlobalGiGpu.GatherParity; // the last update's pair: the histories and the shading gathers
        memset(BufferInfos, 0, sizeof(BufferInfos));
        BufferInfos[0].buffer = GlobalGiGpu.Uniforms[Slot].Buffer;
        BufferInfos[0].offset = 0;
        BufferInfos[0].range = VK_WHOLE_SIZE;
        BufferInfos[1].buffer = GlobalGiGpu.CacheKeys.Buffer;
        BufferInfos[1].offset = 0;
        BufferInfos[1].range = VK_WHOLE_SIZE;
        BufferInfos[2].buffer = GlobalGiGpu.CacheValues.Buffer;
        BufferInfos[2].offset = 0;
        BufferInfos[2].range = VK_WHOLE_SIZE;
        BufferInfos[3].buffer = GlobalGiGpu.CacheAges.Buffer;
        BufferInfos[3].offset = 0;
        BufferInfos[3].range = VK_WHOLE_SIZE;
        BufferInfos[4].buffer = GlobalGiGpu.Requests[Slot].Buffer;
        BufferInfos[4].offset = 0;
        BufferInfos[4].range = VK_WHOLE_SIZE;
        memset(ImageInfos, 0, sizeof(ImageInfos));
        ImageInfos[0].imageView = GlobalGiGpu.Sdf.View;
        ImageInfos[0].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageInfos[1].imageView = GlobalGiGpu.AlbedoScene.View;
        ImageInfos[1].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageInfos[2].imageView = GlobalGiGpu.ProbesA[ReadParity].View;
        ImageInfos[2].imageLayout = VK_IMAGE_LAYOUT_GENERAL; // the history reads fetch texels only
        ImageInfos[2].sampler = GlobalGiGpu.PointSampler;
        ImageInfos[3].imageView = GlobalGiGpu.ProbesB[ReadParity].View;
        ImageInfos[3].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageInfos[3].sampler = GlobalGiGpu.PointSampler;
        ImageInfos[4].imageView = GlobalGiGpu.ProbesA[WriteParity].View; // the storage writes of the update pass
        ImageInfos[4].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageInfos[5].imageView = GlobalGiGpu.ProbesB[WriteParity].View;
        ImageInfos[5].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageInfos[6].imageView = GlobalGiGpu.Radiance[WriteParity].View; // the radiance map's storage writes
        ImageInfos[6].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageInfos[7].imageView = GlobalGiGpu.Radiance[ReadParity].View; // the radiance map's history read
        ImageInfos[7].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageInfos[7].sampler = GlobalGiGpu.PointSampler;

        // the SDF set: the uniform, the SDF and the albedo scene
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.SdfSets[Slot], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &BufferInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.SdfSets[Slot], 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.SdfSets[Slot], 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[1]);
        ++Count;

        // the feed set: the uniform, the two images, the cache and the requests
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &BufferInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[1]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[2]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[3]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[1]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 14, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[2]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 15, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[3]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[4]);
        ++Count;

        // the relight set: the uniform, the probes, the images, the cache and the requests
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &BufferInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[2]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[3]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[1]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[1]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 10, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[2]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[3]);
        ++Count;

        // the probe update set: the uniform, the two probe terms (storage and
        // history), the radiance map (storage and history), the SDF, the
        // cache and the requests
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.Sets[Slot], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &BufferInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.Sets[Slot], 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[4]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.Sets[Slot], 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[5]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.Sets[Slot], 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[2]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.Sets[Slot], 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[3]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.Sets[Slot], 5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[0]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.Sets[Slot], 6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[1]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.Sets[Slot], 7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[2]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.Sets[Slot], 8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[4]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.Sets[Slot], 9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[3]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.Sets[Slot], 10, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[6]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.Sets[Slot], 11, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[7]);
        ++Count;
        Vk.UpdateDescriptorSets(GlobalRenderer.Device, Count, Writes, 0, NULL);
}

// The per-frame bindings of the feed and relight sets (the shadow maps, the
// lights, the lists and the G-buffer of the frame's output)

static void GiGpu_WriteFrameSets(U32 Slot, const GiGpuFrame* Frame)
{
        VkWriteDescriptorSet Writes[13];
        VkDescriptorBufferInfo BufferInfos[3];
        VkDescriptorImageInfo ImageInfos[9];
        U32 Count = 0;
        U32 Previous;

        Previous = (Slot + RENDERER_MAX_FRAMES - 1) % RENDERER_MAX_FRAMES; // the slot the previous frame used
        memset(BufferInfos, 0, sizeof(BufferInfos));
        BufferInfos[0].buffer = Frame->LightBuffer;
        BufferInfos[0].offset = 0;
        BufferInfos[0].range = VK_WHOLE_SIZE;
        BufferInfos[1].buffer = Frame->ClusterLights;
        BufferInfos[1].offset = 0;
        BufferInfos[1].range = VK_WHOLE_SIZE;
        BufferInfos[2].buffer = GlobalGiGpu.Requests[Previous].Buffer; // the queue the last frame's trace filled
        BufferInfos[2].offset = 0;
        BufferInfos[2].range = VK_WHOLE_SIZE;
        memset(ImageInfos, 0, sizeof(ImageInfos));
        ImageInfos[0].imageView = Frame->SunShadowView;
        ImageInfos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[0].sampler = Frame->ShadowSampler;
        ImageInfos[1].imageView = Frame->LocalShadowView;
        ImageInfos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[1].sampler = Frame->ShadowSampler;
        ImageInfos[2].imageView = Frame->AlbedoView;
        ImageInfos[2].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[2].sampler = GlobalGiGpu.PointSampler;
        ImageInfos[3].imageView = Frame->NormalView;
        ImageInfos[3].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[3].sampler = GlobalGiGpu.PointSampler;
        ImageInfos[4].imageView = Frame->DepthView;
        ImageInfos[4].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[4].sampler = GlobalGiGpu.PointSampler;
        ImageInfos[5].imageView = Frame->EmissiveView;
        ImageInfos[5].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[5].sampler = GlobalGiGpu.PointSampler;
        ImageInfos[6].imageView = Frame->VelocityView; // the dynamic-pixel flag the feed skips (the design's 6.7)
        ImageInfos[6].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageInfos[6].sampler = GlobalGiGpu.PointSampler;

        // the feed set: the shadow maps, the lights, the lists and the four
        // G-buffer reads
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[1]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[0]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[1]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 9, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[2]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 10, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[3]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 11, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[4]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 12, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[5]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 17, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[6]);
        ++Count;

        // the relight set: the shadow maps, the lights and the requests of
        // the PREVIOUS slot (the queue the last frame's trace filled)
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[1]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[0]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[2]);
        ++Count;
        Vk.UpdateDescriptorSets(GlobalRenderer.Device, Count, Writes, 0, NULL);
}

// The barrier helpers of the world passes

static void GiGpu_ImageBarrier(VkCommandBuffer Command, VkImage Image, VkPipelineStageFlags2 SrcStage, VkAccessFlags2 SrcAccess, VkPipelineStageFlags2 DstStage, VkAccessFlags2 DstAccess, VkImageLayout OldLayout, VkImageLayout NewLayout)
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
        Barrier.subresourceRange.levelCount = 1;
        Barrier.subresourceRange.layerCount = 1;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 1;
        Dependency.pImageMemoryBarriers = &Barrier;
        Vk.CmdPipelineBarrier2(Command, &Dependency);
}

static void GiGpu_BufferBarrier(VkCommandBuffer Command, VkBuffer Buffer, VkAccessFlags2 SrcAccess, VkAccessFlags2 DstAccess)
{
        VkBufferMemoryBarrier2 Barrier;
        VkDependencyInfo Dependency;

        memset(&Barrier, 0, sizeof(Barrier));
        Barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        Barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        Barrier.srcAccessMask = SrcAccess;
        Barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        Barrier.dstAccessMask = DstAccess;
        Barrier.buffer = Buffer;
        Barrier.size = VK_WHOLE_SIZE;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.bufferMemoryBarrierCount = 1;
        Dependency.pBufferMemoryBarriers = &Barrier;
        Vk.CmdPipelineBarrier2(Command, &Dependency);
}

// The world passes

Bool Gi_RecordWorld(VkCommandBuffer Command, const GiGpuFrame* Frame)
{
        VkDescriptorSet BoundSets[2];
        GiGpuUniform* Uniform;
        GiSettings Settings;
        U32 Slot;
        U32 Pass;
        U32 I;

        if (Command == VK_NULL_HANDLE || Frame == NULL || Frame->Width == 0 || Frame->Height == 0
                || Frame->FrameSlot >= RENDERER_MAX_FRAMES || Frame->FrameSet == VK_NULL_HANDLE
                || Frame->ShadowSampler == VK_NULL_HANDLE || Frame->SunShadowView == VK_NULL_HANDLE
                || Frame->LightBuffer == VK_NULL_HANDLE || Frame->ClusterLights == VK_NULL_HANDLE
                || !Gi_GetActive() || !GiGpu_Ensure())
        {
                return false;
        }
        Slot = Frame->FrameSlot;
        Uniform = (GiGpuUniform*)GlobalGiGpu.Uniforms[Slot].Mapped;
        Gi_WriteProbeUniform(Uniform);
        Uniform->Feed[0] = Frame->PunctualPeak[0];
        Uniform->Feed[1] = Frame->PunctualPeak[1];
        Uniform->Feed[2] = Frame->PunctualPeak[2];
        Uniform->Feed[3] = 0.0f;
        Gi_GetSettings(&Settings);
        GiGpu_WriteWorldSets(Slot);
        GiGpu_WriteFrameSets(Slot, Frame);

        // the world SDF and the albedo scene reach their working layout
        // (GENERAL: the storage writes and loads of the world passes); the
        // first use discards and clears (the SDF to the far sentinel, the
        // albedo scene to the unwritten marker)
        if (!GlobalGiGpu.SdfLayoutGeneral)
        {
                GiGpu_ImageBarrier(Command, GlobalGiGpu.Sdf.Image, 0, 0,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        }
        else
        {
                // the previous frame's readers (the relight and the probe
                // trace) order before this frame's writes
                GiGpu_ImageBarrier(Command, GlobalGiGpu.Sdf.Image,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        }
        if (!GlobalGiGpu.AlbedoLayoutGeneral)
        {
                GiGpu_ImageBarrier(Command, GlobalGiGpu.AlbedoScene.Image, 0, 0,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        }
        else
        {
                GiGpu_ImageBarrier(Command, GlobalGiGpu.AlbedoScene.Image,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        }
        BoundSets[0] = Frame->FrameSet;
        BoundSets[1] = GlobalGiGpu.SdfSets[Slot];

        // the first use defines the content: the clear invocations span the
        // whole stacked volumes (the SDF to the far sentinel, the albedo
        // scene to the unwritten marker)
        if (!GlobalGiGpu.SdfLayoutGeneral)
        {
                F32 ModePush[1] = { 2.0f };

                Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.ClearPipeline);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 0, 1, &BoundSets[0], 0, NULL);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 1, 1, &BoundSets[1], 0, NULL);
                Vk.CmdPushConstants(Command, GlobalGiGpu.SdfPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(F32) * 1, ModePush);
                Vk.CmdDispatch(Command, GlobalGiGpu.SdfWidth / GI_GPU_LOCAL, GlobalGiGpu.SdfWidth / GI_GPU_LOCAL,
                        GlobalGiGpu.SdfLevels * GlobalGiGpu.SdfWidth / GI_GPU_LOCAL);
                GlobalGiGpu.SdfLayoutGeneral = true;
                GiGpu_ImageBarrier(Command, GlobalGiGpu.Sdf.Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        }
        if (!GlobalGiGpu.AlbedoLayoutGeneral)
        {
                F32 ModePush[1] = { 1.0f };

                Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.ClearPipeline);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 0, 1, &BoundSets[0], 0, NULL);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 1, 1, &BoundSets[1], 0, NULL);
                Vk.CmdPushConstants(Command, GlobalGiGpu.SdfPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(F32) * 1, ModePush);
                Vk.CmdDispatch(Command, GlobalGiGpu.SdfWidth / GI_GPU_LOCAL, GlobalGiGpu.SdfWidth / GI_GPU_LOCAL,
                        GI_ALBEDO_CLIPS_GPU * GlobalGiGpu.SdfWidth / GI_GPU_LOCAL);
                GlobalGiGpu.AlbedoLayoutGeneral = true;
                GiGpu_ImageBarrier(Command, GlobalGiGpu.AlbedoScene.Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        }

        // the box clear of the frame's drained refill and invalidation
        // boxes: the newly exposed slabs of a scrolled clip and the marked
        // boxes reset to the far sentinel before the feed marks anything
        if (Uniform->Clear[0][3] > -1.5f)
        {
                F32 ModePush[1] = { 0.0f };

                Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.ClearPipeline);
                BoundSets[1] = GlobalGiGpu.SdfSets[Slot];
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 0, 1, &BoundSets[0], 0, NULL);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 1, 1, &BoundSets[1], 0, NULL);
                Vk.CmdPushConstants(Command, GlobalGiGpu.SdfPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(F32) * 1, ModePush);
                Vk.CmdDispatch(Command, GlobalGiGpu.SdfWidth / GI_GPU_LOCAL, GlobalGiGpu.SdfWidth / GI_GPU_LOCAL,
                        GlobalGiGpu.SdfLevels * GlobalGiGpu.SdfWidth / GI_GPU_LOCAL);
                GiGpu_ImageBarrier(Command, GlobalGiGpu.Sdf.Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        }

        // the G-buffer feed: the stochastic pixel subset marks and carves the
        // SDF, writes the albedo scene, relights the samples into the cache
        // and resets this slot's request counter
        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.FeedPipeline);
        BoundSets[1] = GlobalGiGpu.FeedSets[Slot];
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.FeedPipelineLayout, 0, 1, &BoundSets[0], 0, NULL);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.FeedPipelineLayout, 1, 1, &BoundSets[1], 0, NULL);
        Vk.CmdDispatch(Command, (Settings.FeedPixels + GI_GPU_LOCAL_1D - 1) / GI_GPU_LOCAL_1D, 1, 1);

        // the feed's writes hand off to the sweeps (the SDF reads and writes
        // of the relaxation), the relight (the albedo and cache reads) and
        // the probe trace (the SDF, cache and counter reads)
        GiGpu_ImageBarrier(Command, GlobalGiGpu.Sdf.Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        GiGpu_ImageBarrier(Command, GlobalGiGpu.AlbedoScene.Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        for (I = 0; I < 3; ++I)
        {
                const RendererBuffer* Cache[3];

                Cache[0] = &GlobalGiGpu.CacheKeys;
                Cache[1] = &GlobalGiGpu.CacheValues;
                Cache[2] = &GlobalGiGpu.CacheAges;
                GiGpu_BufferBarrier(Command, Cache[I]->Buffer, VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
        }
        GiGpu_BufferBarrier(Command, GlobalGiGpu.Requests[Slot].Buffer, VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
        // the relaxation sweeps of the rotating level: the chamfer
        // propagation grows the lower-bound field outward from the marks
        BoundSets[1] = GlobalGiGpu.SdfSets[Slot];
        for (Pass = 0; Pass < Settings.RelaxPasses; ++Pass)
        {
                Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.RelaxPipeline);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 0, 1, &BoundSets[0], 0, NULL);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 1, 1, &BoundSets[1], 0, NULL);
                Vk.CmdDispatch(Command, GlobalGiGpu.SdfWidth / GI_GPU_LOCAL, GlobalGiGpu.SdfWidth / GI_GPU_LOCAL,
                        GlobalGiGpu.SdfWidth / GI_GPU_LOCAL);
                GiGpu_ImageBarrier(Command, GlobalGiGpu.Sdf.Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        }

        // the request relight: the cells the previous frame's trace asked
        // for (the previous slot's queue) light through the albedo scene,
        // the SDF normal and the pages, and fill the cache
        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.RelightPipeline);
        BoundSets[1] = GlobalGiGpu.RelightSets[Slot];
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.RelightPipelineLayout, 0, 1, &BoundSets[0], 0, NULL);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.RelightPipelineLayout, 1, 1, &BoundSets[1], 0, NULL);
        Vk.CmdDispatch(Command, (GI_CACHE_REQUESTS_MAX + GI_GPU_LOCAL_1D - 1) / GI_GPU_LOCAL_1D, 1, 1);

        // the relight's cache writes hand off to the probe trace's reads
        GiGpu_BufferBarrier(Command, GlobalGiGpu.CacheKeys.Buffer, VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT);
        GiGpu_BufferBarrier(Command, GlobalGiGpu.CacheValues.Buffer, VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT);
        GiGpu_BufferBarrier(Command, GlobalGiGpu.CacheAges.Buffer, VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT);
        return true;
}

// The probe update pass

Bool Gi_RecordUpdate(VkCommandBuffer Command, const GiGpuFrame* Frame)
{
        VkDescriptorSet BoundSets[2];
        VkPipelineStageFlags2 GatherStages;
        GiSettings Settings;
        GiGpuUniform* Uniform;
        U32 UpdateLevel;
        U32 Level;
        U32 Slot;

        if (Command == VK_NULL_HANDLE || Frame == NULL || Frame->Width == 0 || Frame->Height == 0
                || Frame->FrameSlot >= RENDERER_MAX_FRAMES || Frame->FrameSet == VK_NULL_HANDLE
                || Frame->ShadowSampler == VK_NULL_HANDLE || Frame->SunShadowView == VK_NULL_HANDLE
                || Frame->LightBuffer == VK_NULL_HANDLE || Frame->ClusterLights == VK_NULL_HANDLE
                || !Gi_GetActive() || !GiGpu_Ensure())
        {
                return false;
        }
        Slot = Frame->FrameSlot;

        // the slot's uniform: the two ladders' origins, the rotating update
        // level, the quality-scaled ray count and the renderer's punctual
        // feed bound (the module state does not know the lights, so it
        // arrives through the frame). The stable set bindings stay as the
        // world pass wrote them earlier in this same command buffer: a
        // rewrite here would update sets the buffer already bound, which
        // invalidates it (no UPDATE_AFTER_BIND) - the bindings point at the
        // same objects every frame anyway
        Uniform = (GiGpuUniform*)GlobalGiGpu.Uniforms[Slot].Mapped;
        Gi_WriteProbeUniform(Uniform);
        Uniform->Feed[0] = Frame->PunctualPeak[0];
        Uniform->Feed[1] = Frame->PunctualPeak[1];
        Uniform->Feed[2] = Frame->PunctualPeak[2];
        Uniform->Feed[3] = 0.0f;
        UpdateLevel = (U32)Uniform->Params[1];
        Gi_GetSettings(&Settings);

        // the probes reached their working layout (GENERAL) at creation: the
        // frame's gathers (the lighting and forward passes, the feed and the
        // relight of the world passes) read them before this pass, and their
        // reads order before the update's writes. On the async queue the
        // same-queue ordering carries the batch's own prior accesses and the
        // timeline semaphore the cross-queue ones, so the barrier scopes the
        // compute stages alone (the graphics stages would order nothing a
        // compute-only queue can execute)
        GatherStages = Frame->Async ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                : VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        GiGpu_ImageBarrier(Command, GlobalGiGpu.ProbesA[GlobalGiGpu.UpdateParity].Image,
                GatherStages, VK_ACCESS_2_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        GiGpu_ImageBarrier(Command, GlobalGiGpu.ProbesB[GlobalGiGpu.UpdateParity].Image,
                GatherStages, VK_ACCESS_2_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        GiGpu_ImageBarrier(Command, GlobalGiGpu.Radiance[GlobalGiGpu.UpdateParity].Image,
                GatherStages, VK_ACCESS_2_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);

        BoundSets[0] = Frame->FrameSet;
        BoundSets[1] = GlobalGiGpu.Sets[Slot];
        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.Pipeline);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.PipelineLayout, 0, 1, &BoundSets[0], 0, NULL);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.PipelineLayout, 1, 1, &BoundSets[1], 0, NULL);
        if (!GlobalGiGpu.LayoutGeneral)
        {
                // the first use defines the content: the clear invocation
                // spans every level's depth of the stacked textures, and the
                // ping-pong pair's both parities start defined
                F32 ClearPush[1] = { -1.0f };

                Vk.CmdPushConstants(Command, GlobalGiGpu.PipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(F32) * 1, ClearPush);
                Vk.CmdDispatch(Command, GlobalGiGpu.Width / GI_GPU_LOCAL, GlobalGiGpu.Width / GI_GPU_LOCAL,
                        GlobalGiGpu.LevelCount * GlobalGiGpu.Width / GI_GPU_LOCAL);
                GlobalGiGpu.LayoutGeneral = true;
                GiGpu_ImageBarrier(Command, GlobalGiGpu.ProbesA[GlobalGiGpu.UpdateParity].Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                GiGpu_ImageBarrier(Command, GlobalGiGpu.ProbesB[GlobalGiGpu.UpdateParity].Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                GiGpu_ImageBarrier(Command, GlobalGiGpu.Radiance[GlobalGiGpu.UpdateParity].Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        }
        // the quality-scaled level budget (the design's "one level rotating
        // per frame" doubling above three quarters quality): the levels of
        // one update write disjoint slabs of the stacked textures, so the
        // dispatches run back to back without a barrier between them
        for (Level = 0; Level < Settings.UpdateLevels; ++Level)
        {
                F32 LevelPush[1] = { (F32)((UpdateLevel + Level) % GlobalGiGpu.LevelCount) };

                Vk.CmdPushConstants(Command, GlobalGiGpu.PipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(F32) * 1, LevelPush);
                Vk.CmdDispatch(Command, GlobalGiGpu.Width / GI_GPU_LOCAL, GlobalGiGpu.Width / GI_GPU_LOCAL, GlobalGiGpu.Width / GI_GPU_LOCAL);
        }

        // the written probes hand off to the reads of the next frame's
        // shading passes (the lighting compute and the forward fragment
        // stage; the frame's own gathers already ran before this pass), and
        // the trace's request appends hand off to the next frame's relight.
        // The parity flips: the next update writes the other pair, the
        // gathers of the following frame read this one
        {
                VkPipelineStageFlags2 NextStages = Frame->Async ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                        : VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;

                GiGpu_ImageBarrier(Command, GlobalGiGpu.ProbesA[GlobalGiGpu.UpdateParity].Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        NextStages, VK_ACCESS_2_SHADER_READ_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                GiGpu_ImageBarrier(Command, GlobalGiGpu.ProbesB[GlobalGiGpu.UpdateParity].Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        NextStages, VK_ACCESS_2_SHADER_READ_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                GiGpu_ImageBarrier(Command, GlobalGiGpu.Radiance[GlobalGiGpu.UpdateParity].Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        NextStages, VK_ACCESS_2_SHADER_READ_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        }
        GlobalGiGpu.GatherParity = GlobalGiGpu.UpdateParity; // the next frame's gathers read this update's pair
        GlobalGiGpu.UpdateParity ^= 1u;
        GiGpu_BufferBarrier(Command, GlobalGiGpu.Requests[Slot].Buffer, VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT);
        return true;
}
