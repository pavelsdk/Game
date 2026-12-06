/*
        RendererSwapchain.c - output lifetime, the Win32 surface, the swapchain and
        the render targets (albedo, normal, depth, HDR), including the resize path.
*/

#include "RendererInternal.h"

// Surface

Bool RendererSwapchain_CreateSurface(RendererOutput* Output)
{
        VkWin32SurfaceCreateInfoKHR Info;
        VkBool32 Supported = VK_FALSE;

        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
        Info.hinstance = GetModuleHandleA(NULL);
        Info.hwnd = (HWND)UiWindow_GetHandle(Output->Window);
        if (Vk.CreateWin32SurfaceKHR(GlobalRenderer.Instance, &Info, NULL, &Output->Surface) != VK_SUCCESS)
        {
                return false;
        }
        Vk.GetPhysicalDeviceSurfaceSupportKHR(GlobalRenderer.PhysicalDevice, GlobalRenderer.QueueFamily, Output->Surface, &Supported);
        if (!Supported)
        {
                Vk.DestroySurfaceKHR(GlobalRenderer.Instance, Output->Surface, NULL);
                Output->Surface = VK_NULL_HANDLE;
                return false;
        }
        return true;
}

void RendererSwapchain_DestroySurface(RendererOutput* Output)
{
        if (Output->Surface != VK_NULL_HANDLE)
        {
                Vk.DestroySurfaceKHR(GlobalRenderer.Instance, Output->Surface, NULL);
                Output->Surface = VK_NULL_HANDLE;
        }
}

// Swapchain format and render targets

static VkFormat RendererSwapchain_PickFormat(const VkSurfaceFormatKHR* Formats, U32 Count)
{
        U32 I;

        for (I = 0; I < Count; ++I)
        {
                if (Formats[I].format == VK_FORMAT_B8G8R8A8_SRGB)
                {
                        return VK_FORMAT_B8G8R8A8_SRGB;
                }
        }
        for (I = 0; I < Count; ++I)
        {
                if (Formats[I].format == VK_FORMAT_R8G8B8A8_SRGB)
                {
                        return VK_FORMAT_R8G8B8A8_SRGB;
                }
        }
        return Count > 0 ? Formats[0].format : VK_FORMAT_B8G8R8A8_SRGB;
}

static Bool RendererSwapchain_FillFormats(RendererOutput* Output, VkSurfaceFormatKHR* Formats, U32* Count)
{
        VkResult Result;

        if (Vk.GetPhysicalDeviceSurfaceFormatsKHR(GlobalRenderer.PhysicalDevice, Output->Surface, Count, NULL) != VK_SUCCESS || *Count == 0)
        {
                return false;
        }
        if (*Count > RENDERER_MAX_FORMATS)
        {
                *Count = RENDERER_MAX_FORMATS;
        }
        Result = Vk.GetPhysicalDeviceSurfaceFormatsKHR(GlobalRenderer.PhysicalDevice, Output->Surface, Count, Formats);
        return Result == VK_SUCCESS || Result == VK_INCOMPLETE;
}

Bool RendererSwapchain_ChooseSurfaceFormat(RendererOutput* Output)
{
        VkSurfaceFormatKHR Formats[RENDERER_MAX_FORMATS];
        U32 FormatCount = UTILS_ARRAY_COUNT(Formats);

        if (!RendererSwapchain_FillFormats(Output, Formats, &FormatCount))
        {
                return false;
        }
        Output->SwapchainFormat = RendererSwapchain_PickFormat(Formats, FormatCount);
        return true;
}

Bool RendererSwapchain_CreateTargets(RendererOutput* Output, VkSwapchainKHR OldSwapchain)
{
        VkSurfaceCapabilitiesKHR Capabilities;
        VkPresentModeKHR PresentModes[8];
        VkSwapchainCreateInfoKHR Info;
        VkImageViewCreateInfo ViewInfo;
        VkSemaphoreCreateInfo SemaphoreInfo;
        VkImage Images[RENDERER_MAX_SWAPCHAIN_IMAGES];
        U32 PresentCount = UTILS_ARRAY_COUNT(PresentModes);
        U32 ImageCount;
        U32 I;
        VkResult Result;

        memset(&Capabilities, 0, sizeof(Capabilities));
        if (Vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(GlobalRenderer.PhysicalDevice, Output->Surface, &Capabilities) != VK_SUCCESS)
        {
                return false;
        }

        if (Vk.GetPhysicalDeviceSurfacePresentModesKHR(GlobalRenderer.PhysicalDevice, Output->Surface, &PresentCount, NULL) != VK_SUCCESS)
        {
                return false;
        }
        if (PresentCount > UTILS_ARRAY_COUNT(PresentModes))
        {
                PresentCount = UTILS_ARRAY_COUNT(PresentModes);
        }
        Result = Vk.GetPhysicalDeviceSurfacePresentModesKHR(GlobalRenderer.PhysicalDevice, Output->Surface, &PresentCount, PresentModes);
        if (Result != VK_SUCCESS && Result != VK_INCOMPLETE)
        {
                return false;
        }
        Output->PresentMode = VK_PRESENT_MODE_FIFO_KHR;
        if (!Output->PresentModeHasVsync) // set from Params.Vsync / RendererOutput_SetVsync
        {
                for (I = 0; I < PresentCount; ++I)
                {
                        if (PresentModes[I] == VK_PRESENT_MODE_MAILBOX_KHR)
                        {
                                Output->PresentMode = VK_PRESENT_MODE_MAILBOX_KHR;
                                break;
                        }
                }
                if (Output->PresentMode == VK_PRESENT_MODE_FIFO_KHR)
                {
                        for (I = 0; I < PresentCount; ++I) // some surfaces expose neither mailbox nor immediate
                        {
                                if (PresentModes[I] == VK_PRESENT_MODE_IMMEDIATE_KHR)
                                {
                                        Output->PresentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
                                        break;
                                }
                        }
                }
        }

        if (Capabilities.currentExtent.width != 0xFFFFFFFFu)
        {
                Output->Width = Capabilities.currentExtent.width;
                Output->Height = Capabilities.currentExtent.height;
        }
        if (Output->Width < Capabilities.minImageExtent.width)
        {
                Output->Width = Capabilities.minImageExtent.width;
        }
        if (Output->Height < Capabilities.minImageExtent.height)
        {
                Output->Height = Capabilities.minImageExtent.height;
        }
        if (Capabilities.maxImageExtent.width > 0 && Output->Width > Capabilities.maxImageExtent.width)
        {
                Output->Width = Capabilities.maxImageExtent.width;
        }
        if (Capabilities.maxImageExtent.height > 0 && Output->Height > Capabilities.maxImageExtent.height)
        {
                Output->Height = Capabilities.maxImageExtent.height;
        }
        if (Output->Width == 0 || Output->Height == 0)
        {
                return false;
        }

        ImageCount = Capabilities.minImageCount + 1;
        if (Capabilities.maxImageCount > 0 && ImageCount > Capabilities.maxImageCount)
        {
                ImageCount = Capabilities.maxImageCount;
        }
        if (ImageCount > RENDERER_MAX_SWAPCHAIN_IMAGES)
        {
                ImageCount = RENDERER_MAX_SWAPCHAIN_IMAGES;
        }
        if (ImageCount < 2)
        {
                ImageCount = 2;
        }

        memset(&Info, 0, sizeof(Info));
        Info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        Info.surface = Output->Surface;
        Info.oldSwapchain = OldSwapchain; // retires the previous swapchain; the caller still destroys it
        Info.minImageCount = ImageCount;
        Info.imageFormat = Output->SwapchainFormat;
        Info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        Info.imageExtent.width = Output->Width;
        Info.imageExtent.height = Output->Height;
        Info.imageArrayLayers = 1;
        Info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        Info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        Info.preTransform = Capabilities.currentTransform;
        Info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        Info.presentMode = Output->PresentMode;
        Info.clipped = VK_TRUE;
        Result = Vk.CreateSwapchainKHR(GlobalRenderer.Device, &Info, NULL, &Output->Swapchain);
        if (Result != VK_SUCCESS)
        {
                Output->Swapchain = VK_NULL_HANDLE; // the handle is undefined on failure; the old one was not retired
                return false;
        }

        if (Vk.GetSwapchainImagesKHR(GlobalRenderer.Device, Output->Swapchain, &Output->ImageCount, NULL) != VK_SUCCESS
                || Output->ImageCount == 0 || Output->ImageCount > RENDERER_MAX_SWAPCHAIN_IMAGES)
        {
                // no per-image object was created yet and the count may even be
                // driver garbage: clear it so DestroyTargets only drops the
                // swapchain handle instead of walking past the fixed arrays
                Output->ImageCount = 0;
                RendererSwapchain_DestroyTargets(Output);
                return false;
        }
        if (Vk.GetSwapchainImagesKHR(GlobalRenderer.Device, Output->Swapchain, &Output->ImageCount, Images) != VK_SUCCESS)
        {
                RendererSwapchain_DestroyTargets(Output);
                return false;
        }

        memset(&ViewInfo, 0, sizeof(ViewInfo));
        ViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ViewInfo.format = Output->SwapchainFormat;
        ViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ViewInfo.subresourceRange.levelCount = 1;
        ViewInfo.subresourceRange.layerCount = 1;
        for (I = 0; I < Output->ImageCount; ++I)
        {
                ViewInfo.image = Images[I];
                if (Vk.CreateImageView(GlobalRenderer.Device, &ViewInfo, NULL, &Output->SwapchainViews[I]) != VK_SUCCESS)
                {
                        break;
                }
                Output->SwapchainImages[I] = Images[I];
        }
        if (I < Output->ImageCount)
        {
                RendererSwapchain_DestroyTargets(Output);
                return false;
        }

        {
                U32 N;

                for (N = 0; N < Output->ImageCount; ++N)
                {
                        C8 Name[32];

                        snprintf(Name, sizeof(Name), "swapchain image %u", N);
                        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)Output->SwapchainImages[N], Name);
                }
        }

        // one render semaphore per swapchain image: an image is only reacquired
        // after its present completed, so its semaphore is free to signal again
        memset(&SemaphoreInfo, 0, sizeof(SemaphoreInfo));
        SemaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        for (I = 0; I < Output->ImageCount; ++I)
        {
                if (Vk.CreateSemaphore(GlobalRenderer.Device, &SemaphoreInfo, NULL, &Output->RenderSemaphores[I]) != VK_SUCCESS)
                {
                        break;
                }
        }
        if (I < Output->ImageCount)
        {
                RendererSwapchain_DestroyTargets(Output);
                return false;
        }

        if (!RendererMemory_CreateImage(&Output->Albedo, Output->Width, Output->Height, GlobalRenderer.AlbedoFormat,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
                || !RendererMemory_CreateImage(&Output->Normal, Output->Width, Output->Height, GlobalRenderer.NormalFormat,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
                || !RendererMemory_CreateImage(&Output->Emissive, Output->Width, Output->Height, GlobalRenderer.EmissiveFormat,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
                || !RendererMemory_CreateImage(&Output->Velocity, Output->Width, Output->Height, GlobalRenderer.NormalFormat,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT) // the M0 motion vector + the dynamic-pixel flag
                || !RendererMemory_CreateImage(&Output->Depth, Output->Width, Output->Height, GlobalRenderer.DepthFormat,
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_DEPTH_BIT) // the view samples depth only; the barriers carry the stencil aspect too
                || !RendererMemory_CreateImage(&Output->Hdr, Output->Width, Output->Height, GlobalRenderer.NormalFormat,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT) // the color attachment usage is the forward alpha pass
                || !RendererMemory_CreateImage(&Output->Resolve[0], Output->Width, Output->Height, GlobalRenderer.NormalFormat,
                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
                || !RendererMemory_CreateImage(&Output->Resolve[1], Output->Width, Output->Height, GlobalRenderer.NormalFormat,
                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT))
        {
                RendererSwapchain_DestroyTargets(Output);
                return false;
        }
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)Output->Albedo.Image, "g-buffer albedo + metallic");
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)Output->Normal.Image, "g-buffer normal + roughness");
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)Output->Emissive.Image, "g-buffer emission");
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)Output->Velocity.Image, "g-buffer velocity + dynamic flag");
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)Output->Depth.Image, "g-buffer depth");
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)Output->Hdr.Image, "hdr color");

        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)Output->Resolve[0].Image, "taa resolve 0");
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)Output->Resolve[1].Image, "taa resolve 1");
        Output->HistoryValid = false; // the new size has no resolved frame yet

        if (!RendererCluster_Create(Output))
        {
                RendererSwapchain_DestroyTargets(Output);
                return false;
        }
        RendererPipeline_UpdateDescriptors(Output);
        Output->Stats.ClusterCount = Output->Cluster.ClusterCount;
        Output->Stats.Width = Output->Width;
        Output->Stats.Height = Output->Height;
        return true;
}

/* The sun shadow map: one square depth layer per cascade, sampled as one
 * array by the light passes while each cascade renders through its own
 * per-layer view. Size independent, so it lives once per output instead of
 * recreating with the render targets. */
Bool RendererSwapchain_CreateShadowMap(RendererOutput* Output)
{
        VkImageViewCreateInfo LayerInfo;
        VkSamplerCreateInfo SamplerInfo;
        U32 C;

        if (!RendererMemory_CreateImageArray(&Output->Shadow, RENDERER_SHADOW_SIZE, RENDERER_SHADOW_SIZE,
                RENDERER_SHADOW_CASCADES, GlobalRenderer.ShadowFormat,
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_DEPTH_BIT))
        {
                return false;
        }
        memset(&LayerInfo, 0, sizeof(LayerInfo));
        LayerInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        LayerInfo.image = Output->Shadow.Image;
        LayerInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        LayerInfo.format = GlobalRenderer.ShadowFormat;
        LayerInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        LayerInfo.subresourceRange.levelCount = 1;
        LayerInfo.subresourceRange.layerCount = 1;
        for (C = 0; C < RENDERER_SHADOW_CASCADES; ++C)
        {
                LayerInfo.subresourceRange.baseArrayLayer = C;
                if (Vk.CreateImageView(GlobalRenderer.Device, &LayerInfo, NULL, &Output->ShadowLayerViews[C]) != VK_SUCCESS)
                {
                        RendererSwapchain_DestroyShadowMap(Output);
                        return false;
                }
        }
        // the comparison sampler IS the PCF: LINEAR filtering with a compare
        // op turns the hardware's bilinear unit into a 4-tap
        // percentage-closer filter
        memset(&SamplerInfo, 0, sizeof(SamplerInfo));
        SamplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        SamplerInfo.magFilter = VK_FILTER_LINEAR;
        SamplerInfo.minFilter = VK_FILTER_LINEAR;
        SamplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        SamplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        SamplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        SamplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        SamplerInfo.maxLod = 0.0f;
        SamplerInfo.compareEnable = VK_TRUE;
        SamplerInfo.compareOp = VK_COMPARE_OP_LESS;
        if (Vk.CreateSampler(GlobalRenderer.Device, &SamplerInfo, NULL, &Output->ShadowSampler) != VK_SUCCESS)
        {
                RendererSwapchain_DestroyShadowMap(Output);
                return false;
        }
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)Output->Shadow.Image, "sun shadow cascades");
        return true;
}

void RendererSwapchain_DestroyShadowMap(RendererOutput* Output)
{
        U32 I;

        if (Output->ShadowSampler != VK_NULL_HANDLE)
        {
                Vk.DestroySampler(GlobalRenderer.Device, Output->ShadowSampler, NULL);
                Output->ShadowSampler = VK_NULL_HANDLE;
        }
        for (I = 0; I < RENDERER_SHADOW_CASCADES; ++I)
        {
                if (Output->ShadowLayerViews[I] != VK_NULL_HANDLE)
                {
                        Vk.DestroyImageView(GlobalRenderer.Device, Output->ShadowLayerViews[I], NULL);
                        Output->ShadowLayerViews[I] = VK_NULL_HANDLE;
                }
        }
        RendererMemory_DestroyImage(&Output->Shadow);
}

/* The PhosphorShadows page atlas: one square depth layer per page, sampled
 * as one array by the light passes and the GI relight while each page
 * renders through its own per-layer view. Shares the sun map's comparison
 * sampler (the same PCF lookup), so it must be created after it and
 * destroyed before it. Size independent, so it lives once per output
 * instead of recreating with the render targets. */
Bool RendererSwapchain_CreateLocalShadowMap(RendererOutput* Output)
{
        VkImageViewCreateInfo LayerInfo;
        U32 P;

        if (!RendererMemory_CreateImageArray(&Output->LocalShadow, RENDERER_LOCAL_SHADOW_SIZE, RENDERER_LOCAL_SHADOW_SIZE,
                RENDERER_LOCAL_SHADOW_PAGES, GlobalRenderer.ShadowFormat,
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_DEPTH_BIT))
        {
                return false;
        }
        memset(&LayerInfo, 0, sizeof(LayerInfo));
        LayerInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        LayerInfo.image = Output->LocalShadow.Image;
        LayerInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        LayerInfo.format = GlobalRenderer.ShadowFormat;
        LayerInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        LayerInfo.subresourceRange.levelCount = 1;
        LayerInfo.subresourceRange.layerCount = 1;
        for (P = 0; P < RENDERER_LOCAL_SHADOW_PAGES; ++P)
        {
                LayerInfo.subresourceRange.baseArrayLayer = P;
                if (Vk.CreateImageView(GlobalRenderer.Device, &LayerInfo, NULL, &Output->LocalShadowLayerViews[P]) != VK_SUCCESS)
                {
                        RendererSwapchain_DestroyLocalShadowMap(Output);
                        return false;
                }
        }
        RendererCore_NameObject(VK_OBJECT_TYPE_IMAGE, (U64)Output->LocalShadow.Image, "local light shadow pages");
        return true;
}

void RendererSwapchain_DestroyLocalShadowMap(RendererOutput* Output)
{
        U32 P;

        for (P = 0; P < RENDERER_LOCAL_SHADOW_PAGES; ++P)
        {
                if (Output->LocalShadowLayerViews[P] != VK_NULL_HANDLE)
                {
                        Vk.DestroyImageView(GlobalRenderer.Device, Output->LocalShadowLayerViews[P], NULL);
                        Output->LocalShadowLayerViews[P] = VK_NULL_HANDLE;
                }
        }
        RendererMemory_DestroyImage(&Output->LocalShadow);
}

void RendererSwapchain_DestroyTargets(RendererOutput* Output)
{
        U32 I;

        RendererCluster_Destroy(Output);
        RendererMemory_DestroyImage(&Output->Resolve[1]);
        RendererMemory_DestroyImage(&Output->Resolve[0]);
        RendererMemory_DestroyImage(&Output->Hdr);
        RendererMemory_DestroyImage(&Output->Depth);
        RendererMemory_DestroyImage(&Output->Velocity);
        RendererMemory_DestroyImage(&Output->Emissive);
        RendererMemory_DestroyImage(&Output->Normal);
        RendererMemory_DestroyImage(&Output->Albedo);
        for (I = 0; I < Output->ImageCount; ++I)
        {
                if (Output->SwapchainViews[I] != VK_NULL_HANDLE)
                {
                        Vk.DestroyImageView(GlobalRenderer.Device, Output->SwapchainViews[I], NULL);
                }
                Output->SwapchainViews[I] = VK_NULL_HANDLE;
                Output->SwapchainImages[I] = VK_NULL_HANDLE;
                if (Output->RenderSemaphores[I] != VK_NULL_HANDLE)
                {
                        Vk.DestroySemaphore(GlobalRenderer.Device, Output->RenderSemaphores[I], NULL);
                }
                Output->RenderSemaphores[I] = VK_NULL_HANDLE;
        }
        if (Output->Swapchain != VK_NULL_HANDLE)
        {
                Vk.DestroySwapchainKHR(GlobalRenderer.Device, Output->Swapchain, NULL);
                Output->Swapchain = VK_NULL_HANDLE;
        }
        Output->ImageCount = 0;
}

// Output lifetime

RendererOutput* RendererOutput_Create(const RendererOutputParams* Params)
{
        RendererOutput* Output;
        VkCommandPoolCreateInfo PoolInfo;
        VkCommandBufferAllocateInfo CommandInfo;
        VkSemaphoreCreateInfo SemaphoreInfo;
        VkFenceCreateInfo FenceInfo;
        U32 I;
        I32 WindowWidth = 0;
        I32 WindowHeight = 0;

        if (!GlobalRenderer.Initialized || Params == NULL || Params->Window == NULL)
        {
                return NULL;
        }
        UiWindow_GetFramebufferSize(Params->Window, &WindowWidth, &WindowHeight);
        if (WindowWidth <= 0 || WindowHeight <= 0)
        {
                return NULL;
        }

        Output = (RendererOutput*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)sizeof(RendererOutput), MemoryTagRenderer);
        if (Output == NULL)
        {
                return NULL;
        }
        memset(Output, 0, sizeof(*Output));
        Output->Window = Params->Window;
        Output->FrameSlotCount = Params->FramesInFlight == 0 ? 2 : Params->FramesInFlight;
        if (Output->FrameSlotCount > RENDERER_MAX_FRAMES)
        {
                Output->FrameSlotCount = RENDERER_MAX_FRAMES;
        }
        if (Output->FrameSlotCount < 1)
        {
                Output->FrameSlotCount = 1;
        }
        Output->PresentModeHasVsync = Params->Vsync;
        Output->AntiAliasing = Params->AntiAliasing; // the resolve runs either way; off turns it into a copy
        Output->Shadows = Params->Shadows;
        Output->LocalShadows = Params->LocalShadows;
        Output->LocalShadowLayoutRead = false;
        Output->LocalRefreshCount = 0;
        for (I = 0; I < RENDERER_LOCAL_SHADOW_PAGES; ++I)
        {
                Output->LocalPages[I].LightIndex = 0xFFFFFFFF; // every page starts free
                Output->LocalPages[I].RefreshAge = 0xFFFFFFFF; // a fresh assignment renders immediately
                Output->LocalPages[I].AssignAge = 0;
        }
        Output->Width = (U32)WindowWidth;
        Output->Height = (U32)WindowHeight;

        if (!RendererSwapchain_CreateSurface(Output) || !RendererSwapchain_ChooseSurfaceFormat(Output))
        {
                RendererSwapchain_DestroySurface(Output);
                MemoryGp_Free(GlobalRenderer.Gp, Output);
                return NULL;
        }

        // Command pool, per-frame command buffers (main and composition), sync
        // objects and host buffers
        memset(&PoolInfo, 0, sizeof(PoolInfo));
        PoolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        PoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        PoolInfo.queueFamilyIndex = GlobalRenderer.QueueFamily;
        if (Vk.CreateCommandPool(GlobalRenderer.Device, &PoolInfo, NULL, &Output->CommandPool) != VK_SUCCESS)
        {
                RendererSwapchain_DestroySurface(Output);
                MemoryGp_Free(GlobalRenderer.Gp, Output);
                return NULL;
        }
        memset(&CommandInfo, 0, sizeof(CommandInfo));
        CommandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        CommandInfo.commandPool = Output->CommandPool;
        CommandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        CommandInfo.commandBufferCount = Output->FrameSlotCount * 3;
        {
                VkCommandBuffer Buffers[RENDERER_MAX_FRAMES * 3];

                if (Vk.AllocateCommandBuffers(GlobalRenderer.Device, &CommandInfo, Buffers) != VK_SUCCESS)
                {
                        Vk.DestroyCommandPool(GlobalRenderer.Device, Output->CommandPool, NULL);
                        RendererSwapchain_DestroySurface(Output);
                        MemoryGp_Free(GlobalRenderer.Gp, Output);
                        return NULL;
                }
                for (I = 0; I < Output->FrameSlotCount; ++I)
                {
                        Output->Frames[I].Command = Buffers[I];
                        Output->Frames[I].Command2 = Buffers[Output->FrameSlotCount + I]; // the async path's second graphics batch (lighting, forward, resolve)
                        Output->Frames[I].CompositionCommand = Buffers[Output->FrameSlotCount * 2 + I];
                }
        }

        // the async GI batch's own pool and buffers: the compute family's, so
        // the batch submits on the async queue (no compute-only family: the
        // pool stays empty and the GI records inline on the graphics queue)
        if (GlobalRenderer.AsyncFamily != (U32)-1)
        {
                memset(&PoolInfo, 0, sizeof(PoolInfo));
                PoolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
                PoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
                PoolInfo.queueFamilyIndex = GlobalRenderer.AsyncFamily;
                if (Vk.CreateCommandPool(GlobalRenderer.Device, &PoolInfo, NULL, &Output->GiCommandPool) != VK_SUCCESS)
                {
                        RendererOutput_Destroy(Output);
                        return NULL;
                }
                memset(&CommandInfo, 0, sizeof(CommandInfo));
                CommandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
                CommandInfo.commandPool = Output->GiCommandPool;
                CommandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                CommandInfo.commandBufferCount = Output->FrameSlotCount;
                {
                        VkCommandBuffer Buffers[RENDERER_MAX_FRAMES];

                        if (Vk.AllocateCommandBuffers(GlobalRenderer.Device, &CommandInfo, Buffers) != VK_SUCCESS)
                        {
                                RendererOutput_Destroy(Output);
                                return NULL;
                        }
                        for (I = 0; I < Output->FrameSlotCount; ++I)
                        {
                                Output->Frames[I].GiCommand = Buffers[I];
                        }
                }
        }

        memset(&SemaphoreInfo, 0, sizeof(SemaphoreInfo));
        SemaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        memset(&FenceInfo, 0, sizeof(FenceInfo));
        FenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        FenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT; // begin without waiting
        for (I = 0; I < Output->FrameSlotCount; ++I)
        {
                RendererFrame* Frame = &Output->Frames[I];

                if (Vk.CreateSemaphore(GlobalRenderer.Device, &SemaphoreInfo, NULL, &Frame->AcquireSemaphore) != VK_SUCCESS
                        || Vk.CreateFence(GlobalRenderer.Device, &FenceInfo, NULL, &Frame->Fence) != VK_SUCCESS
                        || Vk.CreateFence(GlobalRenderer.Device, &FenceInfo, NULL, &Frame->GiFence) != VK_SUCCESS // the async GI batch's completion, signaled from creation like the frame fence
                        || !RendererMemory_CreateBuffer(&Frame->FrameUniform, sizeof(RendererGpuFrame),
                        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                        || !RendererMemory_CreateBuffer(&Frame->LightBuffer, (VkDeviceSize)RENDERER_MAX_LIGHTS * sizeof(RendererGpuLight),
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                        || !RendererMemory_CreateBuffer(&Frame->LocalShadowBuffer, sizeof(RendererGpuLocalShadows),
                        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                        || !RendererMemory_CreateBuffer(&Frame->DrawTransforms, (VkDeviceSize)RENDERER_MAX_DRAWS * sizeof(F32) * 20,
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) // five vec4s per draw: the previous model matrix and the dynamic flag
                {
                        RendererOutput_Destroy(Output);
                        return NULL;
                }
        }

        // GPU pass timings: RENDERER_TIMESTAMP_QUERIES queries per frame slot
        // (skipped entirely on queues that cannot write timestamps)
        if (GlobalRenderer.TimestampsSupported)
        {
                VkQueryPoolCreateInfo QueryInfo;

                memset(&QueryInfo, 0, sizeof(QueryInfo));
                QueryInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
                QueryInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
                QueryInfo.queryCount = Output->FrameSlotCount * RENDERER_TIMESTAMP_QUERIES;
                if (Vk.CreateQueryPool(GlobalRenderer.Device, &QueryInfo, NULL, &Output->TimestampPool) != VK_SUCCESS)
                {
                        RendererOutput_Destroy(Output);
                        return NULL;
                }
                // The queries never need a host-side reset: each frame's
                // command buffer resets its own slice of the pool before
                // writing it (see RendererFrame_Record), and the host only
                // reads a slot's queries after that slot has completed a
                // real submission (RendererFrame.TimestampsWritten), so the
                // reads never touch an uninitialized query.
                RendererCore_NameObject(VK_OBJECT_TYPE_QUERY_POOL, (U64)Output->TimestampPool, "frame timestamps");
        }

        Output->Draws = ContainerArray_Create(GlobalRenderer.Gp, sizeof(RendererDraw), MemoryTagRenderer);
        Output->PrevDraws = ContainerArray_Create(GlobalRenderer.Gp, sizeof(RendererDraw), MemoryTagRenderer); // the previous frame's list: the motion-vector pairing's history
        Output->ForwardDraws = ContainerArray_Create(GlobalRenderer.Gp, sizeof(RendererForwardDraw), MemoryTagRenderer);
        if (Output->Draws == NULL || Output->PrevDraws == NULL || Output->ForwardDraws == NULL)
        {
                RendererOutput_Destroy(Output);
                return NULL;
        }

        // The size-independent objects exist before the first swapchain: the
        // shadow map (the descriptor writes bind its views) and the pipeline
        // objects (the composition pipeline needs the surface format); the
        // targets then only depend on the size and can be recreated alone.
        // The local page atlas follows the sun map: its descriptors bind the
        // same views and it shares the map's comparison sampler.
        if (!RendererSwapchain_CreateShadowMap(Output))
        {
                RendererOutput_Destroy(Output);
                return NULL;
        }
        if (!RendererSwapchain_CreateLocalShadowMap(Output))
        {
                RendererOutput_Destroy(Output);
                return NULL;
        }
        if (!RendererPipeline_CreateStaticObjects(Output))
        {
                RendererOutput_Destroy(Output);
                return NULL;
        }
        if (!RendererSwapchain_CreateTargets(Output, VK_NULL_HANDLE))
        {
                RendererOutput_Destroy(Output);
                return NULL;
        }
        Output->Next = GlobalRenderer.Outputs;
        GlobalRenderer.Outputs = Output;
        return Output;
}

void RendererOutput_Destroy(RendererOutput* Output)
{
        RendererOutput* Previous;
        U32 I;

        if (Output == NULL)
        {
                return;
        }
        Vk.DeviceWaitIdle(GlobalRenderer.Device);
        RendererSwapchain_DestroyTargets(Output);
        RendererSwapchain_DestroyLocalShadowMap(Output); // before the sun map: the pages share its comparison sampler
        RendererSwapchain_DestroyShadowMap(Output);
        RendererPipeline_DestroyStaticObjects(Output);
        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                Vk.DestroyQueryPool(GlobalRenderer.Device, Output->TimestampPool, NULL);
                Output->TimestampPool = VK_NULL_HANDLE;
        }
        for (I = 0; I < Output->FrameSlotCount; ++I)
        {
                RendererFrame* Frame = &Output->Frames[I];

                if (Frame->AcquireSemaphore != VK_NULL_HANDLE)
                {
                        Vk.DestroySemaphore(GlobalRenderer.Device, Frame->AcquireSemaphore, NULL);
                }
                if (Frame->Fence != VK_NULL_HANDLE)
                {
                        Vk.DestroyFence(GlobalRenderer.Device, Frame->Fence, NULL);
                }
                if (Frame->GiFence != VK_NULL_HANDLE)
                {
                        Vk.DestroyFence(GlobalRenderer.Device, Frame->GiFence, NULL);
                }
                RendererMemory_DestroyBuffer(&Frame->DrawTransforms);
                RendererMemory_DestroyBuffer(&Frame->LightBuffer);
                RendererMemory_DestroyBuffer(&Frame->LocalShadowBuffer);
                RendererMemory_DestroyBuffer(&Frame->FrameUniform);
                Frame->Command = VK_NULL_HANDLE; // owned by the pool
                Frame->Command2 = VK_NULL_HANDLE;
                Frame->CompositionCommand = VK_NULL_HANDLE;
                Frame->GiCommand = VK_NULL_HANDLE;
        }
        if (Output->GiCommandPool != VK_NULL_HANDLE)
        {
                Vk.DestroyCommandPool(GlobalRenderer.Device, Output->GiCommandPool, NULL);
                Output->GiCommandPool = VK_NULL_HANDLE;
        }
        if (Output->CommandPool != VK_NULL_HANDLE)
        {
                Vk.DestroyCommandPool(GlobalRenderer.Device, Output->CommandPool, NULL);
        }
        RendererSwapchain_DestroySurface(Output);
        ContainerArray_Destroy(Output->ForwardDraws);
        ContainerArray_Destroy(Output->PrevDraws);
        ContainerArray_Destroy(Output->Draws);
        // the idle device has retired every deferred deletion, whatever
        // output it was queued against
        RendererMemory_FlushAllDeferred();
        Previous = GlobalRenderer.Outputs;
        if (Previous == Output)
        {
                GlobalRenderer.Outputs = Output->Next;
        }
        else
        {
                while (Previous != NULL && Previous->Next != Output)
                {
                        Previous = Previous->Next;
                }
                if (Previous != NULL)
                {
                        Previous->Next = Output->Next;
                }
        }
        Output->Next = NULL;
        MemoryGp_Free(GlobalRenderer.Gp, Output);
}
