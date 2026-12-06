#pragma once

/*
        RendererInternal.h - internal declarations for the renderer module.
        Include only from the Renderer*.c files; never from engine code.
*/

#include <windows.h>

#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "Renderer.h"
#include "../Containers/Containers.h"
#include "../Utils/Utils.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

// Timestamps written per frame slot: frame start, after the shadow cascades,
// after the G-buffer pass, after light binning, after lighting, after the
// forward alpha pass, the GI batch's start and end (its own pair: the async
// compute batch runs beside the graphics tail, a single span's endpoints
// would straddle two queues), after the TAA resolve, after composition.
#define RENDERER_TIMESTAMP_QUERIES 10

// Bounded surface format enumeration; a surface with more formats than this
// is scanned truncated (the bounded query returns VK_INCOMPLETE).
#define RENDERER_MAX_FORMATS 16

/* The sun shadow map: RENDERER_SHADOW_CASCADES array layers of
 * RENDERER_SHADOW_SIZE square depth, one cascade per layer. */
#define RENDERER_SHADOW_CASCADES 4
#define RENDERER_SHADOW_SIZE 2048

/* The farthest world distance the cascades cover. The fitting splits the
 * camera's frustum range, so a kilometres far plane would fit the first
 * cascade to hundreds of metres and smear every penumbra to nothing; the
 * shadow term fades out over the last tenth instead. */
#define RENDERER_SHADOW_DISTANCE 256.0f

/* The local light shadow pages of PhosphorShadows: one fixed atlas of
 * RENDERER_LOCAL_SHADOW_PAGES square depth layers (a spot's cone page or a
 * point light's octahedral page per layer), refreshed under a bounded
 * per-frame budget the way PhosphorGI rotates its clipmap levels. The page
 * size is square so one viewport serves both page kinds. The pages must not
 * exceed 32: the cluster visibility tier packs one bit per page into the
 * single U32 word each cluster carries. */
#define RENDERER_LOCAL_SHADOW_SIZE 256
#define RENDERER_LOCAL_SHADOW_PAGES 16
#define RENDERER_LOCAL_SHADOW_REFRESH 8

/* The per-frame draw transform buffer's capacity (the M0 motion vectors): a
 * draw past it renders without a previous transform (a zero motion vector,
 * flagged dynamic). Blender kit scenes sit well below it. */
#define RENDERER_MAX_DRAWS 4096

/* Every Vulkan command the module uses, resolved at initialization
 * (instance level via vkGetInstanceProcAddr, device level via
 * vkGetDeviceProcAddr). Call through the Vk global, e.g. Vk.QueueSubmit. */
typedef struct RendererDispatch
{
        // global / instance level
        PFN_vkEnumerateInstanceVersion EnumerateInstanceVersion;
        PFN_vkCreateInstance CreateInstance;
        PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties;
        PFN_vkEnumerateInstanceLayerProperties EnumerateInstanceLayerProperties;
        PFN_vkDestroyInstance DestroyInstance;
        PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices;
        PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties;
        PFN_vkGetPhysicalDeviceFeatures GetPhysicalDeviceFeatures;
        PFN_vkGetPhysicalDeviceFeatures2 GetPhysicalDeviceFeatures2;
        PFN_vkGetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties;
        PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
        PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties;
        PFN_vkCreateDevice CreateDevice;
        PFN_vkCreateDebugUtilsMessengerEXT CreateDebugUtilsMessengerEXT;
        PFN_vkDestroyDebugUtilsMessengerEXT DestroyDebugUtilsMessengerEXT;
        PFN_vkSetDebugUtilsObjectNameEXT SetDebugUtilsObjectNameEXT;
        PFN_vkCreateWin32SurfaceKHR CreateWin32SurfaceKHR;
        PFN_vkDestroySurfaceKHR DestroySurfaceKHR;
        PFN_vkGetPhysicalDeviceWin32PresentationSupportKHR GetPhysicalDeviceWin32PresentationSupportKHR;
        PFN_vkGetPhysicalDeviceSurfaceSupportKHR GetPhysicalDeviceSurfaceSupportKHR;
        PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR GetPhysicalDeviceSurfaceCapabilitiesKHR;
        PFN_vkGetPhysicalDeviceSurfaceFormatsKHR GetPhysicalDeviceSurfaceFormatsKHR;
        PFN_vkGetPhysicalDeviceSurfacePresentModesKHR GetPhysicalDeviceSurfacePresentModesKHR;
        // device level
        PFN_vkDestroyDevice DestroyDevice;
        PFN_vkGetDeviceQueue GetDeviceQueue;
        PFN_vkDeviceWaitIdle DeviceWaitIdle;
        PFN_vkQueueSubmit QueueSubmit;
        PFN_vkQueuePresentKHR QueuePresentKHR;
        PFN_vkAllocateMemory AllocateMemory;
        PFN_vkFreeMemory FreeMemory;
        PFN_vkMapMemory MapMemory;
        PFN_vkUnmapMemory UnmapMemory;
        PFN_vkCreateBuffer CreateBuffer;
        PFN_vkDestroyBuffer DestroyBuffer;
        PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
        PFN_vkBindBufferMemory BindBufferMemory;
        PFN_vkCreateImage CreateImage;
        PFN_vkDestroyImage DestroyImage;
        PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
        PFN_vkBindImageMemory BindImageMemory;
        PFN_vkCreateImageView CreateImageView;
        PFN_vkDestroyImageView DestroyImageView;
        PFN_vkCreateSampler CreateSampler;
        PFN_vkDestroySampler DestroySampler;
        PFN_vkCreateShaderModule CreateShaderModule;
        PFN_vkDestroyShaderModule DestroyShaderModule;
        PFN_vkCreatePipelineLayout CreatePipelineLayout;
        PFN_vkDestroyPipelineLayout DestroyPipelineLayout;
        PFN_vkCreateGraphicsPipelines CreateGraphicsPipelines;
        PFN_vkCreateComputePipelines CreateComputePipelines;
        PFN_vkDestroyPipeline DestroyPipeline;
        PFN_vkCreatePipelineCache CreatePipelineCache;
        PFN_vkDestroyPipelineCache DestroyPipelineCache;
        PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout;
        PFN_vkDestroyDescriptorSetLayout DestroyDescriptorSetLayout;
        PFN_vkCreateDescriptorPool CreateDescriptorPool;
        PFN_vkDestroyDescriptorPool DestroyDescriptorPool;
        PFN_vkAllocateDescriptorSets AllocateDescriptorSets;
        PFN_vkFreeDescriptorSets FreeDescriptorSets;
        PFN_vkUpdateDescriptorSets UpdateDescriptorSets;
        PFN_vkCreateCommandPool CreateCommandPool;
        PFN_vkDestroyCommandPool DestroyCommandPool;
        PFN_vkResetCommandPool ResetCommandPool;
        PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
        PFN_vkFreeCommandBuffers FreeCommandBuffers;
        PFN_vkBeginCommandBuffer BeginCommandBuffer;
        PFN_vkEndCommandBuffer EndCommandBuffer;
        PFN_vkResetCommandBuffer ResetCommandBuffer;
        PFN_vkCreateFence CreateFence;
        PFN_vkDestroyFence DestroyFence;
        PFN_vkWaitForFences WaitForFences;
        PFN_vkResetFences ResetFences;
        PFN_vkCreateSemaphore CreateSemaphore;
        PFN_vkDestroySemaphore DestroySemaphore;
        PFN_vkCreateSwapchainKHR CreateSwapchainKHR;
        PFN_vkDestroySwapchainKHR DestroySwapchainKHR;
        PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR;
        PFN_vkAcquireNextImageKHR AcquireNextImageKHR;
        PFN_vkCmdPipelineBarrier2 CmdPipelineBarrier2;
        PFN_vkCmdBeginRendering CmdBeginRendering;
        PFN_vkCmdEndRendering CmdEndRendering;
        PFN_vkCmdBindPipeline CmdBindPipeline;
        PFN_vkCmdBindDescriptorSets CmdBindDescriptorSets;
        PFN_vkCmdPushConstants CmdPushConstants;
        PFN_vkCmdSetViewport CmdSetViewport;
        PFN_vkCmdSetScissor CmdSetScissor;
        PFN_vkCmdBindVertexBuffers CmdBindVertexBuffers;
        PFN_vkCmdBindIndexBuffer CmdBindIndexBuffer;
        PFN_vkCmdDraw CmdDraw;
        PFN_vkCmdDrawIndexed CmdDrawIndexed;
        PFN_vkCmdDispatch CmdDispatch;
        PFN_vkCmdCopyBuffer CmdCopyBuffer;
        PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage;
        PFN_vkCmdBlitImage CmdBlitImage;
        PFN_vkCreateQueryPool CreateQueryPool;
        PFN_vkDestroyQueryPool DestroyQueryPool;
        PFN_vkCmdResetQueryPool CmdResetQueryPool;
        PFN_vkCmdWriteTimestamp2 CmdWriteTimestamp2;
        PFN_vkGetQueryPoolResults GetQueryPoolResults;
        PFN_vkGetPipelineCacheData GetPipelineCacheData;
} RendererDispatch;

extern RendererDispatch Vk;

// Module state (defined in RendererCore.c, main thread only)

typedef struct RendererDeferredDelete RendererDeferredDelete;

typedef struct RendererState
{
        volatile long Initialized;
        Bool Debug;
        Bool DebugUtils; // the instance enabled VK_EXT_debug_utils
        Bool TimestampsSupported; // the queue family can write timestamps
        U32 TimestampValidBits; // valid bits of one timestamp value
        F32 TimestampPeriod; // nanoseconds per timestamp tick
        MemoryGp* Gp;
        HMODULE Library;
        PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
        VkInstance Instance;
        VkDebugUtilsMessengerEXT DebugMessenger;
        VkPhysicalDevice PhysicalDevice;
        VkDevice Device;
        U32 QueueFamily;
        VkQueue Queue;
        U32 AsyncFamily; // (U32)-1: the adapter exposes no compute-only family, the GI records inline on the graphics queue
        VkQueue AsyncQueue; // the async compute queue of the GI batch (VK_NULL_HANDLE without a family)
        U32 AsyncTimestampValidBits; // 0: the async family cannot write timestamps, the GI batch's span reads 0
        VkSemaphore GiTimeline; // the GI batch's timeline: the batch signals it when the probes are ready, the next frame's head waits it (core Vulkan 1.2)
        VkSemaphore FrameTimeline; // the graphics frame's timeline: the head and the tail signal it, the GI batch waits it (the frame timeline and the GI one are separate because the two queues signal concurrently and a timeline's values must strictly increase in execution order)
        U64 TimelineNext; // the next unissued timeline value (one A, B and G triplet per frame, globally monotonic across outputs)
        U32 SharingFamilies[2]; // the families every buffer and image is created CONCURRENT over (the graphics family alone while there is no async family)
        U32 SharingFamilyCount;
        VkPhysicalDeviceMemoryProperties MemoryProperties;
        VkPipelineCache PipelineCache; // shared by every pipeline creation
        RendererOutput* Outputs; // every live output, for deferred delete progress tracking
        HandlePool* MeshPool; // the live meshes, generational handles (a stale handle resolves to NULL)
        HandlePool* TexturePool; // the live textures, generational handles (same shape as the meshes)
        VkDescriptorSetLayout MaterialSetLayout; // set 1 of every G-buffer pipeline: four combined image samplers, output independent
        ContainerArray* SetPools; // VkDescriptorPool elements: the growable pool chain of the mesh material sets
        VkDescriptorSet DefaultMaterialSet; // the shared set of the untextured meshes (binds the two module defaults), never freed individually
        RendererTextureHandle DefaultWhiteTexture; // 1x1 white, the albedo / metallic-roughness fallback
        RendererTextureHandle DefaultNormalTexture; // 1x1 (128,128,255), the neutral normal map fallback
        ContainerArray* DeferredDeletes; // RendererDeferredDelete* elements, mesh and texture resources waiting for their last frame to retire
        VkFormat AlbedoFormat; // R8G8B8A8_UNORM
        VkFormat NormalFormat; // R16G16B16A16_SFLOAT
        VkFormat EmissiveFormat; // R16G16B16A16_SFLOAT, the HDR emission channel
        VkFormat DepthFormat; // D32_SFLOAT or D24_UNORM_S8_UINT
        VkFormat ShadowFormat; // the sun shadow cascades: D32_SFLOAT, D24_UNORM_S8_UINT or D16_UNORM
        VkCommandPool UploadCommandPool;
        VkCommandBuffer UploadCommand;
        VkFence UploadFence;
        VkDeviceSize UploadStagingSize;
        VkBuffer UploadStagingBuffer;
        VkDeviceMemory UploadStagingMemory;
        void* UploadStagingMapped;
        RendererAdapter Adapter;
} RendererState;

extern RendererState GlobalRenderer;

// GPU-side struct layouts (keep in sync with Shaders/*.comp and *.frag)

typedef struct RendererGpuFrame
{
        F32 View[16];
        F32 Proj[16];
        F32 ViewProj[16];
        F32 InvProj[16];
        F32 ClusterGrid[4]; // x,y,z: grid dims, w: cluster count
        F32 ClusterParams[4]; // x: near, y: far, z: slice scale, w: unused
        F32 ViewPosition[4]; // xyz in world space
        F32 Ambient[4]; // rgb ambient color, w unused
        F32 SunDirection[4]; // xyz view space, w unused
        F32 SunColor[4]; // rgb, w unused
        F32 Params[4]; // x: light count, y: exposure, z: output width, w: output height
        F32 Reproject[16]; // view space to the previous frame's unjittered clip space (the TAA reprojection)
        F32 Jitter[4]; // x,y: current subpixel jitter, z,w: previous (texels; 0 without antialiasing)
        F32 TaaParams[4]; // x: history feedback (0 disables), y: history valid, z,w unused
        F32 ShadowViewProj[RENDERER_SHADOW_CASCADES][16]; // view space to cascade light clip (cascade order)
        F32 ShadowSplit[4]; // view-space far distance of each cascade
        F32 ShadowTexel[4]; // world texel size of each cascade (the normal offset scale)
        F32 ShadowKernel[4]; // PCF kernel radius of each cascade, in texels (the sun penumbra)
        F32 ShadowParams[4]; // x: shadows on, y: normal offset strength, z: the fitted range's end (the fade), w unused
        F32 PrevViewProj[16]; // world space -> the previous frame's unjittered clip space (the G-buffer vertex stage's motion vectors)
} RendererGpuFrame;

typedef struct RendererGpuLight
{
        F32 PositionRadius[4]; // view-space xyz, radius
        F32 ColorIntensity[4]; // rgb, intensity
        F32 SpotDirection[4]; // view-space xyz (normalized), w: cos(outer half angle)
        F32 SpotParams[4]; // x: cos(inner half angle), y: 1 spot / 0 point, z: the local shadow page index (0xFFFFFFFF: unshadowed, the bit pattern of the shaders)
} RendererGpuLight;

/* The local shadow page table of the frame (PhosphorShadows): the std140
 * block the lighting, forward and GI relight passes read through set 0
 * binding 1 of the frame set. Structure of arrays so the GLSL declaration
 * (separate arrays) matches the C layout exactly. */
typedef struct RendererGpuLocalShadows
{
        F32 Params[4]; // x: the pages shade, y: the page count in use, z: the cluster visibility tier (the cheap mode of the quality presets), w unused
        F32 PageWorldToPage[RENDERER_LOCAL_SHADOW_PAGES][16]; // world space -> the page's clip space
        F32 PageParams[RENDERER_LOCAL_SHADOW_PAGES][4]; // x: the page layer, y: the page range, z: the PCF kernel radius (texels), w: the fade-in
        F32 PageParams2[RENDERER_LOCAL_SHADOW_PAGES][4]; // x: the texel angular scale (the normal offset), y: 1 spot / 0 point, z,w unused
} RendererGpuLocalShadows;

/* The CPU-side page assignment state beside the page table (the design
 * document's hysteresis, age and fade-in tracking; the atlas and the table
 * are the GPU side). */
typedef struct RendererLocalPage
{
        U32 LightIndex; // the bound light, 0xFFFFFFFF: the page is free
        U32 RefreshAge; // frames since the page's last refresh (0xFFFFFFFF: never rendered, refreshes immediately)
        U32 AssignAge; // frames since the assignment (the fade-in's clock)
        F32 LightPosition[3]; // the bound light's world position (the point page's push, the moved-light detector)
        F32 LightRange; // the light's range as the page saw it last
        F32 LightDirection[3]; // the spot's world aim as the page saw it last
} RendererLocalPage;

// Per-allocation Vulkan resource wrappers (one dedicated VkDeviceMemory each)

typedef struct RendererBuffer
{
        VkBuffer Buffer;
        VkDeviceMemory Memory;
        void* Mapped; // non-NULL while host visible memory stays mapped
        VkDeviceSize Size;
} RendererBuffer;

typedef struct RendererImage
{
        VkImage Image;
        VkDeviceMemory Memory;
        VkImageView View;
        VkFormat Format;
        U32 Width;
        U32 Height;
        U32 MipLevels; // 1 for every render target; textures carry their full mip chain
} RendererImage;

// One sampled texture: the image (with its mip chain) plus its own sampler.
typedef struct RendererTexture
{
        RendererImage Image;
        VkSampler Sampler;
} RendererTexture;

// Internal types (defined here because the frame and output structs are
// shared across the Renderer*.c files)

typedef struct RendererFrame
{
        VkCommandBuffer Command; // G-buffer, binning, lighting and the TAA resolve: never waits on the acquire
        VkCommandBuffer Command2; // the async path's second graphics batch: lighting, forward and the resolve (idle while the GI records inline)
        VkCommandBuffer CompositionCommand; // swapchain transition and composition: waits on the acquire
        VkCommandBuffer GiCommand; // the async GI batch on the compute queue (VK_NULL_HANDLE while the GI records inline)
        VkFence Fence;
        VkFence GiFence; // the async GI batch's completion (created signaled, waited at BeginFrame beside the frame fence)
        Bool GiSubmitted; // the slot's async GI batch is in flight: its fence is worth waiting on
        VkSemaphore AcquireSemaphore;
        VkDescriptorSet FrameSet; // set 0 of the frame uniform and the local shadow page table
        RendererBuffer FrameUniform; // mapped
        RendererBuffer LightBuffer; // mapped
        RendererBuffer LocalShadowBuffer; // mapped: the page table of the frame (RendererGpuLocalShadows)
        RendererBuffer DrawTransforms; // mapped: the frame's per-draw previous model matrices + dynamic flags (the M0 motion vectors)
        U32 ToneMap; // RendererToneMap* of this frame, pushed to the composition
        Bool TimestampsWritten; // false until the slot's command buffer (which resets and writes its queries) has been submitted at least once
} RendererFrame;

// Cluster light list layout (tile major, so one binning workgroup writes a
// contiguous range): counts at [ClusterIndex], light indices at
// [ClusterCount + ClusterIndex * MaxLightsPerCluster].
typedef struct RendererClusterGrid
{
        U32 GridX;
        U32 GridY;
        U32 GridZ;
        U32 ClusterCount;
        VkDeviceSize LightsSize; // bytes of the cluster light list
        RendererBuffer Lights; // device local, counts and indices rebuilt every frame
        RendererBuffer Visibility; // device local, the PhosphorShadows cluster visibility masks: one U32 per cluster, bit P = page P's term is shadowed at the cluster's box center, rewritten by the binning pass every frame
} RendererClusterGrid;

typedef struct RendererDraw
{
        RendererMeshHandle Mesh; // resolved at record time: a stale handle skips the draw
        F32 Model[16];
        F32 BoundsMin[3]; // world-space AABB of the drawn mesh (the local box through the model transform)
        F32 BoundsMax[3]; // Min > Max on an axis: no bounds, the draw always passes the culling
} RendererDraw;

// One blended draw of the forward pass: the index into the draw list and
// its view-space depth (the sorting key, far to near).
typedef struct RendererForwardDraw
{
        U32 DrawIndex;
        F32 Depth;
} RendererForwardDraw;

typedef struct RendererMesh
{
        RendererBuffer VertexBuffer;
        RendererBuffer IndexBuffer;
        U32 IndexCount;
        F32 BoundsMin[3]; // local-space AABB of the vertices (Min > Max on an axis: unset, the mesh never culls)
        F32 BoundsMax[3];
        F32 BaseColor[3];
        F32 Roughness;
        F32 Metallic;
        F32 Emissive[3]; // emission color (linear, may exceed 1 with the strength)
        F32 EmissiveStrength; // emission strength multiplied into Emissive (black stays black)
        F32 Alpha; // opacity pushed to alpha tested G-buffer and forward blended variants
        F32 NormalScale; // normal map strength pushed to the textured G-buffer variants
        F32 AlphaCutoff; // alpha test threshold pushed to the alpha tested G-buffer variants
        F32 UvTransforms[4][8]; // the KHR_texture_transform uv matrix per texture slot, two vec4s each (the push constant tail)
        RendererTextureHandle BaseColorTexture; // resolved: a real texture or the module default (a stale input handle maps to the default)
        RendererTextureHandle NormalTexture;
        RendererTextureHandle MetallicRoughnessTexture;
        RendererTextureHandle EmissiveTexture; // the emission image (the white default keeps untextured materials exact)
        VkDescriptorSet MaterialSet; // set 1: the four material textures
        VkDescriptorPool MaterialSetPool; // the pool the set was allocated from, freed at the deferred retire
        ShaderFlags Flags; // ShaderFlag* bits of the mesh material
        U32 GBufferVariant; // resolved G-buffer variant, always valid (checked at creation)
        U32 ForwardVariant; // resolved forward variant of a blended mesh, (U32)-1 when the mesh renders deferred only
        U32 ShadowVariant; // resolved shadow cascade variant, (U32)-1 when the mesh never casts a shadow
        U32 LocalShadowVariant; // resolved octahedral point page variant of the same flags, (U32)-1 when the mesh never casts a shadow
} RendererMesh;

struct RendererOutput
{
        UiWindow* Window;
        struct RendererOutput* Next; // live output list, for deferred delete progress tracking
        VkSurfaceKHR Surface;
        VkSwapchainKHR Swapchain;
        VkFormat SwapchainFormat;
        VkFormat PipelineFormat; // swapchain format the pipelines were built for
        U32 Width;
        U32 Height;
        U32 ImageCount;
        U32 ImageIndex;
        U32 SubmissionSerial; // completed EndFrame submits of this output
        U32 CompletedSerial; // submissions known finished on the device (fence waits)
        VkImage SwapchainImages[RENDERER_MAX_SWAPCHAIN_IMAGES];
        VkImageView SwapchainViews[RENDERER_MAX_SWAPCHAIN_IMAGES];
        VkSemaphore RenderSemaphores[RENDERER_MAX_SWAPCHAIN_IMAGES]; // signaled per acquired image, waited on by present
        VkPresentModeKHR PresentMode;
        Bool PresentModeHasVsync;
        RendererImage Albedo;
        RendererImage Normal;
        RendererImage Emissive; // the emission color * strength (HDR): added by the lighting pass after the lights
        RendererImage Velocity; // the M0 motion vector (xy, uv per frame) + the dynamic-pixel flag (z): written by the G-buffer pass, read by the TAA resolve and the GI feed
        RendererImage Depth;
        RendererImage Hdr;
        RendererImage Resolve[2]; // the TAA ping-pong: ResolveIndex is written, the other is the history
        U32 ResolveIndex; // the resolve image of the current frame; flipped at EndFrame
        Bool AntiAliasing; // TAA on: subpixel jitter + history blend (off: the resolve becomes a copy)
        Bool HistoryValid; // a resolved frame exists for the current size (false after a resize)
        F32 PrevViewProj[16]; // the previous frame's unjittered ViewProj (the reprojection base)
        F32 PrevJitter[2]; // the previous frame's jitter, in texels
        VkSampler PointSampler;
        VkSampler LinearSampler;
        VkDescriptorSetLayout FrameSetLayout; // set 0: frame uniform
        VkDescriptorSetLayout ComputeSetLayout; // set 1: g-buffer, lights, clusters, hdr
        VkDescriptorSetLayout ForwardSetLayout; // set 1 of the forward pass: lights and cluster light lists
        VkDescriptorSetLayout TaaSetLayout; // set 1 of the resolve: hdr, history, depth, velocity, resolve
        VkDescriptorSetLayout CompositionSetLayout; // set 0: resolve sampler
        VkDescriptorSetLayout DrawSetLayout; // set 2 of the G-buffer and forward pipelines: the per-draw previous transforms (the motion vectors)
        VkDescriptorPool DescriptorPool;
        VkDescriptorSet ComputeSets[RENDERER_MAX_FRAMES]; // set 1 per frame (lights binding differs)
        VkDescriptorSet ForwardSets[RENDERER_MAX_FRAMES]; // set 1 of the forward pass per frame (lights binding differs)
        VkDescriptorSet DrawSets[RENDERER_MAX_FRAMES]; // set 2 per frame: the per-draw previous transforms
        VkDescriptorSet TaaSets[2]; // parity of the resolve: 0 writes Resolve[0], 1 writes Resolve[1]
        VkDescriptorSet CompositionSets[2]; // parity of the resolve: samples the just-resolved image
        VkPipelineLayout GBufferPipelineLayout;
        VkPipelineLayout LightingPipelineLayout;
        VkPipelineLayout ForwardPipelineLayout;
        VkPipelineLayout TaaPipelineLayout;
        VkPipelineLayout CompositionPipelineLayout;
        VkPipeline GBufferPipelines[SHADER_MAX_VARIANTS]; // one per compiled G-buffer variant
        VkPipeline ForwardPipelines[SHADER_MAX_VARIANTS]; // one per compiled forward variant (the alpha blended materials)
        VkPipeline ShadowPipelines[SHADER_MAX_VARIANTS]; // one per compiled shadow variant (the sun cascades and the spot pages)
        VkPipelineLayout ShadowPipelineLayout; // the material set (set 0) plus the cascade push constants
        RendererImage Shadow; // the cascade array image; View is the whole-array 2D_ARRAY view (sampled by the light passes)
        VkImageView ShadowLayerViews[RENDERER_SHADOW_CASCADES]; // one 2D view per layer (the cascade rendering attachments)
        VkSampler ShadowSampler; // the comparison sampler of the PCF lookup
        VkPipeline LocalShadowPipelines[SHADER_MAX_VARIANTS]; // one per compiled local shadow variant (the octahedral point pages; the spot pages render through the sun's shadow pipelines)
        VkPipelineLayout LocalShadowPipelineLayout; // the material set (set 0) plus the point page's push constants
        RendererImage LocalShadow; // the page atlas array image; View is the whole-array 2D_ARRAY view (sampled by the light passes and the GI relight)
        VkImageView LocalShadowLayerViews[RENDERER_LOCAL_SHADOW_PAGES]; // one 2D view per layer (the page rendering attachments)
        Bool LocalShadowLayoutRead; // the atlas reached SHADER_READ_ONLY once (pages persist across the stagger, the first rendering discards)
        RendererLocalPage LocalPages[RENDERER_LOCAL_SHADOW_PAGES]; // the page assignment state (hysteresis, ages, the bound light's snapshot)
        U32 LocalRefreshList[RENDERER_LOCAL_SHADOW_PAGES]; // the pages the frame's refresh budget covers
        U32 LocalRefreshCount;
        Bool LocalShadows; // the local light pages render and shade (RendererOutputParams.LocalShadows picks the initial state)
        RendererImage GiDummyA; // the neutral GI bindings while the Gi module is off (a 1x1x1 probe grid)
        RendererImage GiDummyB;
        RendererBuffer GiDummyUniform; // zeroed: Params.x = 0 keeps the gathers off
        Bool Shadows; // the sun cascades render and shade (RendererOutputParams.Shadows picks the initial state)
        VkPipeline BinningPipeline;
        VkPipeline LightingPipeline;
        VkPipeline TaaPipeline;
        VkPipeline CompositionPipeline;
        VkCommandPool CommandPool;
        VkCommandPool GiCommandPool; // the async GI batch's pool (the compute family; unused while the GI records inline)
        U32 FrameSlotCount; // frames in flight
        U32 FrameIndex;
        RendererFrame Frames[RENDERER_MAX_FRAMES];
        VkQueryPool TimestampPool; // RENDERER_TIMESTAMP_QUERIES per frame slot
        RendererClusterGrid Cluster;
        ContainerArray* Draws; // RendererDraw elements, cleared every frame
        ContainerArray* PrevDraws; // the previous frame's draws (the motion-vector pairing at record time)
        ContainerArray* ForwardDraws; // RendererForwardDraw elements, the sorted blended draws of the frame
        U64 PrevGiValue; // the timeline value the previous frame's async GI batch signaled (0: it ran none)
        U64 PrevBValue; // the timeline value the previous frame's graphics tail signaled
        Bool FrameGiRecorded; // this frame's GI batch recorded (the async submit and the timeline waits key off it)
        Bool FrameBegun;
        Bool Recreate; // swapchain out of date or suboptimal, rebuild at next begin
        Bool FrameValid; // BeginFrame succeeded, EndFrame may record
        RendererStats Stats;
        F64 LastFrameStart;
};

// RendererCore.c

/* Load vulkan-1.dll and fill Vk with the global and instance level commands.
 * Returns false when the library or a command cannot be resolved. */
Bool RendererDispatch_Bootstrap();

/* Fill Vk with the physical and logical device level commands after the
 * instance and the device exist. */
Bool RendererDispatch_LoadInstance();
Bool RendererDispatch_LoadDevice();

/* Find a memory type of the physical device for TypeBits that includes the
 * required properties; (U32)-1 when none matches. */
U32 RendererCore_FindMemoryType(U32 TypeBits, VkMemoryPropertyFlags Properties);

/* Create a shader module from an embedded SPIR-V binary of the shaders
 * module; VK_NULL_HANDLE on failure. */
VkShaderModule RendererCore_CreateShaderModule(const ShaderBinary* Binary);

/* Attach a debug name to a Vulkan object (a no-op without the debug utils
 * extension, so callers do not need to check). */
void RendererCore_NameObject(VkObjectType Type, U64 Handle, const C8* Name);

/* Aspect mask a depth image barrier needs: depth only for D32, depth and
 * stencil for the D24S8 fallback (VUID-VkImageMemoryBarrier2-aspectMask). */
VkImageAspectFlags RendererCore_DepthBarrierAspect();

/* Bounded fence wait: a lost device can leave a fence unsignaled forever, so
 * on a timeout the device idle call surfaces VK_ERROR_DEVICE_LOST and the
 * wait fails instead of hanging the process. */
Bool RendererCore_WaitFenceBounded(VkFence Fence);

/* Keep the fence invariant after a reset without a real submit: an empty
 * command buffer signals the fence, so the next wait does not time out.
 * Consume optionally retires a pending acquire semaphore (record / submit
 * failures) whose signal must not be left dangling. Returns false when even
 * the repair submit failed (the device is lost; the fence stays unsignaled). */
Bool RendererCore_SignalFenceBounded(VkFence Fence, VkSemaphore Consume);

// RendererMemory.c

/* Create a buffer with one dedicated allocation. Mapped stays NULL unless the
 * memory is host visible (then it is mapped for the object's lifetime).
 * Returns false on a Vulkan failure. */
Bool RendererMemory_CreateBuffer(RendererBuffer* Out, VkDeviceSize Size, VkBufferUsageFlags Usage, VkMemoryPropertyFlags Properties);

void RendererMemory_DestroyBuffer(RendererBuffer* Buffer);

/* Create a 2D image with one dedicated allocation and its view, with the
 * initial layout left undefined (barriers handle the transitions). Returns
 * false on a Vulkan failure. */
Bool RendererMemory_CreateImage(RendererImage* Out, U32 Width, U32 Height, VkFormat Format, VkImageUsageFlags Usage, VkImageAspectFlags Aspect);

/* The mip chain variant: the view covers all MipLevels (the render target
 * path stays at one level through RendererMemory_CreateImage above). */
Bool RendererMemory_CreateImageMips(RendererImage* Out, U32 Width, U32 Height, U32 MipLevels, VkFormat Format, VkImageUsageFlags Usage, VkImageAspectFlags Aspect);

/* Create a 2D array image (ArrayLayers > 1) with a whole-array 2D_ARRAY
 * view; create per-layer views yourself when a pass renders into single
 * layers (the shadow cascades). */
Bool RendererMemory_CreateImageArray(RendererImage* Out, U32 Width, U32 Height, U32 ArrayLayers, VkFormat Format, VkImageUsageFlags Usage, VkImageAspectFlags Aspect);

/* Create a 3D image (Depth slices) with one whole-volume 3D view (the GI
 * probe grids: the levels stack along the depth axis). */
Bool RendererMemory_CreateImage3D(RendererImage* Out, U32 Width, U32 Height, U32 Depth, VkFormat Format, VkImageUsageFlags Usage, VkImageAspectFlags Aspect);

void RendererMemory_DestroyImage(RendererImage* Image);

/* Synchronous device upload: copy Src into Dst at DstOffset through the
 * module staging buffer (tiled in chunks, each submitted and waited on).
 * Returns false when Dst is not device local (or an upload failed). */
Bool RendererMemory_Upload(const RendererBuffer* Dst, VkDeviceSize DstOffset, const void* Src, ISize Size);

/* One upload region of RendererMemory_UploadRegions. */
typedef struct RendererUploadRegion
{
        const RendererBuffer* Dst;
        VkDeviceSize Offset;
        const void* Src;
        ISize Size;
} RendererUploadRegion;

/* Same as RendererMemory_Upload for several regions (the vertex and index
 * data of one mesh share a single submit-and-wait cycle while they fit into
 * the staging buffer). Returns false on a bad input or a failed upload. */
Bool RendererMemory_UploadRegions(const RendererUploadRegion* Regions, U32 Count);

/* Synchronously move an image's whole subresource from the undefined layout
 * into its working layout (one submit-and-wait on the upload queue; the
 * content is discarded - the call only establishes the layout, for images a
 * frame reads before any pass of that frame writes them, like the GI probe
 * textures the lighting pass gathers ahead of the update pass). Returns
 * false on a bad input or a Vulkan failure. */
Bool RendererMemory_TransitionImage(const RendererImage* Image, VkImageLayout NewLayout);

/* Defer the destruction of a mesh's buffers (and its material descriptor
 * set) until every submission that was in flight at the call can no longer
 * reference it; retires at the frame flush points instead of stalling the
 * device. The mesh object lives in the module pool and is released by the
 * caller. Set may be VK_NULL_HANDLE with its pool when the mesh never got
 * one. */
void RendererMemory_DeferMesh(RendererMesh* Mesh, VkDescriptorSet Set, VkDescriptorPool SetPool);

/* Same retirement for a texture's image and sampler. */
void RendererMemory_DeferTexture(RendererTexture* Texture);

/* Retire the deferred deletions whose frames finished on the device. */
void RendererMemory_FlushDeferred();

/* Retire every deferred deletion unconditionally (the caller guarantees the
 * device is idle: shutdown and output destruction paths). */
void RendererMemory_FlushAllDeferred();

// RendererSwapchain.c (also owns the render targets and the resize path)

/* Create the surface on the window. Returns false on failure. */
Bool RendererSwapchain_CreateSurface(RendererOutput* Output);

/* Query the surface formats and pick the swapchain format into
 * Output->SwapchainFormat. Returns false on failure. */
Bool RendererSwapchain_ChooseSurfaceFormat(RendererOutput* Output);

/* (Re)create the swapchain, the render targets and the cluster storage for
 * the current window size and rewrite the size-dependent descriptor
 * bindings. OldSwapchain (the retired handle of the previous one, NULL at
 * first creation) is passed to vkCreateSwapchainKHR so the driver can reuse
 * its memory. The size-dependent fields of Output must be empty (the caller
 * snapshots and retires the previous objects itself). Returns false on
 * failure with the half-created objects destroyed. */
Bool RendererSwapchain_CreateTargets(RendererOutput* Output, VkSwapchainKHR OldSwapchain);
Bool RendererSwapchain_CreateShadowMap(RendererOutput* Output);
void RendererSwapchain_DestroyShadowMap(RendererOutput* Output);
/* The local light page atlas of PhosphorShadows: RENDERER_LOCAL_SHADOW_PAGES
 * square depth layers in one array image, one 2D view per layer for the page
 * rendering, the whole-array view for the shading's comparison samples.
 * Size independent, so it lives once per output beside the sun shadow map
 * (the pages rewrite through the refresh pass, nothing is recreated). */
Bool RendererSwapchain_CreateLocalShadowMap(RendererOutput* Output);
void RendererSwapchain_DestroyLocalShadowMap(RendererOutput* Output);

/* Destroy swapchain and targets (keeps surface, pipelines, layouts and
 * pools alive; the caller guarantees the device is idle). */
void RendererSwapchain_DestroyTargets(RendererOutput* Output);

void RendererSwapchain_DestroySurface(RendererOutput* Output);

// RendererPipeline.c

/* Create the module-level material set layout and the material set pool
 * chain (shared by every output; combined image samplers only, so nothing
 * depends on the swapchain format). Returns false on failure. */
Bool RendererPipeline_CreateModuleObjects();

/* Destroy them (the device must be idle). */
void RendererPipeline_DestroyModuleObjects();

/* Allocate one material descriptor set from the pool chain and bind the
 * four textures (they must be resolved, non-NULL texture objects). Returns
 * false when no set can be allocated; OutPool receives the owning pool so
 * the retire path can free the set back into it. */
Bool RendererPipeline_AllocateMaterialSet(VkDescriptorSet* OutSet, VkDescriptorPool* OutPool, const RendererTexture* Albedo, const RendererTexture* Normal, const RendererTexture* MetallicRoughness, const RendererTexture* Emissive);

/* Create the size-independent objects (samplers, set layouts, descriptor
 * pool and sets, pipeline layouts and the pipelines, one G-buffer pipeline
 * per compiled shader variant) for Output->SwapchainFormat. Returns false
 * on failure; every half-created object is destroyed. */
Bool RendererPipeline_CreateStaticObjects(RendererOutput* Output);

void RendererPipeline_DestroyStaticObjects(RendererOutput* Output);

/* Rewrite the descriptor bindings that reference the current render
 * targets and cluster storage (the frame sets and layouts stay). */
void RendererPipeline_UpdateDescriptors(RendererOutput* Output);

/* Rebuild the composition pipeline for a new swapchain format (the old one
 * is destroyed only after the new pipeline exists). Returns false on
 * failure; the previous pipeline stays valid then. */
Bool RendererPipeline_RecreateCompositionPipeline(RendererOutput* Output, VkFormat ColorFormat);

// RendererCluster.c

/* Allocate the cluster light list for the current output size (the cluster
 * bounding boxes are derived in the binning shader, nothing to fill here).
 * Returns false on failure. */
Bool RendererCluster_Create(RendererOutput* Output);

void RendererCluster_Destroy(RendererOutput* Output);

// RendererFrame.c

/* Record the G-buffer pass, the light binning, the lighting and the TAA
 * resolve into the frame's command buffer. Returns false when recording
 * fails (the frame is not submitted then). */
Bool RendererFrame_Record(RendererOutput* Output);

/* Record the swapchain transition and the composition into the frame's
 * composition command buffer. Returns false when recording fails. */
Bool RendererFrame_RecordComposition(RendererOutput* Output);

/* Submit the recorded frame (two batches: the main pass runs without the
 * acquire wait, the composition waits on it) and present the image. */
Bool RendererFrame_Submit(RendererOutput* Output);
