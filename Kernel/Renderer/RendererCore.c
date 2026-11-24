/*
	RendererCore.c - module lifetime, loader bootstrap, instance and device
	creation, format probing, upload scratch and the math helpers.
*/

#include "RendererInternal.h"

RendererState GlobalRenderer;

// Debug messenger (stderr and the debugger, only with RendererParams.Debug)

static VKAPI_ATTR VkBool32 VKAPI_CALL RendererDebugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT Severity, VkDebugUtilsMessageTypeFlagsEXT Types, const VkDebugUtilsMessengerCallbackDataEXT* Data, void* UserData)
{
	RENDERER_UNUSED(Severity);
	RENDERER_UNUSED(Types);
	RENDERER_UNUSED(UserData);
	fprintf(stderr, "[renderer/vulkan] %s\n", Data->pMessage);
	OutputDebugStringA("[renderer/vulkan] ");
	OutputDebugStringA(Data->pMessage);
	OutputDebugStringA("\n");
	return VK_FALSE;
}

// Instance extension / layer availability

static Bool RendererCore_HasInstanceExtension(const C8* Name)
{
	VkExtensionProperties Properties[64];
	U32 Count = RENDERER_ARRAY_COUNT(Properties);
	U32 I;

	if (Vk.EnumerateInstanceExtensionProperties(NULL, &Count, Properties) != VK_SUCCESS)
	{
		return false;
	}
	if (Count > RENDERER_ARRAY_COUNT(Properties))
	{
		Count = RENDERER_ARRAY_COUNT(Properties);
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
	U32 Count = RENDERER_ARRAY_COUNT(Properties);
	U32 I;

	if (Vk.EnumerateInstanceLayerProperties(&Count, Properties) != VK_SUCCESS)
	{
		return false;
	}
	if (Count > RENDERER_ARRAY_COUNT(Properties))
	{
		Count = RENDERER_ARRAY_COUNT(Properties);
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
	U32 Count = RENDERER_ARRAY_COUNT(Devices);
	U32 I;

	if (Vk.EnumeratePhysicalDevices(GlobalRenderer.Instance, &Count, Devices) != VK_SUCCESS || Count == 0)
	{
		return false;
	}
	if (Count > RENDERER_ARRAY_COUNT(Devices))
	{
		Count = RENDERER_ARRAY_COUNT(Devices);
	}
	for (I = 0; I < Count; ++I)
	{
		VkPhysicalDeviceProperties Properties;
		VkQueueFamilyProperties Families[16];
		U32 FamilyCount = RENDERER_ARRAY_COUNT(Families);
		U32 F;
		U32 M;
		Bool HasQueue = false;
		Bool HasHostMemory = false;

		Vk.GetPhysicalDeviceProperties(Devices[I], &Properties);
		if (VK_VERSION_MAJOR(Properties.apiVersion) * 100 + VK_VERSION_MINOR(Properties.apiVersion) < 103)
		{
			continue;
		}
		Vk.GetPhysicalDeviceQueueFamilyProperties(Devices[I], &FamilyCount, Families);
		if (FamilyCount > RENDERER_ARRAY_COUNT(Families))
		{
			FamilyCount = RENDERER_ARRAY_COUNT(Families);
		}
		for (F = 0; F < FamilyCount; ++F)
		{
			if ((Families[F].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)
				&& Families[F].queueCount > 0)
			{
				GlobalRenderer.QueueFamily = F;
				HasQueue = true;
				break;
			}
		}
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
		if (!HasQueue || !HasHostMemory)
		{
			continue;
		}
		GlobalRenderer.PhysicalDevice = Devices[I];
		if (!RendererCore_FormatSupported(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
			|| !RendererCore_FormatSupported(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
		{
			continue;
		}
		GlobalRenderer.AlbedoFormat = VK_FORMAT_R8G8B8A8_UNORM;
		GlobalRenderer.NormalFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
		GlobalRenderer.DepthFormat = RendererCore_FormatSupported(VK_FORMAT_D32_SFLOAT, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
			? VK_FORMAT_D32_SFLOAT : VK_FORMAT_D24_UNORM_S8_UINT;
		if (!RendererCore_FormatSupported(GlobalRenderer.DepthFormat, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
		{
			continue;
		}
		strncpy(GlobalRenderer.Adapter.Name, Properties.deviceName, sizeof(GlobalRenderer.Adapter.Name) - 1);
		GlobalRenderer.Adapter.Name[sizeof(GlobalRenderer.Adapter.Name) - 1] = '\0';
		GlobalRenderer.Adapter.VendorId = Properties.vendorID;
		GlobalRenderer.Adapter.DeviceId = Properties.deviceID;
		GlobalRenderer.Adapter.ApiVersion = Properties.apiVersion;
		GlobalRenderer.Adapter.DriverVersion = Properties.driverVersion;
		return true;
	}
	return false;
}

// Module lifetime

Bool Renderer_Initialize(const RendererParams* Params)
{
	MemoryGpParams GpParams;
	VkApplicationInfo Application;
	const C8* EnabledExtensions[4];
	U32 ExtensionCount = 0;
	const C8* EnabledLayers[1];
	U32 LayerCount = 0;
	VkInstanceCreateInfo InstanceInfo;
	VkDebugUtilsMessengerCreateInfoEXT DebugInfo;
	VkDeviceQueueCreateInfo QueueInfo;
	VkDeviceCreateInfo DeviceInfo;
	VkCommandPoolCreateInfo PoolInfo;
	VkCommandBufferAllocateInfo CommandInfo;
	VkFenceCreateInfo FenceInfo;
	RendererBuffer Staging;
	VkCommandPool UploadPool;
	VkCommandBuffer UploadCommand;
	VkFence UploadFence;
	VkQueue Queue;
	VkDevice Device;
	VkInstance Instance;
	VkResult Result;
	F32 QueuePriority = 1.0f;
	U32 Heap;
	U32 Version = 0;
	Bool DebugUtils = false;

	if (GlobalRenderer.Initialized)
	{
		return true;
	}
	if (!Memory_IsInitialized())
	{
		return false;
	}
	memset(&GlobalRenderer, 0, sizeof(GlobalRenderer));
	GlobalRenderer.Debug = Params ? Params->Debug : false;

	GlobalRenderer.Library = LoadLibraryA("vulkan-1.dll");
	if (GlobalRenderer.Library == NULL)
	{
		return false;
	}
	GlobalRenderer.GetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)(void*)GetProcAddress(GlobalRenderer.Library, "vkGetInstanceProcAddr");
	if (GlobalRenderer.GetInstanceProcAddr == NULL || !RendererDispatch_Bootstrap())
	{
		FreeLibrary(GlobalRenderer.Library);
		GlobalRenderer.Library = NULL;
		return false;
	}
	if (Vk.EnumerateInstanceVersion == NULL
		|| Vk.EnumerateInstanceVersion(&Version) != VK_SUCCESS
		|| VK_VERSION_MAJOR(Version) * 100 + VK_VERSION_MINOR(Version) < 103)
	{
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
		FreeLibrary(GlobalRenderer.Library);
		GlobalRenderer.Library = NULL;
		return false;
	}
	GlobalRenderer.Instance = Instance;

	if (DebugUtils && Vk.CreateDebugUtilsMessengerEXT != NULL)
	{
		VkDebugUtilsMessengerEXT Messenger;

		Vk.CreateDebugUtilsMessengerEXT(Instance, &DebugInfo, NULL, &Messenger);
		GlobalRenderer.DebugMessenger = Messenger;
	}

	if (!RendererDispatch_LoadInstance() || !RendererCore_PickPhysicalDevice())
	{
		Vk.DestroyInstance(Instance, NULL);
		GlobalRenderer.Instance = VK_NULL_HANDLE;
		FreeLibrary(GlobalRenderer.Library);
		GlobalRenderer.Library = NULL;
		return false;
	}

	memset(&QueueInfo, 0, sizeof(QueueInfo));
	QueueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	QueueInfo.queueFamilyIndex = GlobalRenderer.QueueFamily;
	QueueInfo.queueCount = 1;
	QueueInfo.pQueuePriorities = &QueuePriority;

	memset(&DeviceInfo, 0, sizeof(DeviceInfo));
	DeviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	DeviceInfo.queueCreateInfoCount = 1;
	DeviceInfo.pQueueCreateInfos = &QueueInfo;
	DeviceInfo.enabledExtensionCount = 1;
	DeviceInfo.ppEnabledExtensionNames = (const C8*[]){ VK_KHR_SWAPCHAIN_EXTENSION_NAME };

	Result = Vk.CreateDevice(GlobalRenderer.PhysicalDevice, &DeviceInfo, NULL, &Device);
	if (Result != VK_SUCCESS)
	{
		Vk.DestroyInstance(Instance, NULL);
		GlobalRenderer.Instance = VK_NULL_HANDLE;
		FreeLibrary(GlobalRenderer.Library);
		GlobalRenderer.Library = NULL;
		return false;
	}
	GlobalRenderer.Device = Device;

	if (!RendererDispatch_LoadDevice())
	{
		if (Vk.DestroyDevice)
		{
			Vk.DestroyDevice(Device, NULL);
		}
		Vk.DestroyInstance(Instance, NULL);
		FreeLibrary(GlobalRenderer.Library);
		GlobalRenderer.Library = NULL;
		memset(&GlobalRenderer, 0, sizeof(GlobalRenderer));
		return false;
	}
	Vk.GetDeviceQueue(Device, GlobalRenderer.QueueFamily, 0, &Queue);
	GlobalRenderer.Queue = Queue;

	GlobalRenderer.Adapter.DedicatedVideoBytes = 0;
	for (Heap = 0; Heap < GlobalRenderer.MemoryProperties.memoryHeapCount; ++Heap)
	{
		if ((GlobalRenderer.MemoryProperties.memoryHeaps[Heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0)
		{
			GlobalRenderer.Adapter.DedicatedVideoBytes += GlobalRenderer.MemoryProperties.memoryHeaps[Heap].size;
		}
	}

	memset(&GpParams, 0, sizeof(GpParams));
	GpParams.Name = (Params && Params->Name) ? Params->Name : "renderer";
	GlobalRenderer.Gp = MemoryGp_Create(&GpParams);
	if (GlobalRenderer.Gp == NULL)
	{
		Vk.DestroyDevice(Device, NULL);
		Vk.DestroyInstance(Instance, NULL);
		FreeLibrary(GlobalRenderer.Library);
		GlobalRenderer.Library = NULL;
		memset(&GlobalRenderer, 0, sizeof(GlobalRenderer));
		return false;
	}

	// Upload scratch: one staging buffer, one command buffer, one fence
	memset(&PoolInfo, 0, sizeof(PoolInfo));
	PoolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	PoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	if (Vk.CreateCommandPool(Device, &PoolInfo, NULL, &UploadPool) != VK_SUCCESS)
	{
		MemoryGp_Destroy(GlobalRenderer.Gp);
		Vk.DestroyDevice(Device, NULL);
		Vk.DestroyInstance(Instance, NULL);
		FreeLibrary(GlobalRenderer.Library);
		GlobalRenderer.Library = NULL;
		memset(&GlobalRenderer, 0, sizeof(GlobalRenderer));
		return false;
	}
	memset(&CommandInfo, 0, sizeof(CommandInfo));
	CommandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	CommandInfo.commandPool = UploadPool;
	CommandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	CommandInfo.commandBufferCount = 1;
	if (Vk.AllocateCommandBuffers(Device, &CommandInfo, &UploadCommand) != VK_SUCCESS)
	{
		Vk.DestroyCommandPool(Device, UploadPool, NULL);
		MemoryGp_Destroy(GlobalRenderer.Gp);
		Vk.DestroyDevice(Device, NULL);
		Vk.DestroyInstance(Instance, NULL);
		FreeLibrary(GlobalRenderer.Library);
		GlobalRenderer.Library = NULL;
		memset(&GlobalRenderer, 0, sizeof(GlobalRenderer));
		return false;
	}
	memset(&FenceInfo, 0, sizeof(FenceInfo));
	FenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	if (Vk.CreateFence(Device, &FenceInfo, NULL, &UploadFence) != VK_SUCCESS)
	{
		Vk.FreeCommandBuffers(Device, UploadPool, 1, &UploadCommand);
		Vk.DestroyCommandPool(Device, UploadPool, NULL);
		MemoryGp_Destroy(GlobalRenderer.Gp);
		Vk.DestroyDevice(Device, NULL);
		Vk.DestroyInstance(Instance, NULL);
		FreeLibrary(GlobalRenderer.Library);
		GlobalRenderer.Library = NULL;
		memset(&GlobalRenderer, 0, sizeof(GlobalRenderer));
		return false;
	}
	memset(&Staging, 0, sizeof(Staging));
	if (!RendererMemory_CreateBuffer(&Staging, 16 * 1024 * 1024, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
	{
		Vk.DestroyFence(Device, UploadFence, NULL);
		Vk.FreeCommandBuffers(Device, UploadPool, 1, &UploadCommand);
		Vk.DestroyCommandPool(Device, UploadPool, NULL);
		MemoryGp_Destroy(GlobalRenderer.Gp);
		Vk.DestroyDevice(Device, NULL);
		Vk.DestroyInstance(Instance, NULL);
		FreeLibrary(GlobalRenderer.Library);
		GlobalRenderer.Library = NULL;
		memset(&GlobalRenderer, 0, sizeof(GlobalRenderer));
		return false;
	}
	GlobalRenderer.UploadCommandPool = UploadPool;
	GlobalRenderer.UploadCommand = UploadCommand;
	GlobalRenderer.UploadFence = UploadFence;
	GlobalRenderer.UploadStagingSize = Staging.Size;
	GlobalRenderer.UploadStagingBuffer = Staging.Buffer;
	GlobalRenderer.UploadStagingMemory = Staging.Memory;
	GlobalRenderer.UploadStagingMapped = Staging.Mapped;

	GlobalRenderer.Initialized = 1;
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
	Vk.FreeMemory(GlobalRenderer.Device, GlobalRenderer.UploadStagingMemory, NULL);
	Vk.DestroyBuffer(GlobalRenderer.Device, GlobalRenderer.UploadStagingBuffer, NULL);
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

VkShaderModule RendererCore_CreateShaderModule(const RendererShaderBinary* Binary)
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

// Column-major math

void RendererMathIdentity(F32 Out[16])
{
	memset(Out, 0, 16 * sizeof(F32));
	Out[0] = 1.0f;
	Out[5] = 1.0f;
	Out[10] = 1.0f;
	Out[15] = 1.0f;
}

void RendererMathMultiply(F32 Out[16], const F32 A[16], const F32 B[16])
{
	F32 Result[16];
	U32 Column;
	U32 Row;
	U32 K;

	for (Column = 0; Column < 4; ++Column)
	{
		for (Row = 0; Row < 4; ++Row)
		{
			F32 Sum = 0.0f;
			for (K = 0; K < 4; ++K)
			{
				Sum += A[K * 4 + Row] * B[Column * 4 + K];
			}
			Result[Column * 4 + Row] = Sum;
		}
	}
	memcpy(Out, Result, sizeof(Result));
}

void RendererMathLookAt(F32 Out[16], const F32 Eye[3], const F32 Target[3], const F32 Up[3])
{
	F32 Forward[3];
	F32 Side[3];
	F32 TrueUp[3];
	F32 Length;
	I32 I;

	for (I = 0; I < 3; ++I)
	{
		Forward[I] = Target[I] - Eye[I];
	}
	Length = sqrtf(Forward[0] * Forward[0] + Forward[1] * Forward[1] + Forward[2] * Forward[2]);
	if (Length < 1e-6f)
	{
		RendererMathIdentity(Out);
		return;
	}
	for (I = 0; I < 3; ++I)
	{
		Forward[I] /= Length;
	}
	// Side = normalize(Forward x Up)
	Side[0] = Forward[1] * Up[2] - Forward[2] * Up[1];
	Side[1] = Forward[2] * Up[0] - Forward[0] * Up[2];
	Side[2] = Forward[0] * Up[1] - Forward[1] * Up[0];
	Length = sqrtf(Side[0] * Side[0] + Side[1] * Side[1] + Side[2] * Side[2]);
	if (Length < 1e-6f)
	{
		RendererMathIdentity(Out);
		return;
	}
	for (I = 0; I < 3; ++I)
	{
		Side[I] /= Length;
	}
	// TrueUp = Side x Forward
	TrueUp[0] = Side[1] * Forward[2] - Side[2] * Forward[1];
	TrueUp[1] = Side[2] * Forward[0] - Side[0] * Forward[2];
	TrueUp[2] = Side[0] * Forward[1] - Side[1] * Forward[0];

	memset(Out, 0, 16 * sizeof(F32));
	Out[0] = Side[0];
	Out[4] = Side[1];
	Out[8] = Side[2];
	Out[1] = TrueUp[0];
	Out[5] = TrueUp[1];
	Out[9] = TrueUp[2];
	Out[2] = -Forward[0];
	Out[6] = -Forward[1];
	Out[10] = -Forward[2];
	Out[12] = -(Side[0] * Eye[0] + Side[1] * Eye[1] + Side[2] * Eye[2]);
	Out[13] = -(TrueUp[0] * Eye[0] + TrueUp[1] * Eye[1] + TrueUp[2] * Eye[2]);
	Out[14] = Forward[0] * Eye[0] + Forward[1] * Eye[1] + Forward[2] * Eye[2];
	Out[15] = 1.0f;
}

void RendererMathPerspective(F32 Out[16], F32 FovYRadians, F32 Aspect, F32 NearZ, F32 FarZ)
{
	F32 Focal = 1.0f / tanf(FovYRadians * 0.5f);

	memset(Out, 0, 16 * sizeof(F32));
	Out[0] = Focal / Aspect;
	Out[5] = -Focal; // Vulkan NDC: y points down
	Out[10] = FarZ / (NearZ - FarZ);
	Out[11] = -1.0f;
	Out[14] = NearZ * FarZ / (NearZ - FarZ);
}

Bool RendererMathInverse(F32 Out[16], const F32 M[16])
{
	F32 A00 = M[0], A01 = M[1], A02 = M[2], A03 = M[3];
	F32 A10 = M[4], A11 = M[5], A12 = M[6], A13 = M[7];
	F32 A20 = M[8], A21 = M[9], A22 = M[10], A23 = M[11];
	F32 A30 = M[12], A31 = M[13], A32 = M[14], A33 = M[15];
	F32 B00 = A00 * A11 - A01 * A10;
	F32 B01 = A00 * A12 - A02 * A10;
	F32 B02 = A00 * A13 - A03 * A10;
	F32 B03 = A01 * A12 - A02 * A11;
	F32 B04 = A01 * A13 - A03 * A11;
	F32 B05 = A02 * A13 - A03 * A12;
	F32 B06 = A20 * A31 - A21 * A30;
	F32 B07 = A20 * A32 - A22 * A30;
	F32 B08 = A20 * A33 - A23 * A30;
	F32 B09 = A21 * A32 - A22 * A31;
	F32 B10 = A21 * A33 - A23 * A31;
	F32 B11 = A22 * A33 - A23 * A32;
	F32 Determinant = B00 * B11 - B01 * B10 + B02 * B09 + B03 * B08 - B04 * B07 + B05 * B06;

	if (fabsf(Determinant) < 1e-12f)
	{
		return false;
	}
	Determinant = 1.0f / Determinant;
	Out[0] = (A11 * B11 - A12 * B10 + A13 * B09) * Determinant;
	Out[1] = (A02 * B10 - A01 * B11 - A03 * B09) * Determinant;
	Out[2] = (A31 * B05 - A32 * B04 + A33 * B03) * Determinant;
	Out[3] = (A22 * B04 - A21 * B05 - A23 * B03) * Determinant;
	Out[4] = (A12 * B08 - A10 * B11 - A13 * B07) * Determinant;
	Out[5] = (A00 * B11 - A02 * B08 + A03 * B07) * Determinant;
	Out[6] = (A32 * B02 - A30 * B05 - A33 * B01) * Determinant;
	Out[7] = (A20 * B05 - A22 * B02 + A23 * B01) * Determinant;
	Out[8] = (A10 * B10 - A11 * B08 + A13 * B06) * Determinant;
	Out[9] = (A01 * B08 - A00 * B10 - A03 * B06) * Determinant;
	Out[10] = (A30 * B04 - A31 * B02 + A33 * B00) * Determinant;
	Out[11] = (A21 * B02 - A20 * B04 - A23 * B00) * Determinant;
	Out[12] = (A11 * B07 - A10 * B09 - A12 * B06) * Determinant;
	Out[13] = (A00 * B09 - A01 * B07 + A02 * B06) * Determinant;
	Out[14] = (A31 * B01 - A30 * B03 - A32 * B00) * Determinant;
	Out[15] = (A20 * B03 - A21 * B01 + A22 * B00) * Determinant;
	return true;
}

void RendererMathTransformPoint(const F32 M[16], const F32 Point[3], F32 Out[3])
{
	Out[0] = M[0] * Point[0] + M[4] * Point[1] + M[8] * Point[2] + M[12];
	Out[1] = M[1] * Point[0] + M[5] * Point[1] + M[9] * Point[2] + M[13];
	Out[2] = M[2] * Point[0] + M[6] * Point[1] + M[10] * Point[2] + M[14];
}
