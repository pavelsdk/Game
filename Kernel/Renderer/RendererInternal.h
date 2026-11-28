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
#include "../Shaders/Shaders.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

// One chunk of the material descriptor pool chain (RendererTexture.c owns it);
// the material texture struct itself completes after RendererImage below.
typedef struct RendererDescriptorPool RendererDescriptorPool;

// Small helpers

#define RENDERER_UNUSED(X) ((void)(X))
#define RENDERER_ARRAY_COUNT(A) (sizeof(A) / sizeof((A)[0]))

// Resolution of the single sun shadow cascade (square, depth only).
#define RENDERER_SHADOW_SIZE 2048
// Half extent of the shadow box around the camera target, and how far up the
// sun direction the shadow eye sits (world units).
#define RENDERER_SHADOW_EXTENT 40.0f
#define RENDERER_SHADOW_DISTANCE 80.0f

/* Push constant layout shared by the G-buffer and shadow pipelines (keep in
 * sync with GBuffer.vert / GBuffer.frag / Shadow.frag): the vertex block is
 * the model matrix (16 floats) plus the packed 3x3 normal matrix (9 floats,
 * std430 float array, no padding), the fragment block at offset 100 holds
 * the material params (rgb base color, roughness, metallic, alpha cutoff).
 * 124 bytes total, inside the 128 byte minimum of maxPushConstantsSize that
 * Renderer_Initialize checks. */
#define RENDERER_PUSH_VERTEX_FLOATS 25
#define RENDERER_PUSH_FRAGMENT_FLOATS 6

// Timestamps written per frame slot: frame start, after the G-buffer pass,
// after light binning, after lighting, composition start (written at the
// color attachment stage, so it fires after the acquire semaphore wait) and
// composition end. The two composition queries form an in-batch pair: the
// swapchain acquire stall between the batches lands in none of the pass
// times, and the acquire wait is reported on its own (LastCpuAcquireWaitMs).
#define RENDERER_TIMESTAMP_QUERIES 6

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
        PFN_vkCmdClearColorImage CmdClearColorImage;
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
        VkPhysicalDeviceMemoryProperties MemoryProperties;
        VkPipelineCache PipelineCache; // shared by every pipeline creation
        RendererOutput* Outputs; // every live output, for deferred delete progress tracking
        RendererDeferredDelete* DeferredDeletes; // mesh buffers waiting for their last frame to retire
        VkFormat AlbedoFormat; // R8G8B8A8_SRGB (the sampler decodes to linear, metallic stays linear in a)
        VkFormat NormalFormat; // R8G8B8A8_UNORM (octahedral normal, roughness, metallic)
        VkFormat HdrFormat; // R16G16B16A16_SFLOAT (the lighting storage image)
        VkFormat DepthFormat; // D32_SFLOAT or D24_UNORM_S8_UINT
        VkCommandPool UploadCommandPool;
        VkCommandBuffer UploadCommand;
        VkFence UploadFence;
        VkDeviceSize UploadStagingSize;
        VkBuffer UploadStagingBuffer;
        VkDeviceMemory UploadStagingMemory;
        void* UploadStagingMapped;
        Bool UploadPending; // an upload batch was submitted without a wait (mesh and texture uploads share it)
        VkSampler TextureSampler; // shared sampler of the material textures (repeat, linear, mipmapped, anisotropic when supported)
        VkDescriptorSetLayout MaterialSetLayout; // set 1 of the G-buffer and shadow pipelines: the three material textures
        RendererDescriptorPool* MaterialPools; // descriptor pool chain of the material sets
        RendererTexture* WhiteTexture; // 1x1 module default: neutral albedo and roughness/metallic
        RendererTexture* FlatNormalTexture; // 1x1 module default: the tangent space +Z normal
        Bool SamplerAnisotropy; // the device enables the feature, the shared sampler filters with it
        F32 MaxAnisotropy; // adapter limit, clamped into the shared sampler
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
        F32 InvView[16]; // view to world, the lighting pass reconstructs world positions
        F32 ClusterGrid[4]; // x,y,z: grid dims, w: cluster count
        F32 ClusterParams[4]; // x: near, y: far, z: slice scale, w: unused
        F32 ViewPosition[4]; // xyz in world space
        F32 Ambient[4]; // rgb ambient color, w unused
        F32 SunDirection[4]; // xyz view space, w unused
        F32 SunColor[4]; // rgb, w unused
        F32 Params[4]; // x: light count, y: exposure, z: output width, w: output height
        F32 SunViewProj[16]; // world to the sun shadow clip volume
} RendererGpuFrame;

typedef struct RendererGpuLight
{
        F32 PositionRadius[4]; // view-space xyz, radius
        F32 ColorIntensity[4]; // rgb, intensity
} RendererGpuLight;

// Per-allocation Vulkan resource wrappers. Pool != NULL marks a buffer
// suballocated from a shared device memory block (RendererMemory.c): its
// Memory is owned by the pool and DestroyBuffer returns the range instead
// of freeing it.

typedef struct RendererBuffer
{
        VkBuffer Buffer;
        VkDeviceMemory Memory; // dedicated allocations only, NULL when pooled
        void* Mapped; // non-NULL while host visible memory stays mapped
        VkDeviceSize Size;
        struct RendererMemoryPoolBlock* Pool; // the owning block, NULL = dedicated
        VkDeviceSize PoolOffset; // offset inside the pool memory
        VkDeviceSize PoolSize; // reserved size inside the pool (the buffer's memory requirement)
} RendererBuffer;

typedef struct RendererImage
{
        VkImage Image;
        VkDeviceMemory Memory;
        VkImageView View;
        VkFormat Format;
        U32 Width;
        U32 Height;
        U32 Levels; // mip levels (render targets carry one, textures the full chain)
} RendererImage;

// One sampled RGBA8 texture (see RendererTexture_Create; publicly opaque in
// Renderer.h): the material sets of textured meshes bind its view.
struct RendererTexture
{
        RendererImage Image;
        U32 Levels;
        U32 Width;
        U32 Height;
};

// Internal types (defined here because the frame and output structs are
// shared across the Renderer*.c files)

typedef struct RendererFrame
{
        VkCommandBuffer Command; // G-buffer, binning and lighting: never waits on the acquire
        VkCommandBuffer CompositionCommand; // swapchain transition and composition: waits on the acquire
        VkFence Fence;
        VkSemaphore AcquireSemaphore;
        VkDescriptorSet FrameSet; // set 0 of the frame uniform
        RendererBuffer FrameUniform; // mapped
        RendererBuffer LightBuffer; // mapped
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
} RendererClusterGrid;

typedef struct RendererDraw
{
        const RendererMesh* Mesh;
        F32 Model[16];
} RendererDraw;

// One UI overlay batch of the current frame: a texture, a clip rect and a
// vertex/index range of the frame staging. Calls of RendererOutput_DrawUiQuads
// with the same texture and clip merge into the last batch.
typedef struct RendererUiBatch
{
        RendererTexture* Texture; // NULL renders through the module white default
        RendererUiRect Clip;
        U32 VertexOffset; // into the frame staging arrays
        U32 VertexCount;
        U32 IndexOffset;
        U32 IndexCount;
} RendererUiBatch;

// UI overlay batches per frame; each RendererOutput_DrawUiQuads call with a
// new texture or clip consumes one. The overlay pass writes one descriptor
// set per batch per frame slot, so this also bounds that pool. The editor
// flush groups its quads by texture and clip, so a normal frame stays far
// below this; the headroom covers popups plus several scroll regions.
#define RENDERER_UI_MAX_BATCHES 128

// Initial capacity (vertices, indices) of the per-frame-slot UI staging
// buffers; they grow by doubling at record time, where the slot fence has
// already been waited on and the old buffers are provably idle.
#define RENDERER_UI_INITIAL_VERTICES 4096
#define RENDERER_UI_INITIAL_INDICES 8192

struct RendererMesh
{
        RendererBuffer VertexBuffer;
        RendererBuffer IndexBuffer;
        U32 IndexCount;
        F32 BaseColor[3];
        F32 Roughness;
        F32 Metallic;
        F32 Alpha; // alpha cutoff pushed to the alpha tested G-buffer variants
        ShaderFlags Flags; // ShaderFlag* bits of the mesh material
        U32 GBufferVariant; // resolved G-buffer variant, always valid (checked at creation)
        U32 ShadowVariant; // resolved shadow variant of the same flags
        VkDescriptorSet MaterialSet; // set 1 of the G-buffer and shadow passes, VK_NULL_HANDLE when untextured
        RendererDescriptorPool* MaterialPool; // the owning pool of MaterialSet, NULL when untextured
        F32 Min[3]; // object space bounds of the vertices (the frustum cull
        F32 Max[3]; // transforms them with the draw's model matrix)
};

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
        RendererImage Depth;
        RendererImage Hdr;
        Bool TargetsUsed; // false until the first recorded frame: the barriers of the first pass use UNDEFINED, the later ones the true previous layouts
        RendererImage Shadow; // single cascade sun shadow depth map
        VkSampler ShadowSampler; // comparison sampler of the shadow map
        VkPipeline ShadowPipelines[SHADER_MAX_VARIANTS]; // depth-only pass, one per compiled shadow variant (textured cutouts)
        VkSampler PointSampler;
        VkSampler LinearSampler;
        VkDescriptorSetLayout FrameSetLayout; // set 0: frame uniform
        VkDescriptorSetLayout ComputeSetLayout; // set 1: g-buffer, lights, clusters, hdr
        VkDescriptorSetLayout CompositionSetLayout; // set 0: hdr sampler
        VkDescriptorPool DescriptorPool;
        VkDescriptorSet ComputeSets[RENDERER_MAX_FRAMES]; // set 1 per frame (lights binding differs)
        VkDescriptorSet CompositionSet;
        VkPipelineLayout GBufferPipelineLayout;
        VkPipelineLayout LightingPipelineLayout;
        VkPipelineLayout CompositionPipelineLayout;
        VkPipeline GBufferPipelines[SHADER_MAX_VARIANTS]; // one per compiled G-buffer variant
        VkPipeline BinningPipeline;
        VkPipeline LightingPipeline;
        VkPipeline CompositionPipeline;
        VkCommandPool CommandPool;
        U32 FrameSlotCount; // frames in flight
        U32 FrameIndex;
        RendererFrame Frames[RENDERER_MAX_FRAMES];
        VkQueryPool TimestampPool; // RENDERER_TIMESTAMP_QUERIES per frame slot
        RendererClusterGrid Cluster;
        RendererDraw* Draws;
        U32 DrawCount;
        U32 DrawCapacity;
        RendererUiBatch* UiBatches; // growable batch table of the current frame
        U32 UiBatchCount;
        U32 UiBatchCapacity;
        RendererUiVertex* UiVertices; // growable host staging of the current frame
        U32 UiVertexCount;
        U32 UiVertexCapacity;
        U32* UiIndices;
        U32 UiIndexCount;
        U32 UiIndexCapacity;
        RendererBuffer UiVertexBuffers[RENDERER_MAX_FRAMES]; // per frame slot, host visible and mapped
        RendererBuffer UiIndexBuffers[RENDERER_MAX_FRAMES];
        U32 UiVertexCapacityOnDevice[RENDERER_MAX_FRAMES]; // vertices the slot buffers hold
        U32 UiIndexCapacityOnDevice[RENDERER_MAX_FRAMES];
        VkPipeline UiPipeline; // screen-space overlay, rebuilt with the composition on a format change
        VkPipelineLayout UiPipelineLayout;
        VkDescriptorSetLayout UiSetLayout; // set 0 of the overlay: the batch texture
        VkDescriptorPool UiDescriptorPool; // one set per (frame slot, batch)
        VkDescriptorSet UiSets[RENDERER_MAX_FRAMES][RENDERER_UI_MAX_BATCHES];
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

// Column-major math (right-handed view, Vulkan NDC: y down, depth 0..1).
// Matrices are 16 floats: m[Column * 4 + Row]; translation in m[12..14].

void RendererMathIdentity(F32 Out[16]);
void RendererMathMultiply(F32 Out[16], const F32 A[16], const F32 B[16]);
void RendererMathLookAt(F32 Out[16], const F32 Eye[3], const F32 Target[3], const F32 Up[3]);
void RendererMathPerspective(F32 Out[16], F32 FovYRadians, F32 Aspect, F32 NearZ, F32 FarZ);
/* Vulkan orthographic projection (y down, depth 0..1, right handed view)
* for the sun shadow volume. */
void RendererMathOrtho(F32 Out[16], F32 Left, F32 Right, F32 Bottom, F32 Top, F32 NearZ, F32 FarZ);
Bool RendererMathInverse(F32 Out[16], const F32 M[16]);
void RendererMathTransformPoint(const F32 M[16], const F32 Point[3], F32 Out[3]);
/* Inverse transpose of the 3x3 part of Model as three column vectors
* (Out[0..2], Out[3..5], Out[6..8]): the normal matrix pushed per draw. A
* singular matrix (zero scale) yields the identity, the old shader fallback. */
void RendererMathNormalMatrix(F32 Out[9], const F32 Model[16]);

// RendererMemory.c

/* Create a buffer. Device-local buffers up to RENDERER_POOL_LARGE_BYTES
 * are suballocated from the shared device memory pools (one
 * vkAllocateMemory per block instead of per buffer, dodging the 4096
 * allocation driver limit); everything else keeps a dedicated allocation.
 * Mapped stays NULL unless the memory is host visible. Returns false on a
 * Vulkan failure. */
Bool RendererMemory_CreateBuffer(RendererBuffer* Out, VkDeviceSize Size, VkBufferUsageFlags Usage, VkMemoryPropertyFlags Properties);

void RendererMemory_DestroyBuffer(RendererBuffer* Buffer);

/* Create a 2D image with one dedicated allocation, its view and the given
 * initial layout left undefined (barriers handle the transitions); Levels
 * allocates a mip chain (render targets pass 1, texture uploads fill the
 * chain with device blits). Returns false on a Vulkan failure. */
Bool RendererMemory_CreateImage(RendererImage* Out, U32 Width, U32 Height, U32 Levels, VkFormat Format, VkImageUsageFlags Usage, VkImageAspectFlags Aspect);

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

/* Defer the destruction of a mesh (its buffers, its allocation and its
 * material descriptor set) until every submission that was in flight at the
 * call can no longer reference it; retires at the frame flush points instead
 * of stalling the device. */
void RendererMemory_DeferMesh(RendererMesh* Mesh);

/* Same deferred retirement for a texture (its image, view and allocation);
 * textures must outlive the meshes that sample them. */
void RendererMemory_DeferTexture(RendererTexture* Texture);

/* Same deferred retirement for an arbitrary buffer whose last use is the
 * submission Serial of Output (a streaming upload staging buffer recorded
 * into Output's frame); retires at the frame flush points like the others. */
void RendererMemory_DeferBuffer(const RendererBuffer* Buffer, RendererOutput* Output, U32 Serial);

/* Retire the deferred deletions whose frames finished on the device. */
void RendererMemory_FlushDeferred();

/* Retire every deferred deletion unconditionally (the caller guarantees the
 * device is idle: shutdown and output destruction paths). */
void RendererMemory_FlushAllDeferred();

/* Keep the upload fence invariant after a failed submit: an empty command
 * buffer signals the fence (the frame path has RendererFrame_SignalFence
 * for exactly this), so the next upload does not wait 5 s and fail. */
Bool RendererMemory_SignalUploadFence();

/* Wait for an upload batch that was submitted without a wait (see
 * RendererMemory_UploadRegions). Returns false when the fence wait fails. */
Bool RendererMemory_WaitPendingUpload();

/* Free every device memory pool block (the caller guarantees the device is
 * idle and every pooled buffer destroyed: shutdown paths). */
void RendererMemory_DestroyPools();

// RendererTexture.c

/* Create the shared material texture sampler, the material set layout and
 * the 1x1 default textures (called by Renderer_Initialize once the upload
 * scratch exists). Returns false on a Vulkan failure. */
Bool RendererTexture_CreateModuleObjects();

/* Destroy them plus the material descriptor pool chain (called by
 * Renderer_Shutdown once every deferred deletion retired). */
void RendererTexture_DestroyModuleObjects();

/* Allocate one material descriptor set from the module pool chain, bind the
 * three material textures (the module defaults fill NULL slots) and return
 * it with its owning pool. Returns false before initialization or when the
 * set or a new pool cannot be allocated. */
Bool RendererTexture_CreateMaterialSet(const RendererTexture* BaseColor, const RendererTexture* Normal, const RendererTexture* RoughnessMetallic, VkDescriptorSet* OutSet, RendererDescriptorPool** OutPool);

/* Free one material set back into its pool (the caller guarantees no frame
 * still references it, same contract as the deferred mesh retirement). */
void RendererTexture_FreeMaterialSet(RendererDescriptorPool* Pool, VkDescriptorSet Set);

/* Create a full mip chain image of the given size whose every level holds
 * the neutral clear color (the streaming placeholder: sampled like any
 * texture until the real pixels arrive). Returns NULL before initialization
 * or on a Vulkan failure. */
RendererTexture* RendererTexture_CreatePlaceholder(U32 Width, U32 Height, Bool Srgb, const F32 ClearColor[4]);

/* Record the level 0 replace and the mip chain regeneration of a streaming
 * texture into Command (a frame command buffer, not the module scratch):
 * the pixels are staged through a host visible buffer that retires with the
 * frame's submission (RendererMemory_DeferBuffer), and the barriers order
 * against the frames still in flight that sample the image. Pixels is
 * Width * Height * 4 bytes and stays valid until the call returns. Returns
 * false when the staging buffer cannot be created (the texture then keeps
 * its previous contents). */
Bool RendererTexture_RecordReplace(RendererTexture* Texture, const void* Pixels, VkCommandBuffer Command, RendererOutput* Output);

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

/* Destroy swapchain and targets (keeps surface, pipelines, layouts and
 * pools alive; the caller guarantees the device is idle). */
void RendererSwapchain_DestroyTargets(RendererOutput* Output);

void RendererSwapchain_DestroySurface(RendererOutput* Output);

// RendererPipeline.c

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

/* Create the UI overlay pipeline (screen-space quads, alpha blending, no
 * depth) for ColorFormat into Out. Used by the static objects creation and
 * the format-change recreate path next to the composition pipeline. */
Bool RendererPipeline_CreateUiPipeline(RendererOutput* Output, VkFormat ColorFormat, VkPipeline* Out);

/* Rebuild the UI overlay pipeline for a new swapchain format, the overlay
 * sibling of RendererPipeline_RecreateCompositionPipeline. Returns false
 * on failure; the previous pipeline stays valid then. */
Bool RendererPipeline_RecreateUiPipeline(RendererOutput* Output, VkFormat ColorFormat);

/* Destroy the UI overlay objects of an output (the per-slot staging buffers
 * and the host staging arrays; the descriptor pool and layouts belong to the
 * static objects). Called by RendererOutput_Destroy. */
void RendererPipeline_DestroyUiObjects(RendererOutput* Output);

// RendererCluster.c

/* Allocate the cluster light list for the current output size (the cluster
 * bounding boxes are derived in the binning shader, nothing to fill here).
 * Returns false on failure. */
Bool RendererCluster_Create(RendererOutput* Output);

void RendererCluster_Destroy(RendererOutput* Output);

// RendererFrame.c

/* Record the G-buffer pass, the light binning and the lighting into the
 * frame's command buffer. Returns false when recording fails (the frame is
 * not submitted then). */
Bool RendererFrame_Record(RendererOutput* Output);

/* Record the swapchain transition and the composition into the frame's
 * composition command buffer. Returns false when recording fails. */
Bool RendererFrame_RecordComposition(RendererOutput* Output);

/* Record the UI overlay pass into the frame's composition command buffer,
 * after the composition draw and inside its rendering scope: upload the
 * staging into the slot's host-visible buffers (grown when needed, the slot
 * fence was waited on in BeginFrame), write the batch descriptor sets and
 * draw one indexed batch each. A frame without UI batches records nothing.
 * Returns false when the staging buffers cannot be created (the overlay is
 * skipped, the frame itself stays valid). */
Bool RendererFrame_RecordUi(RendererOutput* Output, VkCommandBuffer Command);

/* Submit the recorded frame (two batches: the main pass runs without the
 * acquire wait, the composition waits on it) and present the image. */
Bool RendererFrame_Submit(RendererOutput* Output);

// RendererStreaming.c

/* The frame pump of the streaming system: replace the contents of every
 * texture whose background decode finished, recorded into the frame's own
 * command buffer (the barriers order against the in-flight frames) and
 * paced by the per-frame upload budget; also evicts the decoded cache tier
 * over its budget. Called by RendererFrame_Record, main thread only. */
void RendererStreaming_Record(RendererOutput* Output, VkCommandBuffer Command);
