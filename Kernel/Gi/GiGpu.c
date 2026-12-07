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
#include <math.h>

// The 4^3 dispatch local size of the volume passes (the probe update, the
// SDF clear and the relaxation sweeps).
#define GI_GPU_LOCAL 4
// The 64 wide dispatch local size of the pixel / request passes.
#define GI_GPU_LOCAL_1D 64

// The per-slot cached frame objects of the feed and relight sets (an
// unchanged handle set skips the descriptor rewrite: the objects are
// per-slot / per-output stable in the steady state).
typedef struct GiGpuFrameHandles
{
        VkImageView SunShadow;
        VkImageView LocalShadow;
        VkImageView Albedo;
        VkImageView Normal;
        VkImageView Depth;
        VkImageView Emissive;
        VkImageView Velocity;
        VkSampler ShadowSampler;
        VkBuffer LightBuffer;
        VkBuffer ClusterLights;
} GiGpuFrameHandles;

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
        GiGpuFrameHandles FrameHandles[RENDERER_MAX_FRAMES]; // the last written frame objects per slot (the skip of an unchanged rewrite)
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

static void GiGpu_WriteStableSets(U32 Slot); // the creation-time stable bindings (the writers live below with the record path)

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
                Vk.GetPhysicalDeviceFormatProperties(GlobalRenderer.PhysicalDevice, VK_FORMAT_B10G11R11_UFLOAT_PACK32, &FormatProperties);
                if ((FormatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) == 0)
                {
                        GiGpu_DestroyObjects();
                        GlobalGiGpu.Failed = true;
                        return false;
                }
        }
        if (!RendererMemory_CreateImage3D(&GlobalGiGpu.Radiance[0], Width * GI_MAP_WIDTH, Width * GI_MAP_WIDTH, Depth,
                VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
                || !RendererMemory_CreateImage3D(&GlobalGiGpu.Radiance[1], Width * GI_MAP_WIDTH, Width * GI_MAP_WIDTH, Depth,
                VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT))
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
        if (!GiGpu_CreatePipelineLayout(&GlobalGiGpu.SdfPipelineLayout, GlobalGiGpu.SdfSetLayout, sizeof(F32) * 5) // the clear's mode, box and texel base
                || !GiGpu_CreatePipelineLayout(&GlobalGiGpu.FeedPipelineLayout, GlobalGiGpu.FeedSetLayout, 0)
                || !GiGpu_CreatePipelineLayout(&GlobalGiGpu.RelightPipelineLayout, GlobalGiGpu.RelightSetLayout, 0)
                || !GiGpu_CreatePipelineLayout(&GlobalGiGpu.PipelineLayout, GlobalGiGpu.SetLayout, sizeof(F32) * 2)) // the update level and its ray scale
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

        // the stable object bindings of the per-slot sets, written once here:
        // the record path rewrites only the parity bindings that rotate and
        // the frame objects that change
        for (I = 0; I < RENDERER_MAX_FRAMES; ++I)
        {
                GiGpu_WriteStableSets(I);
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

U32 GiGpu_GetUpdateParity()
{
        return GlobalGiGpu.UpdateParity;
}

U32 GiGpu_GetGatherParity()
{
        return GlobalGiGpu.GatherParity;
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

Bool Gi_GetGatherViews(Bool Updated, VkImageView OutViews[2])
{
        U32 Parity;

        if (OutViews == NULL || !Gi_GetActive() || !GiGpu_Ensure())
        {
                return false;
        }
        // the gathers read the pair the last completed update wrote - the same
        // pair the world passes' relight and the update's history read, so the
        // frame's Scroll describes exactly what they sample. The update that
        // follows rewrites the other pair of the ping-pong, never this one
        // (inline it records later in the same command buffer, async it
        // already recorded onto the compute queue and flipped the parity,
        // hence the flag: the parity to read is the one the flip left behind)
        Parity = Updated ? (GlobalGiGpu.GatherParity ^ 1u) : GlobalGiGpu.GatherParity;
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

/* The stable object bindings of the per-slot sets, written once at creation:
 * the uniform, the world SDF, the albedo scene, the surface cache and the
 * request queues (this slot's and the previous slot's) - the objects they
 * point at never change for a slot, so a per-frame rewrite would be pure
 * redundancy. */
static void GiGpu_WriteStableSets(U32 Slot)
{
        VkWriteDescriptorSet Writes[23];
        VkDescriptorBufferInfo BufferInfos[6];
        VkDescriptorImageInfo ImageInfos[2];
        U32 Previous = (Slot + RENDERER_MAX_FRAMES - 1) % RENDERER_MAX_FRAMES;
        U32 Count = 0;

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
        BufferInfos[5].buffer = GlobalGiGpu.Requests[Previous].Buffer; // the queue the last frame's trace filled
        BufferInfos[5].offset = 0;
        BufferInfos[5].range = VK_WHOLE_SIZE;
        memset(ImageInfos, 0, sizeof(ImageInfos));
        ImageInfos[0].imageView = GlobalGiGpu.Sdf.View;
        ImageInfos[0].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageInfos[1].imageView = GlobalGiGpu.AlbedoScene.View;
        ImageInfos[1].imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        // the SDF set: the uniform, the SDF and the albedo scene
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.SdfSets[Slot], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &BufferInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.SdfSets[Slot], 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.SdfSets[Slot], 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[1]);
        ++Count;

        // the feed set: the uniform, the two images, the cache and this slot's requests
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &BufferInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[1]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[1]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 14, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[2]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 15, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[3]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[4]);
        ++Count;

        // the relight set: the uniform, the images, the cache and the previous slot's requests
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &BufferInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[1]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[5]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[1]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 10, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[2]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[3]);
        ++Count;

        // the probe update set: the uniform, the SDF, the cache and this slot's requests
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.Sets[Slot], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &BufferInfos[0]);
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
        Vk.UpdateDescriptorSets(GlobalRenderer.Device, Count, Writes, 0, NULL);
}

/* The parity bindings of the per-slot sets: the probe and radiance images at
 * this frame's ping-pong parities (the histories read the last update's
 * pair, the update writes the fresh one) - the only bindings that rotate
 * with the updates, so the only ones the record path rewrites. The per-frame
 * images (the shadow maps, the G-buffer) land in the frame writer below. */
static void GiGpu_WriteParitySets(U32 Slot)
{
        VkWriteDescriptorSet Writes[10];
        VkDescriptorImageInfo ImageInfos[6];
        U32 WriteParity;
        U32 ReadParity;
        U32 Count = 0;

        WriteParity = GlobalGiGpu.UpdateParity; // the pair this frame's update writes
        ReadParity = GlobalGiGpu.GatherParity; // the last update's pair: the histories and the shading gathers
        memset(ImageInfos, 0, sizeof(ImageInfos));
        ImageInfos[0].imageView = GlobalGiGpu.ProbesA[ReadParity].View;
        ImageInfos[0].imageLayout = VK_IMAGE_LAYOUT_GENERAL; // the history reads fetch texels only
        ImageInfos[0].sampler = GlobalGiGpu.PointSampler;
        ImageInfos[1].imageView = GlobalGiGpu.ProbesB[ReadParity].View;
        ImageInfos[1].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageInfos[1].sampler = GlobalGiGpu.PointSampler;
        ImageInfos[2].imageView = GlobalGiGpu.ProbesA[WriteParity].View; // the storage writes of the update pass
        ImageInfos[2].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageInfos[3].imageView = GlobalGiGpu.ProbesB[WriteParity].View;
        ImageInfos[3].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageInfos[4].imageView = GlobalGiGpu.Radiance[WriteParity].View; // the radiance map's storage writes
        ImageInfos[4].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageInfos[5].imageView = GlobalGiGpu.Radiance[ReadParity].View; // the radiance map's history read
        ImageInfos[5].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageInfos[5].sampler = GlobalGiGpu.PointSampler;

        // the feed set: the two probe histories
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.FeedSets[Slot], 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[1]);
        ++Count;

        // the relight set: the two probe histories
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[1]);
        ++Count;

        // the probe update set: the two probe terms (storage and history)
        // and the radiance map (storage and history)
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.Sets[Slot], 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[2]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.Sets[Slot], 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[3]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.Sets[Slot], 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.Sets[Slot], 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[1]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.Sets[Slot], 10, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ImageInfos[4]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.Sets[Slot], 11, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[5]);
        ++Count;
        Vk.UpdateDescriptorSets(GlobalRenderer.Device, Count, Writes, 0, NULL);
}

// The per-frame bindings of the feed and relight sets (the shadow maps, the
// lights, the lists and the G-buffer of the frame's output). The bound
// objects are per-slot / per-output stable in the steady state, so a cached
// handle comparison skips the rewrite until one of them really changes (a
// target recreation hands new views over and the next record rewrites).

static void GiGpu_WriteFrameSets(U32 Slot, const GiGpuFrame* Frame)
{
        VkWriteDescriptorSet Writes[12];
        VkDescriptorBufferInfo BufferInfos[2];
        VkDescriptorImageInfo ImageInfos[7];
        GiGpuFrameHandles Handles;
        U32 Count = 0;

        Handles.SunShadow = Frame->SunShadowView;
        Handles.LocalShadow = Frame->LocalShadowView;
        Handles.Albedo = Frame->AlbedoView;
        Handles.Normal = Frame->NormalView;
        Handles.Depth = Frame->DepthView;
        Handles.Emissive = Frame->EmissiveView;
        Handles.Velocity = Frame->VelocityView;
        Handles.ShadowSampler = Frame->ShadowSampler;
        Handles.LightBuffer = Frame->LightBuffer;
        Handles.ClusterLights = Frame->ClusterLights;
        if (memcmp(&GlobalGiGpu.FrameHandles[Slot], &Handles, sizeof(Handles)) == 0)
        {
                return; // the same objects as the last record: the bindings already point at them
        }
        GlobalGiGpu.FrameHandles[Slot] = Handles;
        memset(BufferInfos, 0, sizeof(BufferInfos));
        BufferInfos[0].buffer = Frame->LightBuffer;
        BufferInfos[0].offset = 0;
        BufferInfos[0].range = VK_WHOLE_SIZE;
        BufferInfos[1].buffer = Frame->ClusterLights;
        BufferInfos[1].offset = 0;
        BufferInfos[1].range = VK_WHOLE_SIZE;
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

        // the relight set: the shadow maps and the lights (the previous
        // slot's requests are a stable binding of the creation-time write)
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[0]);
        ++Count;
        GiGpu_WriteImage(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ImageInfos[1]);
        ++Count;
        GiGpu_WriteBuffer(&Writes[Count], GlobalGiGpu.RelightSets[Slot], 7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &BufferInfos[0]);
        ++Count;
        Vk.UpdateDescriptorSets(GlobalRenderer.Device, Count, Writes, 0, NULL);
}

// The barrier helpers of the world passes

static void GiGpu_FillImageBarrier(VkImageMemoryBarrier2* Barrier, VkImage Image, VkPipelineStageFlags2 SrcStage, VkAccessFlags2 SrcAccess, VkPipelineStageFlags2 DstStage, VkAccessFlags2 DstAccess, VkImageLayout OldLayout, VkImageLayout NewLayout)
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
        Barrier->subresourceRange.levelCount = 1;
        Barrier->subresourceRange.layerCount = 1;
}

static void GiGpu_FillBufferBarrier(VkBufferMemoryBarrier2* Barrier, VkBuffer Buffer, VkAccessFlags2 SrcAccess, VkAccessFlags2 DstAccess)
{
        memset(Barrier, 0, sizeof(*Barrier));
        Barrier->sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        Barrier->srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        Barrier->srcAccessMask = SrcAccess;
        Barrier->dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        Barrier->dstAccessMask = DstAccess;
        Barrier->buffer = Buffer;
        Barrier->size = VK_WHOLE_SIZE;
}

/* One barrier batch: every hand-off of one point in the pass order lands as
 * a single dependency instead of a chain of separate stalls. */
static void GiGpu_Barriers(VkCommandBuffer Command, const VkImageMemoryBarrier2* Images, U32 ImageCount, const VkBufferMemoryBarrier2* Buffers, U32 BufferCount)
{
        VkDependencyInfo Dependency;

        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = ImageCount;
        Dependency.pImageMemoryBarriers = Images;
        Dependency.bufferMemoryBarrierCount = BufferCount;
        Dependency.pBufferMemoryBarriers = Buffers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);
}

static void GiGpu_ImageBarrier(VkCommandBuffer Command, VkImage Image, VkPipelineStageFlags2 SrcStage, VkAccessFlags2 SrcAccess, VkPipelineStageFlags2 DstStage, VkAccessFlags2 DstAccess, VkImageLayout OldLayout, VkImageLayout NewLayout)
{
        VkImageMemoryBarrier2 Barrier;

        GiGpu_FillImageBarrier(&Barrier, Image, SrcStage, SrcAccess, DstStage, DstAccess, OldLayout, NewLayout);
        GiGpu_Barriers(Command, &Barrier, 1, NULL, 0);
}

static void GiGpu_BufferBarrier(VkCommandBuffer Command, VkBuffer Buffer, VkAccessFlags2 SrcAccess, VkAccessFlags2 DstAccess)
{
        VkBufferMemoryBarrier2 Barrier;

        GiGpu_FillBufferBarrier(&Barrier, Buffer, SrcAccess, DstAccess);
        GiGpu_Barriers(Command, NULL, 0, &Barrier, 1);
}

/* The stacked texel footprint of one clear box, the conservative coverage
 * a per-box dispatch needs: the world box's texel range per covered clip
 * level (floor / ceil outward, clamped into the volume), the levels' ranges
 * unioned for an every-level invalidation. The empty slots and the boxes
 * that miss the ladder report false. */
static Bool GiGpu_ClearBoxTexels(const GiGpuUniform* Uniform, U32 Box, I32 MinTexel[3], I32 MaxTexel[3])
{
        F32 BoxLevel = Uniform->Clear[Box][3];
        I32 LevelFirst;
        I32 LevelLast;
        I32 Level;
        Bool Any = false;

        if (BoxLevel <= -1.5f)
        {
                return false; // the empty sentinel: the slot clears nothing
        }
        LevelFirst = BoxLevel > -0.5f ? (I32)(BoxLevel + 0.5f) : 0;
        LevelLast = BoxLevel > -0.5f ? LevelFirst : (I32)GlobalGiGpu.SdfLevels - 1;
        if (LevelFirst < 0 || LevelLast >= (I32)GlobalGiGpu.SdfLevels || LevelFirst > LevelLast)
        {
                return false;
        }
        for (Level = LevelFirst; Level <= LevelLast; ++Level)
        {
                F32 Voxel = Uniform->SdfOrigin[Level][3];
                I32 Lo[3];
                I32 Hi[3];
                Bool Misses = false;
                I32 K;

                for (K = 0; K < 3; ++K)
                {
                        I32 Limit = (I32)GlobalGiGpu.SdfWidth - 1;

                        Lo[K] = (I32)floorf((Uniform->Clear[Box][K] - Uniform->SdfOrigin[Level][K]) / Voxel - 0.5f);
                        Hi[K] = (I32)ceilf((Uniform->ClearMax[Box][K] - Uniform->SdfOrigin[Level][K]) / Voxel - 0.5f);
                        if (Lo[K] < 0)
                        {
                                Lo[K] = 0;
                        }
                        if (Hi[K] > Limit)
                        {
                                Hi[K] = Limit;
                        }
                        if (Lo[K] > Hi[K])
                        {
                                Misses = true; // the box lies outside this clip on an axis
                                break;
                        }
                }
                if (Misses)
                {
                        continue;
                }
                if (!Any)
                {
                        MinTexel[0] = Lo[0];
                        MinTexel[1] = Lo[1];
                        MinTexel[2] = Level * (I32)GlobalGiGpu.SdfWidth + Lo[2];
                        MaxTexel[0] = Hi[0];
                        MaxTexel[1] = Hi[1];
                        MaxTexel[2] = Level * (I32)GlobalGiGpu.SdfWidth + Hi[2];
                        Any = true;
                }
                else
                {
                        I32 ZLo = Level * (I32)GlobalGiGpu.SdfWidth + Lo[2];
                        I32 ZHi = Level * (I32)GlobalGiGpu.SdfWidth + Hi[2];

                        if (Lo[0] < MinTexel[0])
                        {
                                MinTexel[0] = Lo[0];
                        }
                        if (Lo[1] < MinTexel[1])
                        {
                                MinTexel[1] = Lo[1];
                        }
                        if (ZLo < MinTexel[2])
                        {
                                MinTexel[2] = ZLo;
                        }
                        if (Hi[0] > MaxTexel[0])
                        {
                                MaxTexel[0] = Hi[0];
                        }
                        if (Hi[1] > MaxTexel[1])
                        {
                                MaxTexel[1] = Hi[1];
                        }
                        if (ZHi > MaxTexel[2])
                        {
                                MaxTexel[2] = ZHi;
                        }
                }
        }
        return Any;
}

// The world passes

Bool Gi_RecordWorld(VkCommandBuffer Command, const GiGpuFrame* Frame)
{
        VkDescriptorSet BoundSets[2];
        GiGpuUniform* Uniform;
        GiSettings Settings;
        U32 Slot;
        U32 Pass;
        I32 Stride;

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
        GiGpu_WriteParitySets(Slot);
        GiGpu_WriteFrameSets(Slot, Frame);

        // the world SDF and the albedo scene reach their working layout
        // (GENERAL: the storage writes and loads of the world passes); the
        // first use discards and clears (the SDF to the far sentinel, the
        // albedo scene to the unwritten marker). The two hand-offs batch
        // into one dependency: separate barriers would stall once each for
        // nothing between them
        {
                VkImageMemoryBarrier2 Barriers[2];

                if (!GlobalGiGpu.SdfLayoutGeneral)
                {
                        GiGpu_FillImageBarrier(&Barriers[0], GlobalGiGpu.Sdf.Image, 0, 0,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
                }
                else
                {
                        // the previous frame's readers (the relight and the probe
                        // trace) order before this frame's writes
                        GiGpu_FillImageBarrier(&Barriers[0], GlobalGiGpu.Sdf.Image,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                }
                if (!GlobalGiGpu.AlbedoLayoutGeneral)
                {
                        GiGpu_FillImageBarrier(&Barriers[1], GlobalGiGpu.AlbedoScene.Image, 0, 0,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
                }
                else
                {
                        GiGpu_FillImageBarrier(&Barriers[1], GlobalGiGpu.AlbedoScene.Image,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                }
                GiGpu_Barriers(Command, Barriers, 2, NULL, 0);
        }
        BoundSets[0] = Frame->FrameSet;
        BoundSets[1] = GlobalGiGpu.SdfSets[Slot];

        // the first use defines the content: the clear invocations span the
        // whole stacked volumes (the SDF to the far sentinel, the albedo
        // scene to the unwritten marker)
        if (!GlobalGiGpu.SdfLayoutGeneral)
        {
                F32 ModePush[5] = { 2.0f, 0.0f, 0.0f, 0.0f, 0.0f };

                Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.ClearPipeline);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 0, 1, &BoundSets[0], 0, NULL);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 1, 1, &BoundSets[1], 0, NULL);
                Vk.CmdPushConstants(Command, GlobalGiGpu.SdfPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(F32) * 5, ModePush);
                Vk.CmdDispatch(Command, GlobalGiGpu.SdfWidth / GI_GPU_LOCAL, GlobalGiGpu.SdfWidth / GI_GPU_LOCAL,
                        GlobalGiGpu.SdfLevels * GlobalGiGpu.SdfWidth / GI_GPU_LOCAL);
                GlobalGiGpu.SdfLayoutGeneral = true;
                GiGpu_ImageBarrier(Command, GlobalGiGpu.Sdf.Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        }
        if (!GlobalGiGpu.AlbedoLayoutGeneral)
        {
                F32 ModePush[5] = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f };

                Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.ClearPipeline);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 0, 1, &BoundSets[0], 0, NULL);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 1, 1, &BoundSets[1], 0, NULL);
                Vk.CmdPushConstants(Command, GlobalGiGpu.SdfPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(F32) * 5, ModePush);
                Vk.CmdDispatch(Command, GlobalGiGpu.SdfWidth / GI_GPU_LOCAL, GlobalGiGpu.SdfWidth / GI_GPU_LOCAL,
                        GI_ALBEDO_CLIPS_GPU * GlobalGiGpu.SdfWidth / GI_GPU_LOCAL);
                GlobalGiGpu.AlbedoLayoutGeneral = true;
                GiGpu_ImageBarrier(Command, GlobalGiGpu.AlbedoScene.Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        }

        // the box clear of the frame's drained refill and invalidation
        // boxes: the newly exposed slabs of a scrolled clip and the marked
        // boxes reset to the far sentinel before the feed marks anything.
        // One dispatch per box, sized to the box's texel footprint - a
        // full-volume dispatch would wake every level's stack (ten and a
        // half million invocations) for a thin refill slab's sake; the
        // overlapping boxes of an invalidation over refills both write the
        // same sentinel, the benign kind of overlap
        if (Uniform->Clear[0][3] > -1.5f)
        {
                F32 ModePush[5];
                U32 Box;
                Bool AnyDispatch = false;

                Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.ClearPipeline);
                BoundSets[1] = GlobalGiGpu.SdfSets[Slot];
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 0, 1, &BoundSets[0], 0, NULL);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 1, 1, &BoundSets[1], 0, NULL);
                for (Box = 0; Box < GI_SDF_CLEAR_BOXES; ++Box)
                {
                        I32 MinTexel[3];
                        I32 MaxTexel[3];
                        U32 Work[3];
                        U32 K;

                        if (!GiGpu_ClearBoxTexels(Uniform, Box, MinTexel, MaxTexel))
                        {
                                continue; // the empty sentinel or a box that misses the ladder
                        }
                        for (K = 0; K < 3; ++K)
                        {
                                Work[K] = (U32)(MaxTexel[K] - MinTexel[K] + 1 + GI_GPU_LOCAL - 1) / GI_GPU_LOCAL;
                        }
                        ModePush[0] = 0.0f;
                        ModePush[1] = (F32)Box;
                        ModePush[2] = (F32)MinTexel[0];
                        ModePush[3] = (F32)MinTexel[1];
                        ModePush[4] = (F32)MinTexel[2];
                        Vk.CmdPushConstants(Command, GlobalGiGpu.SdfPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(F32) * 5, ModePush);
                        Vk.CmdDispatch(Command, Work[0], Work[1], Work[2]);
                        AnyDispatch = true;
                }
                if (AnyDispatch)
                {
                        GiGpu_ImageBarrier(Command, GlobalGiGpu.Sdf.Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                }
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
        // the probe trace (the SDF, cache and counter reads): six hand-offs,
        // one dependency
        {
                VkImageMemoryBarrier2 Images[2];
                VkBufferMemoryBarrier2 Buffers[4];

                GiGpu_FillImageBarrier(&Images[0], GlobalGiGpu.Sdf.Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                GiGpu_FillImageBarrier(&Images[1], GlobalGiGpu.AlbedoScene.Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                GiGpu_FillBufferBarrier(&Buffers[0], GlobalGiGpu.CacheKeys.Buffer, VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
                GiGpu_FillBufferBarrier(&Buffers[1], GlobalGiGpu.CacheValues.Buffer, VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
                GiGpu_FillBufferBarrier(&Buffers[2], GlobalGiGpu.CacheAges.Buffer, VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
                GiGpu_FillBufferBarrier(&Buffers[3], GlobalGiGpu.Requests[Slot].Buffer, VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
                GiGpu_Barriers(Command, Images, 2, Buffers, 4);
        }
        // the relaxation sweeps of the rotating level: the chamfer
        // propagation grows the lower-bound field outward from the marks, the
        // stride doubling every sweep (the push constant carries it) so the
        // reach grows exponentially with the quality's sweep count - eight
        // sweeps span the whole clip in the frame they run in, where the
        // fixed one voxel stride grew the field by eight texels and left every
        // level under-propagated for most of its rotation
        BoundSets[1] = GlobalGiGpu.SdfSets[Slot];
        Stride = 1;
        for (Pass = 0; Pass < Settings.RelaxPasses; ++Pass)
        {
                F32 RelaxPush[5] = { (F32)Stride, 0.0f, 0.0f, 0.0f, 0.0f };

                Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.RelaxPipeline);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 0, 1, &BoundSets[0], 0, NULL);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, GlobalGiGpu.SdfPipelineLayout, 1, 1, &BoundSets[1], 0, NULL);
                Vk.CmdPushConstants(Command, GlobalGiGpu.SdfPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(F32) * 5, RelaxPush);
                Vk.CmdDispatch(Command, GlobalGiGpu.SdfWidth / GI_GPU_LOCAL, GlobalGiGpu.SdfWidth / GI_GPU_LOCAL,
                        GlobalGiGpu.SdfWidth / GI_GPU_LOCAL);
                GiGpu_ImageBarrier(Command, GlobalGiGpu.Sdf.Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                if (Stride * 2 <= (I32)GlobalGiGpu.SdfWidth / 2)
                {
                        Stride *= 2;
                }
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
        {
                VkBufferMemoryBarrier2 Buffers[3];

                GiGpu_FillBufferBarrier(&Buffers[0], GlobalGiGpu.CacheKeys.Buffer, VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT);
                GiGpu_FillBufferBarrier(&Buffers[1], GlobalGiGpu.CacheValues.Buffer, VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT);
                GiGpu_FillBufferBarrier(&Buffers[2], GlobalGiGpu.CacheAges.Buffer, VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT);
                GiGpu_Barriers(Command, NULL, 0, Buffers, 3);
        }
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
        U32 UpdateLevels;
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

        // the slot's uniform stays as the world pass wrote it earlier in
        // this same command buffer (Gi_RecordWorld runs first by contract
        // and its content is this frame's already); the set bindings stay
        // as it wrote them too: a rewrite here would update sets the command
        // buffer already bound, which invalidates them (no
        // UPDATE_AFTER_BIND)
        Uniform = (GiGpuUniform*)GlobalGiGpu.Uniforms[Slot].Mapped;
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
        {
                VkImageMemoryBarrier2 Barriers[3];

                GiGpu_FillImageBarrier(&Barriers[0], GlobalGiGpu.ProbesA[GlobalGiGpu.UpdateParity].Image,
                        GatherStages, VK_ACCESS_2_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                GiGpu_FillImageBarrier(&Barriers[1], GlobalGiGpu.ProbesB[GlobalGiGpu.UpdateParity].Image,
                        GatherStages, VK_ACCESS_2_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                GiGpu_FillImageBarrier(&Barriers[2], GlobalGiGpu.Radiance[GlobalGiGpu.UpdateParity].Image,
                        GatherStages, VK_ACCESS_2_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                GiGpu_Barriers(Command, Barriers, 3, NULL, 0);
        }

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
                F32 ClearPush[2] = { -1.0f, 0.0f };

                Vk.CmdPushConstants(Command, GlobalGiGpu.PipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(F32) * 2, ClearPush);
                Vk.CmdDispatch(Command, GlobalGiGpu.Width / GI_GPU_LOCAL, GlobalGiGpu.Width / GI_GPU_LOCAL,
                        GlobalGiGpu.LevelCount * GlobalGiGpu.Width / GI_GPU_LOCAL);
                GlobalGiGpu.LayoutGeneral = true;
                {
                        VkImageMemoryBarrier2 Barriers[3];

                        GiGpu_FillImageBarrier(&Barriers[0], GlobalGiGpu.ProbesA[GlobalGiGpu.UpdateParity].Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                        GiGpu_FillImageBarrier(&Barriers[1], GlobalGiGpu.ProbesB[GlobalGiGpu.UpdateParity].Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                        GiGpu_FillImageBarrier(&Barriers[2], GlobalGiGpu.Radiance[GlobalGiGpu.UpdateParity].Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                        GiGpu_Barriers(Command, Barriers, 3, NULL, 0);
                }
        }
        // the quality-scaled level budget (the design's "one level rotating
        // per frame" doubling above three quarters quality): the levels of
        // one update write disjoint slabs of the stacked textures, so the
        // dispatches run back to back - a one level ladder would hand both
        // dispatches the same slab, so the loop stops at the ladder's end. The
        // second level of a doubled update traces half the rays: it is the
        // coarser ladder step whose trilinear smoothing drinks the noise
        // anyway, and the halved budget keeps the doubled update's cost near
        // the single level's
        UpdateLevels = Settings.UpdateLevels < GlobalGiGpu.LevelCount ? Settings.UpdateLevels : GlobalGiGpu.LevelCount;
        for (Level = 0; Level < UpdateLevels; ++Level)
        {
                F32 LevelPush[2] = { (F32)((UpdateLevel + Level) % GlobalGiGpu.LevelCount), Level == 0 ? 1.0f : 0.5f };

                Vk.CmdPushConstants(Command, GlobalGiGpu.PipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(F32) * 2, LevelPush);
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
                VkImageMemoryBarrier2 Images[3];
                VkBufferMemoryBarrier2 Buffers[1];

                GiGpu_FillImageBarrier(&Images[0], GlobalGiGpu.ProbesA[GlobalGiGpu.UpdateParity].Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        NextStages, VK_ACCESS_2_SHADER_READ_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                GiGpu_FillImageBarrier(&Images[1], GlobalGiGpu.ProbesB[GlobalGiGpu.UpdateParity].Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        NextStages, VK_ACCESS_2_SHADER_READ_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                GiGpu_FillImageBarrier(&Images[2], GlobalGiGpu.Radiance[GlobalGiGpu.UpdateParity].Image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                        NextStages, VK_ACCESS_2_SHADER_READ_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                GiGpu_FillBufferBarrier(&Buffers[0], GlobalGiGpu.Requests[Slot].Buffer, VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT);
                GiGpu_Barriers(Command, Images, 3, Buffers, 1);
        }
        GlobalGiGpu.GatherParity = GlobalGiGpu.UpdateParity; // the next frame's gathers read this update's pair
        GlobalGiGpu.UpdateParity ^= 1u;
        return true;
}
