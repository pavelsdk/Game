/*
        RendererDispatch.c - resolves every Vulkan command the module uses into
        the Vk dispatch table (global and instance commands through
        vkGetInstanceProcAddr, device commands through vkGetDeviceProcAddr).
*/

#include "RendererInternal.h"

RendererDispatch Vk;

static PFN_vkGetDeviceProcAddr GetDeviceProcAddr;

// Hard loads: a missing command fails the module (everything below is core 1.3).

#define RENDERER_LOAD_GLOBAL(Field, Name) \
        Vk.Field = (PFN_##Name)(void*)GlobalRenderer.GetInstanceProcAddr(NULL, #Name); \
        if (Vk.Field == NULL) return false;

#define RENDERER_LOAD_INSTANCE(Field, Name) \
        Vk.Field = (PFN_##Name)(void*)GlobalRenderer.GetInstanceProcAddr(GlobalRenderer.Instance, #Name); \
        if (Vk.Field == NULL) return false;

#define RENDERER_LOAD_DEVICE(Field, Name) \
        Vk.Field = (PFN_##Name)(void*)GetDeviceProcAddr(GlobalRenderer.Device, #Name); \
        if (Vk.Field == NULL) return false;

// Soft loads: optional extension commands, NULL when absent.

#define RENDERER_LOAD_INSTANCE_SOFT(Field, Name) \
        Vk.Field = (PFN_##Name)(void*)GlobalRenderer.GetInstanceProcAddr(GlobalRenderer.Instance, #Name);

Bool RendererDispatch_Bootstrap()
{
        RENDERER_LOAD_GLOBAL(EnumerateInstanceVersion, vkEnumerateInstanceVersion)
        RENDERER_LOAD_GLOBAL(CreateInstance, vkCreateInstance)
        RENDERER_LOAD_GLOBAL(EnumerateInstanceExtensionProperties, vkEnumerateInstanceExtensionProperties)
        RENDERER_LOAD_GLOBAL(EnumerateInstanceLayerProperties, vkEnumerateInstanceLayerProperties)
        return true;
}

Bool RendererDispatch_LoadInstance()
{
        RENDERER_LOAD_INSTANCE(DestroyInstance, vkDestroyInstance)
        RENDERER_LOAD_INSTANCE(EnumeratePhysicalDevices, vkEnumeratePhysicalDevices)
        RENDERER_LOAD_INSTANCE(GetPhysicalDeviceProperties, vkGetPhysicalDeviceProperties)
        RENDERER_LOAD_INSTANCE(GetPhysicalDeviceFeatures, vkGetPhysicalDeviceFeatures)
        RENDERER_LOAD_INSTANCE(GetPhysicalDeviceFeatures2, vkGetPhysicalDeviceFeatures2)
        RENDERER_LOAD_INSTANCE(GetPhysicalDeviceFormatProperties, vkGetPhysicalDeviceFormatProperties)
        RENDERER_LOAD_INSTANCE(GetPhysicalDeviceMemoryProperties, vkGetPhysicalDeviceMemoryProperties)
        RENDERER_LOAD_INSTANCE(GetPhysicalDeviceQueueFamilyProperties, vkGetPhysicalDeviceQueueFamilyProperties)
        RENDERER_LOAD_INSTANCE(CreateDevice, vkCreateDevice)
        RENDERER_LOAD_INSTANCE(CreateWin32SurfaceKHR, vkCreateWin32SurfaceKHR)
        RENDERER_LOAD_INSTANCE(DestroySurfaceKHR, vkDestroySurfaceKHR)
        RENDERER_LOAD_INSTANCE(GetPhysicalDeviceWin32PresentationSupportKHR, vkGetPhysicalDeviceWin32PresentationSupportKHR)
        RENDERER_LOAD_INSTANCE(GetPhysicalDeviceSurfaceSupportKHR, vkGetPhysicalDeviceSurfaceSupportKHR)
        RENDERER_LOAD_INSTANCE(GetPhysicalDeviceSurfaceCapabilitiesKHR, vkGetPhysicalDeviceSurfaceCapabilitiesKHR)
        RENDERER_LOAD_INSTANCE(GetPhysicalDeviceSurfaceFormatsKHR, vkGetPhysicalDeviceSurfaceFormatsKHR)
        RENDERER_LOAD_INSTANCE(GetPhysicalDeviceSurfacePresentModesKHR, vkGetPhysicalDeviceSurfacePresentModesKHR)
        GetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)(void*)GlobalRenderer.GetInstanceProcAddr(GlobalRenderer.Instance, "vkGetDeviceProcAddr");
        if (GetDeviceProcAddr == NULL)
        {
                return false;
        }
        RENDERER_LOAD_INSTANCE_SOFT(CreateDebugUtilsMessengerEXT, vkCreateDebugUtilsMessengerEXT)
        RENDERER_LOAD_INSTANCE_SOFT(DestroyDebugUtilsMessengerEXT, vkDestroyDebugUtilsMessengerEXT)
        RENDERER_LOAD_INSTANCE_SOFT(SetDebugUtilsObjectNameEXT, vkSetDebugUtilsObjectNameEXT)
        return true;
}

Bool RendererDispatch_LoadDevice()
{
        RENDERER_LOAD_DEVICE(DestroyDevice, vkDestroyDevice)
        RENDERER_LOAD_DEVICE(GetDeviceQueue, vkGetDeviceQueue)
        RENDERER_LOAD_DEVICE(DeviceWaitIdle, vkDeviceWaitIdle)
        RENDERER_LOAD_DEVICE(QueueSubmit, vkQueueSubmit)
        RENDERER_LOAD_DEVICE(QueuePresentKHR, vkQueuePresentKHR)
        RENDERER_LOAD_DEVICE(AllocateMemory, vkAllocateMemory)
        RENDERER_LOAD_DEVICE(FreeMemory, vkFreeMemory)
        RENDERER_LOAD_DEVICE(MapMemory, vkMapMemory)
        RENDERER_LOAD_DEVICE(UnmapMemory, vkUnmapMemory)
        RENDERER_LOAD_DEVICE(CreateBuffer, vkCreateBuffer)
        RENDERER_LOAD_DEVICE(DestroyBuffer, vkDestroyBuffer)
        RENDERER_LOAD_DEVICE(GetBufferMemoryRequirements, vkGetBufferMemoryRequirements)
        RENDERER_LOAD_DEVICE(BindBufferMemory, vkBindBufferMemory)
        RENDERER_LOAD_DEVICE(CreateImage, vkCreateImage)
        RENDERER_LOAD_DEVICE(DestroyImage, vkDestroyImage)
        RENDERER_LOAD_DEVICE(GetImageMemoryRequirements, vkGetImageMemoryRequirements)
        RENDERER_LOAD_DEVICE(BindImageMemory, vkBindImageMemory)
        RENDERER_LOAD_DEVICE(CreateImageView, vkCreateImageView)
        RENDERER_LOAD_DEVICE(DestroyImageView, vkDestroyImageView)
        RENDERER_LOAD_DEVICE(CreateSampler, vkCreateSampler)
        RENDERER_LOAD_DEVICE(DestroySampler, vkDestroySampler)
        RENDERER_LOAD_DEVICE(CreateShaderModule, vkCreateShaderModule)
        RENDERER_LOAD_DEVICE(DestroyShaderModule, vkDestroyShaderModule)
        RENDERER_LOAD_DEVICE(CreatePipelineLayout, vkCreatePipelineLayout)
        RENDERER_LOAD_DEVICE(DestroyPipelineLayout, vkDestroyPipelineLayout)
        RENDERER_LOAD_DEVICE(CreateGraphicsPipelines, vkCreateGraphicsPipelines)
        RENDERER_LOAD_DEVICE(CreateComputePipelines, vkCreateComputePipelines)
        RENDERER_LOAD_DEVICE(DestroyPipeline, vkDestroyPipeline)
        RENDERER_LOAD_DEVICE(CreatePipelineCache, vkCreatePipelineCache)
        RENDERER_LOAD_DEVICE(DestroyPipelineCache, vkDestroyPipelineCache)
        RENDERER_LOAD_DEVICE(CreateDescriptorSetLayout, vkCreateDescriptorSetLayout)
        RENDERER_LOAD_DEVICE(DestroyDescriptorSetLayout, vkDestroyDescriptorSetLayout)
        RENDERER_LOAD_DEVICE(CreateDescriptorPool, vkCreateDescriptorPool)
        RENDERER_LOAD_DEVICE(DestroyDescriptorPool, vkDestroyDescriptorPool)
        RENDERER_LOAD_DEVICE(AllocateDescriptorSets, vkAllocateDescriptorSets)
        RENDERER_LOAD_DEVICE(FreeDescriptorSets, vkFreeDescriptorSets)
        RENDERER_LOAD_DEVICE(UpdateDescriptorSets, vkUpdateDescriptorSets)
        RENDERER_LOAD_DEVICE(CreateCommandPool, vkCreateCommandPool)
        RENDERER_LOAD_DEVICE(DestroyCommandPool, vkDestroyCommandPool)
        RENDERER_LOAD_DEVICE(ResetCommandPool, vkResetCommandPool)
        RENDERER_LOAD_DEVICE(AllocateCommandBuffers, vkAllocateCommandBuffers)
        RENDERER_LOAD_DEVICE(FreeCommandBuffers, vkFreeCommandBuffers)
        RENDERER_LOAD_DEVICE(BeginCommandBuffer, vkBeginCommandBuffer)
        RENDERER_LOAD_DEVICE(EndCommandBuffer, vkEndCommandBuffer)
        RENDERER_LOAD_DEVICE(ResetCommandBuffer, vkResetCommandBuffer)
        RENDERER_LOAD_DEVICE(CreateFence, vkCreateFence)
        RENDERER_LOAD_DEVICE(DestroyFence, vkDestroyFence)
        RENDERER_LOAD_DEVICE(WaitForFences, vkWaitForFences)
        RENDERER_LOAD_DEVICE(ResetFences, vkResetFences)
        RENDERER_LOAD_DEVICE(CreateSemaphore, vkCreateSemaphore)
        RENDERER_LOAD_DEVICE(DestroySemaphore, vkDestroySemaphore)
        RENDERER_LOAD_DEVICE(CreateSwapchainKHR, vkCreateSwapchainKHR)
        RENDERER_LOAD_DEVICE(DestroySwapchainKHR, vkDestroySwapchainKHR)
        RENDERER_LOAD_DEVICE(GetSwapchainImagesKHR, vkGetSwapchainImagesKHR)
        RENDERER_LOAD_DEVICE(AcquireNextImageKHR, vkAcquireNextImageKHR)
        RENDERER_LOAD_DEVICE(CmdPipelineBarrier2, vkCmdPipelineBarrier2)
        RENDERER_LOAD_DEVICE(CmdBeginRendering, vkCmdBeginRendering)
        RENDERER_LOAD_DEVICE(CmdEndRendering, vkCmdEndRendering)
        RENDERER_LOAD_DEVICE(CmdBindPipeline, vkCmdBindPipeline)
        RENDERER_LOAD_DEVICE(CmdBindDescriptorSets, vkCmdBindDescriptorSets)
        RENDERER_LOAD_DEVICE(CmdPushConstants, vkCmdPushConstants)
        RENDERER_LOAD_DEVICE(CmdSetViewport, vkCmdSetViewport)
        RENDERER_LOAD_DEVICE(CmdSetScissor, vkCmdSetScissor)
        RENDERER_LOAD_DEVICE(CmdBindVertexBuffers, vkCmdBindVertexBuffers)
        RENDERER_LOAD_DEVICE(CmdBindIndexBuffer, vkCmdBindIndexBuffer)
        RENDERER_LOAD_DEVICE(CmdDraw, vkCmdDraw)
        RENDERER_LOAD_DEVICE(CmdDrawIndexed, vkCmdDrawIndexed)
        RENDERER_LOAD_DEVICE(CmdDispatch, vkCmdDispatch)
        RENDERER_LOAD_DEVICE(CmdCopyBuffer, vkCmdCopyBuffer)
        RENDERER_LOAD_DEVICE(CmdCopyBufferToImage, vkCmdCopyBufferToImage)
        RENDERER_LOAD_DEVICE(CmdBlitImage, vkCmdBlitImage)
        RENDERER_LOAD_DEVICE(CmdClearColorImage, vkCmdClearColorImage)
        RENDERER_LOAD_DEVICE(CreateQueryPool, vkCreateQueryPool)
        RENDERER_LOAD_DEVICE(DestroyQueryPool, vkDestroyQueryPool)
        RENDERER_LOAD_DEVICE(CmdResetQueryPool, vkCmdResetQueryPool)
        RENDERER_LOAD_DEVICE(CmdWriteTimestamp2, vkCmdWriteTimestamp2)
        RENDERER_LOAD_DEVICE(GetQueryPoolResults, vkGetQueryPoolResults)
        RENDERER_LOAD_DEVICE(GetPipelineCacheData, vkGetPipelineCacheData)
        return true;
}
