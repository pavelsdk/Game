/*
        RendererCore.c - module lifetime, loader bootstrap, instance and device
        creation, format probing, upload scratch and the shared helpers.
*/

#include "RendererInternal.h"
#include "../FileSystem/FileSystem.h"

RendererState GlobalRenderer;

// Debug messenger (stderr and the debugger, only with RendererParams.Debug)

static VKAPI_ATTR VkBool32 VKAPI_CALL RendererDebugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT Severity, VkDebugUtilsMessageTypeFlagsEXT Types, const VkDebugUtilsMessengerCallbackDataEXT* Data, void* UserData)
{
        UTILS_UNUSED(Severity);
        UTILS_UNUSED(Types);
        UTILS_UNUSED(UserData);
        fprintf(stderr, "[renderer/vulkan] %s\n", Data->pMessage);
        OutputDebugStringA("[renderer/vulkan] ");
        OutputDebugStringA(Data->pMessage);
        OutputDebugStringA("\n");
        return VK_FALSE;
}

// Instance extension / layer availability. The bounded enumeration arrays
// accept VK_INCOMPLETE (more entries exist than fit) and scan what they got.

static Bool RendererCore_HasInstanceExtension(const C8* Name)
{
        VkExtensionProperties Properties[64];
        U32 Count = UTILS_ARRAY_COUNT(Properties);
        U32 I;
        VkResult Result;

        Result = Vk.EnumerateInstanceExtensionProperties(NULL, &Count, Properties);
        if (Result != VK_SUCCESS && Result != VK_INCOMPLETE)
        {
                return false;
        }
        if (Count > UTILS_ARRAY_COUNT(Properties))
        {
                Count = UTILS_ARRAY_COUNT(Properties);
        }
        for (I = 0; I < Count; ++I)
        {
                if (strcmp(Properties[I].extensionName, Name) == 0)
                {
                        return true;
                }
        }
        return false;
}

static Bool RendererCore_HasInstanceLayer(const C8* Name)
{
        VkLayerProperties Properties[32];
        U32 Count = UTILS_ARRAY_COUNT(Properties);
        U32 I;
        VkResult Result;

        Result = Vk.EnumerateInstanceLayerProperties(&Count, Properties);
        if (Result != VK_SUCCESS && Result != VK_INCOMPLETE)
        {
                return false;
        }
        if (Count > UTILS_ARRAY_COUNT(Properties))
        {
                Count = UTILS_ARRAY_COUNT(Properties);
        }
        for (I = 0; I < Count; ++I)
        {
                if (strcmp(Properties[I].layerName, Name) == 0)
                {
                        return true;
                }
        }
        return false;
}

// Last initialization failure (read through Renderer_GetLastError)

static C8 RendererErrorText[512];

static void RendererCore_SetError(const C8* Text)
{
        Utils_CopyString(RendererErrorText, Text, (ISize)sizeof(RendererErrorText));
}

static void RendererCore_SetResultError(const C8* Step, VkResult Result)
{
        snprintf(RendererErrorText, sizeof(RendererErrorText), "%s failed (VkResult %d)", Step, (int)Result);
}

static void RendererCore_RejectAdapter(const C8* Name, const C8* Reason)
{
        ISize Length = strlen(RendererErrorText);

        if (Length + 1 < (ISize)sizeof(RendererErrorText))
        {
                snprintf(RendererErrorText + Length, sizeof(RendererErrorText) - Length, "%s%s: %s", Length > 0 ? "; " : "", Name, Reason);
        }
}

const C8* Renderer_GetLastError()
{
        return RendererErrorText;
}

// Physical device probing

static Bool RendererCore_FormatSupported(VkFormat Format, VkFormatFeatureFlags Required)
{
        VkFormatProperties Properties;

        Vk.GetPhysicalDeviceFormatProperties(GlobalRenderer.PhysicalDevice, Format, &Properties);
        return (Properties.optimalTilingFeatures & Required) == Required;
}

static Bool RendererCore_PickPhysicalDevice()
{
        VkPhysicalDevice Devices[16];
        U32 Count = UTILS_ARRAY_COUNT(Devices);
        U32 I;
        VkResult Result;

        RendererErrorText[0] = '\0';
        Result = Vk.EnumeratePhysicalDevices(GlobalRenderer.Instance, &Count, Devices);
        if ((Result != VK_SUCCESS && Result != VK_INCOMPLETE) || Count == 0)
        {
                RendererCore_SetError("no Vulkan physical device is available (is the graphics driver installed?)");
                return false;
        }
        if (Count > UTILS_ARRAY_COUNT(Devices))
        {
                Count = UTILS_ARRAY_COUNT(Devices);
        }
        for (I = 0; I < Count; ++I)
        {
                VkPhysicalDeviceProperties Properties;
                VkPhysicalDeviceVulkan12Features Features12;
                VkPhysicalDeviceVulkan13Features Features13;
                VkPhysicalDeviceFeatures2 Features2;
                VkQueueFamilyProperties Families[16];
                U32 FamilyCount = UTILS_ARRAY_COUNT(Families);
                U32 F;
                U32 M;
                Bool HasQueue = false;
                Bool HasHostMemory = false;

                Vk.GetPhysicalDeviceProperties(Devices[I], &Properties);
                if (VK_VERSION_MAJOR(Properties.apiVersion) * 100 + VK_VERSION_MINOR(Properties.apiVersion) < 103)
                {
                        C8 Reason[64];

                        snprintf(Reason, sizeof(Reason), "Vulkan %u.%u only, 1.3 required", (unsigned)VK_VERSION_MAJOR(Properties.apiVersion), (unsigned)VK_VERSION_MINOR(Properties.apiVersion));
                        RendererCore_RejectAdapter(Properties.deviceName, Reason);
                        continue;
                }
                memset(&Features12, 0, sizeof(Features12));
                Features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
                memset(&Features13, 0, sizeof(Features13));
                Features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
                Features13.pNext = &Features12;
                memset(&Features2, 0, sizeof(Features2));
                Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                Features2.pNext = &Features13;
                Vk.GetPhysicalDeviceFeatures2(Devices[I], &Features2);
                if (!Features13.dynamicRendering || !Features13.synchronization2)
                {
                        RendererCore_RejectAdapter(Properties.deviceName, "dynamic rendering or synchronization2 not supported");
                        continue;
                }
                // Alpha tested shaders discard; glslc from recent Vulkan SDKs
                // compiles discard to OpDemoteToHelperInvocation (SPIR-V 1.6),
                // whose capability requires this optional Vulkan 1.3 feature.
                if (!Features13.shaderDemoteToHelperInvocation)
                {
                        RendererCore_RejectAdapter(Properties.deviceName, "shaderDemoteToHelperInvocation not supported");
                        continue;
                }
                // the async GI split's timeline semaphores (core Vulkan 1.2):
                // the per-frame hand-overs across the two queues
                if (!Features12.timelineSemaphore)
                {
                        RendererCore_RejectAdapter(Properties.deviceName, "timelineSemaphore not supported");
                        continue;
                }
                Vk.GetPhysicalDeviceQueueFamilyProperties(Devices[I], &FamilyCount, Families);
                if (FamilyCount > UTILS_ARRAY_COUNT(Families))
                {
                        FamilyCount = UTILS_ARRAY_COUNT(Families);
                }
                GlobalRenderer.AsyncFamily = (U32)-1;
                GlobalRenderer.AsyncTimestampValidBits = 0;
                for (F = 0; F < FamilyCount; ++F)
                {
                        if ((Families[F].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)
                                && Families[F].queueCount > 0
                                && Vk.GetPhysicalDeviceWin32PresentationSupportKHR(Devices[I], F))
                        {
                                GlobalRenderer.QueueFamily = F;
                                GlobalRenderer.TimestampValidBits = Families[F].timestampValidBits; // 0: the family cannot write timestamps
                                HasQueue = true;
                                break;
                        }
                }
                if (!HasQueue)
                {
                        RendererCore_RejectAdapter(Properties.deviceName, "no graphics + compute queue family that can present");
                        continue;
                }
                // the async compute family of the design document's section 10
                // ("optional: a dedicated async compute queue"): a COMPUTE-only
                // family the PhosphorGI batch runs on beside the graphics queue
                // (a second graphics-capable family would stay in-order with the
                // first and buy nothing; no such family: the GI records inline on
                // the graphics queue, everything else is unchanged)
                for (F = 0; F < FamilyCount; ++F)
                {
                        if (F != GlobalRenderer.QueueFamily
                                && (Families[F].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0
                                && (Families[F].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0
                                && Families[F].queueCount > 0)
                        {
                                GlobalRenderer.AsyncFamily = F;
                                GlobalRenderer.AsyncTimestampValidBits = Families[F].timestampValidBits; // 0: the GI batch's span reads 0
                                break;
                        }
                }
                // every buffer and image the module creates rides CONCURRENT over
                // the graphics family and the async one (the GI batch reads the
                // frame's G-buffer, shadow maps and light buffers from its own
                // queue, and queue ownership would ping-pong them between the two
                // every frame); alone the graphics family keeps the exclusive mode
                GlobalRenderer.SharingFamilies[0] = GlobalRenderer.QueueFamily;
                GlobalRenderer.SharingFamilies[1] = GlobalRenderer.AsyncFamily;
                GlobalRenderer.SharingFamilyCount = GlobalRenderer.AsyncFamily == (U32)-1 ? 1 : 2;
                Vk.GetPhysicalDeviceMemoryProperties(Devices[I], &GlobalRenderer.MemoryProperties);
                for (M = 0; M < GlobalRenderer.MemoryProperties.memoryTypeCount; ++M)
                {
                        if ((GlobalRenderer.MemoryProperties.memoryTypes[M].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
                                == (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
                        {
                                HasHostMemory = true;
                                break;
                        }
                }
                if (!HasHostMemory)
                {
                        RendererCore_RejectAdapter(Properties.deviceName, "no host visible and coherent memory type");
                        continue;
                }
                GlobalRenderer.PhysicalDevice = Devices[I];
                GlobalRenderer.TimestampsSupported = GlobalRenderer.TimestampValidBits != 0;
                GlobalRenderer.TimestampPeriod = (F32)Properties.limits.timestampPeriod;
                // the material push constant block is 244 bytes (model matrix,
                // factors, the four Mapping node uv transforms and the motion
                // vectors' draw index): the Vulkan minimum of 128 does not carry
                // it, and many adapters stop at 256
                if (Properties.limits.maxPushConstantsSize < 244)
                {
                        RendererCore_RejectAdapter(Properties.deviceName, "supports fewer than 244 bytes of push constants");
                        continue;
                }
                if (!RendererCore_FormatSupported(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
                        || !RendererCore_FormatSupported(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
                {
                        RendererCore_RejectAdapter(Properties.deviceName, "required color formats are not supported");
                        continue;
                }
                GlobalRenderer.AlbedoFormat = VK_FORMAT_R8G8B8A8_UNORM;
                GlobalRenderer.NormalFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
                GlobalRenderer.EmissiveFormat = VK_FORMAT_R16G16B16A16_SFLOAT; // the same rgba16f the HDR path uses (no storage bit needed)
                GlobalRenderer.DepthFormat = RendererCore_FormatSupported(VK_FORMAT_D32_SFLOAT, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
                        ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_D24_UNORM_S8_UINT;
                if (!RendererCore_FormatSupported(GlobalRenderer.DepthFormat, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
                {
                        RendererCore_RejectAdapter(Properties.deviceName, "no usable depth format");
                        continue;
                }
                // the sun shadow cascades prefer the float depth (the large
                // distant boxes would quantize badly in D16 / D24)
                GlobalRenderer.ShadowFormat = RendererCore_FormatSupported(VK_FORMAT_D32_SFLOAT, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
                        ? VK_FORMAT_D32_SFLOAT
                        : RendererCore_FormatSupported(VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
                        ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D16_UNORM;
                if (!RendererCore_FormatSupported(GlobalRenderer.ShadowFormat, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
                {
                        RendererCore_RejectAdapter(Properties.deviceName, "no usable shadow depth format");
                        continue;
                }
                Utils_CopyString(GlobalRenderer.Adapter.Name, Properties.deviceName, (ISize)sizeof(GlobalRenderer.Adapter.Name));
                GlobalRenderer.Adapter.VendorId = Properties.vendorID;
                GlobalRenderer.Adapter.DeviceId = Properties.deviceID;
                GlobalRenderer.Adapter.ApiVersion = Properties.apiVersion;
                GlobalRenderer.Adapter.DriverVersion = Properties.driverVersion;
                RendererErrorText[0] = '\0';
                return true;
        }
        return false;
}

// Pipeline cache persistence through the file system module: the blob next
// to the executable skips most of the pipeline compilation of a previous
// run. A corrupt or foreign blob is rejected by the driver, and the cache is
// then simply created empty.

#define RENDERER_CACHE_FILE "phosphor_pipeline_cache.bin"
#define RENDERER_CACHE_MAX_BYTES (64 * 1024 * 1024)

static Bool RendererCore_CachePath(C8* Dst, ISize Capacity)
{
        C8 ExePath[512];

        if (!FileSystem_ExeDirectory(ExePath, (ISize)sizeof(ExePath)))
        {
                return false;
        }
        return FileSystem_PathJoin(Dst, Capacity, ExePath, RENDERER_CACHE_FILE) != (ISize)-1;
}

static void* RendererCore_LoadCacheBlob(USize* OutSize)
{
        C8 Path[600];
        ISize Size = 0;
        void* Data = NULL;

        *OutSize = 0;
        if (!RendererCore_CachePath(Path, (ISize)sizeof(Path)))
        {
                return NULL;
        }
        if (!FileSystem_GetSize(Path, &Size) || Size <= 0 || Size > (ISize)RENDERER_CACHE_MAX_BYTES)
        {
                return NULL;
        }
        if (!FileSystem_ReadFile(GlobalRenderer.Gp, Path, &Size, &Data, MemoryTagRenderer))
        {
                return NULL;
        }
        *OutSize = (USize)Size;
        return Data;
}

static void RendererCore_SaveCacheBlob(const void* Data, USize Size)
{
        C8 Path[600];

        // a read-only directory just costs a slower next start
        if (!RendererCore_CachePath(Path, (ISize)sizeof(Path)))
        {
                return;
        }
        if (!FileSystem_WriteFile(Path, Data, (ISize)Size))
        {
                FileSystem_Delete(Path); // never leave a truncated blob behind
        }
}

// Module lifetime

// Teardown of a failed initialization: destroy everything created so far
// (VK_NULL_HANDLE for the steps not reached) and reset the module state, so
// a retry starts from zero.

static void RendererCore_FailInitialize(VkInstance Instance, VkDevice Device, VkPipelineCache PipelineCache, VkCommandPool UploadPool, VkCommandBuffer UploadCommand, VkFence UploadFence)
{
        if (UploadFence != VK_NULL_HANDLE)
        {
                Vk.DestroyFence(Device, UploadFence, NULL);
        }
        if (UploadCommand != VK_NULL_HANDLE)
        {
                Vk.FreeCommandBuffers(Device, UploadPool, 1, &UploadCommand);
        }
        if (UploadPool != VK_NULL_HANDLE)
        {
                Vk.DestroyCommandPool(Device, UploadPool, NULL);
        }
        if (PipelineCache != VK_NULL_HANDLE)
        {
                Vk.DestroyPipelineCache(Device, PipelineCache, NULL);
        }
        if (Device != VK_NULL_HANDLE && Vk.DestroyDevice)
        {
                Vk.DestroyDevice(Device, NULL);
        }
        if (Instance != VK_NULL_HANDLE)
        {
                Vk.DestroyInstance(Instance, NULL);
        }
        if (GlobalRenderer.Library != NULL)
        {
                FreeLibrary(GlobalRenderer.Library);
        }
        if (GlobalRenderer.Gp != NULL)
        {
                MemoryGp_Destroy(GlobalRenderer.Gp);
        }
        memset(&GlobalRenderer, 0, sizeof(GlobalRenderer));
}

Bool Renderer_Initialize(const RendererParams* Params)
{
        MemoryGpParams GpParams;
        VkApplicationInfo Application;
        const C8* EnabledExtensions[4];
        U32 ExtensionCount = 0;
        const C8* EnabledLayers[1];
        U32 LayerCount = 0;
        const C8* DeviceExtensions[1] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
        VkInstanceCreateInfo InstanceInfo;
        VkDebugUtilsMessengerCreateInfoEXT DebugInfo;
        VkPhysicalDeviceVulkan12Features Features12;
        VkPhysicalDeviceVulkan13Features Features13;
        VkDeviceQueueCreateInfo QueueInfos[2];
        VkDeviceCreateInfo DeviceInfo;
        VkCommandPoolCreateInfo PoolInfo;
        VkCommandBufferAllocateInfo CommandInfo;
        VkFenceCreateInfo FenceInfo;
        VkSemaphoreCreateInfo SemaphoreInfo;
        VkSemaphoreTypeCreateInfo TimelineInfo;
        RendererBuffer Staging;
        VkCommandPool UploadPool;
        VkCommandBuffer UploadCommand;
        VkFence UploadFence;
        VkQueue Queue;
        VkDevice Device;
        VkInstance Instance;
        VkPipelineCacheCreateInfo CacheInfo;
        VkPipelineCache PipelineCache = VK_NULL_HANDLE;
        VkResult Result;
        F32 QueuePriorities[2] = { 1.0f, 1.0f };
        U32 QueueInfoCount = 1;
        USize CacheBlobSize = 0;
        void* CacheBlob = NULL;
        U32 Heap;
        U32 Version = 0;
        Bool DebugUtils = false;

        if (GlobalRenderer.Initialized)
        {
                return true;
        }
        RendererErrorText[0] = '\0';
        if (!Memory_IsInitialized())
        {
                RendererCore_SetError("the memory module is not initialized");
                return false;
        }
        if (!Shaders_IsInitialized())
        {
                RendererCore_SetError("the shaders module is not initialized");
                return false;
        }
        if (!FileSystem_IsInitialized())
        {
                RendererCore_SetError("the file system module is not initialized");
                return false;
        }
        memset(&GlobalRenderer, 0, sizeof(GlobalRenderer));
        GlobalRenderer.Debug = Params ? Params->Debug : false;

        GlobalRenderer.Library = LoadLibraryA("vulkan-1.dll");
        if (GlobalRenderer.Library == NULL)
        {
                RendererCore_SetError("vulkan-1.dll could not be loaded (install or update the graphics driver)");
                return false;
        }
        GlobalRenderer.GetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)(void*)GetProcAddress(GlobalRenderer.Library, "vkGetInstanceProcAddr");
        if (GlobalRenderer.GetInstanceProcAddr == NULL || !RendererDispatch_Bootstrap())
        {
                RendererCore_SetError("the Vulkan loader does not export the required global commands");
                FreeLibrary(GlobalRenderer.Library);
                GlobalRenderer.Library = NULL;
                return false;
        }
        if (Vk.EnumerateInstanceVersion == NULL
                || Vk.EnumerateInstanceVersion(&Version) != VK_SUCCESS
                || VK_VERSION_MAJOR(Version) * 100 + VK_VERSION_MINOR(Version) < 103)
        {
                RendererCore_SetError("the Vulkan loader is older than 1.3 (update the Vulkan runtime or the graphics driver)");
                FreeLibrary(GlobalRenderer.Library);
                GlobalRenderer.Library = NULL;
                return false;
        }

        memset(&Application, 0, sizeof(Application));
        Application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        Application.pApplicationName = "Phosphor";
        Application.applicationVersion = VK_MAKE_VERSION(0, 10, 0);
        Application.pEngineName = "Phosphor";
        Application.engineVersion = VK_MAKE_VERSION(0, 10, 0);
        Application.apiVersion = VK_API_VERSION_1_3;

        EnabledExtensions[ExtensionCount++] = VK_KHR_SURFACE_EXTENSION_NAME;
        EnabledExtensions[ExtensionCount++] = VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
        if (GlobalRenderer.Debug && RendererCore_HasInstanceExtension(VK_EXT_DEBUG_UTILS_EXTENSION_NAME))
        {
                EnabledExtensions[ExtensionCount++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
                DebugUtils = true;
        }
        if (GlobalRenderer.Debug && RendererCore_HasInstanceLayer("VK_LAYER_KHRONOS_validation"))
        {
                EnabledLayers[LayerCount++] = "VK_LAYER_KHRONOS_validation";
        }

        memset(&DebugInfo, 0, sizeof(DebugInfo));
        DebugInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        DebugInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
        DebugInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        DebugInfo.pfnUserCallback = RendererDebugCallback;

        memset(&InstanceInfo, 0, sizeof(InstanceInfo));
        InstanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        InstanceInfo.pNext = DebugUtils ? &DebugInfo : NULL; // only with the extension enabled
        InstanceInfo.pApplicationInfo = &Application;
        InstanceInfo.enabledExtensionCount = ExtensionCount;
        InstanceInfo.ppEnabledExtensionNames = EnabledExtensions;
        InstanceInfo.enabledLayerCount = LayerCount;
        InstanceInfo.ppEnabledLayerNames = EnabledLayers;

        Result = Vk.CreateInstance(&InstanceInfo, NULL, &Instance);
        if (Result != VK_SUCCESS)
        {
                RendererCore_SetResultError("vkCreateInstance", Result);
                RendererCore_FailInitialize(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
                return false;
        }
        GlobalRenderer.Instance = Instance;

        if (!RendererDispatch_LoadInstance())
        {
                RendererCore_SetError("the Vulkan loader does not export the required instance commands");
                RendererCore_FailInitialize(Instance, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
                return false;
        }
        if (!RendererCore_PickPhysicalDevice())
        {
                C8 Detail[sizeof(RendererErrorText)];

                Utils_CopyString(Detail, RendererErrorText, (ISize)sizeof(Detail));
                snprintf(RendererErrorText, sizeof(RendererErrorText), "no adapter with Vulkan 1.3, graphics, compute and presentation: %s", Detail);
                RendererCore_FailInitialize(Instance, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
                return false;
        }

        memset(&QueueInfos[0], 0, sizeof(QueueInfos[0]));
        QueueInfos[0].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        QueueInfos[0].queueFamilyIndex = GlobalRenderer.QueueFamily;
        QueueInfos[0].queueCount = 1;
        QueueInfos[0].pQueuePriorities = &QueuePriorities[0];
        if (GlobalRenderer.AsyncFamily != (U32)-1)
        {
                // the async compute queue of the GI batch: a separate family, so
                // the two queues overlap instead of staying in submission order
                memset(&QueueInfos[1], 0, sizeof(QueueInfos[1]));
                QueueInfos[1].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
                QueueInfos[1].queueFamilyIndex = GlobalRenderer.AsyncFamily;
                QueueInfos[1].queueCount = 1;
                QueueInfos[1].pQueuePriorities = &QueuePriorities[1];
                QueueInfoCount = 2;
        }

        // dynamic rendering and synchronization2 are used by every pass;
        // shaderDemoteToHelperInvocation is required by the alpha tested
        // G-buffer variants (discard compiles to OpDemoteToHelperInvocation
        // with a Vulkan 1.3 target on current glslc versions); the timeline
        // semaphore of the async GI batch is a core Vulkan 1.2 feature
        memset(&Features12, 0, sizeof(Features12));
        Features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        Features12.timelineSemaphore = VK_TRUE;
        memset(&Features13, 0, sizeof(Features13));
        Features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        Features13.pNext = &Features12;
        Features13.dynamicRendering = VK_TRUE;
        Features13.synchronization2 = VK_TRUE;
        Features13.shaderDemoteToHelperInvocation = VK_TRUE;

        memset(&DeviceInfo, 0, sizeof(DeviceInfo));
        DeviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        DeviceInfo.pNext = &Features13;
        DeviceInfo.queueCreateInfoCount = QueueInfoCount;
        DeviceInfo.pQueueCreateInfos = QueueInfos;
        DeviceInfo.enabledExtensionCount = 1;
        DeviceInfo.ppEnabledExtensionNames = DeviceExtensions;

        Result = Vk.CreateDevice(GlobalRenderer.PhysicalDevice, &DeviceInfo, NULL, &Device);
        if (Result != VK_SUCCESS)
        {
                RendererCore_SetResultError("vkCreateDevice", Result);
                RendererCore_FailInitialize(Instance, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
                return false;
        }
        GlobalRenderer.Device = Device;
        GlobalRenderer.DebugUtils = DebugUtils;

        if (!RendererDispatch_LoadDevice())
        {
                RendererCore_SetError("the driver does not expose the required Vulkan 1.3 device commands");
                RendererCore_FailInitialize(Instance, Device, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
                return false;
        }
        Vk.GetDeviceQueue(Device, GlobalRenderer.QueueFamily, 0, &Queue);
        GlobalRenderer.Queue = Queue;
        if (GlobalRenderer.AsyncFamily != (U32)-1)
        {
                Vk.GetDeviceQueue(Device, GlobalRenderer.AsyncFamily, 0, &GlobalRenderer.AsyncQueue);
        }

        // the two timeline semaphores of the async GI split (core Vulkan
        // 1.2): the frame timeline the graphics submissions signal (the head
        // where the world passes may start, the tail where the next frame's GI
        // batch's probes are free) and the GI timeline the compute batch
        // signals when the probes are ready for the next frame's shading. Two
        // queues, two semaphores: the frame's tail and the GI batch run
        // concurrent, and a timeline's signal values must strictly increase
        // in execution order, so each queue owns one
        memset(&TimelineInfo, 0, sizeof(TimelineInfo));
        TimelineInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        TimelineInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        TimelineInfo.initialValue = 0;
        memset(&SemaphoreInfo, 0, sizeof(SemaphoreInfo));
        SemaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        SemaphoreInfo.pNext = &TimelineInfo;
        if (Vk.CreateSemaphore(Device, &SemaphoreInfo, NULL, &GlobalRenderer.FrameTimeline) != VK_SUCCESS
                || Vk.CreateSemaphore(Device, &SemaphoreInfo, NULL, &GlobalRenderer.GiTimeline) != VK_SUCCESS)
        {
                RendererCore_SetError("vkCreateSemaphore (the frame and GI timelines) failed");
                RendererCore_FailInitialize(Instance, Device, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
                return false;
        }
        GlobalRenderer.TimelineNext = 1;

        GlobalRenderer.Adapter.DedicatedVideoBytes = 0;
        for (Heap = 0; Heap < GlobalRenderer.MemoryProperties.memoryHeapCount; ++Heap)
        {
                if ((GlobalRenderer.MemoryProperties.memoryHeaps[Heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0)
                {
                        GlobalRenderer.Adapter.DedicatedVideoBytes += GlobalRenderer.MemoryProperties.memoryHeaps[Heap].size;
                }
        }

        // the module allocator exists before anything below can fail against it
        // (the pipeline cache blob below is allocated through it as well)
        memset(&GpParams, 0, sizeof(GpParams));
        GpParams.Name = (Params && Params->Name) ? Params->Name : "renderer";
        GlobalRenderer.Gp = MemoryGp_Create(&GpParams);
        if (GlobalRenderer.Gp == NULL)
        {
                RendererCore_SetError("the renderer allocator could not be created");
                RendererCore_FailInitialize(Instance, Device, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
                return false;
        }

        // one cache for every pipeline the module ever creates (outputs share
        // it, so swapchain recreations reuse the compiled pipeline data); the
        // persisted blob of a previous run seeds it while the driver accepts it
        CacheBlob = RendererCore_LoadCacheBlob(&CacheBlobSize); // NULL just starts the cache empty
        memset(&CacheInfo, 0, sizeof(CacheInfo));
        CacheInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
        CacheInfo.initialDataSize = CacheBlobSize;
        CacheInfo.pInitialData = CacheBlob;
        Result = Vk.CreatePipelineCache(Device, &CacheInfo, NULL, &PipelineCache);
        if (Result != VK_SUCCESS && CacheBlob != NULL)
        {
                memset(&CacheInfo, 0, sizeof(CacheInfo)); // stale or foreign data: start empty
                CacheInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
                Result = Vk.CreatePipelineCache(Device, &CacheInfo, NULL, &PipelineCache);
        }
        if (CacheBlob != NULL)
        {
                MemoryGp_Free(GlobalRenderer.Gp, CacheBlob);
        }
        if (Result != VK_SUCCESS)
        {
                RendererCore_SetError("vkCreatePipelineCache failed");
                // the cache handle is undefined on failure, so it is not destroyed
                RendererCore_FailInitialize(Instance, Device, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
                return false;
        }
        GlobalRenderer.PipelineCache = PipelineCache;

        // Upload scratch: one staging buffer, one command buffer, one fence
        memset(&PoolInfo, 0, sizeof(PoolInfo));
        PoolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        PoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        PoolInfo.queueFamilyIndex = GlobalRenderer.QueueFamily;
        Result = Vk.CreateCommandPool(Device, &PoolInfo, NULL, &UploadPool);
        if (Result != VK_SUCCESS)
        {
                RendererCore_SetResultError("vkCreateCommandPool", Result);
                RendererCore_FailInitialize(Instance, Device, PipelineCache, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
                return false;
        }
        memset(&CommandInfo, 0, sizeof(CommandInfo));
        CommandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        CommandInfo.commandPool = UploadPool;
        CommandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        CommandInfo.commandBufferCount = 1;
        Result = Vk.AllocateCommandBuffers(Device, &CommandInfo, &UploadCommand);
        if (Result != VK_SUCCESS)
        {
                RendererCore_SetResultError("vkAllocateCommandBuffers", Result);
                RendererCore_FailInitialize(Instance, Device, PipelineCache, UploadPool, VK_NULL_HANDLE, VK_NULL_HANDLE);
                return false;
        }
        memset(&FenceInfo, 0, sizeof(FenceInfo));
        FenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        FenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT; // the first upload waits on it before submitting anything
        Result = Vk.CreateFence(Device, &FenceInfo, NULL, &UploadFence);
        if (Result != VK_SUCCESS)
        {
                RendererCore_SetResultError("vkCreateFence", Result);
                RendererCore_FailInitialize(Instance, Device, PipelineCache, UploadPool, UploadCommand, VK_NULL_HANDLE);
                return false;
        }
        memset(&Staging, 0, sizeof(Staging));
        GlobalRenderer.Initialized = 1; // RendererMemory_CreateBuffer refuses to run before this; the failure path below resets the state
        if (!RendererMemory_CreateBuffer(&Staging, 16 * 1024 * 1024, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        {
                RendererCore_SetError("the 16 MiB upload staging buffer could not be allocated");
                RendererCore_FailInitialize(Instance, Device, PipelineCache, UploadPool, UploadCommand, UploadFence);
                return false;
        }
        GlobalRenderer.UploadCommandPool = UploadPool;
        GlobalRenderer.UploadCommand = UploadCommand;
        GlobalRenderer.UploadFence = UploadFence;
        GlobalRenderer.UploadStagingSize = Staging.Size;
        GlobalRenderer.UploadStagingBuffer = Staging.Buffer;
        GlobalRenderer.UploadStagingMemory = Staging.Memory;
        GlobalRenderer.UploadStagingMapped = Staging.Mapped;

        // the mesh handle pool and the deferred delete queue close the module
        // state (both only fail on allocation, after the device objects exist)
        GlobalRenderer.MeshPool = HandlePool_Create(GlobalRenderer.Gp, (ISize)sizeof(RendererMesh), 16, MemoryTagRenderer);
        GlobalRenderer.DeferredDeletes = ContainerArray_Create(GlobalRenderer.Gp, sizeof(RendererDeferredDelete*), MemoryTagRenderer);
        if (GlobalRenderer.MeshPool == NULL || GlobalRenderer.DeferredDeletes == NULL)
        {
                RendererCore_SetError("the mesh pool could not be created");
                HandlePool_Destroy(GlobalRenderer.MeshPool);
                ContainerArray_Destroy(GlobalRenderer.DeferredDeletes);
                GlobalRenderer.MeshPool = NULL;
                GlobalRenderer.DeferredDeletes = NULL;
                RendererCore_FailInitialize(Instance, Device, PipelineCache, UploadPool, UploadCommand, UploadFence);
                return false;
        }

        // the material set layout, its pool chain and the texture pool: the
        // shared objects of the textured G-buffer variants
        if (!RendererPipeline_CreateModuleObjects())
        {
                RendererCore_SetError("the material set objects could not be created");
                HandlePool_Destroy(GlobalRenderer.MeshPool);
                ContainerArray_Destroy(GlobalRenderer.DeferredDeletes);
                GlobalRenderer.MeshPool = NULL;
                GlobalRenderer.DeferredDeletes = NULL;
                RendererCore_FailInitialize(Instance, Device, PipelineCache, UploadPool, UploadCommand, UploadFence);
                return false;
        }
        GlobalRenderer.TexturePool = HandlePool_Create(GlobalRenderer.Gp, (ISize)sizeof(RendererTexture), 16, MemoryTagRenderer);
        if (GlobalRenderer.TexturePool == NULL)
        {
                RendererCore_SetError("the texture pool could not be created");
                RendererPipeline_DestroyModuleObjects();
                HandlePool_Destroy(GlobalRenderer.MeshPool);
                ContainerArray_Destroy(GlobalRenderer.DeferredDeletes);
                GlobalRenderer.MeshPool = NULL;
                GlobalRenderer.DeferredDeletes = NULL;
                RendererCore_FailInitialize(Instance, Device, PipelineCache, UploadPool, UploadCommand, UploadFence);
                return false;
        }

        // the neutral fallback textures of the material slots: white passes
        // the factors through (albedo, metallic-roughness), (128,128,255) is
        // the neutral tangent-space normal
        {
                RendererTextureParams TextureArguments;
                VkDescriptorPool DefaultSetPool; // scratch: the shared default set is never freed individually
                U8 White[4] = { 255, 255, 255, 255 };
                U8 NeutralNormal[4] = { 128, 128, 255, 255 };

                memset(&TextureArguments, 0, sizeof(TextureArguments));
                TextureArguments.Pixels = White;
                TextureArguments.Width = 1;
                TextureArguments.Height = 1;
                GlobalRenderer.DefaultWhiteTexture = RendererTexture_Create(&TextureArguments);
                TextureArguments.Pixels = NeutralNormal;
                GlobalRenderer.DefaultNormalTexture = RendererTexture_Create(&TextureArguments);
                if (GlobalRenderer.DefaultWhiteTexture == RENDERER_TEXTURE_INVALID
                        || GlobalRenderer.DefaultNormalTexture == RENDERER_TEXTURE_INVALID
                        || !RendererPipeline_AllocateMaterialSet(&GlobalRenderer.DefaultMaterialSet, &DefaultSetPool,
                                (const RendererTexture*)HandlePool_Resolve(GlobalRenderer.TexturePool, GlobalRenderer.DefaultWhiteTexture),
                                (const RendererTexture*)HandlePool_Resolve(GlobalRenderer.TexturePool, GlobalRenderer.DefaultNormalTexture),
                                (const RendererTexture*)HandlePool_Resolve(GlobalRenderer.TexturePool, GlobalRenderer.DefaultWhiteTexture),
                                (const RendererTexture*)HandlePool_Resolve(GlobalRenderer.TexturePool, GlobalRenderer.DefaultWhiteTexture)))
                {
                        RendererCore_SetError("the fallback material textures could not be created");
                        RendererTexture_Destroy(GlobalRenderer.DefaultWhiteTexture);
                        RendererTexture_Destroy(GlobalRenderer.DefaultNormalTexture);
                        RendererMemory_FlushAllDeferred();
                        HandlePool_Destroy(GlobalRenderer.TexturePool);
                        GlobalRenderer.TexturePool = NULL;
                        RendererPipeline_DestroyModuleObjects();
                        HandlePool_Destroy(GlobalRenderer.MeshPool);
                        ContainerArray_Destroy(GlobalRenderer.DeferredDeletes);
                        GlobalRenderer.MeshPool = NULL;
                        GlobalRenderer.DeferredDeletes = NULL;
                        RendererCore_FailInitialize(Instance, Device, PipelineCache, UploadPool, UploadCommand, UploadFence);
                        return false;
                }
        }

        // the persistent messenger needs the instance commands loaded above and cannot fail the module
        if (DebugUtils && Vk.CreateDebugUtilsMessengerEXT != NULL)
        {
                VkDebugUtilsMessengerEXT Messenger = VK_NULL_HANDLE;

                if (Vk.CreateDebugUtilsMessengerEXT(Instance, &DebugInfo, NULL, &Messenger) == VK_SUCCESS)
                {
                        GlobalRenderer.DebugMessenger = Messenger;
                }
        }
        return true;
}

void Renderer_Shutdown()
{
        VkDevice Device;
        VkInstance Instance;

        if (!GlobalRenderer.Initialized)
        {
                return;
        }
        Vk.DeviceWaitIdle(GlobalRenderer.Device);
        RendererTexture_Destroy(GlobalRenderer.DefaultWhiteTexture); // queued, retired by the flush below
        RendererTexture_Destroy(GlobalRenderer.DefaultNormalTexture);
        RendererMemory_FlushAllDeferred(); // the idle device retired every queued mesh and texture deletion
        HandlePool_Destroy(GlobalRenderer.MeshPool);
        ContainerArray_Destroy(GlobalRenderer.DeferredDeletes);
        GlobalRenderer.MeshPool = NULL;
        GlobalRenderer.DeferredDeletes = NULL;
        HandlePool_Destroy(GlobalRenderer.TexturePool);
        GlobalRenderer.TexturePool = NULL;
        RendererPipeline_DestroyModuleObjects(); // the material set pools and the shared layout (the sets go with the pools)
        // persist the compiled pipelines for the next start (best effort)
        if (Vk.GetPipelineCacheData != NULL)
        {
                VkDeviceSize CacheSize = 0;

                if (Vk.GetPipelineCacheData(GlobalRenderer.Device, GlobalRenderer.PipelineCache, &CacheSize, NULL) == VK_SUCCESS
                        && CacheSize > 0 && CacheSize <= (VkDeviceSize)RENDERER_CACHE_MAX_BYTES)
                {
                        void* CacheBlob = MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)CacheSize, MemoryTagRenderer);

                        if (CacheBlob != NULL)
                        {
                                if (Vk.GetPipelineCacheData(GlobalRenderer.Device, GlobalRenderer.PipelineCache, &CacheSize, CacheBlob) == VK_SUCCESS)
                                {
                                        RendererCore_SaveCacheBlob(CacheBlob, (USize)CacheSize);
                                }
                                MemoryGp_Free(GlobalRenderer.Gp, CacheBlob);
                        }
                }
        }
        Vk.DestroyPipelineCache(GlobalRenderer.Device, GlobalRenderer.PipelineCache, NULL);
        Vk.DestroySemaphore(GlobalRenderer.Device, GlobalRenderer.GiTimeline, NULL);
        Vk.DestroySemaphore(GlobalRenderer.Device, GlobalRenderer.FrameTimeline, NULL);
        Vk.DestroyBuffer(GlobalRenderer.Device, GlobalRenderer.UploadStagingBuffer, NULL);
        Vk.FreeMemory(GlobalRenderer.Device, GlobalRenderer.UploadStagingMemory, NULL);
        Vk.DestroyFence(GlobalRenderer.Device, GlobalRenderer.UploadFence, NULL);
        Vk.FreeCommandBuffers(GlobalRenderer.Device, GlobalRenderer.UploadCommandPool, 1, &GlobalRenderer.UploadCommand);
        Vk.DestroyCommandPool(GlobalRenderer.Device, GlobalRenderer.UploadCommandPool, NULL);
        Device = GlobalRenderer.Device;
        Instance = GlobalRenderer.Instance;
        Vk.DestroyDevice(Device, NULL);
        if (GlobalRenderer.DebugMessenger != VK_NULL_HANDLE)
        {
                Vk.DestroyDebugUtilsMessengerEXT(Instance, GlobalRenderer.DebugMessenger, NULL);
        }
        Vk.DestroyInstance(Instance, NULL);
        FreeLibrary(GlobalRenderer.Library);
        MemoryGp_Destroy(GlobalRenderer.Gp);
        memset(&GlobalRenderer, 0, sizeof(GlobalRenderer));
        memset(&Vk, 0, sizeof(Vk));
}

Bool Renderer_IsInitialized()
{
        return GlobalRenderer.Initialized != 0;
}

void Renderer_GetAdapter(RendererAdapter* Out)
{
        if (Out == NULL)
        {
                return;
        }
        *Out = GlobalRenderer.Adapter;
}

// Shared internal helpers

U32 RendererCore_FindMemoryType(U32 TypeBits, VkMemoryPropertyFlags Properties)
{
        U32 I;

        for (I = 0; I < GlobalRenderer.MemoryProperties.memoryTypeCount; ++I)
        {
                if ((TypeBits & (1U << I)) != 0
                        && (GlobalRenderer.MemoryProperties.memoryTypes[I].propertyFlags & Properties) == Properties)
                {
                        return I;
                }
        }
        return (U32)-1;
}

VkShaderModule RendererCore_CreateShaderModule(const ShaderBinary* Binary)
{
        VkShaderModuleCreateInfo Info;
        VkShaderModule Module;

        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        Info.codeSize = (U32)Binary->Size;
        Info.pCode = Binary->Code;
        if (Vk.CreateShaderModule(GlobalRenderer.Device, &Info, NULL, &Module) != VK_SUCCESS)
        {
                return VK_NULL_HANDLE;
        }
        return Module;
}

void RendererCore_NameObject(VkObjectType Type, U64 Handle, const C8* Name)
{
        VkDebugUtilsObjectNameInfoEXT Info;

        if (!GlobalRenderer.DebugUtils || Vk.SetDebugUtilsObjectNameEXT == NULL)
        {
                return;
        }
        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
        Info.objectType = Type;
        Info.objectHandle = Handle;
        Info.pObjectName = Name;
        Vk.SetDebugUtilsObjectNameEXT(GlobalRenderer.Device, &Info);
}

VkImageAspectFlags RendererCore_DepthBarrierAspect()
{
        if (GlobalRenderer.DepthFormat == VK_FORMAT_D24_UNORM_S8_UINT)
        {
                return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT; // a stencil format must transition both aspects
        }
        return VK_IMAGE_ASPECT_DEPTH_BIT;
}

Bool RendererCore_WaitFenceBounded(VkFence Fence)
{
        U32 Attempt;

        for (Attempt = 0; Attempt < 2; ++Attempt)
        {
                VkResult Result = Vk.WaitForFences(GlobalRenderer.Device, 1, &Fence, VK_TRUE, (U64)5 * 1000 * 1000 * 1000);

                if (Result == VK_SUCCESS)
                {
                        return true;
                }
                if (Result == VK_TIMEOUT)
                {
                        if (Vk.DeviceWaitIdle(GlobalRenderer.Device) != VK_SUCCESS)
                        {
                                return false;
                        }
                        continue; // an idle device must have signaled the fence by now
                }
                return false;
        }
        return false;
}

Bool RendererCore_SignalFenceBounded(VkFence Fence, VkSemaphore Consume)
{
        VkCommandBufferBeginInfo BeginInfo;
        VkSubmitInfo SubmitInfo;
        VkPipelineStageFlags WaitStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        VkResult Result;

        memset(&BeginInfo, 0, sizeof(BeginInfo));
        BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        Vk.BeginCommandBuffer(GlobalRenderer.UploadCommand, &BeginInfo);
        Vk.EndCommandBuffer(GlobalRenderer.UploadCommand);
        memset(&SubmitInfo, 0, sizeof(SubmitInfo));
        SubmitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        if (Consume != VK_NULL_HANDLE)
        {
                SubmitInfo.waitSemaphoreCount = 1;
                SubmitInfo.pWaitSemaphores = &Consume;
                SubmitInfo.pWaitDstStageMask = &WaitStage;
        }
        SubmitInfo.commandBufferCount = 1;
        SubmitInfo.pCommandBuffers = &GlobalRenderer.UploadCommand;
        Result = Vk.QueueSubmit(GlobalRenderer.Queue, 1, &SubmitInfo, Fence);
        Vk.DeviceWaitIdle(GlobalRenderer.Device); // the scratch command buffer must not stay pending
        return Result == VK_SUCCESS;
}
