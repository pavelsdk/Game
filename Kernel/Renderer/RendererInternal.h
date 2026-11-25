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

// Small helpers

#define RENDERER_UNUSED(X) ((void)(X))
#define RENDERER_ARRAY_COUNT(A) (sizeof(A) / sizeof((A)[0]))

// Timestamps written per frame slot: frame start, after the G-buffer pass,
// after light binning, after lighting, after composition.
#define RENDERER_TIMESTAMP_QUERIES 5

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
        PFN_vkCreateQueryPool CreateQueryPool;
        PFN_vkDestroyQueryPool DestroyQueryPool;
        PFN_vkCmdResetQueryPool CmdResetQueryPool;
        PFN_vkCmdWriteTimestamp2 CmdWriteTimestamp2;
        PFN_vkGetQueryPoolResults GetQueryPoolResults;
        PFN_vkGetPipelineCacheData GetPipelineCacheData;
} RendererDispatch;

extern RendererDispatch Vk;

// Module state (defined in RendererCore.c, main thread only)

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
        VkFormat AlbedoFormat; // R8G8B8A8_UNORM
        VkFormat NormalFormat; // R16G16B16A16_SFLOAT
        VkFormat DepthFormat; // D32_SFLOAT or D24_UNORM_S8_UINT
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
        F32 Params[4]; // x: light count, y: exposure, z,w unused
} RendererGpuFrame;

typedef struct RendererGpuLight
{
        F32 PositionRadius[4]; // view-space xyz, radius
        F32 ColorIntensity[4]; // rgb, intensity
} RendererGpuLight;

typedef struct RendererGpuCluster
{
        F32 Min[4]; // view-space aabb min, w unused
        F32 Max[4]; // view-space aabb max, w unused
} RendererGpuCluster;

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
} RendererImage;

// Internal types (defined here because the frame and output structs are
// shared across the Renderer*.c files)

typedef struct RendererFrame
{
        VkCommandBuffer Command;
        VkFence Fence;
        VkSemaphore AcquireSemaphore;
        VkDescriptorSet FrameSet; // set 0 of the frame uniform
        RendererBuffer FrameUniform; // mapped
        RendererBuffer LightBuffer; // mapped
        Bool TimestampsWritten; // false until the slot's command buffer (which resets and writes its queries) has been submitted at least once
} RendererFrame;

typedef struct RendererClusterGrid
{
        U32 GridX;
        U32 GridY;
        U32 GridZ;
        U32 ClusterCount;
        F32 NearZ;
        F32 FarZ;
        F32 FovYRadians;
        VkDeviceSize LightsSize; // bytes of the cluster light list
        RendererBuffer Aabb; // mapped, rebuilt on resize / camera change
        RendererBuffer Lights; // device local, zeroed and rebuilt every frame
} RendererClusterGrid;

typedef struct RendererDraw
{
        const RendererMesh* Mesh;
        F32 Model[16];
} RendererDraw;

struct RendererMesh
{
        RendererBuffer VertexBuffer;
        RendererBuffer IndexBuffer;
        U32 IndexCount;
        F32 BaseColor[3];
        F32 Roughness;
        F32 Metallic;
        F32 Alpha; // opacity pushed to alpha tested G-buffer variants
        ShaderFlags Flags; // ShaderFlag* bits of the mesh material
        U32 GBufferVariant; // resolved G-buffer variant, always valid (checked at creation)
};

struct RendererOutput
{
        UiWindow* Window;
        VkSurfaceKHR Surface;
        VkSwapchainKHR Swapchain;
        VkFormat SwapchainFormat;
        U32 Width;
        U32 Height;
        U32 ImageCount;
        U32 ImageIndex;
        VkImage SwapchainImages[RENDERER_MAX_SWAPCHAIN_IMAGES];
        VkImageView SwapchainViews[RENDERER_MAX_SWAPCHAIN_IMAGES];
        VkSemaphore RenderSemaphores[RENDERER_MAX_SWAPCHAIN_IMAGES]; // signaled per acquired image, waited on by present
        VkPresentModeKHR PresentMode;
        Bool PresentModeHasVsync;
        RendererImage Albedo;
        RendererImage Normal;
        RendererImage Depth;
        RendererImage Hdr;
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

// Column-major math (right-handed view, Vulkan NDC: y down, depth 0..1).
// Matrices are 16 floats: m[Column * 4 + Row]; translation in m[12..14].

void RendererMathIdentity(F32 Out[16]);
void RendererMathMultiply(F32 Out[16], const F32 A[16], const F32 B[16]);
void RendererMathLookAt(F32 Out[16], const F32 Eye[3], const F32 Target[3], const F32 Up[3]);
void RendererMathPerspective(F32 Out[16], F32 FovYRadians, F32 Aspect, F32 NearZ, F32 FarZ);
Bool RendererMathInverse(F32 Out[16], const F32 M[16]);
void RendererMathTransformPoint(const F32 M[16], const F32 Point[3], F32 Out[3]);

// RendererMemory.c

/* Create a buffer with one dedicated allocation. Mapped stays NULL unless the
 * memory is host visible (then it is mapped for the object's lifetime).
 * Returns false on a Vulkan failure. */
Bool RendererMemory_CreateBuffer(RendererBuffer* Out, VkDeviceSize Size, VkBufferUsageFlags Usage, VkMemoryPropertyFlags Properties);

void RendererMemory_DestroyBuffer(RendererBuffer* Buffer);

/* Create a 2D image with one dedicated allocation, its view and the given
 * initial layout left undefined (barriers handle the transitions). Returns
 * false on a Vulkan failure. */
Bool RendererMemory_CreateImage(RendererImage* Out, U32 Width, U32 Height, VkFormat Format, VkImageUsageFlags Usage, VkImageAspectFlags Aspect);

void RendererMemory_DestroyImage(RendererImage* Image);

/* Synchronous device upload: copy Src into Dst at DstOffset through the
 * module staging buffer (tiled in chunks, each submitted and waited on).
 * Returns false when Dst is not device local (or an upload failed). */
Bool RendererMemory_Upload(const RendererBuffer* Dst, VkDeviceSize DstOffset, const void* Src, ISize Size);

// RendererSwapchain.c (also owns the render targets and the resize path)

/* Create the surface on the window and everything that depends on the
 * surface format (swapchain, render targets). Returns false on failure. */
Bool RendererSwapchain_CreateSurface(RendererOutput* Output);

/* (Re)create the swapchain, render targets, cluster storage, descriptor
 * sets and pipelines for the current window size. Destroys the previous
 * objects first and stalls the device. Returns false on failure. */
Bool RendererSwapchain_CreateTargets(RendererOutput* Output);

/* Destroy swapchain and targets (keeps surface, layouts and pools alive). */
void RendererSwapchain_DestroyTargets(RendererOutput* Output);

void RendererSwapchain_DestroySurface(RendererOutput* Output);

// RendererPipeline.c

/* Create samplers, descriptor set layouts, descriptor pool, the descriptor
 * sets, the pipeline layouts and the pipelines for the current target formats
 * (one G-buffer pipeline per compiled shader variant). Returns false on
 * failure; every half-created object is destroyed. */
Bool RendererPipeline_CreateObjects(RendererOutput* Output);

void RendererPipeline_DestroyObjects(RendererOutput* Output);

// RendererCluster.c

/* Allocate the cluster grid for the current output size and camera values
 * and fill the mapped aabb buffer (device local light list is created too).
 * Returns false on failure. */
Bool RendererCluster_Create(RendererOutput* Output, F32 NearZ, F32 FarZ, F32 FovYRadians);

void RendererCluster_Destroy(RendererOutput* Output);

/* Rebuild the aabb buffer for new camera values (stalls the device because
 * the in-flight frames may still read the old boxes). Returns false on
 * failure; the previous boxes stay valid then. */
Bool RendererCluster_Rebuild(RendererOutput* Output, F32 NearZ, F32 FarZ, F32 FovYRadians);

// RendererFrame.c

/* Record every pass of the current frame into the frame's command buffer.
 * Returns false when recording fails (the frame is not submitted then). */
Bool RendererFrame_Record(RendererOutput* Output);

/* Submit the recorded frame and present the swapchain image. */
Bool RendererFrame_Submit(RendererOutput* Output);
